#pragma once
#include "dispatch.hpp"
#include <deque>
#include <functional>
#include <memory>
#include <utility>

// 由同一完成线程调用。网络按 enqueue 顺序发报文，各笔可按不同顺序回包。
class AsyncDispatch {
public:
    using SubmitCb = std::function<void(uint16_t, uint64_t, uint8_t*, uint32_t, std::function<void(uint32_t)>)>;
    using DoneCb = std::function<void(WNBD_IO_RESPONSE, uint32_t)>;

    AsyncDispatch(uint64_t diskSize, bool readOnly, bool flushSupported, LocalWriteback& local,
                  logging::IoSummary& summary, SubmitCb submit, ClientReport* report = nullptr)
        : diskSectors(diskSize / LocalWriteback::sectorSize), readOnly(readOnly), flushSupported(flushSupported),
          local(local), summary(summary), submit(std::move(submit)), report(report) {}

    void enqueue(const WNBD_IO_REQUEST& req, uint8_t* data, size_t capacity, DoneCb done) {
        if (stopped) throw std::logic_error("dispatch after abort");
        waiting.push_back(std::make_shared<Request>(req, data, capacity, std::move(done)));
        pump();
    }

    // 网络会话中止后，外层统一结束对应的驱动请求并排空已提交的 I/O。
    void abort() noexcept {
        stopped = true;
        waiting.clear();
    }

private:
    struct Request {
        Request(const WNBD_IO_REQUEST& req, uint8_t* data, size_t capacity, DoneCb done)
            : req(req), data(data), capacity(capacity), done(std::move(done)) {}

        bool reading() const { return req.RequestType == WnbdReqTypeRead; }
        bool writing() const { return req.RequestType == WnbdReqTypeWrite; }
        bool fua() const { return writing() && req.Cmd.Write.ForceUnitAccess; }
        uint64_t lba() const { return reading() ? req.Cmd.Read.BlockAddress : req.Cmd.Write.BlockAddress; }
        uint32_t sectors() const { return reading() ? req.Cmd.Read.BlockCount : req.Cmd.Write.BlockCount; }

        WNBD_IO_REQUEST req;                              // 驱动请求及原始 RequestHandle。
        uint8_t* data;                                    // 外层持有到驱动回包完成。
        size_t capacity;                                  // 本笔请求可用的缓冲区大小。
        DoneCb done;                                      // 提交唯一一次驱动回包。
        IoClock::time_point start = IoClock::now();       // 含本地排队和本笔所有远端区间。
        std::optional<LocalWriteback::Transfer> transfer; // 跨网络回复保留的本地回写状态。
    };
    using RequestPtr = std::shared_ptr<Request>;

    void pump() {
        if (pumping) return; // 全本地请求可同步完成，由当前循环接着取下一项。
        pumping = true;
        while (!stopped && !exclusive && !waiting.empty()) {
            auto request = waiting.front();
            // 本地写和刷盘等待此前的本地读。纯远端普通操作由服务端按序调度。
            const bool needsExclusive = request->fua() || (local.enabled() && !request->reading());
            if (needsExclusive && localReads != 0) break;
            waiting.pop_front();
            exclusive = needsExclusive;
            if (local.enabled() && request->reading()) ++localReads;
            start(request);
        }
        pumping = false;
    }

    void start(const RequestPtr& request) {
        if (request->req.RequestType == WnbdReqTypeFlush && flushSupported) {
            flush(request);
            return;
        }
        if (!request->reading() && !request->writing()) {
            finish(request, 22);
            return;
        }

        constexpr auto sectorSize = LocalWriteback::sectorSize;
        const auto lba = request->lba();
        const auto sectors = request->sectors();
        if (sectors > request->capacity / sectorSize || sectors > nbd::maxIo / sectorSize ||
            lba > diskSectors || sectors > diskSectors - lba) {
            finish(request, 22);
            return;
        }
        if (local.enabled()) {
            startLocal(request);
            return;
        }

        const uint16_t op = request->reading() ? nbd::read : nbd::write;
        submit(op, lba * sectorSize, request->data, sectors * sectorSize, [this, request](uint32_t error) {
            if (stopped) return;
            if (!error && request->fua() && flushSupported) {
                flush(request);
                return;
            }
            if (!error && request->fua()) error = 22;
            finish(request, error);
        });
    }

    void flush(const RequestPtr& request) {
        submit(nbd::flush, 0, nullptr, 0, [this, request](uint32_t error) { finish(request, error); });
    }

    void startLocal(const RequestPtr& request) {
        if (request->writing() && (readOnly || request->fua())) {
            finish(request, 22);
            return;
        }
        auto& transfer = request->transfer.emplace(request->lba(), request->sectors(), request->data);
        uint32_t error = 0;
        if (request->reading()) transfer.prepareRead(local);
        else error = transfer.prepareWrite(local);
        continueLocal(request, error);
    }

    void continueLocal(const RequestPtr& request, uint32_t error) {
        if (stopped) return;
        if (error) {
            finish(request, error);
            return;
        }
        auto& transfer = *request->transfer;
        if (const auto range = transfer.nextRemote()) {
            submit(request->reading() ? nbd::read : nbd::write, range->offset, range->data, range->length,
                   [this, request](uint32_t result) { continueLocal(request, result); });
            return;
        }
        if (request->writing()) transfer.commitWrite(local);
        finish(request, 0);
    }

    void finish(const RequestPtr& request, uint32_t error) {
        if (stopped) return;
        WNBD_IO_RESPONSE response{};
        response.RequestHandle = request->req.RequestHandle;
        response.RequestType = request->req.RequestType;
        if (error) {
            response.Status.ScsiStatus = 0x02;
            response.Status.SenseKey = error == 22 ? 0x05 : 0x04;
            response.Status.ASC = error == 22 ? 0x24 : 0x44;
        }
        const auto localBytes = request->transfer ? request->transfer->localBytes() : 0;
        if (report) recordClientReport(*report, request->req, localBytes, error, request->start);
        if (request->reading() || request->writing()) {
            if (local.enabled()) logLocalWritebackIo(local, request->req, localBytes, error);
            if (!error) recordClientIo(summary, request->req, localBytes);
        }

        const uint32_t readBytes = !error && request->reading() ? request->sectors() * LocalWriteback::sectorSize : 0;
        request->done(response, readBytes);
        if (local.enabled() && request->reading()) --localReads;
        if (request->fua() || (local.enabled() && !request->reading())) exclusive = false;
        pump();
    }

    const uint64_t diskSectors;      // 挂盘时确认的导出容量。
    const bool readOnly;             // 导出是否只读。
    const bool flushSupported;       // 服务端声明的刷新能力。
    LocalWriteback& local;           // 本次映射私有的内存回写。
    logging::IoSummary& summary;     // 本地与远端区间合为一笔驱动请求统计。
    SubmitCb submit;                 // 按 TCP 顺序投递远端区间。
    ClientReport* report;            // 对端支持上报时累计整笔驱动请求。
    std::deque<RequestPtr> waiting;  // 被前序本地操作或 FUA 挡住的请求。
    size_t localReads = 0;           // 尚在读取同一本地回写视图的请求数。
    bool exclusive = false;          // 独占操作尚未完成。
    bool pumping = false;            // 当前正从队列取请求。
    bool stopped = false;            // 异常收尾后忽略后续完成通知。
};
