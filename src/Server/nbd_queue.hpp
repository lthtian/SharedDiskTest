#pragma once
#include "disk_io.hpp"
#include "latency.hpp"
#include <deque>
#include <memory>

struct NbdRequest {
    DiskRequest context;  // 对端、请求编号及本次 I/O 统计。
    uint16_t op;          // NBD 请求类型。
    uint64_t offset;      // 虚拟磁盘上的字节偏移。
    uint32_t length;      // 报文指定的数据长度。
    uint32_t error;       // 接收时检查出的协议错误，0 表示合法。
    Bytes data;           // 本请求独立持有的读写数据。
    IoClock::time_point received = IoClock::now(); // 完整请求头至回复发送完成。

    bool isDiskIo() const { return op == nbd::read || op == nbd::write || op == nbd::flush; }
};

using Request = std::shared_ptr<NbdRequest>;

// 每条连接一份，仅由网络完成线程推进。读可越过正在执行的读，但不能越过写或刷盘。
class NbdRequestQueue {
public:
    void push(const Request& request) { waiting.push_back(request); }
    void clear() { waiting.clear(); }

    Request takeReady() {
        if (exclusive || waiting.empty()) return {};
        const auto request = waiting.front();
        if (request->op == nbd::read) {
            ++reads;
        } else {
            if (reads) return {};
            exclusive = true;
        }
        waiting.pop_front();
        return request;
    }

    void complete(const Request& request) {
        if (request->op == nbd::read) --reads;
        else exclusive = false;
    }

private:
    std::deque<Request> waiting; // 按完整报文接收顺序排队。
    size_t reads = 0;            // 已发给磁盘端且尚未完成的读。
    bool exclusive = false;      // 写、刷盘或结束会话正在执行。
};
