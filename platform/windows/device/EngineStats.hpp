// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.4a research engine: lock-free, fixed-memory statistics that the
// device callback and the producer thread write and the owner thread reads.
// Portable C++17. add() is a few relaxed atomic operations: no allocation,
// lock, wait, I/O or logging, so it may run in the real-time callback.
//
// Histogram: values (microseconds, frames, ...) in log-spaced bins: 0..7
// exact, then 8 bins per octave up to 2^35. A percentile is reported as the
// upper edge of its bin, capped at the exact maximum: at most 12.5 % above
// the true value, never below it. Readers see a snapshot that may be one
// add() behind (relaxed); counts are exact once writers have stopped.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace jamroom::audio::windows_lab {

class Histogram {
public:
    static constexpr int bins = 8 + 32 * 8;

    void add(std::uint64_t v) noexcept {
        bins_[std::size_t(index(v))].fetch_add(1, std::memory_order_relaxed);
        count_.fetch_add(1, std::memory_order_relaxed);
        sum_.fetch_add(v, std::memory_order_relaxed);
        // Bounded (audit remediation): a failed exchange means another writer
        // stored a new maximum (or failed spuriously); after 8 tries the value
        // is not recorded as the maximum and counted, never an unbounded spin.
        auto m = max_.load(std::memory_order_relaxed);
        int tries = 0;
        while (v > m && !max_.compare_exchange_weak(m, v, std::memory_order_relaxed))
            if (++tries == 8) { maxLost_.fetch_add(1, std::memory_order_relaxed); break; }
    }
    void reset() noexcept {
        for (auto& b : bins_) b.store(0, std::memory_order_relaxed);
        count_.store(0, std::memory_order_relaxed);
        sum_.store(0, std::memory_order_relaxed);
        max_.store(0, std::memory_order_relaxed);
        maxLost_.store(0, std::memory_order_relaxed);
    }

    struct Summary {
        std::uint64_t n{};
        double mean{}, p50{}, p95{}, p99{}, max{};
    };
    Summary summary() const noexcept {
        Summary s;
        std::array<std::uint64_t, bins> c{};
        std::uint64_t n = 0;
        for (int i = 0; i < bins; ++i) n += c[std::size_t(i)] = bins_[std::size_t(i)].load(std::memory_order_relaxed);
        s.n = n;
        if (!n) return s;
        const auto mx = max_.load(std::memory_order_relaxed);
        s.mean = double(sum_.load(std::memory_order_relaxed)) / double(n);
        s.max = double(mx);
        const auto at = [&](double q) {
            // The smallest bin whose cumulative count reaches q of all values.
            const auto want = std::uint64_t(q * double(n) + 0.999999);
            std::uint64_t acc = 0;
            for (int i = 0; i < bins; ++i) {
                acc += c[std::size_t(i)];
                if (acc >= want && acc) {
                    const auto hi = upper(i);
                    return double(hi < mx ? hi : mx);
                }
            }
            return double(mx);
        };
        s.p50 = at(0.50);
        s.p95 = at(0.95);
        s.p99 = at(0.99);
        return s;
    }
    std::uint64_t count() const noexcept { return count_.load(std::memory_order_relaxed); }
    std::uint64_t max() const noexcept { return max_.load(std::memory_order_relaxed); }
    std::uint64_t maxLost() const noexcept { return maxLost_.load(std::memory_order_relaxed); }

    static int index(std::uint64_t v) noexcept {
        if (v < 8) return int(v);
        int o = 3;
        while (o < 34 && (v >> (o + 1)) != 0) ++o;  // floor(log2 v), capped
        if ((v >> (o + 1)) != 0) return bins - 1;     // beyond 2^35: last bin
        const int sub = int((v >> (o - 3)) & 7u);
        return 8 + (o - 3) * 8 + sub;
    }
    static std::uint64_t upper(int i) noexcept {
        if (i < 8) return std::uint64_t(i);
        const int o = 3 + (i - 8) / 8, sub = (i - 8) % 8;
        const std::uint64_t lo = std::uint64_t(8 + sub) << (o - 3);
        return lo + (std::uint64_t(1) << (o - 3)) - 1;
    }

private:
    std::array<std::atomic<std::uint64_t>, bins> bins_{};
    std::atomic<std::uint64_t> count_{}, sum_{}, max_{}, maxLost_{};
};

// Producer-side probe (DriftProducer and the engine producer write it on the
// producer thread; the owner reads it). All members lock-free.
struct ProducerProbe {
    static constexpr unsigned actions = 7;  // drift::actionCount
    Histogram wakeLateUs;      // a budget wake after its allowance was due: lateness
    Histogram produceGapUs;    // time between two produced blocks (the producer's stalls)
    Histogram aooFillFrames[2];  // AOO sink queue (decoded frames) after each block
    Histogram feedLeadFrames[2];  // PcmFeed frames ahead of the device after each push
    std::atomic<std::uint64_t> action[2][actions]{};  // drift::Action per source
    std::atomic<std::uint64_t> aooUnderruns[2]{}, aooPackets[2]{}, aooResets[2]{}, aooCapacity[2]{};
    std::atomic<std::uint64_t> blocks{}, overflow{}, stale{}, beginFailed{};
};

}  // namespace jamroom::audio::windows_lab
