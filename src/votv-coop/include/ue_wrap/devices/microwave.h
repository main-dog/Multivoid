// ue_wrap/devices/microwave.h -- reflected access to VOTV's microwave (prop_microwave_C : prop_corded_C).
// No network or coop state (principle 7). Game thread.
#pragma once

#include <cstdint>
#include <functional>

namespace ue_wrap::microwave {

inline constexpr uint8_t kActionTimeMode = 4;   // cycles timeMode (0..4 -> {5, 10, 15, 30, 60} s)
inline constexpr uint8_t kActionWave     = 8;   // starts cooking (wave())
inline constexpr float   kSpinDegPerSec  = 60.0f;

struct State {
    bool    active      = false;
    bool    opened      = false;
    bool    cordPowered = false;
    float   time        = 0.0f;
    float   timer       = 0.0f;
    int32_t timeMode    = 0;
};

// True iff `actor`'s class IS prop_microwave_C (exact match).
bool IsMicrowave(void* actor);

// Calls `cb` for every live non-CDO prop_microwave_C in the current world.
void ForEachMicrowave(const std::function<void(void*)>& cb);

// Reads the microwave's runtime fields. False if `mw` is not a microwave or required fields fail to resolve.
bool ReadState(void* mw, State& out);

// Writes mirrored display/timer fields onto a client microwave copy.
bool WriteMirroredFields(void* mw, bool active, float time, float timer, int32_t timeMode,
                         bool hasFlags = false, bool cordPowered = false, bool opened = false);

// Visual/audio driving helpers for client mirrors.
bool SetLightVisible(void* mw, bool on);
bool SetHumActive(void* mw, bool on);
bool PlayDing(void* mw);
bool SpinTurntable(void* mw, float deltaYawDeg);

}  // namespace ue_wrap::microwave
