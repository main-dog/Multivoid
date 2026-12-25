// coop/player/flashlight_click_sound.cpp -- see flashlight_click_sound.h.

#include "coop/player/flashlight_click_sound.h"

#include "coop/player/players_registry.h"
#include "coop/player/roster_ledger.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/sdk_profile.h"

#include <chrono>
#include <cstdint>

namespace coop::flashlight_click_sound {
namespace {

namespace P = ue_wrap::profile;
namespace R = ue_wrap::reflection;

constexpr uint64_t kMissingAssetRetryMs = 5000;

uint64_t NowMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// Per-peer last-applied state. Keyed on peerSlot NOT raw puppet pointer
// (the pointer would dangle after disconnect + respawn for the same peer
// slot). Sized to coop::players::kMaxPeers so a future bump of the central
// constant propagates here automatically (the prior local `kMaxPeers = 4`
// hardcode silently capped at 4 regardless). -1 = no apply yet (first
// packet's state always differs -> click plays).
//
// ApplyToPuppet (the only caller) runs on the game thread via GT::Post
// so plain int is safe -- no atomic needed.
// Reset when the slot's occupant changes (PerSlotState), so a newcomer starts with no apply.
struct LastApplied { int state = -1; };
coop::roster_ledger::PerSlotState<LastApplied> g_lastAppliedStateByPeer;

}  // namespace

void PlayIfStateChanged(void* puppetActor, uint8_t peerSlot, bool newState) {
    if (!puppetActor) return;

    // 1) State-change gate: skip if state matches last apply for this peer.
    //    Hold-F mode-change packets keep state=on (just mutate cones) -- those
    //    MUST NOT click. Press-F toggles always pass.
    const int curState = newState ? 1 : 0;
    bool stateChanged = false;
    if (peerSlot < coop::players::kMaxPeers) {
        stateChanged = (g_lastAppliedStateByPeer[peerSlot].state != curState);
        g_lastAppliedStateByPeer[peerSlot].state = curState;
    } else {
        // Out-of-range peer slot (defensive). Treat every apply as a state
        // change so we still click; the array is sized to the central
        // coop::players::kMaxPeers so this branch only fires on a
        // legitimately invalid peerSlot.
        stateChanged = true;
    }
    if (!stateChanged) return;

    // 2) Lazy-resolve the sound asset + attenuation by slot ref (RAW-073),
    //    retrying missing lookups at most once every 5 s so early packets do
    //    not spam full object-table walks.
    static ue_wrap::CachedObjRef sSoundAsset;
    static ue_wrap::CachedObjRef sAttenuation;
    static uint64_t              sNextSoundRetryMs = 0;
    static uint64_t              sNextAttRetryMs   = 0;

    void* soundAsset = sSoundAsset.Get();
    if (!soundAsset) {
        const uint64_t now = NowMs();
        if (now >= sNextSoundRetryMs) {
            sNextSoundRetryMs = now + kMissingAssetRetryMs;
            soundAsset = R::FindObject(P::name::FlashlightClickSoundName,
                                       P::name::SoundWaveClass);
            if (soundAsset) {
                sSoundAsset.Set(soundAsset);
                sNextSoundRetryMs = 0;
            }
        }
    }

    // 3) RULE 1 native path: construct our own USoundAttenuation through
    //    UGameplayStatics::SpawnObject, with no coupling to VOTV's cooked `att_*` content assets.
    //    Principle 7 puts the SpawnObject call, the eight raw att:: offset writes and AddToRoot
    //    behind ue_wrap::engine::SpawnSoundAttenuation; gameplay code holds only the cached
    //    pointer.
    //
    //    Sphere shape, sized a third of the generic baseline: 6.67 m full volume falling off to
    //    silence by ~73 m, where the baseline is 20 m and 220 m. Both terms are scaled by 1/3 so
    //    the whole envelope shrinks uniformly. The baseline carries a click across VOTV's outdoor
    //    map, which is right for the local player and too far for a REMOTE one's toggle.
    //
    //    Puppet-only by construction: PlayIfStateChanged is ONLY ever called from
    //    item_activate::ApplyToPuppet, the receiver path. The local player's own flashlight click
    //    is VOTV's native sound, which this code never touches, so the 1/3 affects only how far
    //    OTHERS hear a remote player's toggle.
    void* attenuation = sAttenuation.Get();
    if (!attenuation) {
        const uint64_t now = NowMs();
        if (now >= sNextAttRetryMs) {
            sNextAttRetryMs = now + kMissingAssetRetryMs;
            ue_wrap::engine::SoundAttenuationConfig cfg{};  // generic baseline
            cfg.extents[0]      /= 3.f;   // 2000cm (20m)   -> 667cm  (6.67m)
            cfg.falloffDistance /= 3.f;   // 20000cm (200m) -> 6667cm (66.7m)
            attenuation = ue_wrap::engine::SpawnSoundAttenuation(cfg);
            if (attenuation) {
                sAttenuation.Set(attenuation);
                sNextAttRetryMs = 0;
                UE_LOGI("flashlight: constructed native USoundAttenuation %p "
                        "(sphere r=6.67m, falloff=66.7m, inverse; a third of the "
                        "baseline, for a remote player's toggle)", attenuation);
            }
        }
    }

    // 4) Read the puppet's world location; no click without one.
    ue_wrap::FVector loc{};
    if (!ue_wrap::engine::TryGetActorLocation(puppetActor, loc)) return;

    // 5) Fire the click via the shared PlaySoundAtLocation wrapper (resolves +
    //    caches the GameplayStatics CDO + UFunction internally; tolerates a
    //    null attenuation -> 2D). Owned by the puppet so it plays in its world.
    if (soundAsset) {
        ue_wrap::engine::PlaySoundAtLocation(puppetActor, soundAsset, loc, attenuation);
        UE_LOGI("flashlight: click sound played at puppet pos (%.0f, %.0f, %.0f) "
                "attenuation=%p (sphere r=6.67m falloff=66.7m)",
                loc.X, loc.Y, loc.Z, attenuation);
    } else {
        UE_LOGW("flashlight: click sound NOT played -- asset unresolved (%p)", soundAsset);
    }
}

}  // namespace coop::flashlight_click_sound
