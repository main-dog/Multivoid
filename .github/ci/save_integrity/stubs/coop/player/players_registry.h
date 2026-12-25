#pragma once
namespace coop::players {
inline constexpr int kMaxPeers = 8;
struct Registry {
    static Registry& Get() { static Registry instance; return instance; }
    void* Local() { return this; }
};
}
