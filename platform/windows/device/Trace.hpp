// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.4c end-to-end latency lab: fixed-memory trace logs.
//
// Every log has one writer thread and is read after that writer stopped (or
// up to count(), whose records are complete). add() allocates nothing, takes
// no lock and never waits: a full log counts the lost records. Times are
// std::chrono::steady_clock nanoseconds (CLOCK_MONOTONIC on Linux: one time
// base for every process on the same host; different computers need a clock
// offset estimate, see docs/ARCHITECTURE.md).
//
// Off unless the lab asks for it (EngineConfig::trace): then the engine
// allocates the logs before the device starts and writes them to files after
// shutdown. Nothing here runs in product builds.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace jamroom::audio::windows_lab::trace {

inline std::uint64_t nowNs() noexcept {
    return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Measurement points, in pipeline order. a/b per stage:
enum Stage : int {
    capture = 0,   // device input callback entry: a device input frame, b frames      (driver thread)
    ring = 1,      // input ring written:           a ring frame, b frames             (driver thread)
    pull = 2,      // send block pulled:            a ring frame, b 1 sent / 0 zeros    (producer)
    enqueue = 3,   // AOO source queue written:     a ring frame, b 0                  (producer, in processBlock)
    encodeStart = 4,  // real encode begins:        a ring frame, b AOO sequence       (AOO send thread)
    encodeEnd = 5,    // real encode done:          a ring frame, b sequence           (AOO send thread)
    sent = 6,      // all frames handed to sendto:  a ring frame, b sequence           (AOO send thread)
    received = 7,  // UDP packet in the AOO sink:   a sequence, b frame number         (network receive thread)
    decoded = 8,   // block decoded into the sink:  a sequence, b 0                    (network receive thread)
    produced = 9,  // slot plane after processBlock: a producer block, b PCM offset    (producer)
    pushed = 10,   // block in the PcmFeed:         a producer block, b feed sequence  (producer)
    core = 11,     // core mix done for a callback: a stamp number, b frames           (driver thread)
    handoff = 12,  // output handed to the device:  a output frame, b PCM offset       (driver thread)
    stages = 13
};
inline const char* stageName(int s) {
    static const char* n[stages]{"capture", "ring", "pull", "enqueue", "encode_start", "encode_end", "sent",
                                 "received", "decoded", "produced", "pushed", "core", "handoff"};
    return s >= 0 && s < stages ? n[s] : "?";
}

struct Rec {
    std::uint64_t t, a, b;
};

class Log {
public:
    void reserve(std::size_t n) { v_.assign(n, Rec{}); }
    void add(std::uint64_t t, std::uint64_t a, std::uint64_t b) noexcept {
        const auto i = n_.load(std::memory_order_relaxed);
        if (i >= v_.size()) { lost_.fetch_add(1, std::memory_order_relaxed); return; }
        v_[i] = Rec{t, a, b};
        n_.store(i + 1, std::memory_order_release);
    }
    std::size_t count() const noexcept { return n_.load(std::memory_order_acquire); }
    std::uint64_t lost() const noexcept { return lost_.load(std::memory_order_relaxed); }
    const Rec& operator[](std::size_t i) const noexcept { return v_[i]; }

private:
    std::vector<Rec> v_;
    std::atomic<std::size_t> n_{0};
    std::atomic<std::uint64_t> lost_{0};
};

// Mono PCM appended block by block (one writer). add() returns the offset of
// the block or ~0 when full.
class Pcm {
public:
    void reserve(std::size_t frames) { v_.assign(frames, 0.f); }
    std::uint64_t add(const float* x, std::size_t n, float scale = 1.f, const float* y = nullptr) noexcept {
        const auto i = n_.load(std::memory_order_relaxed);
        if (!x || i + n > v_.size()) return ~std::uint64_t(0);
        for (std::size_t k = 0; k < n; ++k) v_[i + k] = scale * (x[k] + (y ? y[k] : 0.f));
        n_.store(i + n, std::memory_order_release);
        return i;
    }
    std::size_t count() const noexcept { return n_.load(std::memory_order_acquire); }
    const float* data() const noexcept { return v_.data(); }

private:
    std::vector<float> v_;
    std::atomic<std::size_t> n_{0};
};

struct Trace {
    Log log[stages];
    Pcm produced;  // the traced slot's plane after processBlock (receiver)
    Pcm output;    // the device output (L+R)/2 as handed over (receiver)
    void reserve(double seconds, std::size_t block) {
        const std::size_t frames = std::size_t(seconds * 48000.0) + 48000;
        const std::size_t blocks = frames / (block ? block : 64) + 1024;
        for (int s = 0; s < stages; ++s) log[s].reserve(s == received ? blocks * 4 : blocks * 2);
        produced.reserve(frames);
        output.reserve(frames);
    }
    // After every writer stopped: <prefix>.<stage>.csv and <prefix>.{produced,output}.f32
    bool write(const std::string& prefix) const {
        bool ok = true;
        for (int s = 0; s < stages; ++s) {
            std::FILE* f = std::fopen((prefix + "." + stageName(s) + ".csv").c_str(), "w");
            if (!f) { ok = false; continue; }
            std::fprintf(f, "t_ns,a,b\n");
            for (std::size_t i = 0, n = log[s].count(); i < n; ++i)
                std::fprintf(f, "%llu,%llu,%llu\n", (unsigned long long)log[s][i].t, (unsigned long long)log[s][i].a,
                             (unsigned long long)log[s][i].b);
            std::fclose(f);
        }
        const auto raw = [&](const char* what, const Pcm& p) {
            std::FILE* f = std::fopen((prefix + "." + what + ".f32").c_str(), "wb");
            if (!f) { ok = false; return; }
            if (p.count()) std::fwrite(p.data(), sizeof(float), p.count(), f);
            std::fclose(f);
        };
        raw("produced", produced);
        raw("output", output);
        return ok;
    }
    std::uint64_t lost() const {
        std::uint64_t n = 0;
        for (const auto& l : log) n += l.lost();
        return n;
    }
};

// The identification input (vin=ident:<seed>): band-limited pseudo-random
// noise, a pure function of (seed, frame index), never periodic within a run.
// (The original offline analyser computed the same sequence.)
inline std::uint64_t splitmix(std::uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}
inline float identUnit(std::uint64_t seed, std::uint64_t f) noexcept {
    return float(double(splitmix(seed * 0x100000001B3ull + f) >> 11) * (2.0 / 9007199254740992.0) - 1.0);
}
inline float ident(std::uint64_t seed, std::uint64_t f, float amp) noexcept {
    return amp * 0.5f * (identUnit(seed, f) + (f ? identUnit(seed, f - 1) : 0.f));
}

}  // namespace jamroom::audio::windows_lab::trace
