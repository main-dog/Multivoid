#pragma once

#include <cstdint>

namespace ue_wrap::script_gate {

inline constexpr int kLoopWarnDepth = 256;
inline constexpr int kLoopBreakDepth = 512;

enum class LoopAction : uint8_t { Run, Warn, Break };

inline LoopAction CheckLoopDepth(int depth) {
    if (depth >= kLoopBreakDepth) return LoopAction::Break;
    if (depth == kLoopWarnDepth) return LoopAction::Warn;
    return LoopAction::Run;
}

}  // namespace ue_wrap::script_gate
