#include "coop/net/blob_chunks.h"
#include "coop/net/session.h"
#include "ue_wrap/core/log.h"

#include "miniz.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace ue_wrap::log {
void Write(Level, const char*, ...) {}
}  // namespace ue_wrap::log

namespace {

using coop::blob_chunks::Assembler;
using coop::blob_chunks::kChunkFlagDeflated;
using coop::blob_chunks::kChunkLenMask;
using coop::blob_chunks::MaxBlobBytes;
using coop::blob_chunks::MaxInflatedBytes;

bool Require(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        return false;
    }
    return true;
}

std::vector<uint8_t> MakeCompressible(size_t n) {
    const char pat[] = "/Game/objects/prop_floppyDisc_wh.prop_floppyDisc_wh_C;sv_hash_data_row_";
    const size_t plen = std::strlen(pat);
    std::vector<uint8_t> out(n);
    for (size_t i = 0; i < n; ++i) {
        out[i] = static_cast<uint8_t>(pat[i % plen] ^ ((i / 256) & 0x07));
    }
    return out;
}

std::vector<uint8_t> MakePseudoRandom(size_t n) {
    std::vector<uint8_t> out(n);
    uint32_t x = 0x12345678u;
    for (size_t i = 0; i < n; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        out[i] = static_cast<uint8_t>(x & 0xFFu);
    }
    return out;
}

bool FeedAll(Assembler& asm_, const std::vector<coop::net::BlobChunkPayload>& chunks,
             uint8_t slot, std::vector<uint8_t>& out, bool& completed) {
    completed = false;
    for (size_t i = 0; i < chunks.size(); ++i) {
        const bool done = asm_.OnChunk(chunks[i], slot, out);
        if (i + 1 < chunks.size() && done) return false;
        if (done) completed = true;
    }
    return true;
}

bool TestSmallRaw() {
    coop::net::Session s;
    std::vector<uint8_t> raw = MakeCompressible(MaxBlobBytes());
    size_t wireBytes = 0;
    if (!Require(coop::blob_chunks::FitsOnWire(raw, &wireBytes), "FitsOnWire at MaxBlobBytes")) return false;
    if (!Require(wireBytes == raw.size(), "raw size unchanged at MaxBlobBytes")) return false;
    if (!Require(coop::blob_chunks::SendBlob(&s, coop::net::ReliableKind::ContainerContents, 1, raw),
                 "SendBlob small")) return false;
    if (!Require(s.sent.size() == 255, "255 chunks at exact cap")) return false;
    for (const auto& c : s.sent) {
        if (!Require((c.chunkLen & kChunkFlagDeflated) == 0, "small blob must not set deflate flag")) return false;
    }
    Assembler a;
    std::vector<uint8_t> out;
    bool completed = false;
    if (!Require(FeedAll(a, s.sent, 1, out, completed) && completed, "small blob completed")) return false;
    return Require(out == raw, "small blob round-trip matches");
}

bool TestDeflateSize(size_t size) {
    coop::net::Session s;
    std::vector<uint8_t> raw = MakeCompressible(size);
    size_t wireBytes = 0;
    if (!Require(coop::blob_chunks::FitsOnWire(raw, &wireBytes), "FitsOnWire large compressible")) return false;
    if (!Require(wireBytes > 0 && wireBytes <= MaxBlobBytes(), "wire size within 255-chunk cap")) return false;
    if (!Require(coop::blob_chunks::SendBlobToSlot(&s, 2, coop::net::ReliableKind::ContainerContents, 7, raw),
                 "SendBlobToSlot large compressible")) return false;
    if (!Require(s.lastSlot == 2 && !s.sent.empty() && s.sent.size() <= 255, "chunk count valid")) return false;
    for (const auto& c : s.sent) {
        if (!Require((c.chunkLen & kChunkFlagDeflated) != 0, "large blob must set deflate flag")) return false;
        if (!Require((c.chunkLen & kChunkLenMask) <= sizeof(c.data), "masked len <= 220")) return false;
    }
    Assembler a;
    std::vector<uint8_t> out;
    bool completed = false;
    if (!Require(FeedAll(a, s.sent, 2, out, completed) && completed, "large blob completed")) return false;
    return Require(out == raw, "large blob round-trip matches");
}

bool TestUncompressible() {
    coop::net::Session s;
    std::vector<uint8_t> raw = MakePseudoRandom(MaxBlobBytes() + 1024);
    if (!Require(!coop::blob_chunks::FitsOnWire(raw), "uncompressible >56KB rejected by FitsOnWire")) return false;
    return Require(!coop::blob_chunks::SendBlob(&s, coop::net::ReliableKind::ContainerContents, 1, raw) &&
                   s.sent.empty(), "uncompressible >56KB sends zero chunks");
}

bool TestOver512K() {
    coop::net::Session s;
    std::vector<uint8_t> raw = MakeCompressible(MaxInflatedBytes() + 1);
    if (!Require(!coop::blob_chunks::FitsOnWire(raw), ">512KB rejected by FitsOnWire")) return false;
    return Require(!coop::blob_chunks::SendBlob(&s, coop::net::ReliableKind::ContainerContents, 1, raw) &&
                   s.sent.empty(), ">512KB sends zero chunks");
}

coop::net::BlobChunkPayload MakeDeflatedChunk(uint32_t seq, const std::vector<uint8_t>& body) {
    coop::net::BlobChunkPayload c{};
    c.blobSeq = seq;
    c.chunkIdx = 0;
    c.chunks = 1;
    c.chunkLen = static_cast<uint16_t>(body.size() | kChunkFlagDeflated);
    std::memcpy(c.data, body.data(), body.size());
    return c;
}

bool TestHostileHeaders() {
    Assembler a;
    std::vector<uint8_t> out;

    // Short (<4 bytes)
    if (!Require(!a.OnChunk(MakeDeflatedChunk(1, {1, 2, 3, 4}), 1, out), "len==4 rejected")) return false;
    // rawLen == 0
    if (!Require(!a.OnChunk(MakeDeflatedChunk(2, {0, 0, 0, 0, 0x78, 0x9C}), 1, out), "rawLen==0 rejected")) return false;
    // rawLen > MaxInflatedBytes()
    std::vector<uint8_t> over{1, 0, 0x08, 0, 0x78, 0x9C, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01};  // 524289
    if (!Require(!a.OnChunk(MakeDeflatedChunk(3, over), 1, out), "rawLen>512KB rejected")) return false;
    // Zip-bomb ratio (>1032x)
    std::vector<uint8_t> bomb{0x00, 0x00, 0x08, 0x00, 0xAA};  // 524288 from 1 byte
    if (!Require(!a.OnChunk(MakeDeflatedChunk(4, bomb), 1, out), "zip-bomb ratio rejected")) return false;
    // Corrupt deflate stream
    std::vector<uint8_t> corrupt{16, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    if (!Require(!a.OnChunk(MakeDeflatedChunk(5, corrupt), 1, out), "corrupt deflate rejected")) return false;
    // Valid deflate with mismatched rawLen
    std::vector<uint8_t> src(64, 'A');
    mz_ulong clen = mz_compressBound(static_cast<mz_ulong>(src.size()));
    std::vector<uint8_t> comp(4 + clen);
    comp[0] = 65;  // lie: 65 != 64
    if (!Require(mz_compress2(comp.data() + 4, &clen, src.data(), static_cast<mz_ulong>(src.size()), 6) == MZ_OK,
                 "compress helper")) return false;
    comp.resize(4 + clen);
    return Require(!a.OnChunk(MakeDeflatedChunk(6, comp), 1, out), "mismatched rawLen rejected");
}

bool TestHostileFlagFlip() {
    coop::net::Session s;
    std::vector<uint8_t> raw = MakeCompressible(70 * 1024);
    if (!Require(coop::blob_chunks::SendBlob(&s, coop::net::ReliableKind::ContainerContents, 10, raw) &&
                 s.sent.size() >= 2, "need >=2 chunks")) return false;
    s.sent[1].chunkLen ^= kChunkFlagDeflated;
    Assembler a;
    std::vector<uint8_t> out;
    bool completed = false;
    if (!Require(FeedAll(a, s.sent, 1, out, completed) && !completed, "flipped flag drops assembly")) return false;
    return Require(a.Idle(), "assembly erased after flag flip");
}

bool TestHostileLenOverflow() {
    Assembler a;
    std::vector<uint8_t> out;
    coop::net::BlobChunkPayload c{};
    c.blobSeq = 1;
    c.chunkIdx = 0;
    c.chunks = 1;
    c.chunkLen = static_cast<uint16_t>(221 | kChunkFlagDeflated);
    return Require(!a.OnChunk(c, 1, out) && a.Idle(), "masked len > 220 rejected");
}

bool TestRestartSingleChunk() {
    Assembler a;
    std::vector<uint8_t> out;
    // Start a 2-chunk raw assembly, then restart with a 1-chunk deflated blob on same (slot, seq).
    coop::net::BlobChunkPayload partial{};
    partial.blobSeq = 9;
    partial.chunkIdx = 0;
    partial.chunks = 2;
    partial.chunkLen = 4;
    if (!Require(!a.OnChunk(partial, 1, out), "partial waits")) return false;

    std::vector<uint8_t> src(64, 'Z');
    mz_ulong clen = mz_compressBound(static_cast<mz_ulong>(src.size()));
    std::vector<uint8_t> body(4 + clen);
    body[0] = 64;
    if (!Require(mz_compress2(body.data() + 4, &clen, src.data(), static_cast<mz_ulong>(src.size()), 6) == MZ_OK,
                 "compress helper")) return false;
    body.resize(4 + clen);
    if (!Require(a.OnChunk(MakeDeflatedChunk(9, body), 1, out), "single-chunk deflated restart completes")) return false;
    return Require(out == src && a.Idle(), "single-chunk deflated restart matches");
}

bool TestClearSlot() {
    Assembler a;
    std::vector<uint8_t> out;
    coop::net::BlobChunkPayload c{};
    c.blobSeq = 42;
    c.chunkIdx = 0;
    c.chunks = 2;
    c.chunkLen = static_cast<uint16_t>(10 | kChunkFlagDeflated);
    if (!Require(!a.OnChunk(c, 1, out) && !a.Idle(), "half assembly held")) return false;
    a.ClearSlot(1);
    return Require(a.Idle(), "ClearSlot removes deflated half assembly");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string name = argv[1];
    bool ok = false;
    if (name == "small-raw") ok = TestSmallRaw();
    else if (name == "deflate-70k") ok = TestDeflateSize(70 * 1024);
    else if (name == "deflate-256k") ok = TestDeflateSize(256 * 1024);
    else if (name == "deflate-512k") ok = TestDeflateSize(512 * 1024);
    else if (name == "uncompressible") ok = TestUncompressible();
    else if (name == "over-512k") ok = TestOver512K();
    else if (name == "hostile-headers") ok = TestHostileHeaders();
    else if (name == "hostile-flag-flip") ok = TestHostileFlagFlip();
    else if (name == "hostile-len-overflow") ok = TestHostileLenOverflow();
    else if (name == "restart-single-chunk") ok = TestRestartSingleChunk();
    else if (name == "clear-slot") ok = TestClearSlot();
    else return 2;
    return ok ? 0 : 1;
}
