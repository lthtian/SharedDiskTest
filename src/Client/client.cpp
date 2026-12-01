#include "mapping.hpp"
#include "dispatch.hpp"
#include <charconv>
#include <limits>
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
    HANDLE adapter = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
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
        pending.hEvent = done.value;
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
            if (!GetOverlappedResult(handle.value, &pending, &count, TRUE)) {
                throwLastWin32Error("WNBD completion");
            }
        }
        if (outBytes != 0 && count != outBytes) {
            throw std::runtime_error("short WNBD control reply");
        }
    }

private:
    Handle handle{openAdapter()};
    Handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
};

std::string instance(const std::string& view) {
    if (view.size() != 1 || view[0] < 'A' || view[0] > 'Z') {
        throw std::runtime_error("expected uppercase source drive letter");
    }
    return "MiniWnbd-" + view;
}

static void removeMapping(Adapter& adapter, const std::string& name) {
    WNBD_IOCTL_REMOVE_COMMAND remove{};
    remove.IoControlCode = IOCTL_WNBD_REMOVE;
    strcpy_s(remove.InstanceName, name.c_str());
    adapter.ioctl(&remove, sizeof(remove));
}

static bool mappingGone(int error) {
    return error == ERROR_INVALID_HANDLE || error == ERROR_FILE_NOT_FOUND ||
           error == ERROR_DEVICE_NOT_CONNECTED || error == ERROR_DEV_NOT_EXIST;
}

void unmap(const std::string& name, DWORD expectedPid, Removal mode) {
    LOG >> "unmap requested disk=" >> name;
    Adapter adapter;
    WNBD_IOCTL_SHOW_COMMAND show{};
    show.IoControlCode = IOCTL_WNBD_SHOW;
    strcpy_s(show.InstanceName, name.c_str());
    WNBD_CONNECTION_INFO info{};
    adapter.ioctl(&show, sizeof(show), &info, sizeof(info));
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
    Bytes data(nbd::maxIo);
    adapter.ioctl(&create, sizeof(create), &info, sizeof(info));
    if (ready) SetEvent(ready);

    LOG >> "mapped " >> name >> " connection=" >> info.ConnectionId >> " owner_pid=" >> info.Properties.Pid
        >> " sector_size=512 bytes=" >> remote.size() >> " read_only=" >> static_cast<bool>(props.Flags.ReadOnly);
    try {
        for (;;) {
            WNBD_IOCTL_FETCH_REQ_COMMAND fetch{};
            // 向驱动取下一笔磁盘请求，写操作的数据也会一起放进 data 缓冲区。
            fetch.IoControlCode = IOCTL_WNBD_FETCH_REQ;
            fetch.ConnectionId = info.ConnectionId;
            fetch.DataBuffer = data.data();
            fetch.DataBufferSize = static_cast<uint32_t>(data.size());
            try {
                adapter.ioctl(&fetch, sizeof(fetch), &fetch, sizeof(fetch));
            } catch (const std::system_error& e) {
                // Safe PnP removal can complete before the next FETCH enters the driver.
                auto code = e.code().value();
                if (mappingGone(code) || (session.shuttingDown() && code == ERROR_NOT_FOUND)) break;
                throw;
            }
            if (fetch.Request.RequestType == WnbdReqTypeDisconnect) {
                LOG >> "driver disconnected disk=" >> name;
                break;
            }
            // Device removal can wake FETCH with no request to acknowledge.
            if (fetch.Request.RequestType == WnbdReqTypeUnknown && !fetch.Request.RequestHandle) {
                if (session.shuttingDown()) break;
                continue;
            }

            WNBD_IOCTL_SEND_RSP_COMMAND send{};
            send.IoControlCode = IOCTL_WNBD_SEND_RSP;
            send.ConnectionId = info.ConnectionId;
            if (fetch.Request.RequestType != WnbdReqTypeFlush)
                LOG.trace() >> "driver request disk=" >> name >> " type=" >> static_cast<unsigned>(fetch.Request.RequestType)
                            >> " handle=" >> fetch.Request.RequestHandle;
            // 用原请求句柄向驱动回报本地或远端 I/O 的结果，读成功时还要交回数据。
            send.DataBufferSize = session.forward(fetch.Request, data.data(), data.size(), send.Response);
            if (send.Response.Status.ASC == 0x3a && session.shuttingDown()) {
                LOG.trace() >> "request rejected during shutdown disk=" >> name >> " handle=" >> fetch.Request.RequestHandle;
            } else if (send.Response.Status.ScsiStatus) {
                LOG.error() >> "driver I/O failed disk=" >> name >> " handle=" >> fetch.Request.RequestHandle
                            >> " scsi_status=" >> static_cast<unsigned>(send.Response.Status.ScsiStatus);
            }
            send.DataBuffer = send.DataBufferSize ? data.data() : nullptr;
            try {
                adapter.ioctl(&send, sizeof(send));
            } catch (const std::system_error& e) {
                // Local disconnect can retire a request before its WNBD reply arrives.
                const auto code = e.code().value();
                if (session.shuttingDown() && (mappingGone(code) || code == ERROR_NOT_FOUND)) break;
                throw;
            }
        }
        LOG >> "disk I/O ended disk=" >> name;
    } catch (...) {
        if (session.shuttingDown()) throw; // The service owns local removal during shutdown.
        // Network failure: stop advertising a disk whose backing store is unreachable.
        try {
            removeMapping(adapter, name);
            LOG >> "removed mapping after I/O failure disk=" >> name;
        } catch (...) {
            LOG.error() >> "could not remove mapping after I/O failure disk=" >> name;
        }
        throw;
    }
}

static uint64_t parseLocalWritebackBytes(std::string_view value) {
    constexpr uint64_t bytesPerMiB = 1024 * 1024;
    uint64_t mib = 0;
    const char* end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, mib);
    if (parsed.ec != std::errc{} || parsed.ptr != end || mib > std::numeric_limits<uint64_t>::max() / bytesPerMiB) {
        throw std::runtime_error("invalid --local-writeback-mib: expected a nonnegative decimal MiB count that fits in bytes");
    }
    return mib * bytesPerMiB;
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
        const bool withLimit = argc == 7 && std::string_view(argv[5]) == "--local-writeback-mib";
        if ((command != "map" && !service) || (argc != 5 && !withLimit)) {
            throw std::runtime_error(
                "usage: mini-client map|service <ipv4> <port> <export> [--local-writeback-mib N]   OR   mini-client unmap <export>");
        }
        const uint64_t localWritebackBytes = withLimit ? parseLocalWritebackBytes(argv[6]) : 0;
        if (service) return runService(argv[2], argv[3], argv[4], localWritebackBytes);

        auto name = instance(argv[4]);
        Winsock runtime;
        LOG >> "connecting server=" >> argv[2] >> ':' >> argv[3] >> " export=" >> argv[4]
            >> " local_writeback_limit_bytes=" >> localWritebackBytes;
        RemoteDisk remote(endpoint(argv[2], argv[3]), argv[4]);
        LOG >> "connected export=" >> argv[4] >> " bytes=" >> remote.size();
        MappingSession session(remote, nullptr, localWritebackBytes);
        runMapping(session, name);
        remote.request(nbd::disconnect, 0, nullptr, 0);
        LOG >> "disconnected export=" >> argv[4];
        return 0;
    } catch (const std::exception& e) {
        LOG.error() >> e.what();
        return 1;
    }
}
