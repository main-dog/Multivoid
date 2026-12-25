// coop/dev/b023_drill.cpp -- see coop/dev/b023_drill.h.

#include "coop/dev/b023_drill.h"

#include "coop/config/config.h"
#include "coop/dev/container_pick.h"
#include "coop/dev/drill_chat.h"
#include "coop/dev/drill_hand.h"
#include "coop/dev/drill_props.h"
#include "coop/element/registry.h"
#include "coop/interactables/drone_cargo_sync.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/props/container_contents_sync.h"
#include "coop/props/container_slice_wire.h"
#include "coop/session/join_progress.h"
#include "coop/session/net_pump.h"

#include "ue_wrap/actors/container_inventory.h"
#include "ue_wrap/actors/floppy_disc.h"
#include "ue_wrap/actors/inventory_item.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/actors/prop_use.h"
#include "ue_wrap/actors/save_record.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/types.h"
#include "ue_wrap/devices/drone.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_mainplayer.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace coop::dev::b023_drill {
namespace {

namespace CC  = coop::props::container_contents_sync;
namespace CI  = ue_wrap::container_inventory;
namespace CP  = coop::dev::container_pick;
namespace CW  = coop::props::container_slice_wire;
namespace DC  = coop::dev::drill_chat;
namespace DH  = coop::dev::drill_hand;
namespace DP  = coop::dev::drill_props;
namespace DRN = ue_wrap::drone;
namespace E   = ue_wrap::engine;
namespace EL  = coop::element;
namespace FD  = ue_wrap::floppy_disc;
namespace II  = ue_wrap::inventory_item;
namespace PU  = ue_wrap::prop_use;
namespace R   = ue_wrap::reflection;
namespace SR  = ue_wrap::save_record;

constexpr const char* kBoxPrefix    = "b023 box ";     // eid count hash
constexpr const char* kDronePrefix  = "b023 drone ";   // count hash
constexpr const char* kSackPrefix   = "b023 sack ";    // eid
constexpr const char* kSyncedLine   = "b023 synced";
constexpr const char* kPutDoneLine  = "b023 putdone";
constexpr size_t      kBoxLineCount  = 72;             // 72 * ~110 B = ~8 KB/zip; 9 zips = ~72 KB
constexpr size_t      kBigLineCount  = 640;            // 640 * ~110 B = ~70 KB/zip (past old 64 KB cap)
constexpr int         kBoxSeedCount  = 9;
constexpr float       kMinBoxVolume  = 200.f;

void* ResolvePropClass(const wchar_t* cls) {
    if (void* c = R::FindClass(cls)) return c;
    std::wstring leaf(cls);
    if (leaf.size() > 2 && leaf.compare(leaf.size() - 2, 2, L"_C") == 0) {
        leaf.resize(leaf.size() - 2);
    }
    const std::wstring path = L"/Game/objects/" + leaf + L"." + leaf + L"_C";
    return ue_wrap::asset_load::LoadObjectByPath(path.c_str());
}

bool SkipUnsuitableBox(void* actor) {
    if (CP::SkipLocked(actor)) return true;
    CI::PutTerms terms{};
    if (!CI::ReadPutTerms(actor, terms)) return true;
    if (terms.ownerIsMailbox) return true;
    if (!terms.infinite && terms.maxVolume < kMinBoxVolume) return true;
    return false;
}

FD::DiscContent MakeDiscContent(int32_t readWrites, size_t lineCount, const char* tag) {
    FD::DiscContent c;
    c.readWrites = readWrites;
    c.data.reserve(lineCount);
    for (size_t i = 0; i < lineCount; ++i) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "%s_%04zu_0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                      tag, i);
        std::wstring line;
        for (const char* p = buf; *p; ++p) line.push_back(static_cast<wchar_t>(*p));
        c.data.push_back(std::move(line));
    }
    return c;
}

bool Enabled() {
    static const bool on = coop::config::ReadEnv("VOTVCOOP_B023_DRILL") == "1";
    return on;
}

bool RejoinOnly() {
    static const bool on = coop::config::ReadEnv("VOTVCOOP_B023_REJOIN") == "1";
    return on;
}

uint64_t NowMs() { return ::GetTickCount64(); }

int NonEmpty(const std::vector<II::Item>& recs) {
    int n = 0;
    for (const auto& r : recs)
        if (!II::IsEmpty(r)) ++n;
    return n;
}

std::string Hex64(uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

uint64_t ParseHex64(const std::string& s) {
    return std::strtoull(s.c_str(), nullptr, 16);
}

// ---- HOST ----
enum class HPh { Wait, CdoAndSeed, WaitSackEid, WaitSynced, DropZip, Watch, Done };
HPh g_hp = HPh::Wait;
uint64_t g_hAt = 0;
uint32_t g_boxEid = 0;
uint32_t g_sackEid = 0;
int      g_seedCount = 0;
int      g_seedDroneCount = 0;
uint64_t g_seedBoxHash = 0;
uint64_t g_seedDroneHash = 0;
ue_wrap::CachedObjRef g_box;
ue_wrap::CachedObjRef g_sack;
ue_wrap::CachedObjRef g_zipOnSack;
bool g_hostAnnounced = false;
bool g_putSeen = false;
bool g_slot1Ready = false;
uint64_t g_rejoinAt = 0;

void HostFail(const char* why) {
    g_hp = HPh::Done;
    UE_LOGW("[B023] host FAIL: %s", why);
}

bool RunCdoCheck() {
    const wchar_t* const kClasses[] = {
        L"prop_floppyDisc_C",
        L"prop_floppyDisc_R_C",
        L"prop_floppyDisc_G_C",
        L"prop_floppyDisc_Y_C",
        L"prop_floppyDisc_Bl_C",
        L"prop_floppyDisc_B_C",
        L"prop_floppyDisc_O_C",
        L"prop_floppyDisc_Wh_C",
    };
    int32_t baseRw = -1, zipRw = -1;
    bool allOk = true;
    for (const wchar_t* name : kClasses) {
        void* cls = ResolvePropClass(name);
        if (!cls) {
            UE_LOGW("[B023] CDO class %ls not loaded", name);
            allOk = false;
            continue;
        }
        int32_t rw = -1;
        if (!FD::ReadDefaultReadWritesForClass(cls, rw)) {
            UE_LOGW("[B023] CDO ReadDefaultReadWritesForClass failed for %ls", name);
            allOk = false;
            continue;
        }
        SR::SaveRecord rec;
        rec.ints.push_back({rw});
        rec.strings.push_back({});
        const char* why = "";
        const bool acceptOk = FD::DiscLeafOk(rec, rw, &why);
        rec.ints[0][0] = rw + 1;
        const bool rejectOk = !FD::DiscLeafOk(rec, rw, &why);
        UE_LOGI("[B023] CDO %ls default_rw=%d accept=%d reject_plus1=%d",
                name, rw, acceptOk ? 1 : 0, rejectOk ? 1 : 0);
        if (!acceptOk || !rejectOk || rw <= 0) allOk = false;
        if (std::wcscmp(name, L"prop_floppyDisc_C") == 0) baseRw = rw;
        if (std::wcscmp(name, L"prop_floppyDisc_Wh_C") == 0) zipRw = rw;
    }
    const bool orderOk = baseRw > 0 && zipRw > baseRw;
    if (!allOk || !orderOk) {
        UE_LOGW("[B023] CDO FAIL (base=%d zip=%d)", baseRw, zipRw);
        return false;
    }
    UE_LOGI("[B023] CDO PASS (base=%d zip=%d)", baseRw, zipRw);
    return true;
}

void HostAnnounceCurrent(const char* prefix) {
    DC::Say(std::string(kBoxPrefix) + std::to_string(g_boxEid) + " " +
            std::to_string(g_seedCount) + " " + Hex64(g_seedBoxHash));
    DC::Say(std::string(kDronePrefix) + std::to_string(g_seedDroneCount) + " " + Hex64(g_seedDroneHash));
    DC::Say(std::string(kSackPrefix) + std::to_string(g_sackEid));
    UE_LOGI("[B023] host %s box eid=%u count=%d hash=%s; drone count=%d hash=%s; sack eid=%u",
            prefix, g_boxEid, g_seedCount, Hex64(g_seedBoxHash).c_str(),
            g_seedDroneCount, Hex64(g_seedDroneHash).c_str(), g_sackEid);
}

void HostTick(coop::net::Session& s) {
    const uint64_t now = NowMs();

    if (g_hp == HPh::Done) {
        if (!g_hostAnnounced) return;
        if (g_slot1Ready && !s.IsSlotWorldReady(1)) {
            g_slot1Ready = false;
            g_rejoinAt = 0;
            return;
        }
        if (!g_slot1Ready && s.IsSlotWorldReady(1)) {
            if (!g_rejoinAt) g_rejoinAt = now;
            if (now - g_rejoinAt < 1500) return;
            void* boxInv = g_box.Get() ? CI::InventoryOf(g_box.Get()) : nullptr;
            void* drone = DRN::Find();
            std::vector<II::Item> boxRecs, droneRecs;
            if (boxInv && CI::ReadContents(boxInv, boxRecs, 4096) &&
                drone && DRN::ReadCargo(drone, droneRecs, 4096)) {
                g_seedCount = static_cast<int>(boxRecs.size());
                g_seedBoxHash = CW::RecordsHash(g_boxEid, boxRecs);
                g_seedDroneCount = static_cast<int>(droneRecs.size());
                g_seedDroneHash = CW::RecordsHash(0, droneRecs);
                HostAnnounceCurrent("RE-ANNOUNCED for rejoin");
            } else {
                UE_LOGW("[B023] host rejoin re-announce failed to read box/drone");
            }
            g_slot1Ready = true;
        }
        return;
    }

    if (g_hp == HPh::Wait) {
        if (!s.IsSlotWorldReady(1)) return;
        if (!g_hAt) g_hAt = now;
        if (now - g_hAt < 1500) return;  // let join settle briefly
        g_slot1Ready = true;
        g_hp = HPh::CdoAndSeed;
        g_hAt = now;
    }

    if (g_hp == HPh::CdoAndSeed) {
        if (now - g_hAt > 90000) return HostFail("seed prerequisites never resolved");
        void* me = coop::players::Registry::Get().Local();
        void* drone = DRN::Find();
        void* zipCls = ResolvePropClass(L"prop_floppyDisc_Wh_C");
        void* sackCls = ResolvePropClass(L"prop_dronesack_C");
        if (!me || !drone || !zipCls || !sackCls) return;

        if (!RunCdoCheck()) return HostFail("per-class disc CDO check failed");

        // Pick an unlocked, non-mailbox world container with enough volume room for 10 zip drives.
        CP::Want want;
        want.minRecords = 0;
        want.skips = &SkipUnsuitableBox;
        CP::Pick pick;
        if (!CP::PickContainer(want, pick) || !pick.actor) return HostFail("no suitable unlocked world container");
        void* boxInv = CI::InventoryOf(pick.actor);
        if (!boxInv) return HostFail("picked container has no inventory");

        ue_wrap::FVector at{};
        if (!E::TryGetActorLocation(me, at)) return HostFail("host location unreadable");
        const ue_wrap::FVector fwd = E::GetActorForwardVector(me);
        const ue_wrap::FVector boxPos{at.X + fwd.X * 150.f, at.Y + fwd.Y * 150.f, at.Z + 10.f};
        E::SetActorLocation(pick.actor, boxPos);
        E::SetActorSimulatePhysics(pick.actor, false);
        g_box.Set(pick.actor);
        g_boxEid = pick.eid;

        // Capture realistic zip drive records (~8 KB for box x9, ~69 KB + ~8 KB for drone cargo).
        void* tmpZip = E::SpawnActor(zipCls, {at.X + fwd.X * 100.f, at.Y + fwd.Y * 100.f, at.Z + 120.f});
        if (!tmpZip) return HostFail("could not spawn zip drive template");
        ue_wrap::prop::WritePropName(tmpZip, ue_wrap::fname_utils::StringToFName(L"floppy_4"));
        II::Item tmpl, tmplBig;
        const bool wroteSmall = FD::WriteDiscContent(tmpZip, MakeDiscContent(1, kBoxLineCount, "b023_box"));
        const bool capSmall = wroteSmall && II::Capture(tmpZip, tmpl);
        const bool wroteBig = FD::WriteDiscContent(tmpZip, MakeDiscContent(1, kBigLineCount, "b023_big"));
        const bool capBig = wroteBig && II::Capture(tmpZip, tmplBig);
        E::DestroyActor(tmpZip);
        if (!capSmall) return HostFail("could not capture ~8 KB zip drive item");
        if (!capBig) return HostFail("could not capture ~69 KB zip drive item (check kMaxActorData)");

        std::vector<II::Item> boxItems;
        boxItems.reserve(kBoxSeedCount);
        for (int i = 0; i < kBoxSeedCount; ++i) {
            II::Item it = tmpl;
            it.key = L"b023_box_" + std::to_wstring(i);
            it.posX = static_cast<float>((i % 3) * 24);
            it.posY = static_cast<float>((i / 3) * 24);
            it.amount = 1;
            boxItems.push_back(std::move(it));
        }
        std::vector<II::Item> droneItems;
        tmplBig.key = L"b023_drone_big";
        tmplBig.posX = 0.f;
        tmplBig.posY = 0.f;
        tmplBig.amount = 1;
        II::Item droneSmall = tmpl;
        droneSmall.key = L"b023_drone_small";
        droneSmall.posX = 32.f;
        droneSmall.posY = 0.f;
        droneSmall.amount = 1;
        droneItems.push_back(std::move(tmplBig));
        droneItems.push_back(std::move(droneSmall));

        const size_t boxEst = CW::SliceBytes(boxItems);
        const size_t droneEst = CW::SliceBytes(droneItems);
        if (boxEst <= coop::blob_chunks::MaxBlobBytes()) {
            UE_LOGW("[B023] box slice raw=%zu did not exceed %zu", boxEst, coop::blob_chunks::MaxBlobBytes());
            return HostFail("failed to build >56 KB box slice");
        }
        if (droneEst <= coop::blob_chunks::MaxBlobBytes()) {
            UE_LOGW("[B023] drone slice raw=%zu did not exceed %zu", droneEst, coop::blob_chunks::MaxBlobBytes());
            return HostFail("failed to build >56 KB drone slice");
        }
        const std::vector<uint8_t> packedBox = CW::Pack(g_boxEid, boxItems);
        const std::vector<uint8_t> packedDrone = CW::Pack(0, droneItems);
        size_t boxWireBytes = 0, droneWireBytes = 0;
        if (!coop::blob_chunks::FitsOnWire(packedBox, &boxWireBytes)) {
            UE_LOGW("[B023] box slice raw=%zu does not fit wire!", packedBox.size());
            return HostFail(">56 KB box slice does not deflate into wire cap");
        }
        if (!coop::blob_chunks::FitsOnWire(packedDrone, &droneWireBytes)) {
            UE_LOGW("[B023] drone slice raw=%zu does not fit wire!", packedDrone.size());
            return HostFail(">56 KB drone slice does not deflate into wire cap");
        }

        if (CI::WriteContents(boxInv, boxItems) != CI::WriteResult::Written) {
            return HostFail("WriteContents on picked container failed");
        }
        if (DRN::WriteCargo(drone, droneItems) != DRN::CargoWrite::Written) {
            return HostFail("WriteCargo on drone failed");
        }
        CC::MarkHostWrite(g_boxEid);
        coop::drone_cargo_sync::MarkHostWrite();

        g_seedCount = static_cast<int>(boxItems.size());
        g_seedDroneCount = static_cast<int>(droneItems.size());
        g_seedBoxHash = CW::RecordsHash(g_boxEid, boxItems);
        g_seedDroneHash = CW::RecordsHash(0, droneItems);
        UE_LOGI("[B023] host SEEDED box eid=%u count=%d raw=%zu wire=%zu hash=%s; drone count=%d raw=%zu wire=%zu hash=%s",
                g_boxEid, g_seedCount, packedBox.size(), boxWireBytes, Hex64(g_seedBoxHash).c_str(),
                g_seedDroneCount, packedDrone.size(), droneWireBytes, Hex64(g_seedDroneHash).c_str());

        // Spawn empty prop_dronesack_C on the floor near the host.
        void* sack = nullptr;
        float floorZ = 0.f;
        const DP::Drop d = DP::DropOnFloor(
            me, sackCls, nullptr,
            at.X + fwd.X * 260.f, at.Y + fwd.Y * 260.f, at.Z,
            400.f, 20.f, 20.f, &sack, &floorZ);
        if (d != DP::Drop::Spawned || !sack) return HostFail("could not place prop_dronesack_C on floor");
        g_sack.Set(sack);

        g_hAt = now;
        g_hp = HPh::WaitSackEid;
        return;
    }

    if (g_hp == HPh::WaitSackEid) {
        if (now - g_hAt > 30000) return HostFail("sack never received an eid");
        const uint32_t eid = g_sack.Get() ? static_cast<uint32_t>(EL::Registry::Get().EidForActor(g_sack.Get())) : 0;
        if (eid == 0 || eid == EL::kInvalidId) return;
        g_sackEid = eid;
        if (!g_hostAnnounced) {
            g_hostAnnounced = true;
            HostAnnounceCurrent("announced");
        }
        g_hAt = now;
        g_hp = HPh::WaitSynced;
        return;
    }

    if (g_hp == HPh::WaitSynced) {
        if (now - g_hAt > 60000) return HostFail("client never reported synced >56 KB payloads");
        if (DC::PollDue()) {
            if (DC::SeenHas(kPutDoneLine)) g_putSeen = true;
            if (DC::SeenHas(kSyncedLine)) {
                g_hp = HPh::DropZip;
                g_hAt = now;
            }
        }
        return;
    }

    if (g_hp == HPh::DropZip) {
        if (now - g_hAt < 500) return;
        void* sack = g_sack.Get();
        void* zipCls = ResolvePropClass(L"prop_floppyDisc_Wh_C");
        ue_wrap::FVector sLoc{};
        if (!sack || !zipCls || !E::TryGetActorLocation(sack, sLoc)) return HostFail("sack vanished before zip drop");
        E::SetActorSimulatePhysics(sack, false);
        void* zip = E::SpawnActor(zipCls, {sLoc.X, sLoc.Y, sLoc.Z + 35.f});
        if (!zip) return HostFail("zip spawn above sack failed");
        g_zipOnSack.Set(zip);
        UE_LOGI("[B023] host dropped zip %p above sack eid=%u at (%.0f,%.0f,%.0f)",
                zip, g_sackEid, sLoc.X, sLoc.Y, sLoc.Z + 35.f);
        g_hAt = now;
        g_hp = HPh::Watch;
        return;
    }

    if (g_hp == HPh::Watch) {
        if (DC::PollDue() && DC::SeenHas(kPutDoneLine)) g_putSeen = true;
        if (now - g_hAt < 6000) return;
        if (!g_putSeen && now - g_hAt < 15000) return;
        void* boxInv = g_box.Get() ? CI::InventoryOf(g_box.Get()) : nullptr;
        void* sackInv = g_sack.Get() ? CI::InventoryOf(g_sack.Get()) : nullptr;
        std::vector<II::Item> boxRecs, sackRecs;
        const int boxN = (boxInv && CI::ReadContents(boxInv, boxRecs, 4096)) ? NonEmpty(boxRecs) : -1;
        const int sackN = (sackInv && CI::ReadContents(sackInv, sackRecs, 4096)) ? NonEmpty(sackRecs) : -1;
        UE_LOGI("[B023] host final box_count=%d (seed=%d, put_seen=%d) sack_count=%d",
                boxN, g_seedCount, g_putSeen ? 1 : 0, sackN);
        if (boxN == g_seedCount + 1 && sackN == 1) {
            UE_LOGI("[B023] host DONE PASS");
        } else if (sackN == 1 && boxN == g_seedCount) {
            UE_LOGW("[B023] host DONE FAIL: client zip PutRecord into >56 KB box did not land");
        } else {
            UE_LOGW("[B023] host DONE FAIL: unexpected box_count=%d sack_count=%d", boxN, sackN);
        }
        g_hp = HPh::Done;
    }
}

// ---- CLIENT ----
enum class CPh { WaitWorld, WaitAnnounce, CheckSync, HoldZip, PutZip, WaitSack, Done };
CPh g_cp = CPh::WaitWorld;
uint64_t g_cAt = 0;
uint32_t g_cBoxEid = 0;
int      g_cBoxWantN = 0;
uint64_t g_cBoxWantH = 0;
int      g_cDroneWantN = 0;
uint64_t g_cDroneWantH = 0;
uint32_t g_cSackEid = 0;
bool     g_cBoxOk = false;
bool     g_cDroneOk = false;
int32_t  g_cRunOff = -1;
uint8_t  g_cRunMask = 0;
uint8_t  g_cRunWas = 0;

void ClientReleaseRun() {
    void* player = coop::players::Registry::Get().Local();
    if (player && g_cRunOff >= 0 && R::IsLive(player)) {
        uint8_t* b = static_cast<uint8_t*>(player) + g_cRunOff;
        *b = static_cast<uint8_t>((*b & ~g_cRunMask) | g_cRunWas);
    }
    g_cRunOff = -1;
}

void ClientDone(bool ok, const char* msg) {
    ClientReleaseRun();
    g_cp = CPh::Done;
    if (ok) UE_LOGI("[B023] client DONE PASS: %s", msg);
    else    UE_LOGW("[B023] client DONE FAIL: %s", msg);
}

void ClientTick() {
    if (g_cp == CPh::Done) return;
    const uint64_t now = NowMs();

    if (g_cp == CPh::WaitWorld) {
        if (!coop::net_pump::HasAnnouncedWorldReady() ||
            coop::join_progress::CurrentPhase() != coop::join_progress::Phase::Idle) return;
        g_cp = CPh::WaitAnnounce;
        g_cAt = now;
        return;
    }

    if (g_cp == CPh::WaitAnnounce) {
        if (now - g_cAt > 120000) return ClientDone(false, "host announcements never arrived");
        if (!DC::PollDue()) return;
        std::string bRest, dRest, sRest;
        if (DC::LiveRestOf(kBoxPrefix, &bRest) && !bRest.empty()) {
            std::istringstream is(bRest);
            std::string hStr;
            if (is >> g_cBoxEid >> g_cBoxWantN >> hStr) g_cBoxWantH = ParseHex64(hStr);
        }
        if (DC::LiveRestOf(kDronePrefix, &dRest) && !dRest.empty()) {
            std::istringstream is(dRest);
            std::string hStr;
            if (is >> g_cDroneWantN >> hStr) g_cDroneWantH = ParseHex64(hStr);
        }
        if (DC::LiveRestOf(kSackPrefix, &sRest) && !sRest.empty()) {
            g_cSackEid = static_cast<uint32_t>(std::strtoul(sRest.c_str(), nullptr, 10));
        }
        if (g_cBoxEid && g_cDroneWantN > 0 && g_cSackEid) {
            UE_LOGI("[B023] client heard box=%u(%d,%s) drone=(%d,%s) sack=%u",
                    g_cBoxEid, g_cBoxWantN, Hex64(g_cBoxWantH).c_str(),
                    g_cDroneWantN, Hex64(g_cDroneWantH).c_str(), g_cSackEid);
            g_cAt = now;
            g_cp = CPh::CheckSync;
        }
        return;
    }

    if (g_cp == CPh::CheckSync) {
        if (now - g_cAt > 30000) return ClientDone(false, ">56 KB box/drone sync timed out");
        if (!g_cBoxOk) {
            uint64_t h = 0;
            uint32_t n = 0;
            if (CC::ContentHashOf(g_cBoxEid, h, n) &&
                static_cast<int>(n) == g_cBoxWantN && h == g_cBoxWantH) {
                g_cBoxOk = true;
                UE_LOGI("[B023] client >56KB box SYNC PASS eid=%u count=%u hash=%s",
                        g_cBoxEid, n, Hex64(h).c_str());
            }
        }
        if (!g_cDroneOk) {
            void* drone = DRN::Find();
            std::vector<II::Item> recs;
            if (drone && DRN::ReadCargo(drone, recs, 4096)) {
                const uint64_t h = CW::RecordsHash(0, recs);
                if (static_cast<int>(recs.size()) == g_cDroneWantN && h == g_cDroneWantH) {
                    g_cDroneOk = true;
                    UE_LOGI("[B023] client >56KB drone SYNC PASS count=%zu hash=%s",
                            recs.size(), Hex64(h).c_str());
                }
            }
        }
        if (g_cBoxOk && g_cDroneOk) {
            DC::Say(kSyncedLine);
            if (RejoinOnly()) {
                return ClientDone(true, "rejoin synced >56 KB box and drone cargo");
            }
            g_cAt = now;
            g_cp = CPh::HoldZip;
        }
        return;
    }

    if (g_cp == CPh::HoldZip) {
        if (!DH::TakeIntoHandNow(L"floppy_4", L"prop_floppyDisc_Wh_C")) {
            return ClientDone(false, "could not put zip drive into client hand");
        }
        g_cAt = now;
        g_cp = CPh::PutZip;
        return;
    }

    if (g_cp == CPh::PutZip) {
        if (now - g_cAt > 10000) return ClientDone(false, "client zip never appeared in hand");
        void* player = coop::players::Registry::Get().Local();
        void* box = EL::LivePropActor(g_cBoxEid);
        E::MainPlayerGrabState hand{};
        static R::InstanceOffset sName{L"holdingObjectName_main"};
        const int32_t nameOff = player ? sName.Of(player) : -1;
        if (!player || !box || nameOff < 0 || !E::ReadMainPlayerGrabState(player, hand) || !hand.mainHand) return;

        R::FName holdName{};
        std::memcpy(&holdName, static_cast<const uint8_t*>(player) + nameOff, sizeof(holdName));
        void* rootFn = R::FindDispatchFunctionCached(R::ClassOf(box), L"K2_GetRootComponent");
        ue_wrap::ParamFrame rf(rootFn);
        ue_wrap::FVector at{};
        if (!rootFn || !rf.valid() || !ue_wrap::Call(box, rf) || !E::TryGetActorLocation(box, at)) return;
        void* root = rf.Get<void*>(L"ReturnValue");
        int32_t runOff = -1;
        uint8_t runMask = 0;
        if (!R::FindBoolProperty(R::ClassOf(player), L"input_run", runOff, runMask)) {
            return ClientDone(false, "input_run unresolved");
        }
        g_cRunOff = runOff;
        g_cRunMask = runMask;
        uint8_t* runByte = static_cast<uint8_t*>(player) + runOff;
        g_cRunWas = static_cast<uint8_t>(*runByte & runMask);
        *runByte = static_cast<uint8_t>(*runByte | runMask);
        const bool ran = PU::CallPlayerUsedOn(box, player, root, at, root, hand.mainHand, holdName);
        UE_LOGI("[B023] client triggered zip PutRecord into >56KB box eid=%u (ran=%d)",
                g_cBoxEid, ran ? 1 : 0);
        DC::Say(kPutDoneLine);
        g_cAt = now;
        g_cp = CPh::WaitSack;
        return;
    }

    if (g_cp == CPh::WaitSack) {
        if (now - g_cAt < 10000) return;
        ClientReleaseRun();
        void* box = EL::LivePropActor(g_cBoxEid);
        void* boxInv = box ? CI::InventoryOf(box) : nullptr;
        void* sack = EL::LivePropActor(g_cSackEid);
        void* sackInv = sack ? CI::InventoryOf(sack) : nullptr;
        std::vector<II::Item> boxRecs, sackRecs;
        const int boxN = (boxInv && CI::ReadContents(boxInv, boxRecs, 4096)) ? NonEmpty(boxRecs) : -1;
        const int sackN = (sackInv && CI::ReadContents(sackInv, sackRecs, 4096)) ? NonEmpty(sackRecs) : -1;
        UE_LOGI("[B023] client final box_count=%d (want=%d) sack_count=%d (want=1)",
                boxN, g_cBoxWantN + 1, sackN);
        ClientDone(boxN == g_cBoxWantN + 1 && sackN == 1,
                   (boxN == g_cBoxWantN + 1 && sackN == 1)
                       ? "box zip PutRecord and dronesack drop converged"
                       : "box/sack count mismatch");
    }
}

}  // namespace

void Tick(coop::net::Session& session) {
    if (!Enabled() || !session.connected()) return;
    if (session.role() == coop::net::Role::Host) HostTick(session);
    else ClientTick();
}

void OnDisconnect() {
    ClientReleaseRun();
    if (!(g_hp == HPh::Done && g_hostAnnounced && g_box.Alive())) {
        g_hp = HPh::Wait;
        g_hAt = 0;
        g_boxEid = 0;
        g_sackEid = 0;
        g_seedCount = 0;
        g_seedDroneCount = 0;
        g_seedBoxHash = 0;
        g_seedDroneHash = 0;
        g_box = {};
        g_sack = {};
        g_zipOnSack = {};
        g_hostAnnounced = false;
        g_putSeen = false;
    }
    g_slot1Ready = false;
    g_rejoinAt = 0;

    g_cp = CPh::WaitWorld;
    g_cAt = 0;
    g_cBoxEid = 0;
    g_cBoxWantN = 0;
    g_cBoxWantH = 0;
    g_cDroneWantN = 0;
    g_cDroneWantH = 0;
    g_cSackEid = 0;
    g_cBoxOk = false;
    g_cDroneOk = false;
}

}  // namespace coop::dev::b023_drill
