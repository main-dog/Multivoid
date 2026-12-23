// coop/interactables/microwave_sync.cpp -- see coop/interactables/microwave_sync.h.

#include "coop/interactables/microwave_sync.h"

#include "coop/element/intent_authority.h"
#include "coop/net/intent_bucket.h"
#include "coop/net/intent_queue.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/player/roster_ledger.h"
#include "coop/props/prop_key_index.h"

#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/devices/appliance.h"
#include "ue_wrap/devices/microwave.h"
#include "ue_wrap/facts/function_row.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>

namespace coop::microwave_sync {
namespace {

namespace R  = ue_wrap::reflection;
namespace sg = ue_wrap::script_gate;
namespace MW = ue_wrap::microwave;
using Clock  = std::chrono::steady_clock;

UE_FACT_FN(kRowMwAction, "microwave_sync", L"prop_microwave_C", L"actionOptionIndex", Declared);
UE_FACT_FN(kRowMwWave, "microwave_sync", L"prop_microwave_C", L"wave", Declared);

constexpr int kTagMwAction = 0x4D574143;  // 'MWAC'
constexpr int kTagMwWave   = 0x4D575756;  // 'MWWV'

constexpr float    kReachUU             = 400.0f;
constexpr size_t   kMaxPending          = 8;
constexpr uint64_t kHostPollMs          = 100;
constexpr uint64_t kHostActiveResyncMs  = 500;
constexpr coop::net::IntentBudget kBudget{4.0f, 4.0f};

std::atomic<coop::net::Session*> g_session{nullptr};
bool g_actionWatched = false;
bool g_waveWatched   = false;
bool g_settled       = false;
R::ParamOffset g_actionParam{L"action"};

uint64_t NowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
}

// Per-slot host intent queue.
struct Slot {
    coop::net::IntentQueue<coop::net::MicrowaveActionIntentPayload> queue;
};
coop::roster_ledger::PerSlotState<Slot> g_slots;

// Host tracking per microwave actor.
struct HostTracked {
    ue_wrap::CachedObjRef ref;
    std::wstring key;
    bool         active      = false;
    bool         cordPowered = false;
    bool         opened      = false;
    float        timer       = 0.0f;
    int32_t      timeMode    = -1;
    uint64_t     lastSentMs  = 0;
};
std::unordered_map<void*, HostTracked> g_hostTracked;
uint64_t g_lastHostPollMs = 0;

// Client desired state per microwave key.
struct ClientWant {
    bool     active       = false;
    bool     hasFlags     = false;
    bool     cordPowered  = false;
    bool     opened       = false;
    bool     lastLit      = false;
    bool     appliedOnce  = false;
    bool     dingPending  = false;
    float    time         = 0.0f;
    float    timer        = 0.0f;
    int32_t  timeMode     = 0;
};
std::unordered_map<std::wstring, ClientWant> g_clientWants;
Clock::time_point g_lastClientTick{};

void FillStatePayload(const std::wstring& key, const MW::State& st, bool ding,
                      coop::net::MicrowaveStatePayload& out) {
    out = {};
    coop::net::WireKeyFromString(key, out.key);
    out.time     = std::isfinite(st.time) ? std::max(0.0f, st.time) : 0.0f;
    out.timer    = std::isfinite(st.timer) ? std::max(0.0f, st.timer) : 0.0f;
    out.timeMode = std::clamp(st.timeMode, 0, 4);
    out.active   = st.active ? 1u : 0u;
    out.ding     = ding ? 1u : 0u;
    out.flags    = coop::net::mw_flags::kValid
                 | (st.cordPowered ? coop::net::mw_flags::kPowered : 0u)
                 | (st.opened ? coop::net::mw_flags::kOpened : 0u);
    out.pad      = 0u;
}

// ---- Client script gates ----
sg::Verdict OnActionPre(const sg::Call& call) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || s->role() != coop::net::Role::Client || call.fromOurCode || !call.object)
        return sg::Verdict::Run;
    const int32_t off = g_actionParam.Of(call.function);
    if (off < 0 || !call.locals) return sg::Verdict::Run;
    const uint8_t action = static_cast<uint8_t>(*(call.locals + off));
    if (action != MW::kActionTimeMode && action != MW::kActionWave) return sg::Verdict::Run;

    const std::wstring key = ue_wrap::prop::GetKeyString(call.object);
    if (key.empty() || key == L"None" || key.size() > sizeof(coop::net::WireKey::data)) {
        UE_LOGW("[MICROWAVE] client press action=%u on unkeyed microwave %p -- cancelled", action, call.object);
        return sg::Verdict::Cancel;
    }
    coop::net::MicrowaveActionIntentPayload p{};
    coop::net::WireKeyFromString(key, p.key);
    p.action = action;
    if (!s->SendReliable(coop::net::ReliableKind::MicrowaveActionIntent, &p, sizeof(p))) {
        UE_LOGW("[MICROWAVE] failed to send action=%u for key='%ls'", action, key.c_str());
    } else {
        UE_LOGI("[MICROWAVE] CLIENT SENT action=%u key='%ls'", action, key.c_str());
    }
    return sg::Verdict::Cancel;
}

sg::Verdict OnWavePre(const sg::Call& call) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || s->role() != coop::net::Role::Client || call.fromOurCode)
        return sg::Verdict::Run;
    return sg::Verdict::Cancel;
}

// ---- Host intent execution ----
bool ExecuteIntent(coop::net::Session& s, const coop::net::MicrowaveActionIntentPayload& p, uint8_t slot) {
    const std::wstring key = coop::net::StringFromWireKey(p.key);
    void* mw = key.empty() ? nullptr : coop::prop_key_index::Find(key);
    if (!mw) {
        UE_LOGI("[MICROWAVE] DENY slot=%u key='%ls' -- microwave not found", slot, key.c_str());
        return true;
    }
    if (coop::players::Registry::Get().LifeOf(slot) != coop::players::PuppetLife::Alive) {
        UE_LOGI("[MICROWAVE] DENY slot=%u key='%ls' -- sender not alive", slot, key.c_str());
        return true;
    }
    const coop::element::IntentSubject subject =
        coop::element::IntentTarget::ForClientIntent(s, slot, kReachUU).Authorize(mw);
    if (subject.outcome == coop::element::IntentOutcome::NoBody) return false;
    if (!subject) {
        UE_LOGI("[MICROWAVE] DENY slot=%u key='%ls' -- out of reach (%s)", slot, key.c_str(),
                coop::element::OutcomeName(subject.outcome));
        return true;
    }
    if (!MW::IsMicrowave(mw)) {
        UE_LOGI("[MICROWAVE] DENY slot=%u key='%ls' -- not a prop_microwave_C", slot, key.c_str());
        return true;
    }
    coop::RemotePlayer* rp = coop::players::Registry::Get().Puppet(slot);
    void* body = (rp && rp->valid()) ? rp->GetActor() : nullptr;
    const bool ok = ue_wrap::appliance::CallAction(mw, body, p.action);
    UE_LOGI("[MICROWAVE] HOST ran slot=%u action=%u key='%ls' ok=%d", slot, p.action, key.c_str(), ok ? 1 : 0);
    g_lastHostPollMs = 0;  // push resulting state immediately next poll
    return true;
}

void HostPoll(coop::net::Session& s) {
    if (!s.connected()) return;
    const uint64_t now = NowMs();
    if (now - g_lastHostPollMs < kHostPollMs) return;
    g_lastHostPollMs = now;

    MW::ForEachMicrowave([&](void* mw) {
        const std::wstring key = ue_wrap::prop::GetKeyString(mw);
        if (key.empty() || key == L"None" || key.size() > sizeof(coop::net::WireKey::data)) return;
        MW::State st{};
        if (!MW::ReadState(mw, st)) return;

        auto it = g_hostTracked.find(mw);
        if (it == g_hostTracked.end() || !it->second.ref.Is(mw)) {
            HostTracked tr{};
            tr.ref.Set(mw);
            tr.key = key;
            tr.active = st.active;
            tr.cordPowered = st.cordPowered;
            tr.opened = st.opened;
            tr.timer = st.timer;
            tr.timeMode = st.timeMode;
            tr.lastSentMs = now;
            g_hostTracked[mw] = std::move(tr);
            coop::net::MicrowaveStatePayload p{};
            FillStatePayload(key, st, false, p);
            s.SendReliable(coop::net::ReliableKind::MicrowaveState, &p, sizeof(p));
            return;
        }
        HostTracked& tr = it->second;
        const bool edgeActive = (tr.active != st.active);
        const bool edgePower  = (tr.cordPowered != st.cordPowered) || (tr.opened != st.opened);
        const bool edgeMode   = (tr.timeMode != st.timeMode) || (std::fabs(tr.timer - st.timer) > 0.01f);
        const bool resync     = st.active && (now - tr.lastSentMs >= kHostActiveResyncMs);
        if (!edgeActive && !edgePower && !edgeMode && !resync) return;

        const bool ding = tr.active && !st.active && (st.time <= 0.25f || st.opened);
        tr.active = st.active;
        tr.cordPowered = st.cordPowered;
        tr.opened = st.opened;
        tr.timer = st.timer;
        tr.timeMode = st.timeMode;
        tr.lastSentMs = now;

        coop::net::MicrowaveStatePayload p{};
        FillStatePayload(key, st, ding, p);
        s.SendReliable(coop::net::ReliableKind::MicrowaveState, &p, sizeof(p));
        if (edgeActive || edgePower || edgeMode) {
            if (edgeActive || edgePower) {
                const bool hostLit = st.active && st.cordPowered && !st.opened;
                MW::SetLightVisible(mw, hostLit);
            }
            UE_LOGI("[MICROWAVE] HOST broadcast key='%ls' active=%d powered=%d opened=%d time=%.2f timer=%.1f mode=%d ding=%d",
                    key.c_str(), p.active, st.cordPowered ? 1 : 0, st.opened ? 1 : 0,
                    p.time, p.timer, p.timeMode, p.ding);
        }
    });

    for (auto it = g_hostTracked.begin(); it != g_hostTracked.end();) {
        it = it->second.ref.Alive() ? std::next(it) : g_hostTracked.erase(it);
    }
}

void ClientTick() {
    const auto now = Clock::now();
    float dt = 0.0f;
    if (g_lastClientTick.time_since_epoch().count() != 0) {
        dt = std::chrono::duration<float>(now - g_lastClientTick).count();
        dt = std::clamp(dt, 0.0f, 0.1f);
    }
    g_lastClientTick = now;
    if (g_clientWants.empty()) return;

    for (auto& [key, w] : g_clientWants) {
        void* mw = coop::prop_key_index::Find(key);
        if (!mw || !MW::IsMicrowave(mw)) continue;
        MW::State cur{};
        if (!MW::ReadState(mw, cur)) continue;

        const bool powered = w.hasFlags ? w.cordPowered : cur.cordPowered;
        const bool opened  = w.hasFlags ? w.opened : cur.opened;
        const bool lit = w.active && powered && !opened;
        if (lit && dt > 0.0f) {
            w.time = std::max(0.0f, w.time - dt);
            MW::SpinTurntable(mw, dt * MW::kSpinDegPerSec);
        }
        MW::WriteMirroredFields(mw, w.active, w.time, w.timer, w.timeMode,
                                w.hasFlags, powered, opened);

        if (!w.appliedOnce || w.lastLit != lit) {
            MW::SetLightVisible(mw, lit);
            MW::SetHumActive(mw, lit);
            w.lastLit = lit;
            w.appliedOnce = true;
            UE_LOGI("[MICROWAVE] CLIENT visual key='%ls' lit=%d (active=%d powered=%d opened=%d time=%.2f mode=%d)",
                    key.c_str(), lit ? 1 : 0, w.active ? 1 : 0, powered ? 1 : 0, opened ? 1 : 0,
                    w.time, w.timeMode);
        }
        if (w.dingPending) {
            MW::PlayDing(mw);
            w.dingPending = false;
        }
    }
}

}  // namespace

void Install(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);
    if (!g_actionWatched) g_actionWatched = sg::WatchName(kRowMwAction, kTagMwAction, &OnActionPre, nullptr);
    if (!g_waveWatched)   g_waveWatched   = sg::WatchName(kRowMwWave, kTagMwWave, &OnWavePre, nullptr);
}

void Tick(coop::net::Session& session) {
    sg::ResolvePendingNames();
    if (!g_settled && g_actionWatched && g_waveWatched) {
        if (sg::NameWatchLive(kRowMwAction, kTagMwAction) && sg::NameWatchLive(kRowMwWave, kTagMwWave)) {
            g_settled = true;
            UE_LOGI("[MICROWAVE] gates live: prop_microwave_C::actionOptionIndex and wave");
        } else if (sg::PendingNameCount() == 0) {
            g_settled = true;
            UE_LOGW("[MICROWAVE] one or more microwave gates did not go live");
        }
    }
    if (!session.running()) return;
    if (session.role() == coop::net::Role::Host) {
        for (uint8_t slot = 1; slot < coop::net::kMaxPeers; ++slot) {
            g_slots[slot].queue.Serve(kBudget, NowMs, [&](const coop::net::MicrowaveActionIntentPayload& p) {
                return ExecuteIntent(session, p, slot) ? coop::net::Served::Done : coop::net::Served::Wait;
            });
        }
        HostPoll(session);
    } else if (session.role() == coop::net::Role::Client) {
        ClientTick();
    }
}

void OnActionIntent(coop::net::Session& session, const coop::net::MicrowaveActionIntentPayload& payload,
                    uint8_t senderSlot) {
    if (session.role() != coop::net::Role::Host) return;
    if (senderSlot < 1 || senderSlot >= coop::net::kMaxPeers) return;
    auto copy = payload;
    if (!g_slots[senderSlot].queue.Push(std::move(copy), kMaxPending)) {
        UE_LOGW("[MICROWAVE] DENY slot=%u -- intent queue full", senderSlot);
    }
}

void OnState(const coop::net::MicrowaveStatePayload& payload) {
    const std::wstring key = coop::net::StringFromWireKey(payload.key);
    if (key.empty()) return;
    ClientWant& w = g_clientWants[key];
    w.active   = payload.active != 0;
    w.time     = payload.time;
    w.timer    = payload.timer;
    w.timeMode = payload.timeMode;
    if (payload.flags & coop::net::mw_flags::kValid) {
        w.hasFlags    = true;
        w.cordPowered = (payload.flags & coop::net::mw_flags::kPowered) != 0;
        w.opened      = (payload.flags & coop::net::mw_flags::kOpened) != 0;
    }
    if (payload.ding != 0) w.dingPending = true;
}

void QueueConnectBroadcastForSlot(int slot) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || s->role() != coop::net::Role::Host) return;
    MW::ForEachMicrowave([&](void* mw) {
        const std::wstring key = ue_wrap::prop::GetKeyString(mw);
        if (key.empty() || key == L"None" || key.size() > sizeof(coop::net::WireKey::data)) return;
        MW::State st{};
        if (!MW::ReadState(mw, st)) return;
        coop::net::MicrowaveStatePayload p{};
        FillStatePayload(key, st, false, p);
        s->SendReliableToSlot(slot, coop::net::ReliableKind::MicrowaveState, &p, sizeof(p));
    });
}

void OnDisconnect() {
    g_hostTracked.clear();
    g_clientWants.clear();
    g_lastHostPollMs = 0;
    g_lastClientTick = Clock::time_point{};
}

}  // namespace coop::microwave_sync
