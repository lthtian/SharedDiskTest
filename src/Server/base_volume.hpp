#pragma once
#include "disk_io.hpp"
#include <memory>

// 只读数据源以卷内偏移寻址。真实卷和测试数据都通过这个接口供 BaseVolume 读取。
class VolumeSource {
public:
    virtual ~VolumeSource() = default;
    virtual uint64_t length() const = 0;
    virtual void read(uint64_t offset, uint8_t* output, uint32_t length) = 0;
};

// 为虚拟盘合成 MBR 和填充区，源卷内容从虚拟盘的 1 MiB 处开始。
class BaseVolume {
public:
    explicit BaseVolume(std::unique_ptr<VolumeSource> input) : source(std::move(input)) {
        const auto length = source->length();
        if (length == 0 || length % sectorSize != 0) {
            throw std::runtime_error("invalid volume length");
        }
        makeMbr(length);
        byteSize = partitionOffset + length;
    }

    uint64_t size() const { return byteSize; }

    void read(uint64_t offset, uint8_t* out, uint32_t length, DiskRequest& request) {
        constexpr logging::Module LOG{"Server.BaseVolume"};
        if (offset > byteSize || length > byteSize - offset) {
            throw std::runtime_error("read outside export");
        }
        if (offset % sectorSize != 0 || length % sectorSize != 0) {
            throw std::runtime_error("unaligned range read");
        }
        if (!length) return;

        if (offset < partitionOffset) {
            const auto headerBytes = static_cast<uint32_t>(
                std::min<uint64_t>(length, partitionOffset - offset));
            std::memset(out, 0, headerBytes);
            if (offset == 0) std::memcpy(out, mbr.data(), mbr.size());
            request.io.headerBytes += headerBytes;
            LOG.trace() >> "READ " >> request >> " source=synthetic_header offset=" >> offset >> " bytes=" >> headerBytes;
            offset += headerBytes;
            out += headerBytes;
            length -= headerBytes;
        }
        if (!length) return;

        // 越过虚拟盘头部后，把虚拟盘偏移换算成源卷内部的字节偏移。
        const uint64_t sourcePosition = offset - partitionOffset;
        source->read(sourcePosition, out, length);
        request.io.baseBytes += length;
        LOG.trace() >> "READ " >> request >> " source=base offset=" >> offset
                    >> " volume_offset=" >> sourcePosition >> " bytes=" >> length;
    }

private:
    void makeMbr(uint64_t length) {
        const auto startLba = static_cast<uint32_t>(partitionOffset / sectorSize);
        const uint64_t sectors = length / sectorSize;
        if (sectors > UINT32_MAX - startLba) {
            throw std::runtime_error("selected range does not fit the MBR layout");
        }
        const auto sectorCount = static_cast<uint32_t>(sectors);
        const uint32_t signature = 0x574E4244;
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
    static constexpr uint64_t partitionOffset = 1024 * 1024;
    std::unique_ptr<VolumeSource> source;
    std::array<uint8_t, sectorSize> mbr{};
    uint64_t byteSize;
};
