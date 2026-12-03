#pragma once
#include "volume_view.hpp"
#include <atomic>
#include <functional>
#include <map>

class Exports {
public:
    Exports(std::string name, std::wstring writebackDirectory,
            std::function<std::unique_ptr<VolumeSource>()> sourceFactory,
            size_t cacheCapacity = LRUCache::defaultCapacity)
        : volumeName(std::move(name)), byteSize(BaseVolume(sourceFactory()).size()),
          directory(std::move(writebackDirectory)), openSource(std::move(sourceFactory)),
          cache(std::make_shared<LRUCache>(cacheCapacity)) {
        const BOOL created = CreateDirectoryW(directory.c_str(), nullptr);
        if (!created) {
            const DWORD error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS) {
                throwWin32Error(error, "create kwrite_test");
            }
        }
        const auto attributes = GetFileAttributesW(directory.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            throw std::runtime_error("kwrite_test must be a regular directory");
        }
        LOG >> "writeback directory=" >> directory >> " result=" >> (created ? "created" : "existing");
    }

    const std::string& name() const { return volumeName; }
    uint64_t size() const { return byteSize; }

    bool tryReserveConnection() {
        if (connections.fetch_add(1) < 16) return true;
        --connections;
        return false;
    }

    void releaseConnection() { --connections; }

    std::shared_ptr<VolumeView> attach(const std::string& name, const std::string& peer,
                                      const std::shared_ptr<void>& owner) {
        std::lock_guard<std::mutex> guard(mutex);
        if (name != volumeName) return {};
        // 每个服务端实例只导出一个卷。用源 IP 查找视图，重连时可复用已有回写。
        auto it = views.find(peer);
        if (it == views.end()) {
            const auto path = directory + L"\\" + std::wstring(peer.begin(), peer.end()) +
                              L"_" + std::wstring(volumeName.begin(), volumeName.end());
            auto view = std::make_shared<VolumeView>(openSource(), path, cache, nextWritebackSource++);
            it = views.emplace(peer, Entry{std::move(view), {}}).first;
        }
        // 会话及其在途 I/O 都结束后才允许重连。完成回调可以来自不同线程。
        if (!it->second.owner.expired()) return {};
        it->second.owner = owner;
        return it->second.view;
    }

    void discard(const std::string& peer, VolumeView& attached, const DiskRequest& request) {
        std::lock_guard<std::mutex> guard(mutex);
        // 确认请求清理的是该 IP 当前登记的视图，文件清理成功后再从表中移除。
        if (views.at(peer).view.get() != &attached) {
            throw std::runtime_error("invalid shutdown session");
        }
        attached.discard(request);
        views.erase(peer);
    }

private:
    struct Entry {
        std::shared_ptr<VolumeView> view;  // 普通断线后仍保留的回写视图。
        std::weak_ptr<void> owner;         // 当前使用视图的会话。
    };
    static constexpr logging::Module LOG{"Server.Export"};
    std::atomic<unsigned> connections{0};
    const std::string volumeName;
    const uint64_t byteSize;
    std::wstring directory;
    std::function<std::unique_ptr<VolumeSource>()> openSource;
    std::shared_ptr<LRUCache> cache;         // 此导出卷及其私有回写的全局 LRU。
    CacheSourceId nextWritebackSource = 1; // 在视图表锁内分配，0 留给基础卷。
    std::mutex mutex;
    std::map<std::string, Entry> views;
};
