#pragma once
#include "base_volume.hpp"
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
                            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throwLastWin32Error("create writeback file (an existing file is never overwritten)");
    }
    return file;
}

class VolumeView {
public:
    VolumeView(std::unique_ptr<VolumeSource> source, const std::wstring& path)
        : base(std::move(source)) {
        LOG >> "initialize files stem=" >> path;
        data.value = createOverlayFile(path + L".rpd");
        LOG >> "created RPD stem=" >> path;
        try {
            DWORD returned;
            // RPD 直接使用虚拟盘偏移，稀疏标记让未写入的大段空洞节省磁盘空间。
            if (!DeviceIoControl(data.value, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr)) {
                throwLastWin32Error("enable sparse writeback");
            }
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

    std::unique_lock<std::mutex> tryAcquireLease() {
        return std::unique_lock<std::mutex>(leaseMutex, std::try_to_lock);
    }

    void read(uint64_t offset, uint8_t* output, uint32_t length, DiskRequest& request) {
        if (!healthy) {
            throw std::runtime_error("writeback requires inspection");
        }
        const uint64_t end = offset + length;
        // 每轮读到下一个索引边界，按顺序拼接回写和基础盘数据。
        // 回写是否有效由索引决定，写入的全零同样覆盖基础盘。
        auto it = nextRange(offset);
        while (offset < end) {
            const bool covered = it != ranges.end() && it->begin <= offset;
            uint64_t stop = end;
            if (it != ranges.end()) stop = std::min(end, covered ? it->end : it->begin);
            auto count = static_cast<uint32_t>(stop - offset);

            if (covered) {
                readAt(data.value, offset, output, count);
                request.io.writebackBytes += count;
                LOG.trace() >> "READ " >> request >> " source=RPD range=" >> ByteRange{offset, stop};
                ++it;
            } else {
                base.read(offset, output, count, request);
            }
            output += count;
            offset = stop;
        }
    }

    void write(uint64_t offset, const uint8_t* input, uint32_t length, DiskRequest& context) {
        if (!healthy) {
            throw std::runtime_error("writeback requires inspection");
        }
        if (!length) return;

        const ByteRange request{offset, offset + length};
        const auto first = nextRange(offset);
        const bool covered = first != ranges.end() && first->begin <= offset && request.end <= first->end;
        std::vector<ByteRange> merged;
        if (!covered) merged = withRange(request, context);

        Bytes previous(length);
        uint64_t nextNew = offset;
        forOverlaps(request, [&](uint64_t begin, DWORD count) {
            readAt(data.value, begin, previous.data() + (begin - offset), count);
            context.io.overwrittenBytes += count;
            if (nextNew < begin)
                LOG.trace() >> "WRITE " >> context >> " action=add range=" >> ByteRange{nextNew, begin};
            nextNew = begin + count;
            LOG.trace() >> "WRITE " >> context >> " action=overwrite range=" >> ByteRange{begin, nextNew};
        });
        if (nextNew < request.end)
            LOG.trace() >> "WRITE " >> context >> " action=add range=" >> ByteRange{nextNew, request.end};

        bool updatingIndex = false;
        try {
            // 整笔块请求写到 RPD 的同一偏移。数据和索引写成功后，才发布新增的有效范围。
            writeAt(data.value, offset, input, length);
            LOG.trace() >> "WRITE " >> context >> " target=RPD range=" >> request >> " result=OK";
            if (!covered) {
                updatingIndex = true;
                storeIndex(merged);
                ranges.swap(merged);
            }
            LOG.trace() >> "RPI " >> context >> " action=" >> (covered ? "unchanged" : "updated")
                        >> " entries=" >> ranges.size();
        } catch (...) {
            try {
                forOverlaps(request, [&](uint64_t begin, DWORD count) {
                    writeAt(data.value, begin, previous.data() + (begin - offset), count);
                });
                if (updatingIndex) storeIndex(ranges);
                LOG >> "WRITE rollback " >> context >> " result=OK";
            } catch (...) {
                healthy = false;
                LOG.error() >> "WRITE rollback " >> context >> " result=FAILED";
            }
            throw;
        }
    }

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
    }

private:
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

    void storeIndex(const std::vector<ByteRange>& entries) {
        if (entries.size() > MAXDWORD / sizeof(ByteRange)) {
            throw std::runtime_error("index too large");
        }
        writeAt(index.value, 0, entries.data(), static_cast<DWORD>(entries.size() * sizeof(ByteRange)));
        // 合并可能减少记录数，截掉旧索引多出来的尾部。
        if (!SetEndOfFile(index.value)) {
            throwLastWin32Error("set index length");
        }
    }

    static constexpr logging::Module LOG{"Server.Writeback"};
    BaseVolume base;
    Handle data{INVALID_HANDLE_VALUE};
    Handle index{INVALID_HANDLE_VALUE};
    // 按起点排序的内存索引，重叠和相邻区间均已合并。
    std::vector<ByteRange> ranges;
    bool healthy = true;
    std::mutex leaseMutex;
};
