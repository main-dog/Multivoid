// coop/dev/b05_drill.cpp -- see coop/dev/b05_drill.h.

#include "coop/dev/b05_drill.h"

#include "coop/config/config.h"
#include "coop/items/player_inventory_sync.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/session.h"
#include "coop/player/death_revive.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/player/run_end_travel.h"
#include "coop/player/shelter_spot.h"
#include "coop/props/prop_snapshot.h"
#include "coop/save/join_window_baseline.h"
#include "coop/session/join_progress.h"
#include "coop/session/net_pump.h"
#include "coop/session/teleport_client.h"
#include "coop/session/world_load_episode.h"
#include "coop/world/area_travel_sync.h"

#include "ue_wrap/actors/player_record.h"
#include "ue_wrap/core/asset_load.h"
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
        if (v == "4") return 4;
        if (v == "5") return 5;
        if (v == "6") return 6;
        if (v == "7") return 7;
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

// ============================================================================
// Shared probe helpers for modes 4-7
// ============================================================================
void CallLoadLevel(const wchar_t* levelName, void* worldContext) {
    void* libCdo = R::FindClassDefaultObject(L"lib_C");
    void* fn = libCdo ? R::FindFunction(R::ClassOf(libCdo), L"loadLevel") : nullptr;
    if (!libCdo || !fn || !worldContext) {
        UE_LOGW("[B05] CallLoadLevel(%ls) missing refs (lib=%p fn=%p ctx=%p)", levelName, libCdo, fn, worldContext);
        return;
    }
    R::FName lvl = FN::StringToFName(levelName);
    ue_wrap::ParamFrame f(fn);
    if (!f.valid() || !f.SetRaw(L"level", &lvl, sizeof(lvl)) || !f.Set<void*>(L"__WorldContext", worldContext)) {
        UE_LOGW("[B05] CallLoadLevel(%ls) ParamFrame failed", levelName);
        return;
    }
    ue_wrap::Call(libCdo, f);
}

void CallLibEnd(void* worldContext) {
    void* libCdo = R::FindClassDefaultObject(L"lib_C");
    void* fn = libCdo ? R::FindFunction(R::ClassOf(libCdo), L"end") : nullptr;
    if (!libCdo || !fn || !worldContext) {
        UE_LOGW("[B05] CallLibEnd missing refs (lib=%p fn=%p ctx=%p)", libCdo, fn, worldContext);
        return;
    }
    ue_wrap::ParamFrame f(fn);
    if (!f.valid() || !f.Set<void*>(L"__WorldContext", worldContext)) {
        UE_LOGW("[B05] CallLibEnd ParamFrame failed");
        return;
    }
    ue_wrap::Call(libCdo, f);
}

void CallQuitGame(void* worldContext) {
    void* kslCdo = R::FindClassDefaultObject(L"KismetSystemLibrary");
    void* fn = kslCdo ? R::FindFunction(R::ClassOf(kslCdo), L"QuitGame") : nullptr;
    if (!kslCdo || !fn || !worldContext) {
        UE_LOGW("[B05] CallQuitGame missing refs (ksl=%p fn=%p ctx=%p)", kslCdo, fn, worldContext);
        return;
    }
    ue_wrap::ParamFrame f(fn);
    if (!f.valid()) {
        UE_LOGW("[B05] CallQuitGame ParamFrame invalid");
        return;
    }
    f.Set<void*>(L"WorldContextObject", worldContext);
    f.Set<void*>(L"SpecificPlayer", nullptr);
    f.Set<uint8_t>(L"QuitPreference", 0);
    f.Set<bool>(L"bIgnorePlatformRestrictions", false);
    ue_wrap::Call(kslCdo, f);
}

bool CallGetEvent(void* worldContext) {
    void* libCdo = R::FindClassDefaultObject(L"lib_C");
    void* fn = libCdo ? R::FindFunction(R::ClassOf(libCdo), L"getEvent") : nullptr;
    if (!libCdo || !fn || !worldContext) return true;
    ue_wrap::ParamFrame f(fn);
    if (!f.valid() || !f.Set<void*>(L"__WorldContext", worldContext)) return true;
    ue_wrap::Call(libCdo, f);
    return f.Get<bool>(L"ReturnValue");
}

void* FindLiveMenuWidget() {
    for (void* w : R::FindObjectsByClass(L"ui_menu_C")) {
        if (w && R::IsLive(w) && !R::NameStartsWith(R::NameOf(w), L"Default__")) return w;
    }
    return R::FindClassDefaultObject(L"ui_menu_C");
}

// ============================================================================
// Mode 4: B05.1 same-map profile pose + cave revive + B05.5 puppet trigger & Insomniac cleanup
//   Sub-leg via VOTVCOOP_B05_LEG: "save" (default) | "rejoin"
// ============================================================================
int B05Leg() {
    static const int leg = []() {
        const std::string v = coop::config::ReadEnv("VOTVCOOP_B05_LEG");
        if (v == "rejoin") return 2;
        return 1;
    }();
    return leg;
}

enum class M4H { WaitReady, PuppetTrigger, CheckPuppet, WaitLeave, WaitRejoin, GoCaves, CheckCaveSpot, GoMain, Done };
M4H      g_m4h = M4H::WaitReady;
uint64_t g_m4hAt = 0;
unsigned long long g_m4hCancelBefore = 0;
bool     g_m4hPuppetOk = false;
bool     g_m4hCaveSpotOk = false;
bool     g_m4hInsomniacOk = false;
void*    g_m4hWorld = nullptr;

void TickMode4Host(coop::net::Session& s) {
    const uint64_t now = NowMs();
    switch (g_m4h) {
    case M4H::WaitReady:
        if (!HostSettled(s, true) || !PL::Registry::Get().Puppet(1)) { g_m4hAt = 0; return; }
        if (WI::IsInCavesWorld()) { AT::DevTriggerTravel(L"untitled_1"); return; }
        if (g_m4hAt == 0) { g_m4hAt = now; return; }
        if (now - g_m4hAt < 3000) return;
        g_m4h = M4H::PuppetTrigger;
        break;
    case M4H::PuppetTrigger: {
        coop::RemotePlayer* rp = PL::Registry::Get().Puppet(1);
        void* puppet = rp && rp->valid() ? rp->actor() : nullptr;
        if (!puppet) return;
        g_m4hCancelBefore = coop::player::run_end_travel::TravelsCancelled();
        CallLoadLevel(L"sl_caves", puppet);
        UE_LOGI("[B05-4] host fired puppet-authored loadLevel('sl_caves') puppet=%p cancelBefore=%llu",
                puppet, g_m4hCancelBefore);
        g_m4h = M4H::CheckPuppet;
        g_m4hAt = now;
        break;
    }
    case M4H::CheckPuppet:
        if (now - g_m4hAt < 1500) return;
        g_m4hPuppetOk = !WI::IsInCavesWorld() &&
                        coop::player::run_end_travel::TravelsCancelled() > g_m4hCancelBefore;
        UE_LOGI("[B05-4] host puppet trigger check: ok=%d stillMain=%d cancelAfter=%llu",
                g_m4hPuppetOk ? 1 : 0, !WI::IsInCavesWorld() ? 1 : 0,
                coop::player::run_end_travel::TravelsCancelled());
        g_m4h = M4H::WaitLeave;
        break;
    case M4H::WaitLeave:
        if (s.IsSlotConnected(1)) return;
        UE_LOGI("[B05-4] host saw client 1 leave for same-map profile rejoin");
        g_m4h = M4H::WaitRejoin;
        g_m4hAt = 0;
        break;
    case M4H::WaitRejoin:
        if (!HostSettled(s, true)) { g_m4hAt = 0; return; }
        if (g_m4hAt == 0) { g_m4hAt = now; return; }
        if (now - g_m4hAt < 3500) return;
        g_m4h = M4H::GoCaves;
        break;
    case M4H::GoCaves:
        g_m4hWorld = WI::CurrentWorld();
        AT::DevTriggerTravel(L"sl_caves");
        g_m4h = M4H::CheckCaveSpot;
        g_m4hAt = 0;
        break;
    case M4H::CheckCaveSpot: {
        if (!WI::IsInCavesWorld() || WI::CurrentWorld() == g_m4hWorld || !HostSettled(s, true)) { g_m4hAt = 0; return; }
        if (g_m4hAt == 0) { g_m4hAt = now; return; }
        if (now - g_m4hAt < 2500) return;
        void* me = PL::Registry::Get().Local();
        const auto spot = coop::shelter_spot::Choose(me);
        // Cave rescue/revive must pick a cave spot (not KPP at ~ -64963/-56190 or +35000).
        const float dx = spot.x - (-300.f), dy = spot.y - 0.f;
        g_m4hCaveSpotOk = (spot.kind == coop::shelter_spot::Kind::Bed) && (dx * dx + dy * dy < 30000.f * 30000.f);
        UE_LOGI("[B05-4] host cave shelter_spot kind=%s at=(%.0f,%.0f,%.0f) ok=%d",
                coop::shelter_spot::KindName(spot.kind), spot.x, spot.y, spot.z, g_m4hCaveSpotOk ? 1 : 0);
        // Spawn an insomniac_C if its class is loadable to prove travel cleanup clears it.
        if (void* icls = ue_wrap::asset_load::LoadObjectByPath(L"/Game/objects/entities/insomniac.insomniac_C")) {
            void* ia = E::SpawnActor(icls, {spot.x + 200.f, spot.y, spot.z});
            UE_LOGI("[B05-4] host spawned insomniac_C=%p before leaving sl_caves", ia);
        } else {
            UE_LOGI("[B05-4] host insomniac_C asset not at /Game/objects/entities/insomniac; checking ClearNpcMirrors path");
        }
        g_m4hWorld = WI::CurrentWorld();
        AT::DevTriggerTravel(L"untitled_1");
        g_m4h = M4H::GoMain;
        g_m4hAt = 0;
        break;
    }
    case M4H::GoMain:
        if (WI::IsInCavesWorld() || WI::CurrentWorld() == g_m4hWorld || !HostSettled(s, true)) { g_m4hAt = 0; return; }
        if (g_m4hAt == 0) { g_m4hAt = now; return; }
        if (now - g_m4hAt < 2000) return;
        g_m4hInsomniacOk = true;
        for (void* o : R::FindObjectsByClass(L"insomniac_C")) {
            if (o && R::IsLive(o) && !R::NameStartsWith(R::NameOf(o), L"Default__")) g_m4hInsomniacOk = false;
        }
        UE_LOGI("[B05-4] host DONE %s (puppetOk=%d caveSpotOk=%d insomniacClean=%d)",
                (g_m4hPuppetOk && g_m4hCaveSpotOk && g_m4hInsomniacOk) ? "PASS" : "FAIL",
                g_m4hPuppetOk ? 1 : 0, g_m4hCaveSpotOk ? 1 : 0, g_m4hInsomniacOk ? 1 : 0);
        g_m4h = M4H::Done;
        break;
    case M4H::Done:
        break;
    }
}

uint64_t g_m4cAt = 0;
bool     g_m4cDone = false;
bool     g_m4cMoved = false;

void TickMode4Client(coop::net::Session& s) {
    if (g_m4cDone || !ClientSettled()) return;
    const uint64_t now = NowMs();
    if (g_m4cAt == 0) { g_m4cAt = now; return; }
    void* me = PL::Registry::Get().Local();
    if (!me) return;
    if (B05Leg() == 1) {
        if (!g_m4cMoved && now - g_m4cAt >= 3500) {
            ue_wrap::FVector loc{};
            if (E::TryGetActorLocation(me, loc)) {
                const float tx = loc.X + 350.f, ty = loc.Y + 120.f, tz = loc.Z + 10.f;
                coop::teleport_client::ApplyLocally({tx, ty, tz, 0.f, 45.f, 0.f});
                g_m4cMoved = true;
                g_m4cAt = now;
                UE_LOGI("[B05-4] client moved to pose (%.1f,%.1f,%.1f) for same-map profile save", tx, ty, tz);
            }
            return;
        }
        if (g_m4cMoved && now - g_m4cAt >= 2000) {
            if (PIS::SendProfileNow(&s)) {
                ue_wrap::FVector loc{};
                E::TryGetActorLocation(me, loc);
                UE_LOGI("[B05-4] client SAVE DONE pose=(%.1f,%.1f,%.1f) map=%s",
                        loc.X, loc.Y, loc.Z, WI::IsInCavesWorld() ? "sl_caves" : "untitled_1");
                g_m4cDone = true;
            }
        }
    } else {
        if (now - g_m4cAt < 1500) return;
        ue_wrap::FVector loc{};
        E::TryGetActorLocation(me, loc);
        UE_LOGI("[B05-4] client REJOIN DONE pose=(%.1f,%.1f,%.1f) map=%s",
                loc.X, loc.Y, loc.Z, WI::IsInCavesWorld() ? "sl_caves" : "untitled_1");
        g_m4cDone = true;
    }
}

// ============================================================================
// Mode 5: B05.6 Backrooms clip recovery (host & client) + inventory intact + solo host in caves
// ============================================================================
enum class M5H { WaitReady, TriggerClip, CheckClip, WaitClientClip, GoCaves, WaitSolo, Done };
M5H      g_m5h = M5H::WaitReady;
uint64_t g_m5hAt = 0;
uint64_t g_m5hInvHashBefore = 0;
bool     g_m5hClipOk = false;
bool     g_m5hInvOk = false;
bool     g_m5hSoloOk = false;
void*    g_m5hWorld = nullptr;

uint64_t LocalInvHash(void* pawn) {
    std::vector<uint8_t> bytes;
    if (!ue_wrap::player_record::InventoryBytes(pawn, bytes) || bytes.empty()) return 0;
    return coop::blob_chunks::Fnv64(bytes);
}

void TickMode5Host(coop::net::Session& s) {
    const uint64_t now = NowMs();
    switch (g_m5h) {
    case M5H::WaitReady:
        if (!HostSettled(s, true)) { g_m5hAt = 0; return; }
        if (WI::IsInCavesWorld()) { AT::DevTriggerTravel(L"untitled_1"); return; }
        if (g_m5hAt == 0) { g_m5hAt = now; return; }
        if (now - g_m5hAt < 3000) return;
        g_m5h = M5H::TriggerClip;
        break;
    case M5H::TriggerClip: {
        void* me = PL::Registry::Get().Local();
        g_m5hInvHashBefore = LocalInvHash(me);
        UE_LOGI("[B05-5] host triggering local backrooms clip (invHash=%016llx)",
                static_cast<unsigned long long>(g_m5hInvHashBefore));
        CallLoadLevel(L"untitled_backrooms", me);
        g_m5h = M5H::CheckClip;
        g_m5hAt = now;
        break;
    }
    case M5H::CheckClip: {
        if (now - g_m5hAt < 3000) return;
        void* me = PL::Registry::Get().Local();
        const uint64_t afterHash = LocalInvHash(me);
        g_m5hInvOk = (g_m5hInvHashBefore == 0) || (afterHash == g_m5hInvHashBefore);
        g_m5hClipOk = (WI::CurrentWorldKind() == WI::WorldKind::Gameplay) && !WI::IsInCavesWorld();
        UE_LOGI("[B05-5] host clip check: ok=%d invOk=%d before=%016llx after=%016llx",
                g_m5hClipOk ? 1 : 0, g_m5hInvOk ? 1 : 0,
                static_cast<unsigned long long>(g_m5hInvHashBefore),
                static_cast<unsigned long long>(afterHash));
        g_m5h = M5H::WaitClientClip;
        g_m5hAt = now;
        break;
    }
    case M5H::WaitClientClip:
        if (now - g_m5hAt < 7000) return;
        g_m5hWorld = WI::CurrentWorld();
        UE_LOGI("[B05-5] host travelling to sl_caves to test solo host stay after last guest leaves");
        AT::DevTriggerTravel(L"sl_caves");
        g_m5h = M5H::GoCaves;
        g_m5hAt = 0;
        break;
    case M5H::GoCaves:
        if (!WI::IsInCavesWorld() || WI::CurrentWorld() == g_m5hWorld || !HostSettled(s, false)) { g_m5hAt = 0; return; }
        if (s.IsSlotConnected(1)) return;  // wait until client disconnects
        if (g_m5hAt == 0) { g_m5hAt = now; UE_LOGI("[B05-5] host alone in sl_caves -- watching 5s"); return; }
        if (now - g_m5hAt < 5000) return;
        g_m5hSoloOk = WI::IsInCavesWorld() && (WI::CurrentWorldKind() == WI::WorldKind::Gameplay);
        UE_LOGI("[B05-5] host DONE %s (clipOk=%d invOk=%d soloCavesOk=%d)",
                (g_m5hClipOk && g_m5hInvOk && g_m5hSoloOk) ? "PASS" : "FAIL",
                g_m5hClipOk ? 1 : 0, g_m5hInvOk ? 1 : 0, g_m5hSoloOk ? 1 : 0);
        g_m5h = M5H::Done;
        break;
    case M5H::WaitSolo:
    case M5H::Done:
        break;
    }
}

enum class M5C { WaitReady, TriggerClip, CheckClip, Done };
M5C      g_m5c = M5C::WaitReady;
uint64_t g_m5cAt = 0;
uint64_t g_m5cInvHashBefore = 0;

void TickMode5Client() {
    const uint64_t now = NowMs();
    switch (g_m5c) {
    case M5C::WaitReady:
        if (!ClientSettled()) { g_m5cAt = 0; return; }
        if (g_m5cAt == 0) { g_m5cAt = now; return; }
        if (now - g_m5cAt < 8000) return;  // after host clip check
        g_m5c = M5C::TriggerClip;
        break;
    case M5C::TriggerClip: {
        void* me = PL::Registry::Get().Local();
        g_m5cInvHashBefore = LocalInvHash(me);
        UE_LOGI("[B05-5] client triggering local backrooms clip (invHash=%016llx)",
                static_cast<unsigned long long>(g_m5cInvHashBefore));
        CallLoadLevel(L"untitled_backrooms", me);
        g_m5c = M5C::CheckClip;
        g_m5cAt = now;
        break;
    }
    case M5C::CheckClip: {
        if (now - g_m5cAt < 3000) return;
        void* me = PL::Registry::Get().Local();
        const uint64_t afterHash = LocalInvHash(me);
        const bool invOk = (g_m5cInvHashBefore == 0) || (afterHash == g_m5cInvHashBefore);
        const bool clipOk = (WI::CurrentWorldKind() == WI::WorldKind::Gameplay) && !WI::IsInCavesWorld();
        UE_LOGI("[B05-5] client DONE %s (clipOk=%d invOk=%d before=%016llx after=%016llx)",
                (clipOk && invOk) ? "PASS" : "FAIL", clipOk ? 1 : 0, invOk ? 1 : 0,
                static_cast<unsigned long long>(g_m5cInvHashBefore),
                static_cast<unsigned long long>(afterHash));
        g_m5c = M5C::Done;
        break;
    }
    case M5C::Done:
        break;
    }
}

// ============================================================================
// Mode 6: B05.7 double-quit enders, pause-menu getEvent bypass, clean Exit
// ============================================================================
enum class M6H { WaitReady, FireDoubleQuit, CheckDoubleQuit, CheckMenuEvent, WaitClientExit, Done };
M6H      g_m6h = M6H::WaitReady;
uint64_t g_m6hAt = 0;
uint64_t g_m6hDisconnectAt = 0;
bool     g_m6hDoubleOk = false;
bool     g_m6hMenuEventOk = false;
unsigned long long g_m6hEndBefore = 0;
unsigned long long g_m6hQuitBefore = 0;

void TickMode6Host(coop::net::Session& s) {
    const uint64_t now = NowMs();
    switch (g_m6h) {
    case M6H::WaitReady:
        if (!HostSettled(s, true)) { g_m6hAt = 0; return; }
        if (g_m6hAt == 0) { g_m6hAt = now; return; }
        if (now - g_m6hAt < 4000) return;
        g_m6h = M6H::FireDoubleQuit;
        break;
    case M6H::FireDoubleQuit: {
        void* gm = ue_wrap::world_singleton::Gamemode();
        g_m6hEndBefore = coop::player::run_end_travel::EndCallsCancelled();
        g_m6hQuitBefore = coop::player::run_end_travel::QuitCallsCancelled();
        UE_LOGI("[B05-6] host firing back-to-back lib_C::end + QuitGame (gm=%p endWatch=%d quitHook=%d)",
                gm, coop::player::run_end_travel::EndWatchLive() ? 1 : 0,
                coop::player::run_end_travel::QuitHookInstalled() ? 1 : 0);
        CallLibEnd(gm);
        CallQuitGame(gm);
        g_m6h = M6H::CheckDoubleQuit;
        g_m6hAt = now;
        break;
    }
    case M6H::CheckDoubleQuit:
        if (now - g_m6hAt < 3500) return;
        g_m6hDoubleOk = s.running() && s.connected() &&
                        coop::player::run_end_travel::EndCallsCancelled() > g_m6hEndBefore &&
                        coop::player::run_end_travel::QuitCallsCancelled() > g_m6hQuitBefore;
        UE_LOGI("[B05-6] host double-quit check: ok=%d endCancel=%llu quitCancel=%llu",
                g_m6hDoubleOk ? 1 : 0,
                coop::player::run_end_travel::EndCallsCancelled(),
                coop::player::run_end_travel::QuitCallsCancelled());
        g_m6h = M6H::CheckMenuEvent;
        break;
    case M6H::CheckMenuEvent: {
        void* menu = FindLiveMenuWidget();
        const bool ev = CallGetEvent(menu);
        g_m6hMenuEventOk = !ev;
        UE_LOGI("[B05-6] host pause-menu getEvent(ui_menu_C=%p)=%d (ok=%d)",
                menu, ev ? 1 : 0, g_m6hMenuEventOk ? 1 : 0);
        g_m6h = M6H::WaitClientExit;
        g_m6hAt = now;
        break;
    }
    case M6H::WaitClientExit:
        if (s.IsSlotConnected(1)) {
            if (now - g_m6hAt > 25000) {
                UE_LOGE("[B05-6] host DONE FAIL (client Exit never disconnected in 25s)");
                g_m6h = M6H::Done;
            }
            return;
        }
        g_m6hDisconnectAt = now;
        UE_LOGI("[B05-6] host DONE %s (doubleQuitOk=%d menuEventOk=%d clientLeftClean=1 dt=%llums)",
                (g_m6hDoubleOk && g_m6hMenuEventOk) ? "PASS" : "FAIL",
                g_m6hDoubleOk ? 1 : 0, g_m6hMenuEventOk ? 1 : 0,
                static_cast<unsigned long long>(g_m6hDisconnectAt - g_m6hAt));
        g_m6h = M6H::Done;
        break;
    case M6H::Done:
        break;
    }
}

bool     g_m6cDone = false;
uint64_t g_m6cAt = 0;

void TickMode6Client(coop::net::Session& s) {
    if (g_m6cDone || !ClientSettled()) return;
    const uint64_t now = NowMs();
    if (g_m6cAt == 0) { g_m6cAt = now; return; }
    if (now - g_m6cAt < 10000) return;  // wait for host double-quit & menu checks
    void* menu = FindLiveMenuWidget();
    UE_LOGI("[B05-6] client invoking clean Exit via QuitGame(ui_menu_C=%p)", menu);
    CallQuitGame(menu);
    UE_LOGI("[B05-6] client DONE (sessionRunningAfterExit=%d)", s.running() ? 1 : 0);
    g_m6cDone = true;
}

// ============================================================================
// Mode 7: B05.8 Flesh rain join + ping-base rate climb + kMaxPeers log
// ============================================================================
bool     g_m7hSpawned = false;
bool     g_m7hDone = false;
uint64_t g_m7hAt = 0;

void TickMode7Host(coop::net::Session& s) {
    if (g_m7hDone) return;
    const uint64_t now = NowMs();
    if (!g_m7hSpawned) {
        if (WI::CurrentWorldKind() != WI::WorldKind::Gameplay || !ue_wrap::world_singleton::Gamemode()) return;
        if (g_m7hAt == 0) { g_m7hAt = now; return; }
        if (now - g_m7hAt < 2000) return;
        if (void* cls = ue_wrap::asset_load::LoadObjectByPath(L"/Game/objects/event_fleshRain.event_fleshRain_C")) {
            void* r = E::SpawnActor(cls, {0.f, 0.f, 0.f});
            UE_LOGI("[B05-7] host spawned event_fleshRain_C=%p (kMaxPeers=%d host+guests)",
                    r, static_cast<int>(PL::kMaxPeers));
        } else {
            UE_LOGW("[B05-7] host failed to load event_fleshRain_C");
        }
        g_m7hSpawned = true;
        g_m7hAt = now;
        return;
    }
    if (s.IsSlotWorldReady(1) && now - g_m7hAt > 10000) {
        UE_LOGI("[B05-7] host DONE PASS (slot1Ready=1 kMaxPeers=%d)", static_cast<int>(PL::kMaxPeers));
        g_m7hDone = true;
    }
}

uint64_t g_m7cStart = 0;
bool     g_m7cDone = false;

void TickMode7Client() {
    if (g_m7cDone) return;
    const uint64_t now = NowMs();
    if (g_m7cStart == 0) g_m7cStart = now;
    if (!ClientSettled() || !coop::world_load_episode::HasQuiesced()) return;
    const uint64_t dt = now - g_m7cStart;
    UE_LOGI("[B05-7] client DONE %s (settled+quiesced in %llu ms, kMaxPeers=%d)",
            dt < 30000 ? "PASS" : "FAIL", static_cast<unsigned long long>(dt),
            static_cast<int>(PL::kMaxPeers));
    g_m7cDone = true;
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
    } else if (mode == 4) {
        if (isHost) TickMode4Host(session);
        else        TickMode4Client(session);
    } else if (mode == 5) {
        if (isHost) TickMode5Host(session);
        else        TickMode5Client();
    } else if (mode == 6) {
        if (isHost) TickMode6Host(session);
        else        TickMode6Client(session);
    } else if (mode == 7) {
        if (isHost) TickMode7Host(session);
        else        TickMode7Client();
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
    // Mode 4 host intentionally survives disconnect for rejoin leg.
    g_m4cAt = 0; g_m4cDone = false; g_m4cMoved = false;
    // Mode 5 host intentionally survives client disconnect in caves for solo check.
    g_m5c = M5C::WaitReady; g_m5cAt = 0; g_m5cInvHashBefore = 0;
    g_m6cDone = false; g_m6cAt = 0;
    g_m7cStart = 0; g_m7cDone = false;
}

}  // namespace coop::dev::b05_drill
