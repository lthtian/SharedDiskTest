#pragma once
#include "client_report.hpp"
#include <map>
#include <mutex>
#include <optional>

struct OperationStats {
    uint64_t bytes = 0;              // 累计成功回复的有效载荷字节。
    LatencySnapshot latency;         // 累计成功请求数、延迟分位数和最大值。
    uint64_t bytesPerSecond = 0;     // 最近已结束的一秒。
    uint64_t iops = 0;
    LatencySnapshot recentLatency;   // 最近已结束的十秒，空窗 samples 为 0。
};

struct TrafficStats {
    OperationStats read, write, flush;
    logging::IoDetails sources;      // 累计读取来源、缓存命中和写入覆盖。
    uint64_t errors = 0;             // 已发出错误回复。
    uint64_t abandoned = 0;          // 断线时尚未发完回复的完整请求。
    unsigned inFlight = 0, peakInFlight = 0; // 完整请求入队至回复发送完成。
    unsigned queued = 0, peakQueued = 0;     // 等待磁盘调度（含写屏障等待）。
};

struct ClientStats {
    OperationStats read, write, flush; // 窗口按服务端收到上报的时刻归集。
    uint64_t localReadBytes = 0, localWriteBytes = 0;
    uint64_t errors = 0, reports = 0, lastReportAtMs = 0;
};

struct ConnectionStats {
    uint64_t id = 0;                 // 此服务端实例内唯一，重连产生新 ID。
    std::string ip, exportName;
    unsigned port = 0;
    uint64_t attachedAtMs = 0;       // GetTickCount64 单调时钟。
    uint64_t lastActivityAtMs = 0;   // 挂盘、完成磁盘请求或收到客户机上报。
    TrafficStats traffic;
    ClientStats client;              // reports 为零表示尚未收到客户机观测值。
};

struct ServerStatsSnapshot {
    uint64_t sampledAtMs = 0, startedAtMs = 0;
    uint64_t lastActivityAtMs = 0;   // 最近一次挂盘、卸盘、磁盘完成或上报。
    uint64_t mounts = 0;             // 服务端启动以来成功挂盘次数。
    uint64_t cacheUsedBytes = 0;     // 当前导出卷 LRU 中的有效数据字节。
    TrafficStats total;              // 包含已断开连接，峰值按同时发生的请求计算。
    ClientStats clients;             // 所有连接已上报的客户机侧累计。
    std::vector<ConnectionStats> connections; // 当前成功挂盘的所有连接。
};

class OperationMeter {
public:
    void record(uint64_t second, uint32_t bytes, uint64_t us);
    void merge(uint64_t second, const ClientOperation& op);
    OperationStats snapshot(uint64_t second) const;

private:
    struct Bucket {
        uint64_t second = 0, bytes = 0;
        LatencyHistogram latency;
    };
    Bucket& current(uint64_t second);
    std::array<Bucket, 11> buckets{}; // 当前秒加十个完整秒。
    LatencyHistogram latency;         // 整段会话的耗时分布。
    uint64_t totalBytes = 0;          // 整段会话的载荷字节。
};

class ClientMeter {
public:
    void merge(uint64_t nowMs, const ClientReport& report);
    ClientStats snapshot(uint64_t second) const;
private:
    ClientStats counters;              // 本地字节数和上报状态。
    OperationMeter read, write, flush; // 按客户机驱动请求累计。
};

class TrafficMeter {
public:
    void enqueue();
    void dispatch();
    void complete(uint64_t second, uint16_t op, uint32_t bytes, uint32_t error,
                  const logging::IoDetails& details, uint64_t us);
    void abandon(unsigned inFlight, unsigned queued);
    TrafficStats snapshot(uint64_t second) const;

private:
    TrafficStats counters;             // 来源、错误和队列的计数。
    OperationMeter read, write, flush; // 分操作累计及滚动窗口。
};

class ServerStats {
public:
    uint64_t attach(const std::string& ip, unsigned port, const std::string& exportName);
    void enqueue(uint64_t id);
    void dispatch(uint64_t id);
    void complete(uint64_t id, uint16_t op, uint32_t bytes, uint32_t error,
                  const logging::IoDetails& details, uint64_t us);
    ConnectionStats detach(uint64_t id);
    void report(uint64_t id, const ClientReport& report);
    ServerStatsSnapshot snapshot() const;
    std::optional<ConnectionStats> snapshot(uint64_t id) const;

private:
    struct Connection {
        ConnectionStats snapshot(uint64_t second) const;
        ConnectionStats identity;
        TrafficMeter traffic;
        ClientMeter client;
    };
    mutable std::mutex mutex;                 // 同一快照内总表和会话表的一致性。
    std::map<uint64_t, Connection> sessions;  // 仅保留在线会话。
    TrafficMeter total;                       // 进程内累计和跨连接的当前负载。
    ClientMeter clients;                      // 包含已离线客户机的上报。
    uint64_t mounts = 0;                      // 同时用作单调递增的连接编号。
    uint64_t lastActivityAtMs = 0;            // 空闲时避免反复写入相同的日志。
    const uint64_t startedAtMs = GetTickCount64();
};

void logServerStats(const ServerStatsSnapshot& snapshot);
void logConnectionStats(const ConnectionStats& snapshot, bool final);
