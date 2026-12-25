// coop/interactables/garbage_sync.cpp -- the client's garbage container runs no brain of its own.
// ONE body is cancelled, prop_openContainer_C::ReceiveTick, on instances whose class is exactly
// prop_garbageContainer_C; every other open container ticks normally.
//
// Read from the cook: upright and not held, that body walks a fresh Box.GetOverlappingActors query
// every 0.25 s and APPENDS each accepted prop to itemsInside, calling setPropProps and
// K2_AttachToActor on it; propAwoken then unfreezes every prop in the array and writes the
// container's own velocities into it, most often when a player grabs one of them rather than on a
// tip-over. So the cancel stops a real second author (on a client those props are mirrors) AND
// blinds the client, which never learns its contents -- docs/piles.md has the visible half, the
// crutch register the root fix and the crash claim it still owes.
//
// checkPickup is NOT hooked and cannot be: its three callers are EX_LocalVirtualFunction inside
// the ubergraph, invisible to a ProcessEvent interceptor (docs/coop-dispatch-visibility.md). The
// canHold/canCollect flags freeze because the tick that reaches them is cancelled.

#include "coop/interactables/garbage_sync.h"

#include "coop/element/element.h"
#include "coop/element/registry.h"
#include "coop/net/net_clock.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/props/remote_prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/facts/function_row.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace coop::garbage_sync {

namespace R = ue_wrap::reflection;
namespace GT = ue_wrap::game_thread;

namespace {

// The session pointer (atomic for the parallel-anim worker dispatch shape).
std::atomic<coop::net::Session*> g_session_ptr{nullptr};

coop::net::Session* LoadSession() {
    return g_session_ptr.load(std::memory_order_acquire);
}

// Installer state, one-shot per process: set once the open-container half has settled, installed or
// refused for good. The classes this file hooks are loaded at the main menu and live for the process
// (coop/dev/class_lifetime_probe measures it), so the pointers below and the registrations hold across
// a world change.
std::atomic<bool> g_installed{false};

// The open-container base class, resolved once (re-resolved via CachedObjRef if a world reload
// replaces the class object) so every prop_openContainer_C descendant (garbage container, bowls,
// plates, baskets, scrap box, bunkhouse drawers, wastebasket, compost bucket, bucket super-call)
// suppresses local overlap-gluing on clients.
ue_wrap::CachedObjRef g_openContainerClsRef;
int32_t g_itemsInsideOff = -1;
constexpr int kTagOpenContainerTick = 0x4F43544B;  // "OCTK"
constexpr uint64_t kGlueScanMs = 250;
constexpr uint64_t kPendingGlueTtlMs = 15000;
constexpr size_t kMaxPendingGlue = 256;

struct PendingGlue {
    uint32_t containerEid = 0;
    uint8_t  glued = 0;
    uint64_t deadlineMs = 0;
};

std::unordered_map<uint32_t, uint32_t> g_hostGlued;            // childEid -> containerEid
std::unordered_map<uint32_t, PendingGlue> g_clientPendingGlue; // childEid -> latest state
uint64_t g_nextGlueTickMs = 0;

void* OpenContainerClass() {
    if (void* c = g_openContainerClsRef.Get()) return c;
    void* c = ue_wrap::object_index::ClassByName(L"prop_openContainer_C");
    if (c) {
        g_openContainerClsRef.Set(c);
        g_itemsInsideOff = R::FindPropertyOffset(c, L"itemsInside");
    }
    return c;
}

bool IsOpenContainerInstance(void* self) {
    if (!self) return false;
    void* base = OpenContainerClass();
    if (!base) return false;
    void* cls = R::ClassOf(self);
    return cls && R::IsDescendantOfAny(cls, &base, 1);
}

bool ShouldCancelOpenContainerTick(void* self) {
    auto* s = LoadSession();
    // Gated on running, not a bare role: the role is the config's, and the stop never resets it,
    // so a bare role gate keeps cancelling in solo play after a client session ends.
    if (!s || !s->running() || s->role() != coop::net::Role::Client) return false;
    if (!IsOpenContainerInstance(self)) return false;
    static std::atomic<uint64_t> sCount{0};
    const uint64_t n = sCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 3 || (n % 300) == 0) {
        UE_LOGI("garbage_sync[ReceiveTick PRE]: cancelling BP body on client open container %p (%ls, call #%llu)",
                self, R::ClassNameOf(self).c_str(), static_cast<unsigned long long>(n));
    }
    return true;
}

// ProcessEvent interceptor for subclasses that inherit prop_openContainer_C::ReceiveTick directly.
bool OnOpenContainerReceiveTickPre(void* self, void* /*params*/) {
    return ShouldCancelOpenContainerTick(self);
}

// Script-gate callback catches EX_LocalFinalFunction super-calls (e.g. prop_bucket_C::ReceiveTick
// calling prop_openContainer_C::ReceiveTick while keeping prop_bucket_C's water simulation alive).
ue_wrap::script_gate::Verdict OnOpenContainerTickScriptPre(const ue_wrap::script_gate::Call& c) {
    return ShouldCancelOpenContainerTick(c.object) ? ue_wrap::script_gate::Verdict::Cancel
                                                   : ue_wrap::script_gate::Verdict::Run;
}

struct RawTArrayHeader {
    void**  data;
    int32_t num;
    int32_t max;
};

void CollectHostGlued(std::unordered_map<uint32_t, uint32_t>& out) {
    out.clear();
    if (!OpenContainerClass() || g_itemsInsideOff < 0) return;
    std::vector<coop::element::Registry::ActorIdPair> pairs;
    coop::element::Registry::Get().SnapshotActorsByType(coop::element::ElementType::Prop, pairs);
    for (const auto& pr : pairs) {
        if (!pr.actor || !R::IsLiveByIndex(pr.actor, pr.internalIdx)) continue;
        if (!IsOpenContainerInstance(pr.actor)) continue;
        const auto* arr = reinterpret_cast<const RawTArrayHeader*>(
            static_cast<const uint8_t*>(pr.actor) + g_itemsInsideOff);
        if (!arr->data || arr->num <= 0 || arr->num > 256 || arr->num > arr->max) continue;
        const uint32_t containerEid = static_cast<uint32_t>(pr.id);
        for (int32_t i = 0; i < arr->num; ++i) {
            void* const child = arr->data[i];
            if (!child || !R::IsLive(child)) continue;
            const auto childEid = coop::element::Registry::Get().EidForActor(child);
            if (childEid == 0u || childEid == coop::element::kInvalidId ||
                static_cast<uint32_t>(childEid) == containerEid) {
                continue;
            }
            void* parent = nullptr;
            if (!ue_wrap::engine::GetAttachParentActor(child, parent) || parent != pr.actor) continue;
            out[static_cast<uint32_t>(childEid)] = containerEid;
        }
    }
}

void SendGlue(coop::net::Session* s, uint32_t containerEid, uint32_t childEid, uint8_t glued) {
    coop::net::OpenContainerGluePayload p{containerEid, childEid, glued};
    s->SendReliable(coop::net::ReliableKind::OpenContainerGlue, &p, sizeof(p));
}

bool TryApplyClientGlue(uint32_t containerEid, uint32_t childEid, uint8_t glued) {
    void* const child = coop::element::LivePropActor(childEid);
    if (glued == 0) {
        if (!child) return true;
        void* parent = nullptr;
        if (ue_wrap::engine::GetAttachParentActor(child, parent) && parent != nullptr) {
            ue_wrap::engine::DetachActorFromParent(child);
        }
        return true;
    }
    void* const container = coop::element::LivePropActor(containerEid);
    if (!container || !child) return false;
    if (coop::remote_prop::IsOwnedHere(child)) return false;
    void* parent = nullptr;
    if (ue_wrap::engine::GetAttachParentActor(child, parent) && parent == container) return true;
    ue_wrap::engine::SetActorSimulatePhysics(child, false);
    if (!ue_wrap::engine::AttachActorToActorKeepWorld(child, container, /*weld=*/true)) return false;
    UE_LOGI("garbage_sync: client glued child eid=%u to open container eid=%u", childEid, containerEid);
    return true;
}

void TickHostGlue(coop::net::Session* s) {
    std::unordered_map<uint32_t, uint32_t> current;
    CollectHostGlued(current);
    for (const auto& [childEid, oldContainer] : g_hostGlued) {
        const auto it = current.find(childEid);
        if (it == current.end() || it->second != oldContainer) {
            SendGlue(s, oldContainer, childEid, 0);
        }
    }
    for (const auto& [childEid, newContainer] : current) {
        const auto it = g_hostGlued.find(childEid);
        if (it == g_hostGlued.end() || it->second != newContainer) {
            SendGlue(s, newContainer, childEid, 1);
            UE_LOGI("garbage_sync: host glued child eid=%u to open container eid=%u", childEid, newContainer);
        }
    }
    g_hostGlued = std::move(current);
}

void TickClientPendingGlue(uint64_t nowMs) {
    for (auto it = g_clientPendingGlue.begin(); it != g_clientPendingGlue.end();) {
        if (TryApplyClientGlue(it->second.containerEid, it->first, it->second.glued) ||
            nowMs >= it->second.deadlineMs) {
            it = g_clientPendingGlue.erase(it);
        } else {
            ++it;
        }
    }
}

// Host-authoritative spawner suppression. Three spawners whose output is in the trash and
// keyed sync universe cancel on the client, so only the host rolls those spawns and their
// output rides the prop pipeline back to the client. The toolgun spawner is deliberately not
// suppressed: toolgun fire is a per-shot local player action (augment single player, route
// per player inside its systems), and its spawn output is captured by the init observer on
// the firing peer and broadcast from there. The underground garbage spawner is deliberately
// unsuppressed too: it mints only buried-item mounds, not chip piles, outside the snapshot
// and broadcast universe entirely, so suppressing it deleted the client's per-peer loot
// mounds with no host replacement; dirt holes are per-peer local by design. All three use
// one shared callback that role-gates on the client and returns true, cancel-throttled per
// class to keep the log readable while still proving the path fires.

// The generic role-gated cancel for a periodic or event spawner. The callback uses a static
// counter per call site (the macro), so each spawner's first three and every sixtieth log
// lines are distinguishable.
#define MAKE_SPAWNER_CANCEL(fn_name, log_tag)                                       \
bool fn_name(void* self, void* /*params*/) {                                        \
    auto* s = LoadSession();                                                        \
    /* running()-gated, not bare role() -- the post-session SP-bleed class (see above) */ \
    if (!s || !s->running() || s->role() != coop::net::Role::Client) return false;  \
    static std::atomic<uint64_t> sCount{0};                                         \
    const uint64_t n = sCount.fetch_add(1, std::memory_order_relaxed) + 1;          \
    if (n <= 3 || (n % 60) == 0) {                                                  \
        UE_LOGI("garbage_sync[%s PRE]: client-cancel spawner %p (call #%llu)",      \
                log_tag, self, static_cast<unsigned long long>(n));                 \
    }                                                                               \
    return true;                                                                    \
}

MAKE_SPAWNER_CANCEL(OnEventTrashPilesOverlapPre,
                    "event_trashPiles.BndEvt")
MAKE_SPAWNER_CANCEL(OnArirTrasherTrashPre,
                    "arirTrasher.trash")
#undef MAKE_SPAWNER_CANCEL

// The trash-bits cleaner's class, resolved at install for the filter below.
void* g_trashBitsCleanerCls = nullptr;

// The cleaner is NOT a spawner and cannot use the macro above. Its begin-play box-overlaps and
// DESTROYS actors, so cancelling it on a client is only right where the host's destroy reaches
// the client some other way -- which is true of the trash bits and of nothing else in the family.
// The verb is declared on baseCleaner_C, so the one UFunction also dispatches for the clump,
// grime and wall-crack cleaners; wall cracks have no sync lane anywhere in this tree, so a
// family-wide cancel would leave a client holding cracks the host cleaned, with nothing to
// reconcile them. Hence the instance filter, the same shape the container guard uses above.
bool OnBaseCleanerTrashBitsBeginPlayPre(void* self, void* /*params*/) {
    auto* s = LoadSession();
    if (!s || !s->running() || s->role() != coop::net::Role::Client) return false;
    if (!g_trashBitsCleanerCls || R::ClassOf(self) != g_trashBitsCleanerCls) return false;
    static std::atomic<uint64_t> sCount{0};
    const uint64_t n = sCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 3 || (n % 60) == 0) {
        UE_LOGI("garbage_sync[baseCleaner_trashBits.BeginPlay PRE]: client-cancel cleaner %p "
                "(call #%llu)", self, static_cast<unsigned long long>(n));
    }
    return true;
}

// State for the spawner installs, independent of the container latch so one success does
// not pre-empt the other's retry loop.
std::atomic<bool> g_spawnersInstalled{false};

UE_FACT_FN(kRowTrashPilesOverlap, "garbage_sync", L"event_trashPiles_C",
           L"BndEvt__event_funnyGascans_Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature",
           Dispatch);
UE_FACT_FN(kRowArirTrasherTrash, "garbage_sync", L"arirTrasher_C", L"trash", Dispatch);
UE_FACT_FN(kRowTrashBitsBeginPlay, "garbage_sync", L"baseCleaner_trashBits_C", L"ReceiveBeginPlay", Dispatch);
UE_FACT_FN(kRowReceiveTick, "garbage_sync", L"prop_garbageContainer_C", L"ReceiveTick", Dispatch);

bool InstallSpawnerSuppressors() {
    if (g_spawnersInstalled.load(std::memory_order_acquire)) return true;
    using ue_wrap::game_thread::UFunctionInterceptor;
    struct Target {
        const ue_wrap::facts::Function* row;
        UFunctionInterceptor cb;
        const char* tag;
        bool settled;     // registered, or refused for good: a settled row is not tried again
        bool registered;
    };
    // The bound-event name for the trash-piles event is the full canonical delegate signature
    // from the header dump; long names are routine in blueprint overlap handlers, and the
    // function lookup matches by name.
    //
    // Each row is asked for the DISPATCH function, not the declaration. The trash-bits cleaner
    // declares nothing at all and inherits its begin-play from the base cleaner, so FindFunction
    // -- exact-owner by contract -- returned null for it and the cancel was never installed at
    // all, leaving a client to run a body that box-overlaps and destroys props the host holds.
    // The declarer being the base means one UFunction serves all four cleaners, so the callback
    // filters on the instance; the comment above it says why the family is the wrong scope.
    static Target targets[] = {
        {&kRowTrashPilesOverlap,
            &OnEventTrashPilesOverlapPre,
            "event_trashPiles.BndEvt", false, false},
        {&kRowArirTrasherTrash,
            &OnArirTrasherTrashPre,
            "arirTrasher.trash", false, false},
        {&kRowTrashBitsBeginPlay,
            &OnBaseCleanerTrashBitsBeginPlayPre,
            "baseCleaner_trashBits.BeginPlay", false, false},
    };
    int settled = 0;
    for (auto& t : targets) {
        if (t.settled) { ++settled; continue; }
        // One index probe while the class is not loaded; the next call asks again.
        void* cls = ue_wrap::object_index::ClassByName(t.row->Class());
        if (!cls) continue;
        // A Blueprint class loads with its functions, so from here the row settles either way: a
        // missing name is a recooked Blueprint, and a full table is a capacity fault to fix, not a
        // slot to wait for.
        t.settled = true;
        ++settled;
        const ue_wrap::facts::Resolved fn = ue_wrap::facts::ResolveOn(*t.row, cls);
        if (!fn) {
            UE_LOGW("garbage_sync[spawner]: UFunction '%ls' not found on %ls or its supers -- that "
                    "spawner runs on a client", t.row->Name(), t.row->Class());
            continue;
        }
        void* const declarer = R::OuterOf(fn.Fn());  // the class the dispatch climb stopped on
        // The class its callback filters on, captured from the row that owns it -- not a second
        // lookup, which would be another walk of the object array.
        if (t.cb == &OnBaseCleanerTrashBitsBeginPlayPre) g_trashBitsCleanerCls = cls;
        if (declarer != cls) {
            // One UFunction for the whole family under `declarer`, so this row's callback must
            // filter on the instance -- logged, because a silent family-wide seam is how a
            // sibling class gets cancelled by accident.
            UE_LOGI("garbage_sync[spawner]: %ls::%ls is declared on %ls -- one object for that "
                    "family, so the callback filters on the instance",
                    t.row->Class(), t.row->Name(), R::ToString(R::NameOf(declarer)).c_str());
        }
        if (!GT::RegisterInterceptor(fn, t.cb)) {
            UE_LOGE("garbage_sync[spawner]: RegisterInterceptor failed for %ls::%ls (the interceptor "
                    "table is full) -- that spawner runs on a client", t.row->Class(), t.row->Name());
            continue;
        }
        t.registered = true;
        UE_LOGI("garbage_sync[spawner]: PRE-interceptor installed -- %ls::%ls (%s)",
                t.row->Class(), t.row->Name(), t.tag);
    }
    // Latched once every row has settled. Install drives this half on its own until then: it used
    // to be called only from the tail of the container install, which had already latched and
    // returned early, so a class not loaded at that one instant stayed ungated for the session.
    const int total = static_cast<int>(sizeof(targets) / sizeof(targets[0]));
    if (settled == total) {
        g_spawnersInstalled.store(true, std::memory_order_release);
        int registered = 0;
        for (const auto& t : targets) registered += t.registered ? 1 : 0;
        UE_LOGI("garbage_sync[spawner]: install complete -- %d of %d spawners suppressed on client (tool_garbageSpawner_C deliberately allow-through per principle 6)",
                registered, total);
        return true;
    }
    return false;
}

}  // namespace

void SetSession(coop::net::Session* session) {
    g_session_ptr.store(session, std::memory_order_release);
}

void Install() {
    // The two halves settle independently, each on the classes the other does not resolve; a class
    // lookup is one index probe, so both run on every call until they have.
    InstallSpawnerSuppressors();
    if (g_installed.load(std::memory_order_acquire)) return;
    // The filter class is also the resolve subject: ask it which body ITS instances run, so a cook
    // that ever gives the garbage container its own ReceiveTick is hooked on that one instead of on
    // the base it would override (the R-11 rule; the declarer is logged when it is not this class).
    void* garbageCls = ue_wrap::object_index::ClassByName(L"prop_garbageContainer_C");
    if (!garbageCls) return;
    // Settled from here, as a spawner row is above.
    g_installed.store(true, std::memory_order_release);
    void* openCls = OpenContainerClass();
    const ue_wrap::facts::Resolved tickFn = ue_wrap::facts::ResolveOn(kRowReceiveTick, garbageCls);
    if (!tickFn) {
        UE_LOGW("garbage_sync: ReceiveTick not found on prop_garbageContainer_C or its supers -- "
                "BP class loaded but missing the expected name; the container runs on a client");
        return;
    }
    void* const declarer = R::OuterOf(tickFn.Fn());  // the class the dispatch climb stopped on
    if (declarer != garbageCls) {
        UE_LOGI("garbage_sync: ReceiveTick is declared on %ls -- one object for that family, so the "
                "callback filters on prop_openContainer_C descendants",
                R::ToString(R::NameOf(declarer)).c_str());
    }
    const bool okTick = GT::RegisterInterceptor(tickFn, &OnOpenContainerReceiveTickPre);
    const bool okGate = ue_wrap::script_gate::Watch(tickFn, kTagOpenContainerTick,
                                                    &OnOpenContainerTickScriptPre, nullptr);
    if (!okTick && !okGate) {
        UE_LOGE("garbage_sync: failed to hook prop_openContainer_C::ReceiveTick (interceptor=%d gate=%d)",
                okTick ? 1 : 0, okGate ? 1 : 0);
        return;
    }
    UE_LOGI("garbage_sync: installed -- ReceiveTick PRE-interceptor=%d script_gate=%d "
            "(client-side, openContainer UClass=%p, itemsInside@%d, declared on %ls)",
            okTick ? 1 : 0, okGate ? 1 : 0, openCls, g_itemsInsideOff,
            R::ToString(R::NameOf(declarer)).c_str());
}

void Tick() {
    auto* s = LoadSession();
    if (!s || !s->running()) return;
    const uint64_t nowMs = coop::net::NowMs();
    if (nowMs < g_nextGlueTickMs) return;
    g_nextGlueTickMs = nowMs + kGlueScanMs;
    if (s->role() == coop::net::Role::Host) TickHostGlue(s);
    else if (s->role() == coop::net::Role::Client && !g_clientPendingGlue.empty()) TickClientPendingGlue(nowMs);
}

void QueueConnectBroadcastForSlot(int peerSlot) {
    auto* s = LoadSession();
    if (!s || !s->running() || s->role() != coop::net::Role::Host) return;
    if (peerSlot < 1 || peerSlot >= coop::net::kMaxPeers) return;
    CollectHostGlued(g_hostGlued);
    size_t sent = 0;
    for (const auto& [childEid, containerEid] : g_hostGlued) {
        coop::net::OpenContainerGluePayload p{containerEid, childEid, 1};
        if (s->SendReliableToSlot(peerSlot, coop::net::ReliableKind::OpenContainerGlue, &p, sizeof(p))) {
            ++sent;
        }
    }
    if (sent > 0) {
        UE_LOGI("garbage_sync: connect replay -> slot %d sent %zu glued open-container child(ren)", peerSlot, sent);
    }
}

void OnOpenContainerGlue(const coop::net::OpenContainerGluePayload& p) {
    auto* s = LoadSession();
    if (!s || !s->running() || s->role() != coop::net::Role::Client) return;
    if (p.childEid == 0u || (p.glued != 0 && p.containerEid == 0u)) return;
    if (TryApplyClientGlue(p.containerEid, p.childEid, p.glued)) {
        g_clientPendingGlue.erase(p.childEid);
        return;
    }
    if (g_clientPendingGlue.size() >= kMaxPendingGlue &&
        g_clientPendingGlue.find(p.childEid) == g_clientPendingGlue.end()) {
        return;
    }
    g_clientPendingGlue[p.childEid] = PendingGlue{p.containerEid, p.glued, coop::net::NowMs() + kPendingGlueTtlMs};
}

void OnDisconnect() {
    g_hostGlued.clear();
    g_clientPendingGlue.clear();
    g_nextGlueTickMs = 0;
}

size_t HostGluedCount() { return g_hostGlued.size(); }

}  // namespace coop::garbage_sync
