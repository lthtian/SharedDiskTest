#include "nbd_server.hpp"
#include "console_pipe.hpp"
#include "raw_volume.hpp"
#include "lru_cache.h"
#include <charconv>
#include <iostream>

static constexpr logging::Module LOG{"Server.NBD"};

// 控制台回调只唤醒主线程，由主线程按顺序关闭两个 IOCP。
static Handle stopEvent{nullptr};
static BOOL WINAPI stopServer(DWORD signal) {
    if (signal != CTRL_C_EVENT && signal != CTRL_BREAK_EVENT) return FALSE;
    return SetEvent(stopEvent.value);
}

static std::wstring stopEventName(const std::wstring& pid, const std::wstring& started) {
    if (pid.empty() || started.empty() || pid.find_first_not_of(L"0123456789") != pid.npos ||
        started.find_first_not_of(L"0123456789") != started.npos) throw std::runtime_error("invalid server instance");
    return L"Local\\SharedDiskTest.Stop." + pid + L"." + started;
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

static std::wstring imageDirectory(const std::wstring& drive) {
    return driveName(drive) + L"\\kimage_test";
}

static RestorePointId parsePointId(const wchar_t* value) {
    const auto text = logging::utf8(value);
    RestorePointId id = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, id);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::runtime_error("expected a restore point ID (0 selects the base)");
    return id;
}

// 控制台直接输出 Unicode，重定向到文件时使用 UTF-8。
static void printResult(const std::wstring& text) {
    const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0, written = 0;
    if (GetConsoleMode(output, &mode)) {
        if (!WriteConsoleW(output, text.data(), static_cast<DWORD>(text.size()), &written, nullptr))
            throwLastWin32Error("write command result");
    } else {
        std::cout << logging::utf8(text);
    }
}

// 管理命令只操作还原点目录，执行完成后退出。
static void manageRestorePoints(int argc, wchar_t** argv) {
    const char* usage = "usage: mini-server set-super-ip <IPv4> | points list | points use <ID> | "
                        "points create <IPv4> <name>  [--writeback D:]";
    std::wstring drive = L"D:";
    if (argc >= 4 && std::wstring_view(argv[argc - 2]) == L"--writeback") {
        drive = driveName(argv[argc - 1]);
        argc -= 2;
    }
    if (std::wstring_view(argv[1]) == L"set-super-ip") {
        if (argc != 3) throw std::runtime_error(usage);
        RestoreCatalog(imageDirectory(drive)).setSuperIp(logging::utf8(argv[2]));
        LOG >> "configured super_ip=" >> argv[2];
        return;
    }
    if (argc < 3) throw std::runtime_error(usage);
    const std::wstring_view operation = argv[2];
    if (operation == L"list" && argc == 3) {
        const auto config = RestoreCatalog(imageDirectory(drive)).load();
        std::wostringstream list;
        list << L"super_ip=" << std::wstring(config.superIp.begin(), config.superIp.end())
             << L" current_point=" << config.currentPointId << L'\n';
        for (const auto& point : config.points) {
            list << L"id=" << point.id << L" parent=" << point.parentId << L" name=" << point.name << L'\n';
        }
        printResult(list.str());
    } else if (operation == L"use" && argc == 4) {
        const auto id = parsePointId(argv[3]);
        RestoreCatalog(imageDirectory(drive)).use(id);
        LOG >> "configured current_point=" >> id;
    } else if (operation == L"create" && argc == 5) {
        const auto point = RestoreCatalog(imageDirectory(drive)).create(logging::utf8(argv[3]), argv[4]);
        printResult(L"created current_point=" + std::to_wstring(point.id) + L" parent=" +
                    std::to_wstring(point.parentId) + L" name=" + point.name + L"\n");
    } else {
        throw std::runtime_error(usage);
    }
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

static std::wstring volumeId(const std::wstring& drive) {
    wchar_t id[MAX_PATH];
    if (!GetVolumeNameForVolumeMountPointW((drive + L"\\").c_str(), id, MAX_PATH))
        throwLastWin32Error("query volume ID");
    return id;
}

static std::shared_ptr<Exports> openExport(const wchar_t* source, const wchar_t* writeback, size_t cacheBytes,
                                          const std::shared_ptr<LRUCache>& cache, std::string name, bool game = false) {
    const auto drive = driveName(source);
    const auto target = driveName(writeback);
    if (drive == target) {
        throw std::runtime_error("writeback must be outside the exported volume");
    }

    // 两个不同的盘符也可能指向同一个卷，继续核对 Windows 卷标识。
    if (_wcsicmp(volumeId(drive).c_str(), volumeId(target).c_str()) == 0) {
        throw std::runtime_error("source and writeback refer to the same volume");
    }

    const auto directory = imageDirectory(target);
    constexpr logging::Module exportLog{"Server.Export"};
    exportLog >> "initialize source=" >> drive >> " writeback=" >> directory >> " cache_limit_bytes=" >> cacheBytes;
    // 将打开真实卷的方式交给 Exports，由它在创建视图时取得各自的只读句柄。
    return std::make_shared<Exports>(std::string(1, static_cast<char>(drive.front())), directory,
        [drive] { return std::make_unique<RawVolume>(drive); }, cacheBytes, std::move(name), game, cache);
}

int wmain(int argc, wchar_t** argv) {
    logging::initialize(L"mini-server.log", false, true);
    try {
        if (argc == 4 && std::wstring_view(argv[1]) == L"console-stop") {
            Handle event{OpenEventW(EVENT_MODIFY_STATE, FALSE, stopEventName(argv[2], argv[3]).c_str())};
            if (!event.value || !SetEvent(event.value)) throwLastWin32Error("signal server shutdown");
            return 0;
        }
        if (argc >= 2 && (std::wstring_view(argv[1]) == L"points" || std::wstring_view(argv[1]) == L"set-super-ip")) {
            manageRestorePoints(argc, argv);
            return 0;
        }
        if (argc >= 2 && std::wstring_view(argv[1]) == L"update") {
            if (argc != 3 && argc != 5) throw std::runtime_error("usage: mini-server update <id> [server-ip port]");
            Winsock winsock;
            const std::wstring ip = argc == 5 ? argv[3] : L"192.168.234.1";
            const auto addr = endpoint(logging::utf8(ip).c_str(), argc == 5 ? logging::utf8(argv[4]).c_str() : "11809");
            const auto response = submitGameUpdate(gameUpdatePipeName(ip, ntohs(addr.sin_port)), logging::utf8(argv[2]));
            std::cout << response;
            return response.compare(0, 3, "OK ") != 0;
        }
        const char* usage = "usage: mini-server <bind-ipv4> <port> (--image F: --game G: | --source F:) "
                            "--writeback D: [--cache-mib N] [--center IPv4 port]";
        if (argc < 7) throw std::runtime_error(usage);
        const std::wstring_view mode = argv[3];
        const bool dual = mode == L"--image";
        const int writebackOption = dual ? 7 : 5;
        const int required = writebackOption + 2;
        if (argc < required || (mode != L"--source" && !dual) ||
            (dual && std::wstring_view(argv[5]) != L"--game") ||
            std::wstring_view(argv[writebackOption]) != L"--writeback")
            throw std::runtime_error(usage);
        const auto writeback = argv[writebackOption + 1];
        size_t cacheBytes = LRUCache::defaultCapacity;
        std::optional<sockaddr_in> center;
        Winsock runtime;
        for (int i = required; i < argc;) {
            const std::wstring_view option = argv[i++];
            if (option == L"--cache-mib" && i < argc) {
                cacheBytes = parseCacheBytes(logging::utf8(argv[i++]));
            } else if (dual && option == L"--center" && i + 1 < argc && !center) {
                center = endpoint(logging::utf8(argv[i]).c_str(), logging::utf8(argv[i + 1]).c_str());
                i += 2;
            } else {
                throw std::runtime_error(usage);
            }
        }
        if (dual && _wcsicmp(volumeId(driveName(argv[4])).c_str(), volumeId(driveName(argv[6])).c_str()) == 0)
            throw std::runtime_error("image and game must use distinct volumes");

        const std::wstring ip(argv[1]), port(argv[2]);
        const auto address = endpoint(logging::utf8(ip).c_str(), logging::utf8(port).c_str());
        Socket listener(WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED));
        BOOL exclusive = TRUE;
        setsockopt(listener.fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
        if (bind(listener.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            throw std::runtime_error("bind failed");
        }
        if (listen(listener.fd, 8) != 0) {
            throw std::runtime_error("listen failed");
        }
        const auto cache = std::make_shared<LRUCache>(cacheBytes);
        const auto exports = openExport(argv[4], writeback, cacheBytes, cache, dual ? "image" : "");
        const auto game = dual ? openExport(argv[6], writeback, cacheBytes, cache, "game", true) : nullptr;
        NbdServer server(std::move(listener), exports, game);
        ConsoleVolumes volumes;
        volumes.imageDrive = logging::utf8(driveName(argv[4]));
        if (dual) volumes.gameDrive = logging::utf8(driveName(argv[6]));
        std::optional<GameUpdatePipe> updater;
        if (center) {
            const auto drive = driveName(argv[6]);
            const auto id = volumeId(drive);
            char centerIp[INET_ADDRSTRLEN]{};
            if (!inet_ntop(AF_INET, &center->sin_addr, centerIp, sizeof(centerIp)))
                throw std::runtime_error("format center IPv4");
            volumes.centerIp = centerIp;
            volumes.centerPort = ntohs(center->sin_port);
            // 卷标识的格式是 \\?\Volume{GUID}\，目录只使用 Volume{GUID}。
            const auto stateId = id.substr(4, id.size() - 5);
            volumes.gameStateId = logging::utf8(stateId);
            const auto state = ::game::fs::path(imageDirectory(writeback)) / L"game_updates" / stateId;
            updater.emplace(gameUpdatePipeName(ip, ntohs(address.sin_port)),
                makeGameUpdater(*center, drive + L"\\", state, cache));
        }
        const auto eventName = stopEventName(std::to_wstring(GetCurrentProcessId()), std::to_wstring(server.statistics().startedAtMs));
        stopEvent.value = CreateEventW(nullptr, TRUE, FALSE, eventName.c_str());
        if (!stopEvent.value) throwLastWin32Error("create shutdown event");
        std::optional<ConsoleSnapshotPipe> console;
        try {
            console.emplace([&server] { return server.statistics(); }, logging::utf8(ip), ntohs(address.sin_port),
                            exports->name(), logging::utf8(driveName(writeback)), exports->activeSuperIp(),
                            cacheBytes / (1024 * 1024), std::move(volumes));
        } catch (const std::exception& e) {
            LOG.error() >> "console unavailable: " >> e.what();
        }
        const BOOL hasConsoleHandler = SetConsoleCtrlHandler(stopServer, TRUE);
        if (!hasConsoleHandler && GetLastError() != ERROR_INVALID_HANDLE) throwLastWin32Error("set shutdown handler");
        LOG >> "ready: listen=" >> ip >> ':' >> port >> " export=" >> exports->name() >> " bytes=" >> exports->size();
        if (game) LOG >> "ready: export=" >> game->name() >> " bytes=" >> game->size();
        uint64_t loggedActivity = 0;
        const DWORD interval = logging::summaryEnabled ? 1000 : INFINITE;
        while (WaitForSingleObject(stopEvent.value, interval) == WAIT_TIMEOUT) {
            const auto snapshot = server.statistics();
            if (snapshot.total.inFlight || snapshot.lastActivityAtMs != loggedActivity ||
                (snapshot.mounts && snapshot.sampledAtMs - snapshot.lastActivityAtMs < 2000))
                logServerStats(snapshot);
            loggedActivity = snapshot.lastActivityAtMs;
        }
        if (logging::summaryEnabled) logServerStats(server.statistics());
        if (hasConsoleHandler) SetConsoleCtrlHandler(stopServer, FALSE);
        return 0;
    } catch (const std::exception& e) {
        LOG.error() >> e.what();
        return 1;
    }
}
