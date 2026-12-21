#pragma once
#include <cstdint>
#include <optional>
#include <vector>

namespace nyxo::storage {

// Verified TDLib constraint: downloadFile() requires offset and limit to be
// multiples of 4096. Every remote fetch we plan is aligned to this.
inline constexpr std::uint64_t kRemoteAlignment = 4096;

inline constexpr std::uint64_t kMinBlockSize = 64ull * 1024;
inline constexpr std::uint64_t kDefaultBlockSize = 4ull * 1024 * 1024;
inline constexpr std::uint64_t kMaxBlockSize = 64ull * 1024 * 1024;

// Conservative per-object upload ceiling. Telegram accepts 2 GiB for ordinary
// accounts and more for Premium; we deliberately stay below the smaller limit
// so one logical file never depends on the account tier. Verify with
// benchmarks/limits test on the target TDLib version before raising this.
inline constexpr std::uint64_t kMaxRemoteObjectSize = 1900ull * 1024 * 1024;

// Upper bound on one planned fetch. Protects callers from materialising a span
// list for an unbounded request; planFetch returns empty above this.
inline constexpr std::size_t kMaxPlannedSpans = 1u << 20;

struct BlockSpan {
    std::uint64_t index = 0;    // block index within the file
    std::uint64_t offset = 0;   // byte offset in the logical file
    std::uint64_t length = 0;   // <= blockSize; last block may be shorter
};

struct ByteRange {
    std::uint64_t offset = 0;
    std::uint64_t length = 0;

    constexpr std::uint64_t end() const noexcept { return offset + length; }
};

bool isValidBlockSize(std::uint64_t blockSize);

// 0 for an empty file.
std::uint64_t blockCount(std::uint64_t fileSize, std::uint64_t blockSize);
std::optional<BlockSpan> blockAt(std::uint64_t fileSize, std::uint64_t blockSize,
                                 std::uint64_t index);

// Returns the block-aligned spans covering [offset, offset + length), clamped to
// the file. Empty when the request is empty, out of range, or would exceed
// kMaxPlannedSpans.
std::vector<BlockSpan> planFetch(std::uint64_t fileSize, std::uint64_t blockSize,
                                 std::uint64_t offset, std::uint64_t length);

// Sorts, drops empty ranges and merges overlapping or adjacent ranges. Used to
// turn the scattered reads of a loader or Explorer into a few large fetches.
std::vector<ByteRange> coalesce(std::vector<ByteRange> ranges);

// Expands a range outwards to kRemoteAlignment, clamped to [0, fileSize).
ByteRange alignOutward(const ByteRange& range, std::uint64_t fileSize);

// Logical files larger than one remote object are split into segments, each
// uploaded as its own Telegram file. Segment count is computed, never
// materialised, so a 1 PB namespace costs no memory.
std::uint64_t segmentCount(std::uint64_t fileSize,
                           std::uint64_t segmentSize = kMaxRemoteObjectSize);
std::optional<ByteRange> segmentRange(std::uint64_t fileSize, std::uint64_t segmentIndex,
                                      std::uint64_t segmentSize = kMaxRemoteObjectSize);

}  // namespace nyxo::storage
