#pragma once
#include "exports.hpp"

// 接管已 bind/listen 的 socket，析构时等待网络与磁盘的在途操作结束。
class NbdServer {
public:
    NbdServer(Socket listener, std::shared_ptr<Exports> exports);
    ~NbdServer();
    NbdServer(const NbdServer&) = delete;
    NbdServer& operator=(const NbdServer&) = delete;

private:
    struct State;
    std::unique_ptr<State> state;  // 服务端两个完成端口及导出的磁盘。
};
