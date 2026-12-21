#include <gtest/gtest.h>

#include <limits>

#include "nyxo/storage/chunker.h"

using namespace nyxo::storage;

namespace {
constexpr std::uint64_t MiB = 1024ull * 1024;
constexpr std::uint64_t GiB = 1024ull * MiB;
}  // namespace

TEST(Chunker, BlockSizeValidation) {
    EXPECT_TRUE(isValidBlockSize(kDefaultBlockSize));
    EXPECT_TRUE(isValidBlockSize(kMinBlockSize));
    EXPECT_TRUE(isValidBlockSize(kMaxBlockSize));
    EXPECT_TRUE(isValidBlockSize(3 * MiB));

    EXPECT_FALSE(isValidBlockSize(0));
    EXPECT_FALSE(isValidBlockSize(kRemoteAlignment));   // below minimum
    EXPECT_FALSE(isValidBlockSize(kMaxBlockSize * 2));  // above maximum
    EXPECT_FALSE(isValidBlockSize(kDefaultBlockSize + 1));  // not 4096-aligned
}

TEST(Chunker, BlockCountBoundaries) {
    EXPECT_EQ(blockCount(0, 4 * MiB), 0u);
    EXPECT_EQ(blockCount(1, 4 * MiB), 1u);
    EXPECT_EQ(blockCount(4 * MiB, 4 * MiB), 1u);
    EXPECT_EQ(blockCount(4 * MiB + 1, 4 * MiB), 2u);
}

TEST(Chunker, LastBlockIsShort) {
    const std::uint64_t size = 10 * MiB;
    const auto last = blockAt(size, 4 * MiB, 2);
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->offset, 8 * MiB);
    EXPECT_EQ(last->length, 2 * MiB);

    EXPECT_FALSE(blockAt(size, 4 * MiB, 3).has_value());
}

TEST(Chunker, PlanFetchCoversRequestedBytes) {
    const std::uint64_t size = 10 * MiB;
    const auto spans = planFetch(size, 4 * MiB, 3 * MiB, 3 * MiB);
    ASSERT_EQ(spans.size(), 2u);
    EXPECT_EQ(spans[0].index, 0u);
    EXPECT_EQ(spans[0].length, 4 * MiB);
    EXPECT_EQ(spans[1].index, 1u);
    EXPECT_EQ(spans[1].offset, 4 * MiB);
}

TEST(Chunker, PlanFetchClampsToFile) {
    const std::uint64_t size = 10 * MiB;
    const auto spans = planFetch(size, 4 * MiB, size - 1, 4096);
    ASSERT_EQ(spans.size(), 1u);
    EXPECT_EQ(spans[0].offset, 8 * MiB);
    EXPECT_EQ(spans[0].length, 2 * MiB);
}

TEST(Chunker, PlanFetchRejectsOutOfRangeAndEmpty) {
    EXPECT_TRUE(planFetch(10 * MiB, 4 * MiB, 10 * MiB, 4096).empty());
    EXPECT_TRUE(planFetch(10 * MiB, 4 * MiB, 0, 0).empty());
    EXPECT_TRUE(planFetch(0, 4 * MiB, 0, 4096).empty());
}

TEST(Chunker, PlanFetchRefusesUnboundedRequests) {
    // 1 PB at 4 MiB blocks would be ~268M spans; the guard must refuse instead
    // of exhausting memory.
    EXPECT_TRUE(planFetch(1'000'000'000'000'000ull, kDefaultBlockSize, 0,
                          1'000'000'000'000'000ull)
                    .empty());
}

TEST(Chunker, CoalesceMergesOverlapAndAdjacency) {
    auto merged = coalesce({{10, 5}, {0, 5}, {5, 5}});
    ASSERT_EQ(merged.size(), 1u);
    EXPECT_EQ(merged[0].offset, 0u);
    EXPECT_EQ(merged[0].length, 15u);

    merged = coalesce({{0, 10}, {5, 10}});
    ASSERT_EQ(merged.size(), 1u);
    EXPECT_EQ(merged[0].length, 15u);

    merged = coalesce({{0, 10}, {20, 5}});
    ASSERT_EQ(merged.size(), 2u);

    merged = coalesce({{5, 0}, {7, 2}});
    ASSERT_EQ(merged.size(), 1u);
    EXPECT_EQ(merged[0].offset, 7u);
}

TEST(Chunker, AlignOutwardUsesRemoteAlignment) {
    const std::uint64_t size = 1 * MiB;
    const auto aligned = alignOutward(ByteRange{5000, 100}, size);
    EXPECT_EQ(aligned.offset, 4096u);
    EXPECT_EQ(aligned.end(), 8192u);
    EXPECT_EQ(aligned.length, 4096u);
}

TEST(Chunker, AlignOutwardClampsToEndOfFile) {
    const std::uint64_t size = 10000;
    const auto aligned = alignOutward(ByteRange{size - 1, 1}, size);
    EXPECT_EQ(aligned.offset, 8192u);
    EXPECT_EQ(aligned.end(), size);
}

TEST(Chunker, AlignOutwardSurvivesOverflow) {
    const std::uint64_t size = 10 * MiB;
    const auto aligned = alignOutward(
        ByteRange{0, std::numeric_limits<std::uint64_t>::max()}, size);
    EXPECT_EQ(aligned.offset, 0u);
    EXPECT_EQ(aligned.end(), size);
}

TEST(Chunker, TwelveGigabyteFileSplitsIntoSevenObjects) {
    const std::uint64_t size = 12 * GiB;
    EXPECT_EQ(segmentCount(size), 7u);

    const auto last = segmentRange(size, 6);
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->offset, 6 * kMaxRemoteObjectSize);
    EXPECT_EQ(last->end(), size);

    EXPECT_FALSE(segmentRange(size, 7).has_value());
    EXPECT_EQ(segmentCount(0), 0u);
}

TEST(Chunker, PetabyteNamespaceIsComputedNotMaterialised) {
    const std::uint64_t size = 1'000'000'000'000'000ull;
    EXPECT_GT(segmentCount(size), 500'000u);

    const auto first = segmentRange(size, 0);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->length, kMaxRemoteObjectSize);
}
