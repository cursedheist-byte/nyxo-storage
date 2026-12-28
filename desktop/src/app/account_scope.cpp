#include "nyxo/app/account_scope.h"

#include <fstream>
#include <system_error>

#include "nyxo/security/keystore.h"

namespace nyxo::app {
namespace {

constexpr const char* kPrimaryFile = "account.id";
constexpr const char* kActiveFile = "active_account";

std::uint64_t readIdFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return 0;
    std::string text;
    std::getline(in, text);
    while (!text.empty() && (text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) {
        text.pop_back();
    }
    if (text.empty()) return 0;
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return 0;
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10) return 0;
        value = value * 10 + digit;
    }
    return value;
}

bool writeIdFile(const std::filesystem::path& path, std::uint64_t id, std::string* error) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        if (error) *error = "cannot create account state directory: " + ec.message();
        return false;
    }
    const auto tmp = std::filesystem::path(path.string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            if (error) *error = "cannot write account state file";
            return false;
        }
        out << id << "\n";
        out.flush();
        if (!out) {
            if (error) *error = "cannot write account state file";
            return false;
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        if (error) *error = "cannot finalize account state file: " + ec.message();
        return false;
    }
    return true;
}

bool directoryHasEntries(const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return false;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        return true;
    }
    return false;
}

}  // namespace

AccountPaths legacyPaths(const std::filesystem::path& root) {
    AccountPaths p;
    p.root = root;
    p.accountRoot = root;
    p.keyFile = root / "keys" / "master.key";
    p.dbFile = root / "meta" / "nyxo.db";
    p.stagingDir = root / "staging";
    p.accountId = 0;
    p.legacy = true;
    return p;
}

std::uint64_t primaryAccountId(const std::filesystem::path& root) {
    return readIdFile(root / kPrimaryFile);
}

bool bindPrimaryAccount(const std::filesystem::path& root, std::uint64_t accountId,
                        std::string* error) {
    if (accountId == 0) return true;
    const std::uint64_t existing = primaryAccountId(root);
    if (existing != 0) {
        if (existing == accountId) return true;
        if (error) *error = "this device is already bound to a different primary Telegram account";
        return false;
    }
    return writeIdFile(root / kPrimaryFile, accountId, error);
}

std::uint64_t activeAccountId(const std::filesystem::path& root) {
    return readIdFile(root / kActiveFile);
}

bool setActiveAccount(const std::filesystem::path& root, std::uint64_t accountId,
                      std::string* error) {
    if (accountId == 0) return true;
    if (activeAccountId(root) == accountId) return true;
    return writeIdFile(root / kActiveFile, accountId, error);
}

AccountPaths pathsForAccount(const std::filesystem::path& root, std::uint64_t accountId) {
    const std::uint64_t primary = primaryAccountId(root);
    if (accountId == 0 || primary == 0 || accountId == primary) return legacyPaths(root);
    AccountPaths p;
    p.root = root;
    p.accountRoot = root / "accounts" / std::to_string(accountId);
    p.keyFile = p.accountRoot / "keys" / "master.key";
    p.dbFile = p.accountRoot / "meta" / "nyxo.db";
    p.stagingDir = p.accountRoot / "staging";
    p.accountId = accountId;
    p.legacy = false;
    return p;
}

AccountPaths offlineScopePaths(const std::filesystem::path& root) {
    const std::uint64_t active = activeAccountId(root);
    if (active == 0) return legacyPaths(root);
    std::uint64_t primary = primaryAccountId(root);
    if (primary == 0) {
        // State written by an earlier build or a partially completed first
        // login: treat the active account as the owner of the legacy data.
        std::string ignored;
        bindPrimaryAccount(root, active, &ignored);
        primary = primaryAccountId(root);
    }
    return pathsForAccount(root, active);
}

bool loadOrCreateTdlibKey(const std::filesystem::path& root, security::MasterKey& keyOut,
                          std::string* error) {
    keyOut.wipe();
    const auto keyFile = root / "keys" / "tdlib.key";
    std::error_code ec;
    if (std::filesystem::exists(keyFile, ec)) {
        return security::loadKeyFile(keyFile, keyOut, error);
    }

    security::MasterKey key;
    const auto legacyKeyFile = root / "keys" / "master.key";
    if (directoryHasEntries(root / "tdlib" / "db") &&
        std::filesystem::exists(legacyKeyFile, ec)) {
        // Upgrade path: the old build derived the TDLib database passphrase
        // from the primary master key. Seed the stable key with that master
        // key so the existing authorized session is not lost.
        security::MasterKey legacy;
        std::string ignored;
        if (security::loadKeyFile(legacyKeyFile, legacy, &ignored)) {
            key = legacy;
            legacy.wipe();
        }
    }
    if (key.isZero()) key = security::MasterKey::generate();

    std::error_code dirEc;
    std::filesystem::create_directories(keyFile.parent_path(), dirEc);
    if (dirEc) {
        key.wipe();
        if (error) *error = "cannot create key directory: " + dirEc.message();
        return false;
    }
    if (!security::saveKeyFile(keyFile, key, error)) {
        key.wipe();
        return false;
    }
    keyOut = key;
    key.wipe();
    return true;
}

}  // namespace nyxo::app
