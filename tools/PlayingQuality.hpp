// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// BL-025 (docs/QUALITY_BL025.md, ACCEPTANCE.md 4a): how a session was to play
// in, in the same numbers for the bench tools and for a session between two
// computers. Report only: no verdict depends on it and nothing in the engine
// changes. There are no limits here for what is good; those need listening.
#include "P2Engine.hpp"
#ifdef _WIN32
#include "WinTimer.hpp"
#else
#include <sys/resource.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace jamroom::audio::p2::playing {

inline constexpr double unknown = std::numeric_limits<double>::quiet_NaN();

// What one participant's stream gave the output, counted by the device thread.
// In every callback original + zeroed + gap is the callback's length.
struct Frames {
    U original{}, zeroed{}, gap{};   // the sender's sound; lost blocks; interruptions
    U filled{}, silent{};            // of zeroed and gap, in an open output: concealed / nothing
    U lostBlocks{};
};
inline Frames framesOf(const PeerStats& p) {
    Frames f;
    f.original = p.framesPlayed; f.zeroed = p.framesZeroed; f.gap = p.framesMissing + p.framesHeld;
    f.filled = p.framesConcealed; f.silent = p.framesSilent; f.lostBlocks = p.aooLost;
    return f;
}

// Owner thread, one listener and one participant: call step() all the time (it
// is as exact as the calls are frequent: what happens between two calls counts
// for the state of the output at the first). It begins when the participant is
// first heard. `due`: false while the silence is on purpose (Stop, the peer's
// end, nobody there). A locked output that is due counts: the listener wants
// to hear and does not.
class Listening {
public:
    void step(double seconds, bool due, bool open, const Frames& now) {
        const bool back = now.original < was_.original || now.zeroed < was_.zeroed || now.gap < was_.gap || now.filled < was_.filled ||
                          now.silent < was_.silent || now.lostBlocks < was_.lostBlocks;  // another stream in the slot
        const Frames d = back ? Frames{} : Frames{now.original - was_.original, now.zeroed - was_.zeroed, now.gap - was_.gap, now.filled - was_.filled,
                                                  now.silent - was_.silent, now.lostBlocks - was_.lostBlocks};
        was_ = now;
        const bool open0 = std::exchange(open_, open), due0 = std::exchange(due_, due);
        if (!due0) { clean_ = 0; return; }
        if (open0) {
            begun_ |= d.original > 0;
            if (!begun_) return;
            sum_.original += d.original; sum_.zeroed += d.zeroed; sum_.gap += d.gap;
            sum_.filled += d.filled; sum_.silent += d.silent; sum_.lostBlocks += d.lostBlocks;
            openS_ += seconds;
        } else if (begun_) {
            lockedS_ += seconds;
        }
        clean_ = begun_ && open0 && !d.zeroed && !d.gap ? clean_ + seconds : 0;
        cleanest_ = std::max(cleanest_, clean_);
    }
    const Frames& frames() const { return sum_; }  // while the output was open
    double openSeconds() const { return openS_; }
    double lockedSeconds() const { return lockedS_; }
    double cleanSeconds() const { return cleanest_; }  // the longest time with nothing missing
    double seconds() const { return openS_ + lockedS_; }
    // Of the time the listener wanted to hear the participant, how much was the sender's own sound.
    double originalPct(double rate) const {
        const double all = double(sum_.original + sum_.zeroed + sum_.gap) + lockedS_ * rate;
        return all > 0 ? 100 * double(sum_.original) / all : unknown;
    }

private:
    Frames was_{}, sum_{};
    bool open_{}, due_{}, begun_{};
    double openS_{}, lockedS_{}, clean_{}, cleanest_{};
};

// Ticks of the finished output, whatever caused them: a sound that breaks off
// into silence at once, or begins at once out of it, instead of fading. One
// writer (push). A break is the last `edge` samples before, or the first after,
// at least `run` exact zeros being above half the RMS of the 10 ms beside them.
// What it cannot tell: one of several participants breaking off while others
// sound, a step without silence, how much it disturbs.
class TickMeter {
public:
    static constexpr unsigned run = 32, edge = 8, beside = 480;
    static constexpr float quiet = 1e-4f;  // RMS -80 dBFS: not heard either way
    void watch(bool on) noexcept { on_.store(on, std::memory_order_relaxed); }  // any thread
    void push(const float* l, const float* r, std::size_t n) noexcept {
        const bool on = on_.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < n; ++i) {
            const float a = std::fabs(l[i]), b = std::fabs(r[i]), x = std::max(a, b);
            if (!(x > 0)) {  // a NaN too: the session lets none through
                if (++zeros_ < run) continue;
                if (zeros_ == run) {
                    settleStart(on);
                    if (sound_ && on && hard(last())) add(cuts_);
                    sound_ = 0;
                    energy_ = 0;
                }
                if (on) add(silent_, zeros_ == run ? run : 1);
                continue;
            }
            if (zeros_ >= run) starting_ = sounded_;  // sounded_: something was heard before
            else for (; zeros_ && sound_; --zeros_) keep(0);  // a few zeros within the sound
            zeros_ = 0;
            sounded_ = true;
            keep(x);
            if (starting_ && sound_ == beside) settleStart(on);
        }
    }
    U cuts() const noexcept { return cuts_.load(std::memory_order_relaxed); }
    U starts() const noexcept { return starts_.load(std::memory_order_relaxed); }
    U silentFrames() const noexcept { return silent_.load(std::memory_order_relaxed); }

private:
    static void add(std::atomic<U>& a, U n = 1) noexcept { a.store(a.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
    void keep(float x) noexcept {
        float& at = ring_[at_];
        if (sound_ >= beside) energy_ -= double(at) * at;
        energy_ += double(x) * x;
        at = x;
        at_ = (at_ + 1) % beside;
        if (sound_ < edge) first_ = sound_ ? std::max(first_, x) : x;
        ++sound_;
    }
    float last() const noexcept {
        float p = 0;
        for (unsigned k = 1; k <= std::min<U>(edge, sound_); ++k) p = std::max(p, ring_[(at_ + beside - k) % beside]);
        return p;
    }
    bool hard(float peak) const noexcept {
        const double rms = std::sqrt(std::max(0.0, energy_) / double(std::min<U>(sound_, beside)));
        return rms > quiet && peak > 0.5 * rms;
    }
    void settleStart(bool on) noexcept {
        if (starting_ && sound_ && on && hard(first_)) add(starts_);
        starting_ = false;
    }
    std::atomic<bool> on_{true};
    std::atomic<U> cuts_{}, starts_{}, silent_{};
    std::array<float, beside> ring_{};
    unsigned at_{};
    U sound_{}, zeros_{run};
    double energy_{};
    float first_{};
    bool starting_{}, sounded_{};
};

// Reads what the session hands to the driver, after every gate, on the driver
// thread. It changes nothing: no allocation, lock, wait or I/O.
class MeteredDevice final : public DeviceBackend, public DeviceSink {
public:
    explicit MeteredDevice(DeviceBackend& device) : device_(device) {}
    TickMeter& meter() noexcept { return meter_; }
    std::vector<std::string> outputs() override { return device_.outputs(); }
    std::vector<std::string> inputs() override { return device_.inputs(); }
    bool open(const DeviceRequest& r, Negotiated& a) override { return device_.open(r, a); }
    bool start(DeviceSink& s) override { sink_ = &s; return device_.start(*this); }
    void stop() override { device_.stop(); }
    void close() override { device_.close(); }
    void started(double rate, int buffer) noexcept override { sink_->started(rate, buffer); }
    void fault(DeviceFault f) noexcept override { sink_->fault(f); }
    void capture(const float* const* ins, int channels, int frames) noexcept override { sink_->capture(ins, channels, frames); }
    void entryTime(std::uint64_t us) noexcept override { sink_->entryTime(us); }
    void render(float* const* outs, int channels, int frames) noexcept override {
        sink_->render(outs, channels, frames);
        if (outs && channels >= 2 && frames > 0 && outs[0] && outs[1]) meter_.push(outs[0], outs[1], std::size_t(frames));
    }

private:
    DeviceBackend& device_;
    DeviceSink* sink_{};  // set before the driver thread starts
    TickMeter meter_;
};

inline double cpuSeconds() {  // of this whole program
#ifdef _WIN32
    return wintimer::processCpuSeconds();
#else
    rusage u{};
    getrusage(RUSAGE_SELF, &u);
    return double(u.ru_utime.tv_sec + u.ru_stime.tv_sec) + double(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
#endif
}

// Interruptions of one participant's stream while the output was open (Outage).
struct Breaks {
    std::vector<double> backMs;  // how long the sound was away until it came back by itself
    U lasting{};                 // ended in a locked output: silent until an explicit Recover
    void add(const Outage& o, double toMs) {
        if (!o.heard) return;
        if (o.recovered()) backMs.push_back(double(o.frames) * toMs);
        lasting += o.lasting();
    }
};

inline std::string number(double v, int digits = 1) {
    if (!std::isfinite(v)) return "unknown";  // not measured is not 0
    char b[48];
    std::snprintf(b, sizeof b, "%.*f", digits, v);
    return b;
}
inline std::string soundText(const Listening& l, Breaks b, double rate) {
    const auto& f = l.frames();
    const double ms = 1000 / rate, minutes = l.seconds() / 60, away = double(f.zeroed + f.gap);
    std::sort(b.backMs.begin(), b.backMs.end());
    const bool any = !b.backMs.empty();
    const U times = b.backMs.size() + b.lasting;
    char t[768];
    std::snprintf(t, sizeof t,
                  "listened_s=%.1f original_pct=%s lost_blocks=%llu lost_ms=%.1f gap_ms=%.1f locked_ms=%.0f filled_ms=%.1f filled_pct=%s silent_ms=%.1f interruptions=%llu interruptions_per_min=%s "
                  "back_ms_p50=%s back_ms_max=%s lasting_silences=%llu longest_clean_s=%.1f",
                  l.seconds(), number(l.originalPct(rate), 3).c_str(), (unsigned long long)f.lostBlocks, double(f.zeroed) * ms, double(f.gap) * ms, l.lockedSeconds() * 1000, double(f.filled) * ms,
                  number(away > 0 ? 100 * double(f.filled) / away : unknown).c_str(), double(f.silent) * ms, (unsigned long long)times, number(minutes > 0 ? double(times) / minutes : unknown, 2).c_str(),
                  number(any ? b.backMs[b.backMs.size() / 2] : unknown).c_str(), number(any ? b.backMs.back() : unknown).c_str(), (unsigned long long)b.lasting, l.cleanSeconds());
    return t;
}
inline std::string ticksText(const TickMeter& m, double rate) {
    char t[160];
    std::snprintf(t, sizeof t, "ticks_cut=%llu ticks_start=%llu output_silent_ms=%.1f", (unsigned long long)m.cuts(), (unsigned long long)m.starts(), double(m.silentFrames()) * 1000 / rate);
    return t;
}

// BL-049: how long the mix was above the output ceiling, and how long the limiter had it turned down.
inline std::string loudText(const DeviceSession& s, double rate) {
    char t[96];
    std::snprintf(t, sizeof t, "over_ceiling_ms=%.1f turned_down_ms=%.1f", double(s.overFrames()) * 1000 / rate, double(s.reducedFrames()) * 1000 / rate);
    return t;
}

}  // namespace jamroom::audio::p2::playing
