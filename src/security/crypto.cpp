#include "nyxo/security/crypto.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>

#include "nyxo/security/hash.h"

#include <cstring>
#include <format>
#include <stdexcept>

namespace nyxo::security {
namespace {

bool setError(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

std::string hexError(const char* what, NTSTATUS status) {
    return std::format("{} failed (NTSTATUS 0x{:08x})", what, static_cast<unsigned long>(status));
}

// Owns the CNG AES provider handle and closes it on scope exit.
class AesProvider {
public:
    ~AesProvider() {
        if (key_ != nullptr) BCryptDestroyKey(static_cast<BCRYPT_KEY_HANDLE>(key_));
        if (alg_ != nullptr) BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(alg_), 0);
    }
    AesProvider() = default;
    AesProvider(const AesProvider&) = delete;
    AesProvider& operator=(const AesProvider&) = delete;

    bool init(const MasterKey& key, std::string* error) {
        BCRYPT_ALG_HANDLE alg = nullptr;
        NTSTATUS st = BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0);
        if (st < 0) return setError(error, hexError("BCryptOpenAlgorithmProvider(AES)", st));
        alg_ = alg;

        st = BCryptSetProperty(alg, BCRYPT_CHAINING_MODE,
                               reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                               sizeof(BCRYPT_CHAIN_MODE_GCM), 0);
        if (st < 0) return setError(error, hexError("BCryptSetProperty(GCM)", st));

        DWORD objectLength = 0;
        DWORD produced = 0;
        st = BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objectLength),
                               sizeof(objectLength), &produced, 0);
        if (st < 0) return setError(error, hexError("BCryptGetProperty(OBJECT_LENGTH)", st));
        keyObject_.resize(objectLength);

        BCRYPT_KEY_HANDLE keyHandle = nullptr;
        std::uint8_t keyBytes[MasterKey::kSize];
        std::memcpy(keyBytes, key.bytes.data(), sizeof(keyBytes));
        st = BCryptGenerateSymmetricKey(alg, &keyHandle, reinterpret_cast<PUCHAR>(keyObject_.data()),
                                        objectLength, keyBytes, static_cast<ULONG>(sizeof(keyBytes)), 0);
        SecureZeroMemory(keyBytes, sizeof(keyBytes));
        if (st < 0) return setError(error, hexError("BCryptGenerateSymmetricKey", st));
        key_ = keyHandle;
        return true;
    }

    void* key() const { return key_; }

private:
    void* alg_ = nullptr;
    void* key_ = nullptr;
    std::vector<std::uint8_t> keyObject_;
};

BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO makeGcmInfo(const void* nonce, const void* aad,
                                                  std::size_t aadSize, void* tag) {
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = static_cast<PUCHAR>(const_cast<void*>(nonce));
    info.cbNonce = static_cast<ULONG>(kGcmNonceSize);
    info.pbAuthData = aadSize > 0 ? static_cast<PUCHAR>(const_cast<void*>(aad)) : nullptr;
    info.cbAuthData = static_cast<ULONG>(aadSize);
    info.pbTag = static_cast<PUCHAR>(tag);
    info.cbTag = static_cast<ULONG>(kGcmTagSize);
    return info;
}

}  // namespace

// ---------------------------------------------------------------------------
// MasterKey
// ---------------------------------------------------------------------------
MasterKey MasterKey::generate() {
    MasterKey key;
    std::string error;
    if (!randomBytes(key.bytes, &error)) {
        throw std::runtime_error("cannot generate master key: " + error);
    }
    return key;
}

MasterKey MasterKey::fromHex(std::string_view hex, bool* ok) {
    MasterKey key;
    bool valid = hex.size() == kSize * 2;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (valid) {
        for (std::size_t i = 0; i < kSize; ++i) {
            const int hi = nibble(hex[i * 2]);
            const int lo = nibble(hex[i * 2 + 1]);
            if (hi < 0 || lo < 0) {
                valid = false;
                break;
            }
            key.bytes[i] = static_cast<std::uint8_t>((hi << 4) | lo);
        }
    }
    if (!valid) key.bytes.fill(0);
    if (ok) *ok = valid;
    return key;
}

std::string MasterKey::toHex() const {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out(kSize * 2, '0');
    for (std::size_t i = 0; i < kSize; ++i) {
        out[i * 2] = kDigits[bytes[i] >> 4];
        out[i * 2 + 1] = kDigits[bytes[i] & 0x0f];
    }
    return out;
}

bool MasterKey::isZero() const noexcept {
    std::uint8_t acc = 0;
    for (auto b : bytes) acc |= b;
    return acc == 0;
}

void MasterKey::wipe() noexcept {
    SecureZeroMemory(bytes.data(), bytes.size());
}

// ---------------------------------------------------------------------------
// random
// ---------------------------------------------------------------------------
bool randomBytes(std::span<std::uint8_t> out, std::string* error) {
    if (out.empty()) return true;
    const NTSTATUS st = BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()),
                                        BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (st < 0) return setError(error, hexError("BCryptGenRandom", st));
    return true;
}

// ---------------------------------------------------------------------------
// AES-256-GCM
// ---------------------------------------------------------------------------
bool aesGcmSeal(const MasterKey& key, std::span<const std::uint8_t> nonce,
                std::span<const std::byte> aad, std::span<const std::byte> plaintext,
                std::vector<std::byte>& ciphertextWithTag, std::string* error) {
    ciphertextWithTag.clear();
    if (nonce.size() != kGcmNonceSize) return setError(error, "AES-GCM nonce must be 12 bytes");
    if (key.isZero()) return setError(error, "AES-GCM key is zero");

    AesProvider provider;
    if (!provider.init(key, error)) return false;

    std::vector<std::byte> out(plaintext.size() + kGcmTagSize);
    std::array<std::uint8_t, kGcmTagSize> tag{};
    auto info = makeGcmInfo(nonce.data(), aad.data(), aad.size(), tag.data());

    // BCryptEncrypt accepts a null input pointer only when cbInput is zero.
    static const std::byte kDummy{};
    PUCHAR input = plaintext.empty()
                       ? reinterpret_cast<PUCHAR>(const_cast<std::byte*>(&kDummy))
                       : reinterpret_cast<PUCHAR>(const_cast<std::byte*>(plaintext.data()));
    ULONG produced = 0;
    const NTSTATUS st = BCryptEncrypt(static_cast<BCRYPT_KEY_HANDLE>(provider.key()), input,
                                      static_cast<ULONG>(plaintext.size()), &info, nullptr, 0,
                                      reinterpret_cast<PUCHAR>(out.data()),
                                      static_cast<ULONG>(plaintext.size()), &produced, 0);
    if (st < 0) return setError(error, hexError("BCryptEncrypt", st));
    if (produced != plaintext.size()) return setError(error, "BCryptEncrypt produced an unexpected length");
    std::memcpy(out.data() + plaintext.size(), tag.data(), kGcmTagSize);
    ciphertextWithTag = std::move(out);
    return true;
}

bool aesGcmOpen(const MasterKey& key, std::span<const std::uint8_t> nonce,
                std::span<const std::byte> aad, std::span<const std::byte> ciphertextWithTag,
                std::vector<std::byte>& plaintext, std::string* error) {
    plaintext.clear();
    if (nonce.size() != kGcmNonceSize) return setError(error, "AES-GCM nonce must be 12 bytes");
    if (ciphertextWithTag.size() < kGcmTagSize) return setError(error, "ciphertext is shorter than the authentication tag");
    if (key.isZero()) return setError(error, "AES-GCM key is zero");

    const std::size_t ctLength = ciphertextWithTag.size() - kGcmTagSize;
    if (ctLength == 0) {
        // BCryptDecrypt does not verify the GCM tag for zero-length input, so
        // authenticate an empty message by recomputing its tag and comparing
        // in constant time.
        std::vector<std::byte> expected;
        std::string ignore;
        if (!aesGcmSeal(key, nonce, aad, {}, expected, &ignore) ||
            expected.size() != kGcmTagSize ||
            !equalConstantTime(
                std::span<const std::byte>(expected.data(), expected.size()),
                std::span<const std::byte>(ciphertextWithTag.data(), kGcmTagSize))) {
            return setError(error, "AES-256-GCM authentication failed (wrong key or tampered data)");
        }
        plaintext.clear();
        return true;
    }

    AesProvider provider;
    if (!provider.init(key, error)) return false;

    std::array<std::uint8_t, kGcmTagSize> tag{};
    std::memcpy(tag.data(), ciphertextWithTag.data() + ctLength, kGcmTagSize);
    auto info = makeGcmInfo(nonce.data(), aad.data(), aad.size(), tag.data());

    std::vector<std::byte> out(ctLength);
    static const std::byte kDummy{};
    PUCHAR input = ctLength == 0
                       ? reinterpret_cast<PUCHAR>(const_cast<std::byte*>(&kDummy))
                       : reinterpret_cast<PUCHAR>(const_cast<std::byte*>(ciphertextWithTag.data()));
    ULONG produced = 0;
    const NTSTATUS st = BCryptDecrypt(static_cast<BCRYPT_KEY_HANDLE>(provider.key()), input,
                                      static_cast<ULONG>(ctLength), &info, nullptr, 0,
                                      reinterpret_cast<PUCHAR>(out.data()),
                                      static_cast<ULONG>(ctLength), &produced, 0);
    if (st < 0) return setError(error, "AES-256-GCM authentication failed (wrong key or tampered data)");
    if (produced != ctLength) return setError(error, "BCryptDecrypt produced an unexpected length");
    plaintext = std::move(out);
    return true;
}

// ---------------------------------------------------------------------------
// PBKDF2-HMAC-SHA256
// ---------------------------------------------------------------------------
bool pbkdf2HmacSha256(std::string_view passphrase, std::span<const std::uint8_t> salt,
                      std::uint64_t iterations, std::size_t outLength,
                      std::vector<std::uint8_t>& out, std::string* error) {
    out.clear();
    if (passphrase.empty()) return setError(error, "passphrase must not be empty");
    if (salt.empty()) return setError(error, "salt must not be empty");
    if (iterations == 0) return setError(error, "iteration count must be positive");
    if (outLength == 0) return setError(error, "derived key length must be positive");

    BCRYPT_ALG_HANDLE alg = nullptr;
    NTSTATUS st = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr,
                                              BCRYPT_ALG_HANDLE_HMAC_FLAG);
    if (st < 0) return setError(error, hexError("BCryptOpenAlgorithmProvider(HMAC-SHA256)", st));

    out.resize(outLength);
    // Passphrase bytes are copied because BCryptDeriveKeyPBKDF2 takes a mutable pointer.
    std::vector<UCHAR> password(passphrase.begin(), passphrase.end());
    std::vector<UCHAR> saltCopy(salt.begin(), salt.end());
    st = BCryptDeriveKeyPBKDF2(alg, password.data(), static_cast<ULONG>(password.size()),
                               saltCopy.data(), static_cast<ULONG>(saltCopy.size()), iterations,
                               out.data(), static_cast<ULONG>(outLength), 0);
    SecureZeroMemory(password.data(), password.size());
    BCryptCloseAlgorithmProvider(alg, 0);
    if (st < 0) {
        out.clear();
        return setError(error, hexError("BCryptDeriveKeyPBKDF2", st));
    }
    return true;
}

}  // namespace nyxo::security
