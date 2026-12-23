#pragma once
#include <cstdint>
#include <string_view>

namespace nyxo {

struct Version {
    int major;
    int minor;
    int patch;
};

constexpr Version kVersion{0, 1, 0};

constexpr std::string_view kProductName{"NYXO STORAGE"};

// Virtual namespace capacity is a display limit, not a guarantee of remote storage.
// Actual remote usage is tracked separately and must always be shown alongside it.
constexpr std::uint64_t kMaxVirtualCapacity = 1'000'000'000'000'000ull;  // 1 PB (decimal)

constexpr std::uint64_t clampVirtualCapacity(std::uint64_t requested) {
    return requested > kMaxVirtualCapacity ? kMaxVirtualCapacity : requested;
}

std::string_view versionString();

}  // namespace nyxo
