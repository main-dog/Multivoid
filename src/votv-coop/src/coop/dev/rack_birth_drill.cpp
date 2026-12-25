// coop/dev/rack_birth_drill.cpp -- see coop/dev/rack_birth_drill.h.

#include "coop/dev/rack_birth_drill.h"

#include "coop/config/config.h"
#include "coop/element/registry.h"
#include "coop/interactables/drive_rack_sync.h"
#include "coop/interactables/signal_wire.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "ue_wrap/actors/container_view.h"
#include "ue_wrap/actors/inventory.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/field_io.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/world/world_singleton.h"
#include "ue_wrap/engine/engine_mainplayer.h"
#include "coop/session/net_pump.h"

#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/desk/drive_chain.h"
#include "ue_wrap/engine/engine.h"  // SpawnActor + TryGetActorLocation (the host's rack spawn)

#include <atomic>
#include <windows.h>
#include <chrono>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace coop::dev::rack_birth_drill {
namespace {

namespace R  = ue_wrap::reflection;
namespace DC = ue_wrap::drive_chain;

int FilledRows() {
    static const int count = coop::config::ReadEnv("VOTVCOOP_RACK_FULL") == "1" ? DC::kRackSlots : 4;
    return count;
}

std::atomic<coop::net::Session*> g_session{nullptr};

ue_wrap::CachedObjRef g_rack;    // the rack: the host's spawn, the client's mirror
uint32_t g_rackEid = 0;          // 0 = not known (the host's eid comes at the spawn drain)
bool     g_spawnTried = false;
bool     g_held = false;         // HOST: the rack is spawned and filled
bool     g_judged = false;       // HOST: the verdict is said
uint64_t g_canonAtHold = 0;      // HOST: the canonicals the rack lane had sent when the rows were written
bool     g_done = false;         // CLIENT: the rows arrived
using Clock = std::chrono::steady_clock;
Clock::time_point g_next{}, g_timeout{};
int g_step = 0;
uint64_t g_initial = 0;
uint32_t g_initialEid = 0;
std::wstring g_initialKey;
bool g_returnSpawned = false;
bool ReturnTest() {
    static const bool armed = coop::config::ReadEnv("VOTVCOOP_RACK_RETURN_TEST") == "1";
    return armed;
}

bool BagTest() {
    static const bool armed = coop::config::ReadEnv("VOTVCOOP_RACK_BAG") == "1";
    return armed;
}

bool RaceTest() {
    static const bool armed = coop::config::ReadEnv("VOTVCOOP_RACK_RACE") == "1";
    return armed;
}

bool QuickTake() {
    static const bool armed = coop::config::ReadEnv("VOTVCOOP_RACK_QUICK_TAKE") == "1";
    return armed;
}

bool TravelTest() {
    static const bool armed = coop::config::ReadEnv("VOTVCOOP_RACK_TRAVEL") == "1";
    return armed && BagTest();
}

bool Enabled() {
    static const bool s = coop::config::ResolveFlag(::coop::config_registry::rows::rack_birth_drill);
    return s;
}

// Fixed content, so the two peers' digests can be compared (a non-zero date: no receiver stamps one).
DC::RackRow MakeRow(int k) {
    DC::RackRow r;
    r.has = true;
    r.row.name = L"RACK-BIRTH-" + std::to_wstring(k);
    r.row.id = L"RB-" + std::to_wstring(k);
    r.row.object = L"rackbirth";
    r.row.signal = L"rackbirth";
    r.row.size = 10.f;
    r.row.decoded = 10.f;
    r.row.date = 638000000000000000LL;
    r.row.frequency = static_cast<uint8_t>(k);
    r.row.quality = 3;
    return r;
}

// Fnv64 over [has byte + serialized row] x16, read straight from the rack's arrays.
bool RackDigest(void* rack, uint64_t& outDigest, int& outFilled, int expectRemoval = -1) {
    DC::RackRow rows[DC::kRackSlots];
    int n = 0;
    if (!rack || !DC::ReadRack(rack, rows, n) || n != DC::kRackSlots) return false;
    if (expectRemoval >= 0) rows[expectRemoval] = {};
    std::vector<uint8_t> acc;
    outFilled = 0;
    for (int i = 0; i < DC::kRackSlots; ++i) {
        acc.push_back(rows[i].has ? 1 : 0);
        if (rows[i].has) ++outFilled;
        std::vector<uint8_t> rb = coop::signal_wire::Serialize(rows[i].row);
        acc.insert(acc.end(), rb.begin(), rb.end());
    }
    outDigest = coop::blob_chunks::Fnv64(acc);
    return true;
}

void HostFail(const char* why) {
    UE_LOGW("[RACK-BIRTH] FAIL host: %s", why);
    g_judged = true;
}

// The spawned rack's eid, once the registry has bound it (0 until then).
void FindHostRackEid() {
    const coop::element::ElementId eid = coop::element::Registry::Get().EidForActor(g_rack.Get());
    if (eid != 0 && eid != coop::element::kInvalidId) g_rackEid = eid;
}

// Spawn near the desk (near the host for a pickup), seed the rows and read their digest.
void HostSpawnAndFill() {
    g_spawnTried = true;
    void* cls = R::FindClass(L"prop_driveRack_C");
    void* slot = DC::SlotActor(DC::kRoleDeskPlay);
    if (!cls || !slot) { HostFail("the rack could not be spawned (class or desk slot missing)"); return; }
    ue_wrap::FVector loc{};
    if (!ue_wrap::engine::TryGetActorLocation(slot, loc)) {
        HostFail("the rack could not be spawned (the desk slot's location could not be read)");
        return;
    }
    if (ReturnTest()) {
        if (!ue_wrap::engine::TryGetActorLocation(coop::players::Registry::Get().Local(), loc)) {
            HostFail("host position unavailable");
            return;
        }
        loc.Z -= 50.f;
    }
    void* rack = ue_wrap::engine::SpawnActor(cls, {loc.X + 100.f, loc.Y, loc.Z + 60.f});
    if (!rack) { HostFail("the rack could not be spawned (SpawnActor returned null)"); return; }
    g_rack.Set(rack);
    for (int k = 0; k < FilledRows(); ++k) {
        auto row = MakeRow(k);
        if (RaceTest() && (k == 2 || k == 3) &&
            !DC::ReadDriveRow(R::FindClassDefaultObject(L"prop_drive_C"), row.row)) {
            HostFail("drive default unavailable");
            return;
        }
        if (!DC::WriteRackRow(rack, k, row)) {
            HostFail("the rack's rows could not be written");
            return;
        }
    }
    DC::CallRackGen(rack);
    g_canonAtHold = coop::drive_rack_sync::HostCanonicalsSent();
    uint64_t digest = 0;
    int filled = 0;
    if (!RackDigest(g_rack.Get(), digest, filled)) { HostFail("the rack's rows could not be read"); return; }
    UE_LOGI("[RACK-BIRTH] host HOLD filled=%d digest=%016llx", filled, static_cast<unsigned long long>(digest));
    g_held = true;
}

void HostTick(coop::net::Session& s) {
    if (g_judged || !s.running() || !s.AnyWorldReadyPeer()) return;
    if (!g_spawnTried) {
        // Reconnecting the last guest resets session state. Never seed a second
        // fixture in a return test, since it could hide the loss of the first.
        if (ReturnTest() && g_returnSpawned) return;
        g_returnSpawned = true;
        HostSpawnAndFill();
        return;
    }
    if (!g_held) return;
    if (g_rackEid == 0) FindHostRackEid();
    if (g_rackEid == 0 || !coop::drive_rack_sync::HostSeesRack(g_rackEid)) return;
    if (coop::drive_rack_sync::HostCanonicalsSent() > g_canonAtHold)
        UE_LOGI("[RACK-BIRTH] host ANNOUNCED eid=%u", g_rackEid);
    else
        UE_LOGW("[RACK-BIRTH] FAIL host: the rack lane took rack eid=%u in silently -- its rows left for no client",
                g_rackEid);
    g_judged = true;
}

// The one live drive rack, found through the object index (a fresh save holds none).
bool ResolveRack() {
    if (g_rack.Alive()) return true;
    if (!ue_wrap::object_index::IsSeeded()) return false;
    void* cls = ue_wrap::object_index::ClassByName(L"prop_driveRack_C");
    if (!cls) return false;
    void* found = nullptr;
    ue_wrap::object_index::ForEachInstance(cls,
        [](void* ctx, void* obj, int32_t idx) {
            auto* out = static_cast<void**>(ctx);
            if (*out || (R::SlotFlags(idx) & (R::slot_flags::Dying | R::slot_flags::NotYetReadable))) return;
            // The rack the lane mirrors: one the element registry has bound (never the class default object).
            const auto eid = coop::element::Registry::Get().EidForActor(obj);
            if (eid != 0 && eid != coop::element::kInvalidId) *out = obj;
        },
        &found);
    if (!found) return false;
    g_rack.Set(found);
    return true;
}

namespace CV = ue_wrap::container_view;
namespace II = ue_wrap::inventory_item;

int BagCopies() {
    std::vector<II::Item> items;
    if (!ue_wrap::inventory::ReadLiveItems(nullptr, &items)) return -1;
    int count = 0;
    for (const auto& item : items)
        if (item.key == g_initialKey && II::ClassLeaf(item) == L"prop_driveRack_C") ++count;
    return count;
}

// Use the screen's own item widget, including the removal from the bag.
bool DropBagRack() {
    void* screen = CV::Screen();
    void* cls = ue_wrap::object_index::ClassByName(L"uicomp_FLI_item_C");
    if (!screen || !cls || !CV::PlayerComponent()) return false;
    void* widget = nullptr;
    ue_wrap::object_index::ForEachInstance(cls, [](void* ctx, void* obj, int32_t idx) {
        auto& found = *static_cast<void**>(ctx);
        if (found || (R::SlotFlags(idx) & (R::slot_flags::Dying | R::slot_flags::NotYetReadable))) return;
        CV::WidgetEntry w;
        if (CV::ReadWidget(obj, w) && w.owner == CV::PlayerComponent() && w.item.key == g_initialKey &&
            II::ClassLeaf(w.item) == L"prop_driveRack_C") found = obj;
    }, &widget);
    if (!widget) return false;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(screen), L"dropItems");
    if (!fn) return false;
    ue_wrap::ParamFrame frame(fn);
    const ue_wrap::field_io::TArrayView items{reinterpret_cast<uint8_t*>(&widget), 1, 1};
    return frame.valid() && frame.SetRaw(L"items", &items, sizeof(items)) &&
           frame.Set<bool>(L"autoRemove", true) && ue_wrap::Call(screen, frame);
}

// Same-machine test. Synchronise two real getDrive presses with a local event;
// no simulated grants, denials or writes to player inventory. Rows 0 and 2
// race the host, 1 and 3 are uncontested client controls. Rows 2 and 3 are blank.
struct Race {
    HANDLE press = nullptr;
    int index = 0, phase = 0, bag = 0, world = 0;
    bool ok = true;
    uint64_t expected = 0;
    std::set<uint32_t> before;
    Clock::time_point due{}, timeout{};
    void Close() { if (press) CloseHandle(press); press = nullptr; }
} g_race;

int PersonalDrives() {
    std::vector<II::Item> bar, bag;
    if (!ue_wrap::inventory::ReadLiveItems(&bar, &bag)) return -1;
    int n = 0;
    for (auto* list : {&bar, &bag})
        for (const auto& item : *list)
            if (II::ClassLeaf(item) == L"prop_drive_C") ++n;
    return n;
}

int WorldDrives(bool snapshot = false, uint32_t* matching = nullptr) {
    std::vector<coop::element::Registry::ActorIdPair> list;
    coop::element::Registry::Get().SnapshotActorsByType(coop::element::ElementType::Prop, list);
    int count = 0;
    for (auto& p : list) {
        if (!p.actor || !R::IsLiveByIndex(p.actor, p.internalIdx) || !DC::IsDriveClass(R::ClassOf(p.actor))) continue;
        ++count;
        if (snapshot) g_race.before.insert(p.id);
        if (matching && !g_race.before.count(p.id)) {
            ue_wrap::signal_dynamic::Row row;
            if (DC::ReadDriveRow(p.actor, row) &&
                coop::blob_chunks::Fnv64(coop::signal_wire::Serialize(row)) == g_race.expected) *matching = p.id;
        }
    }
    return count;
}

bool Press(void* rack, int idx, void* player) {
    void* comp = DC::RackSlot(rack, idx);
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(rack), L"getDrive");
    if (!comp || !fn) return false;
    ue_wrap::ParamFrame f(fn);
    return f.valid() && f.Set<void*>(L"comp", comp) && f.Set<void*>(L"target", player) && ue_wrap::Call(rack, f);
}

bool Place(void* player) {
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(player), L"dropItem_mainhand");
    if (!fn) return false;
    ue_wrap::ParamFrame f(fn);
    return f.valid() && f.Set<bool>(L"surface", true) && f.Set<bool>(L"playercamera", false)
        && f.Set<bool>(L"dropone", false) && ue_wrap::Call(player, f);
}

void RaceTick(bool host) {
    using namespace std::chrono_literals;
    auto& t = g_race;
    auto now = Clock::now();
    if (t.index >= 4 || now < t.due) return;
    if (t.timeout == Clock::time_point{}) t.timeout = now + 45s;
    if (now >= t.timeout) {
        UE_LOGW("[RACK-RACE] FAIL timeout idx=%d phase=%d", t.index, t.phase);
        t.Close();
        t.index = 4;
        return;
    }
    void* rack = g_rack.Get();
    auto* player = coop::players::Registry::Get().Local();
    DC::RackRow rows[DC::kRackSlots]{};
    int n = 0;
    if (!rack || !player || !DC::ReadRack(rack, rows, n) || n != DC::kRackSlots) return;
    const bool contested = t.index % 2 == 0;
    const bool winner = contested == host;
    static const bool early = coop::config::ReadEnv("VOTVCOOP_RACK_DROP_EARLY") == "1";
    const bool dropEarly = early && contested;
    if (t.phase == 0) {
        t.bag = PersonalDrives();
        t.before.clear();
        t.world = WorldDrives(true);
        t.expected = coop::blob_chunks::Fnv64(coop::signal_wire::Serialize(rows[t.index].row));
        const auto name = L"Local\\MultivoidRack_" + ue_wrap::prop::GetKeyString(rack) + L"_" + std::to_wstring(t.index);
        t.press = CreateEventW(nullptr, TRUE, FALSE, name.c_str());
        if (!t.press || !rows[t.index].has || t.bag < 0) t.ok = false;
        t.phase = 1;
        if (!host) t.due = now + 3s;
    } else if (t.phase == 1) {
        if (host && WaitForSingleObject(t.press, 0) != WAIT_OBJECT_0) return;
        if (!host) SetEvent(t.press);
        const bool run = !host || contested;
        const bool fired = run && Press(rack, t.index, player);
        UE_LOGI("[RACK-RACE] press idx=%d tick=%llu fired=%d occupied=%d personal=%d world=%d", t.index,
                GetTickCount64(), fired, rows[t.index].has, t.bag, t.world);
        if (run && (!fired || !rows[t.index].has)) t.ok = false;
        if (host && dropEarly) {
            ue_wrap::engine::MainPlayerGrabState hands{};
            ue_wrap::signal_dynamic::Row row;
            const bool ok = PersonalDrives() == t.bag + 1 &&
                ue_wrap::engine::ReadMainPlayerGrabState(player, hands) && hands.mainHand &&
                DC::IsDriveClass(R::ClassOf(hands.mainHand)) && DC::ReadDriveRow(hands.mainHand, row) &&
                t.expected == coop::blob_chunks::Fnv64(coop::signal_wire::Serialize(row)) && Place(player);
            UE_LOGI("[RACK-RACE] early idx=%d %s", t.index, ok ? "PASS" : "FAIL");
            t.ok &= ok;
        }
        t.due = now + 5s;
        t.phase = 2;
    } else if (t.phase == 2) {
        const int own = PersonalDrives() - t.bag;
        const int loose = WorldDrives() - t.world;
        ue_wrap::engine::MainPlayerGrabState hands{};
        ue_wrap::signal_dynamic::Row row;
        const bool held = ue_wrap::engine::ReadMainPlayerGrabState(player, hands) && hands.mainHand &&
            DC::IsDriveClass(R::ClassOf(hands.mainHand)) && DC::ReadDriveRow(hands.mainHand, row);
        const bool same = held && t.expected == coop::blob_chunks::Fnv64(coop::signal_wire::Serialize(row));
        const bool shouldHold = winner && !dropEarly;
        const bool ok = !rows[t.index].has && own == int(shouldHold) && held == shouldHold &&
            (!held || same) && loose == int(dropEarly);
        UE_LOGI("[RACK-RACE] idx=%d occupied=%d personal_delta=%d held=%d same=%d world_delta=%d %s",
                t.index, rows[t.index].has, own, held, same, loose, ok ? "PASS" : "FAIL");
        if (!ok || t.bag < 0) t.ok = false;
        if (held && !Place(player)) t.ok = false;
        t.due = now + 4s;
        t.phase = 3;
    } else {
        const int own = PersonalDrives() - t.bag;
        uint32_t match = 0;
        const int loose = WorldDrives(false, &match) - t.world;
        const bool ok = own == 0 && loose == 1 && !rows[t.index].has && match;
        UE_LOGI("[RACK-DISK] idx=%d eid=%u digest=%016llx", t.index, match, t.expected);
        UE_LOGI("[RACK-RACE] placed idx=%d personal_delta=%d world_delta=%d %s", t.index, own, loose, ok ? "PASS" : "FAIL");
        t.ok &= ok;
        t.Close();
        t.phase = 0;
        t.timeout = {};
        if (++t.index == 4) UE_LOGI("[RACK-RACE] final %s", t.ok ? "PASS" : "FAIL");
    }
}

// Disposable worlds only. Invoke the normal group travel entry while the
// rack is absent. Do not change the cache or force the generation counter.
bool TravelToCaves() {
    auto* gm = ue_wrap::world_singleton::Gamemode();
    auto* lib = R::FindClassDefaultObject(L"lib_C");
    auto* fn = lib ? R::FindFunction(R::ClassOf(lib), L"load level as area") : nullptr;
    if (!gm || !fn) return false;
    auto lvl = ue_wrap::fname_utils::StringToFName(L"sl_caves");
    ue_wrap::ParamFrame f(fn);
    return lvl.ComparisonIndex && f.valid() && f.SetRaw(L"level", &lvl, sizeof lvl)
        && f.Set<void*>(L"__WorldContext", gm) && ue_wrap::Call(lib, f);
}

// Optional extension of the birth drill. Use real player verbs and read the NEW actor
// from the registry on each machine. No direct writes after the initial fixture.
void CheckReturn(bool host) {
    if (g_step == 4 || Clock::now() < g_next) return;
    if (g_timeout == Clock::time_point{}) g_timeout = Clock::now() + std::chrono::seconds(35);
    if (Clock::now() >= g_timeout) {
        UE_LOGW("[RACK-RETURN] FAIL timeout at step %d", g_step);
        g_step = 4;
        return;
    }
    auto* player = coop::players::Registry::Get().Local();
    if (!player) return;
    if (host && TravelTest() && g_step == 3) {
        if (coop::drive_rack_sync::HostSeesRack(g_initialEid)) return;
        g_step = 4;
        UE_LOGI("[RACK-TRAVEL] rack removed eid=%u key='%ls', travel called=%d", g_initialEid,
                g_initialKey.c_str(), TravelToCaves());
        return;
    }
    if (!host && BagTest() && g_step == 2) {
        if (BagCopies() != 1) return;
        if (TravelTest()) {
            UE_LOGI("[RACK-TRAVEL] one rack in inventory before travel key='%ls'", g_initialKey.c_str());
            g_step = 4;
            return;
        }
        void* screen = CV::Screen();
        void* fn = screen ? R::FindDispatchFunctionCached(R::ClassOf(screen), L"begin") : nullptr;
        if (!fn) return;
        ue_wrap::ParamFrame f(fn);
        if (!f.valid() || !ue_wrap::Call(screen, f)) return;
        UE_LOGI("[RACK-BAG] opened player inventory with one rack key='%ls'", g_initialKey.c_str());
        g_step = 5;
        g_next = Clock::now() + std::chrono::seconds(1);
        return;
    }
    if (!host && g_step == 5) {
        if (!DropBagRack()) return;
        CV::Close();
        UE_LOGI("[RACK-BAG] dropItems ran, bag copies=%d", BagCopies());
        g_rack.Reset();
        g_step = 3;
        g_next = Clock::now() + std::chrono::seconds(4);
        return;
    }
    if (!host && g_step == 2) {
        ue_wrap::engine::MainPlayerGrabState hands{};
        if (!ue_wrap::engine::ReadMainPlayerGrabState(player, hands) || !hands.mainHand ||
            !DC::IsRackClass(R::ClassOf(hands.mainHand))) return;
        const bool ran = Place(player);
        UE_LOGI("[RACK-RETURN] client drop ran=%d", ran);
        g_rack.Reset();
        g_step = 3;
        g_next = Clock::now() + std::chrono::seconds(4);
        return;
    }
    if (!ResolveRack()) return;
    void* actor = g_rack.Get();
    const auto eid = coop::element::Registry::Get().EidForActor(actor);
    if (!eid || eid == coop::element::kInvalidId || (g_step == 3 && eid == g_initialEid)) return;
    uint64_t digest = 0;
    int count = 0;
    if (!RackDigest(actor, digest, count)) return;
    if (g_step == 0) {
        if (count != FilledRows()) return;
        g_initial = digest;
        if (QuickTake()) {
            int expected = 0;
            if (!RackDigest(actor, g_initial, expected, FilledRows() - 1)) return;
            UE_LOGI("[RACK-BAG] expected after last take count=%d digest=%016llx", expected, g_initial);
        }
        g_initialEid = eid;
        g_initialKey = ue_wrap::prop::GetKeyString(actor);
        UE_LOGI("[RACK-RETURN] before eid=%u actorSave='%ls' key='%ls' digest=%016llx", eid,
                ue_wrap::prop::GetActorSaveKeyString(actor).c_str(),
                ue_wrap::prop::GetKeyString(actor).c_str(), digest);
        g_step = host ? 3 : 1;
        g_next = Clock::now() + std::chrono::seconds(host ? 11 : 3);
    } else if (g_step == 1) {
        if (QuickTake() && !Press(actor, FilledRows() - 1, player)) {
            UE_LOGW("[RACK-BAG] FAIL getDrive did not run");
            g_step = 4;
            return;
        }
        bool taken = false;
        const bool ran = BagTest()
            ? ue_wrap::engine::CallMainPlayerAddObjectToInventory(player, actor, taken)
            : ue_wrap::engine::CallMainPlayerAddObjectToFreeHotbarSlot(player, actor, {}, taken);
        UE_LOGI("[RACK-RETURN] client %s ran=%d initial=%d", BagTest() ? "bag" : "hotbar", ran, taken);
        g_step = 2;
        g_next = Clock::now() + std::chrono::seconds(3);
    } else {
        const auto key = ue_wrap::prop::GetKeyString(actor);
        const bool pass = !key.empty() && key != L"None" && key == g_initialKey &&
                          count == FilledRows() - int(QuickTake()) && digest == g_initial &&
                          (host || !BagTest() || BagCopies() == 0) &&
                          (host || !QuickTake() || PersonalDrives() == 1);
        UE_LOGI("[RACK-RETURN] %s after eid=%u key='%ls' filled=%d digest=%016llx %s",
                host ? "host" : "client", eid, key.c_str(), count, digest, pass ? "PASS" : "FAIL");
        g_step = 4;
    }
}

void ClientTick() {
    if (g_done || !coop::net_pump::IsWorldSettled() || !ResolveRack()) return;
    DC::RackRow rows[DC::kRackSlots];
    int n = 0;
    if (!DC::ReadRack(g_rack.Get(), rows, n)) return;
    int filled = 0;
    for (int i = 0; i < DC::kRackSlots; ++i)
        if (rows[i].has) ++filled;
    if (filled != FilledRows() - int(QuickTake() && !ReturnTest())) return;
    uint64_t digest = 0;
    if (!RackDigest(g_rack.Get(), digest, filled)) return;
    UE_LOGI("[RACK-BIRTH] client DONE filled=%d digest=%016llx -- PASS key='%ls' eid=%u", filled,
            static_cast<unsigned long long>(digest), ue_wrap::prop::GetKeyString(g_rack.Get()).c_str(),
            static_cast<unsigned>(coop::element::Registry::Get().EidForActor(g_rack.Get())));
    g_done = true;
}

}  // namespace

void Install(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);
}

void Tick() {
    if (!Enabled()) return;
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !DC::EnsureResolved()) return;
    if (s->role() == coop::net::Role::Host) HostTick(*s);
    else ClientTick();
    if (ReturnTest() && (g_done || (g_judged && g_held))) {
        if (RaceTest()) RaceTick(g_judged);
        else CheckReturn(g_judged);
    }
}

void OnDisconnect() {
    g_session.store(nullptr, std::memory_order_release);
    g_rack.Reset();
    g_rackEid = 0;
    g_spawnTried = false;
    g_held = false;
    g_judged = false;
    g_canonAtHold = 0;
    g_done = false;
    g_step = 0;
    g_next = {};
    g_timeout = {};
    g_initialEid = 0;
    g_initialKey.clear();
    g_race.Close();
    g_race = {};
}

}  // namespace coop::dev::rack_birth_drill
