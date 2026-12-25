#include "coop/player/player_profile_store.h"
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

namespace fs = std::filesystem;
namespace P = coop::player_profile_store;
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
bool coop::player_handshake::IsValidGuid(const std::string& s) { return s == guid; }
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
static void put(uint8_t value) {
    CHECK(P::Put(guid, {value}, "Tester"));
    P::MarkWorldGathered();
    CHECK(P::CutToDisk(slot) == 1);
}
static void profile(std::string mode) {
    std::vector<uint8_t> blob;
    auto file = root / "coop_players" / slot / (guid + ".json");
    auto bak = fs::path(file).concat(L".bak");
    if (mode == "reuse") {
        CHECK(P::PrepareNewSlot(slot));
        put(12);
        CHECK(!P::PrepareNewSlot(L"../other"));
        CHECK(P::PrepareNewSlot(slot));
        ++serial;
        CHECK(P::Get(guid, blob) == P::Found::Absent);
        CHECK(fs::exists(root / "coop_players_recovery" / slot));
        put(7);
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob[0] == 7);
        return;
    }
    if (mode == "recovery") {
        put(8);
        put(9);
        write(file, "broken");
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob[0] == 8);
        put(10);
        write(file, "broken again");
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob[0] == 8);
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
            CHECK(!P::Put(guid, {4}, "Tester"));
            CHECK(!P::AnythingPending());
        }
        P::Quarantine(guid);
        CHECK(!fs::exists(file) && !fs::exists(bak));
        put(42);
        ++serial;
        CHECK(P::Get(guid, blob) == P::Found::Yes && blob == std::vector<uint8_t>{42});
    }
    int primaries = 0, backups = 0;
    for (auto& e : fs::directory_iterator(file.parent_path())) {
        if (e.path().wstring().find(L".unread-") == std::wstring::npos) continue;
        if (read(e.path()) == "broken") ++primaries;
        if (read(e.path()) == "old") ++backups;
    }
    CHECK(primaries == runs && backups == runs);
}
int main(int argc, char** argv) {
    CHECK(argc == 2);
    root = fs::current_path() / ("save-test-" + std::to_string(GetCurrentProcessId()) + "-" +
                                 std::to_string(GetTickCount64()));
    CHECK(fs::create_directory(root));
    try {
        std::string mode = argv[1];
        if (mode == "backup" || mode == "partial" || mode == "named-slot")
            backup(mode == "partial", mode == "named-slot");
        else profile(mode);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL %s: %s\n", argv[1], e.what());
        return 1;
    }
    fs::remove_all(root);
    return 0;
}
