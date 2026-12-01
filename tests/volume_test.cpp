#include "nbd_server.hpp"
#include "dispatch.hpp"
#include <gtest/gtest.h>
#include <filesystem>
#include <thread>

namespace {

constexpr uint64_t prefix = 1024 * 1024;
constexpr uint32_t sector = 512;
constexpr uint32_t baseSize = 8704;
constexpr char firstIp[] = "127.0.0.1";
constexpr char secondIp[] = "127.0.0.2";

Bytes patternedBase() {
    Bytes base(baseSize);
    for (size_t i = 0; i < base.size(); ++i)
        base[i] = static_cast<uint8_t>(i % 251);
    return base;
}

class MemorySource final : public VolumeSource {
public:
    explicit MemorySource(const Bytes& base) : bytes(base) {}
    uint64_t length() const override { return bytes.size(); }

    void read(uint64_t offset, uint8_t* output, uint32_t length) override {
        if (offset > bytes.size() || length > bytes.size() - offset) {
            throw std::runtime_error("read outside test base");
        }
        std::memcpy(output, bytes.data() + offset, length);
    }

private:
    const Bytes& bytes;
};

Bytes readDisk(RemoteDisk& disk, uint64_t offset, uint32_t length) {
    Bytes data(length);
    EXPECT_EQ(disk.request(nbd::read, offset, data.data(), length), 0u);
    return data;
}

void writeSector(RemoteDisk& disk, uint64_t offset, uint8_t value) {
    Bytes data(sector, value);
    EXPECT_EQ(disk.request(nbd::write, offset, data.data(), sector), 0u);
}

Bytes readFile(const std::filesystem::path& path, uint64_t offset, DWORD length) {
    Handle file{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.value == INVALID_HANDLE_VALUE) {
        throwLastWin32Error("open test result");
    }
    seekFile(file.value, offset);
    Bytes data(length);
    DWORD got;
    if (!ReadFile(file.value, data.data(), length, &got, nullptr)) {
        throwLastWin32Error("read test result");
    }
    data.resize(got);
    return data;
}

void expectIndex(const std::filesystem::path& path, std::initializer_list<uint64_t> offsets) {
    const size_t length = offsets.size() * sizeof(uint64_t);
    const auto data = readFile(path, 0, static_cast<DWORD>(length + 1));
    ASSERT_EQ(data.size(), length);
    if (length) EXPECT_EQ(std::memcmp(data.data(), offsets.begin(), length), 0);
}

void submit(MappingSession& session, WnbdRequestType type, uint64_t offset, Bytes& buffer,
            bool expectError = false, bool forceUnitAccess = false) {
    WNBD_IO_REQUEST request{};
    request.RequestType = type;
    request.RequestHandle = 42;
    const auto lba = offset / sector;
    const auto count = static_cast<uint32_t>(buffer.size() / sector);
    if (type == WnbdReqTypeRead) {
        request.Cmd.Read.BlockAddress = lba;
        request.Cmd.Read.BlockCount = count;
    } else if (type == WnbdReqTypeWrite) {
        request.Cmd.Write.BlockAddress = lba;
        request.Cmd.Write.BlockCount = count;
        request.Cmd.Write.ForceUnitAccess = forceUnitAccess;
    }
    WNBD_IO_RESPONSE reply{};
    const size_t bytes = session.forward(request, buffer.data(), buffer.size(), reply);
    EXPECT_EQ(reply.Status.ScsiStatus != 0, expectError);
    EXPECT_EQ(reply.RequestHandle, 42u);
    EXPECT_EQ(reply.RequestType, type);
    EXPECT_EQ(bytes, type == WnbdReqTypeRead && !expectError ? buffer.size() : 0);
}

class VolumeTest : public testing::Test {
protected:
    static void SetUpTestSuite() {
        wchar_t logs[2]{};
        if (GetEnvironmentVariableW(L"SHAREDDISKTEST_TEST_LOGS", logs, 2) == 1 && logs[0] == L'1')
            ASSERT_TRUE(logging::initialize(L"mini-server.log", false, true));
    }

    void SetUp() override {
        static unsigned nextDirectory = 0;
        const auto name = L"shareddisk-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                          std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(++nextDirectory);
        const auto path = std::filesystem::temp_directory_path() / name;
        ASSERT_TRUE(std::filesystem::create_directory(path));
        directory = path;
        exports = std::make_unique<Exports>("F", directory.wstring(),
            [this] { return std::make_unique<MemorySource>(baseBytes); });

        address = endpoint(firstIp, "1");
        address.sin_port = 0;
        int length = sizeof(address);
        ASSERT_EQ(bind(listener.fd, reinterpret_cast<sockaddr*>(&address), length), 0);
        ASSERT_EQ(getsockname(listener.fd, reinterpret_cast<sockaddr*>(&address), &length), 0);
        ASSERT_EQ(listen(listener.fd, 2), 0);
    }

    void TearDown() override {
        for (auto& worker : workers)
            if (worker.joinable()) worker.join();
        exports.reset();
        if (directory.empty()) return;

        for (const char* ip : {firstIp, secondIp}) {
            std::filesystem::remove(writeback(ip, ".rpi"));
            std::filesystem::remove(writeback(ip, ".rpd"));
        }
        EXPECT_TRUE(std::filesystem::remove(directory));
    }

    std::filesystem::path writeback(const char* ip, const char* extension) const {
        return directory / (std::string(ip) + "_F" + extension);
    }

    RemoteDisk connectFrom(const char* ip = firstIp, const char* name = "F") {
        Socket client(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        auto local = endpoint(ip, "1");
        local.sin_port = 0;
        if (bind(client.fd, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
            throw std::runtime_error("bind test client");
        }
        if (connect(client.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            throw std::runtime_error("connect test client");
        }
        configureStream(client);

        DWORD timeout = 3000;
        if (setsockopt(client.fd, SOL_SOCKET, SO_RCVTIMEO,
                       reinterpret_cast<const char*>(&timeout), sizeof(timeout)) != 0) {
            throw std::runtime_error("set test client timeout");
        }
        sockaddr_in remote{};
        int length = sizeof(remote);
        Socket accepted(accept(listener.fd, reinterpret_cast<sockaddr*>(&remote), &length));
        workers.emplace_back(serveNbd, std::move(accepted), std::ref(*exports), remote);
        return RemoteDisk(std::move(client), name);
    }

    void waitForLastConnection() { workers.back().join(); }

    const Bytes& baseContents() const { return baseBytes; }

private:
    Winsock winsock;
    Socket listener{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    sockaddr_in address{};
    const Bytes baseBytes = patternedBase();
    std::unique_ptr<Exports> exports;
    std::vector<std::thread> workers;
    std::filesystem::path directory;
};

TEST_F(VolumeTest, MergesIntervalsAndReadsMixedRanges) {
    auto disk = connectFrom();
    const auto index = writeback(firstIp, ".rpi");
    const auto data = writeback(firstIp, ".rpd");
    expectIndex(index, {});

    writeSector(disk, prefix + sector, 0);
    writeSector(disk, prefix + 3 * sector, 0xaa);
    expectIndex(index, {prefix + sector, prefix + 2 * sector, prefix + 3 * sector, prefix + 4 * sector});

    Bytes expected = baseContents();
    std::fill_n(expected.begin() + sector, sector, uint8_t{0});
    std::fill_n(expected.begin() + 3 * sector, sector, uint8_t{0xaa});
    EXPECT_EQ(readDisk(disk, prefix, baseSize), expected);
    EXPECT_EQ(readFile(data, prefix + 3 * sector, sector), Bytes(sector, 0xaa));
    const auto attributes = GetFileAttributesW(data.c_str());
    ASSERT_NE(attributes, INVALID_FILE_ATTRIBUTES);
    EXPECT_TRUE(attributes & FILE_ATTRIBUTE_SPARSE_FILE);

    writeSector(disk, prefix + 2 * sector, 0xbb);
    writeSector(disk, prefix + 2 * sector, 0xcc);
    expectIndex(index, {prefix + sector, prefix + 4 * sector});
    std::fill_n(expected.begin() + 2 * sector, sector, uint8_t{0xcc});
    EXPECT_EQ(readDisk(disk, prefix, baseSize), expected);
    EXPECT_EQ(disk.request(nbd::flush, 0, nullptr, 0), 0u);
}

TEST_F(VolumeTest, PublishesMbrAndMapsTheSourceOffset) {
    auto disk = connectFrom();
    EXPECT_EQ(disk.size(), prefix + baseSize);
    const auto mbr = readDisk(disk, 0, sector);
    EXPECT_EQ(mbr[510], 0x55);
    EXPECT_EQ(mbr[511], 0xaa);
    EXPECT_EQ(mbr[450], 7);
    EXPECT_EQ(readDisk(disk, prefix, baseSize), baseContents());

    Bytes expected(sector);
    expected.insert(expected.end(), baseContents().begin(), baseContents().begin() + sector);
    EXPECT_EQ(readDisk(disk, prefix - sector, 2 * sector), expected);
}

TEST_F(VolumeTest, ClientsHaveIndependentViews) {
    auto a = connectFrom();
    auto b = connectFrom(secondIp);
    EXPECT_THROW(connectFrom(), std::runtime_error);
    EXPECT_THROW(connectFrom(firstIp, "G"), std::runtime_error);

    writeSector(a, prefix + sector, 0xaa);
    EXPECT_EQ(readDisk(b, prefix, baseSize), baseContents());
    writeSector(b, prefix + sector, 0xdd);
    EXPECT_EQ(readDisk(a, prefix + sector, sector), Bytes(sector, 0xaa));
    EXPECT_EQ(readDisk(b, prefix + sector, sector), Bytes(sector, 0xdd));
    expectIndex(writeback(firstIp, ".rpi"), {prefix + sector, prefix + 2 * sector});
    expectIndex(writeback(secondIp, ".rpi"), {prefix + sector, prefix + 2 * sector});
}

TEST_F(VolumeTest, IndexFailureIsRolledBack) {
    auto disk = connectFrom();
    const auto path = writeback(firstIp, ".rpi");
    writeSector(disk, prefix + sector, 0xaa);

    // Only the new record is locked, so the old index can be restored.
    Handle file{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    ASSERT_NE(file.value, INVALID_HANDLE_VALUE);
    OVERLAPPED region{};
    region.Offset = sizeof(ByteRange);
    ASSERT_TRUE(LockFileEx(file.value, LOCKFILE_FAIL_IMMEDIATELY, 0, sizeof(ByteRange), 0, &region));

    Bytes payload(sector, 0xff);
    EXPECT_EQ(disk.request(nbd::write, prefix + 6 * sector, payload.data(), sector), 5u);
    ASSERT_TRUE(UnlockFileEx(file.value, 0, sizeof(ByteRange), 0, &region));
    expectIndex(path, {prefix + sector, prefix + 2 * sector});
    EXPECT_EQ(readDisk(disk, prefix + sector, sector), Bytes(sector, 0xaa));
    EXPECT_EQ(readDisk(disk, prefix + 6 * sector, sector),
              Bytes(baseContents().begin() + 6 * sector, baseContents().begin() + 7 * sector));
}

TEST_F(VolumeTest, KeepsWritebackAfterTransportLossAndManualDisconnect) {
    {
        auto disk = connectFrom();
        writeSector(disk, prefix, 0xee);
    } // Close the socket without DISC or FINISH.
    waitForLastConnection();

    {
        auto disk = connectFrom();
        EXPECT_EQ(readDisk(disk, prefix, sector), Bytes(sector, 0xee));
        EXPECT_EQ(disk.request(nbd::disconnect, 0, nullptr, 0), 0u);
    }
    waitForLastConnection();

    auto disk = connectFrom();
    EXPECT_EQ(readDisk(disk, prefix, sector), Bytes(sector, 0xee));
}

TEST_F(VolumeTest, FinishDeletesOnlyTheRequestingClientsWriteback) {
    auto b = connectFrom(secondIp);
    auto a = connectFrom();
    writeSector(a, prefix, 0xab);
    writeSector(b, prefix, 0xdd);

    ASSERT_EQ(a.request(nbd::finishSession, 0, nullptr, 0), 0u);
    waitForLastConnection();
    EXPECT_FALSE(std::filesystem::exists(writeback(firstIp, ".rpi")));
    EXPECT_FALSE(std::filesystem::exists(writeback(firstIp, ".rpd")));
    EXPECT_EQ(readDisk(b, prefix, sector), Bytes(sector, 0xdd));

    auto fresh = connectFrom();
    EXPECT_EQ(readDisk(fresh, prefix, baseSize), baseContents());
    expectIndex(writeback(firstIp, ".rpi"), {});

    EXPECT_EQ(b.request(nbd::finishSession, 0, nullptr, 0), 0u);
    EXPECT_FALSE(std::filesystem::exists(writeback(secondIp, ".rpi")));
    EXPECT_FALSE(std::filesystem::exists(writeback(secondIp, ".rpd")));
}

TEST_F(VolumeTest, ForwardsWnbdRequestsAndValidatesRanges) {
    auto disk = connectFrom();
    MappingSession session(disk);
    Bytes actual(baseSize);
    submit(session, WnbdReqTypeRead, prefix, actual);
    EXPECT_EQ(actual, baseContents());

    Bytes cross(2 * sector, 0xab), single(sector, 0xc1);
    submit(session, WnbdReqTypeWrite, prefix + 7 * sector, cross);
    submit(session, WnbdReqTypeWrite, prefix + 6 * sector, single);
    submit(session, WnbdReqTypeWrite, disk.size() - sector, single, /*expectError=*/false, /*forceUnitAccess=*/true);
    submit(session, WnbdReqTypeFlush, 0, single);
    submit(session, WnbdReqTypeRead, prefix, actual);

    Bytes expected = baseContents();
    std::copy(cross.begin(), cross.end(), expected.begin() + 7 * sector);
    std::copy(single.begin(), single.end(), expected.begin() + 6 * sector);
    std::copy(single.begin(), single.end(), expected.end() - sector);
    EXPECT_EQ(actual, expected);
    EXPECT_EQ(readDisk(disk, prefix, baseSize), expected);

    submit(session, WnbdReqTypeRead, disk.size(), single, true);
    submit(session, WnbdReqTypeUnmap, 0, single, true);
    EXPECT_EQ(disk.request(nbd::write, disk.size(), single.data(), sector), 22u);
    EXPECT_EQ(disk.request(nbd::write, prefix + 1, single.data(), sector), 22u);
}

TEST_F(VolumeTest, LocalWritebackSpillsOnlyNewSectorsAndSurvivesFlush) {
    auto disk = connectFrom();
    MappingSession session(disk, nullptr, 2 * sector);
    const auto index = writeback(firstIp, ".rpi");
    Bytes single(sector, 0xff);
    submit(session, WnbdReqTypeWrite, prefix + 2 * sector, single);
    expectIndex(index, {});

    // 扇区 2 已在本地。最后一份额度给扇区 0，扇区 1 和 3~4 写往服务端。
    Bytes payload(5 * sector);
    for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<uint8_t>(0xa0 + i / sector);
    submit(session, WnbdReqTypeWrite, prefix, payload);
    expectIndex(index, {prefix + sector, prefix + 2 * sector, prefix + 3 * sector, prefix + 5 * sector});

    Bytes empty;
    submit(session, WnbdReqTypeFlush, 0, empty);
    expectIndex(index, {prefix + sector, prefix + 2 * sector, prefix + 3 * sector, prefix + 5 * sector});
    Bytes serverView = baseContents();
    std::copy_n(payload.begin() + sector, sector, serverView.begin() + sector);
    std::copy(payload.begin() + 3 * sector, payload.end(), serverView.begin() + 3 * sector);
    EXPECT_EQ(readDisk(disk, prefix, baseSize), serverView);

    Bytes expected = baseContents();
    std::copy(payload.begin(), payload.end(), expected.begin());
    Bytes actual(baseSize);
    submit(session, WnbdReqTypeRead, prefix, actual);
    EXPECT_EQ(actual, expected);
}

TEST_F(VolumeTest, LocalWritebackKeepsOutOfOrderSectorsAcrossGroups) {
    auto disk = connectFrom();
    MappingSession session(disk, nullptr, 7 * sector);
    constexpr uint32_t sectorsPerGroup = 128;
    constexpr uint64_t start = prefix - sectorsPerGroup * sector;
    Bytes expected = readDisk(disk, start, (sectorsPerGroup + 4) * sector);

    // 先写末尾，再向前和中间插入，覆盖位图中 63/64 两侧的排名计算。
    for (uint32_t position : {127u, 3u, 64u, 63u}) {
        Bytes data(sector, static_cast<uint8_t>(position));
        submit(session, WnbdReqTypeWrite, start + position * sector, data);
        std::copy(data.begin(), data.end(), expected.begin() + position * sector);
    }
    Bytes actual(expected.size());
    submit(session, WnbdReqTypeRead, start, actual);
    EXPECT_EQ(actual, expected);

    // 跨组写 126~130。127 已有，126、128、129 用尽剩余三份额度，130 发往服务端。
    Bytes cross(5 * sector);
    for (size_t i = 0; i < cross.size(); ++i)
        cross[i] = static_cast<uint8_t>(0xa0 + i / sector);
    submit(session, WnbdReqTypeWrite, prefix - 2 * sector, cross);
    expectIndex(writeback(firstIp, ".rpi"), {prefix + 2 * sector, prefix + 3 * sector});
    std::copy(cross.begin(), cross.end(), expected.begin() + (sectorsPerGroup - 2) * sector);
    submit(session, WnbdReqTypeRead, start, actual);
    EXPECT_EQ(actual, expected);
}

TEST_F(VolumeTest, WritesWholeGroupsWithExistingSectors) {
    auto disk = connectFrom();
    constexpr uint32_t bytes = 256 * sector;
    constexpr uint64_t offset = 64 * sector;
    MappingSession session(disk, nullptr, bytes);
    Bytes single(sector, 0xff);
    submit(session, WnbdReqTypeWrite, 180 * sector, single);

    // 一次覆盖首尾两个半组和中间一个完整的组；中间已有的扇区占用原额度。
    Bytes expected(bytes);
    for (size_t i = 0; i < expected.size(); ++i)
        expected[i] = static_cast<uint8_t>(i / sector);
    submit(session, WnbdReqTypeWrite, offset, expected);
    Bytes actual(bytes);
    submit(session, WnbdReqTypeRead, offset, actual);
    EXPECT_EQ(actual, expected);
    expectIndex(writeback(firstIp, ".rpi"), {});
}

TEST_F(VolumeTest, NormalShutdownDiscardsLocalAndSpilledSectorsOnRemount) {
    Bytes actual(2 * sector);
    {
        auto disk = connectFrom(firstIp);
        Handle signal{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        ASSERT_NE(signal.value, nullptr);
        MappingSession session(disk, signal.value, sector);
        Bytes payload(2 * sector, 0xab);
        submit(session, WnbdReqTypeWrite, prefix, payload);
        submit(session, WnbdReqTypeRead, prefix, actual);
        EXPECT_EQ(actual, payload);
        expectIndex(writeback(firstIp, ".rpi"), {prefix + sector, prefix + 2 * sector});
        ASSERT_TRUE(SetEvent(signal.value));
        session.finishShutdown();
    }
    waitForLastConnection();
    EXPECT_FALSE(std::filesystem::exists(writeback(firstIp, ".rpd")));
    EXPECT_FALSE(std::filesystem::exists(writeback(firstIp, ".rpi")));

    auto disk = connectFrom(firstIp);
    MappingSession fresh(disk, nullptr, sector);
    submit(fresh, WnbdReqTypeRead, prefix, actual);
    EXPECT_EQ(actual, Bytes(baseContents().begin(), baseContents().begin() + 2 * sector));
}

TEST_F(VolumeTest, RejectsFuaBeforeUpdatingLocalOrRemoteSectors) {
    auto disk = connectFrom();
    MappingSession session(disk, nullptr, sector);
    Bytes original(sector, 0x11);
    submit(session, WnbdReqTypeWrite, prefix, original);
    Bytes payload(2 * sector, 0xaa);
    submit(session, WnbdReqTypeWrite, prefix, payload, /*expectError=*/true, /*forceUnitAccess=*/true);
    expectIndex(writeback(firstIp, ".rpi"), {});

    Bytes actual(sector);
    submit(session, WnbdReqTypeRead, prefix, actual);
    EXPECT_EQ(actual, original);
}

TEST_F(VolumeTest, FailedSpillPreservesLocalDataAndRemainingCapacity) {
    auto disk = connectFrom();
    MappingSession session(disk, nullptr, 2 * sector);
    constexpr uint64_t start = prefix - sector;
    Bytes expected = readDisk(disk, start, 3 * sector);
    Bytes original(sector, 0x11);
    submit(session, WnbdReqTypeWrite, prefix, original);
    std::copy(original.begin(), original.end(), expected.begin() + sector);

    // 跨组写同时涉及新建组、覆盖已有组和服务端溢出，锁住溢出扇区令其失败。
    Handle file{CreateFileW(writeback(firstIp, ".rpd").c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    ASSERT_NE(file.value, INVALID_HANDLE_VALUE);
    OVERLAPPED region{};
    region.Offset = static_cast<DWORD>(prefix + sector);
    ASSERT_TRUE(LockFileEx(file.value, LOCKFILE_FAIL_IMMEDIATELY, 0, sector, 0, &region));
    Bytes payload(3 * sector, 0xaa);
    submit(session, WnbdReqTypeWrite, start, payload, /*expectError=*/true);
    ASSERT_TRUE(UnlockFileEx(file.value, 0, sector, 0, &region));

    Bytes actual(expected.size());
    submit(session, WnbdReqTypeRead, start, actual);
    EXPECT_EQ(actual, expected);
    submit(session, WnbdReqTypeWrite, prefix + 3 * sector, original);
    expectIndex(writeback(firstIp, ".rpi"), {});
}

} // namespace
