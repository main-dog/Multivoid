// Use the production watch handlers and packet creation. Substitute only the
// VM, session transport and the world state the game would supply.
#include "coop/save/save_notice.h"
#include "coop/save/save_indicator_suppress.h"
#include "coop/save/save_scratch.h"
#include "coop/props/save_position_match.h"
#include "coop/comms/peer_action_feed.h"
#include "coop/net/session.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/hot_path_guard.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/actors/inventory.h"
#include "ue_wrap/actors/puppet.h"
#include "ue_wrap/actors/vitals.h"
#include "ue_wrap/world/game_mode.h"
#include "ue_wrap/engine/save_capture.h"
#include "ue_wrap/engine/save_write_hook.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <limits>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
namespace sg = ue_wrap::script_gate;
namespace hook = ue_wrap::save_write_hook;
namespace notice = coop::save_notice;
using coop::peer_action_feed::Action;
using coop::net::WorldSaveOutcome;
using ue_wrap::save_capture::EventState;
static std::map<std::wstring, sg::PreFn> watches;
static std::vector<Action> feed;
static hook::Written success;
static hook::Failed failure;
static EventState eventState = EventState::Off;
static float dream = 0;
static int gameMode = 0, world = 0;
static bool onFoot = true, readable = true;
void ue_wrap::log::Write(Level, const char*, ...) {}
bool ue_wrap::game_thread::IsDefinitelyOffGameThread() { return false; }
unsigned long ue_wrap::hot_path::CurrentThreadId() { return 1; }
unsigned long long ue_wrap::hot_path::CallerRva(const void*) { return 0; }
ue_wrap::facts::Function::Function(detail::MacroToken, const char* id, const char* feature,
                                const wchar_t* cls, const wchar_t* fn, Mode mode)
    : ident_(id), feature_(feature), cls_(cls), fn_(fn), mode_(mode), next_(nullptr) {}
bool sg::WatchName(const ue_wrap::facts::Function& f, int, PreFn pre, PostFn) {
    CHECK(std::wstring(f.Class()) == L"mainGamemode_C");
    return watches.emplace(f.Name(), pre).second;
}
void sg::ResolvePendingNames() {}
bool sg::NameWatchLive(const ue_wrap::facts::Function& f, int) { return watches.count(f.Name()) != 0; }
bool sg::NameWatchSettled(const ue_wrap::facts::Function&, int) { return true; }
int32_t ue_wrap::reflection::ParamOffset::Of(void*) { return 0; }
bool hook::AddWritten(Written f) { success = f; return true; }
void hook::SetFailed(Failed f) { failure = f; }
bool coop::save_scratch::IsScratch(const wchar_t* folder) { return std::wstring(folder) == L"scratch"; }
void* ue_wrap::inventory::ResolveSaveSlot() { return &world; }
EventState ue_wrap::save_capture::GameEventState() { return eventState; }
int ue_wrap::game_mode::ReadLocal() { return gameMode; }
bool ue_wrap::vitals::Read(Field, float* f) { *f = dream; return readable; }
bool ue_wrap::puppet::ReadCharacterIsWalking(void*, bool& b) { b = onFoot; return true; }
void coop::peer_action_feed::AnnounceDirect(uint8_t slot, Action a, const std::wstring&) {
    CHECK(slot == 0);
    feed.push_back(a);
}

static void twins(bool ambiguous) {
    struct Pile { float x, y, z; int id; bool free = true; };
    std::vector<Pile> items{{2,0,0,1}, {2.5f,0,0,2}};
    auto find = [&](float x, bool bind) {
        return coop::save_time_retire_util::MatchPosition(items, x, 0, 0, bind,
            [](int, const Pile& p) { return p.free; }).index;
    };
    if (ambiguous) {
        CHECK(find(2, false) == -1 && find(2.25f, true) == -1);
        items[1].x = 2;
        CHECK(find(2, true) == -1);
        items[1].x = std::numeric_limits<float>::quiet_NaN();
        CHECK(find(2, true) == 0);
        return;
    }
    for (int order = 0; order < 2; ++order) {
        for (auto& p : items) p.free = true;
        std::swap(items[0], items[1]); // reloaded actors in a different enumeration order
        for (int id : {1, 2}) {
            int idx = find(id == 1 ? 2.f : 2.5f, true);
            CHECK(idx >= 0 && items[idx].id == id);
            items[idx].free = false;
        }
        CHECK(find(2, true) < 0);
    }
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    const std::string mode = argv[1];
    if (mode.starts_with("keyless-")) { twins(mode == "keyless-ambiguous"); return 0; }
    coop::net::Session s;
    notice::Install(&s);
    notice::Tick();
    sg::Call frame{};
    uint8_t bypass = 0;
    frame.locals = &bypass;
    if (mode.starts_with("capture-")) {
        using coop::save_indicator_suppress::CaptureScope;
        const wchar_t* name = mode == "capture-hint" ? L"Add Hint from Gamemode" : L"saveAnim";
        auto expected = mode == "capture-hint" ? sg::Verdict::Run : sg::Verdict::Cancel;
        {
            CaptureScope outer;
            { CaptureScope inner; CHECK(watches.at(name)(frame) == expected); }
            CHECK(watches.at(name)(frame) == expected);
        }
        CHECK(watches.at(name)(frame) == sg::Verdict::Run);
        CHECK(s.sent.empty() && feed.empty());
        return 0;
    }
    hook::Write w{&world, L"slot", L"main", L".sav", true};
    auto verify = [&](WorldSaveOutcome outcome, Action line) {
        CHECK(!s.sent.empty() && s.sent.back().outcome == static_cast<uint8_t>(outcome));
        CHECK(s.sent.back().saveNumber == s.sent.size());
        CHECK(feed.size() == 2 * s.sent.size() - 1 && feed.back() == line);
        s.side = coop::net::Role::Client;
        notice::OnWorldSaved(s.sent.back());
        success(w);
        failure(w);
        CHECK(feed.size() == 2 * s.sent.size() && feed.back() == line);
        s.side = coop::net::Role::Host;
    };
    if (mode == "save-scratch") {
        w.folder = L"scratch";
        success(w); failure(w);
        w.folder = L"slot";
        w.object = &s;
        success(w); failure(w);
        w.object = &world;
        w.world = false;
        success(w); failure(w);
        CHECK(s.sent.empty() && feed.empty());
    } else if (mode == "save-result") {
        failure(w);
        verify(WorldSaveOutcome::Unknown, Action::SaveMaybeNotTaken);
        eventState = EventState::Unknown;
        success(w);
        verify(WorldSaveOutcome::Unknown, Action::SaveMaybeNotTaken);
        eventState = EventState::On;
        success(w);
        verify(WorldSaveOutcome::EventRunning, Action::SaveBlockedByEvent);
        eventState = EventState::Off;
        success(w);
        verify(WorldSaveOutcome::Saved, Action::SavedGame);
    } else {
        const auto pre = watches.at(L"save");
        CHECK(pre(frame) == sg::Verdict::Run && s.sent.empty());
        for (int i = 0; i < 3; ++i) {
            dream = i == 0 ? 1.f : 0.f;
            gameMode = i == 1 ? ue_wrap::game_mode::kCustom : 0;
            onFoot = i != 2;
            CHECK(pre(frame) == sg::Verdict::Run);
            verify(WorldSaveOutcome::Unknown, Action::SaveMaybeNotTaken);
        }
        onFoot = true;
        eventState = EventState::On;
        CHECK(pre(frame) == sg::Verdict::Run);
        verify(WorldSaveOutcome::EventRunning, Action::SaveBlockedByEvent);
        bypass = 1;
        CHECK(pre(frame) == sg::Verdict::Run && s.sent.size() == 4);
        bypass = 0;
        readable = false;
        CHECK(pre(frame) == sg::Verdict::Run && s.sent.size() == 4);
    }
}
