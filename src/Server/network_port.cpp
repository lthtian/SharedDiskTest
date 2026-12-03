#include "network_port.hpp"
#include <mswsock.h>
#include <future>
#include <map>
#include <mutex>
#include <utility>

namespace {
constexpr logging::Module LOG{"Server.NetworkIOCP"};
constexpr DWORD handshakeTimeout = 15000;
constexpr DWORD addressSize = sizeof(sockaddr_in) + 16;

void closeSocket(Socket& socket) {
    if (socket.fd != INVALID_SOCKET) closesocket(std::exchange(socket.fd, INVALID_SOCKET));
}
}

// ============================================================================
// NetworkRuntime  |  投递网络 I/O，处理完成通知
// ============================================================================

class NetworkRuntime : public std::enable_shared_from_this<NetworkRuntime> {
public:
    NetworkRuntime(Socket listener, NetworkPort::AcceptCb accepted);
    void run(std::promise<void> ready);
    void stop();

    bool post(const std::shared_ptr<NetworkConnection>& connection, NetworkConnection::TaskCb callback);
    void receive(const std::shared_ptr<NetworkConnection>& connection, size_t length,
                 NetworkConnection::ReceiveCb received);
    void send(const std::shared_ptr<NetworkConnection>& connection, Bytes bytes, NetworkConnection::TaskCb sent);
    void remove(SOCKET socket) { connections.erase(socket); }

private:
    enum class Kind { accept, receive, send, task };

    // 基类地址就是交给内核的 OVERLAPPED，可从完成通知安全转回本次操作。
    class Operation final : public OVERLAPPED {
    public:
        Operation(Kind kind, std::shared_ptr<NetworkConnection> connection = {})
            : OVERLAPPED{}, kind(kind), connection(std::move(connection)) {}
        ~Operation() { if (acceptSocket != INVALID_SOCKET) closesocket(acceptSocket); }
    private:
        friend class NetworkRuntime;
        Kind kind;                                       // 完成通知对应的动作
        std::shared_ptr<NetworkConnection> connection;   // 保证套接字上下文活到完成
        SOCKET acceptSocket = INVALID_SOCKET;            // AcceptEx 尚未交给上层的 socket
        Bytes buffer;                                    // 内核收发期间地址固定
        size_t offset = 0;                               // 此次完整收发已处理的字节数
        DWORD flags = 0;                                 // WSARecv 的输入输出标志
        NetworkConnection::ReceiveCb received;            // 收齐后移交缓冲区
        NetworkConnection::TaskCb task;                   // 发送完成回调或磁盘端投递的网络任务
    };

    void postAccept();
    void submit(std::unique_ptr<Operation> operation);
    void complete(std::unique_ptr<Operation> operation, DWORD error, DWORD bytes);
    void acceptConnection(Operation& operation);
    void maintenance();
    void beginShutdown();

    Handle port;                                                 // 网络专用完成端口
    Socket listener;                                             // 监听 socket
    LPFN_ACCEPTEX acceptEx = nullptr;                             // 当前 Winsock 提供程序的 AcceptEx
    NetworkPort::AcceptCb accepted;                               // 新连接的协议入口
    std::map<SOCKET, std::shared_ptr<NetworkConnection>> connections; // 仅网络线程读写
    std::mutex postMutex;                                        // 原子协调外部 post 和 stop
    std::atomic<bool> stopping{false};                            // 禁止新外部任务进入
    std::atomic<size_t> outstanding{0};                           // 含已提交的内核 I/O 和自投递任务
    bool accepting = false;                                      // 已投递一笔 AcceptEx
    bool closing = false;                                        // 网络线程已取消活跃 socket
};

NetworkRuntime::NetworkRuntime(Socket socket, NetworkPort::AcceptCb callback)
    : port(CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1)),
      listener(std::move(socket)), accepted(std::move(callback)) {
    if (!port.value) throwLastWin32Error("create network completion port");
    if (!CreateIoCompletionPort(reinterpret_cast<HANDLE>(listener.fd), port.value, 0, 0)) {
        throwLastWin32Error("associate listening socket");
    }
    GUID guid = WSAID_ACCEPTEX;
    DWORD returned = 0;
    if (WSAIoctl(listener.fd, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid),
                 &acceptEx, sizeof(acceptEx), &returned, nullptr, nullptr) == SOCKET_ERROR) {
        throwWin32Error(WSAGetLastError(), "get AcceptEx");
    }
}

void NetworkRuntime::postAccept() {
    auto op = std::make_unique<Operation>(Kind::accept);
    op->buffer.resize(2 * addressSize);
    op->acceptSocket = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
    if (op->acceptSocket == INVALID_SOCKET) throwWin32Error(WSAGetLastError(), "create accept socket");
    DWORD bytes = 0;
    // NBD 的第一句问候来自服务端，因此 AcceptEx 不等客户端首包。
    if (!acceptEx(listener.fd, op->acceptSocket, op->buffer.data(), 0, addressSize,
                  addressSize, &bytes, op.get())) {
        const DWORD error = WSAGetLastError();
        if (error != WSA_IO_PENDING) throwWin32Error(error, "AcceptEx");
    }
    accepting = true;
    ++outstanding;
    op.release(); // 完成包持有操作，包括 API 同步返回成功的情况
}

bool NetworkRuntime::post(const std::shared_ptr<NetworkConnection>& conn, NetworkConnection::TaskCb callback) {
    auto op = std::make_unique<Operation>(Kind::task, conn);
    op->task = std::move(callback);
    std::lock_guard<std::mutex> guard(postMutex);
    if (stopping || conn->closed) return false;
    ++outstanding;
    // 其他线程可在 PostQueuedCompletionStatus 返回前取包，先移交所有权。
    auto* submitted = op.release();
    if (PostQueuedCompletionStatus(port.value, 0, 0, submitted)) return true;
    op.reset(submitted);
    --outstanding;
    return false;
}

void NetworkRuntime::stop() {
    std::lock_guard<std::mutex> guard(postMutex);
    if (!stopping.exchange(true)) PostQueuedCompletionStatus(port.value, 0, 0, nullptr);
}

void NetworkRuntime::receive(const std::shared_ptr<NetworkConnection>& conn, size_t length,
                             NetworkConnection::ReceiveCb received) {
    if (conn->receiving) throw std::logic_error("another receive is pending");
    if (!length) { received({}); return; }
    auto op = std::make_unique<Operation>(Kind::receive, conn);
    op->buffer.resize(length);
    op->received = std::move(received);
    conn->receiving = true;
    submit(std::move(op));
}

void NetworkRuntime::send(const std::shared_ptr<NetworkConnection>& conn, Bytes bytes,
                          NetworkConnection::TaskCb sent) {
    if (conn->sending) throw std::logic_error("another send is pending");
    if (bytes.empty()) { if (sent) sent(); return; }
    auto op = std::make_unique<Operation>(Kind::send, conn);
    op->buffer = std::move(bytes);
    op->task = std::move(sent);
    conn->sending = true;
    submit(std::move(op));
}

void NetworkRuntime::submit(std::unique_ptr<Operation> op) {
    static_cast<OVERLAPPED&>(*op) = {};
    auto& buffer = op->buffer;
    WSABUF span;
    span.len = static_cast<ULONG>(std::min<size_t>(MAXDWORD, buffer.size() - op->offset));
    span.buf = reinterpret_cast<char*>(buffer.data() + op->offset);
    auto& conn = *op->connection;
    op->flags = 0;
    const int result = op->kind == Kind::receive
        ? WSARecv(conn.socket.fd, &span, 1, nullptr, &op->flags, op.get(), nullptr)
        : WSASend(conn.socket.fd, &span, 1, nullptr, 0, op.get(), nullptr);
    if (result == SOCKET_ERROR) {
        const int error = WSAGetLastError();
        if (error != WSA_IO_PENDING) {
            LOG.error() >> "socket I/O submit failed error=" >> error;
            conn.close();
            return;
        }
    }
    ++outstanding;
    op.release();
}

void NetworkRuntime::acceptConnection(Operation& op) {
    Socket socket(std::exchange(op.acceptSocket, INVALID_SOCKET));
    if (setsockopt(socket.fd, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                   reinterpret_cast<const char*>(&listener.fd), sizeof(listener.fd)) == SOCKET_ERROR) {
        throwWin32Error(WSAGetLastError(), "update accepted socket");
    }
    sockaddr_in peer{};
    int length = sizeof(peer);
    if (getpeername(socket.fd, reinterpret_cast<sockaddr*>(&peer), &length) == SOCKET_ERROR) {
        throwWin32Error(WSAGetLastError(), "get accepted peer");
    }
    if (!CreateIoCompletionPort(reinterpret_cast<HANDLE>(socket.fd), port.value, 0, 0)) {
        throwLastWin32Error("associate accepted socket");
    }
    configureStream(socket);
    auto conn = std::shared_ptr<NetworkConnection>(new NetworkConnection(shared_from_this(), std::move(socket), peer));
    connections.emplace(conn->socket.fd, conn);
    try { accepted(conn); }
    catch (...) { conn->close(); throw; }
}

void NetworkRuntime::complete(std::unique_ptr<Operation> op, DWORD error, DWORD bytes) {
    if (op->kind == Kind::accept) {
        accepting = false;
        if (stopping) return;
        try { postAccept(); }
        catch (const std::exception& e) { LOG.error() >> "rearm accept: " >> e.what(); }
        if (!error) acceptConnection(*op);
        return;
    }
    auto& conn = *op->connection;
    if (op->kind == Kind::task) { op->task(); return; }
    if (conn.closed) return;
    if (error) { conn.close(); return; }
    if (!bytes) {
        if (op->kind == Kind::receive && conn.readEofCallback) {
            conn.receiving = false;
            auto callback = std::move(conn.readEofCallback);
            callback();
        } else {
            conn.close();
        }
        return;
    }
    if (bytes > op->buffer.size() - op->offset) throw std::runtime_error("invalid socket completion size");
    op->offset += bytes;
    if (conn.handshakeDeadline && op->kind == Kind::receive) {
        conn.handshakeDeadline = GetTickCount64() + handshakeTimeout;
    }
    if (op->offset < op->buffer.size()) {
        submit(std::move(op));
    } else if (op->kind == Kind::receive) {
        conn.receiving = false;
        op->received(std::move(op->buffer));
    } else {
        conn.sending = false;
        if (op->task) op->task();
    }
}

void NetworkRuntime::maintenance() {
    if (!accepting) {
        try { postAccept(); }
        catch (const std::exception& e) { LOG.error() >> "retry accept: " >> e.what(); }
    }
    const auto now = GetTickCount64();
    for (auto it = connections.begin(); it != connections.end(); ) {
        auto conn = (it++)->second;
        if (conn->handshakeDeadline && now >= conn->handshakeDeadline) conn->close();
    }
}

void NetworkRuntime::beginShutdown() {
    closing = true;
    closeSocket(listener);
    while (!connections.empty()) {
        auto conn = connections.begin()->second;
        conn->close();
    }
}

void NetworkRuntime::run(std::promise<void> ready) {
    try { postAccept(); ready.set_value(); }
    catch (...) { ready.set_exception(std::current_exception()); return; }
    auto nextMaintenance = GetTickCount64() + 500;
    while (!closing || outstanding.load()) {
        if (stopping && !closing) {
            beginShutdown();
            continue;
        }
        const auto now = GetTickCount64();
        if (!closing && now >= nextMaintenance) {
            maintenance();
            nextMaintenance = now + 500;
        }
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* overlapped = nullptr;
        const BOOL ok = GetQueuedCompletionStatus(port.value, &bytes, &key, &overlapped, 500);
        const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
        if (!overlapped) continue; // stop 唤醒或握手期限检查
        std::unique_ptr<Operation> op(static_cast<Operation*>(overlapped));
        --outstanding;
        auto conn = op->connection;
        try { complete(std::move(op), error, bytes); }
        catch (const std::exception& e) {
            LOG.error() >> "network completion: " >> e.what();
            if (conn) conn->close();
        }
    }
}

// ============================================================================
// NetworkConnection  |  管理单条连接的收发与关闭
// ============================================================================

NetworkConnection::NetworkConnection(std::weak_ptr<NetworkRuntime> owner, Socket socket, const sockaddr_in& peer)
    : runtime(std::move(owner)), socket(std::move(socket)), address(peer),
      handshakeDeadline(GetTickCount64() + handshakeTimeout) {}

void NetworkConnection::recvExact(size_t length, ReceiveCb callback) {
    if (closed) return;
    if (auto owner = runtime.lock()) owner->receive(shared_from_this(), length, std::move(callback));
}

void NetworkConnection::sendAll(Bytes bytes, TaskCb callback) {
    if (closed) return;
    if (auto owner = runtime.lock()) owner->send(shared_from_this(), std::move(bytes), std::move(callback));
}

bool NetworkConnection::post(TaskCb callback) {
    auto owner = runtime.lock();
    return owner && owner->post(shared_from_this(), std::move(callback));
}

void NetworkConnection::onClose(TaskCb callback) {
    if (closed) { callback(); return; }
    closedCallback = std::move(callback);
}

void NetworkConnection::onReadEof(TaskCb callback) { readEofCallback = std::move(callback); }
void NetworkConnection::handshakeComplete() { handshakeDeadline = 0; }

void NetworkConnection::close() {
    if (closed.exchange(true)) return;
    // 取消后仍等每个完成包到达，Operation 持有缓冲区和连接引用。
    if (auto owner = runtime.lock()) owner->remove(socket.fd);
    closeSocket(socket);
    readEofCallback = {};
    auto callback = std::move(closedCallback);
    if (callback) {
        try { callback(); }
        catch (const std::exception& e) { LOG.error() >> "close callback: " >> e.what(); }
    }
}

// ============================================================================
// NetworkPort  |  启动和停止网络线程
// ============================================================================

void NetworkPort::start(Socket listener, AcceptCb accepted) {
    if (runtime) throw std::logic_error("network port already started");
    auto owner = std::make_shared<NetworkRuntime>(std::move(listener), std::move(accepted));
    std::promise<void> ready;
    auto started = ready.get_future();
    worker = std::thread([owner, ready = std::move(ready)]() mutable { owner->run(std::move(ready)); });
    runtime = std::move(owner);
    try { started.get(); }
    catch (...) { stop(); throw; }
}

void NetworkPort::stop() {
    if (!runtime) return;
    runtime->stop();
    worker.join();
    runtime.reset();
}

NetworkPort::~NetworkPort() { stop(); }
