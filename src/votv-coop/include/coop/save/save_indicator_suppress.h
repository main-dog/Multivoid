// Silence only the join capture's delayed quicksave animation. Game thread.
#pragma once

namespace coop::save_indicator_suppress {

class CaptureScope {
public:
    CaptureScope();
    ~CaptureScope();
    CaptureScope(const CaptureScope&) = delete;
    CaptureScope& operator=(const CaptureScope&) = delete;
};

}  // namespace coop::save_indicator_suppress
