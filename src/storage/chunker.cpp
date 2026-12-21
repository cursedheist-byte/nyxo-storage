#include "nyxo/storage/chunker.h"

#include <algorithm>
#include <limits>

namespace nyxo::storage {

bool isValidBlockSize(std::uint64_t blockSize) {
    return blockSize >= kMinBlockSize && blockSize <= kMaxBlockSize &&
           (blockSize % kRemoteAlignment) == 0;
}

std::uint64_t blockCount(std::uint64_t fileSize, std::uint64_t blockSize) {
    if (fileSize == 0 || blockSize == 0) return 0;
    return fileSize / blockSize + (fileSize % blockSize != 0 ? 1 : 0);
}

std::optional<BlockSpan> blockAt(std::uint64_t fileSize, std::uint64_t blockSize,
                                 std::uint64_t index) {
    if (blockSize == 0) return std::nullopt;
    const std::uint64_t count = blockCount(fileSize, blockSize);
    if (index >= count) return std::nullopt;

    const std::uint64_t offset = index * blockSize;
    const std::uint64_t remaining = fileSize - offset;
    return BlockSpan{index, offset, std::min(blockSize, remaining)};
}

std::vector<BlockSpan> planFetch(std::uint64_t fileSize, std::uint64_t blockSize,
                                 std::uint64_t offset, std::uint64_t length) {
    std::vector<BlockSpan> spans;
    if (blockSize == 0 || length == 0 || offset >= fileSize) return spans;

    const std::uint64_t available = fileSize - offset;
    const std::uint64_t want = std::min(length, available);
    const std::uint64_t first = offset / blockSize;
    const std::uint64_t last = (offset + want - 1) / blockSize;
    const std::uint64_t count = last - first + 1;
    if (count > kMaxPlannedSpans) return spans;

    spans.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t index = first; index <= last; ++index) {
        const auto span = blockAt(fileSize, blockSize, index);
        if (!span) break;
        spans.push_back(*span);
    }
    return spans;
}

std::vector<ByteRange> coalesce(std::vector<ByteRange> ranges) {
    ranges.erase(std::remove_if(ranges.begin(), ranges.end(),
                                [](const ByteRange& r) { return r.length == 0; }),
                 ranges.end());
    std::sort(ranges.begin(), ranges.end(), [](const ByteRange& a, const ByteRange& b) {
        return a.offset < b.offset || (a.offset == b.offset && a.length < b.length);
    });

    std::vector<ByteRange> merged;
    merged.reserve(ranges.size());
    for (const auto& r : ranges) {
        if (!merged.empty() && r.offset <= merged.back().end()) {
            const std::uint64_t newEnd = std::max(merged.back().end(), r.end());
            merged.back().length = newEnd - merged.back().offset;
        } else {
            merged.push_back(r);
        }
    }
    return merged;
}

ByteRange alignOutward(const ByteRange& range, std::uint64_t fileSize) {
    if (fileSize == 0 || range.length == 0 || range.offset >= fileSize) return ByteRange{};
    const std::uint64_t start = range.offset - (range.offset % kRemoteAlignment);

    const std::uint64_t maxEnd = fileSize;
    // Saturating add so an absurd offset+length cannot wrap around to a small
    // value and silently truncate the fetch.
    const std::uint64_t rawEnd =
        range.length > std::numeric_limits<std::uint64_t>::max() - range.offset
            ? std::numeric_limits<std::uint64_t>::max()
            : range.offset + range.length;
    const std::uint64_t end = std::min(maxEnd, rawEnd);
    const std::uint64_t remainder = end % kRemoteAlignment;
    const std::uint64_t alignedEnd =
        (remainder == 0) ? end : std::min(maxEnd, end + (kRemoteAlignment - remainder));
    return ByteRange{start, alignedEnd - start};
}

std::uint64_t segmentCount(std::uint64_t fileSize, std::uint64_t segmentSize) {
    if (fileSize == 0 || segmentSize == 0) return 0;
    return fileSize / segmentSize + (fileSize % segmentSize != 0 ? 1 : 0);
}

std::optional<ByteRange> segmentRange(std::uint64_t fileSize, std::uint64_t segmentIndex,
                                      std::uint64_t segmentSize) {
    if (segmentSize == 0) return std::nullopt;
    const std::uint64_t count = segmentCount(fileSize, segmentSize);
    if (segmentIndex >= count) return std::nullopt;
    const std::uint64_t offset = segmentIndex * segmentSize;
    return ByteRange{offset, std::min(segmentSize, fileSize - offset)};
}

}  // namespace nyxo::storage
