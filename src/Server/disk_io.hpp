#pragma once
#include "net.hpp"

inline void seekFile(HANDLE file, uint64_t offset) {
    LARGE_INTEGER where{};
    where.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(file, where, nullptr, FILE_BEGIN)) {
        throwLastWin32Error("seek");
    }
}

// 只用于设备初始化。重叠句柄上的 IOCTL 也必须使用有效的 OVERLAPPED。
inline DWORD initializeDiskControl(HANDLE file, DWORD code, void* output = nullptr, DWORD size = 0) {
    Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!event.value) throwLastWin32Error("create disk control event");
    OVERLAPPED pending{};
    pending.hEvent = event.value;
    DWORD bytes = 0;
    if (!DeviceIoControl(file, code, nullptr, 0, output, size, &bytes, &pending)) {
        const DWORD error = GetLastError();
        if (error != ERROR_IO_PENDING) throwWin32Error(error, "initialize disk control");
        if (!GetOverlappedResult(file, &pending, &bytes, TRUE))
            throwLastWin32Error("complete disk control");
    }
    return bytes;
}

struct DiskRequest {
    const std::string& peer;
    const std::string& exportName;
    uint64_t id;
    unsigned peerPort;
    logging::IoDetails io{};

    friend std::ostream& operator<<(std::ostream& out, const DiskRequest& request) {
        return out << "ip=" << request.peer << " peer_port=" << request.peerPort
                   << " export=" << request.exportName << " req=" << request.id;
    }
};

