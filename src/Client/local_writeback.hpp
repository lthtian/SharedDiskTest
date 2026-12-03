#pragma once
#include "net.hpp"
#include <algorithm>
#include <array>
#include <bitset>
#include <cstring>
#include <map>
#include <new>
#include <optional>
#include <vector>

// ============================================================================
// LocalWriteback  |  管理客户机内存中的回写扇区与容量
// ============================================================================

// 每个挂盘会话独占一份回写。同一时刻允许多个读，写准备和提交独占回写。
class LocalWriteback {
public:
    static constexpr uint32_t sectorSize = 512;
    class Transfer;

    explicit LocalWriteback(uint64_t byteLimit) : sectorLimit(byteLimit / sectorSize) {}

    bool enabled() const { return sectorLimit != 0; }
    uint64_t usedBytes() const { return usedSectors * sectorSize; }
    size_t groupCount() const { return groups.size(); }

    uint32_t read(RemoteDisk& disk, uint64_t first, uint32_t count, uint8_t* data,
                  uint32_t& localBytes) const;
    uint32_t write(RemoteDisk& disk, uint64_t first, uint32_t count, uint8_t* data,
                   uint32_t& localBytes);

private:
    static constexpr uint32_t groupSize = 128; // 一组覆盖 64 KiB 的虚拟盘地址。
    using Sector = std::array<uint8_t, sectorSize>;
    using RequestMask = std::bitset<nbd::maxIo / sectorSize>; // 本笔请求中走本地的扇区。

    class Group {
    public:
        void read(uint32_t pos, uint32_t length, uint8_t* output, uint32_t offset, RequestMask& local) const {
            size_t index = rankBefore(pos);
            for (uint32_t i = 0; i < length; ++i) {
                if (!written[pos + i]) continue;
                std::memcpy(output + (offset + i) * sectorSize, data[index++].data(), sectorSize);
                local.set(offset + i);
            }
        }

        void prepareWrite(uint32_t pos, uint32_t length, uint32_t offset, uint64_t& available, RequestMask& local) {
            size_t added = 0;
            for (uint32_t i = 0; i < length; ++i) {
                if (!written[pos + i]) {
                    if (!available) continue;
                    --available;
                    ++added;
                }
                local.set(offset + i);
            }
            const size_t needed = data.size() + added;
            if (needed > data.capacity()) {
                const size_t growth = std::min<size_t>(groupSize, data.capacity() + data.capacity() / 2);
                data.reserve(std::max(needed, growth));
            }
        }

        void commitWrite(uint32_t pos, uint32_t length, const uint8_t* input, uint32_t offset,
                         const RequestMask& local) {
            uint32_t i = 0;
            while (i < length) {
                if (!local[offset + i]) {
                    ++i;
                    continue;
                }
                const uint32_t start = i;
                while (i < length && local[offset + i]) ++i;
                storeRun(pos + start, i - start, input + (offset + start) * sectorSize);
            }
        }

    private:
        // 保留 pos 之前的位再计数，就是该位置在紧凑数组中的下标。
        size_t rankBefore(uint32_t pos) const { return (written << (groupSize - pos)).count(); }

        void storeRun(uint32_t pos, uint32_t length, const uint8_t* input) {
            const size_t index = rankBefore(pos);
            const size_t existing = rankBefore(pos + length) - index;
            if (existing < length) {
                // 整段都会被覆盖。一次让出新增扇区的位置，段外的旧数据只移动一次。
                data.insert(data.begin() + index, length - existing, Sector{});
                for (uint32_t i = 0; i < length; ++i) written.set(pos + i);
            }
            std::memcpy(data.data() + index, input, length * sectorSize);
        }

        std::bitset<groupSize> written; // 已保存在本组的扇区位置。
        std::vector<Sector> data;       // 按组内扇区号升序紧凑保存的实际数据。
    };
    using GroupMap = std::map<uint64_t, Group>;

    // pos 是组内扇区号，offset 是同一扇区在本次请求中的位置。
    template<class Visitor>
    static void visitGroups(uint64_t first, uint32_t count, Visitor visit) {
        for (uint32_t offset = 0; offset < count; ) {
            const uint64_t lba = first + offset;
            const auto pos = static_cast<uint32_t>(lba % groupSize);
            const auto length = std::min(count - offset, groupSize - pos);
            visit(lba / groupSize, pos, offset, length);
            offset += length;
        }
    }

    const uint64_t sectorLimit; // 按有效数据容量折算的扇区数上限。
    uint64_t usedSectors = 0;   // 所有组已提交的不同扇区总数。
    GroupMap groups;            // 组号到本次挂盘私有回写数据的映射。
};

// ============================================================================
// LocalWriteback::Transfer  |  将单笔请求拆成本地与远端区间
// ============================================================================

// 保留一笔请求的扇区选择和待提交数据，跨多个网络回复时仍可继续。
class LocalWriteback::Transfer {
public:
    struct RemoteRange {
        uint64_t offset;
        uint8_t* data;
        uint32_t length;
    };

    Transfer(uint64_t first, uint32_t count, uint8_t* data)
        : first(first), count(count), data(data) {}

    void prepareRead(const LocalWriteback& overlay) {
        visitGroups(first, count, [&](uint64_t id, uint32_t pos, uint32_t offset, uint32_t length) {
            auto it = overlay.groups.find(id);
            if (it != overlay.groups.end())
                it->second.read(pos, length, data, offset, local);
        });
    }

    uint32_t prepareWrite(LocalWriteback& overlay) {
        available = overlay.sectorLimit - overlay.usedSectors;
        try {
            visitGroups(first, count, [&](uint64_t id, uint32_t pos, uint32_t offset, uint32_t length) {
                auto it = overlay.groups.find(id);
                if (it != overlay.groups.end()) {
                    it->second.prepareWrite(pos, length, offset, available, local);
                } else if (available) {
                    if (!newGroups) newGroups.emplace();
                    auto added = newGroups->try_emplace(newGroups->end(), id);
                    added->second.prepareWrite(pos, length, offset, available, local);
                }
            });
        } catch (const std::bad_alloc&) {
            return 12; // NBD ENOMEM
        }
        return 0;
    }

    std::optional<RemoteRange> nextRemote() {
        while (cursor < count && local[cursor]) ++cursor;
        if (cursor == count) return {};
        const uint32_t start = cursor;
        while (cursor < count && !local[cursor]) ++cursor;
        return RemoteRange{(first + start) * sectorSize, data + start * sectorSize,
                           (cursor - start) * sectorSize};
    }

    void commitWrite(LocalWriteback& overlay) {
        // 全部远端区间成功后才发布本地修改，提交所需的内存已经预留。
        if (newGroups) overlay.groups.merge(*newGroups);
        visitGroups(first, count, [&](uint64_t id, uint32_t pos, uint32_t offset, uint32_t length) {
            auto it = overlay.groups.find(id);
            if (it != overlay.groups.end())
                it->second.commitWrite(pos, length, data, offset, local);
        });
        overlay.usedSectors = overlay.sectorLimit - available;
    }

    uint32_t localBytes() const { return static_cast<uint32_t>(local.count()) * sectorSize; }

    uint32_t transferRemote(RemoteDisk& disk, uint16_t op) {
        while (auto range = nextRemote()) {
            const auto error = disk.request(op, range->offset, range->data, range->length);
            if (error) return error;
        }
        return 0;
    }

private:
    uint64_t first;                    // 虚拟盘起始扇区。
    uint32_t count;                    // 本请求的总扇区数。
    uint8_t* data;                     // 调用方持有的整笔数据。
    RequestMask local;                 // 已选定在客户端处理的扇区。
    uint32_t cursor = 0;               // 下一个待检查的远端区间。
    uint64_t available = 0;            // 待提交写入之后的剩余额度。
    std::optional<GroupMap> newGroups; // 写成功前暂存的新组。
};

// ============================================================================
// LocalWriteback  |  同步读写入口
// ============================================================================

inline uint32_t LocalWriteback::read(RemoteDisk& disk, uint64_t first, uint32_t count, uint8_t* data,
                                     uint32_t& localBytes) const {
    Transfer transfer(first, count, data);
    transfer.prepareRead(*this);
    const auto error = transfer.transferRemote(disk, nbd::read);
    localBytes = error ? 0 : transfer.localBytes();
    return error;
}

inline uint32_t LocalWriteback::write(RemoteDisk& disk, uint64_t first, uint32_t count, uint8_t* data,
                                      uint32_t& localBytes) {
    localBytes = 0;
    Transfer transfer(first, count, data);
    auto error = transfer.prepareWrite(*this);
    if (error) return error;
    error = transfer.transferRemote(disk, nbd::write);
    if (error) return error;
    transfer.commitWrite(*this);
    localBytes = transfer.localBytes();
    return 0;
}
