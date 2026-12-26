#pragma once

namespace ue_wrap::drone {

// Both operations must succeed before the mirror may drive the actor.
template <typename DisableTick, typename DisablePhysics, typename EnableTick>
bool FreezeBoth(DisableTick&& disableTick, DisablePhysics&& disablePhysics, EnableTick&& enableTick) {
    if (!disableTick()) return false;
    if (disablePhysics()) return true;
    enableTick();
    return false;
}

inline bool ShouldApplySackVisibility(bool want, bool known, bool visible) {
    return !known || visible != want;
}

}  // namespace ue_wrap::drone
