#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "nyxo/security/crypto.h"

namespace nyxo::security {

// Master-key storage for NYXO STORAGE.
//
//  * Local key file: the 32-byte master key protected with Windows DPAPI
//    (current user scope). Only the same Windows user on this machine can
//    unprotect it. File layout: magic "NYXOKEY1" + DPAPI blob.
//  * Recovery file: the master key wrapped with AES-256-GCM under a key derived
//    from a user passphrase via PBKDF2-HMAC-SHA256. Lets the owner restore
//    access if the Windows profile / DPAPI blob is lost, or migrate machines.
//    File layout: magic "NYXOREC1" + iterations(u32 LE) + salt(16) + nonce(12)
//    + ciphertext(32) + tag(16).
//
// Neither file contains the raw key. The passphrase is never stored.

inline constexpr std::uint32_t kDefaultRecoveryIterations = 300000;

// DPAPI protect/unprotect (current-user scope, fixed application entropy).
bool dpapiProtectBytes(std::string_view plaintext, std::string& protectedBytes, std::string* error);
bool dpapiUnprotectBytes(std::string_view protectedBytes, std::string& plaintext, std::string* error);

// Derives the TDLib session-database passphrase from the master key. Distinct
// domain prefix so the database key is not the raw file-encryption key.
std::string deriveTdlibDatabaseKey(const MasterKey& key);

// Saves/loads the DPAPI-protected key file. saveKeyFile writes atomically
// (temp file + rename) and restricts the file to the current user.
bool saveKeyFile(const std::filesystem::path& path, const MasterKey& key, std::string* error);
bool loadKeyFile(const std::filesystem::path& path, MasterKey& key, std::string* error);

// Loads the key file if present; otherwise generates a fresh random key, saves
// it and returns it. created is set when a new key was generated.
bool loadOrCreateMasterKey(const std::filesystem::path& keyFilePath, MasterKey& key, bool* created,
                           std::string* error);

// Passphrase-wrapped recovery file.
bool saveRecoveryFile(const std::filesystem::path& path, const MasterKey& key,
                      std::string_view passphrase, std::string* error);
bool loadRecoveryFile(const std::filesystem::path& path, std::string_view passphrase, MasterKey& key,
                      std::string* error);
// Same with an explicit PBKDF2 iteration count (tests, or a future stronger default).
bool saveRecoveryFile(const std::filesystem::path& path, const MasterKey& key,
                      std::string_view passphrase, std::uint32_t iterations, std::string* error);

}  // namespace nyxo::security
