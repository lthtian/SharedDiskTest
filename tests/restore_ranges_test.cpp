#include "restore_ranges.hpp"
#include <gtest/gtest.h>
#include <windows.h>

namespace {
constexpr uint64_t sector = 512;

void expectRange(const RestoreRange& range, uint64_t firstSector, uint64_t endSector, uint64_t point) {
    EXPECT_EQ(range.begin, firstSector * sector);
    EXPECT_EQ(range.end, endSector * sector);
    EXPECT_EQ(range.pointId, point);
}

TEST(RestoreRangesTest, SplitsOneParentRangeAndSkipsSeveralCoveredRanges) {
    const std::vector<RestoreRange> parent = {
        {sector, 10 * sector, 1}, {12 * sector, 14 * sector, 2}, {16 * sector, 20 * sector, 1}
    };
    const std::vector<ByteRange> writes = {
        {2 * sector, 3 * sector}, {4 * sector, 17 * sector}, {17 * sector, 18 * sector}
    };
    const auto result = mergeRestoreRanges(parent, writes, 3);
    ASSERT_EQ(result.size(), 5u);
    expectRange(result[0], 1, 2, 1);
    expectRange(result[1], 2, 3, 3);
    expectRange(result[2], 3, 4, 1);
    expectRange(result[3], 4, 18, 3);
    expectRange(result[4], 18, 20, 1);
}

TEST(RestoreRangesTest, SparseViewCanBranchFromAnEarlierPoint) {
    const auto one = mergeRestoreRanges({}, {{0, sector}}, 1);
    const auto two = mergeRestoreRanges(one, {{sector, 2 * sector}}, 2);
    const auto three = mergeRestoreRanges(one, {{3 * sector, 4 * sector}}, 3);
    ASSERT_EQ(two.size(), 2u);
    ASSERT_EQ(three.size(), 2u);
    expectRange(three[0], 0, 1, 1);
    expectRange(three[1], 3, 4, 3);
}

TEST(RestoreRangesTest, RejectsUnalignedOrOverlappingInput) {
    EXPECT_THROW(mergeRestoreRanges({}, {{1, sector}}, 1), std::runtime_error);
    EXPECT_THROW(mergeRestoreRanges({}, {{0, 2 * sector}, {sector, 3 * sector}}, 1), std::runtime_error);
    EXPECT_THROW(mergeRestoreRanges({{0, sector, 0}}, {}, 1), std::runtime_error);
}

TEST(RestoreRangesTest, RoundTripAndRejectTruncatedRecordArray) {
    const auto path = std::filesystem::temp_directory_path() /
        ("SharedDiskTest-range-" + std::to_string(GetCurrentProcessId()) + ".rpv");
    const auto ranges = mergeRestoreRanges({}, {{0, sector}, {4 * sector, 6 * sector}}, 1);
    writeRestoreRanges(path, ranges);
    const auto loaded = readRestoreRanges(path);
    EXPECT_EQ(loaded.size(), 2u);
    if (loaded.size() == 2) {
        expectRange(loaded[0], 0, 1, 1);
        expectRange(loaded[1], 4, 6, 1);
    }
    // 即使截断恰好发生在完整记录的边界，也必须拒绝这张残缺的视图。
    std::filesystem::resize_file(path, std::filesystem::file_size(path) - sizeof(RestoreRange));
    EXPECT_THROW(readRestoreRanges(path), std::runtime_error);
    std::filesystem::remove(path);
}
} // namespace
