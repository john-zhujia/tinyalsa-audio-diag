#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <vector>

namespace audio_svc {

inline int64_t monotonic_now_us() noexcept {
    struct timespec ts {};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000LL + static_cast<int64_t>(ts.tv_nsec) / 1000LL;
}

inline int64_t monotonic_now_ms() noexcept {
    return monotonic_now_us() / 1000LL;
}

inline int64_t read_vm_rss_kb() noexcept {
    std::FILE *fp = std::fopen("/proc/self/status", "r");
    if (!fp) return -1;
    char line[256];
    int64_t rss = -1;
    while (std::fgets(line, sizeof(line), fp) != nullptr) {
        long long v = 0;
        if (std::sscanf(line, "VmRSS: %lld kB", &v) == 1) {
            rss = static_cast<int64_t>(v);
            break;
        }
    }
    std::fclose(fp);
    return rss;
}

struct LatencySummary {
    uint64_t count = 0;
    double avg_us = 0.0;
    double p50_us = 0.0;
    double p95_us = 0.0;
    double p99_us = 0.0;
    double max_us = 0.0;
};

/**
 * Bounded-memory ring sample accumulator for microsecond pipeline latency & jitter profiling.
 * Thread-safe snapshot support so IPC control plane can query live P50/P95/P99 safely.
 */
class LatencySeries {
public:
    explicit LatencySeries(size_t max_samples = 8192)
        : cap_(max_samples > 0 ? max_samples : 1) {
        samples_.reserve(std::min<size_t>(cap_, 1024));
    }

    void record(int64_t val_us) {
        if (val_us < 0) val_us = 0;
        std::lock_guard<std::mutex> lk(mu_);
        ++total_count_;
        sum_us_ += static_cast<double>(val_us);
        if (static_cast<double>(val_us) > max_us_) {
            max_us_ = static_cast<double>(val_us);
        }
        if (samples_.size() < cap_) {
            samples_.push_back(val_us);
        } else {
            samples_[write_idx_] = val_us;
            write_idx_ = (write_idx_ + 1) % cap_;
        }
    }

    LatencySummary summarize() const {
        std::vector<int64_t> copy;
        // Pre-reserve outside mu_ so zero heap allocation occurs under the real-time capture lock
        copy.reserve(cap_);
        uint64_t cnt = 0;
        double sum = 0.0;
        double mx = 0.0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            copy.assign(samples_.begin(), samples_.end());
            cnt = total_count_;
            sum = sum_us_;
            mx = max_us_;
        }
        LatencySummary s;
        s.count = cnt;
        if (cnt == 0 || copy.empty()) return s;

        std::sort(copy.begin(), copy.end());
        auto pct = [&copy](double p) -> double {
            double idx = (p / 100.0) * static_cast<double>(copy.size() - 1);
            size_t lo = static_cast<size_t>(std::floor(idx));
            size_t hi = static_cast<size_t>(std::ceil(idx));
            if (lo == hi) return static_cast<double>(copy[lo]);
            double f = idx - static_cast<double>(lo);
            return static_cast<double>(copy[lo]) * (1.0 - f) + static_cast<double>(copy[hi]) * f;
        };

        s.avg_us = sum / static_cast<double>(cnt);
        s.p50_us = pct(50.0);
        s.p95_us = pct(95.0);
        s.p99_us = pct(99.0);
        s.max_us = mx;
        return s;
    }

private:
    size_t cap_;
    mutable std::mutex mu_;
    std::vector<int64_t> samples_;
    size_t write_idx_ = 0;
    uint64_t total_count_ = 0;
    double sum_us_ = 0.0;
    double max_us_ = 0.0;
};

struct PipelineProfiler {
    LatencySeries capture_jitter_us; // |actual_period_dt - nominal_period_us|
    LatencySeries queue_wait_us;     // pop_ts - capture_ts
    LatencySeries sink_exec_us;      // consumer I/O sink (WAV/UDP) processing time
    LatencySeries io_e2e_us;         // sink_done_ts - capture_ts (excluding optional KWS)
    LatencySeries e2e_us;            // full consumer done_ts - capture_ts (including optional KWS)
};

} // namespace audio_svc
