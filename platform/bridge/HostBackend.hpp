// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.5j CP2: the body's device backend in VST (Bridge) mode. The DAW
// owns the audio device; this backend opens no device. Each record the
// plugin wrote (one DAW process() call) becomes one device callback of the
// existing DeviceSession: capture(record PCM) then render() into the down
// ring at the record's position + L. Everything above (DeviceSession,
// VirtualDevice/Audio Core, P2Engine, safety gates) is unchanged.
//
// Time axis: the device frame position is the count of frames the plugin
// delivered in this activation (records are contiguous); the DAW's
// transport/playhead position is never read. Callback entry times are this
// backend's thread times (when it processes a record).
//
// Faults (sticky, DeviceSession semantics: output silent, owner restarts,
// output locked until an explicit Recover):
//   restarted     the plugin started a new epoch (re-activation: rate or block change, resume)
//   disconnected  the plugin released the bridge or its heartbeat went stale (DAW closed, crash)
//   stopped       the plugin switched to offline (non-real-time) rendering
//   stalled       a record was lost (up ring overflow), or the plugin reported
//                 `underrunFault` underruns in a row, or no record for `recordStaleUs`
//   view          a record with an invalid frame count

#include "PcmBridge.hpp"
#include "device/DeviceSession.hpp"
#include "device/Trace.hpp"

#include <atomic>
#include <thread>
#include <vector>

namespace jamroom::bridge {

namespace wl = jamroom::audio::windows_lab;

// A short sleep for non-audio threads (the body's poll, test pacing). On
// Windows std::this_thread::sleep_for wakes at the system tick (~15.6 ms by
// default; measured in CI as a 15.6 ms p50 wake), far past a 1.3–5.3 ms DAW
// block, so it waits on a per-thread high-resolution waitable timer
// (Windows 10 1803+), falling back to a yield.
inline void preciseSleepUs(U us) noexcept {
#ifdef _WIN32
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    thread_local const HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due;
    due.QuadPart = -LONGLONG(us > 0 ? us * 10 : 1);  // relative, 100 ns units
    if (t && SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(t, INFINITE);
    else SwitchToThread();
#else
    std::this_thread::sleep_for(std::chrono::microseconds(us));
#endif
}

struct HostOptions {
    // Sample rates at which the P2 engine has been verified. 44.1 kHz is
    // refused: the engine's AOO buffer arithmetic assumes 48 frames per ms
    // and no 44.1 kHz run has been made (docs/VST3_BRIDGE_IO.md 4).
    unsigned rates[4]{48000, 0, 0, 0};  // 0: unused
    U recordStaleUs{200000};
    unsigned underrunFault{8};     // underruns within 128 records that stall the session (0: count only)
    U pollUs{100};
    void* sleepData{};
    void (*sleepUs)(void*, U){};   // default: preciseSleepUs
    void (*threadInit)(void*){};   // called once on the backend thread (e.g. Windows MMCSS)
    bool manual{false};            // tests: no thread; pump() drives
    bool downmixMono{true};
    // Extra frames on the return path beyond one DAW block (0: the minimum,
    // L = max block). Trades latency for tolerance of late body wake-ups.
    unsigned marginFrames{0};        // a 1-channel capture gets (L+R)/2 (the engine is mono)
};

enum class StallCause { none, overflow, gap, underruns, noRecords };

inline const char* stallName(StallCause c) noexcept {
    switch (c) {
        case StallCause::none: return "none";
        case StallCause::overflow: return "up_overflow";
        case StallCause::gap: return "position_gap";
        case StallCause::underruns: return "underruns";
        case StallCause::noRecords: return "no_records";
    }
    return "?";
}

enum class Refusal { none, noPlugin, rate, block, channels };

inline const char* refusalName(Refusal r) noexcept {
    switch (r) {
        case Refusal::none: return "none";
        case Refusal::noPlugin: return "no_plugin";
        case Refusal::rate: return "rate_not_supported";
        case Refusal::block: return "block_not_supported";
        case Refusal::channels: return "channels";
    }
    return "?";
}

class HostBackend final : public wl::DeviceBackend {
public:
    static constexpr const char* kName = "daw-bridge";

    explicit HostBackend(Region* region, HostOptions options = {}) : r_(region), o_(std::move(options)) {}
    ~HostBackend() override { close(); }

    std::vector<std::string> outputs() override {
        if (r_ && pluginAlive(*r_, nowUs())) return {kName};
        return {};
    }

    bool open(const wl::DeviceRequest& req, wl::Negotiated& actual) override {
        refusal_ = Refusal::none;
        if (!r_ || !pluginAlive(*r_, nowUs())) return refuse(Refusal::noPlugin);
        if (req.firstOutput != 0 || req.firstInput != 0 || req.inputs < 0 || req.inputs > 2) return refuse(Refusal::channels);
        const unsigned rate = r_->pluginRate.load();
        bool rateOk = false;
        for (unsigned v : o_.rates) rateOk |= v != 0 && v == rate;
        if (!rateOk) { refusedRate_ = rate; return refuse(Refusal::rate); }
        const unsigned maxBlock = r_->pluginMaxBlock.load();
        if (maxBlock == 0 || maxBlock > kMaxBlock || maxBlock > jamroom::audio::maxFrames) return refuse(Refusal::block);
        served_ = r_->pluginEpoch.load(std::memory_order_acquire);
        rate_ = rate;
        maxBlock_ = maxBlock;
        L_ = maxBlock + std::min(o_.marginFrames, kMaxBlock);  // return-path cost: the DAW's maximum block (docs/VST3_BRIDGE_IO.md 5)
        inputs_ = req.inputs;
        actual = {double(rate), int(maxBlock), 2, true, req.inputs == 0};
        actual.inputs = req.inputs;
        actual.exactInputs = true;
        first_ = true;
        faulted_.store(false);
        stallCause_.store(StallCause::none);
        lastFault_.store(wl::DeviceFault::none);
        expected_ = 0;
        underrunRun_ = 0;
        windowRecords_ = 0;
        overflowSeen_ = r_->upOverflow.load();
        lastRecordUs_ = nowUs();
        // Discard any backlog of an earlier session: only records written from now on.
        r_->upRead.store(r_->upWrite.load(std::memory_order_acquire), std::memory_order_release);
        r_->downEnd.store(0, std::memory_order_release);
        r_->hostRefusal.store(0);
        r_->hostRefusedRate.store(0);
        r_->hostOutputOn.store(0);  // every open starts locked
        r_->hostRate.store(rate);
        r_->hostLatency.store(L_);
        r_->hostServing.store(std::uint32_t(served_));
        r_->hostEpoch.fetch_add(1);
        r_->hostBeatUs.store(nowUs(), std::memory_order_release);
        r_->hostState.store(hOpen, std::memory_order_release);
        return true;
    }

    bool start(wl::DeviceSink& sink) override {
        sink_ = &sink;
        sink.started(double(rate_), int(maxBlock_));
        r_->hostBeatUs.store(nowUs(), std::memory_order_release);
        r_->hostState.store(hRunning, std::memory_order_release);
        lastRecordUs_ = nowUs();
        if (!o_.manual) {
            run_.store(true);
            thread_ = std::thread([this] {
                if (o_.threadInit) o_.threadInit(o_.sleepData);
                while (run_.load(std::memory_order_acquire)) {
                    if (!pump()) sleep(o_.pollUs);
                }
            });
        }
        return true;
    }

    void stop() override {
        run_.store(false);
        if (thread_.joinable()) thread_.join();
        if (r_ && r_->hostState.load() == hRunning) r_->hostState.store(hOpen);
        if (r_) r_->downEnd.store(0, std::memory_order_release);
        sink_ = nullptr;
    }

    void close() override {
        stop();
        if (r_) {
            r_->hostState.store(hNone);
            r_->hostServing.store(0);
        }
    }

    // One pass over the up ring (the backend thread, or a test in manual
    // mode). Returns the number of records handled.
    std::size_t pump() noexcept {
        if (!r_ || !sink_) return 0;
        const U now = nowUs();
        r_->hostBeatUs.store(now, std::memory_order_release);
        if (faulted_.load(std::memory_order_relaxed)) {
            r_->upRead.store(r_->upWrite.load(std::memory_order_acquire), std::memory_order_release);  // drain
            return 0;
        }
        if (r_->pluginEpoch.load(std::memory_order_acquire) != served_) return fault(wl::DeviceFault::restarted);
        const auto mode = r_->pluginMode.load(std::memory_order_acquire);
        if (r_->pluginClaim.load() == 0 || mode == 0) return fault(wl::DeviceFault::disconnected);
        if (mode & mOffline) return fault(wl::DeviceFault::stopped);
        // A record the plugin could not write (ring full: this body fell behind)
        // breaks the device time axis: stall at once, before the gap arrives.
        if (r_->upOverflow.load(std::memory_order_relaxed) != overflowSeen_) return stall(StallCause::overflow), fault(wl::DeviceFault::stalled);
        std::size_t handled = 0;
        for (;;) {
            const U rd = r_->upRead.load(std::memory_order_relaxed);
            const U w = r_->upWrite.load(std::memory_order_acquire);
            if (rd == w) break;
            const UpRecord& rec = r_->up[rd % kUpSlots];
            const U epoch = rec.epoch, pos = rec.pos;
            const std::uint32_t n = rec.n, flags = rec.flags;
            if (epoch != served_) {
                r_->hostStale.fetch_add(1, std::memory_order_relaxed);
                r_->upRead.store(rd + 1, std::memory_order_release);
                continue;
            }
            if (n == 0 || n > maxBlock_) {
                r_->upRead.store(rd + 1, std::memory_order_release);
                return fault(wl::DeviceFault::view);
            }
            if (first_) {
                first_ = false;
                expected_ = pos;
                r_->hostFirstPos.store(pos);
                for (int c = 0; c < kChannels; ++c)
                    for (U i = 0; i < L_; ++i) r_->down[c][(pos + i) & (kDownFrames - 1)] = 0.f;
                r_->downEnd.store(packEnd(served_, pos + L_), std::memory_order_release);
            }
            if (pos != expected_) {  // a record was lost (ring overflow): the device axis broke
                r_->hostGaps.fetch_add(1, std::memory_order_relaxed);
                r_->upRead.store(rd + 1, std::memory_order_release);
                return stall(StallCause::gap), fault(wl::DeviceFault::stalled);
            }
            // Underruns the plugin reported (it played silence: this body was
            // late): `underrunFault` of them within 128 records stall the session.
            if (++windowRecords_ > 128) { windowRecords_ = 1; underrunRun_ = 0; }
            if (flags & fUnderrun) ++underrunRun_;
            if (o_.underrunFault && underrunRun_ >= o_.underrunFault) {
                r_->upRead.store(rd + 1, std::memory_order_release);
                return stall(StallCause::underruns), fault(wl::DeviceFault::stalled);
            }
            // Copy out of shared memory before use (the plugin may not write
            // this slot again until upRead moves, but values are untrusted).
            for (int c = 0; c < kChannels; ++c)
                for (std::uint32_t i = 0; i < n; ++i) {
                    const float v = rec.pcm[c][i];
                    in_[c][i] = std::isfinite(v) ? v : 0.f;
                }
            r_->upRead.store(rd + 1, std::memory_order_release);  // slot free from here
            if (inputs_ == 1 && o_.downmixMono)
                for (std::uint32_t i = 0; i < n; ++i) mono_[i] = 0.5f * (in_[0][i] + in_[1][i]);
            const float* ins[2]{inputs_ == 1 && o_.downmixMono ? mono_ : in_[0], in_[1]};
            const U devFrame = expected_ - r_->hostFirstPos.load(std::memory_order_relaxed);
            if (trace_ && inputs_ > 0) trace_->log[wl::trace::capture].add(wl::trace::nowNs(), devFrame, n);
            if (inputs_ > 0) sink_->capture(ins, inputs_, int(n));
            float* outs[2]{out_[0], out_[1]};
            sink_->render(outs, 2, int(n));
            if (trace_) {
                const auto at = trace_->output.add(out_[0], n, 0.5f, out_[1]);
                trace_->log[wl::trace::handoff].add(wl::trace::nowNs(), devFrame, at);
            }
            const U at = expected_ + L_;
            for (int c = 0; c < kChannels; ++c)
                for (std::uint32_t i = 0; i < n; ++i) r_->down[c][(at + i) & (kDownFrames - 1)] = out_[c][i];
            r_->downEnd.store(packEnd(served_, at + n), std::memory_order_release);
            expected_ += n;
            r_->hostRecords.fetch_add(1, std::memory_order_relaxed);
            // Up-path wake latency: the plugin's callback entry to now.
            const U t = nowUs();
            wake_.add(t >= rec.tUs ? t - rec.tUs : 0);
            lastRecordUs_ = t;
            ++handled;
        }
        if (!handled && now > lastRecordUs_ && now - lastRecordUs_ > o_.recordStaleUs) {
            // No record for too long: the DAW stopped calling the plugin (or it died).
            return stall(StallCause::noRecords), fault(pluginAlive(*r_, now) ? wl::DeviceFault::stalled : wl::DeviceFault::disconnected);
        }
        return handled;
    }

    // Research trace (as the virtual device): capture, handoff and output PCM
    // on this backend's device axis (frames since the first record). Before start().
    void setTrace(wl::trace::Trace* t) noexcept { trace_ = t; }

    // Owner thread: the user's Stop / Recover pressed in the plugin since the
    // last call. The owner applies them with the engine's own commands
    // (emergency stop; explicit Recover): the bridge never resumes output by itself.
    void takeRequests(unsigned& stops, unsigned& recovers) noexcept {
        stops = recovers = 0;
        if (!r_) return;
        const U s = r_->stopRequests.load(), r = r_->recoverRequests.load();
        if (requestsSeen_) {
            stops = unsigned(s - stopSeen_);
            recovers = unsigned(r - recoverSeen_);
        }
        requestsSeen_ = true;
        stopSeen_ = s;
        recoverSeen_ = r;
    }

    // Owner thread: publish the engine's output gate for the plugin UI (display only).
    void publishOutputOn(bool on) noexcept {
        if (r_) r_->hostOutputOn.store(on ? 1u : 0u);
    }

    Refusal refusal() const noexcept { return refusal_; }
    unsigned refusedRate() const noexcept { return refusedRate_; }
    unsigned latencyFrames() const noexcept { return L_; }
    U servedEpoch() const noexcept { return served_; }
    bool faulted() const noexcept { return faulted_.load(); }
    wl::DeviceFault lastFault() const noexcept { return lastFault_.load(); }
    StallCause stallCause() const noexcept { return stallCause_.load(); }

    // Up-path wake latency histogram (us; backend thread writes, owner reads after stop).
    struct Hist {
        static constexpr std::size_t bins = 20001;  // 0..20 ms in us, last = overflow
        std::vector<std::uint32_t> h = std::vector<std::uint32_t>(bins, 0);
        U n{}, maxUs{};
        void add(U us) noexcept {
            ++h[std::min<std::size_t>(us, bins - 1)];
            ++n;
            maxUs = std::max(maxUs, us);
        }
        double q(double p) const noexcept {
            if (!n) return 0;
            const U want = U(std::ceil(p * double(n)));
            U acc = 0;
            for (std::size_t i = 0; i < bins; ++i) { acc += h[i]; if (acc >= want) return double(i); }
            return double(bins - 1);
        }
        void clear() noexcept { std::fill(h.begin(), h.end(), 0); n = maxUs = 0; }
    };
    const Hist& wake() const noexcept { return wake_; }
    void clearWake() noexcept { wake_.clear(); }

private:
    bool refuse(Refusal r) noexcept {
        refusal_ = r;
        if (r_) {  // tell the plugin why (its UI shows it); no PCM flows
            r_->hostRefusedRate.store(refusedRate_);
            r_->hostRefusal.store(std::uint32_t(r));
        }
        return false;
    }
    void stall(StallCause c) noexcept {
        if (!faulted_.load()) stallCause_.store(c);
    }
    std::size_t fault(wl::DeviceFault reason) noexcept {
        if (!faulted_.exchange(true)) {
            lastFault_.store(reason);
            r_->downEnd.store(0, std::memory_order_release);  // nothing of this session plays any more
            if (sink_) sink_->fault(reason);
        }
        return 0;
    }
    void sleep(U us) noexcept {
        if (o_.sleepUs) o_.sleepUs(o_.sleepData, us);
        else preciseSleepUs(us);
    }

    Region* r_{};
    HostOptions o_;
    wl::DeviceSink* sink_{};
    wl::trace::Trace* trace_{};
    Refusal refusal_{Refusal::none};
    unsigned refusedRate_{};
    U served_{};
    unsigned rate_{}, maxBlock_{}, L_{};
    int inputs_{};
    bool first_{true};
    U expected_{}, lastRecordUs_{};
    unsigned underrunRun_{}, windowRecords_{};
    U overflowSeen_{};
    bool requestsSeen_{};
    U stopSeen_{}, recoverSeen_{};
    std::atomic<bool> run_{false}, faulted_{false};
    std::atomic<wl::DeviceFault> lastFault_{wl::DeviceFault::none};
    std::atomic<StallCause> stallCause_{StallCause::none};
    std::thread thread_;
    float in_[kChannels][kMaxBlock]{};
    float mono_[kMaxBlock]{};
    float out_[kChannels][kMaxBlock]{};
    Hist wake_;
};

}  // namespace jamroom::bridge
