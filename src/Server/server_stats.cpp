#include "server_stats.hpp"

OperationMeter::Bucket& OperationMeter::current(uint64_t second) {
    auto& bucket = buckets[second % buckets.size()];
    if (bucket.second != second) {
        bucket = {};
        bucket.second = second;
    }
    return bucket;
}

void OperationMeter::record(uint64_t second, uint32_t bytes, uint64_t us) {
    auto& bucket = current(second);
    bucket.bytes += bytes;
    bucket.latency.record(us);
    totalBytes += bytes;
    latency.record(us);
}

void OperationMeter::merge(uint64_t second, const ClientOperation& op) {
    auto& bucket = current(second);
    bucket.bytes += op.bytes;
    bucket.latency.add(op.latency);
    totalBytes += op.bytes;
    latency.add(op.latency);
}

OperationStats OperationMeter::snapshot(uint64_t second) const {
    OperationStats result;
    result.bytes = totalBytes;
    result.latency = latency.snapshot();
    LatencyHistogram recent;
    for (const auto& bucket : buckets) {
        if (bucket.second >= second || second - bucket.second > 10) continue;
        if (second - bucket.second == 1) {
            result.bytesPerSecond = bucket.bytes;
            result.iops = bucket.latency.count();
        }
        recent.add(bucket.latency);
    }
    result.recentLatency = recent.snapshot();
    return result;
}

void ClientMeter::merge(uint64_t nowMs, const ClientReport& report) {
    const auto second = nowMs / 1000;
    read.merge(second, report.read);
    write.merge(second, report.write);
    flush.merge(second, report.flush);
    counters.localReadBytes += report.read.localBytes;
    counters.localWriteBytes += report.write.localBytes;
    counters.errors += report.errors;
    ++counters.reports;
    counters.lastReportAtMs = nowMs;
}

ClientStats ClientMeter::snapshot(uint64_t second) const {
    auto result = counters;
    result.read = read.snapshot(second);
    result.write = write.snapshot(second);
    result.flush = flush.snapshot(second);
    return result;
}

void TrafficMeter::enqueue() {
    ++counters.inFlight;
    ++counters.queued;
    counters.peakInFlight = std::max(counters.peakInFlight, counters.inFlight);
    counters.peakQueued = std::max(counters.peakQueued, counters.queued);
}

void TrafficMeter::dispatch() { --counters.queued; }

void TrafficMeter::complete(uint64_t second, uint16_t op, uint32_t bytes, uint32_t error,
                           const logging::IoDetails& details, uint64_t us) {
    --counters.inFlight;
    if (error) {
        ++counters.errors;
        return;
    }
    auto& meter = op == nbd::read ? read : op == nbd::write ? write : flush;
    meter.record(second, bytes, us);
    counters.sources.add(details);
}

void TrafficMeter::abandon(unsigned inFlight, unsigned queued) {
    counters.abandoned += inFlight;
    counters.inFlight -= inFlight;
    counters.queued -= queued;
}

TrafficStats TrafficMeter::snapshot(uint64_t second) const {
    auto result = counters;
    result.read = read.snapshot(second);
    result.write = write.snapshot(second);
    result.flush = flush.snapshot(second);
    return result;
}

uint64_t ServerStats::attach(const std::string& ip, unsigned port, const std::string& exportName) {
    std::lock_guard<std::mutex> guard(mutex);
    const auto id = ++mounts;
    auto& identity = sessions[id].identity;
    identity.id = id;
    identity.ip = ip;
    identity.port = port;
    identity.exportName = exportName;
    lastActivityAtMs = GetTickCount64();
    identity.attachedAtMs = identity.lastActivityAtMs = lastActivityAtMs;
    return id;
}

void ServerStats::enqueue(uint64_t id) {
    std::lock_guard<std::mutex> guard(mutex);
    sessions.at(id).traffic.enqueue();
    total.enqueue();
}

void ServerStats::dispatch(uint64_t id) {
    std::lock_guard<std::mutex> guard(mutex);
    sessions.at(id).traffic.dispatch();
    total.dispatch();
}

void ServerStats::complete(uint64_t id, uint16_t op, uint32_t bytes, uint32_t error,
                           const logging::IoDetails& details, uint64_t us) {
    std::lock_guard<std::mutex> guard(mutex);
    lastActivityAtMs = GetTickCount64();
    const auto second = lastActivityAtMs / 1000;
    auto& session = sessions.at(id);
    session.identity.lastActivityAtMs = lastActivityAtMs;
    session.traffic.complete(second, op, bytes, error, details, us);
    total.complete(second, op, bytes, error, details, us);
}

void ServerStats::report(uint64_t id, const ClientReport& report) {
    std::lock_guard<std::mutex> guard(mutex);
    lastActivityAtMs = GetTickCount64();
    auto& session = sessions.at(id);
    session.identity.lastActivityAtMs = lastActivityAtMs;
    session.client.merge(lastActivityAtMs, report);
    clients.merge(lastActivityAtMs, report);
}

ConnectionStats ServerStats::detach(uint64_t id) {
    std::lock_guard<std::mutex> guard(mutex);
    auto& session = sessions.at(id);
    lastActivityAtMs = GetTickCount64();
    const auto second = lastActivityAtMs / 1000;
    auto result = session.snapshot(second);
    auto& t = result.traffic;
    total.abandon(t.inFlight, t.queued);
    t.abandoned += t.inFlight;
    t.inFlight = t.queued = 0;
    sessions.erase(id);
    return result;
}

ConnectionStats ServerStats::Connection::snapshot(uint64_t second) const {
    auto result = identity;
    result.traffic = traffic.snapshot(second);
    result.client = client.snapshot(second);
    return result;
}

std::optional<ConnectionStats> ServerStats::snapshot(uint64_t id) const {
    std::lock_guard<std::mutex> guard(mutex);
    const auto found = sessions.find(id);
    if (found == sessions.end()) return std::nullopt;
    return found->second.snapshot(GetTickCount64() / 1000);
}

ServerStatsSnapshot ServerStats::snapshot() const {
    std::lock_guard<std::mutex> guard(mutex);
    ServerStatsSnapshot result;
    result.sampledAtMs = GetTickCount64();
    result.startedAtMs = startedAtMs;
    result.lastActivityAtMs = lastActivityAtMs;
    const auto second = result.sampledAtMs / 1000;
    result.mounts = mounts;
    result.total = total.snapshot(second);
    result.clients = clients.snapshot(second);
    result.connections.reserve(sessions.size());
    for (const auto& entry : sessions) result.connections.push_back(entry.second.snapshot(second));
    return result;
}

namespace {
constexpr logging::Module LOG{"Server.Stats"};

void writeStats(logging::Line& line, const TrafficStats& t, const ClientStats& c) {
    line >> " read_Bps=" >> t.read.bytesPerSecond >> " write_Bps=" >> t.write.bytesPerSecond
         >> " read_iops=" >> t.read.iops >> " write_iops=" >> t.write.iops >> " flush_iops=" >> t.flush.iops
         >> " read_bytes=" >> t.read.bytes >> " write_bytes=" >> t.write.bytes
         >> " reads=" >> t.read.latency.samples >> " writes=" >> t.write.latency.samples >> " flushes=" >> t.flush.latency.samples
         >> " in_flight=" >> t.inFlight >> " queued=" >> t.queued >> " peak_in_flight=" >> t.peakInFlight
         >> " peak_queued=" >> t.peakQueued >> " errors=" >> t.errors >> " abandoned=" >> t.abandoned
         >> " read_p95_us_10s=" >> t.read.recentLatency.p95Us >> " write_p95_us_10s=" >> t.write.recentLatency.p95Us
         >> " flush_p95_us_10s=" >> t.flush.recentLatency.p95Us >> " cache_hit_bytes=" >> t.sources.cacheHitBytes
         >> " client_reports=" >> c.reports;
    if (c.reports)
        line >> " client_read_bytes=" >> c.read.bytes >> " client_write_bytes=" >> c.write.bytes
             >> " client_local_read_bytes=" >> c.localReadBytes >> " client_local_write_bytes=" >> c.localWriteBytes
             >> " client_read_p95_us=" >> c.read.latency.p95Us >> " client_write_p95_us=" >> c.write.latency.p95Us
             >> " client_flush_p95_us=" >> c.flush.latency.p95Us >> " client_errors=" >> c.errors;
}
}

void logConnectionStats(const ConnectionStats& conn, bool final) {
    auto line = LOG >> "scope=connection";
    line >> " id=" >> conn.id >> " ip=" >> conn.ip >> " peer_port=" >> conn.port
         >> " export=" >> conn.exportName >> " final=" >> final;
    writeStats(line, conn.traffic, conn.client);
}

void logServerStats(const ServerStatsSnapshot& snapshot) {
    {
        auto line = LOG >> "scope=server";
        line >> " online=" >> snapshot.connections.size() >> " mounts=" >> snapshot.mounts;
        writeStats(line, snapshot.total, snapshot.clients);
    }
    for (const auto& conn : snapshot.connections) {
        if (conn.traffic.inFlight || snapshot.sampledAtMs - conn.lastActivityAtMs < 2000)
            logConnectionStats(conn, false);
    }
}
