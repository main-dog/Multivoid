// coop/player/run_end_travel.cpp -- which trip to the main menu is the game ending the run.
// The shape is in the header; the census and the verdicts are here, beside the code that runs
// them.

// The nine sites that name "menu" with a literal, read off the cooked blueprints -- a FLOOR,
// not a count, because eight more pass the level at runtime and one of those is a level-placed
// instance variable no cook census can read, which is why this seam judges the name it is
// actually called with: `mainPlayer_C`'s uber (the death chain,
// the only one that sets `dead`); `ui_menu_C` (the player's own quit); `ui_disclaimer_C` twice
// (before any session); and five in-world run-endings that end a run without ever touching the
// flag -- `gameover_C` (spawned by `theEvil_C` and `ui_badSun_C`), `npc_angryErieFlesh_C`,
// `birch_C`, `SKEL_C` and `tutorWall_spikes_C`. The five are what the field reported as "a death
// sent everyone to the menu": to a player they are a black screen and ten seconds, exactly like
// dying.

#include "coop/player/run_end_travel.h"

#include "coop/comms/chat_feed.h"
#include "coop/config/config.h"
#include "coop/config/config_registry.h"
#include "coop/element/mirror_managers.h"
#include "coop/element/npc.h"
#include "coop/element/registry.h"
#include "coop/net/session.h"
#include "coop/player/death_revive.h"
#include "coop/player/players_registry.h"
#include "coop/world/area_travel_sync.h"
#include "coop/world/evil_ending.h"
#include "coop/session/net_pump.h"
#include "ue_wrap/core/component_calls.h"
#include "ue_wrap/core/field_io.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/world/world_singleton.h"

#include <windows.h>

#include <atomic>
#include <string>

namespace coop::player::run_end_travel {
namespace {

namespace R  = ue_wrap::reflection;
namespace sg = ue_wrap::script_gate;
namespace UH = ue_wrap::ufunction_hook;

// The single travel author in the game: lib_C::loadLevel. A NAME watch rather than an exact one,
// because `lib_C` is a BlueprintFunctionLibrary whose class loads with the first level and whose
// UFunction address is not stable across a level reload; the name matches whatever declares it.
UE_FACT_FN(kRowLoadLevel, "run_end_travel", nullptr, L"loadLevel", AnyClass);
constexpr int kLoadLevelTag = 0x52554E45;  // 'RUNE'
UE_FACT_FN(kRowGetEvent, "run_end_travel", L"lib_C", L"getEvent", Declared);
constexpr int kGetEventTag = 0x52554E47;   // 'RUNG'
UE_FACT_FN(kRowLibEnd, "run_end_travel", L"lib_C", L"end", Declared);
constexpr int kLibEndTag = 0x52554E44;     // 'RUND'
UE_FACT_FN(kRowQuitGame, "run_end_travel", L"KismetSystemLibrary", L"QuitGame", Declared);

// The level every run-ending travel names, and the main gameplay map.
constexpr const wchar_t* kMenuLevel = L"menu";
constexpr const wchar_t* kMainMap = L"untitled_1";

// The class that owns the travel author, and the discriminator against its namesake.
constexpr const wchar_t* kTravelAuthorClass = L"lib_C";

// The one author allowed to reach the menu from inside a session: the pause menu's own quit.
// The discrimination has to happen here because the author is a PARAMETER of `loadLevel` -- all
// 26 sites pass `this` as `__WorldContext` -- and it is gone one hop later, where `transition`
// calls `OpenLevel` with the gamemode.
constexpr const wchar_t* kQuitAuthorClass = L"ui_menu_C";

std::atomic<coop::net::Session*> g_session{nullptr};
std::atomic<bool> g_watchInstalled{false};
std::atomic<bool> g_getEventWatchInstalled{false};
std::atomic<bool> g_endWatchInstalled{false};
// The watch is REGISTERED (above) and then goes LIVE when the gate resolves its name. One-way: a
// resolved watch does not come undone. Atomic because Install may be called off the game thread.
std::atomic<bool> g_seamLive{false};
std::atomic<bool> g_getEventSeamLive{false};
std::atomic<bool> g_endSeamLive{false};
std::atomic<bool> g_quitHookInstalled{false};
std::atomic<bool> g_quitHookFailed{false};
int32_t           g_quitWorldCtxOff = -1;
std::atomic<bool> g_playerExitStopped{false};

// NEITHER AUTHOR CLASS IS RESOLVED AHEAD OF THE QUESTION, and that is the whole of this seam's
// readiness. Both are compared BY NAME against an object that is in front of us -- the function's
// outer, the travel's author -- so the class it names is loaded by the very fact that we are
// being asked about it. The pointer version had to find `ui_menu_C` before it could judge
// anything, which is a widget class that loads late: measured at 500 ms after a CLIENT's pawn
// first ticked and 344 ms after a host's, a span in which a death was not armed and
// the pump's flee ended the session for everyone. It also had to be thrown away per session and
// re-found, because a blueprint class dies with its world and its address is recycled -- a stale
// one refused the player's own quit, which is the one outcome this seam must never produce. A
// name cannot go stale and needs no cache, and the cost moves from a throttled full-array scan
// per session to one name compare per `loadLevel` call, of which a whole run sees about two.

std::atomic<unsigned long long> g_seen{0};
std::atomic<unsigned long long> g_menuSeen{0};
std::atomic<unsigned long long> g_cancelled{0};
std::atomic<unsigned long long> g_endSeen{0};
std::atomic<unsigned long long> g_endCancelled{0};
std::atomic<unsigned long long> g_quitSeen{0};
std::atomic<unsigned long long> g_quitCancelled{0};

// Rate latch for the sub-level lines: a trigger volume can fire its travel more than once.
unsigned long long g_subLevelLogged = 0;

// insomniac_C and skullzone_C blank GameInstance.slotName before travelling; cache the last non-empty value.
std::wstring g_slotName;
unsigned long long g_slotNameNextMs = 0;

int32_t SlotNameOffset(void* gameInstance) {
    if (!gameInstance) return -1;
    void* cls = R::ClassOf(gameInstance);
    // 0.10.0_2 uses loadedSlotName (0.9.0n used slotName).
    const int32_t off = R::FindPropertyOffset(cls, L"loadedSlotName");
    if (off >= 0) return off;
    return R::FindPropertyOffset(cls, L"slotName");
}

constexpr const wchar_t* kTripAuthors[] = {L"puddle_C", L"insomniac_C"};

bool IsOrDerivesFromNamed(void* obj, const wchar_t* className);

bool IsTripAuthor(void* author) {
    for (const wchar_t* c : kTripAuthors)
        if (IsOrDerivesFromNamed(author, c)) return true;
    return false;
}

void RefuseSubLevelTravel(const R::FName& level, void* author) {
    g_cancelled.fetch_add(1, std::memory_order_relaxed);
    const bool isLocalClip = author && author == coop::players::Registry::Get().Local();
    coop::death_revive::NoteSubLevelTravelRefused(isLocalClip);
    const unsigned long long n = ++g_subLevelLogged;
    const bool say = n <= 8 || (n % 50) == 0;
    if (say)
        UE_LOGW("run_end_travel: REFUSED lib_C::loadLevel(\"%ls\") authored by %ls (#%llu) -- a session holds "
                "one world, so the player stays in it", R::ToString(level).c_str(), R::ClassNameOf(author).c_str(), n);
    void* const trip = IsTripAuthor(author) ? author : nullptr;
    const int32_t tripIdx = trip ? R::InternalIndexOf(trip) : -1;
    ue_wrap::game_thread::Post([say, trip, tripIdx] {
        if (trip && R::IsLiveByIndex(trip, tripIdx) && IsTripAuthor(trip)) {
            const auto eid = coop::element::Registry::Get().EidForActor(trip);
            if (eid != coop::element::kInvalidId) {
                if (auto* m = coop::element::NpcMirrors().Get(eid); m && m->IsMirror()) {
                    auto drained = coop::element::NpcMirrors().Take(eid);
                    UE_LOGI("run_end_travel: unlinked NPC mirror eid=%u before destroying %ls",
                            static_cast<unsigned>(eid), R::ClassNameOf(trip).c_str());
                }
            }
            const bool ended = ue_wrap::component_calls::CallParamlessNamed(trip, L"K2_DestroyActor");
            UE_LOGI("run_end_travel: the %ls that came for the player ended with its trip ok=%d",
                    R::ClassNameOf(trip).c_str(), ended ? 1 : 0);
        }
        void* gi = ue_wrap::world_singleton::GameInstance();
        const int32_t off = gi ? SlotNameOffset(gi) : -1;
        if (off >= 0 && !g_slotName.empty() && ue_wrap::field_io::ReadFStringAt(gi, off).empty()) {
            const bool ok = ue_wrap::field_io::WriteFStringField(gi, off, g_slotName);
            UE_LOGI("run_end_travel: restored blanked GameInstance.slotName ok=%d", ok ? 1 : 0);
        }
        if (say)
            coop::chat_feed::Push(L"That way is closed while playing together.", coop::chat_feed::Keep::Transient);
    });
}

// One-shot warnings, so a permanent shortfall says so once instead of once per travel.
bool g_saidNoRevive = false;
bool g_saidNoParams = false;

// Does `obj`'s class chain reach a class of this NAME? The quit menu is one exact class today;
// the walk costs nothing on a travel and survives a recook that subclasses it. By name because
// the alternative is holding the class, and this seam holds nothing (see the note above the
// counters).
bool IsOrDerivesFromNamed(void* obj, const wchar_t* className) {
    if (!obj || !className) return false;
    void* c = R::ClassOf(obj);
    for (int hops = 0; c && hops < 16; ++hops) {
        if (R::NameEquals(R::NameOf(c), className)) return true;
        c = R::SuperStructOf(c);
    }
    return false;
}

// A menu travel this seam lets through ends the session at the decision, before the travel runs:
// the network first, then the world, so the menu world's own start-up (its gamemode rebuilds the
// player's carried items and destroys the spawns) never reaches the wire. The decision is recorded
// here and the work is posted as this seam's own task, which runs at the next outermost
// ProcessEvent of the same frame: the call is inside the VM's body loop, where a teardown would
// run ~200 ms of Stop under the gate's firewall, and a pump-rate flag could lose the race with
// the travel, one or two frames after a click. `what` names the verdict in the log.
void EndSessionAtDecision(const char* what) {
    static const bool sRed = coop::config::ResolveFlag(::coop::config_registry::rows::quit_decision_red);
    if (sRed) return;
    UE_LOGI("run_end_travel: the session ends before the travel (%s)", what);
    ue_wrap::game_thread::Post([] {
        auto* s = g_session.load(std::memory_order_acquire);
        if (s && s->running())
            coop::net_pump::FleeAfterNativeMenuTravel(
                *s, "left at the quit decision -- the session stops before the menu travel");
    });
}

void StopSessionOnceForPlayerExit(coop::net::Session* s, const char* via) {
    if (g_playerExitStopped.exchange(true, std::memory_order_acq_rel)) return;
    if (s && s->running()) {
        UE_LOGI("run_end_travel: player Exit (%s) -- stopping session cleanly before process exits", via);
        s->Stop();
    }
}

// The verdict, at the body's entry, on the game thread (the gate skips and counts any off-thread
// match). Every early Run is the fail-closed direction the death arc chose: a player who reaches
// the menu is recoverable, a player stranded in a world we refused to leave is not.
sg::Verdict OnLoadLevelPre(const sg::Call& call) {
    g_seen.fetch_add(1, std::memory_order_relaxed);
    if (!call.locals || !call.function) return sg::Verdict::Run;

    // TWO blueprints declare a function called `loadLevel`: lib_C's, the game's only travel
    // author, and waterVolume_basementFlooder_C's, which takes a float and floods a basement. A
    // name watch sees both -- measured on the first run of this seam, which logged the second one
    // as a resolve failure -- so the OWNER decides, every call, by its own name. That also settles
    // the recycled-address question the header raises about a name watch: lib_C declares exactly
    // one loadLevel, so owner plus name identify the function whatever its address, and the cached
    // offsets cannot be carried into a stranger's frame.
    void* owner = R::OuterOf(call.function);
    if (!owner || !R::NameEquals(R::NameOf(owner), kTravelAuthorClass)) return sg::Verdict::Run;

    static void*   sFn = nullptr;
    static int32_t sLevelOff = -1;
    static int32_t sAuthorOff = -1;
    if (call.function != sFn) {
        sFn = call.function;
        sLevelOff  = R::FindParamOffset(call.function, L"level");
        sAuthorOff = R::FindParamOffset(call.function, L"__WorldContext");
        if ((sLevelOff < 0 || sAuthorOff < 0) && !g_saidNoParams) {
            // The travel author's own parameters going missing is a game update renaming them,
            // and every menu travel would pass unjudged -- the pre-fix behaviour, silently.
            g_saidNoParams = true;
            UE_LOGE("run_end_travel: %ls::loadLevel's parameters did not resolve (level=%d "
                    "__WorldContext=%d) -- every menu travel now passes through unjudged",
                    kTravelAuthorClass, sLevelOff, sAuthorOff);
        }
    }
    if (sLevelOff < 0 || sAuthorOff < 0) return sg::Verdict::Run;

    const R::FName level = *reinterpret_cast<const R::FName*>(call.locals + sLevelOff);
    void* author = *reinterpret_cast<void* const*>(call.locals + sAuthorOff);

    // A peer's puppet is a mainPlayer_C too, and its own graph runs here: check it BEFORE
    // distinguishing menu vs sub-level travel so a puppet can never trigger either one.
    if (author && author != coop::players::Registry::Get().Local() &&
        coop::players::Registry::Get().IsPuppet(author)) {
        g_cancelled.fetch_add(1, std::memory_order_relaxed);
        UE_LOGW("run_end_travel: REFUSED lib_C::loadLevel(\"%ls\") authored by a peer's puppet "
                "(slot %u) -- its run did not end on this machine; nothing is revived here",
                R::ToString(level).c_str(),
                static_cast<unsigned>(coop::players::Registry::Get().PeerIdOfActor(author)));
        coop::death_revive::NotePeerPuppetRunEndCancelled();
        return sg::Verdict::Cancel;
    }

    if (!R::NameEquals(level, kMenuLevel)) {
        // Authorized synchronized group area travel (untitled_1 <-> sl_caves) passes through.
        const std::wstring levelStr = R::ToString(level);
        if (coop::area_travel_sync::IsAuthorizedTravel(levelStr)) {
            return sg::Verdict::Run;
        }
        // Uncoordinated / disallowed sub-level travels (including unauthorized loadLevel("untitled_1")
        // from sl_caves) end the session in a single-world co-op game: refuse while running in Gameplay
        // so both host and clients stay connected (VOTV-MP/Multivoid#380).
        coop::net::Session* s = g_session.load(std::memory_order_acquire);
        if (s && s->running() &&
            ue_wrap::world_identity::CurrentWorldKind() == ue_wrap::world_identity::WorldKind::Gameplay) {
            RefuseSubLevelTravel(level, author);
            return sg::Verdict::Cancel;
        }
        return sg::Verdict::Run;
    }
    g_menuSeen.fetch_add(1, std::memory_order_relaxed);

    const Judgement v = JudgeMenuTravel(author);
    if (v != Judgement::Cancel) {
        // Only the two that say something about this seam are worth a line per travel: a solo
        // travel is the common case and says nothing, and the two shortfalls latch below.
        if (v == Judgement::RunStartup) {
            UE_LOGI("run_end_travel: startup disclaimer -> menu, keeping the pending session");
        } else if (v == Judgement::RunPlayerAsked) {
            UE_LOGI("run_end_travel: allowed lib_C::loadLevel(\"menu\") authored by %ls -- the "
                    "player asked to leave", R::ClassNameOf(author).c_str());
        } else if (v == Judgement::RunNoRevive && !g_saidNoRevive) {
            g_saidNoRevive = true;
            UE_LOGW("run_end_travel: a run-ending travel authored by %ls is passing through -- the "
                    "revive is not available, and refusing a travel we cannot answer strands the "
                    "player. net_pump's flee handles a death; a catch ending ends the run as it "
                    "did before this seam.", R::ClassNameOf(author).c_str());
        }
        if (v == Judgement::RunPlayerAsked) EndSessionAtDecision("player asked");
        else if (v == Judgement::RunNoRevive) EndSessionAtDecision("no revive");
        return sg::Verdict::Run;
    }

    const std::wstring cls = R::ClassNameOf(author);
    const bool isLocalPawn = author && author == coop::players::Registry::Get().Local();
    g_cancelled.fetch_add(1, std::memory_order_relaxed);
    UE_LOGW("run_end_travel: REFUSED lib_C::loadLevel(\"menu\") authored by %ls%s -- the game is "
            "ending the run and this is a coop session, so the world is kept and the player is "
            "revived in place", cls.c_str(),
            isLocalPawn ? " = THE LOCAL PLAYER (the death chain)"
                        : " (a run-ending that never touches `dead`)");
    coop::death_revive::NoteRunEndCancelled(author, cls.c_str(), isLocalPawn);
    coop::evil_ending::OnRunEndRefused();  // the Evil's ending, when that is what asked: its screen effect ends with the revive
    return sg::Verdict::Cancel;
}

// In a co-op session, let the pause menu's "Main Menu" and "Exit" buttons proceed even while a
// world event (e.g., Krampus) keeps lib_C::getEvent() true. Only ExecuteUbergraph_ui_menu calls
// getEvent from those two click handlers; enterPause (which disables Save during events) is a
// separate function and remains untouched. Single-player is untouched.
sg::Verdict OnGetEventPre(const sg::Call& call) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running()) return sg::Verdict::Run;
    if (!call.callerFunction || !call.callerObject) return sg::Verdict::Run;
    if (!R::NameEquals(R::NameOf(call.callerFunction), L"ExecuteUbergraph_ui_menu"))
        return sg::Verdict::Run;
    if (!IsOrDerivesFromNamed(call.callerObject, kQuitAuthorClass))
        return sg::Verdict::Run;

    static void*   sFn = nullptr;
    static int32_t sOutOff = -1;
    if (call.function != sFn) {
        sFn = call.function;
        sOutOff = R::FindParamOffset(call.function, L"isEventActive");
        if (sOutOff < 0) {
            UE_LOGW("run_end_travel: lib_C::getEvent 'isEventActive' param not found");
            return sg::Verdict::Run;
        }
    }
    if (sOutOff < 0) return sg::Verdict::Run;

    if (uint8_t* out = sg::OutParamPtr(call, sOutOff)) *out = 0;
    if (call.locals) call.locals[sOutOff] = 0;
    UE_LOGI("run_end_travel: bypassed active-event gate for pause menu quit/exit in coop session");
    return sg::Verdict::Cancel;
}

sg::Verdict OnLibEndPre(const sg::Call& call) {
    g_endSeen.fetch_add(1, std::memory_order_relaxed);
    void* worldCtx = nullptr;
    if (call.function && call.locals) {
        static void*   sFn = nullptr;
        static int32_t sCtxOff = -1;
        if (call.function != sFn) {
            sFn = call.function;
            sCtxOff = R::FindParamOffset(call.function, L"__WorldContext");
        }
        if (sCtxOff >= 0)
            worldCtx = *reinterpret_cast<void* const*>(call.locals + sCtxOff);
    }
    void* author = nullptr;
    if (IsOrDerivesFromNamed(call.callerObject, kQuitAuthorClass)) author = call.callerObject;
    else if (IsOrDerivesFromNamed(worldCtx, kQuitAuthorClass)) author = worldCtx;
    else author = worldCtx ? worldCtx : call.callerObject;

    if (author && author != coop::players::Registry::Get().Local() &&
        coop::players::Registry::Get().IsPuppet(author)) {
        g_endCancelled.fetch_add(1, std::memory_order_relaxed);
        UE_LOGW("run_end_travel: REFUSED lib_C::end authored by a peer's puppet (slot %u)",
                static_cast<unsigned>(coop::players::Registry::Get().PeerIdOfActor(author)));
        coop::death_revive::NotePeerPuppetRunEndCancelled();
        return sg::Verdict::Cancel;
    }

    const Judgement j = JudgeQuitCall(author);
    auto* s = g_session.load(std::memory_order_acquire);
    if (j == Judgement::RunNoSession) return sg::Verdict::Run;
    if (j == Judgement::RunPlayerAsked || j == Judgement::RunNoRevive) {
        StopSessionOnceForPlayerExit(s, j == Judgement::RunPlayerAsked ? "lib_C::end/player" : "lib_C::end/no-revive");
        return sg::Verdict::Run;
    }
    const std::wstring cls = R::ClassNameOf(author);
    const bool isLocalPawn = author && author == coop::players::Registry::Get().Local();
    g_endCancelled.fetch_add(1, std::memory_order_relaxed);
    UE_LOGW("run_end_travel: REFUSED lib_C::end authored by %ls%s -- keeping coop session alive and reviving",
            cls.c_str(), isLocalPawn ? " (local pawn)" : "");
    coop::death_revive::NoteRunEndCancelled(author, cls.c_str(), isLocalPawn);
    coop::evil_ending::OnRunEndRefused();
    return sg::Verdict::Cancel;
}

sg::Verdict OnQuitGamePre(void* /*context*/, void* sourceObject, const uint8_t* parms) {
    g_quitSeen.fetch_add(1, std::memory_order_relaxed);
    if (g_playerExitStopped.load(std::memory_order_acquire)) return sg::Verdict::Run;
    void* worldCtx = (parms && g_quitWorldCtxOff >= 0)
                         ? *reinterpret_cast<void* const*>(parms + g_quitWorldCtxOff)
                         : nullptr;
    void* author = nullptr;
    if (IsOrDerivesFromNamed(sourceObject, kQuitAuthorClass)) author = sourceObject;
    else if (IsOrDerivesFromNamed(worldCtx, kQuitAuthorClass)) author = worldCtx;
    else if (sourceObject && !IsOrDerivesFromNamed(sourceObject, kTravelAuthorClass)) author = sourceObject;
    else author = worldCtx ? worldCtx : sourceObject;

    if (author && author != coop::players::Registry::Get().Local() &&
        coop::players::Registry::Get().IsPuppet(author)) {
        g_quitCancelled.fetch_add(1, std::memory_order_relaxed);
        UE_LOGW("run_end_travel: REFUSED QuitGame authored by a peer's puppet (slot %u)",
                static_cast<unsigned>(coop::players::Registry::Get().PeerIdOfActor(author)));
        coop::death_revive::NotePeerPuppetRunEndCancelled();
        return sg::Verdict::Cancel;
    }

    const Judgement j = JudgeQuitCall(author);
    auto* s = g_session.load(std::memory_order_acquire);
    if (j == Judgement::RunNoSession) return sg::Verdict::Run;
    if (j == Judgement::RunPlayerAsked || j == Judgement::RunNoRevive) {
        StopSessionOnceForPlayerExit(s, j == Judgement::RunPlayerAsked ? "QuitGame/player" : "QuitGame/no-revive");
        return sg::Verdict::Run;
    }
    const std::wstring cls = R::ClassNameOf(author);
    const bool isLocalPawn = author && author == coop::players::Registry::Get().Local();
    g_quitCancelled.fetch_add(1, std::memory_order_relaxed);
    UE_LOGW("run_end_travel: REFUSED QuitGame authored by %ls%s -- keeping coop session alive and reviving",
            cls.c_str(), isLocalPawn ? " (local pawn)" : "");
    coop::death_revive::NoteRunEndCancelled(author, cls.c_str(), isLocalPawn);
    coop::evil_ending::OnRunEndRefused();
    return sg::Verdict::Cancel;
}

}  // namespace

// An unknown author is REFUSED rather than allowed, and the direction is deliberate: being wrong
// here means the game did not end a run it wanted to end, and the player keeps playing with the
// pause menu still available; being wrong the other way is the session ending for everyone.
Judgement JudgeMenuTravel(void* author) {
    // Single player is untouched by this test, not by the watch's absence: the watch is registered
    // whenever the lane installs, and it refuses nothing without a live session.
    coop::net::Session* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running()) return Judgement::RunNoSession;
    // A menu-mode connection can start on preLoad. The native disclaimer then
    // finishes booting into the menu while save transfer is already in flight.
    if (IsOrDerivesFromNamed(author, L"ui_disclaimer_C") &&
        ue_wrap::world_identity::CurrentWorldKind() != ue_wrap::world_identity::WorldKind::Gameplay)
        return Judgement::RunStartup;
    // The player's own quit reads as a run-ending to everything except this test, and refusing
    // THAT traps them in the world.
    if (IsOrDerivesFromNamed(author, kQuitAuthorClass)) return Judgement::RunPlayerAsked;
    // Refusing a travel we cannot answer is the one outcome worse than the menu.
    if (!coop::death_revive::ReviveAvailable()) return Judgement::RunNoRevive;
    return Judgement::Cancel;
}

Judgement JudgeQuitCall(void* author) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running()) return Judgement::RunNoSession;
    if (ue_wrap::world_identity::CurrentWorldKind() != ue_wrap::world_identity::WorldKind::Gameplay)
        return Judgement::RunPlayerAsked;
    if (IsOrDerivesFromNamed(author, kQuitAuthorClass)) return Judgement::RunPlayerAsked;
    if (!coop::death_revive::ReviveAvailable()) return Judgement::RunNoRevive;
    return Judgement::Cancel;
}

// Our own leave never reaches this seam: `net_pump`'s flee calls `mainGamemode_C::transition`
// directly (`ue_wrap::engine::ReturnToMainMenu`), one hop past `loadLevel`. A future lane that
// wants to leave through `loadLevel` needs an allow path here, not a special case at its call
// site.
void Install(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);
    // THE WATCH'S NAME IS RESOLVED FROM HERE, not from Tick: the resolve is shared, and driving it
    // only from Tick -- which is session-scoped -- left this watch's readiness in
    // the hands of whichever other consumer's tick happened to run. A name watch is inert until
    // the gate has turned the literal into an FName, so an unresolved one is a seam that cannot
    // intercept the travel it is supposed to judge. This runs on the harness's unconditional
    // per-frame game-thread tick, which runs at the menu too, costs one reflected call per frame
    // while the name is pending, and stops for good once the watch is live.
    if (!g_seamLive.load(std::memory_order_acquire) ||
        !g_getEventSeamLive.load(std::memory_order_acquire) ||
        !g_endSeamLive.load(std::memory_order_acquire)) {
        sg::ResolvePendingNames();
        if (!g_seamLive.load(std::memory_order_acquire) &&
            sg::NameWatchLive(kRowLoadLevel, kLoadLevelTag)) {
            g_seamLive.store(true, std::memory_order_release);
            UE_LOGI("run_end_travel: the watch on lib_C::%ls is LIVE -- from here a run-ending "
                    "travel is judged, so a death can be answered", kRowLoadLevel.Name());
        }
        if (!g_getEventSeamLive.load(std::memory_order_acquire) &&
            sg::NameWatchLive(kRowGetEvent, kGetEventTag)) {
            g_getEventSeamLive.store(true, std::memory_order_release);
            UE_LOGI("run_end_travel: the watch on lib_C::%ls is LIVE -- pause menu quit/exit "
                    "works during active events in coop", kRowGetEvent.Name());
        }
        if (!g_endSeamLive.load(std::memory_order_acquire) &&
            sg::NameWatchLive(kRowLibEnd, kLibEndTag)) {
            g_endSeamLive.store(true, std::memory_order_release);
            UE_LOGI("run_end_travel: the watch on lib_C::%ls is LIVE -- game-authored process "
                    "exits are refused in coop", kRowLibEnd.Name());
        }
    }
    if (!g_watchInstalled.load(std::memory_order_acquire)) {
        // A name watch registers immediately and the gate resolves the name itself on the game
        // thread, so there is nothing to wait for and no retry throttle to own.
        if (sg::WatchName(kRowLoadLevel, kLoadLevelTag, &OnLoadLevelPre, nullptr)) {
            g_watchInstalled.store(true, std::memory_order_release);
            UE_LOGI("run_end_travel: watching lib_C::%ls at the script-body gate -- the game's only "
                    "travel author, and the only place a travel still carries its own author",
                    kRowLoadLevel.Name());
        }
    }
    if (!g_getEventWatchInstalled.load(std::memory_order_acquire)) {
        if (sg::WatchName(kRowGetEvent, kGetEventTag, &OnGetEventPre, nullptr)) {
            g_getEventWatchInstalled.store(true, std::memory_order_release);
            UE_LOGI("run_end_travel: watching lib_C::%ls at the script-body gate for pause menu "
                    "quit/exit bypass", kRowGetEvent.Name());
        }
    }
    if (!g_endWatchInstalled.load(std::memory_order_acquire)) {
        if (sg::WatchName(kRowLibEnd, kLibEndTag, &OnLibEndPre, nullptr)) {
            g_endWatchInstalled.store(true, std::memory_order_release);
            UE_LOGI("run_end_travel: watching lib_C::%ls at the script-body gate", kRowLibEnd.Name());
        }
    }
    if (!g_quitHookInstalled.load(std::memory_order_acquire) &&
        !g_quitHookFailed.load(std::memory_order_acquire) &&
        sg::IsInstalled()) {
        const auto r = ue_wrap::facts::Resolve(kRowQuitGame);
        if (r) {
            if (UH::InstallPreHook(r, &OnQuitGamePre, /*armed=*/true)) {
                g_quitWorldCtxOff = R::FindParamOffset(r.Fn(), L"WorldContextObject");
                g_quitHookInstalled.store(true, std::memory_order_release);
                UE_LOGI("run_end_travel: pre-hook on KismetSystemLibrary::QuitGame LIVE (WorldContextObject=%d)",
                        g_quitWorldCtxOff);
            } else {
                g_quitHookFailed.store(true, std::memory_order_release);
                UE_LOGW("run_end_travel: pre-hook on KismetSystemLibrary::QuitGame failed to install");
            }
        }
    }
}

void Tick() {
    // The readiness is published for a live session only, which is what the verdict is scoped to;
    // the gate itself runs while the session holds it (coop/session/subsystems).
    coop::net::Session* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running()) {
        coop::death_revive::NoteRunEndSeamReady(false);
        return;
    }
    // The revive's arm asks whether this seam can answer a death at all: published from here so
    // `death_revive` never has to name this module back. The readiness itself is settled in
    // Install, which runs before a session exists; this tick only publishes it.
    coop::death_revive::NoteRunEndSeamReady(g_seamLive.load(std::memory_order_acquire));
    const unsigned long long nowMs = ::GetTickCount64();
    if (nowMs < g_slotNameNextMs) return;
    g_slotNameNextMs = nowMs + 1000;
    void* gi = ue_wrap::world_singleton::GameInstance();
    const int32_t off = gi ? SlotNameOffset(gi) : -1;
    if (off < 0) return;
    std::wstring name = ue_wrap::field_io::ReadFStringAt(gi, off);
    if (!name.empty()) g_slotName = std::move(name);
}

void OnSessionStart() {
    g_slotName.clear();
    g_slotNameNextMs = 0;
    // Nothing world-scoped is carried across sessions, and this lane now holds nothing that is:
    // both authors are judged by name against the object in hand. What is reset is the counters
    // and the one-shot warnings. The watch itself is process-wide and outlives a session.
    g_seen.store(0, std::memory_order_relaxed);
    g_menuSeen.store(0, std::memory_order_relaxed);
    g_cancelled.store(0, std::memory_order_relaxed);
    g_endSeen.store(0, std::memory_order_relaxed);
    g_endCancelled.store(0, std::memory_order_relaxed);
    g_quitSeen.store(0, std::memory_order_relaxed);
    g_quitCancelled.store(0, std::memory_order_relaxed);
    g_playerExitStopped.store(false, std::memory_order_release);
    g_subLevelLogged = 0;
    g_saidNoRevive = false;
    g_saidNoParams = false;
}

bool WatchInstalled() { return g_watchInstalled.load(std::memory_order_acquire); }
bool EndWatchLive() { return g_endSeamLive.load(std::memory_order_acquire); }
bool QuitHookInstalled() { return g_quitHookInstalled.load(std::memory_order_acquire); }
unsigned long long TravelsSeen() { return g_seen.load(std::memory_order_relaxed); }
unsigned long long MenuTravelsSeen() { return g_menuSeen.load(std::memory_order_relaxed); }
unsigned long long TravelsCancelled() { return g_cancelled.load(std::memory_order_relaxed); }
unsigned long long EndCallsSeen() { return g_endSeen.load(std::memory_order_relaxed); }
unsigned long long EndCallsCancelled() { return g_endCancelled.load(std::memory_order_relaxed); }
unsigned long long QuitCallsSeen() { return g_quitSeen.load(std::memory_order_relaxed); }
unsigned long long QuitCallsCancelled() { return g_quitCancelled.load(std::memory_order_relaxed); }

}  // namespace coop::player::run_end_travel
