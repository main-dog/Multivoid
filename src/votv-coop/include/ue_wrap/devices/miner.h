// ue_wrap/devices/miner.h -- reflected access to VOTV's crypto mining frame (prop_miner_C : prop_corded_C).
// No network or coop state (principle 7). Game thread.
#pragma once

#include "ue_wrap/core/types.h"

#include <cstdint>
#include <functional>

namespace ue_wrap::miner {

inline constexpr uint8_t kActionClaimPoints = 4;   // actionOptionIndex(4): claim accumulatedPoints
inline constexpr int32_t kMaxSlots          = 16;  // upg_slots cap (scrap_metal)
inline constexpr int32_t kMaxGpus           = 16;  // upg_gpu cap (miner_gpu)
inline constexpr int32_t kMaxFans           = 6;   // upg_fans cap (miner_fan)
inline constexpr int32_t kPointsPerGpu      = 32;  // maxPoints = upg_gpu * 32

struct State {
    int32_t gpus              = 0;      // upg_gpu
    int32_t slots             = 0;      // upg_slots
    int32_t fans              = 0;      // upg_fans
    int32_t accumulatedPoints = 0;      // accumulatedPoints
    int32_t maxPoints         = 0;      // maxPoints
    float   overheat          = 0.0f;   // overheat
    bool    cordPowered       = false;  // cordPowered (inherited from prop_corded_C)
};

// True iff `actor`'s class IS prop_miner_C (exact match).
bool IsMiner(void* actor);

// Calls `cb` for every live non-CDO prop_miner_C in the current world.
void ForEachMiner(const std::function<void(void*)>& cb);

// Reads the mining frame's runtime fields. False if `miner` is not a miner or required fields fail to resolve.
bool ReadState(void* miner, State& out);

// Writes mirrored state fields onto a client mining frame copy (including maxPoints = gpus * 32).
bool WriteMirroredFields(void* miner, int32_t gpus, int32_t slots, int32_t fans, int32_t accumulatedPoints,
                         float overheat, bool hasFlags, bool cordPowered);

// Dispatches prop_miner_C::upgrade(FName upgrade, out bool success). False if dispatch failed.
bool CallUpgrade(void* miner, const wchar_t* itemName, bool& outSuccess);

// Dispatches prop_miner_C::upd() (rebuilds ISM gpus/slots/fans meshes, audio volumes, tick interval, maxPoints, plugged).
bool CallUpd(void* miner);

// Dispatches prop_miner_C::plugged() (updates monitor material index 3 and idle/fan/gpu audio active state).
bool CallPlugged(void* miner);

// Spawns a refund upgrade prop (prop_C with Name stamped to `itemName` before FinishSpawningActor).
void* SpawnUpgradeProp(const wchar_t* itemName, const FVector& at);

}  // namespace ue_wrap::miner
