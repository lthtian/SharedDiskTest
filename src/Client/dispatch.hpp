#pragma once
#include "net.hpp"
#include "wnbd_ioctl.h"
#include <chrono>
#include <mutex>

// This function is independent of the kernel handle. The regression test feeds it
// the same WNBD request structs that FETCH_REQ supplies on a guest.
inline uint32_t dispatchWnbdRequest(RemoteDisk& disk, const WNBD_IO_REQUEST& req,
                                    uint8_t* buffer, size_t capacity, WNBD_IO_RESPONSE& reply) {
    reply = {};
    reply.RequestHandle = req.RequestHandle;
    reply.RequestType = req.RequestType;
    uint32_t error = 22, readBytes = 0;
    if (req.RequestType == WnbdReqTypeRead || req.RequestType == WnbdReqTypeWrite) {
        bool reading = req.RequestType == WnbdReqTypeRead;
        uint64_t lba = reading ? req.Cmd.Read.BlockAddress : req.Cmd.Write.BlockAddress;
        uint64_t sectors = reading ? req.Cmd.Read.BlockCount : req.Cmd.Write.BlockCount;
        // WNBD 给出起始扇区和扇区数，NBD 使用字节偏移和字节长度。
        const auto diskSectors = disk.size() / 512;
        if (sectors <= capacity / 512 && lba <= diskSectors && sectors <= diskSectors - lba) {
            uint32_t length = static_cast<uint32_t>(sectors * 512);
            error = disk.request(reading ? nbd::read : nbd::write, lba * 512, buffer, length);
            if (!error && !reading && req.Cmd.Write.ForceUnitAccess)
                error = disk.supportsFlush() ? disk.request(nbd::flush, 0, nullptr, 0) : 22;
            if (!error && reading) readBytes = length;
        }
    } else if (req.RequestType == WnbdReqTypeFlush && disk.supportsFlush()) {
        error = disk.request(nbd::flush, 0, nullptr, 0);
    }
    if (error) {
        reply.Status.ScsiStatus = 0x02; // CHECK CONDITION
        reply.Status.SenseKey = error == 22 ? 0x05 : 0x04; // ILLEGAL REQUEST / HARDWARE ERROR
        reply.Status.ASC = error == 22 ? 0x24 : 0x44;
    }
    return readBytes;
}

// 网络锁只覆盖从发送请求到收完回复的过程。
// 即使读写线程正等驱动给请求，服务线程仍可取得锁并发送 FINISH_SESSION。
class MappingSession {
public:
    explicit MappingSession(RemoteDisk& remote, HANDLE event = nullptr) : preshutdown(event), disk(remote) {}

    const RemoteDisk& remoteDisk() const { return disk; }

    bool shuttingDown() const {
        return preshutdown && WaitForSingleObject(preshutdown, 0) == WAIT_OBJECT_0;
    }

    uint32_t forward(const WNBD_IO_REQUEST& req, uint8_t* data, size_t size, WNBD_IO_RESPONSE& reply) {
        if (!shuttingDown()) {
            std::lock_guard<std::timed_mutex> guard(wire);
            if (!shuttingDown()) {
                inSync = false;
                auto bytes = dispatchWnbdRequest(disk, req, data, size, reply);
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
        if (disk.request(nbd::finishSession, 0, nullptr, 0) != 0) {
            throw std::runtime_error("server refused writeback cleanup");
        }
    }

private:
    HANDLE preshutdown;
    std::timed_mutex wire;
    bool inSync = true;
    RemoteDisk& disk;
};
