#include "coop/interactables/drone_mirror_policy.h"
#include "coop/props/container_break_dedup.h"
#include "coop/props/container_park.h"
#include "ue_wrap/core/log.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

void ue_wrap::log::Write(Level, const char*, ...) {}

static void TestPark2x257Bursts() {
    namespace pk = coop::props::container_park;
    pk::Reset();
    pk::NoteJoinBracket(true, 1000);
    // Burst 1: 257 host-authored container updates during join bracket.
    for (uint32_t i = 1; i <= 257; ++i) {
        pk::Admit(i, /*authorSlot=*/0, std::vector<uint8_t>{1, static_cast<uint8_t>(i & 0xFF)}, 1000 + i);
    }
    CHECK(pk::Size() == 257);
    // Wait far past TTL while bracket is still open: zero entries may expire.
    pk::Sweep([](const std::vector<uint8_t>&, uint8_t) { return false; }, 1000 + pk::kTtlMs * 5);
    CHECK(pk::Size() == 257);

    // Burst 2: 257 more updates (same eids updated to newer generation).
    for (uint32_t i = 1; i <= 257; ++i) {
        pk::Admit(i, /*authorSlot=*/0, std::vector<uint8_t>{2, static_cast<uint8_t>(i & 0xFF)}, 2000 + i);
    }
    CHECK(pk::Size() == 257);
    pk::NoteJoinBracket(false, 500000);

    static int replayed = 0;
    static int sawGen2 = 0;
    replayed = 0;
    sawGen2 = 0;
    pk::Sweep([](const std::vector<uint8_t>& blob, uint8_t slot) {
        ++replayed;
        if (slot == 0 && blob.size() == 2 && blob[0] == 2) ++sawGen2;
        return true;
    }, 500001);
    CHECK(replayed == 257 && sawGen2 == 257 && pk::Size() == 0);
    CHECK(pk::RunSelftest());
}

static void TestBreakDedupAndExtractDepth() {
    // ContainerBreakDedup (RAW-465): single blow within 250 ms produces one break per eid.
    coop::props::ContainerBreakDedup dedup;
    CHECK(dedup.Allow(10, 1000));
    CHECK(!dedup.Allow(10, 1016));
    CHECK(!dedup.Allow(10, 1249));
    CHECK(dedup.Allow(11, 1016));  // different eid unaffected
    CHECK(dedup.Allow(10, 1250));  // after 250 ms window
    dedup.Clear();
    CHECK(dedup.Size() == 0);
    CHECK(dedup.Allow(10, 1251));

    // Nested depth semantics mirroring container_writer_watch::ExtractInFlight (RAW-768).
    std::atomic<int> depth{0};
    auto enter = [&]() { depth.fetch_add(1, std::memory_order_relaxed); };
    auto exitDrop = [&]() {
        int prev = depth.load(std::memory_order_relaxed);
        while (prev > 0 && !depth.compare_exchange_weak(prev, prev - 1, std::memory_order_relaxed)) {}
    };
    auto inFlight = [&]() { return depth.load(std::memory_order_relaxed) > 0; };

    CHECK(!inFlight());
    enter();
    CHECK(inFlight());
    CHECK(inFlight());  // multiple reads during one drop must NOT clear early
    enter();
    exitDrop();
    CHECK(inFlight());
    exitDrop();
    CHECK(!inFlight());
    exitDrop();         // clamped at 0
    CHECK(!inFlight());
}

static void TestDronePolicy() {
    using namespace coop::drone_sync;

    // 1. Tick disable fails -> physics never called, rollback never called.
    {
        int tickOff = 0, physOff = 0, tickOn = 0;
        const bool ok = FreezeBoth(
            [&]() { ++tickOff; return false; },
            [&]() { ++physOff; return true; },
            [&]() { ++tickOn; });
        CHECK(!ok && tickOff == 1 && physOff == 0 && tickOn == 0);
    }
    // 2. Tick disable succeeds, physics disable fails -> tick rolled back, returns false.
    {
        int tickOff = 0, physOff = 0, tickOn = 0;
        const bool ok = FreezeBoth(
            [&]() { ++tickOff; return true; },
            [&]() { ++physOff; return false; },
            [&]() { ++tickOn; });
        CHECK(!ok && tickOff == 1 && physOff == 1 && tickOn == 1);
    }
    // 3. Both succeed -> returns true, no rollback.
    {
        int tickOff = 0, physOff = 0, tickOn = 0;
        const bool ok = FreezeBoth(
            [&]() { ++tickOff; return true; },
            [&]() { ++physOff; return true; },
            [&]() { ++tickOn; });
        CHECK(ok && tickOff == 1 && physOff == 1 && tickOn == 0);
    }

    // Sack visibility retry (#160).
    CHECK(ShouldApplySackVisibility(false, false, false));
    CHECK(ShouldApplySackVisibility(false, true, true));
    CHECK(!ShouldApplySackVisibility(false, true, false));
    CHECK(ShouldApplySackVisibility(true, true, false));
    CHECK(!ShouldApplySackVisibility(true, true, true));

    // Hover deadband & adaptive lerp clamping [50, 150] ms (RAW-426).
    CHECK(ShouldSnapHover(0.5f, 0.2f, 1.0f, 0.5f));
    CHECK(!ShouldSnapHover(2.0f, 0.2f, 1.0f, 0.5f));
    CHECK(!ShouldSnapHover(0.5f, 1.0f, 1.0f, 0.5f));
    CHECK(AdaptInterpWindowMs(75, 5) == 68);
    CHECK(AdaptInterpWindowMs(140, 500) == 142);
    CHECK(AdaptInterpWindowMs(150, 0) == 150);
    CHECK(AdaptInterpWindowMs(75, 5000) == 75);
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    const std::string mode = argv[1];
    if (mode == "b024-park-2x257") TestPark2x257Bursts();
    else if (mode == "b025-break-extract") TestBreakDedupAndExtractDepth();
    else if (mode == "b026-drone-policy") TestDronePolicy();
    else return 2;
    return 0;
}
