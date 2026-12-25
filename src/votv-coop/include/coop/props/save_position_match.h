#pragma once

#include <vector>

namespace coop::save_time_retire_util {

inline constexpr float kExactMatchR2Cm = 1.0f;

// A transferred save supplies the same float coordinates on both peers. Two
// piles can share the 1 cm tolerance without sharing the saved position.
// Only a bind by save key may break such a tie. Never guess by distance,
// enumeration order or a runtime actor address, especially for a deletion.
struct PositionMatch {
    int count = 0;
    int index = -1;
};

template<class Candidate, class Eligible>
PositionMatch MatchPosition(const std::vector<Candidate>& items, float x, float y, float z,
                            bool preferSavedPosition, Eligible eligible) {
    PositionMatch nearMatch, exact;
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        const auto& a = items[i];
        const float dx = a.x - x, dy = a.y - y, dz = a.z - z;
        if (!(dx * dx + dy * dy + dz * dz <= kExactMatchR2Cm) || !eligible(i, a)) continue;
        ++nearMatch.count;
        nearMatch.index = i;
        if (a.x == x && a.y == y && a.z == z) {
            ++exact.count;
            exact.index = i;
        }
    }
    if (preferSavedPosition && exact.count == 1) return exact;
    if (nearMatch.count != 1) nearMatch.index = -1;
    return nearMatch;
}

}  // namespace coop::save_time_retire_util
