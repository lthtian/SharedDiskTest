#include "nbd_transport.hpp"
#include "client_report.hpp"
#include <cassert>

namespace {
constexpr DWORD requestHeaderSize = 28;
constexpr logging::Module LOG{"Client.NBD"};
}

NbdTransport::NbdTransport(HANDLE port, SOCKET socket) : socket(socket) {
    if (!CreateIoCompletionPort(reinterpret_cast<HANDLE>(socket), port, 0, 0))
        throwLastWin32Error("associate NBD socket with client completion port");
}

NbdTransport::~NbdTransport() {
    assert(!sending && !receiving);
}

void NbdTransport::submit(uint16_t op, uint64_t offset, uint8_t* data, uint32_t length, CompleteCb done) {
    if (cancelled || !done || length > nbd::maxIo || (length && !data))
        throw std::invalid_argument("invalid async NBD submission");
    const bool report = op == nbd::reportStats && !offset && length == ClientReport::wireSize;
    if (!report && op != nbd::read && op != nbd::write && !(op == nbd::flush && !length))
        throw std::invalid_argument("invalid async NBD operation");

    const uint64_t cookie = ++nextCookie;
    auto& request = requests.try_emplace(cookie).first->second;
    request.op = op;
    request.cookie = cookie;
    request.offset = offset;
    request.length = length;
    request.data = data;
    request.done = std::move(done);
    auto& header = request.header;
    header.reserve(requestHeaderSize);
    put(header, nbd::requestMagic, 4);
    put(header, 0, 2);
    put(header, op, 2);
    put(header, cookie, 8);
    put(header, offset, 8);
    put(header, length, 4);

    sends.push_back(&request);
    ++remainingReplies;
    postSend();
    postReceive();
}

bool NbdTransport::owns(OVERLAPPED* operation) const {
    return operation == &sendIo || operation == &receiveIo;
}

void NbdTransport::postSend() {
    if (sending || sends.empty() || cancelled) return;
    auto& request = *sends.front();
    WSABUF buffers[2]{};
    DWORD count = 0;
    if (sendOffset < requestHeaderSize) {
        buffers[count++] = {requestHeaderSize - sendOffset,
                            reinterpret_cast<char*>(request.header.data() + sendOffset)};
    }
    const DWORD dataOffset = sendOffset > requestHeaderSize ? sendOffset - requestHeaderSize : 0;
    if (nbd::sendsPayload(request.op) && dataOffset < request.length) {
        buffers[count++] = {request.length - dataOffset, reinterpret_cast<char*>(request.data + dataOffset)};
    }
    sendIo = {};
    if (!request.started && request.op != nbd::flush && request.op != nbd::reportStats)
        LOG.trace() >> nbd::operationName(request.op) >> " send req=" >> request.cookie
                    >> " offset=" >> request.offset >> " bytes=" >> request.length;
    if (WSASend(socket, buffers, count, nullptr, 0, &sendIo, nullptr) == SOCKET_ERROR) {
        const int error = WSAGetLastError();
        if (error != WSA_IO_PENDING) throwWin32Error(error, "send async NBD request");
    }
    sending = true;
    request.started = true;
}

void NbdTransport::postReceive() {
    if (receiving || !remainingReplies || cancelled) return;
    auto* buffer = readBody ? readBody->data : replyHeader.data();
    const DWORD size = readBody ? readBody->length : static_cast<DWORD>(replyHeader.size());
    WSABUF span{size - receiveOffset, reinterpret_cast<char*>(buffer + receiveOffset)};
    receiveIo = {};
    receiveFlags = 0;
    if (WSARecv(socket, &span, 1, nullptr, &receiveFlags, &receiveIo, nullptr) == SOCKET_ERROR) {
        const int error = WSAGetLastError();
        if (error != WSA_IO_PENDING) throwWin32Error(error, "receive async NBD reply");
    }
    receiving = true;
}

void NbdTransport::complete(OVERLAPPED* operation, DWORD bytes, DWORD error) {
    if (!owns(operation)) throw std::invalid_argument("unexpected NBD completion");
    const bool isSend = operation == &sendIo;
    bool& pending = isSend ? sending : receiving;
    if (!pending) throw std::logic_error("duplicate NBD completion");
    pending = false;
    if (cancelled) return;
    if (error) throwWin32Error(error, isSend ? "NBD send completion" : "NBD receive completion");
    if (!bytes) throw std::runtime_error("NBD connection closed during I/O");
    if (isSend) sentBytes(bytes);
    else receivedBytes(bytes);
}

void NbdTransport::sentBytes(DWORD bytes) {
    auto& request = *sends.front();
    const DWORD size = requestHeaderSize + (nbd::sendsPayload(request.op) ? request.length : 0);
    if (bytes > size - sendOffset) throw std::runtime_error("invalid NBD send completion length");
    sendOffset += bytes;
    if (sendOffset == size) {
        sendOffset = 0;
        sends.pop_front();
        request.sent = true;
        finishRequest(request);
    }
    postSend();
}

void NbdTransport::receivedBytes(DWORD bytes) {
    const DWORD size = readBody ? readBody->length : static_cast<DWORD>(replyHeader.size());
    if (bytes > size - receiveOffset) throw std::runtime_error("invalid NBD receive completion length");
    receiveOffset += bytes;
    if (receiveOffset == size) {
        receiveOffset = 0;
        if (readBody) {
            Request* request = readBody;
            readBody = nullptr;
            finishReply(*request);
        } else {
            parseReplyHeader();
        }
    }
    postReceive();
}

void NbdTransport::parseReplyHeader() {
    if (number(replyHeader.data(), 4) != nbd::replyMagic)
        throw std::runtime_error("invalid NBD reply magic");
    const auto cookie = number(replyHeader.data() + 8, 8);
    auto found = requests.find(cookie);
    if (found == requests.end() || !found->second.started || found->second.replied)
        throw std::runtime_error("unexpected NBD reply cookie");
    auto& request = found->second;
    request.error = static_cast<uint32_t>(number(replyHeader.data() + 4, 4));
    if (!request.error && request.op == nbd::read && request.length) readBody = &request;
    else finishReply(request);
}

void NbdTransport::finishReply(Request& request) {
    --remainingReplies;
    request.replied = true;
    if (request.error)
        LOG.error() >> nbd::operationName(request.op) >> " reply req=" >> request.cookie >> " nbd_error=" >> request.error;
    else if (request.op != nbd::flush && request.op != nbd::reportStats)
        LOG.trace() >> nbd::operationName(request.op) >> " reply req=" >> request.cookie >> " result=OK";
    finishRequest(request);
}

void NbdTransport::finishRequest(Request& request) {
    // 回复的完成包可能先于发送完成包被取出，两者都已取出时才能复用上层缓冲区。
    if (!request.sent || !request.replied) return;
    const uint32_t error = request.error;
    const auto cookie = request.cookie;
    auto done = std::move(request.done);
    requests.erase(cookie);
    done(error);
}

void NbdTransport::cancel() noexcept {
    if (cancelled) return;
    cancelled = true;
    shutdown(socket, SD_BOTH);
    if (sending || receiving) CancelIoEx(reinterpret_cast<HANDLE>(socket), nullptr);
}

bool NbdTransport::idle() const {
    return !sending && !receiving && (cancelled || requests.empty());
}
