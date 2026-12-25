#pragma once

#include "coop/items/player_profile.h"

#include <cmath>
#include <utility>

namespace coop::player_inventory_sync {

enum class JoinPlacement : uint8_t { StartPoint, ProfilePose, AtHost, CaveExit };

// Keep the source map, position and decision together. A join supplies one
// appearance. Later bodies in the same session are ordinary respawns.
struct JoinSpawn {
    JoinPlacement kind = JoinPlacement::StartPoint;
    player_profile::Pose pose{};

    static JoinSpawn ForSave(const player_profile::Pose& p, bool alive, bool atHost,
                             bool saveInCaves, float maxCoord) {
        if (atHost) return {JoinPlacement::AtHost};
        const auto inside = [maxCoord](float v) { return std::isfinite(v) && std::fabs(v) <= maxCoord; };
        if (!alive || !p.valid || !inside(p.x) || !inside(p.y) || !inside(p.z) || !std::isfinite(p.yaw))
            return {};
        if (p.inCaves != saveInCaves)
            return {p.inCaves ? JoinPlacement::CaveExit : JoinPlacement::StartPoint};
        return {JoinPlacement::ProfilePose, p};
    }

    // Travel can finish between applying the save and acquiring the pawn.
    [[nodiscard]] JoinSpawn Take(bool worldInCaves) {
        const auto first = std::exchange(*this, JoinSpawn{});
        if (first.kind == JoinPlacement::ProfilePose && first.pose.inCaves != worldInCaves)
            return {worldInCaves ? JoinPlacement::StartPoint : JoinPlacement::CaveExit};
        if (first.kind == JoinPlacement::CaveExit && worldInCaves) return {};
        return first;
    }
};

}  // namespace coop::player_inventory_sync
