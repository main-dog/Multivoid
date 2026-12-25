// coop/net/blob_chunks.cpp -- see coop/net/blob_chunks.h.

#include "coop/net/blob_chunks.h"

#include "coop/net/session.h"

#include "miniz.h"
#include "ue_wrap/core/log.h"

#include <cstring>

namespace coop::blob_chunks {

// W4 anti-flood: concurrent half-assemblies allowed from ONE sender, per Assembler instance.
// Legitimate use is one blob at a time per lane (the sender chunks a blob and finishes it before
// starting the next), so 4 is generous; the TTL sweep reclaims anything abandoned.
constexpr size_t kMaxAssembliesPerSender = 4;

namespace {

constexpr size_t kDeflateHeadBytes = 4;
// Deflate cannot expand a single input byte beyond 1032 output bytes (matches inventory_wire.cpp).
constexpr uint64_t kMaxInflateRatio = 1032u;

void WriteU32LE(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

uint32_t ReadU32LE(const uint8_t* src) {
    return static_cast<uint32_t>(src[0]) |
           (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) |
           (static_cast<uint32_t>(src[3]) << 24);
}

bool TryDeflate(const std::vector<uint8_t>& raw, std::vector<uint8_t>& outWire) {
    if (raw.empty() || raw.size() > MaxInflatedBytes()) return false;
    mz_ulong compLen = mz_compressBound(static_cast<mz_ulong>(raw.size()));
    outWire.resize(kDeflateHeadBytes + compLen);
    WriteU32LE(outWire.data(), static_cast<uint32_t>(raw.size()));
    const int rc = mz_compress2(outWire.data() + kDeflateHeadBytes, &compLen,
                                raw.data(), static_cast<mz_ulong>(raw.size()), 6);
    if (rc != MZ_OK || kDeflateHeadBytes + compLen > MaxBlobBytes()) {
        outWire.clear();
        return false;
    }
    outWire.resize(kDeflateHeadBytes + compLen);
    return true;
}

bool FinishAssembly(std::vector<uint8_t>&& wire, bool deflated, uint8_t senderSlot, uint32_t seq,
                    bool logRefusal, std::vector<uint8_t>& outBlob) {
    if (!deflated) {
        outBlob = std::move(wire);
        return true;
    }
    if (wire.size() <= kDeflateHeadBytes) return false;
    const uint32_t rawLen = ReadU32LE(wire.data());
    const size_t packed = wire.size() - kDeflateHeadBytes;
    if (rawLen == 0 || rawLen > MaxInflatedBytes() ||
        static_cast<uint64_t>(rawLen) > static_cast<uint64_t>(packed) * kMaxInflateRatio + 64u) {
        if (logRefusal) {
            UE_LOGW("blob_chunks: refused hostile deflated header from slot %u (seq=%u, raw=%u, wire=%zu)",
                    static_cast<unsigned>(senderSlot), seq, rawLen, wire.size());
        }
        return false;
    }
    std::vector<uint8_t> inflated(rawLen);
    mz_ulong outLen = rawLen;
    if (mz_uncompress(inflated.data(), &outLen, wire.data() + kDeflateHeadBytes,
                      static_cast<mz_ulong>(packed)) != MZ_OK || outLen != rawLen) {
        if (logRefusal) {
            UE_LOGW("blob_chunks: failed to inflate blob from slot %u (seq=%u, raw=%u, wire=%zu)",
                    static_cast<unsigned>(senderSlot), seq, rawLen, wire.size());
        }
        return false;
    }
    outBlob = std::move(inflated);
    return true;
}

// Shared chunker for SendBlob / SendBlobToSlot. It builds every chunk first, then `sendAll(chunks,
// n)` hands the whole blob to the transport in one call (broadcast vs slot-targeted), so a join gate
// cannot split it; everything else (chunk count, 255-cap, all-or-nothing) is identical (RULE 2 --
// one chunking implementation). The chunk buffer is reused across blobs.
template <class SendAll>
bool ChunkAndSend(coop::net::ReliableKind kind, uint32_t seq,
                  const std::vector<uint8_t>& blob, SendAll sendAll) {
    static thread_local std::vector<coop::net::BlobChunkPayload> chunkBuf;
    std::vector<uint8_t> deflatedBuf;
    const std::vector<uint8_t>* wire = &blob;
    bool deflated = false;
    if (blob.size() > MaxBlobBytes()) {
        if (blob.size() > MaxInflatedBytes()) {
            UE_LOGW("blob_chunks: blob of %zu bytes exceeds the %zu-byte inflated cap (kind %u) -- dropped",
                    blob.size(), MaxInflatedBytes(), static_cast<unsigned>(kind));
            return false;
        }
        if (!TryDeflate(blob, deflatedBuf)) {
            UE_LOGW("blob_chunks: blob of %zu bytes does not deflate within the %zu-byte 255-chunk cap "
                    "(kind %u) -- dropped",
                    blob.size(), MaxBlobBytes(), static_cast<unsigned>(kind));
            return false;
        }
        wire = &deflatedBuf;
        deflated = true;
    }
    const size_t maxData = sizeof(coop::net::BlobChunkPayload{}.data);
    const uint8_t chunks =
        static_cast<uint8_t>(wire->empty() ? 1 : (wire->size() + maxData - 1) / maxData);
    chunkBuf.assign(chunks, coop::net::BlobChunkPayload{});
    size_t off = 0;
    for (uint8_t i = 0; i < chunks; ++i) {
        coop::net::BlobChunkPayload& p = chunkBuf[i];
        p.blobSeq = seq;
        p.chunkIdx = i;
        p.chunks = chunks;
        const size_t take = wire->size() - off > maxData ? maxData : wire->size() - off;
        p.chunkLen = static_cast<uint16_t>(take | (deflated ? kChunkFlagDeflated : 0u));
        if (take) std::memcpy(p.data, wire->data() + off, take);
        off += take;
    }
    if (!sendAll(chunkBuf.data(), static_cast<int>(chunks))) {
        UE_LOGW("blob_chunks: send of %u chunks refused (kind %u, seq=%u, raw=%zu, wire=%zu, deflated=%d) -- "
                "blob will retry under a fresh seq",
                static_cast<unsigned>(chunks), static_cast<unsigned>(kind), seq,
                blob.size(), wire->size(), deflated ? 1 : 0);
        return false;
    }
    if (deflated) {
        UE_LOGI("blob_chunks: sent deflated blob (kind %u, seq=%u, raw=%zu -> wire=%zu, %u chunks)",
                static_cast<unsigned>(kind), seq, blob.size(), wire->size(), static_cast<unsigned>(chunks));
    }
    return true;
}
}  // namespace

bool EncodeForWire(const std::vector<uint8_t>& raw, std::vector<uint8_t>& outWire, bool& outDeflated) {
    if (raw.size() <= MaxBlobBytes()) {
        outDeflated = false;
        outWire = raw;
        return true;
    }
    if (!TryDeflate(raw, outWire)) {
        outDeflated = false;
        outWire.clear();
        return false;
    }
    outDeflated = true;
    return true;
}

bool FitsOnWire(const std::vector<uint8_t>& raw, size_t* wireBytesOut) {
    if (raw.size() <= MaxBlobBytes()) {
        if (wireBytesOut) *wireBytesOut = raw.size();
        return true;
    }
    std::vector<uint8_t> deflated;
    if (!TryDeflate(raw, deflated)) return false;
    if (wireBytesOut) *wireBytesOut = deflated.size();
    return true;
}

bool SendBlob(coop::net::Session* s, coop::net::ReliableKind kind, uint32_t seq,
              const std::vector<uint8_t>& blob) {
    return ChunkAndSend(kind, seq, blob,
                        [&](const coop::net::BlobChunkPayload* chunks, int n) {
                            return s->SendReliableBatch(kind, chunks, sizeof(*chunks), n);
                        });
}

bool SendBlobToSlot(coop::net::Session* s, int peerSlot, coop::net::ReliableKind kind,
                    uint32_t seq, const std::vector<uint8_t>& blob) {
    return ChunkAndSend(kind, seq, blob,
                        [&](const coop::net::BlobChunkPayload* chunks, int n) {
                            return s->SendReliableBatchToSlot(peerSlot, kind, chunks,
                                                              sizeof(*chunks), n);
                        });
}

bool Assembler::ShouldLogRefusal(uint8_t senderSlot) {
    const uint64_t n = ++refusalLogs_[senderSlot];
    return (n & (n - 1u)) == 0u;
}

bool Assembler::OnChunk(const coop::net::BlobChunkPayload& p, uint8_t senderSlot,
                        std::vector<uint8_t>& outBlob) {
    const bool deflated = (p.chunkLen & kChunkFlagDeflated) != 0;
    const uint16_t len = static_cast<uint16_t>(p.chunkLen & kChunkLenMask);
    if (p.chunks == 0 || p.chunkIdx >= p.chunks || len > sizeof(p.data))
        return false;

    const auto now = std::chrono::steady_clock::now();
    const auto key = std::make_pair(senderSlot, p.blobSeq);
    // Anti-flood cap. blobSeq is ATTACKER-CHOSEN, and `map_[key]` below default-inserts, so before
    // this cap one 228-byte packet bought a fresh assembly that reserved chunks * 220 = up to ~56
    // KB -- about 246x amplification, on eight lanes, reachable client-to-host with no join or role
    // gate. Only the size of ONE assembly was bounded (chunks is a u8); their NUMBER was not.
    // order_sync caps its own table the same way -- this is that guard at the shared primitive, so
    // every lane gets it at once instead of eight bespoke patches.
    //
    // PER-SENDER, not global (unlike order_sync): a global table would let one flooding peer starve
    // every other peer's assemblies.
    if (map_.find(key) == map_.end()) {
        size_t fromSender = 0;
        for (const auto& kv : map_)
            if (kv.first.first == senderSlot) ++fromSender;
        if (fromSender >= kMaxAssembliesPerSender) {
            if (ShouldLogRefusal(senderSlot)) {
                UE_LOGW("blob_chunks: sender %u has %zu concurrent assemblies (cap %zu) -- dropping new "
                        "blobSeq=%u", static_cast<unsigned>(senderSlot), fromSender,
                        kMaxAssembliesPerSender, p.blobSeq);
            }
            return false;
        }
    }
    auto& a = map_[key];
    if (a.expectChunks == 0) {
        a.expectChunks = p.chunks;
        a.deflated = deflated;
        a.started = now;
        a.blob.reserve(static_cast<size_t>(p.chunks) * sizeof(p.data));
    }
    if (a.expectChunks != p.chunks || a.gotChunks != p.chunkIdx || a.deflated != deflated) {
        // Mismatched part: the RESTART semantics (see header).
        map_.erase(key);
        if (p.chunkIdx != 0) return false;
        auto& fresh = map_[key];
        fresh.expectChunks = p.chunks;
        fresh.deflated = deflated;
        fresh.started = now;
        fresh.blob.reserve(static_cast<size_t>(p.chunks) * sizeof(p.data));
        fresh.blob.insert(fresh.blob.end(), p.data, p.data + len);
        fresh.gotChunks = 1;
        if (fresh.gotChunks != fresh.expectChunks) return false;
        std::vector<uint8_t> wire = std::move(fresh.blob);
        const bool wasDeflated = fresh.deflated;
        map_.erase(key);
        const bool ok = FinishAssembly(std::move(wire), wasDeflated, senderSlot, p.blobSeq, false, outBlob);
        if (!ok && wasDeflated && ShouldLogRefusal(senderSlot)) {
            UE_LOGW("blob_chunks: dropped invalid deflated blob from slot %u (seq=%u)",
                    static_cast<unsigned>(senderSlot), p.blobSeq);
        }
        return ok;
    }
    a.blob.insert(a.blob.end(), p.data, p.data + len);
    ++a.gotChunks;
    if (a.gotChunks < a.expectChunks) return false;

    std::vector<uint8_t> wire = std::move(a.blob);
    const bool wasDeflated = a.deflated;
    map_.erase(key);
    const bool ok = FinishAssembly(std::move(wire), wasDeflated, senderSlot, p.blobSeq, false, outBlob);
    if (!ok && wasDeflated && ShouldLogRefusal(senderSlot)) {
        UE_LOGW("blob_chunks: dropped invalid deflated blob from slot %u (seq=%u)",
                static_cast<unsigned>(senderSlot), p.blobSeq);
    }
    return ok;
}

void Assembler::Sweep(std::chrono::steady_clock::time_point now, std::chrono::seconds ttl) {
    for (auto it = map_.begin(); it != map_.end();) {
        if (now - it->second.started > ttl) it = map_.erase(it);
        else ++it;
    }
}

void Assembler::Clear() {
    map_.clear();
    refusalLogs_.clear();
}

void Assembler::ClearSlot(uint8_t senderSlot) {
    // Slot teardown is a ROW TRANSITION: slots recycle lowest-free with no observable absence, so
    // person Y's chunks must never merge into person X's half-assembly under the same slot id. The
    // 20 s TTL alone leaves that window open, so callers hook this into the per-slot disconnect
    // fan-out.
    for (auto it = map_.begin(); it != map_.end();) {
        if (it->first.first == senderSlot) it = map_.erase(it);
        else ++it;
    }
    refusalLogs_.erase(senderSlot);
}

}  // namespace coop::blob_chunks
