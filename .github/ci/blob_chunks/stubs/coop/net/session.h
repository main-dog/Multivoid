// Test stub for coop/net/session.h: captures chunks passed to SendReliableBatch / SendReliableBatchToSlot.
#pragma once

#include "coop/net/protocol.h"
#include "coop/net/session_config.h"

#include <cstring>
#include <vector>

namespace coop::net {

class Session {
public:
    struct ReliableMessage; // referenced by player_handshake.h in the profile replay tests
    bool refuseSend = false;
    int lastSlot = -1;
    std::vector<BlobChunkPayload> sent;

    bool SendReliableBatch(ReliableKind, const void* payloads, size_t itemSize, int count) {
        if (refuseSend || itemSize != sizeof(BlobChunkPayload)) return false;
        lastSlot = -1;
        sent.resize(count);
        if (count > 0) std::memcpy(sent.data(), payloads, static_cast<size_t>(count) * itemSize);
        return true;
    }

    bool SendReliableBatchToSlot(int slot, ReliableKind, const void* payloads, size_t itemSize, int count) {
        if (refuseSend || itemSize != sizeof(BlobChunkPayload)) return false;
        lastSlot = slot;
        sent.resize(count);
        if (count > 0) std::memcpy(sent.data(), payloads, static_cast<size_t>(count) * itemSize);
        return true;
    }
};

}  // namespace coop::net
