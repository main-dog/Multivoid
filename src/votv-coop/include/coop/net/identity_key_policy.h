// coop/net/identity_key_policy.h -- pure source-selection policy for durable player identity keys.
//
// Ensures an older key appearing later in the shared mod folder never replaces an account's own
// loaded identity key (RAW-300), and transient read failures never mint over an existing key.

#pragma once

#include <cstdint>

namespace coop::net::identity_key_file {

enum class KeyRead : uint8_t { Loaded, Missing, Denied, Malformed, Unreadable };

enum class KeySource : uint8_t {
    UseAccount,
    UseFolder,
    MintAccount,
    MintFolder,
    Temporary,
};

inline KeySource ChooseKeySource(bool hasAccountPath, KeyRead accountRes, KeyRead folderRes) {
    if (hasAccountPath) {
        if (accountRes == KeyRead::Loaded) return KeySource::UseAccount;
        if (accountRes == KeyRead::Unreadable || accountRes == KeyRead::Denied)
            return KeySource::Temporary;
    }
    switch (folderRes) {
        case KeyRead::Loaded:     return KeySource::UseFolder;
        case KeyRead::Unreadable: return KeySource::Temporary;
        case KeyRead::Denied:     return hasAccountPath ? KeySource::MintAccount : KeySource::Temporary;
        case KeyRead::Malformed:  return KeySource::MintFolder;
        case KeyRead::Missing:
            return (hasAccountPath && accountRes == KeyRead::Malformed)
                       ? KeySource::MintAccount
                       : KeySource::MintFolder;
    }
    return KeySource::Temporary;
}

}  // namespace coop::net::identity_key_file
