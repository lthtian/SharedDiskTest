#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>

using IoClock = std::chrono::steady_clock;

inline uint64_t elapsedUs(IoClock::time_point start) {
    return std::chrono::duration_cast<std::chrono::microseconds>(IoClock::now() - start).count();
}

struct LatencySnapshot {
    uint64_t samples = 0;
    uint64_t p50Us = 0, p95Us = 0, maxUs = 0;
};

// 固定内存的直方图。分位数返回所在桶的上界，最大值精确到微秒。
class LatencyHistogram {
public:
    using Counts = std::array<uint64_t, 22>;
    const Counts& bins() const { return counts; }
    uint64_t count() const { return samples; }
    uint64_t maxUs() const { return maximum; }

    // 还原一次上报，限制单批样本数并核对最大值所属的桶。
    bool restore(const Counts& bins, uint64_t maxUs) {
        uint64_t sum = 0;
        size_t last = 0;
        for (size_t i = 0; i < bins.size(); ++i) {
            if (bins[i] > UINT32_MAX - sum) return false;
            sum += bins[i];
            if (bins[i]) last = i;
        }
        const auto bucket = std::lower_bound(limits.begin(), limits.end(), maxUs) - limits.begin();
        if (sum ? static_cast<size_t>(bucket) != last : maxUs != 0) return false;
        counts = bins;
        samples = sum;
        maximum = maxUs;
        return true;
    }
    void record(uint64_t us) {
        const auto bucket = std::lower_bound(limits.begin(), limits.end(), us);
        ++counts[bucket - limits.begin()];
        ++samples;
        maximum = (std::max)(maximum, us);
    }

    void add(const LatencyHistogram& other) {
        for (size_t i = 0; i < counts.size(); ++i) counts[i] += other.counts[i];
        samples += other.samples;
        maximum = (std::max)(maximum, other.maximum);
    }

    LatencySnapshot snapshot() const {
        if (!samples) return {};
        return {samples, percentile(samples - samples / 2), percentile(samples - samples / 20), maximum};
    }

private:
    uint64_t percentile(uint64_t rank) const {
        for (size_t i = 0; i < limits.size(); ++i) {
            if (rank <= counts[i]) return (std::min)(limits[i], maximum);
            rank -= counts[i];
        }
        return maximum;
    }

    static constexpr std::array<uint64_t, 21> limits = {
        1, 5, 10, 25, 50, 100, 250, 500, 1000, 2000, 4000, 8000, 16000, 32000,
        64000, 125000, 250000, 500000, 1000000, 5000000, 30000000
    };
    static_assert(std::tuple_size<Counts>::value == limits.size() + 1);
    Counts counts{};                                 // 每档样本数，末档为溢出桶。
    uint64_t samples = 0;                            // 观测到的成功请求数。
    uint64_t maximum = 0;                            // 最慢请求耗时。
};
