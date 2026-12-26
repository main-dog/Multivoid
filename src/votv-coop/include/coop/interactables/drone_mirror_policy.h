#pragma once

#include <algorithm>
#include <cstdint>

namespace coop::drone_sync {

inline constexpr int kMinInterpWindowMs = 50;
inline constexpr int kDefaultInterpWindowMs = 75;
inline constexpr int kMaxInterpWindowMs = 150;


// While hovering/parked within move & turn epsilons, snap gently rather than reopening lerp oscillation.
inline bool ShouldSnapHover(float posDistSq, float rotMaxDeg, float moveEpsCm, float turnEpsDeg) {
    return posDistSq <= moveEpsCm * moveEpsCm && rotMaxDeg <= turnEpsDeg;
}

// Smooth inter-packet arrival interval and clamp lerp window to [50, 150] ms.
inline int AdaptInterpWindowMs(int prevWindowMs, uint64_t intervalMs) {
    if (intervalMs == 0 || intervalMs > 2000) return prevWindowMs;
    const int target = std::clamp(static_cast<int>(intervalMs) + 25, kMinInterpWindowMs, kMaxInterpWindowMs);
    const int smoothed = (prevWindowMs * 3 + target) / 4;
    return std::clamp(smoothed, kMinInterpWindowMs, kMaxInterpWindowMs);
}

}  // namespace coop::drone_sync
