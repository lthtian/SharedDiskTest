// SDK 19041 的 C++/WinRT 在其他源文件使用旧协程 ABI。
// 此文件的 Asio 协程句柄仅在本文件内使用，跨层只传普通回调与数据。
#define _ALLOW_COROUTINE_ABI_MISMATCH
#include "nbd_server.hpp"
#include "nbd_queue.hpp"
#include "disk_port.hpp"
#include "network_port.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_awaitable.hpp>
#undef _ALLOW_COROUTINE_ABI_MISMATCH
#include <deque>
#include <utility>

namespace {
namespace asio = boost::asio;
constexpr logging::Module LOG{"Server.NBD"};

void appendOption(Bytes& frame, uint32_t option, uint32_t kind, const Bytes& body = {}) {
    put(frame, nbd::optionReply, 8);
    put(frame, option, 4);
    put(frame, kind, 4);
    put(frame, body.size(), 4);
    frame.insert(frame.end(), body.begin(), body.end());
}

struct ExportOption {
    std::string name;
    bool blockSize = false;
};

ExportOption parseExport(uint32_t option, const Bytes& body) {
    if (option == nbd::exportName) return {std::string(body.begin(), body.end()), false};
    if (body.size() < 6) throw std::runtime_error("short NBD GO");
    size_t length = static_cast<size_t>(number(body.data(), 4));
    if (length > body.size() - 6) throw std::runtime_error("invalid export name size");
    const size_t items = static_cast<size_t>(number(body.data() + 4 + length, 2));
    if (body.size() != 6 + length + items * 2) throw std::runtime_error("invalid NBD info list");
    ExportOption result{std::string(body.begin() + 4, body.begin() + 4 + length), false};
    for (size_t i = 0; i < items; ++i) {
        if (number(body.data() + 6 + length + i * 2, 2) == 3) result.blockSize = true;
    }
    return result;
}

// ============================================================================
// NbdSession  |  处理一条连接的 NBD 握手、请求与回复
// ============================================================================

// 握手、接收进度、调度与回包状态均在连接的网络回调中推进。
class NbdSession : public std::enable_shared_from_this<NbdSession> {
public:
    NbdSession(std::shared_ptr<NetworkConnection> connection, std::shared_ptr<Exports> exports,
               std::shared_ptr<Exports> game, DiskPort& disk, ServerStats& stats)
        : connection(std::move(connection)), image(std::move(exports)), game(std::move(game)), disk(disk), stats(stats),
          port(ntohs(this->connection->peer().sin_port)), summary(name, &peer, port) {
        char address[INET_ADDRSTRLEN]{};
        if (!inet_ntop(AF_INET, &this->connection->peer().sin_addr, address, sizeof(address)))
            throw std::runtime_error("invalid IPv4 peer");
        peer = address;
    }

    ~NbdSession() {
        if (reserved) image->releaseConnection();
    }

    void start(asio::io_context& handshakeContext) {
        reserved = image->tryReserveConnection();
        if (!reserved) { connection->close(); return; }
        const auto self = shared_from_this();
        connection->onClose([self] { self->disconnected(); });
        asio::co_spawn(handshakeContext, exchangeGreeting(), [self](std::exception_ptr error) {
            if (!error) return;
            self->connection->post([self, error] { std::rethrow_exception(error); });
        });
    }

private:
    using HandshakeIoCb = std::function<void(boost::system::error_code, Bytes)>;

    // 在网络线程登记操作，完成后由 Asio 线程恢复协程。
    template<class Start>
    asio::awaitable<Bytes> awaitHandshakeIo(Start start) {
        auto executor = co_await asio::this_coro::executor;
        auto token = asio::use_awaitable;
        auto self = shared_from_this();
        co_return co_await asio::async_initiate<decltype(token), void(boost::system::error_code, Bytes)>(
            [self, executor, start = std::move(start)](auto handler) {
                auto continuation = std::make_shared<decltype(handler)>(std::move(handler));
                HandshakeIoCb complete = [executor, continuation](boost::system::error_code error, Bytes data) {
                    asio::post(executor, [continuation, error, data = std::move(data)]() mutable {
                        (*continuation)(error, std::move(data));
                    });
                };
                const bool posted = self->connection->post([self, start, complete]() mutable {
                    if (self->closed) {
                        complete(asio::error::operation_aborted, {});
                        return;
                    }
                    self->handshakeIoDone = std::move(complete);
                    start();
                });
                if (!posted) complete(asio::error::operation_aborted, {});
            }, token);
    }

    void finishHandshakeIo(boost::system::error_code error, Bytes data = {}) {
        auto complete = std::exchange(handshakeIoDone, {});
        if (complete) complete(error, std::move(data));
    }

    asio::awaitable<Bytes> sendGreeting() {
        auto self = shared_from_this();
        return awaitHandshakeIo([self] {
            Bytes hello;
            put(hello, nbd::magic, 8);
            put(hello, nbd::optionMagic, 8);
            put(hello, 3, 2);
            self->connection->sendAll(std::move(hello), [self] {
                self->finishHandshakeIo({});
            });
        });
    }

    asio::awaitable<Bytes> receiveHandshakeFlags() {
        auto self = shared_from_this();
        return awaitHandshakeIo([self] {
            self->connection->recvExact(4, [self](Bytes data) {
                self->finishHandshakeIo({}, std::move(data));
            });
        });
    }

    asio::awaitable<void> exchangeGreeting() {
        co_await sendGreeting();
        const auto flags = co_await receiveHandshakeFlags();
        const auto negotiatedFlags = static_cast<uint32_t>(number(flags.data(), 4));
        if (!(negotiatedFlags & 1) || (negotiatedFlags & ~3u))
            throw std::runtime_error("unsupported NBD handshake flags");

        auto self = shared_from_this();
        connection->post([self, negotiatedFlags] {
            if (self->closed) return;
            self->clientFlags = negotiatedFlags;
            self->receiveOption();
        });
    }

    struct Reply {
        Bytes frame;          // 完整的响应头和可选读数据。
        Request request;      // 发送成功后记入此请求的统计。
        uint32_t error;       // NBD 返回码。
    };

    void receiveOption() {
        const auto self = shared_from_this();
        connection->recvExact(16, [self](Bytes header) {
            if (number(header.data(), 8) != nbd::optionMagic) throw std::runtime_error("invalid NBD option");
            const auto option = static_cast<uint32_t>(number(header.data() + 8, 4));
            const auto length = static_cast<size_t>(number(header.data() + 12, 4));
            if (length > 4096) throw std::runtime_error("NBD option too large");
            if (!length) { self->handleOption(option, {}); return; }
            self->connection->recvExact(length, [self, option](Bytes body) { self->handleOption(option, body); });
        });
    }

    void optionResult(uint32_t option, uint32_t code, bool closeAfter = false) {
        Bytes reply;
        appendOption(reply, option, code);
        connection->sendAll(std::move(reply), [self = shared_from_this(), closeAfter] {
            if (closeAfter) self->connection->close();
            else self->receiveOption();
        });
    }

    void handleOption(uint32_t option, const Bytes& body) {
        if (option == nbd::abortOption) { optionResult(option, 1, true); return; }
        if (option != nbd::exportName && option != nbd::go) { optionResult(option, 0x80000001u); return; }
        const auto selected = parseExport(option, body);
        auto target = selected.name == image->name() ? image : game;
        if (!target || target->name() != selected.name) {
            attached(option, selected, {}, {});
            return;
        }
        const auto self = shared_from_this();
        // 打开源卷和回写文件可能阻塞；挂盘期间其他连接仍可收发。
        disk.runBlocking([self, option, selected, target] {
            try {
                auto view = target->attach(selected.name, self->peer, self);
                self->connection->post([self, option, selected, view, target] {
                    if (!self->closed) self->attached(option, selected, view, target);
                });
            } catch (const std::exception& e) {
                LOG.error() >> "attach failed ip=" >> self->peer >> " error=" >> e.what();
                self->connection->post([self] { self->connection->close(); });
            }
        });
    }

    void attached(uint32_t option, const ExportOption& selected, const std::shared_ptr<VolumeView>& result,
                  const std::shared_ptr<Exports>& target) {
        if (!result) {
            const bool busy = static_cast<bool>(target);
            LOG.error() >> "attach refused ip=" >> peer >> " export=" >> selected.name
                        >> " reason=" >> (busy ? "busy" : "unknown export");
            if (option == nbd::exportName) connection->close();
            else optionResult(option, busy ? 0x80000002u : 0x80000006u);
            return;
        }
        exports = target;
        name = selected.name;
        statsId = stats.attach(peer, port, name);
        view = result;
        writeback = exports->isSuper(peer) ? "retained" : "delete_on_close";
        Bytes info, reply;
        if (option == nbd::go) put(info, 0, 2);
        put(info, view->size(), 8); put(info, nbd::serverFlags | nbd::acceptsStatsV1, 2);
        if (option == nbd::go) {
            appendOption(reply, option, 3, info);
            if (selected.blockSize) {
                Bytes sizes;
                put(sizes, 3, 2); put(sizes, 512, 4); put(sizes, 4096, 4); put(sizes, nbd::maxIo, 4);
                appendOption(reply, option, 3, sizes);
            }
            appendOption(reply, option, 1);
        } else {
            reply = std::move(info);
            if (!(clientFlags & 2)) reply.resize(reply.size() + 124);
        }
        LOG >> "attached " >> peer >> " to export " >> name >> " peer_port=" >> port;
        const auto self = shared_from_this();
        connection->sendAll(std::move(reply), [self] {
            self->connection->handshakeComplete();
            self->connection->onReadEof([self] {
                self->receiving = false;
                self->inputEnded = true;
                self->receiveOrDrain();
            });
            self->receiveOrDrain();
        });
    }

    void receiveOrDrain() {
        if (closed || receiving) return;
        if (inputEnded) {
            if (!outstanding) connection->close();
            return;
        }
        // 名额到回复发完才归还，慢接收端也不能无限积压响应缓冲。
        if (outstanding >= maxInFlight) return;
        receiving = true;
        connection->recvExact(28, [self = shared_from_this()](Bytes header) { self->receivedHeader(header); });
    }

    void receivedHeader(const Bytes& header) {
        const auto* h = header.data();
        if (number(h, 4) != nbd::requestMagic) throw std::runtime_error("invalid NBD request magic");
        const auto op = static_cast<uint16_t>(number(h + 6, 2));
        if (op == nbd::disconnect) {
            reason = "client_disconnect";
            receiving = false;
            inputEnded = true;
            receiveOrDrain();
            return;
        }
        const auto offset = number(h + 16, 8);
        const auto length = static_cast<uint32_t>(number(h + 24, 4));
        if (length > nbd::maxIo) throw std::runtime_error("oversized request");
        if (op == nbd::reportStats) {
            if (length != ClientReport::wireSize) throw std::runtime_error("invalid client stats length");
            auto request = std::make_shared<NbdRequest>(NbdRequest{{peer, name, number(h + 8, 8), port},
                op, offset, length, (offset || number(h + 4, 2)) ? 22u : 0u, {}});
            connection->recvExact(length, [self = shared_from_this(), request](Bytes body) {
                ClientReport report;
                uint32_t error = request->error;
                if (!error && !ClientReport::decode(body, report)) error = 22;
                if (!error) self->stats.report(self->statsId, report);
                self->receiving = false;
                ++self->outstanding;
                self->queueReply(request, error);
                self->receiveOrDrain();
            });
            return;
        }
        const auto size = view->size();
        const bool validRange = offset <= size && length <= size - offset && !(offset % 512) && !(length % 512);
        const bool validOp = op == nbd::read || op == nbd::write ||
                             ((op == nbd::flush || op == nbd::finishSession) && offset == 0 && length == 0);
        const uint32_t error = validRange && validOp && !number(h + 4, 2) ? 0 : 22;
        auto request = std::make_shared<NbdRequest>(NbdRequest{{peer, name, number(h + 8, 8), port}, op,
                                                               offset, length, error, {}});
        if (op != nbd::flush)
            LOG.trace() >> nbd::operationName(op) >> " receive " >> request->context
                        >> " offset=" >> offset >> " bytes=" >> length;
        if (op == nbd::write && length) {
            connection->recvExact(length, [self = shared_from_this(), request](Bytes body) {
                request->data = std::move(body);
                self->enqueue(request);
            });
        } else {
            if (op == nbd::read && !error) request->data.resize(length);
            enqueue(request);
        }
    }

    void enqueue(const Request& request) {
        receiving = false;
        ++outstanding;
        if (!request->error && request->op == nbd::finishSession) inputEnded = true;
        requests.push(request);
        if (request->isDiskIo()) stats.enqueue(statsId);
        dispatchReady();
        receiveOrDrain();
    }

    void dispatchReady() {
        while (!closed) {
            const auto request = requests.takeReady();
            if (!request) return;
            if (request->isDiskIo()) stats.dispatch(statsId);
            if (request->error) {
                requests.complete(request);
                queueReply(request, request->error);
            } else {
                submit(request);
            }
        }
    }

    void submit(const Request& request) {
        const auto self = shared_from_this();
        // 磁盘回调只投递结果。连接的读计数、写屏障和发送队列由网络端更新。
        auto done = [self, request](uint32_t error) {
            self->connection->post([self, request, error] { self->diskDone(request, error); });
        };
        try {
            if (request->op == nbd::finishSession) {
                disk.runBlocking([self, request, done] {
                    try {
                        self->exports->finishSession(self->peer, *self->view, request->context);
                        done(0);
                    } catch (const std::exception& e) {
                        LOG.error() >> "cleanup " >> request->context >> " error=" >> e.what();
                        done(5);
                    }
                });
            } else {
                disk.submit(view, request->op, request->offset, request->data, request->context, done);
            }
        } catch (const std::exception& e) {
            LOG.error() >> "submit " >> request->context >> " error=" >> e.what();
            done(5);
        }
    }

    void diskDone(const Request& request, uint32_t error) {
        if (closed) return;
        requests.complete(request);
        if (request->op == nbd::finishSession) {
            inputEnded = !error;
            if (error) {
                writeback = "cleanup_failed";
            } else {
                reason = "clean_finish";
                writeback = exports->isSuper(peer) ? "retained" : "deleted";
                view.reset(); // 回应卸盘前释放超管的临时文件，离线后即可建点。
            }
        }
        queueReply(request, error);
        dispatchReady();
        receiveOrDrain();
    }

    void queueReply(const Request& request, uint32_t error) {
        Bytes reply;
        const bool payload = !error && request->op == nbd::read;
        reply.reserve(16 + (payload ? request->length : 0));
        put(reply, nbd::replyMagic, 4); put(reply, error, 4); put(reply, request->context.id, 8);
        if (payload) reply.insert(reply.end(), request->data.begin(), request->data.end());
        Bytes{}.swap(request->data);
        replies.push_back({std::move(reply), request, error});
        sendNext();
    }

    void sendNext() {
        if (closed || sending || replies.empty()) return;
        sending = true;
        auto reply = std::move(replies.front());
        replies.pop_front();
        connection->sendAll(std::move(reply.frame), [self = shared_from_this(), request = reply.request, error = reply.error] {
            const auto operation = nbd::operationName(request->op);
            if (request->isDiskIo())
                self->stats.complete(self->statsId, request->op, request->length, error,
                                     request->context.io, elapsedUs(request->received));
            if (error) LOG.error() >> operation >> " reply " >> request->context >> " nbd_error=" >> error;
            else if (request->op != nbd::flush && request->op != nbd::reportStats) {
                LOG.trace() >> operation >> " reply " >> request->context >> " result=OK";
                self->summary.record(operation, request->length, request->context.io);
            }
            self->sending = false;
            --self->outstanding;
            self->sendNext();
            self->receiveOrDrain();
        });
    }

    void disconnected() {
        closed = true;
        finishHandshakeIo(asio::error::operation_aborted);
        requests.clear();
        replies.clear();
        summary.finish();
        if (statsId) {
            auto final = stats.detach(statsId);
            if (logging::summaryEnabled) logConnectionStats(final, true);
        }
        if (!name.empty())
            LOG >> "disconnected ip=" >> peer >> " peer_port=" >> port >> " export=" >> name
                >> " reason=" >> reason >> " writeback=" >> writeback;
    }

    static constexpr unsigned maxInFlight = 8;                // 每连接含待发送回复的请求上限。
    std::shared_ptr<NetworkConnection> connection;             // 传输层连接与串行网络回调。
    std::shared_ptr<Exports> image;                           // 镜像卷及全局连接名额。
    std::shared_ptr<Exports> game;                            // 可选的游戏卷。
    std::shared_ptr<Exports> exports;                         // 握手选定的导出卷。
    DiskPort& disk;                                           // 整个服务端共用的磁盘端口。
    ServerStats& stats;                                       // 服务端共享的查询接口。
    uint64_t statsId = 0;                                     // 握手通过后分配的会话编号。
    std::string peer, name;                                   // 客户机地址和协商的导出名。
    unsigned port;                                            // 对端端口，用于关联日志。
    logging::IoSummary summary;                               // 本次挂盘的读写统计。
    std::shared_ptr<VolumeView> view;                         // 当前连接独占的视图。
    HandshakeIoCb handshakeIoDone;                            // 网络线程持有的当前握手完成回调。
    uint32_t clientFlags = 0;                                 // 握手协商的客户端标志。
    bool reserved = false, closed = false;                    // 连接名额及关闭状态。
    bool receiving = false, inputEnded = false, sending = false; // 请求流与正在发送的回复。
    unsigned outstanding = 0;                                 // 已收齐且尚未回完的请求数。
    NbdRequestQueue requests;                                 // 调度本连接的连续读与独占请求。
    std::deque<Reply> replies;                                // 已完成的完整回复，依次发送。
    const char* reason = "connection_error";                  // 断开原因。
    const char* writeback = "retained";                       // 会话结束时的回写状态。
};
} // namespace

// ============================================================================
// NbdServer  |  管理网络端口、磁盘端口和新连接的会话入口
// ============================================================================

struct NbdServer::State {
    State(Socket listener, std::shared_ptr<Exports> volumeExports, std::shared_ptr<Exports> gameExports)
        : exports(std::move(volumeExports)), game(std::move(gameExports)) {
        network.start(std::move(listener), [this](std::shared_ptr<NetworkConnection> connection) {
            std::make_shared<NbdSession>(std::move(connection), exports, game, disk, stats)->start(handshakeContext);
        });
        handshakeThread = std::jthread([this] { handshakeContext.run(); });
    }
    ~State() {
        network.stop();
        handshakeWork.reset();
        handshakeThread.join();
    }

    asio::io_context handshakeContext; // 执行握手协程，网络 I/O 仍由 NetworkPort 驱动。
    asio::executor_work_guard<asio::io_context::executor_type> handshakeWork{asio::make_work_guard(handshakeContext)};
    std::jthread handshakeThread;      // 网络端口停止后，排空握手的完成通知。
    const std::shared_ptr<Exports> exports; // 接受挂盘请求并提供共享缓存占用。
    const std::shared_ptr<Exports> game; // 游戏盘导出。
    ServerStats stats;   // 最后析构，覆盖所有断线回调。
    NetworkPort network; // 先停止连接。端口对象一直存活到磁盘回调全部收回。
    DiskPort disk;       // 析构时收完已提交的任务。
};

NbdServer::NbdServer(Socket listener, std::shared_ptr<Exports> exports, std::shared_ptr<Exports> game)
    : state(std::make_unique<State>(std::move(listener), std::move(exports), std::move(game))) {}
NbdServer::~NbdServer() = default;
ServerStatsSnapshot NbdServer::statistics() const {
    auto snapshot = state->stats.snapshot();
    snapshot.cacheUsedBytes = state->exports->cacheUsedBytes();
    return snapshot;
}
std::optional<ConnectionStats> NbdServer::statistics(uint64_t id) const { return state->stats.snapshot(id); }
