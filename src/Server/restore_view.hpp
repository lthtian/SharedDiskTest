#pragma once
#include "disk_io.hpp"
#include "lru_cache.h"
#include "restore_ranges.hpp"
#include <map>
#include <mutex>

// 挂载同一还原点的客户机共享一张来源表及其引用的只读文件。
class RestoreView {
public:
    RestoreView(std::vector<RestoreRange> ranges, const std::map<uint64_t, std::wstring>& dataPaths)
        : ranges(std::move(ranges)) {
        std::map<uint64_t, uint64_t> requiredBytes;
        for (const auto& range : this->ranges) {
            if (range.pointId == 0 || range.pointId >= cacheNamespace)
                throw std::runtime_error("invalid restore point source id");
            requiredBytes[range.pointId] = range.end; // 来源表已排序，最后一段给出所需的最小文件长度。
        }
        for (const auto& entry : requiredBytes) {
            auto& file = files.try_emplace(entry.first, INVALID_HANDLE_VALUE).first->second;
            file.value = CreateFileW(dataPaths.at(entry.first).c_str(), GENERIC_READ, FILE_SHARE_READ,
                                     nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            if (file.value == INVALID_HANDLE_VALUE) throwLastWin32Error("open restore point data");
            LARGE_INTEGER size{};
            if (!GetFileSizeEx(file.value, &size)) throwLastWin32Error("get restore point data size");
            if (entry.second > static_cast<uint64_t>(size.QuadPart))
                throw std::runtime_error("restore range exceeds data file");
        }
    }

private:
    friend class VolumeView;
    friend class VolumeIo;
    static constexpr CacheSourceId cacheNamespace = uint64_t{1} << 63;

    // 将本次读取限制在同一来源内。返回 0 时，该段回退到基础卷。
    uint64_t sourceAt(uint64_t offset, uint64_t& end) const {
        auto next = std::lower_bound(ranges.begin(), ranges.end(), offset,
            [](const RestoreRange& range, uint64_t pos) { return range.end <= pos; });
        if (next == ranges.end()) return 0;
        if (offset < next->begin) {
            end = std::min(end, next->begin);
            return 0;
        }
        end = std::min(end, next->end);
        return next->pointId;
    }

    std::vector<RestoreRange> ranges;                   // 按虚拟盘偏移排列的已覆盖区间。
    std::map<uint64_t, Handle> files;                   // 按稳定的还原点 ID 打开的 RPD。
    std::once_flag bindOnce;                            // 所有挂载共享同一组磁盘完成端口关联。
    std::exception_ptr bindError;                       // 部分关联失败后禁止重复关联。
};
