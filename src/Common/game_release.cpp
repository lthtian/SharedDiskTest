#include "game_release.hpp"
#include <bcrypt.h>
#include <charconv>
#include <fstream>
#include <map>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Json.h>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "windowsapp.lib")

namespace game {
using namespace winrt::Windows::Data::Json;

void validateId(std::string_view value) {
    if (value.empty() || value.size() > 64 || value.front() == '.' || value.back() == '.' ||
        value.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_.") != value.npos)
        throw std::runtime_error("invalid software ID or version");
    relativePath(value);
}

fs::path relativePath(std::string_view value) {
    if (value.empty() || value.size() > 4096 || value.front() == '/' || value.back() == '/' ||
        value.find_first_of("\\:\"*?<>|") != value.npos ||
        std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; }))
        throw std::runtime_error("invalid relative path");
    size_t begin = 0;
    while (begin < value.size()) {
        const auto slash = value.find('/', begin);
        const auto part = value.substr(begin, slash - begin);
        if (part.empty() || part.back() == '.' || part.back() == ' ')
            throw std::runtime_error("invalid Windows path component");
        // DOS 设备名不能作为文件名使用，即使附加了扩展名。
        auto name = std::wstring(winrt::to_hstring(part.substr(0, part.find('.'))).c_str());
        while (!name.empty() && name.back() == L' ') name.pop_back();
        if (_wcsicmp(name.c_str(), L"NUL") == 0 || _wcsicmp(name.c_str(), L"CON") == 0 ||
            _wcsicmp(name.c_str(), L"PRN") == 0 || _wcsicmp(name.c_str(), L"AUX") == 0 ||
            _wcsicmp(name.c_str(), L"CONIN$") == 0 || _wcsicmp(name.c_str(), L"CONOUT$") == 0 ||
            (name.size() == 4 && (_wcsnicmp(name.c_str(), L"COM", 3) == 0 ||
             _wcsnicmp(name.c_str(), L"LPT", 3) == 0) && wcschr(L"0123456789¹²³", name.back())))
            throw std::runtime_error("reserved Windows device name");
        if (slash == value.npos) break;
        begin = slash + 1;
    }
    return fs::u8path(value);
}

void checkPath(const fs::path& path) {
    fs::path current;
    for (const auto& component : fs::absolute(path).lexically_normal()) {
        current /= component;
        if (current == current.root_name()) continue;
        const auto attributes = GetFileAttributesW(current.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const auto error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) continue;
            throwWin32Error(error, "inspect update path");
        }
        if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
            throw std::runtime_error("update path contains a reparse point");
    }
}

std::string md5(const void* data, size_t size) {
    static const auto close = [](void* handle) { BCryptCloseAlgorithmProvider(handle, 0); };
    static const auto algorithm = [] {
        BCRYPT_ALG_HANDLE handle{};
        if (BCryptOpenAlgorithmProvider(&handle, BCRYPT_MD5_ALGORITHM, nullptr, 0) != 0)
            throw std::runtime_error("open MD5 provider");
        return std::unique_ptr<void, decltype(close)>(handle, close);
    }();
    std::array<uint8_t, 16> digest{};
    if (BCryptHash(algorithm.get(), nullptr, 0,
                   reinterpret_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(size),
                   digest.data(), static_cast<ULONG>(digest.size())) != 0)
        throw std::runtime_error("calculate MD5");
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (auto byte : digest) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

std::string readText(const fs::path& path) {
    // 允许发布者原子替换 latest.json，同时继续读取已经打开的旧记录。
    Handle file{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.value == INVALID_HANDLE_VALUE) throwLastWin32Error("open release record");
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.value, &size)) throwLastWin32Error("size release record");
    if (size.QuadPart < 0 || size.QuadPart > maxManifest) throw std::runtime_error("release record too large");
    std::string text(static_cast<size_t>(size.QuadPart), '\0');
    DWORD count{};
    if (!ReadFile(file.value, text.data(), static_cast<DWORD>(text.size()), &count, nullptr) || count != text.size())
        throw std::runtime_error("read release record");
    return text;
}

void replaceText(const fs::path& path, const std::string& text) {
    if (text.size() > maxManifest) throw std::runtime_error("release record too large");
    const auto temp = path.wstring() + L".tmp";
    checkPath(temp);
    {
        Handle file{CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
        if (file.value == INVALID_HANDLE_VALUE) throwLastWin32Error("create release record");
        DWORD written{};
        if (!WriteFile(file.value, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) ||
            written != text.size() || !FlushFileBuffers(file.value)) throwLastWin32Error("write release record");
    }
    if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        throwLastWin32Error("publish release record");
}

std::string versionRecord(const std::string& version) {
    validateId(version);
    return "{\"version\":\"" + version + "\"}\n";
}

std::string readVersion(const std::string& record) {
    auto version = winrt::to_string(JsonObject::Parse(winrt::to_hstring(record)).GetNamedString(L"version"));
    validateId(version);
    return version;
}

std::string releaseRecord(const std::string& version, const fs::path& directory) {
    validateId(version);
    JsonObject record;
    record.SetNamedValue(L"version", JsonValue::CreateStringValue(winrt::to_hstring(version)));
    record.SetNamedValue(L"directory", JsonValue::CreateStringValue(directory.wstring()));
    return winrt::to_string(record.Stringify()) + "\n";
}

fs::path readTargetDirectory(const std::string& record) {
    const auto json = JsonObject::Parse(winrt::to_hstring(record));
    const auto directory = relativePath(winrt::to_string(json.GetNamedString(L"directory")));
    if (directory.has_parent_path()) throw std::runtime_error("game directory must be directly below the game root");
    return directory;
}

std::string serialize(const std::vector<FileEntry>& files) {
    JsonObject manifest;
    manifest.SetNamedValue(L"blockSize", JsonValue::CreateNumberValue(blockSize));
    JsonArray list;
    for (const auto& file : files) {
        JsonObject entry;
        entry.SetNamedValue(L"path", JsonValue::CreateStringValue(winrt::to_hstring(file.path)));
        entry.SetNamedValue(L"size", JsonValue::CreateStringValue(winrt::to_hstring(std::to_string(file.size))));
        JsonArray hashes;
        for (const auto& hash : file.hashes) hashes.Append(JsonValue::CreateStringValue(winrt::to_hstring(hash)));
        entry.SetNamedValue(L"blocks", hashes);
        list.Append(entry);
    }
    manifest.SetNamedValue(L"files", list);
    return winrt::to_string(manifest.Stringify());
}

std::vector<FileEntry> parse(const std::string& text) {
    const auto manifest = JsonObject::Parse(winrt::to_hstring(text));
    if (manifest.GetNamedNumber(L"blockSize") != blockSize) throw std::runtime_error("unexpected block size");
    std::vector<FileEntry> files;
    const auto less = [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    };
    std::map<std::wstring, bool, decltype(less)> paths(less);
    for (const auto& item : manifest.GetNamedArray(L"files")) {
        const auto entry = item.GetObject();
        FileEntry file{winrt::to_string(entry.GetNamedString(L"path")), 0, {}};
        const auto path = relativePath(file.path);
        const auto size = winrt::to_string(entry.GetNamedString(L"size"));
        const auto end = size.data() + size.size();
        const auto converted = std::from_chars(size.data(), end, file.size);
        if (converted.ec != std::errc{} || converted.ptr != end || file.size > INT64_MAX)
            throw std::runtime_error("invalid file size");
        const auto hashes = entry.GetNamedArray(L"blocks");
        if (hashes.Size() != file.size / blockSize + (file.size % blockSize != 0))
            throw std::runtime_error("invalid block count");
        for (const auto& hash : hashes) {
            auto value = winrt::to_string(hash.GetString());
            if (value.size() != 32 || value.find_first_not_of("0123456789abcdef") != value.npos)
                throw std::runtime_error("invalid block MD5");
            file.hashes.push_back(std::move(value));
        }
        if (!paths.emplace(path.generic_wstring(), true).second) throw std::runtime_error("duplicate file path");
        files.push_back(std::move(file));
    }
    for (const auto& file : files) {
        for (auto parent = relativePath(file.path).parent_path(); !parent.empty(); parent = parent.parent_path())
            if (paths.count(parent.generic_wstring())) throw std::runtime_error("file conflicts with parent directory");
    }
    return files;
}

void sendFrame(const Socket& socket, std::string_view data) {
    if (data.size() > maxManifest) throw std::runtime_error("release frame too large");
    Bytes length;
    put(length, data.size(), 4);
    sendBytes(socket, length);
    socket.write(data.data(), data.size());
}

std::string receiveFrame(const Socket& socket, size_t limit) {
    uint8_t header[4]{};
    socket.read(header, sizeof(header));
    const auto size = number(header, sizeof(header));
    if (size > limit) throw std::runtime_error("release frame too large");
    std::string data(static_cast<size_t>(size), '\0');
    socket.read(data.data(), data.size());
    return data;
}

void setTimeout(const Socket& socket) {
    const DWORD timeout = 5000;
    for (int option : {SO_SNDTIMEO, SO_RCVTIMEO})
        if (setsockopt(socket.fd, SOL_SOCKET, option, reinterpret_cast<const char*>(&timeout), sizeof(timeout)))
            throw std::runtime_error("set release socket timeout");
}
}
