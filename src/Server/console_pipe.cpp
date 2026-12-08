#include "console_pipe.hpp"
#include <sddl.h>
#include <sstream>
#include <winrt/base.h>
#pragma comment(lib, "advapi32.lib")

namespace {
constexpr logging::Module LOG{"Server.Console"};

std::wstring sidText(PSID user) {
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(user, &text)) throwLastWin32Error("format console SID");
    std::unique_ptr<void, decltype(&LocalFree)> owner(text, LocalFree);
    return text;
}

// 只向启动服务的用户开放读取，不要求控制台提升权限。
HANDLE openPipe(const std::wstring& name, DWORD mode = PIPE_TYPE_BYTE | PIPE_READMODE_BYTE) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) throwLastWin32Error("open console token");
    Handle tokenHandle{token};
    DWORD length = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &length);
    Bytes info(length);
    if (!GetTokenInformation(token, TokenUser, info.data(), length, &length)) throwLastWin32Error("read console user");
    std::wstring acl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;" +
        sidText(reinterpret_cast<TOKEN_USER*>(info.data())->User.Sid) + L")";
    // 在 AppContainer 内运行时，读端还需要通过自身容器 SID 的访问检查。
    GetTokenInformation(token, TokenAppContainerSid, nullptr, 0, &length);
    Bytes container(length);
    if (length && GetTokenInformation(token, TokenAppContainerSid, container.data(), length, &length)) {
        const auto sid = reinterpret_cast<TOKEN_APPCONTAINER_INFORMATION*>(container.data())->TokenAppContainer;
        if (sid) acl += L"(A;;GR;;;" + sidText(sid) + L")";
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
        throwLastWin32Error("create console permissions");
    std::unique_ptr<void, decltype(&LocalFree)> descriptorOwner(descriptor, LocalFree);
    SECURITY_ATTRIBUTES access{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
    return CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
        mode | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 64, 0, &access);
}

bool completed(HANDLE pipe, OVERLAPPED& io, BOOL immediate, HANDLE stop, DWORD timeout) {
    if (immediate) return true;
    if (GetLastError() != ERROR_IO_PENDING) return false;
    HANDLE events[]{stop, io.hEvent};
    if (WaitForMultipleObjects(2, events, FALSE, timeout) != WAIT_OBJECT_0 + 1)
        CancelIoEx(pipe, &io);
    DWORD transferred = 0;
    return GetOverlappedResult(pipe, &io, &transferred, TRUE) != FALSE;
}

void trafficFields(std::ostream& out, const TrafficStats& t) {
    out << "\"readBps\":" << t.read.bytesPerSecond << ",\"writeBps\":" << t.write.bytesPerSecond
        << ",\"readIops\":" << t.read.iops << ",\"writeIops\":" << t.write.iops
        << ",\"inFlight\":" << t.inFlight << ",\"queued\":" << t.queued
        << ",\"readBytes\":" << t.read.bytes << ",\"writeBytes\":" << t.write.bytes;
}
}

ConsoleSnapshotPipe::ConsoleSnapshotPipe(SnapshotFunc readStats, std::string ip, unsigned port,
        std::string exportName, std::string writeback, std::string activeSuperIp, size_t cacheMiB, ConsoleVolumes volumes)
    : readStats(std::move(readStats)), ip(std::move(ip)), port(port), exportName(std::move(exportName)),
      writeback(std::move(writeback)), activeSuperIp(std::move(activeSuperIp)), cacheMiB(cacheMiB),
      volumes(std::move(volumes)), stop(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
    if (!stop.value) throwLastWin32Error("create console shutdown event");
    worker = std::thread([this] {
        try { serve(); } catch (const std::exception& e) { LOG.error() >> e.what(); }
    });
}

ConsoleSnapshotPipe::~ConsoleSnapshotPipe() {
    SetEvent(stop.value);
    worker.join();
}

std::string ConsoleSnapshotPipe::snapshot() const {
    const auto stats = readStats();
    const auto& sources = stats.total.sources;
    std::ostringstream out;
    // 所有字符串均为服务端已校验的 IPv4 或盘符；不在此拼接用户输入的点名。
    out << "{\"version\":1,\"activeSuperIp\":\"" << activeSuperIp << "\",\"cacheMiB\":" << cacheMiB
        << ",\"cache\":{\"usedBytes\":" << stats.cacheUsedBytes << ",\"hitBytes\":" << sources.cacheHitBytes
        << ",\"readBytes\":" << (sources.baseBytes + sources.restoreBytes)
        << ",\"privateReadBytes\":" << sources.writebackBytes << '}'
        << ",\"pid\":" << GetCurrentProcessId() << ",\"startedAtMs\":" << stats.startedAtMs
        << ",\"sampledAtMs\":" << stats.sampledAtMs << ",\"ip\":\"" << ip << "\",\"port\":" << port
        << ",\"exportName\":\"" << exportName << "\",\"imageDrive\":\"" << volumes.imageDrive
        << "\",\"gameDrive\":\"" << volumes.gameDrive << "\",\"centerIp\":\"" << volumes.centerIp
        << "\",\"centerPort\":" << volumes.centerPort << ",\"gameStateId\":\"" << volumes.gameStateId
        << "\",\"writeback\":\"" << writeback << "\",\"mounts\":" << stats.mounts
        << ",\"peakInFlight\":" << stats.total.peakInFlight << ",\"peakQueued\":" << stats.total.peakQueued
        << ",\"errors\":" << stats.total.errors << ',';
    trafficFields(out, stats.total);
    out << ",\"connections\":[";
    bool first = true;
    for (const auto& conn : stats.connections) {
        if (!first) out << ',';
        first = false;
        out << "{\"id\":" << conn.id << ",\"ip\":\"" << conn.ip << "\",\"port\":" << conn.port
            << ",\"exportName\":\"" << conn.exportName << '"'
            << ",\"attachedAtMs\":" << conn.attachedAtMs << ",\"p95ReadUs\":" << conn.traffic.read.recentLatency.p95Us
            << ",\"p95WriteUs\":" << conn.traffic.write.recentLatency.p95Us
            << ",\"recentReadSamples\":" << conn.traffic.read.recentLatency.samples << ",\"recentWriteSamples\":" << conn.traffic.write.recentLatency.samples
            << ",\"mountP95ReadUs\":" << conn.traffic.read.latency.p95Us << ",\"mountP95WriteUs\":" << conn.traffic.write.latency.p95Us
            << ",\"mountReadSamples\":" << conn.traffic.read.latency.samples << ",\"mountWriteSamples\":" << conn.traffic.write.latency.samples
            << ",\"clientP95ReadUs\":" << conn.client.read.latency.p95Us << ",\"clientP95WriteUs\":" << conn.client.write.latency.p95Us
            << ",\"clientReadBytes\":" << conn.client.read.bytes << ",\"clientWriteBytes\":" << conn.client.write.bytes
            << ",\"localReadBytes\":" << conn.client.localReadBytes << ",\"localWriteBytes\":" << conn.client.localWriteBytes
            << ",\"reports\":" << conn.client.reports << ',';
        trafficFields(out, conn.traffic);
        out << '}';
    }
    out << "]}\n";
    return out.str();
}

void ConsoleSnapshotPipe::serve() {
    const std::wstring address(ip.begin(), ip.end());
    Handle pipe{openPipe(L"\\\\.\\pipe\\SharedDiskTest.Console." + address + L"." + std::to_wstring(port))};
    if (pipe.value == INVALID_HANDLE_VALUE) throwLastWin32Error("open console snapshot pipe");
    Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!event.value) throwLastWin32Error("create console I/O event");
    while (WaitForSingleObject(stop.value, 0) == WAIT_TIMEOUT) {
        OVERLAPPED io{};
        io.hEvent = event.value;
        ResetEvent(event.value);
        BOOL connected = ConnectNamedPipe(pipe.value, &io);
        if (!connected && GetLastError() == ERROR_PIPE_CONNECTED) connected = TRUE;
        if (!completed(pipe.value, io, connected, stop.value, INFINITE)) {
            if (WaitForSingleObject(stop.value, 0) == WAIT_OBJECT_0) break;
            DisconnectNamedPipe(pipe.value);
            continue;
        }
        const auto data = snapshot();
        DWORD count = 0;
        ResetEvent(event.value);
        const BOOL sent = WriteFile(pipe.value, data.data(), static_cast<DWORD>(data.size()), &count, &io);
        if (completed(pipe.value, io, sent, stop.value, 3000)) {
            // 读端收齐换行符后关闭句柄；此前断开会丢弃尚未被读取的管道缓冲区。
            char ignored = 0;
            ResetEvent(event.value);
            const BOOL read = ReadFile(pipe.value, &ignored, 1, &count, &io);
            completed(pipe.value, io, read, stop.value, 3000);
        }
        DisconnectNamedPipe(pipe.value);
    }
}

std::wstring gameUpdatePipeName(const std::wstring& ip, unsigned port) {
    return L"\\\\.\\pipe\\SharedDiskTest.Update." + ip + L"." + std::to_wstring(port);
}

GameUpdatePipe::GameUpdatePipe(std::wstring name, GameUpdateCb update)
    : update(std::move(update)), stop(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
      pipe(openPipe(name, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE)) {
    if (!stop.value || pipe.value == INVALID_HANDLE_VALUE) throwLastWin32Error("open game update pipe");
    worker = std::thread([this] {
        try {
            winrt::init_apartment();
            serve();
            winrt::uninit_apartment();
        } catch (const std::exception& e) {
            LOG.error() >> e.what();
        }
    });
}

GameUpdatePipe::~GameUpdatePipe() {
    SetEvent(stop.value);
    worker.join();
}

void GameUpdatePipe::serve() {
    Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!event.value) throwLastWin32Error("create update pipe event");
    while (WaitForSingleObject(stop.value, 0) == WAIT_TIMEOUT) {
        OVERLAPPED io{};
        io.hEvent = event.value;
        ResetEvent(event.value);
        BOOL connected = ConnectNamedPipe(pipe.value, &io);
        if (!connected && GetLastError() == ERROR_PIPE_CONNECTED) connected = TRUE;
        if (completed(pipe.value, io, connected, stop.value, INFINITE)) {
            char app[65]{};
            DWORD bytes{};
            ResetEvent(event.value);
            const BOOL received = ReadFile(pipe.value, app, sizeof(app), nullptr, &io);
            if (completed(pipe.value, io, received, stop.value, 3000) &&
                GetOverlappedResult(pipe.value, &io, &bytes, FALSE) && bytes > 0 && bytes < sizeof(app)) {
                std::string response;
                try { response = update(std::string(app, bytes), stop.value); }
                catch (const winrt::hresult_error& e) { response = "ERROR " + winrt::to_string(e.message()); }
                catch (const std::exception& e) { response = std::string("ERROR ") + e.what(); }
                LOG >> response;
                response += '\n';
                ResetEvent(event.value);
                const BOOL sent = WriteFile(pipe.value, response.data(), static_cast<DWORD>(response.size()), &bytes, &io);
                if (completed(pipe.value, io, sent, stop.value, 3000)) {
                    ResetEvent(event.value);
                    const BOOL ack = ReadFile(pipe.value, app, 1, &bytes, &io);
                    completed(pipe.value, io, ack, stop.value, 3000);
                }
            }
        }
        DisconnectNamedPipe(pipe.value);
    }
}

std::string submitGameUpdate(const std::wstring& name, const std::string& app) {
    game::validateId(app);
    Handle pipe{CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (pipe.value == INVALID_HANDLE_VALUE) throwLastWin32Error("connect to running game updater");
    DWORD bytes{};
    if (!WriteFile(pipe.value, app.data(), static_cast<DWORD>(app.size()), &bytes, nullptr) || bytes != app.size())
        throwLastWin32Error("submit game update");
    std::string response;
    char buffer[512];
    do {
        if (!ReadFile(pipe.value, buffer, sizeof(buffer), &bytes, nullptr) || !bytes)
            throwLastWin32Error("read game update result");
        response.append(buffer, bytes);
        if (response.size() > 65536) throw std::runtime_error("oversized game update response");
    } while (response.back() != '\n');
    return response;
}
