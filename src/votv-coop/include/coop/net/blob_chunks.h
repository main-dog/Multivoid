// coop/net/blob_chunks.h -- chunked variable-length blob transport over the reliable lane,
// shared by EVERY chunked-row kind on the wire -- a dozen of them, from the e-mail and saved-signal
// appends through the drive, rack, laptop, floppy-box, container, meadow-DB and
// per-player-inventory payloads. Two semantics callers rely on:
//
//   ALL-OR-NOTHING -- SendBlob returns true only if EVERY chunk was accepted. The caller
//                     retries the whole blob next poll under a FRESH seq, and the receiver's
//                     dangling half-assembly is TTL-swept.
//   RESTART        -- a mismatched part (a rejoining sender reusing (slot, seq) against a
//                     stale half-assembly) erases the stale entry and restarts from the
//                     incoming chunk when that chunk is a stream start (chunkIdx == 0). Only
//                     a true mid-stream orphan drops.
//
// Also home to the FNV-1a 64 content hash the delete mirrors key on. Game thread throughout.

#pragma once

#include "coop/net/protocol.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace coop::net { class Session; }

namespace coop::blob_chunks {

// FNV-1a 64 -- the cross-peer content identity of a serialized row.
inline uint64_t Fnv64(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}
inline uint64_t Fnv64(const std::vector<uint8_t>& b) { return Fnv64(b.data(), b.size()); }

// The transport ceiling: 255 chunks x the inline chunk payload. Blobs up to this travel raw
// (unchanged wire format). Blobs between MaxBlobBytes() and MaxInflatedBytes() are transparently
// deflated with a 4-byte raw-length prefix and kChunkFlagDeflated set in BlobChunkPayload::chunkLen;
// one that does not deflate into 255 chunks NEVER sends (returns false before any chunk).
inline constexpr uint16_t kChunkFlagDeflated = 0x8000u;
inline constexpr uint16_t kChunkLenMask      = 0x7FFFu;
static_assert(sizeof(coop::net::BlobChunkPayload{}.data) < kChunkFlagDeflated,
              "BlobChunkPayload::data must leave bit 15 of chunkLen free");

inline constexpr size_t MaxBlobBytes() {
    return sizeof(coop::net::BlobChunkPayload{}.data) * 255;
}

// Maximum uncompressed blob accepted across the deflate-backed chunk transport.
inline constexpr size_t MaxInflatedBytes() {
    return 512u * 1024u;
}

// Encode `raw` for the chunk wire: raw verbatim when <= MaxBlobBytes(), otherwise
// `[u32 rawLen][deflate]` when <= MaxInflatedBytes() and the deflated form fits MaxBlobBytes().
bool EncodeForWire(const std::vector<uint8_t>& raw, std::vector<uint8_t>& outWire, bool& outDeflated);

// True when `raw` fits on the chunk wire (verbatim or deflated). Optionally writes wire byte count.
bool FitsOnWire(const std::vector<uint8_t>& raw, size_t* wireBytesOut = nullptr);

// Ship one blob as BlobChunkPayload chunks under `kind` with per-sender id `seq`. True only if
// every chunk was accepted.
bool SendBlob(coop::net::Session* s, coop::net::ReliableKind kind, uint32_t seq,
              const std::vector<uint8_t>& blob);

// Slot-targeted variant: ship the blob's chunks to ONE peer (peerSlot) via
// Session::SendReliableToSlot instead of the default route. Used by the HOST to send a specific
// client its per-player inventory. Same all-or-nothing semantics as SendBlob: true only if every
// chunk was accepted by that slot.
bool SendBlobToSlot(coop::net::Session* s, int peerSlot, coop::net::ReliableKind kind,
                    uint32_t seq, const std::vector<uint8_t>& blob);

// Per-kind reassembler; each sync module owns one (keys are per-sender, and
// kinds ride separate Assembler instances, so seq spaces never collide).
class Assembler {
public:
    // Feed one chunk (validates the part fields). Returns true exactly when a
    // blob completed; the assembled bytes are moved into outBlob.
    bool OnChunk(const coop::net::BlobChunkPayload& p, uint8_t senderSlot,
                 std::vector<uint8_t>& outBlob);

    // TTL-sweep stale half-assemblies (call ~1 Hz).
    void Sweep(std::chrono::steady_clock::time_point now, std::chrono::seconds ttl);

    void Clear();

    // Whether no half-assembly is held: a consumer sweeps only while one is.
    bool Idle() const { return map_.empty(); }

    // Drop every half-assembly from ONE sender slot. Call from the per-slot disconnect fan-out: a
    // recycled slot (X -> Y, with no observable absence between them) must not merge Y's chunks
    // into X's partial.
    void ClearSlot(uint8_t senderSlot);

private:
    bool ShouldLogRefusal(uint8_t senderSlot);
    struct Assembly {
        uint8_t expectChunks = 0, gotChunks = 0;
        bool deflated = false;
        std::vector<uint8_t> blob;
        std::chrono::steady_clock::time_point started{};
    };
    std::map<std::pair<uint8_t, uint32_t>, Assembly> map_;
    std::map<uint8_t, uint64_t> refusalLogs_;
};

}  // namespace coop::blob_chunks
