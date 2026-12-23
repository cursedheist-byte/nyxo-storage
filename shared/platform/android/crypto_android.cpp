// AES-256-GCM, SHA-256, PBKDF2 and CSPRNG for Android.
//
// The desktop implementation of these functions calls Windows CNG (bcrypt);
// Android has no CNG, so this file provides the same interface on OpenSSL 3,
// which is already a TDLib dependency and therefore shipped in the APK. The
// header (nyxo/security/crypto.h, hash.h) is shared, so the storage engine
// seals and verifies blocks with identical semantics on both platforms:
//
//   envelope   "NXB1" || nonce(12) || ciphertext || tag(16)
//   AAD        node id, segment index, block index, offset, plaintext length
//   key        32 bytes, from the keystore, never logged
//
// Everything here fails closed: a tag mismatch returns false and leaves the
// output empty instead of returning unauthenticated plaintext.

#include "nyxo/security/crypto.h"

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>

namespace nyxo::security {
namespace {

std::string opensslError(const char* what) {
    const unsigned long code = ERR_get_error();
    if (code == 0) return std::string(what);
    char buffer[256]{};
    ERR_error_string_n(code, buffer, sizeof(buffer));
    return std::string(what) + ": " + buffer;
}

// RAII for EVP_CIPHER_CTX so every early return frees the context.
class CipherContext {
public:
    CipherContext() : ctx_(EVP_CIPHER_CTX_new()) {}
    ~CipherContext() {
        if (ctx_ != nullptr) EVP_CIPHER_CTX_free(ctx_);
    }
    CipherContext(const CipherContext&) = delete;
    CipherContext& operator=(const CipherContext&) = delete;
    EVP_CIPHER_CTX* get() const { return ctx_; }
    explicit operator bool() const { return ctx_ != nullptr; }

private:
    EVP_CIPHER_CTX* ctx_ = nullptr;
};

std::string toHexImpl(std::span<const std::uint8_t> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.resize(bytes.size() * 2);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out[i * 2] = kDigits[bytes[i] >> 4];
        out[i * 2 + 1] = kDigits[bytes[i] & 0x0f];
    }
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// MasterKey
// ---------------------------------------------------------------------------
MasterKey MasterKey::generate() {
    MasterKey key;
    if (!randomBytes(key.bytes, nullptr)) {
        throw std::runtime_error("the system random number generator failed");
    }
    return key;
}

MasterKey MasterKey::fromHex(std::string_view hex, bool* ok) {
    MasterKey key;
    bool valid = hex.size() == kSize * 2;
    if (valid) {
        for (std::size_t i = 0; i < kSize && valid; ++i) {
            const auto nibble = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int high = nibble(hex[i * 2]);
            const int low = nibble(hex[i * 2 + 1]);
            if (high < 0 || low < 0) {
                valid = false;
                break;
            }
            key.bytes[i] = static_cast<std::uint8_t>((high << 4) | low);
        }
    }
    if (!valid) {
        key.wipe();
        if (ok != nullptr) *ok = false;
        return MasterKey{};
    }
    if (ok != nullptr) *ok = true;
    return key;
}

std::string MasterKey::toHex() const { return toHexImpl(bytes); }

bool MasterKey::isZero() const noexcept {
    std::uint8_t acc = 0;
    for (std::uint8_t byte : bytes) acc = static_cast<std::uint8_t>(acc | byte);
    return acc == 0;
}

void MasterKey::wipe() noexcept {
    OPENSSL_cleanse(bytes.data(), bytes.size());
}

// ---------------------------------------------------------------------------
// Randomness
// ---------------------------------------------------------------------------
bool randomBytes(std::span<std::uint8_t> out, std::string* error) {
    if (out.empty()) return true;
    if (RAND_priv_bytes(out.data(), static_cast<int>(out.size())) == 1) return true;
    if (error != nullptr) *error = opensslError("RAND_priv_bytes failed");
    return false;
}

// ---------------------------------------------------------------------------
// AES-256-GCM
// ---------------------------------------------------------------------------
bool aesGcmSeal(const MasterKey& key, std::span<const std::uint8_t> nonce,
                std::span<const std::byte> aad, std::span<const std::byte> plaintext,
                std::vector<std::byte>& ciphertextWithTag, std::string* error) {
    ciphertextWithTag.clear();
    if (key.isZero()) {
        if (error != nullptr) *error = "the master key is not set";
        return false;
    }
    if (nonce.size() != kGcmNonceSize) {
        if (error != nullptr) *error = "the GCM nonce must be 12 bytes";
        return false;
    }

    CipherContext ctx;
    if (!ctx) {
        if (error != nullptr) *error = "EVP_CIPHER_CTX_new failed";
        return false;
    }
    if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN,
                            static_cast<int>(nonce.size()), nullptr) != 1 ||
        EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, key.bytes.data(), nonce.data()) != 1) {
        if (error != nullptr) *error = opensslError("AES-GCM initialisation failed");
        return false;
    }

    if (!aad.empty()) {
        int aadBytes = 0;
        if (EVP_EncryptUpdate(ctx.get(), nullptr, &aadBytes,
                              reinterpret_cast<const unsigned char*>(aad.data()),
                              static_cast<int>(aad.size())) != 1) {
            if (error != nullptr) *error = opensslError("AAD could not be bound");
            return false;
        }
    }

    const std::size_t plainSize = plaintext.size();
    ciphertextWithTag.resize(plainSize + kGcmTagSize);
    int produced = 0;
    if (plainSize > 0 &&
        EVP_EncryptUpdate(ctx.get(),
                          reinterpret_cast<unsigned char*>(ciphertextWithTag.data()), &produced,
                          reinterpret_cast<const unsigned char*>(plaintext.data()),
                          static_cast<int>(plainSize)) != 1) {
        ciphertextWithTag.clear();
        if (error != nullptr) *error = opensslError("encryption failed");
        return false;
    }
    int finalBytes = 0;
    if (EVP_EncryptFinal_ex(ctx.get(),
                            reinterpret_cast<unsigned char*>(ciphertextWithTag.data()) + produced,
                            &finalBytes) != 1) {
        ciphertextWithTag.clear();
        if (error != nullptr) *error = opensslError("encryption could not be finalised");
        return false;
    }
    std::byte tag[kGcmTagSize]{};
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG,
                            static_cast<int>(kGcmTagSize), tag) != 1) {
        ciphertextWithTag.clear();
        if (error != nullptr) *error = opensslError("the authentication tag could not be read");
        return false;
    }
    std::copy(std::begin(tag), std::end(tag),
              ciphertextWithTag.begin() + static_cast<std::ptrdiff_t>(produced + finalBytes));
    return true;
}

bool aesGcmOpen(const MasterKey& key, std::span<const std::uint8_t> nonce,
                std::span<const std::byte> aad, std::span<const std::byte> ciphertextWithTag,
                std::vector<std::byte>& plaintext, std::string* error) {
    plaintext.clear();
    if (key.isZero()) {
        if (error != nullptr) *error = "the master key is not set";
        return false;
    }
    if (nonce.size() != kGcmNonceSize) {
        if (error != nullptr) *error = "the GCM nonce must be 12 bytes";
        return false;
    }
    if (ciphertextWithTag.size() < kGcmTagSize) {
        if (error != nullptr) *error = "the sealed block is shorter than its authentication tag";
        return false;
    }

    const std::size_t cipherSize = ciphertextWithTag.size() - kGcmTagSize;
    CipherContext ctx;
    if (!ctx) {
        if (error != nullptr) *error = "EVP_CIPHER_CTX_new failed";
        return false;
    }
    if (EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN,
                            static_cast<int>(nonce.size()), nullptr) != 1 ||
        EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, key.bytes.data(), nonce.data()) != 1) {
        if (error != nullptr) *error = opensslError("AES-GCM initialisation failed");
        return false;
    }

    int ignored = 0;
    if (!aad.empty() &&
        EVP_DecryptUpdate(ctx.get(), nullptr, &ignored,
                          reinterpret_cast<const unsigned char*>(aad.data()),
                          static_cast<int>(aad.size())) != 1) {
        if (error != nullptr) *error = opensslError("AAD could not be bound");
        return false;
    }

    plaintext.resize(cipherSize);
    int produced = 0;
    if (cipherSize > 0 &&
        EVP_DecryptUpdate(ctx.get(), reinterpret_cast<unsigned char*>(plaintext.data()), &produced,
                          reinterpret_cast<const unsigned char*>(ciphertextWithTag.data()),
                          static_cast<int>(cipherSize)) != 1) {
        plaintext.clear();
        if (error != nullptr) *error = opensslError("decryption failed");
        return false;
    }

    // The tag must be installed before the final call, or verification cannot
    // happen and the result would be unauthenticated plaintext.
    std::byte tag[kGcmTagSize]{};
    std::copy(ciphertextWithTag.begin() + static_cast<std::ptrdiff_t>(cipherSize),
              ciphertextWithTag.end(), std::begin(tag));
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, static_cast<int>(kGcmTagSize),
                            tag) != 1) {
        plaintext.clear();
        if (error != nullptr) *error = opensslError("the authentication tag could not be set");
        return false;
    }

    int finalBytes = 0;
    if (EVP_DecryptFinal_ex(ctx.get(),
                            reinterpret_cast<unsigned char*>(plaintext.data()) + produced,
                            &finalBytes) != 1) {
        // Tampered block, wrong key, wrong nonce or wrong AAD.
        plaintext.clear();
        if (error != nullptr) *error = "the block failed authentication (tampered or wrong key)";
        return false;
    }
    plaintext.resize(static_cast<std::size_t>(produced + finalBytes));
    return true;
}

// ---------------------------------------------------------------------------
// PBKDF2-HMAC-SHA256
// ---------------------------------------------------------------------------
bool pbkdf2HmacSha256(std::string_view passphrase, std::span<const std::uint8_t> salt,
                      std::uint64_t iterations, std::size_t outLength,
                      std::vector<std::uint8_t>& out, std::string* error) {
    out.clear();
    if (iterations == 0 || iterations > 100000000ull) {
        if (error != nullptr) *error = "the PBKDF2 iteration count is out of range";
        return false;
    }
    if (outLength == 0) {
        if (error != nullptr) *error = "the PBKDF2 output length is zero";
        return false;
    }
    out.resize(outLength);
    if (PKCS5_PBKDF2_HMAC(passphrase.data(), static_cast<int>(passphrase.size()),
                          salt.data(), static_cast<int>(salt.size()),
                          static_cast<int>(iterations), EVP_sha256(),
                          static_cast<int>(outLength), out.data()) != 1) {
        out.clear();
        if (error != nullptr) *error = opensslError("PBKDF2 failed");
        return false;
    }
    return true;
}

}  // namespace nyxo::security
