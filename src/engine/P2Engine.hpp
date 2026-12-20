// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.5c: the P2 direct AOO engine behind the existing device layer.
// Stage 4.5.5d: participant slots (docs/MULTIPEER.md). One AOO source sends
// each block once to every active slot's address; each slot has its own AOO
// sink, FrameQueue, statistics and Audio Core source (personal mix). One TX
// and one RX worker serve all slots.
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
#include <memory>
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

// One loopback UDP endpoint, non-blocking, unconnected (Stage 4.5.5d: it
// sends to and receives from several peers; the sender's address selects the
// participant slot). Owned by one worker after setup.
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
    std::uint64_t sentBytes{}, receivedBytes{};  // 4.5.5d: payload bytes (network throughput)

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
    const sockaddr_in& address() const noexcept { return addr_; }
    static bool same(const sockaddr_in& a, const sockaddr_in& b) noexcept {
        return a.sin_port == b.sin_port && a.sin_addr.s_addr == b.sin_addr.s_addr;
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
    // AOO endpoint: this port, sending to one peer address.
    struct Endpoint {
        Port* port{};
        sockaddr_in to{};
    };
    static int32_t reply(void* ctx, const char* bytes, int32_t n) {
        auto& e = *static_cast<Endpoint*>(ctx);
        auto& p = *e.port;
        const int rc = int(::sendto(p.fd_, bytes, n, 0, reinterpret_cast<const sockaddr*>(&e.to), sizeof(e.to)));
        if (rc == n) { ++p.sent; p.sentBytes += std::uint64_t(n); } else ++p.errors;
        return rc;
    }
    // handle(data, size, sender address)
    template <class Fn> void drain(Fn handle) {
        char data[4096];
        for (int i = 0; i < 64; ++i) {
            sockaddr_in from{};
            socklen_t len = sizeof(from);
            const int size = int(::recvfrom(fd_, data, sizeof(data), 0, reinterpret_cast<sockaddr*>(&from), &len));
            if (size < 0) {
#ifdef _WIN32
                if (WSAGetLastError() != WSAEWOULDBLOCK) ++errors;
#else
                if (errno != EAGAIN && errno != EWOULDBLOCK) ++errors;
#endif
                break;
            }
            ++received;
            receivedBytes += std::uint64_t(size);
            handle(data, size, from);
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
// Old PCM is never played: a slot only matches its own block number and
// (Stage 4.5.5d) the incarnation it was written for, so a reused participant
// slot never plays the previous participant's blocks.
class FrameQueue {
public:
    static constexpr std::size_t slots = 16;
    static constexpr U blockMask = (U(1) << 46) - 1;
    enum : U { empty = 0, writing = 1, ready = 2, reading = 3 };
    enum class Write { ok, late, busy, overflow };
    struct Read {
        std::size_t present{}, missing{};
        bool ready{};  // some present frame came from a playing AOO sink
    };

    // Owner, callbacks and writer quiescent.
    void reset(std::size_t block) noexcept {
        block_ = std::clamp<std::size_t>(block, 1, maxFrames);
        for (auto& s : slot_) s.word.store(word(blockMask, 0xFFFF, empty), std::memory_order_relaxed);
        consumed_.store(0, std::memory_order_release);
        readBlocks_ = 0;
    }
    std::size_t block() const noexcept { return block_; }

    // Writer: PCM for output frames [b*B, (b+1)*B).
    // `ahead`: frames between the device's read position and this block's
    // start (queue occupancy at write time; 0 if late).
    Write write(U b, const float* pcm, bool playing, U inc = 0, U* ahead = nullptr) noexcept {
        const U pos = b * block_;
        const U consumed = consumed_.load(std::memory_order_acquire);
        if (ahead) *ahead = pos > consumed ? pos - consumed : 0;
        if (pos + block_ <= consumed) return Write::late;
        if (pos >= consumed + (slots - 1) * block_) return Write::overflow;
        auto& s = slot_[b % slots];
        U w = s.word.load(std::memory_order_acquire);
        if ((w & 3) == reading || (w & 3) == writing) return Write::busy;
        if (!s.word.compare_exchange_strong(w, word(b, inc, writing), std::memory_order_acq_rel)) return Write::busy;
        std::memcpy(s.pcm.data(), pcm, block_ * sizeof(float));
        s.playing = playing;
        s.word.store(word(b, inc, ready), std::memory_order_release);
        return Write::ok;
    }

    // Reader (device callback): output frames [pos, pos+n) into out[0..n).
    Read read(U pos, std::size_t n, float* out, U inc = 0) noexcept {
        Read r{};
        std::size_t done = 0;
        while (done < n) {
            const U f = pos + done;
            const U b = f / block_;
            const std::size_t off = std::size_t(f - b * block_);
            const std::size_t take = std::min(n - done, block_ - off);
            auto& s = slot_[b % slots];
            U w = word(b, inc, ready);
            if (s.word.compare_exchange_strong(w, word(b, inc, reading), std::memory_order_acq_rel)) {
                std::memcpy(out + done, s.pcm.data() + off, take * sizeof(float));
                r.ready |= s.playing;
                s.word.store(word(b, inc, ready), std::memory_order_release);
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
    // Reader, for a slot it does not read (vacant participant): the device
    // position still advances, so a later writer is neither late nor overflowing.
    void skip(U end) noexcept { consumed_.store(end, std::memory_order_release); }
    U consumed() const noexcept { return consumed_.load(std::memory_order_acquire); }

private:
    static U word(U b, U inc, U state) noexcept { return ((inc & 0xFFFF) << 48) | ((b & blockMask) << 2) | state; }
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
    // Stage 4.5.5d: participant slots = Audio Core sources of the personal
    // mix (1..packetSources). 1 is the Stage 4.5.5c one-peer engine.
    unsigned peers{1};
};

// Lock-free counters: one writer each, read by the owner.
struct P2Stats {
    // device thread
    std::atomic<U> callbacks{}, framesMissing{}, framesPresent{}, maxCallback{}, minCallback{~U(0)}, notReady{}, partial{};
    std::atomic<U> captureFrames{}, captureDropped{};
    // TX worker
    std::atomic<U> txBlocks{}, txZero{}, txLate{}, txEnqueueFail{}, txNoClock{}, txUnknown{};
    // RX worker
    std::atomic<U> rxTicks{}, rxPlaying{}, rxLate{}, rxBusy{}, rxOverflow{}, rxWakeLateMaxUs{}, rxNoClock{};
    std::atomic<U> clockSteps{}, clockSkipped{};
    std::atomic<U> rxUnknown{}, rxTickMaxUs{}, rxTickSumUs{};  // 4.5.5d: drops from unknown senders, tick cost
    void reset() {
        for (auto* a : {&callbacks, &notReady, &partial, &framesMissing, &framesPresent, &maxCallback, &captureFrames, &captureDropped,
                        &txBlocks, &txZero, &txLate, &txEnqueueFail, &txNoClock, &txUnknown, &rxTicks, &rxPlaying, &rxLate,
                        &rxBusy, &rxOverflow, &rxWakeLateMaxUs, &rxNoClock, &clockSteps, &clockSkipped, &rxUnknown,
                        &rxTickMaxUs, &rxTickSumUs})
            a->store(0);
        minCallback.store(~U(0));
    }
};

// Stage 4.5.5d: one participant slot's counters (one writer each).
struct PeerStats {
    // device thread
    std::atomic<U> callbacks{}, notReady{}, framesPresent{}, framesMissing{};
    // RX worker
    std::atomic<U> ticks{}, playing{}, late{}, busy{}, overflow{}, aheadSum{}, aheadMin{~U(0)}, aheadMax{}, aheadN{};
    void reset() {
        for (auto* a : {&callbacks, &notReady, &framesPresent, &framesMissing, &ticks, &playing, &late, &busy, &overflow,
                        &aheadSum, &aheadMax, &aheadN})
            a->store(0);
        aheadMin.store(~U(0));
    }
};

enum class PeerState : U { vacant = 0, active = 1, removing = 2 };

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
    static constexpr std::size_t maxPeers = packetSources;

    P2Engine(DeviceBackend& backend, P2Config cfg, MonotonicClock clock = {nullptr, steadyUs},
             Sleeper sleeper = {nullptr, steadySleep})
        : cfg_(cfg), clock_(clock), sleeper_(sleeper), input_(clock.now),
          session_(backend, clock, SourceFeed{this, &P2Engine::fillThunk, &P2Engine::resetThunk}),
          slots_(std::make_unique<std::array<Slot, maxPeers>>()) {
        cfg_.block = std::clamp<unsigned>(cfg_.block, 16, unsigned(maxFrames));
        cfg_.lead = std::max(1u, cfg_.lead);
        cfg_.peers = std::clamp<unsigned>(cfg_.peers, 1, unsigned(maxPeers));
        session_.setSources(cfg_.peers);
        for (auto& sl : *slots_) sl.queue.reset(cfg_.block);
        input_.setInputOpen(true);
        session_.setTimeline(&timeline_);
        ports_ = tx_.open() && rx_.open();
    }
    ~P2Engine() { close(); }
    P2Engine(const P2Engine&) = delete;
    P2Engine& operator=(const P2Engine&) = delete;

    // ---- participants (owner thread). Loopback only: the peer is another
    // engine in this process; its TX and RX sockets are the slot's addresses.
    // Returns the slot, or -1 (no vacant slot, ports not open).
    int addPeer(const P2Engine& peer, U peerId) {
        if (!ports_ || !peer.ports_) return -1;
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            const U c = sl.ctl.load(std::memory_order_acquire);
            if (PeerState(c & 3) != PeerState::vacant) continue;
            sl.peerRx = peer.rx_.address();  // where our source sends
            sl.peerTx = peer.tx_.address();  // where the peer's source sends from
            sl.peerId = peerId;
            sl.who.store(++nextWho_, std::memory_order_relaxed);
            sl.stats.reset();
            if (open_ && !sl.sink && !makeSink(sl)) return -1;
            sl.ctl.store((((c >> 2) + 1) << 2) | U(PeerState::active), std::memory_order_release);
            return int(i);
        }
        return -1;
    }
    // Stage 4.5.5c compatibility: one peer.
    bool connect(P2Engine& peer) noexcept { return addPeer(peer, 1) >= 0; }
    // The slot stops playing from the next device callback; the workers let
    // go of it at their next step. reap() frees it.
    bool removePeer(int slot) noexcept {
        if (slot < 0 || unsigned(slot) >= cfg_.peers) return false;
        auto& sl = (*slots_)[std::size_t(slot)];
        const U c = sl.ctl.load(std::memory_order_acquire);
        if (PeerState(c & 3) != PeerState::active) return false;
        sl.ctl.store((((c >> 2) + 1) << 2) | U(PeerState::removing), std::memory_order_release);
        return true;
    }
    // Frees removed slots both workers have let go of (or all, when no
    // worker can run). Returns slots still waiting.
    unsigned reap() noexcept {
        unsigned waiting = 0;
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            const U c = sl.ctl.load(std::memory_order_acquire);
            if (PeerState(c & 3) != PeerState::removing) continue;
            const U e = c >> 2;
            const bool idle = !open_;
            if (!idle && (sl.txAck.load(std::memory_order_acquire) != e || sl.rxAck.load(std::memory_order_acquire) != e)) {
                ++waiting;
                continue;
            }
            if (sl.sink) aoo_sink_free(sl.sink);
            sl.sink = nullptr;
            sl.ctl.store((e << 2) | U(PeerState::vacant), std::memory_order_release);
        }
        return waiting;
    }
    PeerState peerState(unsigned slot) const noexcept {
        return slot < maxPeers ? PeerState((*slots_)[slot].ctl.load(std::memory_order_acquire) & 3) : PeerState::vacant;
    }
    U peerWho(unsigned slot) const noexcept { return slot < maxPeers ? (*slots_)[slot].who.load(std::memory_order_relaxed) : 0; }
    U peerId(unsigned slot) const noexcept { return slot < maxPeers ? (*slots_)[slot].peerId : 0; }
    const PeerStats& peerStats(unsigned slot) const noexcept { return (*slots_)[slot % maxPeers].stats; }
    unsigned peerSlots() const noexcept { return cfg_.peers; }
    // The Audio Core source currently playing the slot's participant, once
    // the device has taken it over (renewed for a new participant); false
    // before that. Mix commands sent to an older handle are refused
    // (staleSource), never applied to another participant.
    bool peerSource(unsigned slot, SourceHandle& h) const noexcept {
        const U who = peerWho(slot);
        if (!who || peerState(slot) != PeerState::active || session_.whoOf(slot) != who) return false;
        h = session_.source(slot);
        return h.incarnation && session_.whoOf(slot) == who;
    }
    // Personal mix of one participant through EngineControl (gain 0..1,
    // pan -1..1, mute). Rejected if the participant's source is not current.
    Result submitMix(U id, unsigned slot, CommandKind kind, float value, bool muted = false) noexcept {
        Command c{};
        c.authority = session_.authority();
        c.kind = kind;
        c.id = id;
        c.value = value;
        c.muted = muted;
        if (!peerSource(slot, c.source)) {
            Result r{};
            r.command = c;
            r.reason = Reason::staleSource;
            return r;
        }
        return session_.submit(c);
    }
    Result submitState(U id) noexcept {
        Command c{};
        c.authority = session_.authority();
        c.kind = CommandKind::state;
        c.id = id;
        return session_.submit(c);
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
            freeAoo();
            return OpenError::prepare;
        }
        open_ = true;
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
    const DeviceSession& session() const noexcept { return session_; }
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
    // Research trace (before open): enqueue, produced logs and produced PCM
    // (produced: slot 0 only).
    void setTrace(trace::Trace* t) noexcept {
        trace_ = t;
        if (t) input_.setTrace(&t->log[trace::ring], &t->log[trace::pull]);
        session_.setTraceCore(t ? &t->log[trace::core] : nullptr);
    }

    // ---- step API (workers call these; the deterministic test calls them
    // directly on one thread). Each step does no waiting.
    // TX: send every complete captured block. Returns blocks sent.
    unsigned txStep() {
        if (!open_) return 0;  // closed: no AOO objects
        syncTx();
        tx_.drain([&](char* x, int l, const sockaddr_in& from) {
            for (unsigned i = 0; i < cfg_.peers; ++i) {
                auto& sl = (*slots_)[i];
                if (sl.txAdded && Port::same(sl.txEp.to, from)) {
                    aoo_source_handle_message(src_, x, l, &sl.txEp, Port::reply);
                    return;
                }
            }
            stats_.txUnknown.fetch_add(1, std::memory_order_relaxed);  // not an approved peer: dropped
        });
        unsigned sentNow = 0;
        if (observe(txClock_)) {
            while (txSent_ < captured_.load(std::memory_order_acquire) / cfg_.block) {
                const U s = txSent_;
                const U big = std::max<U>(stats_.maxCallback.load(std::memory_order_relaxed), cfg_.block);
                const U endFrame = (s + 1) * cfg_.block;
                // Deadline: the device time of the block's end plus the excess
                // of the largest callback over B. For callbacks of B frames this
                // is one period after the completing callback began (stage455b
                // due(s+1)); larger callbacks complete blocks later. A block
                // handled after it is stale and sent as zeros (never late PCM).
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
                // Encoded once; aoo_source_send sends the packet to every sink.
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
        if (!open_) return 1;  // closed: no AOO objects
        syncRx();
        rx_.drain([&](char* x, int l, const sockaddr_in& from) {
            for (unsigned i = 0; i < cfg_.peers; ++i) {
                auto& sl = (*slots_)[i];
                if (sl.rxOn && Port::same(sl.rxEp.to, from)) {
                    aoo_sink_handle_message(sl.sink, x, l, &sl.rxEp, Port::reply);
                    return;
                }
            }
            stats_.rxUnknown.fetch_add(1, std::memory_order_relaxed);  // not an approved peer: dropped
        });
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
        // One tag per tick, shared by every slot's sink (one device time axis).
        const double tagUs = rxAxis_.tag(due, double(cfg_.block), tagRate(rxClock_));
        const U tag = oscAt(U(std::llround(tagUs * 1000.0)));
        bool anyPlaying = false;
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            if (!sl.rxOn) continue;
            float pcm[maxFrames];
            float* out[]{pcm};
            const bool playing = aoo_sink_process(sl.sink, out, int32_t(cfg_.block), tag) > 0;
            if (!playing) std::fill(pcm, pcm + cfg_.block, 0.f);
            anyPlaying |= playing;
            sl.stats.ticks.fetch_add(1, std::memory_order_relaxed);
            sl.stats.playing.fetch_add(playing, std::memory_order_relaxed);
            if (trace_ && i == 0) trace_->log[trace::produced].add(trace::nowNs(), rxK_, trace_->produced.add(pcm, cfg_.block));
            U ahead = 0;
            const auto w = sl.queue.write(rxK_ + cfg_.lead, pcm, playing, sl.rxSeen, &ahead);
            if (w == FrameQueue::Write::ok) {
                sl.stats.aheadSum.fetch_add(ahead, std::memory_order_relaxed);
                sl.stats.aheadN.fetch_add(1, std::memory_order_relaxed);
                if (ahead > sl.stats.aheadMax.load(std::memory_order_relaxed)) sl.stats.aheadMax.store(ahead, std::memory_order_relaxed);
                if (ahead < sl.stats.aheadMin.load(std::memory_order_relaxed)) sl.stats.aheadMin.store(ahead, std::memory_order_relaxed);
            }
            switch (w) {
            case FrameQueue::Write::ok: break;
            case FrameQueue::Write::late: stats_.rxLate.fetch_add(1, std::memory_order_relaxed); sl.stats.late.fetch_add(1, std::memory_order_relaxed); break;
            case FrameQueue::Write::busy: stats_.rxBusy.fetch_add(1, std::memory_order_relaxed); sl.stats.busy.fetch_add(1, std::memory_order_relaxed); break;
            case FrameQueue::Write::overflow: stats_.rxOverflow.fetch_add(1, std::memory_order_relaxed); sl.stats.overflow.fetch_add(1, std::memory_order_relaxed); break;
            }
            aoo_sink_send(sl.sink);
            aoo_sink_handle_events(sl.sink, [](void*, const aoo_event**, int32_t) -> int32_t { return 1; }, nullptr);
        }
        stats_.rxPlaying.fetch_add(anyPlaying, std::memory_order_relaxed);
        ++rxK_;
        stats_.rxTicks.fetch_add(1, std::memory_order_relaxed);
        stats_.clockSteps.store(rxClock_.steps(), std::memory_order_relaxed);
        stats_.clockSkipped.store(rxClock_.skipped(), std::memory_order_relaxed);
        const U cost = clock_.now(nullptr) - now;  // this tick's work, all slots
        stats_.rxTickSumUs.fetch_add(cost, std::memory_order_relaxed);
        if (cost > stats_.rxTickMaxUs.load(std::memory_order_relaxed)) stats_.rxTickMaxUs.store(cost, std::memory_order_relaxed);
        return 0;
    }
    // Device-clock estimate seen by the RX worker (owner reads after join).
    const StreamClock& rxClock() const noexcept { return rxClock_; }
    U rxTick() const noexcept { return rxK_; }
    U txSent() const noexcept { return txSent_; }
    U periodUs() const noexcept { return U(double(cfg_.block) * 1e6 / (rate_ > 0 ? rate_ : 48000.0)); }

private:
    struct Slot {
        // Control word: epoch << 2 | PeerState. Owner writes, release.
        std::atomic<U> ctl{0};
        std::atomic<U> txAck{0}, rxAck{0};  // epoch each worker has applied
        std::atomic<U> who{0};              // participant incarnation (engine-unique)
        // Owner-written while the workers do not use the slot (vacant, or
        // before the activating ctl store).
        sockaddr_in peerRx{}, peerTx{};
        U peerId{};
        aoo_sink* sink{};
        FrameQueue queue;
        PeerStats stats;
        // TX worker
        Port::Endpoint txEp{};
        U txSeen{};
        bool txAdded{};
        // RX worker
        Port::Endpoint rxEp{};
        U rxSeen{};
        bool rxOn{};
    };

    // Tag rate: the fitted device rate, or the nominal one (comparison mode).
    double tagRate(const StreamClock& c) const noexcept { return cfg_.nominalTags ? rate_ : c.rate(); }
    bool observe(StreamClock& c) noexcept {
        DeviceTimeline::Point p{};
        if (timeline_.read(p)) c.observe(p);
        return c.generation() != 0 && c.generation() == generation_;
    }
    // TX worker: apply slot changes to the source's sink list.
    void syncTx() {
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            const U c = sl.ctl.load(std::memory_order_acquire);
            const U e = c >> 2;
            if (e == sl.txSeen) continue;
            if (sl.txAdded) aoo_source_remove_sink(src_, &sl.txEp, 1);
            sl.txAdded = false;
            if (PeerState(c & 3) == PeerState::active) {
                sl.txEp = {&tx_, sl.peerRx};
                sl.txAdded = aoo_source_add_sink(src_, &sl.txEp, 1, Port::reply) != 0;
            }
            sl.txSeen = e;
            sl.txAck.store(e, std::memory_order_release);
        }
    }
    // RX worker: take active slots on, let go of removed ones.
    void syncRx() {
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            const U c = sl.ctl.load(std::memory_order_acquire);
            const U e = c >> 2;
            if (e == sl.rxSeen) continue;
            sl.rxOn = PeerState(c & 3) == PeerState::active && sl.sink;
            sl.rxEp = {&rx_, sl.peerTx};
            sl.rxSeen = e;
            sl.rxAck.store(e, std::memory_order_release);
        }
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
    bool makeSink(Slot& sl) {
        sl.sink = aoo_sink_new(cfg_.aooId);
        if (!sl.sink) return false;
        int dyn = 1;
        return aoo_sink_setup(sl.sink, int32_t(rate_), int32_t(cfg_.block), 1) &&
               aoo_sink_set_buffersize(sl.sink, cfg_.aooBufferMs) &&
               aoo_sink_set_option(sl.sink, aoo_opt_dynamic_resampling, &dyn, sizeof(dyn));
    }
    // Owner, workers stopped: a new source, a new sink per active slot.
    // Removed slots are freed; the workers re-apply every slot at their
    // first step (seen epochs reset).
    bool setupAoo() {
        src_ = aoo_source_new(cfg_.aooId);
        if (!src_) return false;
        aoo_format_pcm f{};
        f.header.codec = AOO_CODEC_PCM;
        f.header.samplerate = int32_t(rate_);
        f.header.nchannels = 1;
        f.header.blocksize = int32_t(cfg_.block);
        f.bitdepth = AOO_PCM_INT16;
        int dyn = 1;
        if (!(aoo_source_setup(src_, int32_t(rate_), int32_t(cfg_.block), 1) && aoo_source_set_format(src_, &f.header) &&
              aoo_source_set_option(src_, aoo_opt_dynamic_resampling, &dyn, sizeof(dyn)) && aoo_source_set_packetsize(src_, 600)))
            return false;
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            sl.txSeen = sl.rxSeen = 0;
            sl.txAdded = sl.rxOn = false;
            const U c = sl.ctl.load(std::memory_order_acquire);
            if (PeerState(c & 3) == PeerState::removing) sl.ctl.store((c >> 2) << 2 | U(PeerState::vacant), std::memory_order_release);
            else if (PeerState(c & 3) == PeerState::active && !makeSink(sl)) return false;
        }
        return aoo_source_start(src_);
    }
    void freeAoo() noexcept {
        open_ = false;
        if (src_) aoo_source_free(src_);
        src_ = nullptr;
        for (auto& sl : *slots_) {
            if (sl.sink) aoo_sink_free(sl.sink);
            sl.sink = nullptr;
            sl.txAdded = sl.rxOn = false;
        }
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
        const U pos = packet.stamp.firstFrame;
        bool anyReady = false;
        U present = 0, missing = 0;
        bool partial = false;
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            float* plane = packet.planes[i].data();
            const U c = sl.ctl.load(std::memory_order_acquire);
            packet.ready[i] = false;
            packet.who[i] = 0;
            if (PeerState(c & 3) != PeerState::active) {
                std::fill(plane, plane + n, 0.f);
                sl.queue.skip(pos + n);
                continue;
            }
            const U who = sl.who.load(std::memory_order_relaxed);
            const auto r = sl.queue.read(pos, n, plane, c >> 2);
            // The slot changed while it was read (removed and reused within
            // one callback): play nothing from it this callback.
            if (sl.ctl.load(std::memory_order_acquire) != c) {
                std::fill(plane, plane + n, 0.f);
                continue;
            }
            packet.ready[i] = r.present > 0 && r.ready;
            packet.who[i] = who;  // a new participant gets a fresh core source (VirtualDevice::renew)
            anyReady |= packet.ready[i];
            present += r.present;
            missing += r.missing;
            partial |= r.present && r.missing;
            sl.stats.callbacks.fetch_add(1, std::memory_order_relaxed);
            sl.stats.notReady.fetch_add(!packet.ready[i], std::memory_order_relaxed);
            sl.stats.framesPresent.fetch_add(r.present, std::memory_order_relaxed);
            sl.stats.framesMissing.fetch_add(r.missing, std::memory_order_relaxed);
        }
        stats_.notReady.fetch_add(!anyReady, std::memory_order_relaxed);
        stats_.partial.fetch_add(partial, std::memory_order_relaxed);
        stats_.callbacks.fetch_add(1, std::memory_order_relaxed);
        stats_.framesMissing.fetch_add(missing, std::memory_order_relaxed);
        stats_.framesPresent.fetch_add(present, std::memory_order_relaxed);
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
        for (auto& sl : *slots_) sl.queue.reset(cfg_.block);
        input_.reset();
        captured_.store(0, std::memory_order_release);
        lastCallback_.store(cfg_.block, std::memory_order_relaxed);
        synthFrame_ = 0;
    }

    P2Config cfg_;
    MonotonicClock clock_;
    Sleeper sleeper_;
    InputPath input_;
    DeviceTimeline timeline_;
    DeviceSession session_;
    // Participant slots: allocated once with the engine (never on the device
    // thread), stable addresses for AOO endpoints.
    std::unique_ptr<std::array<Slot, maxPeers>> slots_;
    DeviceRequest request_{};
    Port tx_, rx_;
    bool ports_{}, open_{};
    aoo_source* src_{};
    U nextWho_{};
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
