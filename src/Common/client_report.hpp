#pragma once
#include "net.hpp"
#include "latency.hpp"

struct ClientOperation {
    uint64_t bytes = 0;       // 成功的整笔驱动请求字节。
    uint64_t localBytes = 0;  // 其中由本地 RAM 满足的字节。
    LatencyHistogram latency; // 从接收驱动请求至准备提交回复。
};

// 同一挂盘连接按批发送增量；每个驱动请求归入一批，跨客户机可直接合并直方图。
struct ClientReport {
    ClientOperation read, write, flush;
    uint64_t errors = 0;
    static constexpr uint32_t wireSize = 8 + 3 * (24 + 8 * std::tuple_size<LatencyHistogram::Counts>::value);

    bool empty() const {
        return !errors && !read.latency.count() && !write.latency.count() && !flush.latency.count();
    }

    Bytes encode() const {
        Bytes frame;
        frame.reserve(wireSize);
        put(frame, errors, 8);
        for (auto* op : {&read, &write, &flush}) {
            put(frame, op->bytes, 8);
            put(frame, op->localBytes, 8);
            put(frame, op->latency.maxUs(), 8);
            for (auto count : op->latency.bins()) put(frame, count, 8);
        }
        return frame;
    }

    static bool decode(const Bytes& frame, ClientReport& out) {
        if (frame.size() != wireSize) return false;
        const auto* cursor = frame.data();
        auto next = [&cursor] { const auto value = number(cursor, 8); cursor += 8; return value; };
        ClientReport batch;
        batch.errors = next();
        if (batch.errors > UINT32_MAX) return false;
        for (auto* op : {&batch.read, &batch.write, &batch.flush}) {
            op->bytes = next();
            op->localBytes = next();
            const auto maximum = next();
            LatencyHistogram::Counts bins{};
            for (auto& count : bins) count = next();
            if (!op->latency.restore(bins, maximum) || op->localBytes > op->bytes ||
                op->bytes > op->latency.count() * nbd::maxIo) return false;
        }
        if (batch.flush.bytes) return false;
        out = batch;
        return true;
    }
};
