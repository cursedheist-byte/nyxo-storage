#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace nyxo::security {

// 256-bit symmetric master key used for AES-256-GCM block encryption.
// Wiped explicitly; never logged.
struct MasterKey {
    static constexpr std::size_t kSize = 32;
    std::array<std::uint8_t, kSize> bytes{};

    static MasterKey generate();
    static MasterKey fromHex(std::string_view hex, bool* ok = nullptr);
    std::string toHex() const;
    bool isZero() const noexcept;
    void wipe() noexcept;
};

inline constexpr std::size_t kGcmNonceSize = 12;
inline constexpr std::size_t kGcmTagSize = 16;

// Fills `out` with cryptographically secure random bytes (BCryptGenRandom).
bool randomBytes(std::span<std::uint8_t> out, std::string* error = nullptr);

// AES-256-GCM (Windows CNG / BCrypt), one-shot. `ciphertextWithTag` receives
// ciphertext followed by the 16-byte authentication tag. `open` returns false
// when the tag does not verify (tampered data, wrong key/nonce/AAD) or the
// backend fails; `plaintext` is left empty on failure.
bool aesGcmSeal(const MasterKey& key, std::span<const std::uint8_t> nonce,
                std::span<const std::byte> aad, std::span<const std::byte> plaintext,
                std::vector<std::byte>& ciphertextWithTag, std::string* error = nullptr);
bool aesGcmOpen(const MasterKey& key, std::span<const std::uint8_t> nonce,
                std::span<const std::byte> aad, std::span<const std::byte> ciphertextWithTag,
                std::vector<std::byte>& plaintext, std::string* error = nullptr);

// PBKDF2-HMAC-SHA256 (RFC 8018) via BCryptDeriveKeyPBKDF2, used to stretch a
// user passphrase for the recovery-key blob.
bool pbkdf2HmacSha256(std::string_view passphrase, std::span<const std::uint8_t> salt,
                      std::uint64_t iterations, std::size_t outLength,
                      std::vector<std::uint8_t>& out, std::string* error = nullptr);

}  // namespace nyxo::security
