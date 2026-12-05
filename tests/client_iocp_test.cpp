#include "async_dispatch.hpp"
#include "nbd_transport.hpp"
#include <gtest/gtest.h>

namespace {
constexpr uint32_t sector = 512;

WNBD_IO_REQUEST diskRequest(WnbdRequestType type, uint64_t handle, uint64_t first, uint32_t count) {
    WNBD_IO_REQUEST request{};
    request.RequestType = type;
    request.RequestHandle = handle;
    if (type == WnbdReqTypeRead) {
        request.Cmd.Read.BlockAddress = first;
        request.Cmd.Read.BlockCount = count;
    } else if (type == WnbdReqTypeWrite) {
        request.Cmd.Write.BlockAddress = first;
        request.Cmd.Write.BlockCount = count;
    }
    return request;
}

struct WireRequest {
    uint16_t op;
    uint64_t offset;
    uint8_t* data;
    uint32_t length;
    std::function<void(uint32_t)> complete;
};

class DispatchProbe {
public:
    explicit DispatchProbe(uint64_t localBytes) : local(localBytes),
        dispatcher(64 * sector, false, true, local, summary, [this](uint16_t op, uint64_t offset, uint8_t* data,
            uint32_t length, std::function<void(uint32_t)> done) {
                wire.push_back({op, offset, data, length, std::move(done)});
            }, &report) {}

    void enqueue(const WNBD_IO_REQUEST& req, Bytes& bytes) {
        dispatcher.enqueue(req, bytes.data(), bytes.size(), [this](WNBD_IO_RESPONSE response, uint32_t readBytes) {
            results.push_back({response.RequestHandle, response.Status.ScsiStatus, readBytes});
        });
    }

    void finish(size_t index, uint32_t error = 0) {
        auto complete = std::move(wire.at(index).complete);
        wire.erase(wire.begin() + index);
        complete(error);
    }

    struct Result { uint64_t handle; uint8_t status; uint32_t bytes; };
    const std::vector<Result>& completed() const { return results; }
    const std::vector<WireRequest>& pending() const { return wire; }
    uint64_t usedBytes() const { return local.usedBytes(); }
    const ClientReport& statistics() const { return report; }

private:
    LocalWriteback local;            // 当前挂盘的本地回写空间。
    const std::string exportName{"F"};  // 模拟挂盘名称。
    logging::IoSummary summary{exportName}; // 测试与实际挂盘共用的汇总入口。
    ClientReport report;             // 从真实驱动请求分派路径产生的待发送统计。
    AsyncDispatch dispatcher;        // 经过与真实客户端相同的请求分派。
    std::vector<WireRequest> wire;   // 等待测试按指定顺序完成的网络请求。
    std::vector<Result> results;     // 交还驱动的次序及结果。
};

TEST(AsyncClientDispatch, MatchesTwoOutstandingReadsToTheirDriverHandles) {
    DispatchProbe probe(0);
    Bytes first(sector), second(2 * sector);
    probe.enqueue(diskRequest(WnbdReqTypeRead, 50, 1, 1), first);
    probe.enqueue(diskRequest(WnbdReqTypeRead, 90, 4, 2), second);
    ASSERT_EQ(probe.pending().size(), 2u);
    EXPECT_EQ(probe.pending()[0].offset, sector);
    EXPECT_EQ(probe.pending()[1].offset, 4 * sector);
    std::fill_n(probe.pending()[1].data, probe.pending()[1].length, uint8_t{0xb2});
    probe.finish(1);
    ASSERT_EQ(probe.completed().size(), 1u);
    EXPECT_EQ(probe.completed()[0].handle, 90u);
    EXPECT_EQ(probe.completed()[0].bytes, 2 * sector);
    EXPECT_EQ(probe.completed()[0].status, 0);
    std::fill_n(probe.pending()[0].data, probe.pending()[0].length, uint8_t{0xa1});
    probe.finish(0);
    ASSERT_EQ(probe.completed().size(), 2u);
    EXPECT_EQ(probe.completed()[1].handle, 50u);
    EXPECT_EQ(first, Bytes(sector, 0xa1));
    EXPECT_EQ(second, Bytes(2 * sector, 0xb2));
}

TEST(AsyncClientDispatch, ReportsLocalOnlyAndSplitIoOncePerDriverRequest) {
    DispatchProbe probe(sector);
    Bytes data(2 * sector);
    probe.enqueue(diskRequest(WnbdReqTypeWrite, 1, 0, 1), data);
    probe.enqueue(diskRequest(WnbdReqTypeRead, 2, 0, 1), data);
    ASSERT_TRUE(probe.pending().empty());
    probe.enqueue(diskRequest(WnbdReqTypeRead, 3, 0, 2), data);
    ASSERT_EQ(probe.pending().size(), 1u);
    probe.finish(0);
    probe.enqueue(diskRequest(WnbdReqTypeFlush, 4, 0, 0), data);
    probe.finish(0);
    probe.enqueue(diskRequest(WnbdReqTypeRead, 5, 64, 1), data);
    ClientReport decoded;
    ASSERT_TRUE(ClientReport::decode(probe.statistics().encode(), decoded));
    EXPECT_EQ(decoded.read.latency.count(), 2u);
    EXPECT_EQ(decoded.read.bytes, 3u * sector);
    EXPECT_EQ(decoded.read.localBytes, 2u * sector);
    EXPECT_EQ(decoded.write.localBytes, sector);
    EXPECT_EQ(decoded.flush.latency.count(), 1u);
    EXPECT_EQ(decoded.errors, 1u);
}

TEST(AsyncClientDispatch, MixedWriteBecomesVisibleOnlyAfterRemoteSuccess) {
    DispatchProbe probe(sector);
    Bytes write(2 * sector, 0x41), read(2 * sector);
    probe.enqueue(diskRequest(WnbdReqTypeWrite, 1, 0, 2), write);
    probe.enqueue(diskRequest(WnbdReqTypeRead, 2, 0, 2), read);
    ASSERT_EQ(probe.pending().size(), 1u);
    EXPECT_EQ(probe.pending()[0].op, nbd::write);
    EXPECT_EQ(probe.pending()[0].offset, sector);
    EXPECT_EQ(probe.pending()[0].length, sector);
    EXPECT_EQ(probe.usedBytes(), 0u);
    EXPECT_TRUE(probe.completed().empty());
    probe.finish(0);
    EXPECT_EQ(probe.usedBytes(), sector);
    ASSERT_EQ(probe.pending().size(), 1u);
    EXPECT_EQ(probe.pending()[0].op, nbd::read);
    EXPECT_EQ(probe.pending()[0].offset, sector);
    EXPECT_EQ(probe.pending()[0].length, sector);
    std::fill_n(probe.pending()[0].data, probe.pending()[0].length, uint8_t{0x72});
    probe.finish(0);
    std::fill(write.begin() + sector, write.end(), uint8_t{0x72});
    EXPECT_EQ(read, write);
    ASSERT_EQ(probe.completed().size(), 2u);
    EXPECT_EQ(probe.completed()[0].handle, 1u);
    EXPECT_EQ(probe.completed()[1].handle, 2u);
    EXPECT_EQ(probe.completed()[1].bytes, 2 * sector);
}

TEST(AsyncClientDispatch, RemoteWriteErrorLeavesLocalDataUnpublished) {
    DispatchProbe local(sector);
    Bytes data(2 * sector, 0x41);
    local.enqueue(diskRequest(WnbdReqTypeWrite, 1, 0, 2), data);
    ASSERT_EQ(local.pending().size(), 1u);
    local.finish(0, ERROR_WRITE_FAULT);
    EXPECT_EQ(local.usedBytes(), 0u);
    ASSERT_EQ(local.completed().size(), 1u);
    EXPECT_NE(local.completed()[0].status, 0);
}

TEST(AsyncClientDispatch, FuaWritesAndFlushesBeforeNextRead) {
    DispatchProbe remote(0);
    Bytes data(sector, 0x41);
    auto write = diskRequest(WnbdReqTypeWrite, 2, 0, 1);
    write.Cmd.Write.ForceUnitAccess = true;
    Bytes read(sector);
    remote.enqueue(write, data);
    remote.enqueue(diskRequest(WnbdReqTypeRead, 3, 0, 1), read);
    ASSERT_EQ(remote.pending().size(), 1u);
    EXPECT_EQ(remote.pending()[0].op, nbd::write);
    remote.finish(0);
    ASSERT_EQ(remote.pending().size(), 1u);
    EXPECT_EQ(remote.pending()[0].op, nbd::flush);
    EXPECT_TRUE(remote.completed().empty());
    remote.finish(0);
    ASSERT_EQ(remote.pending().size(), 1u);
    EXPECT_EQ(remote.pending()[0].op, nbd::read);
    remote.finish(0);
    ASSERT_EQ(remote.completed().size(), 2u);
    EXPECT_EQ(remote.completed()[0].handle, 2u);
    EXPECT_EQ(remote.completed()[1].handle, 3u);
}

DWORD takeCompletion(NbdTransport& transport, HANDLE port) {
    DWORD bytes = 0;
    ULONG_PTR key = 0;
    OVERLAPPED* op = nullptr;
    const BOOL ok = GetQueuedCompletionStatus(port, &bytes, &key, &op, 100);
    const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    if (!op) {
        if (error == WAIT_TIMEOUT) return 0;
        throwWin32Error(error, "dequeue test completion");
    }
    if (!transport.owns(op)) throw std::runtime_error("unexpected completion");
    transport.complete(op, bytes, error);
    return bytes;
}

// 对端分阶段发送，各阶段的发送或接收可被 Winsock 分成多个完成包。
void pumpBytes(NbdTransport& transport, HANDLE port, size_t expected) {
    const auto deadline = GetTickCount64() + 5000;
    size_t count = 0;
    while (count < expected) {
        count += takeCompletion(transport, port);
        if (GetTickCount64() >= deadline) throw std::runtime_error("client pipeline timed out");
    }
    EXPECT_EQ(count, expected);
}

void drain(NbdTransport& transport, HANDLE port) {
    const auto deadline = GetTickCount64() + 5000;
    while (!transport.idle()) {
        takeCompletion(transport, port);
        if (GetTickCount64() >= deadline) throw std::runtime_error("client pipeline did not drain");
    }
}

TEST(ClientNbdTransport, MatchesFragmentedReverseRepliesAndDrainsCancelledRead) {
    Winsock runtime;
    Socket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    auto address = endpoint("127.0.0.1", "1");
    address.sin_port = 0;
    int size = sizeof(address);
    ASSERT_EQ(bind(listener.fd, reinterpret_cast<sockaddr*>(&address), size), 0);
    ASSERT_EQ(getsockname(listener.fd, reinterpret_cast<sockaddr*>(&address), &size), 0);
    ASSERT_EQ(listen(listener.fd, 1), 0);
    Socket client(WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED));
    ASSERT_EQ(connect(client.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), 0)
        << "loopback connect WSA error " << WSAGetLastError();
    Socket peer(accept(listener.fd, nullptr, nullptr));
    DWORD timeout = 3000;
    ASSERT_EQ(setsockopt(peer.fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)), 0);
    Handle port{CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1)};
    ASSERT_TRUE(port.value);
    NbdTransport transport(port.value, client.fd);
    Bytes first(sector), second(2 * sector);
    std::vector<unsigned> completed;
    try {
        transport.submit(nbd::read, sector, first.data(), sector, [&](uint32_t error) {
            EXPECT_EQ(error, 0u);
            completed.push_back(1);
        });
        transport.submit(nbd::read, 4 * sector, second.data(), 2 * sector, [&](uint32_t error) {
            EXPECT_EQ(error, 0u);
            completed.push_back(2);
        });
        // 对端只有收到两个完整请求才会回复第一包。
        std::array<uint8_t, 56> headers{};
        pumpBytes(transport, port.value, headers.size());
        peer.read(headers.data(), headers.size());
        EXPECT_EQ(number(headers.data() + 16, 8), sector);
        EXPECT_EQ(number(headers.data() + 44, 8), 4 * sector);
        auto makeReply = [&](size_t position, size_t length, uint8_t value) {
            Bytes packet;
            put(packet, nbd::replyMagic, 4);
            put(packet, 0, 4);
            put(packet, number(headers.data() + position + 8, 8), 8);
            packet.insert(packet.end(), length, value);
            return packet;
        };
        const auto later = makeReply(28, second.size(), 0xb2);
        const auto earlier = makeReply(0, first.size(), 0xa1);
        peer.write(later.data(), 7);
        // 此时只有 7 字节可接收，读不到完整的 16 字节回复头。
        pumpBytes(transport, port.value, 7);
        EXPECT_TRUE(completed.empty());
        peer.write(later.data() + 7, later.size() - 7);
        sendBytes(peer, earlier);
        drain(transport, port.value);
        EXPECT_EQ(completed, (std::vector<unsigned>{2, 1}));
        EXPECT_EQ(first, Bytes(sector, 0xa1));
        EXPECT_EQ(second, Bytes(2 * sector, 0xb2));

        ClientReport batch;
        batch.write.latency.record(100);
        batch.write.bytes = batch.write.localBytes = sector;
        auto body = batch.encode();
        bool reported = false;
        transport.submit(nbd::reportStats, 0, body.data(), ClientReport::wireSize,
                         [&](uint32_t error) { EXPECT_EQ(error, 0u); reported = true; });
        Bytes reportFrame(28 + ClientReport::wireSize);
        pumpBytes(transport, port.value, reportFrame.size());
        peer.read(reportFrame.data(), reportFrame.size());
        EXPECT_EQ(number(reportFrame.data() + 6, 2), nbd::reportStats);
        EXPECT_TRUE(std::equal(body.begin(), body.end(), reportFrame.begin() + 28));
        Bytes ack;
        put(ack, nbd::replyMagic, 4); put(ack, 0, 4); put(ack, number(reportFrame.data() + 8, 8), 8);
        sendBytes(peer, ack);
        drain(transport, port.value);
        EXPECT_TRUE(reported);

        // 结束会话的同步交换与异步读写复用同一个 socket。
        uint8_t marker = 0x7d;
        client.write(&marker, 1);
        peer.read(&marker, 1);
        peer.write(&marker, 1);
        client.read(&marker, 1);
        EXPECT_EQ(marker, 0x7d);
        transport.submit(nbd::read, 0, first.data(), sector, [&](uint32_t) { ADD_FAILURE() << "cancelled callback"; });
    } catch (...) {
        transport.cancel();
        drain(transport, port.value);
        throw;
    }
    transport.cancel();
    drain(transport, port.value);
}
}
