#pragma once
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

using CacheSourceId = uint64_t;
using CacheKey = std::pair<CacheSourceId, uint64_t>;

// 从请求起点开始的一段连续命中或缺口。
class CacheReadSpan {
public:
    CacheReadSpan(size_t length, bool hit);
    size_t length() const;
    bool isHit() const;

private:
    size_t byteCount; // 连续区间的字节数。
    bool cacheHit;    // 命中时数据已复制到调用方缓冲区。
};

class CacheNode {
public:
    CacheNode(CacheKey key, const uint8_t* input, size_t length);

private:
    friend class LRUCache;
    CacheKey key;              // 数据来源和区间起点。
    std::vector<uint8_t> data; // 从起点开始的连续有效字节。
};

using CacheNodeList = std::list<CacheNode>;
using CacheIndex = std::map<CacheKey, CacheNodeList::iterator>;

// 两个导出共用 LRU，基础卷和各个已保存还原点使用不同来源标识。
class LRUCache {
public:
    static constexpr CacheSourceId baseSource = 0;
    static constexpr CacheSourceId gameSource = 1;
    static constexpr size_t defaultCapacity = 256 * 1024 * 1024;

    explicit LRUCache(size_t capacity = defaultCapacity);
    size_t usedBytes() const;

    CacheReadSpan read(CacheSourceId source, uint64_t offset, uint8_t* output, size_t length,
                       uint64_t* generation = nullptr);

    // 调用方提交从共享来源成功读取的区间。缓存分配失败时仍以磁盘为准。
    void store(CacheSourceId source, uint64_t offset, const uint8_t* input, size_t length,
               uint64_t generation = 0) noexcept;

    void clear(CacheSourceId source);
    void setGameUpdate(bool updating);

private:
    static constexpr size_t mergeLimit = 1024 * 1024;

    // 返回覆盖 offset 的条目，或按地址排列的后一条（可能属于其他来源）。
    CacheIndex::iterator findRange(CacheSourceId source, uint64_t offset);
    bool contains(CacheIndex::const_iterator entry, CacheSourceId source, uint64_t offset) const;
    size_t gapLength(CacheIndex::const_iterator next, CacheSourceId source, uint64_t offset, size_t length) const;
    void touch(CacheNodeList::iterator node);

    size_t storeSpan(CacheSourceId source, uint64_t offset, const uint8_t* input, size_t length);
    void insertGap(CacheIndex::iterator next, CacheKey key, const uint8_t* input, size_t length);
    bool canAppend(const CacheNode& left, CacheKey right, size_t length) const;
    void mergeRight(CacheNodeList::iterator left, CacheIndex::iterator right);

    CacheIndex::iterator remove(CacheIndex::iterator entry);

    void invalidate(CacheSourceId source, uint64_t offset, size_t length);
    void clearSource(CacheSourceId source);

    const size_t capacity; // 数据容量上限，按有效字节计量。
    size_t used = 0;       // 当前所有节点的有效字节总数。
    mutable std::mutex mutex; // 保护区间索引、数据及全局访问顺序。
    CacheNodeList list;    // 链首最近使用，链尾最先淘汰。
    CacheIndex index;      // 按来源和区间起点索引同一批节点。
    uint64_t gameGeneration = 0; // 游戏基础卷缓存的发布代次。
    bool updatingGame = false;   // 发布期间绕过游戏基础卷缓存。
};
