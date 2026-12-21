#include "nyxo/security/keystore.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincrypt.h>

#include "nyxo/security/hash.h"
#include "nyxo/security/keystore.h"

#include <array>
#include <cstring>
#include <fstream>
#include <format>
#include <vector>

namespace nyxo::security {
namespace {

constexpr char kKeyMagic[] = "NYXOKEY1";      // 8 bytes
constexpr char kRecoveryMagic[] = "NYXOREC1"; // 8 bytes
constexpr std::size_t kKeyMagicSize = 8;
constexpr std::size_t kRecoveryMagicSize = 8;
constexpr std::size_t kSaltSize = 16;
// Bound on what we are willing to read from a key/recovery file.
constexpr std::size_t kMaxKeyFileSize = 64 * 1024;

constexpr char kDpapiEntropy[] = "NYXO-STORAGE-KEYFILE-V1";

bool setError(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

std::string win32Error(const char* what, DWORD code) {
    return std::format("{} failed (Win32 error {})", what, code);
}

bool readFileBytes(const std::filesystem::path& path, std::string& out, std::string* error) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return setError(error, "cannot stat file: " + ec.message());
    if (size > kMaxKeyFileSize) return setError(error, "key file is unexpectedly large");
    std::ifstream in(path, std::ios::binary);
    if (!in) return setError(error, "cannot open key file");
    out.resize(static_cast<std::size_t>(size));
    if (size > 0) in.read(out.data(), static_cast<std::streamsize>(size));
    if (!in && size > 0) return setError(error, "cannot read key file");
    return true;
}

// Writes `data` to a temporary sibling and renames it over `path`, so a crash
// cannot leave a half-written key file. The file is created with the default
// per-user ACL of the directory.
bool writeFileAtomic(const std::filesystem::path& path, std::string_view data, std::string* error) {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return setError(error, "cannot create key directory: " + ec.message());

    const auto tmp = std::filesystem::path(path.string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return setError(error, "cannot create key file");
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        out.flush();
        if (!out) return setError(error, "cannot write key file");
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return setError(error, "cannot finalize key file: " + ec.message());
    }
    return true;
}

void wipeString(std::string& s) {
    if (!s.empty()) SecureZeroMemory(s.data(), s.size());
    s.clear();
}

void writeU32(std::string& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((v >> (i * 8)) & 0xff));
}

std::uint32_t readU32(const char* p) {
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(static_cast<unsigned char>(p[i])) << (i * 8);
    return v;
}

}  // namespace

// ---------------------------------------------------------------------------
// DPAPI
// ---------------------------------------------------------------------------
bool dpapiProtectBytes(std::string_view plaintext, std::string& protectedBytes, std::string* error) {
    protectedBytes.clear();
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plaintext.data()));
    in.cbData = static_cast<DWORD>(plaintext.size());
    DATA_BLOB entropy{};
    entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(kDpapiEntropy));
    entropy.cbData = static_cast<DWORD>(sizeof(kDpapiEntropy) - 1);
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"NYXO STORAGE master key", &entropy, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return setError(error, win32Error("CryptProtectData", GetLastError()));
    }
    protectedBytes.assign(reinterpret_cast<const char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return true;
}

bool dpapiUnprotectBytes(std::string_view protectedBytes, std::string& plaintext, std::string* error) {
    plaintext.clear();
    if (protectedBytes.empty()) return setError(error, "DPAPI blob is empty");
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(protectedBytes.data()));
    in.cbData = static_cast<DWORD>(protectedBytes.size());
    DATA_BLOB entropy{};
    entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(kDpapiEntropy));
    entropy.cbData = static_cast<DWORD>(sizeof(kDpapiEntropy) - 1);
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                            &out)) {
        return setError(error, win32Error("CryptUnprotectData", GetLastError()));
    }
    plaintext.assign(reinterpret_cast<const char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return true;
}

// ---------------------------------------------------------------------------
// TDLib database passphrase
// ---------------------------------------------------------------------------
std::string deriveTdlibDatabaseKey(const MasterKey& key) {
    // SHA-256("NYXO-TDLIB-DB-V1|" || master key hex), hex encoded.
    const std::string material = "NYXO-TDLIB-DB-V1|" + key.toHex();
    return nyxo::security::sha256Hex(material);
}

// ---------------------------------------------------------------------------
// key file
// ---------------------------------------------------------------------------
bool saveKeyFile(const std::filesystem::path& path, const MasterKey& key, std::string* error) {
    if (key.isZero()) return setError(error, "refusing to save an all-zero master key");
    std::string raw(reinterpret_cast<const char*>(key.bytes.data()), key.bytes.size());
    std::string protectedBlob;
    const bool ok = dpapiProtectBytes(raw, protectedBlob, error);
    SecureZeroMemory(raw.data(), raw.size());
    raw.clear();
    if (!ok) return false;
    std::string file;
    file.reserve(kKeyMagicSize + protectedBlob.size());
    file.append(kKeyMagic, kKeyMagicSize);
    file.append(protectedBlob);
    return writeFileAtomic(path, file, error);
}

bool loadKeyFile(const std::filesystem::path& path, MasterKey& key, std::string* error) {
    key.wipe();
    std::string file;
    if (!readFileBytes(path, file, error)) return false;
    if (file.size() < kKeyMagicSize + 16 || std::memcmp(file.data(), kKeyMagic, kKeyMagicSize) != 0) {
        wipeString(file);
        return setError(error, "not a NYXO key file (bad magic or truncated)");
    }
    std::string raw;
    const bool ok = dpapiUnprotectBytes(std::string_view(file).substr(kKeyMagicSize), raw, error);
    wipeString(file);
    if (!ok) return false;
    if (raw.size() != MasterKey::kSize) {
        wipeString(raw);
        return setError(error, "unprotected key has the wrong length");
    }
    std::memcpy(key.bytes.data(), raw.data(), MasterKey::kSize);
    wipeString(raw);
    return true;
}

bool loadOrCreateMasterKey(const std::filesystem::path& keyFilePath, MasterKey& key, bool* created,
                           std::string* error) {
    if (created) *created = false;
    std::error_code ec;
    if (std::filesystem::exists(keyFilePath, ec)) {
        return loadKeyFile(keyFilePath, key, error);
    }
    MasterKey fresh = MasterKey::generate();
    if (!saveKeyFile(keyFilePath, fresh, error)) {
        fresh.wipe();
        return false;
    }
    key = fresh;
    fresh.wipe();
    if (created) *created = true;
    return true;
}

// ---------------------------------------------------------------------------
// passphrase recovery file
// ---------------------------------------------------------------------------
bool saveRecoveryFile(const std::filesystem::path& path, const MasterKey& key,
                      std::string_view passphrase, std::string* error) {
    return saveRecoveryFile(path, key, passphrase, kDefaultRecoveryIterations, error);
}

bool saveRecoveryFile(const std::filesystem::path& path, const MasterKey& key,
                      std::string_view passphrase, std::uint32_t iterations, std::string* error) {
    if (key.isZero()) return setError(error, "refusing to wrap an all-zero master key");
    if (passphrase.empty()) return setError(error, "recovery passphrase must not be empty");
    if (iterations == 0) return setError(error, "iteration count must be positive");

    std::array<std::uint8_t, kSaltSize> salt{};
    std::array<std::uint8_t, kGcmNonceSize> nonce{};
    if (!randomBytes(salt, error) || !randomBytes(nonce, error)) return false;

    std::vector<std::uint8_t> wrappingKey;
    if (!pbkdf2HmacSha256(passphrase, salt, iterations, MasterKey::kSize, wrappingKey, error)) {
        return false;
    }
    MasterKey wrapKey;
    std::memcpy(wrapKey.bytes.data(), wrappingKey.data(), MasterKey::kSize);
    SecureZeroMemory(wrappingKey.data(), wrappingKey.size());

    // The header (magic + iterations + salt) is authenticated as AAD.
    std::string header(kRecoveryMagic, kRecoveryMagicSize);
    writeU32(header, iterations);
    header.append(reinterpret_cast<const char*>(salt.data()), salt.size());

    std::vector<std::byte> sealed;
    const auto aad = std::as_bytes(std::span(header.data(), header.size()));
    const auto plain = std::as_bytes(std::span(key.bytes.data(), key.bytes.size()));
    const bool ok = aesGcmSeal(wrapKey, nonce, aad, plain, sealed, error);
    wrapKey.wipe();
    if (!ok) return false;

    std::string file = header;
    file.append(reinterpret_cast<const char*>(nonce.data()), nonce.size());
    file.append(reinterpret_cast<const char*>(sealed.data()), sealed.size());
    return writeFileAtomic(path, file, error);
}

bool loadRecoveryFile(const std::filesystem::path& path, std::string_view passphrase, MasterKey& key,
                      std::string* error) {
    key.wipe();
    if (passphrase.empty()) return setError(error, "recovery passphrase must not be empty");
    std::string file;
    if (!readFileBytes(path, file, error)) return false;

    // 8 magic + 4 iterations + 16 salt + 12 nonce + 32 ciphertext + 16 tag
    constexpr std::size_t kHeaderSize = kKeyMagicSize + 4 + kSaltSize;
    constexpr std::size_t kMinSize = kHeaderSize + kGcmNonceSize + MasterKey::kSize + kGcmTagSize;
    if (file.size() != kMinSize || std::memcmp(file.data(), kRecoveryMagic, kRecoveryMagicSize) != 0) {
        wipeString(file);
        return setError(error, "not a NYXO recovery file (bad magic or size)");
    }
    const std::uint32_t iterations = readU32(file.data() + kKeyMagicSize);
    if (iterations == 0) {
        wipeString(file);
        return setError(error, "recovery file has an invalid iteration count");
    }
    const auto salt = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(file.data() + 12), kSaltSize);
    const auto nonce = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(file.data() + kHeaderSize), kGcmNonceSize);
    const auto sealedWithTag = std::as_bytes(std::span(file.data() + kHeaderSize + kGcmNonceSize,
                                                       MasterKey::kSize + kGcmTagSize));

    std::vector<std::uint8_t> wrappingKey;
    if (!pbkdf2HmacSha256(passphrase, salt, iterations, MasterKey::kSize, wrappingKey, error)) {
        wipeString(file);
        return false;
    }
    MasterKey wrapKey;
    std::memcpy(wrapKey.bytes.data(), wrappingKey.data(), MasterKey::kSize);
    SecureZeroMemory(wrappingKey.data(), wrappingKey.size());

    const auto aad = std::as_bytes(std::span(file.data(), kHeaderSize));
    std::vector<std::byte> plain;
    const bool ok = aesGcmOpen(wrapKey, nonce, aad, sealedWithTag, plain, error);
    wrapKey.wipe();
    wipeString(file);
    if (!ok) return false;
    if (plain.size() != MasterKey::kSize) {
        SecureZeroMemory(plain.data(), plain.size());
        return setError(error, "recovered key has the wrong length");
    }
    std::memcpy(key.bytes.data(), plain.data(), MasterKey::kSize);
    SecureZeroMemory(plain.data(), plain.size());
    return true;
}

}  // namespace nyxo::security
