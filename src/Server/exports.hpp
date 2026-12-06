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
    size_t cacheUsedBytes() const { return cache->usedBytes(); }
    bool isSuper(const std::string& peer) const { return peer == superIp; }
    const std::string& activeSuperIp() const { return superIp; }
    bool tryReserveConnection();
    void releaseConnection() { --connections; }

    std::shared_ptr<VolumeView> attach(const std::string& name, const std::string& peer,
                                       const std::shared_ptr<void>& owner);
    void finishSession(const std::string& peer, VolumeView& view, const DiskRequest& request);

private:
    std::shared_ptr<RestoreView> loadPoint(const RestoreConfig& config, RestorePointId id);
    std::shared_ptr<VolumeView> openView(const std::string& peer);

    struct Entry {
        std::weak_ptr<VolumeView> ordinaryView;   // 核对正常卸盘的视图，不延长回写文件的寿命。
        std::weak_ptr<void> owner;                // 会话及其在途请求持有挂盘资格。
    };
    std::atomic<unsigned> connections{0};       // 已占用的网络连接数。
    const std::string volumeName;               // NBD 导出名，与源卷盘符对应。
    const uint64_t byteSize;                    // 含合成盘头的容量。
    const std::wstring directory;               // 回写及还原点目录。
    OpenSourceFunc openSource;                  // 为每个挂载打开只读源卷。
    RestoreCatalog catalog;                     // 挂盘时读取当前点，超管首次写入时登记父点。
    std::string superIp;                        // 本次服务启动时选定的超管 IP。
    std::map<RestorePointId, std::shared_ptr<RestoreView>> restoreViews; // 共享只读视图。
    std::shared_ptr<LRUCache> cache;             // 整个导出卷共用的缓存。
    CacheSourceId nextWritebackSource = 1;      // 本进程私有回写的缓存来源编号。
    std::mutex mutex;                           // 保护挂载表、临时父点和编号分配。
    std::map<std::string, Entry> views;          // 每个源 IP 的挂载状态。
};
