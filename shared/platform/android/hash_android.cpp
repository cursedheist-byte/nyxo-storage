// Streaming SHA-256 for Android, on OpenSSL's EVP interface.
//
// The desktop version of this class wraps Windows CNG (BCrypt); the interface
// in nyxo/security/hash.h is shared, so the storage engine verifies blocks with
// the same code on both platforms. OpenSSL is already a TDLib dependency, which
// is why it is used here rather than a second crypto provider.

#include "nyxo/security/hash.h"

#include <openssl/err.h>
#include <openssl/evp.h>

#include <stdexcept>
#include <string>

namespace nyxo::security {
namespace {

std::string lastOpenSslError(const char* what) {
    const unsigned long code = ERR_get_error();
    char buffer[256]{};
    if (code != 0) {
        ERR_error_string_n(code, buffer, sizeof(buffer));
        return std::string(what) + ": " + buffer;
    }
    return std::string(what);
}

void check(int result, const char* what) {
    if (result != 1) throw std::runtime_error(lastOpenSslError(what));
}

}  // namespace

Sha256::Sha256() { reset(); }

Sha256::~Sha256() { release(); }

Sha256::Sha256(Sha256&& other) noexcept
    : alg_(other.alg_), hash_(other.hash_), finished_(other.finished_) {
    other.alg_ = nullptr;
    other.hash_ = nullptr;
    other.finished_ = false;
}

Sha256& Sha256::operator=(Sha256&& other) noexcept {
    if (this != &other) {
        release();
        alg_ = other.alg_;
        hash_ = other.hash_;
        finished_ = other.finished_;
        other.alg_ = nullptr;
        other.hash_ = nullptr;
        other.finished_ = false;
    }
    return *this;
}

void Sha256::release() noexcept {
    if (hash_ != nullptr) {
        EVP_MD_CTX_free(static_cast<EVP_MD_CTX*>(hash_));
        hash_ = nullptr;
    }
    alg_ = nullptr;
}

void Sha256::reset() {
    release();
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (ctx == nullptr) throw std::runtime_error("EVP_MD_CTX_new failed");
    // EVP_sha256() returns a static method object; it is not owned by us, so
    // only the context is stored and freed.
    check(EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr), "SHA-256 initialisation failed");
    hash_ = ctx;
    finished_ = false;
}

void Sha256::update(std::span<const std::byte> data) {
    if (finished_) throw std::logic_error("Sha256::update after finish");
    if (data.empty()) return;
    check(EVP_DigestUpdate(static_cast<EVP_MD_CTX*>(hash_), data.data(), data.size()),
          "SHA-256 update failed");
}

void Sha256::update(std::string_view text) {
    update(std::as_bytes(std::span{text.data(), text.size()}));
}

std::array<std::byte, Sha256::kDigestSize> Sha256::finish() {
    if (finished_) throw std::logic_error("Sha256::finish called twice");
    std::array<std::byte, kDigestSize> digest{};
    unsigned length = 0;
    check(EVP_DigestFinal_ex(static_cast<EVP_MD_CTX*>(hash_),
                             reinterpret_cast<unsigned char*>(digest.data()), &length),
          "SHA-256 finalisation failed");
    if (length != kDigestSize) throw std::runtime_error("SHA-256 produced a short digest");
    finished_ = true;
    return digest;
}

std::string Sha256::finishHex() {
    const auto digest = finish();
    return toHex(digest);
}

std::string toHex(std::span<const std::byte> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.resize(bytes.size() * 2);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const auto v = static_cast<unsigned>(bytes[i]);
        out[i * 2] = kDigits[v >> 4];
        out[i * 2 + 1] = kDigits[v & 0x0f];
    }
    return out;
}

std::string sha256Hex(std::span<const std::byte> data) {
    Sha256 h;
    h.update(data);
    return h.finishHex();
}

std::string sha256Hex(std::string_view text) {
    Sha256 h;
    h.update(text);
    return h.finishHex();
}

bool equalConstantTime(std::span<const std::byte> a, std::span<const std::byte> b) {
    if (a.size() != b.size()) return false;
    unsigned diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned>(a[i] ^ b[i]);
    }
    return diff == 0;
}

}  // namespace nyxo::security
