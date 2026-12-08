#include "disk_port.hpp"
#include "volume_view.hpp"
#include <condition_variable>
#include <thread>

namespace {
constexpr logging::Module LOG{"Server.DiskIOCP"};

class DiskPacket : public OVERLAPPED {
public:
    explicit DiskPacket(std::function<void(DWORD, DWORD)> next)
        : OVERLAPPED{}, callback(std::move(next)) {}

    void complete(DWORD error, DWORD bytes) { callback(error, bytes); }

private:
    std::function<void(DWORD, DWORD)> callback; // 投递任务或文件读写的下一步。
};

struct FreePages {
    void operator()(void* address) const { VirtualFree(address, 0, MEM_RELEASE); }
};
}

// ============================================================================
// DiskPortImpl  |  运行磁盘完成线程，等待在途 I/O 结束
// ============================================================================

struct DiskPortImpl {
    DiskPortImpl()
        : port(CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0)) {
        if (!port.value) throwLastWin32Error("create disk completion port");
        try {
            for (unsigned i = 0; i != 2; ++i) workers.emplace_back([this] { run(); });
        } catch (...) {
            stopWorkers();
            throw;
        }
    }

    ~DiskPortImpl() { stopWorkers(); }

    void drain() {
        std::unique_lock<std::mutex> lock(mutex);
        drained.wait(lock, [this] { return outstanding == 0; });
    }

    void started() {
        std::lock_guard<std::mutex> lock(mutex);
        ++outstanding;
    }

    void ended() {
        std::lock_guard<std::mutex> lock(mutex);
        if (--outstanding == 0) drained.notify_all();
    }

    void run() {
        for (;;) {
            DWORD bytes = 0;
            ULONG_PTR key = 0;
            OVERLAPPED* pending = nullptr;
            const BOOL ok = GetQueuedCompletionStatus(port.value, &bytes, &key, &pending, INFINITE);
            const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
            if (!pending) return;
            std::unique_ptr<DiskPacket> packet(static_cast<DiskPacket*>(pending));
            try {
                packet->complete(error, bytes);
            } catch (const std::exception& e) {
                LOG.error() >> "disk completion error=" >> e.what();
            }
            packet.reset();
            ended();
        }
    }

    void stopWorkers() {
        for (size_t i = 0; i != workers.size(); ++i)
            PostQueuedCompletionStatus(port.value, 0, 0, nullptr);
        for (auto& worker : workers) worker.join();
    }

private:
    friend class DiskPort;
    Handle port;                        // 文件 I/O 与手动投递任务共用的磁盘完成端口。
    std::vector<std::thread> workers;   // 排空完成包的线程。
    std::mutex mutex;                   // 保护在途计数及排空通知。
    std::condition_variable drained;    // 最后一项工作结束时唤醒析构线程。
    size_t outstanding = 0;             // 包括同步后台任务及其后继操作。
};

// ============================================================================
// DiskPort  |  关联文件句柄，投递磁盘 I/O 和后台任务
// ============================================================================

DiskPort::DiskPort() : impl(std::make_unique<DiskPortImpl>()) {}
DiskPort::~DiskPort() {
    // 先在 impl 成员完整有效期间排空：在途任务可能通过本 DiskPort 继续投递后继操作。
    impl->drain();
}

void DiskPort::post(std::function<void()> task) {
    auto* packet = new DiskPacket([task = std::move(task)](DWORD, DWORD) { task(); });
    impl->started();
    if (!PostQueuedCompletionStatus(impl->port.value, 0, 0, packet)) {
        const DWORD error = GetLastError();
        delete packet;
        impl->ended();
        throwWin32Error(error, "post disk task");
    }
}

void DiskPort::runBlocking(std::function<void()> task) {
    struct BlockingTask {
        DiskPortImpl* impl;
        std::function<void()> run;

        static void CALLBACK invoke(PTP_CALLBACK_INSTANCE instance, void* context) {
            std::unique_ptr<BlockingTask> job(static_cast<BlockingTask*>(context));
            CallbackMayRunLong(instance);
            auto* owner = job->impl;
            try {
                job->run();
            } catch (const std::exception& e) {
                LOG.error() >> "disk background task error=" >> e.what();
            }
            job.reset();
            owner->ended();
        }
    };
    auto* job = new BlockingTask{impl.get(), std::move(task)};
    impl->started();
    if (!TrySubmitThreadpoolCallback(BlockingTask::invoke, job, nullptr)) {
        const DWORD error = GetLastError();
        delete job;
        impl->ended();
        throwWin32Error(error, "submit blocking disk task");
    }
}

void DiskPort::associate(HANDLE file) {
    if (!CreateIoCompletionPort(file, impl->port.value, 0, 0))
        throwLastWin32Error("associate file with disk completion port");
}

void DiskPort::transfer(bool write, HANDLE file, uint64_t offset, void* data, DWORD length,
                        std::function<void(DWORD)> done) {
    auto* packet = new DiskPacket([length, done = std::move(done)](DWORD error, DWORD bytes) {
        if (error == ERROR_SUCCESS && bytes != length) error = ERROR_BAD_LENGTH;
        done(error);
    });
    packet->Offset = static_cast<DWORD>(offset);
    packet->OffsetHigh = static_cast<DWORD>(offset >> 32);
    impl->started();
    // 即使同步成功，Windows 也会投递完成包。提交成功后不再访问 packet。
    const BOOL ok = write ? WriteFile(file, data, length, nullptr, packet)
                          : ReadFile(file, data, length, nullptr, packet);
    if (ok) return;
    const DWORD error = GetLastError();
    if (error == ERROR_IO_PENDING) return;
    delete packet;
    impl->ended();
    throwWin32Error(error, write ? "submit disk write" : "submit disk read");
}

// ============================================================================
// VolumeIo  |  推进单笔虚拟盘请求的读写与刷盘
// ============================================================================

// 每笔 NBD 请求独立保留数据、位置和后继步骤。同一请求的子操作依次提交，
// 不同读请求有各自的 OVERLAPPED，可以同时访问同一文件的不同位置。
class VolumeIo final : public std::enable_shared_from_this<VolumeIo> {
public:
    VolumeIo(DiskPort& disk, std::shared_ptr<VolumeView> target, uint16_t op, uint64_t offset,
             Bytes& bytes, DiskRequest& context, std::function<void(uint32_t)> callback)
        : port(disk), view(std::move(target)), operation(op), start(offset), position(offset),
          data(bytes), request(context), done(std::move(callback)) {}

    void begin() { advance(ERROR_SUCCESS, &VolumeIo::startRequest); }

private:
    using NextCb = void (VolumeIo::*)();
    enum class WritePhase { preparing, writingData, writingIndex, restoring };

    void advance(DWORD error, NextCb next) {
        try {
            if (error) throwWin32Error(error, "disk completion");
            (this->*next)();
        } catch (const std::exception& e) {
            LOG.error() >> "storage " >> request >> " error=" >> e.what();
            fail();
        }
    }

    void fail() {
        if (phase == WritePhase::restoring) {
            view->healthy = false;
            LOG.error() >> "WRITE rollback " >> request >> " result=FAILED";
        } else if (phase == WritePhase::writingData || phase == WritePhase::writingIndex) {
            restoreIndex = phase == WritePhase::writingIndex;
            phase = WritePhase::restoring;
            overlap = 0;
            advance(ERROR_SUCCESS, &VolumeIo::restoreNext);
            return;
        }
        finish(5);
    }

    void finish(uint32_t error) {
        auto callback = std::move(done);
        // 存储状态已经确定。通知网络层失败不能触发第二次回滚或重复回复。
        if (!callback) return;
        try {
            callback(error);
        } catch (const std::exception& e) {
            LOG.error() >> "notify disk result error=" >> e.what();
        }
    }

    void succeed() { finish(0); }

    void startRequest() {
        if (!view->healthy) throw std::runtime_error("writeback requires inspection");
        if ((operation != nbd::read && operation != nbd::write && operation != nbd::flush) ||
            start % 512 || data.size() % 512 || start > view->size() || data.size() > view->size() - start ||
            data.size() > nbd::maxIo || (operation == nbd::flush && (start || !data.empty()))) {
            finish(22);
            return;
        }
        if (operation == nbd::flush) {
            background([this] { view->flush(); }, &VolumeIo::succeed);
        } else if (operation == nbd::read) {
            bindReadSources();
            readNext();
        } else if (data.empty()) {
            succeed();
        } else if (view->data.value == INVALID_HANDLE_VALUE) {
            background([this] { view->createOverlay(); }, &VolumeIo::prepareWrite);
        } else {
            prepareWrite();
        }
    }

    void bindOverlay() {
        std::call_once(view->bindOverlayOnce, [this] {
            try {
                port.associate(view->data.value);
                port.associate(view->index.value);
            } catch (...) {
                view->bindOverlayError = std::current_exception();
            }
        });
        if (view->bindOverlayError) std::rethrow_exception(view->bindOverlayError);
    }

    void bindReadSources() {
        std::call_once(view->bindBaseOnce, [this] {
            const HANDLE file = view->base.backing().overlappedHandle();
            if (file != INVALID_HANDLE_VALUE) port.associate(file);
        });
        if (view->data.value != INVALID_HANDLE_VALUE) bindOverlay();
        auto restore = view->restore.get();
        if (!restore) return;
        std::call_once(restore->bindOnce, [this, restore] {
            try {
                for (const auto& entry : restore->files) port.associate(entry.second.value);
            } catch (...) {
                restore->bindError = std::current_exception();
            }
        });
        if (restore->bindError) std::rethrow_exception(restore->bindError);
    }

    void file(bool write, HANDLE handle, uint64_t offset, void* buffer, DWORD length, NextCb next) {
        auto self = shared_from_this();
        port.transfer(write, handle, offset, buffer, length,
                      [self, next](DWORD error) { self->advance(error, next); });
    }

    // FlushFileBuffers、EOF 元数据及无句柄测试源由系统线程池处理。
    // 把操作结果投回磁盘完成端口，沿同一请求的状态继续推进。
    void background(std::function<void()> work, NextCb next) {
        auto self = shared_from_this();
        port.runBlocking([self, work = std::move(work), next] {
            DWORD error = ERROR_SUCCESS;
            try {
                work();
            } catch (const std::exception& e) {
                LOG.error() >> "disk task " >> self->request >> " error=" >> e.what();
                error = ERROR_IO_DEVICE;
            }
            try {
                self->port.post([self, error, next] { self->advance(error, next); });
            } catch (const std::exception&) {
                self->advance(ERROR_IO_DEVICE, next);
            }
        });
    }

    // 限制到同一来源的连续区间。返回 false 表示应直接读取本视图的私有 RPD。
    bool locateSharedRead(uint64_t offset, uint64_t& end) {
        sourceOffset = offset;
        const auto range = view->nextRange(offset);
        if (range != view->ranges.end()) {
            if (range->begin <= offset) {
                end = std::min(end, range->end);
                return false;
            }
            end = std::min(end, range->begin);
        }
        const uint64_t pointId = view->restore ? view->restore->sourceAt(offset, end) : 0;
        if (pointId) {
            readSource = RestoreView::cacheNamespace | pointId;
            readFile = view->restore->files.at(pointId).value;
            return true;
        }
        readSource = view->baseSource;
        readFile = view->base.backing().overlappedHandle();
        if (offset < BaseVolume::partitionOffset) end = std::min(end, BaseVolume::partitionOffset);
        else sourceOffset -= BaseVolume::partitionOffset;
        return true;
    }

    void readNext() {
        const uint64_t end = start + data.size();
        while (position < end) {
            const uint64_t offset = position;
            uint64_t stop = end;
            const bool shared = locateSharedRead(offset, stop);
            const auto length = static_cast<DWORD>(stop - offset);
            auto* output = data.data() + (offset - start);
            if (!shared) {
                position = stop;
                request.io.writebackBytes += length;
                LOG.trace() >> "READ " >> request >> " source=RPD offset=" >> offset >> " bytes=" >> length >> " cache=bypass";
                file(false, view->data.value, offset, output, length, &VolumeIo::readNext);
                return;
            }
            if (readSource == view->baseSource && offset < BaseVolume::partitionOffset) {
                view->base.readHeader(offset, output, length);
                request.io.headerBytes += length;
                LOG.trace() >> "READ " >> request >> " source=synthetic_header offset=" >> offset >> " bytes=" >> length;
                position = stop;
                continue;
            }
            const auto span = view->cache->read(readSource, sourceOffset, output, length, &cacheGeneration);
            readLength = static_cast<DWORD>(span.length());
            position += readLength;
            const char* sourceName = "base";
            if (readSource == view->baseSource) {
                request.io.baseBytes += readLength;
            } else {
                request.io.restoreBytes += readLength;
                sourceName = "restore";
            }
            LOG.trace() >> "READ " >> request >> " source=" >> sourceName >> " source_id=" >> readSource >> " offset=" >> offset
                        >> " source_offset=" >> sourceOffset >> " bytes=" >> readLength >> " cache=" >> (span.isHit() ? "hit" : "miss");
            if (span.isHit()) {
                request.io.cacheHitBytes += readLength;
                continue;
            }
            readCacheMiss(output);
            return;
        }
        succeed();
    }

    void readCacheMiss(uint8_t* output) {
        if (readSource != view->baseSource) {
            file(false, readFile, sourceOffset, output, readLength, &VolumeIo::cacheRead);
            return;
        }
        if (readFile == INVALID_HANDLE_VALUE) {
            background([this, output] { view->base.backing().read(sourceOffset, output, readLength); },
                       &VolumeIo::cacheRead);
            return;
        }
        // 真实卷的非缓冲读取需要对齐空间，读取成功后才填入响应和缓存。
        if (!aligned) aligned.reset(VirtualAlloc(nullptr, data.size(), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!aligned) throwLastWin32Error("allocate aligned volume buffer");
        file(false, readFile, sourceOffset, aligned.get(), readLength, &VolumeIo::copyRawRead);
    }

    uint8_t* readOutput() { return data.data() + (position - start - readLength); }

    void copyRawRead() {
        std::memcpy(readOutput(), aligned.get(), readLength);
        cacheRead();
    }

    void cacheRead() {
        view->cache->store(readSource, sourceOffset, readOutput(), readLength, cacheGeneration);
        readNext();
    }

    void prepareWrite() {
        bindOverlay();
        const ByteRange added{start, start + data.size()};
        const auto first = view->nextRange(start);
        const bool covered = first != view->ranges.end() && first->begin <= start && added.end <= first->end;
        if (!covered) merged = view->withRange(added, request);

        uint64_t nextNew = start;
        view->forOverlaps(added, [&](uint64_t offset, DWORD count) {
            const ByteRange old{offset, offset + count};
            overlaps.push_back(old);
            request.io.overwrittenBytes += count;
            if (nextNew < offset) LOG.trace() >> "WRITE " >> request >> " action=add range=" >> ByteRange{nextNew, offset};
            LOG.trace() >> "WRITE " >> request >> " action=overwrite range=" >> old;
            nextNew = old.end;
        });
        if (nextNew < added.end) LOG.trace() >> "WRITE " >> request >> " action=add range=" >> ByteRange{nextNew, added.end};
        if (!overlaps.empty()) previous.resize(data.size());
        backupNext();
    }

    void backupNext() {
        if (overlap < overlaps.size()) {
            const auto range = overlaps[overlap++];
            file(false, view->data.value, range.begin, previous.data() + (range.begin - start),
                 static_cast<DWORD>(range.end - range.begin), &VolumeIo::backupNext);
            return;
        }
        phase = WritePhase::writingData;
        file(true, view->data.value, start, data.data(), static_cast<DWORD>(data.size()), &VolumeIo::dataWritten);
    }

    void dataWritten() {
        LOG.trace() >> "WRITE " >> request >> " target=RPD range=" >> ByteRange{start, start + data.size()} >> " result=OK";
        if (merged.empty()) {
            LOG.trace() >> "RPI " >> request >> " action=unchanged entries=" >> view->ranges.size();
            succeed();
            return;
        }
        phase = WritePhase::writingIndex;
        writeIndex(merged);
    }

    void restoreNext() {
        if (overlap < overlaps.size()) {
            const auto range = overlaps[overlap++];
            file(true, view->data.value, range.begin, previous.data() + (range.begin - start),
                 static_cast<DWORD>(range.end - range.begin), &VolumeIo::restoreNext);
            return;
        }
        if (restoreIndex) { writeIndex(view->ranges); return; }
        indexFinished();
    }

    void writeIndex(std::vector<ByteRange>& entries) {
        if (entries.size() > MAXDWORD / sizeof(ByteRange)) throw std::runtime_error("index too large");
        indexBytes = static_cast<DWORD>(entries.size() * sizeof(ByteRange));
        if (!indexBytes) { resizeIndex(); return; }
        file(true, view->index.value, 0, entries.data(), indexBytes, &VolumeIo::resizeIndex);
    }

    void resizeIndex() {
        // 重叠写不更新共享文件指针，用确定的字节长度截尾，包含回滚到空索引的情况。
        background([this] {
            FILE_END_OF_FILE_INFO info{};
            info.EndOfFile.QuadPart = indexBytes;
            if (!SetFileInformationByHandle(view->index.value, FileEndOfFileInfo, &info, sizeof(info)))
                throwLastWin32Error("set index length");
        }, &VolumeIo::indexFinished);
    }

    void indexFinished() {
        if (phase == WritePhase::restoring) {
            LOG >> "WRITE rollback " >> request >> " result=OK";
            finish(5);
            return;
        }
        view->ranges.swap(merged);
        LOG.trace() >> "RPI " >> request >> " action=updated entries=" >> view->ranges.size();
        succeed();
    }

    DiskPort& port;                         // 提交重叠文件读写的磁盘端口。
    std::shared_ptr<VolumeView> view;       // 本请求独占或共享读取的磁盘视图。
    uint16_t operation;                     // NBD 操作码。
    uint64_t start;                         // 本次请求的虚拟磁盘起点。
    uint64_t position;                      // 已计划读取到的虚拟磁盘偏移。
    Bytes& data;                            // 网络层保留到本次请求完成的缓冲区。
    DiskRequest& request;                   // 请求编号、对端和统计信息。
    std::function<void(uint32_t)> done;     // 通知网络层整笔 NBD 请求的结果。
    std::unique_ptr<void, FreePages> aligned; // 真实卷非缓冲读的对齐空间。
    CacheSourceId readSource = LRUCache::baseSource; // 当前区间的缓存来源。
    uint64_t cacheGeneration = 0;          // 游戏基础卷读取开始时的缓存代次。
    HANDLE readFile = INVALID_HANDLE_VALUE; // 当前共享区间对应的源卷或已保存还原点。
    uint64_t sourceOffset = 0;              // 当前读取区间在对应来源中的起点。
    DWORD readLength = 0;                   // 当前命中或待补读的字节数。
    WritePhase phase = WritePhase::preparing; // 确定写入失败后需要恢复的文件。
    std::vector<ByteRange> overlaps;        // 写前必须备份的已有有效区间。
    Bytes previous;                         // 已有有效区间在写入前的内容。
    size_t overlap = 0;                     // 下一段需要备份或回滚的区间。
    std::vector<ByteRange> merged;          // 提交成功后发布的新索引。
    DWORD indexBytes = 0;                   // 当前要写入和截尾的 RPI 字节数。
    bool restoreIndex = false;              // 回滚时是否需要恢复 RPI 内容。
};

// ============================================================================
// DiskPort::submit  |  将虚拟盘请求放入磁盘完成队列
// ============================================================================

void DiskPort::submit(std::shared_ptr<VolumeView> view, uint16_t op, uint64_t offset, Bytes& data,
                      DiskRequest& request, std::function<void(uint32_t)> done) {
    auto io = std::make_shared<VolumeIo>(*this, std::move(view), op, offset, data, request, std::move(done));
    post([io] { io->begin(); });
}
