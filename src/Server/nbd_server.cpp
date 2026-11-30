#include "nbd_server.hpp"

static constexpr logging::Module LOG{"Server.NBD"};

static void optionReply(const Socket& s, uint32_t option, uint32_t kind, const Bytes& body = {}) {
    Bytes h;
    put(h, nbd::optionReply, 8); put(h, option, 4); put(h, kind, 4); put(h, body.size(), 4);
    h.insert(h.end(), body.begin(), body.end());
    sendBytes(s, h);
}

static std::shared_ptr<VolumeView> negotiate(const Socket& s, Exports& exports, const std::string& peer,
                                           unsigned peerPort, std::string& name, std::unique_lock<std::mutex>& lease) {
    Bytes hello;
    put(hello, nbd::magic, 8); put(hello, nbd::optionMagic, 8); put(hello, 3, 2);
    sendBytes(s, hello);
    uint8_t flags[4]; s.read(flags, sizeof(flags));
    uint32_t client = static_cast<uint32_t>(number(flags, 4));
    if (!(client & 1) || (client & ~3u)) {
        throw std::runtime_error("unsupported NBD handshake flags");
    }
    for (;;) {
        uint8_t header[16]; s.read(header, sizeof(header));
        if (number(header, 8) != nbd::optionMagic) {
            throw std::runtime_error("invalid NBD option magic");
        }
        auto op = static_cast<uint32_t>(number(header + 8, 4));
        auto len = static_cast<uint32_t>(number(header + 12, 4));
        if (len > 4096) {
            throw std::runtime_error("NBD option too large");
        }
        Bytes body(len); s.read(body.data(), len);
        if (op == nbd::abortOption) { optionReply(s, op, 1); return nullptr; }
        if (op != nbd::exportName && op != nbd::go) { optionReply(s, op, 0x80000001); continue; }
        bool wantBlockSize = false;
        if (op == nbd::exportName) name.assign(body.begin(), body.end());
        else {
            if (len < 6) {
                throw std::runtime_error("short NBD GO");
            }
            size_t n = static_cast<size_t>(number(body.data(), 4));
            if (n > len - 6) {
                throw std::runtime_error("invalid NBD export name");
            }
            size_t items = static_cast<size_t>(number(body.data() + 4 + n, 2));
            if (len != 6 + n + 2 * items) {
                throw std::runtime_error("invalid NBD info list");
            }
            name.assign(body.begin() + 4, body.begin() + 4 + n);
            for (size_t i = 0; i < items; ++i)
                if (number(body.data() + 6 + n + i * 2, 2) == 3) wantBlockSize = true;
        }
        // 握手时用导出名和源 IP 选好回写视图，后续读写沿用这份视图。
        auto view = exports.attach(name, peer, lease);
        if (!view || !lease.owns_lock()) {
            LOG.error() >> "attach refused ip=" >> peer >> " peer_port=" >> peerPort
                        >> " export=" >> name >> " reason=" >> (view ? "busy" : "unknown export");
            if (op == nbd::exportName) throw std::runtime_error("unknown or busy export");
            optionReply(s, op, view ? 0x80000002u : 0x80000006u);
            continue;
        }
        Bytes info;
        if (op == nbd::go) put(info, 0, 2); // NBD_INFO_EXPORT
        put(info, view->size(), 8); put(info, nbd::serverFlags, 2);
        if (op == nbd::go) {
            optionReply(s, op, 3, info);
            if (wantBlockSize) {
                Bytes sizes;
                put(sizes, 3, 2);
                put(sizes, 512, 4);
                put(sizes, 4096, 4);
                put(sizes, nbd::maxIo, 4);
                optionReply(s, op, 3, sizes);
            }
            optionReply(s, op, 1);
        } else {
            if (!(client & 2)) info.resize(info.size() + 124);
            sendBytes(s, info);
        }
        LOG >> "attached " >> peer >> " to export " >> name >> " peer_port=" >> peerPort;
        return view;
    }
}

void serveNbd(Socket s, Exports& exports, const sockaddr_in& remote) {
    char ip[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &remote.sin_addr, ip, sizeof(ip))) return;

    const std::string peer(ip);
    const auto peerPort = ntohs(remote.sin_port);
    std::string name;
    logging::IoSummary io(peer, peerPort, name);
    bool attached = false;
    const char* endReason = "connection_error";
    const char* writeback = "retained";
    try {
        configureStream(s);
        DWORD timeout = 15000;
        setsockopt(s.fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        // 析构顺序与声明相反，先释放连接持有的锁，再释放视图引用。
        std::shared_ptr<VolumeView> view;
        std::unique_lock<std::mutex> lease;
        view = negotiate(s, exports, peer, peerPort, name, lease);
        attached = static_cast<bool>(view);
        timeout = 0; // An idle mounted disk must stay connected.
        setsockopt(s.fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        while (view) {
            // NBD 请求头里的 offset 和 length 已经以字节为单位。
            uint8_t h[28]; s.read(h, sizeof(h));
            if (number(h, 4) != nbd::requestMagic) {
                throw std::runtime_error("invalid NBD request magic");
            }
            auto flags = number(h + 4, 2);
            auto op = number(h + 6, 2);
            uint64_t offset = number(h + 16, 8);
            uint32_t length = static_cast<uint32_t>(number(h + 24, 4));
            DiskRequest request{peer, name, number(h + 8, 8), peerPort};
            // 普通断开只结束连接，保留回写供同 IP 重新挂载。
            if (op == nbd::disconnect) {
                endReason = "client_disconnect";
                break;
            }
            if (op != nbd::flush)
                LOG.trace() >> nbd::operationName(op) >> " receive " >> request >> " offset=" >> offset >> " bytes=" >> length;
            if (length > nbd::maxIo) {
                throw std::runtime_error("oversized request");
            }
            Bytes data(length);
            if (op == nbd::write) s.read(data.data(), length);
            uint32_t error = 0;
            const auto size = view->size();
            if (flags || offset > size || length > size - offset) error = 22;
            else if (offset % 512 || length % 512) error = 22;
            else {
                try {
                    if (op == nbd::read) view->read(offset, data.data(), length, request);
                    else if (op == nbd::write) view->write(offset, data.data(), length, request);
                    else if (op == nbd::flush && !offset && !length) view->flush();
                    else if (op == nbd::finishSession && !offset && !length) {
                        // 这是客户机预关机发出的会话结束请求。完成清理后才返回成功。
                        writeback = "cleanup_failed";
                        exports.discard(peer, *view, request);
                        writeback = "deleted";
                        endReason = "clean_finish";
                    } else error = 22;
                } catch (const std::exception& e) {
                    LOG.error() >> "storage " >> request >> " op=" >> nbd::operationName(op) >> " error=" >> e.what();
                    error = 5;
                }
            }
            Bytes reply;
            put(reply, nbd::replyMagic, 4); put(reply, error, 4);
            reply.insert(reply.end(), h + 8, h + 16); // opaque request cookie
            sendBytes(s, reply);
            if (!error && op == nbd::read) s.write(data.data(), length);
            if (error) LOG.error() >> nbd::operationName(op) >> " reply " >> request >> " nbd_error=" >> error;
            else if (op != nbd::flush) {
                LOG.trace() >> nbd::operationName(op) >> " reply " >> request >> " result=OK";
                io.record(nbd::operationName(op), length, request.io);
            }
            if (!error && op == nbd::finishSession) break;
        }
    } catch (const std::exception& e) {
        LOG.error() >> "connection ip=" >> peer >> " peer_port=" >> peerPort >> " export=" >> name >> " error=" >> e.what();
    }
    io.finish();
    if (attached) {
        LOG >> "disconnected ip=" >> peer >> " peer_port=" >> peerPort >> " export=" >> name
            >> " reason=" >> endReason >> " writeback=" >> writeback;
    }
}
