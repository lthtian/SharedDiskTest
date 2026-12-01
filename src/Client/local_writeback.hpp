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

// 每个挂盘会话独占一份回写，由 MappingSession 串行分派请求。
class LocalWriteback {
public:
    static constexpr uint32_t sectorSize = 512;

    explicit LocalWriteback(uint64_t byteLimit) : sectorLimit(byteLimit / sectorSize) {}

    bool enabled() const { return sectorLimit != 0; }
    uint64_t usedBytes() const { return usedSectors * sectorSize; }
    size_t groupCount() const { return groups.size(); }

    uint32_t read(RemoteDisk& disk, uint64_t first, uint32_t count, uint8_t* data,
                  uint32_t& localBytes) const {
        RequestMask local;
        visitGroups(first, count, [&](uint64_t id, uint32_t pos, uint32_t offset, uint32_t length) {
            auto it = groups.find(id);
            if (it != groups.end())
                it->second.read(pos, length, data, offset, local);
        });
        return transferRemote(disk, nbd::read, first, count, data, local, localBytes);
    }

    uint32_t write(RemoteDisk& disk, uint64_t first, uint32_t count, uint8_t* data,
                   uint32_t& localBytes) {
        localBytes = 0;
        RequestMask local;
        std::optional<GroupMap> newGroups;
        uint64_t available = sectorLimit - usedSectors;
        try {
            // 新组先单独持有。已有组只预留空间，此时读取仍能看到原来的数据。
            visitGroups(first, count, [&](uint64_t id, uint32_t pos, uint32_t offset, uint32_t length) {
                auto it = groups.find(id);
                if (it != groups.end()) {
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

        const auto error = transferRemote(disk, nbd::write, first, count, data, local, localBytes);
        if (error) return error;

        // 所有远端写成功后才发布本地数据和额度。提交所需的节点和数据空间均已备齐。
        if (newGroups) groups.merge(*newGroups);
        visitGroups(first, count, [&](uint64_t id, uint32_t pos, uint32_t offset, uint32_t length) {
            auto it = groups.find(id);
            if (it != groups.end())
                it->second.commitWrite(pos, length, data, offset, local);
        });
        usedSectors = sectorLimit - available;
        return 0;
    }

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

    // 只转发本笔请求中连续的远端扇区。即使跨越组边界也合成一个 NBD 请求。
    static uint32_t transferRemote(RemoteDisk& disk, uint16_t op, uint64_t first, uint32_t count,
                                   uint8_t* data, const RequestMask& local, uint32_t& localBytes) {
        localBytes = 0;
        uint32_t remoteSectors = 0;
        uint32_t i = 0;
        while (i < count) {
            if (local[i]) {
                ++i;
                continue;
            }
            const uint32_t start = i;
            while (i < count && !local[i]) ++i;
            const auto error = disk.request(op, (first + start) * sectorSize,
                                            data + start * sectorSize, (i - start) * sectorSize);
            if (error) return error;
            remoteSectors += i - start;
        }
        localBytes = (count - remoteSectors) * sectorSize;
        return 0;
    }

    const uint64_t sectorLimit; // 按有效数据容量折算的扇区数上限。
    uint64_t usedSectors = 0;   // 所有组已提交的不同扇区总数。
    GroupMap groups;            // 组号到本次挂盘私有回写数据的映射。
};
