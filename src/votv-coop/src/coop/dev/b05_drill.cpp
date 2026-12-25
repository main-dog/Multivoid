// coop/dev/b05_drill.cpp -- see coop/dev/b05_drill.h.

#include "coop/dev/b05_drill.h"

#include "coop/config/config.h"
#include "coop/items/player_inventory_sync.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/props/prop_snapshot.h"
#include "coop/save/join_window_baseline.h"
#include "coop/session/join_progress.h"
#include "coop/session/net_pump.h"
#include "coop/world/area_travel_sync.h"

#include "ue_wrap/core/call.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/types.h"
#include "ue_wrap/devices/drone.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/world_singleton.h"

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <string>

namespace coop::dev::b05_drill {
namespace {

namespace AT  = coop::area_travel_sync;
namespace D   = ue_wrap::drone;
namespace E   = ue_wrap::engine;
namespace FN  = ue_wrap::fname_utils;
namespace PIS = coop::player_inventory_sync;
namespace PL  = coop::players;
namespace R   = ue_wrap::reflection;
namespace WI  = ue_wrap::world_identity;

int Mode() {
    static const int mode = []() {
        const std::string v = coop::config::ReadEnv("VOTVCOOP_B05_DRILL");
        if (v == "1") return 1;
        if (v == "2") return 2;
        if (v == "3") return 3;
        return 0;
    }();
    return mode;
}

uint64_t NowMs() { return ::GetTickCount64(); }

bool ClientSettled() {
    return coop::net_pump::IsWorldSettled() &&
           coop::join_progress::CurrentPhase() == coop::join_progress::Phase::Idle &&
           WI::CurrentWorldKind() == WI::WorldKind::Gameplay &&
           PL::Registry::Get().Local() != nullptr &&
           !AT::ClientTravelInFlight();
}

bool HostSettled(coop::net::Session& s, bool needClientReady) {
    if (WI::CurrentWorldKind() != WI::WorldKind::Gameplay) return false;
    if (!ue_wrap::world_singleton::Gamemode()) return false;
    if (AT::HostTravelInFlight()) return false;
    if (needClientReady && (!s.IsSlotWorldReady(1) ||
                            coop::prop_snapshot::HasSnapshotFor(1) ||
                            !coop::prop_snapshot::IsBracketClosed(1) ||
                            coop::join_window_baseline::IsLateWindowOpen(1)))
        return false;
    return true;
}

float Dist3(const ue_wrap::FVector& a, const ue_wrap::FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

void TryUnauthorizedLoadLevelMain() {
    void* gm = ue_wrap::world_singleton::Gamemode();
    void* libCdo = R::FindClassDefaultObject(L"lib_C");
    void* fn = libCdo ? R::FindFunction(R::ClassOf(libCdo), L"loadLevel") : nullptr;
    if (!gm || !libCdo || !fn) {
        UE_LOGW("[B05] unauth loadLevel probe missing refs (gm=%p lib=%p fn=%p)", gm, libCdo, fn);
        return;
    }
    R::FName lvl = FN::StringToFName(L"untitled_1");
    ue_wrap::ParamFrame f(fn);
    if (!f.valid() || !f.SetRaw(L"level", &lvl, sizeof(lvl)) || !f.Set<void*>(L"__WorldContext", gm)) {
        UE_LOGW("[B05] unauth loadLevel probe failed to populate ParamFrame");
        return;
    }
    ue_wrap::Call(libCdo, f);
    UE_LOGI("[B05] fired unauthorized lib_C::loadLevel('untitled_1') probe from sl_caves");
}

// ============================================================================
// Mode 1: Two full round-trips (untitled_1 <-> sl_caves) + unauth loadLevel
// ============================================================================
enum class M1H {
    WaitInit, EnsureMain, WaitEnsureMain, GoCaves1, WaitCaves1, FireUnauth, CheckUnauth,
    GoMain1, WaitMain1, GoCaves2, WaitCaves2, GoMain2, WaitMain2, Done
};
M1H      g_m1h = M1H::WaitInit;
uint64_t g_m1hAt = 0;
void*    g_m1hWorld = nullptr;
bool     g_m1UnauthOk = false;

void TickMode1Host(coop::net::Session& s) {
    const uint64_t now = NowMs();
    switch (g_m1h) {
    case M1H::WaitInit:
        if (!HostSettled(s, true)) { g_m1hAt = 0; return; }
        if (g_m1hAt == 0) { g_m1hAt = now; return; }
        if (now - g_m1hAt < 4000) return;
        g_m1h = WI::IsInCavesWorld() ? M1H::EnsureMain : M1H::GoCaves1;
        g_m1hAt = now;
        break;
    case M1H::EnsureMain:
        g_m1hWorld = WI::CurrentWorld();
        UE_LOGI("[B05] host save started in sl_caves -- travelling to untitled_1 first (from world=%p)", g_m1hWorld);
        AT::DevTriggerTravel(L"untitled_1");
        g_m1h = M1H::WaitEnsureMain;
        g_m1hAt = 0;
        break;
    case M1H::WaitEnsureMain:
        if (WI::IsInCavesWorld() || WI::CurrentWorld() == g_m1hWorld || !HostSettled(s, true)) { g_m1hAt = 0; return; }
        if (g_m1hAt == 0) { g_m1hAt = now; return; }
        if (now - g_m1hAt < 5000) return;
        g_m1h = M1H::GoCaves1;
        g_m1hAt = 0;
        break;
    case M1H::GoCaves1:
        g_m1hWorld = WI::CurrentWorld();
        UE_LOGI("[B05] host cycle 1 -> sl_caves (from world=%p)", g_m1hWorld);
        AT::DevTriggerTravel(L"sl_caves");
        g_m1h = M1H::WaitCaves1;
        g_m1hAt = 0;
        break;
    case M1H::WaitCaves1:
        if (!WI::IsInCavesWorld() || WI::CurrentWorld() == g_m1hWorld || !HostSettled(s, true)) { g_m1hAt = 0; return; }
        if (g_m1hAt == 0) { g_m1hAt = now; return; }
        if (now - g_m1hAt < 5000) return;
        g_m1h = M1H::FireUnauth;
        g_m1hAt = now;
        break;
    case M1H::FireUnauth:
        TryUnauthorizedLoadLevelMain();
        g_m1h = M1H::CheckUnauth;
        g_m1hAt = now;
        break;
    case M1H::CheckUnauth:
        if (now - g_m1hAt < 2500) return;
        g_m1UnauthOk = WI::IsInCavesWorld();
        UE_LOGI("[B05] host unauth loadLevel check: stillInCaves=%d", g_m1UnauthOk ? 1 : 0);
        g_m1h = M1H::GoMain1;
        break;
    case M1H::GoMain1:
        g_m1hWorld = WI::CurrentWorld();
        UE_LOGI("[B05] host cycle 1 -> untitled_1 (from world=%p)", g_m1hWorld);
        AT::DevTriggerTravel(L"untitled_1");
        g_m1h = M1H::WaitMain1;
        g_m1hAt = 0;
        break;
    case M1H::WaitMain1:
        if (WI::IsInCavesWorld() || WI::CurrentWorld() == g_m1hWorld || !HostSettled(s, true)) { g_m1hAt = 0; return; }
        if (g_m1hAt == 0) { g_m1hAt = now; return; }
        if (now - g_m1hAt < 5000) return;
        g_m1h = M1H::GoCaves2;
        break;
    case M1H::GoCaves2:
        g_m1hWorld = WI::CurrentWorld();
        UE_LOGI("[B05] host cycle 2 -> sl_caves (from world=%p)", g_m1hWorld);
        AT::DevTriggerTravel(L"sl_caves");
        g_m1h = M1H::WaitCaves2;
        g_m1hAt = 0;
        break;
    case M1H::WaitCaves2:
        if (!WI::IsInCavesWorld() || WI::CurrentWorld() == g_m1hWorld || !HostSettled(s, true)) { g_m1hAt = 0; return; }
        if (g_m1hAt == 0) { g_m1hAt = now; return; }
        if (now - g_m1hAt < 5000) return;
        g_m1h = M1H::GoMain2;
        break;
    case M1H::GoMain2:
        g_m1hWorld = WI::CurrentWorld();
        UE_LOGI("[B05] host cycle 2 -> untitled_1 (from world=%p)", g_m1hWorld);
        AT::DevTriggerTravel(L"untitled_1");
        g_m1h = M1H::WaitMain2;
        g_m1hAt = 0;
        break;
    case M1H::WaitMain2:
        if (WI::IsInCavesWorld() || WI::CurrentWorld() == g_m1hWorld || !HostSettled(s, true)) { g_m1hAt = 0; return; }
        if (g_m1hAt == 0) { g_m1hAt = now; return; }
        if (now - g_m1hAt < 4000) return;
        UE_LOGI("[B05] host DONE %s (unauthRefused=%d cycles=2)",
                g_m1UnauthOk ? "PASS" : "FAIL", g_m1UnauthOk ? 1 : 0);
        g_m1h = M1H::Done;
        break;
    case M1H::Done:
        break;
    }
}

void* g_m1cLastWorld = nullptr;
int   g_m1cVisits = 0;  // counts untitled_1->caves->untitled_1->caves->untitled_1 transitions
bool  g_m1cDone = false;
int   g_m1cDroneChecks = 0;
int   g_m1cDroneSuppressed = 0;

void TickMode1Client() {
    if (g_m1cDone || !ClientSettled()) return;
    void* const curWorld = WI::CurrentWorld();
    if (!curWorld || curWorld == g_m1cLastWorld) return;
    g_m1cLastWorld = curWorld;
    const bool inCaves = WI::IsInCavesWorld();
    if (g_m1cVisits == 0 && inCaves) {
        UE_LOGI("[B05] client save started in sl_caves -- waiting for initial untitled_1 (world=%p)", curWorld);
        return;
    }
    UE_LOGI("[B05] client settled visit=%d map=%s world=%p",
            g_m1cVisits, inCaves ? "sl_caves" : "untitled_1", curWorld);
    if (!inCaves && g_m1cVisits >= 2) {
        void* drone = D::EnsureResolved() ? D::Find() : nullptr;
        const bool tickOn = drone ? E::IsActorTickEnabled(drone) : true;
        ++g_m1cDroneChecks;
        if (drone && !tickOn) ++g_m1cDroneSuppressed;
        UE_LOGI("[B05] client drone check visit=%d drone=%p tickEnabled=%d",
                g_m1cVisits, drone, tickOn ? 1 : 0);
    }
    ++g_m1cVisits;
    if (g_m1cVisits >= 5 && !inCaves) {
        const bool ok = (g_m1cDroneChecks >= 2 && g_m1cDroneSuppressed == g_m1cDroneChecks);
        UE_LOGI("[B05] client DONE %s (visits=%d droneSuppressed=%d/%d)",
                ok ? "PASS" : "FAIL", g_m1cVisits, g_m1cDroneSuppressed, g_m1cDroneChecks);
        g_m1cDone = true;
    }
}

// ============================================================================
// Mode 2: Cross-map profile reconnect (main -> caves -> main)
// ============================================================================
enum class M2H {
    WaitJoin1, WaitLeave1, GoCaves, WaitCaves, WaitJoin2, WaitLeave2, GoMain, WaitMain, WaitJoin3, Done
};
M2H      g_m2h = M2H::WaitJoin1;
uint32_t g_m2hProfAtJoin = 0;
void*    g_m2hWorld = nullptr;

void TickMode2Host(coop::net::Session& s) {
    switch (g_m2h) {
    case M2H::WaitJoin1:
        if (HostSettled(s, false) && WI::IsInCavesWorld() && !g_m2hWorld) {
            g_m2hWorld = WI::CurrentWorld();
            UE_LOGI("[B05-2] host save started in sl_caves -- returning to untitled_1 before test");
            AT::DevTriggerTravel(L"untitled_1");
            return;
        }
        if (WI::IsInCavesWorld() || !s.IsSlotWorldReady(1) || PIS::ProfilesReceived() < 1) return;
        UE_LOGI("[B05-2] host saw initial main profile (profiles=%u)", PIS::ProfilesReceived());
        g_m2h = M2H::WaitLeave1;
        break;
    case M2H::WaitLeave1:
        if (s.IsSlotConnected(1)) return;
        g_m2hWorld = WI::CurrentWorld();
        UE_LOGI("[B05-2] host travelling to sl_caves while client offline");
        AT::DevTriggerTravel(L"sl_caves");
        g_m2h = M2H::GoCaves;
        break;
    case M2H::GoCaves:
        if (!WI::IsInCavesWorld() || WI::CurrentWorld() == g_m2hWorld || !HostSettled(s, false)) return;
        UE_LOGI("[B05-2] host READY IN CAVES (world=%p)", WI::CurrentWorld());
        g_m2hProfAtJoin = PIS::ProfilesReceived();
        g_m2h = M2H::WaitJoin2;
        break;
    case M2H::WaitJoin2:
        if (!s.IsSlotWorldReady(1) || PIS::ProfilesReceived() <= g_m2hProfAtJoin) return;
        UE_LOGI("[B05-2A] host PASS -- client rejoined sl_caves and sent caves profile (profiles=%u)",
                PIS::ProfilesReceived());
        g_m2h = M2H::WaitLeave2;
        break;
    case M2H::WaitLeave2:
        if (s.IsSlotConnected(1)) return;
        g_m2hWorld = WI::CurrentWorld();
        UE_LOGI("[B05-2] host returning to untitled_1 while client offline");
        AT::DevTriggerTravel(L"untitled_1");
        g_m2h = M2H::GoMain;
        break;
    case M2H::GoMain:
        if (WI::IsInCavesWorld() || WI::CurrentWorld() == g_m2hWorld || !HostSettled(s, false)) return;
        UE_LOGI("[B05-2] host READY IN MAIN (world=%p)", WI::CurrentWorld());
        g_m2hProfAtJoin = PIS::ProfilesReceived();
        g_m2h = M2H::WaitJoin3;
        break;
    case M2H::WaitJoin3:
        if (!s.IsSlotWorldReady(1) || PIS::ProfilesReceived() <= g_m2hProfAtJoin) return;
        UE_LOGI("[B05-2B] host DONE PASS -- client rejoined untitled_1 and sent main profile (profiles=%u)",
                PIS::ProfilesReceived());
        g_m2h = M2H::Done;
        break;
    default:
        break;
    }
}

uint64_t g_m2cReadyAt = 0;
uint64_t g_m2cLastTry = 0;
bool     g_m2cSent = false;

void TickMode2Client(coop::net::Session& s) {
    if (g_m2cSent || !ClientSettled()) return;
    const uint64_t now = NowMs();
    if (g_m2cReadyAt == 0) { g_m2cReadyAt = now; return; }
    if (now - g_m2cReadyAt < 2500) return;
    if (g_m2cLastTry != 0 && now - g_m2cLastTry < 1000) return;
    g_m2cLastTry = now;
    if (!PIS::SendProfileNow(&s)) return;
    g_m2cSent = true;
    void* me = PL::Registry::Get().Local();
    ue_wrap::FVector myLoc{};
    E::TryGetActorLocation(me, myLoc);
    float hostDist = -1.f;
    bool hasHost = false;
    if (coop::RemotePlayer* hp = PL::Registry::Get().Puppet(0); hp && hp->valid()) {
        ue_wrap::FVector hLoc{};
        if (hp->TryGetLocation(hLoc)) {
            hostDist = Dist3(myLoc, hLoc);
            hasHost = true;
        }
    }
    UE_LOGI("[B05-2] client profile sent map=%s at=(%.1f,%.1f,%.1f) hasHost=%d hostDist=%.1f cm",
            WI::IsInCavesWorld() ? "sl_caves" : "untitled_1",
            myLoc.X, myLoc.Y, myLoc.Z, hasHost ? 1 : 0, hostDist);
}

// ============================================================================
// Mode 3: Mid-travel join (host enters sl_caves while client loads untitled_1)
// ============================================================================
enum class M3H { WaitConn, Travel, WaitArrive, Done };
M3H      g_m3h = M3H::WaitConn;
uint64_t g_m3hAt = 0;
void*    g_m3hWorld = nullptr;

void TickMode3Host(coop::net::Session& s) {
    const uint64_t now = NowMs();
    switch (g_m3h) {
    case M3H::WaitConn:
        if (!s.IsSlotConnected(1)) return;
        if (g_m3hAt == 0) { g_m3hAt = now; return; }
        if (now - g_m3hAt < 1000) return;
        g_m3hWorld = WI::CurrentWorld();
        UE_LOGI("[B05-3] host triggering sl_caves mid-join (slot1 worldReady=%d)",
                s.IsSlotWorldReady(1) ? 1 : 0);
        AT::DevTriggerTravel(L"sl_caves");
        g_m3h = M3H::Travel;
        g_m3hAt = now;
        break;
    case M3H::Travel:
        if (!WI::IsInCavesWorld() || WI::CurrentWorld() == g_m3hWorld || !HostSettled(s, true)) return;
        g_m3h = M3H::WaitArrive;
        g_m3hAt = now;
        break;
    case M3H::WaitArrive: {
        if (now - g_m3hAt < 4000) return;
        coop::RemotePlayer* cp = PL::Registry::Get().Puppet(1);
        ue_wrap::FVector cLoc{}, hLoc{};
        const bool haveC = cp && cp->valid() && cp->TryGetLocation(cLoc);
        const bool haveH = E::TryGetActorLocation(PL::Registry::Get().Local(), hLoc);
        const float dist = (haveC && haveH) ? Dist3(cLoc, hLoc) : -1.f;
        const bool ok = WI::IsInCavesWorld() && s.IsSlotWorldReady(1) && haveC && dist >= 0.f && dist < 50000.f;
        UE_LOGI("[B05-3] host DONE %s (inCaves=%d slot1Ready=%d havePuppet=%d dist=%.1f cm)",
                ok ? "PASS" : "FAIL", WI::IsInCavesWorld() ? 1 : 0,
                s.IsSlotWorldReady(1) ? 1 : 0, haveC ? 1 : 0, dist);
        g_m3h = M3H::Done;
        break;
    }
    case M3H::Done:
        break;
    }
}

bool     g_m3cDone = false;
uint64_t g_m3cAt = 0;

void TickMode3Client() {
    if (g_m3cDone || !ClientSettled() || !WI::IsInCavesWorld()) return;
    const uint64_t now = NowMs();
    if (g_m3cAt == 0) { g_m3cAt = now; return; }
    if (now - g_m3cAt < 3000) return;
    coop::RemotePlayer* hp = PL::Registry::Get().Puppet(0);
    ue_wrap::FVector myLoc{}, hLoc{};
    const bool haveM = E::TryGetActorLocation(PL::Registry::Get().Local(), myLoc);
    const bool haveH = hp && hp->valid() && hp->TryGetLocation(hLoc);
    const float dist = (haveM && haveH) ? Dist3(myLoc, hLoc) : -1.f;
    const bool ok = WI::IsInCavesWorld() && haveH && dist >= 0.f && dist < 50000.f;
    UE_LOGI("[B05-3] client DONE %s map=sl_caves at=(%.1f,%.1f,%.1f) haveHost=%d hostDist=%.1f cm",
            ok ? "PASS" : "FAIL", myLoc.X, myLoc.Y, myLoc.Z, haveH ? 1 : 0, dist);
    g_m3cDone = true;
}

}  // namespace

void Tick(coop::net::Session& session) {
    const int mode = Mode();
    if (mode == 0 || !session.running()) return;
    const bool isHost = (session.role() == coop::net::Role::Host);
    if (mode == 1) {
        if (isHost) TickMode1Host(session);
        else        TickMode1Client();
    } else if (mode == 2) {
        if (isHost) TickMode2Host(session);
        else        TickMode2Client(session);
    } else if (mode == 3) {
        if (isHost) TickMode3Host(session);
        else        TickMode3Client();
    }
}

void OnDisconnect() {
    g_m1h = M1H::WaitInit; g_m1hAt = 0; g_m1hWorld = nullptr; g_m1UnauthOk = false;
    g_m1cLastWorld = nullptr; g_m1cVisits = 0; g_m1cDone = false;
    g_m1cDroneChecks = 0; g_m1cDroneSuppressed = 0;
    // Note: mode 2 HOST state intentionally survives client disconnect (WaitLeave1/WaitLeave2)!
    g_m2cReadyAt = 0; g_m2cLastTry = 0; g_m2cSent = false;
    g_m3h = M3H::WaitConn; g_m3hAt = 0; g_m3hWorld = nullptr;
    g_m3cDone = false; g_m3cAt = 0;
}

}  // namespace coop::dev::b05_drill
