#include "mapping.hpp"
#include "dispatch.hpp"
#include <thread>
#include <array>
#include <atomic>

namespace {
constexpr wchar_t serviceName[] = L"SharedDiskTestClient";
constexpr logging::Module LOG{"Client.Service"};
SERVICE_STATUS_HANDLE registration;
std::array<HANDLE, 2> stopEvents{}; // 每块盘分别处理停止请求。
HANDLE shutdownEvent;              // 两块盘共用预关机通知。
sockaddr_in serverAddress{};
std::vector<std::string> exports;   // 服务管理的导出名。
uint64_t localWritebackBytes{};      // 单盘或双盘模式下游戏盘的本地回写额度，单位为字节。
uint64_t imageLocalWritebackBytes{}; // 双盘模式下镜像盘的本地回写额度，单位为字节。

void report(DWORD state, DWORD error = NO_ERROR) {
    SERVICE_STATUS status{};
    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = state;
    status.dwWin32ExitCode = error;
    if (state == SERVICE_RUNNING)
        status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_PRESHUTDOWN;
    if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING) {
        status.dwWaitHint = 30000;
        status.dwCheckPoint = 1;
    }
    SetServiceStatus(registration, &status);
}

// SCM 回调只通知服务线程，由服务线程处理卸盘和会话清理。
DWORD WINAPI control(DWORD code, DWORD, void*, void*) {
    if (code == SERVICE_CONTROL_PRESHUTDOWN) SetEvent(shutdownEvent);
    else if (code == SERVICE_CONTROL_STOP) {
        for (auto event : stopEvents) if (event) SetEvent(event);
    }
    else if (code != SERVICE_CONTROL_INTERROGATE) return ERROR_CALL_NOT_IMPLEMENTED;
    return NO_ERROR;
}

void logFailure(const char* message) {
    LOG.error() >> message;
    HANDLE log = RegisterEventSourceA(nullptr, "SharedDiskTestClient");
    if (log) {
        ReportEventA(log, EVENTLOG_ERROR_TYPE, 0, 1, nullptr, 1, 0, &message, nullptr);
        DeregisterEventSource(log);
    }
}

void serveMapping(size_t index, HANDLE serviceReady) {
    const auto& exportName = exports[index];
    const auto stopEvent = stopEvents[index];
    const auto localBytes = exports.size() == 2 && index == 0 ? imageLocalWritebackBytes : localWritebackBytes;
    RemoteDisk remote(serverAddress, exportName);
    MappingSession session(remote, shutdownEvent, localBytes);
    LOG >> "connected export=" >> exportName >> " bytes=" >> remote.size();
    const auto name = instance(exportName);

    Handle ready{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!ready.value) {
        throwLastWin32Error("create mapping ready event");
    }

    Handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!done.value) {
        throwLastWin32Error("create mapping done event");
    }

    std::exception_ptr failed;
    std::thread worker([&] {
        try {
            runMapping(session, name, ready.value);
        } catch (...) {
            failed = std::current_exception();
        }
        SetEvent(done.value);
    });

    HANDLE startup[] = {done.value, ready.value};
    HANDLE events[] = {shutdownEvent, done.value, stopEvent};
    if (WaitForMultipleObjects(2, startup, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        SetEvent(serviceReady);
        for (;;) {
            DWORD reason = WaitForMultipleObjects(3, events, FALSE, INFINITE);
            if (reason != WAIT_OBJECT_0 + 2) break;
            ResetEvent(stopEvent);
            try {
                LOG >> "stop received; safely ejecting disk=" >> name;
                unmap(name, GetCurrentProcessId());
                break;
            } catch (const std::exception& e) {
                logFailure(e.what());
            }
        }
    }

    if (session.shuttingDown()) {
        std::exception_ptr finishError;
        try {
            LOG >> "preshutdown received; requesting writeback cleanup export=" >> exportName;
            session.finishShutdown();
            LOG >> "server acknowledged writeback cleanup export=" >> exportName;
        } catch (...) {
            finishError = std::current_exception();
        }

        // 先尝试服务端清理，再断开本地虚拟盘，让等待中的 FETCH 返回。
        try {
            unmap(name, GetCurrentProcessId(), Removal::shutdownDisconnect);
        } catch (const std::exception& e) {
            LOG.error() >> "local shutdown disconnect disk=" >> name >> " error=" >> e.what();
        }
        worker.join();
        if (finishError) std::rethrow_exception(finishError);
        if (failed) std::rethrow_exception(failed);
        return;
    }

    worker.join();
    if (failed) std::rethrow_exception(failed);
    LOG >> "disconnecting export=" >> exportName;
    remote.request(nbd::disconnect, 0, nullptr, 0);
}

void WINAPI serviceMain(DWORD, wchar_t**) {
    std::array<Handle, 2> stops{Handle{CreateEventW(nullptr, TRUE, FALSE, nullptr)},
                                Handle{CreateEventW(nullptr, TRUE, FALSE, nullptr)}};
    Handle shutdown{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    for (size_t i = 0; i < exports.size(); ++i) stopEvents[i] = stops[i].value;
    shutdownEvent = shutdown.value;
    registration = RegisterServiceCtrlHandlerExW(serviceName, control, nullptr);
    if (!registration) {
        const DWORD error = GetLastError();
        LOG.error() >> "register service handler failed win32_error=" >> error;
        return;
    }
    report(SERVICE_START_PENDING);
    try {
        Handle ready{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        Handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        if (!ready.value || !done.value || !shutdownEvent || !stopEvents[0] ||
            (exports.size() == 2 && !stopEvents[1]))
            throw std::runtime_error("create service mapping events");

        std::atomic<size_t> active{exports.size()};
        std::atomic<bool> failed{false};
        std::array<std::thread, 2> workers;
        try {
            for (size_t i = 0; i < exports.size(); ++i) {
                workers[i] = std::thread([&, i] {
                    try {
                        serveMapping(i, ready.value);
                    } catch (const std::exception& e) {
                        failed = true;
                        logFailure(("mapping failed export=" + exports[i] + " error=" + e.what()).c_str());
                    }
                    if (--active == 0) SetEvent(done.value);
                });
            }
        } catch (...) {
            SetEvent(shutdownEvent);
            for (auto& worker : workers) if (worker.joinable()) worker.join();
            throw;
        }
        HANDLE events[] = {done.value, ready.value};
        if (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
            report(SERVICE_RUNNING);
        for (auto& worker : workers) if (worker.joinable()) worker.join();
        LOG >> "service stopped";
        report(SERVICE_STOPPED, failed ? ERROR_GEN_FAILURE : NO_ERROR);
    } catch (const std::exception& e) {
        logFailure(e.what());
        report(SERVICE_STOPPED, ERROR_GEN_FAILURE);
    }
}
}

void initializeClientLog(bool service) {
    if (!logging::initialize(L"mini-client.log", service, true) && service)
        logFailure("cannot initialize SharedDiskTest service log file");
}

int runService(const char* host, const char* port, std::vector<std::string> names,
               uint64_t writebackBytes, uint64_t imageWritebackBytes) {
    Winsock init;
    serverAddress = endpoint(host, port);
    exports = std::move(names);
    localWritebackBytes = writebackBytes;
    imageLocalWritebackBytes = imageWritebackBytes;
    LOG >> "starting service server=" >> host >> ':' >> port >> " exports=" >> exports.size()
        >> " local_writeback_limit_bytes=" >> localWritebackBytes
        >> " image_local_writeback_limit_bytes=" >> imageLocalWritebackBytes;
    SERVICE_TABLE_ENTRYW table[] = {{const_cast<wchar_t*>(serviceName), serviceMain}, {nullptr, nullptr}};
    if (!StartServiceCtrlDispatcherW(table)) {
        throwLastWin32Error("start via the Windows service manager");
    }
    return 0;
}
