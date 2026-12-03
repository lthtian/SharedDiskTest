#pragma once
#include "base_volume.hpp"
#include "lru_cache.h"
#include <mutex>
#include <winioctl.h>

// RPI 的每项是虚拟磁盘上的字节区间 [begin, end)，包含起点，排除终点。
struct ByteRange {
    uint64_t begin;
    uint64_t end;

    friend std::ostream& operator<<(std::ostream& out, ByteRange range) {
        return out << '[' << range.begin << ',' << range.end << ')';
    }
};
static_assert(sizeof(ByteRange) == 16, "RPI uses pairs of little-endian uint64 offsets");

inline void markForDeletion(HANDLE file, bool remove) {
    FILE_DISPOSITION_INFO info{};
    info.DeleteFile = remove;
    if (!SetFileInformationByHandle(file, FileDispositionInfo, &info, sizeof(info))) {
        throwLastWin32Error("set overlay disposition");
    }
}

inline HANDLE createOverlayFile(const std::wstring& path) {
    auto file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ,
                            nullptr, CREATE_NEW, FILE_FLAG_OVERLAPPED, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throwLastWin32Error("create writeback file (an existing file is never overwritten)");
    }
    return file;
}

class VolumeView {
public:
    VolumeView(std::unique_ptr<VolumeSource> source, const std::wstring& path,
               std::shared_ptr<LRUCache> lruCache, CacheSourceId privateSource)
        : base(std::move(source)), cache(std::move(lruCache)), writebackSource(privateSource) {
        LOG >> "initialize files stem=" >> path;
        data.value = createOverlayFile(path + L".rpd");
        LOG >> "created RPD stem=" >> path;
        try {
            // RPD 直接使用虚拟盘偏移，稀疏标记让未写入的大段空洞节省磁盘空间。
            initializeDiskControl(data.value, FSCTL_SET_SPARSE);
            LOG >> "enabled sparse RPD stem=" >> path;
            index.value = createOverlayFile(path + L".rpi");
            LOG >> "created empty RPI stem=" >> path;
        } catch (...) {
            markForDeletion(data.value, true);
            LOG >> "initialization rollback marked RPD for deletion stem=" >> path;
            throw;
        }
    }

    uint64_t size() const { return base.size(); }


    void flush() {
        if (!healthy) {
            throw std::runtime_error("writeback requires inspection");
        }
        // 收到客户机的 FLUSH 后，先刷回写数据，再刷区间索引。
        if (!FlushFileBuffers(data.value)) {
            throwLastWin32Error("flush RPD");
        }
        if (!FlushFileBuffers(index.value)) {
            throwLastWin32Error("flush RPI");
        }
    }

    void discard(const DiskRequest& request) {
        LOG >> "delete writeback files " >> request;
        // 两个文件都标记成功后再关闭句柄。第二个标记失败时，撤销第一个。
        markForDeletion(index.value, true);
        try {
            markForDeletion(data.value, true);
        } catch (...) {
            markForDeletion(index.value, false);
            LOG >> "cancelled RPI deletion " >> request;
            throw;
        }
        const DWORD indexError = CloseHandle(index.value) ? ERROR_SUCCESS : GetLastError();
        if (!indexError) index.value = INVALID_HANDLE_VALUE;
        const DWORD dataError = CloseHandle(data.value) ? ERROR_SUCCESS : GetLastError();
        if (!dataError) data.value = INVALID_HANDLE_VALUE;

        if (indexError) LOG.error() >> "DELETE " >> request >> " file=RPI close_error=" >> indexError;
        else LOG >> "DELETE " >> request >> " file=RPI result=marked_and_closed";
        if (dataError) LOG.error() >> "DELETE " >> request >> " file=RPD close_error=" >> dataError;
        else LOG >> "DELETE " >> request >> " file=RPD result=marked_and_closed";
        if (indexError || dataError) {
            healthy = false;
            throw std::system_error(indexError ? indexError : dataError, std::system_category(), "close writeback files");
        }
        cache->clear(writebackSource);
    }

private:
    friend class VolumeIo;
    // 找到包含 pos 的区间，或排在 pos 后面的第一个区间。
    std::vector<ByteRange>::const_iterator nextRange(uint64_t pos) const {
        return std::lower_bound(ranges.begin(), ranges.end(), pos,
            [](const ByteRange& r, uint64_t p) { return r.end <= p; });
    }

    // 合并重叠或首尾相接的区间，再把合并结果放回原来的排序位置。
    std::vector<ByteRange> withRange(ByteRange added, DiskRequest& request) const {
        auto first = std::lower_bound(ranges.cbegin(), ranges.cend(), added.begin,
            [](const ByteRange& range, uint64_t pos) { return range.end < pos; });

        auto last = first;
        while (last != ranges.cend() && last->begin <= added.end) {
            added.begin = std::min(added.begin, last->begin);
            added.end = std::max(added.end, last->end);
            ++last;
        }
        request.io.indexMerges = first != last;
        LOG.trace() >> "RPI plan " >> request >> " action=" >> (first == last ? "insert" : "merge")
                    >> " range=" >> added >> " previous_entries=" >> (last - first);

        std::vector<ByteRange> result(ranges.cbegin(), first);
        result.push_back(added);
        result.insert(result.end(), last, ranges.cend());
        return result;
    }

    // 写入可能失败，只备份本次会覆盖、且已被旧索引标为有效的字节。
    template<class Copy>
    void forOverlaps(ByteRange request, Copy copy) const {
        for (auto it = nextRange(request.begin); it != ranges.end() && it->begin < request.end; ++it) {
            const auto begin = std::max(it->begin, request.begin);
            const auto end = std::min(it->end, request.end);
            copy(begin, static_cast<DWORD>(end - begin));
        }
    }


    static constexpr logging::Module LOG{"Server.Writeback"};
    BaseVolume base;
    std::shared_ptr<LRUCache> cache;        // 所有客户机及基础卷共用的缓存。
    const CacheSourceId writebackSource; // 本次私有回写的缓存标识，重连时随视图复用。
    Handle data{INVALID_HANDLE_VALUE};
    Handle index{INVALID_HANDLE_VALUE};
    // 按起点排序的内存索引，重叠和相邻区间均已合并。
    std::vector<ByteRange> ranges;
    bool healthy = true;
    std::once_flag bindOnce;            // 首次请求时将该视图的文件句柄关联到磁盘端口。
    std::exception_ptr bindError;       // 保留关联失败结果，防止重试已部分关联的句柄。
};
