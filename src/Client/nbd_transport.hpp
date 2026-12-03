#pragma once
#include "net.hpp"
#include <deque>
#include <functional>
#include <map>

// 在一个完成线程中推进已经握手的 NBD 连接。调用者持有 socket、端口及磁盘数据缓冲区。
class NbdTransport {
public:
    using Completion = std::function<void(uint32_t)>;

    NbdTransport(HANDLE port, SOCKET socket);
    ~NbdTransport();
    NbdTransport(const NbdTransport&) = delete;
    NbdTransport& operator=(const NbdTransport&) = delete;

    void submit(uint16_t op, uint64_t offset, uint8_t* data, uint32_t length, Completion done);
    bool owns(OVERLAPPED* operation) const;
    void complete(OVERLAPPED* operation, DWORD bytes, DWORD error);
    // 取消后继续取已提交操作的完成包，直到 idle()，再释放调用方的数据缓冲区。
    void cancel() noexcept;
    bool idle() const;

private:
    struct Request {
        Bytes header;                 // 这笔请求的网络序报文头。
        uint8_t* data = nullptr;      // 调用方保留至完成的磁盘数据。
        Completion done;              // 请求完成且缓冲区可以复用时通知上层。
        uint64_t cookie = 0;          // 网络回复携带的请求编号。
        uint64_t offset = 0;          // 虚拟磁盘内的字节偏移。
        uint32_t length = 0;          // 原请求的数据字节数。
        uint32_t error = 0;           // 服务端返回的 NBD 错误码。
        uint16_t op = 0;              // 读、写或刷盘。
        bool started = false;         // 第一段报文已经提交发送。
        bool sent = false;            // 已收到完整报文的发送完成通知。
        bool replied = false;         // 已收齐回复和可选的读数据。
    };

    void postSend();
    void postReceive();
    void sentBytes(DWORD bytes);
    void receivedBytes(DWORD bytes);
    void parseReplyHeader();
    void finishReply(Request& request);
    void finishRequest(Request& request);

    SOCKET socket;                           // 由挂盘会话持有的连接。
    std::map<uint64_t, Request> requests;    // 以网络编号匹配乱序回复，节点地址稳定。
    std::deque<Request*> sends;              // 按提交顺序发送完整报文。
    uint64_t nextCookie = 0;                 // 本次传输使用的请求编号。
    size_t remainingReplies = 0;             // 尚待接收完整回复的请求数。
    OVERLAPPED sendIo{};                     // 同时至多一个网络发送操作。
    OVERLAPPED receiveIo{};                  // 同时至多一个网络接收操作。
    bool sending = false;                    // 已提交发送，完成包尚未取出。
    bool receiving = false;                  // 已提交接收，完成包尚未取出。
    bool cancelled = false;                  // 失败后只排空已有的完成包。
    DWORD sendOffset = 0;                    // 当前请求已发送的报文字节数。
    DWORD receiveOffset = 0;                 // 当前回复头或读正文已收到的字节数。
    DWORD receiveFlags = 0;                  // WSARecv 的标志。
    std::array<uint8_t, 16> replyHeader{};   // NBD 简单回复头。
    Request* readBody = nullptr;             // 当前正在接收读正文的请求。
};
