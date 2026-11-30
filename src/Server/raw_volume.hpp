#pragma once
#include "base_volume.hpp"
#include <winioctl.h>

class RawVolume final : public VolumeSource {
public:
    explicit RawVolume(const std::wstring& drive)
        : volume(CreateFileW((LR"(\\.\)" + drive).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr)) {
        if (volume.value == INVALID_HANDLE_VALUE) {
            throwLastWin32Error("open volume for read (run as administrator)");
        }

        DWORD returned;
        GET_LENGTH_INFORMATION info{};
        if (!DeviceIoControl(volume.value, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                             &info, sizeof(info), &returned, nullptr)) {
            throwLastWin32Error("query volume length");
        }
        if (returned != sizeof(info) || info.Length.QuadPart <= 0) {
            throw std::runtime_error("invalid volume length response");
        }
        bytes = static_cast<uint64_t>(info.Length.QuadPart);

        DWORD sectorsPerCluster, logicalSector, availableClusters, totalClusters;
        if (!GetDiskFreeSpaceW((drive + L"\\").c_str(), &sectorsPerCluster, &logicalSector,
                               &availableClusters, &totalClusters)) {
            throwLastWin32Error("query volume sector size");
        }
        if (logicalSector != 512) {
            throw std::runtime_error("source volume must use 512-byte logical sectors");
        }

        // 允许读取卷尾扇区，读取范围由 BaseVolume 检查。
        if (!DeviceIoControl(volume.value, FSCTL_ALLOW_EXTENDED_DASD_IO, nullptr, 0,
                             nullptr, 0, &returned, nullptr)) {
            throwLastWin32Error("enable reads at the end of the volume");
        }
    }

    uint64_t length() const override { return bytes; }

    void read(uint64_t offset, uint8_t* output, uint32_t length) override {
        // 直接读卷使用了 FILE_FLAG_NO_BUFFERING，先用页对齐的缓冲区接收数据。
        auto freeBuffer = [](void* p) { VirtualFree(p, 0, MEM_RELEASE); };
        std::unique_ptr<void, decltype(freeBuffer)> buffer(
            VirtualAlloc(nullptr, length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), freeBuffer);
        if (!buffer) {
            throwLastWin32Error("allocate aligned read buffer");
        }
        readAt(volume.value, offset, buffer.get(), length);
        std::memcpy(output, buffer.get(), length);
    }

private:
    Handle volume;
    uint64_t bytes;
};
