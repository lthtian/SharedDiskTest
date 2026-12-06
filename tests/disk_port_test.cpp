#include "disk_port.hpp"
#include "volume_view.hpp"
#include <gtest/gtest.h>
#include <atomic>
#include <filesystem>
#include <future>

namespace {
constexpr uint64_t prefix = BaseVolume::partitionOffset;
constexpr DWORD sector = 512;
constexpr DWORD sourceBytes = 8 * sector;
const std::string peer = "127.0.0.1";
const std::string exportName = "F";

class FileSource final : public VolumeSource {
public:
    explicit FileSource(const std::filesystem::path& path)
        : file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr)) {
        if (file.value == INVALID_HANDLE_VALUE) throwLastWin32Error("open test disk source");
    }
    uint64_t length() const override { return sourceBytes; }
    HANDLE overlappedHandle() const override { return file.value; }

private:
    Handle file;                        // 走与真实卷相同的重叠、非缓冲文件读路径。
};

class GatedSource final : public VolumeSource {
public:
    GatedSource(HANDLE startedEvent, HANDLE releaseEvent) : started(startedEvent), release(releaseEvent) {}
    uint64_t length() const override { return sourceBytes; }
    void read(uint64_t offset, uint8_t* output, uint32_t length) override {
        if (offset == 0) {
            SetEvent(started);
            if (WaitForSingleObject(release, 5000) != WAIT_OBJECT_0)
                throw std::runtime_error("first read did not receive its release");
        }
        std::fill_n(output, length, static_cast<uint8_t>(offset / sector + 1));
    }

private:
    HANDLE started;                     // 通知测试第一笔读已进入数据源。
    HANDLE release;                     // 允许第一笔读取完成。
};

class CountedSource final : public VolumeSource {
public:
    CountedSource(const Bytes& contents, std::atomic<uint64_t>& bytesRead)
        : contents(contents), bytesRead(bytesRead) {}

    uint64_t length() const override { return contents.size(); }

    void read(uint64_t offset, uint8_t* output, uint32_t length) override {
        if (offset > contents.size() || length > contents.size() - offset)
            throw std::runtime_error("read outside counted source");
        std::memcpy(output, contents.data() + offset, length);
        bytesRead += length;
    }

private:
    const Bytes& contents;             // 两个视图共享的基础卷字节。
    std::atomic<uint64_t>& bytesRead;  // 跨视图统计源卷实际读取量。
};

class TestRequest {
public:
    explicit TestRequest(uint64_t number) : context{peer, exportName, number, 0} {}

    uint64_t cacheHits() const { return context.io.cacheHitBytes; }

    std::future<uint32_t> submit(DiskPort& port, const std::shared_ptr<VolumeView>& view,
                                 uint16_t op, uint64_t offset, Bytes& bytes) {
        auto future = result.get_future();
        port.submit(view, op, offset, bytes, context, [this](uint32_t error) { result.set_value(error); });
        return future;
    }

private:
    DiskRequest context;                // 在完成通知之前有效的磁盘请求信息。
    std::promise<uint32_t> result;      // 将磁盘完成端口的结果交回测试线程。
};

class DiskPortTest : public testing::Test {
protected:
    void SetUp() override {
        static unsigned sequence = 0;
        const auto path = std::filesystem::temp_directory_path() /
            (L"shared-disk-iocp-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
             std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(++sequence));
        ASSERT_TRUE(std::filesystem::create_directory(path));
        directory = path;
        port = std::make_unique<DiskPort>();
    }

    void TearDown() override {
        port.reset();
        view.reset();
        if (directory.empty()) return;
        for (const auto* name : {L"base.bin", L"test.rpd", L"test.rpi", L"other.rpd", L"other.rpi"})
            std::filesystem::remove(directory / name);
        EXPECT_TRUE(std::filesystem::remove(directory));
    }

    void openFileSource() {
        const auto path = directory / L"base.bin";
        {
            Handle file{CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
            ASSERT_NE(file.value, INVALID_HANDLE_VALUE);
            Bytes initial(sourceBytes, 0x41);
            DWORD written = 0;
            ASSERT_TRUE(WriteFile(file.value, initial.data(), sourceBytes, &written, nullptr));
            ASSERT_EQ(written, sourceBytes);
        }
        open(std::make_unique<FileSource>(path));
    }

    void open(std::unique_ptr<VolumeSource> source) {
        view = std::make_shared<VolumeView>(std::move(source), (directory / L"test").wstring(),
                                            std::make_shared<LRUCache>());
    }

    uint32_t execute(uint16_t op, uint64_t offset, Bytes& bytes) {
        TestRequest request(++requests);
        return request.submit(*port, view, op, offset, bytes).get();
    }

    DiskPort& disk() { return *port; }
    const std::shared_ptr<VolumeView>& volume() const { return view; }
    std::filesystem::path indexPath() const { return directory / L"test.rpi"; }
    std::filesystem::path volumePath(const wchar_t* name) const { return directory / name; }

private:
    std::filesystem::path directory;   // 本用例独占的临时基础文件和回写目录。
    std::unique_ptr<DiskPort> port;    // 先排空端口，再释放文件。
    std::shared_ptr<VolumeView> view;  // 各请求使用同一视图。
    uint64_t requests = 0;             // 本用例内的请求编号。
};

TEST_F(DiskPortTest, ReadsRealFileAndOverlayAndFlushesBothFiles) {
    ASSERT_NO_FATAL_FAILURE(openFileSource());
    Bytes payload(sector, 0x42);
    ASSERT_EQ(execute(nbd::write, prefix + sector, payload), 0u);
    Bytes mixed(3 * sector);
    ASSERT_EQ(execute(nbd::read, prefix, mixed), 0u);
    Bytes expected(3 * sector, 0x41);
    std::copy(payload.begin(), payload.end(), expected.begin() + sector);
    EXPECT_EQ(mixed, expected);
    // 两段已有回写合并为一段，重叠写 RPI 后也必须截掉第二条旧记录。
    ASSERT_EQ(execute(nbd::write, prefix + 3 * sector, payload), 0u);
    ASSERT_EQ(std::filesystem::file_size(indexPath()), 2 * sizeof(ByteRange));
    ASSERT_EQ(execute(nbd::write, prefix + 2 * sector, payload), 0u);
    Bytes empty;
    EXPECT_EQ(execute(nbd::flush, 0, empty), 0u);
    EXPECT_EQ(std::filesystem::file_size(indexPath()), sizeof(ByteRange));
}

TEST_F(DiskPortTest, SharedBaseMissesReadOnlyGapsAndPrivateIoBypassesFullCache) {
    Bytes base(sourceBytes);
    for (size_t i = 0; i < base.size(); ++i) base[i] = static_cast<uint8_t>(i % 251);
    std::atomic<uint64_t> bytesRead{0};
    auto cache = std::make_shared<LRUCache>(base.size());
    auto a = std::make_shared<VolumeView>(std::make_unique<CountedSource>(base, bytesRead), volumePath(L"test").wstring(), cache);
    auto b = std::make_shared<VolumeView>(std::make_unique<CountedSource>(base, bytesRead), volumePath(L"other").wstring(), cache);

    uint64_t sequence = 0;
    auto read = [&](const std::shared_ptr<VolumeView>& target, uint32_t begin, uint32_t length, uint32_t cached) {
        TestRequest request(++sequence);
        Bytes bytes(length);
        EXPECT_EQ(request.submit(disk(), target, nbd::read, prefix + begin, bytes).get(), 0u);
        EXPECT_EQ(request.cacheHits(), cached);
        return bytes;
    };
    read(a, sector, sector, 0);
    read(a, 3 * sector, sector, 0);
    const Bytes firstFive(base.begin(), base.begin() + 5 * sector);
    EXPECT_EQ(read(b, 0, 5 * sector, 2 * sector), firstFive);
    EXPECT_EQ(bytesRead.load(), 5 * sector);

    TestRequest write(++sequence);
    Bytes payload(sector, 0xbe);
    ASSERT_EQ(write.submit(disk(), a, nbd::write, prefix + 2 * sector, payload).get(), 0u);
    EXPECT_EQ(cache->usedBytes(), 5 * sector);
    Bytes mixed = firstFive;
    std::copy(payload.begin(), payload.end(), mixed.begin() + 2 * sector);
    EXPECT_EQ(read(a, 0, 5 * sector, 4 * sector), mixed);
    EXPECT_EQ(read(b, 0, 5 * sector, 5 * sector), firstFive);

    // 共享数据占满缓存后，两次私有读取都从 RPD 完成，B 仍能命中整个基础卷。
    EXPECT_EQ(read(b, 0, sourceBytes, 5 * sector), base);
    EXPECT_EQ(read(a, 2 * sector, sector, 0), payload);
    EXPECT_EQ(read(a, 2 * sector, sector, 0), payload);
    EXPECT_EQ(read(b, 0, sourceBytes, sourceBytes), base);
    EXPECT_EQ(bytesRead.load(), base.size());
}

TEST_F(DiskPortTest, FailedIndexWriteRollsBackBeforeNextRead) {
    ASSERT_NO_FATAL_FAILURE(openFileSource());
    Bytes payload(sector, 0x42);
    ASSERT_EQ(execute(nbd::write, prefix + sector, payload), 0u);
    Handle index{CreateFileW(indexPath().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    ASSERT_NE(index.value, INVALID_HANDLE_VALUE);
    OVERLAPPED lock{};
    lock.Offset = sizeof(ByteRange);
    ASSERT_TRUE(LockFileEx(index.value, LOCKFILE_FAIL_IMMEDIATELY, 0, sizeof(ByteRange), 0, &lock));
    EXPECT_EQ(execute(nbd::write, prefix + 4 * sector, payload), 5u);
    ASSERT_TRUE(UnlockFileEx(index.value, 0, sizeof(ByteRange), 0, &lock));
    Bytes read(sector);
    EXPECT_EQ(execute(nbd::read, prefix + 4 * sector, read), 0u);
    EXPECT_EQ(read, Bytes(sector, 0x41));
    EXPECT_EQ(execute(nbd::read, prefix + sector, read), 0u);
    EXPECT_EQ(read, payload);
    EXPECT_EQ(std::filesystem::file_size(indexPath()), sizeof(ByteRange));
}

TEST_F(DiskPortTest, SecondReadCanCompleteWhileFirstReadIsPending) {
    Handle started{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    Handle release{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(started.value && release.value);
    open(std::make_unique<GatedSource>(started.value, release.value));
    TestRequest first(1), second(2);
    Bytes firstBytes(sector), secondBytes(sector);
    auto firstResult = first.submit(disk(), volume(), nbd::read, prefix, firstBytes);
    EXPECT_EQ(WaitForSingleObject(started.value, 2000), WAIT_OBJECT_0);
    auto secondResult = second.submit(disk(), volume(), nbd::read, prefix + sector, secondBytes);
    EXPECT_EQ(secondResult.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_EQ(firstResult.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
    SetEvent(release.value);
    EXPECT_EQ(firstResult.get(), 0u);
    EXPECT_EQ(secondResult.get(), 0u);
    EXPECT_EQ(firstBytes, Bytes(sector, 1));
    EXPECT_EQ(secondBytes, Bytes(sector, 2));
}

TEST_F(DiskPortTest, DestructionDrainsAReadThatStillNeedsToPostItsCompletion) {
    Handle started{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    Handle release{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    ASSERT_TRUE(started.value && release.value);
    open(std::make_unique<GatedSource>(started.value, release.value));
    auto closingPort = std::make_unique<DiskPort>();
    TestRequest request(1);
    Bytes bytes(sector);
    auto result = request.submit(*closingPort, volume(), nbd::read, prefix, bytes);
    EXPECT_EQ(WaitForSingleObject(started.value, 2000), WAIT_OBJECT_0);
    auto closed = std::async(std::launch::async, [owner = std::move(closingPort)]() mutable { owner.reset(); });
    EXPECT_EQ(closed.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
    SetEvent(release.value);
    EXPECT_EQ(result.get(), 0u);
    closed.get();
    EXPECT_EQ(bytes, Bytes(sector, 1));
}
}
