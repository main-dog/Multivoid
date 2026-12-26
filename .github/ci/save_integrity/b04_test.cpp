// Offline unit tests for Block B04 (network, identity, cheats, spills, and blob anti-flood).
// Keep Winsock headers before any Windows header.
#include <winsock2.h>
#include <ws2tcpip.h>

#include "coop/cheats/cheat_policy.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/identity_key_policy.h"
#include "coop/net/intent_bucket.h"
#include "coop/net/udp_port_probe.h"
#include "coop/world/spill_policy.h"
#include "ue_wrap/core/log.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace ue_wrap::log {
void Write(Level, const char*, ...) {}
}

namespace {

int g_failures = 0;

void Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

void TestUdpPortProbe() {
    using coop::net::udp_port_probe::PortStatus;
    using coop::net::udp_port_probe::ProbeUdpPortFree;

    WSADATA wsa{};
    Check(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup");

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    Check(s != INVALID_SOCKET, "create IPv4 UDP socket");
    BOOL excl = TRUE;
    Check(setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&excl), sizeof(excl)) == 0,
          "set SO_EXCLUSIVEADDRUSE");

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = 0;
    Check(bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0, "bind ephemeral port");

    int addrLen = sizeof(addr);
    Check(getsockname(s, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0, "getsockname");
    const uint16_t port = ntohs(addr.sin_port);
    Check(port != 0, "ephemeral port non-zero");

    const auto occupied = ProbeUdpPortFree(port);
    Check(occupied.status == PortStatus::InUse, "occupied IPv4 port reported InUse");

    closesocket(s);

    const auto freed = ProbeUdpPortFree(port);
    Check(freed.status == PortStatus::Free, "closed port reported Free");

    WSACleanup();
}

void TestIdentityPolicy() {
    using coop::net::identity_key_file::ChooseKeySource;
    using coop::net::identity_key_file::KeyRead;
    using coop::net::identity_key_file::KeySource;

    Check(ChooseKeySource(true, KeyRead::Loaded, KeyRead::Loaded) == KeySource::UseAccount,
          "account key wins over late folder key");
    Check(ChooseKeySource(true, KeyRead::Loaded, KeyRead::Missing) == KeySource::UseAccount,
          "account key used when folder missing");
    Check(ChooseKeySource(true, KeyRead::Unreadable, KeyRead::Loaded) == KeySource::Temporary,
          "unreadable account key yields Temporary instead of folder fallback");
    Check(ChooseKeySource(true, KeyRead::Denied, KeyRead::Missing) == KeySource::Temporary,
          "denied account key yields Temporary instead of minting");
    Check(ChooseKeySource(true, KeyRead::Missing, KeyRead::Loaded) == KeySource::UseFolder,
          "missing account falls back to existing folder key");
    Check(ChooseKeySource(true, KeyRead::Malformed, KeyRead::Missing) == KeySource::MintAccount,
          "malformed account with missing folder mints account key");
    Check(ChooseKeySource(false, KeyRead::Missing, KeyRead::Missing) == KeySource::MintFolder,
          "no account path and missing folder mints folder key");
    Check(ChooseKeySource(false, KeyRead::Missing, KeyRead::Unreadable) == KeySource::Temporary,
          "unreadable folder key without account yields Temporary");
}

void TestCheatPolicy() {
    using coop::cheats::policy::IsExplosiveItemName;
    using coop::cheats::policy::SpawnTokenCost;

    Check(IsExplosiveItemName("C4"), "blocks C4");
    Check(IsExplosiveItemName("prop_gascan"), "blocks gascan");
    Check(IsExplosiveItemName("PipeBomb"), "blocks PipeBomb case-insensitively");
    Check(IsExplosiveItemName("barrel_exp"), "blocks barrel_exp");
    Check(IsExplosiveItemName("landmine_01"), "blocks landmine");
    Check(!IsExplosiveItemName("apple"), "allows apple");
    Check(!IsExplosiveItemName("drive"), "allows drive");
    Check(!IsExplosiveItemName("burger"), "allows burger");
    Check(!IsExplosiveItemName("kerfur"), "allows kerfur");

    Check(SpawnTokenCost(0, 10) == 1, "SpawnTokenCost clamps 0 to 1");
    Check(SpawnTokenCost(4, 10) == 4, "SpawnTokenCost keeps in-range count");
    Check(SpawnTokenCost(99, 10) == 10, "SpawnTokenCost clamps above maxCount");

    coop::net::IntentBucket bucket;
    const coop::net::IntentBudget budget{10.0f, 1.0f};
    Check(bucket.TakeCost(budget, 1000, static_cast<float>(SpawnTokenCost(10, 10))),
          "burst 10 accepts single 10-item spawn");
    Check(!bucket.TakeCost(budget, 1000, 1.0f),
          "bucket depleted immediately after 10-item spawn");
    Check(bucket.TakeCost(budget, 3000, 2.0f),
          "bucket refills 2 tokens after 2 seconds");
}

void TestSpillPolicy() {
    using namespace coop::spill_policy;

    Check(IsAllowedSpillClass(L"grime_blood_C"), "allows grime_blood_C");
    Check(IsAllowedSpillClass(L"grime_coffee_C"), "coffee from a held cup");
    Check(IsAllowedSpillClass(L"grime_gasoline_C"), "fuel spill");
    Check(!IsAllowedSpillClass(L"grime_fallenLeaves_C"), "leaves are not liquid");
    Check(!IsAllowedSpillClass(L"grime_dusty_C"), "dust is not liquid");
    Check(!IsAllowedSpillClass(L"grime_unknown_C"), "unlisted decals are not spills");
    Check(IsAllowedSpillClass(L"grime_beer_C"), "allows grime_beer_C");
    Check(!IsAllowedSpillClass(L"prop_c4_C"), "blocks non-grime class");
    Check(!IsAllowedSpillClass(L"grime_arirGraffiti_C"), "blocks graffiti decal");
    Check(!IsAllowedSpillClass(L"grime_crack_C"), "blocks crack decal");
    Check(!IsAllowedSpillClass(L"grime_bad/name_C"), "blocks non-ASCII/slash");
    Check(!IsAllowedSpillClass(L""), "blocks empty class");

    const float goodScale[3] = {1.0f, 1.0f, 1.0f};
    const float tinyScale[3] = {0.01f, 1.0f, 1.0f};
    const float hugeScale[3] = {1.0f, 10.0f, 1.0f};
    Check(ScaleInBounds(goodScale), "scale 1.0 allowed");
    Check(!ScaleInBounds(tinyScale), "scale 0.01 rejected");
    Check(!ScaleInBounds(hugeScale), "scale 10.0 rejected");

    Check(ProcessInBounds(0.0f), "process 0 allowed");
    Check(ProcessInBounds(100.0f), "process 100 allowed");
    Check(ProcessInBounds(kGoneProcess), "kGoneProcess allowed");
    Check(!ProcessInBounds(-5.0f), "negative non-gone process rejected");
    Check(!ProcessInBounds(500.0f), "process 500 rejected");

    std::vector<uint8_t> origins;
    origins.push_back(0);
    origins.push_back(0);
    for (int i = 0; i < 4; ++i) origins.push_back(1);
    const size_t evictClient = PickEvictionIndex(
        origins.size(), 1, [&](size_t i) { return origins[i]; }, 4, 4);
    Check(evictClient == 2, "client eviction picks oldest client mark, never host world mark");

    const size_t noEvictWorld = PickEvictionIndex(
        origins.size(), 0, [&](size_t i) { return origins[i]; }, 4, 4);
    Check(noEvictWorld == origins.size(), "world insert does not evict when world marks under cap");
}

void TestBlobFlood() {
    coop::blob_chunks::Assembler asm_;
    std::vector<uint8_t> out;

    auto makeStart = [](uint32_t seq, uint8_t chunks, uint16_t len, bool deflated) {
        coop::net::BlobChunkPayload p{};
        p.blobSeq = seq;
        p.chunkIdx = 0;
        p.chunks = chunks;
        p.chunkLen = static_cast<uint16_t>(len | (deflated ? coop::blob_chunks::kChunkFlagDeflated : 0u));
        std::memset(p.data, 0x41, len);
        return p;
    };

    // Fill slot 1 to cap (4 concurrent half-assemblies).
    for (uint32_t seq = 1; seq <= 4; ++seq) {
        Check(!asm_.OnChunk(makeStart(seq, 2, 16, false), 1, out), "slot 1 partial queued");
    }
    // Flood slot 1 beyond cap: must drop without starving slot 2.
    for (uint32_t seq = 5; seq <= 32; ++seq) {
        Check(!asm_.OnChunk(makeStart(seq, 2, 16, false), 1, out), "slot 1 flood dropped");
    }

    // Slot 2 single-chunk blob must still assemble cleanly.
    const auto s2 = makeStart(100, 1, 12, false);
    Check(asm_.OnChunk(s2, 2, out), "slot 2 unaffected by slot 1 flood");
    Check(out.size() == 12, "slot 2 blob size matches");

    // Hostile single-chunk deflated header claiming massive raw length must fail cleanly.
    coop::net::BlobChunkPayload badDef{};
    badDef.blobSeq = 200;
    badDef.chunkIdx = 0;
    badDef.chunks = 1;
    badDef.chunkLen = static_cast<uint16_t>(8u | coop::blob_chunks::kChunkFlagDeflated);
    badDef.data[0] = 0xFF;
    badDef.data[1] = 0xFF;
    badDef.data[2] = 0xFF;
    badDef.data[3] = 0x0F;
    Check(!asm_.OnChunk(badDef, 3, out), "hostile deflated header refused");

    // ClearSlot(1) drops slot 1's partial assemblies so slot 1 can complete a fresh blob.
    asm_.ClearSlot(1);
    const auto s1Fresh = makeStart(300, 1, 8, false);
    Check(asm_.OnChunk(s1Fresh, 1, out), "slot 1 works after ClearSlot(1)");
    Check(out.size() == 8, "slot 1 fresh blob size matches");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string name(argv[1]);
    if (name == "b041-udp-port-probe") TestUdpPortProbe();
    else if (name == "b043-identity-policy") TestIdentityPolicy();
    else if (name == "b045-cheat-policy") TestCheatPolicy();
    else if (name == "b047-spill-policy") TestSpillPolicy();
    else if (name == "b047-blob-flood") TestBlobFlood();
    else return 2;
    return g_failures == 0 ? 0 : 1;
}
