#include "mapping.hpp"
#include "dispatch.hpp"
#include <thread>

namespace {
constexpr wchar_t serviceName[] = L"SharedDiskTestClient";
constexpr logging::Module LOG{"Client.Service"};
SERVICE_STATUS_HANDLE registration;
HANDLE stopEvent, shutdownEvent;
sockaddr_in serverAddress{};
std::string exportName;
uint64_t localWritebackBytes{}; // 当前挂盘会话的本地回写容量上限，单位为字节。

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
    else if (code == SERVICE_CONTROL_STOP) SetEvent(stopEvent);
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

void serveMapping() {
    RemoteDisk remote(serverAddress, exportName);
    MappingSession session(remote, shutdownEvent, localWritebackBytes);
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
        report(SERVICE_RUNNING);
        for (;;) {
            DWORD reason = WaitForMultipleObjects(3, events, FALSE, INFINITE);
            if (reason != WAIT_OBJECT_0 + 2) break;
            ResetEvent(stopEvent);
            try {
                LOG >> "stop received; safely ejecting disk=" >> name;
                unmap(name, GetCurrentProcessId());
                report(SERVICE_STOP_PENDING);
                break;
            } catch (const std::exception& e) {
                logFailure(e.what());
            }
        }
    }

    if (session.shuttingDown()) {
        report(SERVICE_STOP_PENDING);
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
    LOG >> "disconnecting export=" >> exportName >> " writeback=retain";
    remote.request(nbd::disconnect, 0, nullptr, 0);
}

void WINAPI serviceMain(DWORD, wchar_t**) {
    Handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const DWORD stopError = stop.value ? ERROR_SUCCESS : GetLastError();
    Handle shutdown{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const DWORD shutdownError = shutdown.value ? ERROR_SUCCESS : GetLastError();

    stopEvent = stop.value;
    shutdownEvent = shutdown.value;
    registration = RegisterServiceCtrlHandlerExW(serviceName, control, nullptr);
    if (!registration) {
        const DWORD error = GetLastError();
        LOG.error() >> "register service handler failed win32_error=" >> error;
        return;
    }
    report(SERVICE_START_PENDING);
    try {
        if (!stopEvent) {
            throwWin32Error(stopError, "create service stop event");
        }
        if (!shutdownEvent) {
            throwWin32Error(shutdownError, "create service shutdown event");
        }
        serveMapping();
        LOG >> "service stopped";
        report(SERVICE_STOPPED);
    } catch (const std::exception& e) {
        logFailure(e.what());
        report(SERVICE_STOPPED, ERROR_GEN_FAILURE);
    }
}
}

void initializeClientLog(bool service) {
    if (!logging::initialize(L"mini-client.log", service) && service)
        logFailure("cannot initialize SharedDiskTest service log file");
}

int runService(const char* host, const char* port, const char* name, uint64_t writebackBytes) {
    Winsock init;
    serverAddress = endpoint(host, port);
    exportName = name;
    localWritebackBytes = writebackBytes;
    instance(exportName);
    LOG >> "starting service server=" >> host >> ':' >> port >> " export=" >> name
        >> " local_writeback_limit_bytes=" >> localWritebackBytes;
    SERVICE_TABLE_ENTRYW table[] = {{const_cast<wchar_t*>(serviceName), serviceMain}, {nullptr, nullptr}};
    if (!StartServiceCtrlDispatcherW(table)) {
        throwLastWin32Error("start via the Windows service manager");
    }
    return 0;
}
