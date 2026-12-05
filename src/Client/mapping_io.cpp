#include "mapping_io.hpp"
#include "async_dispatch.hpp"
#include "nbd_transport.hpp"
#include <winioctl.h>
#include <ntddscsi.h>
#include <atomic>
#include <condition_variable>
#include <thread>

namespace {
constexpr logging::Module LOG{"Client.WNBD"};
constexpr size_t maxRequests = 8;
constexpr ULONG_PTR deviceKey = 1;

HANDLE createPort() {
    auto port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (!port) throwLastWin32Error("create client completion port");
    return port;
}

bool mappingGone(DWORD error) {
    return error == ERROR_INVALID_HANDLE || error == ERROR_FILE_NOT_FOUND ||
           error == ERROR_DEVICE_NOT_CONNECTED || error == ERROR_DEV_NOT_EXIST;
}

// ============================================================================
// DriverRequest  |  保存单笔驱动请求的状态、缓冲区和重叠 I/O
// ============================================================================

enum class Stage { free, fetching, forwarding, replying };

struct DriverRequest {
    OVERLAPPED fetchIo{};                 // FETCH 的完成通知，提交线程可能仍在系统调用中。
    OVERLAPPED replyIo{};                 // SEND_RSP 的完成通知。
    WNBD_IOCTL_FETCH_REQ_COMMAND fetch{}; // 驱动交付的原请求。
    WNBD_IOCTL_SEND_RSP_COMMAND reply{};  // 独立保存至 SEND_RSP 完成。
    Bytes data = Bytes(nbd::maxIo);       // 本笔请求的写入数据或读回缓冲区。
    DWORD fetchError = 0;                 // FETCH 提交立即失败时的错误码。
    Stage stage = Stage::free;            // 仅由完成线程更新。
};

// 成功和 ERROR_IO_PENDING 都会产生一个真实完成包；立即失败则没有完成包。
DWORD submitIoctl(HANDLE adapter, void* command, DWORD size, DWORD output, OVERLAPPED& io) {
    if (DeviceIoControl(adapter, IOCTL_MINIPORT_PROCESS_SERVICE_IRP, command, size,
                        output ? command : nullptr, output, nullptr, &io)) return ERROR_SUCCESS;
    const DWORD error = GetLastError();
    return error == ERROR_IO_PENDING ? ERROR_SUCCESS : error;
}

// ============================================================================
// MappingIo  |  调度驱动取请求、网络转发和驱动回包
// ============================================================================

class MappingIo {
public:
    MappingIo(MappingSession& session, HANDLE adapter, UINT64 connection,
              const std::function<void()>& removeDevice)
        : session(session), adapter(adapter), connection(connection), removeDevice(removeDevice),
          network(port.value, session.remoteDisk().nativeSocket()),
          dispatch(session.remoteDisk().size(), session.remoteDisk().isReadOnly(),
                   session.remoteDisk().supportsFlush(), session.localWriteback(), session.ioSummary(),
                   [this](uint16_t op, uint64_t offset, uint8_t* data, uint32_t size, NbdTransport::CompleteCb done) {
                       network.submit(op, offset, data, size, std::move(done));
                   }, session.remoteDisk().supportsStats() ? &session.pendingReport() : nullptr) {
        if (!CreateIoCompletionPort(adapter, port.value, deviceKey, 0))
            throwLastWin32Error("associate WNBD adapter with client completion port");
    }

    void run(HANDLE ready) {
        std::thread fetchThread([this] { fetchLoop(); });
        if (ready) SetEvent(ready);
        for (;;) {
            try {
                maybeReport();
                if (network.idle() && !hasStage(Stage::forwarding)) session.endAsyncBatch(batch, true);
                if (!detached) scheduleFetch();
                if (detached && !hasStage(Stage::fetching) && !hasStage(Stage::replying) && network.idle()) break;
                if (removeRetryAt && GetTickCount64() >= removeRetryAt) removeFailedDevice();
                if (detached && !failure && !network.idle()) {
                    if (!drainDeadline) drainDeadline = GetTickCount64() + 5000;
                    if (GetTickCount64() >= drainDeadline)
                        throw std::runtime_error("NBD drain timed out after WNBD removal");
                }
                takeCompletion();
            } catch (...) {
                if (!failure) stopAfterFailure(std::current_exception());
            }
        }
        {
            std::lock_guard<std::mutex> guard(fetchMutex);
            stopFetcher = true;
        }
        fetchReady.notify_one();
        fetchThread.join();
        if (failure) std::rethrow_exception(failure);
    }

private:
    void maybeReport() {
        if (failure || !session.remoteDisk().supportsStats() || !reportFrame.empty() || session.shuttingDown()) return;
        const auto now = GetTickCount64();
        if (!detached && now < reportDue) return;
        reportDue = now + 1000;
        if (!batch.owns_lock()) batch = session.beginAsyncBatch();
        if (!batch.owns_lock()) return;
        auto& pending = session.pendingReport();
        if (pending.empty()) return;
        reportFrame = pending.encode();
        network.submit(nbd::reportStats, 0, reportFrame.data(), static_cast<uint32_t>(reportFrame.size()),
                       [this](uint32_t) { reportFrame.clear(); });
        pending = {};
    }

    bool hasStage(Stage stage) const {
        return std::any_of(requests.begin(), requests.end(), [stage](const DriverRequest& r) { return r.stage == stage; });
    }

    void scheduleFetch() {
        if (hasStage(Stage::fetching)) return;
        auto it = std::find_if(requests.begin(), requests.end(),
                               [](const DriverRequest& r) { return r.stage == Stage::free; });
        if (it == requests.end()) return;
        auto& r = *it;
        r.stage = Stage::fetching;
        {
            std::lock_guard<std::mutex> guard(fetchMutex);
            nextFetch = &r;
        }
        fetchReady.notify_one();
    }

    void fetchLoop() {
        for (;;) {
            DriverRequest* r;
            {
                std::unique_lock<std::mutex> guard(fetchMutex);
                fetchReady.wait(guard, [this] { return nextFetch || stopFetcher; });
                if (stopFetcher) return;
                r = nextFetch;
                nextFetch = nullptr;
            }
            // 完成包可能先于上一次 DeviceIoControl 返回。仅在提交线程复用 FETCH 结构。
            r->fetch = {};
            r->fetch.IoControlCode = IOCTL_WNBD_FETCH_REQ;
            r->fetch.ConnectionId = connection;
            r->fetch.DataBuffer = r->data.data();
            r->fetch.DataBufferSize = static_cast<UINT32>(r->data.size());
            r->fetchIo = {};
            r->fetchError = 0;
            const DWORD error = submitIoctl(adapter, &r->fetch, sizeof(r->fetch), sizeof(r->fetch), r->fetchIo);
            if (error) {
                r->fetchError = error;
                if (!PostQueuedCompletionStatus(port.value, 0, deviceKey, &r->fetchIo))
                    failedPost.store(r);
            }
        }
    }

    void takeCompletion() {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* io = nullptr;
        const BOOL ok = GetQueuedCompletionStatus(port.value, &bytes, &key, &io, 500);
        const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
        if (!io) {
            if (error != WAIT_TIMEOUT) throwWin32Error(error, "dequeue client I/O");
            // 提交 FETCH 和投递错误通知同时失败时，也必须归还该请求槽位。
            if (auto* r = failedPost.exchange(nullptr)) fetched(*r, 0, r->fetchError);
            return;
        }
        if (key != deviceKey) {
            network.complete(io, bytes, error);
            return;
        }
        for (auto& r : requests) {
            if (io == &r.fetchIo) {
                fetched(r, bytes, error ? error : r.fetchError);
                return;
            }
            if (io == &r.replyIo) {
                r.stage = Stage::free;
                if (error && !detached && !mappingGone(error) && !(session.shuttingDown() && error == ERROR_NOT_FOUND))
                    throwWin32Error(error, "complete WNBD SEND_RSP");
                if (mappingGone(error)) detached = true;
                return;
            }
        }
        throw std::runtime_error("unknown WNBD completion");
    }

    void fetched(DriverRequest& r, DWORD bytes, DWORD error) {
        r.stage = Stage::free;
        if (detached) return;
        if (mappingGone(error) || (session.shuttingDown() && error == ERROR_NOT_FOUND)) {
            detached = true;
            return;
        }
        if (error) throwWin32Error(error, "fetch WNBD request");
        if (bytes != sizeof(r.fetch)) throw std::runtime_error("short WNBD fetch");
        const auto& req = r.fetch.Request;
        if (req.RequestType == WnbdReqTypeDisconnect) {
            detached = true;
            return;
        }
        if (req.RequestType == WnbdReqTypeUnknown && !req.RequestHandle) return;
        if (req.RequestType != WnbdReqTypeFlush)
            LOG.trace() >> "driver request type=" >> static_cast<unsigned>(req.RequestType) >> " handle=" >> req.RequestHandle;
        if (!batch.owns_lock()) batch = session.beginAsyncBatch();
        if (session.shuttingDown() || !batch.owns_lock()) {
            WNBD_IO_RESPONSE response{};
            response.RequestType = req.RequestType;
            response.RequestHandle = req.RequestHandle;
            response.Status.ScsiStatus = 2;
            response.Status.SenseKey = 2;
            response.Status.ASC = 0x3a;
            reply(r, response, 0);
            return;
        }
        r.stage = Stage::forwarding;
        dispatch.enqueue(req, r.data.data(), r.data.size(),
                         [this, &r](WNBD_IO_RESPONSE response, uint32_t size) { reply(r, response, size); });
    }

    void reply(DriverRequest& r, const WNBD_IO_RESPONSE& response, uint32_t size) {
        r.stage = Stage::free;
        if (detached) return;
        r.reply = {};
        r.reply.IoControlCode = IOCTL_WNBD_SEND_RSP;
        r.reply.ConnectionId = connection;
        r.reply.Response = response;
        r.reply.DataBuffer = size ? r.data.data() : nullptr;
        r.reply.DataBufferSize = size;
        r.replyIo = {};
        if (response.Status.ScsiStatus && response.Status.ASC != 0x3a)
            LOG.error() >> "driver I/O failed handle=" >> response.RequestHandle >> " asc=" >> static_cast<unsigned>(response.Status.ASC);
        const DWORD error = submitIoctl(adapter, &r.reply, sizeof(r.reply), 0, r.replyIo);
        if (mappingGone(error) || (session.shuttingDown() && error == ERROR_NOT_FOUND)) {
            detached = true;
            return;
        }
        if (error) throwWin32Error(error, "submit WNBD SEND_RSP");
        r.stage = Stage::replying;
    }

    void stopAfterFailure(std::exception_ptr cause) {
        failure = cause;
        detached = true;
        dispatch.abort();
        network.cancel();
        session.endAsyncBatch(batch, false);
        // REMOVE 唤醒内核中正在等盘请求的 FETCH，并由驱动结束未完成的 SRB。
        removeFailedDevice();
    }

    void removeFailedDevice() {
        try {
            removeDevice();
            removeRetryAt = 0;
        } catch (const std::exception& e) {
            LOG.error() >> "cannot remove failed mapping: " >> e.what();
            CancelIoEx(adapter, nullptr);
            removeRetryAt = GetTickCount64() + 1000;
        }
    }

    MappingSession& session;                        // 挂盘属性及预关机协调。
    HANDLE adapter;                                 // 由 runMapping 持有的设备句柄。
    UINT64 connection;                              // 驱动分配的映射编号。
    const std::function<void()>& removeDevice;      // 终止设备上的未完成请求。
    Handle port{createPort()};                      // 本次挂盘唯一的完成端口。
    std::array<DriverRequest, maxRequests> requests; // 固定槽位同时限制在途数量和数据缓冲。
    NbdTransport network;                           // NBD 收发与回复匹配。
    Bytes reportFrame;                              // 统计报文在收发完成前保持有效。
    ULONGLONG reportDue = GetTickCount64() + 1000;  // 空闲期间也会由完成端口超时唤醒。
    AsyncDispatch dispatch;                         // 本地回写和远端分派。
    std::unique_lock<std::timed_mutex> batch;       // 远端请求未排空时独占连接。
    std::mutex fetchMutex;                          // 保护与取请求线程交接的槽位。
    std::condition_variable fetchReady;             // 有空余槽位或需要退出时唤醒。
    DriverRequest* nextFetch = nullptr;             // 等待提交的一笔 FETCH。
    std::atomic<DriverRequest*> failedPost{nullptr}; // 不能投递立即失败的通知时交还槽位。
    bool stopFetcher = false;                       // 请求取盘线程退出。
    bool detached = false;                          // 停止投递新 FETCH 并排空完成包。
    ULONGLONG drainDeadline = 0;                    // 设备已移除时等待迟到网络回复的截止时间。
    ULONGLONG removeRetryAt = 0;                    // 移盘暂时失败时重试，以唤醒未完成的 FETCH。
    std::exception_ptr failure;                     // 排空后向挂盘调用方报告的首个错误。
};
}

void runMappingIo(MappingSession& session, HANDLE adapter, UINT64 connectionId,
                  HANDLE ready, const std::function<void()>& removeDevice) {
    MappingIo io(session, adapter, connectionId, removeDevice);
    io.run(ready);
}
