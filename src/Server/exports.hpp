#pragma once
#include "volume_view.hpp"
#include "restore_catalog.hpp"
#include <atomic>
#include <functional>
#include <map>

using OpenSourceFunc = std::function<std::unique_ptr<VolumeSource>()>;

class Exports {
public:
    Exports(std::string name, std::wstring writebackDirectory, OpenSourceFunc sourceFactory,
            size_t cacheCapacity = LRUCache::defaultCapacity);

    const std::string& name() const { return volumeName; }
    uint64_t size() const { return byteSize; }
    bool isSuper(const std::string& peer) const { return peer == config.superIp; }
    bool tryReserveConnection();
    void releaseConnection() { --connections; }

    std::shared_ptr<VolumeView> attach(const std::string& name, const std::string& peer,
                                       const std::shared_ptr<void>& owner);
    void finishSession(const std::string& peer, VolumeView& view, const DiskRequest& request);

private:
    void loadPoint(RestorePointId id);
    std::shared_ptr<VolumeView> openView(const std::string& peer);

    struct Entry {
        std::shared_ptr<VolumeView> ordinaryView; // 普通客户机断线后复用此视图。
        std::weak_ptr<void> owner;                // 会话及其在途请求持有挂盘资格。
    };
    std::atomic<unsigned> connections{0};       // 已占用的网络连接数。
    const std::string volumeName;               // NBD 导出名，与源卷盘符对应。
    const uint64_t byteSize;                    // 含合成盘头的容量。
    const std::wstring directory;               // 回写及还原点目录。
    OpenSourceFunc openSource;                  // 为每个挂载打开只读源卷。
    RestoreCatalog catalog;                     // 首次写入时持久化父点。
    RestoreConfig config;                       // 启动快照，角色和当前点固定。
    std::optional<PendingWriteback> pending;     // 尚未发布的超管回写所绑定的父点。
    std::map<RestorePointId, std::shared_ptr<RestoreView>> restoreViews; // 共享只读视图。
    std::shared_ptr<LRUCache> cache;             // 整个导出卷共用的缓存。
    CacheSourceId nextWritebackSource = 1;      // 本进程私有回写的缓存来源编号。
    std::mutex mutex;                           // 保护挂载表、临时父点和编号分配。
    std::map<std::string, Entry> views;          // 每个源 IP 的挂载状态。
};
