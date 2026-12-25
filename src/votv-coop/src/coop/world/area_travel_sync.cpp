// coop/world/area_travel_sync.cpp -- see coop/world/area_travel_sync.h.

#include "coop/world/area_travel_sync.h"

#include "coop/cheats/item_catalog.h"
#include "coop/comms/chat_feed.h"
#include "coop/creatures/ambient_creature_sync.h"
#include "coop/element/element_deleter.h"
#include "coop/interactables/floppy_slot_sync.h"
#include "coop/interactables/sat_console_sync.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/player/death_revive.h"
#include "coop/player/movement_ledger.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/props/host_spawn_watcher.h"
#include "coop/props/prop_drive_host.h"
#include "coop/props/prop_snapshot.h"
#include "coop/props/remote_prop.h"
#include "coop/props/trash_mirror.h"
#include "coop/save/join_window_baseline.h"
#include "coop/save/save_block.h"
#include "coop/session/world_load_episode.h"
#include "coop/session/world_ready_answer.h"
#include "coop/world/ambient_fixture_sync.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/field_io.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/gc_pin.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/types.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/save_capture.h"
#include "ue_wrap/engine/spawn_menu.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/world/world_singleton.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

namespace coop::area_travel_sync {
namespace {

namespace N  = coop::net;
namespace R  = ue_wrap::reflection;
namespace E  = ue_wrap::engine;
namespace OI = ue_wrap::object_index;
namespace sg = ue_wrap::script_gate;
namespace WI = ue_wrap::world_identity;

UE_FACT_FN(kRowAreaTransitionActionName, "area_travel_sync", L"area_transition_C", L"actionName", Declared);
UE_FACT_FN(kRowLoadLevelAsArea, "area_travel_sync", L"lib_C", L"load level as area", Declared);

constexpr int kTagActionName = 0x41545241;   // 'ATRA'
constexpr int kTagLoadArea   = 0x41544C41;   // 'ATLA'

constexpr const wchar_t* kMainMap   = L"untitled_1";
constexpr const wchar_t* kCavesMap  = L"sl_caves";
constexpr const wchar_t* kTravelOpt = L"PQXYyeofZ8cr5rJD4YXLVw";

constexpr float    kReachCm        = 1200.f;
constexpr uint64_t kClientAskGapMs = 2000;
constexpr uint64_t kHostCooldownMs = 5000;
constexpr uint64_t kHostFlushMs    = 150;
constexpr uint64_t kTravelBoundMs  = 35000;

std::atomic<N::Session*> g_session{nullptr};
std::atomic<bool>        g_hostTravelInFlight{false};
bool g_watchedAction = false;
bool g_watchedLoad   = false;

// Authorized re-entrancy guard (game thread only).
int          g_allowDepth = 0;
std::wstring g_allowedLevel;

// Host state (game thread only).
uint32_t     g_travelSeq          = 0;
uint64_t     g_hostLastTravelMs   = 0;
uint64_t     g_hostTravelStartMs  = 0;
uint64_t     g_hostGoAtMs         = 0;
bool         g_hostGoPending      = false;
void*        g_hostFromWorld      = nullptr;
std::wstring g_hostPendingLevel;
std::wstring g_hostPendingArea;
std::wstring g_hostPendingEntrance;
bool         g_hostPendingSkipEvent = false;

// Client state (game thread only).
uint32_t g_lastClientSeq          = 0;
uint64_t g_clientLastAskMs        = 0;
bool     g_clientTravelInFlight   = false;
uint64_t g_clientTravelStartMs    = 0;
bool     g_clientReturnToMainPending = false;
uint64_t g_clientReturnToMainAtMs = 0;
void*    g_clientFromWorld        = nullptr;

struct DeferredGo {
    bool         pending = false;
    uint32_t     seq = 0;
    std::wstring level;
    std::wstring areaName;
    std::wstring entranceName;
    uint64_t     receivedAtMs = 0;
};
DeferredGo g_clientDeferredGo;

bool ClientWorldReadyForTravel() {
    return WI::CurrentWorldKind() == WI::WorldKind::Gameplay &&
           ue_wrap::world_singleton::Gamemode() != nullptr &&
           ue_wrap::world_singleton::GameInstance() != nullptr &&
           coop::players::Registry::Get().Local() != nullptr &&
           !coop::world_load_episode::AwaitingSaveReplay();
}

uint64_t NowMs() { return ::GetTickCount64(); }

bool EqualsI(const std::wstring& a, const wchar_t* b) {
    if (!b) return false;
    return ::_wcsicmp(a.c_str(), b) == 0;
}

std::wstring CanonicalAreaName(const std::wstring& targetLevel, const std::wstring& rawArea) {
    if (EqualsI(targetLevel, kCavesMap)) return rawArea.empty() ? std::wstring(L"caves") : rawArea;
    if (EqualsI(targetLevel, kMainMap)) return {};
    return rawArea;
}

bool ContainsI(const std::wstring& hay, const wchar_t* needle) {
    if (!needle || !*needle) return false;
    std::wstring h = hay, n = needle;
    std::transform(h.begin(), h.end(), h.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    std::transform(n.begin(), n.end(), n.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return h.find(n) != std::wstring::npos;
}

std::string NarrowAscii(const std::wstring& w, size_t maxChars) {
    std::string out;
    const size_t n = (std::min)(w.size(), maxChars);
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const wchar_t c = w[i];
        out.push_back((c >= 0 && c < 128) ? static_cast<char>(c) : '?');
    }
    return out;
}

template <size_t NBytes>
void CopyCStr(char (&dst)[NBytes], const std::wstring& src) {
    const std::string s = NarrowAscii(src, NBytes - 1);
    std::memset(dst, 0, NBytes);
    std::memcpy(dst, s.data(), s.size());
}

template <size_t NBytes>
std::wstring ReadWStr(const char (&src)[NBytes]) {
    size_t len = 0;
    while (len < NBytes && src[len] != '\0') ++len;
    std::wstring out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(src[i])));
    return out;
}

std::wstring ReadFNameField(void* obj, const wchar_t* prop) {
    if (!obj || !R::IsLive(obj)) return {};
    const int32_t off = R::FindPropertyOffset(R::ClassOf(obj), prop);
    if (off < 0) return {};
    const R::FName n = *reinterpret_cast<const R::FName*>(static_cast<const uint8_t*>(obj) + off);
    return R::NameEquals(n, L"None") ? std::wstring() : R::ToString(n);
}

std::wstring ReadFStrField(void* obj, const wchar_t* prop) {
    if (!obj || !R::IsLive(obj)) return {};
    const int32_t off = R::FindPropertyOffset(R::ClassOf(obj), prop);
    if (off < 0) return {};
    return ue_wrap::field_io::ReadFStringAt(obj, off);
}

bool ReadBoolField(void* obj, const wchar_t* prop, bool dflt) {
    if (!obj || !R::IsLive(obj)) return dflt;
    int32_t off = -1;
    uint8_t mask = 0;
    if (!R::FindBoolProperty(R::ClassOf(obj), prop, off, mask)) return dflt;
    return (static_cast<const uint8_t*>(obj)[off] & mask) != 0;
}

void* ReadObjectField(void* obj, const wchar_t* prop) {
    if (!obj || !R::IsLive(obj)) return nullptr;
    const int32_t off = R::FindPropertyOffset(R::ClassOf(obj), prop);
    if (off < 0) return nullptr;
    void* p = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + off);
    return (p && R::IsLive(p)) ? p : nullptr;
}

std::wstring ResolveEffectiveTarget(const std::wstring& rawLevel) {
    if (!rawLevel.empty() && !EqualsI(rawLevel, L"None")) return rawLevel;
    void* gi = ue_wrap::world_singleton::GameInstance();
    void* meta = ReadObjectField(gi, L"metadataObject");
    std::wstring starter = ReadFNameField(meta, L"starterMap");
    if (!starter.empty() && !EqualsI(starter, L"None")) return starter;
    return kMainMap;
}

bool TargetMatchesCurrentWorld(const std::wstring& target) {
    const bool inCaves = WI::IsInCavesWorld();
    if (EqualsI(target, kCavesMap)) return inCaves;
    if (EqualsI(target, kMainMap))  return !inCaves && WI::CurrentWorldKind() == WI::WorldKind::Gameplay;
    return false;
}

void SendRefuse(N::Session* s, int slot, uint32_t seq) {
    if (!s || slot < 1 || slot >= N::kMaxPeers) return;
    N::AreaTravelGoPayload out{};
    out.travelSeq = seq;
    out.op = 2;
    s->SendReliableToSlot(slot, N::ReliableKind::AreaTravelGo, &out, sizeof(out));
}

void ClientSendIntent(N::Session* s, const std::wstring& level, const std::wstring& areaName,
                      const std::wstring& entranceName) {
    if (!s || !s->connected()) return;
    const uint64_t now = NowMs();
    if (g_clientTravelInFlight || now - g_clientLastAskMs < kClientAskGapMs) return;
    g_clientLastAskMs = now;
    N::AreaTravelIntentPayload p{};
    CopyCStr(p.level, level);
    CopyCStr(p.areaName, areaName);
    CopyCStr(p.entranceName, entranceName);
    const bool sent = s->SendReliableToSlot(0, N::ReliableKind::AreaTravelIntent, &p, sizeof(p));
    UE_LOGI("area_travel_sync: CLIENT requested group travel to '%ls' (area='%ls', entrance='%ls', sent=%d)",
            level.c_str(), areaName.c_str(), entranceName.c_str(), sent ? 1 : 0);
    if (sent)
        coop::chat_feed::Push(L"Requesting group travel...", coop::chat_feed::Keep::Transient);
}

bool RequesterNearTransition(int slot, const std::wstring& targetLevel) {
    coop::RemotePlayer* rp = coop::players::Registry::Get().Puppet(static_cast<uint8_t>(slot));
    ue_wrap::FVector bodyAt{};
    if (!rp || !rp->valid() || !rp->TryGetLocation(bodyAt)) return false;
    void* cls = OI::ClassByName(L"area_transition_C");
    if (!cls) cls = R::FindClass(L"area_transition_C");
    if (!cls) return false;

    struct Ctx {
        ue_wrap::FVector bodyAt;
        std::wstring target;
        bool ok = false;
    } ctx{bodyAt, targetLevel, false};

    auto check = [](void* c, void* obj, int32_t) {
        auto* k = static_cast<Ctx*>(c);
        if (k->ok || !obj || !R::IsLive(obj) || R::NameStartsWith(R::NameOf(obj), L"Default__")) return;
        const std::wstring eff = ResolveEffectiveTarget(ReadFNameField(obj, L"level"));
        if (::_wcsicmp(eff.c_str(), k->target.c_str()) != 0) return;
        ue_wrap::FVector at{};
        if (!E::TryGetActorLocation(obj, at)) return;
        const float dx = at.X - k->bodyAt.X;
        const float dy = at.Y - k->bodyAt.Y;
        const float dz = at.Z - k->bodyAt.Z;
        if (dx * dx + dy * dy + dz * dz <= kReachCm * kReachCm) k->ok = true;
    };

    if (OI::IsSeeded()) {
        OI::ForEachInstance(cls, check, &ctx);
    } else {
        for (void* obj : R::FindObjectsByClass(L"area_transition_C")) check(&ctx, obj, -1);
    }
    return ctx.ok;
}

bool SkipEventAtLocalTransition(const std::wstring& targetLevel) {
    void* cls = OI::ClassByName(L"area_transition_C");
    if (!cls) return false;
    struct Ctx {
        std::wstring target;
        bool skip = false;
    } ctx{targetLevel, false};
    OI::ForEachInstance(cls, [](void* c, void* obj, int32_t) {
        auto* k = static_cast<Ctx*>(c);
        if (k->skip || !obj || !R::IsLive(obj) || R::NameStartsWith(R::NameOf(obj), L"Default__")) return;
        const std::wstring eff = ResolveEffectiveTarget(ReadFNameField(obj, L"level"));
        if (::_wcsicmp(eff.c_str(), k->target.c_str()) == 0 && ReadBoolField(obj, L"skipEvent", false))
            k->skip = true;
    }, &ctx);
    return ctx.skip;
}

struct ScopedAllowTravel {
    explicit ScopedAllowTravel(const std::wstring& level) : prev_(g_allowedLevel) {
        g_allowedLevel = level;
        ++g_allowDepth;
    }
    ~ScopedAllowTravel() {
        --g_allowDepth;
        g_allowedLevel = prev_;
    }
    std::wstring prev_;
};

bool CallSaveSlotSave(void* gm, void* saveSlot, bool tempAllowDisableSave, bool skipEventBlock) {
    if (!saveSlot || !R::IsLive(saveSlot)) return false;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(saveSlot), L"save");
    if (!fn) return false;
    ue_wrap::ParamFrame f(fn);
    if (!f.valid()) return false;
    // a0.10.0_2 signature: save(asBackup, asAutosave, skipEventBlock).
    if (R::FindParamOffset(fn, L"asBackup") >= 0) f.Set<bool>(L"asBackup", false);
    if (R::FindParamOffset(fn, L"asAutosave") >= 0) f.Set<bool>(L"asAutosave", false);
    if (R::FindParamOffset(fn, L"skipEventBlock") >= 0) f.Set<bool>(L"skipEventBlock", skipEventBlock);
    int32_t dsOff = -1;
    uint8_t dsMask = 0;
    bool wasDisabled = false;
    if (tempAllowDisableSave && gm && R::IsLive(gm) &&
        R::FindBoolProperty(R::ClassOf(gm), L"disableSave", dsOff, dsMask)) {
        auto* p = static_cast<uint8_t*>(gm) + dsOff;
        wasDisabled = (*p & dsMask) != 0;
        if (wasDisabled) *p &= static_cast<uint8_t>(~dsMask);
    }
    const bool ok = ue_wrap::Call(saveSlot, f);
    if (wasDisabled) static_cast<uint8_t*>(gm)[dsOff] |= dsMask;
    return ok;
}

void CallSaveMainSave(void* saveMain) {
    if (!saveMain || !R::IsLive(saveMain)) return;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(saveMain), L"save");
    if (!fn) return;
    ue_wrap::ParamFrame f(fn);
    if (f.valid()) ue_wrap::Call(saveMain, f);
}

bool ExecuteLocalAreaTravel(const std::wstring& targetLevel, const std::wstring& areaName,
                            const std::wstring& entranceName, bool isHost, bool skipEvent) {
    void* gm = ue_wrap::world_singleton::Gamemode();
    void* gi = ue_wrap::world_singleton::GameInstance();
    void* libCdo = R::FindClassDefaultObject(L"lib_C");
    void* loadAreaFn = libCdo ? R::FindFunction(R::ClassOf(libCdo), L"load level as area") : nullptr;
    if (!gm || !gi || !libCdo || !loadAreaFn) {
        UE_LOGE("area_travel_sync: ExecuteLocalAreaTravel missing refs (gm=%p gi=%p lib=%p fn=%p)",
                gm, gi, libCdo, loadAreaFn);
        return false;
    }

    // 1. Preserve player inventory/vitals across OpenLevel via GameInstance.transferPlayerData.
    if (void* prepFn = R::FindFunction(R::ClassOf(gm), L"preparePlayerDataForTransfer")) {
        ue_wrap::ParamFrame pf(prepFn);
        if (pf.valid()) ue_wrap::Call(gm, pf);
    }

    // 2. Write arrivedFromArea so the destination spawns the player at the matching area_out_C.
    const int32_t arrivedOff = R::FindPropertyOffset(R::ClassOf(gi), L"arrivedFromArea");
    if (arrivedOff >= 0) ue_wrap::field_io::WriteFStringField(gi, arrivedOff, entranceName);

    // 3. Persist current area's state before swapping slots (host owns persistence; clients leave
    // their throwaway zcoop_*/main.sav untouched so returning to untitled_1 never tries to write
    // into the host's folder or corrupt the client's local scratch main.sav).
    const std::wstring effArea = CanonicalAreaName(targetLevel, areaName);
    if (isHost) {
        if (!CallSaveSlotSave(gm, ReadObjectField(gm, L"save_slot"), /*tempAllowDisableSave=*/false,
                              /*skipEventBlock=*/skipEvent)) {
            UE_LOGW("area_travel_sync: HOST save_slot->save failed before travelling to '%ls' (skipEvent=%d)",
                    targetLevel.c_str(), skipEvent ? 1 : 0);
        }
        CallSaveMainSave(ReadObjectField(gm, L"save_main"));
    } else if (EqualsI(targetLevel, kMainMap)) {
        g_clientReturnToMainPending = true;
        g_clientReturnToMainAtMs = NowMs();
    } else if (EqualsI(targetLevel, kCavesMap)) {
        g_clientReturnToMainPending = false;
        g_clientReturnToMainAtMs = 0;
    }

    // 4. Execute lib_C::load level as area(level, option, areaName, __WorldContext).
    R::FName lvlName = ue_wrap::fname_utils::StringToFName(targetLevel.c_str());
    if (lvlName.ComparisonIndex == 0 && lvlName.Number == 0) {
        UE_LOGE("area_travel_sync: StringToFName('%ls') returned NAME_None", targetLevel.c_str());
        return false;
    }

    std::wstring opt = kTravelOpt;
    std::wstring area = effArea;
    R::FString fOpt{opt.data(), static_cast<int32_t>(opt.size()) + 1, static_cast<int32_t>(opt.size()) + 1};
    R::FString fArea{area.data(), static_cast<int32_t>(area.size()) + 1, static_cast<int32_t>(area.size()) + 1};

    ue_wrap::ParamFrame f(loadAreaFn);
    if (!f.valid() ||
        !f.SetRaw(L"level", &lvlName, sizeof(lvlName)) ||
        !f.SetRaw(L"option", &fOpt, sizeof(fOpt)) ||
        !f.SetRaw(L"areaName", &fArea, sizeof(fArea)) ||
        !f.Set<void*>(L"__WorldContext", gm)) {
        UE_LOGE("area_travel_sync: failed to populate 'load level as area' ParamFrame");
        return false;
    }

    if (isHost) coop::sat_console_sync::OnWorldChange();
    coop::trash_mirror::OnWorldChange();
    if (!isHost) {
        coop::remote_prop::OnWorldChange();
        coop::element::ElementDeleter::Get().Flush();
    }
    ue_wrap::GcPin::ReportWorldScopedPins("AreaTravelPreLoad");

    if (isHost) {
        void* giMeta = ReadObjectField(gi, L"metadataObject");
        const std::wstring giFolder = ReadFStrField(gi, L"folderSlotName");
        UE_LOGI("area_travel_sync: HOST pre-travel GI state (folder='%ls' metadata=%p gm_save=%p)",
                giFolder.c_str(), giMeta, ReadObjectField(gm, L"save_slot"));
        if (!giMeta || giFolder.empty()) {
            UE_LOGE("area_travel_sync: HOST GameInstance missing metadata or folderSlotName "
                    "(folder='%ls' metadata=%p) -- area travel may fail or write to root SaveGames",
                    giFolder.c_str(), giMeta);
        }
    }

    ScopedAllowTravel allowScope(targetLevel);
    bool ok = false;
    if (!isHost) {
        coop::save_block::ScopedScratchAreaWrite scratch;
        ok = ue_wrap::Call(libCdo, f);
    } else {
        ok = ue_wrap::Call(libCdo, f);
    }
    UE_LOGI("area_travel_sync: %s executed load level as area('%ls', area='%ls', entrance='%ls') ok=%d",
            isHost ? "HOST" : "CLIENT", targetLevel.c_str(), effArea.c_str(), entranceName.c_str(), ok ? 1 : 0);
    return ok;
}

void HostStartGroupTravel(const std::wstring& targetLevel, const std::wstring& areaName,
                          const std::wstring& entranceName, bool skipEvent, int requesterSlot) {
    const std::wstring effArea = CanonicalAreaName(targetLevel, areaName);
    N::Session* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || s->role() != N::Role::Host) return;
    const uint64_t now = NowMs();

    if (!IsCoopAllowedTravelLevel(targetLevel)) {
        coop::chat_feed::Push(L"That way is closed while playing together.", coop::chat_feed::Keep::Transient);
        if (requesterSlot > 0) SendRefuse(s, requesterSlot, g_travelSeq);
        return;
    }
    if (g_hostTravelInFlight.load(std::memory_order_acquire) || now - g_hostLastTravelMs < kHostCooldownMs) {
        UE_LOGI("area_travel_sync: HOST ignored travel request (inFlight=%d cooldown=%llu ms)",
                g_hostTravelInFlight.load(std::memory_order_acquire) ? 1 : 0,
                static_cast<unsigned long long>(now - g_hostLastTravelMs));
        if (requesterSlot > 0) SendRefuse(s, requesterSlot, g_travelSeq);
        return;
    }
    if (TargetMatchesCurrentWorld(targetLevel)) {
        UE_LOGI("area_travel_sync: HOST ignored travel to '%ls' -- already in that world", targetLevel.c_str());
        return;
    }
    if (requesterSlot > 0 && !RequesterNearTransition(requesterSlot, targetLevel)) {
        UE_LOGW("area_travel_sync: HOST refused slot %d travel to '%ls' -- out of reach",
                requesterSlot, targetLevel.c_str());
        SendRefuse(s, requesterSlot, g_travelSeq);
        return;
    }
    if (!skipEvent && ue_wrap::save_capture::GameEventState() == ue_wrap::save_capture::EventState::On) {
        UE_LOGI("area_travel_sync: HOST refused travel to '%ls' -- active event blocks departure",
                targetLevel.c_str());
        if (requesterSlot == 0)
            coop::chat_feed::Push(L"Cannot travel during an active event.", coop::chat_feed::Keep::Transient);
        else
            SendRefuse(s, requesterSlot, g_travelSeq);
        return;
    }

    const uint32_t seq = ++g_travelSeq;
    g_hostLastTravelMs = now;
    g_hostTravelStartMs = now;
    g_hostFromWorld = WI::CurrentWorld();
    g_hostTravelInFlight.store(true, std::memory_order_release);
    g_hostGoPending = true;
    g_hostGoAtMs = now + (s->connected() ? kHostFlushMs : 0);
    g_hostPendingLevel = targetLevel;
    g_hostPendingArea = effArea;
    g_hostPendingEntrance = entranceName;
    g_hostPendingSkipEvent = skipEvent;

    // Reset per-world host trackers ahead of the travel burst so old-world rows never pollute the
    // destination or trigger false discontinuity warnings.
    coop::movement_ledger::ResetAllForAreaTravel();
    coop::host_spawn_watcher::OnWorldChange();
    coop::prop_drive_host::OnWorldChange();
    coop::floppy_slot_sync::OnWorldChange();
    coop::ambient_creature_sync::OnWorldChange();
    coop::ambient_fixture_sync::OnWorldChange();
    coop::cheats::item_catalog::OnWorldChange();
    ue_wrap::spawn_menu::OnWorldChange();

    // Grant every connected client an MV-H34 replay credit so unlimited round-trips never kick.
    for (int slot = 1; slot < N::kMaxPeers; ++slot) {
        if (s->IsSlotConnected(slot)) coop::world_ready_answer::GrantAreaTravelReplay(slot);
    }

    N::AreaTravelGoPayload go{};
    go.travelSeq = seq;
    go.op = 1;
    CopyCStr(go.level, targetLevel);
    CopyCStr(go.areaName, effArea);
    CopyCStr(go.entranceName, entranceName);
    if (s->connected()) s->SendReliable(N::ReliableKind::AreaTravelGo, &go, sizeof(go));
    for (int slot = 1; slot < N::kMaxPeers; ++slot) {
        if (!s->IsSlotConnected(slot)) continue;
        coop::join_window_baseline::ClearForSlot(slot);
        coop::prop_snapshot::CancelForSlot(slot);
        s->MarkSlotWorldReady(slot, false);
    }

    const bool toCaves = EqualsI(targetLevel, kCavesMap);
    coop::chat_feed::Push(toCaves ? L"Travelling together to caves..." : L"Returning together to main map...",
                          coop::chat_feed::Keep::Transient);
    UE_LOGI("area_travel_sync: HOST broadcasting AreaTravelGo seq=%u level='%ls' area='%ls' entrance='%ls' (requester=%d)",
            seq, targetLevel.c_str(), effArea.c_str(), entranceName.c_str(), requesterSlot);
}

sg::Verdict OnAreaTransitionActionPre(const sg::Call& call) {
    N::Session* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || !call.object || !call.locals || !call.function) return sg::Verdict::Run;

    const int32_t nameOff = R::FindParamOffset(call.function, L"name");
    if (nameOff < 0) return sg::Verdict::Run;
    const auto& fs = *reinterpret_cast<const R::FString*>(call.locals + nameOff);
    const std::wstring actionName = (fs.Data && fs.Num > 1) ? std::wstring(fs.Data, fs.Data + (fs.Num - 1)) : std::wstring();
    if (!EqualsI(actionName, L"Enter")) return sg::Verdict::Run;

    const std::wstring targetLevel  = ResolveEffectiveTarget(ReadFNameField(call.object, L"level"));
    const std::wstring areaName     = ReadFStrField(call.object, L"areaName");
    const std::wstring entranceName = ReadFNameField(call.object, L"entranceName");
    const bool skipEvent            = ReadBoolField(call.object, L"skipEvent", false);

    if (!IsCoopAllowedTravelLevel(targetLevel)) {
        UE_LOGW("area_travel_sync: REFUSED area_transition_C::actionName(\"Enter\") target='%ls' area='%ls' "
                "-- blocked BEFORE save/createAreaSlot", targetLevel.c_str(), areaName.c_str());
        coop::chat_feed::Push(L"That way is closed while playing together.", coop::chat_feed::Keep::Transient);
        return sg::Verdict::Cancel;
    }

    if (s->role() == N::Role::Host) {
        HostStartGroupTravel(targetLevel, areaName, entranceName, skipEvent, /*requesterSlot=*/0);
    } else {
        ClientSendIntent(s, targetLevel, areaName, entranceName);
    }
    return sg::Verdict::Cancel;
}

sg::Verdict OnLoadLevelAsAreaPre(const sg::Call& call) {
    if (g_allowDepth > 0) return sg::Verdict::Run;
    N::Session* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || !call.locals || !call.function) return sg::Verdict::Run;

    const int32_t lvlOff  = R::FindParamOffset(call.function, L"level");
    const int32_t areaOff = R::FindParamOffset(call.function, L"areaName");
    if (lvlOff < 0) return sg::Verdict::Run;

    const R::FName lvl = *reinterpret_cast<const R::FName*>(call.locals + lvlOff);
    const std::wstring targetLevel = ResolveEffectiveTarget(R::ToString(lvl));
    std::wstring areaName;
    if (areaOff >= 0) areaName = ue_wrap::field_io::ReadFStringAt(call.locals, areaOff);

    if (!IsCoopAllowedTravelLevel(targetLevel)) {
        UE_LOGW("area_travel_sync: REFUSED lib_C::load level as area('%ls', area='%ls') "
                "-- blocked BEFORE createAreaSlot", targetLevel.c_str(), areaName.c_str());
        coop::death_revive::NoteSubLevelTravelRefused(false);
        coop::chat_feed::Push(L"That way is closed while playing together.", coop::chat_feed::Keep::Transient);
        return sg::Verdict::Cancel;
    }

    if (s->role() == N::Role::Host) {
        const bool skipEv = SkipEventAtLocalTransition(targetLevel);
        HostStartGroupTravel(targetLevel, areaName, L"", skipEv, /*requesterSlot=*/0);
    } else {
        ClientSendIntent(s, targetLevel, areaName, L"");
    }
    return sg::Verdict::Cancel;
}

}  // namespace

bool IsCoopAllowedTravelLevel(const std::wstring& level) {
    return EqualsI(level, kMainMap) || EqualsI(level, kCavesMap);
}

void Install(N::Session* session) {
    g_session.store(session, std::memory_order_release);
    if (!g_watchedAction) {
        g_watchedAction = sg::WatchName(kRowAreaTransitionActionName, kTagActionName,
                                        &OnAreaTransitionActionPre, nullptr);
    }
    if (!g_watchedLoad) {
        g_watchedLoad = sg::WatchName(kRowLoadLevelAsArea, kTagLoadArea,
                                      &OnLoadLevelAsAreaPre, nullptr);
    }
}

void Tick() {
    N::Session* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running()) return;

    const uint64_t now = NowMs();
    if (s->role() == N::Role::Host) {
        if (g_hostGoPending && now >= g_hostGoAtMs) {
            g_hostGoPending = false;
            const std::wstring level = g_hostPendingLevel;
            const std::wstring area = g_hostPendingArea;
            const std::wstring entrance = g_hostPendingEntrance;
            const bool skipEvent = g_hostPendingSkipEvent;
            ue_wrap::game_thread::Post([level, area, entrance, skipEvent] {
                if (!ExecuteLocalAreaTravel(level, area, entrance, /*isHost=*/true, skipEvent)) {
                    g_hostTravelInFlight.store(false, std::memory_order_release);
                    coop::chat_feed::Push(L"Area travel failed on host.", coop::chat_feed::Keep::Transient);
                }
            });
        }
        if (g_hostTravelInFlight.load(std::memory_order_acquire) &&
            !g_hostGoPending && now - g_hostTravelStartMs >= kTravelBoundMs) {
            UE_LOGW("area_travel_sync: HOST travel timed out after %llu ms -- clearing in-flight latch",
                    static_cast<unsigned long long>(kTravelBoundMs));
            g_hostTravelInFlight.store(false, std::memory_order_release);
            coop::world_ready_answer::FlushDeferredAreaTravel(*s);
        }
    } else {
        if (g_clientDeferredGo.pending) {
            if (now - g_clientDeferredGo.receivedAtMs >= 120000) {
                UE_LOGW("area_travel_sync: CLIENT deferred AreaTravelGo seq=%u level='%ls' expired after 120s",
                        g_clientDeferredGo.seq, g_clientDeferredGo.level.c_str());
                g_clientDeferredGo = {};
            } else if (!g_clientTravelInFlight && ClientWorldReadyForTravel()) {
                DeferredGo dg = std::move(g_clientDeferredGo);
                g_clientDeferredGo = {};
                if (TargetMatchesCurrentWorld(dg.level)) {
                    UE_LOGI("area_travel_sync: CLIENT deferred AreaTravelGo seq=%u level='%ls' already satisfied by current world",
                            dg.seq, dg.level.c_str());
                } else {
                    g_clientTravelInFlight = true;
                    g_clientTravelStartMs = now;
                    g_clientFromWorld = WI::CurrentWorld();
                    const bool toCaves = EqualsI(dg.level, kCavesMap);
                    coop::chat_feed::Push(toCaves ? L"Travelling together to caves..." : L"Returning together to main map...",
                                          coop::chat_feed::Keep::Transient);
                    coop::world_load_episode::RaiseReconcileForReload();
                    UE_LOGI("area_travel_sync: CLIENT executing deferred AreaTravelGo seq=%u level='%ls'",
                            dg.seq, dg.level.c_str());
                    ue_wrap::game_thread::Post([level = dg.level, area = dg.areaName, entrance = dg.entranceName] {
                        if (!ExecuteLocalAreaTravel(level, area, entrance, /*isHost=*/false, /*skipEvent=*/false)) {
                            g_clientTravelInFlight = false;
                            coop::chat_feed::Push(L"Area travel failed on client.", coop::chat_feed::Keep::Transient);
                        }
                    });
                }
            }
        }
        if (g_clientTravelInFlight && now - g_clientTravelStartMs >= kTravelBoundMs) {
            UE_LOGW("area_travel_sync: CLIENT travel timed out after %llu ms -- clearing in-flight latch",
                    static_cast<unsigned long long>(kTravelBoundMs));
            g_clientTravelInFlight = false;
        }
    }
}

void OnIntent(int senderSlot, const N::AreaTravelIntentPayload& p) {
    if (senderSlot < 1 || senderSlot >= N::kMaxPeers) return;
    const std::wstring level    = ResolveEffectiveTarget(ReadWStr(p.level));
    const std::wstring areaName = ReadWStr(p.areaName);
    const std::wstring entrance = ReadWStr(p.entranceName);
    const bool skipEvent = SkipEventAtLocalTransition(level);
    HostStartGroupTravel(level, areaName, entrance, skipEvent, senderSlot);
}

void OnGo(const N::AreaTravelGoPayload& p) {
    N::Session* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || s->role() == N::Role::Host) return;
    if (p.op == 2) {
        coop::chat_feed::Push(L"Travel refused by host (event active or out of reach).",
                              coop::chat_feed::Keep::Transient);
        return;
    }
    if (p.op != 1 || p.travelSeq == g_lastClientSeq) return;
    const std::wstring level    = ResolveEffectiveTarget(ReadWStr(p.level));
    const std::wstring areaName = ReadWStr(p.areaName);
    const std::wstring entrance = ReadWStr(p.entranceName);
    if (!IsCoopAllowedTravelLevel(level)) {
        UE_LOGW("area_travel_sync: CLIENT ignored disallowed AreaTravelGo('%ls')", level.c_str());
        return;
    }
    g_lastClientSeq = p.travelSeq;
    if (!ClientWorldReadyForTravel()) {
        g_clientDeferredGo = DeferredGo{true, p.travelSeq, level, areaName, entrance, NowMs()};
        UE_LOGI("area_travel_sync: CLIENT deferred AreaTravelGo seq=%u level='%ls' -- world/gamemode not ready yet",
                p.travelSeq, level.c_str());
        return;
    }
    g_clientDeferredGo = {};
    g_clientTravelInFlight = true;
    g_clientTravelStartMs = NowMs();
    g_clientFromWorld = WI::CurrentWorld();

    const bool toCaves = EqualsI(level, kCavesMap);
    coop::chat_feed::Push(toCaves ? L"Travelling together to caves..." : L"Returning together to main map...",
                          coop::chat_feed::Keep::Transient);
    coop::world_load_episode::RaiseReconcileForReload();

    UE_LOGI("area_travel_sync: CLIENT executing AreaTravelGo seq=%u level='%ls' area='%ls' entrance='%ls'",
            p.travelSeq, level.c_str(), areaName.c_str(), entrance.c_str());
    ue_wrap::game_thread::Post([level, areaName, entrance] {
        if (!ExecuteLocalAreaTravel(level, areaName, entrance, /*isHost=*/false, /*skipEvent=*/false)) {
            g_clientTravelInFlight = false;
            coop::chat_feed::Push(L"Area travel failed on client.", coop::chat_feed::Keep::Transient);
        }
    });
}

bool HostTravelInFlight() {
    return g_hostTravelInFlight.load(std::memory_order_acquire);
}

bool ClientTravelInFlight() {
    return g_clientTravelInFlight;
}

bool HasDeferredGo() {
    return g_clientDeferredGo.pending;
}

bool IsAuthorizedTravel(const std::wstring& level) {
    return g_allowDepth > 0 && !g_allowedLevel.empty() &&
           ::_wcsicmp(level.c_str(), g_allowedLevel.c_str()) == 0;
}

bool ConsumeRecentAreaReturnToMain() {
    if (!g_clientReturnToMainPending) return false;
    const uint64_t age = NowMs() - g_clientReturnToMainAtMs;
    g_clientReturnToMainPending = false;
    g_clientReturnToMainAtMs = 0;
    return age <= 180000;
}

bool FindTransitionToCaves(ue_wrap::FVector& outLoc) {
    void* cls = OI::ClassByName(L"area_transition_C");
    if (!cls) cls = R::FindClass(L"area_transition_C");
    if (!cls) return false;

    struct Ctx {
        ue_wrap::FVector loc{};
        bool found = false;
    } ctx;

    auto check = [](void* c, void* obj, int32_t) {
        auto* k = static_cast<Ctx*>(c);
        if (k->found || !obj || !R::IsLive(obj) || R::NameStartsWith(R::NameOf(obj), L"Default__")) return;
        const std::wstring eff = ResolveEffectiveTarget(ReadFNameField(obj, L"level"));
        if (!EqualsI(eff, kCavesMap)) return;
        ue_wrap::FVector at{};
        if (E::TryGetActorLocation(obj, at)) {
            k->loc = at;
            k->found = true;
        }
    };

    if (OI::IsSeeded()) {
        OI::ForEachInstance(cls, check, &ctx);
    } else {
        for (void* obj : R::FindObjectsByClass(L"area_transition_C")) check(&ctx, obj, -1);
    }
    if (ctx.found) outLoc = ctx.loc;
    return ctx.found;
}

bool OnWorldReseeded(N::Session& session, void* newWorld) {
    if (session.role() == N::Role::Host) {
        if (g_hostTravelInFlight.load(std::memory_order_acquire) && newWorld && newWorld != g_hostFromWorld) {
            UE_LOGI("area_travel_sync: HOST arrived in new world %p (from %p) -- flushing deferred announces",
                    newWorld, g_hostFromWorld);
            g_hostTravelInFlight.store(false, std::memory_order_release);
            g_hostGoPending = false;
            g_hostFromWorld = nullptr;
            coop::movement_ledger::ResetAllForAreaTravel();
            coop::host_spawn_watcher::OnWorldChange();
            coop::prop_drive_host::OnWorldChange();
            coop::floppy_slot_sync::OnWorldChange();
            coop::cheats::item_catalog::OnWorldChange();
            ue_wrap::spawn_menu::OnWorldChange();
            coop::world_ready_answer::FlushDeferredAreaTravel(session);
            return true;
        }
    } else {
        if (g_clientTravelInFlight && newWorld && newWorld != g_clientFromWorld) {
            UE_LOGI("area_travel_sync: CLIENT arrived in new world %p (from %p)", newWorld, g_clientFromWorld);
            g_clientTravelInFlight = false;
            g_clientFromWorld = nullptr;
            return true;
        }
    }
    return false;
}

void DevTriggerTravel(const wchar_t* level) {
    if (!level) return;
    const std::wstring target(level);
    HostStartGroupTravel(target, CanonicalAreaName(target, L""), L"", /*skipEvent=*/true, /*requesterSlot=*/0);
}

void OnDisconnect() {
    N::Session* s = g_session.load(std::memory_order_acquire);
    const bool hostStillHosting = s && s->running() && s->role() == N::Role::Host;
    if (!hostStillHosting) {
        g_hostTravelInFlight.store(false, std::memory_order_release);
        g_hostGoPending = false;
        g_hostGoAtMs = 0;
        g_hostTravelStartMs = 0;
        g_hostLastTravelMs = 0;
        g_hostFromWorld = nullptr;
        g_hostPendingLevel.clear();
        g_hostPendingArea.clear();
        g_hostPendingEntrance.clear();
        g_hostPendingSkipEvent = false;
        g_allowDepth = 0;
        g_allowedLevel.clear();
    }
    g_lastClientSeq = 0;
    g_clientLastAskMs = 0;
    g_clientTravelInFlight = false;
    g_clientTravelStartMs = 0;
    g_clientReturnToMainPending = false;
    g_clientReturnToMainAtMs = 0;
    g_clientFromWorld = nullptr;
    g_clientDeferredGo = {};
}

}  // namespace coop::area_travel_sync
