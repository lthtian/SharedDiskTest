#include "mapping.hpp"
#include "mapping_io.hpp"
#include "dispatch.hpp"
#include <charconv>
#include <limits>
#include <thread>
#include <string_view>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <winioctl.h>
#include <ntddscsi.h>

static constexpr logging::Module LOG{"Client.WNBD"};

static HANDLE openAdapter() {
    HDEVINFO devices = SetupDiGetClassDevsW(&WNBD_GUID, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devices == INVALID_HANDLE_VALUE) {
        throwLastWin32Error("enumerate WNBD driver");
    }
    struct DeviceSet { HDEVINFO id; ~DeviceSet() { SetupDiDestroyDeviceInfoList(id); } } cleanup{devices};
    SP_DEVICE_INTERFACE_DATA iface{};
    iface.cbSize = sizeof(iface);
    if (!SetupDiEnumDeviceInterfaces(devices, nullptr, &WNBD_GUID, 0, &iface)) {
        throwLastWin32Error("find WNBD adapter (driver installed?)");
    }
    DWORD size = 0;
    SetupDiGetDeviceInterfaceDetailW(devices, &iface, nullptr, 0, &size, nullptr);
    if (size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
        throw std::runtime_error("invalid WNBD interface path");
    }
    Bytes storage(size);
    auto detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(storage.data());
    detail->cbSize = sizeof(*detail);
    if (!SetupDiGetDeviceInterfaceDetailW(devices, &iface, detail, size, nullptr, nullptr)) {
        throwLastWin32Error("get adapter path");
    }
    // 每块盘通过各自的句柄关联完成端口，两条会话可以同时打开适配器。
    HANDLE adapter = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (adapter == INVALID_HANDLE_VALUE) {
        throwLastWin32Error("open WNBD adapter (admin required)");
    }
    return adapter;
}

class Adapter {
public:
    Adapter() {
        if (!done.value) {
            throwLastWin32Error("create completion event");
        }
    }

    void ioctl(void* in, DWORD inBytes, void* out = nullptr, DWORD outBytes = 0) {
        OVERLAPPED pending{};
        // 管理命令同步等待自己的事件，即使设备已关联 IOCP，也不发布这个栈上操作的完成包。
        pending.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(done.value) | 1);
        if (!ResetEvent(done.value)) {
            throwLastWin32Error("reset event");
        }
        DWORD count = 0;
        if (!DeviceIoControl(handle.value, IOCTL_MINIPORT_PROCESS_SERVICE_IRP, in, inBytes,
                             out, outBytes, &count, &pending)) {
            const DWORD error = GetLastError();
            if (error != ERROR_IO_PENDING) {
                throwWin32Error(error, "WNBD IOCTL");
            }
            if (WaitForSingleObject(done.value, INFINITE) != WAIT_OBJECT_0 ||
                !GetOverlappedResult(handle.value, &pending, &count, FALSE)) {
                throwLastWin32Error("WNBD completion");
            }
        }
        if (outBytes != 0 && count != outBytes) {
            throw std::runtime_error("short WNBD control reply");
        }
    }

    HANDLE nativeHandle() const { return handle.value; }

private:
    Handle handle{openAdapter()};
    Handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
};

std::string instance(const std::string& view) {
    if (view != "image" && view != "game" && (view.size() != 1 || view[0] < 'A' || view[0] > 'Z')) {
        throw std::runtime_error("expected image, game, or uppercase source drive letter");
    }
    return "MiniWnbd-" + view;
}

static void removeMapping(Adapter& adapter, const std::string& name) {
    WNBD_IOCTL_REMOVE_COMMAND remove{};
    remove.IoControlCode = IOCTL_WNBD_REMOVE;
    strcpy_s(remove.InstanceName, name.c_str());
    adapter.ioctl(&remove, sizeof(remove));
}

static WNBD_CONNECTION_INFO queryMapping(Adapter& adapter, const std::string& name) {
    WNBD_IOCTL_SHOW_COMMAND show{};
    show.IoControlCode = IOCTL_WNBD_SHOW;
    strcpy_s(show.InstanceName, name.c_str());
    WNBD_CONNECTION_INFO info{};
    adapter.ioctl(&show, sizeof(show), &info, sizeof(info));
    return info;
}

void unmap(const std::string& name, DWORD expectedPid, Removal mode) {
    LOG >> "unmap requested disk=" >> name;
    Adapter adapter;
    auto info = queryMapping(adapter, name);
    const auto& props = info.Properties;
    if (!matchesMapping(props, name, expectedPid)) {
        LOG.error() >> "unmap refused disk=" >> name >> " reported_disk=" >> props.InstanceName
                    >> " owner=" >> props.Owner >> " pid=" >> props.Pid >> " expected_pid=" >> expectedPid;
        throw std::runtime_error("mapping identity mismatch");
    }
    if (mode == Removal::shutdownDisconnect) {
        removeMapping(adapter, name);
        LOG >> "disconnected local disk=" >> name >> " owner_pid=" >> props.Pid;
        return;
    }

    DEVINST node{};
    if (CM_Locate_DevNodeW(&node, info.PNPDeviceID, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
        throw std::runtime_error("PnP disk is not available yet");
    }

    PNP_VETO_TYPE veto{};
    wchar_t who[MAX_PATH]{};
    if (CM_Query_And_Remove_SubTreeW(node, &veto, who, MAX_PATH, CM_REMOVE_NO_RESTART) != CR_SUCCESS) {
        LOG.error() >> "PnP veto disk=" >> name >> " code=" >> static_cast<unsigned>(veto) >> " by=" >> who;
        throw std::runtime_error("close open files on this disk and retry unmap");
    }

    // A successful PnP eject may have already removed the instance.
    try { removeMapping(adapter, name); }
    catch (const std::system_error& e) {
        if (e.code().value() != ERROR_FILE_NOT_FOUND) throw;
    }
    LOG >> "unmapped disk=" >> name >> " owner_pid=" >> props.Pid;
}

void runMapping(MappingSession& session, const std::string& name, HANDLE ready) {
    const auto& remote = session.remoteDisk();
    LOG >> "opening WNBD adapter disk=" >> name;
    Adapter adapter;
    WNBD_IOCTL_CREATE_COMMAND create{};
    // 用 NBD 握手取得的容量配置虚拟磁盘，由 WNBD 交给 Windows 枚举。
    create.IoControlCode = IOCTL_WNBD_CREATE;
    auto& props = create.Properties;
    strcpy_s(props.InstanceName, name.c_str());
    strcpy_s(props.Owner, "MiniWnbd");
    props.BlockSize = 512;
    props.BlockCount = remote.size() / 512;
    props.Flags.ReadOnly = remote.isReadOnly();
    props.Flags.FlushSupported = remote.supportsFlush();

    WNBD_CONNECTION_INFO info{};
    adapter.ioctl(&create, sizeof(create), &info, sizeof(info));
    LOG >> "mapped " >> name >> " connection=" >> info.ConnectionId >> " owner_pid=" >> info.Properties.Pid
        >> " sector_size=512 bytes=" >> remote.size() >> " read_only=" >> static_cast<bool>(props.Flags.ReadOnly);
    bool removed = false;
    const auto removeOnFailure = [&] {
        if (removed || session.shuttingDown()) return; // 预关机线程先通知服务端，再移除设备。
        try {
            const auto current = queryMapping(adapter, name);
            if (matchesMapping(current.Properties, name, GetCurrentProcessId()))
                removeMapping(adapter, name);
        } catch (const std::system_error& e) {
            if (e.code().value() != ERROR_FILE_NOT_FOUND) throw;
        }
        removed = true;
    };
    try {
        runMappingIo(session, adapter.nativeHandle(), info.ConnectionId, ready, removeOnFailure);
        LOG >> "disk I/O ended disk=" >> name;
    } catch (...) {
        try { removeOnFailure(); }
        catch (const std::exception& e) { LOG.error() >> "could not remove mapping: " >> e.what(); }
        throw;
    }
}

static uint64_t parseLocalWritebackBytes(std::string_view option, std::string_view value) {
    constexpr uint64_t bytesPerMiB = 1024 * 1024;
    uint64_t mib = 0;
    const char* end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, mib);
    if (parsed.ec != std::errc{} || parsed.ptr != end || mib > std::numeric_limits<uint64_t>::max() / bytesPerMiB) {
        throw std::runtime_error("invalid " + std::string(option) + ": expected a nonnegative decimal MiB count that fits in bytes");
    }
    return mib * bytesPerMiB;
}

static bool mapExport(const sockaddr_in& server, const std::string& exportName, uint64_t localBytes) {
    try {
        RemoteDisk remote(server, exportName);
        LOG >> "connected export=" >> exportName >> " bytes=" >> remote.size();
        MappingSession session(remote, nullptr, localBytes);
        runMapping(session, instance(exportName));
        remote.request(nbd::disconnect, 0, nullptr, 0);
        LOG >> "disconnected export=" >> exportName;
        return true;
    } catch (const std::exception& e) {
        LOG.error() >> "mapping failed export=" >> exportName >> " error=" >> e.what();
        return false;
    }
}

int main(int argc, char** argv) {
    const std::string_view command = argc > 1 ? argv[1] : "";
    const bool service = command == "service";
    initializeClientLog(service);
    try {
        if (argc == 3 && command == "unmap") {
            auto name = instance(argv[2]);
            unmap(name);
            return 0;
        }
        const bool dual = argc >= 6 && std::string_view(argv[4]) == "image" && std::string_view(argv[5]) == "game";
        const int required = dual ? 6 : 5;
        if ((command != "map" && !service) || argc < required || (argc - required) % 2) {
            throw std::runtime_error(
                "usage: mini-client map|service <ipv4> <port> (<export> | image game) [--local-writeback-mib N]"
                " [--image-local-writeback-mib N (dual only)]"
                "   OR   mini-client unmap <export>");
        }
        uint64_t localBytes = 0, imageLocalBytes = 0;
        bool hasLocalLimit = false, hasImageLimit = false;
        for (int i = required; i < argc; i += 2) {
            const std::string_view option = argv[i];
            if (option == "--local-writeback-mib" && !hasLocalLimit) {
                localBytes = parseLocalWritebackBytes(option, argv[i + 1]);
                hasLocalLimit = true;
            } else if (option == "--image-local-writeback-mib" && dual && !hasImageLimit) {
                imageLocalBytes = parseLocalWritebackBytes(option, argv[i + 1]);
                hasImageLimit = true;
            } else {
                throw std::runtime_error("unknown, unsupported, or repeated option: " + std::string(option));
            }
        }
        std::vector<std::string> exports{argv[4]};
        if (dual) exports.emplace_back(argv[5]);
        instance(exports.front());
        if (service) return runService(argv[2], argv[3], std::move(exports), localBytes, imageLocalBytes);

        Winsock runtime;
        const auto server = endpoint(argv[2], argv[3]);
        if (!dual) return mapExport(server, exports.front(), localBytes) ? 0 : 1;
        bool gameOk = false;
        std::thread game([&] { gameOk = mapExport(server, exports[1], localBytes); });
        const bool imageOk = mapExport(server, exports.front(), imageLocalBytes);
        game.join();
        return imageOk && gameOk ? 0 : 1;
    } catch (const std::exception& e) {
        LOG.error() >> e.what();
        return 1;
    }
}
