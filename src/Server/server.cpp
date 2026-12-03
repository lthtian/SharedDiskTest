#include "nbd_server.hpp"
#include "raw_volume.hpp"
#include "lru_cache.h"
#include <charconv>

static constexpr logging::Module LOG{"Server.NBD"};

// 控制台回调只唤醒主线程，由主线程按顺序关闭两个 IOCP。
static Handle stopEvent{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
static BOOL WINAPI stopServer(DWORD signal) {
    if (signal != CTRL_C_EVENT && signal != CTRL_BREAK_EVENT) return FALSE;
    return SetEvent(stopEvent.value);
}

static std::wstring driveName(std::wstring drive) {
    if (drive.size() != 2 || drive[1] != L':') {
        throw std::runtime_error("expected drive letter, e.g. F:");
    }
    if (drive[0] >= L'a' && drive[0] <= L'z') drive[0] -= L'a' - L'A';
    if (drive[0] < L'A' || drive[0] > L'Z') {
        throw std::runtime_error("invalid drive letter");
    }
    return drive;
}

static size_t parseCacheBytes(std::string_view value) {
    constexpr size_t bytesPerMiB = 1024 * 1024;
    size_t mib = 0;
    const char* end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, mib);
    if (parsed.ec != std::errc{} || parsed.ptr != end || mib > std::numeric_limits<size_t>::max() / bytesPerMiB) {
        throw std::runtime_error("invalid --cache-mib: expected a nonnegative decimal MiB count that fits in bytes");
    }
    return mib * bytesPerMiB;
}

static std::shared_ptr<Exports> openExport(const wchar_t* source, const wchar_t* writeback, size_t cacheBytes) {
    const auto drive = driveName(source);
    const auto target = driveName(writeback);
    if (drive == target) {
        throw std::runtime_error("writeback must be outside the exported volume");
    }

    // 两个不同的盘符也可能指向同一个卷，继续核对 Windows 卷标识。
    wchar_t baseId[MAX_PATH], targetId[MAX_PATH];
    if (!GetVolumeNameForVolumeMountPointW((drive + L"\\").c_str(), baseId, MAX_PATH)) {
        throwLastWin32Error("source volume ID");
    }
    if (!GetVolumeNameForVolumeMountPointW((target + L"\\").c_str(), targetId, MAX_PATH)) {
        throwLastWin32Error("writeback volume ID");
    }
    if (_wcsicmp(baseId, targetId) == 0) {
        throw std::runtime_error("source and writeback refer to the same volume");
    }

    const auto directory = target + L"\\kwrite_test";
    constexpr logging::Module exportLog{"Server.Export"};
    exportLog >> "initialize source=" >> drive >> " writeback=" >> directory >> " cache_limit_bytes=" >> cacheBytes;
    // 将打开真实卷的方式交给 Exports，由它在创建视图时取得各自的只读句柄。
    return std::make_shared<Exports>(std::string(1, static_cast<char>(drive.front())), directory,
        [drive] { return std::make_unique<RawVolume>(drive); }, cacheBytes);
}

int wmain(int argc, wchar_t** argv) {
    logging::initialize(L"mini-server.log", false, true);
    try {
        const char* usage = "usage: mini-server <bind-ipv4> <port> --source F: --writeback D: [--cache-mib N]";
        const bool withCacheSize = argc == 9 && std::wstring_view(argv[7]) == L"--cache-mib";
        if ((argc != 7 && !withCacheSize) || std::wstring_view(argv[3]) != L"--source" ||
            std::wstring_view(argv[5]) != L"--writeback") {
            throw std::runtime_error(usage);
        }
        const size_t cacheBytes = withCacheSize ? parseCacheBytes(logging::utf8(argv[8])) : LRUCache::defaultCapacity;

        Winsock runtime;
        const std::wstring ip(argv[1]), port(argv[2]);
        const auto address = endpoint(logging::utf8(ip).c_str(), logging::utf8(port).c_str());
        const auto exports = openExport(argv[4], argv[6], cacheBytes);

        Socket listener(WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED));
        BOOL exclusive = TRUE;
        setsockopt(listener.fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
        if (bind(listener.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            throw std::runtime_error("bind failed");
        }
        if (listen(listener.fd, 8) != 0) {
            throw std::runtime_error("listen failed");
        }
        if (!stopEvent.value) throw std::runtime_error("create shutdown event failed");
        NbdServer server(std::move(listener), exports);
        if (!SetConsoleCtrlHandler(stopServer, TRUE)) throwLastWin32Error("set shutdown handler");
        LOG >> "ready: listen=" >> ip >> ':' >> port >> " export=" >> exports->name() >> " bytes=" >> exports->size();
        WaitForSingleObject(stopEvent.value, INFINITE);
        SetConsoleCtrlHandler(stopServer, FALSE);
        return 0;
    } catch (const std::exception& e) {
        LOG.error() >> e.what();
        return 1;
    }
}
