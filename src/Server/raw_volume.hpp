#pragma once
#include "base_volume.hpp"
#include <winioctl.h>

class RawVolume final : public VolumeSource {
public:
    explicit RawVolume(const std::wstring& drive)
        : volume(CreateFileW((LR"(\\.\)" + drive).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED, nullptr)) {
        if (volume.value == INVALID_HANDLE_VALUE) {
            throwLastWin32Error("open volume for read (run as administrator)");
        }

        GET_LENGTH_INFORMATION info{};
        const auto returned = initializeDiskControl(volume.value, IOCTL_DISK_GET_LENGTH_INFO, &info, sizeof(info));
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
        initializeDiskControl(volume.value, FSCTL_ALLOW_EXTENDED_DASD_IO);
    }

    uint64_t length() const override { return bytes; }

    HANDLE overlappedHandle() const override { return volume.value; }

private:
    Handle volume;
    uint64_t bytes;
};
