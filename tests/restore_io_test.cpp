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
    explicit FilledVolume(uint8_t fill = 0x44) : fill(fill) {}
    uint64_t length() const override { return 8 * sector; }
    void read(uint64_t, uint8_t* output, uint32_t length) override {
        std::fill_n(output, length, fill);
    }

private:
    uint8_t fill; // 模拟基础卷中的字节。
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
                     uint16_t op, uint64_t offset, Bytes& data, logging::IoDetails* details = nullptr) {
        const std::string peer = "127.0.0.1", volume = "F";
        DiskRequest request{peer, volume, 1, 0};
        std::promise<uint32_t> result;
        auto finished = result.get_future();
        port.submit(view, op, offset, data, request, [&](uint32_t error) { result.set_value(error); });
        const auto error = finished.get();
        if (details) *details = request.io;
        return error;
    }

private:
    std::filesystem::path directory; // 每个测试独占的临时目录。
};

TEST_F(RestoreIoTest, DualVolumeSharesCacheWithoutSharingDataOrPublishRights) {
    const std::string ip = "127.0.0.1";
    RestoreCatalog catalog(path(L""));
    catalog.setSuperIp(ip);
    auto cache = std::make_shared<LRUCache>();
    Exports image("F", path(L""), [] { return std::make_unique<FilledVolume>(); },
                  LRUCache::defaultCapacity, "image", false, cache);
    Exports game("G", path(L""), [] { return std::make_unique<FilledVolume>(uint8_t{0x55}); },
                 LRUCache::defaultCapacity, "game", true, cache);
    auto owner = std::make_shared<int>(0);
    auto imageView = image.attach("image", ip, owner);
    auto gameView = game.attach("game", ip, owner);
    ASSERT_TRUE(imageView && gameView);
    DiskPort port;
    Bytes data(sector);
    ASSERT_EQ(execute(port, imageView, nbd::read, prefix, data), 0u);
    EXPECT_EQ(data, Bytes(sector, 0x44));
    ASSERT_EQ(execute(port, gameView, nbd::read, prefix, data), 0u);
    EXPECT_EQ(data, Bytes(sector, 0x55));
    data.assign(sector, 0xa1);
    ASSERT_EQ(execute(port, imageView, nbd::write, prefix, data), 0u);
    data.assign(sector, 0xb2);
    ASSERT_EQ(execute(port, gameView, nbd::write, prefix, data), 0u);
    image.finishSession(ip, *imageView, DiskRequest{ip, "image", 1, 0});
    game.finishSession(ip, *gameView, DiskRequest{ip, "game", 2, 0});
    EXPECT_FALSE(std::filesystem::exists(path(L"127.0.0.1_G.rpd")));
    imageView.reset();
    owner.reset();
    catalog.create(ip, L"dual-volume");
    owner = std::make_shared<int>(0);
    imageView = image.attach("image", ip, owner);
    gameView = game.attach("game", ip, owner);
    ASSERT_TRUE(imageView && gameView);
    ASSERT_EQ(execute(port, imageView, nbd::read, prefix, data), 0u);
    EXPECT_EQ(data, Bytes(sector, 0xa1));
    ASSERT_EQ(execute(port, gameView, nbd::read, prefix, data), 0u);
    EXPECT_EQ(data, Bytes(sector, 0x55));
}

TEST_F(RestoreIoTest, OneReadCrossesHeaderPrivateParentChildAndBase) {
    writeFile(L"one.rpd", prefix - sector, 3 * sector, 0x11);
    writeFile(L"two.rpd", prefix + 2 * sector, sector, 0x22);
    const std::vector<RestoreRange> ranges{
        {prefix - sector, prefix + 2 * sector, 1}, {prefix + 2 * sector, prefix + 3 * sector, 2}};
    const std::map<uint64_t, std::wstring> paths{{1, path(L"one.rpd")}, {2, path(L"two.rpd")}};
    auto restore = std::make_shared<RestoreView>(ranges, paths);
    auto cache = std::make_shared<LRUCache>();
    auto a = std::make_shared<VolumeView>(std::make_unique<FilledVolume>(), path(L"a"), cache, restore);
    auto b = std::make_shared<VolumeView>(std::make_unique<FilledVolume>(), path(L"b"), cache, restore);
    DiskPort port;
    Bytes data(sector, 0x33);
    ASSERT_EQ(execute(port, a, nbd::write, prefix, data), 0u);
    EXPECT_EQ(cache->usedBytes(), 0u);

    data.resize(6 * sector);
    Bytes expected;
    for (auto value : {0x00, 0x11, 0x33, 0x11, 0x22, 0x44})
        expected.insert(expected.end(), sector, static_cast<uint8_t>(value));
    logging::IoDetails details;
    ASSERT_EQ(execute(port, a, nbd::read, prefix - 2 * sector, data, &details), 0u);
    EXPECT_EQ(data, expected);
    EXPECT_EQ(details.writebackBytes, sector);
    EXPECT_EQ(details.headerBytes, sector);
    EXPECT_EQ(details.baseBytes + details.restoreBytes, 4 * sector);
    EXPECT_EQ(details.cacheHitBytes, 0u);
    EXPECT_EQ(cache->usedBytes(), 4 * sector);

    std::fill_n(expected.begin() + 2 * sector, sector, uint8_t{0x11});
    ASSERT_EQ(execute(port, b, nbd::read, prefix - 2 * sector, data, &details), 0u);
    EXPECT_EQ(data, expected);
    EXPECT_EQ(details.writebackBytes, 0u);
    EXPECT_EQ(details.baseBytes + details.restoreBytes, 5 * sector);
    EXPECT_EQ(details.cacheHitBytes, 4 * sector);
}

TEST_F(RestoreIoTest, FirstWritePinsParentOnceAndReopenRestoresPrivateIndex) {
    unsigned registrations = 0;
    auto cache = std::make_shared<LRUCache>();
    auto registerParent = [&] { ++registrations; };
    auto open = [&](bool resume) {
        return std::make_shared<VolumeView>(std::make_unique<FilledVolume>(), path(L"a"), cache,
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
        std::make_shared<LRUCache>(), nullptr, [&] {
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

TEST_F(RestoreIoTest, OrdinaryDisconnectDropsFilesAfterLastIoAndRemountsClean) {
    const std::string ip = "127.0.0.1";
    Exports exports("F", path(L""), [] { return std::make_unique<FilledVolume>(); });
    auto owner = std::make_shared<int>(1);
    auto view = exports.attach("F", ip, owner);
    ASSERT_TRUE(view);
    Bytes data(sector, 0xab);
    {
        DiskPort port;
        ASSERT_EQ(execute(port, view, nbd::write, prefix, data), 0u);
    }
    owner.reset();
    auto nextOwner = std::make_shared<int>(2);
    EXPECT_FALSE(exports.attach("F", ip, nextOwner));
    EXPECT_TRUE(std::filesystem::exists(path(L"127.0.0.1_F.rpd")));
    view.reset();  // 模拟在途 I/O 释放最后一个视图引用，没有 FINISH_SESSION。
    EXPECT_FALSE(std::filesystem::exists(path(L"127.0.0.1_F.rpd")));
    EXPECT_FALSE(std::filesystem::exists(path(L"127.0.0.1_F.rpi")));
    view = exports.attach("F", ip, nextOwner);
    ASSERT_TRUE(view);
    DiskPort port;
    ASSERT_EQ(execute(port, view, nbd::read, prefix, data), 0u);
    EXPECT_EQ(data, Bytes(sector, 0x44));
}

TEST_F(RestoreIoTest, NewMountUsesCurrentPointAndPendingSuperKeepsItsParent) {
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

        // 建点后，在用的普通挂载仍读基础盘；同一 IP 重新挂盘即可读到点 1。
        DiskPort disk;
        ASSERT_EQ(execute(disk, ordinary, nbd::read, prefix, data), 0u);
        EXPECT_EQ(data, Bytes(sector, 0x44));
        exports.finishSession(ordinaryIp, *ordinary, {ordinaryIp, exports.name(), 2, 0});
        ordinary = exports.attach("F", ordinaryIp, ordinaryOwner);
        ASSERT_TRUE(ordinary);
        ASSERT_EQ(execute(disk, ordinary, nbd::read, prefix, data), 0u);
        EXPECT_EQ(data, Bytes(sector, 0xa1));

        // 超管上一轮回写已发布，新一轮也基于点 1。
        auto owner = std::make_shared<int>(0);
        auto super = exports.attach("F", superIp, owner);
        ASSERT_TRUE(super);
        ASSERT_EQ(execute(disk, super, nbd::read, prefix, data), 0u);
        EXPECT_EQ(data, Bytes(sector, 0xa1));
        data.assign(sector, 0xb2);
        ASSERT_EQ(execute(disk, super, nbd::write, prefix + sector, data), 0u);
        catalog.use(0);
        exports.finishSession(ordinaryIp, *ordinary, {ordinaryIp, exports.name(), 3, 0});
        ordinary = exports.attach("F", ordinaryIp, ordinaryOwner);
        ASSERT_TRUE(ordinary);
        ASSERT_EQ(execute(disk, ordinary, nbd::read, prefix, data), 0u);
        EXPECT_EQ(data, Bytes(sector, 0x44));
    }
    {
        // 服务重启后，未发布的超管回写继续基于点 1，普通挂载使用基础盘。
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
