#pragma once
#include "exports.hpp"
#include "server_stats.hpp"

// 接管已 bind/listen 的 socket，析构时等待网络与磁盘的在途操作结束。
class NbdServer {
public:
    NbdServer(Socket listener, std::shared_ptr<Exports> exports, std::shared_ptr<Exports> game = {});
    ~NbdServer();
    ServerStatsSnapshot statistics() const; // 线程安全，可由日志或界面线程调用。
    std::optional<ConnectionStats> statistics(uint64_t id) const; // 已断开时返回空值。
    NbdServer(const NbdServer&) = delete;
    NbdServer& operator=(const NbdServer&) = delete;

private:
    struct State;
    std::unique_ptr<State> state;  // 服务端两个完成端口及导出的磁盘。
};
