#pragma once
#include "volume_view.hpp"
#include <atomic>
#include <functional>
#include <map>

class Exports {
public:
    Exports(std::string name, std::wstring writebackDirectory,
            std::function<std::unique_ptr<VolumeSource>()> sourceFactory)
        : volumeName(std::move(name)), byteSize(BaseVolume(sourceFactory()).size()),
          directory(std::move(writebackDirectory)), openSource(std::move(sourceFactory)) {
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
        // 监听线程申请连接名额，连接线程结束后归还。
        if (connections.load() >= 16) return false;
        ++connections;
        return true;
    }

    void releaseConnection() { --connections; }

    std::shared_ptr<VolumeView> attach(const std::string& name, const std::string& peer,
                                      std::unique_lock<std::mutex>& lease) {
        std::lock_guard<std::mutex> guard(mutex);
        if (name != volumeName) return {};
        // 每个服务端实例只导出一个卷。用源 IP 查找视图，重连时可复用已有回写。
        auto it = views.find(peer);
        if (it == views.end()) {
            const auto path = directory + L"\\" + std::wstring(peer.begin(), peer.end()) +
                              L"_" + std::wstring(volumeName.begin(), volumeName.end());
            auto view = std::make_shared<VolumeView>(openSource(), path);
            it = views.emplace(peer, std::move(view)).first;
        }
        // 连接期间独占视图，防止同一 IP 的两条连接同时操作同一对回写文件。
        lease = it->second->tryAcquireLease();
        return it->second;
    }

    void discard(const std::string& peer, VolumeView& attached, const DiskRequest& request) {
        std::lock_guard<std::mutex> guard(mutex);
        // 确认请求清理的是该 IP 当前登记的视图，文件清理成功后再从表中移除。
        if (views.at(peer).get() != &attached) {
            throw std::runtime_error("invalid shutdown session");
        }
        attached.discard(request);
        views.erase(peer);
    }

private:
    static constexpr logging::Module LOG{"Server.Export"};
    std::atomic<unsigned> connections{0};
    const std::string volumeName;
    const uint64_t byteSize;
    std::wstring directory;
    std::function<std::unique_ptr<VolumeSource>()> openSource;
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<VolumeView>> views;
};
