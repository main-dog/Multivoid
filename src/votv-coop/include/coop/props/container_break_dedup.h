#pragma once

#include <cstdint>
#include <unordered_map>

namespace coop::props {

// A single physical blow against a keyed container often triggers two impact callbacks within a
// frame or two. Deduplicate break requests per element id over a short window so only one break
// is held or forwarded per blow.
class ContainerBreakDedup {
public:
    static constexpr uint64_t kWindowMs = 250;

    bool Allow(uint32_t eid, uint64_t nowMs) {
        if (eid == 0) return true;
        auto it = lastMs_.find(eid);
        if (it != lastMs_.end() && nowMs >= it->second && (nowMs - it->second) < kWindowMs) {
            return false;
        }
        lastMs_[eid] = nowMs;
        return true;
    }

    void Clear() { lastMs_.clear(); }
    size_t Size() const { return lastMs_.size(); }

private:
    std::unordered_map<uint32_t, uint64_t> lastMs_;
};

}  // namespace coop::props
