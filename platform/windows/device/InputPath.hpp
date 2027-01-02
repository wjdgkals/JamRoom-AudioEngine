// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.4b research engine: the instrument input from the device callback
// to the SonoBus/AOO send path. Portable C++17, tested on Linux.
//
//   device callback (driver thread)
//     capture(): pick the opened channels, input gain, input mute, meters,
//     clip counts -> single-producer ring (frames of 1 or 2 planes);
//     the local monitor copy of this callback (off by default).
//   producer thread (the thread that runs SonoBus processBlock)
//     pull(): one network block from the ring for SonoBus's send buffer;
//     zeros when send is not enabled, the owner's lease has lapsed, the
//     device generation is new and not primed, or the ring ran short.
//   owner thread
//     configure, gain, mute, monitor, enable/disable send, lease, reset.
//
// The ring has fixed memory (constructor). capture() and pull() allocate
// nothing, take no lock and never wait; statistics are relaxed atomics.
// Send starts disabled on every device generation: opening an input never
// sends it. Only the operator's explicit enable() opens the send, and it
// closes again by itself (latched until the next enable) on Emergency Stop,
// a device fault, a new device generation or a lapsed owner lease.
//
// Nothing received ever enters this path: the ring is written only by the
// device's capture, so participants' PCM and the personal mix cannot be
// sent back (no feedback path through the engine).

#include "DeviceSession.hpp"
#include "EngineStats.hpp"
#include "Trace.hpp"

#include <jamroom/audio_core.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace jamroom::audio::windows_lab {

// Goertzel energy at four test tones, each a whole number of cycles in a
// 128- or 256-frame block (375, 750, 1125, 1500 Hz at 48 kHz), so blocks need
// no window and a tone does not leak into the others. One writer thread; the
// owner reads monotonic sums and compares snapshots.
class ToneMeter {
public:
    static constexpr int tones = 4;
    static constexpr double hz(int k) noexcept { return 375.0 * double(k + 1); }

    void add(const float* x, std::size_t n) noexcept {
        if (!x || !n) return;
        double total = 0;
        for (std::size_t i = 0; i < n; ++i) total += double(x[i]) * double(x[i]);
        // Mean power times 2: a sine of amplitude a reads a^2.
        bump(total_, 2.0 * total / double(n));
        for (int k = 0; k < tones; ++k) {
            const double w = 2.0 * 3.14159265358979323846 * hz(k) / 48000.0, c = 2.0 * std::cos(w);
            double s1 = 0, s2 = 0;
            for (std::size_t i = 0; i < n; ++i) {
                const double s0 = double(x[i]) + c * s1 - s2;
                s2 = s1;
                s1 = s0;
            }
            const double re = s1 - s2 * std::cos(w), im = s2 * std::sin(w);
            // |X|^2 / (n/2)^2: a sine of amplitude a at the bin reads a^2.
            bump(energy_[k], (re * re + im * im) * 4.0 / (double(n) * double(n)));
        }
        blocks_.fetch_add(1, std::memory_order_relaxed);
    }

    struct Snapshot {
        double energy[tones]{};
        double total{};
        std::uint64_t blocks{};
        Snapshot since(const Snapshot& earlier) const noexcept {
            Snapshot d;
            for (int k = 0; k < tones; ++k) d.energy[k] = energy[k] - earlier.energy[k];
            d.total = total - earlier.total;
            d.blocks = blocks - earlier.blocks;
            return d;
        }
        // Mean power per block of tone k (a sine of amplitude a: a^2).
        double power(int k) const noexcept { return blocks ? energy[k] / double(blocks) : 0.0; }
        double meanPower() const noexcept { return blocks ? total / double(blocks) : 0.0; }
        int dominant() const noexcept {
            int best = -1;
            double e = 0;
            for (int k = 0; k < tones; ++k)
                if (energy[k] > e) { e = energy[k]; best = k; }
            return best;
        }
        // Tone k relative to the block power, in dB (-200: absent).
        double relDb(int k) const noexcept {
            return total > 0 && energy[k] > 0 ? 10.0 * std::log10(energy[k] / total) : -200.0;
        }
    };
    Snapshot snapshot() const noexcept {
        Snapshot s;
        for (int k = 0; k < tones; ++k) s.energy[k] = energy_[k].load(std::memory_order_relaxed);
        s.total = total_.load(std::memory_order_relaxed);
        s.blocks = blocks_.load(std::memory_order_relaxed);
        return s;
    }
    // Tone index of a frequency in Hz; -1: not a test tone.
    static int indexOf(double f) noexcept {
        for (int k = 0; k < tones; ++k) if (std::fabs(hz(k) - f) < 1e-6) return k;
        return -1;
    }

private:
    static void bump(std::atomic<double>& a, double v) noexcept {  // single writer
        a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
    }
    std::atomic<double> energy_[tones]{};
    std::atomic<double> total_{0.0};
    std::atomic<std::uint64_t> blocks_{};
};

// Why the send carried zeros instead of input PCM (counted per block).
enum class SendBlock : unsigned { none, disabled, lease, priming, underrun, authorizing, count };
inline const char* sendBlockName(SendBlock b) {
    switch (b) {
    case SendBlock::none: return "none";
    case SendBlock::authorizing: return "authorizing";
    case SendBlock::disabled: return "disabled";
    case SendBlock::lease: return "lease";
    case SendBlock::priming: return "priming";
    case SendBlock::underrun: return "underrun";
    case SendBlock::count: break;
    }
    return "?";
}
// Why send was switched off (the latest; owner reads).
enum class SendOff : unsigned { start, operatorOff, emergencyStop, deviceFault, deviceGeneration, lease, noInput, controlLost };
inline const char* sendOffName(SendOff r) {
    switch (r) {
    case SendOff::start: return "start";
    case SendOff::operatorOff: return "operator";
    case SendOff::emergencyStop: return "emergency_stop";
    case SendOff::deviceFault: return "device_fault";
    case SendOff::deviceGeneration: return "device_generation";
    case SendOff::lease: return "owner_lease";
    case SendOff::noInput: return "no_input";
    case SendOff::controlLost: return "control_lost";
    }
    return "?";
}

struct InputProbe {
    Histogram captureUs;        // time inside capture() (driver thread): the input callback's own cost
    Histogram waitUs;           // capture to send: age of each pulled block's first frame (input PCM wait)
    Histogram backlogFrames;    // ring frames waiting at each pull
    Histogram pullIntervalUs;   // time between two pulls (the send block clock)
    std::atomic<std::uint64_t> callbacks{}, frames{}, overflowFrames{}, clipIn{}, clipOut{};
    std::atomic<std::uint64_t> pulls{}, sent{}, blocked[unsigned(SendBlock::count)]{};
    std::atomic<std::uint64_t> droppedFrames{}, dropEvents{}, leaseExpired{}, generations{}, monitorBlocks{};
    std::atomic<std::uint64_t> sentNonZero{};  // input blocks sent with a non-zero sample (signal present)
    std::atomic<std::uint64_t> underrunSending{};  // ring short while send was enabled (zeros sent)
    std::atomic<std::uint64_t> authDropped{};      // frames captured before the current permission (never sent)
    std::atomic<std::uint64_t> nonFinite{};        // NaN/Inf input samples (read as 0)
    std::atomic<std::uint64_t> monitorStale{};     // monitor calls without a capture in that callback (nothing added)
    // Stage 4.5.4c: the permission changed while a block was being pulled
    // (zeros returned), blocks refused at the network handoff (send thread),
    // frames trimmed while send was off (latency), stall drops (send on).
    std::atomic<std::uint64_t> revokedInPull{}, gatedAtSend{}, trimmedFrames{}, trimEvents{};
    std::atomic<std::uint64_t> levelMin{}, levelMax{};  // ring level band of the last full window (frames)
};

class InputPath {
public:
    using Clock = std::uint64_t (*)(void*);
    // capacity: ring frames (power of two). Allocates here, never later.
    explicit InputPath(Clock clock, std::size_t capacity = 8192)
        : clock_(clock), cap_(roundUp(capacity)), mask_(cap_ - 1), ring_{std::vector<float>(cap_), std::vector<float>(cap_)} {}

    // ---- owner thread
    // Channels taken from the device (1 mono, 2 stereo), before the device opens.
    void configure(int channels) noexcept { channels_.store(std::clamp(channels, 1, 2)); }
    int channels() const noexcept { return channels_.load(); }
    // Backlog bound (frames): older input beyond it is dropped at the next pull
    // so the send never lags behind the device by more than this.
    // Stage 4.5.4c level policy: margin (frames the band's minimum keeps
    // while send is off) and window (pulls per band measurement); 0: off.
    // 4.5.4c latency lab (before the device starts): ring writes (driver
    // thread) and sent pulls (producer thread), one writer each.
    void setTrace(trace::Log* ring, trace::Log* pulled) noexcept { traceRing_ = ring; tracePull_ = pulled; }
    // Producer thread: the ring frame of the last block pull() sent.
    std::uint64_t lastPullFrame() const noexcept { return lastSentFrame_; }
    void setLevelPolicy(std::size_t margin, std::size_t window) noexcept {
        levelMargin_.store(margin);
        levelWindow_.store(window);
    }
    void setBacklog(std::size_t maxFrames, std::size_t keepFrames) noexcept {
        backlogMax_.store(std::min(maxFrames, cap_ / 2));
        backlogKeep_.store(std::min(keepFrames, std::min(maxFrames, cap_ / 2)));
    }
    bool setGain(float g) noexcept {
        if (!(g >= 0.f && g <= 4.f)) return false;  // 0..4 (+12 dB), NaN refused
        gain_.store(g);
        return true;
    }
    float gain() const noexcept { return gain_.load(); }
    // Mute and every permission change start a new authorization epoch: PCM
    // captured before it is never sent (see pull()).
    void setMute(bool m) noexcept {
        mute_.store(m);
        bumpEpoch(-1);
    }
    bool muted() const noexcept { return mute_.load(); }
    // Local monitor (default off): the input added to this device's output,
    // only on blocks the core submits, clamped to the output ceiling.
    bool setMonitor(bool on, float level) noexcept {
        if (!(level >= 0.f && level <= 1.f)) return false;
        monitorLevel_.store(level);
        monitor_.store(on);
        return true;
    }
    bool monitoring() const noexcept { return monitor_.load(); }
    float monitorLevel() const noexcept { return monitorLevel_.load(); }

    // The operator's explicit send. Refused without an open input generation.
    // Only frames captured by a callback that started after this call are
    // sent (a new authorization epoch).
    bool enable() noexcept {
        if (!inputOpen_.load()) { off_.store(SendOff::noInput); return false; }
        bumpEpoch(1);
        return true;
    }
    void disable(SendOff why) noexcept {
        if ((bumpEpoch(0) & 1u) || why != SendOff::operatorOff) off_.store(why);
    }
    bool enabled() const noexcept { return auth_.load() & 1u; }
    // Stage 4.5.4c: the permission a pulled block was sent under (its token)
    // is still the current one, and the owner lease holds. Any thread (the
    // network send thread checks every queued block right before encoding
    // and every block before a resend). Atomics only; a lapsed lease latches
    // send off here too.
    bool sendAllowed(std::uint64_t token, std::uint64_t nowUs) noexcept {
        const auto a = auth_.load(std::memory_order_acquire);
        if (!(token & 1u) || a != token) return false;
        if (leaseLapsed(nowUs)) {
            disable(SendOff::lease);
            probe.leaseExpired.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }
    std::uint64_t now() const noexcept { return clock_(nullptr); }
    // Test seam (Stage 4.5.4c regression): called inside pull() after the
    // permission snapshot (point 1) and after the copy (point 2). Null in
    // every product and lab build.
    using Seam = void (*)(void*, int);
    void setTestSeam(Seam f, void* ctx) noexcept { seam_ = f; seamCtx_ = ctx; }
    SendOff offReason() const noexcept { return off_.load(); }
    // Owner heartbeat (every tick). Send latches off when the owner has been
    // silent longer than limitUs: seen by the producer at any pull (also an
    // empty ring) or by the returning heartbeat itself, which never revives
    // a lapsed permission (only an explicit enable() does).
    void renew(std::uint64_t nowUs) noexcept {
        if (enabled() && leaseLapsed(nowUs)) {
            disable(SendOff::lease);
            probe.leaseExpired.fetch_add(1, std::memory_order_relaxed);
        }
        lease_.store(nowUs, std::memory_order_release);
    }
    void setLeaseLimit(std::uint64_t us) noexcept { leaseLimit_.store(us); }
    // The device is open with this input (true) or closed/faulted (false).
    void setInputOpen(bool open) noexcept {
        inputOpen_.store(open);
        if (!open) disable(SendOff::deviceFault);
    }
    bool inputOpen() const noexcept { return inputOpen_.load(); }
    // Before each device open (no callback running): a new generation. Send
    // goes off; the producer discards the old backlog and primes again.
    void reset() noexcept {
        disable(SendOff::deviceGeneration);
        generation_.fetch_add(1, std::memory_order_release);
        probe.generations.fetch_add(1, std::memory_order_relaxed);
        peak_[0].store(0.f);
        peak_[1].store(0.f);
        recentPeak_.store(0.f, std::memory_order_relaxed);
        recentOut_.store(0.f, std::memory_order_relaxed);
    }
    std::uint64_t generation() const noexcept { return generation_.load(); }
    // BL-053: the loudest of the last second or two, over all channels used.
    // Only a measurement. Any thread; zero from reset() on, and when nothing
    // was captured for that long.
    struct Recent {
        float peak{};  // what the converter delivered (before gain and mute)
        bool full{};   // that was at its very end (fullScale): most likely cut off there
        float out{};   // after gain (also while muted: as it would be), before it is cut off at 1
    };
    static constexpr float fullScale = 0.999f;
    Recent recent() const noexcept {
        Recent x;
        const auto at = recentAt_.load(std::memory_order_relaxed), t = clock_(nullptr);
        if (t > at && t - at > 2000000) return x;
        x.peak = recentPeak_.load(std::memory_order_relaxed);
        x.full = x.peak >= fullScale;
        x.out = recentOut_.load(std::memory_order_relaxed);
        return x;
    }
    // Peak per channel since the last read (pre gain: what the converter delivered).
    float takePeak(int c) noexcept { return peak_[c & 1].exchange(0.f); }

    // ---- driver thread (CaptureFeed). Without input (null): this callback has none.
    void capture(const float* const* ins, int channels, std::size_t n) noexcept {
        const int want = channels_.load(std::memory_order_relaxed);
        monFresh_ = false;
        if (!monitored_) monNow_.jump(0.f);  // BL-053: no output of ours in the last callback: comes up with the rest
        monitored_ = false;
        if (!ins || n == 0 || n > maxFrames || channels < 1) return;
        // Authorization epoch first (acquire): mute/gain read after it belong to it.
        const auto epoch = auth_.load(std::memory_order_acquire) >> 1;
        const bool muted = mute_.load(std::memory_order_relaxed);
        const float g = muted ? 0.f : gain_.load(std::memory_order_relaxed);
        if (const auto gen = generation_.load(std::memory_order_acquire); gen != captureGen_) {
            captureGen_ = gen;
            gainNow_.jump(g);
            monNow_.jump(0.f);
            now_ = before_ = {};
            windowAt_ = 0;
        }
        // BL-053: a new gain is reached gradually, or everyone hears a tick at
        // each step. Muting stays immediate: nothing captured after it is sent.
        if (muted) gainNow_.jump(0.f);
        else gainNow_.go(g);
        const auto w = w_.load(std::memory_order_relaxed);
        if (epoch != epochSeen_) {  // first callback of a new epoch: its frames start here
            epochSeen_ = epoch;
            boundaryFrame_.store(w, std::memory_order_relaxed);
            boundaryEpoch_.store(epoch, std::memory_order_release);
        }
        const auto r = r_.load(std::memory_order_acquire);
        const bool room = cap_ - (w - r) >= n;
        std::uint64_t clipIn = 0, clipOut = 0, bad = 0;
        float loudest = 0.f, loudestOut = 0.f;
        const Ramp gainFrom = gainNow_;
        for (int c = 0; c < want; ++c) {
            const float* src = ins[std::min(c, channels - 1)];  // stereo asked of a mono device: never (format check)
            float pk = 0.f;
            float* mon = mon_[c];
            float* dst = ring_[std::size_t(c)].data();
            Ramp ramp = gainFrom;  // every channel the same
            float most = 0.f;
            for (std::size_t i = 0; i < n; ++i) {
                const bool ok = std::isfinite(src[i]);
                bad += !ok;
                const float x = ok ? src[i] : 0.f;
                const float a = std::fabs(x);
                pk = std::max(pk, a);
                clipIn += a >= fullScale;
                float y = x * ramp.next();
                most = std::max(most, std::fabs(y));
                if (y > 1.f || y < -1.f) { ++clipOut; y = std::clamp(y, -1.f, 1.f); }
                mon[i] = y;
                if (room) dst[(w + i) & mask_] = y;
            }
            loudest = std::max(loudest, pk);
            loudestOut = std::max(loudestOut, muted ? pk * gain_.load(std::memory_order_relaxed) : most);
            gainNow_ = ramp;
            if (pk > peak_[c].load(std::memory_order_relaxed)) peak_[c].store(pk, std::memory_order_relaxed);
        }
        monFrames_ = n;
        monChannels_ = want;
        monFresh_ = true;
        if (bad) probe.nonFinite.fetch_add(bad, std::memory_order_relaxed);
        if (room) {
            w_.store(w + n, std::memory_order_release);
            if (traceRing_) traceRing_->add(trace::nowNs(), w, n);  // 4.5.4c latency lab
        } else {
            probe.overflowFrames.fetch_add(n, std::memory_order_relaxed);
        }
        // Latest capture position and time (seqlock: the producer's wait measure).
        const auto t = clock_(nullptr);
        noteLevel(loudest, loudestOut, t);
        const auto s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        lastW_.store(room ? w + n : w, std::memory_order_relaxed);
        lastT_.store(t, std::memory_order_relaxed);
        seq_.store(s + 2, std::memory_order_release);
        probe.clipIn.fetch_add(clipIn, std::memory_order_relaxed);
        probe.clipOut.fetch_add(clipOut, std::memory_order_relaxed);
        probe.callbacks.fetch_add(1, std::memory_order_relaxed);
        probe.frames.fetch_add(n, std::memory_order_relaxed);
    }
    // Same callback, after the core submitted the block (DeviceSession).
    void addMonitor(float* left, float* right, std::size_t n) noexcept {
        // Only this callback's capture: a callback whose input was skipped adds nothing.
        const bool fresh = monFresh_;
        monFresh_ = false;
        monitored_ = true;
        const bool on = monitor_.load(std::memory_order_relaxed);
        if (!fresh || monFrames_ != n) {
            monNow_.jump(0.f);  // nothing to play: from silence the next time
            if (on) probe.monitorStale.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        monNow_.go(on ? monitorLevel_.load(std::memory_order_relaxed) : 0.f);  // BL-053: gradually, also off
        if ((!on && monNow_.silent()) || !left || !right) return;
        const float c = outputCeiling;
        for (std::size_t i = 0; i < n; ++i) {
            const float lv = monNow_.next();
            const float l = mon_[0][i] * lv, r = (monChannels_ == 2 ? mon_[1][i] : mon_[0][i]) * lv;
            left[i] = std::clamp(left[i] + l, -c, c);
            right[i] = std::clamp(right[i] + r, -c, c);
        }
        probe.monitorBlocks.fetch_add(1, std::memory_order_relaxed);
    }
    CaptureFeed feed() noexcept {
        CaptureFeed f;
        f.data = this;
        f.push = [](void* p, const float* const* ins, int ch, std::size_t n) noexcept {
            static_cast<InputPath*>(p)->capture(ins, ch, n);
        };
        f.monitor = [](void* p, float* l, float* r, std::size_t n) noexcept { static_cast<InputPath*>(p)->addMonitor(l, r, n); };
        f.reset = [](void* p) noexcept { static_cast<InputPath*>(p)->reset(); };
        return f;
    }

    // ---- producer thread
    // One network block for SonoBus's send buffer: `channels` planes of n
    // frames (channels as configured). Input PCM when sending; zeros (and the
    // reason) otherwise. Input is consumed either way, so enabling the send
    // never releases a backlog.
    SendBlock pull(float* const* out, std::size_t n, std::uint64_t* token = nullptr) noexcept {
        if (token) *token = 0;
        const int ch = channels_.load(std::memory_order_relaxed);
        const auto now = clock_(nullptr);
        if (lastPull_ && now >= lastPull_) probe.pullIntervalUs.add(now - lastPull_);
        lastPull_ = now;
        probe.pulls.fetch_add(1, std::memory_order_relaxed);
        const auto g = generation_.load(std::memory_order_acquire);
        auto r = r_.load(std::memory_order_relaxed);
        auto w = w_.load(std::memory_order_acquire);
        if (g != gen_) {  // new device generation: drop what the old one left
            gen_ = g;
            primed_ = false;
            bandKnown_ = false;
            winPulls_ = 0;
            winMin_ = ~std::uint64_t(0);
            winMax_ = 0;
            r = w;
            r_.store(r, std::memory_order_release);
        }
        // The owner lease, at every pull (also with an empty ring): a lapse
        // latches send off until an explicit enable().
        if (enabled() && leaseLapsed(now)) {
            disable(SendOff::lease);
            probe.leaseExpired.fetch_add(1, std::memory_order_relaxed);
        }
        // Authorization epoch: frames captured before the current permission
        // (send on, send off, mute, Stop, lease, generation) are never sent:
        // they are replaced by zeros as they pass (masked below). The read
        // position keeps its pace, so the ring level, priming and latency are
        // those of a steady stream (jumping to the boundary would re-prime at
        // one block and underrun on the next late callback). Until a callback
        // of the current epoch has run, nothing in the ring belongs to it.
        //
        // Stage 4.5.4c: epoch and send permission are one atomic word (auth_),
        // read once here: a permission change can no longer fall between the
        // epoch read and the enabled read (a block of the disabled epoch sent
        // as enabled). It is read again after the copy (below).
        const auto auth = auth_.load(std::memory_order_acquire);
        const bool on = auth & 1u;
        bool authorizing = false;
        std::uint64_t from = 0;  // first frame of the current epoch
        {
            const auto seen = boundaryEpoch_.load(std::memory_order_acquire);
            authorizing = seen != (auth >> 1);
            from = authorizing ? ~std::uint64_t(0) : boundaryFrame_.load(std::memory_order_relaxed);
        }
        if (seam_) seam_(seamCtx_, 1);
        auto avail = w - r;
        probe.backlogFrames.add(avail);
        if (primed_) level(avail, n, on, r);
        SendBlock why = SendBlock::none;
        if (!primed_ && avail >= n) primed_ = true;
        if (!primed_) why = SendBlock::priming;
        else if (avail < n) why = SendBlock::underrun;
        if (why == SendBlock::none) {
            // Frames before the epoch boundary: zeros (never the old input).
            const std::size_t masked = r >= from ? 0 : std::size_t(std::min<std::uint64_t>(from - r, n));
            for (int c = 0; c < ch; ++c) {
                const float* src = ring_[std::size_t(c)].data();
                for (std::size_t i = 0; i < masked; ++i) out[c][i] = 0.f;
                for (std::size_t i = masked; i < n; ++i) out[c][i] = src[(r + i) & mask_];
            }
            // BL-053: what a permission lets out first comes up gradually: send
            // on falls into the middle of a note. Only after silence: a repeated
            // enable() must not dip what is playing. Mute off: gainNow_ does it.
            if (masked || silent_) faded_ = 0;
            rising_ = faded_ < Ramp::frames;
            for (std::size_t i = masked; i < n && faded_ < Ramp::frames; ++i) {
                const float up = float(++faded_) / float(Ramp::frames);
                for (int c = 0; c < ch; ++c) out[c][i] *= up;
            }
            if (masked) probe.authDropped.fetch_add(masked, std::memory_order_relaxed);
            measureWait(r, now);
            r_.store(r + n, std::memory_order_release);
            if (masked == n) why = SendBlock::authorizing;  // nothing of this permission yet
        }
        if (seam_) seam_(seamCtx_, 2);
        // The send gate: the permission of the snapshot (lease checked above)...
        if (why == SendBlock::none && !on)
            why = off_.load(std::memory_order_relaxed) == SendOff::lease ? SendBlock::lease : SendBlock::disabled;
        // ...still current after the copy: a send off, mute, Stop or lease
        // lapse during the pull returns zeros (this block is never handed on).
        if (why == SendBlock::none && auth_.load(std::memory_order_acquire) != auth) {
            why = SendBlock::authorizing;
            probe.revokedInPull.fetch_add(1, std::memory_order_relaxed);
        }
        if (why == SendBlock::underrun && on)
            probe.underrunSending.fetch_add(1, std::memory_order_relaxed);
        silent_ = why == SendBlock::disabled || why == SendBlock::lease || why == SendBlock::authorizing || (silent_ && why != SendBlock::none);
        if (why != SendBlock::none) {
            for (int c = 0; c < ch; ++c) for (std::size_t i = 0; i < n; ++i) out[c][i] = 0.f;
            probe.blocked[unsigned(why)].fetch_add(1, std::memory_order_relaxed);
            return why;
        }
        bool nz = false;
        for (int c = 0; c < ch && !nz; ++c) for (std::size_t i = 0; i < n && !nz; ++i) nz = out[c][i] != 0.f;
        probe.sentNonZero.fetch_add(nz, std::memory_order_relaxed);
        probe.sent.fetch_add(1, std::memory_order_relaxed);
        if (token) *token = auth;  // checked again at the network handoff (sendAllowed)
        lastSentFrame_ = r;
        if (tracePull_) tracePull_->add(trace::nowNs(), r, 1);  // 4.5.4c latency lab: ring frame sent
        return SendBlock::none;
    }

    // BL-053, producer thread: the block just pulled was sent as zeros after
    // all. If it was still coming up, it starts again with the next one.
    void discarded() noexcept {
        silent_ = silent_ || rising_;
    }

    InputProbe probe;

private:
    // BL-053: a level on its way to another one, in a straight line. Once there
    // it is exactly that value, so an unchanged level changes no sample.
    struct Ramp {
        static constexpr unsigned frames = 480;  // 10 ms at 48 kHz
        void jump(float to) noexcept { now_ = to_ = to; left_ = 0; }
        void go(float to) noexcept {
            if (to == to_) return;
            to_ = to;
            left_ = frames;
            step_ = (to - now_) / float(frames);
        }
        float next() noexcept {
            if (left_) now_ = --left_ ? now_ + step_ : to_;
            return now_;
        }
        bool silent() const noexcept { return !left_ && now_ == 0.f; }

    private:
        float now_{}, to_{}, step_{};
        unsigned left_{};
    };
    struct Loudest { float in{}, out{}; };
    // Driver thread: the loudest of this second and the one before it.
    void noteLevel(float in, float out, std::uint64_t t) noexcept {
        if (!windowAt_ || t - windowAt_ >= 1000000) {
            before_ = windowAt_ && t - windowAt_ < 2000000 ? now_ : Loudest{};
            now_ = {};
            windowAt_ = std::max<std::uint64_t>(t, 1);
        }
        recentAt_.store(t, std::memory_order_relaxed);
        now_ = {std::max(now_.in, in), std::max(now_.out, out)};
        recentPeak_.store(std::max(now_.in, before_.in), std::memory_order_relaxed);
        recentOut_.store(std::max(now_.out, before_.out), std::memory_order_relaxed);
    }
    static std::size_t roundUp(std::size_t v) {
        std::size_t c = 1024;
        while (c < v) c <<= 1;
        return c;
    }
    // New epoch; on: 1 enable, 0 disable, -1 keep. Returns the previous word.
    std::uint64_t bumpEpoch(int on) noexcept {
        auto a = auth_.load(std::memory_order_relaxed);
        for (;;) {
            const std::uint64_t en = on < 0 ? (a & 1u) : std::uint64_t(on);
            if (auth_.compare_exchange_weak(a, (((a >> 1) + 1) << 1) | en, std::memory_order_acq_rel)) return a;
        }
    }
    // Producer: the ring level before each primed pull. Stage 4.5.4c: the
    // level settles wherever priming left it (pull and capture share the
    // device clock) and swings by the callback size and producer bursts. The
    // band (min..max) of each window of pulls is measured.
    //  - Send off: excess above the margin is dropped at the window end (the
    //    input waited longer than needed; nothing audible, nothing is sent).
    //  - Any time: a backlog beyond the band top plus one block and one
    //    callback (a producer stall) is dropped back to the band top, never
    //    below it. Before, a stall cut the ring to one callback, below the
    //    band, and the next pulls underran while sending (about one per 256
    //    frames cut). Before the first band, the configured bound applies.
    void level(std::uint64_t& avail, std::size_t n, bool on, std::uint64_t& r) noexcept {
        winMin_ = std::min(winMin_, avail);
        winMax_ = std::max(winMax_, avail);
        const auto top = bandKnown_ ? bandMax_ : 0;
        const auto maxB = backlogMax_.load(std::memory_order_relaxed);
        const auto slack = std::uint64_t(n) + backlogKeep_.load(std::memory_order_relaxed);
        std::uint64_t drop = 0;
        if (bandKnown_ && avail > top + slack) drop = avail - top;
        else if (!bandKnown_ && maxB && avail > maxB + n) drop = avail - std::max<std::uint64_t>(backlogKeep_.load(), n);
        if (drop) {
            r += drop;
            avail -= drop;
            r_.store(r, std::memory_order_release);
            probe.droppedFrames.fetch_add(drop, std::memory_order_relaxed);
            probe.dropEvents.fetch_add(1, std::memory_order_relaxed);
            winMin_ = std::min(winMin_, avail);
            winMax_ = avail;
        }
        const auto window = levelWindow_.load(std::memory_order_relaxed);
        if (!window || ++winPulls_ < window) return;
        const auto margin = std::uint64_t(levelMargin_.load(std::memory_order_relaxed));
        bandKnown_ = true;
        bandMax_ = winMax_;
        probe.levelMin.store(winMin_, std::memory_order_relaxed);
        probe.levelMax.store(winMax_, std::memory_order_relaxed);
        // Keep the lowest level of the window at one pull plus the margin: a
        // pull takes n frames, so a band minimum of exactly n leaves no room
        // for the next late callback (measured: underruns after send on).
        const auto keep = std::uint64_t(n) + margin;
        if (!on && margin && winMin_ > keep + n / 4 && avail >= winMin_ - keep) {
            const auto t = winMin_ - keep;
            r += t;
            avail -= t;
            r_.store(r, std::memory_order_release);
            bandMax_ -= std::min(bandMax_, t);
            probe.trimmedFrames.fetch_add(t, std::memory_order_relaxed);
            probe.trimEvents.fetch_add(1, std::memory_order_relaxed);
        }
        winPulls_ = 0;
        winMin_ = ~std::uint64_t(0);
        winMax_ = 0;
    }
    bool leaseLapsed(std::uint64_t now) const noexcept {
        const auto limit = leaseLimit_.load(std::memory_order_relaxed);
        const auto at = lease_.load(std::memory_order_acquire);
        return limit && (at == 0 || (now > at && now - at > limit));
    }
    void measureWait(std::uint64_t r, std::uint64_t now) noexcept {
        for (int k = 0; k < 4; ++k) {
            const auto s1 = seq_.load(std::memory_order_acquire);
            const auto w = lastW_.load(std::memory_order_relaxed);
            const auto t = lastT_.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            const auto s2 = seq_.load(std::memory_order_relaxed);
            if (s1 != s2 || (s1 & 1u)) continue;
            if (w < r || now < t) return;
            // Frames captured after r, plus the time since that capture.
            probe.waitUs.add((w - r) * 1000000ull / 48000ull + (now - t));
            return;
        }
    }

    Clock clock_;
    const std::size_t cap_, mask_;
    std::vector<float> ring_[2];
    std::atomic<std::uint64_t> w_{}, r_{};
    std::atomic<int> channels_{1};
    std::atomic<float> gain_{1.f}, monitorLevel_{0.f};
    std::atomic<bool> mute_{false}, monitor_{false}, inputOpen_{false};
    std::atomic<SendOff> off_{SendOff::start};
    std::atomic<std::uint64_t> lease_{0}, leaseLimit_{250000}, generation_{1};
    std::atomic<std::size_t> backlogMax_{0}, backlogKeep_{0};
    // Authorization epoch (owner/producer bump) and the first frame of the
    // current epoch (driver publishes boundaryFrame_, then boundaryEpoch_).
    // Stage 4.5.4c: auth_ = epoch << 1 | send enabled (one word, CAS).
    std::atomic<std::uint64_t> auth_{0}, boundaryEpoch_{0}, boundaryFrame_{0};
    std::atomic<std::size_t> levelMargin_{0}, levelWindow_{0};
    std::atomic<float> peak_[2]{};
    std::atomic<float> recentPeak_{}, recentOut_{};  // BL-053
    std::atomic<std::uint64_t> recentAt_{};
    // Seqlock of the latest capture (driver writes, producer reads).
    std::atomic<std::uint64_t> seq_{}, lastW_{}, lastT_{};
    // Driver thread only: this callback's processed input for the monitor.
    float mon_[2][maxFrames]{};
    std::size_t monFrames_{};
    bool monFresh_{false};
    std::uint64_t epochSeen_{0};
    int monChannels_{1};
    Ramp gainNow_, monNow_;  // BL-053
    std::uint64_t captureGen_{}, windowAt_{};
    Loudest now_, before_;
    bool monitored_{false};  // addMonitor() ran since the last capture()
    // Producer thread only.
    std::uint64_t gen_{1}, lastPull_{};
    bool primed_{false};
    trace::Log* traceRing_{};
    trace::Log* tracePull_{};
    std::uint64_t lastSentFrame_{};
    bool silent_{true};  // BL-053: nothing sent since the permission ended; how far it has come up since
    unsigned faded_{Ramp::frames};
    bool rising_{false};  // the last block was part of that
    std::uint64_t winPulls_{}, winMin_{~std::uint64_t(0)}, winMax_{}, bandMax_{};
    bool bandKnown_{false};
    Seam seam_{};
    void* seamCtx_{};
};

}  // namespace jamroom::audio::windows_lab
