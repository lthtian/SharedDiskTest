#pragma once
#include "base_volume.hpp"
#include "restore_view.hpp"
#include <functional>
#include <winioctl.h>

inline void markForDeletion(HANDLE file, bool remove) {
    FILE_DISPOSITION_INFO info{};
    info.DeleteFile = remove;
    if (!SetFileInformationByHandle(file, FileDispositionInfo, &info, sizeof(info))) {
        throwLastWin32Error("set overlay disposition");
    }
}

inline HANDLE openOverlayFile(const std::wstring& path, DWORD disposition) {
    auto file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ,
                            nullptr, disposition, FILE_FLAG_OVERLAPPED, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throwLastWin32Error("open writeback file");
    }
    return file;
}

class VolumeView {
public:
    VolumeView(std::unique_ptr<VolumeSource> source, const std::wstring& path,
               std::shared_ptr<LRUCache> lruCache, CacheSourceId privateSource,
               std::shared_ptr<RestoreView> restore = {}, std::function<void()> onFirstWrite = {},
               bool resume = false)
        : base(std::move(source)), cache(std::move(lruCache)), writebackSource(privateSource),
          stem(path), restore(std::move(restore)), onFirstWrite(std::move(onFirstWrite)) {
        if (!privateSource || privateSource >= RestoreView::cacheNamespace)
            throw std::runtime_error("invalid private cache source");
        if (this->restore && !this->restore->ranges.empty() && this->restore->ranges.back().end > size())
            throw std::runtime_error("restore view exceeds exported disk");
        if (resume) resumeOverlay();
        else if (!this->onFirstWrite) createOverlay();
    }

    ~VolumeView() { cache->clear(writebackSource); }

    uint64_t size() const { return base.size(); }


    void flush() {
        if (!healthy) {
            throw std::runtime_error("writeback requires inspection");
        }
        if (data.value == INVALID_HANDLE_VALUE) return; // 超管只读挂载时尚无临时文件。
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

    void createOverlay() {
        // 先记父点。进程在新建两个空文件之间退出时，启动恢复仍能识别这轮回写。
        if (onFirstWrite) onFirstWrite();
        Handle rpd{openOverlayFile(stem + L".rpd", CREATE_NEW)};
        Handle rpi{INVALID_HANDLE_VALUE};
        try {
            initializeDiskControl(rpd.value, FSCTL_SET_SPARSE);
            rpi.value = openOverlayFile(stem + L".rpi", CREATE_NEW);
        } catch (...) {
            if (rpi.value != INVALID_HANDLE_VALUE) markForDeletion(rpi.value, true);
            markForDeletion(rpd.value, true);
            throw;
        }
        data.value = std::exchange(rpd.value, INVALID_HANDLE_VALUE);
        index.value = std::exchange(rpi.value, INVALID_HANDLE_VALUE);
        LOG >> "created writeback files stem=" >> stem;
    }

    void resumeOverlay() {
        data.value = openOverlayFile(stem + L".rpd", OPEN_EXISTING);
        ranges = readWritebackRanges(stem + L".rpi");
        LARGE_INTEGER length{};
        if (!GetFileSizeEx(data.value, &length)) throwLastWin32Error("get writeback length");
        if (!ranges.empty() && (ranges.back().end > size() ||
                                ranges.back().end > static_cast<uint64_t>(length.QuadPart)))
            throw std::runtime_error("writeback range exceeds disk or data file");
        index.value = openOverlayFile(stem + L".rpi", OPEN_EXISTING);
        LOG >> "resumed writeback files stem=" >> stem >> " ranges=" >> ranges.size();
    }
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
    std::wstring stem;                   // 此客户机回写文件的共同路径前缀。
    std::shared_ptr<RestoreView> restore; // 挂盘时固定的还原点视图，可为空。
    std::function<void()> onFirstWrite;   // 首次创建超管回写时登记父点。
    Handle data{INVALID_HANDLE_VALUE};
    Handle index{INVALID_HANDLE_VALUE};
    // 按起点排序的内存索引，重叠和相邻区间均已合并。
    std::vector<ByteRange> ranges;
    bool healthy = true;
    std::once_flag bindBaseOnce;        // 基础卷在首次请求时关联。
    std::once_flag bindOverlayOnce;     // 临时文件在创建或重开后关联。
    std::exception_ptr bindOverlayError; // 保留部分关联失败，避免重试同一组句柄。
};
