#pragma once
// Per-Telegram-account local data scopes for the desktop app and CLI.
//
// A device has one "primary" Telegram account whose data lives in the legacy
// locations (keys/master.key, meta/nyxo.db, staging) so upgrades keep working
// without migration. Any other account that signs in on the same device gets
// its own subdirectory under accounts/<userId>, with a separate DPAPI key,
// metadata database and staging directory. That way signing out of one account
// and into another never exposes the first account's file names or remote
// references, and the vault restore of one account can replace only its own
// master key.
//
// The TDLib session database stays in tdlib/ and is encrypted with a separate
// device key (keys/tdlib.key) that does not change when a vault restore adopts
// a different account master key.

#include <cstdint>
#include <filesystem>
#include <string>

#include "nyxo/security/crypto.h"

namespace nyxo::app {

struct AccountPaths {
    std::filesystem::path root;        // device data root (contains tdlib/)
    std::filesystem::path accountRoot; // legacy root or accounts/<userId>
    std::filesystem::path keyFile;
    std::filesystem::path dbFile;
    std::filesystem::path stagingDir;
    std::uint64_t accountId = 0;
    bool legacy = true;
};

// Legacy (primary account) locations under root.
AccountPaths legacyPaths(const std::filesystem::path& root);

// Account id bound to the legacy locations, or 0 when not bound yet.
std::uint64_t primaryAccountId(const std::filesystem::path& root);
bool bindPrimaryAccount(const std::filesystem::path& root, std::uint64_t accountId,
                        std::string* error);

// Last account that completed Telegram authorization on this device.
std::uint64_t activeAccountId(const std::filesystem::path& root);
bool setActiveAccount(const std::filesystem::path& root, std::uint64_t accountId,
                      std::string* error);

// Locations for a specific account. accountId == 0, an unbound primary or the
// primary account itself resolve to the legacy locations.
AccountPaths pathsForAccount(const std::filesystem::path& root, std::uint64_t accountId);

// Locations to open before Telegram reports the current account (offline
// commands, startup). Uses the last active account; when only the active
// marker exists, binds it as primary so the legacy data keeps its owner.
AccountPaths offlineScopePaths(const std::filesystem::path& root);

// Loads (or creates) the DPAPI-protected key that encrypts the TDLib session
// database. On upgrade from a build that derived the database key from the
// primary master key, the new file is seeded with that master key so the
// existing TDLib session keeps opening; a fresh install generates a random
// key independent of the account master key.
bool loadOrCreateTdlibKey(const std::filesystem::path& root, security::MasterKey& keyOut,
                          std::string* error);

}  // namespace nyxo::app
