// coop/cheats/cheat_policy.h -- pure policy helpers for non-host cheat requests (RAW-036).

#pragma once

#include <string>
#include <string_view>

namespace coop::cheats::policy {

inline bool ContainsAsciiNoCase(std::string_view hay, std::string_view needle) {
    if (needle.empty() || needle.size() > hay.size()) return false;
    auto lower = [](unsigned char c) -> unsigned char {
        return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
    };
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool match = true;
        for (size_t k = 0; k < needle.size(); ++k) {
            if (lower(static_cast<unsigned char>(hay[i + k])) !=
                lower(static_cast<unsigned char>(needle[k]))) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

inline bool IsExplosiveItemName(std::string_view name) {
    static constexpr std::string_view kBlocked[] = {
        "c4",       "bomb",    "gascan",   "propane", "grenade", "pipebomb",
        "landmine", "dynamite","tnt",      "molotov", "rocket",  "firework",
        "explos",   "mine_",   "_mine",    "barrel_exp",         "fuelcan",
    };
    for (std::string_view tok : kBlocked) {
        if (ContainsAsciiNoCase(name, tok)) return true;
    }
    return false;
}

inline int SpawnTokenCost(int count, int maxCount) {
    if (maxCount < 1) return 1;
    if (count < 1) return 1;
    if (count > maxCount) return maxCount;
    return count;
}

}  // namespace coop::cheats::policy
