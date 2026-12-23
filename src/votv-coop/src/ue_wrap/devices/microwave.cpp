// ue_wrap/devices/microwave.cpp -- see ue_wrap/devices/microwave.h.

#include "ue_wrap/devices/microwave.h"

#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/types.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/world_identity.h"

#include <cstdint>
#include <vector>

namespace ue_wrap::microwave {
namespace {

namespace R = reflection;

CachedObjRef g_mwClass;

void* MwClass() {
    if (void* k = g_mwClass.Get()) return k;
    void* k = object_index::ClassByName(L"prop_microwave_C");
    if (k) g_mwClass.Set(k);
    return k;
}

struct BoolField {
    const wchar_t* name;
    void*   cls  = nullptr;
    int32_t off  = -1;
    uint8_t mask = 0;
};

BoolField g_active{L"active"};
BoolField g_opened{L"opened"};
BoolField g_cordPowered{L"cordPowered"};

R::InstanceOffset g_time{L"time"};
R::InstanceOffset g_timer{L"timer"};
R::InstanceOffset g_timeMode{L"timeMode"};
R::InstanceOffset g_pointLight{L"PointLight"};
R::InstanceOffset g_loop{L"microwave_loop"};
R::InstanceOffset g_ding{L"microwave_ding"};
R::InstanceOffset g_spin{L"spin"};

bool EnsureBool(void* cls, BoolField& f) {
    if (f.cls != cls) {
        f.cls = cls;
        f.off = -1;
        f.mask = 0;
        if (!R::FindBoolProperty(cls, f.name, f.off, f.mask)) f.off = -1;
    }
    return f.off >= 0 && f.mask != 0;
}

bool ReadBool(void* obj, void* cls, BoolField& f, bool& out) {
    if (!EnsureBool(cls, f)) return false;
    out = (*(static_cast<const uint8_t*>(obj) + f.off) & f.mask) != 0;
    return true;
}

bool WriteBool(void* obj, void* cls, BoolField& f, bool val) {
    if (!EnsureBool(cls, f)) return false;
    uint8_t* p = static_cast<uint8_t*>(obj) + f.off;
    *p = val ? static_cast<uint8_t>(*p | f.mask) : static_cast<uint8_t>(*p & ~f.mask);
    return true;
}

void* LiveComp(void* mw, R::InstanceOffset& field) {
    const int32_t off = field.Of(mw);
    if (off < 0) return nullptr;
    void* c = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(mw) + off);
    return (c && R::IsLive(c)) ? c : nullptr;
}

bool CallActivate(void* comp, bool on) {
    if (!comp || !R::IsLive(comp)) return false;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(comp), on ? L"Activate" : L"Deactivate");
    if (!fn) return false;
    ParamFrame f(fn);
    if (!f.valid()) return false;
    if (on && f.ParamOffset(L"bReset") >= 0) f.Set<bool>(L"bReset", true);
    return Call(comp, f);
}

}  // namespace

bool IsMicrowave(void* actor) {
    void* cls = (actor && R::IsLive(actor)) ? R::ClassOf(actor) : nullptr;
    void* mwCls = MwClass();
    return cls && mwCls && cls == mwCls;
}

void ForEachMicrowave(const std::function<void(void*)>& cb) {
    if (!cb) return;
    void* cls = MwClass();
    void* world = world_identity::CurrentWorld();
    if (!cls || !world) return;
    std::vector<void*> found;
    object_index::ForEachInstance(cls, [](void* ctx, void* obj, int32_t) {
        if (obj) static_cast<std::vector<void*>*>(ctx)->push_back(obj);
    }, &found);
    for (void* obj : found) {
        if (!obj || !R::IsLive(obj)) continue;
        if (R::NameStartsWith(R::NameOf(obj), L"Default__")) continue;
        if (world_identity::WorldOf(obj) != world) continue;
        cb(obj);
    }
}

bool ReadState(void* mw, State& out) {
    if (!IsMicrowave(mw)) return false;
    void* cls = R::ClassOf(mw);
    State s{};
    if (!ReadBool(mw, cls, g_active, s.active) ||
        !ReadBool(mw, cls, g_opened, s.opened))
        return false;
    // cordPowered is inherited from prop_corded_C; if missing default false.
    bool cp = false;
    if (ReadBool(mw, cls, g_cordPowered, cp)) s.cordPowered = cp;
    const int32_t timeOff = g_time.Of(mw);
    const int32_t timerOff = g_timer.Of(mw);
    const int32_t modeOff = g_timeMode.Of(mw);
    if (timeOff < 0 || timerOff < 0 || modeOff < 0) return false;
    s.time     = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(mw) + timeOff);
    s.timer    = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(mw) + timerOff);
    s.timeMode = *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(mw) + modeOff);
    out = s;
    return true;
}

bool WriteMirroredFields(void* mw, bool active, float time, float timer, int32_t timeMode,
                         bool hasFlags, bool cordPowered, bool opened) {
    if (!IsMicrowave(mw)) return false;
    void* cls = R::ClassOf(mw);
    WriteBool(mw, cls, g_active, active);
    if (hasFlags) {
        WriteBool(mw, cls, g_cordPowered, cordPowered);
        WriteBool(mw, cls, g_opened, opened);
    }
    const int32_t timeOff = g_time.Of(mw);
    const int32_t timerOff = g_timer.Of(mw);
    const int32_t modeOff = g_timeMode.Of(mw);
    if (timeOff >= 0) *reinterpret_cast<float*>(static_cast<uint8_t*>(mw) + timeOff) = time;
    if (timerOff >= 0) *reinterpret_cast<float*>(static_cast<uint8_t*>(mw) + timerOff) = timer;
    if (modeOff >= 0) *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(mw) + modeOff) = timeMode;
    return true;
}

bool SetLightVisible(void* mw, bool on) {
    if (!IsMicrowave(mw)) return false;
    void* light = LiveComp(mw, g_pointLight);
    return light && engine::SetComponentVisible(light, on, /*propagate=*/false);
}

bool SetHumActive(void* mw, bool on) {
    if (!IsMicrowave(mw)) return false;
    void* loop = LiveComp(mw, g_loop);
    return loop && CallActivate(loop, on);
}

bool PlayDing(void* mw) {
    if (!IsMicrowave(mw)) return false;
    void* ding = LiveComp(mw, g_ding);
    return ding && CallActivate(ding, true);
}

bool SpinTurntable(void* mw, float deltaYawDeg) {
    if (!IsMicrowave(mw)) return false;
    void* spin = LiveComp(mw, g_spin);
    if (!spin) return false;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(spin), L"K2_AddLocalRotation");
    if (!fn) return false;
    ParamFrame f(fn);
    if (!f.valid()) return false;
    const FRotator delta{0.0f, deltaYawDeg, 0.0f};
    f.SetRaw(L"DeltaRotation", &delta, sizeof(delta));
    f.Set<bool>(L"bSweep", false);
    f.Set<bool>(L"bTeleport", false);
    return Call(spin, f);
}

}  // namespace ue_wrap::microwave
