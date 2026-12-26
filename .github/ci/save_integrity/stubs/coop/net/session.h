#pragma once
#include "coop/net/session_config.h"
#include <vector>

namespace coop::net {
inline constexpr int kMaxPeers = 8;
class Session {
public:
    Role side = Role::Host;
    std::vector<WorldSavedPayload> sent;
    bool connected() const { return true; }
    Role role() const { return side; }
    bool SendReliableToSlot(int, ReliableKind, const void*, size_t) { return false; }
    bool SendReliable(ReliableKind kind, const void* data, size_t length) {
        if (kind != ReliableKind::WorldSaved || length != sizeof(WorldSavedPayload)) return false;
        sent.push_back(*static_cast<const WorldSavedPayload*>(data));
        return true;
    }
};
}
