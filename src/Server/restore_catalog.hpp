#pragma once
#include "restore_ranges.hpp"
#include <optional>
#include <string>

using RestorePointId = uint32_t; // 内存中用 0 表示基础盘，配置文件中存为 null。

struct RestorePoint {
    RestorePointId id;
    std::wstring name;
    RestorePointId parentId;
};

struct PendingWriteback {
    std::string ip;
    std::string volume;
    RestorePointId parentId;
};

struct RestoreConfig {
    std::string superIp;
    RestorePointId currentPointId = 0;
    std::vector<RestorePoint> points;
    std::optional<PendingWriteback> pending;
    std::string volume;            // 首次发布的还原点所属源卷。
    std::wstring publishingName;   // 建点中断后用于恢复临时文件名。
};

class RestoreCatalog {
public:
    explicit RestoreCatalog(std::wstring directory);
    RestoreConfig load(const std::string& volume = {}) const;
    RestoreConfig loadForServer(const std::string& volume = {}) const;
    void setSuperIp(const std::string& ip) const;
    void use(RestorePointId id) const;
    RestorePoint create(const std::string& ip, const std::wstring& name) const;
    void bindPending(const PendingWriteback& pending) const;
    std::wstring pointStem(const RestorePoint& point) const;
    std::vector<RestoreRange> view(const RestoreConfig& config, RestorePointId id) const;

private:
    RestoreConfig readConfig(const std::string& volume = {}) const;
    void saveConfig(const RestoreConfig& config) const;
    void recoverPublish(RestoreConfig& config) const;
    std::wstring temporaryStem(const PendingWriteback& pending) const;
    std::wstring directory;        // 单个共享卷的配置、还原点和临时回写目录。
};
