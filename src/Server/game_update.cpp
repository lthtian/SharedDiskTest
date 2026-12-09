#include "game_update.hpp"
#include <fstream>
#include <map>
#include <optional>
#include <sstream>

namespace {
using namespace game;

class CenterConnection {
public:
    explicit CenterConnection(sockaddr_in address) : address(address) {}

    std::string request(std::initializer_list<std::string_view> fields, size_t limit = maxManifest) {
        try {
            return exchange(fields, limit);
        } catch (const std::exception&) {
            // 本地比对大文件期间，中心可能已关闭空闲连接。
            connection.reset();
            return exchange(fields, limit);
        }
    }

private:
    std::string exchange(std::initializer_list<std::string_view> fields, size_t limit) {
        if (!connection) {
            connection.emplace(dial(address));
            setTimeout(*connection);
        }
        for (auto field : fields) sendFrame(*connection, field);
        const auto status = receiveFrame(*connection, 16);
        if (status == "error") throw std::runtime_error("center: " + receiveFrame(*connection, 4096));
        if (status != "ok") throw std::runtime_error("invalid center response");
        return receiveFrame(*connection, limit);
    }

    sockaddr_in address;              // 中心的 TCP 地址。
    std::optional<Socket> connection; // 本次更新复用的连接。
};

void checkStop(HANDLE stop) {
    if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) throw std::runtime_error("game update interrupted");
}

bool matches(const fs::path& path, const FileEntry& file, HANDLE stop) {
    checkPath(path);
    if (!fs::exists(path)) return false;
    if (!fs::is_regular_file(path)) throw std::runtime_error("target is not a regular file");
    if (fs::file_size(path) != file.size) return false;
    std::ifstream input(path, std::ios::binary);
    std::array<char, blockSize> data{};
    if (!input) throw std::runtime_error("open file for verification");
    uint64_t offset = 0;
    for (const auto& hash : file.hashes) {
        checkStop(stop);
        const auto length = static_cast<size_t>(std::min<uint64_t>(blockSize, file.size - offset));
        if (!input.read(data.data(), length) || md5(data.data(), length) != hash) return false;
        offset += length;
    }
    return true;
}

void downloadBlocks(CenterConnection& center, const std::string& app, const std::string& version,
                    const FileEntry& file, size_t first, size_t count, std::ofstream& output,
                    HANDLE stop, uint64_t& downloaded) {
    checkStop(stop);
    const auto expected = blockRangeSize(file, first, count);
    const auto index = std::to_string(first);
    const auto payload = count == 1
        ? center.request({"block", app, version, file.path, index}, expected)
        : center.request({"blocks", app, version, file.path, index, std::to_string(count)}, expected);
    if (payload.size() != expected) throw std::runtime_error("downloaded block range has incorrect length");
    for (size_t i = 0; i < count; ++i) {
        const auto offset = i * blockSize;
        const auto length = std::min(blockSize, payload.size() - offset);
        if (md5(payload.data() + offset, length) != file.hashes[first + i])
            throw std::runtime_error("downloaded block failed verification: " + file.path +
                                     " block=" + std::to_string(first + i));
    }
    output.write(payload.data(), payload.size());
    if (!output) throw std::runtime_error("write staged game file");
    downloaded += payload.size();
}

void assemble(CenterConnection& center, const std::string& app, const std::string& version,
              const FileEntry& file, const fs::path& local, const fs::path& staged,
              HANDLE stop, uint64_t& reused, uint64_t& downloaded) {
    std::ifstream input(local, std::ios::binary);
    if (fs::exists(local) && !input) throw std::runtime_error("open local file for reuse");
    std::ofstream output(staged, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("open staged game file");
    std::array<char, blockSize> data{};
    size_t missing = 0;
    const auto flushMissing = [&](size_t next) {
        if (missing == 0) return;
        downloadBlocks(center, app, version, file, next - missing, missing, output, stop, downloaded);
        missing = 0;
    };
    for (size_t i = 0; i < file.hashes.size(); ++i) {
        checkStop(stop);
        const auto offset = static_cast<uint64_t>(i) * blockSize;
        const auto bytes = static_cast<size_t>(std::min<uint64_t>(blockSize, file.size - offset));
        if (input.read(data.data(), bytes) && md5(data.data(), bytes) == file.hashes[i]) {
            flushMissing(i);
            output.write(data.data(), bytes);
            if (!output) throw std::runtime_error("write staged game file");
            reused += bytes;
        } else if (++missing == maxBatchBlocks) {
            flushMissing(i + 1);
        }
    }
    flushMissing(file.hashes.size());
    output.close();
    if (!output || !matches(staged, file, stop)) throw std::runtime_error("staged game file failed verification");
}

void install(const fs::path& input, const fs::path& target) {
    checkPath(target);
    fs::create_directories(target.parent_path());
    wchar_t temp[MAX_PATH]{};
    if (!GetTempFileNameW(target.parent_path().c_str(), L"gup", 0, temp))
        throwLastWin32Error("create temporary file on game volume");
    try {
        if (!CopyFileW(input.c_str(), temp, FALSE)) throwLastWin32Error("copy staged game file to game volume");
        {
            Handle file{CreateFileW(temp, GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr)};
            if (file.value == INVALID_HANDLE_VALUE || !FlushFileBuffers(file.value))
                throwLastWin32Error("flush game update file");
        }
        if (!MoveFileExW(temp, target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throwLastWin32Error("replace game file");
    } catch (...) {
        DeleteFileW(temp);
        throw;
    }
}

class GameCacheUpdate {
public:
    explicit GameCacheUpdate(LRUCache& cache) : cache(cache) { cache.setGameUpdate(true); }
    ~GameCacheUpdate() { cache.setGameUpdate(false); }
private:
    LRUCache& cache; // 游戏卷写入期间暂停此来源的缓存。
};

std::string update(sockaddr_in address, const fs::path& gameRoot, const fs::path& stateRoot,
                   const std::string& app, LRUCache& cache, HANDLE stop) {
    CenterConnection center(address);
    const auto latest = center.request({"latest", app});
    const auto directory = readTargetDirectory(latest);
    const auto target = gameRoot / directory;
    const auto state = stateRoot / directory / relativePath(app);
    checkPath(state);
    fs::create_directories(state);
    const auto lockPath = state / L".update.lock";
    checkPath(lockPath);
    Handle lock{CreateFileW(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (lock.value == INVALID_HANDLE_VALUE) throwLastWin32Error("lock game update");
    const auto pending = state / L"pending.json";
    const auto active = state / L"applied.json";
    checkPath(pending);
    checkPath(active);
    const auto version = readVersion(fs::exists(pending) ? readText(pending) : latest);
    const auto manifest = center.request({"manifest", app, version});
    const auto files = parse(manifest);
    const auto previous = fs::exists(active) ? parse(readText(active)) : std::vector<FileEntry>{};
    const auto stage = state / relativePath(version);
    checkPath(stage);
    fs::create_directories(stage);
    replaceText(pending, versionRecord(version));
    uint64_t reused = 0, downloaded = 0;
    std::vector<std::pair<fs::path, fs::path>> changes;
    const auto less = [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    };
    std::map<std::wstring, bool, decltype(less)> targetPaths(less);
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& file = files[i];
        const auto path = relativePath(file.path);
        const auto local = target / path;
        targetPaths.emplace(path.generic_wstring(), true);
        if (matches(local, file, stop)) continue;
        const auto staged = stage / (std::to_wstring(i) + L".data");
        if (!matches(staged, file, stop))
            assemble(center, app, version, file, local, staged, stop, reused, downloaded);
        changes.emplace_back(staged, local);
    }
    std::vector<fs::path> deletions;
    for (const auto& file : previous) {
        const auto path = relativePath(file.path);
        if (!targetPaths.count(path.generic_wstring())) deletions.push_back(target / path);
    }
    {
        GameCacheUpdate publishing(cache);
        for (const auto& entry : changes) {
            checkStop(stop);
            install(entry.first, entry.second);
        }
        for (const auto& path : deletions) {
            checkStop(stop);
            checkPath(path);
            if (!fs::exists(path)) continue;
            if (!fs::is_regular_file(path) || !fs::remove(path)) throw std::runtime_error("remove obsolete game file");
        }
    }
    replaceText(active, manifest);
    replaceText(state / L"version.json", versionRecord(version));
    fs::remove(pending);
    for (const auto& item : fs::directory_iterator(stage)) {
        if (item.is_regular_file() && item.path().extension() == L".data") {
            std::error_code ignored;
            fs::remove(item.path(), ignored);
        }
    }
    std::error_code ignored;
    fs::remove(stage, ignored);
    std::ostringstream result;
    result << "OK " << app << ' ' << version << " reused_bytes=" << reused << " downloaded_bytes=" << downloaded;
    return result.str();
}
}

GameUpdateCb makeGameUpdater(sockaddr_in center, game::fs::path gameRoot, game::fs::path stateRoot,
                             std::shared_ptr<LRUCache> cache) {
    return [center, gameRoot = std::move(gameRoot), stateRoot = std::move(stateRoot),
            cache = std::move(cache)](const std::string& app, HANDLE stop) {
        game::validateId(app);
        return update(center, gameRoot, stateRoot, app, *cache, stop);
    };
}
