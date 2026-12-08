#include "lru_cache.h"
#include <algorithm>
#include <cstring>
#include <iterator>
#include <new>

CacheReadSpan::CacheReadSpan(size_t length, bool hit) : byteCount(length), cacheHit(hit) {}

size_t CacheReadSpan::length() const { return byteCount; }

bool CacheReadSpan::isHit() const { return cacheHit; }

CacheNode::CacheNode(CacheKey key, const uint8_t* input, size_t length)
    : key(key), data(input, input + length) {}

LRUCache::LRUCache(size_t capacity) : capacity(capacity) {}

size_t LRUCache::usedBytes() const {
    std::lock_guard<std::mutex> guard(mutex);
    return used;
}

CacheReadSpan LRUCache::read(CacheSourceId source, uint64_t offset, uint8_t* output, size_t length,
                             uint64_t* generation) {
    if (!length || !capacity) return {length, false};
    std::lock_guard<std::mutex> guard(mutex);
    if (source == gameSource) {
        if (generation) *generation = gameGeneration;
        if (updatingGame) return {length, false};
    }
    const auto entry = findRange(source, offset);
    if (!contains(entry, source, offset)) return {gapLength(entry, source, offset, length), false};

    const auto node = entry->second;
    const size_t within = static_cast<size_t>(offset - entry->first.second);
    const size_t count = std::min(length, node->data.size() - within);
    std::memcpy(output, node->data.data() + within, count);
    touch(node);
    return {count, true};
}

void LRUCache::store(CacheSourceId source, uint64_t offset, const uint8_t* input, size_t length,
                     uint64_t generation) noexcept {
    if (!length || !capacity) return;
    std::lock_guard<std::mutex> guard(mutex);
    if (source == gameSource && (updatingGame || generation != gameGeneration)) return;
    if (length > capacity) {
        invalidate(source, offset, length);
        return;
    }
    try {
        while (length) {
            const size_t count = storeSpan(source, offset, input, length);
            offset += count;
            input += count;
            length -= count;
        }
        while (used > capacity) remove(index.find(list.back().key));
    } catch (const std::bad_alloc&) {
        // 已成功写盘的区间不能再通过半更新的旧缓存读出。
        clearSource(source);
    }
}

void LRUCache::clear(CacheSourceId source) {
    std::lock_guard<std::mutex> guard(mutex);
    clearSource(source);
}

void LRUCache::setGameUpdate(bool updating) {
    std::lock_guard<std::mutex> guard(mutex);
    ++gameGeneration;
    updatingGame = updating;
    clearSource(gameSource);
}

CacheIndex::iterator LRUCache::findRange(CacheSourceId source, uint64_t offset) {
    const auto after = index.upper_bound({source, offset});
    if (after != index.begin()) {
        const auto before = std::prev(after);
        if (contains(before, source, offset)) return before;
    }
    return after;
}

bool LRUCache::contains(CacheIndex::const_iterator entry, CacheSourceId source, uint64_t offset) const {
    if (entry == index.end() || entry->first.first != source) return false;
    const uint64_t start = entry->first.second;
    return offset >= start && offset - start < entry->second->data.size();
}

size_t LRUCache::gapLength(CacheIndex::const_iterator next, CacheSourceId source, uint64_t offset, size_t length) const {
    if (next == index.end() || next->first.first != source) return length;
    return static_cast<size_t>(std::min<uint64_t>(length, next->first.second - offset));
}

void LRUCache::touch(CacheNodeList::iterator node) {
    list.splice(list.begin(), list, node);
}

size_t LRUCache::storeSpan(CacheSourceId source, uint64_t offset, const uint8_t* input, size_t length) {
    const auto entry = findRange(source, offset);
    if (contains(entry, source, offset)) {
        const auto node = entry->second;
        const size_t within = static_cast<size_t>(offset - entry->first.second);
        const size_t count = std::min(length, node->data.size() - within);
        std::memcpy(node->data.data() + within, input, count);
        touch(node);
        return count;
    }
    const size_t count = gapLength(entry, source, offset, length);
    insertGap(entry, {source, offset}, input, count);
    return count;
}

void LRUCache::insertGap(CacheIndex::iterator next, CacheKey key, const uint8_t* input, size_t length) {
    // 顺序写直接追加到相邻左节点，vector 可以复用已有容量。
    if (next != index.begin()) {
        const auto left = std::prev(next)->second;
        if (canAppend(*left, key, length)) {
            left->data.insert(left->data.end(), input, input + length);
            used += length;
            touch(left);
            mergeRight(left, next);
            return;
        }
    }
    // 两个容器均分配成功后才发布新节点，异常时临时链表自动回收。
    CacheNodeList pending;
    pending.emplace_front(key, input, length);
    index.emplace_hint(next, key, pending.begin());
    list.splice(list.begin(), pending);
    used += length;
    mergeRight(list.begin(), next);
}

bool LRUCache::canAppend(const CacheNode& left, CacheKey right, size_t length) const {
    const size_t limit = std::min(capacity, mergeLimit);
    return left.key.first == right.first && right.second - left.key.second == left.data.size() &&
           length <= limit && left.data.size() <= limit - length;
}

void LRUCache::mergeRight(CacheNodeList::iterator left, CacheIndex::iterator right) {
    if (right == index.end()) return;
    const auto node = right->second;
    if (!canAppend(*left, node->key, node->data.size())) return;
    left->data.insert(left->data.end(), node->data.begin(), node->data.end());
    list.erase(node);
    index.erase(right);
}

CacheIndex::iterator LRUCache::remove(CacheIndex::iterator entry) {
    used -= entry->second->data.size();
    list.erase(entry->second);
    return index.erase(entry);
}

void LRUCache::invalidate(CacheSourceId source, uint64_t offset, size_t length) {
    // 一笔写入大于整个缓存时，直接淘汰与它重叠的旧节点。
    auto entry = findRange(source, offset);
    while (entry != index.end() && entry->first.first == source) {
        const auto start = entry->first.second;
        if (start >= offset && start - offset >= length) break;
        entry = remove(entry);
    }
}

void LRUCache::clearSource(CacheSourceId source) {
    auto entry = index.lower_bound({source, 0});
    while (entry != index.end() && entry->first.first == source) entry = remove(entry);
}
