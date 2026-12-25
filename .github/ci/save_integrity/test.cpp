#include "coop/player/player_profile_store.h"
#include "coop/items/inventory_wire.h"
#include "coop/items/save_record_wire.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/session.h"
#include "coop/save/save_guard.h"
#include "coop/save/save_transfer.h"
#include "coop/session/player_handshake.h"
#include "coop/mod_data/legacy_note.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/paths.h"
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <cstdarg>
#include <stdexcept>
#include <iterator>
#include <limits>
#include "coop/items/join_spawn.h"
#include "coop/player/travel_recovery.h"

namespace fs = std::filesystem;
namespace P = coop::player_profile_store;
namespace I = coop::inventory_wire;
namespace W = coop::save_record_wire;
using coop::player_profile::Profile;
using Bytes = std::vector<uint8_t>;
static fs::path root;
static std::wstring slot = L"Тест_ї";
static uint32_t serial = 1;
static const std::string guid(32, 'a');

// Only process/engine boundaries are substituted. Use production disk and codec paths.
std::wstring ue_wrap::paths::ModDataDir() { return root.wstring(); }
void ue_wrap::log::Write(Level, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::puts("");
}
static const std::string other(32, 'b');
bool coop::player_handshake::IsValidGuid(const std::string& s) { return s == guid || s == other; }
void coop::legacy_note::Once(LegacyFile, const wchar_t*) {}
const std::wstring& coop::save_transfer::HostSlot() { return slot; }
uint32_t coop::save_transfer::HostSlotSerial() { return serial; }

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (0)
static void write(const fs::path& file, const char* data) {
    fs::create_directories(file.parent_path());
    CHECK(std::ofstream(file, std::ios::binary) << data);
}
static std::string read(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    CHECK(in);
    return {std::istreambuf_iterator<char>(in), {}};
}
struct Locked {
    HANDLE h;
    explicit Locked(const fs::path& path)
        : h(CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr)) {
        CHECK(h != INVALID_HANDLE_VALUE);
    }
    ~Locked() { CloseHandle(h); }
};

static void backup(bool partial, bool namedSlot) {
    CHECK(SetEnvironmentVariableW(L"LOCALAPPDATA", root.c_str()));
    auto saves = coop::save_guard::SaveGamesDir();
    CHECK(saves == root / L"VotV/Saved/SaveGames");
    auto copies = saves / L"coop_backup";
    for (int i = 1; i <= 3; ++i)
        write(copies / (L"2000010" + std::to_wstring(i) + L"_010101") / "keep", "old");
    write(saves / slot / "main.sav", "game");
    write(saves / slot / "areas/caves.sav", "cave");
    write(saves / "MuLtIvOiD/multivoid_identity.key", "dummy");
    write(saves / "MuLtIvOiD/private", "dummy");
    if (namedSlot) write(saves / "MuLtIvOiD/main.meta", "metadata");
    write(saves / slot / "areas/MultiVoid_identity.KEY", "dummy");
    write(saves / "multivoid_identity.key", "dummy");
    write(copies / "000_manual" / "keep", "manual");
    write(saves / "settings.sav", "config");
    if (partial) {
        Locked lock(saves / "settings.sav");
        coop::save_guard::BackupSaveOnSessionStart();
    } else coop::save_guard::BackupSaveOnSessionStart();
    int complete = 0, incomplete = 0, fresh = 0;
    for (const auto& it : fs::directory_iterator(copies)) {
        auto path = it.path();
        if (path.filename() == "000_manual") continue;
        if (path.filename().wstring().ends_with(L"_partial")) ++incomplete; else ++complete;
        if (fs::exists(path / "keep")) continue;
        ++fresh;
        CHECK(fs::exists(path / L"multivoid") == namedSlot);
        if (namedSlot) CHECK(read(path / "multivoid/main.meta") == "metadata");
        for (auto& entry : fs::recursive_directory_iterator(path))
            CHECK(_wcsicmp(entry.path().filename().c_str(), L"multivoid_identity.key") != 0);
        if (!partial) {
            fs::copy(path, root / "restore", fs::copy_options::recursive);
            CHECK(read(root / "restore" / slot / "main.sav") == "game");
            CHECK(read(root / "restore" / slot / "areas/caves.sav") == "cave");
            CHECK(read(root / "restore/settings.sav") == "config");
        }
    }
    CHECK(complete == 3 && incomplete == int(partial) && fresh == 1);
    CHECK(read(copies / "000_manual" / "keep") == "manual");
}
static Bytes recordBlob(uint8_t value) {
    Profile p;
    p.record = {value};
    return I::Serialize(p);
}
static void put(uint8_t value) {
    CHECK(P::Put(guid, recordBlob(value), "Tester"));
    P::MarkWorldGathered();
    CHECK(P::CutToDisk(slot) == 1);
}
static Bytes transfer(const Bytes& blob, bool toGuest, bool multipart = false) {
    namespace B = coop::blob_chunks;
    coop::net::Session link;
    B::Assembler assembler;
    I::PartJoiner join;
    auto parts = I::SplitParts(blob, B::MaxBlobBytes(), 5);
    CHECK(!parts.empty() && (!multipart || parts.size() > 1));
    Bytes received;
    uint32_t seq = 0;
    size_t chunks = 0;
    for (const auto& part : parts) {
        constexpr auto kind = coop::net::ReliableKind::PlayerInventoryBlob;
        ++seq;
        CHECK(toGuest ? B::SendBlobToSlot(&link, 1, kind, seq, part) : B::SendBlob(&link, kind, seq, part));
        CHECK(link.lastSlot == (toGuest ? 1 : -1) && !link.sent.empty());
        Bytes completed;
        for (size_t i = 0; i < link.sent.size(); ++i) {
            CHECK(assembler.OnChunk(link.sent[i], toGuest ? 0 : 1, completed) == (i + 1 == link.sent.size()));
            ++chunks;
        }
        CHECK(completed == part);
        CHECK(join.Feed(toGuest ? 0 : 1, completed, received) == (seq == parts.size()));
    }
    std::printf("transfer %s: parts=%zu chunks=%zu\n", toGuest ? "to guest" : "to host", parts.size(), chunks);
    return received;
}
static void profile(std::string mode) {
    std::vector<uint8_t> blob;
    auto file = root / "coop_players" / slot / (guid + ".json");
    auto bak = fs::path(file).concat(L".bak");
    if (mode == "profile-bad-wire") {
        CHECK(P::Put(guid, recordBlob(7), "Tester"));
        CHECK(P::Put(guid, recordBlob(7), "Tester")); // accepted heartbeat
        auto bad = recordBlob(8);
        bad.pop_back();
        CHECK(!P::Put(guid, bad, "Tester"));
        CHECK(!P::Put(guid, I::Serialize(Profile{}), "Tester"));
        bad = recordBlob(9);
        bad.push_back(0);
        CHECK(!P::Put(guid, bad, "Tester"));
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob == recordBlob(7));
        return;
    }
    if (mode == "profile-invalid-disk") {
        put(8);
        put(9);
        char invalid[160]{};
        std::snprintf(invalid, sizeof(invalid),
            R"({"magic":"VCPI","ver":1,"fnv":"%016llx","blob":"0500"})",
            static_cast<unsigned long long>(coop::blob_chunks::Fnv64(Bytes{5,0})));
        write(file, invalid);
        ++serial;
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob == recordBlob(8));
        put(10);
        write(file, "lost");
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob == recordBlob(8));
        return;
    }
    if (mode == "profile-identity") {
        put(1);
        CHECK(P::Get(other, blob) == P::Found::Absent);
        CHECK(P::Put(other, recordBlob(2), "Tester"));
        P::MarkWorldGathered();
        CHECK(P::CutToDisk(slot) == 1);
        ++serial;
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob == recordBlob(1));
        CHECK(P::Get(other, blob) == P::Found::Yes && blob == recordBlob(2));
        return;
    }
    if (mode == "profile-restart") {
        I::PartJoiner join;
        auto parts = I::SplitParts(recordBlob(3), 12, 9);
        CHECK(parts.size() > 1 && !join.Feed(1, parts.front(), blob));
        auto fresh = recordBlob(4);
        CHECK(join.Feed(1, fresh, blob) && blob == recordBlob(4));
        for (size_t i = 1; i < parts.size(); ++i) CHECK(!join.Feed(1, parts[i], blob));
        return;
    }
    if (mode == "profile-tree" || mode == "profile-large-v4") {
        // Synthetic opaque record: three nested bags, unique item IDs, parents and payloads.
        Profile p;
        uint32_t state = 17;
        for (uint32_t id = 1; id <= 4099; ++id) {
            W::AppU32(p.record, id);
            W::AppU32(p.record, id <= 3 ? id - 1 : 1 + id % 3);
            for (int j = 0; j < 10; ++j) {
                state = state * 1664525u + 1013904223u;
                W::AppU32(p.record, state);
            }
            p.record.insert(p.record.end(), 480, 42);
        }
        Bytes original;
        if (mode == "profile-tree") original = transfer(I::Serialize(p), false, true);
        else {
            original.push_back(I::kVersionPlain);
            W::AppU32(original, static_cast<uint32_t>(p.record.size()));
            original.insert(original.end(), p.record.begin(), p.record.end());
            original.insert(original.end(), 18, 0); // no vitals, no pose
        }
        CHECK(P::Put(guid, original, "Tester"));
        P::MarkWorldGathered();
        CHECK(P::CutToDisk(slot) == 1);
        ++serial;
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob == original);
        auto received = transfer(blob, true, true);
        Profile restored;
        CHECK(I::Deserialize(received, restored) && restored.record == p.record);
        return;
    }
    if (mode == "reuse") {
        CHECK(P::PrepareNewSlot(slot));
        put(12);
        CHECK(!P::PrepareNewSlot(L"../other"));
        CHECK(P::PrepareNewSlot(slot));
        ++serial;
        CHECK(P::Get(guid, blob) == P::Found::Absent);
        CHECK(fs::exists(root / "coop_players_recovery" / slot));
        put(7);
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob == recordBlob(7));
        return;
    }
    if (mode == "recovery") {
        put(8);
        put(9);
        write(file, "broken");
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob == recordBlob(8));
        put(10);
        write(file, "broken again");
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob == recordBlob(8));
        return;
    }
    int runs = mode == "collision" ? 3 : 1;
    for (int i = 0; i < runs; ++i) {
        write(file, "broken");
        write(bak, "old");
        CHECK(P::Get(guid, blob) == P::Found::Unreadable);
        if (mode.starts_with("locked")) {
            Locked lock(mode == "locked-primary" ? file : bak);
            P::Quarantine(guid);
            CHECK(!P::Put(guid, recordBlob(4), "Tester"));
            CHECK(!P::AnythingPending());
        }
        P::Quarantine(guid);
        CHECK(!fs::exists(file) && !fs::exists(bak));
        put(42);
        ++serial;
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob == recordBlob(42));
    }
    int primaries = 0, backups = 0;
    for (auto& e : fs::directory_iterator(file.parent_path())) {
        if (e.path().wstring().find(L".unread-") == std::wstring::npos) continue;
        if (read(e.path()) == "broken") ++primaries;
        if (read(e.path()) == "old") ++backups;
    }
    CHECK(primaries == runs && backups == runs);
}
static void joinSpawn(const std::string& mode) {
    using namespace coop::player_inventory_sync;
    constexpr float limit = 1.0e6f;
    coop::player_profile::Pose p{-300.f, 75.f, -165.f, 120.f, true, false};
    if (mode == "join-main" || mode == "join-caves") {
        p.inCaves = mode == "join-caves";
        auto pending = JoinSpawn::ForSave(p, true, false, p.inCaves, limit);
        const auto first = pending.Take(p.inCaves);
        CHECK(first.kind == JoinPlacement::ProfilePose && first.pose.valid);
        CHECK(first.pose.x == p.x && first.pose.y == p.y && first.pose.z == p.z);
        CHECK(first.pose.yaw == p.yaw && first.pose.inCaves == p.inCaves);
        const auto second = pending.Take(p.inCaves);
        CHECK(second.kind == JoinPlacement::StartPoint && !second.pose.valid);
    } else if (mode == "join-cross-map" || mode == "join-travel") {
        for (bool source : {false, true}) {
            p.inCaves = source;
            // The mismatch can be known at save load, or arise before the pawn arrives.
            const bool atLoad = mode == "join-cross-map" ? !source : source;
            auto pending = JoinSpawn::ForSave(p, true, false, atLoad, limit);
            CHECK(pending.pose.valid == (atLoad == source));
            const auto first = pending.Take(!source);
            CHECK(first.kind == (source ? JoinPlacement::CaveExit : JoinPlacement::StartPoint));
            CHECK(!first.pose.valid && first.pose.x == 0.f && first.pose.y == 0.f && first.pose.z == 0.f);
            CHECK(pending.Take(!source).kind == JoinPlacement::StartPoint);
        }
    } else if (mode == "join-invalid") {
        const auto start = [&](const coop::player_profile::Pose& pose, bool alive = true) {
            const auto got = JoinSpawn::ForSave(pose, alive, false, false, limit).Take(false);
            CHECK(got.kind == JoinPlacement::StartPoint && !got.pose.valid);
        };
        start({});
        start(p, false);
        const float bad = std::numeric_limits<float>::quiet_NaN();
        for (auto field : {&p.x, &p.y, &p.z, &p.yaw}) {
            const float saved = *field;
            *field = bad;
            start(p);
            *field = saved;
        }
        p.z = -limit - 1.f;
        start(p);
    } else if (mode == "join-at-host") {
        auto pending = JoinSpawn::ForSave(p, true, true, true, limit);
        const auto first = pending.Take(true);
        CHECK(first.kind == JoinPlacement::AtHost && !first.pose.valid);
        CHECK(pending.Take(false).kind == JoinPlacement::StartPoint);
    } else {
        throw std::runtime_error("unknown join test");
    }
}

static void travelRecovery(const std::string& mode) {
    using Recovery = coop::death_revive::TravelRecovery;
    using Action = Recovery::Action;
    Recovery r;
    const auto step = [&](uint32_t world = 1) { return r.Next(world, 6, 2); };
    CHECK(step() == Action::None);
    if (mode == "travel-refusal") {
        r.Request(1, false);
        CHECK(step() == Action::Clear);
        CHECK(step() == Action::None);
        CHECK(step() == Action::RetryScreen);
        r.ScreenClear();
        for (int i = 0; i < 8; ++i) CHECK(step() == Action::None);
    } else if (mode == "travel-clip") {
        for (bool first : {false, true}) {
            r.Request(1, first);
            r.Request(1, !first);
            CHECK(step() == Action::Rescue);
            for (int i = 1; i <= 6; ++i)
                CHECK(step() == (i % 2 ? Action::None : Action::RetryScreen));
            CHECK(!r.Waiting() && step() == Action::None);
        }
    } else if (mode == "travel-change") {
        r.Request(1, true);
        CHECK(step(2) == Action::None);
        r.Request(2, false);
        r.Request(1, true);
        CHECK(step(2) == Action::Clear);
        CHECK(step(3) == Action::None && !r.Waiting());
        r.Request(3, true);
        r.Reset();
        CHECK(step(3) == Action::None);
    } else {
        throw std::runtime_error("unknown travel test");
    }
}

// Optional local replay. Read only the supplied file and exercise the full
// storage path on a disposable copy under the test identity.
static void replay(const fs::path& input) {
    const auto file = root / "coop_players" / slot / (guid + ".json");
    fs::create_directories(file.parent_path());
    CHECK(fs::copy_file(input, file));
    Bytes blob, received, reopened;
    CHECK(P::Get(guid, blob) == P::Found::Yes);
    Profile before, after;
    CHECK(I::Deserialize(blob, before));
    received = transfer(transfer(blob, true), false);
    CHECK(P::Put(guid, received, "Tester"));
    P::MarkWorldGathered();
    CHECK(P::CutToDisk(slot) == 1);
    ++serial;
    CHECK(P::Get(guid, reopened) == P::Found::Yes && reopened == received);
    CHECK(I::Deserialize(reopened, after) && after.record == before.record);
    CHECK(I::Serialize(before) == I::Serialize(after));
    std::printf("Replay passed, record=%zu bytes\n", before.record.size());
}

int main(int argc, char** argv) {
    CHECK(argc == 2 || (argc == 3 && std::string(argv[1]) == "replay"));
    root = fs::current_path() / ("save-test-" + std::to_string(GetCurrentProcessId()) + "-" +
                                 std::to_string(GetTickCount64()));
    CHECK(fs::create_directory(root));
    try {
        std::string mode = argv[1];
        if (mode == "replay" && argc == 3) replay(argv[2]);
        else if (mode == "inventory-selftest") CHECK(I::RunSelftest());
        else if (mode == "backup" || mode == "partial" || mode == "named-slot")
            backup(mode == "partial", mode == "named-slot");
        else if (mode.starts_with("join-")) joinSpawn(mode);
        else if (mode.starts_with("travel-")) travelRecovery(mode);
        else profile(mode);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL %s: %s\n", argv[1], e.what());
        return 1;
    }
    fs::remove_all(root);
    return 0;
}
