#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <vector>

// RPI 和 RPV 都使用半开区间及虚拟盘字节偏移。Windows x64 以小端序保存各字段。
struct ByteRange {
    uint64_t begin;
    uint64_t end;

    friend std::ostream& operator<<(std::ostream& out, ByteRange range) {
        return out << '[' << range.begin << ',' << range.end << ')';
    }
};
static_assert(sizeof(ByteRange) == 16, "RPI stores pairs of uint64 offsets");

struct RestoreRange {
    uint64_t begin;
    uint64_t end;
    uint64_t pointId;   // 在该还原点的 RPD 中按相同字节偏移读取。
};
static_assert(sizeof(RestoreRange) == 24, "RPV stores three uint64 values per range");

namespace restore_range_detail {
inline void checkRange(uint64_t begin, uint64_t end, uint64_t previousEnd) {
    if (begin >= end || begin < previousEnd || begin % 512 || end % 512) {
        throw std::runtime_error("invalid or overlapping sector range");
    }
}

// RPV 文件头为 8 字节格式标识（含版本号）加 uint64_t 记录数，后接 RestoreRange 数组。
constexpr std::array<char, 8> signature = {'S', 'D', 'T', 'R', 'P', 'V', 1, 0};

template<class Range>
std::vector<Range> readEntries(std::ifstream& file, uint64_t bytes) {
    if (bytes % sizeof(Range) != 0) throw std::runtime_error("incomplete range record");
    std::vector<Range> ranges(static_cast<size_t>(bytes / sizeof(Range)));
    if (bytes != 0 && !file.read(reinterpret_cast<char*>(ranges.data()), static_cast<std::streamsize>(bytes))) {
        throw std::runtime_error("cannot read range records");
    }
    return ranges;
}
} // namespace restore_range_detail

inline void validateWritebackRanges(const std::vector<ByteRange>& ranges) {
    uint64_t previousEnd = 0;
    for (const auto& range : ranges) {
        restore_range_detail::checkRange(range.begin, range.end, previousEnd);
        previousEnd = range.end;
    }
}

inline void validateRestoreRanges(const std::vector<RestoreRange>& ranges) {
    uint64_t previousEnd = 0;
    for (const auto& range : ranges) {
        restore_range_detail::checkRange(range.begin, range.end, previousEnd);
        if (range.pointId == 0) throw std::runtime_error("invalid restore point in RPV");
        previousEnd = range.end;
    }
}

inline std::vector<ByteRange> readWritebackRanges(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamoff length = file.tellg();
    if (length < 0 || !file.seekg(0)) throw std::runtime_error("cannot open RPI");
    auto ranges = restore_range_detail::readEntries<ByteRange>(file, static_cast<uint64_t>(length));
    validateWritebackRanges(ranges);
    return ranges;
}

inline std::vector<RestoreRange> readRestoreRanges(const std::filesystem::path& path) {
    using namespace restore_range_detail;
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamoff length = file.tellg();
    if (length < 0 || !file.seekg(0)) throw std::runtime_error("cannot open RPV");

    std::array<char, 8> magic{};
    uint64_t count = 0;
    file.read(magic.data(), magic.size());
    file.read(reinterpret_cast<char*>(&count), sizeof(count));
    if (!file || magic != signature) throw std::runtime_error("invalid RPV header");
    const uint64_t bytes = static_cast<uint64_t>(length) - magic.size() - sizeof(count);
    if (count != bytes / sizeof(RestoreRange)) throw std::runtime_error("incorrect RPV record count");
    auto ranges = readEntries<RestoreRange>(file, bytes);
    validateRestoreRanges(ranges);
    return ranges;
}

inline void writeRestoreRanges(const std::filesystem::path& path, const std::vector<RestoreRange>& ranges) {
    validateRestoreRanges(ranges);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    const auto& magic = restore_range_detail::signature;
    const uint64_t count = ranges.size();
    file.write(magic.data(), magic.size());
    file.write(reinterpret_cast<const char*>(&count), sizeof(count));
    if (!ranges.empty()) {
        file.write(reinterpret_cast<const char*>(ranges.data()), static_cast<std::streamsize>(ranges.size() * sizeof(RestoreRange)));
    }
    file.close();
    if (!file) throw std::runtime_error("cannot write RPV");
}

inline std::vector<RestoreRange> mergeRestoreRanges(const std::vector<RestoreRange>& parent,
                                                    const std::vector<ByteRange>& writes, uint64_t pointId) {
    validateRestoreRanges(parent);
    validateWritebackRanges(writes);
    if (pointId == 0) throw std::runtime_error("invalid new restore point ID");

    std::vector<RestoreRange> result;
    auto append = [&](RestoreRange part) {
        if (!result.empty() && result.back().pointId == part.pointId && result.back().end == part.begin) {
            result.back().end = part.end;
        } else {
            result.push_back(part);
        }
    };

    auto source = parent.begin();
    uint64_t previousWriteEnd = 0;
    // 两个新写入区间之间只保留父视图的可见部分。跨过 limit 的父区间留给下一轮。
    auto appendParentUntil = [&](uint64_t limit) {
        while (source != parent.end() && source->begin < limit) {
            const uint64_t begin = (std::max)(source->begin, previousWriteEnd);
            const uint64_t end = (std::min)(source->end, limit);
            if (begin < end) append({begin, end, source->pointId});
            if (source->end > limit) break;
            ++source;
        }
    };
    for (const auto& write : writes) {
        appendParentUntil(write.begin);
        append({write.begin, write.end, pointId});
        previousWriteEnd = write.end;
    }
    appendParentUntil((std::numeric_limits<uint64_t>::max)());
    return result;
}
