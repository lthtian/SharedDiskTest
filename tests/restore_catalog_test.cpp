#include "restore_catalog.hpp"
#include <gtest/gtest.h>
#include <windows.h>

namespace {
constexpr char superIp[] = "127.0.0.12";
constexpr char otherIp[] = "127.0.0.13";

class RestoreCatalogTest : public testing::Test {
protected:
    void SetUp() override {
        static unsigned sequence = 0;
        const auto name = "SharedDiskTest-catalog-" + std::to_string(GetCurrentProcessId()) + "-" +
            std::to_string(GetTickCount64()) + "-" + std::to_string(++sequence);
        const auto newDirectory = std::filesystem::temp_directory_path() / name;
        ASSERT_TRUE(std::filesystem::create_directory(newDirectory));
        directory = newDirectory;
        catalog().setSuperIp(superIp);
    }

    void TearDown() override {
        if (directory.empty()) return;
        for (const auto& entry : std::filesystem::directory_iterator(directory)) {
            std::filesystem::remove(entry.path());
        }
        std::filesystem::remove(directory);
    }

    RestoreCatalog catalog() const { return RestoreCatalog(directory.wstring()); }

    // 模拟超管离线后保留的一对文件，RPD 字节按虚拟偏移寻址。
    void writeTemporary(RestorePointId parentId, ByteRange range) const {
        std::ofstream data(temporary(".rpd"), std::ios::binary);
        data.seekp(static_cast<std::streamoff>(range.end - 1));
        data.put('X');
        data.close();
        ASSERT_TRUE(data);
        std::ofstream index(temporary(".rpi"), std::ios::binary);
        index.write(reinterpret_cast<const char*>(&range), sizeof(range));
        index.close();
        ASSERT_TRUE(index);
        catalog().bindPending({superIp, "F", parentId});
    }

    std::filesystem::path temporary(const std::string& extension) const {
        return directory / (std::string(superIp) + "_F" + extension);
    }

private:
    std::filesystem::path directory; // 每个用例独占的临时目录。
};

TEST_F(RestoreCatalogTest, PublishesFromBoundParentAndRebuildsMissingBranchView) {
    auto store = catalog();
    EXPECT_EQ(store.load().currentPointId, 0u);
    writeTemporary(0, {0, 512});
    const auto root = store.create(superIp, L"测试");
    writeTemporary(root.id, {512, 1024});
    const auto second = store.create(superIp, L"测试");
    EXPECT_EQ(second.name, L"测试_2");
    store.use(root.id);

    writeTemporary(root.id, {1024, 1536});
    store.use(second.id);  // 临时回写仍基于 root。
    const auto third = store.create(superIp, L"测试");
    EXPECT_EQ(third.name, L"测试_3");
    EXPECT_EQ(third.parentId, root.id);
    EXPECT_FALSE(std::filesystem::exists(temporary(".rpd")));
    EXPECT_FALSE(std::filesystem::exists(temporary(".rpi")));
    const auto config = catalog().load();
    ASSERT_EQ(config.points.size(), 3u);
    EXPECT_EQ(config.superIp, superIp);
    EXPECT_EQ(config.currentPointId, third.id);
    EXPECT_FALSE(config.pending.has_value());

    const auto rpv = store.pointStem(third) + L".rpv";
    ASSERT_TRUE(std::filesystem::remove(rpv));
    store.use(third.id);
    EXPECT_TRUE(std::filesystem::exists(rpv));
    const auto ranges = store.view(store.load(), third.id);
    ASSERT_EQ(ranges.size(), 2u);
    EXPECT_EQ(ranges[0].pointId, root.id);
    EXPECT_EQ(ranges[0].end, 512u);
    EXPECT_EQ(ranges[1].pointId, third.id);
    EXPECT_EQ(ranges[1].begin, 1024u);
}

TEST_F(RestoreCatalogTest, FailedPublishKeepsPendingDataAndCurrentPoint) {
    auto store = catalog();
    writeTemporary(0, {0, 512});
    const auto root = store.create(superIp, L"root");
    writeTemporary(root.id, {512, 1024});
    EXPECT_THROW(store.create(otherIp, L"wrong-ip"), std::exception);
    const std::filesystem::path index = temporary(".rpi");
    std::ofstream(index, std::ios::binary | std::ios::app).put('!');
    EXPECT_THROW(store.create(superIp, L"damaged"), std::exception);
    const auto config = store.load();
    ASSERT_TRUE(config.pending.has_value());
    EXPECT_EQ(config.pending->parentId, root.id);
    EXPECT_EQ(config.currentPointId, root.id);
    EXPECT_EQ(config.points.size(), 1u);
    EXPECT_EQ(std::filesystem::file_size(temporary(".rpd")), 1024u);
    EXPECT_EQ(std::filesystem::file_size(index), sizeof(ByteRange) + 1u);

    std::filesystem::resize_file(index, sizeof(ByteRange));
    EXPECT_EQ(store.create(superIp, L"damaged").parentId, root.id);
}

TEST_F(RestoreCatalogTest, ChangingSuperIpDropsOnlyUnpublishedWork) {
    auto store = catalog();
    writeTemporary(0, {0, 512});
    const auto root = store.create(superIp, L"root");
    writeTemporary(root.id, {512, 1024});
    store.setSuperIp(superIp);
    ASSERT_TRUE(std::filesystem::exists(temporary(".rpd")));
    store.setSuperIp(otherIp);
    const auto config = store.loadForServer();
    EXPECT_FALSE(std::filesystem::exists(temporary(".rpd")));
    EXPECT_FALSE(std::filesystem::exists(temporary(".rpi")));
    EXPECT_FALSE(config.pending.has_value());
    EXPECT_EQ(config.superIp, otherIp);
    EXPECT_EQ(config.currentPointId, root.id);
    EXPECT_TRUE(std::filesystem::exists(store.pointStem(root) + L".rpd"));
}

TEST_F(RestoreCatalogTest, InterruptedFirstWriteRecoversOnlyAnEmptyDataFile) {
    auto store = catalog();
    store.bindPending({superIp, "F", 0});
    std::ofstream(temporary(".rpd"), std::ios::binary).put('X');
    EXPECT_THROW(store.loadForServer(), std::exception);
    ASSERT_EQ(std::filesystem::file_size(temporary(".rpd")), 1u);
    std::filesystem::resize_file(temporary(".rpd"), 0);
    EXPECT_FALSE(store.loadForServer().pending);
    EXPECT_FALSE(std::filesystem::exists(temporary(".rpd")));
}

TEST_F(RestoreCatalogTest, RecoversInterruptedRenameBeforeRetryingPublish) {
    auto store = catalog();
    writeTemporary(0, {0, 512});
    // 模拟已登记发布意图、且仅 RPD 改名成功时进程退出。
    const auto configPath = temporary(".rpi").parent_path() / "restore_points.json";
    std::ifstream input(configPath, std::ios::binary);
    std::string json(std::istreambuf_iterator<char>(input), {});
    input.close();
    const auto closingBrace = json.find_last_of('}');
    ASSERT_NE(closingBrace, std::string::npos);
    json.insert(closingBrace, R"(,"publishingName":"interrupted")");
    std::ofstream(configPath, std::ios::binary) << json;
    const auto publishedData = store.pointStem({1, L"interrupted", 0}) + L".rpd";
    std::filesystem::rename(temporary(".rpd"), publishedData);

    const auto recovered = catalog().load();
    EXPECT_EQ(recovered.currentPointId, 0u);
    EXPECT_TRUE(recovered.points.empty());
    EXPECT_TRUE(recovered.publishingName.empty());
    ASSERT_TRUE(recovered.pending.has_value());
    EXPECT_FALSE(std::filesystem::exists(publishedData));
    EXPECT_EQ(std::filesystem::file_size(temporary(".rpd")), 512u);
    EXPECT_EQ(store.create(superIp, L"interrupted").id, 1u);
}
} // namespace
