// ue_wrap/core/kismet_timer.h -- shared helper to clear a Blueprint timer via KismetSystemLibrary.
#pragma once

namespace ue_wrap::kismet_timer {

// Calls KismetSystemLibrary::K2_ClearTimer(object, functionName). Lazily resolves and caches the
// library CDO and function on every call until found, so callers before any prior Resolved() never
// dereference null. Returns true if the call dispatched. Game thread.
bool Clear(void* object, const wchar_t* functionName);

}  // namespace ue_wrap::kismet_timer
