#include "ue_wrap/core/kismet_timer.h"

#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/reflection.h"

#include <cstdint>
#include <cwchar>

namespace ue_wrap::kismet_timer {
namespace {

namespace R = ue_wrap::reflection;

CachedObjRef g_kslCdo;
void*        g_clearFn = nullptr;

bool EnsureResolved() {
    if (!g_kslCdo.Get()) {
        if (void* cdo = R::FindClassDefaultObject(L"KismetSystemLibrary")) {
            g_kslCdo.Set(cdo);
        }
    }
    if (void* cdo = g_kslCdo.Get()) {
        if (!g_clearFn) {
            g_clearFn = R::FindFunction(R::ClassOf(cdo), L"K2_ClearTimer");
        }
    }
    return g_kslCdo.Get() != nullptr && g_clearFn != nullptr;
}

}  // namespace

bool Clear(void* object, const wchar_t* functionName) {
    if (!object || !functionName || !functionName[0]) return false;
    if (!EnsureResolved()) return false;
    void* cdo = g_kslCdo.Get();
    if (!cdo || !g_clearFn) return false;
    ParamFrame f(g_clearFn);
    if (!f.valid()) return false;
    f.Set<void*>(L"Object", object);
    const int32_t num = static_cast<int32_t>(std::wcslen(functionName)) + 1;
    struct { const wchar_t* data; int32_t n; int32_t m; } fs{functionName, num, num};
    if (!f.SetRaw(L"FunctionName", &fs, sizeof(fs))) return false;
    return Call(cdo, f);
}

}  // namespace ue_wrap::kismet_timer
