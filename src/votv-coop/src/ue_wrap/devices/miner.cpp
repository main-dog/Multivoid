// ue_wrap/devices/miner.cpp -- see ue_wrap/devices/miner.h.

#include "ue_wrap/devices/miner.h"

#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"

#include <cstdint>
#include <vector>

namespace ue_wrap::miner {
namespace {

namespace R = reflection;

CachedObjRef g_minerClass;
CachedObjRef g_propClass;

void* MinerClass() {
    if (void* k = g_minerClass.Get()) return k;
    void* k = object_index::ClassByName(L"prop_miner_C");
    if (k) g_minerClass.Set(k);
    return k;
}

void* PropClass() {
    if (void* k = g_propClass.Get()) return k;
    void* k = object_index::ClassByName(L"prop_C");
    if (k) g_propClass.Set(k);
    return k;
}

struct BoolField {
    const wchar_t* name;
    void*   cls  = nullptr;
    int32_t off  = -1;
    uint8_t mask = 0;
};

BoolField g_cordPowered{L"cordPowered"};

R::InstanceOffset g_upgGpu{L"upg_gpu"};
R::InstanceOffset g_upgSlots{L"upg_slots"};
R::InstanceOffset g_upgFans{L"upg_fans"};
R::InstanceOffset g_accumPoints{L"accumulatedPoints"};
R::InstanceOffset g_maxPoints{L"maxPoints"};
R::InstanceOffset g_overheat{L"overheat"};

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

void StampPropName(void* ctx, void* actor) {
    if (!ctx || !actor) return;
    const auto* name = static_cast<const R::FName*>(ctx);
    prop::WritePropName(actor, *name);
}

bool CallNoArg(void* miner, const wchar_t* fnName) {
    if (!IsMiner(miner)) return false;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(miner), fnName);
    if (!fn) return false;
    ParamFrame f(fn);
    if (!f.valid()) return false;
    return Call(miner, f);
}

}  // namespace

bool IsMiner(void* actor) {
    void* cls = (actor && R::IsLive(actor)) ? R::ClassOf(actor) : nullptr;
    void* minerCls = MinerClass();
    return cls && minerCls && cls == minerCls;
}

void ForEachMiner(const std::function<void(void*)>& cb) {
    if (!cb) return;
    void* cls = MinerClass();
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

bool ReadState(void* miner, State& out) {
    if (!IsMiner(miner)) return false;
    const int32_t gpuOff   = g_upgGpu.Of(miner);
    const int32_t slotOff  = g_upgSlots.Of(miner);
    const int32_t fanOff   = g_upgFans.Of(miner);
    const int32_t ptsOff   = g_accumPoints.Of(miner);
    const int32_t maxOff   = g_maxPoints.Of(miner);
    const int32_t heatOff  = g_overheat.Of(miner);
    if (gpuOff < 0 || slotOff < 0 || fanOff < 0 || ptsOff < 0 || maxOff < 0 || heatOff < 0) return false;
    const auto* base = static_cast<const uint8_t*>(miner);
    State s{};
    s.gpus              = *reinterpret_cast<const int32_t*>(base + gpuOff);
    s.slots             = *reinterpret_cast<const int32_t*>(base + slotOff);
    s.fans              = *reinterpret_cast<const int32_t*>(base + fanOff);
    s.accumulatedPoints = *reinterpret_cast<const int32_t*>(base + ptsOff);
    s.maxPoints         = *reinterpret_cast<const int32_t*>(base + maxOff);
    s.overheat          = *reinterpret_cast<const float*>(base + heatOff);
    bool cp = false;
    if (ReadBool(miner, R::ClassOf(miner), g_cordPowered, cp)) s.cordPowered = cp;
    out = s;
    return true;
}

bool WriteMirroredFields(void* miner, int32_t gpus, int32_t slots, int32_t fans, int32_t accumulatedPoints,
                         float overheat, bool hasFlags, bool cordPowered) {
    if (!IsMiner(miner)) return false;
    auto* base = static_cast<uint8_t*>(miner);
    const int32_t gpuOff  = g_upgGpu.Of(miner);
    const int32_t slotOff = g_upgSlots.Of(miner);
    const int32_t fanOff  = g_upgFans.Of(miner);
    const int32_t ptsOff  = g_accumPoints.Of(miner);
    const int32_t maxOff  = g_maxPoints.Of(miner);
    const int32_t heatOff = g_overheat.Of(miner);
    if (gpuOff >= 0)  *reinterpret_cast<int32_t*>(base + gpuOff)  = gpus;
    if (slotOff >= 0) *reinterpret_cast<int32_t*>(base + slotOff) = slots;
    if (fanOff >= 0)  *reinterpret_cast<int32_t*>(base + fanOff)  = fans;
    if (ptsOff >= 0)  *reinterpret_cast<int32_t*>(base + ptsOff)  = accumulatedPoints;
    if (maxOff >= 0)  *reinterpret_cast<int32_t*>(base + maxOff)  = gpus * kPointsPerGpu;
    if (heatOff >= 0) *reinterpret_cast<float*>(base + heatOff)   = overheat;
    if (hasFlags) WriteBool(miner, R::ClassOf(miner), g_cordPowered, cordPowered);
    return true;
}

bool CallUpgrade(void* miner, const wchar_t* itemName, bool& outSuccess) {
    outSuccess = false;
    if (!IsMiner(miner) || !itemName || !*itemName) return false;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(miner), L"upgrade");
    if (!fn) return false;
    const R::FName fname = fname_utils::StringToFName(itemName);
    if (fname.ComparisonIndex == 0 && fname.Number == 0) return false;
    ParamFrame f(fn);
    if (!f.valid()) return false;
    if (!f.Set(L"upgrade", fname)) return false;
    if (!Call(miner, f)) return false;
    outSuccess = f.Get<bool>(L"success");
    return true;
}

bool CallUpd(void* miner) {
    return CallNoArg(miner, L"upd");
}

bool CallPlugged(void* miner) {
    return CallNoArg(miner, L"plugged");
}

void* SpawnUpgradeProp(const wchar_t* itemName, const FVector& at) {
    if (!itemName || !*itemName) return nullptr;
    void* propCls = PropClass();
    if (!propCls) return nullptr;
    R::FName fname = fname_utils::StringToFName(itemName);
    if (fname.ComparisonIndex == 0 && fname.Number == 0) return nullptr;
    return engine::SpawnActor(propCls, at, /*inertPawn=*/false, &StampPropName, &fname);
}

}  // namespace ue_wrap::miner
