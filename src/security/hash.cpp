#include "nyxo/security/hash.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>

#include <stdexcept>
#include <vector>

namespace nyxo::security {
namespace {

void check(NTSTATUS status, const char* what) {
    if (status < 0) {
        throw std::runtime_error(std::string("SHA-256 backend failure (") + what + ")");
    }
}

}  // namespace

Sha256::Sha256() { reset(); }

Sha256::~Sha256() { release(); }

void Sha256::release() noexcept {
    if (hash_ != nullptr) {
        BCryptDestroyHash(static_cast<BCRYPT_HASH_HANDLE>(hash_));
        hash_ = nullptr;
    }
    if (alg_ != nullptr) {
        BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(alg_), 0);
        alg_ = nullptr;
    }
    objectStorage_.clear();
}

void Sha256::reset() {
    release();

    BCRYPT_ALG_HANDLE alg = nullptr;
    check(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0), "open algorithm");
    alg_ = alg;

    DWORD objectLength = 0;
    DWORD produced = 0;
    check(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH,
                            reinterpret_cast<PUCHAR>(&objectLength), sizeof(objectLength),
                            &produced, 0),
          "object length");

    // The hash object must outlive the hash handle, so the buffer stays owned by
    // this instance for as long as the handle exists.
    objectStorage_.resize(objectLength);

    BCRYPT_HASH_HANDLE hash = nullptr;
    check(BCryptCreateHash(alg, &hash, reinterpret_cast<PUCHAR>(objectStorage_.data()),
                           objectLength, nullptr, 0, 0),
          "create hash");
    hash_ = hash;
    finished_ = false;
}

Sha256::Sha256(Sha256&& other) noexcept
    : alg_(other.alg_),
      hash_(other.hash_),
      objectStorage_(std::move(other.objectStorage_)),
      finished_(other.finished_) {
    other.alg_ = nullptr;
    other.hash_ = nullptr;
    other.finished_ = false;
}

Sha256& Sha256::operator=(Sha256&& other) noexcept {
    if (this != &other) {
        release();
        alg_ = other.alg_;
        hash_ = other.hash_;
        objectStorage_ = std::move(other.objectStorage_);
        finished_ = other.finished_;
        other.alg_ = nullptr;
        other.hash_ = nullptr;
        other.finished_ = false;
    }
    return *this;
}

void Sha256::update(std::span<const std::byte> data) {
    if (finished_) {
        throw std::logic_error("Sha256::update called after finish");
    }
    if (data.empty()) return;
    check(BCryptHashData(static_cast<BCRYPT_HASH_HANDLE>(hash_),
                         reinterpret_cast<PUCHAR>(const_cast<std::byte*>(data.data())),
                         static_cast<ULONG>(data.size()), 0),
          "hash data");
}

void Sha256::update(std::string_view text) {
    update(std::as_bytes(std::span{text.data(), text.size()}));
}

std::array<std::byte, Sha256::kDigestSize> Sha256::finish() {
    if (finished_) {
        throw std::logic_error("Sha256::finish called twice");
    }
    std::array<std::byte, kDigestSize> digest{};
    check(BCryptFinishHash(static_cast<BCRYPT_HASH_HANDLE>(hash_),
                           reinterpret_cast<PUCHAR>(digest.data()),
                           static_cast<ULONG>(digest.size()), 0),
          "finish hash");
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
