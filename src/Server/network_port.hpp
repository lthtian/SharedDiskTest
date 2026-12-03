#pragma once
#include "net.hpp"
#include <atomic>
#include <functional>
#include <memory>
#include <thread>

class NetworkRuntime;

// ============================================================================
// NetworkConnection  |  管理单条连接的收发与关闭
// ============================================================================

class NetworkConnection : public std::enable_shared_from_this<NetworkConnection> {
public:
    using ReceiveCb = std::function<void(Bytes)>;
    using TaskCb = std::function<void()>;

    const sockaddr_in& peer() const { return address; }

    // 网络线程调用。允许同时挂起一笔接收和一笔发送。
    void recvExact(size_t length, ReceiveCb received);
    void sendAll(Bytes bytes, TaskCb sent);
    void onClose(TaskCb callback);
    void onReadEof(TaskCb callback);
    void close();
    void handshakeComplete();

    // 允许磁盘线程调用。成功入队的任务在网络线程执行一次。
    bool post(TaskCb callback);

private:
    friend class NetworkRuntime;
    NetworkConnection(std::weak_ptr<NetworkRuntime> runtime, Socket socket, const sockaddr_in& peer);

    std::weak_ptr<NetworkRuntime> runtime;  // 网络完成端口生命周期
    Socket socket;                        // 此连接的重叠 I/O socket
    sockaddr_in address;                  // 接入时记录的对端地址
    TaskCb closedCallback;                // 断开时释放协议会话
    TaskCb readEofCallback;               // 收到 FIN 时丢弃残帧，先排空此前请求的回复
    std::atomic<bool> closed{false};      // 也供发起 post 的磁盘线程读取
    bool receiving = false;               // 网络线程上当前存在一笔接收
    bool sending = false;                 // 网络线程上当前存在一笔发送
    ULONGLONG handshakeDeadline = 0;       // 握手逾期时间，零表示已完成握手
};

// ============================================================================
// NetworkPort  |  启动和停止网络线程
// ============================================================================

class NetworkPort {
public:
    using AcceptCb = std::function<void(std::shared_ptr<NetworkConnection>)>;

    NetworkPort() = default;
    ~NetworkPort();
    NetworkPort(const NetworkPort&) = delete;
    NetworkPort& operator=(const NetworkPort&) = delete;

    // listener 已绑定并 listen；调用方在网络线程外 start/stop。
    void start(Socket listener, AcceptCb accepted);
    void stop();

private:
    std::shared_ptr<NetworkRuntime> runtime; // 共享给网络线程，连接仅持有弱引用
    std::thread worker;                     // 顺序处理网络完成通知，不等待磁盘或单条连接
};
