#pragma once
#include "net.hpp"
#include <filesystem>

namespace game {
namespace fs = std::filesystem;
constexpr size_t blockSize = 32768;
constexpr size_t maxManifest = 64 * 1024 * 1024;

struct FileEntry {
    std::string path;                // 软件目录内的 UTF-8 相对路径。
    uint64_t size;                   // 目标文件长度。
    std::vector<std::string> hashes; // 按文件偏移排列的分块 MD5。
};

void validateId(std::string_view value);
fs::path relativePath(std::string_view value);
void checkPath(const fs::path& path);
std::string md5(const void* data, size_t size);
std::string readText(const fs::path& path);
void replaceText(const fs::path& path, const std::string& text);
std::string versionRecord(const std::string& version);
std::string readVersion(const std::string& record);
std::string releaseRecord(const std::string& version, const fs::path& directory);
fs::path readTargetDirectory(const std::string& record);
std::string serialize(const std::vector<FileEntry>& files);
std::vector<FileEntry> parse(const std::string& text);
void sendFrame(const Socket& socket, std::string_view data);
std::string receiveFrame(const Socket& socket, size_t limit = maxManifest);
void setTimeout(const Socket& socket);
}
