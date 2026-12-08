#include "lru_cache.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <iterator>
#include <vector>

namespace {
constexpr size_t oneMiB = 1024 * 1024;

bool hitAt(LRUCache& cache, CacheSourceId source, uint64_t offset) {
    uint8_t byte = 0;
    return cache.read(source, offset, &byte, 1).isHit();
}

TEST(LRUCacheTest, CopiesCoveredBytesAndReportsOnlyTheNextGap) {
    LRUCache cache(64);
    const uint8_t left[] = {0, 1, 2, 3};
    const uint8_t right[] = {8, 9, 10, 11};
    cache.store(1, 0, left, sizeof(left));
    cache.store(1, 8, right, sizeof(right));

    uint8_t result[12]{};
    const auto gap = cache.read(1, 4, result, 8);
    EXPECT_FALSE(gap.isHit());
    EXPECT_EQ(gap.length(), 4u);

    // 同一写入覆盖旧节点的尾、头，并填补中间的空隙。
    const uint8_t replacement[] = {12, 13, 14, 15, 16, 17, 18, 19};
    cache.store(1, 2, replacement, sizeof(replacement));
    const uint8_t expected[] = {0, 1, 12, 13, 14, 15, 16, 17, 18, 19, 10, 11};
    for (size_t offset = 0; offset < sizeof(result);) {
        const auto part = cache.read(1, offset, result + offset, sizeof(result) - offset);
        ASSERT_TRUE(part.isHit());
        ASSERT_GT(part.length(), 0u);
        ASSERT_LE(part.length(), sizeof(result) - offset);
        offset += part.length();
    }
    EXPECT_TRUE(std::equal(std::begin(result), std::end(result), std::begin(expected)));
}

TEST(LRUCacheTest, EvictsByGlobalRecencyAndChargesOnlyNewBytes) {
    LRUCache cache(10);
    const uint8_t bytes[] = {0, 1, 2, 3, 4};
    cache.store(0, 0, bytes, 3);
    cache.store(1, 0, bytes, 4);
    cache.store(2, 0, bytes, 3);
    cache.store(0, 1, bytes, 2); // 覆盖已有数据，使共享节点成为最近访问项。
    EXPECT_EQ(cache.usedBytes(), 10u);
    ASSERT_TRUE(hitAt(cache, 1, 0));
    ASSERT_TRUE(hitAt(cache, 2, 0));
    ASSERT_TRUE(hitAt(cache, 0, 0));

    cache.store(2, 16, bytes, 5); // 需要释放 5 字节，先后淘汰 4 和 3 字节的两个冷节点。
    EXPECT_EQ(cache.usedBytes(), 8u);
    EXPECT_FALSE(hitAt(cache, 1, 0));
    EXPECT_FALSE(hitAt(cache, 2, 0));
    EXPECT_TRUE(hitAt(cache, 0, 0));
    EXPECT_TRUE(hitAt(cache, 2, 16));
    cache.clear(2);
    EXPECT_EQ(cache.usedBytes(), 3u);
    EXPECT_FALSE(hitAt(cache, 2, 16));
    EXPECT_TRUE(hitAt(cache, 0, 0));
}

TEST(LRUCacheTest, CapsAdjacentMergesButKeepsLargeNativeRequestsWhole) {
    constexpr size_t extra = 512;
    LRUCache cache(oneMiB + extra);
    const std::vector<uint8_t> bytes(oneMiB + extra, 0x41);
    cache.store(0, 0, bytes.data(), oneMiB / 2);
    cache.store(0, oneMiB / 2, bytes.data(), oneMiB / 2);
    cache.store(0, oneMiB, bytes.data(), extra);
    ASSERT_TRUE(hitAt(cache, 0, 0));
    cache.store(1, 0, bytes.data(), extra);
    EXPECT_TRUE(hitAt(cache, 0, oneMiB - 1));
    EXPECT_FALSE(hitAt(cache, 0, oneMiB));

    cache.store(2, 0, bytes.data(), bytes.size());
    ASSERT_TRUE(hitAt(cache, 2, 0));
    ASSERT_TRUE(hitAt(cache, 2, oneMiB));
    cache.store(1, 0, bytes.data(), extra);
    EXPECT_FALSE(hitAt(cache, 2, 0));
    EXPECT_FALSE(hitAt(cache, 2, oneMiB));
}

TEST(LRUCacheTest, OnlineGameUpdateRejectsLateReadsWithoutEvictingImage) {
    LRUCache cache(16);
    const uint8_t oldByte = 1;
    const uint8_t newByte = 2;
    uint8_t output = 0;
    uint64_t before = 0;
    uint64_t during = 0;
    uint64_t after = 0;
    cache.store(LRUCache::baseSource, 0, &oldByte, 1);
    cache.store(LRUCache::gameSource, 0, &oldByte, 1);
    EXPECT_TRUE(cache.read(LRUCache::gameSource, 0, &output, 1, &before).isHit());
    cache.setGameUpdate(true);
    EXPECT_FALSE(cache.read(LRUCache::gameSource, 0, &output, 1, &during).isHit());
    cache.store(LRUCache::gameSource, 0, &oldByte, 1, during);
    cache.setGameUpdate(false);
    cache.store(LRUCache::gameSource, 0, &oldByte, 1, before);
    cache.store(LRUCache::gameSource, 0, &oldByte, 1, during);
    EXPECT_FALSE(cache.read(LRUCache::gameSource, 0, &output, 1, &after).isHit());
    cache.store(LRUCache::gameSource, 0, &newByte, 1, after);
    EXPECT_TRUE(cache.read(LRUCache::gameSource, 0, &output, 1).isHit());
    EXPECT_EQ(output, newByte);
    EXPECT_TRUE(cache.read(LRUCache::baseSource, 0, &output, 1).isHit());
    EXPECT_EQ(output, oldByte);
}

TEST(LRUCacheTest, BypassCannotReturnStaleOverlappingData) {
    const uint8_t bytes[] = {1, 2, 3};
    LRUCache disabled(0);
    disabled.store(1, 0, bytes, 2);
    EXPECT_EQ(disabled.usedBytes(), 0u);
    EXPECT_FALSE(hitAt(disabled, 1, 0));

    LRUCache cache(2);
    cache.store(1, 5, bytes, 2);
    cache.store(1, 4, bytes, 3);
    EXPECT_FALSE(hitAt(cache, 1, 5));
}
} // namespace
