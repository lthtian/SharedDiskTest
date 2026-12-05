#pragma once
#include "local_writeback.hpp"
#include "client_report.hpp"
#include "wnbd_ioctl.h"
#include <chrono>
#include <mutex>

// 分派已经过边界检查的读写请求。FUA 写须在修改任何本地或远端扇区前处理。
inline uint32_t transferWnbdSectors(RemoteDisk& disk, LocalWriteback* local, const WNBD_IO_REQUEST& req,
                                    uint64_t lba, uint32_t sectors, uint8_t* data, uint32_t& localBytes) {
    constexpr auto sectorSize = LocalWriteback::sectorSize;
    if (req.RequestType == WnbdReqTypeRead)
        return local ? local->read(disk, lba, sectors, data, localBytes)
                     : disk.request(nbd::read, lba * sectorSize, data, sectors * sectorSize);

    const bool fua = req.Cmd.Write.ForceUnitAccess;
    if (local) {
        if (fua || disk.isReadOnly()) return 22;
        return local->write(disk, lba, sectors, data, localBytes);
    }
    const auto error = disk.request(nbd::write, lba * sectorSize, data, sectors * sectorSize);
    if (error || !fua) return error;
    return disk.supportsFlush() ? disk.request(nbd::flush, 0, nullptr, 0) : 22;
}

inline constexpr logging::Module localWritebackLog{"Client.LocalWriteback"};

inline void recordClientReport(ClientReport& report, const WNBD_IO_REQUEST& req, uint32_t localBytes,
                               uint32_t error, IoClock::time_point start) {
    const bool reading = req.RequestType == WnbdReqTypeRead;
    const bool writing = req.RequestType == WnbdReqTypeWrite;
    if (!reading && !writing && req.RequestType != WnbdReqTypeFlush) return;
    if (error) {
        ++report.errors;
        return;
    }
    auto& op = reading ? report.read : writing ? report.write : report.flush;
    op.latency.record(elapsedUs(start));
    if (reading || writing) {
        const auto sectors = reading ? req.Cmd.Read.BlockCount : req.Cmd.Write.BlockCount;
        op.bytes += sectors * LocalWriteback::sectorSize;
        op.localBytes += localBytes;
    }
}

inline void recordClientIo(logging::IoSummary& summary, const WNBD_IO_REQUEST& req, uint32_t localBytes) {
    const bool reading = req.RequestType == WnbdReqTypeRead;
    const auto sectors = reading ? req.Cmd.Read.BlockCount : req.Cmd.Write.BlockCount;
    logging::IoDetails details;
    details.localBytes = localBytes;
    summary.record(reading ? "READ" : "WRITE", sectors * LocalWriteback::sectorSize, details);
}

// 成功时报告整笔 I/O 实际走过的两条路径。失败时远端可能已经完成部分写入。
inline void logLocalWritebackIo(const LocalWriteback& local, const WNBD_IO_REQUEST& req, uint32_t localBytes, uint32_t error,
                                const char* exception = nullptr) {
    const bool reading = req.RequestType == WnbdReqTypeRead;
    const auto lba = reading ? req.Cmd.Read.BlockAddress : req.Cmd.Write.BlockAddress;
    const auto sectors = reading ? req.Cmd.Read.BlockCount : req.Cmd.Write.BlockCount;
    const bool failed = error != 0 || exception != nullptr;
    logging::Line line(localWritebackLog.name, failed, failed ? logging::enabled : logging::traceEnabled);
    line >> (reading ? "READ" : "WRITE") >> " handle=" >> req.RequestHandle >> " lba=" >> lba
         >> " sectors=" >> sectors;
    if (exception) {
        line >> " result=error detail=" >> exception;
    } else if (error) {
        line >> " result=error code=" >> error;
        if (!reading && req.Cmd.Write.ForceUnitAccess) line >> " fua=1";
    } else {
        const auto remoteBytes = sectors * LocalWriteback::sectorSize - localBytes;
        line >> " local_bytes=" >> localBytes >> " remote_bytes=" >> remoteBytes
             >> " result=OK";
        if (!reading) line >> " used_bytes=" >> local.usedBytes() >> " groups=" >> local.groupCount();
    }
}

// 处理 FETCH_REQ 交付的磁盘请求，成功的读操作须一并向驱动返回数据。
inline uint32_t dispatchWnbdRequest(RemoteDisk& disk, const WNBD_IO_REQUEST& req, uint8_t* buffer,
                                    size_t capacity, WNBD_IO_RESPONSE& reply, LocalWriteback* local = nullptr,
                                    logging::IoSummary* summary = nullptr, ClientReport* report = nullptr) {
    const auto start = IoClock::now();
    reply = {};
    reply.RequestHandle = req.RequestHandle;
    reply.RequestType = req.RequestType;
    uint32_t error = 22, readBytes = 0, localBytes = 0;
    if (req.RequestType == WnbdReqTypeRead || req.RequestType == WnbdReqTypeWrite) {
        const bool reading = req.RequestType == WnbdReqTypeRead;
        const uint64_t lba = reading ? req.Cmd.Read.BlockAddress : req.Cmd.Write.BlockAddress;
        const uint32_t sectors = reading ? req.Cmd.Read.BlockCount : req.Cmd.Write.BlockCount;
        // WNBD 给出起始扇区和扇区数，NBD 使用字节偏移和字节长度。
        constexpr auto sectorSize = LocalWriteback::sectorSize;
        const auto diskSectors = disk.size() / sectorSize;
        if (sectors <= capacity / sectorSize && sectors <= nbd::maxIo / sectorSize &&
            lba <= diskSectors && sectors <= diskSectors - lba) {
            try {
                error = transferWnbdSectors(disk, local, req, lba, sectors, buffer, localBytes);
            } catch (const std::exception& e) {
                if (local) logLocalWritebackIo(*local, req, 0, 0, e.what());
                throw;
            }
            if (!error && reading) readBytes = sectors * sectorSize;
        }
        if (local) logLocalWritebackIo(*local, req, localBytes, error);
        if (!error && summary) recordClientIo(*summary, req, localBytes);
    } else if (req.RequestType == WnbdReqTypeFlush && disk.supportsFlush()) {
        error = disk.request(nbd::flush, 0, nullptr, 0);
    }
    if (error) {
        reply.Status.ScsiStatus = 0x02; // CHECK CONDITION
        reply.Status.SenseKey = error == 22 ? 0x05 : 0x04; // ILLEGAL REQUEST / HARDWARE ERROR
        reply.Status.ASC = error == 22 ? 0x24 : 0x44;
    }
    if (report) recordClientReport(*report, req, localBytes, error, start);
    return readBytes;
}

// 正常读写占用连接期间，预关机线程等候；连接排空后才发送 FINISH_SESSION。
class MappingSession {
public:
    explicit MappingSession(RemoteDisk& remote, HANDLE event = nullptr, uint64_t localWritebackBytes = 0)
        : preshutdown(event), disk(remote), local(localWritebackBytes), summary(remote.name()) {
        if (local.enabled())
            localWritebackLog >> "enabled limit_bytes=" >> localWritebackBytes
                              >> " flush_target=" >> (disk.supportsFlush() ? "remote" : "unsupported")
                              >> " local_on_flush=retain";
    }

    const RemoteDisk& remoteDisk() const { return disk; }
    LocalWriteback& localWriteback() { return local; }
    logging::IoSummary& ioSummary() { return summary; }
    ClientReport& pendingReport() { return pending; } // 仅在持有 wire 时读写。

    // 完成线程在第一笔请求开始时占用连接，最后一笔网络回复处理完再交给预关机线程。
    std::unique_lock<std::timed_mutex> beginAsyncBatch() {
        if (shuttingDown()) return {};
        std::unique_lock<std::timed_mutex> guard(wire);
        if (shuttingDown()) return {};
        inSync = false;
        return guard;
    }

    void endAsyncBatch(std::unique_lock<std::timed_mutex>& guard, bool complete) {
        if (guard.owns_lock()) {
            inSync = complete;
            guard.unlock();
        }
    }

    bool shuttingDown() const {
        return preshutdown && WaitForSingleObject(preshutdown, 0) == WAIT_OBJECT_0;
    }

    uint32_t forward(const WNBD_IO_REQUEST& req, uint8_t* data, size_t size, WNBD_IO_RESPONSE& reply) {
        if (!shuttingDown()) {
            std::lock_guard<std::timed_mutex> guard(wire);
            if (!shuttingDown()) {
                inSync = false;
                auto bytes = dispatchWnbdRequest(disk, req, data, size, reply, local.enabled() ? &local : nullptr,
                                                 &summary, disk.supportsStats() ? &pending : nullptr);
                inSync = true;
                return bytes;
            }
        }
        reply = {};
        reply.RequestType = req.RequestType;
        reply.RequestHandle = req.RequestHandle;
        reply.Status.ScsiStatus = 0x02; // CHECK CONDITION: medium not present
        reply.Status.SenseKey = 0x02;
        reply.Status.ASC = 0x3a;
        return 0;
    }

    void finishShutdown() {
        if (!shuttingDown()) {
            throw std::runtime_error("missing Windows preshutdown notification");
        }
        constexpr DWORD timeoutMs = 5000;
        std::unique_lock<std::timed_mutex> guard(wire, std::defer_lock);
        if (!guard.try_lock_for(std::chrono::milliseconds(timeoutMs))) {
            // 在途请求超时后断开连接，避免把 FINISH_SESSION 插入尚未完成的交换。
            shutdown(disk.nativeSocket(), SD_BOTH);
            throw std::runtime_error("in-flight I/O timed out; FINISH was not sent");
        }
        if (!inSync) {
            throw std::runtime_error("incomplete NBD exchange; FINISH was not sent");
        }
        for (int option : {SO_SNDTIMEO, SO_RCVTIMEO}) {
            if (setsockopt(disk.nativeSocket(), SOL_SOCKET, option,
                           reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs)) != 0) {
                throw std::runtime_error("could not set FINISH socket timeout");
            }
        }
        if (disk.supportsStats() && !pending.empty()) {
            auto frame = pending.encode();
            disk.request(nbd::reportStats, 0, frame.data(), static_cast<uint32_t>(frame.size()));
            pending = {};
        }
        if (disk.request(nbd::finishSession, 0, nullptr, 0) != 0) {
            throw std::runtime_error("server refused writeback cleanup");
        }
    }

private:
    HANDLE preshutdown;     // 服务模式下的 Windows 预关机事件。
    std::timed_mutex wire;  // 避免结束通知和仍在进行的网络交换交错。
    bool inSync = true;     // 所有在途 NBD 请求均已收齐回复。
    RemoteDisk& disk;       // 当前映射对应的服务端连接。
    LocalWriteback local;   // 随当前映射释放的本地回写。
    logging::IoSummary summary; // 按当前挂盘累计成功的驱动读写请求。
    ClientReport pending;   // 尚未在本连接上发送的驱动 I/O 统计。
};
