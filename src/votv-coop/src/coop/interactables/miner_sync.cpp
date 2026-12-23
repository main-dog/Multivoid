// coop/interactables/miner_sync.cpp -- see coop/interactables/miner_sync.h.

#include "coop/interactables/miner_sync.h"

#include "coop/element/intent_authority.h"
#include "coop/net/intent_bucket.h"
#include "coop/net/intent_queue.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/player/hand_item.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/player/roster_ledger.h"
#include "coop/props/prop_key_index.h"
#include "coop/props/prop_save_data.h"
#include "coop/requester_feedback/requester_feedback.h"

#include "ue_wrap/actors/inventory.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/devices/appliance.h"
#include "ue_wrap/devices/miner.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_pawn.h"
#include "ue_wrap/engine/hit_result.h"
#include "ue_wrap/facts/function_row.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <string>
#include <unordered_map>
#include <utility>

namespace coop::miner_sync {
namespace {

namespace R     = ue_wrap::reflection;
namespace E     = ue_wrap::engine;
namespace sg    = ue_wrap::script_gate;
namespace Miner = ue_wrap::miner;
namespace op    = coop::net::miner_op;
using Clock     = std::chrono::steady_clock;

UE_FACT_FN(kRowMinerUsedOn, "miner_sync", L"prop_miner_C", L"playerUsedOn", Declared);
UE_FACT_FN(kRowMinerAction, "miner_sync", L"prop_miner_C", L"actionOptionIndex", Declared);
UE_FACT_FN(kRowMinerTick,   "miner_sync", L"prop_miner_C", L"ReceiveTick", Declared);
UE_FACT_FN(kRowMinerCalc,   "miner_sync", L"prop_miner_C", L"calc", Declared);
UE_FACT_FN(kRowMinerBroken, "miner_sync", L"prop_miner_C", L"broken", Declared);
UE_FACT_FN(kRowMinerFire,   "miner_sync", L"prop_miner_C", L"firedamage", Declared);

constexpr int kTagMinerUsedOn = 0x4D4E554F;  // 'MNUO'
constexpr int kTagMinerAction = 0x4D4E4143;  // 'MNAC'
constexpr int kTagMinerTick   = 0x4D4E544B;  // 'MNTK'
constexpr int kTagMinerCalc   = 0x4D4E434C;  // 'MNCL'
constexpr int kTagMinerBroken = 0x4D4E424B;  // 'MNBK'
constexpr int kTagMinerFire   = 0x4D4E4652;  // 'MNFR'

constexpr float    kReachUU            = 400.0f;
constexpr float    kRefundBesideCm     = 70.0f;
constexpr float    kRefundUpCm         = 20.0f;
constexpr float    kRefundMinerUpCm    = 80.0f;
constexpr size_t   kMaxPending         = 8;
constexpr uint64_t kHostPollMs         = 100;
constexpr uint64_t kHostHeatResyncMs   = 1000;
constexpr coop::net::IntentBudget kBudget{6.0f, 6.0f};

std::atomic<coop::net::Session*> g_session{nullptr};
bool g_watched = false;
bool g_settled = false;
bool g_declaredOwned = false;

R::ParamOffset g_playerParam{L"player"};
R::ParamOffset g_hitParam{L"hit"};
R::ParamOffset g_actionParam{L"action"};

uint64_t NowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
}

const wchar_t* OpToItemName(uint8_t o) {
    switch (o) {
    case op::kUpgradeSlot: return L"scrap_metal";
    case op::kUpgradeGpu:  return L"miner_gpu";
    case op::kUpgradeFan:  return L"miner_fan";
    default:               return nullptr;
    }
}

uint8_t ItemNameToOp(const std::wstring& item) {
    if (_wcsicmp(item.c_str(), L"scrap_metal") == 0) return op::kUpgradeSlot;
    if (_wcsicmp(item.c_str(), L"miner_gpu") == 0)   return op::kUpgradeGpu;
    if (_wcsicmp(item.c_str(), L"miner_fan") == 0)   return op::kUpgradeFan;
    return 0;
}

bool CanApplyUpgradeLocally(uint8_t o, const Miner::State& st) {
    switch (o) {
    case op::kUpgradeSlot: return st.slots < Miner::kMaxSlots;
    case op::kUpgradeGpu:  return (st.slots >= st.gpus + 1) && (st.gpus < Miner::kMaxGpus);
    case op::kUpgradeFan:  return st.fans < Miner::kMaxFans;
    default:               return false;
    }
}

// Per-slot host intent queue & single-consume hold ledger.
struct Slot {
    coop::net::IntentQueue<coop::net::MinerActionIntentPayload> queue;
    uint32_t lastConsumedHoldSeq = 0;
};
coop::roster_ledger::PerSlotState<Slot> g_slots;

// Host tracking per mining frame actor.
struct HostTracked {
    ue_wrap::CachedObjRef ref;
    std::wstring key;
    int32_t  gpus              = 0;
    int32_t  slots             = 0;
    int32_t  fans              = 0;
    int32_t  accumulatedPoints = 0;
    float    overheat          = 0.0f;
    bool     cordPowered       = false;
    uint64_t lastSentMs        = 0;
};
std::unordered_map<void*, HostTracked> g_hostTracked;
uint64_t g_lastHostPollMs = 0;

// Client desired state per mining frame key.
struct ClientWant {
    ue_wrap::CachedObjRef appliedActor;
    int32_t gpus              = 0;
    int32_t slots             = 0;
    int32_t fans              = 0;
    int32_t accumulatedPoints = 0;
    float   overheat          = 0.0f;
    bool    hasFlags          = false;
    bool    cordPowered       = false;
};
std::unordered_map<std::wstring, ClientWant> g_clientWants;

void FillStatePayload(const std::wstring& key, const Miner::State& st, coop::net::MinerStatePayload& out) {
    out = {};
    coop::net::WireKeyFromString(key, out.key);
    out.overheat          = std::isfinite(st.overheat) ? std::max(0.0f, st.overheat) : 0.0f;
    out.accumulatedPoints = std::max(0, st.accumulatedPoints);
    out.gpus              = static_cast<uint8_t>(std::clamp(st.gpus, 0, Miner::kMaxGpus));
    out.slots             = static_cast<uint8_t>(std::clamp(st.slots, 0, Miner::kMaxSlots));
    out.fans              = static_cast<uint8_t>(std::clamp(st.fans, 0, Miner::kMaxFans));
    out.flags             = coop::net::miner_flags::kValid
                          | (st.cordPowered ? coop::net::miner_flags::kPowered : 0u);
}

void UpdateTrackedAndBroadcast(coop::net::Session& s, void* miner, const std::wstring& key,
                               const Miner::State& st, uint64_t now, bool logEvent) {
    HostTracked& tr = g_hostTracked[miner];
    tr.ref.Set(miner);
    tr.key               = key;
    tr.gpus              = st.gpus;
    tr.slots             = st.slots;
    tr.fans              = st.fans;
    tr.accumulatedPoints = st.accumulatedPoints;
    tr.overheat          = st.overheat;
    tr.cordPowered       = st.cordPowered;
    tr.lastSentMs        = now;

    coop::net::MinerStatePayload p{};
    FillStatePayload(key, st, p);
    s.SendReliable(coop::net::ReliableKind::MinerState, &p, sizeof(p));
    if (logEvent) {
        UE_LOGI("[MINER] HOST broadcast key='%ls' gpus=%u slots=%u fans=%u pts=%d heat=%.1f powered=%d",
                key.c_str(), p.gpus, p.slots, p.fans, p.accumulatedPoints, p.overheat,
                st.cordPowered ? 1 : 0);
    }
}

void BroadcastSingleNow(coop::net::Session& s, void* miner, const std::wstring& key) {
    Miner::State st{};
    if (!Miner::ReadState(miner, st)) return;
    UpdateTrackedAndBroadcast(s, miner, key, st, NowMs(), true);
}

bool RefundUpgrade(uint8_t slot, const wchar_t* itemName, void* miner) {
    ue_wrap::FVector at{};
    bool placed = false;
    coop::RemotePlayer* rp = coop::players::Registry::Get().Puppet(slot);
    void* body = (rp && rp->valid()) ? rp->GetActor() : nullptr;
    if (body && E::TryGetActorLocation(body, at)) {
        const ue_wrap::FVector fwd = E::GetActorForwardVector(body);
        at.X += fwd.X * kRefundBesideCm;
        at.Y += fwd.Y * kRefundBesideCm;
        at.Z += kRefundUpCm;
        placed = true;
    } else if (miner && R::IsLive(miner) && E::TryGetActorLocation(miner, at)) {
        at.Z += kRefundMinerUpCm;
        placed = true;
    }
    void* spawned = placed ? Miner::SpawnUpgradeProp(itemName, at) : nullptr;
    if (!spawned) {
        UE_LOGE("[MINER] REFUND FAILED slot=%u item='%ls' (placed=%d)", slot, itemName, placed ? 1 : 0);
    } else {
        UE_LOGW("[MINER] REFUNDED slot=%u item='%ls' at (%.0f, %.0f, %.0f) actor=%p",
                slot, itemName, at.X, at.Y, at.Z, spawned);
    }
    return spawned != nullptr;
}

// ---- Client script gates ----
sg::Verdict OnClientSuppressPre(const sg::Call& call) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || s->role() != coop::net::Role::Client || call.fromOurCode)
        return sg::Verdict::Run;
    return sg::Verdict::Cancel;
}

sg::Verdict OnActionPre(const sg::Call& call) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || s->role() != coop::net::Role::Client || call.fromOurCode || !call.object)
        return sg::Verdict::Run;
    const int32_t off = g_actionParam.Of(call.function);
    if (off < 0 || !call.locals) return sg::Verdict::Run;
    const uint8_t action = static_cast<uint8_t>(*(call.locals + off));
    if (action != Miner::kActionClaimPoints) return sg::Verdict::Run;

    const std::wstring key = ue_wrap::prop::GetKeyString(call.object);
    if (key.empty() || key == L"None" || key.size() > sizeof(coop::net::WireKey::data)) {
        UE_LOGW("[MINER] client claim on unkeyed miner %p -- cancelled", call.object);
        return sg::Verdict::Cancel;
    }
    coop::net::MinerActionIntentPayload p{};
    coop::net::WireKeyFromString(key, p.key);
    p.op = op::kClaimPoints;
    if (!s->SendReliable(coop::net::ReliableKind::MinerActionIntent, &p, sizeof(p))) {
        UE_LOGW("[MINER] failed to send claim intent for key='%ls'", key.c_str());
    } else {
        UE_LOGI("[MINER] CLIENT SENT claim key='%ls'", key.c_str());
    }
    return sg::Verdict::Cancel;
}

sg::Verdict OnPlayerUsedOnPre(const sg::Call& call) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || s->role() != coop::net::Role::Client || call.fromOurCode || !call.object)
        return sg::Verdict::Run;

    const int32_t playerOff = g_playerParam.Of(call.function);
    if (playerOff >= 0 && call.locals) {
        void* player = *reinterpret_cast<void* const*>(call.locals + playerOff);
        if (player && player != coop::players::Registry::Get().Local()) return sg::Verdict::Run;
    }

    const int32_t hitOff = g_hitParam.Of(call.function);
    if (hitOff >= 0 && call.locals && ue_wrap::hit_result::Readable()) {
        const int32_t hitSize = R::FindParamSize(call.function, L"hit");
        ue_wrap::hit_result::Hit h{};
        if (hitSize > 0 && ue_wrap::hit_result::Parse(call.locals + hitOff, hitSize, &h) && !h.blocking) {
            return sg::Verdict::Run;
        }
    }

    void* held = coop::hand_item::LocalHandActor();
    if (!held || !R::IsLive(held)) return sg::Verdict::Run;
    const std::wstring heldItem = ue_wrap::inventory::ReadHeldItemName(ue_wrap::inventory::Hand::Main);
    const uint8_t upgradeOp = ItemNameToOp(heldItem);
    if (upgradeOp == 0) return sg::Verdict::Run;

    Miner::State cur{};
    if (!Miner::ReadState(call.object, cur)) return sg::Verdict::Cancel;
    // Capacity pre-check: let the game run locally when full so it displays the hint and keeps the held item intact.
    if (!CanApplyUpgradeLocally(upgradeOp, cur)) return sg::Verdict::Run;

    const std::wstring key = ue_wrap::prop::GetKeyString(call.object);
    if (key.empty() || key == L"None" || key.size() > sizeof(coop::net::WireKey::data)) {
        UE_LOGW("[MINER] client upgrade '%ls' on unkeyed miner %p -- cancelled (item kept)", heldItem.c_str(),
                call.object);
        return sg::Verdict::Cancel;
    }
    coop::net::MinerActionIntentPayload p{};
    coop::net::WireKeyFromString(key, p.key);
    p.op = upgradeOp;
    if (!s->SendReliable(coop::net::ReliableKind::MinerActionIntent, &p, sizeof(p))) {
        UE_LOGW("[MINER] failed to send upgrade '%ls' for key='%ls' -- item kept", heldItem.c_str(), key.c_str());
        return sg::Verdict::Cancel;
    }
    // Consume the held item ONLY after the reliable intent is queued on the wire.
    E::DestroyActor(held);
    UE_LOGI("[MINER] CLIENT SENT upgrade op=%u item='%ls' key='%ls' (held consumed)",
            upgradeOp, heldItem.c_str(), key.c_str());
    return sg::Verdict::Cancel;
}

// ---- Host intent execution ----
bool ExecuteIntent(coop::net::Session& s, const coop::net::MinerActionIntentPayload& p, uint8_t slot) {
    const std::wstring key = coop::net::StringFromWireKey(p.key);
    void* miner = key.empty() ? nullptr : coop::prop_key_index::Find(key);
    const bool isUpgrade = (p.op >= op::kUpgradeSlot && p.op <= op::kUpgradeFan);

    if (coop::players::Registry::Get().LifeOf(slot) != coop::players::PuppetLife::Alive) {
        UE_LOGI("[MINER] DENY slot=%u op=%u key='%ls' -- sender not alive", slot, p.op, key.c_str());
        return true;
    }

    if (isUpgrade) {
        const wchar_t* itemName = OpToItemName(p.op);
        if (!itemName) return true;

        // Wait for any rate-paced HandItem update before verifying the sender's hand.
        if (coop::hand_item::HandStateOwed(slot)) return false;

        const std::wstring curItem  = coop::hand_item::HeldItem(slot);
        const std::wstring lastItem = coop::hand_item::LastHeldItem(slot);
        const uint32_t     holdSeq  = coop::hand_item::MainHoldSeq(slot);
        const bool alreadyConsumed  = (holdSeq != 0 && g_slots[slot].lastConsumedHoldSeq == holdSeq);
        const bool holdingNow       = (_wcsicmp(curItem.c_str(), itemName) == 0);
        const bool heldJustBefore   = !coop::hand_item::HoldsItem(slot) &&
                                      (_wcsicmp(lastItem.c_str(), itemName) == 0) && holdSeq != 0;
        if (alreadyConsumed || (!holdingNow && !heldJustBefore)) {
            UE_LOGW("[MINER] DENY slot=%u op=%u key='%ls' -- hand did not hold '%ls' (cur='%ls' last='%ls' seq=%u used=%d)",
                    slot, p.op, key.c_str(), itemName, curItem.c_str(), lastItem.c_str(), holdSeq,
                    alreadyConsumed ? 1 : 0);
            return true;
        }

        if (!miner || !Miner::IsMiner(miner)) {
            if (holdSeq != 0) g_slots[slot].lastConsumedHoldSeq = holdSeq;
            UE_LOGW("[MINER] DENY slot=%u op=%u key='%ls' -- miner missing/wrong class; refunding '%ls'",
                    slot, p.op, key.c_str(), itemName);
            RefundUpgrade(slot, itemName, nullptr);
            return true;
        }

        const coop::element::IntentSubject subject =
            coop::element::IntentTarget::ForClientIntent(s, slot, kReachUU).Authorize(miner);
        if (subject.outcome == coop::element::IntentOutcome::NoBody) return false;

        // Latch single-consume only after NoBody wait has cleared.
        if (holdSeq != 0) g_slots[slot].lastConsumedHoldSeq = holdSeq;

        if (!subject) {
            UE_LOGW("[MINER] DENY slot=%u op=%u key='%ls' -- out of reach (%s); refunding '%ls'",
                    slot, p.op, key.c_str(), coop::element::OutcomeName(subject.outcome), itemName);
            RefundUpgrade(slot, itemName, miner);
            BroadcastSingleNow(s, miner, key);
            return true;
        }

        bool success = false;
        bool dispatched = false;
        {
            coop::requester_feedback::Scope fb(slot, 0);
            dispatched = Miner::CallUpgrade(miner, itemName, success);
        }
        if (!dispatched || !success) {
            UE_LOGW("[MINER] HOST upgrade failed/raced slot=%u item='%ls' key='%ls' (dispatched=%d success=%d) -- refunding",
                    slot, itemName, key.c_str(), dispatched ? 1 : 0, success ? 1 : 0);
            RefundUpgrade(slot, itemName, miner);
        } else {
            UE_LOGI("[MINER] HOST applied upgrade slot=%u item='%ls' key='%ls'", slot, itemName, key.c_str());
        }
        BroadcastSingleNow(s, miner, key);
        return true;
    }

    // Claim points (actionOptionIndex(4))
    if (p.op == op::kClaimPoints) {
        if (!miner || !Miner::IsMiner(miner)) {
            UE_LOGI("[MINER] DENY slot=%u claim key='%ls' -- miner not found", slot, key.c_str());
            return true;
        }
        const coop::element::IntentSubject subject =
            coop::element::IntentTarget::ForClientIntent(s, slot, kReachUU).Authorize(miner);
        if (subject.outcome == coop::element::IntentOutcome::NoBody) return false;
        if (!subject) {
            UE_LOGI("[MINER] DENY slot=%u claim key='%ls' -- out of reach (%s)", slot, key.c_str(),
                    coop::element::OutcomeName(subject.outcome));
            return true;
        }
        coop::RemotePlayer* rp = coop::players::Registry::Get().Puppet(slot);
        void* body = (rp && rp->valid()) ? rp->GetActor() : nullptr;
        bool ok = false;
        {
            coop::requester_feedback::Scope fb(slot, 0);
            ok = ue_wrap::appliance::CallAction(miner, body, Miner::kActionClaimPoints);
        }
        UE_LOGI("[MINER] HOST ran claim slot=%u key='%ls' ok=%d", slot, key.c_str(), ok ? 1 : 0);
        BroadcastSingleNow(s, miner, key);
        return true;
    }

    return true;
}

void HostPoll(coop::net::Session& s) {
    if (!s.connected()) return;
    const uint64_t now = NowMs();
    if (now - g_lastHostPollMs < kHostPollMs) return;
    g_lastHostPollMs = now;

    Miner::ForEachMiner([&](void* miner) {
        const std::wstring key = ue_wrap::prop::GetKeyString(miner);
        if (key.empty() || key == L"None" || key.size() > sizeof(coop::net::WireKey::data)) return;
        Miner::State st{};
        if (!Miner::ReadState(miner, st)) return;

        auto it = g_hostTracked.find(miner);
        if (it == g_hostTracked.end() || !it->second.ref.Is(miner)) {
            UpdateTrackedAndBroadcast(s, miner, key, st, now, true);
            return;
        }
        HostTracked& tr = it->second;
        const bool edgeCounts = (tr.gpus != st.gpus) || (tr.slots != st.slots) || (tr.fans != st.fans);
        const bool edgePower  = (tr.cordPowered != st.cordPowered);
        const bool edgePoints = (tr.accumulatedPoints != st.accumulatedPoints);
        const bool edgeHeat   = (std::fabs(tr.overheat - st.overheat) >= 1.0f);
        const bool resync     = (st.cordPowered || st.overheat > 0.01f) && (now - tr.lastSentMs >= kHostHeatResyncMs);
        if (!edgeCounts && !edgePower && !edgePoints && !edgeHeat && !resync) return;

        UpdateTrackedAndBroadcast(s, miner, key, st, now, edgeCounts || edgePower || edgePoints);
    });

    for (auto it = g_hostTracked.begin(); it != g_hostTracked.end();) {
        it = it->second.ref.Alive() ? std::next(it) : g_hostTracked.erase(it);
    }
}

void ClientTick() {
    if (g_clientWants.empty()) return;
    for (auto& [key, w] : g_clientWants) {
        void* miner = coop::prop_key_index::Find(key);
        if (!miner || !Miner::IsMiner(miner)) continue;
        Miner::State cur{};
        if (!Miner::ReadState(miner, cur)) continue;

        const bool firstOrNewActor = !w.appliedActor.Is(miner);
        const bool powered = w.hasFlags ? w.cordPowered : cur.cordPowered;
        const bool countsChanged = firstOrNewActor ||
                                   cur.gpus != w.gpus ||
                                   cur.slots != w.slots ||
                                   cur.fans != w.fans ||
                                   cur.maxPoints != (w.gpus * Miner::kPointsPerGpu);
        const bool powerChanged = firstOrNewActor || (cur.cordPowered != powered);

        Miner::WriteMirroredFields(miner, w.gpus, w.slots, w.fans, w.accumulatedPoints, w.overheat,
                                   w.hasFlags, powered);
        if (countsChanged) {
            Miner::CallUpd(miner);
            UE_LOGI("[MINER] CLIENT visual upd key='%ls' gpus=%d slots=%d fans=%d pts=%d heat=%.1f powered=%d",
                    key.c_str(), w.gpus, w.slots, w.fans, w.accumulatedPoints, w.overheat, powered ? 1 : 0);
        } else if (powerChanged) {
            Miner::CallPlugged(miner);
            UE_LOGI("[MINER] CLIENT visual plugged key='%ls' powered=%d", key.c_str(), powered ? 1 : 0);
        }
        w.appliedActor.Set(miner);
    }
}

}  // namespace

void Install(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);
    if (!g_declaredOwned) {
        coop::prop_save_data::DeclareClassOwnedElsewhere(L"prop_miner_C");
        g_declaredOwned = true;
    }
    if (!g_watched) {
        const bool a = sg::WatchName(kRowMinerUsedOn, kTagMinerUsedOn, &OnPlayerUsedOnPre, nullptr);
        const bool b = sg::WatchName(kRowMinerAction, kTagMinerAction, &OnActionPre, nullptr);
        const bool c = sg::WatchName(kRowMinerTick,   kTagMinerTick,   &OnClientSuppressPre, nullptr);
        const bool d = sg::WatchName(kRowMinerCalc,   kTagMinerCalc,   &OnClientSuppressPre, nullptr);
        const bool e = sg::WatchName(kRowMinerBroken, kTagMinerBroken, &OnClientSuppressPre, nullptr);
        const bool f = sg::WatchName(kRowMinerFire,   kTagMinerFire,   &OnClientSuppressPre, nullptr);
        g_watched = a && b && c && d && e && f;
    }
}

void Tick(coop::net::Session& session) {
    sg::ResolvePendingNames();
    if (!g_settled && g_watched) {
        const bool allLive =
            sg::NameWatchLive(kRowMinerUsedOn, kTagMinerUsedOn) &&
            sg::NameWatchLive(kRowMinerAction, kTagMinerAction) &&
            sg::NameWatchLive(kRowMinerTick,   kTagMinerTick) &&
            sg::NameWatchLive(kRowMinerCalc,   kTagMinerCalc) &&
            sg::NameWatchLive(kRowMinerBroken, kTagMinerBroken) &&
            sg::NameWatchLive(kRowMinerFire,   kTagMinerFire);
        if (allLive) {
            g_settled = true;
            UE_LOGI("[MINER] gates live: playerUsedOn, actionOptionIndex, ReceiveTick, calc, broken, firedamage");
        } else if (sg::PendingNameCount() == 0) {
            g_settled = true;
            UE_LOGW("[MINER] one or more prop_miner_C gates did not go live");
        }
    }
    if (!session.running()) return;
    if (session.role() == coop::net::Role::Host) {
        for (uint8_t slot = 1; slot < coop::net::kMaxPeers; ++slot) {
            g_slots[slot].queue.Serve(kBudget, NowMs, [&](const coop::net::MinerActionIntentPayload& p) {
                return ExecuteIntent(session, p, slot) ? coop::net::Served::Done : coop::net::Served::Wait;
            });
        }
        HostPoll(session);
    } else if (session.role() == coop::net::Role::Client) {
        ClientTick();
    }
}

void OnActionIntent(coop::net::Session& session, const coop::net::MinerActionIntentPayload& payload,
                    uint8_t senderSlot) {
    if (session.role() != coop::net::Role::Host) return;
    if (senderSlot < 1 || senderSlot >= coop::net::kMaxPeers) return;
    auto copy = payload;
    if (!g_slots[senderSlot].queue.Push(std::move(copy), kMaxPending)) {
        UE_LOGW("[MINER] DENY slot=%u -- intent queue full", senderSlot);
    }
}

void OnState(const coop::net::MinerStatePayload& payload) {
    const std::wstring key = coop::net::StringFromWireKey(payload.key);
    if (key.empty()) return;
    ClientWant& w = g_clientWants[key];
    w.gpus              = payload.gpus;
    w.slots             = payload.slots;
    w.fans              = payload.fans;
    w.accumulatedPoints = payload.accumulatedPoints;
    w.overheat          = payload.overheat;
    if (payload.flags & coop::net::miner_flags::kValid) {
        w.hasFlags    = true;
        w.cordPowered = (payload.flags & coop::net::miner_flags::kPowered) != 0;
    }
}

void QueueConnectBroadcastForSlot(int slot) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || s->role() != coop::net::Role::Host) return;
    Miner::ForEachMiner([&](void* miner) {
        const std::wstring key = ue_wrap::prop::GetKeyString(miner);
        if (key.empty() || key == L"None" || key.size() > sizeof(coop::net::WireKey::data)) return;
        Miner::State st{};
        if (!Miner::ReadState(miner, st)) return;
        coop::net::MinerStatePayload p{};
        FillStatePayload(key, st, p);
        s->SendReliableToSlot(slot, coop::net::ReliableKind::MinerState, &p, sizeof(p));
    });
}

void OnDisconnect() {
    g_hostTracked.clear();
    g_clientWants.clear();
    g_lastHostPollMs = 0;
    for (uint8_t slot = 0; slot < coop::net::kMaxPeers; ++slot) {
        g_slots[slot].lastConsumedHoldSeq = 0;
    }
}

}  // namespace coop::miner_sync
