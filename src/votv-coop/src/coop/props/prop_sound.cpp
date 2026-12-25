// coop/props/prop_sound.cpp -- see coop/props/prop_sound.h.

#include "coop/props/prop_sound.h"

#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/sdk_profile.h"

#include <chrono>
#include <cstdint>

namespace coop::prop_sound {
namespace {

namespace R = ue_wrap::reflection;
namespace P = ue_wrap::profile;

constexpr uint64_t kMissingAssetRetryMs = 5000;

uint64_t NowMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

struct CachedAsset {
    ue_wrap::CachedObjRef ref;
    uint64_t nextRetryMs = 0;

    void* GetOrFind(const wchar_t* name, const wchar_t* cls1, const wchar_t* cls2 = nullptr) {
        if (void* p = ref.Get()) return p;
        const uint64_t now = NowMs();
        if (now < nextRetryMs) return nullptr;
        nextRetryMs = now + kMissingAssetRetryMs;
        void* found = R::FindObject(name, cls1);
        if (!found && cls2) found = R::FindObject(name, cls2);
        if (found) {
            ref.Set(found);
            nextRetryMs = 0;
        }
        return found;
    }
};

// The game's standard world-sound envelope -- the SAME asset the native
// pickup call passes (mainPlayer uber @100337 `obj<att_default>`), so using
// it IS native parity, not borrowing. Passing null would play the cue
// UNattenuated (audible map-wide). Cached by slot ref (RAW-073); a miss is
// retried at most once every 5 s. Fallback: a runtime-built default sphere
// (rooted by the wrapper) if the cooked asset is not found under this name.
void* ResolveAttenuation() {
    static CachedAsset sAtt;
    if (void* p = sAtt.ref.Get()) return p;
    const uint64_t now = NowMs();
    if (now < sAtt.nextRetryMs) return nullptr;
    sAtt.nextRetryMs = now + kMissingAssetRetryMs;
    void* found = R::FindObject(L"att_default", L"SoundAttenuation");
    if (!found) {
        ue_wrap::engine::SoundAttenuationConfig cfg{};  // default sphere 20m/200m
        found = ue_wrap::engine::SpawnSoundAttenuation(cfg);
        if (found) UE_LOGW("prop_sound: cooked att_default not found -- using a runtime default-sphere attenuation");
    }
    if (found) {
        sAtt.ref.Set(found);
        sAtt.nextRetryMs = 0;
    }
    return found;
}

// Which of the material's cues to pull.
enum class PhysCue { kSoft, kImpact };

// The cue of a physmat_soundsandparticles_C, read by name: sound_soft (the grab pickup cue) or sound_impact (the
// land thud). Null for a null object or an unresolved member.
void* CueOf(void* audioPhysMat, PhysCue which) {
    if (!audioPhysMat || !R::IsLive(audioPhysMat)) return nullptr;
    static R::InstanceOffset sSoft{L"sound_soft"};
    static R::InstanceOffset sImpact{L"sound_impact"};
    const int32_t off = (which == PhysCue::kImpact ? sImpact : sSoft).Of(audioPhysMat);
    if (off < 0) return nullptr;
    void* cue = *reinterpret_cast<void**>(static_cast<uint8_t*>(audioPhysMat) + off);
    return (cue && R::IsLive(cue)) ? cue : nullptr;
}

// The lookup the local grab itself does (mainPlayer_C.pickUpObject): lib_C::getPhysicalAsAudio(PhysMat) gives the
// material's physmat_soundsandparticles_C, whose cue is played; a material without one plays nothing, as for the
// grabber. Null physmat / unresolved lib -> null.
void* CueFromPhysMat(void* physmat, void* worldCtx, PhysCue which) {
    if (!physmat || !R::IsLive(physmat)) return nullptr;
    static ue_wrap::CachedObjRef sLibCdo;
    static ue_wrap::CachedObjRef sAsAudioFn;
    static uint64_t              sNextRetryMs = 0;
    void* cdo = sLibCdo.Get();
    void* fn  = sAsAudioFn.Get();
    if (!cdo || !fn) {
        const uint64_t now = NowMs();
        if (now < sNextRetryMs) return nullptr;
        sNextRetryMs = now + kMissingAssetRetryMs;
        if (void* cls = R::FindClass(L"lib_C")) {
            cdo = R::FindClassDefaultObject(L"lib_C");
            fn  = R::FindFunction(cls, L"getPhysicalAsAudio");
            if (cdo) sLibCdo.Set(cdo);
            if (fn)  sAsAudioFn.Set(fn);
            if (cdo && fn) sNextRetryMs = 0;
        }
    }
    if (!cdo || !fn) return nullptr;
    ue_wrap::ParamFrame f(fn);
    f.Set<void*>(L"physicalMaterial", physmat);
    f.Set<void*>(L"__WorldContext", worldCtx);
    if (!ue_wrap::Call(cdo, f) || !f.Get<bool>(L"isAudioPhysical")) return nullptr;
    return CueOf(f.Get<void*>(L"audioPhysMat"), which);
}

}  // namespace

void PlayGrabSound(void* propActor) {
    if (!propActor || !R::IsLive(propActor)) return;
    void* soft = nullptr;
    const char* path = nullptr;
    if (ue_wrap::prop::IsDescendantOfProp(propActor)) {
        // prop_C path: the physicsImpact component caches the material's sounds object (audioPhysMat) and the
        // PhysMat. Tier 1 reads the cached object's sound_soft -- but a never-impacted prop's cache can be EMPTY,
        // since setPhysSoundData fills it lazily, so a null cache is NOT a miss and tier 2 redoes the lookup from the
        // component's own PhysMat.
        void* impactComp = *reinterpret_cast<void**>(
            reinterpret_cast<uint8_t*>(propActor) + P::off::Aprop_physicsImpact);
        if (!impactComp || !R::IsLive(impactComp)) {
            UE_LOGI("prop_sound: grab cue SKIP -- physicsImpact null/dead (prop=%p)", propActor);
            return;
        }
        static R::InstanceOffset sAudioPhysMat{L"audioPhysMat"};
        const int32_t audioOff = sAudioPhysMat.Of(impactComp);
        soft = audioOff >= 0
                   ? CueOf(*reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(impactComp) + audioOff), PhysCue::kSoft)
                   : nullptr;
        path = "cache";
        if (!soft) {
            path = "fresh";
            void* physmat = *reinterpret_cast<void**>(
                reinterpret_cast<uint8_t*>(impactComp) + P::off::CompPhysImpact_PhysMat);
            soft = CueFromPhysMat(physmat, propActor, PhysCue::kSoft);
        }
    } else {
        // Generic-actor path: the trash clump derives from plain Actor DESPITE the prop_
        // name, so pile and clump grabs were silent on peers while the grabber natively
        // heard the garbage soft cue. Resolve the physmat the way the grabber's trace
        // did -- root surface material -> physical material -- and feed the same
        // getPhysicalAsAudio lookup.
        path = "root-mat";
        soft = CueFromPhysMat(
            ue_wrap::engine::GetActorRootPhysicalMaterial(propActor), propActor, PhysCue::kSoft);
    }
    if (!soft || !R::IsLive(soft)) {
        UE_LOGI("prop_sound: grab cue SKIP -- no soft cue (%s miss; actor=%p)",
                path, propActor);
        return;
    }
    void* att = ResolveAttenuation();
    ue_wrap::FVector loc{};
    if (!ue_wrap::engine::TryGetActorLocation(propActor, loc)) return;   // no place to play it at
    // Native: vol 0.5 / pitch 1.0 at hit.Location + Normal*10; the prop's own
    // location is the faithful receiver-side stand-in for the grab point.
    ue_wrap::engine::PlaySoundAtLocation(propActor, soft, loc, att, 0.5f, 1.0f);
    UE_LOGI("prop_sound: grab cue (%s) at (%.0f, %.0f, %.0f)", path, loc.X, loc.Y, loc.Z);
}

void PlayUseClick(void* propActor) {
    if (!propActor || !R::IsLive(propActor)) return;
    // SoundWave /Game/audio/effects/use -- THE fixed E-action feedback. Native:
    // useAction plays PlaySound2D(use, 0.25, 1.0) on the GRABBER only, right after
    // pickupObject (useAction @2181/@305/@3156/@3337 -- every successful E branch
    // ends in it). It is the "always the same single sound" of a grab; 2D and
    // collector-only, so peers natively hear nothing -- this spatializes it at the
    // grabbed prop, the same synthesis the throw whoosh uses. Volume 0.5 not 0.25:
    // the native figure is in-ear 2D, and a world source rolls off through
    // att_default, so 0.5 lands a bystander at grab-watching range near the
    // grabber's perceived loudness.
    static CachedAsset sUse;
    void* useCue = sUse.GetOrFind(L"use", P::name::SoundWaveClass, L"SoundCue");
    if (!useCue) {
        UE_LOGW("prop_sound: 'use' sound asset not resolved yet -- no use click");
        return;
    }
    void* att = ResolveAttenuation();
    ue_wrap::FVector loc{};
    if (!ue_wrap::engine::TryGetActorLocation(propActor, loc)) return;   // no place to play it at
    ue_wrap::engine::PlaySoundAtLocation(propActor, useCue, loc, att, 0.5f, 1.0f);
    UE_LOGI("prop_sound: use click at (%.0f, %.0f, %.0f)", loc.X, loc.Y, loc.Z);
}

void PlayThrowWhoosh(void* propActor) {
    if (!propActor || !R::IsLive(propActor)) return;
    // SoundWave /Game/audio/effects/swing -- THE native throw whoosh, played
    // by BOTH throw variants (@16057 / @16826). Resolve once, retry while the
    // asset hasn't streamed in; SoundCue fallback just in case.
    static CachedAsset sSwing;
    void* swingCue = sSwing.GetOrFind(L"swing", P::name::SoundWaveClass, L"SoundCue");
    if (!swingCue) {
        UE_LOGW("prop_sound: 'swing' sound asset not resolved yet -- no whoosh");
        return;
    }
    void* att = ResolveAttenuation();
    ue_wrap::FVector loc{};
    if (!ue_wrap::engine::TryGetActorLocation(propActor, loc)) return;   // no place to play it at
    // Native: PlaySound2D(swing, 0.8, 1.05) on the thrower only. Spatializing
    // at the released prop is the receiver-side synthesis (deliberate
    // improvement -- natively NOBODY else hears a throw).
    ue_wrap::engine::PlaySoundAtLocation(propActor, swingCue, loc, att, 0.8f, 1.05f);
    UE_LOGI("prop_sound: swing whoosh at (%.0f, %.0f, %.0f)", loc.X, loc.Y, loc.Z);
}

void PlayLandSound(void* propActor) {
    if (!propActor || !R::IsLive(propActor)) return;
    // The pile's landed-material IMPACT cue (sound_impact) -- the sibling of the
    // grab's soft cue. A pile is a plain actor (not Aprop_C), so resolve the physmat
    // the same way the generic-actor grab path does: root surface material ->
    // physical material -> its sounds object. Silent on a row miss (native parity,
    // the @100067 gate). Neither the clump-to-pile conversion nor the pile's
    // BeginPlay and init play an explicit sound; the native "thud" IS this material
    // impact.
    void* impact = CueFromPhysMat(
        ue_wrap::engine::GetActorRootPhysicalMaterial(propActor), propActor, PhysCue::kImpact);
    if (!impact || !R::IsLive(impact)) {
        UE_LOGI("prop_sound: land thud SKIP -- no impact cue (root-mat miss; pile=%p)", propActor);
        return;
    }
    void* att = ResolveAttenuation();
    ue_wrap::FVector loc{};
    if (!ue_wrap::engine::TryGetActorLocation(propActor, loc)) return;   // no place to play it at
    // Native flesh_impact PlaySoundAtLocation params: vol 1.0 / pitch 1.0 / att_default.
    ue_wrap::engine::PlaySoundAtLocation(propActor, impact, loc, att, 1.0f, 1.0f);
    UE_LOGI("prop_sound: pile land thud at (%.0f, %.0f, %.0f)", loc.X, loc.Y, loc.Z);
}

void PlayDenyClick(void* playerActor) {
    if (!playerActor || !R::IsLive(playerActor)) return;
    // SoundWave /Game/audio/effects/button_keypad_deny -- THE game's own
    // save-denied/failed click (analogDScreenTest uber @23927 plays it PlaySound2D
    // vol 0.5 / pitch 1.0 on the play-screen save deny; the keypad deny is the same
    // asset). Device occupancy plays it on the peer whose E-press hit a busy device.
    // Spatialized AT the denied player, so it is full volume in their own ears
    // (distance ~0), matching the native 2D loudness.
    static CachedAsset sDeny;
    void* denyCue = sDeny.GetOrFind(L"button_keypad_deny", P::name::SoundWaveClass, L"SoundCue");
    if (!denyCue) {
        UE_LOGW("prop_sound: 'button_keypad_deny' not resolved yet -- no deny click");
        return;
    }
    void* att = ResolveAttenuation();
    ue_wrap::FVector loc{};
    if (!ue_wrap::engine::TryGetActorLocation(playerActor, loc)) return;   // no place to play it at
    ue_wrap::engine::PlaySoundAtLocation(playerActor, denyCue, loc, att, 0.5f, 1.0f);
    UE_LOGI("prop_sound: deny click at (%.0f, %.0f, %.0f)", loc.X, loc.Y, loc.Z);
}

void PlaySpillSplashAt(void* worldCtx, const ue_wrap::FVector& loc) {
    if (!worldCtx || !R::IsLive(worldCtx)) return;
    // SoundCue water_splash_Cue and att_small: what grimeProjectile_C's tick plays where it lands. Latched resolves.
    static CachedAsset sCue;
    static CachedAsset sAtt;
    void* cue = sCue.GetOrFind(L"water_splash_Cue", L"SoundCue");
    void* att = sAtt.GetOrFind(L"att_small", L"SoundAttenuation");
    if (!cue) {
        UE_LOGW("prop_sound: 'water_splash_Cue' not resolved yet -- no spill splash");
        return;
    }
    ue_wrap::engine::PlaySoundAtLocation(worldCtx, cue, loc, att ? att : ResolveAttenuation(), 0.5f, 1.25f);
}

void PlayBottlePourAt(void* worldCtx, const ue_wrap::FVector& loc) {
    if (!worldCtx || !R::IsLive(worldCtx)) return;
    // fuel1 at att_default: what prop_snack_beer_C's tick plays beside each pour. Latched resolve.
    static CachedAsset sCue;
    void* cue = sCue.GetOrFind(L"fuel1", L"SoundCue", P::name::SoundWaveClass);
    if (!cue) {
        UE_LOGW("prop_sound: 'fuel1' not resolved yet -- no bottle pour");
        return;
    }
    ue_wrap::engine::PlaySoundAtLocation(worldCtx, cue, loc, ResolveAttenuation(), 0.5f, 1.0f);
}

void PlayInventoryBlipAt(void* worldCtx, const ue_wrap::FVector& loc) {
    if (!worldCtx || !R::IsLive(worldCtx)) return;
    // SoundCue /Game/audio/effects/inventory_Cue -- THE native collect blip
    // (putObjectInventory2 plays it through PlaySound2D, vol 1.0 / pitch 1.1).
    // Resident on every peer via mainPlayer's import table; latched resolve.
    static CachedAsset sCue;
    void* cue = sCue.GetOrFind(L"inventory_Cue", L"SoundCue", P::name::SoundWaveClass);
    if (!cue) {
        UE_LOGW("prop_sound: 'inventory_Cue' not resolved yet -- no pickup blip");
        return;
    }
    void* att = ResolveAttenuation();
    ue_wrap::engine::PlaySoundAtLocation(worldCtx, cue, loc, att, 1.0f, 1.1f);
    UE_LOGI("prop_sound: inventory blip at (%.0f, %.0f, %.0f)", loc.X, loc.Y, loc.Z);
}

}  // namespace coop::prop_sound
