#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>
#include "log.hpp"

using Bytes = std::vector<uint8_t>;

[[noreturn]] inline void throwWin32Error(DWORD code, const char* operation) {
    throw std::system_error(static_cast<int>(code), std::system_category(), operation);
}

[[noreturn]] inline void throwLastWin32Error(const char* operation) {
    throwWin32Error(GetLastError(), operation);
}

struct Winsock {
    Winsock() {
        WSADATA info{};
        if (WSAStartup(MAKEWORD(2, 2), &info) != 0) {
            throw std::runtime_error("WSAStartup failed");
        }
    }
    ~Winsock() { WSACleanup(); }
};
struct Handle {
    HANDLE value;
    explicit Handle(HANDLE h) : value(h) {}
    ~Handle() { if (value != INVALID_HANDLE_VALUE && value != nullptr) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};
struct Socket {
    SOCKET fd;
    explicit Socket(SOCKET s) : fd(s) {
        if (fd == INVALID_SOCKET) {
            throw std::runtime_error("socket unavailable");
        }
    }
    Socket(Socket&& other) noexcept : fd(other.fd) { other.fd = INVALID_SOCKET; }
    ~Socket() { if (fd != INVALID_SOCKET) closesocket(fd); }
    Socket(const Socket&) = delete;
    void write(const void* data, size_t len) const {
        auto p = static_cast<const char*>(data);
        while (len) {
            const int sent = send(fd, p, static_cast<int>(len), 0);
            if (sent <= 0) {
                throw std::runtime_error("socket send failed");
            }
            p += sent;
            len -= sent;
        }
    }
    void read(void* data, size_t len) const {
        auto p = static_cast<char*>(data);
        while (len) {
            const int received = recv(fd, p, static_cast<int>(len), 0);
            if (received <= 0) {
                throw std::runtime_error("peer disconnected or receive failed");
            }
            p += received;
            len -= received;
        }
    }
};
inline sockaddr_in endpoint(const char* ip, const char* port) {
    const std::string portText(port);
    if (portText.empty() || portText.size() > 5 || portText.find_first_not_of("0123456789") != std::string::npos) {
        throw std::runtime_error("invalid TCP port");
    }
    const int portNumber = std::stoi(portText);
    if (portNumber <= 0 || portNumber > 65535) {
        throw std::runtime_error("invalid TCP port");
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(portNumber));
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        throw std::runtime_error("expected numeric IPv4 address");
    }
    return addr;
}
inline void configureStream(const Socket& s) {
    BOOL on = TRUE;
    setsockopt(s.fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));

    // Release a half-open TCP session after link loss, while preserving its disk view.
    tcp_keepalive keepalive{1, 30000, 5000};
    DWORD returned;
    WSAIoctl(s.fd, SIO_KEEPALIVE_VALS, &keepalive, sizeof(keepalive), nullptr, 0, &returned, nullptr, nullptr);
}
inline Socket dial(const sockaddr_in& addr) {
    Socket s(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (connect(s.fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        throw std::runtime_error("could not connect to server");
    }
    configureStream(s);
    return s;
}

// NBD 整数按大端字节序传输，逐字节编解码保证两端对字段布局的理解一致。
inline void put(Bytes& b, uint64_t value, size_t width) {
    for (size_t i = width; i; --i) b.push_back(static_cast<uint8_t>(value >> (8 * (i - 1))));
}
inline uint64_t number(const uint8_t* p, size_t width) {
    uint64_t v = 0;
    for (size_t i = 0; i < width; ++i) v = (v << 8) | p[i];
    return v;
}
inline void sendBytes(const Socket& s, const Bytes& b) { s.write(b.data(), b.size()); }

namespace nbd {
constexpr uint64_t magic = 0x4e42444d41474943ULL, optionMagic = 0x49484156454f5054ULL;
constexpr uint64_t optionReply = 0x0003e889045565a9ULL;
constexpr uint32_t requestMagic = 0x25609513, replyMagic = 0x67446698;
constexpr uint32_t maxIo = 2 * 1024 * 1024;
constexpr uint16_t read = 0, write = 1, disconnect = 2, flush = 3;
// Demo 的自定义结束命令，沿用已挂盘的 TCP 连接并等待服务端确认。
constexpr uint16_t finishSession = 0xf101;
constexpr uint16_t reportStats = 0xf102, acceptsStatsV1 = 0x8000; // Demo 私有上报协议。
inline bool sendsPayload(uint16_t op) { return op == write || op == reportStats; }
constexpr uint16_t hasFlags = 1, readOnly = 2, sendFlush = 4;
constexpr uint16_t serverFlags = hasFlags | sendFlush;
constexpr uint32_t exportName = 1, abortOption = 2, go = 7;

inline const char* operationName(uint64_t op) {
    switch (op) {
    case read: return "READ";
    case write: return "WRITE";
    case disconnect: return "DISCONNECT";
    case flush: return "FLUSH";
    case finishSession: return "FINISH_SESSION";
    case reportStats: return "CLIENT_STATS";
    default: return "UNKNOWN";
    }
}
}

// Single outstanding request. Serial dispatch keeps write/flush ordering visible.
class RemoteDisk {
public:
    RemoteDisk(const sockaddr_in& addr, const std::string& name) : RemoteDisk(dial(addr), name) {}
    RemoteDisk(Socket connection, const std::string& name) : socket(std::move(connection)), exportName(name) {
        uint8_t hello[18];
        socket.read(hello, sizeof(hello));
        const auto handshakeFlags = static_cast<uint32_t>(number(hello + 16, 2));
        if (number(hello, 8) != nbd::magic || number(hello + 8, 8) != nbd::optionMagic ||
            !(handshakeFlags & 1)) {
            throw std::runtime_error("expected fixed-newstyle NBD");
        }
        const uint32_t options = handshakeFlags & 3;
        Bytes msg;
        put(msg, options, 4); put(msg, nbd::optionMagic, 8); put(msg, nbd::exportName, 4);
        put(msg, name.size(), 4); msg.insert(msg.end(), name.begin(), name.end());
        sendBytes(socket, msg);
        uint8_t info[10];
        socket.read(info, sizeof(info));
        byteSize = number(info, 8);
        flags = static_cast<uint16_t>(number(info + 8, 2));
        if (!(options & 2)) { uint8_t padding[124]; socket.read(padding, sizeof(padding)); }
        if (byteSize == 0 || byteSize % 512 != 0 || !(flags & nbd::hasFlags)) {
            throw std::runtime_error("invalid NBD export");
        }
    }

    uint64_t size() const { return byteSize; }
    const std::string& name() const { return exportName; }
    bool isReadOnly() const { return (flags & nbd::readOnly) != 0; }
    bool supportsFlush() const { return (flags & nbd::sendFlush) != 0; }
    bool supportsStats() const { return (flags & nbd::acceptsStatsV1) != 0; }
    SOCKET nativeSocket() const { return socket.fd; }

    // sequence 由客户端递增，服务端原样回传，用它核对回复对应的请求。
    uint32_t request(uint16_t op, uint64_t offset, void* data, uint32_t length) {
        constexpr logging::Module LOG{"Client.NBD"};
        Bytes h;
        put(h, nbd::requestMagic, 4); put(h, 0, 2); put(h, op, 2); put(h, ++sequence, 8);
        put(h, offset, 8); put(h, length, 4);
        if (op != nbd::flush)
            LOG.trace() >> nbd::operationName(op) >> " send req=" >> sequence >> " offset=" >> offset >> " bytes=" >> length;
        sendBytes(socket, h);
        if (nbd::sendsPayload(op)) socket.write(data, length);
        if (op == nbd::disconnect) return 0;
        uint8_t reply[16];
        socket.read(reply, sizeof(reply));
        if (number(reply, 4) != nbd::replyMagic || number(reply + 8, 8) != sequence) {
            throw std::runtime_error("invalid NBD reply");
        }
        auto err = static_cast<uint32_t>(number(reply + 4, 4));
        if (!err && op == nbd::read) socket.read(data, length);
        if (err) LOG.error() >> nbd::operationName(op) >> " reply req=" >> sequence >> " nbd_error=" >> err;
        else if (op != nbd::flush) LOG.trace() >> nbd::operationName(op) >> " reply req=" >> sequence >> " result=OK";
        return err;
    }

private:
    Socket socket;
    std::string exportName; // 握手选定的导出名。
    uint64_t byteSize;
    uint16_t flags;
    uint64_t sequence = 0;
};
