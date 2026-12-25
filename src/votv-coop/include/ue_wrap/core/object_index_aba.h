#pragma once

namespace ue_wrap::object_index {

// Decide whether a queued delete event refers to a dead tenant whose slot (and possibly address)
// has already been recycled by a live successor object (ABA reuse).
inline bool IsStaleDeleteEvent(void* slotObj, void* slotCls,
                               void* evObj, void* evCls,
                               void* currentArrayObj, bool unreachable, void* currentObjCls) {
    if (slotObj != evObj) return true;
    if (evCls != nullptr && slotCls != evCls) return true;
    if (currentArrayObj == evObj && !unreachable && currentObjCls == slotCls) return true;
    return false;
}

}  // namespace ue_wrap::object_index
