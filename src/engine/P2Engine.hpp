// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.5c: the P2 direct AOO engine behind the existing device layer.
// Research only: not the product engine (v0.2.1 P0), no SonoBus processor,
// no UI. Loopback UDP only (127.0.0.1); no route to a configurable address.
//
//   DeviceBackend (SimDevice | ManualDevice | JuceBackend WASAPI/ASIO)
//     -> DeviceSession (reused unchanged: locked start, faults, deadline,
//        gates, timeline.publish, Audio Core = VirtualDevice personal mix)
//        capture -> InputPath (+ captured frame counter)     [device thread]
//        fill    -> FrameQueue.read(output position, n)      [device thread]
//   TX worker: InputPath.pull(B) -> aoo_source_process(tag = device time of
//              the block's first captured frame) -> UDP
//   RX worker: wakes at deviceTime(k*B) + B/4, aoo_sink_process(tag = that
//              device time) -> FrameQueue.write(block k + lead)
//
// Device time comes from DeviceTimeline/StreamClock (frames handed to the
// device against callback entry time), never from when a worker ran. Every
// open is a new timeline generation; restart joins the workers, recreates
// the AOO objects and opens the device again with output locked. Output
// opens only on an explicit Recover; nothing here reopens it.
//
// The device callback does: InputPath.capture, atomics, FrameQueue.read
// (copies), the Audio Core mix. No allocation, lock, wait, socket or log.

#include <aoo/aoo.h>
#include <aoo/aoo_pcm.h>
#include "device/DeviceSession.hpp"
#include "device/InputPath.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace jamroom::audio::p2 {

using namespace jamroom::audio::windows_lab;
using U = std::uint64_t;

// AOO/OSC time from a monotonic time in ns (any epoch; only spacing matters
// to AOO's time DLL). Same mapping as stage455b direct.cpp oscAt().
inline U oscAt(U ns) noexcept {
    return ((ns / 1000000000 + 1000) << 32) | (((ns % 1000000000) << 32) / 1000000000);
}

// ------------------------------------------------------------------ port

// One loopback UDP endpoint, non-blocking, connected to exactly one peer
// endpoint. Owned by one worker after setup.
class Port {
public:
#ifdef _WIN32
    using Sock = SOCKET;
    static constexpr Sock invalid = INVALID_SOCKET;
#else
    using Sock = int;
    static constexpr Sock invalid = -1;
#endif
    unsigned sent{}, received{}, errors{};

    Port() = default;
    Port(const Port&) = delete;
    Port& operator=(const Port&) = delete;
    ~Port() { close(); }

    bool open() noexcept {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd_ == invalid) return false;
#ifdef _WIN32
        u_long nb = 1;
        if (ioctlsocket(fd_, FIONBIO, &nb) != 0) return false;
#else
        const int fl = fcntl(fd_, F_GETFL, 0);
        if (fl < 0 || fcntl(fd_, F_SETFL, fl | O_NONBLOCK) < 0) return false;
#endif
        addr_ = {};
        addr_.sin_family = AF_INET;
        addr_.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr_);
        return ::bind(fd_, reinterpret_cast<sockaddr*>(&addr_), len) == 0 &&
               ::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr_), &len) == 0;
    }
    bool pair(const Port& peer) noexcept {
        return ::connect(fd_, reinterpret_cast<const sockaddr*>(&peer.addr_), sizeof(addr_)) == 0;
    }
    void close() noexcept {
        if (fd_ == invalid) return;
#ifdef _WIN32
        ::closesocket(fd_);
#else
        ::close(fd_);
#endif
        fd_ = invalid;
    }
    static int32_t reply(void* ctx, const char* bytes, int32_t n) {
        auto& p = *static_cast<Port*>(ctx);
        const int rc = int(::send(p.fd_, bytes, n, 0));
        if (rc == n) ++p.sent; else ++p.errors;
        return rc;
    }
    template <class Fn> void drain(Fn handle) {
        char data[4096];
        for (int i = 0; i < 64; ++i) {
            const int size = int(::recv(fd_, data, sizeof(data), 0));
            if (size < 0) {
#ifdef _WIN32
                if (WSAGetLastError() != WSAEWOULDBLOCK) ++errors;
#else
                if (errno != EAGAIN && errno != EWOULDBLOCK) ++errors;
#endif
                break;
            }
            ++received;
            handle(data, size);
        }
    }

private:
    Sock fd_{invalid};
    sockaddr_in addr_{};
};

// ------------------------------------------------------------ frame queue

// RX -> device PCM, addressed by output frame position instead of by
// callback: any callback size reads [pos, pos+n) block by block. One writer
// (RX worker), one reader (device callback). Each slot is guarded by one
// atomic word (block number << 2 | state); the reader and the writer only
// ever compare-exchange it, so neither waits and they never touch the same
// PCM at once. A write for a block the device already passed is dropped
// (late); a block the device needs that is absent reads as zeros (missing).
// Old PCM is never played: a slot only matches its own block number.
class FrameQueue {
public:
    static constexpr std::size_t slots = 16;
    enum : U { empty = 0, writing = 1, ready = 2, reading = 3 };
    enum class Write { ok, late, busy, overflow };
    struct Read {
        std::size_t present{}, missing{};
        bool ready{};  // some present frame came from a playing AOO sink
    };

    // Owner, callbacks and writer quiescent.
    void reset(std::size_t block) noexcept {
        block_ = std::clamp<std::size_t>(block, 1, maxFrames);
        for (auto& s : slot_) s.word.store(word(~U(0) >> 2, empty), std::memory_order_relaxed);
        consumed_.store(0, std::memory_order_release);
        readBlocks_ = 0;
    }
    std::size_t block() const noexcept { return block_; }

    // Writer: PCM for output frames [b*B, (b+1)*B).
    Write write(U b, const float* pcm, bool playing) noexcept {
        const U pos = b * block_;
        const U consumed = consumed_.load(std::memory_order_acquire);
        if (pos + block_ <= consumed) return Write::late;
        if (pos >= consumed + (slots - 1) * block_) return Write::overflow;
        auto& s = slot_[b % slots];
        U w = s.word.load(std::memory_order_acquire);
        if ((w & 3) == reading || (w & 3) == writing) return Write::busy;
        if (!s.word.compare_exchange_strong(w, word(b, writing), std::memory_order_acq_rel)) return Write::busy;
        std::memcpy(s.pcm.data(), pcm, block_ * sizeof(float));
        s.playing = playing;
        s.word.store(word(b, ready), std::memory_order_release);
        return Write::ok;
    }

    // Reader (device callback): output frames [pos, pos+n) into out[0..n).
    Read read(U pos, std::size_t n, float* out) noexcept {
        Read r{};
        std::size_t done = 0;
        while (done < n) {
            const U f = pos + done;
            const U b = f / block_;
            const std::size_t off = std::size_t(f - b * block_);
            const std::size_t take = std::min(n - done, block_ - off);
            auto& s = slot_[b % slots];
            U w = word(b, ready);
            if (s.word.compare_exchange_strong(w, word(b, reading), std::memory_order_acq_rel)) {
                std::memcpy(out + done, s.pcm.data() + off, take * sizeof(float));
                r.ready |= s.playing;
                s.word.store(word(b, ready), std::memory_order_release);
                r.present += take;
            } else {
                std::fill(out + done, out + done + take, 0.f);
                r.missing += take;
            }
            done += take;
        }
        consumed_.store(pos + n, std::memory_order_release);
        return r;
    }
    U consumed() const noexcept { return consumed_.load(std::memory_order_acquire); }

private:
    static U word(U b, U state) noexcept { return (b << 2) | state; }
    struct Slot {
        std::atomic<U> word{};
        std::array<float, maxFrames> pcm{};
        bool playing{};  // written before the release store of `ready`
    };
    std::array<Slot, slots> slot_{};
    std::size_t block_{256};
    std::atomic<U> consumed_{0};
    U readBlocks_{};
};
static_assert(std::atomic<U>::is_always_lock_free);

// ------------------------------------------------------------------ engine

enum class Wake { sleep, hybrid };
enum class InputSource { device, ident, tone, silence };

// P2 device clock: the DeviceTimeline.hpp DeviceClock fit (weighted least
// squares of callback entry time against device frames, exponential
// forgetting, step = 4 consecutive points > 10 ms off), with one change: axis
// steps are also detected before the first valid fit, against the nominal
// rate. DeviceClock skips that check ("the nominal rate may be far off"), so
// a schedule slip in the first 2 s (thread start, a stalled first callback)
// entered the fit as a rate error: measured -140 ppm in a 18 s loopback run
// (stage455c CP5), which made AOO resample and the TX deadline misfire. A
// device's nominal rate is within a few hundred ppm of its real rate, i.e.
// < 1 ms over the 2 s before the fit is valid, far below the 10 ms threshold.
// DeviceClock itself (shared with P0) is unchanged.
class StreamClock {
public:
    static constexpr double stepUs = DeviceClock::stepUs;
    static constexpr unsigned stepConfirm = DeviceClock::stepConfirm;
    explicit StreamClock(double horizonSec = 20, double minSpanSec = 2) noexcept : horizon_(horizonSec), minSpan_(minSpanSec) {}
    void observe(const DeviceTimeline::Point& p) noexcept {
        if (!p.generation || !p.count || !(p.nominal > 0)) return;
        if (p.generation < generation_) return;
        if (p.generation != generation_) reset(p);
        else if (p.count <= count_) return;
        count_ = p.count;
        const double x = double(p.frames), y = double(p.us);
        if (w_ && std::fabs(y - timeUs(x)) > stepUs) {  // also before the first valid fit
            if (++off_ < stepConfirm) { ++skipped_; return; }
            if (valid()) carry_ = slope();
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
    bool valid() const noexcept { return generation_ && span_ >= minSpan_ * nominal_ && cxx_ > 0; }
    double rate() const noexcept { return valid() ? 1e6 / slope() : 1e6 / carry_; }
    double timeUs(double frames) const noexcept {
        if (!w_) return 0;
        if (!valid()) return y0_ + (frames - x0_) * carry_;
        return my_ + (frames - mx_) * slope();
    }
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
        restart();
    }
    void restart() noexcept { w_ = mx_ = my_ = cxx_ = cxy_ = span_ = x0_ = y0_ = lastX_ = 0; }
    double horizon_, minSpan_;
    std::uint64_t generation_{}, count_{}, steps_{}, skipped_{};
    unsigned off_{};
    double nominal_{}, carry_{}, w_{}, mx_{}, my_{}, cxx_{}, cxy_{}, span_{}, x0_{}, y0_{}, lastX_{};
};

// One worker's AOO tag axis. AOO's time DLL uses only the spacing of the
// tags (time constant of seconds), so the tags integrate the fitted block
// period: tag(s) = tag(s-1) + B / rate, starting at the device time of the
// first block. The DeviceClock offset is refined on every callback and when
// its fit becomes valid; feeding that offset in directly made the DLL read
// each refinement as a rate change (measured: ~120 ppm delay drift for
// seconds, CP3 notes). An axis step (schedule slip) never reaches the tags;
// it shows up as missing frames. Rate changes reach AOO, so device drift
// stays visible to its resampler.
struct TagAxis {
    double last{};
    bool has{};
    double tag(double firstDeviceUs, double blockFrames, double rateHz) noexcept {
        last = has ? last + blockFrames * 1e6 / rateHz : firstDeviceUs;
        has = true;
        return last;
    }
};

struct P2Config {
    unsigned block{256};      // AOO block B (frames)
    unsigned lead{2};         // blocks between RX tick k and its output slot (Q + 1)
    int aooBufferMs{10};      // AOO sink buffer, as stage455b dual (n=256: 10)
    int aooId{1};
    double rxPhase{0.25};     // RX tick at deviceTime(k*B) + phase * period
    bool zeroLateTx{true};    // a TX block handled after its deadline is sent as zeros
    Wake wake{Wake::sleep};   // RX wait (stage455b dual default; hybrid yields: 134 % CPU on 4 cores, CP5)
    InputSource input{InputSource::device};
    U seed{1001};             // ident seed (synthetic input)
    float amp{0.1f};          // synthetic level (linear; 0.1 = -20 dBFS peak)
    double hz{375};           // tone frequency
    // Research comparison only: tag spacing at the nominal rate (no fitted
    // rate). Default: the fitted device rate.
    bool nominalTags{false};
};

// Lock-free counters: one writer each, read by the owner.
struct P2Stats {
    // device thread
    std::atomic<U> callbacks{}, framesMissing{}, framesPresent{}, maxCallback{}, minCallback{~U(0)}, notReady{}, partial{};
    std::atomic<U> captureFrames{}, captureDropped{};
    // TX worker
    std::atomic<U> txBlocks{}, txZero{}, txLate{}, txEnqueueFail{}, txNoClock{};
    // RX worker
    std::atomic<U> rxTicks{}, rxPlaying{}, rxLate{}, rxBusy{}, rxOverflow{}, rxWakeLateMaxUs{}, rxNoClock{};
    std::atomic<U> clockSteps{}, clockSkipped{};
    void reset() {
        for (auto* a : {&callbacks, &notReady, &partial, &framesMissing, &framesPresent, &maxCallback, &captureFrames, &captureDropped,
                        &txBlocks, &txZero, &txLate, &txEnqueueFail, &txNoClock, &rxTicks, &rxPlaying, &rxLate,
                        &rxBusy, &rxOverflow, &rxWakeLateMaxUs, &rxNoClock, &clockSteps, &clockSkipped})
            a->store(0);
        minCallback.store(~U(0));
    }
};

// Worker wait: until `us` on the engine clock. Injectable for virtual time.
struct Sleeper {
    void* data{};
    void (*until)(void*, U us, Wake wake){};
};

inline U steadyUs(void*) noexcept { return trace::nowNs() / 1000; }
inline void steadySleep(void*, U us, Wake wake) {
    const auto at = std::chrono::steady_clock::time_point(std::chrono::microseconds(us));
    if (wake == Wake::sleep) { std::this_thread::sleep_until(at); return; }
    for (;;) {  // hybrid, as the P0 SimDevice: sleep while > 1.5 ms away, then yield
        const U now = steadyUs(nullptr);
        if (now >= us) return;
        if (us - now > 1500) std::this_thread::sleep_for(std::chrono::microseconds(500));
        else std::this_thread::yield();
    }
}

class P2Engine {
public:
    P2Engine(DeviceBackend& backend, P2Config cfg, MonotonicClock clock = {nullptr, steadyUs},
             Sleeper sleeper = {nullptr, steadySleep})
        : cfg_(cfg), clock_(clock), sleeper_(sleeper), input_(clock.now),
          session_(backend, clock, SourceFeed{this, &P2Engine::fillThunk, &P2Engine::resetThunk}) {
        cfg_.block = std::clamp<unsigned>(cfg_.block, 16, unsigned(maxFrames));
        cfg_.lead = std::max(1u, cfg_.lead);
        queue_.reset(cfg_.block);
        input_.setInputOpen(true);
        session_.setTimeline(&timeline_);
        ports_ = tx_.open() && rx_.open();
    }
    ~P2Engine() { close(); }
    P2Engine(const P2Engine&) = delete;
    P2Engine& operator=(const P2Engine&) = delete;

    // Owner. Loopback pairing: this engine's TX to the peer's RX and back.
    bool connect(P2Engine& peer) noexcept {
        return ports_ && peer.ports_ && tx_.pair(peer.rx_) && rx_.pair(peer.tx_);
    }

    // Owner. Opens the device (output locked) and sets up fresh AOO objects.
    // Workers are not started: start() (threads) or the step API (tests).
    OpenError open(const DeviceRequest& request) {
        if (running_) return OpenError::busy;
        freeAoo();
        if (request.inputs > 0 && cfg_.input == InputSource::device) {
            input_.configure(1);
            session_.setCapture(CaptureFeed{this, &P2Engine::captureThunk, nullptr, nullptr});
        } else {
            session_.setCapture(CaptureFeed{});
        }
        request_ = request;
        const auto e = session_.open(request);
        if (e != OpenError::none) return e;
        rate_ = session_.negotiated().rate;
        if (!setupAoo()) {
            session_.close();
            return OpenError::prepare;
        }
        resetWorkers();
        return OpenError::none;
    }
    void start() {
        if (running_ || session_.state() != DeviceState::open) return;
        quit_.store(false);
        running_ = true;
        txThread_ = std::thread([this] { txWorker(); });
        rxThread_ = std::thread([this] { rxWorker(); });
    }
    void stopWorkers() {
        quit_.store(true);
        if (txThread_.joinable()) txThread_.join();
        if (rxThread_.joinable()) rxThread_.join();
        running_ = false;
    }
    void close() {
        stopWorkers();
        session_.close();
        freeAoo();
    }
    // Explicit only: new generation, new AOO objects, output locked again.
    OpenError restart() {
        const bool was = running_;
        stopWorkers();
        session_.close();
        const auto e = open(request_);
        if (e == OpenError::none && was) start();
        return e;
    }
    // Owner, periodically: faults become a closed device (no reopen).
    DeviceState service() noexcept { return session_.service(); }

    // ---- owner control (Audio Core and send permission)
    Authority authority() const noexcept { return session_.authority(); }
    bool heartbeat() noexcept {
        input_.renew(clock_.now(nullptr));
        return session_.heartbeat(session_.authority());
    }
    Result submitRecover(U id) noexcept {
        Command c{};
        c.authority = session_.authority();
        c.kind = CommandKind::recover;
        c.id = id;
        c.explicitRecovery = true;
        c.safetyRevision = session_.revision();
        return session_.submit(c);
    }
    bool poll(Result& r) noexcept { return session_.poll(r); }
    bool enableSend() noexcept { return input_.enable(); }
    // Emergency Stop: send off, output stopped. Never resumes by itself.
    bool emergencyStop() noexcept {
        input_.disable(SendOff::emergencyStop);
        return session_.stop(session_.authority());
    }
    bool revoke() noexcept { return session_.revoke(session_.authority()); }

    DeviceSession& session() noexcept { return session_; }
    InputPath& input() noexcept { return input_; }
    const P2Stats& stats() const noexcept { return stats_; }
    const P2Config& config() const noexcept { return cfg_; }
    double rate() const noexcept { return rate_; }
    const Port& txPort() const noexcept { return tx_; }
    const Port& rxPort() const noexcept { return rx_; }
    U generation() const noexcept { return generation_; }
    // Worker thread setup (before start), e.g. Windows MMCSS "Pro Audio".
    // Returns 1 if applied; counted in threadInitOk.
    void setThreadInit(int (*f)()) noexcept { threadInit_ = f; }
    unsigned threadInitOk() const noexcept { return threadInitOk_.load(); }
    // Research trace (before open): enqueue, produced logs and produced PCM.
    void setTrace(trace::Trace* t) noexcept {
        trace_ = t;
        if (t) input_.setTrace(&t->log[trace::ring], &t->log[trace::pull]);
        session_.setTraceCore(t ? &t->log[trace::core] : nullptr);
    }

    // ---- step API (workers call these; the deterministic test calls them
    // directly on one thread). Each step does no waiting.
    // TX: send every complete captured block. Returns blocks sent.
    unsigned txStep() {
        tx_.drain([&](char* x, int l) { aoo_source_handle_message(src_, x, l, &tx_, Port::reply); });
        unsigned sentNow = 0;
        if (observe(txClock_)) {
            const U P = periodUs();
            while (txSent_ < captured_.load(std::memory_order_acquire) / cfg_.block) {
                const U s = txSent_;
                const U big = std::max<U>(stats_.maxCallback.load(std::memory_order_relaxed), cfg_.block);
                const U endFrame = (s + 1) * cfg_.block;
                // Deadline: the device time of the block's end plus the excess
                // of the largest callback over B. For callbacks of B frames this
                // is one period after the completing callback began (stage455b
                // due(s+1)); larger callbacks complete blocks later. A block
                // handled after it is stale and sent as zeros (never late PCM).
                (void)P;
                const double deadline = txClock_.timeUs(double(endFrame + big - cfg_.block));
                float buf[maxFrames];
                float* in[]{buf};
                U token{};
                input_.pull(in, cfg_.block, &token);
                const U now = clock_.now(nullptr);
                const bool late = cfg_.zeroLateTx && double(now) >= deadline;
                const bool on = !late && input_.sendAllowed(token, now);
                if (!on) std::fill(buf, buf + cfg_.block, 0.f);
                stats_.txLate.fetch_add(late, std::memory_order_relaxed);
                stats_.txZero.fetch_add(!on, std::memory_order_relaxed);
                const double tagUs = txAxis_.tag(txClock_.timeUs(double(s * cfg_.block)), double(cfg_.block), tagRate(txClock_));
                const U tagNs = U(std::llround(tagUs * 1000.0));
                const float* send[]{buf};
                if (!aoo_source_process(src_, send, int32_t(cfg_.block), oscAt(tagNs)))
                    stats_.txEnqueueFail.fetch_add(1, std::memory_order_relaxed);
                else if (trace_ && on) trace_->log[trace::enqueue].add(trace::nowNs(), input_.lastPullFrame(), 0);
                for (int j = 0; j < 64 && aoo_source_send(src_); ++j) {}
                ++txSent_;
                ++sentNow;
                stats_.txBlocks.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (captured_.load(std::memory_order_relaxed)) {
            stats_.txNoClock.fetch_add(1, std::memory_order_relaxed);
        }
        aoo_source_handle_events(src_, [](void*, const aoo_event**, int32_t) -> int32_t { return 1; }, nullptr);
        return sentNow;
    }
    // RX: run tick k if due. Returns 0 if a tick ran, else the engine-clock
    // time (us) of the next tick (1: no device time yet).
    U rxStep() {
        rx_.drain([&](char* x, int l) { aoo_sink_handle_message(sink_, x, l, &rx_, Port::reply); });
        if (!observe(rxClock_)) {
            stats_.rxNoClock.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }
        if (!rxStarted_) {
            DeviceTimeline::Point p{};
            timeline_.read(p);
            rxK_ = p.frames / cfg_.block + 1;  // first tick still ahead of the device
            rxStarted_ = true;
        }
        const double due = rxClock_.timeUs(double(rxK_ * cfg_.block)) + cfg_.rxPhase * double(periodUs());
        const U now = clock_.now(nullptr);
        if (double(now) < due) return std::max<U>(2, U(std::ceil(due)));
        const U wakeLate = U(double(now) - due);
        if (wakeLate > stats_.rxWakeLateMaxUs.load(std::memory_order_relaxed))
            stats_.rxWakeLateMaxUs.store(wakeLate, std::memory_order_relaxed);
        float pcm[maxFrames];
        float* out[]{pcm};
        const double tagUs = rxAxis_.tag(due, double(cfg_.block), tagRate(rxClock_));
        const bool playing = aoo_sink_process(sink_, out, int32_t(cfg_.block), oscAt(U(std::llround(tagUs * 1000.0)))) > 0;
        if (!playing) std::fill(pcm, pcm + cfg_.block, 0.f);
        stats_.rxPlaying.fetch_add(playing, std::memory_order_relaxed);
        if (trace_) trace_->log[trace::produced].add(trace::nowNs(), rxK_, trace_->produced.add(pcm, cfg_.block));
        switch (queue_.write(rxK_ + cfg_.lead, pcm, playing)) {
        case FrameQueue::Write::ok: break;
        case FrameQueue::Write::late: stats_.rxLate.fetch_add(1, std::memory_order_relaxed); break;
        case FrameQueue::Write::busy: stats_.rxBusy.fetch_add(1, std::memory_order_relaxed); break;
        case FrameQueue::Write::overflow: stats_.rxOverflow.fetch_add(1, std::memory_order_relaxed); break;
        }
        aoo_sink_send(sink_);
        aoo_sink_handle_events(sink_, [](void*, const aoo_event**, int32_t) -> int32_t { return 1; }, nullptr);
        ++rxK_;
        stats_.rxTicks.fetch_add(1, std::memory_order_relaxed);
        stats_.clockSteps.store(rxClock_.steps(), std::memory_order_relaxed);
        stats_.clockSkipped.store(rxClock_.skipped(), std::memory_order_relaxed);
        return 0;
    }
    // Device-clock estimate seen by the RX worker (owner reads after join).
    const StreamClock& rxClock() const noexcept { return rxClock_; }
    U rxTick() const noexcept { return rxK_; }
    U txSent() const noexcept { return txSent_; }
    U periodUs() const noexcept { return U(double(cfg_.block) * 1e6 / (rate_ > 0 ? rate_ : 48000.0)); }

private:
    // Tag rate: the fitted device rate, or the nominal one (comparison mode).
    double tagRate(const StreamClock& c) const noexcept { return cfg_.nominalTags ? rate_ : c.rate(); }
    bool observe(StreamClock& c) noexcept {
        DeviceTimeline::Point p{};
        if (timeline_.read(p)) c.observe(p);
        return c.generation() != 0 && c.generation() == generation_;
    }
    void resetWorkers() {
        generation_ = timeline_.read(lastPoint_) ? lastPoint_.generation : generation_ + 1;
        txClock_ = StreamClock{};
        rxClock_ = StreamClock{};
        txAxis_ = TagAxis{};
        rxAxis_ = TagAxis{};
        txSent_ = 0;
        rxK_ = 0;
        rxStarted_ = false;
    }
    bool setupAoo() {
        src_ = aoo_source_new(cfg_.aooId);
        sink_ = aoo_sink_new(cfg_.aooId);
        if (!src_ || !sink_) return false;
        aoo_format_pcm f{};
        f.header.codec = AOO_CODEC_PCM;
        f.header.samplerate = int32_t(rate_);
        f.header.nchannels = 1;
        f.header.blocksize = int32_t(cfg_.block);
        f.bitdepth = AOO_PCM_INT16;
        int dyn = 1;
        return aoo_source_setup(src_, int32_t(rate_), int32_t(cfg_.block), 1) &&
               aoo_source_set_format(src_, &f.header) &&
               aoo_source_set_option(src_, aoo_opt_dynamic_resampling, &dyn, sizeof(dyn)) &&
               aoo_source_set_packetsize(src_, 600) && aoo_source_add_sink(src_, &tx_, 1, Port::reply) &&
               aoo_sink_setup(sink_, int32_t(rate_), int32_t(cfg_.block), 1) &&
               aoo_sink_set_buffersize(sink_, cfg_.aooBufferMs) &&
               aoo_sink_set_option(sink_, aoo_opt_dynamic_resampling, &dyn, sizeof(dyn)) && aoo_source_start(src_);
    }
    void freeAoo() noexcept {
        if (src_) aoo_source_free(src_);
        if (sink_) aoo_sink_free(sink_);
        src_ = nullptr;
        sink_ = nullptr;
    }
    void initThread() noexcept {
        if (threadInit_ && threadInit_() == 1) threadInitOk_.fetch_add(1);
    }
    void txWorker() {
        initThread();
        while (!quit_.load(std::memory_order_relaxed)) {
            txStep();
            sleeper_.until(sleeper_.data, clock_.now(nullptr) + 50, Wake::sleep);
        }
    }
    void rxWorker() {
        initThread();
        while (!quit_.load(std::memory_order_relaxed)) {
            const U next = rxStep();
            if (next == 0) continue;
            const U now = clock_.now(nullptr);
            // No device time yet: poll. Otherwise wait for the tick, at most 5 ms
            // per wait so quit is seen promptly.
            const U until = next == 1 ? now + 500 : std::min(next, now + 5000);
            sleeper_.until(sleeper_.data, until, cfg_.wake);
        }
    }

    // ---- device thread
    static void captureThunk(void* p, const float* const* ins, int ch, std::size_t n) noexcept {
        static_cast<P2Engine*>(p)->capture(ins, ch, n);
    }
    void capture(const float* const* ins, int ch, std::size_t n) noexcept {
        if (!ins || !n) {  // DeviceSession's "not captured" marker: no frames this callback
            stats_.captureDropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        input_.capture(ins, ch, n);
        captured_.fetch_add(n, std::memory_order_release);
        stats_.captureFrames.fetch_add(n, std::memory_order_relaxed);
    }
    static void fillThunk(void* p, Packet& packet, std::size_t n) noexcept { static_cast<P2Engine*>(p)->fill(packet, n); }
    void fill(Packet& packet, std::size_t n) noexcept {
        lastCallback_.store(n, std::memory_order_relaxed);
        if (cfg_.input != InputSource::device) synth(n);
        const auto r = queue_.read(packet.stamp.firstFrame, n, packet.a.data());
        packet.readyA = r.present > 0 && r.ready;
        packet.whoA = 1;
        stats_.notReady.fetch_add(!packet.readyA, std::memory_order_relaxed);
        stats_.partial.fetch_add(r.present && r.missing, std::memory_order_relaxed);
        stats_.callbacks.fetch_add(1, std::memory_order_relaxed);
        stats_.framesMissing.fetch_add(r.missing, std::memory_order_relaxed);
        stats_.framesPresent.fetch_add(r.present, std::memory_order_relaxed);
        if (n > stats_.maxCallback.load(std::memory_order_relaxed)) stats_.maxCallback.store(n, std::memory_order_relaxed);
        if (n < stats_.minCallback.load(std::memory_order_relaxed)) stats_.minCallback.store(n, std::memory_order_relaxed);
    }
    // Synthetic input (no capture endpoint): generated on the device thread
    // at the device's pace, so it has the device clock like captured input.
    void synth(std::size_t n) noexcept {
        float buf[maxFrames];
        for (std::size_t i = 0; i < n; ++i) {
            const U f = synthFrame_ + i;
            float v = 0.f;
            if (cfg_.input == InputSource::ident) v = trace::ident(cfg_.seed, f, cfg_.amp);
            else if (cfg_.input == InputSource::tone)
                v = float(cfg_.amp * std::sin(2 * 3.14159265358979323846 * cfg_.hz * double(f % 48000) / 48000.0));
            buf[i] = v;
        }
        synthFrame_ += n;
        const float* ins[]{buf};
        capture(ins, 1, n);
    }
    static void resetThunk(void* p) noexcept { static_cast<P2Engine*>(p)->resetDevice(); }
    void resetDevice() noexcept {  // DeviceSession::open, callbacks quiescent
        queue_.reset(cfg_.block);
        input_.reset();
        captured_.store(0, std::memory_order_release);
        lastCallback_.store(cfg_.block, std::memory_order_relaxed);
        synthFrame_ = 0;
    }

    P2Config cfg_;
    MonotonicClock clock_;
    Sleeper sleeper_;
    InputPath input_;
    FrameQueue queue_;
    DeviceTimeline timeline_;
    DeviceSession session_;
    DeviceRequest request_{};
    Port tx_, rx_;
    bool ports_{};
    aoo_source* src_{};
    aoo_sink* sink_{};
    double rate_{48000};
    trace::Trace* trace_{};
    P2Stats stats_;
    // device thread
    std::atomic<U> captured_{0}, lastCallback_{256};
    U synthFrame_{};
    // owner / workers (workers own their part while running)
    std::thread txThread_, rxThread_;
    std::atomic<bool> quit_{false};
    bool running_{};
    int (*threadInit_)(){};
    std::atomic<unsigned> threadInitOk_{0};
    U generation_{};
    DeviceTimeline::Point lastPoint_{};
    StreamClock txClock_, rxClock_;  // TX and RX worker, one each
    TagAxis txAxis_, rxAxis_;
    U txSent_{}, rxK_{};
    bool rxStarted_{};
};

}  // namespace jamroom::audio::p2
