#pragma once
#include "net.hpp"

inline void seekFile(HANDLE file, uint64_t offset) {
    LARGE_INTEGER where{};
    where.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(file, where, nullptr, FILE_BEGIN)) {
        throwLastWin32Error("seek");
    }
}
inline void readAt(HANDLE file, uint64_t pos, void* data, DWORD size) {
    seekFile(file, pos);
    DWORD bytesRead = 0;
    if (!ReadFile(file, data, size, &bytesRead, nullptr)) {
        throwLastWin32Error("read image");
    }
    if (bytesRead != size) {
        throw std::runtime_error("short image read");
    }
}
inline void writeAt(HANDLE file, uint64_t pos, const void* data, DWORD size) {
    seekFile(file, pos);
    DWORD bytesWritten = 0;
    if (!WriteFile(file, data, size, &bytesWritten, nullptr)) {
        throwLastWin32Error("write overlay");
    }
    if (bytesWritten != size) {
        throw std::runtime_error("short overlay write");
    }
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

