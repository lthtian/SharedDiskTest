#include "net.hpp"
#include "restore_catalog.hpp"
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Json.h>
#include <roapi.h>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

#pragma comment(lib, "windowsapp.lib")

namespace fs = std::filesystem;
using namespace winrt::Windows::Data::Json;

namespace {

// 仅串行化目录管理和首次回写的配置更新。Windows 会在持有者退出后释放互斥体。
class CatalogGuard {
public:
    CatalogGuard() {
        if (!mutex.value) throwLastWin32Error("create catalog mutex");
        const auto result = WaitForSingleObject(mutex.value, INFINITE);
        if (result != WAIT_OBJECT_0 && result != WAIT_ABANDONED) throwLastWin32Error("wait for restore catalog");
    }
    ~CatalogGuard() { ReleaseMutex(mutex.value); }
private:
    Handle mutex{CreateMutexW(nullptr, FALSE, L"Global\\SharedDiskTest_RestoreCatalog")};
};

class JsonApartment {
public:
    JsonApartment() {
        if (FAILED(result) && result != RPC_E_CHANGED_MODE) throwWin32Error(result, "initialize JSON runtime");
    }
    ~JsonApartment() {
        if (SUCCEEDED(result)) {
            // 最后一个 apartment 退出可卸载 JSON 组件；先释放 C++/WinRT 缓存的工厂指针。
            winrt::clear_factory_cache();
            RoUninitialize();
        }
    }
private:
    HRESULT result = RoInitialize(RO_INIT_MULTITHREADED); // 平衡本次调用取得的 COM 初始化引用。
};

void checkIp(const std::string& ip) {
    IN_ADDR address{};
    if (ip.find('\0') != std::string::npos || InetPtonA(AF_INET, ip.c_str(), &address) != 1) {
        throw std::runtime_error("expected a numeric IPv4 address");
    }
}

void checkVolume(const std::string& volume) {
    if (volume.size() != 1 || volume[0] < 'A' || volume[0] > 'Z') throw std::runtime_error("invalid source drive letter");
}

void checkName(const std::wstring& name) {
    if (name.empty() || name.find_first_of(L"\\/:*?\"<>|") != name.npos ||
        name.back() == L'.' || name.back() == L' ' ||
        std::any_of(name.begin(), name.end(), [](wchar_t ch) { return ch < L' '; })) {
        throw std::runtime_error("invalid restore point file name");
    }
}

const RestorePoint& pointById(const RestoreConfig& config, RestorePointId id) {
    auto found = std::lower_bound(config.points.begin(), config.points.end(), id,
        [](const RestorePoint& point, RestorePointId key) { return point.id < key; });
    if (found == config.points.end() || found->id != id) throw std::runtime_error("unknown restore point ID");
    return *found;
}

bool sameName(const std::wstring& left, const std::wstring& right) {
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool nameInUse(const RestoreConfig& config, const std::wstring& name) {
    return std::any_of(config.points.begin(), config.points.end(), [&](const RestorePoint& point) {
        return sameName(point.name, name);
    });
}

void validate(const RestoreConfig& config) {
    if (!config.superIp.empty()) checkIp(config.superIp);
    if (!config.volume.empty()) checkVolume(config.volume);
    RestorePointId last = 0;
    const auto byName = [](const std::wstring& left, const std::wstring& right) {
        return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    };
    std::set<std::wstring, decltype(byName)> names(byName);
    for (const auto& point : config.points) {
        checkName(point.name);
        if (!names.insert(point.name).second) throw std::runtime_error("duplicate restore point name");
        if (point.id <= last || point.parentId >= point.id) throw std::runtime_error("invalid restore point chain");
        if (point.parentId) pointById(config, point.parentId);
        last = point.id;
    }
    if (config.currentPointId) pointById(config, config.currentPointId);
    if (config.pending) {
        checkIp(config.pending->ip);
        checkVolume(config.pending->volume);
        if (!config.volume.empty() && config.volume != config.pending->volume) {
            throw std::runtime_error("pending writeback belongs to another volume");
        }
        if (config.pending->parentId) pointById(config, config.pending->parentId);
    }
    if (!config.publishingName.empty()) {
        checkName(config.publishingName);
        if (!config.pending || nameInUse(config, config.publishingName)) throw std::runtime_error("invalid publishing record");
    }
}

RestorePointId idFromJson(const IJsonValue& value) {
    if (value.ValueType() == JsonValueType::Null) return 0;
    const double number = value.GetNumber();
    if (!(number >= 1 && number <= UINT32_MAX && number == std::floor(number))) throw std::runtime_error("invalid restore point ID");
    return static_cast<RestorePointId>(number);
}

IJsonValue jsonId(RestorePointId id) {
    if (id) return JsonValue::CreateNumberValue(id);
    return JsonValue::Parse(L"null");
}

RestoreConfig decodeConfig(const std::string& text) {
    JsonApartment apartment;
    try {
        const auto json = JsonObject::Parse(winrt::to_hstring(text));
        RestoreConfig config;
        config.superIp = winrt::to_string(json.GetNamedString(L"superIp", L""));
        config.volume = winrt::to_string(json.GetNamedString(L"volume", L""));
        config.publishingName = json.GetNamedString(L"publishingName", L"");
        config.currentPointId = idFromJson(json.GetNamedValue(L"currentPointId"));
        for (const auto& item : json.GetNamedArray(L"points")) {
            const auto point = item.GetObject();
            config.points.push_back({idFromJson(point.GetNamedValue(L"id")), std::wstring(point.GetNamedString(L"name")),
                                     idFromJson(point.GetNamedValue(L"parentId"))});
        }
        if (json.HasKey(L"pending") && json.GetNamedValue(L"pending").ValueType() != JsonValueType::Null) {
            const auto pending = json.GetNamedObject(L"pending");
            config.pending = PendingWriteback{winrt::to_string(pending.GetNamedString(L"ip")),
                winrt::to_string(pending.GetNamedString(L"volume")), idFromJson(pending.GetNamedValue(L"parentId"))};
        }
        validate(config);
        return config;
    } catch (const winrt::hresult_error& e) {
        throw std::runtime_error("invalid restore_points.json: " + winrt::to_string(e.message()));
    }
}

std::string encodeConfig(const RestoreConfig& config) {
    JsonApartment apartment;
    try {
        JsonObject json;
        json.SetNamedValue(L"superIp", JsonValue::CreateStringValue(winrt::to_hstring(config.superIp)));
        json.SetNamedValue(L"volume", JsonValue::CreateStringValue(winrt::to_hstring(config.volume)));
        json.SetNamedValue(L"currentPointId", jsonId(config.currentPointId));
        JsonArray points;
        for (const auto& point : config.points) {
            JsonObject item;
            item.SetNamedValue(L"id", jsonId(point.id));
            item.SetNamedValue(L"name", JsonValue::CreateStringValue(point.name));
            item.SetNamedValue(L"parentId", jsonId(point.parentId));
            points.Append(item);
        }
        json.SetNamedValue(L"points", points);
        if (config.pending) {
            JsonObject pending;
            pending.SetNamedValue(L"ip", JsonValue::CreateStringValue(winrt::to_hstring(config.pending->ip)));
            pending.SetNamedValue(L"volume", JsonValue::CreateStringValue(winrt::to_hstring(config.pending->volume)));
            pending.SetNamedValue(L"parentId", jsonId(config.pending->parentId));
            json.SetNamedValue(L"pending", pending);
        }
        if (!config.publishingName.empty()) json.SetNamedValue(L"publishingName", JsonValue::CreateStringValue(config.publishingName));
        return winrt::to_string(json.Stringify()) + "\n";
    } catch (const winrt::hresult_error& e) {
        throw std::runtime_error("cannot serialize restore catalog: " + winrt::to_string(e.message()));
    }
}

void moveFile(const fs::path& from, const fs::path& to, bool replace = false) {
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
    if (!MoveFileExW(from.c_str(), to.c_str(), flags)) throwLastWin32Error("rename restore file");
}

// .rpv 的生成也使用同目录临时文件，使挂盘只会读到已完整写好的视图。
void publishView(const fs::path& path, const std::vector<RestoreRange>& ranges) {
    auto temp = path;
    temp += L".tmp";
    writeRestoreRanges(temp, ranges);
    moveFile(temp, path);
}

} // namespace

RestoreCatalog::RestoreCatalog(std::wstring path) : directory(std::move(path)) {
    fs::create_directory(directory);
    const auto attrs = GetFileAttributesW(directory.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        throw std::runtime_error("restore directory must be a regular directory");
    }
}

std::wstring RestoreCatalog::temporaryStem(const PendingWriteback& pending) const {
    checkIp(pending.ip);
    checkVolume(pending.volume);
    return (fs::path(directory) / (pending.ip + "_" + pending.volume)).wstring();
}

std::wstring RestoreCatalog::pointStem(const RestorePoint& point) const {
    checkName(point.name);
    return (fs::path(directory) / (L"image_backup_1_" + point.name)).wstring();
}

RestoreConfig RestoreCatalog::readConfig(const std::string& volume) const {
    const auto path = fs::path(directory) / L"restore_points.json";
    if (!fs::exists(path)) return {};
    std::string text;
    {
        std::ifstream file(path, std::ios::binary);
        if (!file) throw std::runtime_error("cannot open restore_points.json");
        text.assign(std::istreambuf_iterator<char>(file), {});
        if (file.bad()) throw std::runtime_error("cannot read restore_points.json");
    }
    auto config = decodeConfig(text);
    if (!volume.empty() && ((!config.volume.empty() && config.volume != volume) ||
        (config.pending && config.pending->volume != volume))) {
        throw std::runtime_error("restore catalog belongs to a different source volume");
    }
    if (!config.publishingName.empty()) recoverPublish(config);
    return config;
}

void RestoreCatalog::saveConfig(const RestoreConfig& config) const {
    const auto text = encodeConfig(config);
    const auto path = fs::path(directory) / L"restore_points.json";
    const auto temp = fs::path(directory) / L"restore_points.json.tmp";
    {
        Handle file{CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
        if (file.value == INVALID_HANDLE_VALUE) throwLastWin32Error("create restore configuration");
        DWORD written = 0;
        if (text.size() > MAXDWORD) throw std::runtime_error("restore configuration is too large");
        if (!WriteFile(file.value, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) || written != text.size() ||
            !FlushFileBuffers(file.value)) throwLastWin32Error("write restore configuration");
    }
    moveFile(temp, path, true);
}

void RestoreCatalog::recoverPublish(RestoreConfig& config) const {
    const auto src = temporaryStem(*config.pending);
    const auto dst = pointStem({0, config.publishingName, 0});
    for (const auto ext : {L".rpi", L".rpd"}) {
        if (fs::exists(dst + ext)) moveFile(dst + ext, src + ext);
        if (!fs::is_regular_file(src + ext)) throw std::runtime_error("incomplete pending writeback during recovery");
    }
    fs::remove(dst + L".rpv");
    fs::remove(dst + L".rpv.tmp");
    config.publishingName.clear();
    saveConfig(config);
}

RestoreConfig RestoreCatalog::load(const std::string& volume) const {
    CatalogGuard guard;
    return readConfig(volume);
}

RestoreConfig RestoreCatalog::loadForServer(const std::string& volume) const {
    CatalogGuard guard;
    auto config = readConfig(volume);
    if (!config.pending) return config;
    const auto temp = temporaryStem(*config.pending);
    if (config.pending->ip != config.superIp) {
        // 只有新超管配置实际生效时，才放弃旧 IP 尚未发布的修改。
        fs::remove(temp + L".rpi");
        fs::remove(temp + L".rpd");
    } else {
        const bool data = fs::is_regular_file(temp + L".rpd");
        const bool index = fs::is_regular_file(temp + L".rpi");
        if (data && index) return config;
        // 首次写入按“登记父点、创建空 RPD、创建 RPI、写数据”执行。
        if (data && !index && fs::file_size(temp + L".rpd") == 0) {
            fs::remove(temp + L".rpd");
        } else if (data != index) {
            throw std::runtime_error("incomplete pending writeback file pair");
        }
    }
    config.pending.reset();
    saveConfig(config);
    return config;
}

void RestoreCatalog::setSuperIp(const std::string& ip) const {
    checkIp(ip);
    CatalogGuard guard;
    auto config = readConfig();
    if (config.superIp == ip) return;
    config.superIp = ip;
    saveConfig(config);
}

void RestoreCatalog::bindPending(const PendingWriteback& pending) const {
    checkIp(pending.ip);
    checkVolume(pending.volume);
    CatalogGuard guard;
    auto config = readConfig();
    if (!config.volume.empty() && config.volume != pending.volume) throw std::runtime_error("wrong restore volume");
    if (pending.parentId) pointById(config, pending.parentId);
    if (config.pending) {
        const auto& bound = *config.pending;
        if (bound.ip == pending.ip && bound.volume == pending.volume && bound.parentId == pending.parentId) return;
        throw std::runtime_error("different writeback already bound to this catalog");
    }
    config.pending = pending;
    saveConfig(config);
}

std::vector<RestoreRange> RestoreCatalog::view(const RestoreConfig& config, RestorePointId id) const {
    if (!id) return {};
    CatalogGuard guard;
    std::vector<const RestorePoint*> chain;
    std::set<RestorePointId> ancestors;
    for (auto parent = id; parent; ) {
        const auto& point = pointById(config, parent);
        chain.push_back(&point);
        ancestors.insert(point.id);
        parent = point.parentId;
    }
    // 从最近的已有视图起步，只为后面的缺失点重建并持久化。
    std::vector<RestoreRange> ranges;
    auto missing = chain.begin();
    for (; missing != chain.end(); ++missing) {
        const auto path = pointStem(**missing) + L".rpv";
        if (!fs::exists(path)) {
            ancestors.erase((*missing)->id);
            continue;
        }
        ranges = readRestoreRanges(path);
        for (const auto& range : ranges) {
            if (range.pointId > UINT32_MAX || !ancestors.count(static_cast<RestorePointId>(range.pointId))) {
                throw std::runtime_error("restore view refers outside its parent chain");
            }
        }
        break;
    }
    while (missing != chain.begin()) {
        const auto& point = **--missing;
        const auto stem = pointStem(point);
        ranges = mergeRestoreRanges(ranges, readWritebackRanges(stem + L".rpi"), point.id);
        publishView(stem + L".rpv", ranges);
    }
    // 提交当前点之前就发现缺失或截短的数据文件；每个可见来源只检查一次长度。
    std::map<RestorePointId, uint64_t> requiredSizes;
    for (const auto& range : ranges) requiredSizes[static_cast<RestorePointId>(range.pointId)] = range.end;
    for (const auto& source : requiredSizes) {
        const auto stem = pointStem(pointById(config, source.first));
        if (fs::file_size(stem + L".rpd") < source.second) throw std::runtime_error("restore ranges exceed point data file");
    }
    return ranges;
}

void RestoreCatalog::use(RestorePointId id) const {
    CatalogGuard guard;
    auto config = readConfig();
    view(config, id);
    config.currentPointId = id;
    saveConfig(config);
}

RestorePoint RestoreCatalog::create(const std::string& ip, const std::wstring& name) const {
    checkIp(ip);
    checkName(name);
    CatalogGuard guard;
    auto config = readConfig();
    if (ip != config.superIp || !config.pending || config.pending->ip != ip) {
        throw std::runtime_error("no pending writeback for this super IP");
    }
    const auto& pending = *config.pending;
    const auto src = temporaryStem(pending);
    const auto writes = readWritebackRanges(src + L".rpi");
    if (writes.empty()) throw std::runtime_error("no writes to publish");
    if (writes.back().end > fs::file_size(src + L".rpd")) throw std::runtime_error("writeback ranges exceed data file");
    const auto last = config.points.empty() ? 0 : config.points.back().id;
    if (last == UINT32_MAX) throw std::runtime_error("restore point IDs exhausted");
    RestorePoint point{last + 1, name, pending.parentId};
    const auto ranges = mergeRestoreRanges(view(config, point.parentId), writes, point.id);
    unsigned suffix = 1;
    auto dst = pointStem(point);
    while (nameInUse(config, point.name) || fs::exists(dst + L".rpd") || fs::exists(dst + L".rpi") ||
           fs::exists(dst + L".rpv") || fs::exists(dst + L".rpv.tmp")) {
        point.name = name + L"_" + std::to_wstring(++suffix);
        dst = pointStem(point);
    }

    // 先准备完整的新配置。改名在同一目录完成，RPD 的稀疏布局保持原样。
    auto completed = config;
    completed.points.push_back(point);
    completed.currentPointId = point.id;
    completed.volume = pending.volume;
    completed.pending.reset();
    config.publishingName = point.name;
    saveConfig(config);
    try {
        moveFile(src + L".rpd", dst + L".rpd");
        moveFile(src + L".rpi", dst + L".rpi");
        publishView(dst + L".rpv", ranges);
        saveConfig(completed);
    } catch (...) {
        recoverPublish(config);
        throw;
    }
    return point;
}
