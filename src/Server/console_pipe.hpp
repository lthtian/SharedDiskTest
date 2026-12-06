#pragma once
#include "server_stats.hpp"
#include <functional>
#include <thread>

using SnapshotFunc = std::function<ServerStatsSnapshot()>;

class ConsoleSnapshotPipe {
public:
    ConsoleSnapshotPipe(SnapshotFunc readStats, std::string ip, unsigned port,
                        std::string exportName, std::string writeback, std::string activeSuperIp, size_t cacheMiB);
    ~ConsoleSnapshotPipe();
    ConsoleSnapshotPipe(const ConsoleSnapshotPipe&) = delete;
    ConsoleSnapshotPipe& operator=(const ConsoleSnapshotPipe&) = delete;

private:
    void serve();
    std::string snapshot() const;
    SnapshotFunc readStats;      // 获取当前服务实例的一致快照。
    std::string ip;              // NBD 监听地址。
    unsigned port;               // NBD 端口。
    std::string exportName;      // 当前导出盘符。
    std::string writeback;       // 管理命令所需的回写盘符。
    std::string activeSuperIp;   // 此次服务启动时实际载入的超管地址。
    size_t cacheMiB;             // 此实例的缓存容量。
    Handle stop;                 // 取消管道等待与在途传输。
    std::thread worker;          // 管理连接独立于磁盘和网络 IOCP。
};
