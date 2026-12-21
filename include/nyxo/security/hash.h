#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace nyxo::security {

// SHA-256 through Windows CNG (BCrypt). No third-party crypto dependency, no
// hand-rolled primitives. Streaming so multi-gigabyte chunks hash with a
// constant memory footprint.
class Sha256 {
public:
    static constexpr std::size_t kDigestSize = 32;

    Sha256();
    ~Sha256();

    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    Sha256(Sha256&& other) noexcept;
    Sha256& operator=(Sha256&& other) noexcept;

    void update(std::span<const std::byte> data);
    void update(std::string_view text);

    // Consumes the hasher; calling update() afterwards throws std::logic_error.
    std::array<std::byte, kDigestSize> finish();
    std::string finishHex();

private:
    void reset();
    void release() noexcept;

    void* alg_ = nullptr;
    void* hash_ = nullptr;
    // Backing store for the BCrypt hash object; must outlive the hash handle.
    std::vector<std::byte> objectStorage_;
    bool finished_ = false;
};

std::string toHex(std::span<const std::byte> bytes);

std::string sha256Hex(std::span<const std::byte> data);
std::string sha256Hex(std::string_view text);

// Length-independent comparison for integrity checks.
bool equalConstantTime(std::span<const std::byte> a, std::span<const std::byte> b);

}  // namespace nyxo::security
