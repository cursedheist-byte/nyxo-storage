#pragma once
// Encrypted, Telegram-backed index vault.
//
// The storage engine uploads each sealed block to Telegram, while the mapping
// from path names to nodes/segments/chunks lives only in the local SQLite
// metadata store. This module makes that index portable between devices of the
// same platform type (Android<->Android, Windows<->Windows) without exposing
// anything readable to Telegram:
//
//   * The snapshot of synced nodes, segments and chunks is JSON, sealed with
//     AES-256-GCM under the account's existing storage master key. It is never
//     written to disk in plaintext by this module.
//   * To make the master key recoverable on a fresh device, the archive also
//     carries the master key wrapped with AES-256-GCM under a key derived from
//     the user's vault passphrase (PBKDF2-HMAC-SHA256, 300000 iterations by
//     default). The passphrase is never stored anywhere.
//   * The archive is uploaded to Saved Messages with a caption that contains
//     only a non-secret search tag, the Telegram account id and the byte size.
//     Old snapshots are removed after a new one is confirmed, so changing the
//     passphrase does not leave an older copy behind.
//
// A same-device logout/login keeps working from the local Keystore/DPAPI key
// and local metadata without needing the passphrase; the vault is what makes a
// fresh install or second device restore the same files.
//
// Archive layout (all integers little-endian):
//   [0..8)    magic "NYXOVLT1"
//   [8..16)   account id (uint64)
//   [16..20)  PBKDF2 iterations (uint32)
//   [20..36)  PBKDF2 salt (16)
//   [36..48)  wrap nonce (12)
//   [48..96)  wrapped master key (32 bytes + 16-byte GCM tag)
//   [96..108) snapshot nonce (12)
//   [108..)   snapshot ciphertext + 16-byte GCM tag
// The first 36 bytes are AAD for the wrapped key; the first 96 bytes are AAD
// for the snapshot, binding the snapshot to the exact wrapped key and account.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nyxo/metadata/store.h"
#include "nyxo/security/crypto.h"
#include "nyxo/telegram/backend.h"

namespace nyxo::vault {

// First word of every vault caption. Searchable in Telegram and carries no
// user data.
inline constexpr std::string_view kCaptionPrefix = "NYXOVAULT1";
inline constexpr std::uint32_t kDefaultIterations = 300000;
// Upper bound when reading an archive: rejects a hostile/corrupt iteration
// count before spending minutes in PBKDF2.
inline constexpr std::uint32_t kMaxIterations = 5000000;
inline constexpr std::size_t kMaxArchiveBytes = 256ull * 1024 * 1024;
inline constexpr std::uint32_t kSnapshotVersion = 1;

struct ArchiveInfo {
    std::uint64_t accountId = 0;
    std::uint32_t iterations = 0;
    std::size_t snapshotBytes = 0;
};

// Serializes the synced part of the metadata store (directories, Synced files,
// their Confirmed segments and chunks) into the snapshot JSON document.
// Unconfirmed staging files and local staging paths are deliberately omitted:
// they have no remote copy yet and must not overwrite confirmed state on
// another device.
bool buildSnapshotJson(const metadata::MetadataStore& store, std::uint64_t accountId,
                       std::string& out, std::string* error);

// Builds a complete encrypted archive from snapshot JSON, master key, account
// id and passphrase.
bool sealArchive(std::string_view snapshotJson, const security::MasterKey& key,
                 std::uint64_t accountId, std::string_view passphrase,
                 std::vector<std::byte>& archive, std::string* error,
                 std::uint32_t iterations = kDefaultIterations);

// Opens an archive: unwraps the master key with the passphrase, then decrypts
// the snapshot with that key. Returns false on a wrong passphrase, a modified
// archive, a wrong account id or malformed input; keyOut is wiped on failure.
bool openArchive(std::span<const std::byte> archive, std::string_view passphrase,
                 std::uint64_t expectedAccountId, security::MasterKey& keyOut,
                 std::string& snapshotJson, ArchiveInfo* info, std::string* error);

// Restores/merges a snapshot into the metadata store inside one transaction.
// * Missing nodes are inserted, preserving their original ids when they are
//   free so segment ids keep matching the snapshot.
// * If a node with the same name already exists locally, the local copy wins
//   for files whose content differs (the backup copy is never silently used to
//   overwrite newer local work; a warning is recorded instead). Directories
//   merge by name.
// * Only confirmed remote segments are restored, with no local staging path.
bool restoreSnapshotJson(metadata::MetadataStore& store, std::string_view snapshotJson,
                         std::uint64_t expectedAccountId, std::size_t* nodesRestored,
                         bool* hadLocalNodes, std::vector<std::string>* warnings,
                         std::string* error);

struct VaultBackupResult {
    bool ok = false;
    std::int64_t chatId = 0;
    std::int64_t messageId = 0;
    std::size_t nodes = 0;
    std::size_t deletedOld = 0;
    std::string caption;
    std::string error;
    std::vector<std::string> warnings;
};

// Builds, encrypts and uploads the current vault snapshot, then best-effort
// removes older vault snapshots for the same account. workDir only ever holds
// the already-encrypted archive temporarily; it is deleted before returning.
VaultBackupResult backupToTelegram(telegram::TelegramBackend& backend,
                                   metadata::MetadataStore& store,
                                   const security::MasterKey& key, std::uint64_t accountId,
                                   std::string_view passphrase,
                                   const std::filesystem::path& workDir);

struct VaultDownloadResult {
    bool found = false;
    bool ok = false;
    std::int64_t chatId = 0;
    std::int64_t messageId = 0;
    std::string caption;
    std::vector<std::byte> archive;
    std::string error;
};

// Finds the newest vault document belonging to accountId in Saved Messages and
// downloads it. found=false means no backup exists; found=true && ok=false
// means a backup exists but could not be downloaded.
VaultDownloadResult downloadLatestVault(telegram::TelegramBackend& backend,
                                        std::uint64_t accountId);

struct VaultRestoreResult {
    bool found = false;
    bool ok = false;
    security::MasterKey key{};
    std::string snapshotJson;
    std::size_t nodesRestored = 0;
    bool hadLocalNodes = false;
    std::string error;
    std::vector<std::string> warnings;
};

// Downloads the newest vault, unwraps the master key with passphrase and
// decrypts the snapshot. Does not touch the metadata store: the caller should
// persist/adopt result.key first and then call restoreSnapshotJson with
// result.snapshotJson (or use restoreLatestVault below).
VaultRestoreResult openLatestVault(telegram::TelegramBackend& backend,
                                   std::uint64_t accountId, std::string_view passphrase);

// Convenience wrapper: openLatestVault + restoreSnapshotJson. keyOut receives
// the unwrapped master key only when the whole restore succeeded.
VaultRestoreResult restoreLatestVault(telegram::TelegramBackend& backend,
                                      metadata::MetadataStore& store,
                                      std::uint64_t accountId, std::string_view passphrase);

}  // namespace nyxo::vault
