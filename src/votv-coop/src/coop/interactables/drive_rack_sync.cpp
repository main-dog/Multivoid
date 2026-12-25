// coop/interactables/drive_rack_sync.cpp -- see coop/interactables/drive_rack_sync.h.
//
// The rack lane, split out of drive_sync. Detection is the putDriveIn and getDrive marks that
// drive_sync's bracket forwards through MarkDirtyFromVerb, plus the 1 Hz diff-gated sweep.
// Apply and prime are atomic on the game thread.

#include "coop/interactables/drive_rack_sync.h"

#include "coop/element/bind_wait.h"
#include "coop/element/intent_authority.h"
#include "coop/element/registry.h"
#include "coop/interactables/desk_snd_fx.h"   // ScopedWireApply (the shared desk wire guard)
#include "coop/interactables/drive_payload_sync.h"  // ReapTakenRow (#210)
#include "coop/interactables/signal_wire.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/props/prop_hold.h"
#include "coop/props/prop_act_request.h"
#include "coop/props/prop_drive_host.h"
#include "coop/props/prop_drive_stream.h"
#include "coop/props/prop_save_data.h"        // DeclareClassOwnedElsewhere (the rack's rows are this lane's)

#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/desk/drive_chain.h"
#include "ue_wrap/engine/engine.h"            // SpawnActor + TryGetActorLocation (set-deny refund)
#include "ue_wrap/engine/engine_mainplayer.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/world_identity.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <set>
#include <vector>

namespace coop::drive_rack_sync {
namespace {

namespace R  = ue_wrap::reflection;
namespace DC = ue_wrap::drive_chain;
namespace SD = ue_wrap::signal_dynamic;
using Clock = std::chrono::steady_clock;
using coop::element::LivePropActor;

std::atomic<coop::net::Session*> g_session{nullptr};

constexpr uint16_t kRackState = static_cast<uint16_t>(coop::net::ReliableKind::RackState);

// ---- dirty mark (set via MarkDirtyFromVerb -- relaxed, drained at Tick) ----
std::atomic<bool> g_rackDirty{false};

// ---- baselines ----
std::map<uint32_t, uint64_t> g_rackBase;    // rack eid -> arrays blob hash
std::map<uint32_t, std::vector<uint8_t>> g_rackShadow;  // rack eid -> last canonical-form blob (client op derivation)
// MTA keeps an element's state on the element (reference/mtasa-blue/Client/mods/deathmatch/logic/CClientObject.cpp);
// ours is the engine's actor, so the lane tags each shadow with the actor it was read from.
std::map<uint32_t, ue_wrap::CachedObjRef> g_rackActor;  // rack eid -> the actor its shadow was taken from
// HOST: remember non-empty racks by saveKey when they leave the world (e.g. client pockets a rack)
// so when the same key returns empty, the host restores its drives (#192).
std::map<uint32_t, std::wstring> g_rackKey;
struct GoneRack {
    std::vector<uint8_t> blob;
    Clock::time_point at{};
    ue_wrap::CachedObjRef retry;
};
std::map<std::wstring, GoneRack> g_goneRacks;
constexpr size_t kMaxGoneRacks = 64;
std::set<uint32_t> g_wrongClassSaid;  // eids a canonical named that are no rack here (said once a session)

bool g_primed = false;
bool g_wasConnected = false;
uint32_t g_worldGeneration = 0;

// ---- wire plumbing ----
uint32_t g_nextSeq = 1;
coop::blob_chunks::Assembler g_rackAsm;

// An op 3 canonical advertises the optional take handshake in a previously
// zero byte. Old readers ignore it. Never send op 4 to a host without it.
constexpr uint8_t kHostTake = 0x54;
constexpr uint8_t kRequest = 4, kPickup = 5;
struct TakeMessage {
    coop::net::RackStateHead head{};
    uint64_t rowHash = 0;
    uint32_t request = 0;
    uint32_t drive = 0;
};
static_assert(sizeof(TakeMessage) == 24);
struct Delivery {
    TakeMessage msg;
    ue_wrap::CachedObjRef drive;
    Clock::time_point until{};
};
Delivery g_deliveries[coop::net::kMaxPeers];
uint32_t g_lastRequest[coop::net::kMaxPeers]{};
uint32_t g_requestId = 0;
bool g_hostTakes = false;
TakeMessage g_pendingTake;
Clock::time_point g_takeUntil{};
constexpr auto kTakeWait = std::chrono::seconds(10);

// ---- legacy rack take deny records, correlated by CONTENT ----
// Matching a deny on its slot alone can reap a legitimate unrelated birth from the same peer.
// Drives carry no byte discriminator, so the correlation key is the ROW CONTENT HASH: the
// loser's ghost holds exactly the row the WINNING take removed, both having raced the same
// pre-race state. The host records the removed row's hash at every successful take apply, a
// deny arms {senderSlot, rowHash}, and the reap fires when the denied ghost's payload arrives
// with a matching hash. Two identical rows are indistinguishable on this old path.
struct DenyRec { uint8_t slot = 0xFF; uint64_t rowHash = 0; Clock::time_point until{}; };
DenyRec g_denies[8];
constexpr auto kDenyTtl = std::chrono::seconds(10);
// Last-removed row hash per (rackEid, idx) -- feeds the deny correlation.
struct TakenRow { uint32_t rackEid = 0; uint8_t idx = 0xFF; uint64_t rowHash = 0;
                  Clock::time_point when{}; };
TakenRow g_takenRing[8];
int g_takenNext = 0;

// ---- cadence ----
Clock::time_point g_nextSweep{};
Clock::time_point g_nextStats{};

// ---- counters (60 s line -- dead matchers visible) ----
std::atomic<uint64_t> g_cMarksRack{0};
uint64_t g_cRackOps = 0, g_cRackCanon = 0, g_cDenies = 0, g_cCanonApplied = 0;

// --------------------------------------------------------------------------
// helpers

bool IsHost() {
    auto* s = g_session.load(std::memory_order_acquire);
    return s && s->role() == coop::net::Role::Host;
}

void SnapshotRacks(std::vector<std::pair<uint32_t, void*>>& out) {
    out.clear();
    std::vector<coop::element::Registry::ActorIdPair> pairs;
    coop::element::Registry::Get().SnapshotActorsByType(coop::element::ElementType::Prop, pairs);
    for (const auto& p : pairs) {
        if (!p.actor || !R::IsLiveByIndex(p.actor, p.internalIdx)) continue;
        if (!DC::IsRackClass(R::ClassOf(p.actor))) continue;
        out.emplace_back(static_cast<uint32_t>(p.id), p.actor);
    }
}

// The rack canonical form: RackStateHead{op=3} + 16 x (u8 has + signal_wire row).
std::vector<uint8_t> RackCanonicalBlob(uint32_t rackEid, const DC::RackRow rows[DC::kRackSlots]) {
    coop::net::RackStateHead h{};
    h.rackEid = rackEid;
    h.op = 3;
    h._pad1 = kHostTake;
    std::vector<uint8_t> out(sizeof(h));
    std::memcpy(out.data(), &h, sizeof(h));
    for (int i = 0; i < DC::kRackSlots; ++i) {
        out.push_back(rows[i].has ? 1 : 0);
        std::vector<uint8_t> rb = coop::signal_wire::Serialize(rows[i].row);
        const uint16_t len = static_cast<uint16_t>(rb.size());
        out.push_back(static_cast<uint8_t>(len & 0xFF));
        out.push_back(static_cast<uint8_t>(len >> 8));
        out.insert(out.end(), rb.begin(), rb.end());
    }
    return out;
}

bool ParseRackCanonical(const std::vector<uint8_t>& blob, DC::RackRow out[DC::kRackSlots]) {
    size_t off = sizeof(coop::net::RackStateHead);
    for (int i = 0; i < DC::kRackSlots; ++i) {
        if (off + 3 > blob.size()) return false;
        out[i].has = blob[off] != 0;
        const uint16_t len = static_cast<uint16_t>(blob[off + 1] | (blob[off + 2] << 8));
        off += 3;
        if (off + len > blob.size()) return false;
        std::vector<uint8_t> rb(blob.begin() + off, blob.begin() + off + len);
        if (!coop::signal_wire::Deserialize(rb, out[i].row)) return false;
        off += len;
    }
    return true;
}

bool RackBlobHasAny(const std::vector<uint8_t>& blob) {
    DC::RackRow rows[DC::kRackSlots];
    if (!ParseRackCanonical(blob, rows)) return false;
    for (int i = 0; i < DC::kRackSlots; ++i)
        if (rows[i].has) return true;
    return false;
}

std::wstring RackKey(void* rack) {
    // prop_driveRack_C inherits Aprop_C. The unrelated actor_save_C accessor
    // returns an empty string here even when the prop has a persistent key.
    if (!ue_wrap::prop::IsDescendantOfProp(rack)) return {};
    const auto key = ue_wrap::prop::GetKey(rack);
    return key.ComparisonIndex ? R::ToString(key) : std::wstring{};
}

void SaveGoneRack(const std::wstring& key, const std::vector<uint8_t>& blob) {
    if (key.empty()) return;
    if (!RackBlobHasAny(blob)) {
        g_goneRacks.erase(key);
        return;
    }
    if (g_goneRacks.size() >= kMaxGoneRacks && !g_goneRacks.count(key)) {
        auto oldest = g_goneRacks.begin();
        for (auto it = g_goneRacks.begin(); it != g_goneRacks.end(); ++it)
            if (it->second.at < oldest->second.at) oldest = it;
        g_goneRacks.erase(oldest);
    }
    g_goneRacks[key] = GoneRack{blob, Clock::now(), {}};
    UE_LOGI("drive_rack: HOST saved departed rack key='%ls' contents for inventory return (#192)", key.c_str());
}

void RecordDeny(uint8_t slot, uint64_t rowHash) {
    if (!rowHash) return;  // no correlation possible -> never arm a blind reap
    const auto now = Clock::now();
    for (auto& d : g_denies) {
        if (d.slot == 0xFF || now >= d.until) { d = {slot, rowHash, now + kDenyTtl}; return; }
    }
    g_denies[0] = {slot, rowHash, now + kDenyTtl};
}

// --------------------------------------------------------------------------
// the rack lane

bool HostBroadcastRackCanonical(uint32_t rackEid, void* rack, int toSlot /* -1 = all */) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->connected()) return false;
    DC::RackRow rows[DC::kRackSlots];
    int n = 0;
    if (!DC::ReadRack(rack, rows, n)) return false;
    std::vector<uint8_t> blob = RackCanonicalBlob(rackEid, rows);
    const uint32_t seq = g_nextSeq++;
    const bool sent = toSlot < 0
        ? coop::blob_chunks::SendBlob(s, coop::net::ReliableKind::RackState, seq, blob)
        : coop::blob_chunks::SendBlobToSlot(s, toSlot, coop::net::ReliableKind::RackState, seq, blob);
    // Only a send to every peer moves the shared view; a joiner's seed answers one.
    if (toSlot < 0) {
        g_rackBase[rackEid] = coop::blob_chunks::Fnv64(blob);
        g_rackShadow[rackEid] = std::move(blob);
        g_rackActor[rackEid].Set(rack);
    }
    ++g_cRackCanon;
    return sent;
}

bool SendTake(coop::net::Session* s, uint8_t slot, const TakeMessage& msg) {
    std::vector<uint8_t> bytes(sizeof(msg));
    std::memcpy(bytes.data(), &msg, sizeof(msg));
    return coop::blob_chunks::SendBlobToSlot(s, slot, coop::net::ReliableKind::RackState, g_nextSeq++, bytes);
}

uint64_t RowHash(const SD::Row& row) {
    return coop::blob_chunks::Fnv64(coop::signal_wire::Serialize(row));
}

// The host moves a row to one real world drive before its author can pick it
// up. A full hotbar, lost peer or failed reply leaves that drive in the world.
// No speculative copy lives in the loser's hand, even for an empty drive.
void HostRequest(coop::net::Session* s, uint8_t slot, TakeMessage msg) {
    auto& h = msg.head;
    if (slot == 0 || slot >= coop::net::kMaxPeers || h.idx >= DC::kRackSlots || !msg.request ||
        msg.drive || !s->IsSlotWorldReady(slot) || msg.request <= g_lastRequest[slot]) return;
    g_lastRequest[slot] = msg.request;
    auto deny = [&] {
        h.op = 2;
        h._pad0 = kRequest;
        SendTake(s, slot, msg);
        ++g_cDenies;
        UE_LOGI("drive_rack: denied request %u slot=%u rack=%u idx=%u", msg.request, slot, h.rackEid, h.idx);
    };
    auto& delivery = g_deliveries[slot];
    if (delivery.msg.request || coop::prop_hold::HoldsReservation(slot)) return deny();
    void* rack = LivePropActor(h.rackEid);
    if (!rack || !DC::IsRackClass(R::ClassOf(rack)) ||
        coop::prop_hold::HeldByOther(rack, slot) ||
        !coop::element::IntentTarget::ForClientIntent(*s, slot, 200.f).Authorize(rack)) return deny();

    DC::RackRow rows[DC::kRackSlots]{};
    int n = 0;
    if (!DC::ReadRack(rack, rows, n) || n != DC::kRackSlots) return deny();
    const auto& expected = rows[h.idx];
    if (!expected.has || RowHash(expected.row) != msg.rowHash) {
        deny();
        HostBroadcastRackCanonical(h.rackEid, rack, slot);
        return;
    }
    auto* peer = coop::players::Registry::Get().Puppet(slot);
    ue_wrap::FVector pos{};
    if (!peer || !peer->TryGetLocation(pos)) return deny();
    pos.Z += 40.f;
    coop::desk_snd_fx::ScopedWireApply guard;
    void* drive = ue_wrap::engine::SpawnActor(DC::DriveClass(), pos);
    if (!drive) return deny();
    SD::Row check;
    if (!DC::WriteDriveRow(drive, expected.row) || !DC::ReadDriveRow(drive, check) ||
        RowHash(check) != msg.rowHash || !DC::WriteRackRow(rack, h.idx, {})) {
        ue_wrap::engine::DestroyActor(drive);
        return deny();
    }
    DC::CallDriveUpd(drive);
    DC::CallRackGen(rack);
    // A legacy client may still send an optimistic take against this row.
    g_takenRing[g_takenNext] = {h.rackEid, h.idx, msg.rowHash, Clock::now()};
    g_takenNext = (g_takenNext + 1) % 8;
    h.op = kPickup;
    delivery.msg = msg;
    delivery.drive.Set(drive);
    delivery.until = Clock::now() + kTakeWait;
    HostBroadcastRackCanonical(h.rackEid, rack, -1);
    UE_LOGI("drive_rack: moved rack=%u idx=%u into drive for slot=%u request=%u",
            h.rackEid, h.idx, slot, msg.request);
}

void PollTakes(coop::net::Session* session) {
    const auto now = Clock::now();
    if (IsHost()) {
        for (uint8_t i = 1; i < coop::net::kMaxPeers; ++i) {
            auto& delivery = g_deliveries[i];
            if (!delivery.msg.request) continue;
            void* drive = delivery.drive.Get();
            if (!drive || now >= delivery.until) {
                delivery = {};
                continue;
            }
            const auto eid = coop::element::Registry::Get().EidForActor(drive);
            if (!eid || eid == coop::element::kInvalidId) continue;
            // A new mirror can simulate before the first movement packet
            // parks it. Send pickup after the reliable end of the host's
            // birth stream so that the body stays usable at grant time.
            if (coop::prop_drive_host::ContextOf(drive, eid).open) continue;
            delivery.msg.drive = eid;
            if (SendTake(session, i, delivery.msg)) delivery = {};
        }
        return;
    }
    if (!g_pendingTake.request) return;
    if (now >= g_takeUntil) {
        UE_LOGW("drive_rack: pickup timed out for request=%u", g_pendingTake.request);
        g_pendingTake = {};
        return;
    }
    const uint32_t eid = g_pendingTake.drive;
    if (!eid) return;
    void* actor = LivePropActor(eid);
    void* me = coop::players::Registry::Get().Local();
    SD::Row row;
    // The mirror is initially parked. The stock hotbar verb rejects a body
    // without physics, even if the host has already granted the pickup.
    if (!me || !actor || !DC::IsDriveClass(R::ClassOf(actor)) ||
        coop::prop_act_request::HasPendingRequest() ||
        coop::prop_drive_stream::IsParked(actor) ||
        !ue_wrap::engine::IsActorRootSimulatingPhysics(actor) ||
        !DC::ReadDriveRow(actor, row) || RowHash(row) != g_pendingTake.rowHash) return;
    // The reply, actor birth and data travel independently. Once all three
    // match, the normal prop_act grant/commit owns pickup and replication.
    g_pendingTake = {};
    bool collected = false;
    const bool ran = ue_wrap::engine::CallMainPlayerAddObjectToFreeHotbarSlot(me, actor, {}, collected);
    UE_LOGI("drive_rack: pickup drive eid=%u called=%d initial=%d", eid, ran, collected);
}

void ClearTakes() {
    g_hostTakes = false;
    g_pendingTake = {};
    for (auto& delivery : g_deliveries) delivery = {};
}

void ClientSendRackOp(uint32_t rackEid, uint8_t op, uint8_t idx, const SD::Row* row) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->connected()) return;
    coop::net::RackStateHead h{};
    h.rackEid = rackEid;
    h.op = op;
    h.idx = idx;
    std::vector<uint8_t> blob(sizeof(h));
    std::memcpy(blob.data(), &h, sizeof(h));
    if (row) {
        std::vector<uint8_t> rb = coop::signal_wire::Serialize(*row);
        blob.insert(blob.end(), rb.begin(), rb.end());
    }
    coop::blob_chunks::SendBlobToSlot(s, 0, coop::net::ReliableKind::RackState, g_nextSeq++, blob);
    ++g_cRackOps;
}

// Only an empty replacement may inherit rows. If a write fails, retry the same
// actor without publishing a partial rack or overwriting a conflicting row.
bool RestoreRack(void* rack, const std::wstring& key, DC::RackRow* rows) {
    auto it = g_goneRacks.find(key);
    if (it == g_goneRacks.end()) return true;
    DC::RackRow saved[DC::kRackSlots]{};
    if (!ParseRackCanonical(it->second.blob, saved)) return false;
    const bool retry = it->second.retry.Is(rack);
    for (int i = 0; i < DC::kRackSlots; ++i) {
        if (!rows[i].has) continue;
        if (!retry || !saved[i].has ||
            coop::signal_wire::Serialize(rows[i].row) != coop::signal_wire::Serialize(saved[i].row)) {
            g_goneRacks.erase(it);
            return true;
        }
    }
    it->second.retry.Set(rack);
    coop::desk_snd_fx::ScopedWireApply guard;
    for (int i = 0; i < DC::kRackSlots; ++i)
        if (saved[i].has && !rows[i].has && !DC::WriteRackRow(rack, i, saved[i])) return false;
    int n = 0;
    if (!DC::ReadRack(rack, rows, n) || n != DC::kRackSlots) return false;
    for (int i = 0; i < DC::kRackSlots; ++i)
        if (rows[i].has != saved[i].has || (saved[i].has &&
            coop::signal_wire::Serialize(rows[i].row) != coop::signal_wire::Serialize(saved[i].row))) return false;
    DC::CallRackGen(rack);
    g_goneRacks.erase(it);
    UE_LOGI("drive_rack: HOST restored pocketed rack key='%ls' (#192)", key.c_str());
    return true;
}

void RetireRack(uint32_t eid) {
    const auto key = g_rackKey.find(eid);
    const auto shadow = g_rackShadow.find(eid);
    if (key != g_rackKey.end() && shadow != g_rackShadow.end())
        SaveGoneRack(key->second, shadow->second);
    g_rackKey.erase(eid);
    g_rackBase.erase(eid);
    g_rackShadow.erase(eid);
}

// Derive index ops from the shadow (client) or broadcast canonical (host).
void SweepRacks(bool announce) {
    std::vector<std::pair<uint32_t, void*>> racks;
    SnapshotRacks(racks);
    const bool host = IsHost();
    if (host) {
        std::set<uint32_t> liveIds;
        for (const auto& [eid, rack] : racks) liveIds.insert(eid);
        for (auto it = g_rackActor.begin(); it != g_rackActor.end();) {
            const uint32_t eid = it->first;
            if (!liveIds.count(eid) || !it->second.Alive()) {
                RetireRack(eid);
                it = g_rackActor.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const auto& [eid, rack] : racks) {
        DC::RackRow rows[DC::kRackSlots];
        int n = 0;
        if (!DC::ReadRack(rack, rows, n) || n != DC::kRackSlots) continue;
        if (host) {
            const auto key = RackKey(rack);
            if (!key.empty()) {
                if (!RestoreRack(rack, key, rows)) continue;
                g_rackKey[eid] = key;
            }
        }
        std::vector<uint8_t> blob = RackCanonicalBlob(eid, rows);
        uint64_t h = coop::blob_chunks::Fnv64(blob);
        auto it = g_rackBase.find(eid);
        const auto act = g_rackActor.find(eid);
        const bool sameActor = act != g_rackActor.end() && act->second.Is(rack);
        if (it != g_rackBase.end() && sameActor && it->second == h) continue;
        if (!announce || it == g_rackBase.end() || !sameActor) {  // first sight of this actor
            g_rackBase[eid] = h;
            g_rackShadow[eid] = std::move(blob);
            if (announce && host) {
                // A rack born holding rows reaches the clients here, not through a record. MTA pushes an element's
                // state at its creation (reference/mtasa-blue/Server/mods/deathmatch/logic/
                // CStaticFunctionDefinitions.cpp); a rack's birth is the game's own, so the sweep finds it.
                const bool sent = HostBroadcastRackCanonical(eid, rack, -1);
                UE_LOGI("drive_rack: host rack eid=%u first seen mid-session -- canonical %s", eid,
                        sent ? "sent" : "not sent (no peer accepted it; a joiner gets it in its connect seed)");
            }
            g_rackActor[eid].Set(rack);
            continue;
        }
        if (host) {
            // Record organically-removed rows into the taken ring too (the
            // host's own player winning a take race must arm the same
            // content correlation as a client-op take).
            DC::RackRow prev[DC::kRackSlots];
            auto sh = g_rackShadow.find(eid);
            if (sh != g_rackShadow.end() && ParseRackCanonical(sh->second, prev)) {
                for (int i = 0; i < DC::kRackSlots; ++i) {
                    if (prev[i].has && !rows[i].has) {
                        g_takenRing[g_takenNext] = {eid, static_cast<uint8_t>(i),
                            coop::blob_chunks::Fnv64(coop::signal_wire::Serialize(prev[i].row)),
                            Clock::now()};
                        g_takenNext = (g_takenNext + 1) % 8;
                    }
                }
            }
            g_rackBase[eid] = h;
            g_rackShadow[eid] = blob;
            g_rackActor[eid].Set(rack);
            HostBroadcastRackCanonical(eid, rack, -1);
            UE_LOGI("drive_rack: host rack eid=%u organic change -- canonical broadcast", eid);
        } else {
            // Client: derive ops vs the shadow, send to host, keep the shadow
            // at the SENT state (the canonical will confirm / correct).
            DC::RackRow prev[DC::kRackSlots];
            bool havePrev = false;
            auto sh = g_rackShadow.find(eid);
            if (sh != g_rackShadow.end()) havePrev = ParseRackCanonical(sh->second, prev);
            for (int i = 0; i < DC::kRackSlots; ++i) {
                const bool was = havePrev && prev[i].has;
                if (was && !rows[i].has) {
                    // Remember the removed row's hash (the deny content match).
                    g_takenRing[g_takenNext] = {eid, static_cast<uint8_t>(i),
                        coop::blob_chunks::Fnv64(coop::signal_wire::Serialize(prev[i].row)),
                        Clock::now()};
                    g_takenNext = (g_takenNext + 1) % 8;
                    ClientSendRackOp(eid, 1, static_cast<uint8_t>(i), nullptr);
                    UE_LOGI("drive_rack: rack eid=%u take idx=%d -> host", eid, i);
                } else if (rows[i].has && (!was ||
                           coop::blob_chunks::Fnv64(coop::signal_wire::Serialize(prev[i].row)) !=
                           coop::blob_chunks::Fnv64(coop::signal_wire::Serialize(rows[i].row)))) {
                    ClientSendRackOp(eid, 0, static_cast<uint8_t>(i), &rows[i].row);
                    UE_LOGI("drive_rack: rack eid=%u set idx=%d -> host", eid, i);
                }
            }
            g_rackBase[eid] = h;
            g_rackShadow[eid] = std::move(blob);
            g_rackActor[eid].Set(rack);
        }
    }
}

void HostApplyRackOp(const coop::net::RackStateHead& h, const std::vector<uint8_t>& blob,
                     uint8_t senderSlot) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s) return;
    void* rack = LivePropActor(h.rackEid);
    if (!rack || !DC::IsRackClass(R::ClassOf(rack))) return;
    DC::RackRow rows[DC::kRackSlots];
    int n = 0;
    if (!DC::ReadRack(rack, rows, n) || n != DC::kRackSlots || h.idx >= DC::kRackSlots) return;

    auto deny = [&](uint8_t origOp) {
        coop::net::RackStateHead d{};
        d.rackEid = h.rackEid;
        d.op = 2;
        d.idx = h.idx;
        d._pad0 = origOp;
        std::vector<uint8_t> db(sizeof(d));
        std::memcpy(db.data(), &d, sizeof(d));
        if (senderSlot != 0 && senderSlot < coop::net::kMaxPeers)
            coop::blob_chunks::SendBlobToSlot(s, senderSlot,
                coop::net::ReliableKind::RackState, g_nextSeq++, db);
        ++g_cDenies;
    };

    if (h.op == 0) {  // set{idx, row}
        SD::Row row;
        std::vector<uint8_t> rb(blob.begin() + sizeof(h), blob.end());
        if (!coop::signal_wire::Deserialize(rb, row)) return;
        if (rows[h.idx].has) {
            // Raced: the slot filled first. Deny + REFUND: the presser's drive
            // actor is already destroyed on its side; the host rematerializes
            // it at the rack (host-authored spawn -> the watcher fans it; the
            // row goes at the drive's enrolment, drive_payload_sync).
            deny(0);
            // The refund spawns above the rack; a rack that cannot be read places nothing.
            ue_wrap::FVector loc{};
            const bool rackRead = ue_wrap::engine::TryGetActorLocation(rack, loc);
            void* refunded = rackRead ? ue_wrap::engine::SpawnActor(DC::DriveClass(), {loc.X, loc.Y, loc.Z + 120.f})
                                      : nullptr;
            if (refunded) {
                coop::desk_snd_fx::ScopedWireApply guard;
                DC::WriteDriveRow(refunded, row);
                DC::CallDriveUpd(refunded);
            }
            UE_LOGW("drive_rack: rack eid=%u set idx=%u from slot %u RACED -- denied + refund %s",
                    h.rackEid, h.idx, senderSlot,
                    refunded ? "spawned" : (rackRead ? "SPAWN FAILED" : "LOST (the rack's location unread)"));
            return;
        }
        DC::RackRow in;
        in.has = true;
        in.row = row;
        {
            coop::desk_snd_fx::ScopedWireApply guard;
            if (!DC::WriteRackRow(rack, h.idx, in)) return;
            DC::CallRackGen(rack);
        }
        HostBroadcastRackCanonical(h.rackEid, rack, -1);
        UE_LOGI("drive_rack: host applied rack set eid=%u idx=%u from slot %u",
                h.rackEid, h.idx, senderSlot);
    } else if (h.op == 1) {  // take{idx}
        if (!rows[h.idx].has) {
            deny(1);
            // Arm the CONTENT-correlated reap: the loser's ghost carries the
            // row the winning take removed at this (rackEid, idx).
            uint64_t rowHash = 0;
            const auto now = Clock::now();
            for (int i = 1; i <= 8; ++i) {
                const auto& t = g_takenRing[(g_takenNext + 8 - i) % 8];
                if (t.rackEid == h.rackEid && t.idx == h.idx &&
                    now - t.when < kDenyTtl) { rowHash = t.rowHash; break; }
            }
            RecordDeny(senderSlot, rowHash);
            const bool reaped = rowHash && coop::drive_payload_sync::ReapTakenRow(senderSlot, rowHash) &&
                                TryConsumeDenyReap(senderSlot, rowHash);
            UE_LOGW("drive_rack: rack eid=%u take idx=%u from slot %u RACED -- denied%s",
                    h.rackEid, h.idx, senderSlot,
                    reaped ? " + its drive reaped" : (rowHash ? " + content-reap armed" : " (no row hash -- no reap)"));
            return;
        }
        // Record the removed row's hash BEFORE clearing (the deny correlation).
        g_takenRing[g_takenNext] = {h.rackEid, h.idx,
            coop::blob_chunks::Fnv64(coop::signal_wire::Serialize(rows[h.idx].row)),
            Clock::now()};
        g_takenNext = (g_takenNext + 1) % 8;
        DC::RackRow in;  // has=false, empty row
        {
            coop::desk_snd_fx::ScopedWireApply guard;
            if (!DC::WriteRackRow(rack, h.idx, in)) return;
            DC::CallRackGen(rack);
        }
        HostBroadcastRackCanonical(h.rackEid, rack, -1);
        UE_LOGI("drive_rack: host applied rack take eid=%u idx=%u from slot %u",
                h.rackEid, h.idx, senderSlot);
    }
}

// A canonical held in bind_wait runs again once its rack is bound: the whole of ClientApplyRackBlob.
void ReplayRack(const uint8_t* bytes, size_t n, int senderSlot);

void ClientApplyRackBlob(const coop::net::RackStateHead& h, const std::vector<uint8_t>& blob, uint8_t senderSlot) {
    if (h.op == 2) {  // deny: host authoritatively reaps the loser's ghost by its row (#210)
        UE_LOGW("drive_rack: rack op=%u idx=%u DENIED by host -- its drive is the host's to reap by its row",
                h._pad0, h.idx);
        return;
    }
    if (h.op != 3) return;
    g_hostTakes = h._pad1 == kHostTake;
    void* rack = LivePropActor(h.rackEid);
    if (!rack) {
        // Held for the rack's bind, the newest canonical winning (a canonical is an absolute state). MTA drops
        // an RPC whose element is not there yet (reference/mtasa-blue/Client/mods/deathmatch/logic/rpc/
        // CRPCFunctions.cpp), which its one ordered stream makes safe; a canonical here can still reach a rack
        // whose spawn has not bound. Not deferred: no bind is coming for this eid, so nothing waits.
        if (!coop::element::bind_wait::Hold(h.rackEid, kRackState, senderSlot, &ReplayRack, blob.data(), blob.size(),
                                            /*coalesce=*/true))
            coop::element::bind_wait::NoteNeverBound(kRackState, h.rackEid);
        return;
    }
    if (!DC::IsRackClass(R::ClassOf(rack))) {
        // A live actor of another class: an identity defect to see, not a wait.
        if (g_wrongClassSaid.insert(h.rackEid).second)
            UE_LOGW("drive_rack: a canonical for eid=%u names a live actor that is not a prop_driveRack_C -- dropped",
                    h.rackEid);
        return;
    }
    // Drain before adopt: push any local pending diff as ops FIRST.
    SweepRacks(/*announce*/true);
    DC::RackRow rows[DC::kRackSlots];
    if (!ParseRackCanonical(blob, rows)) {
        UE_LOGW("drive_rack: rack canonical eid=%u malformed -- dropped", h.rackEid);
        return;
    }
    {
        coop::desk_snd_fx::ScopedWireApply guard;
        for (int i = 0; i < DC::kRackSlots; ++i) DC::WriteRackRow(rack, i, rows[i]);
        DC::CallRackGen(rack);
    }
    DC::RackRow now[DC::kRackSlots];
    int n = 0;
    if (DC::ReadRack(rack, now, n)) {
        std::vector<uint8_t> nb = RackCanonicalBlob(h.rackEid, now);
        g_rackBase[h.rackEid] = coop::blob_chunks::Fnv64(nb);
        g_rackShadow[h.rackEid] = std::move(nb);
        g_rackActor[h.rackEid].Set(rack);
    }
    ++g_cCanonApplied;
    UE_LOGI("drive_rack: rack canonical adopted eid=%u", h.rackEid);
}

void ReplayRack(const uint8_t* bytes, size_t n, int senderSlot) {
    coop::net::RackStateHead h{};
    if (n < sizeof h) return;
    std::memcpy(&h, bytes, sizeof h);
    ClientApplyRackBlob(h, std::vector<uint8_t>(bytes, bytes + n), static_cast<uint8_t>(senderSlot));
}

void PrimeRacks() {
    g_rackKey.clear();
    g_rackBase.clear();
    g_rackShadow.clear();
    g_rackActor.clear();
    SweepRacks(/*announce*/false);
}

}  // namespace

// --------------------------------------------------------------------------

void Install(coop::net::Session* session) {
    // This lane owns prop_driveRack's rows by canonical; the save-record lane's loadData must not
    // rewrite them from a second address space (a reset there reads as the player taking every
    // drive). Idempotent -- only a NEW claim does any work -- so a per-tick call is safe.
    coop::prop_save_data::DeclareClassOwnedElsewhere(L"prop_driveRack_C");
    g_session.store(session, std::memory_order_release);
    // Verb matchers live in drive_sync (one-callback-per-verb-name; putDriveIn
    // is shared slot/rack ctx) -- it forwards rack marks via MarkDirtyFromVerb.
}

void BeforePickupDestroy(uint32_t eid, void* actor) {
    if (!IsHost() || !actor || !DC::IsRackClass(R::ClassOf(actor))) return;
    const auto key = RackKey(actor);
    DC::RackRow rows[DC::kRackSlots]{};
    int n = 0;
    if (key.empty() || !DC::ReadRack(actor, rows, n) || n != DC::kRackSlots) return;
    // A take/insert can occur after the last sweep. Refresh the shadow now.
    // Only a confirmed disappearance makes it restorable.
    g_rackKey[eid] = key;
    g_rackActor[eid].Set(actor);
    g_rackShadow[eid] = RackCanonicalBlob(eid, rows);
    g_rackDirty.store(true, std::memory_order_relaxed);
}

void AfterPickupDestroy(uint32_t eid) {
    if (g_rackActor.erase(eid)) RetireRack(eid);
}

void OnHostPlacement(void* actor) {
    if (!actor || !IsHost() || !DC::IsRackClass(R::ClassOf(actor))) return;
    g_rackDirty.store(true, std::memory_order_relaxed);
    if (g_worldGeneration != ue_wrap::world_identity::Generation()) return;
    const auto key = RackKey(actor);
    if (key.empty() || !g_goneRacks.count(key)) return;
    DC::RackRow rows[DC::kRackSlots]{};
    int n = 0;
    if (DC::ReadRack(actor, rows, n) && n == DC::kRackSlots && RestoreRack(actor, key, rows)) return;
    UE_LOGW("drive_rack: incomplete placement for key='%ls', retrying in sweep", key.c_str());
}

void Tick() {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s) return;
    if (!DC::EnsureResolved()) return;

    const auto generation = ue_wrap::world_identity::Generation();
    if (generation != g_worldGeneration) {
        const auto previous = g_worldGeneration;
        const auto cached = g_goneRacks.size();
        g_worldGeneration = generation;
        ClearTakes();
        for (auto& d : g_denies) d = {};
        for (auto& t : g_takenRing) t = {};
        if (previous) g_rackAsm.Clear();
        g_goneRacks.clear();
        UE_LOGI("drive_rack: world %u -> %u, cached racks %zu -> %zu",
                previous, generation, cached, g_goneRacks.size());
        g_primed = false;
    }
    // Connect seed: (re-)prime silently at the connected rising edge so the
    // state AT connect is the ground truth (no pre-connect edge storms).
    const bool conn = s->connected();
    if (!g_primed || (conn && !g_wasConnected)) {
        PrimeRacks();
        g_primed = true;
        UE_LOGI("drive_rack: baselines primed (%s)", conn ? "connect seed" : "boot");
    }
    g_wasConnected = conn;
    if (!conn) return;

    PollTakes(s);
    // Barrier drain: verb dirty-mark -> immediate diff-gated processing.
    if (g_rackDirty.exchange(false, std::memory_order_relaxed))
        SweepRacks(/*announce*/true);

    const auto now = Clock::now();
    if (now >= g_nextSweep) {  // 1 Hz safety sweep (matcher gaps)
        g_nextSweep = now + std::chrono::seconds(1);
        SweepRacks(/*announce*/true);
        g_rackAsm.Sweep(now, std::chrono::seconds(20));
    }

    if (now >= g_nextStats) {
        g_nextStats = now + std::chrono::seconds(60);
        UE_LOGI("drive_rack: 60s marks=%llu | ops=%llu canon=%llu applied=%llu | denies=%llu",
                (unsigned long long)g_cMarksRack.load(std::memory_order_relaxed),
                (unsigned long long)g_cRackOps, (unsigned long long)g_cRackCanon,
                (unsigned long long)g_cCanonApplied, (unsigned long long)g_cDenies);
    }
}

void OnRackStateChunk(const coop::net::BlobChunkPayload& p, uint8_t senderSlot) {
    std::vector<uint8_t> blob;
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || senderSlot >= coop::net::kMaxPeers || IsHost() == (senderSlot == 0)) return;
    if (!g_rackAsm.OnChunk(p, senderSlot, blob)) return;
    if (!DC::EnsureResolved()) return;
    coop::net::RackStateHead h{};
    if (blob.size() < sizeof(h)) return;
    std::memcpy(&h, blob.data(), sizeof(h));
    if (h.op == kRequest || h.op == kPickup || (h.op == 2 && h._pad0 == kRequest)) {
        if (blob.size() != sizeof(TakeMessage)) return;
        TakeMessage msg;
        std::memcpy(&msg, blob.data(), sizeof(msg));
        if (IsHost()) {
            if (h.op == kRequest) HostRequest(s, senderSlot, msg);
        } else if (g_pendingTake.request && msg.request == g_pendingTake.request &&
                   h.rackEid == g_pendingTake.head.rackEid && h.idx == g_pendingTake.head.idx &&
                   msg.rowHash == g_pendingTake.rowHash) {
            if (h.op == 2) {
                UE_LOGI("drive_rack: host denied request=%u, item unchanged", msg.request);
                g_pendingTake = {};
            } else if (h.op == kPickup && msg.drive && !g_pendingTake.drive) {
                g_pendingTake.drive = msg.drive;
            }
        }
        return;
    }
    if (IsHost()) {
        if (h.op == 0 || h.op == 1) HostApplyRackOp(h, blob, senderSlot);
        // ops 2/3 never legitimately arrive at the host
    } else {
        ClientApplyRackBlob(h, blob, senderSlot);
    }
}

void QueueConnectBroadcastForSlot(int peerSlot) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || s->role() != coop::net::Role::Host) return;
    if (!DC::EnsureResolved()) return;
    std::vector<std::pair<uint32_t, void*>> racks;
    SnapshotRacks(racks);
    for (const auto& [eid, rack] : racks)
        HostBroadcastRackCanonical(eid, rack, peerSlot);
    UE_LOGI("drive_rack: connect seed -> joiner slot %d (%zu racks)", peerSlot, racks.size());
}

bool RequestTake(void* rack, void* component) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->connected() || IsHost() || !g_hostTakes) return false;
    const auto eid = coop::element::Registry::Get().EidForActor(rack);
    if (!eid || eid == coop::element::kInvalidId) return false;
    if (!component || g_pendingTake.request) return true;
    int idx = 0;
    while (idx < DC::kRackSlots && DC::RackSlot(rack, idx) != component) ++idx;
    if (idx == DC::kRackSlots) return true;
    DC::RackRow rows[DC::kRackSlots]{};
    int n = 0;
    if (!DC::ReadRack(rack, rows, n) || n != DC::kRackSlots) return true;
    if (!rows[idx].has) return false;  // let the game show "Empty slot"
    TakeMessage msg;
    msg.head.rackEid = eid;
    msg.head.idx = static_cast<uint8_t>(idx);
    msg.head.op = kRequest;
    msg.rowHash = RowHash(rows[idx].row);
    msg.request = ++g_requestId;
    if (SendTake(s, 0, msg)) {
        g_pendingTake = msg;
        g_takeUntil = Clock::now() + kTakeWait;
        ++g_cRackOps;
        UE_LOGI("drive_rack: requested rack=%u idx=%d id=%u", eid, idx, msg.request);
    } else {
        UE_LOGW("drive_rack: request for rack=%u idx=%d was not sent", eid, idx);
    }
    return true;
}

void OnPeerLeft(uint8_t slot) {
    if (slot >= coop::net::kMaxPeers) return;
    g_rackAsm.ClearSlot(slot);
    g_deliveries[slot] = {};
    g_lastRequest[slot] = 0;
    for (auto& d : g_denies) if (d.slot == slot) d = {};
}

void MarkDirtyFromVerb() {
    g_rackDirty.store(true, std::memory_order_relaxed);
    g_cMarksRack.fetch_add(1, std::memory_order_relaxed);
}

bool TryConsumeDenyReap(uint8_t senderSlot, uint64_t rowHash) {
    const auto now = Clock::now();
    for (auto& d : g_denies) {
        if (d.slot == senderSlot && d.rowHash == rowHash && now < d.until) {
            d = DenyRec{};
            return true;
        }
    }
    return false;
}

bool HostSeesRack(uint32_t rackEid) {
    return g_rackBase.count(rackEid) != 0;
}

uint64_t HostCanonicalsSent() {
    return g_cRackCanon;
}

void OnDisconnect() {
    ClearTakes();
    for (auto& last : g_lastRequest) last = 0;
    g_wrongClassSaid.clear();
    g_rackDirty.store(false, std::memory_order_relaxed);
    g_rackBase.clear();
    g_rackShadow.clear();
    g_rackActor.clear();
    g_rackKey.clear();
    g_goneRacks.clear();
    g_rackAsm.Clear();
    for (auto& d : g_denies) d = DenyRec{};
    for (auto& t : g_takenRing) t = TakenRow{};
    g_takenNext = 0;
    g_primed = false;
    g_wasConnected = false;
    g_session.store(nullptr, std::memory_order_release);
    UE_LOGI("drive_rack: teardown (baselines/shadow/deny+taken rings cleared)");
}

}  // namespace coop::drive_rack_sync
