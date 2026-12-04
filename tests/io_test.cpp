#include "dispatch.hpp"
#include "mapping.hpp"
#include <gtest/gtest.h>
#include <future>

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    wchar_t logs[2]{};
    if (GetEnvironmentVariableW(L"SHAREDDISKTEST_TEST_LOGS", logs, 2) == 1 && logs[0] == L'1') {
        if (!logging::initialize(L"mini-server.log", false, true)) return 1;
    }
    return RUN_ALL_TESTS();
}

// Hold one READ reply so shutdown runs with a request outstanding on the wire.
TEST(ClientDispatch, FinishesSessionAfterInFlightRead) {
    Winsock winsock;
    Socket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    auto addr = endpoint("127.0.0.1", "1");
    addr.sin_port = 0;
    int len = sizeof(addr);
    ASSERT_EQ(bind(listener.fd, reinterpret_cast<sockaddr*>(&addr), len), 0);
    ASSERT_EQ(getsockname(listener.fd, reinterpret_cast<sockaddr*>(&addr), &len), 0);
    ASSERT_EQ(listen(listener.fd, 1), 0);
    Socket client = dial(addr);
    Socket peer(accept(listener.fd, nullptr, nullptr));
    DWORD timeout = 3000;
    for (SOCKET fd : {client.fd, peer.fd})
        ASSERT_EQ(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)), 0);

    Bytes hello;
    put(hello, nbd::magic, 8); put(hello, nbd::optionMagic, 8); put(hello, 3, 2);
    put(hello, 4096, 8); put(hello, nbd::serverFlags, 2);
    sendBytes(peer, hello);
    RemoteDisk disk(std::move(client), "F");
    uint8_t negotiation[21]; // client flags, NBD_OPT_EXPORT_NAME header, one-byte name
    peer.read(negotiation, sizeof(negotiation));

    Handle shutdownSignal{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!shutdownSignal.value) {
        throwLastWin32Error("create test shutdown signal");
    }
    MappingSession session(disk, shutdownSignal.value);
    auto reading = std::async(std::launch::async, [&] {
        WNBD_IO_REQUEST req{};
        req.RequestType = WnbdReqTypeRead;
        req.RequestHandle = 42;
        req.Cmd.Read.BlockCount = 1;
        Bytes data(512);
        WNBD_IO_RESPONSE reply{};
        EXPECT_EQ(session.forward(req, data.data(), data.size(), reply), data.size());
        EXPECT_EQ(reply.Status.ScsiStatus, 0);
        EXPECT_EQ(data.front(), 0xab);
    });
    uint8_t h[28];
    peer.read(h, sizeof(h));
    ASSERT_EQ(number(h + 6, 2), nbd::read);
    ASSERT_TRUE(SetEvent(shutdownSignal.value));
    std::promise<void> startingFinish;
    auto finish = std::async(std::launch::async, [&] {
        startingFinish.set_value();
        session.finishShutdown();
    });
    startingFinish.get_future().wait();
    fd_set pending{};
    FD_ZERO(&pending);
    FD_SET(peer.fd, &pending);
    timeval wait{0, 100000};
    EXPECT_EQ(select(0, &pending, nullptr, nullptr, &wait), 0);

    WNBD_IO_REQUEST late{};
    late.RequestType = WnbdReqTypeWrite;
    late.RequestHandle = 43;
    late.Cmd.Write.BlockCount = 1;
    Bytes data(512);
    WNBD_IO_RESPONSE rejected{};
    EXPECT_EQ(session.forward(late, data.data(), data.size(), rejected), 0u);
    EXPECT_EQ(rejected.RequestHandle, 43u);
    EXPECT_EQ(rejected.Status.ASC, 0x3a);

    auto reply = [&](bool sendData) {
        Bytes packet;
        put(packet, nbd::replyMagic, 4); put(packet, 0, 4);
        packet.insert(packet.end(), h + 8, h + 16);
        if (sendData) packet.insert(packet.end(), 512, 0xab);
        sendBytes(peer, packet);
    };
    reply(true);
    reading.get();
    peer.read(h, sizeof(h));
    EXPECT_EQ(number(h + 6, 2), nbd::finishSession);
    EXPECT_EQ(number(h + 8, 8), 2u);
    reply(false);
    finish.get();
    EXPECT_EQ(session.forward(late, data.data(), data.size(), rejected), 0u);
    EXPECT_EQ(rejected.Status.ASC, 0x3a);
}

TEST(ClientMapping, ValidatesDiskOwnerAndProcess) {
    WNBD_CONNECTION_INFO shown{}; // SHOW leaves ConnectionId at zero.
    auto& props = shown.Properties;
    strcpy_s(props.InstanceName, "MiniWnbd-F");
    strcpy_s(props.Owner, "MiniWnbd");
    props.Pid = 1234;

    EXPECT_TRUE(matchesMapping(props, "MiniWnbd-F", 1234));
    EXPECT_FALSE(matchesMapping(props, "MiniWnbd-F", 5678));
    EXPECT_FALSE(matchesMapping(props, "MiniWnbd-G", 1234));
    EXPECT_TRUE(matchesMapping(props, "MiniWnbd-F", 0));
    strcpy_s(props.Owner, "Other");
    EXPECT_FALSE(matchesMapping(props, "MiniWnbd-F", 0));
}
