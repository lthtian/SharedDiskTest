#include "exports.hpp"
#include <filesystem>

namespace fs = std::filesystem;
static constexpr logging::Module LOG{"Server.Export"};

Exports::Exports(std::string name, std::wstring writebackDirectory, OpenSourceFunc sourceFactory,
                 size_t cacheCapacity, std::string exportName, bool gameVolume, std::shared_ptr<LRUCache> sharedCache)
    : volumeName(std::move(name)), exportName(exportName.empty() ? volumeName : std::move(exportName)),
      gameVolume(gameVolume), byteSize(BaseVolume(sourceFactory()).size()),
      directory(std::move(writebackDirectory)), openSource(std::move(sourceFactory)),
      catalog(directory), cache(sharedCache ? std::move(sharedCache) : std::make_shared<LRUCache>(cacheCapacity)) {
    if (gameVolume) return;
    const auto config = catalog.loadForServer(volumeName);
    superIp = config.superIp;
    loadPoint(config, config.currentPointId);
    if (config.pending) loadPoint(config, config.pending->parentId);
    LOG >> "writeback directory=" >> directory >> " current_point=" >> config.currentPointId
        >> " super_ip=" >> config.superIp;
}

std::shared_ptr<RestoreView> Exports::loadPoint(const RestoreConfig& config, RestorePointId id) {
    // 保留当前点和会话仍在使用的视图，释放已切走的旧点所占的文件句柄。
    for (auto it = restoreViews.begin(); it != restoreViews.end();) {
        if (it->first != id && it->first != config.currentPointId && it->second.use_count() == 1)
            it = restoreViews.erase(it);
        else
            ++it;
    }
    if (!id) return {}; // 基础盘没有已覆盖区间。
    const auto found = restoreViews.find(id);
    if (found != restoreViews.end()) return found->second;
    auto ranges = catalog.view(config, id);
    if (!ranges.empty() && ranges.back().end > byteSize)
        throw std::runtime_error("restore view exceeds the exported disk");

    std::map<uint64_t, std::wstring> paths;
    for (const auto& point : config.points) paths.emplace(point.id, catalog.pointStem(point) + L".rpd");
    auto view = std::make_shared<RestoreView>(std::move(ranges), paths);
    restoreViews.emplace(id, view);
    return view;
}

bool Exports::tryReserveConnection() {
    if (connections.fetch_add(1) < 16) return true;
    --connections;
    return false;
}

std::shared_ptr<VolumeView> Exports::attach(const std::string& name, const std::string& peer,
                                            const std::shared_ptr<void>& owner) {
    std::lock_guard<std::mutex> guard(mutex);
    if (name != exportName) return {};
    for (auto it = views.begin(); it != views.end();) {
        if (it->second.owner.expired() && it->second.ordinaryView.expired()) it = views.erase(it);
        else ++it;
    }
    if (views.count(peer)) return {};
    auto view = openView(peer);
    auto& entry = views[peer];
    entry.owner = owner;
    if (!isSuper(peer)) entry.ordinaryView = view;
    return view;
}

std::shared_ptr<VolumeView> Exports::openView(const std::string& peer) {
    const auto config = gameVolume ? RestoreConfig{} : catalog.load(volumeName);
    auto point = config.currentPointId;
    const auto stem = (fs::path(directory) / (peer + "_" + volumeName)).wstring();
    const bool super = isSuper(peer);
    bool resume = false;
    std::function<void()> onFirstWrite;
    if (super) {
        // 只要还在续写，临时文件所属的父点优先于本次挂载读到的当前点。
        resume = fs::exists(stem + L".rpi") || fs::exists(stem + L".rpd");
        if (resume) {
            if (!config.pending || config.pending->ip != peer)
                throw std::runtime_error("super writeback has no recorded parent");
            point = config.pending->parentId;
        }
        const PendingWriteback binding{peer, volumeName, point};
        onFirstWrite = [this, binding] { catalog.bindPending(binding); };
    }
    auto restore = loadPoint(config, point);
    auto view = std::make_shared<VolumeView>(openSource(), stem, cache,
                                             std::move(restore), std::move(onFirstWrite), resume,
                                             gameVolume ? LRUCache::gameSource : LRUCache::baseSource);
    LOG >> "mount ip=" >> peer >> " role=" >> (super ? "super" : "ordinary") >> " point=" >> point;
    return view;
}

void Exports::finishSession(const std::string& peer, VolumeView& view, const DiskRequest& request) {
    if (isSuper(peer)) {
        view.flush(); // 清空在途写入后保留临时文件，离线建点时仍能使用。
        return;
    }
    std::lock_guard<std::mutex> guard(mutex);
    if (views.at(peer).ordinaryView.lock().get() != &view)
        throw std::runtime_error("invalid shutdown session");
    view.discard(request);
    views.erase(peer);
}
