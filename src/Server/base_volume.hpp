#pragma once
#include "disk_io.hpp"
#include <memory>

// 数据源二选一：磁盘卷提供重叠句柄，内存等没有句柄的数据源实现 read。
class VolumeSource {
public:
    virtual ~VolumeSource() = default;
    virtual uint64_t length() const = 0;
    virtual HANDLE overlappedHandle() const { return INVALID_HANDLE_VALUE; }
    virtual void read(uint64_t, uint8_t*, uint32_t) {
        throw std::logic_error("volume source has no synchronous reader");
    }
};

// 为虚拟盘合成 MBR 和填充区，源卷内容从虚拟盘的 1 MiB 处开始。
class BaseVolume {
public:
    static constexpr uint32_t imageSignature = 0x574E4244;
    static constexpr uint32_t gameSignature = 0x474E4244;

    explicit BaseVolume(std::unique_ptr<VolumeSource> input, uint32_t signature = imageSignature)
        : source(std::move(input)) {
        const auto length = source->length();
        if (length == 0 || length % sectorSize != 0) {
            throw std::runtime_error("invalid volume length");
        }
        makeMbr(length, signature);
        byteSize = partitionOffset + length;
    }

    uint64_t size() const { return byteSize; }

    VolumeSource& backing() const { return *source; }
    static constexpr uint64_t partitionOffset = 1024 * 1024;

    void readHeader(uint64_t offset, uint8_t* out, uint32_t length) const {
        std::memset(out, 0, length);
        if (offset < mbr.size()) {
            std::memcpy(out, mbr.data() + offset, std::min<uint64_t>(length, mbr.size() - offset));
        }
    }

private:
    void makeMbr(uint64_t length, uint32_t signature) {
        const auto startLba = static_cast<uint32_t>(partitionOffset / sectorSize);
        const uint64_t sectors = length / sectorSize;
        if (sectors > UINT32_MAX - startLba) {
            throw std::runtime_error("selected range does not fit the MBR layout");
        }
        const auto sectorCount = static_cast<uint32_t>(sectors);
        std::memcpy(mbr.data() + 440, &signature, sizeof(signature));

        uint8_t* entry = mbr.data() + 446;
        entry[1] = 0x20;
        entry[2] = 0x21;
        entry[4] = 0x07;
        entry[5] = 0xFE;
        entry[6] = 0xFF;
        entry[7] = 0xFF;
        // The MBR fields are little-endian on the x64 Windows build.
        std::memcpy(entry + 8, &startLba, sizeof(startLba));
        std::memcpy(entry + 12, &sectorCount, sizeof(sectorCount));
        mbr[510] = 0x55;
        mbr[511] = 0xAA;
    }

    static constexpr uint32_t sectorSize = 512;
    std::unique_ptr<VolumeSource> source;
    std::array<uint8_t, sectorSize> mbr{};
    uint64_t byteSize;
};
