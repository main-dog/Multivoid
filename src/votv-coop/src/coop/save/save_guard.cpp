// coop/save/save_guard.cpp -- see coop/save/save_guard.h.

#include "coop/save/save_guard.h"

#include "ue_wrap/core/log.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace coop::save_guard {

fs::path SaveGamesDir() {
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = ::GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return fs::path(buf) / L"VotV" / L"Saved" / L"SaveGames";
}

namespace {

// Once-per-process latch: a process hosts at most one coop session in practice;
// if it ever re-hosts, the pre-session snapshot from the first host start is the
// meaningful one (taken before ANY coop state existed).
std::atomic<bool> g_done{false};

// Bound disk use: keep only the newest N timestamped backups.
constexpr int kKeepBackups = 3;

std::wstring TimestampNow() {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    wchar_t buf[32];
    swprintf(buf, 32, L"%04u%02u%02u_%02u%02u%02u",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

// Keep only the newest kKeepBackups complete dirs and 1 _partial dir under coop_backup\.
// Partial backups never push complete backups out (#446).
void PruneOld(const fs::path& backupRoot) {
    constexpr wchar_t kPartialSuffix[] = L"_partial";
    constexpr size_t kKeepPartial = 1;
    std::error_code ec;
    std::vector<fs::path> complete, partial;
    for (auto it = fs::directory_iterator(backupRoot, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        const std::wstring name = it->path().filename().wstring();
        const bool isPartial = name.size() >= 8 && name.compare(name.size() - 8, 8, kPartialSuffix) == 0;
        // Only our timestamped directories participate in rotation.
        const auto stamp = name.substr(0, name.size() - (isPartial ? 8 : 0));
        if (stamp.size() != 15 || stamp[8] != L'_' ||
            stamp.find_first_not_of(L"0123456789") != 8 ||
            stamp.find_first_not_of(L"0123456789", 9) != std::wstring::npos) continue;
        if (GetFileAttributesW(it->path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (isPartial) partial.push_back(it->path());
        else complete.push_back(it->path());
    }
    auto pruneVec = [](std::vector<fs::path>& v, size_t keep) {
        if (v.size() <= keep) return;
        std::sort(v.begin(), v.end());
        const size_t toRemove = v.size() - keep;
        for (size_t i = 0; i < toRemove; ++i) {
            std::error_code rec;
            fs::remove_all(v[i], rec);
        }
    };
    pruneVec(complete, static_cast<size_t>(kKeepBackups));
    pruneVec(partial, kKeepPartial);
}

}  // namespace

void BackupSaveOnSessionStart() {
    bool expected = false;
    if (!g_done.compare_exchange_strong(expected, true)) return;  // once per process

    const fs::path src = SaveGamesDir();
    if (src.empty()) {
        UE_LOGW("save_guard: LOCALAPPDATA unresolved -- skipping pre-session save backup");
        return;
    }
    std::error_code ec;
    if (!fs::exists(src, ec) || !fs::is_directory(src, ec)) {
        UE_LOGW("save_guard: SaveGames dir '%ls' not found -- skipping backup "
                "(new game / no save yet?)", src.c_str());
        return;
    }

    const fs::path backupRoot = src / L"coop_backup";
    const std::wstring stamp = TimestampNow();
    const fs::path partialDst = backupRoot / (stamp + L"_partial");
    const fs::path finalDst = backupRoot / stamp;
    // Never promote a pre-existing partial snapshot with stale files.
    if (!fs::create_directories(partialDst, ec)) {
        UE_LOGW("save_guard: cannot create backup dir '%ls' (%s) -- skipping",
                partialDst.c_str(), ec.message().c_str());
        return;
    }

    // Exclude service data and the backup root. Promote only when
    // every entry succeeded so a failed/full-disk run never displaces complete backups (#446).
    size_t files = 0;
    size_t errors = 0;
    uintmax_t bytes = 0;
    using Tree = fs::recursive_directory_iterator;
    for (auto it = Tree(src, ec); !ec && it != Tree(); it.increment(ec)) {
        const auto& p = it->path();
        const auto leaf = p.filename().wstring();
        if ((it.depth() == 0 && !_wcsicmp(leaf.c_str(), L"coop_backup")) ||
            !_wcsicmp(leaf.c_str(), L"multivoid_identity.key")) {
            it.disable_recursion_pending();
            continue;
        }
        // Never follow a link into another tree or back into this backup.
        const DWORD attrs = GetFileAttributesW(p.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
            it.disable_recursion_pending();
            ++errors;
            UE_LOGW("save_guard: inaccessible or linked entry '%ls' -- backup marked _partial", p.c_str());
            continue;
        }
        std::error_code cec;
        const auto dest = partialDst / p.lexically_relative(src);
        if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
            // Preserve a real slot named Multivoid but omit the legacy identity directory.
            if (it.depth() == 0 && !_wcsicmp(leaf.c_str(), L"multivoid") &&
                !fs::is_regular_file(p / L"main.meta", cec)) {
                it.disable_recursion_pending();
                if (!cec || cec == std::errc::no_such_file_or_directory) continue;
            } else if (!fs::create_directory(dest, cec)) {
                it.disable_recursion_pending();
                if (!cec) cec = std::make_error_code(std::errc::file_exists);
            }
        } else {
            const uintmax_t sz = fs::file_size(p, cec);
            if (!cec && fs::copy_file(p, dest, cec)) { ++files; bytes += sz; }
        }
        if (cec) {
            ++errors;
            UE_LOGW("save_guard: copy of '%ls' failed (%s) -- backup marked _partial",
                    p.filename().c_str(), cec.message().c_str());
        }
    }

    if (ec) {
        ++errors;
        UE_LOGW("save_guard: enumeration failed (%s) -- backup marked _partial", ec.message().c_str());
    }
    fs::path landed = partialDst;
    if (errors == 0 && !ec) {
        std::error_code rec;
        fs::rename(partialDst, finalDst, rec);
        if (!rec) landed = finalDst;
        else UE_LOGW("save_guard: rename '%ls' -> '%ls' failed (%s) -- left as _partial",
                     partialDst.c_str(), finalDst.c_str(), rec.message().c_str());
    }

    UE_LOGI("save_guard: pre-session save backup -> '%ls' (%zu file(s), %.1f MB, %zu error(s))",
            landed.c_str(), files, static_cast<double>(bytes) / (1024.0 * 1024.0), errors);
    PruneOld(backupRoot);
}

}  // namespace coop::save_guard
