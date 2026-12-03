#pragma once
#include "net.hpp"
#include <functional>
#include <memory>

class VolumeView;
class VolumeIo;
struct DiskRequest;
struct DiskPortImpl;

class DiskPort {
public:
    DiskPort();
    ~DiskPort();
    DiskPort(const DiskPort&) = delete;
    DiskPort& operator=(const DiskPort&) = delete;

    // 调用方保证 data、request 和其中引用的字符串存活到 done 返回。
    void submit(std::shared_ptr<VolumeView> view, uint16_t op, uint64_t offset,
                Bytes& data, DiskRequest& request, std::function<void(uint32_t)> done);
    void post(std::function<void()> task);
    void runBlocking(std::function<void()> task);

private:
    friend class VolumeIo;
    void associate(HANDLE file);
    void transfer(bool write, HANDLE file, uint64_t offset, void* data, DWORD length,
                  std::function<void(DWORD)> done);

    std::unique_ptr<DiskPortImpl> impl; // 完成端口、工作线程和在途操作的生命周期。
};
