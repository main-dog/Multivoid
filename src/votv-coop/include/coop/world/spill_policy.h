// coop/world/spill_policy.h -- pure validation and eviction policy for client spill intents (RAW-305).
//
// Keeps spill class filtering, transform/process bounds, per-slot pending caps, and separate
// host-vs-client mark eviction free of engine dependencies so offline tests can exercise every rule.

#pragma once


#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace coop::spill_policy {

inline constexpr size_t kMaxWorldMarks = 512;
inline constexpr size_t kMaxClientMarks = 128;
inline constexpr size_t kMaxPendingPerSlot = 8;

inline constexpr float kMinScale = 0.05f;
inline constexpr float kMaxScale = 5.0f;
inline constexpr float kMinProcess = 0.0f;
inline constexpr float kMaxProcess = 200.0f;
inline constexpr float kGoneProcess = -1.0f;

// The projectile's liquid variants in 0.10.0_2. The shared grime base
// also covers scenery (leaves, dust, cracks), so ancestry alone is insufficient.
inline bool IsAllowedSpillClass(std::wstring_view cls) {
    constexpr std::wstring_view liquids[] = {
        L"grime_coffee_C", L"grime_gasoline_C", L"grime_oil_C",
        L"grime_beer_C", L"grime_wine_C", L"grime_blood_C",
        L"grime_blood2_C", L"grime_blood2_drip_C",
    };
    for (auto allowed : liquids) if (cls == allowed) return true;
    return false;
}

inline bool ScaleInBounds(const float scale[3]) {
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(scale[i]) || scale[i] < kMinScale || scale[i] > kMaxScale) return false;
    }
    return true;
}

inline bool ProcessInBounds(float process) {
    if (!std::isfinite(process)) return false;
    if (process == kGoneProcess) return true;
    return process >= kMinProcess && process <= kMaxProcess;
}

// Given a vector of origin bytes (0 = host world mark, >0 = client mark) in oldest-first order,
// choose which existing mark to evict before inserting a new mark of `incomingOrigin`.
// Returns `count` (no eviction needed) if the incoming origin's bucket is still under its cap.
// Client marks NEVER evict host world marks (and host world marks NEVER evict client marks).
template <class GetOrigin>
inline size_t PickEvictionIndex(size_t count, uint8_t incomingOrigin, GetOrigin&& getOrigin,
                                size_t maxWorld = kMaxWorldMarks,
                                size_t maxClient = kMaxClientMarks) {
    const bool incomingClient = (incomingOrigin != 0);
    const size_t limit = incomingClient ? maxClient : maxWorld;
    size_t bucketCount = 0;
    size_t oldestMatch = count;
    for (size_t i = 0; i < count; ++i) {
        const bool rowClient = (getOrigin(i) != 0);
        if (rowClient != incomingClient) continue;
        if (oldestMatch == count) oldestMatch = i;
        ++bucketCount;
    }
    return bucketCount >= limit ? oldestMatch : count;
}

}  // namespace coop::spill_policy
