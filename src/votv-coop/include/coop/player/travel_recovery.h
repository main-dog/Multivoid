#pragma once

#include <atomic>
#include <cstdint>

namespace coop::death_revive {

// A refused level change can leave overlays on this map. Only a local
// backrooms clip may move the player. Re-checking a widget must never
// re-issue the teleport, wake the player or clear a later manual pause.
class TravelRecovery {
public:
    enum class Action { None, Clear, Rescue, RetryScreen };

    // A transition callback can fire before the next game-thread pump.
    // Preserve a local rescue when a second refusal only requests cleanup.
    void Request(uint32_t world, bool local) {
        if (!world) return;
        const auto stamp = uint64_t{world} << 1;
        auto old = pending_.load(std::memory_order_relaxed);
        do {
            if ((old >> 1) > world) return;
            const bool rescue = local || old == (stamp | 1);
            if (pending_.compare_exchange_weak(old, stamp | uint64_t{rescue},
                                              std::memory_order_relaxed)) return;
        } while (true);
    }

    // Game thread. Zero is reserved by world_identity for "never stamped".
    Action Next(uint32_t world, int window, int stride) {
        const auto request = pending_.exchange(0, std::memory_order_relaxed);
        if (request && (request >> 1) == world) {
            world_ = world;
            left_ = window;
            return (request & 1) ? Action::Rescue : Action::Clear;
        }
        if (world_ != world || stride <= 0 || left_ <= 0) {
            left_ = 0;
            return Action::None;
        }
        --left_;
        return left_ == 0 || (window - left_) % stride == 0 ? Action::RetryScreen : Action::None;
    }

    void ScreenClear() { left_ = 0; }
    bool Waiting() const { return left_ > 0; }
    void Reset() {
        pending_.store(0, std::memory_order_relaxed);
        left_ = 0;
    }

private:
    std::atomic<uint64_t> pending_{0};
    uint32_t world_ = 0;
    int left_ = 0;
};

}  // namespace coop::death_revive
