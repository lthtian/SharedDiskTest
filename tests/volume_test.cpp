#include "nbd_server.hpp"
#include "dispatch.hpp"
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>

namespace {

constexpr uint64_t prefix = 1024 * 1024;
constexpr uint32_t sector = 512;
constexpr uint32_t baseSize = 8704;
constexpr char firstIp[] = "127.0.0.1";
constexpr char secondIp[] = "127.0.0.2";

// 只阻塞源卷的第一个扇区。测试在 A1 仍在读盘时检查其他请求是否已经完成。
class ReadGate {
public:
    void hold() {
        std::lock_guard<std::mutex> lock(mutex);
        held = true;
    }

    uint64_t bytesRead() const { return sourceBytes.load(); }

    void onRead(uint64_t offset, uint32_t length) {
        sourceBytes += length;
        if (offset != 0) return;
        std::unique_lock<std::mutex> lock(mutex);
        if (!held) return;
        entered = true;
        changed.notify_all();
        if (!changed.wait_for(lock, std::chrono::seconds(10), [&] { return !held; })) {
            throw std::runtime_error("test did not release the first disk read");
        }
    }

    bool waitForRead() {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(3), [&] { return entered; });
    }

    void release() {
        std::lock_guard<std::mutex> lock(mutex);
        held = false;
        changed.notify_all();
    }

private:
    std::mutex mutex;                 // 保护等待条件。
    std::condition_variable changed;  // 通知测试线程与读盘线程。
    bool held = false;                // 是否暂缓第一个扇区的读取。
    bool entered = false;             // 是否已有读请求进入等待。
    std::atomic<uint64_t> sourceBytes{0}; // 所有视图实际从测试基础卷读取的字节总数。
};

Bytes patternedBase() {
    Bytes base(baseSize);
    for (size_t i = 0; i < base.size(); ++i)
        base[i] = static_cast<uint8_t>(i % 251);
    return base;
}

class MemorySource final : public VolumeSource {
public:
    MemorySource(const Bytes& base, ReadGate& gate) : bytes(base), readGate(gate) {}
    uint64_t length() const override { return bytes.size(); }

    void read(uint64_t offset, uint8_t* output, uint32_t length) override {
        readGate.onRead(offset, length);
        if (offset > bytes.size() || length > bytes.size() - offset) {
            throw std::runtime_error("read outside test base");
        }
        std::memcpy(output, bytes.data() + offset, length);
    }

private:
    const Bytes& bytes;  // 测试源卷的初始内容。
    ReadGate& readGate;  // 可控的读盘完成时机。
};

class FileSource final : public VolumeSource {
public:
    explicit FileSource(const std::filesystem::path& path)
        : file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr)) {
        if (file.value == INVALID_HANDLE_VALUE) throwLastWin32Error("open overlapped test base");
    }

    uint64_t length() const override { return baseSize; }
    HANDLE overlappedHandle() const override { return file.value; }

private:
    Handle file;  // 测试目录中的普通文件，用于执行真正的重叠读取。
};

Bytes requestHeader(uint16_t operation, uint64_t cookie, uint64_t offset, uint32_t length) {
    Bytes bytes;
    put(bytes, nbd::requestMagic, 4);
    put(bytes, 0, 2);
    put(bytes, operation, 2);
    put(bytes, cookie, 8);
    put(bytes, offset, 8);
    put(bytes, length, 4);
    return bytes;
}

uint64_t readSuccessCookie(const Socket& socket) {
    uint8_t header[16];
    socket.read(header, sizeof(header));
    if (number(header, 4) != nbd::replyMagic || number(header + 4, 4) != 0) {
        throw std::runtime_error("expected successful NBD reply");
    }
    return number(header + 8, 8);
}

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
    explicit VolumeTest(size_t capacity = LRUCache::defaultCapacity) : cacheCapacity(capacity) {}

    void SetUp() override {
        static unsigned nextDirectory = 0;
        const auto name = L"shareddisk-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                          std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(++nextDirectory);
        const auto path = std::filesystem::temp_directory_path() / name;
        ASSERT_TRUE(std::filesystem::create_directory(path));
        directory = path;
        startServer();
    }

    RestoreCatalog management() const { return RestoreCatalog(directory.wstring()); }

    void startServer(bool dual = false) {
        server.reset();
        auto cache = std::make_shared<LRUCache>(cacheCapacity);
        auto exports = std::make_shared<Exports>("F", directory.wstring(), prepareSource(directory), cacheCapacity,
                                                 dual ? "image" : "", false, cache);
        std::shared_ptr<Exports> game;
        if (dual) {
            game = std::make_shared<Exports>("G", directory.wstring(),
                [this] { return std::make_unique<MemorySource>(gameBytes, readGate); },
                cacheCapacity, "game", true, cache);
        }

        Socket listener(WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED));
        address = endpoint(firstIp, "1");
        address.sin_port = 0;
        int length = sizeof(address);
        ASSERT_EQ(bind(listener.fd, reinterpret_cast<sockaddr*>(&address), length), 0);
        ASSERT_EQ(getsockname(listener.fd, reinterpret_cast<sockaddr*>(&address), &length), 0);
        ASSERT_EQ(listen(listener.fd, 2), 0);
        server = std::make_unique<NbdServer>(std::move(listener), std::move(exports), std::move(game));
    }

    void TearDown() override {
        readGate.release();
        server.reset();
        if (directory.empty()) return;

        // 这个用例独占的临时目录只含普通文件，包括新建的还原点。
        for (const auto& file : std::filesystem::directory_iterator(directory))
            std::filesystem::remove(file.path());
        EXPECT_TRUE(std::filesystem::remove(directory));
    }

    std::filesystem::path writeback(const char* ip, const char* extension, char drive = 'F') const {
        return directory / (std::string(ip) + "_" + drive + extension);
    }

    Socket connectSocket(const char* ip = firstIp) {
        Socket client(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        auto local = endpoint(ip, "1");
        local.sin_port = 0;
        if (bind(client.fd, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
            throwWin32Error(WSAGetLastError(), "bind test client");
        }
        if (connect(client.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            throwWin32Error(WSAGetLastError(), "connect test client");
        }
        configureStream(client);

        const DWORD timeout = 3000;
        for (int option : {SO_RCVTIMEO, SO_SNDTIMEO}) {
            if (setsockopt(client.fd, SOL_SOCKET, option,
                           reinterpret_cast<const char*>(&timeout), sizeof(timeout)) != 0) {
                throwWin32Error(WSAGetLastError(), "set test client timeout");
            }
        }
        return client;
    }

    RemoteDisk connectFrom(const char* ip = firstIp, const char* name = "F") {
        return RemoteDisk(connectSocket(ip), name);
    }

    // 前一条连接的 EOF 完成包可能仍在队列里。等待服务端真正释放同一视图的占用。
    RemoteDisk reconnectFrom() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (;;) {
            try {
                return connectFrom();
            } catch (const std::runtime_error&) {
                if (std::chrono::steady_clock::now() >= deadline) throw;
            }
        }
    }

    Socket connectPipeline() {
        auto client = connectSocket();
        uint8_t hello[18];
        client.read(hello, sizeof(hello));
        if (number(hello, 8) != nbd::magic || number(hello + 8, 8) != nbd::optionMagic ||
            (number(hello + 16, 2) & 3) != 3) {
            throw std::runtime_error("unexpected NBD handshake");
        }
        Bytes option;
        put(option, 3, 4); // FIXED_NEWSTYLE | NO_ZEROES
        put(option, nbd::optionMagic, 8);
        put(option, nbd::exportName, 4);
        put(option, 1, 4);
        option.push_back('F');
        sendBytes(client, option);
        uint8_t info[10];
        client.read(info, sizeof(info));
        if (number(info, 8) != prefix + baseSize) throw std::runtime_error("unexpected NBD volume");
        return client;
    }

    const Bytes& baseContents() const { return baseBytes; }
    ReadGate& gate() { return readGate; }
    ServerStatsSnapshot statistics() const { return server->statistics(); }

private:
    virtual std::function<std::unique_ptr<VolumeSource>()> prepareSource(const std::filesystem::path&) {
        return [this] { return std::make_unique<MemorySource>(baseBytes, readGate); };
    }

    Winsock winsock;
    sockaddr_in address{};
    const Bytes baseBytes = patternedBase();
    ReadGate readGate;
    const Bytes gameBytes = Bytes(baseSize, 0xd3); // 与镜像盘不同的同偏移数据。
    std::unique_ptr<NbdServer> server;
    std::filesystem::path directory;
    const size_t cacheCapacity;  // 用例控制的服务端全局缓存上限。
};

class SmallCacheVolumeTest : public VolumeTest {
protected:
    SmallCacheVolumeTest() : VolumeTest(2 * sector) {}
};

TEST_F(VolumeTest, ClientReportsShareDiskConnectionWithoutCountingAsDiskTraffic) {
    auto first = connectFrom();
    auto second = connectFrom(secondIp);
    ASSERT_TRUE(first.supportsStats());
    ClientReport batch;
    batch.read.bytes = batch.read.localBytes = 4096;
    batch.read.latency.record(37);
    auto body = batch.encode();
    ASSERT_EQ(first.request(nbd::reportStats, 0, body.data(), ClientReport::wireSize), 0u);
    EXPECT_EQ(readDisk(second, prefix, sector).size(), sector);
    ASSERT_EQ(second.request(nbd::read, prefix + 1, nullptr, 0), 22u);
    // 该确认帧同时保证此前的回包完成通知已被网络线程处理。
    ASSERT_EQ(second.request(nbd::reportStats, 0, body.data(), ClientReport::wireSize), 0u);
    auto snapshot = statistics();
    ASSERT_EQ(snapshot.connections.size(), 2u);
    EXPECT_EQ(snapshot.mounts, 2u);
    EXPECT_EQ(snapshot.clients.localReadBytes, 8192u);
    EXPECT_EQ(snapshot.clients.read.latency.samples, 2u);
    EXPECT_EQ(snapshot.clients.read.latency.maxUs, 37u);
    EXPECT_EQ(snapshot.total.read.bytes, sector);
    EXPECT_EQ(snapshot.total.errors, 1u);
    const auto& conn = snapshot.connections.front();
    const auto firstId = conn.id;
    EXPECT_EQ(conn.ip, firstIp);
    EXPECT_EQ(conn.traffic.read.bytes, 0u);
    EXPECT_EQ(conn.traffic.peakInFlight, 0u);
    EXPECT_EQ(conn.client.read.bytes, 4096u);

    // 损坏的报告要返回错误，仍能在同一连接读盘。
    body[0] = 0xff;
    ASSERT_EQ(first.request(nbd::reportStats, 0, body.data(), ClientReport::wireSize), 22u);
    EXPECT_EQ(readDisk(first, prefix, sector).size(), sector);
    ASSERT_EQ(first.request(nbd::finishSession, 0, nullptr, 0), 0u);
    auto next = reconnectFrom();
    snapshot = statistics();
    EXPECT_EQ(snapshot.total.read.bytes, 2u * sector);
    EXPECT_EQ(snapshot.total.errors, 1u);
    EXPECT_EQ(snapshot.clients.reports, 2u);
    EXPECT_EQ(snapshot.mounts, 3u);
    ASSERT_EQ(snapshot.connections.size(), 2u);
    EXPECT_GT(snapshot.connections.back().id, firstId);
    EXPECT_EQ(snapshot.connections.back().client.reports, 0u);
}

TEST(ServerStatistics, MeasuresConcurrentPeaksAndRemovesAbandonedIo) {
    ServerStats stats;
    const auto first = stats.attach(firstIp, 1, "F");
    const auto second = stats.attach(secondIp, 2, "F");
    stats.enqueue(first);
    stats.dispatch(first);
    stats.enqueue(second);
    auto current = stats.snapshot();
    EXPECT_EQ(current.total.inFlight, 2u);
    EXPECT_EQ(current.total.queued, 1u);
    EXPECT_EQ(current.total.peakInFlight, 2u);
    EXPECT_EQ(stats.detach(second).traffic.abandoned, 1u);
    stats.complete(first, nbd::flush, 0, 0, {}, 1200);
    current = stats.snapshot();
    EXPECT_EQ(current.total.queued, 0u);
    EXPECT_EQ(current.total.inFlight, 0u);
    EXPECT_EQ(current.total.abandoned, 1u);
    EXPECT_EQ(current.total.flush.latency.maxUs, 1200u);
}

TEST(ServerStatistics, LastCompletedSecondAndTenSecondWindowAgeOut) {
    OperationMeter read;
    for (unsigned i = 0; i < 95; ++i) read.record(21, sector, 100);
    for (unsigned i = 0; i < 5; ++i) read.record(22, 2 * sector, 5000);
    const auto live = read.snapshot(23);
    EXPECT_EQ(live.bytesPerSecond, 10u * sector);
    EXPECT_EQ(live.iops, 5u);
    EXPECT_EQ(live.recentLatency.samples, 100u);
    EXPECT_EQ(live.recentLatency.p95Us, 100u);
    EXPECT_EQ(read.snapshot(32).recentLatency.samples, 5u);
    read.record(33, sector, 1);
    const auto idle = read.snapshot(44);
    EXPECT_EQ(idle.iops, 0u);
    EXPECT_EQ(idle.recentLatency.samples, 0u);
    EXPECT_EQ(idle.latency.samples, 101u);
}

TEST(ServerStatistics, MergesClientHistogramsAndRetainsTotalsAfterReconnect) {
    ServerStats stats;
    const auto first = stats.attach(firstIp, 1, "F");
    const auto second = stats.attach(secondIp, 2, "F");
    ClientReport fast, slow, decoded;
    for (unsigned i = 0; i < 99; ++i) fast.read.latency.record(10);
    fast.read.bytes = fast.read.localBytes = 99 * sector;
    slow.read.latency.record(6000);
    slow.read.bytes = sector;
    slow.errors = 2;
    ASSERT_TRUE(ClientReport::decode(fast.encode(), decoded));
    stats.report(first, decoded);
    ASSERT_TRUE(ClientReport::decode(slow.encode(), decoded));
    stats.report(second, decoded);
    auto malformed = fast.encode();
    malformed[16] = 1; // 本地字节超过总字节。
    EXPECT_FALSE(ClientReport::decode(malformed, decoded));
    EXPECT_FALSE(ClientReport::decode({}, decoded));
    const auto final = stats.detach(first);
    EXPECT_EQ(final.client.localReadBytes, 99u * sector);
    EXPECT_FALSE(stats.snapshot(first));
    auto online = stats.snapshot(second);
    ASSERT_TRUE(online);
    EXPECT_EQ(online->client.errors, 2u);
    EXPECT_GT(stats.attach(firstIp, 3, "F"), first);
    const auto snapshot = stats.snapshot();
    EXPECT_EQ(snapshot.clients.reports, 2u);
    EXPECT_EQ(snapshot.clients.read.bytes, 100u * sector);
    EXPECT_EQ(snapshot.clients.read.latency.p95Us, 10u);
    EXPECT_EQ(snapshot.clients.read.latency.maxUs, 6000u);
    EXPECT_EQ(snapshot.clients.errors, 2u);
    EXPECT_EQ(snapshot.total.read.latency.samples, 0u);
    EXPECT_EQ(snapshot.connections.back().client.reports, 0u);
    logServerStats(snapshot);
}

class FileVolumeTest : public VolumeTest {
private:
    std::function<std::unique_ptr<VolumeSource>()> prepareSource(const std::filesystem::path& targetDirectory) override {
        const auto path = targetDirectory / L"base.bin";
        Handle file{CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
        if (file.value == INVALID_HANDLE_VALUE) throwLastWin32Error("create test base");
        DWORD written = 0;
        if (!WriteFile(file.value, baseContents().data(), baseSize, &written, nullptr)) {
            throwLastWin32Error("populate test base");
        }
        if (written != baseSize) throw std::runtime_error("short write to test base");
        return [path] { return std::make_unique<FileSource>(path); };
    }
};

TEST_F(VolumeTest, SameClientMountsBothVolumesAndOnlyImageCanPublish) {
    auto catalog = management();
    catalog.setSuperIp(firstIp);
    startServer(true);
    {
        auto image = connectFrom(firstIp, "image");
        auto game = connectFrom(firstIp, "game");
        const auto imageMbr = readDisk(image, 0, sector);
        const auto gameMbr = readDisk(game, 0, sector);
        EXPECT_NE(number(imageMbr.data() + 440, 4), number(gameMbr.data() + 440, 4));
        EXPECT_EQ(readDisk(image, prefix, sector), Bytes(baseContents().begin(), baseContents().begin() + sector));
        EXPECT_EQ(readDisk(game, prefix, sector), Bytes(sector, 0xd3));
        writeSector(image, prefix, 0xa1);
        writeSector(game, prefix, 0xb2);
        ASSERT_EQ(image.request(nbd::finishSession, 0, nullptr, 0), 0u);
        EXPECT_EQ(readDisk(game, prefix, sector), Bytes(sector, 0xb2));
        ASSERT_EQ(game.request(nbd::finishSession, 0, nullptr, 0), 0u);
    }
    EXPECT_FALSE(std::filesystem::exists(writeback(firstIp, ".rpd", 'G')));
    ASSERT_TRUE(std::filesystem::exists(writeback(firstIp, ".rpd")));
    catalog.create(firstIp, L"dual-volume");
    auto image = connectFrom(firstIp, "image");
    auto game = connectFrom(firstIp, "game");
    EXPECT_EQ(readDisk(image, prefix, sector), Bytes(sector, 0xa1));
    EXPECT_EQ(readDisk(game, prefix, sector), Bytes(sector, 0xd3));
}

TEST_F(VolumeTest, SuperPublishesOfflineAndKeepsItsOriginalParentAcrossRestart) {
    auto catalog = management();
    catalog.setSuperIp(firstIp);
    {
        // 已运行的服务仍把这个 IP 视为普通客户机。
        auto disk = connectFrom();
        writeSector(disk, prefix, 0x11);
        ASSERT_EQ(disk.request(nbd::finishSession, 0, nullptr, 0), 0u);
        EXPECT_FALSE(std::filesystem::exists(writeback(firstIp, ".rpd")));
    }
    startServer();
    {
        auto ordinary = connectFrom(secondIp);
        {
            auto super = connectFrom();
            writeSector(super, prefix, 0xa1);
            EXPECT_THROW(catalog.create(firstIp, L"工具"), std::exception);
            ASSERT_EQ(super.request(nbd::finishSession, 0, nullptr, 0), 0u);
        }
        ASSERT_TRUE(std::filesystem::exists(writeback(firstIp, ".rpd")));
        const auto point = catalog.create(firstIp, L"工具");
        EXPECT_EQ(point.parentId, 0u);
        EXPECT_FALSE(std::filesystem::exists(writeback(firstIp, ".rpi")));
        EXPECT_EQ(readDisk(ordinary, prefix, baseSize), baseContents());
        ASSERT_EQ(ordinary.request(nbd::finishSession, 0, nullptr, 0), 0u);
        auto newMount = reconnectFrom();
        EXPECT_EQ(readDisk(newMount, prefix, sector), Bytes(sector, 0xa1));
        ASSERT_EQ(newMount.request(nbd::finishSession, 0, nullptr, 0), 0u);
    }
    startServer();
    {
        auto super = connectFrom();
        EXPECT_EQ(readDisk(super, prefix, sector), Bytes(sector, 0xa1));
        writeSector(super, prefix + sector, 0xb2);
    } // 直接断开，模拟没有发出 FINISH_SESSION 的客户机。
    catalog.use(0);
    startServer();
    {
        auto ordinary = connectFrom(secondIp);
        EXPECT_EQ(readDisk(ordinary, prefix, baseSize), baseContents());
        ASSERT_EQ(ordinary.request(nbd::finishSession, 0, nullptr, 0), 0u);
        auto super = connectFrom();
        EXPECT_EQ(readDisk(super, prefix, sector), Bytes(sector, 0xa1));
        EXPECT_EQ(readDisk(super, prefix + sector, sector), Bytes(sector, 0xb2));
        ASSERT_EQ(super.request(nbd::finishSession, 0, nullptr, 0), 0u);
    }
    const auto child = catalog.create(firstIp, L"工具");
    EXPECT_EQ(child.parentId, 1u);
    EXPECT_EQ(child.name, L"工具_2");
    auto ordinary = connectFrom(secondIp);
    EXPECT_EQ(readDisk(ordinary, prefix, sector), Bytes(sector, 0xa1));
    EXPECT_EQ(readDisk(ordinary, prefix + sector, sector), Bytes(sector, 0xb2));
}

TEST_F(FileVolumeTest, ReadsAcrossSyntheticHeaderOverlappedBaseAndPrivateOverlay) {
    auto disk = connectFrom();
    writeSector(disk, prefix + sector, 0xd1);
    // 一次读取依次经过填充扇区、源文件、RPD 和源文件，所有段都写回同一请求的正确位置。
    Bytes expected(sector, 0);
    expected.insert(expected.end(), baseContents().begin(), baseContents().begin() + 3 * sector);
    std::fill_n(expected.begin() + 2 * sector, sector, uint8_t{0xd1});
    EXPECT_EQ(readDisk(disk, prefix - sector, 4 * sector), expected);
}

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

TEST_F(VolumeTest, SharesBaseCacheAcrossClientsAndReadsOnlyMissingRanges) {
    auto a = connectFrom();
    auto b = connectFrom(secondIp);
    const auto& base = baseContents();
    EXPECT_EQ(readDisk(a, prefix + sector, sector), Bytes(base.begin() + sector, base.begin() + 2 * sector));
    EXPECT_EQ(readDisk(a, prefix + 3 * sector, sector), Bytes(base.begin() + 3 * sector, base.begin() + 4 * sector));
    ASSERT_EQ(gate().bytesRead(), 2 * sector);

    // B 的大读包含 A 刚缓存的两个不相邻扇区，只需从源卷补余下三个扇区。
    const Bytes original(base.begin(), base.begin() + 5 * sector);
    EXPECT_EQ(readDisk(b, prefix, 5 * sector), original);
    ASSERT_EQ(gate().bytesRead(), 5 * sector);
    writeSector(a, prefix + 2 * sector, 0xb1);
    Bytes changed = original;
    std::fill_n(changed.begin() + 2 * sector, sector, uint8_t{0xb1});
    EXPECT_EQ(readDisk(a, prefix, 5 * sector), changed);
    EXPECT_EQ(readDisk(b, prefix, 5 * sector), original);
    EXPECT_EQ(gate().bytesRead(), 5 * sector);
}

TEST_F(SmallCacheVolumeTest, PrivateReadsUseCommittedFilesAndPreserveSharedCache) {
    auto a = connectFrom();
    auto b = connectFrom(secondIp);
    writeSector(a, prefix, 0x31);
    writeSector(b, prefix, 0x42);
    EXPECT_EQ(readFile(writeback(firstIp, ".rpd"), prefix, sector), Bytes(sector, 0x31));

    // 即使刚写成功，锁住 A 的私有区间也会阻止其回读，B 的私有文件仍可读取。
    Handle file{CreateFileW(writeback(firstIp, ".rpd").c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    ASSERT_NE(file.value, INVALID_HANDLE_VALUE);
    OVERLAPPED lock{};
    lock.Offset = static_cast<DWORD>(prefix);
    ASSERT_TRUE(LockFileEx(file.value, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, sector, 0, &lock));
    Bytes attempted(sector, 0x55);
    EXPECT_EQ(a.request(nbd::read, prefix, attempted.data(), sector), 5u);
    EXPECT_EQ(a.request(nbd::write, prefix, attempted.data(), sector), 5u);
    EXPECT_EQ(readDisk(b, prefix, sector), Bytes(sector, 0x42));
    ASSERT_TRUE(UnlockFileEx(file.value, 0, sector, 0, &lock));
    EXPECT_EQ(readFile(writeback(firstIp, ".rpd"), prefix, sector), Bytes(sector, 0x31));

    // 填满共享缓存后，A 的重复回读仍经过私有文件。
    const auto& base = baseContents();
    EXPECT_EQ(readDisk(b, prefix + sector, 2 * sector), Bytes(base.begin() + sector, base.begin() + 3 * sector));
    ASSERT_TRUE(LockFileEx(file.value, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, sector, 0, &lock));
    EXPECT_EQ(a.request(nbd::read, prefix, attempted.data(), sector), 5u);
    ASSERT_TRUE(UnlockFileEx(file.value, 0, sector, 0, &lock));
    EXPECT_EQ(readDisk(a, prefix, sector), Bytes(sector, 0x31));
    ASSERT_TRUE(LockFileEx(file.value, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, sector, 0, &lock));
    EXPECT_EQ(a.request(nbd::read, prefix, attempted.data(), sector), 5u);
    ASSERT_TRUE(UnlockFileEx(file.value, 0, sector, 0, &lock));
    EXPECT_EQ(readDisk(a, prefix + sector, 2 * sector), Bytes(base.begin() + sector, base.begin() + 3 * sector));
    EXPECT_EQ(gate().bytesRead(), 2 * sector);
}

TEST_F(VolumeTest, OverlapsReadsOnOneConnectionAndOrdersWriteAndFlush) {
    constexpr uint64_t a1 = 0x100000001ULL;
    constexpr uint64_t a2 = a1 + 1, a3 = a1 + 2, a4 = a1 + 3, a5 = a1 + 4;
    auto client = connectPipeline();
    gate().hold();
    sendBytes(client, requestHeader(nbd::read, a1, prefix, sector));
    ASSERT_TRUE(gate().waitForRead()); // 此时 A1 已到达磁盘端，直到 release() 才能返回。

    sendBytes(client, requestHeader(nbd::read, a2, prefix + sector, sector));
    sendBytes(client, requestHeader(nbd::write, a3, prefix, sector));
    const Bytes replacement(sector, 0xce);
    sendBytes(client, replacement);
    sendBytes(client, requestHeader(nbd::flush, a4, 0, 0));
    sendBytes(client, requestHeader(nbd::read, a5, prefix, sector));

    ASSERT_EQ(readSuccessCookie(client), a2);
    Bytes data(sector);
    client.read(data.data(), data.size());
    EXPECT_EQ(data, Bytes(baseContents().begin() + sector, baseContents().begin() + 2 * sector));
    expectIndex(writeback(firstIp, ".rpi"), {});
    gate().release();

    // 匹配 cookie 验证每条读回复的完整载荷。写/刷盘的磁盘执行有顺序，回复无需按编号排列。
    std::vector<uint64_t> received;
    for (unsigned i = 0; i < 4; ++i) {
        const uint64_t cookie = readSuccessCookie(client);
        received.push_back(cookie);
        if (cookie == a1 || cookie == a5) {
            client.read(data.data(), data.size());
            const Bytes original(baseContents().begin(), baseContents().begin() + sector);
            EXPECT_EQ(data, cookie == a1 ? original : replacement);
        } else {
            ASSERT_TRUE(cookie == a3 || cookie == a4);
        }
    }
    std::sort(received.begin(), received.end());
    EXPECT_EQ(received, (std::vector<uint64_t>{a1, a3, a4, a5}));
    expectIndex(writeback(firstIp, ".rpi"), {prefix, prefix + sector});
}

TEST_F(VolumeTest, FragmentedWritesLetOtherClientsProgressAndDiscardIncompletePayloads) {
    auto other = connectFrom(secondIp);
    const Bytes replacement(sector, 0xec);
    {
        auto client = connectPipeline();
        const auto header = requestHeader(nbd::write, 11, prefix, sector);
        client.write(header.data(), 12);
        EXPECT_EQ(readDisk(other, prefix, baseSize), baseContents());

        client.write(header.data() + 12, header.size() - 12);
        client.write(replacement.data(), 37);
        EXPECT_EQ(readDisk(other, prefix, baseSize), baseContents());
        client.write(replacement.data() + 37, replacement.size() - 37);
        ASSERT_EQ(readSuccessCookie(client), 11u);

        // 第二个 WRITE 的正文只发送一半便断开。已确认的普通回写也随连接清除。
        sendBytes(client, requestHeader(nbd::write, 12, prefix + sector, sector));
        client.write(replacement.data(), sector / 2);
    }
    auto reconnected = reconnectFrom();
    EXPECT_EQ(readDisk(reconnected, prefix, baseSize), baseContents());
    expectIndex(writeback(firstIp, ".rpi"), {});
}

TEST_F(VolumeTest, ClosesConnectionAfterPartialHandshakeFlags) {
    auto client = connectSocket();
    uint8_t greeting[18];
    client.read(greeting, sizeof(greeting));
    ASSERT_EQ(number(greeting, 8), nbd::magic);

    sendBytes(client, Bytes{0, 0});
    ASSERT_EQ(shutdown(client.fd, SD_SEND), 0);

    char byte;
    EXPECT_EQ(recv(client.fd, &byte, 1, 0), 0);
    auto disk = connectFrom();
    EXPECT_EQ(readDisk(disk, prefix, sector),
              Bytes(baseContents().begin(), baseContents().begin() + sector));
}

TEST_F(VolumeTest, DrainsAcceptedReadWhenClientClosesOnlyItsSendSide) {
    auto client = connectPipeline();
    gate().hold();
    sendBytes(client, requestHeader(nbd::read, 91, prefix, sector));
    ASSERT_TRUE(gate().waitForRead());
    ASSERT_EQ(shutdown(client.fd, SD_SEND), 0);

    // 服务端可以观察到 FIN，但第一笔 READ 的响应仍可发回。同一时刻另一台客户机能正常读盘。
    auto other = connectFrom(secondIp);
    EXPECT_EQ(readDisk(other, prefix + sector, sector),
              Bytes(baseContents().begin() + sector, baseContents().begin() + 2 * sector));
    gate().release();
    ASSERT_EQ(readSuccessCookie(client), 91u);
    Bytes data(sector);
    client.read(data.data(), data.size());
    EXPECT_EQ(data, Bytes(baseContents().begin(), baseContents().begin() + sector));
    char byte;
    EXPECT_EQ(recv(client.fd, &byte, 1, 0), 0);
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

TEST_F(VolumeTest, DeletesOrdinaryWritebackAfterTransportLossAndManualDisconnect) {
    auto other = connectFrom(secondIp);
    writeSector(other, prefix, 0xaa);
    const auto awaitDeletion = [this] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::filesystem::exists(writeback(firstIp, ".rpi")) ||
               std::filesystem::exists(writeback(firstIp, ".rpd"))) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            Sleep(5);
        }
        return true;
    };
    {
        auto disk = connectFrom();
        writeSector(disk, prefix, 0xee);
        const linger reset{1, 0};
        ASSERT_EQ(setsockopt(disk.nativeSocket(), SOL_SOCKET, SO_LINGER,
                             reinterpret_cast<const char*>(&reset), sizeof(reset)), 0);
    } // TCP RST，没有 DISC 或 FINISH。
    ASSERT_TRUE(awaitDeletion());
    {
        auto disk = reconnectFrom();
        EXPECT_EQ(readDisk(disk, prefix, baseSize), baseContents());
        writeSector(disk, prefix, 0xff);
        EXPECT_EQ(disk.request(nbd::disconnect, 0, nullptr, 0), 0u);
    }
    ASSERT_TRUE(awaitDeletion());
    EXPECT_EQ(readDisk(other, prefix, sector), Bytes(sector, 0xaa));
}

TEST_F(VolumeTest, FinishDeletesOnlyTheRequestingClientsWriteback) {
    auto b = connectFrom(secondIp);
    auto a = connectFrom();
    writeSector(a, prefix, 0xab);
    writeSector(b, prefix, 0xdd);

    ASSERT_EQ(a.request(nbd::finishSession, 0, nullptr, 0), 0u);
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
