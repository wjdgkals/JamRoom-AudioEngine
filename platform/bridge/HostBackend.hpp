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
#include <cstdio>
#include <thread>
#include <vector>
#if defined(__linux__)
#include <ctime>
#endif

namespace jamroom::bridge {

namespace wl = jamroom::audio::windows_lab;

// A short sleep for non-audio threads (the body's poll, test pacing). On
// Windows std::this_thread::sleep_for wakes at the system tick (~15.6 ms by
// default; measured in CI as a 15.6 ms p50 wake), far past a 1.3-5.3 ms DAW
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

// 4.5.5j.1 CP3: how the body thread waits for the next record.
//   poll    (4.5.5j default) a short timed sleep (pollUs) between ring checks
//   event   wait for the plugin's wake signal (the DAW thread signals only
//           while the body waits); eventTimeoutUs bounds a missed signal
//   hybrid  predictive: sleep until shortly before the next record is due
//           (previous record's DAW entry time + its duration - guardUs),
//           then check every spinUs; no signal from the DAW thread
enum class WakeMode { poll, event, hybrid };

inline const char* wakeName(WakeMode w) noexcept {
    switch (w) {
        case WakeMode::poll: return "poll";
        case WakeMode::event: return "event";
        case WakeMode::hybrid: return "hybrid";
    }
    return "?";
}

struct HostOptions {
    // Sample rates of a project that are served; any other is refused and the
    // plugin says so. 44.1 kHz since BL-055 (docs/VST3_BRIDGE_IO.md 4).
    unsigned rates[4]{48000, 44100, 0, 0};  // 0: unused
    U recordStaleUs{200000};
    unsigned underrunFault{8};     // underruns within 128 records that stall the session (0: count only)
    U pollUs{100};
    void* sleepData{};
    void (*sleepUs)(void*, U){};   // default: preciseSleepUs
    void (*threadInit)(void*){};   // called once on the backend thread (e.g. Windows MMCSS)
    bool manual{false};            // tests: no thread; pump() drives
    BridgeClock clock{};           // tests: virtual time (default: nowUs)
    bool downmixMono{true};
    // Extra frames on the return path beyond one DAW block (0: the minimum,
    // L = max block). Trades latency for tolerance of late body wake-ups.
    unsigned marginFrames{0};        // a 1-channel capture gets (L+R)/2 (the engine is mono)
    // 4.5.5j.1 time axis: true = the engine's device timeline uses the DAW's
    // callback entry time of each record (rec.tUs), false = the time this
    // body processes the record (4.5.5j). Deadlines and gates are the same in
    // both: they use the body's own processing time.
    bool dawTime{false};
    WakeMode wake{WakeMode::poll};
    void* wakeHandle{};          // event: SharedRegion::wakeHandle() (Windows)
    U eventTimeoutUs{5000};      // event: longest wait for a signal
    U guardUs{300};              // hybrid: wake this long before the predicted record
    U spinUs{25};                // hybrid: ring check period after that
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

// BL-002: why one plugin call found no down PCM. The frames a call reads come
// from an earlier record (its position - L). The time from that record's DAW
// entry to its output being published is split into parts that do not overlap:
//   publish  entry -> the body last saw the ring without it (the DAW thread
//            stopped between entering process() and writing the record)
//   backlog  the body was still handling an earlier record
//   wake     the body thread slept past the record
//   process  capture + render of the record
// daw_interval: the body met the nominal deadline (entry + distance between
// the two calls at the sample rate), but the DAW's calls came closer together.
enum class UnderrunCause : unsigned { dawInterval, publish, backlog, wake, process, unknown, count };

inline const char* underrunName(UnderrunCause c) noexcept {
    switch (c) {
        case UnderrunCause::dawInterval: return "daw_interval";
        case UnderrunCause::publish: return "publish";
        case UnderrunCause::backlog: return "backlog";
        case UnderrunCause::wake: return "wake";
        case UnderrunCause::process: return "process";
        case UnderrunCause::unknown:
        case UnderrunCause::count: break;
    }
    return "unknown";
}

struct UnderrunInfo {
    U atUs{};        // the entry of the call that played silence (nowUs clock)
    U pos{};         // its position
    UnderrunCause cause{UnderrunCause::unknown};
    U nominalUs{};   // distance to the supplying record at the sample rate
    U intervalUs{};  // measured distance (DAW entry times)
    U publishUs{}, backlogUs{}, wakeUs{}, processUs{};  // parts of the supplying record's time
    U bodyUs() const noexcept { return publishUs + backlogUs + wakeUs + processUs; }
};

// The largest part, once the nominal deadline was missed.
inline UnderrunCause classify(const UnderrunInfo& u) noexcept {
    if (u.bodyUs() <= u.intervalUs) return UnderrunCause::unknown;  // written in time as measured: not explained
    if (u.bodyUs() <= u.nominalUs) return UnderrunCause::dawInterval;
    UnderrunCause c = UnderrunCause::publish;
    U most = u.publishUs;
    if (u.backlogUs > most) { most = u.backlogUs; c = UnderrunCause::backlog; }
    if (u.wakeUs > most) { most = u.wakeUs; c = UnderrunCause::wake; }
    if (u.processUs > most) c = UnderrunCause::process;
    return c;
}

// BL-017: how the DAW called the plugin in the open session, from the records
// (its entry times). Report only. One writer (the backend thread); the owner
// may read at any time. The distance between two calls is held against the
// length of the first: bunched is under half of it (calls bunched together, or
// one device block split), late is over one and a half.
struct DawCalls {
    std::atomic<U> calls{}, otherSize{};      // otherSize: shorter than the block the DAW announced
    std::atomic<U> bunched{}, late{}, longestUs{};
    std::atomic<U> sendOffFrames{}, monoFrames{};  // Send off or bypassed; a one-channel track
    std::atomic<std::uint32_t> smallest{}, largest{};
    void clear() noexcept {
        for (auto* a : {&calls, &otherSize, &bunched, &late, &longestUs, &sendOffFrames, &monoFrames}) a->store(0, std::memory_order_relaxed);
        smallest.store(0, std::memory_order_relaxed);
        largest.store(0, std::memory_order_relaxed);
        lastUs_ = lastN_ = 0;
    }
    void add(U tUs, std::uint32_t n, std::uint32_t flags, unsigned maxBlock, unsigned rate) noexcept {
        const auto up = [](std::atomic<U>& a, U by = 1) { a.store(a.load(std::memory_order_relaxed) + by, std::memory_order_relaxed); };
        if (lastN_ && tUs >= lastUs_) {
            const U d = tUs - lastUs_, nominal = lastN_ * 1000000 / rate;
            if (d < nominal / 2) up(bunched);
            if (d > nominal + nominal / 2) up(late);
            if (d > longestUs.load(std::memory_order_relaxed)) longestUs.store(d, std::memory_order_relaxed);
        }
        lastUs_ = tUs;
        lastN_ = n;
        if (n != maxBlock) up(otherSize);
        if (flags & fSendOff) up(sendOffFrames, n);
        if (flags & fMonoIn) up(monoFrames, n);
        const auto s = smallest.load(std::memory_order_relaxed);
        if (!s || n < s) smallest.store(n, std::memory_order_relaxed);
        if (n > largest.load(std::memory_order_relaxed)) largest.store(n, std::memory_order_relaxed);
        up(calls);
    }

private:
    U lastUs_{}, lastN_{};
};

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
        if (r_ && pluginAlive(*r_, o_.clock())) return {kName};
        return {};
    }

    bool open(const wl::DeviceRequest& req, wl::Negotiated& actual) override {
        refusal_ = Refusal::none;
        // Before what belongs to it (BL-022): the plugin stores its rate and
        // block, then the epoch. Read last, a new epoch could come with the
        // block of the one before and nothing would notice. Read first, values
        // of a later activation end at the next pump (`restarted`).
        const U epoch = r_ ? r_->pluginEpoch.load(std::memory_order_acquire) : 0;
        if (!r_ || !pluginAlive(*r_, o_.clock())) return refuse(Refusal::noPlugin);
        if (req.firstOutput != 0 || req.firstInput != 0 || req.inputs < 0 || req.inputs > 2) return refuse(Refusal::channels);
        const unsigned rate = r_->pluginRate.load();
        bool rateOk = false;
        for (unsigned v : o_.rates) rateOk |= v != 0 && v == rate;
        // BL-055: the DAW sets the rate. An owner that asks for a certain one does
        // not get another; 0 takes the DAW's (Negotiated::rate says which).
        if (!rateOk || (req.rate && req.rate != rate)) { refusedRate_ = rate; return refuse(Refusal::rate); }
        const unsigned maxBlock = r_->pluginMaxBlock.load();
        if (maxBlock == 0 || maxBlock > kMaxBlock || maxBlock > jamroom::audio::maxFrames) return refuse(Refusal::block);
        served_ = epoch;
        rate_ = rate;
        maxBlock_ = maxBlock;
        L_ = maxBlock + std::min(o_.marginFrames, kMaxBlock);  // return-path cost: the DAW's maximum block (docs/VST3_BRIDGE_IO.md 5)
        inputs_ = req.inputs;
        actual = {double(rate), int(maxBlock), 2, true, req.inputs == 0};
        actual.inputs = req.inputs;
        actual.exactInputs = true;
        actual.bufferIsMost = true;  // what the DAW announces
        first_ = true;
        nextDueUs_ = 0;
        pastN_ = 0;
        emptyUs_ = 0;
        calls_.clear();
        faulted_.store(false);
        stallCause_.store(StallCause::none);
        lastFault_.store(wl::DeviceFault::none);
        expected_ = 0;
        underrunRun_ = 0;
        windowRecords_ = 0;
        overflowSeen_ = r_->upOverflow.load();
        lastRecordUs_ = o_.clock();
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
        r_->hostBeatUs.store(o_.clock(), std::memory_order_release);
        r_->hostState.store(hOpen, std::memory_order_release);
        return true;
    }

    bool start(wl::DeviceSink& sink) override {
        sink_ = &sink;
        sink.started(double(rate_), int(maxBlock_));
        r_->hostBeatUs.store(o_.clock(), std::memory_order_release);
        r_->hostState.store(hRunning, std::memory_order_release);
        lastRecordUs_ = o_.clock();
        if (!o_.manual) {
            run_.store(true);
            thread_ = std::thread([this] {
                if (o_.threadInit) o_.threadInit(o_.sleepData);
                while (run_.load(std::memory_order_acquire)) {
                    if (!pump()) idle();
                }
                cpuUs_.store(threadCpuUs());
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

    // Owner, after an open() that came to nothing although this backend agreed: the
    // engine cannot serve the DAW's block (APR-010). The plugin tells the user.
    void refuseBlock() noexcept { (void)refuse(Refusal::block); }

    // One pass over the up ring (the backend thread, or a test in manual
    // mode). Returns the number of records handled.
    std::size_t pump() noexcept {
        if (!r_ || !sink_) return 0;
        const U now = o_.clock();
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
            if (rd == w) {
                // Not written yet at this time (taken before the check above).
                emptyUs_ = handled ? lastRecordUs_ : now;
                break;
            }
            const U begin = o_.clock();
            const UpRecord& rec = r_->up[rd % kUpSlots];
            const U epoch = rec.epoch, pos = rec.pos, tUs = rec.tUs;  // copied: the slot is reused once upRead moves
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
            calls_.add(tUs, n, flags, maxBlock_, rate_);
            // Underruns the plugin reported (it played silence: this body was
            // late): `underrunFault` of them within 128 records stall the session.
            if (++windowRecords_ > 128) { windowRecords_ = 1; underrunRun_ = 0; }
            if (flags & fUnderrun) {
                ++underrunRun_;
                noteUnderrun();
            }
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
            if (o_.dawTime) sink_->entryTime(tUs);  // before capture/render of this callback
            if (inputs_ > 0) sink_->capture(ins, inputs_, int(n));
            float* outs[2]{out_[0], out_[1]};
            sink_->render(outs, 2, int(n));
            if (trace_) {
                const auto at = trace_->output.add(out_[0], n, 0.5f, out_[1]);
                trace_->log[wl::trace::handoff].add(wl::trace::nowNs(), devFrame, at);
            }
            const U at = expected_ + L_;
            // 4.5.5j.1: the return-path deadline. Before publishing: if the
            // plugin has already finished the call that reads `at`, this
            // output played as an underrun. Counted as late, never on time.
            const bool missed = r_->pluginPos.load(std::memory_order_acquire) > at;
            for (int c = 0; c < kChannels; ++c)
                for (std::uint32_t i = 0; i < n; ++i) r_->down[c][(at + i) & (kDownFrames - 1)] = out_[c][i];
            r_->downEnd.store(packEnd(served_, at + n), std::memory_order_release);
            expected_ += n;
            r_->hostRecords.fetch_add(1, std::memory_order_relaxed);
            // Up-path wake latency: the plugin's callback entry to now.
            const U t = o_.clock();
            wake_.add(t >= tUs ? t - tUs : 0);
            if (missed) lateRecords_.fetch_add(1, std::memory_order_relaxed);
            // Slack: time left against the nominal read time (DAW entry + L);
            // exact for fixed blocks called on time (a late DAW call shortens
            // the next interval, which only the check above sees).
            nextDueUs_ = tUs + U(double(n) * 1e6 / double(rate_));  // hybrid wake: the next record's expected entry
            past_[pastN_++ % kPast] = {pos, tUs, begin, t, emptyUs_, n};
            const U due = tUs + U(double(L_) * 1e6 / double(rate_));
            slack_.add(t > due ? 0 : due - t);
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
            if (stops) recovers = 0;  // BL-057: which came first is not known, so the Stop wins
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
    void clearWake() noexcept { wake_.clear(); wakeClearSlack(); }
    // 4.5.5j.1: time left before the return-path deadline when each record's
    // output was written (0 = missed), and the records that missed it.
    const Hist& slack() const noexcept { return slack_; }
    // 4.5.5j.1 CP3: the backend thread's CPU time (us, after stop) and waits made.
    U cpuUs() const noexcept { return cpuUs_.load(); }
    U waits() const noexcept { return waits_.load(); }
    U lateRecords() const noexcept { return lateRecords_.load(); }
    // BL-002: the underruns the plugin reported, by cause, and the first
    // kUnderrunLog of them. The backend thread writes; read after stop().
    // An underrun is reported by the next record: one on the last call is not seen.
    static constexpr std::size_t kUnderrunLog = 256;
    U underrunCount(UnderrunCause c) const noexcept { return underrunBy_[std::size_t(c)]; }
    std::size_t underrunLogged() const noexcept { return underrunLogN_; }
    const UnderrunInfo& underrun(std::size_t i) const noexcept { return underrunLog_[i]; }
    const DawCalls& dawCalls() const noexcept { return calls_; }  // BL-017: of the session open now, or the last one

private:
    // One handled record (backend thread only): what an underrun is traced back to.
    struct Past { U pos, tUs, begin, end, empty; std::uint32_t n; };
    static constexpr std::size_t kPast = 512;
    // The previous record's call played silence. Before that record's
    // successor is added: past_[pastN_ - 1] is the call, an older one its supplier.
    void noteUnderrun() noexcept {
        UnderrunInfo u;
        if (pastN_ > 0) {
            const Past& call = past_[(pastN_ - 1) % kPast];
            u.atUs = call.tUs;
            u.pos = call.pos;
            const U last = call.pos + call.n - 1;  // the last frame it needed
            for (U k = pastN_ - 1; k > 0 && pastN_ - k + 1 < kPast; --k) {
                const Past& s = past_[(k - 1) % kPast];
                if (last < s.pos + L_ || last >= s.pos + L_ + s.n) continue;
                u.nominalUs = U(double(call.pos - s.pos) * 1e6 / double(rate_));
                u.intervalUs = call.tUs > s.tUs ? call.tUs - s.tUs : 0;
                // Consecutive points in time, clamped to [entry, end] (tUs is untrusted).
                const U entry = std::min(s.tUs, s.end);
                const U seen = std::clamp(s.empty, entry, s.end);
                const U prevEnd = k > 1 ? past_[(k - 2) % kPast].end : 0;
                const U ready = std::clamp(prevEnd, seen, s.end);
                const U begin = std::clamp(s.begin, ready, s.end);
                u.publishUs = seen - entry;
                u.backlogUs = ready - seen;
                u.wakeUs = begin - ready;
                u.processUs = s.end - begin;
                u.cause = classify(u);
                break;
            }
        }
        ++underrunBy_[std::size_t(u.cause)];
        if (underrunLogN_ < kUnderrunLog) underrunLog_[underrunLogN_++] = u;
    }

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
        waits_.fetch_add(1, std::memory_order_relaxed);
        if (o_.sleepUs) o_.sleepUs(o_.sleepData, us);
        else preciseSleepUs(us);
    }
    // 4.5.5j.1 CP3: wait for the next record (backend thread; nothing handled in the last pass).
    void idle() noexcept {
        switch (o_.wake) {
            case WakeMode::poll: sleep(o_.pollUs); return;
            case WakeMode::event: {
                if (!wakeSupported(o_.wakeHandle)) { sleep(o_.pollUs); return; }
                const std::uint32_t seen = r_->upSignal.load(std::memory_order_seq_cst);
                r_->hostWaiting.store(1, std::memory_order_seq_cst);
                // Re-check after announcing the wait: a record written before
                // the store above is handled now, one after it signals.
                if (r_->upRead.load(std::memory_order_relaxed) == r_->upWrite.load(std::memory_order_seq_cst)) {
                    waits_.fetch_add(1, std::memory_order_relaxed);
                    waitSignal(*r_, o_.wakeHandle, seen, o_.eventTimeoutUs);
                }
                r_->hostWaiting.store(0, std::memory_order_relaxed);
                return;
            }
            case WakeMode::hybrid: {
                const U now = o_.clock();
                const U due = nextDueUs_ > o_.guardUs ? nextDueUs_ - o_.guardUs : 0;
                // Far from the predicted record: one timed sleep to just before it
                // (at most recordStaleUs / 4, so a stalled DAW is still detected).
                if (nextDueUs_ && due > now + o_.spinUs) sleep(std::min<U>(due - now, o_.recordStaleUs / 4));
                else sleep(o_.spinUs);
                return;
            }
        }
    }
    static U threadCpuUs() noexcept {
#ifdef _WIN32
        FILETIME c, e, k, u;
        if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return 0;
        const auto v = [](FILETIME f) { return (U(f.dwHighDateTime) << 32 | f.dwLowDateTime) / 10; };
        return v(k) + v(u);
#elif defined(__linux__)
        timespec ts{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
        return U(ts.tv_sec) * 1000000 + U(ts.tv_nsec) / 1000;
#else
        return 0;
#endif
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
    Hist wake_, slack_;
    std::atomic<U> lateRecords_{}, cpuUs_{}, waits_{};
    U nextDueUs_{};
    Past past_[kPast]{};
    U pastN_{}, emptyUs_{};
    DawCalls calls_;
    U underrunBy_[std::size_t(UnderrunCause::count)]{};
    UnderrunInfo underrunLog_[kUnderrunLog]{};
    std::size_t underrunLogN_{};
    void wakeClearSlack() noexcept { slack_.clear(); lateRecords_.store(0); }
};

// Tools and tests, after stop(): the causes, then up to `most` single underruns
// (t_ms from t0Us, nowUs clock). No names or paths.
inline std::string underrunCausesText(const HostBackend& h) {
    std::string t = "underrun_causes";
    for (unsigned c = 0; c < unsigned(UnderrunCause::count); ++c)
        t += std::string(" ") + underrunName(UnderrunCause(c)) + "=" + std::to_string(h.underrunCount(UnderrunCause(c)));
    return t + " logged=" + std::to_string(h.underrunLogged());
}
inline std::string underrunText(const UnderrunInfo& u, U t0Us) {
    char b[320];
    std::snprintf(b, sizeof b, "underrun t_ms=%.1f cause=%s daw_interval_us=%llu nominal_us=%llu body_us=%llu publish=%llu backlog=%llu wake=%llu process=%llu",
                  (double(u.atUs) - double(t0Us)) / 1e3, underrunName(u.cause), (unsigned long long)u.intervalUs, (unsigned long long)u.nominalUs,
                  (unsigned long long)u.bodyUs(), (unsigned long long)u.publishUs, (unsigned long long)u.backlogUs,
                  (unsigned long long)u.wakeUs, (unsigned long long)u.processUs);
    return b;
}
inline void printUnderruns(const HostBackend& h, U t0Us, std::size_t most = 40) {
    std::printf("%s\n", underrunCausesText(h).c_str());
    for (std::size_t i = 0; i < std::min(most, h.underrunLogged()); ++i) std::printf("%s\n", underrunText(h.underrun(i), t0Us).c_str());
}

}  // namespace jamroom::bridge
