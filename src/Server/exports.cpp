#include "exports.hpp"
#include <filesystem>

namespace fs = std::filesystem;
static constexpr logging::Module LOG{"Server.Export"};

Exports::Exports(std::string name, std::wstring writebackDirectory, OpenSourceFunc sourceFactory,
                 size_t cacheCapacity)
    : volumeName(std::move(name)), byteSize(BaseVolume(sourceFactory()).size()),
      directory(std::move(writebackDirectory)), openSource(std::move(sourceFactory)),
      catalog(directory), cache(std::make_shared<LRUCache>(cacheCapacity)) {
    config = catalog.loadForServer(volumeName);
    pending = config.pending;
    loadPoint(config.currentPointId);
    if (pending) loadPoint(pending->parentId);
    LOG >> "writeback directory=" >> directory >> " current_point=" >> config.currentPointId
        >> " super_ip=" >> config.superIp;
}

void Exports::loadPoint(RestorePointId id) {
    if (restoreViews.count(id)) return;
    if (!id) {
        restoreViews.emplace(id, nullptr); // 初始盘没有已覆盖区间。
        return;
    }
    auto ranges = catalog.view(config, id);
    if (!ranges.empty() && ranges.back().end > byteSize)
        throw std::runtime_error("restore view exceeds the exported disk");

    std::map<uint64_t, std::wstring> paths;
    for (const auto& point : config.points) paths.emplace(point.id, catalog.pointStem(point) + L".rpd");
    restoreViews.emplace(id, std::make_shared<RestoreView>(std::move(ranges), paths));
}

bool Exports::tryReserveConnection() {
    if (connections.fetch_add(1) < 16) return true;
    --connections;
    return false;
}

std::shared_ptr<VolumeView> Exports::attach(const std::string& name, const std::string& peer,
                                            const std::shared_ptr<void>& owner) {
    std::lock_guard<std::mutex> guard(mutex);
    if (name != volumeName) return {};
    auto& entry = views[peer];
    if (!entry.owner.expired()) return {};
    auto view = entry.ordinaryView;
    if (!view) view = openView(peer);
    if (!isSuper(peer)) entry.ordinaryView = view;
    entry.owner = owner;
    return view;
}

std::shared_ptr<VolumeView> Exports::openView(const std::string& peer) {
    const auto stem = (fs::path(directory) / (peer + "_" + volumeName)).wstring();
    const auto sourceId = nextWritebackSource++;
    if (!isSuper(peer)) {
        return std::make_shared<VolumeView>(openSource(), stem, cache, sourceId,
                                            restoreViews.at(config.currentPointId));
    }

    // 独立建点命令会移走临时文件。已发布后再挂盘，按本次服务启动时的当前点开新一轮。
    const bool resume = fs::exists(stem + L".rpi") || fs::exists(stem + L".rpd");
    if (resume && !pending) throw std::runtime_error("super writeback has no recorded parent");
    if (!resume) pending.reset();
    const auto parent = resume ? pending->parentId : config.currentPointId;
    PendingWriteback binding{peer, volumeName, parent};
    auto onFirstWrite = [this, binding] {
        std::lock_guard<std::mutex> guard(mutex);
        catalog.bindPending(binding);
        pending = binding;
    };
    return std::make_shared<VolumeView>(openSource(), stem, cache, sourceId, restoreViews.at(parent),
                                        std::move(onFirstWrite), resume);
}

void Exports::finishSession(const std::string& peer, VolumeView& view, const DiskRequest& request) {
    if (isSuper(peer)) {
        view.flush(); // 清空在途写入后保留临时文件，离线建点时仍能使用。
        return;
    }
    std::lock_guard<std::mutex> guard(mutex);
    if (views.at(peer).ordinaryView.get() != &view)
        throw std::runtime_error("invalid shutdown session");
    view.discard(request);
    views.erase(peer);
}
