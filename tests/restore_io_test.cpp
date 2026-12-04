#include "disk_port.hpp"
#include "exports.hpp"
#include <gtest/gtest.h>
#include <fstream>
#include <future>

namespace {
constexpr uint64_t prefix = BaseVolume::partitionOffset;
constexpr size_t sector = 512;

class FilledVolume final : public VolumeSource {
public:
    uint64_t length() const override { return 8 * sector; }
    void read(uint64_t, uint8_t* output, uint32_t length) override {
        std::fill_n(output, length, uint8_t{0x44});
    }
};

class RestoreIoTest : public testing::Test {
protected:
    void SetUp() override {
        static unsigned sequence = 0;
        const auto candidate = std::filesystem::temp_directory_path() / (L"shared-disk-restore-io-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++sequence) +
            L"-" + std::to_wstring(GetTickCount64()));
        ASSERT_TRUE(std::filesystem::create_directory(candidate));
        directory = candidate;
    }

    void TearDown() override {
        if (directory.empty()) return;
        for (const auto& entry : std::filesystem::directory_iterator(directory))
            std::filesystem::remove(entry.path());
        EXPECT_TRUE(std::filesystem::remove(directory));
    }

    std::wstring path(const wchar_t* name) const { return (directory / name).wstring(); }

    void writeFile(const wchar_t* name, uint64_t offset, size_t length, char value) {
        std::ofstream file(directory / name, std::ios::binary);
        ASSERT_TRUE(file.seekp(offset));
        ASSERT_TRUE(file.write(std::string(length, value).data(), length));
    }

    uint32_t execute(DiskPort& port, const std::shared_ptr<VolumeView>& view,
                     uint16_t op, uint64_t offset, Bytes& data) {
        const std::string peer = "127.0.0.1", volume = "F";
        DiskRequest request{peer, volume, 1, 0};
        std::promise<uint32_t> result;
        auto finished = result.get_future();
        port.submit(view, op, offset, data, request, [&](uint32_t error) { result.set_value(error); });
        return finished.get();
    }

private:
    std::filesystem::path directory; // 每个测试独占的临时目录。
};

TEST_F(RestoreIoTest, OneReadCrossesHeaderPrivateParentChildAndBase) {
    writeFile(L"one.rpd", prefix - sector, 3 * sector, 0x11);
    writeFile(L"two.rpd", prefix + 2 * sector, sector, 0x22);
    const std::vector<RestoreRange> ranges{
        {prefix - sector, prefix + 2 * sector, 1}, {prefix + 2 * sector, prefix + 3 * sector, 2}};
    const std::map<uint64_t, std::wstring> paths{{1, path(L"one.rpd")}, {2, path(L"two.rpd")}};
    auto restore = std::make_shared<RestoreView>(ranges, paths);
    auto cache = std::make_shared<LRUCache>();
    auto a = std::make_shared<VolumeView>(std::make_unique<FilledVolume>(), path(L"a"), cache, 1, restore);
    auto b = std::make_shared<VolumeView>(std::make_unique<FilledVolume>(), path(L"b"), cache, 2, restore);
    DiskPort port;
    Bytes data(sector, 0x33);
    ASSERT_EQ(execute(port, a, nbd::write, prefix, data), 0u);

    data.resize(6 * sector);
    Bytes expected;
    for (auto value : {0x00, 0x11, 0x33, 0x11, 0x22, 0x44})
        expected.insert(expected.end(), sector, static_cast<uint8_t>(value));
    ASSERT_EQ(execute(port, a, nbd::read, prefix - 2 * sector, data), 0u);
    EXPECT_EQ(data, expected);

    std::fill_n(expected.begin() + 2 * sector, sector, uint8_t{0x11});
    ASSERT_EQ(execute(port, b, nbd::read, prefix - 2 * sector, data), 0u);
    EXPECT_EQ(data, expected);
}

TEST_F(RestoreIoTest, FirstWritePinsParentOnceAndReopenRestoresPrivateIndex) {
    unsigned registrations = 0;
    auto cache = std::make_shared<LRUCache>();
    auto registerParent = [&] { ++registrations; };
    auto open = [&](bool resume) {
        return std::make_shared<VolumeView>(std::make_unique<FilledVolume>(), path(L"a"), cache, 1,
                                            nullptr, registerParent, resume);
    };
    Bytes data(sector);
    {
        auto view = open(false);
        DiskPort port;
        ASSERT_EQ(execute(port, view, nbd::read, prefix, data), 0u);
        EXPECT_FALSE(std::filesystem::exists(path(L"a.rpi")));
        EXPECT_EQ(registrations, 0u);
        data.assign(sector, 0x33);
        ASSERT_EQ(execute(port, view, nbd::write, prefix, data), 0u);
        ASSERT_EQ(execute(port, view, nbd::write, prefix + 2 * sector, data), 0u);
        view->flush();
    }
    auto view = open(true);
    DiskPort port;
    data.resize(3 * sector);
    ASSERT_EQ(execute(port, view, nbd::read, prefix, data), 0u);
    Bytes expected(3 * sector, 0x33);
    std::fill_n(expected.begin() + sector, sector, uint8_t{0x44});
    EXPECT_EQ(data, expected);
    EXPECT_EQ(registrations, 1u);
}

TEST_F(RestoreIoTest, FailedParentRegistrationLeavesNoPartialPairAndCanRetry) {
    bool reject = true;
    auto view = std::make_shared<VolumeView>(std::make_unique<FilledVolume>(), path(L"a"),
        std::make_shared<LRUCache>(), 1, nullptr, [&] {
            if (reject) throw std::runtime_error("injected metadata failure");
        });
    DiskPort port;
    Bytes data(sector, 0x33);
    EXPECT_NE(execute(port, view, nbd::write, prefix, data), 0u);
    EXPECT_FALSE(std::filesystem::exists(path(L"a.rpd")));
    EXPECT_FALSE(std::filesystem::exists(path(L"a.rpi")));
    reject = false;
    EXPECT_EQ(execute(port, view, nbd::write, prefix, data), 0u);
}

TEST_F(RestoreIoTest, ExportSnapshotPublishesOfflineAndReopensPendingParent) {
    const std::string superIp = "127.0.0.1", ordinaryIp = "127.0.0.2";
    const auto catalogDirectory = path(L"");
    RestoreCatalog catalog(catalogDirectory);
    catalog.setSuperIp(superIp);
    auto source = [] { return std::make_unique<FilledVolume>(); };
    Bytes data(sector, 0xa1);

    {
        Exports exports("F", catalogDirectory, source);
        auto ordinaryOwner = std::make_shared<int>(0);
        auto ordinary = exports.attach("F", ordinaryIp, ordinaryOwner);
        {
            auto owner = std::make_shared<int>(0);
            auto super = exports.attach("F", superIp, owner);
            DiskPort disk;
            ASSERT_EQ(execute(disk, super, nbd::write, prefix, data), 0u);
            exports.finishSession(superIp, *super, {superIp, exports.name(), 1, 0});
        }
        ASSERT_EQ(catalog.create(superIp, L"工具").id, 1u);

        // 普通客户机一直挂载，新挂载的超管也仍然使用本进程启动时的基础盘。
        auto owner = std::make_shared<int>(0);
        auto super = exports.attach("F", superIp, owner);
        DiskPort disk;
        for (const auto& view : {ordinary, super}) {
            ASSERT_EQ(execute(disk, view, nbd::read, prefix, data), 0u);
            EXPECT_EQ(data, Bytes(sector, 0x44));
        }
        exports.finishSession(ordinaryIp, *ordinary, {ordinaryIp, exports.name(), 2, 0});
    }
    {
        // 第一次重启采用点 1。超管新增第二扇区后直接断线，保留基于点 1 的私有回写。
        Exports exports("F", catalogDirectory, source);
        auto owner = std::make_shared<int>(0);
        auto super = exports.attach("F", superIp, owner);
        DiskPort disk;
        ASSERT_EQ(execute(disk, super, nbd::read, prefix, data), 0u);
        EXPECT_EQ(data, Bytes(sector, 0xa1));
        data.assign(sector, 0xb2);
        ASSERT_EQ(execute(disk, super, nbd::write, prefix + sector, data), 0u);
    }
    catalog.use(0);
    {
        // 第二次重启采用基础盘，但只有普通客户机跟随。超管的父点和私有数据都保留。
        Exports exports("F", catalogDirectory, source);
        auto owner = std::make_shared<int>(0);
        auto super = exports.attach("F", superIp, owner);
        auto ordinary = exports.attach("F", ordinaryIp, owner);
        DiskPort disk;
        data.resize(2 * sector);
        ASSERT_EQ(execute(disk, ordinary, nbd::read, prefix, data), 0u);
        EXPECT_EQ(data, Bytes(2 * sector, 0x44));
        ASSERT_EQ(execute(disk, super, nbd::read, prefix, data), 0u);
        Bytes expected(sector, 0xa1);
        expected.insert(expected.end(), sector, 0xb2);
        EXPECT_EQ(data, expected);
        exports.finishSession(superIp, *super, {superIp, exports.name(), 3, 0});
        exports.finishSession(ordinaryIp, *ordinary, {ordinaryIp, exports.name(), 4, 0});
    }
    EXPECT_EQ(catalog.create(superIp, L"工具").parentId, 1u);
}
}
