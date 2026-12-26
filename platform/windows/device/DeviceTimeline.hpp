// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.3b: device time axis for AOO process() time tags.
//
// The device callback publishes (frames consumed so far, callback entry time)
// on the monotonic clock; a non-RT reader (the AOO decode/producer thread)
// fits the device's real rate against that clock and turns a frame position
// into a time tag. Nothing here assumes the nominal rate is the real one; the
// nominal rate is only the starting guess until enough span has been seen.
//
// Threads
//  - DeviceTimeline::publish: the device callback, single writer. Lock-free,
//    allocation-free, no waits: a sequence counter and release/acquire
//    atomics (no standalone fences).
//  - DeviceTimeline::begin: the owner, callbacks quiescent (open, restart,
//    format change). Every device generation starts a new axis.
//  - DeviceTimeline::read and DeviceClock: any one non-RT reader thread.

#include <atomic>
#include <cmath>
#include <cstdint>

namespace jamroom::audio::windows_lab {

class DeviceTimeline {
public:
    struct Point {
        std::uint64_t generation{}, frames{}, us{}, count{};
        double nominal{};
    };

    // Owner, callbacks quiescent. Generation must increase.
    void begin(std::uint64_t generation, double nominalRate) noexcept {
        write(generation, 0, 0, 0, nominalRate);
    }

    // Device callback (RT): frames handed to the device in this generation
    // before this callback, and this callback's entry time (the same
    // boundary: the start of this callback).
    void publish(std::uint64_t frames, std::uint64_t us) noexcept {
        write(generation_.load(std::memory_order_relaxed), frames, us,
              count_.load(std::memory_order_relaxed) + 1, nominal_.load(std::memory_order_relaxed));
    }

    // Writer thread: what it published last.
    std::uint64_t generation() const noexcept { return generation_.load(std::memory_order_relaxed); }
    std::uint64_t count() const noexcept { return count_.load(std::memory_order_relaxed); }

    // Reader: the latest consistent point; false if none yet or the writer
    // kept it busy for every retry.
    bool read(Point& p) const noexcept {
        for (int attempt = 0; attempt < 64; ++attempt) {
            const auto s1 = seq_.load(std::memory_order_acquire);
            if (s1 & 1) continue;
            // Acquire loads (no fences, so TSan models it too): seeing any
            // value of a newer write makes its odd sequence visible below.
            p.generation = generation_.load(std::memory_order_acquire);
            p.frames = frames_.load(std::memory_order_acquire);
            p.us = us_.load(std::memory_order_acquire);
            p.count = count_.load(std::memory_order_acquire);
            p.nominal = nominal_.load(std::memory_order_acquire);
            if (seq_.load(std::memory_order_relaxed) == s1) return p.generation != 0;
        }
        return false;
    }

private:
    void write(std::uint64_t g, std::uint64_t f, std::uint64_t us, std::uint64_t n, double nominal) noexcept {
        const auto s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1, std::memory_order_relaxed);
        // Release stores: each is ordered after the odd sequence above.
        generation_.store(g, std::memory_order_release);
        frames_.store(f, std::memory_order_release);
        us_.store(us, std::memory_order_release);
        count_.store(n, std::memory_order_release);
        nominal_.store(nominal, std::memory_order_release);
        seq_.store(s + 2, std::memory_order_release);
    }
    std::atomic<std::uint64_t> seq_{}, generation_{}, frames_{}, us_{}, count_{};
    std::atomic<double> nominal_{};
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
};

// Reader side: weighted least squares of time against frames with
// exponential forgetting over `horizon` seconds of device frames. Callback
// wake-up jitter is averaged out of the slope. A new generation (restart,
// format change) discards everything learned before.
class DeviceClock {
public:
    static constexpr double stepUs = 10000;      // well above callback entry jitter
    static constexpr unsigned stepConfirm = 4;  // consecutive points beyond it

    explicit DeviceClock(double horizonSec = 20, double minSpanSec = 2) noexcept
        : horizon_(horizonSec), minSpan_(minSpanSec) {}

    // Feed the latest point (repeats and older points are ignored).
    void observe(const DeviceTimeline::Point& p) noexcept {
        if (!p.generation || !p.count || !(p.nominal > 0)) return;
        if (p.generation < generation_) return;  // An older axis is never reused.
        if (p.generation != generation_) reset(p);
        else if (p.count <= count_) return;
        count_ = p.count;
        const double x = double(p.frames), y = double(p.us);
        // A late callback that the device never catches up (its schedule
        // slipped: fewer frames than elapsed time) is a step in the axis,
        // not a rate. A regression would spread it over the horizon as a
        // rate error of thousands of ppm. Single outliers are skipped; a
        // step confirmed by `stepConfirm` points in a row restarts the fit,
        // keeping the last valid rate until the new fit is valid. Checked
        // also while a restarted fit is not yet valid (against that rate):
        // a second slip there would otherwise enter the new fit as a rate.
        // Not before the first valid fit: the nominal rate may be far off.
        if (w_ && (valid() || carried_) && std::fabs(y - timeUs(x)) > stepUs) {
            if (++off_ < stepConfirm) { ++skipped_; return; }
            if (valid()) carry_ = slope();
            carried_ = true;
            ++steps_;
            restart();
        }
        off_ = 0;
        if (!w_) { x0_ = x; y0_ = y; }
        const double decay = w_ ? std::exp(-(x - lastX_) / (horizon_ * nominal_)) : 0;
        lastX_ = x;
        w_ = w_ * decay + 1;
        const double dx = x - mx_;
        mx_ += dx / w_;
        const double dy = y - my_;
        my_ += dy / w_;
        cxx_ = cxx_ * decay + dx * (x - mx_);
        cxy_ = cxy_ * decay + dx * (y - my_);
        span_ = x - x0_;
    }

    std::uint64_t generation() const noexcept { return generation_; }
    // Enough device frames seen to trust the fitted rate.
    bool valid() const noexcept { return generation_ && span_ >= minSpan_ * nominal_ && cxx_ > 0; }
    // Device frames per second on the monotonic clock (nominal, or the rate
    // before an axis step, until valid).
    double rate() const noexcept { return valid() ? 1e6 / slope() : carry_ > 0 ? 1e6 / carry_ : nominal_; }
    // Monotonic microseconds at which device frame `frames` is consumed.
    double timeUs(double frames) const noexcept {
        if (!w_) return 0;
        if (!valid()) return y0_ + (frames - x0_) * carry_;
        return my_ + (frames - mx_) * slope();
    }
    // Axis steps (refits) and the outlier points skipped around them.
    std::uint64_t steps() const noexcept { return steps_; }
    std::uint64_t skipped() const noexcept { return skipped_; }

private:
    double slope() const noexcept { return cxy_ / cxx_; }
    void reset(const DeviceTimeline::Point& p) noexcept {
        generation_ = p.generation;
        nominal_ = p.nominal;
        carry_ = 1e6 / nominal_;
        count_ = 0;
        off_ = 0;
        carried_ = false;
        restart();
    }
    void restart() noexcept { w_ = mx_ = my_ = cxx_ = cxy_ = span_ = x0_ = y0_ = lastX_ = 0; }
    double horizon_, minSpan_;
    std::uint64_t generation_{}, count_{}, steps_{}, skipped_{};
    unsigned off_{};
    bool carried_{};  // carry_ holds a fitted rate (after a step), not nominal
    double nominal_{}, carry_{}, w_{}, mx_{}, my_{}, cxx_{}, cxy_{}, span_{}, x0_{}, y0_{}, lastX_{};
};

// Producer side: one AOO time tag per produced block, from the block's frame
// position on the device axis, never from "now". Blocks produced together
// in one burst get tags one block period apart. Tags never go backwards.
class BlockTags {
public:
    // `lead`: frames the producer runs ahead of the device (constant in a
    // demand-driven producer); it only shifts every tag by the same amount.
    double next(const DeviceClock& clock, std::uint64_t blockFrames, double leadFrames) noexcept {
        // A new generation is a new axis: no floor carries over from the old
        // one (AOO's DLL is reset with it).
        if (clock.generation() != generation_) { generation_ = clock.generation(); produced_ = 0; last_ = 0; shift_ = 0; }
        const double frame = double(produced_) - leadFrames;
        produced_ += blockFrames;
        double us = clock.timeUs(frame) - shift_;
        // An axis step (the device schedule slipped) is absorbed: AOO's DLL
        // estimates a rate from tag spacing, and a 20 ms jump in one tag
        // would read as a large rate change for tens of seconds. The slipped
        // time shows up as AOO buffer occupancy instead.
        if (clock.steps() != steps_) {
            steps_ = clock.steps();
            if (last_) {
                const double expect = last_ + double(blockFrames) * 1e6 / clock.rate();
                shift_ += us - expect;
                us = expect;
            }
        }
        const double floor = last_ + 0.5 * double(blockFrames) * 1e6 / clock.rate();
        if (last_ && us < floor) { us = floor; ++clamped_; }
        last_ = us;
        return us;
    }
    std::uint64_t clamped() const noexcept { return clamped_; }
    double shiftUs() const noexcept { return shift_; }

private:
    std::uint64_t generation_{}, produced_{}, clamped_{}, steps_{};
    double last_{}, shift_{};
};

} // namespace jamroom::audio::windows_lab
