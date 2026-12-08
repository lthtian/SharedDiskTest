#pragma once
#include "server_stats.hpp"
#include <functional>
#include <thread>
#include "game_update.hpp"

using SnapshotFunc = std::function<ServerStatsSnapshot()>;

struct ConsoleVolumes {
    std::string imageDrive, gameDrive, centerIp, gameStateId;
    unsigned centerPort = 0;
};

class ConsoleSnapshotPipe {
public:
    ConsoleSnapshotPipe(SnapshotFunc readStats, std::string ip, unsigned port,
                        std::string exportName, std::string writeback, std::string activeSuperIp, size_t cacheMiB,
                        ConsoleVolumes volumes = {});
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
    ConsoleVolumes volumes;      // 导出盘符和游戏更新配置。
    Handle stop;                 // 取消管道等待与在途传输。
    std::thread worker;          // 管理连接独立于磁盘和网络 IOCP。
};

class GameUpdatePipe {
public:
    GameUpdatePipe(std::wstring name, GameUpdateCb update);
    ~GameUpdatePipe();

private:
    void serve();
    GameUpdateCb update; // 执行一次游戏更新并返回结果。
    Handle stop;         // 唤醒管道等待并通知当前任务结束。
    Handle pipe;         // 本地管理管道句柄。
    std::thread worker;  // 串行执行游戏更新的后台线程。
};

std::wstring gameUpdatePipeName(const std::wstring& ip, unsigned port);
std::string submitGameUpdate(const std::wstring& pipe, const std::string& app);
