// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.5c: the P2 direct AOO engine behind the existing device layer.
// Stage 4.5.5d: participant slots (docs/MULTIPEER.md). One AOO source sends
// each block once to every active slot's address; each slot has its own AOO
// sink, FrameQueue, statistics and Audio Core source (personal mix). One TX
// and one RX worker serve all slots.
// Research only: not the product engine (v0.2.1 P0), no SonoBus processor,
// no UI. UDP on loopback only (127.0.0.1), unless P2Config::Net says otherwise
// (BL-017, tests between two computers).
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
#include "Concealer.hpp"
#include "JamroomAoo.hpp"
#include "NetPriority.hpp"
#include "RepeatRule.hpp"
#include "SincTable.hpp"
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
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

// cmake/AooPatch.cmake (APR-002): for aoo_sink_process() on this thread.
bool jamroom_aoo_ratio_refill(bool on) noexcept;
// BL-012 B3: ask the next aoo_sink_process() on this thread to drop one queued
// block; returns whether an earlier request was still open.
bool jamroom_aoo_discard(bool on) noexcept;
// APR-004: why the last failed aoo_sink_process() on this thread played nothing
// (Shortage below). Report only.
int jamroom_aoo_shortage() noexcept;
// BL-029: a missing block with others behind it is given up by
// aoo_sink_process() on this thread when it must play; returns how many were
// since the last call.
int jamroom_aoo_deadline(bool on) noexcept;

namespace jamroom::audio::p2 {

using namespace jamroom::audio::windows_lab;
using U = std::uint64_t;

// AOO/OSC time from a monotonic time in ns (any epoch; only spacing matters
// to AOO's time DLL). Same mapping as stage455b direct.cpp oscAt().
inline U oscAt(U ns) noexcept {
    return ((ns / 1000000000 + 1000) << 32) | (((ns % 1000000000) << 32) / 1000000000);
}

// And back, in us. Any value is answered: it may come from another computer.
inline std::int64_t usOf(U osc) noexcept {
    return (std::int64_t(osc >> 32) - 1000) * 1000000 + std::int64_t(((osc & 0xffffffffu) * 1000000) >> 32);
}

// ------------------------------------------------------------------ port

// One UDP endpoint (loopback unless asked otherwise), non-blocking, unconnected (Stage 4.5.5d: it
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

    // BL-017: `anyInterface` binds to every interface instead of loopback only;
    // port 0: one the system picks.
    bool open(bool anyInterface = false, std::uint16_t port = 0) noexcept {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd_ == invalid) return false;
#ifdef _WIN32
        u_long nb = 1;
        if (ioctlsocket(fd_, FIONBIO, &nb) != 0) return false;
        if (anyInterface || port) {  // a peer in another process
            // Else sending to a computer whose program is not running yet makes
            // recvfrom() fail (WSAECONNRESET) and ends a drain early.
            BOOL report = FALSE;
            DWORD got = 0;
            (void)WSAIoctl(fd_, SIO_UDP_CONNRESET, &report, sizeof report, nullptr, 0, &got, nullptr, nullptr);
            // Else a port that another program holds on one address opens here on
            // every interface, and part of the datagrams go to that program.
            const BOOL alone = TRUE;
            if (::setsockopt(fd_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&alone), sizeof alone) != 0) return false;
        }
#else
        const int fl = fcntl(fd_, F_GETFL, 0);
        if (fl < 0 || fcntl(fd_, F_SETFL, fl | O_NONBLOCK) < 0) return false;
#endif
        addr_ = {};
        addr_.sin_family = AF_INET;
        addr_.sin_addr.s_addr = htonl(anyInterface ? INADDR_ANY : INADDR_LOOPBACK);
        addr_.sin_port = htons(port);
        socklen_t len = sizeof(addr_);
        return ::bind(fd_, reinterpret_cast<sockaddr*>(&addr_), len) == 0 &&
               ::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr_), &len) == 0;
    }
    const sockaddr_in& address() const noexcept { return addr_; }
    Sock socket() const noexcept { return fd_; }  // for NetPriority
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
    // Tools only, never an engine worker: blocks until a datagram is there, at most `ms`. Whether one is.
    bool wait(int ms) const noexcept {
#ifdef _WIN32
        WSAPOLLFD p{fd_, POLLRDNORM, 0};
        return ::WSAPoll(&p, 1, ms) > 0;
#else
        pollfd p{fd_, POLLIN, 0};
        return ::poll(&p, 1, ms) > 0;
#endif
    }
    // Owner, no worker: throws away what came while nobody read it.
    void discard() noexcept {
        for (unsigned before = received + 1, i = 0; before != received && i < 1024; ++i) {
            before = received;
            drain([this](char*, int, const sockaddr_in&) { ++discarded; });
        }
    }
    U discarded{};
    // AOO endpoint: this port, sending to one peer address.
    struct Endpoint {
        Port* port{};
        sockaddr_in to{};
        // BL-050: is shown every datagram that was sent there (null: nobody asked).
        void (*sent)(void*, const char*, int32_t) noexcept {};
        void* sentTo{};
    };
    static int32_t reply(void* ctx, const char* bytes, int32_t n) {
        auto& e = *static_cast<Endpoint*>(ctx);
        auto& p = *e.port;
        const int rc = int(::sendto(p.fd_, bytes, n, 0, reinterpret_cast<const sockaddr*>(&e.to), sizeof(e.to)));
        if (rc == n) { ++p.sent; p.sentBytes += std::uint64_t(n); } else ++p.errors;
        if (e.sent) e.sent(e.sentTo, bytes, n);  // also one the system did not take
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
                // BL-032: one that does not fit (none of ours) is gone; those behind it are not.
                if (WSAGetLastError() == WSAEMSGSIZE) { ++received; continue; }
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

// Why a tick had nothing to play: no data left, a playable block still queued
// (AOO's false underrun, BL-027), or blocks queued behind a lost one that may
// still be resent (packet loss with resend on). notWritten (BL-010): the device
// reached a block this engine's RX worker had not handed over (it was late, or
// rarely the frame queue refused the block).
enum class Shortage : int { data = 0, falseUnderrun = 1, missingBlock = 2, notWritten = 3 };
inline const char* shortageName(Shortage s) noexcept {
    return s == Shortage::data ? "data_short" : s == Shortage::falseUnderrun ? "false_underrun" : s == Shortage::missingBlock ? "missing_block" : "not_written";
}

// BL-014: the frames of a block that belong to lost blocks, ascending. A lost
// block seldom starts at a block boundary of the output, and it has the size
// the sender uses.
struct Holes {
    struct Range { std::uint16_t from, to; };
    std::array<Range, 8> at{};
    unsigned n{};
    void add(int from, int to) noexcept {
        if (to > from && n < at.size()) at[n++] = {std::uint16_t(from), std::uint16_t(to)};
    }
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
    static constexpr std::size_t slots = 32, normal = 16;  // what may lie ahead: `normal`, more only for BL-013 C2
    static constexpr U blockMask = (U(1) << 46) - 1;
    enum : U { empty = 0, writing = 1, ready = 2, reading = 3 };
    enum class Write { ok, late, busy, overflow };
    struct Read {
        std::size_t present{}, missing{};
        bool ready{};  // some present frame came from a playing AOO sink
        // Stage 4.5.5e: present = played (stream PCM) + held (written, not
        // playable: resync or AOO not playing). concealed: frames without an
        // original (of a gap or a lost block) that were filled (BL-014, not
        // stream PCM). ramps: fade-ins started.
        std::size_t played{}, held{}, concealed{}, ramps{};
        std::size_t zeroed{};  // APR-005: of `played`, frames of lost blocks: zeros, not the sender's sound
        // With a tail, once the stream has played: frames without an original
        // that stayed silent; those filled in a gap (of `concealed`).
        std::size_t silent{}, gapFilled{};
        std::size_t searches{};  // BL-033: fills that looked for a cycle, the costly part of all this
        bool stereo{};  // BL-015: `right` was written; else both sides are `out`
        // BL-010 (report only, with a tail): where a stream that has played
        // stopped (first time in this read) and why, and where it last came back.
        static constexpr U none = ~U(0);
        U gapAt{none}, backAt{none};
        Shortage why{};
    };
    // Stage 4.5.5e: device-side shaping of one participant's frames across
    // callbacks (device thread only, pre-allocated in the slot).
    struct Shape {
        unsigned ramp{};     // fade-in frames when PCM plays after any unplayed frame (0: off)
        unsigned conceal{};  // BL-014: fill at most this many frames that have no original (0: off)
        std::uint8_t* marks{};  // APR-006: per frame of this read; `mute`: not even these. Filled ones are marked
    };
    struct Tail {
        U epoch{~U(0)};      // participant incarnation the tail belongs to
        bool has{};          // it has played
        bool gap{true};      // the previous frame was not played (stream start counts)
        unsigned rampLeft{}; // fade-in frames still to apply
        unsigned ramp{};     // how many there were
        // BL-014, shape.conceal only: the original is missing (a gap, or a lost
        // block while the stream goes on), and the sound that takes its place.
        bool missing{true};
        bool cross{};  // the fade-in going on comes from `fill`
        float last{}, lastRight{};  // what the device was given last
        unsigned stream{};  // the sender's stream that `fill` knows
        Concealer fill{};
        // BL-015: the last block played was stereo, so its fill is, too. The
        // right side of a stereo stream; both get the same calls from its first block on.
        bool stereo{};
        Concealer fillRight{};
        // BL-033: frames since the last search. How often a stream has holes is up
        // to its sender, what the device's thread spends on them is not. Counted
        // in frames, not callbacks: the sound does not depend on their size.
        // forget() leaves it: another stream is no way around it.
        unsigned searched{Concealer::apart};
        void forget() noexcept { fill.reset(); fillRight.reset(); }
    };

    // Owner, callbacks and writer quiescent.
    // `newest`: a device that stands still keeps the newest blocks, not the
    // oldest (BL-022, Recovery::skipStall).
    void reset(std::size_t block, std::size_t ahead = normal, bool newest = false) noexcept {
        newest_ = newest;
        block_ = std::clamp<std::size_t>(block, 1, maxFrames);
        ahead_ = std::min(ahead, slots);
        for (auto& s : slot_) s.word.store(word(blockMask, 0xFFFF, empty), std::memory_order_relaxed);
        consumed_.store(0, std::memory_order_release);
        readBlocks_ = 0;
    }
    std::size_t block() const noexcept { return block_; }

    // Writer: PCM for output frames [b*B, (b+1)*B).
    // `ahead`: frames between the device's read position and this block's
    // start (queue occupancy at write time; 0 if late).
    Write write(U b, const float* pcm, bool playing, U inc = 0, U* ahead = nullptr, Shortage why = Shortage::data, bool zeroed = false, const Holes& holes = Holes{}, unsigned stream = 0,
                const float* right = nullptr) noexcept {  // right (BL-015): of a stereo block, `pcm` is its left side
        const U pos = b * block_;
        const U consumed = consumed_.load(std::memory_order_acquire);
        if (ahead) *ahead = pos > consumed ? pos - consumed : 0;
        if (pos + block_ <= consumed) return Write::late;
        if (!newest_ && pos >= consumed + (ahead_ - 1) * block_) return Write::overflow;
        auto& s = slot_[b % slots];
        U w = s.word.load(std::memory_order_acquire);
        if ((w & 3) == reading || (w & 3) == writing) return Write::busy;
        if (!s.word.compare_exchange_strong(w, word(b, inc, writing), std::memory_order_acq_rel)) return Write::busy;
        std::memcpy(s.pcm.data(), pcm, block_ * sizeof(float));
        s.stereo = right != nullptr;
        if (right) std::memcpy(s.right.data(), right, block_ * sizeof(float));
        s.playing = playing;
        s.why = why;
        s.zeroed = zeroed;
        s.holes = holes;
        s.stream = stream;
        s.word.store(word(b, inc, ready), std::memory_order_release);
        return Write::ok;
    }

    // Reader (device callback): output frames [pos, pos+n) into out[0..n).
    // With a tail (4.5.5e), played frames after unplayed ones fade in. With
    // concealment on (BL-014), frames without an original, in a gap or in a
    // lost block, are filled from what was heard just before (Concealer),
    // fading to zero over at most shape.conceal frames, and the first
    // originals after them are cross-faded in.
    // `right` (BL-015): written, and Read::stereo set, once any of it is stereo;
    // mono blocks beside that are the same on both sides.
    Read read(U pos, std::size_t n, float* out, U inc = 0) noexcept { return read(pos, n, out, inc, nullptr, Shape{0, 0}); }
    // Before read(): marks which of its frames this participant plays and
    // which of them are originals, not lost ones.
    enum : std::uint8_t { plays = 1, original = 2, filled = 4, mute = 8 };
    void mark(U pos, std::size_t n, U inc, std::uint8_t* m) noexcept {
        for (std::size_t done = 0, take = 0; done < n; done += take) {
            const U b = (pos + done) / block_;
            const std::size_t off = std::size_t(pos + done - b * block_);
            take = std::min(n - done, block_ - off);
            auto& s = slot_[b % slots];
            U w = word(b, inc, ready);
            if (!s.word.compare_exchange_strong(w, word(b, inc, reading), std::memory_order_acq_rel)) continue;
            const bool play = s.playing;
            const Holes holes = s.holes;
            s.word.store(word(b, inc, ready), std::memory_order_release);
            if (!play) continue;
            std::size_t at = off;
            const auto on = [&](std::size_t to, std::uint8_t v) { for (; at < to; ++at) m[done + at - off] |= v; };
            for (unsigned i = 0; i < holes.n; ++i) {
                on(std::clamp<std::size_t>(holes.at[i].from, at, off + take), plays | original);
                on(std::clamp<std::size_t>(holes.at[i].to, at, off + take), plays);
            }
            on(off + take, plays | original);
        }
    }
    Read read(U pos, std::size_t n, float* out, U inc, Tail* tail, Shape shape, float* right = nullptr) noexcept {
        Read r{};
        r.stereo = right && tail && tail->stereo;  // its fill goes on
        std::size_t done = 0;
        while (done < n) {
            const U f = pos + done;
            const U b = f / block_;
            const std::size_t off = std::size_t(f - b * block_);
            const std::size_t take = std::min(n - done, block_ - off);
            auto& s = slot_[b % slots];
            U w = word(b, inc, ready);
            bool play = false;
            Shortage why = Shortage::notWritten;
            Holes holes{};
            bool zeros = false;
            unsigned stream = 0;
            if (s.word.compare_exchange_strong(w, word(b, inc, reading), std::memory_order_acq_rel)) {
                play = s.playing;
                why = s.why;
                if (tail && shape.conceal) holes = s.holes;
                stream = s.stream;
                zeros = play && s.zeroed;
                r.zeroed += zeros ? take : 0;
                if (play) {
                    std::memcpy(out + done, s.pcm.data() + off, take * sizeof(float));
                    if (right && s.stereo && !r.stereo) {
                        std::copy(out, out + done, right);
                        r.stereo = true;
                    }
                    if (r.stereo) std::memcpy(right + done, (s.stereo ? s.right : s.pcm).data() + off, take * sizeof(float));
                    if (tail) tail->stereo = right && s.stereo;
                } else {
                    std::fill(out + done, out + done + take, 0.f);
                    if (r.stereo) std::fill(right + done, right + done + take, 0.f);
                }
                s.word.store(word(b, inc, ready), std::memory_order_release);
                r.present += take;
                (play ? r.played : r.held) += take;
                r.ready |= play;
            } else {
                std::fill(out + done, out + done + take, 0.f);
                if (r.stereo) std::fill(right + done, right + done + take, 0.f);
                r.missing += take;
            }
            if (tail) {
                if (tail->has && play == tail->gap) {
                    if (play) r.backAt = f;
                    else if (r.gapAt == Read::none) { r.gapAt = f; r.why = why; }
                }
                if (shape.conceal) {
                    if (play && tail->gap) { tail->fill.returned(); tail->fillRight.returned(); }
                    if (play && stream != std::exchange(tail->stream, play ? stream : tail->stream)) tail->forget();
                    tail->gap = !play;
                    tail->has |= play;
                    std::size_t at = off;  // the block's frames up to here are done
                    float* const x = out + done - off;
                    float* const y = r.stereo ? right + done - off : nullptr;
                    const auto side = [&](std::size_t from) { return y ? y + from : nullptr; };
                    if (!play) holes.n = 0;
                    for (unsigned i = 0; i < holes.n; ++i) {
                        const std::size_t from = std::clamp<std::size_t>(holes.at[i].from, at, off + take), to = std::clamp<std::size_t>(holes.at[i].to, from, off + take);
                        keepOriginal(*tail, x + at, side(at), from - at, shape, r);
                        fillMissing(*tail, x + from, side(from), to - from, shape, r, done + from - off);
                        at = to;
                    }
                    if (play) keepOriginal(*tail, x + at, side(at), off + take - at, shape, r);
                    else r.gapFilled += fillMissing(*tail, out + done, side(off), take, shape, r, done);
                } else {
                    r.silent += tail->has && (!play || zeros) ? take : 0;
                    if (play) shapePlayed(*tail, out + done, r.stereo ? right + done : nullptr, take, shape, r);
                    else tail->gap = true;
                }
            }
            done += take;
        }
        consumed_.store(pos + n, std::memory_order_release);
        return r;
    }
    // Reader (BL-022): the block of frame `pos` is there and is the sender's.
    bool sound(U pos, U inc) noexcept {
        const U b = pos / block_;
        auto& s = slot_[b % slots];
        U w = word(b, inc, ready);
        if (!s.word.compare_exchange_strong(w, word(b, inc, reading), std::memory_order_acq_rel)) return false;
        const bool play = s.playing;
        s.word.store(word(b, inc, ready), std::memory_order_release);
        return play;
    }
    // Reader (BL-022): the next read is not of the frames after the last one.
    // It is faded in, with concealment on out of the sound before it.
    static void jump(Tail& t, Shape shape) noexcept {
        if (shape.conceal && t.has && !t.missing) {
            (void)beginFill(t, shape, t.stereo);
            t.missing = true;
        }
        t.gap = true;
    }
    // Reader, for a slot it does not read (vacant participant): the device
    // position still advances, so a later writer is neither late nor overflowing.
    void skip(U end) noexcept { consumed_.store(end, std::memory_order_release); }
    U consumed() const noexcept { return consumed_.load(std::memory_order_acquire); }

private:
    // `y`: the right side of a stereo participant, else null (BL-015). Both
    // sides are treated at the same frames, for the same time.
    // False: too soon for another search.
    static bool beginFill(Tail& t, Shape shape, bool two) noexcept {
        if (t.searched < Concealer::apart) {
            t.fill.brief(shape.conceal, t.last);
            if (two) t.fillRight.brief(shape.conceal, t.lastRight);
            return false;
        }
        t.searched = 0;
        if (two) Concealer::begin(t.fill, t.fillRight, shape.conceal, t.last, t.lastRight);
        else t.fill.begin(shape.conceal, t.last);
        return true;
    }
    static void passed(Tail& t, std::size_t n) noexcept { t.searched += unsigned(std::min<std::size_t>(n, Concealer::apart - std::min(t.searched, Concealer::apart))); }
    static void shapePlayed(Tail& t, float* x, float* y, std::size_t take, Shape shape, Read& r) noexcept {
        if (t.gap) {
            t.gap = false;
            t.rampLeft = shape.ramp;
            r.ramps += shape.ramp > 0;
        }
        for (std::size_t i = 0; i < take && t.rampLeft; ++i, --t.rampLeft) {
            const float w = float(shape.ramp - t.rampLeft + 1) / float(shape.ramp);
            x[i] *= w;
            if (y) y[i] *= w;
        }
        t.has = true;
    }
    // BL-014, concealment on.
    static void keepOriginal(Tail& t, float* x, float* y, std::size_t n, Shape shape, Read& r) noexcept {
        if (!n) return;
        passed(t, n);
        if (t.missing) {
            t.missing = false;
            t.cross = t.fill.active();  // else a plain ramp from silence
            t.ramp = std::min(shape.ramp, t.fill.fade());
            t.rampLeft = t.ramp;
            r.ramps += shape.ramp > 0;
        }
        std::size_t i = 0;
        for (; i < n && t.rampLeft; ++i, --t.rampLeft) {
            float w = float(t.ramp - t.rampLeft + 1) / float(t.ramp);
            if (t.cross) w = Concealer::bend(w);
            const float left = x[i] * w + t.fill.next() * (1.f - w);
            t.fill.original(x[i], w, left);
            x[i] = left;
            if (!y) continue;
            const float right = y[i] * w + t.fillRight.next() * (1.f - w);
            t.fillRight.original(y[i], w, right);
            y[i] = right;
        }
        for (std::size_t j = i; y && j < n; ++j) t.fillRight.original(y[j]);
        for (; i < n; ++i) t.fill.original(x[i]);
        t.last = x[n - 1];
        if (y) t.lastRight = y[n - 1];
    }
    // Returns how many frames were filled.
    static std::size_t fillMissing(Tail& t, float* x, float* y, std::size_t n, Shape shape, Read& r, std::size_t at) noexcept {  // at: in this read
        if (!n) return 0;
        if (!t.missing && t.has) r.searches += beginFill(t, shape, y != nullptr);  // y, too: a mono stream just begun after a stereo one
        passed(t, n);
        t.missing = true;
        std::size_t sounding = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (shape.marks && shape.marks[at + i] & mute) { t.fill.stop(); t.fillRight.stop(); }
            if (t.fill.active()) {
                ++sounding;
                if (shape.marks) shape.marks[at + i] |= filled;
            }
            x[i] = t.fill.next();
            if (y) y[i] = t.fillRight.next();
        }
        t.fill.missing(n, sounding);
        t.last = x[n - 1];
        if (y) {
            t.fillRight.missing(n, sounding);
            t.lastRight = y[n - 1];
        }
        r.concealed += sounding;
        r.silent += t.has ? n - sounding : 0;
        return sounding;
    }
    static U word(U b, U inc, U state) noexcept { return ((inc & 0xFFFF) << 48) | ((b & blockMask) << 2) | state; }
    struct Slot {
        std::atomic<U> word{};
        std::array<float, maxFrames> pcm{}, right{};  // BL-015: right: only if stereo
        bool stereo{};
        bool playing{};  // written before the release store of `ready`
        Shortage why{};  // !playing: what the stream lacked
        bool zeroed{};   // a lost block
        Holes holes{};   // BL-014: where the zeros are
        unsigned stream{};  // APR-006: counts the streams this participant has started
    };
    std::array<Slot, slots> slot_{};
    bool newest_{};
    std::size_t block_{256}, ahead_{normal};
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
    // BL-022: at `p` the device's frames are known to be on another line (what
    // is off by less than its jitter is not): no waiting for stepConfirm.
    void moved(const DeviceTimeline::Point& p) noexcept {
        if (!w_ || p.generation != generation_ || std::fabs(double(p.us) - timeUs(double(p.frames))) <= 1000) return;
        if (valid()) carry_ = slope();
        ++steps_;
        off_ = 0;
        restart();
    }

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

// BL-011 (occupancy mode 4): the tag rate change (ppm) that makes the period
// of AOO's time_dll deviate by exactly the ppm asked for. The filter is linear,
// so its deviation is tracked beside it: with coefficients b, c the period is
// b * e + e2, solved for the loop error e. Its zero is stable (b / c, ~28 s at
// 0.008 Hz): the tags settle by themselves. Advances once per tag.
struct TagShaper {
    double at{};  // deviation of the last tag from the filter's own prediction (blocks x ppm)
    double e2{};  // and of its period estimate (ppm)
    double tag(double ppm, double blockSec, double bandwidthHz) noexcept {
        const double w = 2 * 3.14159265358979323846 * bandwidthHz * blockSec, b = w * 1.4142135623731;
        const double e = (ppm - e2) / b, step = ppm0 + e - at;
        at = e;
        e2 += w * w * e;
        ppm0 = ppm;
        return step;
    }

private:
    double ppm0{};  // the period (ppm) the filter predicts the next tag with
};

struct P2Config {
    unsigned block{256};      // AOO block B (frames)
    unsigned lead{2};         // blocks between RX tick k and its output slot (Q + 1)
    // APR-010 (default on in development): open() uses more blocks of lead than `lead` if the
    // device's callbacks need them (P2Engine::leadFor), never fewer, and does not
    // open one that no lead is enough for (OpenError::callback). It makes up for
    // what the device takes at once, nothing else: late data is what `leadSlack`,
    // the AOO buffer and `adaptive` are for. Off: `lead` as it is (BL-041).
    bool autoLead{true};
    int aooBufferMs{10};      // AOO sink buffer, as stage455b dual (n=256: 10)
    int aooId{1};
    double rxPhase{0.25};     // RX tick at deviceTime(k*B) + phase * period
    // Optional known divisor of every capture size and B. Zero retains
    // immediate TX. Variable devices can spread batches on the frame axis.
    unsigned txQuantum{};
    bool zeroLateTx{true};    // a TX block handled after its deadline is sent as zeros
    // BL-019 (default: as many as `lead`, APR-003; 0: off). A TX block handled at most this
    // many periods after its deadline (never more than `lead`) keeps its PCM
    // instead of being zeroed. The block is sent at that moment either way,
    // with the same tag and sequence, so the receiver's queue and delay are
    // the same; only its content differs. The send approval is still checked
    // at the moment of sending (after Stop or a lost lease: zeros). A block
    // later than that is zeroed as before. The deadline already includes the
    // excess of the largest callback over `block`; the bound is this engine's
    // own `lead`, not a measurement of what the receiver can absorb.
    unsigned txLateBlocks{~0u};
    Wake wake{Wake::sleep};   // RX wait (stage455b dual default; hybrid yields: 134 % CPU on 4 cores, CP5)
    InputSource input{InputSource::device};
    U seed{1001};             // ident seed (synthetic input)
    float amp{0.1f};          // synthetic level (linear; 0.1 = -20 dBFS peak)
    double hz{375};           // tone frequency
    // BL-015 (docs/STEREO_BL015.md): channels this participant sends, 1 (the
    // default) or 2. Two go in one AOO stream, interleaved in the same blocks:
    // one sequence, one loss, one time for both. What a peer sends is told by
    // its stream, and heard as it is, whatever this engine sends. A device
    // with one input is sent as the same sound on both sides.
    unsigned sendChannels{1};
    // BL-016 (docs/RESAMPLER_BL016.md, default off): what is heard is resampled with
    // 16 samples around each instead of a straight line between two. 7 frames
    // (0.15 ms) more delay; the queue and every decision about it are the same.
    // BL-036: it also keeps what a sender of a much higher rate plays above this
    // device's range from being heard as another sound. Without it that folds.
    bool sincResampler{false};
    // BL-049 (docs/LOUDNESS_BL049.md, default off): a mix above the output
    // ceiling is turned down as a whole instead of being cut (OutputLimiter). No
    // delay, and what stays below the ceiling is the same bit for bit.
    bool limiter{false};
    static constexpr U rightSeed = 500009;  // synthetic ident input: seed of the right side - seed
    // Research comparison only: tag spacing at the nominal rate (no fitted
    // rate). Default: the fitted device rate.
    bool nominalTags{false};
    // BL-022 (docs/LIFECYCLE_BL022.md 6; 0: off, the default): a device that has
    // not called for this long (ms, at least 100) is a fault (`stalled`): the
    // output locks until restart() and Recover. Off, a driver that hangs and comes
    // back is first given what was queued before it hung, and then nothing is
    // heard for as long as it hung. The DAW bridge has such a limit of its own.
    unsigned deviceStallMs{};
    // Stage 4.5.5d: participant slots = Audio Core sources of the personal
    // mix (1..packetSources). 1 is the Stage 4.5.5c one-peer engine.
    unsigned peers{1};
    // BL-017 (docs/PAIR_TEST_GUIDE_KO.md): this engine's two UDP ports. Default:
    // loopback only, ports the system picks. `anyInterface` lets an engine on
    // another computer reach them (addRemote); that computer has to know the
    // ports, so they are fixed. No encryption and no authentication: packets are taken from
    // the peers' addresses only, which can be forged. For tests between known peers.
    struct Net {
        bool anyInterface{false};
        std::uint16_t txPort{0}, rxPort{0};
        // BL-052 (docs/PRIORITY_BL052.md): ask the system to mark what goes to the
        // peers as live sound. Changes neither the sound nor when it is sent.
        bool priority{false};
    } net{};
    // Stage 4.5.5e: per-participant stream recovery (docs/RECOVERY_455E.md).
    // It changes only what one participant's slot contributes inside an
    // output that is already open; the global locks and Recover are untouched.
    struct Recovery {
        // Playable RX ticks before a returning stream plays again. 0 (auto):
        // the AOO sink buffer in blocks + 2 (10 ms, B 256: 4). A returning
        // AOO stream (after an underrun or a queue reset) first produces its
        // buffer of padding zeros and then a block that is part padding; at
        // +1 one such block was played (CP6: played but not identified).
        unsigned resyncBlocks{0};
        unsigned starveBlocks{19}; // unplayable RX ticks before `gap` becomes `starved` (~100 ms)
        unsigned staleArrivals{6}; // blocks in one RX tick of a returning stream: a stale backlog (more if its blocks are shorter: Slot::steady)
        bool resetOnResume{true};  // reset the participant's AOO source queue when it returns
        unsigned rampFrames{64};   // fade-in when a slot plays after unplayed frames (0: off)
        // BL-014 (docs/CONCEAL_BL014.md, research, default off): one stage for
        // every frame without an original, in a gap or in a lost block while the
        // stream goes on: the last cycle heard goes on, fading out over
        // concealFrames, and the return is cross-faded over rampFrames. What it
        // fills stays counted as lost (framesZeroed, gaps). It never opens the
        // output or keeps it open: with no participant left, it is heard only
        // while supplyHoldMs holds the output anyway (APR-006: at most the
        // first 10 ms, part of that budget).
        bool conceal{false};
        unsigned concealFrames{Concealer::longest};  // 10 ms, the most there is
        // Stage 4.5.5f fast resync: reset the participant's AOO source when
        // the first data datagram after an outage arrives, before AOO handles
        // it (docs/CLOCK_455F.md). AOO's own underrun recovery pads one block
        // less than its nominal buffer and plays what was left in its
        // resampler (PCM from before the outage); a reset here restarts the
        // source at the nominal buffer with an empty resampler, so the stream
        // keeps its time alignment and the returning data is not discarded.
        // Only while the device axis is unchanged since the outage began
        // (same clock generation, no axis step); otherwise the 4.5.5e
        // rule (reset at the first playable tick) applies.
        bool resetOnArrival{true};
        // APR-002 research option (docs/SUPPLY_HOLD.md), 0 = off (default):
        // an open output whose only ready participant drops out stays open and
        // silent for at most this long (<= 500 ms) and goes on when the stream
        // is back, instead of locking until Recover. The time is a budget over
        // all outages, given back 1 ms per `supplyHoldRefill` ms played.
        // Every other lock (deadline, fault, Stop, lease, close) is unchanged.
        unsigned supplyHoldMs{0};
        unsigned supplyHoldRefill{10};  // at least 5
        // BL-022 research option (docs/LIFECYCLE_BL022.md 7), off by default:
        // this engine's own device did not call for a while (more than 10 ms and
        // two callbacks) and goes on. Off, it is first given what was queued
        // meanwhile, that much late: the delay stays, or the queue runs out
        // and the output locks. On, it goes on with the sound of now: the
        // frames whose time went by are skipped, once it is clear (6 ms or
        // two callbacks) that the device does not catch up. After more than 500 ms the output
        // locks (no ready source) and a Recover is heard at once.
        bool skipStall{false};
    } recovery{};
    // Stage 4.5.5f: AOO sink resend limit. -1 (auto): 0 when a resend cannot
    // arrive before the sink buffer runs out (AOO requests a resend only once
    // 3 later blocks are queued: 3 blocks > buffer), else AOO's default (5).
    // While a missing block is still resendable AOO waits for it, the buffer
    // runs dry, and its underrun recovery then drops the blocks queued behind
    // it; with 0 the missing block becomes one zero block (counted as lost).
    // A second copy, not asked for: `repeatAfter` below.
    // -2 (default, APR-005, docs/RESEND_BL029.md; before: -1): AOO's default (5) for every
    // buffer, but a missing block with later ones queued behind it is waited
    // for only until the RX tick that needs it (not into the lead as leadSlack
    // does). Then it becomes one zero block (counted as lost) and the blocks
    // behind it play on time; a resent or reordered block that comes before
    // that is played. The delay is that of 0 and no round-trip time has to be
    // known. A run of losses longer than the buffer still interrupts, as with 0.
    // A block is asked for again only while an answer can still come in time.
    int aooResendLimit{-2};
    // BL-050 (docs/REPEAT_BL050.md, default 0: off): every block is sent once more,
    // so many blocks (at most 4) after the first time, whether it was lost or not.
    // A request for a lost block takes a round trip, which on most lines is
    // more than the buffer holds; this copy does not. The later it is, the longer
    // the run of losses it outlasts, and the more buffer it needs to be in time.
    // 1 is the one to use: after an outage 2 is often too late for 2 blocks of buffer.
    // It doubles what this participant sends: not for a line without room. The
    // receiver needs no setting, and one that has the block already drops the copy.
    // Zeros sent for want of approval are not repeated, nor is anything
    // whose approval has ended meanwhile (Stop, lease).
    unsigned repeatAfter{0};
    // BL-051 (the same document, section 8; default off): not always but, for each
    // participant, only while it reports losses and the copies make them fewer.
    // A line without room for them is found out by a short trial. repeatAfter 0 is 1 then.
    bool repeatAuto{false};
    // BL-001 (default on, APR-003): let the lead absorb late data too.
    // RX tick k produces the block the device needs `lead` blocks later, but
    // the tick runs early in that time, so a sender or network stall longer
    // than the AOO buffer alone ends the stream (and, with one sender, the
    // whole output: contract S7) while the lead is still unused. With this on,
    // a tick that finds less than a block queued for a playing participant waits for
    // its data, at most until `leadSlackMarginUs` before the device needs the
    // block (0: half a block, at least 1 ms); then it runs as without the
    // option. Same block, same tag, same output position: no added delay.
    // Only streams in `playing` are waited for, never one that is out. A block
    // that waits for a resend counts as queued: such a tick does not wait.
    bool leadSlack{true};
    unsigned leadSlackMarginUs{0};
    // BL-012 B2 research option (docs/PLAYOUT_DEADLINE.md), off by default.
    // One RX tick makes the block of every participant, so with leadSlack one
    // late participant holds back the blocks of all: they are written half a
    // block before the device reads them instead of `lead` blocks, and a worker
    // that wakes late just then loses everyone's block (and the output, S7).
    // With this on each participant has its own tick position: only the late
    // one waits, to the same limit; the others run on time. Same blocks, tags
    // and output positions, so no added delay; with one participant nothing
    // changes. Needs leadSlack.
    bool slackPerPeer{false};
    // BL-012 B3 research option (docs/START_TRIM.md), off by default. While a
    // stream starts, an RX tick can come out one sample short (the resampling
    // ratio still settles) and play nothing: the block that arrived meanwhile
    // stays queued for good, one block of delay more than the AOO buffer asks
    // for. With this on, a playing participant whose queue never fell below
    // the buffer plus (almost) one whole block for `trimWindowSec` loses one
    // block, only while this device's output is locked, i.e. unheard. The
    // buffer itself always stays; an irregular arrival lowers the minimum and
    // nothing is removed. Not while the occupancy control works on the queue,
    // and only in the first `trimStartSec` a participant plays: later the
    // queue read at the ticks also rises by a block when the arrival phase
    // drifts across a tick, with the delay unchanged (that is no surplus).
    // B3b: a stream that returns after an outage came up one sample short in
    // the same way, once at its first tick (the surplus block again) and, at
    // 128 frames, up to 8 more times within seconds, each an audible gap. With
    // this on such a stream takes the next block instead (AooPatch.cmake, as
    // with supplyHoldMs): it returns at the AOO buffer, without a surplus. A
    // stream that drops out again within `trimRepeatSec` of its return needs
    // the margin (recurring late bursts): from then on it may collect the
    // block while it resyncs (silent), and only its playing ticks are helped.
    bool trimStart{false};
    double trimWindowSec{1.0};
    double trimStartSec{4.0};
    double trimRepeatSec{30.0};
    // BL-027 (docs/START_TRIM.md 6), default on (APR-004, D-037). AOO
    // decides with the old resampling ratio that it holds enough samples, then
    // applies the new one: when the ratio falls through 1 (the device clock fit
    // becomes valid 2 s after the start; a stream settles after an outage) it
    // can be one sample short and play nothing with whole blocks queued. With
    // this on, a stream in `playing` takes the next block instead. Not before:
    // while a stream starts (resync, silent) the same false underrun also
    // discards a surplus block (D-028). The false underrun this avoids could
    // itself change the queue, so in the runs where it occurs the delay (and,
    // with it, the margin for late data) can end up to one block below or
    // above the one without the option.
    bool steadyRefill{true};
    // Stage 4.5.5f: horizon (s) of the device clock fit (StreamClock).
    double clockHorizonSec{20};
    // Stage 4.5.5f occupancy guard, per participant (docs/CLOCK_455F.md).
    // AOO resamples by the ratio of two rate estimates, each measured
    // against its own machine's clock: a difference between the machines'
    // clocks (and a stall's backlog) moves that participant's delay, which
    // AOO does not see. The RX worker reads the participant's AOO queue
    // (samples, continuous) once per tick. Read at the ticks, the queue also
    // follows the phase of the arrivals against the ticks (a sawtooth of one
    // block whose period is set by the device rate difference; the delay is
    // unchanged), so only a queue outside reference +- (1 block + margin)
    // is a delay change. Then the tag rate of that participant's sink only
    // is moved by a bounded, slew-limited amount (AOO's time filter turns it
    // into its resampling ratio) until the queue is back at the reference:
    // no block is dropped or repeated. Reference: the queue once the stream
    // has played `settleSec` after its last resync, at most AOO's nominal
    // buffer (a backlog is never the reference). AOO keeps estimating the
    // device rates and resampling; the guard acts only beyond them.
    struct Occupancy {
        // 0 off; 1 guard (default before APR-003); 2 proportional control on the tick-read
        // queue (research only: rejected, it follows the arrival phase).
        // 3 (default from APR-003 to APR-008): guard with a measured dose (BL-001). AOO follows a tag
        // rate change over ~20 s and the correction itself takes 12.5 s to
        // slew back, so mode 1, which stops at the reference, goes on
        // draining ~300 frames past it: harmless with 512 frames queued (256),
        // the whole queue at 128. What AOO finally drains is the integral of
        // the correction, so mode 3 applies the excess found when it starts,
        // slewing back included, and then waits `doseWaitSec`; excess that
        // comes later is left to the next dose.
        // 4 (BL-011, off by default; docs/OCCUPANCY_BL011.md): guard with a goal.
        // The tags carry the correction pre-emphasized by the inverse of AOO's
        // time filter (TagShaper), so the resampler follows it at once: what
        // is queued shows at every tick what is left to drain, whenever it
        // came. It drains until the queue is back at the goal, the mean it
        // held when it first settled, and may act again at once. The goal
        // outlasts an outage: a stream comes back to the delay it had.
        // 5 (default, APR-008; BL-004, docs/HEADROOM_BL004.md): 4, and what is
        // missing is refilled. The clocks of two machines differ: the queue of
        // one of them runs down until the stream breaks, without any fault.
        // The queue at the ticks cannot show that in time (a block of arrival
        // phase); the headroom can: how long before its turn the earliest
        // block of the last seconds came. More than half a block (at least
        // lowFrames) under what it was at first: the playback is slowed down,
        // by at most lowMaxPpm, until it is back. Never more
        // headroom than at first: a path that has become slower for good is made up for.
        int mode{5};
        double doseWaitSec{60};
        // Mode 3: a backlog that arrives as a step (a stalled device, 35 ms)
        // crosses the threshold while the filtered mean still rises, so the
        // excess at that moment is far too small. The dose is measured again
        // on every tick of this first part (many filterSec; the correction
        // has drained ~2 frames by its end) and then fixed.
        double doseMeasureSec{2};
        double maxPpm{250};        // bound of the correction (0.43 cent; drains 15 ms/min)
        double marginBlocks{0.0};  // beyond the one-block band
        // Mode 1 only. Shortage: mean queue under this many blocks is refilled (to +0.5).
        // 0 = off (default): measured, the healthy steady queue of a link can
        // be as low as 1.15 blocks, so a trigger high enough to act before an
        // underrun (the sawtooth reaches it at a mean of ~1 block) raised the
        // delay of normal links by 3-5 ms. A drift underrun is left to the
        // fast resync (one gap of 1-3 blocks, counted).
        double lowBlocks{0};
        double lowFrames{64};      // mode 5
        double lowMaxPpm{150};     // mode 5: bound of the refill. Clocks are less than 100 ppm apart
        double lendSec{160};       // mode 4, 5, with `adaptive` and the hold: a goal raised by one late moment, unused this long, is given back (BL-047)
        double headSettleSec{10};  // mode 5: playing without a break this long before its goal is taken
        double slewPpmPerSec{20};  // rate of change of the correction
        // The same for mode 4, where AOO's filter does not smooth it: slower, so
        // the pitch glides no faster than `quality` allows (engine_quality).
        double goalSlewPpmPerSec{12};
        double filterSec{0.25};    // queue mean (exponential)
        double settleSec{1.5};     // playing this long after a resync: reference taken
        double gainPpm{400};       // mode 2 only: per block of queue error
        // Bandwidth (Hz) of the participant's AOO sink time filter; 0 (the
        // default) keeps AOO's 0.008, a second-order lag of ~20 s between a
        // tag rate change and the resampling ratio - hence the low bound and
        // slew above. Faster filters (0.02-0.25, research) let a stronger
        // guard settle, but measured: after every fast resync AOO's resampler
        // then kept one block more (its ratio dipped under 1 and it truncates
        // the samples it holds: +5.3 ms), CLOCK_455F.md.
        float sinkDllHz{0.f};
        double fixedPpm{0};        // research only: a constant correction (when != 0)
        // At the end of the resync after an outage of a steadily playing
        // stream, a queue beyond AOO's nominal buffer + 1.5 blocks that came
        // in a burst is dropped while still silent (late burst; it resyncs).
        // BL-031, mode 3: so is what stays queued that far beyond it through the
        // resync of a participant that was never heard and 100 ms more (its
        // first data came late): dropLate.
        bool dropExcess{true};
    } occupancy{};
    // BL-013 C2 and BL-010 R2 (docs/ADAPTIVE_BL013.md 7), off by default: one
    // reserve per participant that follows the lateness of its data. `extra`
    // blocks of lead beyond `lead`: its blocks are handed to the device that
    // much earlier, so its data may come that much later.
    // - Grows only when it was too small: at the last moment for a block that
    //   is not there the stream is not ended. The device gets one block
    //   without an original (the recovery policy fills or holds it), the same
    //   tick waits on, and the reserve is one block larger. Nothing is lost.
    // - A stall beyond the budget's `most` ends the stream as without this, and the
    //   reserve is as before: a rare long one is not worth a lasting delay.
    //   What came late in a burst is dropped before the stream is heard again:
    //   it comes back with the delay it had.
    // - Not needed for calmSec (with spareMs to spare): handed back to AOO's
    //   queue, which the occupancy control (mode 3) drains by resampling. That
    //   stays the only control that takes sound away. calmSec doubles (to
    //   calmMaxSec) each time that turns out to have been too soon.
    // - With aooResendLimit -2 a lost block may use the reserve, too (C4,
    //   docs/ADAPTIVE_BL013.md 10): while an answer to its request can still
    //   come, its tick waits, but only for the reserve, not into the lead.
    //   Then it is given up as before: nothing is added to the reserve for it.
    // Needs leadSlack and occupancy mode 3 or 4; each participant waits for itself,
    // as with slackPerPeer. Nothing late: the same output as without it
    // (`stability`: the same, later by its floor).
    struct Adaptive {
        // BL-013 C4 (docs/ADAPTIVE_BL013.md 9): the same control with another
        // budget of delay. P2Engine::setAdaptivePolicy() changes it while it runs.
        enum class Policy : int { lowLatency = 0, balanced = 1, stability = 2 };
        // ms, rounded up to whole blocks; at most what the frame queue holds.
        struct Budget {
            double floorMs;  // there from the start, never handed back
            double keepMs;   // what one wait may add up to: late sound beyond that is dropped
                             // before it is heard again. More stays if more was there before, if
                             // the data is still late, or if it was dropped twice in dropSec
            double mostMs;   // how long a wait may last, with what there was
            double spareMs;
            double calmSec, calmMaxSec;
        };
        static constexpr Budget budget(Policy p) noexcept {
            return p == Policy::lowLatency ? Budget{0, 5, 20, 1, 10, 40}
                 : p == Policy::stability  ? Budget{10, 30, 30, 2, 60, 480}
                                           : Budget{0, 20, 20, 1, 20, 160};
        }
        static constexpr double dropSec{2};
        bool on{false};
        Policy policy{Policy::balanced};
        // The tools' option adapt=0|1|low|balanced|stability (1: balanced).
        bool set(const std::string& v) noexcept {
            const bool low = v == "low", stable = v == "stability";
            if (!low && !stable && v != "balanced" && v != "0" && v != "1") return false;
            on = v != "0";
            policy = low ? Policy::lowLatency : stable ? Policy::stability : Policy::balanced;
            return true;
        }
        const char* text() const noexcept {
            return !on ? "0" : policy == Policy::lowLatency ? "low" : policy == Policy::stability ? "stability" : "1";
        }
    } adaptive{};
    // The behaviour before APR-003, APR-004, APR-005 (D-032, D-037, D-046) and APR-010. Kept
    // for comparison and as the way back until Phase H decides.
    void previousDefaults() noexcept {
        leadSlack = false;
        occupancy.mode = 1;
        txLateBlocks = 0;
        steadyRefill = false;
        aooResendLimit = -1;
        autoLead = false;
    }
};

// The options of D-032 and APR-002 in effect, for the tools' logs.
inline std::string optionsText(const P2Config& c) {
    return "slack=" + std::to_string(int(c.leadSlack)) + " occ=" + std::to_string(c.occupancy.mode) + " txlate=" +
           std::to_string(std::min(c.txLateBlocks, c.lead)) + " hold_ms=" + std::to_string(c.recovery.supplyHoldMs) +
           " trim=" + std::to_string(int(c.trimStart)) + " refill=" + std::to_string(int(c.steadyRefill)) +
           " slack_peer=" + std::to_string(int(c.slackPerPeer)) + " resend=" + std::to_string(c.aooResendLimit) +
           " conceal=" + std::to_string(int(c.recovery.conceal)) + " adapt=" + c.adaptive.text() + " skip=" + std::to_string(int(c.recovery.skipStall)) +
           " autolead=" + std::to_string(int(c.autoLead)) + " stereo=" + std::to_string(int(c.sendChannels == 2)) + " sinc=" + std::to_string(int(c.sincResampler)) +
           " limit=" + std::to_string(int(c.limiter)) + " repeat=" + (c.repeatAuto ? "auto" : std::to_string(c.repeatAfter)) + " prio=" + std::to_string(int(c.net.priority));
}

// Lock-free counters: one writer each, read by the owner.
struct P2Stats {
    // device thread
    std::atomic<U> callbacks{}, framesMissing{}, framesPresent{}, maxCallback{}, minCallback{~U(0)}, notReady{}, partial{};
    std::atomic<U> captureFrames{}, captureDropped{};
    std::atomic<U> stallSkips{}, stallFrames{};  // BL-022, skipStall: times and frames skipped
    // TX worker
    std::atomic<U> txBlocks{}, txZero{}, txLate{}, txEnqueueFail{}, txNoClock{}, txUnknown{};
    // BL-019: blocks past the deadline that kept their PCM (txLate counts the
    // zeroed ones), the longest time past the deadline (either kind)
    std::atomic<U> txLateSent{}, txLateMaxUs{};
    std::atomic<U> txRepeats{}, txRepeatsLate{};  // BL-050: datagrams sent a second time, and not because it was too late
    std::atomic<U> txRepeatTrials{}, txRepeatFails{};  // BL-051 repeatAuto: times copies were begun, and given up as of no use
    // RX worker
    std::atomic<U> rxTicks{}, rxPlaying{}, rxLate{}, rxBusy{}, rxOverflow{}, rxWakeLateMaxUs{}, rxNoClock{};
    std::atomic<U> clockSteps{}, clockSkipped{};
    // BL-017: the device's rate against this computer's clock (ppm x 1000), INT64_MIN: not known yet.
    std::atomic<std::int64_t> clockMilliPpm{INT64_MIN};
    std::atomic<U> rxUnknown{}, rxTickMaxUs{}, rxTickSumUs{};  // 4.5.5d: drops from unknown senders, tick cost
    std::atomic<U> rxWakeLateTicks{};  // 4.5.5e: RX ticks that ran more than half a period late
    // BL-001 leadSlack: ticks that waited for data, those whose data did not
    // come in time, the longest wait
    std::atomic<U> rxSlackTicks{}, rxSlackExpired{}, rxSlackMaxUs{};
    void reset() {
        for (auto* a : {&callbacks, &notReady, &partial, &framesMissing, &framesPresent, &maxCallback, &captureFrames, &captureDropped,
                        &txBlocks, &txZero, &txLate, &txEnqueueFail, &txNoClock, &txUnknown, &rxTicks, &rxPlaying, &rxLate,
                        &rxBusy, &rxOverflow, &rxWakeLateMaxUs, &rxNoClock, &clockSteps, &clockSkipped, &rxUnknown,
                        &rxTickMaxUs, &rxTickSumUs, &rxWakeLateTicks, &rxSlackTicks, &rxSlackExpired, &rxSlackMaxUs,
                        &txLateSent, &txLateMaxUs, &txRepeats, &txRepeatsLate, &txRepeatTrials, &txRepeatFails, &stallSkips, &stallFrames})
            a->store(0);
        clockMilliPpm.store(INT64_MIN);
        minCallback.store(~U(0));
    }
};

// BL-013 C1 (docs/ADAPTIVE_BL013.md; report only, nothing in the engine reads
// it): how long before it was needed a participant's data came in. For every new
// data block: the last moment the RX tick that needs it may run, minus when this
// engine's RX worker took it from the socket. Negative: so much too late.
// Counted per second of ticks, by the worst block of that second. A lost block
// is not a late one: the time a later block is due follows from its sequence.
// Whole blocks of delay that an outage left on top of the buffer are taken off
// (the seconds tell what the buffer itself gives), but not in tooLate.
struct MarginStats {
    static constexpr int binUs = 500, half = 100;  // -50 ms .. +50 ms; beyond: the end bins
    std::atomic<U> bins[2 * half]{};     // seconds whose worst margin is in [i - half, i - half + 1) binUs
    std::atomic<U> seconds{}, blocks{};  // seconds counted, blocks measured
    std::atomic<U> tooLate{};            // blocks past the last moment
    std::atomic<U> behind{};             // out of order or resent: not measured
    std::atomic<U> unsure{};             // the own worker had not looked for long: arrival time unknown, not measured
    std::atomic<std::int64_t> worstUs{INT64_MAX};
    static int binOf(double us) noexcept { return int(std::clamp(std::floor(us / binUs), double(-half), double(half - 1))) + half; }
    void second(double us) noexcept {
        bins[binOf(us)].fetch_add(1, std::memory_order_relaxed);
        seconds.fetch_add(1, std::memory_order_relaxed);
        if (std::int64_t(us) < worstUs.load(std::memory_order_relaxed)) worstUs.store(std::int64_t(us), std::memory_order_relaxed);
    }
    void reset() noexcept {
        for (auto& b : bins) b.store(0, std::memory_order_relaxed);
        for (auto* a : {&seconds, &blocks, &tooLate, &behind, &unsure}) a->store(0, std::memory_order_relaxed);
        worstUs.store(INT64_MAX, std::memory_order_relaxed);
    }
    // Whole blocks of `periodUs` the receive buffer lacks (> 0) or could have
    // done without (< 0) for all but the `allow` worst seconds. Nothing is
    // taken off after less than `minSeconds`: a quiet start proves little.
    // This is the measured amount alone, without a reserve for what was not seen.
    int advise(double periodUs, U allow = 0, U minSeconds = 10) const noexcept {
        const U n = seconds.load(std::memory_order_relaxed);
        if (n <= allow) return 0;
        U seen = 0;
        int i = 0;
        while (i < 2 * half - 1 && (seen += bins[i].load(std::memory_order_relaxed)) <= allow) ++i;
        const double us = double(i - half) * binUs;  // the bin's lower edge
        if (us < 0) return int(std::ceil(-us / periodUs));
        return n < minSeconds ? 0 : -int(std::floor(us / periodUs));
    }
};

// Stage 4.5.5d: one participant slot's counters (one writer each).
struct PeerStats {
    MarginStats margin;  // BL-013 C1, RX worker
    // device thread
    std::atomic<U> callbacks{}, notReady{}, framesPresent{}, framesMissing{};
    // 4.5.5e device thread: present = played + zeroed + held; concealed frames are
    // gap frames or (BL-014) zeroed ones that were filled (never counted as played); ramps = fade-ins started
    std::atomic<U> framesPlayed{}, framesHeld{}, framesConcealed{}, ramps{};
    // APR-005: frames of lost blocks, heard as zeros while the stream goes on.
    // No interruption, and not the sender's sound either: not in framesPlayed.
    std::atomic<U> framesZeroed{};
    // APR-006: frames without an original (of a gap or a lost block) that were
    // silent in an open output. The other ones are framesConcealed.
    std::atomic<U> framesSilent{};
    // BL-013 C2 RX worker: the extra lead now and at most (blocks), how often the
    // stream waited past its limit, for how many blocks, how many of them were
    // lost in the end (not played as zeros on top), and blocks handed back.
    std::atomic<U> extraNow{}, extraMax{}, waits{}, waitBlocks{}, waitLost{}, extraBack{};
    std::atomic<U> waitDropped{};  // BL-013 C4: blocks that came in a wait and were dropped (keepMs)
    std::atomic<U> resendWaits{};  // BL-013 C4: ticks that waited for an answer to a request
    std::atomic<U> overrunCut{};   // BL-040: blocks beyond the goal, cut out because AOO's queue was full
    std::atomic<U> lateDropped{};  // BL-010 R2, BL-031: blocks that came too late in a burst, taken out while silent
    // RX worker
    std::atomic<U> ticks{}, playing{}, late{}, busy{}, overflow{}, aheadSum{}, aheadMin{~U(0)}, aheadMax{}, aheadN{};
    // 4.5.5e RX worker. arrivals: datagrams handed to the slot's sink.
    // aoo*: the sink's own events (lost/reordered/resent/gap blocks, source
    // state stop/play). Stream state: entries into gap, starved, resync and
    // back to playing; resets = AOO source queue resets (resume or stale
    // backlog); heldBlocks = playable blocks not played during resync.
    // Recovery = RX ticks from the first unplayable tick to playing again.
    std::atomic<U> arrivals{}, aooRejected{}, aooLost{}, aooReordered{}, aooResent{}, aooGap{}, aooStop{}, aooPlay{};
    std::atomic<U> gaps{}, starves{}, resyncs{}, resumes{}, resets{}, staleResets{}, heldBlocks{};
    std::atomic<U> recoverTicksSum{}, recoverTicksMax{}, recoverN{}, outageTicksMax{};
    std::atomic<U> faultDropped{}, faultHeld{}, faultReleased{}, faultDiscarded{};
    std::atomic<U> arrivalResets{};  // 4.5.5f: fast resyncs (reset on the first data after an outage)
    // 4.5.5f RX worker: AOO audio queue fill after each process (1/1000 of
    // its capacity; AOO counts whole blocks), summed for a mean.
    std::atomic<U> fillSum{}, fillN{};
    std::atomic<U> waitingFrames{};  // BL-023: frames received and not played yet when the last block was handed on
    // 4.5.5f occupancy control (RX worker): correction now (ppm x 1000,
    // signed), its reference queue (samples), ticks at the bound.
    std::atomic<std::int64_t> corrMilliPpm{}, corrMaxMilliPpm{};
    std::atomic<U> bufferFrames{};  // BL-037: AOO's buffer for this sender's stream, in frames here (0: none yet)
    std::atomic<U> occRef{}, corrTicks{}, guardActs{}, excessDrops{};
    std::atomic<U> startTrims{};  // BL-012 B3: blocks removed while the output was locked
    std::atomic<U> refills{};     // BL-027: ticks saved from a false underrun by taking the next block
    std::atomic<U> givenUp{};     // BL-029: blocks (of aooLost) still waited for when they had to play
    // APR-005: blocks asked for again (each request); blocks that came behind
    // later ones, resent or out of order, in time or not (aooResent and
    // aooReordered: those of them still of use).
    std::atomic<U> resendAsked{}, resendCame{};
    std::atomic<U> twice{};       // BL-050: datagrams that had come before, byte for byte (dropped)
    std::atomic<U> resendRefused{};  // BL-032: datagrams of this participant that asked for more than is sent again
    std::atomic<U> falseGaps{};   // interruptions (of `gaps`) with a playable block still queued (Shortage::falseUnderrun)
    void reset() {
        for (auto* a : {&callbacks, &notReady, &framesPresent, &framesMissing, &framesPlayed, &framesHeld, &framesConcealed, &ramps,
                        &ticks, &playing, &late, &busy, &overflow, &aheadSum, &aheadMax, &aheadN, &arrivals, &aooRejected,
                        &aooLost, &aooReordered, &aooResent, &aooGap, &aooStop, &aooPlay, &gaps, &starves, &resyncs, &resumes,
                        &resets, &staleResets, &heldBlocks, &recoverTicksSum, &recoverTicksMax, &recoverN, &outageTicksMax,
                        &faultDropped, &faultHeld, &faultReleased, &faultDiscarded, &arrivalResets, &fillSum, &fillN, &waitingFrames})
            a->store(0);
        corrMilliPpm.store(0);
        corrMaxMilliPpm.store(0);
        occRef.store(0);
        bufferFrames.store(0);
        corrTicks.store(0);
        guardActs.store(0);
        excessDrops.store(0);
        startTrims.store(0);
        refills.store(0);
        falseGaps.store(0);
        givenUp.store(0);
        framesZeroed.store(0);
        framesSilent.store(0);
        for (auto* a : {&extraNow, &extraMax, &waits, &waitBlocks, &waitLost, &extraBack, &waitDropped, &lateDropped, &overrunCut, &resendWaits}) a->store(0);
        resendAsked.store(0);
        resendCame.store(0);
        twice.store(0);
        resendRefused.store(0);
        margin.reset();
        aheadMin.store(~U(0));
    }
};

enum class PeerState : U { vacant = 0, active = 1, removing = 2 };

// Stage 4.5.5e: one participant's stream, as the RX worker sees it
// (docs/RECOVERY_455E.md). Bound to the participant's epoch: a state of an
// earlier incarnation of the slot reads as absent.
enum class StreamState : U { absent = 0, playing = 1, gap = 2, starved = 3, resync = 4, retired = 5 };
inline const char* streamStateName(StreamState s) noexcept {
    static const char* n[]{"absent", "playing", "gap", "starved", "resync", "retired"};
    return U(s) < 6 ? n[U(s)] : "?";
}

// Stage 4.5.5e research fault injection at the RX socket boundary (tests and
// p2multi only; unset in normal use). Called on the RX worker.
struct RxFault {
    void* data{};
    // Per datagram from slot `slot`'s peer: 0 deliver, 1 drop, 2 hold.
    int (*verdict)(void* data, unsigned slot, U nowUs){};
    // Optional, before verdict: whether the datagram is a block behind later ones
    // (an answer to a request, or out of order).
    void (*behind)(void* data, bool yes){};
    // Each RX step, per held datagram (in arrival order): deliver it now?
    bool (*release)(void* data, unsigned slot, U nowUs){};
};

// BL-001 diagnostics (research, off unless set): one participant's stream
// state changes and unplayable ticks in time order, with what the RX worker
// saw. Pre-allocated by the owner; one writer (the RX worker), no locks.
struct StreamEvent {
    U us{}, tick{};             // engine clock, RX tick
    unsigned slot{};
    StreamState from{}, to{};   // equal: an unplayable tick without a change
    bool playable{};
    unsigned arrived{};         // blocks since the previous tick
    U sinceArrivalUs{};         // since the newest datagram (~0: none yet)
    U wakeLateUs{};             // this tick ran this long after it was due
    float fill{};               // AOO queue fill ratio after the tick (-1: unknown)
    Shortage why{};             // !playable: what AOO lacked
    double corrPpm{};           // occupancy correction now
    U resets{};                 // the slot's AOO queue resets so far
};
struct StreamLog {
    explicit StreamLog(std::size_t capacity) : v(capacity) {}
    void add(const StreamEvent& e) noexcept {
        const auto i = n.load(std::memory_order_relaxed);
        if (i >= v.size()) { lost.fetch_add(1, std::memory_order_relaxed); return; }
        v[i] = e;
        n.store(i + 1, std::memory_order_release);
    }
    std::vector<StreamEvent> v;
    std::atomic<std::size_t> n{0};
    std::atomic<U> lost{0};
};

// BL-010: one interruption of one participant's sound, as the device played it
// (docs/RECOVERY_BL010.md). Counted from the participant's first frame without
// stream PCM, or from when the output opened if that was later. Blocks AOO filled with zeros for lost packets count as played
// (PeerStats::aooLost). Report only: nothing in the engine reads it.
struct Outage {
    // resumed: the stream plays again. locked: the output ended in it (`end`:
    // why) and stays silent until an explicit Recover, whatever the stream
    // does. left: the participant was removed. closed: the device was.
    enum class Result : std::uint8_t { resumed, locked, left, closed };
    U who{};              // participant incarnation (P2Engine::peerWho)
    unsigned slot{};
    Shortage why{};       // what was missing when it began
    U from{}, frames{};   // device output position, length
    U silent{};           // frames of it (whole callbacks) in which no participant played, and no concealment either (APR-006)
    U filled{};           // APR-006: frames of it that carried concealment; the rest of `frames` was silent for this participant
    bool heard{};         // the output was open during it
    Result result{};
    OutputEnd end{OutputEnd::none};
    // A short interruption that went by without the user / silence that lasts.
    bool recovered() const noexcept { return heard && result == Result::resumed; }
    bool lasting() const noexcept { return result == Result::locked; }
};
inline const char* outageResultName(Outage::Result r) noexcept {
    static const char* n[]{"resumed", "locked", "left", "closed"};
    return std::size_t(r) < 4 ? n[std::size_t(r)] : "?";
}
// One writer (the device callback, or the owner while none can run), one
// reader (the owner). A full log loses the newest and counts it.
class OutageLog {
public:
    static constexpr std::size_t size = 256;
    void add(const Outage& o) noexcept {
        const U w = w_.load(std::memory_order_relaxed);
        if (w - r_.load(std::memory_order_acquire) >= size) { lost_.fetch_add(1, std::memory_order_relaxed); return; }
        v_[w % size] = o;
        w_.store(w + 1, std::memory_order_release);
    }
    bool take(Outage& o) noexcept {
        const U r = r_.load(std::memory_order_relaxed);
        if (r == w_.load(std::memory_order_acquire)) return false;
        o = v_[r % size];
        r_.store(r + 1, std::memory_order_release);
        return true;
    }
    U lost() const noexcept { return lost_.load(std::memory_order_relaxed); }

private:
    std::array<Outage, size> v_{};
    std::atomic<U> w_{0}, r_{0}, lost_{0};
};

// APR-010 (docs/CALLBACK_BL041.md): the lead of the last open() and why it is that.
struct LeadInfo {
    enum class Why : std::uint8_t {
        asSet,     // P2Config::lead, which is enough (or P2Config::autoLead is off)
        callback,  // more, for the size of the device's callbacks
        varying,   // more, for the callbacks this device made when it was open last (not all of its buffer's size)
        tooLong    // none is enough: not opened. A smaller device buffer or a larger P2Config::block
    };
    unsigned set{};       // P2Config::lead
    unsigned used{};      // tooLong: 0
    double addedMs{};     // of delay, by used - set
    Why why{Why::asSet};
    U callback{};         // the device's buffer (frames), 0: no device yet
    // summary() only, 0: not called yet, or none is. What the callbacks since
    // open ask for, at least `set`. Not `used`: restart() would use it. Before the
    // first Recover an app can do that unheard (a DAW announces its largest block,
    // not the one it sends).
    unsigned enough{};
};
inline const char* leadWhyName(LeadInfo::Why w) noexcept {
    static const char* n[]{"as_set", "callback", "varying_callback", "too_long"};
    return std::size_t(w) < 4 ? n[std::size_t(w)] : "?";
}

// BL-023 (docs/INTEGRATION.md): what an app needs to show, in one read. Status
// only: nothing in the engine reads it, and nothing in it is a reason to press
// Recover without the user. Its parts are read one after the other, so for a
// callback or so they may not belong to the same moment.
struct EngineSummary {
    enum class Output : std::uint8_t {
        closed,         // no device open
        fault,          // the device ended (`fault`)
        notResponding,  // open, but its driver has not called for quietUs. Not a fault: it may come back
        locked,         // silent until an explicit Recover (`why`: what ended it)
        waiting,        // open, silent for a moment: nobody's sound is there (supplyHoldMs)
        open
    };
    enum class Action : std::uint8_t {
        none,
        wait,     // a Recover would be refused now: nobody's sound is there, or the device does not call
        recover,  // the user may press Recover
        reopen    // open() or restart() first, then Recover
    };
    enum class Sound : std::uint8_t {
        none,         // no participant in this slot
        starting,     // not heard since it was added or the device opened
        playing,      // its sound is there, also while the output is locked or it is muted
        interrupted,  // it was
        leaving       // removed, the slot is not free yet
    };
    static constexpr double silent = -120;  // dB: no sound at all
    struct Peer {
        Sound sound{Sound::none};
        U who{}, id{};                            // P2Engine::peerWho, peerId
        StreamState stream{StreamState::absent};  // what the network side is doing about it
        unsigned channels{};                      // of its stream, 0: not known yet
        // Its sound that has come but not been played, now (ms). Goes up and
        // down with every packet: average it to show it. Not the delay from
        // player to listener, which has the peer's side, the network and both
        // devices on top. Negative: not playing.
        double waitingMs{-1};
        // Its loudest sample in the last 0.1 to 0.2 s (dB of full scale), as it
        // arrived: before its gain, pan and mute, also while the output is
        // locked. For a level bar. silent: nothing, or not playing.
        double levelDb{silent};
    };
    Output output{Output::closed};
    Action action{Action::reopen};
    OutputEnd why{OutputEnd::none};  // locked, fault. none: not opened by a Recover yet, or ended this moment
    DeviceFault fault{DeviceFault::none};
    U quietUs{};                     // notResponding: for how long
    bool ownerLost{};                // revoked, or no heartbeat() for a second
    // BL-041: the device takes more at once than P2Config::lead has ready (its
    // largest callback since open): part of every such callback is silent, or
    // is as soon as a worker is a little late. No interruption, lock or fault
    // tells of it, and Recover does not help. leadNeeded: the least lead that
    // is enough; 0 with callbackTooLong: none is, only a smaller device
    // buffer or a larger P2Config::block. What `adaptive` adds is not counted.
    // With P2Config::autoLead only if the sizes turned out to vary: restart()
    // uses leadNeeded then. Or, closed, since open() refused the device.
    bool callbackTooLong{};
    unsigned leadNeeded{};
    LeadInfo lead{};                 // APR-010: of the last open()
    // BL-049: how much louder than the output ceiling the participants together
    // were at most in the last second or two (dB), 0: not. Without
    // P2Config::limiter that is cut off and sounds distorted; with it they
    // are turned down for the moment. Turning them down by this much avoids both.
    double overDb{};
    // The loudest sample handed to the device in the last 0.1 to 0.2 s (dB of
    // full scale), for a level bar. Never above the ceiling (-6.0), so it does
    // not tell of too loud a sum: overDb does. Without InputPath::setMonitor.
    // silent: nothing, or the output is not open.
    double outputDb{silent};
    // BL-053: the own input in the last second or two, also while nothing is
    // sent or it is muted. inputDb: its loudest sample as the device delivered it (dB of full
    // scale, inputNone: none at all). inputFull: that reached full scale, so
    // the converter most likely cut it off: only the knob on the interface (or
    // the DAW) helps. inputOverDb: how far InputPath::setGain takes it above
    // full scale, where it is cut off: lower that gain by as much. 0: not.
    static constexpr double inputNone = silent;
    double inputDb{inputNone}, inputOverDb{};
    bool inputFull{};
    bool sending{};                  // own sound goes out
    SendOff sendOff{SendOff::start}; // !sending: why
    std::array<Peer, packetSources> peers{};  // by slot
};
inline const char* summaryName(EngineSummary::Output o) noexcept {
    static const char* n[]{"closed", "fault", "not_responding", "locked", "waiting", "open"};
    return std::size_t(o) < 6 ? n[std::size_t(o)] : "?";
}
inline const char* summaryName(EngineSummary::Action a) noexcept {
    static const char* n[]{"none", "wait", "recover", "reopen"};
    return std::size_t(a) < 4 ? n[std::size_t(a)] : "?";
}
inline const char* summaryName(EngineSummary::Sound s) noexcept {
    static const char* n[]{"none", "starting", "playing", "interrupted", "leaving"};
    return std::size_t(s) < 5 ? n[std::size_t(s)] : "?";
}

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

// BL-059: what an app may do with its own input. The permission to send is not
// here: only P2Engine gives it, and only after what it checks (enableSend()).
class InputControl {
public:
    explicit InputControl(InputPath& path) noexcept : probe(path.probe), path_(path) {}
    bool setGain(float g) noexcept { return path_.setGain(g); }
    void setMute(bool m) noexcept { path_.setMute(m); }
    bool setMonitor(bool on, float level) noexcept { return path_.setMonitor(on, level); }
    float takePeak(int channel) noexcept { return path_.takePeak(channel); }
    float gain() const noexcept { return path_.gain(); }
    bool muted() const noexcept { return path_.muted(); }
    bool monitoring() const noexcept { return path_.monitoring(); }
    float monitorLevel() const noexcept { return path_.monitorLevel(); }
    int channels() const noexcept { return path_.channels(); }
    bool enabled() const noexcept { return path_.enabled(); }
    SendOff offReason() const noexcept { return path_.offReason(); }
    InputPath::Recent recent() const noexcept { return path_.recent(); }
    const InputProbe& probe;

private:
    InputPath& path_;
};

class P2Engine {
public:
    static constexpr std::size_t maxPeers = packetSources;
    // The repository's tests alone define it, to reach past the engine.
    friend struct P2EngineTestAccess;

    P2Engine(DeviceBackend& backend, P2Config cfg, MonotonicClock clock = {nullptr, steadyUs},
             Sleeper sleeper = {nullptr, steadySleep})
        : cfg_(cfg), clock_(clock), sleeper_(sleeper), input_(clock.now),
          session_(backend, clock, SourceFeed{this, &P2Engine::fillThunk, &P2Engine::resetThunk, &P2Engine::acceptThunk}),
          slots_(std::make_unique<std::array<Slot, maxPeers>>()) {
        cfg_.block = std::clamp<unsigned>(cfg_.block, 16, unsigned(maxFrames));
        cfg_.lead = std::max(1u, cfg_.lead);
        lead_.set = lead_.used = cfg_.lead;
        cfg_.sendChannels = std::clamp(cfg_.sendChannels, 1u, 2u);
        cfg_.repeatAfter = std::clamp(cfg_.repeatAfter, cfg_.repeatAuto ? 1u : 0u, 4u);
        cfg_.peers = std::clamp<unsigned>(cfg_.peers, 1, unsigned(maxPeers));
        cfg_.recovery.rampFrames = std::min(cfg_.recovery.rampFrames, cfg_.block);
        cfg_.recovery.concealFrames = std::clamp(cfg_.recovery.concealFrames, 1u, Concealer::longest);
        shape_ = {cfg_.recovery.rampFrames, cfg_.recovery.conceal ? cfg_.recovery.concealFrames : 0u};
        adaptive_ = cfg_.adaptive.on && cfg_.leadSlack && cfg_.occupancy.mode >= 3;
        policy_.store(int(cfg_.adaptive.policy), std::memory_order_relaxed);
        budget_ = P2Config::Adaptive::budget(cfg_.adaptive.policy);
        toDeadline_ = cfg_.aooResendLimit == -2;
        // C4: 3 later blocks (AOO's rule, for blocks merely out of order) are 4 ms
        // with 64 frames but 16 ms with 256: there the time to answer would be
        // gone. The same time for every size of the sender's blocks instead.
        askAfter_ = adaptive_ && toDeadline_ ? 192 : 0;
        sizeBuffer(rate_);
        session_.setSources(cfg_.peers);
        if (cfg_.deviceStallMs) session_.setStallLimit(std::max(100u, cfg_.deviceStallMs) * U(1000));
        session_.setLimiter(cfg_.limiter);
        session_.setSupplyHold(cfg_.recovery.supplyHoldMs, cfg_.recovery.supplyHoldRefill, cfg_.recovery.conceal ? VirtualDevice::maxSupplyFillMs : 0);
        for (unsigned i = 0; cfg_.repeatAfter && i < cfg_.peers; ++i) (*slots_)[i].copies.at.resize(Copies::most);
        for (auto& sl : *slots_) sl.queue.reset(cfg_.block, adaptive_ ? FrameQueue::slots : FrameQueue::normal, cfg_.recovery.skipStall);
        input_.setInputOpen(true);
        session_.setTimeline(&timeline_);
        readUs_ = clock_.now(clock_.data);
        ports_ = tx_.open(cfg_.net.anyInterface, cfg_.net.txPort) && rx_.open(cfg_.net.anyInterface, cfg_.net.rxPort);
    }
    ~P2Engine() { close(); }
    P2Engine(const P2Engine&) = delete;
    P2Engine& operator=(const P2Engine&) = delete;

    // Both UDP ports are open (a fixed port can be in use by another program).
    bool portsOpen() const noexcept { return ports_; }
    // ---- participants (owner thread). The peer is another engine in this
    // process (loopback); its TX and RX sockets are the slot's addresses.
    // Returns the slot, or -1 (no vacant slot, ports not open, no address: a
    // peer bound to every interface is reached with addRemote).
    int addPeer(const P2Engine& peer, U peerId) {
        if (!peer.ports_ || peer.cfg_.net.anyInterface) return -1;
        return addRemote(peer.rx_.address(), peer.tx_.address(), peerId);
    }
    // BL-017: an engine in another process or on another computer, which adds
    // this one the same way. peerRx: where it receives; peerTx: where it
    // sends from, as seen from here. Either side may start first or restart.
    int addRemote(const sockaddr_in& peerRx, const sockaddr_in& peerTx, U peerId) {
        if (!ports_ || !usable(peerRx) || !usable(peerTx)) return -1;
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            const U c = sl.ctl.load(std::memory_order_acquire);
            if (PeerState(c & 3) != PeerState::vacant) continue;
            sl.peerRx = peerRx;  // where our source sends
            sl.peerTx = peerTx;  // where the peer's source sends from
            sl.peerId = peerId;
            sl.who.store(++nextWho_, std::memory_order_relaxed);
            sl.stats.reset();
            if (open_ && !sl.sink && !makeSink(sl)) return -1;
            sl.ctl.store((((c >> 2) + 1) << 2) | U(PeerState::active), std::memory_order_release);
            if (cfg_.net.priority) {
                priority_.add(tx_.socket(), peerRx);  // the sound
                priority_.add(rx_.socket(), peerTx);  // answers and requests for lost blocks
            }
            return int(i);
        }
        return -1;
    }
    // BL-052, net.priority: what the system answered, two for each peer's addresses
    // (the same again: not counted again). Any thread.
    NetPriority::State priority() const noexcept { return priority_.state(); }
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
    // BL-015: channels of the participant's stream (1 or 2), 0: not known yet.
    unsigned peerChannels(unsigned slot) const noexcept {
        if (slot >= maxPeers || peerState(slot) != PeerState::active) return 0;
        const auto& sl = (*slots_)[slot];
        const U v = sl.channelsSeen.load(std::memory_order_acquire);
        return (v >> 2) == (sl.ctl.load(std::memory_order_acquire) >> 2) ? unsigned(v & 3) : 0;
    }
    // Stage 4.5.5e: the slot's stream state for its current participant
    // (vacant: absent; removing: retired; a state the RX worker published for
    // an earlier participant of the slot: absent).
    StreamState peerStream(unsigned slot) const noexcept {
        if (slot >= maxPeers) return StreamState::absent;
        const auto& sl = (*slots_)[slot];
        const U c = sl.ctl.load(std::memory_order_acquire);
        if (PeerState(c & 3) == PeerState::removing) return StreamState::retired;
        if (PeerState(c & 3) != PeerState::active) return StreamState::absent;
        const U v = sl.stream.load(std::memory_order_acquire);
        return (v >> 8) == (c >> 2) ? StreamState(v & 0xFF) : StreamState::absent;
    }
    // Research fault injection (owner, before start; docs/RECOVERY_455E.md).
    // Allocates the hold buffer here, never on a worker.
    void setRxFault(RxFault f) {
        fault_ = f;
        if (f.verdict && held_.empty()) held_.resize(heldCapacity);
    }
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

    // BL-015, owner: P2Config::sendChannels from the next open() or restart()
    // on. The peers follow by themselves: to them it is a new stream.
    void setSendChannels(unsigned channels) noexcept { cfg_.sendChannels = std::clamp(channels, 1u, 2u); }
    // Owner. Opens the device (output locked) and sets up fresh AOO objects.
    // Workers are not started: start() (threads) or the step API (tests).
    OpenError open(const DeviceRequest& request) {
        // Before anything is touched: the callbacks of a device that is open use it (BL-059).
        if (running_ || session_.state() != DeviceState::closed) return OpenError::busy;
        freeAoo();
        const bool fromDevice = cfg_.input == InputSource::device;
        input_.configure(cfg_.sendChannels == 2 && (!fromDevice || request.inputs == 2) ? 2 : 1);
        if (request.inputs > 0 && fromDevice) {
            session_.setCapture(CaptureFeed{this, &P2Engine::captureThunk, nullptr, nullptr});
        } else {
            session_.setCapture(CaptureFeed{});
        }
        request_ = request;
        lead_ = {cfg_.lead, cfg_.lead};
        const auto e = session_.open(request);
        if (e != OpenError::none) return e;
        if (!setupAoo()) {
            session_.close();
            freeAoo();
            return OpenError::prepare;
        }
        // BL-022: the system kept what the peers sent while the device was closed
        // (seconds of it, by its buffer size). Read at once it would be old sound
        // and break the stream just begun. What is recent begins it sooner.
        if (const U now = clock_.now(clock_.data), last = std::max(readUs_, lookUs_); now > last + 100000) {
            rx_.discard();
            tx_.discard();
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
        noteOwner();
        session_.close();
        endOutages();
        freeAoo();
    }
    // Explicit only: new generation, new AOO objects, output locked again.
    OpenError restart() {
        const bool was = running_;
        stopWorkers();
        noteOwner();
        session_.close();
        const auto e = open(request_);
        if (e == OpenError::none && was) start();
        return e;
    }
    // Owner, periodically: faults become a closed device (no reopen).
    DeviceState service() noexcept {
        noteOwner();
        return session_.service();
    }

    // ---- owner control (Audio Core and send permission)
    Authority authority() const noexcept { return session_.authority(); }
    // False: closed, or the owner is gone for good (revoked, or too late). Then
    // nothing is sent either, however it was lost, until open() or restart()
    // and an applied Recover after it (BL-057).
    bool heartbeat() noexcept {
        input_.renew(clock_.now(clock_.data));
        const bool held = session_.heartbeat(session_.authority());
        noteOwner();
        return held;
    }
    Result submitRecover(U id) noexcept {
        Command c{};
        c.authority = session_.authority();
        c.kind = CommandKind::recover;
        c.id = id;
        c.explicitRecovery = true;
        c.safetyRevision = session_.revision();
        if (unservable()) {  // APR-010: not opened over sound that has to go missing
            Result r{};
            r.command = c;
            r.reason = Reason::outputUnavailable;
            return r;
        }
        return session_.submit(c);
    }
    // APR-010, owner: no lead is enough for the callbacks that came since open().
    bool unservable() const noexcept {
        const U largest = biggest_.load(std::memory_order_relaxed);
        return cfg_.autoLead && largest && session_.state() == DeviceState::open && !leadHere(largest, callbackGcd_.load(std::memory_order_relaxed), rate_);
    }
    // A Recover that was applied, but that a Stop, revoke() or another open()
    // overtook before the host reads it here, opened nothing that is still open:
    // it is reported as rejected, like one the Stop overtook in the queue (BL-057).
    bool poll(Result& r) noexcept {
        if (!session_.poll(r)) return false;
        if (r.command.kind == CommandKind::recover && r.outcome == Outcome::applied) {
            if (r.command.authority.owner != session_.authority().owner || !session_.owned()) {
                r.outcome = Outcome::rejected;
                r.reason = Reason::staleAuthority;
            } else if (stopped_ && r.command.safetyRevision <= stoppedAt_) {
                r.outcome = Outcome::rejected;
                r.reason = Reason::unsafeRevision;
            } else {
                stopped_ = false;
            }
        }
        return true;
    }
    // False: no input, the owner is gone, or no Recover was applied (and read
    // with poll()) since the last Stop or loss of the owner. Opening the device
    // again undoes neither (BL-057).
    bool enableSend() noexcept { return !stopped_ && session_.owned() && input_.enable(); }
    // Emergency Stop: send off, output stopped. Never resumes by itself.
    bool emergencyStop() noexcept {
        input_.disable(SendOff::emergencyStop);
        lockSend();
        return session_.stop(session_.authority());
    }
    // The owner gives up control: send off and output stopped until open() or
    // restart(), and then a Recover, as after a Stop.
    bool revoke() noexcept {
        input_.disable(SendOff::controlLost);
        lockSend();
        return session_.revoke(session_.authority());
    }

    // BL-059: to read only. What opens, stops or recovers goes through the
    // engine, or it would not know and could allow what it must refuse.
    const DeviceSession& session() const noexcept { return session_; }
    InputControl input() noexcept { return InputControl{input_}; }
    const P2Stats& stats() const noexcept { return stats_; }
    const P2Config& config() const noexcept { return cfg_; }
    U synthFrames() const noexcept { return synthFrame_; }  // driver thread (BL-017): of the synthetic input so far
    double rate() const noexcept { return rate_; }
    const Port& txPort() const noexcept { return tx_; }
    const Port& rxPort() const noexcept { return rx_; }
    U generation() const noexcept { return generation_; }
    unsigned resyncBlocks() const noexcept { return resyncNeed_.load(std::memory_order_relaxed); }  // 4.5.5e: the resync hold in use
    int resendLimit() const noexcept { return resendLimit_; }        // 4.5.5f: the AOO sink resend limit in use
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

    // BL-010, owner: the next finished interruption, oldest first (false: none).
    // One that is still going on is reported when it ends, at the latest by
    // close() or restart().
    bool takeOutage(Outage& o) noexcept { return outages_.take(o); }
    U outagesLost() const noexcept { return outages_.lost(); }

    // BL-041: the least P2Config::lead for callbacks of up to `largest` frames
    // that are all multiples of `step` (one size: that size), or 0: none. Can
    // be asked before a device is open. A callback at p needs block b, which
    // begins at most largest - g after p, and tick b - lead makes it rxPhase of
    // a block after its time. The rest covers what a worker wakes late: at
    // least 1 ms, the least slackLimit() leaves as well. Whether that is enough
    // on a real computer is not known (BL-201); blocks of 64 get no more.
    static unsigned leadFor(unsigned block, U largest, U step, double rate, double rxPhase = P2Config{}.rxPhase) noexcept {
        const double lead = leadAsked(block, largest, step, rate, rxPhase);
        return lead < double(FrameQueue::normal) ? unsigned(lead) : 0;  // more do not fit the frame queue
    }
    static double leadAsked(unsigned block, U largest, U step, double rate, double rxPhase) noexcept {
        if (!block || !largest) return 1;
        const U g = std::gcd(step ? step : largest, U(block));
        const double need = double(largest > g ? largest - g : 0) + rxPhase * block + (rate > 0 ? rate : 48000.0) / 1000;
        return std::max(1.0, std::ceil(need / block - 1e-9));
    }
    const LeadInfo& lead() const noexcept { return lead_; }  // owner: P2Config::lead and what open() made of it
    U largestCallback() const noexcept { return biggest_.load(std::memory_order_relaxed); }  // frames, since open
    // BL-023, owner, as often as the app likes: see EngineSummary.
    EngineSummary summary() const noexcept {
        using Out = EngineSummary::Output;
        using Act = EngineSummary::Action;
        using Sound = EngineSummary::Sound;
        EngineSummary r{};
        const auto state = session_.state();
        r.fault = state == DeviceState::closed ? DeviceFault::none : session_.fault();
        r.lead = lead_;
        const auto db = [](float peak) { return peak > 0 ? std::max(EngineSummary::silent, 20 * std::log10(double(peak))) : EngineSummary::silent; };
        const U quiet = session_.quietUs();
        const bool calls = state == DeviceState::open && r.fault == DeviceFault::none && quiet <= statusFreshUs;
        bool ready = false, anyone = false;
        for (std::size_t i = 0; i < maxPeers; ++i) {  // those beyond cfg_.peers stay vacant
            const auto& sl = (*slots_)[i];
            const U c = sl.ctl.load(std::memory_order_acquire);
            auto& p = r.peers[i];
            if (PeerState(c & 3) == PeerState::vacant) continue;
            p.who = peerWho(unsigned(i));
            p.id = sl.peerId;
            p.stream = peerStream(unsigned(i));
            if (PeerState(c & 3) == PeerState::removing) { p.sound = Sound::leaving; continue; }
            p.channels = peerChannels(unsigned(i));
            const U h = sl.heard.load(std::memory_order_relaxed), bits = (h >> 2) == (c >> 2) ? h & 3 : 0;
            const bool plays = calls && (bits & 1);
            p.sound = plays ? Sound::playing : bits ? Sound::interrupted : Sound::starting;
            if (plays) {
                p.waitingMs = double(sl.stats.waitingFrames.load(std::memory_order_relaxed)) * 1000 / rate_;
                p.levelDb = db(session_.sourceLevel(i));
            }
            ready |= plays;
            anyone = true;
        }
        r.sending = state == DeviceState::open && r.fault == DeviceFault::none && input_.enabled();
        if (!r.sending) r.sendOff = input_.enabled() ? SendOff::deviceFault : input_.offReason();
        if (state == DeviceState::closed) {
            r.callbackTooLong = lead_.why == LeadInfo::Why::tooLong;
            return r;
        }
        r.ownerLost = state == DeviceState::open && !session_.owned();
        if (calls) {
            const auto in = input_.recent();
            r.inputDb = db(in.peak);
            r.inputFull = in.full;
            r.inputOverDb = in.out > 1 ? 20 * std::log10(double(in.out)) : 0;
        }
        if (const U largest = biggest_.load(std::memory_order_relaxed)) {  // 0: not called yet
            const unsigned lead = leadHere(largest, callbackGcd_.load(std::memory_order_relaxed), rate_);
            r.callbackTooLong = !lead || lead_.used < lead;
            r.leadNeeded = r.callbackTooLong ? lead : 0;
            r.lead.enough = lead ? std::max(lead, cfg_.lead) : 0;
        }
        r.why = session_.endSinceOpen();
        if (state == DeviceState::faulted || r.fault != DeviceFault::none) {
            r.output = Out::fault;
            return r;
        }
        if (!calls) {
            r.output = Out::notResponding;
            r.quietUs = quiet;
            r.action = quiet > stuckUs || r.ownerLost ? Act::reopen : Act::wait;
            return r;
        }
        if (!r.ownerLost && session_.outputOpen()) {
            r.output = session_.supplyHeld() ? Out::waiting : Out::open;
            if (const double peak = session_.mixPeak(); peak > outputCeiling) r.overDb = 20 * std::log10(peak / outputCeiling);
            r.outputDb = db(session_.outputLevel());
            r.action = Act::none;
            r.why = OutputEnd::none;
            return r;
        }
        r.output = Out::locked;
        // Without skipStall nobody is heard after a long stall for about as
        // long as it was (docs/LIFECYCLE_BL022.md 6), unless opened again.
        const auto gap = session_.longGap();
        const bool behind = !cfg_.recovery.skipStall && anyone && gap.us > stuckUs && gap.agoUs < gap.us + stuckUs;
        r.action = r.ownerLost || unservable() ? Act::reopen : ready ? Act::recover : behind ? Act::reopen : Act::wait;
        return r;
    }

    // BL-013 C4, any thread, also while it plays (only if adaptive is on): the
    // RX worker follows at its next step. No stream restarts and nothing that
    // plays is cut: of a larger reserve what is not needed is handed back, what
    // still keeps the sound whole stays; a larger floor comes when the participant is next silent.
    void setAdaptivePolicy(P2Config::Adaptive::Policy p) noexcept { policy_.store(int(p), std::memory_order_relaxed); }
    P2Config::Adaptive::Policy adaptivePolicy() const noexcept { return P2Config::Adaptive::Policy(policy_.load(std::memory_order_relaxed)); }

    // BL-001 research log of stream events (before start; null: off).
    void setStreamLog(StreamLog* l) noexcept { streamLog_ = l; }
    // BL-050, BL-051, any thread: whether this participant is sent copies now.
    bool sendsCopies(unsigned slot) const noexcept { return slot < cfg_.peers && (*slots_)[slot].copying.load(std::memory_order_relaxed); }
    // BL-013 C1, any thread: the AOO buffer (blocks, at least one) this
    // participant's measured margin asks for with everything else unchanged,
    // and the one in use. Advice only: nothing applies it.
    unsigned bufferBlocks() const noexcept { return unsigned(aooCapacity_.load(std::memory_order_relaxed) / cfg_.block); }
    // BL-037: from the buffer AOO made of the sender's blocks, once it has.
    unsigned advisedBlocks(unsigned slot, U allow = 0) const noexcept {
        const auto& p = peerStats(slot);
        const U made = p.bufferFrames.load(std::memory_order_relaxed);
        const int now = made ? int((made + cfg_.block - 1) / cfg_.block) : int(bufferBlocks());
        return unsigned(std::max(1, now + p.margin.advise(double(periodUs()), allow)));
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
                    int left = sl.answers;
                    jamroom_aoo_requests(&left);
                    aoo_source_handle_message(src_, x, l, &sl.txEp, Port::reply);
                    jamroom_aoo_requests(nullptr);
                    sl.stats.resendRefused.fetch_add(left < 0, std::memory_order_relaxed);
                    sl.answers = std::max(0, left);
                    return;
                }
            }
            stats_.txUnknown.fetch_add(1, std::memory_order_relaxed);  // not an approved peer: dropped
        });
        unsigned sentNow = 0;
        if (observe(txClock_)) {
            while (txSent_ < captured_.load(std::memory_order_acquire) / cfg_.block) {
                const U s = txSent_;
                const U big = std::max<U>(biggest_.load(std::memory_order_relaxed), cfg_.block);
                const U endFrame = (s + 1) * cfg_.block;
                // A callback completing block s starts no later than
                // endFrame - quantum. Do not pull before this position:
                // the existing ring retains both PCM and approval tokens.
                // The capture predicate above still wins on a late callback.
                // No wait here: keep draining feedback on each worker poll.
                if (cfg_.txQuantum && cfg_.txQuantum < cfg_.block && cfg_.block % cfg_.txQuantum == 0 &&
                    double(clock_.now(clock_.data)) < txClock_.timeUs(double(endFrame - cfg_.txQuantum)))
                    break;
                // Deadline: the device time of the block's end plus the excess
                // of the largest callback over B. For callbacks of B frames this
                // is one period after the completing callback began (stage455b
                // due(s+1)); larger callbacks complete blocks later. A block
                // handled after it is stale and sent as zeros (never late PCM,
                // except within the bound of the option txLateBlocks).
                const double deadline = txClock_.timeUs(double(endFrame + big - cfg_.block));
                float buf[2][maxFrames];
                float* in[]{buf[0], buf[1]};
                const bool two = input_.channels() == 2;
                U token{};
                input_.pull(in, cfg_.block, &token);
                const U now = clock_.now(clock_.data);
                const bool past = cfg_.zeroLateTx && double(now) >= deadline;
                const double grace = double(std::min(cfg_.txLateBlocks, cfg_.lead)) * double(periodUs());
                const bool late = past && double(now) >= deadline + grace;
                const bool on = !late && input_.sendAllowed(token, now);
                if (past) {
                    const U by = U(double(now) - deadline);
                    if (by > stats_.txLateMaxUs.load(std::memory_order_relaxed)) stats_.txLateMaxUs.store(by, std::memory_order_relaxed);
                    stats_.txLateSent.fetch_add(on, std::memory_order_relaxed);
                }
                if (!on) input_.discarded();
                for (int c = 0; !on && c < 1 + two; ++c) std::fill(in[c], in[c] + cfg_.block, 0.f);
                stats_.txLate.fetch_add(late, std::memory_order_relaxed);
                stats_.txZero.fetch_add(!on, std::memory_order_relaxed);
                const double tagUs = txAxis_.tag(txClock_.timeUs(double(s * cfg_.block)), double(cfg_.block), tagRate(txClock_));
                const U tagNs = U(std::llround(tagUs * 1000.0));
                const float* send[]{buf[0], buf[two]};  // the source reads as many as it sends
                // Encoded once; aoo_source_send sends the packet to every sink.
                if (!aoo_source_process(src_, send, int32_t(cfg_.block), oscAt(tagNs)))
                    stats_.txEnqueueFail.fetch_add(1, std::memory_order_relaxed);
                else if (trace_ && on) trace_->log[trace::enqueue].add(trace::nowNs(), input_.lastPullFrame(), 0);
                if (cfg_.repeatAuto) {
                    tagAhead_ = std::llround(tagUs - txClock_.timeUs(double(s * cfg_.block)));
                    decideCopies(now, on);
                }
                copyBlock_ = s;
                copyToken_ = token;
                copyAt_ = now;
                copying_ = cfg_.repeatAfter && on;
                // BL-057: AOO keeps blocks to send again when a peer asks. Those of a
                // permission that has ended (Stop, mute, owner gone) are not.
                bool mine = !kept_ || input_.sendAllowed(kept_, clock_.now(clock_.data));
                if (!mine) (void)jamroom_aoo_forget(true);
                for (int j = 0; j < 64 && aoo_source_send(src_); ++j) {}
                if (!mine && !jamroom_aoo_forget(false)) {
                    mine = true;
                    kept_ = 0;
                }
                if (on && mine) kept_ = token;
                copying_ = false;
                if (cfg_.repeatAfter) repeat(s, now);
                ++txSent_;
                ++sentNow;
                for (unsigned i = 0; i < cfg_.peers; ++i) (*slots_)[i].answers = std::min(answersMax, (*slots_)[i].answers + 2);
                stats_.txBlocks.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (captured_.load(std::memory_order_relaxed)) {
            stats_.txNoClock.fetch_add(1, std::memory_order_relaxed);
        }
        aoo_source_handle_events(src_, &P2Engine::sourceEvents, this);
        return sentNow;
    }
    // RX: run tick k if due. Returns 0 if a tick ran, else the engine-clock
    // time (us) of the next tick (1: no device time yet).
    U rxStep() {
        if (!open_) return 1;  // closed: no AOO objects
        jamroom_aoo_room(adaptive_ ? int(FrameQueue::normal) : 0);
        jamroom_aoo_sinc(cfg_.sincResampler);
        if (const int p = policy_.load(std::memory_order_relaxed); p != policyIn_) {
            policyIn_ = p;
            budget_ = P2Config::Adaptive::budget(P2Config::Adaptive::Policy(p));
            for (auto& sl : *slots_) {
                sl.calm = budget_.calmSec;
                sl.calmN = 0;
            }
        }
        syncRx();
        lastLookUs_ = std::exchange(lookUs_, clock_.now(clock_.data));  // BL-013 C1
        if (fault_.release) releaseHeld();
        rx_.drain([&](char* x, int l, const sockaddr_in& from) {
            for (unsigned i = 0; i < cfg_.peers; ++i) {
                auto& sl = (*slots_)[i];
                if (sl.rxOn && Port::same(sl.rxEp.to, from)) {
                    if (fault_.verdict) {
                        if (fault_.behind) {
                            const Header h = header(x, l);
                            fault_.behind(fault_.data, h.seq >= 0 && h.seq <= sl.newest && !restOfNewest(sl, h.seq, h.part));
                        }
                        const int v = fault_.verdict(fault_.data, i, clock_.now(clock_.data));
                        if (v == 1) { sl.stats.faultDropped.fetch_add(1, std::memory_order_relaxed); return; }
                        if (v == 2) { hold(i, sl, x, l); return; }
                    }
                    deliver(sl, x, l);
                    return;
                }
            }
            stats_.rxUnknown.fetch_add(1, std::memory_order_relaxed);  // not an approved peer: dropped
        });
        if (cfg_.occupancy.mode == 5)
            for (unsigned i = 0; i < cfg_.peers; ++i) seeHeadroom((*slots_)[i]);
        // APR-005: a request goes out now, not after the next tick: that can be
        // the block of time its answer needs.
        for (unsigned i = 0; toDeadline_ && i < cfg_.peers; ++i)
            if (auto& sl = (*slots_)[i]; std::exchange(sl.askNow, false) && sl.sink) aoo_sink_send(sl.sink);
        if (!observeRx()) {
            stats_.rxNoClock.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }
        if (!rxStarted_) {
            DeviceTimeline::Point p{};
            axis().read(p);
            rxK_ = p.frames / cfg_.block + 1;  // first tick still ahead of the device
            for (unsigned i = 0; i < cfg_.peers; ++i) (*slots_)[i].k = rxK_;
            rxStarted_ = true;
        }
        const double due = tickDue(rxK_);
        const U now = clock_.now(clock_.data);
        const bool perPeer = cfg_.leadSlack && (cfg_.slackPerPeer || adaptive_);
        U again = 0;  // BL-012 B2: the earliest look at a participant that is behind
        if (perPeer && catchUp(now, again)) return 0;
        if (double(now) < due) {
            slackSince_ = 0;  // the clock fit moved the tick later: not due any more
            U next = std::max<U>(2, U(std::ceil(due)));
            if (const U look = headroomLook(due, now)) next = std::max<U>(2, look);
            return again ? std::min(again, next) : next;
        }
        if (cfg_.leadSlack && !perPeer) {
            if (const U look = waitForData(now)) return look;
        }
        // The tick's own wake-up delay, without the time it waited for data.
        const U wakeLate = U(std::max(0.0, double(slackSince_ ? slackSince_ : now) - due));
        slackSince_ = 0;
        if (wakeLate > stats_.rxWakeLateMaxUs.load(std::memory_order_relaxed))
            stats_.rxWakeLateMaxUs.store(wakeLate, std::memory_order_relaxed);
        stats_.rxWakeLateTicks.fetch_add(wakeLate * 2 > periodUs(), std::memory_order_relaxed);
        if (trace_) trace_->log[trace::decoded].add(trace::nowNs(), rxK_, wakeLate);  // 4.5.5e diagnostics: RX tick
        // One device time axis; 4.5.5f: each slot's sink integrates it at its
        // own corrected rate (the same tags while no correction applies).
        const double rate = tagRate(rxClock_);
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            if (perPeer) {
                // Behind, or its data is late: it runs this tick in catchUp().
                if (sl.k < rxK_) continue;
                sl.k = rxK_;
                if (const U look = tickOrWait(i, sl, due, rate, now, wakeLate)) sl.lookAt = look;
                continue;
            }
            sl.k = rxK_;
            slotTick(i, sl, due, rate, now, wakeLate);
        }
        ++rxK_;
        stats_.rxTicks.fetch_add(1, std::memory_order_relaxed);
        stats_.clockSteps.store(rxClock_.steps(), std::memory_order_relaxed);
        stats_.clockSkipped.store(rxClock_.skipped(), std::memory_order_relaxed);
        if (rxClock_.valid()) stats_.clockMilliPpm.store(std::llround((rxClock_.rate() / rate_ - 1) * 1e9), std::memory_order_relaxed);
        countCost(now);  // this tick's work, all slots
        return 0;
    }
    // Device-clock estimate seen by the RX worker (owner reads after join).
    const StreamClock& rxClock() const noexcept { return rxClock_; }
    U rxTick() const noexcept { return rxK_; }
    U txSent() const noexcept { return txSent_; }
    U periodUs() const noexcept { return U(double(cfg_.block) * 1e6 / (rate_ > 0 ? rate_ : 48000.0)); }

private:
    static constexpr unsigned askBurst = 8;  // APR-005
    static constexpr U stuckUs = 1000000;    // BL-023: a driver silent for longer is better opened again
    // BL-032: parts of lost blocks one participant is sent again: so many at
    // once, then two for every new block. This engine asks for far fewer; AOO's
    // own rule (aooResendLimit -1) for up to 99 at a time with a buffer of 100 ms.
    static constexpr int answersMax = 128;
    static bool usable(const sockaddr_in& a) noexcept { return a.sin_family == AF_INET && a.sin_port && a.sin_addr.s_addr != htonl(INADDR_ANY); }
    // BL-050, TX worker: what was sent to one participant and is to be sent
    // once more, oldest first. Only blocks that went out for the first time: what is sent
    // again on request is not repeated.
    struct Copies {
        static constexpr std::size_t most = 32;  // datagrams; more than 4 blocks of any size
        struct Copy { static constexpr int32_t room = 1472; U block{}, token{}, at{}; int32_t size{}; std::array<char, std::size_t(room)> bytes{}; };
        std::vector<Copy> at;  // empty: off
        std::size_t first{}, n{};
        const P2Engine* engine{};
        int32_t newest{-1}, salt{};
        U newestBlock{};
        bool on{true};         // BL-051: repeatAuto decides
        void pop() noexcept { first = (first + 1) % most; --n; }
        void clear() noexcept { first = n = 0; newest = -1; }
        void keep(const char* x, int32_t l) noexcept {
            const Header h = header(x, l);
            if (!engine->copying_ || h.seq < 0 || l > Copy::room) return;
            const bool more = h.seq == newest && newestBlock == engine->copyBlock_;  // another part of this block
            if (h.salt == salt && h.seq <= newest && !more) return;
            // Not AOO's empty block (its own xrun): behind others it would empty the receiver's queue.
            if (!more && l < int32_t(std::min(engine->cfg_.block * 2 * engine->cfg_.sendChannels, 512u))) return;
            salt = h.salt;
            newest = h.seq;
            newestBlock = engine->copyBlock_;
            if (!on) return;
            if (n == most) pop();
            auto& c = at[(first + n++) % most];
            c.block = engine->copyBlock_;
            c.token = engine->copyToken_;
            c.at = engine->copyAt_;
            c.size = l;
            std::memcpy(c.bytes.data(), x, std::size_t(l));
        }
    };
    struct Slot {
        // Control word: epoch << 2 | PeerState. Owner writes, release.
        std::atomic<U> ctl{0};
        std::atomic<U> txAck{0}, rxAck{0};  // epoch each worker has applied
        std::atomic<U> who{0};              // participant incarnation (engine-unique)
        // BL-023, device thread: epoch << 2 | 2: has been heard since open() | 1: played in the last callback
        std::atomic<U> heard{0};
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
        int answers{answersMax};  // BL-032
        Copies copies;            // BL-050
        RepeatRule rule;          // BL-051
        std::atomic<bool> copying{false};  // for anyone to read
        // RX worker
        struct Seen { U sum{}, n{~U(0)}; };       // n: requests made by then
        struct Wanted { int32_t seq{-1}; U n{}; };
        std::array<Seen, 64> seen{};  // BL-050: the datagrams AOO was given last (digests: of stream and number, too)
        std::size_t seenN{};
        std::array<Wanted, 64> wanted{};  // the blocks of this stream asked for last
        bool copied{};        // this participant sends copies: one has come
        int32_t backSeq{-1};  // copied: the block a stream returned with after an outage, until the next one
        U k{};           // its next tick (rxK_; behind it only while it waits, slackPerPeer)
        U slackSince{};  // slackPerPeer: tick k has waited for data since (0: not)
        U lookAt{};      // slackPerPeer: when the waiting tick asked to be looked at again
        // BL-013 C2 (adaptive)
        unsigned extra{};     // blocks of lead beyond lead_.used
        // BL-048: blocks of silence in the last wait that gave the lead back, until settleLead();
        // the tick that waited; the least that a block came after its tick was due since (us, < 0: before)
        unsigned leadBack{};
        U leadFrom{};
        double leadLate{};
        unsigned kept{};      // the extra when the wait going on (or the outage it became) began
        unsigned owed{};      // blocks waited for that may turn out to be lost ones
        unsigned back{};      // blocks being handed back to AOO's queue: ticks to leave out
        int32_t missTo{-1};   // C4: the newest block that was missing when a later one came
        int32_t held{-1};     // C4: the missing block the last try of tick k stopped at
        bool holding{};       // C4: tick k has waited for it
        U lagWas{};           // ticks that were due but had not run after the last one
        bool silent{};        // since the last wait nothing but lost blocks has come
        bool waiting{};       // tick k has waited past its limit
        bool again{};         // tick k was tried and had too little: its tag is tagUs
        double tagUs{};
        unsigned calmN{};     // calm seconds, the least time to spare in them (us), seconds needed
        double leastLeft{}, calm{};
        bool shrunk{};        // some was handed back since the last wait
        unsigned shed{};      // C4: late blocks still to drop
        bool shedNow{};       // the last tick dropped one
        std::array<U, 2> shedAt{};  // ticks of the last two waits after which some were dropped (0: none)
        double secondLeft{};  // measure(): the least time to spare in this second
        bool secondSeen{};
        Port::Endpoint rxEp{};
        U rxSeen{};
        bool rxOn{};
        // 4.5.5e RX worker: stream state machine of the current participant
        StreamState st{StreamState::absent};
        U arrived{};       // blocks since the last tick (their first datagrams)
        U lastArrivalUs{}; // BL-001 log only: newest datagram (engine clock)
        U newestUs{};      // BL-048, `adaptive`: when block `newest` came
        U downSince{};     // first unplayable tick of the current outage
        bool wasOut{};     // APR-002: an outage since the participant (or its sink) began
        bool down{};       // an outage of a stream that has played is open
        bool resetDone{};  // the source queue was reset in this outage (at most once: a reset
                           // itself makes the next tick unplayable)
        unsigned okRun{};  // consecutive playable ticks in resync
        int32_t srcId{-1}; // AOO source id (from the sink's add event)
        U downSteps{};     // 4.5.5f: device axis steps when the outage began
        U downGen{};       // 4.5.5f: RX clock generation when the outage began
        int32_t newest{-1};  // 4.5.5f: newest data sequence seen of this participant's stream
        U newestParts{};     // BL-015: which parts of it have come (one bit each)
        int32_t salt{};      // BL-042: which stream that is (AOO's number for it), once one has begun
        bool saltSet{};
        // BL-013 C1: block needSeq must be here by needUs (engine clock) or the
        // stream ends; every later one a period after the one before it.
        // needSteps: the axis that was computed on. The worst margin and the
        // ticks of the current second; marginSkip: that second is not counted.
        bool needSet{}, marginSeen{}, marginSkip{};
        // APR-005: the latest requests with the time (us) left until the block
        // was to play, the time that must be left for one to be of use (as
        // learned), requests that may be made, when to try a hopeless one again.
        // done: the block has come; parts: which of it in this answer (one bit each).
        struct Ask { int32_t seq{-1}; U n{}; bool known{}; double left{}; bool done{}; U parts{}; };
        std::array<Ask, 32> asks{};
        U askN{};
        double askNeed{-1e9}, askCredit{askBurst}, probeAt{};
        bool askNow{};  // a request waits to be sent
        int zeros{};    // frames of lost blocks taken from AOO, less those handed on as `zeroed` blocks
        std::array<std::pair<int, int>, 8> holes{};  // BL-014: where they are, in frames from the start of the sink's next output
        unsigned holesN{};
        int feltReach{}, feltOn{};  // BL-016: how much longer a hole is felt, and what of that is due in the next block (frames)
        unsigned streams{};  // APR-006: how many the sender has started
        bool stereo{};       // BL-015: its stream has two channels
        std::atomic<U> channelsSeen{0};  // published: epoch << 2 | channels
        int32_t needSeq{};
        double needUs{}, marginMin{};
        U needSteps{}, marginTicks{};
        // Tick minus sequence of what plays, the highest of this second and of
        // the one before (a block still missing lowers it for a moment); blocks
        // of delay outages left on top (until the occupancy guard has drained
        // them): not counted as margin.
        // BL-037: sequences count as `each` ticks. needAt: how far into needUs's
        // tick what was queued lasts (ticks).
        double shift{}, shiftBefore{}, marginExtra{};
        // BL-044: `shift` without those blocks: how many of them are gone. While
        // there are any, a second is reported after the next one (marginHeld).
        double marginHome{}, marginHeld{}, marginGone{};
        bool marginHolds{};
        double plays{}, playsBefore{};  // APR-005: the same for playAt()
        double needAt{};
        bool marginOut{};  // an outage since the last playing tick
        bool guarding{};   // the occupancy guard was at work (or resting after it) at the last tick
        // 4.5.5f occupancy control: tag axis of this participant's sink, queue
        // mean, reference (-1: not yet), playing ticks since the resync,
        // correction (ppm; tag rate x (1 - u))
        TagAxis axis{};
        TagShaper shaper{};  // mode 4
        double occGoal{-1};  // mode 4: queue mean to drain to; kept through outages (-1: not yet)
        double occBefore{-1};  // BL-046: the goal before an almost empty queue raised it (-1: it stands)
        // BL-047, with `adapt` and the hold: a goal raised like that and bridged is lent. The goal before
        // (-1: none lent), ticks until it is that again, and how many that takes (0: 160 s).
        double occLower{-1};
        U occLent{}, occLend{};
        double occHigh{}, occHighWas{};  // while occLower >= 0: the most queued (occF) in these lendLookSec and in those before
        U occHighN{};
        double occStop{};    // mode 4: where the drain going on ends (the goal, or what was queued before blocks were handed back)
        unsigned occStreams{};  // mode 4: the sender's stream the goal belongs to
        // Mode 5, the headroom (frames): when the last block queued after the
        // last tick will have been played (us; headSeq: which one, headSteps:
        // the time axis), the best of this second and of the last ones, the
        // goal (first known: headKnown) and where a drain has to end.
        double headUs{}, headBest{-1e18};
        std::array<double, 4> head{};
        std::array<double, 4> headLeast{};  // least frames queued after a tick, in the same seconds as `head`
        double headFirst{-1e18};        // the headroom the stream began with (-1e18: not known)
        double headGoal{}, headStop{};
        unsigned headExtra{};  // `extra` when the goal was taken
        // BL-043: the goal of the stream before (-1e18: none), when the sender
        // began another of the same format; which stream that is, and its format.
        double headWas{-1e18}, headCapacity{}, headEach{};
        unsigned headStream{};
        int32_t headSeq{};
        U headSteps{}, headTicks{};
        unsigned headN{};
        double unused{1e18}, unusedBefore{-1};  // BL-040: least frames queued after a tick, in this second and the one before (-1: not a whole one yet)
        bool headSet{}, headKnown{}, headNew{};  // headNew: a new block has come since the last look
        double occF{}, occRef{-1}, u{};
        U occN{};
        double occDose{};  // mode 3: correction still to apply (ppm x s)
        double occGiven{}; // mode 3: correction applied since the dose began (ppm x s)
        U occMeasure{};    // mode 3: ticks the dose is still being measured
        U occWait{};       // mode 3: ticks before the guard may act again
        // BL-012 B3: ticks watched, the lowest queue in them, drop a block at the next tick
        U trimN{}, trimSeen{};  // trimSeen: ticks played since the participant (or its sink) began
        double trimMin{};
        bool trimDue{};
        U backAt{};          // B3b: tick of the last return after an outage
        bool keepSurplus{};  // B3b: dropped out again soon after a return
        int occDir{};  // guard: +1 draining a backlog, -1 refilling, 0 idle
        bool settledBefore{};  // 4.5.5f: the guard reference had settled before the current outage
        double each{1};                  // length of its blocks, in blocks of this engine
        double capacity{1};              // BL-035: AOO's audio queue for the stream (frames of this device): a fill of 1
        U steady{};                      // BL-035: 1.5 times the datagrams a tick brings of blocks this short: no backlog
        double fillWas{-1}, came{};      // BL-010 R2: frames queued after the last tick (-1: not playing); frames that came while it plays
        U cameTicks{};                   // in how many ticks
        double refBefore{};              // mean queue (occF) when the last outage began (0: not known)
        bool watching{};                 // that resync goes on for a while: is what is queued needed?
        U watched{};                     // for how many ticks since it joined
        double lowest{-1};               // least frames queued in this resync, before it was ever heard
        // BL-030: ticks in a row with 3 or more datagrams, each after as many ticks
        // of silence and at most three smaller ones between; how many the last of
        // them had; ticks with fewer since; the last tick with any
        U bursts{}, burstSize{}, between{}, arrivedAt{};
        U usual{};       // BL-010: most datagrams in one RX tick while playing, since the last return
        bool dropped{};  // BL-010: the early drop was used in this outage
        unsigned least{}, leastWas{}, leastOf{};  // smallest burst of these and of the 32 before (0: none)
        U burst{};       // 4.5.5f: most blocks in one RX tick since the outage began
        // published: epoch << 8 | StreamState (RX writes, anyone reads)
        std::atomic<U> stream{0};
        // 4.5.5e device thread: fade-in / concealment across callbacks
        FrameQueue::Tail tail{};
        U unplayed{};  // APR-002 device thread: frames since the slot last played
        // BL-010 device thread: the interruption going on, the output's ends
        // when it was first seen open, the end of the last callback it was out in
        Outage out{};
        bool outOpen{};
        U outEnds{}, outTo{};
        // APR-006 device thread: filled, of these in a gap, and silent frames of
        // the last callback, until it is known whether it was heard (settle).
        U duringFilled{}, duringGap{}, duringSilent{};
    };
    struct Held {
        unsigned slot{};
        U epoch{}, seq{};
        int n{};
        bool used{};
        std::array<char, 2048> bytes{};
    };
    static constexpr std::size_t heldCapacity = 1024;
    static constexpr U slackPollUs = 200;
    static constexpr double lendLookSec = 30;  // BL-054, occHigh
    static constexpr double followSec = 20;  // AOO's time filter after a change of the tag rate (Occupancy)

    // Tag rate: the fitted device rate, or the nominal one (comparison mode).
    double tagRate(const StreamClock& c) const noexcept { return cfg_.nominalTags ? rate_ : c.rate(); }
    // The frames the participants are played at: the device's, and with
    // skipStall those it did not call for.
    const DeviceTimeline& axis() const noexcept { return cfg_.recovery.skipStall ? skipped_ : timeline_; }
    bool observeRx() noexcept {
        DeviceTimeline::Point p{};
        if (axis().read(p)) {
            if (const U at = skipAt_.load(std::memory_order_acquire); at > skipSeen_ && p.count >= at) {
                skipSeen_ = at;
                rxClock_.moved(p);
            }
            rxClock_.observe(p);
        }
        return rxClock_.generation() != 0 && rxClock_.generation() == generation_;
    }
    bool observe(StreamClock& c) noexcept {
        DeviceTimeline::Point p{};
        if (timeline_.read(p)) c.observe(p);
        return c.generation() != 0 && c.generation() == generation_;
    }
    // BL-001 leadSlack. Dry: less than the block the slot's next tick must
    // produce is queued (the fill counts queued blocks and the resampler's
    // samples, AooPatch.cmake; + 1: the resampler rounds down).
    bool dry(Slot& sl) const noexcept {
        float fill = 0.f;
        return sl.rxOn && (sl.st == StreamState::playing || (adaptive_ && sl.down && sl.st == StreamState::resync)) && sl.srcId >= 0 &&
               aoo_sink_get_sourceoption(sl.sink, &sl.rxEp, sl.srcId, aoo_opt_buffer_fill_ratio, &fill, sizeof(fill)) &&
               double(fill) * sl.capacity < double(cfg_.block + 1);
    }
    // The latest time (us) tick k may wait to. The first callback that reads
    // block k + lead starts at most (largest - g) frames before it: callbacks
    // start at multiples of the common divisor g of their sizes (and of B).
    double slackLimit(U k) const noexcept {
        const U big = std::max<U>(biggest_.load(std::memory_order_relaxed), 1);
        const U g = std::gcd(std::max<U>(1, callbackGcd_.load(std::memory_order_relaxed)), U(cfg_.block));
        const double margin = cfg_.leadSlackMarginUs ? double(cfg_.leadSlackMarginUs) : std::max(1000.0, double(periodUs()) / 2);
        return rxClock_.timeUs(double((k + lead_.used) * cfg_.block) - double(big > g ? big - g : 0)) - margin;
    }
    // Before a tick runs: the time (us) to look again, or 0 to run it now. RX
    // worker only; it never blocks here, so the socket is drained at every
    // look. `since`: when the tick began to wait (0: it did not).
    U waitUntil(bool isDry, double limit, U now, U& since) noexcept {
        if (isDry && double(now) < limit) {
            if (!since) {
                since = now;
                stats_.rxSlackTicks.fetch_add(1, std::memory_order_relaxed);
            }
            return std::max<U>(2, std::min(now + slackPollUs, U(std::ceil(limit))));
        }
        if (since) {
            const U waited = now - since;
            if (waited > stats_.rxSlackMaxUs.load(std::memory_order_relaxed)) stats_.rxSlackMaxUs.store(waited, std::memory_order_relaxed);
            stats_.rxSlackExpired.fetch_add(isDry, std::memory_order_relaxed);
        }
        return 0;
    }
    // Runs tick sl.k of one participant, unless it waits for data: then the
    // time to look again. BL-013 C2: with too little at the limit, the device
    // gets a block without an original and the same tick waits on.
    U tickOrWait(unsigned i, Slot& sl, double due, double rate, U now, U wakeLate) {
        if (sl.back) {
            // This tick's place holds the block before already, one block of
            // lead less. AOO keeps its block (and sees no gap: its tags are
            // counted by calls), so all that is queued lasts as long as before.
            --sl.back;
            handedBack(sl);
            setExtra(sl, sl.extra - 1);
            if (sl.marginExtra <= 0) sl.marginHome = sl.needSet ? std::max(sl.shift, sl.shiftBefore) : nothing;
            ++sl.marginExtra;  // queued more, until the occupancy control is done
            sl.stats.extraBack.fetch_add(1, std::memory_order_relaxed);
            sl.stats.ticks.fetch_add(1, std::memory_order_relaxed);
            ++sl.k;
            return 0;
        }
        if (sl.leadBack && !sl.waiting) settleLead(sl);
        // C4: the floor, while the participant is silent anyway.
        while (adaptive_ && sl.rxOn && sl.st != StreamState::playing && !sl.waiting && sl.extra < floorExtra()) blank(sl);
        for (;;) {
            const bool none = dry(sl);
            const double limit = slackLimit(sl.k + sl.extra);
            // C4: more was waited for than may stay. What came may be the first
            // of a burst: the rest has until the limit to show it.
            if (!none && sl.waiting && sl.st == StreamState::playing && sl.extra > mayStay(sl) && double(now) < limit && behind(sl, queued(sl), 0))
                return std::max<U>(2, std::min(now + slackPollUs, U(std::ceil(limit))));
            // C4: the block to play is lost, but the answer to its request may
            // still come in time. Not to the limit: late data has nothing to lose
            // by that, but this tick could run, and so could those after it. The
            // lead stays what it is for, this worker's own delays (answer-held).
            const double until = resendLimit(sl, sl.k);
            if (!none && double(now) < until && mayMiss(sl)) {
                if (slotTick(i, sl, due, rate, now, wakeLate, true, true)) return 0;
                if (sl.held >= 0 && worthWaiting(sl, sl.held)) {
                    if (!std::exchange(sl.holding, true)) sl.stats.resendWaits.fetch_add(1, std::memory_order_relaxed);
                    return std::max<U>(2, std::min(now + slackPollUs, U(std::ceil(until))));
                }
            }
            // BL-048: what came shows that the rest never will: the sender's
            // device stood still, or the line is longer now. Until the limit it
            // may be the first of a burst. Then a block of silence more, now
            // that there is silence anyway, instead of several later.
            if (sl.waiting && sl.st == StreamState::playing && sl.leadBack < lead_.used && sl.extra < holdsExtra() && leadSpent(sl)) {
                if (double(now) < limit) return std::max<U>(2, std::min(now + slackPollUs, U(std::ceil(limit))));
                ++sl.leadBack;
                sl.leadFrom = sl.k;
                sl.leadLate = 1e18;
                blank(sl);
                sl.stats.waitBlocks.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (const U look = waitUntil(none, limit, now, sl.slackSince)) return look;
            sl.slackSince = 0;
            // Also while it comes back after an outage (dry): silent anyway, and
            // better than to begin the resync anew.
            if (slotTick(i, sl, due, rate, now, wakeLate, none && adaptive_ && sl.extra < maxExtra())) return 0;
            if (!std::exchange(sl.waiting, true)) {
                sl.kept = sl.extra;
                sl.leadBack = 0;
                sl.stats.waits.fetch_add(1, std::memory_order_relaxed);
            }
            blank(sl);
            sl.stats.waitBlocks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // C4: can the block tick k plays be one that is missing? Not when all of
    // them were due before (playAt()). Not in a wait for late data: what is lost then is
    // part of that interruption (endWait).
    bool mayMiss(const Slot& sl) const noexcept {
        return adaptive_ && toDeadline_ && sl.rxOn && sl.st == StreamState::playing && !sl.waiting && sl.needSet &&
               playsIn(sl, sl.missTo) >= double(sl.k);
    }
    // How long tick k waits for a lost block: for the reserve, not into the lead.
    double resendLimit(const Slot& sl, U k) const noexcept { return tickDue(k + sl.extra); }
    // Asked for and not answered, or it will be once enough blocks wait behind it.
    bool worthWaiting(const Slot& sl, int32_t seq) const noexcept {
        for (const auto& a : sl.asks) if (a.seq == seq && !a.done) return true;
        return mayAsk(sl, seq);
    }
    // BL-048, in a wait: even the newest block came after the tick that plays it was
    // due. All that comes after it will, too, and be played from the lead, which is
    // there for this worker's own delays. By number, not by what is queued: the
    // time of lost blocks goes by without them (endWait).
    bool leadSpent(const Slot& sl) const noexcept {
        // Not of a sender with larger blocks: the next one brings several at once,
        // and a small budget (`low`) would drop them again (review). Nor on
        // another time axis than playAt() was measured on.
        if (sl.each >= 1.5 || sl.needSteps != rxClock_.steps()) return false;
        const double due = sl.newest >= 0 ? playAt(sl, sl.newest) : -1;
        return due >= 0 && double(sl.newestUs) > due;
    }
    // The blocks of silence that gave the lead back are reserve at first: the rest may
    // have been late only, and is catching up. 0.1 s after the wait the block that came
    // earliest tells how much of it every block needs, for good. That much is no
    // reserve, which would be taken back later: the ticks have their place, and
    // every block plays so many ticks later than its number said. What remains is
    // returned by calmSecond(), as ever.
    void settleLead(Slot& sl) noexcept {
        if (sl.st == StreamState::playing && double((sl.k - sl.leadFrom) * cfg_.block) < 0.1 * (rate_ > 0 ? rate_ : 48000.0)) return;
        const unsigned most = std::min(std::exchange(sl.leadBack, 0u), sl.extra - std::min(sl.extra, sl.kept));
        if (sl.st != StreamState::playing || sl.leadLate > 1e17) return;
        const unsigned n = unsigned(std::clamp(std::ceil(sl.leadLate / double(periodUs())) + double(most), 0.0, double(most)));
        if (!n) return;
        setExtra(sl, sl.extra - n);
        sl.k += n;
        for (double* at : {&sl.plays, &sl.playsBefore, &sl.shift, &sl.shiftBefore, &sl.marginHome}) *at += double(n);
        sl.stats.ticks.fetch_add(n, std::memory_order_relaxed);
    }
    // The device gets a block without an original; the reserve is one larger.
    void blank(Slot& sl) noexcept {
        static constexpr float zeros[maxFrames]{};
        (void)sl.queue.write(sl.k + lead_.used + sl.extra, zeros, false, sl.rxSeen, nullptr, Shortage::data, false, Holes{}, sl.streams);
        sl.needUs += double(periodUs());
        setExtra(sl, sl.extra + 1);
    }
    // Frames in a participant's AOO queue (-1: not known).
    double queued(Slot& sl) const noexcept {
        float fill = 0.f;
        return sl.srcId >= 0 && aoo_sink_get_sourceoption(sl.sink, &sl.rxEp, sl.srcId, aoo_opt_buffer_fill_ratio, &fill, sizeof(fill)) ? double(fill) * sl.capacity : -1.0;
    }
    // C4: how many blocks have still not come that were queued by now before the
    // wait. Not counted: what the ticks that are due will take (`done`: of these,
    // sl.k has run).
    unsigned behind(const Slot& sl, double frames, U done) const noexcept {
        const double B = double(cfg_.block), due = rxK_ > sl.k + done ? double(rxK_ - sl.k - done) : 0.0;
        return unsigned(std::max(0.0, std::ceil((sl.occF - B - std::max(0.0, frames)) / B + due)));
    }
    // What stays of the reserve after a wait. A line that is late again and again
    // (a rhythm, too) needs what it waited for: dropped every time, it would
    // have to wait every time. Then calmSecond() decides when it goes.
    unsigned mayStay(const Slot& sl) const noexcept {
        const double ticks = P2Config::Adaptive::dropSec * (rate_ > 0 ? rate_ : 48000.0) / double(cfg_.block);
        if (sl.shedAt[0] && double(sl.k - sl.shedAt[0]) < ticks) return sl.extra;
        return std::max(sl.kept, keepExtra());
    }
    // After the first tick that ran after a wait: late blocks that need not stay
    // as delay. As many stay as are still behind (it may be late for good), and
    // the next block must be there.
    unsigned beyondBudget(const Slot& sl) const noexcept {
        const unsigned stays = std::max(mayStay(sl), behind(sl, sl.fillWas, 1));
        const double next = std::floor((sl.fillWas - 1) / double(cfg_.block));
        return sl.st == StreamState::playing && sl.extra > stays && next > 0 ? std::min(sl.extra - stays, unsigned(next)) : 0;
    }
    // What the frame queue holds beyond `lead`, with the device's largest
    // callback and one block of its lateness.
    unsigned holdsExtra() const noexcept {
        const U B = cfg_.block, callback = (std::max<U>(biggest_.load(std::memory_order_relaxed), 1) + B - 1) / B;
        const U holds = FrameQueue::slots - 2, used = lead_.used + callback;
        return unsigned(holds > used ? holds - used : 0);
    }
    unsigned maxExtra() const noexcept { return std::min(blocksOf(budget_.mostMs), holdsExtra()); }
    unsigned blocksOf(double ms) const noexcept { return (unsigned(ms * (rate_ > 0 ? rate_ : 48000.0) / 1000) + cfg_.block - 1) / cfg_.block; }
    unsigned floorExtra() const noexcept { return budget_.floorMs > 0 ? std::min(blocksOf(budget_.floorMs), maxExtra()) : 0; }
    unsigned keepExtra() const noexcept { return blocksOf(budget_.keepMs); }
    void setExtra(Slot& sl, unsigned blocks) noexcept {
        sl.extra = blocks;
        sl.stats.extraNow.store(blocks, std::memory_order_relaxed);
        if (blocks > sl.stats.extraMax.load(std::memory_order_relaxed)) sl.stats.extraMax.store(blocks, std::memory_order_relaxed);
        sl.calmN = 0;  // what was spared before says nothing about now
        sl.secondSeen = false;
    }
    // Tick rxK_ of all participants: waits while any of them is dry.
    U waitForData(U now) noexcept {
        bool any = false;
        for (unsigned i = 0; i < cfg_.peers && !any; ++i) any = dry((*slots_)[i]);
        return waitUntil(any, slackLimit(rxK_), now, slackSince_);
    }
    double tickDue(U k) const noexcept { return rxClock_.timeUs(double(k * cfg_.block)) + cfg_.rxPhase * double(periodUs()); }
    // Runs tick sl.k of one participant (RX worker) and moves it to the next.
    // attempt: false if there was too little for it; it may be run again.
    // hold: also if its block is missing but not given up yet (sl.held).
    bool slotTick(unsigned i, Slot& sl, double due, double rate, U now, U wakeLate, bool attempt = false, bool hold = false) {
        const bool plays = slotBlock(i, sl, due, rate, now, wakeLate, attempt, hold);
        if (sl.again) return false;
        sl.holding = false;
        if (plays && sl.k >= playedTo_) {
            stats_.rxPlaying.fetch_add(1, std::memory_order_relaxed);  // once per tick (a tick only a late participant plays, after a later one played, is not counted)
            playedTo_ = sl.k + 1;
        }
        ++sl.k;
        return true;
    }
    // The next tag of a participant's sink: its rate carries the correction.
    double nextTag(Slot& sl, double due, double rate) const noexcept {
        double ppm = sl.u;
        if (goalMode())
            ppm = sl.shaper.tag(sl.u, double(cfg_.block) / (rate_ > 0 ? rate_ : 48000.0),
                                cfg_.occupancy.sinkDllHz > 0.f ? double(cfg_.occupancy.sinkDllHz) : double(AOO_TIMEFILTER_BANDWIDTH));
        return sl.axis.tag(due, double(cfg_.block), rate * (1 - ppm * 1e-6));
    }
    bool goalMode() const noexcept { return cfg_.occupancy.mode == 4 || cfg_.occupancy.mode == 5; }
    // The occupancy control is at work, or what it did still reaches the queue.
    bool draining(const Slot& sl) const noexcept { return sl.occDir || sl.occWait || (goalMode() && sl.u != 0); }
    // One block of one participant. Returns whether it plays.
    bool slotBlock(unsigned i, Slot& sl, double due, double rate, U now, U wakeLate, bool attempt, bool hold) {
        const bool again = std::exchange(sl.again, false);
        const double tagUs = again ? sl.tagUs : nextTag(sl, due, rate);
        sl.tagUs = tagUs;
        if (!sl.rxOn) return false;
        const U tag = oscAt(U(std::llround(tagUs * 1000.0)));
        float pcm[maxFrames], right[maxFrames];  // right: zeros of a mono stream
        float* out[]{pcm, right};
        // APR-002 or BL-012 B3b, option on, a stream that has been out: the
        // settling resampling ratio must not end it again (cmake/AooPatch.cmake).
        // BL-027, option on: nor may it interrupt one that plays steadily.
        const bool steady = cfg_.steadyRefill && sl.st == StreamState::playing;
        jamroom_aoo_ratio_refill(steady || ((cfg_.recovery.supplyHoldMs || (cfg_.trimStart && (!sl.keepSurplus || sl.st == StreamState::playing))) && sl.wasOut));
        // BL-012 B3: decided at the last tick; only if still unheard.
        const bool trim = sl.trimDue && !session_.delivering();
        sl.trimDue = false;
        if (trim) jamroom_aoo_discard(true);
        if (toDeadline_) jamroom_aoo_deadline(true);
        const JamroomHole* lost{};
        (void)jamroom_aoo_holes(&lost);  // another slot's
        attempt = attempt && !trim;
        if (attempt || again) jamroom_aoo_attempt(attempt, again);
        if (attempt && hold) (void)jamroom_aoo_hold(true);
        const bool playable = aoo_sink_process(sl.sink, out, int32_t(cfg_.block), tag) > 0;
        if (attempt || again) jamroom_aoo_attempt(false, false);
        sl.held = attempt && hold ? jamroom_aoo_hold(false) : -1;
        sl.again = attempt && !playable;
        for (int j = 0, taken = jamroom_aoo_holes(&lost); j < taken; ++j) addHole(sl, lost[j]);
        if (toDeadline_) sl.stats.givenUp.fetch_add(U(jamroom_aoo_deadline(false)), std::memory_order_relaxed);
        const auto why = playable ? Shortage::data : Shortage(jamroom_aoo_shortage());
        sl.stats.refills.fetch_add(jamroom_aoo_ratio_refill(false), std::memory_order_relaxed);
        if (sl.again) return false;
        if (trim && !jamroom_aoo_discard(false)) {
            sl.stats.startTrims.fetch_add(1, std::memory_order_relaxed);
            sl.occN = 0;  // the guard's reference is taken again
            forgetGoal(sl);
            forgetHeadroom(sl);
        }
        const unsigned streams = sl.streams;
        aoo_sink_handle_events(sl.sink, &P2Engine::sinkEvents, &sl);
        if (sl.streams != streams) readFormat(sl);  // before a block of it is handed on
        float fill = -1.f;
        if (sl.srcId >= 0) {  // 4.5.5f: buffer occupancy (RX worker only; not the device callback)
            if (aoo_sink_get_sourceoption(sl.sink, &sl.rxEp, sl.srcId, aoo_opt_buffer_fill_ratio, &fill, sizeof(fill))) {
                sl.stats.fillSum.fetch_add(U(std::lround(double(fill) * 1000.0)), std::memory_order_relaxed);
                sl.stats.fillN.fetch_add(1, std::memory_order_relaxed);
            } else {
                fill = -1.f;
            }
        }
        // BL-031: also without `adaptive`, before the participant is first heard.
        if ((adaptive_ || (!sl.down && cfg_.occupancy.mode >= 3 && cfg_.occupancy.dropExcess)) && sl.st != StreamState::playing)
            dropLate(sl, playable, out, rate, fill);
        else
            sl.watching = false;
        // 4.5.5e: the stream state decides whether this block plays.
        const StreamState before = sl.st;
        const unsigned arrivedNow = unsigned(sl.arrived);
        if (before == StreamState::playing && !playable && why == Shortage::falseUnderrun) sl.stats.falseGaps.fetch_add(1, std::memory_order_relaxed);
        const bool playing = advance(sl, playable, fill);
        if (streamLog_ && (before != sl.st || (!playable && sl.st != StreamState::absent)))
            streamLog_->add({now, sl.k, i, before, sl.st, playable, arrivedNow,
                             sl.lastArrivalUs ? now - std::min(now, sl.lastArrivalUs) : ~U(0), wakeLate, fill, why, sl.u,
                             sl.stats.resets.load(std::memory_order_relaxed)});
        if (adaptive_) {
            const double queued = playing && fill >= 0.f ? double(fill) * sl.capacity : -1.0;
            // Per block of time: a tick that runs late finds more, those after it less.
            const U lag = rxK_ > sl.k + 1 ? rxK_ - sl.k - 1 : 0;
            const double in = queued - sl.fillWas + double(cfg_.block) - (double(lag) - double(std::exchange(sl.lagWas, lag))) * double(cfg_.block);
            if (queued >= 0 && sl.fillWas >= 0 && in > double(cfg_.block) / 2) {
                sl.came += in;
                if (++sl.cameTicks == 4096) { sl.came /= 2; sl.cameTicks /= 2; }
            }
            sl.fillWas = queued;
        }
        needNext(sl, playing && playable, fill);
        occupancy(sl, playing && playable, fill);
        if (cfg_.trimStart) watchSurplus(sl, playing && playable, fill);
        if (!playing) std::fill(pcm, pcm + cfg_.block, 0.f);
        // Counted by whole blocks: one is `zeroed` once half a block is due.
        // Two can be taken in one tick: the second is heard in the next.
        const bool zeroed = playing && sl.zeros * 2 >= int(cfg_.block);
        Holes felt{};
        const int carried = sl.zeros - holesDue(sl);  // BL-042: whole blocks counted too much (< 0) or too little before
        const Holes holes = playable ? takeHoles(sl, &felt) : Holes{};  // !playable: the sink kept its output
        sl.zeros = playing ? sl.zeros - (zeroed ? int(cfg_.block) : 0) : holesDue(sl) + carried;
        sl.stats.ticks.fetch_add(1, std::memory_order_relaxed);
        sl.stats.playing.fetch_add(playing, std::memory_order_relaxed);
        if (trace_ && i == 0) trace_->log[trace::produced].add(trace::nowNs(), sl.k, trace_->produced.add(pcm, cfg_.block));
        U ahead = 0;
        bool heard = playing;
        if (adaptive_) {
            const auto part = endWait(sl, holes);
            if (part != Part::sound) sl.zeros = holesDue(sl) + carried;  // this block's share goes with it
            if (part == Part::skipped) {
                aoo_sink_send(sl.sink);
                return playing;
            }
            heard = playing && part == Part::sound;
        }
        const auto w = sl.queue.write(sl.k + lead_.used + sl.extra, pcm, heard, sl.rxSeen, &ahead, why, zeroed && heard, heard ? felt : Holes{}, sl.streams,
                                      heard && sl.stereo ? right : nullptr);
        if (w == FrameQueue::Write::ok) {
            if (heard && fill >= 0.f) sl.stats.waitingFrames.store(ahead + cfg_.block + U(std::lround(double(fill) * sl.capacity)), std::memory_order_relaxed);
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
        return playing;
    }
    // BL-010 R2 (after an outage: adaptive only) and BL-031 (before it was ever
    // heard: always). What came in a burst after an outage has its
    // time behind it. Taken out of AOO's queue while the participant is still
    // silent, down to the mean it held before, from the nominal buffer to half
    // of what comes at once more: the reserve is `extra`, not a backlog. It is
    // seen just after a delivery: another half more. At least half a block
    // stays, so AOO does not run out here.
    // Before it was ever heard, how much comes at once is not known yet: then
    // only what stays queued beyond the block or so that a normal start leaves.
    // The resync is too short to tell (data in clumps, one per 30 ms, needs what
    // is queued just after one): if there seems to be more, it goes on, silent,
    // until 100 ms have shown the least there is, or that there is no more. At
    // most 300 ms in all, also if it begins anew: then all of it stays.
    void dropLate(Slot& sl, bool playable, float** out, double rate, float& fill) noexcept {
        const double B = double(cfg_.block), nominal = sl.capacity, queued = double(fill) * nominal;
        sl.watching = false;
        if (!playable || fill < 0.f) { sl.lowest = -1; return; }
        const double half = (sl.cameTicks ? std::max(B, sl.came / double(sl.cameTicks)) : B) / 2;
        double top = std::clamp(sl.refBefore, nominal, nominal + half) + half;
        if (!sl.down) {
            sl.lowest = sl.st == StreamState::resync && sl.okRun && sl.lowest >= 0 ? std::min(sl.lowest, queued) : queued;
            if (sl.okRun + 1 < resyncNeed_ || sl.lowest <= nominal + 1.5 * B) return;
            const double second = rate_ > 0 ? rate_ : 48000.0;
            if (double(sl.watched) * B >= 0.3 * second) return;
            if (double(sl.okRun + 1 - resyncNeed_) * B < 0.1 * second) {
                ++sl.watched;
                sl.watching = true;
                return;
            }
            top = nominal + 1.5 * B + queued - sl.lowest;
        }
        while (fill >= 0.f && double(fill) * nominal > top) {
            const int carried = sl.zeros - holesDue(sl);
            (void)takeHoles(sl);  // of the block dropped now
            sl.zeros = holesDue(sl) + carried;
            const U tag = oscAt(U(std::llround(nextTag(sl, 0, rate) * 1000.0)));
            if (toDeadline_) jamroom_aoo_deadline(true);  // a lost block is not waited for here either
            const bool produced = aoo_sink_process(sl.sink, out, int32_t(cfg_.block), tag) > 0;
            if (toDeadline_) sl.stats.givenUp.fetch_add(U(jamroom_aoo_deadline(false)), std::memory_order_relaxed);
            if (!produced) { fill = -1.f; break; }
            const JamroomHole* lost{};
            for (int j = 0, taken = jamroom_aoo_holes(&lost); j < taken; ++j) addHole(sl, lost[j]);
            sl.stats.lateDropped.fetch_add(1, std::memory_order_relaxed);
            if (!aoo_sink_get_sourceoption(sl.sink, &sl.rxEp, sl.srcId, aoo_opt_buffer_fill_ratio, &fill, sizeof(fill))) fill = -1.f;
        }
    }
    // BL-013 C2, after a tick ran, before its block is handed on: what it is
    // for the interruption that began with a wait.
    //   skipped  a lost block whose time went by in the wait: not handed on.
    //            Nor is what was left before it when the wait began (less than
    //            a block): it would sound alone, in the middle of a gap.
    //   silence  a lost block after those: the interruption goes on. Handed on
    //            as a block without an original, so the hold's budget pays for
    //            it, and not as zeros of a stream that plays.
    //   skipped  also (C4) what came late, beyond the reserve one wait may
    //            leave (keepMs): its time went by too.
    //   sound    everything else.
    enum class Part { sound, skipped, silence };
    Part endWait(Slot& sl, const Holes& holes) noexcept {
        const bool out = sl.st != StreamState::playing && sl.st != StreamState::resync;
        if (sl.st != StreamState::playing) sl.back = 0;
        const bool first = std::exchange(sl.waiting, false);
        if (first) {
            if (out) setExtra(sl, sl.kept);  // longer than the reserve can grow
            else if (std::exchange(sl.shrunk, false)) sl.calm = std::min(2 * sl.calm, budget_.calmMaxSec);
            sl.shed = beyondBudget(sl);
            if (sl.shed) sl.shedAt = {sl.shedAt[1], sl.k};
            sl.owed = sl.extra - sl.kept - sl.shed;
            sl.silent = !out;
        }
        if (sl.st != StreamState::playing) sl.shed = 0;
        const bool begins = std::exchange(sl.shedNow, sl.shed > 0) || first;
        if (sl.shed) {
            --sl.shed;
            sl.needUs -= double(periodUs());
            setExtra(sl, sl.extra - 1);
            sl.stats.waitDropped.fetch_add(1, std::memory_order_relaxed);
            return Part::skipped;
        }
        if (!sl.silent || out) return Part::sound;
        const bool lost = holes.n == 1 && holes.at[0].to == cfg_.block && (begins || holes.at[0].from == 0);
        if (!lost) {
            sl.owed = 0;
            sl.silent = false;
            return Part::sound;
        }
        if (!sl.owed) return Part::silence;
        --sl.owed;
        sl.needUs -= double(periodUs());
        setExtra(sl, sl.extra - 1);
        sl.stats.waitLost.fetch_add(1, std::memory_order_relaxed);
        return Part::skipped;
    }
    // Once a second of playing, `left`: the least time any block had to spare.
    // Whole blocks not needed go back to AOO's queue, and the occupancy
    // control is told how much that is. Not while it drains something else or
    // AOO still follows that (followSec): the time to spare is still falling.
    void calmSecond(Slot& sl, double left) noexcept {
        const double tps = (rate_ > 0 ? rate_ : 48000.0) / double(cfg_.block);
        const bool settled = sl.occRef >= 0 && (goalMode() ? !draining(sl) : !sl.occDir && double(sl.occWait) <= (cfg_.occupancy.doseWaitSec - followSec) * tps);
        const unsigned floor = floorExtra();
        if (sl.extra <= floor) {
            if (sl.shrunk && !settled) return;  // what was handed back is still there
            if (double(++sl.calmN) < sl.calm) return;
            sl.calmN = 0;
            sl.calm = std::max(budget_.calmSec, sl.calm / 2);
            sl.shrunk = false;  // it was not too soon
            return;
        }
        sl.leastLeft = sl.calmN++ ? std::min(sl.leastLeft, left) : left;
        if (double(sl.calmN) < sl.calm || !settled) return;
        sl.calmN = 0;
        const double period = double(periodUs());
        const double spare = std::floor((sl.leastLeft - budget_.spareMs * 1000) / period - 0.5);
        sl.back = unsigned(std::clamp(spare, 0.0, double(sl.extra - floor)));
        if (!sl.back) return;
        sl.shrunk = true;
        sl.occDir = 1;
        sl.occDose = double(sl.back * cfg_.block) / ((rate_ > 0 ? rate_ : 48000.0) * 1e-6);
        sl.occGiven = 0;
        sl.occStop = sl.occF;  // mode 4: back to what is queued now, seen once the blocks are
        sl.headStop = headroomNow(sl) ? headroom(sl) : -1e18;  // not known: the queue alone decides
        sl.occMeasure = goalMode() ? U(cfg_.occupancy.doseMeasureSec * tps) : 0;
        sl.stats.guardActs.fetch_add(1, std::memory_order_relaxed);
    }
    // BL-014: a lost block is due `h.at` frames into the next output of this
    // participant's sink. One frame more on either side: the resampler blends
    // neighbours, and its ratio moves.
    static void addHole(Slot& sl, const JamroomHole& h) noexcept {
        sl.zeros += h.frames;
        const int from = h.at - 1, to = h.at + h.frames + 1;
        if (sl.holesN && from <= sl.holes[sl.holesN - 1].second) sl.holes[sl.holesN - 1].second = to;
        else if (sl.holesN < sl.holes.size()) sl.holes[sl.holesN++] = {from, to};  // else: stays zeros
    }
    // The holes in the block the sink has just given out; what is left of them
    // is due in the next one, whether this one plays or not. BL-016: the better
    // resampler looks at 14 frames before the two that AOO's own blends, so a hole
    // is felt so much longer (`felt`). What counts as lost stays the same.
    Holes takeHoles(Slot& sl, Holes* felt = nullptr) noexcept {
        Holes in{}, more{};
        const int size = int(cfg_.block);
        unsigned left = 0;
        int until = std::min(sl.feltOn, size), on = std::max(0, sl.feltOn - size);
        more.add(0, until);
        for (unsigned i = 0; i < sl.holesN; ++i) {
            const auto [from, to] = sl.holes[i];
            in.add(std::clamp(from, 0, size), std::clamp(to, 0, size));
            if (from < size) {
                const int end = std::clamp(to + sl.feltReach, 0, size), begin = std::clamp(from, 0, size);
                if (more.n && begin <= until) more.at[more.n - 1].to = std::uint16_t(std::max(until, end));
                else more.add(begin, end);
                until = std::max(until, end);
                on = std::max(on, to + sl.feltReach - size);
            }
            if (to > size) sl.holes[left++] = {from - size, to - size};
        }
        sl.holesN = left;
        sl.feltOn = sl.feltReach ? on : 0;
        if (felt) *felt = sl.feltReach ? more : in;
        return in;
    }
    // Frames of lost blocks still to come (without the extra frames).
    static int holesDue(const Slot& sl) noexcept {
        int n = 0;
        for (unsigned i = 0; i < sl.holesN; ++i) n += std::max(0, sl.holes[i].second - 1 - std::max(0, sl.holes[i].first + 1));
        return n;
    }
    // BL-015: the channels of the stream that has begun. More than two: the first two.
    void readFormat(Slot& sl) noexcept {
        aoo_format_storage f{};
        if (sl.srcId < 0 || !aoo_sink_get_sourceoption(sl.sink, &sl.rxEp, sl.srcId, aoo_opt_format, &f, sizeof(f))) return;
        sl.stereo = f.header.nchannels >= 2;
        // BL-035: the buffer AOO made for this stream (source_desc::do_update), in
        // frames of this device: the sender's rate and block can be others.
        const double theirs = std::max(8000, int(f.header.samplerate)), size = std::max(1, int(f.header.blocksize));
        sl.capacity = std::max(1.0, std::ceil(std::max(std::floor(std::max(0, cfg_.aooBufferMs) * theirs / 1000), double(cfg_.block)) / size)) * size * (rate_ > 0 ? rate_ : 48000.0) / theirs;
        sl.stats.bufferFrames.store(U(std::ceil(sl.capacity - 1e-6)), std::memory_order_relaxed);
        const double each = size * (rate_ > 0 ? rate_ : 48000.0) / theirs / double(cfg_.block);
        if (std::exchange(sl.each, each) != each) {  // BL-037: what was counted in blocks of the other length
            endExtra(sl);
            sl.needSet = sl.marginOut = false;
            sl.shift = nothing;
            sl.bursts = 0;
        }
        sl.steady = U(std::ceil(1.5 * double(cfg_.block) * theirs / (size * (rate_ > 0 ? rate_ : 48000.0))));
        // Those 14 are the sender's frames (more of a much faster one, BL-036); one
        // more, as the ratio moves.
        if (cfg_.sincResampler)
            sl.feltReach = int(std::ceil((jamroom::soundTaps(int(f.header.samplerate), rate_ > 0 ? int(rate_) : 48000) - 2) * (rate_ > 0 ? rate_ : 48000.0) / std::max(8000, int(f.header.samplerate)))) + 1;
        else  // BL-034: a stream of a lower rate is read one of its frames later
            // (more than that many of mine, also at a whole ratio: the clocks differ)
            sl.feltReach = f.header.samplerate < std::int32_t(rate_) ? int(rate_ / std::max(8000, int(f.header.samplerate))) + 1 : 0;
        sl.channelsSeen.store((sl.rxSeen << 2) | (sl.stereo ? 2u : 1u), std::memory_order_release);
    }
    void countCost(U since) noexcept {
        const U cost = clock_.now(clock_.data) - since;
        stats_.rxTickSumUs.fetch_add(cost, std::memory_order_relaxed);
        if (cost > stats_.rxTickMaxUs.load(std::memory_order_relaxed)) stats_.rxTickMaxUs.store(cost, std::memory_order_relaxed);
    }
    // BL-012 B2, slackPerPeer: the ticks up to rxK_ of participants that wait
    // for late data, each as soon as its data is there or its limit is
    // reached. `again`: the earliest time to look again. Returns whether a
    // tick ran.
    bool catchUp(U now, U& again) {
        bool ran = false;
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            while (sl.k < rxK_) {
                // The worker's own delay: past the look it asked for.
                if (const U look = tickOrWait(i, sl, tickDue(sl.k), tagRate(rxClock_), now, now - std::min(now, sl.lookAt))) {
                    sl.lookAt = look;
                    again = again ? std::min(again, look) : look;
                    break;
                }
                ran = true;
            }
        }
        if (ran) countCost(now);
        return ran;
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
            sl.copying.store(false, std::memory_order_relaxed);
            if (PeerState(c & 3) == PeerState::active) {
                sl.txEp = {&tx_, sl.peerRx};
                sl.copies.clear();
                sl.rule.reset();
                sl.copies.on = !cfg_.repeatAuto;
                sl.copying.store(cfg_.repeatAfter && sl.copies.on, std::memory_order_relaxed);
                if (cfg_.repeatAfter) {
                    sl.copies.engine = this;
                    sl.txEp.sent = [](void* d, const char* x, int32_t n) noexcept { static_cast<Copies*>(d)->keep(x, n); };
                    sl.txEp.sentTo = &sl.copies;
                }
                sl.txAdded = aoo_source_add_sink(src_, &sl.txEp, 1, Port::reply) != 0;
                sl.answers = answersMax;
            }
            sl.txSeen = e;
            sl.txAck.store(e, std::memory_order_release);
        }
    }
    // BL-051, TX worker, before a block goes out: who gets copies from here on.
    // `approved`: this block may be heard.
    void decideCopies(U now, bool approved) noexcept {
        // Not the time since the last approved one: this worker may have been held up.
        if (approved) refusedAt_ = 0;
        else if (!refusedAt_) refusedAt_ = std::max<U>(1, now);
        const bool quiet = refusedAt_ && now > refusedAt_ + 250000;
        const auto tries = [&] {
            bool any = false;
            for (unsigned i = 0; i < cfg_.peers; ++i) any |= (*slots_)[i].txAdded && (*slots_)[i].rule.phase() == RepeatRule::Phase::trial;
            return any;
        };
        bool trying = tries();
        // Large callbacks bring this thread here as rarely as they come.
        const U held = std::max<U>(100000, U(2e6 * double(biggest_.load(std::memory_order_relaxed)) / (rate_ > 0 ? rate_ : 48000.0)));
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            if (!sl.txAdded) continue;
            const auto was = sl.rule.phase();
            if (quiet) sl.rule.idle();
            else if (sl.rule.step(now, !trying, held)) {
                stats_.txRepeatFails.fetch_add(1, std::memory_order_relaxed);
                for (unsigned j = 0; j < cfg_.peers; ++j) if (j != i) (*slots_)[j].rule.disturbed(now);
            }
            sl.copies.on = sl.rule.takes(txSent_, now);
            if (sl.rule.phase() == was) continue;
            if (sl.rule.phase() == RepeatRule::Phase::trial) {
                trying = true;
                stats_.txRepeatTrials.fetch_add(1, std::memory_order_relaxed);
            }
            if (!sl.rule.on()) sl.copies.n = 0;
            sl.copying.store(sl.rule.on(), std::memory_order_relaxed);
        }
        // Whoever was in a trial may also have left.
        if (const int32_t ms = tries() ? RepeatRule::trialPingMs : RepeatRule::pingMs; ms != askedMs_) (void)askEvery(ms);
    }
    // AOO's own rule is once a second, to everyone.
    bool askEvery(int32_t ms) noexcept { askedMs_ = ms; return aoo_source_set_option(src_, aoo_opt_ping_interval, &ms, sizeof(ms)) != 0; }
    // A participant's answer to a ping: what it could not play since the last one,
    // and the time of the block the ping went out with. That time is on the tags' axis,
    // which never follows a step of the device (a dropout): tagAhead_ takes it back.
    static int32_t sourceEvents(void* user, const aoo_event** ev, int32_t n) {
        auto& e = *static_cast<P2Engine*>(user);
        for (int32_t k = 0; e.cfg_.repeatAuto && k < n; ++k) {
            if (ev[k]->type != AOO_PING_EVENT) continue;
            const auto& p = *reinterpret_cast<const aoo_ping_event*>(ev[k]);
            const U now = e.clock_.now(e.clock_.data);
            for (unsigned i = 0; i < e.cfg_.peers; ++i)
                if (auto& sl = (*e.slots_)[i]; sl.txAdded && p.endpoint == &sl.txEp) sl.rule.report(now, p.lost_blocks, std::int64_t(now) - (usOf(p.tt1) - e.tagAhead_));
        }
        return 1;
    }
    // BL-050, TX worker, after block `s` went out: the blocks sent repeatAfter
    // blocks ago once more, unless their approval has ended (as at the first time)
    // or this worker was held up meanwhile: they are of no use so late.
    void repeat(U s, U now) noexcept {
        const U oldest = (cfg_.repeatAfter + 1) * periodUs() + U(double(biggest_.load(std::memory_order_relaxed)) * 1e6 / (rate_ > 0 ? rate_ : 48000.0));
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            auto& c = sl.copies;
            for (; c.n && c.at[c.first].block + cfg_.repeatAfter <= s; c.pop()) {
                const auto& d = c.at[c.first];
                if (!sl.txAdded || !input_.sendAllowed(d.token, now)) continue;
                if (now > d.at + oldest) { stats_.txRepeatsLate.fetch_add(1, std::memory_order_relaxed); continue; }
                Port::Endpoint to{&tx_, sl.txEp.to};
                if (Port::reply(&to, d.bytes.data(), d.size) == d.size) stats_.txRepeats.fetch_add(1, std::memory_order_relaxed);
            }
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
            // 4.5.5e: a new participant (or a new sink after open) starts absent.
            sl.arrived = 0;
            sl.lastArrivalUs = 0;
            sl.down = false;
            sl.wasOut = false;
            sl.resetDone = false;
            sl.okRun = 0;
            sl.srcId = -1;
            sl.stereo = false;
            sl.newest = sl.missTo = sl.held = -1;
            sl.saltSet = false;
            sl.seen.fill({});
            sl.wanted.fill({});
            sl.copied = false;
            sl.backSeq = -1;
            sl.holding = false;
            sl.lagWas = 0;
            sl.asks.fill({});
            sl.askNeed = -1e9;
            sl.askCredit = askBurst;
            sl.probeAt = 0;
            sl.askNow = false;
            sl.zeros = 0;
            sl.holesN = 0;
            sl.feltReach = cfg_.sincResampler ? jamroom::SincTable::taps - 1 : 0;
            sl.feltOn = 0;
            sl.came = 0;
            sl.cameTicks = sl.bursts = sl.burstSize = sl.between = sl.arrivedAt = 0;
            sl.fillWas = sl.lowest = -1;
            sl.watching = false;
            sl.watched = 0;
            sl.refBefore = 0;
            setExtra(sl, 0);
            sl.owed = sl.kept = sl.back = sl.shed = 0;
            sl.shedNow = false;
            sl.shedAt = {};
            sl.again = sl.waiting = sl.silent = sl.shrunk = sl.secondSeen = false;
            sl.calm = budget_.calmSec;
            sl.needSet = sl.marginSeen = sl.marginSkip = false;
            sl.marginTicks = 0;
            sl.marginExtra = 0;
            sl.marginOut = sl.guarding = sl.marginHolds = false;
            forgetGoal(sl);
            sl.occN = 0;
            sl.occDir = 0;
            sl.occWait = 0;
            sl.shaper = TagShaper{};  // a new sink: its filter starts anew
            forgetHeadroom(sl);
            sl.headSet = sl.headNew = false;
            sl.trimN = sl.trimSeen = 0;
            sl.trimDue = false;
            sl.keepSurplus = false;
            sl.u = 0;
            sl.settledBefore = false;
            publish(sl, PeerState(c & 3) == PeerState::removing ? StreamState::retired : StreamState::absent);
            sl.rxAck.store(e, std::memory_order_release);
        }
    }
    // What the engine reads of an AOO message itself: of data ("/aoo/sink/<id>/data"
    // <id> <salt> <seq> ..., or the compact "/d" <salt> <seq> ...) the stream it is
    // of and its sequence number (4.5.5f), of a format ("/aoo/sink/<id>/format" <id>
    // <version> <salt> ...) the stream it begins (BL-042). The OSC address, type tags
    // and big-endian int32 only. seq: -1 if it is not data. part: BL-015, of a block
    // too long for one datagram, 0 for the first and for a whole one (compact: always).
    struct Header { int32_t seq{-1}, salt{}; bool format{}; int32_t part{}; };
    static Header header(const char* x, int l) noexcept {
        if (l < 16 || x[0] != '/') return {};
        int a = 0;
        while (a < l && x[a]) ++a;
        if (a >= l) return {};
        const auto ends = [&](const char* s, int n) { return a > n && std::memcmp(x + a - n, s, std::size_t(n)) == 0; };
        const bool compact = a == 2 && x[1] == 'd', format = ends("/format", 7);
        if (!compact && !format && !ends("/data", 5)) return {};
        const int t = (a + 4) & ~3;  // type tags
        if (t >= l || x[t] != ',') return {};
        const int last = compact ? 1 : 2;  // the argument read last
        for (int i = 1; i <= last + 1; ++i)
            if (t + i >= l || x[t + i] != 'i') return {};
        int v = t;
        while (v < l && x[v]) ++v;
        v = (v + 4) & ~3;  // arguments
        if (v + 4 * last + 4 > l) return {};
        const auto number = [&](int i) {
            const auto* b = reinterpret_cast<const unsigned char*>(x + v + 4 * i);
            return int32_t((std::uint32_t(b[0]) << 24) | (std::uint32_t(b[1]) << 16) | (std::uint32_t(b[2]) << 8) | std::uint32_t(b[3]));
        };
        if (format) return {-1, number(last), true};
        const auto seq = number(last);
        // <id> <salt> <seq> <rate, 8 bytes> <channel> <size> <parts> <part>
        const int32_t part = !compact && t + 9 < l && !std::memcmp(x + t + 1, "iiidiiii", 8) && v + 36 <= l ? number(8) : 0;
        return {seq == INT32_MAX ? -1 : seq, number(last - 1), false, std::clamp(part, 0, 63)};  // BL-032: the sink refuses it, too (there is none after it)
    }
    static U digest(const char* x, int l) noexcept {  // FNV-1a
        U h = 0xcbf29ce484222325ull;
        for (int i = 0; i < l; ++i) h = (h ^ U(static_cast<unsigned char>(x[i]))) * 0x100000001b3ull;
        return h;
    }
    // ---- 4.5.5e RX worker: stream state
    void publish(Slot& sl, StreamState st) noexcept {
        sl.st = st;
        sl.stream.store((sl.rxSeen << 8) | U(st), std::memory_order_release);
    }
    // BL-042: AOO has begun another stream of this participant, with an empty queue.
    // Its blocks are numbered anew: nothing that was known by number holds.
    // (Told by the number alone, a stream begun soon after another was not
    // noticed until it had as many blocks, and one block of the old stream that
    // came late was taken for the newest.)
    void newStream(Slot& sl) noexcept {
        sl.newest = sl.missTo = -1;
        sl.asks.fill({});
        sl.wanted.fill({});
        sl.backSeq = -1;
        sl.headSet = sl.headNew = false;
        endExtra(sl);
        sl.needSet = sl.marginOut = false;
        sl.shift = nothing;
    }
    // BL-015: a part of the newest block that had not come yet, in any order.
    static bool restOfNewest(const Slot& sl, int32_t seq, int32_t part) noexcept {
        return seq >= 0 && seq == sl.newest && !(sl.newestParts & (U(1) << part));
    }
    void deliver(Slot& sl, const char* x, int l) {
        const auto [seq, salt, format, part] = header(x, l);
        bool behind = false, back = false, more = false;
        // BL-050: a copy of what AOO was given already. Nothing here may count it
        // as data that came: not as a backlog, a late block or the return of the stream.
        // Not a block that was asked for: its answers are counted, and teach (APR-005).
        if (seq >= 0 && sl.saltSet && salt == sl.salt) {
            const U sum = digest(x, l);
            U first = ~U(0);  // its first request
            for (const auto& w : sl.wanted) if (w.seq == seq) first = std::min(first, w.n);
            // From a peer that sends copies, a part that had come before the
            // block was asked for is one, no answer.
            if (first == ~U(0) || sl.copied) {
                const auto had = std::find_if(sl.seen.begin(), sl.seen.end(), [&](const Slot::Seen& h) { return h.sum == sum && h.n < first; });
                if (had != sl.seen.end()) {
                    sl.copied = true;
                    sl.stats.twice.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                sl.seen[sl.seenN++ % sl.seen.size()] = {sum, sl.askN};
            }
        }
        if (seq >= 0) {
            // 4.5.5f fast resync: the first data after an outage, while the
            // device axis is the one the outage began on.
            if (sl.down && !sl.resetDone && cfg_.recovery.resetOnArrival && sl.srcId >= 0 &&
                rxClock_.generation() == sl.downGen && rxClock_.steps() == sl.downSteps) {
                sl.resetDone = true;
                resetSource(sl);
                sl.stats.arrivalResets.fetch_add(1, std::memory_order_relaxed);
                back = sl.copied;
            } else if (sl.backSeq >= 0 && salt == sl.salt && seq != sl.backSeq) {  // not its other parts
                // BL-050: it returned with a copy, the block sent just before
                // that being lost: from the copy on, it would play later for good
                // by as much as copies are late. It starts anew with this block.
                if (sl.down && seq > sl.backSeq + 1) resetSource(sl);
                sl.backSeq = -1;
            }
            if (back) sl.backSeq = seq;
        }
        // BL-042: only of the stream AOO plays. What still comes of the one before
        // it, or comes before its format, AOO refuses: it says nothing here either.
        if (seq >= 0 && sl.saltSet && salt == sl.salt) {
            more = restOfNewest(sl, seq, part);
            behind = seq <= sl.newest && !more;
            sl.stats.resendCame.fetch_add(behind, std::memory_order_relaxed);
            if (seq > sl.newest) sl.askCredit = std::min(double(askBurst), sl.askCredit + 1.0 / 16);
            if (!more) measure(sl, seq);
            if (sl.newest >= 0 && seq > sl.newest + 1) sl.missTo = seq - 1;
            sl.newestParts = (seq > sl.newest ? 0 : sl.newestParts) | (seq >= sl.newest ? U(1) << part : 0);
            if (seq > sl.newest) {
                sl.newest = seq;
                if (adaptive_) {
                    sl.newestUs = clock_.now(clock_.data);
                    if (const double due = sl.leadBack && !sl.waiting ? playAt(sl, seq) : -1; due >= 0) sl.leadLate = std::min(sl.leadLate, double(sl.newestUs) - due);
                }
                sl.headNew = true;
            }
        }
        struct Ctx { P2Engine* e; Slot* sl; } ctx{this, &sl};
        const JamroomResend hooks{&ctx, [](void* d, int32_t q) noexcept { auto& c = *static_cast<Ctx*>(d); return c.e->mayAsk(*c.sl, q); },
                                  [](void* d, int32_t q) noexcept { auto& c = *static_cast<Ctx*>(d); c.e->asked(*c.sl, q); }, askAfter_,
                                  [](void* d, float fill) noexcept { auto& c = *static_cast<Ctx*>(d); return c.e->surplus(*c.sl, fill); },
                                  [](void* d) noexcept {
                                      auto& c = *static_cast<Ctx*>(d);
                                      const double gone = c.sl->each * double(c.e->cfg_.block);  // what is left was never seen lower than so
                                      c.e->lowerHeadroom(*c.sl, gone);
                                      c.sl->unused -= gone;
                                      c.sl->unusedBefore = std::max(0.0, c.sl->unusedBefore - gone);
                                      c.sl->stats.overrunCut.fetch_add(1, std::memory_order_relaxed);
                                  }};
        jamroom_aoo_resend(&hooks);
        const bool taken = aoo_sink_handle_message(sl.sink, x, l, &sl.rxEp, Port::reply);
        if (!taken) sl.stats.aooRejected.fetch_add(1, std::memory_order_relaxed);
        jamroom_aoo_resend(nullptr);
        if (format && taken && !(sl.saltSet && salt == sl.salt)) {
            sl.salt = salt;
            sl.saltSet = true;
            newStream(sl);
        }
        if (behind) answered(sl, seq, part, taken);
        // Blocks, not datagrams (BL-015): a new one with whichever part is first.
        sl.arrived += !more && !(behind && (sl.copied || part > 0));
        if (streamLog_) sl.lastArrivalUs = clock_.now(clock_.data);
        sl.stats.arrivals.fetch_add(1, std::memory_order_relaxed);
    }
    // ---- APR-005 (docs/RESEND_BL029.md 6): when to ask for a missing block
    // again (RX worker, aooResendLimit -2 only). How long it is waited for does
    // not depend on this: a wrong guess costs one repair, never an interruption.
    // The time (us) the tick runs, at the latest, that plays block `seq`, from the margin
    // measurement; < 0: unknown. A queue of whole blocks lasts for as many
    // ticks here; the margin takes one less (a sample can be short).
    static double playsIn(const Slot& sl, int32_t seq) noexcept { return std::floor(std::max(sl.plays, sl.playsBefore) + double(seq) * sl.each); }
    double playAt(const Slot& sl, int32_t seq) const noexcept {
        const double at = playsIn(sl, seq);
        if (!sl.needSet || at <= 0) return -1;
        const U k = U(at);
        return adaptive_ ? resendLimit(sl, k) : tickDue(k);
    }
    // The time left until a block plays decides, against what the answers
    // taught: one that came too late although `left` was left, that this is not
    // enough; one that was played, that it is. Once a second a hopeless one is
    // asked for all the same, to see whether the line has become faster.
    bool mayAsk(const Slot& sl, int32_t seq) const noexcept {
        if (!toDeadline_) return true;
        const double at = playAt(sl, seq), now = double(lookUs_);
        if (at >= 0 && at - now < sl.askNeed && now < sl.probeAt) return false;
        return sl.askCredit >= 1;
    }
    void asked(Slot& sl, int32_t seq) noexcept {
        sl.stats.resendAsked.fetch_add(1, std::memory_order_relaxed);
        const double at = playAt(sl, seq), left = at - double(lookUs_);
        sl.wanted[sl.askN % sl.wanted.size()] = {seq, sl.askN};
        sl.asks[sl.askN++ % sl.asks.size()] = {seq, sl.askN, at >= 0, left};
        sl.askCredit -= 1;
        sl.askNow = true;
        // Only a hopeless one counts as the probe: requests with more time left
        // say nothing about whether less would do by now.
        if (at >= 0 && left < sl.askNeed) sl.probeAt = double(lookUs_) + 1e6;
    }
    // Every new block earns 1/16 request, an answer that is played gives its
    // request back, one for a block that had come after all takes it again: what
    // helps is not limited, what does not (a line without room, a sender that
    // does not answer, blocks merely out of order) stays under 1/16 of the stream.
    void answered(Slot& sl, int32_t seq, int32_t part, bool taken) noexcept {
        const U bit = U(1) << part;
        Slot::Ask *first = nullptr, *last = nullptr;  // the requests for this block, by age
        for (auto& a : sl.asks) {
            if (a.seq != seq) continue;
            if (a.done) {
                const bool again = a.parts & bit;  // it was there already; else the rest of the same answer (BL-015)
                if (again) sl.askCredit = std::max(-double(askBurst), sl.askCredit - 1);
                a.parts = again ? bit : a.parts | bit;  // once for each answer, not for each of its parts
                return;
            }
            if (!first || a.n < first->n) first = &a;
            if (!last || a.n > last->n) last = &a;
        }
        if (!first) return;
        // Which request this answers is not known. Played: with the time the first
        // one had it works. Too late: the time the last one had is not enough.
        const Slot::Ask by = taken ? *first : *last;
        for (auto& a : sl.asks) if (a.seq == seq) a.seq = -1;
        if (taken) {
            *last = by;
            last->done = true;
            last->parts = bit;
            sl.askCredit = std::min(double(askBurst), sl.askCredit + 1);
            if (by.known && by.left < sl.askNeed) {
                sl.askNeed = by.left;
                sl.probeAt = 0;  // still less may do: try that at once
            }
        } else if (by.known && by.left + 100 > sl.askNeed) {
            sl.askNeed = by.left + 100;
            sl.probeAt = double(lookUs_) + 1e6;
        }
    }
    // ---- BL-013 C1: the margin of the data (RX worker, no effect on the audio)
    void measure(Slot& sl, int32_t seq) noexcept {
        auto& m = sl.stats.margin;
        if (seq < sl.newest - 1000) {  // one far off was taken for the newest (a hostile sender)
            sl.newest = sl.missTo = -1;
            sl.headSet = false;
            sl.asks.fill({});  // the old stream's
            sl.needSet = false;
            sl.marginHome = nothing;
        }
        if (!sl.needSet) return;
        if (seq <= sl.newest) { m.behind.fetch_add(1, std::memory_order_relaxed); return; }
        const double period = double(periodUs());
        // It came some time since the last look. Longer ago than any planned
        // wait: the worker was held up, which says nothing about the sender.
        // Nor does what follows (its catching up can empty the queue): a whole
        // second is left out.
        if (double(lookUs_ - lastLookUs_) > 1.5 * period + 1000) {
            m.unsure.fetch_add(1, std::memory_order_relaxed);
            sl.marginSkip = true;
            sl.marginSeen = false;
            sl.marginTicks = 0;
        }
        if (sl.marginSkip) return;
        if (rxClock_.steps() != sl.needSteps) return;  // another time axis: known again at the next playing tick
        // The tick in which what was queued ends and this block begins.
        const double left = sl.needUs + std::floor(sl.needAt + double(seq - sl.needSeq) * sl.each) * period - double(lookUs_);
        m.blocks.fetch_add(1, std::memory_order_relaxed);
        // Against the configured buffer, without what adaptive has added: what
        // the C1 report means stays the same, and a wait is a late block.
        const double added = double(sl.extra) * period;
        m.tooLate.fetch_add(left < added, std::memory_order_relaxed);
        if (adaptive_) {
            sl.secondLeft = sl.secondSeen ? std::min(sl.secondLeft, left) : left;
            sl.secondSeen = true;
        }
        const double us = left - added - sl.marginExtra * period;
        sl.marginMin = sl.marginSeen ? std::min(sl.marginMin, us) : us;
        sl.marginSeen = true;
    }
    static constexpr double nothing = -1e18;  // nothing played yet
    // BL-044: how many of the blocks left on top have been drained. Seen up to a
    // second late (`shift` is the highest of a second).
    static double goneExtra(const Slot& sl) noexcept {
        const double top = sl.shift == nothing ? sl.shiftBefore : sl.shift;
        return std::clamp(sl.marginHome + sl.marginExtra - top, 0.0, sl.marginExtra);
    }
    // From here on what is queued counts as margin. In what was measured before,
    // what had been drained was taken off as well.
    void endExtra(Slot& sl) noexcept {
        if (sl.marginExtra <= 0) return;
        const double gone = goneExtra(sl);
        sl.marginMin += gone * double(periodUs());
        sl.marginGone = std::max(sl.marginGone, gone);
        sl.marginExtra = 0;
    }
    // The end of a second. What was drained in it shows in the next one.
    void marginSecond(Slot& sl) noexcept {
        const double gone = sl.marginExtra > 0 ? goneExtra(sl) : 0;
        if (std::exchange(sl.marginHolds, false)) sl.stats.margin.second(sl.marginHeld + std::max(sl.marginGone, gone) * double(periodUs()));
        if (!sl.marginSeen) return;
        if (sl.marginExtra <= 0) { sl.stats.margin.second(sl.marginMin); return; }
        sl.marginHeld = sl.marginMin;
        sl.marginGone = gone;
        sl.marginHolds = true;
    }
    // After tick sl.k: what is queued (as in dry()) lasts for so many more ticks.
    void needNext(Slot& sl, bool plays, float fill) noexcept {
        if (sl.needSet && !plays) sl.marginOut = true;
        const bool guarding = draining(sl);
        if (std::exchange(sl.guarding, guarding) && !guarding) endExtra(sl);
        if (plays && fill >= 0.f && sl.newest >= 0) {
            const double queued = double(fill) * sl.capacity;
            const double lasts = std::max(0.0, (queued - 1) / double(cfg_.block));
            const U k = sl.k + 1 + U(lasts);
            sl.needAt = lasts - std::floor(lasts);
            sl.needUs = cfg_.leadSlack ? slackLimit(k + sl.extra) : tickDue(k);
            sl.needSeq = sl.newest + 1;
            const double begins = double(sl.needSeq) * sl.each, shift = double(k) - begins;
            if (std::exchange(sl.marginOut, false)) {
                const double top = std::max(sl.shift, sl.shiftBefore), more = sl.marginExtra + shift - top;
                if (more <= 0) sl.marginHome = shift;
                else if (sl.marginExtra <= 0) sl.marginHome = top;
                sl.marginExtra = std::max(0.0, more);
                sl.shift = sl.shiftBefore = shift;
                sl.plays = sl.playsBefore = nothing;
            } else {
                sl.shift = sl.needSet ? std::max(sl.shift, shift) : shift;
                if (!sl.needSet) sl.shiftBefore = shift;
            }
            const double playShift = double(sl.k + 1) + (queued + 2) / double(cfg_.block) - begins;  // APR-005
            if (!sl.needSet) sl.plays = sl.playsBefore = playShift;
            sl.plays = std::max(sl.plays, playShift);
            sl.needSteps = rxClock_.steps();
            sl.needSet = true;
        }
        if (!sl.needSet || double(++sl.marginTicks * cfg_.block) < rate_) return;
        marginSecond(sl);
        if (adaptive_ && std::exchange(sl.secondSeen, false) && !sl.marginSkip) calmSecond(sl, sl.secondLeft);
        sl.marginSeen = sl.marginSkip = false;
        sl.marginTicks = 0;
        if (sl.shift == nothing) return;  // nothing played in this second: the last one that did stays
        sl.shiftBefore = sl.shift;
        sl.shift = nothing;
        sl.playsBefore = std::exchange(sl.plays, nothing);
    }
    void hold(unsigned i, Slot& sl, const char* x, int l) noexcept {
        for (auto& h : held_) {
            if (h.used) continue;
            if (std::size_t(l) > h.bytes.size()) break;
            h.slot = i;
            h.epoch = sl.rxSeen;
            h.n = l;
            std::memcpy(h.bytes.data(), x, std::size_t(l));
            h.used = true;
            h.seq = ++heldSeq_;
            ++heldUsed_;
            sl.stats.faultHeld.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        sl.stats.faultDropped.fetch_add(1, std::memory_order_relaxed);  // hold buffer full: lost
    }
    // Held datagrams in arrival order; a datagram of an earlier participant
    // of the slot is discarded, never handed to the new one.
    void releaseHeld() {
        while (heldUsed_) {
            Held* first = nullptr;
            for (auto& h : held_)
                if (h.used && (!first || h.seq < first->seq)) first = &h;
            if (!first) return;
            const unsigned i = first->slot;
            auto& sl = (*slots_)[i];
            const U now = clock_.now(clock_.data);
            if (!sl.rxOn || first->epoch != sl.rxSeen) {
                first->used = false;
                --heldUsed_;
                sl.stats.faultDiscarded.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (!fault_.release(fault_.data, i, now)) return;  // in order: later ones wait too
            first->used = false;
            --heldUsed_;
            sl.stats.faultReleased.fetch_add(1, std::memory_order_relaxed);
            deliver(sl, first->bytes.data(), first->n);
        }
    }
    static int32_t sinkEvents(void* user, const aoo_event** ev, int32_t n) {
        auto& sl = *static_cast<Slot*>(user);
        auto& st = sl.stats;
        for (int32_t i = 0; i < n; ++i) {
            const auto* e = reinterpret_cast<const aoo_sink_event*>(ev[i]);
            switch (ev[i]->type) {
            case AOO_SOURCE_ADD_EVENT: sl.srcId = e->id; break;
            case AOO_SOURCE_FORMAT_EVENT: ++sl.streams; break;  // the sender started a new stream
            case AOO_SOURCE_STATE_EVENT:
                (reinterpret_cast<const aoo_source_state_event*>(ev[i])->state == AOO_SOURCE_STATE_PLAY ? st.aooPlay : st.aooStop)
                    .fetch_add(1, std::memory_order_relaxed);
                break;
            case AOO_BLOCK_LOST_EVENT: st.aooLost.fetch_add(U(reinterpret_cast<const aoo_block_lost_event*>(ev[i])->count), std::memory_order_relaxed); break;
            case AOO_BLOCK_REORDERED_EVENT: st.aooReordered.fetch_add(U(reinterpret_cast<const aoo_block_reordered_event*>(ev[i])->count), std::memory_order_relaxed); break;
            case AOO_BLOCK_RESENT_EVENT: st.aooResent.fetch_add(U(reinterpret_cast<const aoo_block_resent_event*>(ev[i])->count), std::memory_order_relaxed); break;
            case AOO_BLOCK_GAP_EVENT: st.aooGap.fetch_add(U(reinterpret_cast<const aoo_block_gap_event*>(ev[i])->count), std::memory_order_relaxed); break;
            default: break;
            }
        }
        return 1;
    }
    // Clears the participant's AOO source queue (stale backlog, or a stream
    // that returns): the next blocks start at the sink's nominal buffer.
    // Only this participant's source; the sink's time filter is kept.
    void resetSource(Slot& sl) noexcept {
        if (sl.srcId < 0) return;
        if (aoo_sink_set_sourceoption(sl.sink, &sl.rxEp, sl.srcId, aoo_opt_reset, nullptr, 0))
            sl.stats.resets.fetch_add(1, std::memory_order_relaxed);
        sl.zeros -= holesDue(sl);  // the sink's output was emptied with its queue
        sl.holesN = 0;
        sl.feltOn = 0;
    }
    // One RX tick of one participant: playable = the AOO sink produced PCM.
    // Returns whether the block plays (only in `playing`).
    //   absent  --playable-->  resync
    //   playing --unplayable--> gap --(starveBlocks unplayable)--> starved
    //   gap/starved --playable--> resync (source queue reset if configured)
    //   resync --resyncBlocks playable, no stale backlog--> playing
    //   resync --unplayable--> gap/starved (absent if it never played)
    // Silence the sender sends is playable PCM: it stays `playing`.
    bool advance(Slot& sl, bool playable, float fill = -1.f) noexcept {
        const auto& R = cfg_.recovery;
        const unsigned need = sl.watching ? ~0u : resyncNeed_.load(std::memory_order_relaxed);  // BL-031: not yet
        const U arrived = sl.arrived;
        if (arrived) burstRhythm(sl, arrived);
        // A backlog, delivered faster than real time (adaptive, after an
        // outage: dropLate). Not what a sender with large callbacks always does.
        // Nor while it is watched (BL-031): what is not needed goes at the end.
        const bool stale = (!adaptive_ || !sl.down) && !sl.watching && arrived > std::max<U>(R.staleArrivals, sl.steady) && !rhythmic(sl, arrived);
        sl.arrived = 0;
        if (sl.down && arrived > sl.burst) sl.burst = arrived;
        if (sl.st == StreamState::playing && playable && arrived > sl.usual) sl.usual = arrived;
        auto& st = sl.stats;
        auto outageEnd = [&] {
            const U ticks = sl.k - sl.downSince;
            if (ticks > st.outageTicksMax.load(std::memory_order_relaxed)) st.outageTicksMax.store(ticks, std::memory_order_relaxed);
        };
        auto promote = [&] {
            if (sl.down) {
                const U ticks = sl.k + 1 - sl.downSince;
                st.recoverTicksSum.fetch_add(ticks, std::memory_order_relaxed);
                st.recoverN.fetch_add(1, std::memory_order_relaxed);
                if (ticks > st.recoverTicksMax.load(std::memory_order_relaxed)) st.recoverTicksMax.store(ticks, std::memory_order_relaxed);
                st.resumes.fetch_add(1, std::memory_order_relaxed);
                sl.backAt = sl.k;
            }
            sl.down = false;
            sl.resetDone = false;
            sl.usual = 0;
            publish(sl, StreamState::playing);
        };
        auto enterResync = [&](bool resume) {
            st.resyncs.fetch_add(1, std::memory_order_relaxed);
            sl.okRun = 1;
            if (resume && R.resetOnResume && !sl.resetDone) {
                sl.resetDone = true;
                resetSource(sl);
                sl.okRun = 0;  // the queue was just cleared: this block was the old queue's
            } else if (stale) {
                resetSource(sl);
                st.staleResets.fetch_add(1, std::memory_order_relaxed);
                sl.okRun = 0;
            }
            publish(sl, StreamState::resync);
            if (sl.okRun >= need || dropNow(sl, fill)) {
                if (excessAfterBurst(sl, fill)) {
                    resetSource(sl);
                    st.staleResets.fetch_add(1, std::memory_order_relaxed);
                    st.excessDrops.fetch_add(1, std::memory_order_relaxed);
                    sl.burst = 0;
                    sl.okRun = 0;
                } else {
                    promote();
                }
            }
        };
        switch (sl.st) {
        case StreamState::absent:
            if (playable) enterResync(false);
            break;
        case StreamState::playing:
            if (!playable) {
                sl.burst = 0;
                sl.dropped = false;
                sl.settledBefore = sl.occRef >= 0;
                sl.refBefore = sl.settledBefore ? sl.occF : 0;
                sl.down = true;
                if (sl.wasOut && double(sl.k - sl.backAt) * double(cfg_.block) < cfg_.trimRepeatSec * (rate_ > 0 ? rate_ : 48000.0)) sl.keepSurplus = true;
                sl.wasOut = true;
                sl.resetDone = false;
                sl.downSince = sl.k;
                sl.downGen = rxClock_.generation();
                sl.downSteps = rxClock_.steps();
                st.gaps.fetch_add(1, std::memory_order_relaxed);
                publish(sl, StreamState::gap);
            }
            break;
        case StreamState::gap:
        case StreamState::starved:
            if (playable) {
                outageEnd();
                enterResync(true);
                break;
            }
            if (stale) {  // 4.5.5f: a backlog that came in a tick still unplayable
                resetSource(sl);
                st.staleResets.fetch_add(1, std::memory_order_relaxed);
            }
            if (sl.st == StreamState::gap && sl.k + 1 - sl.downSince >= R.starveBlocks) {
                st.starves.fetch_add(1, std::memory_order_relaxed);
                publish(sl, StreamState::starved);
            }
            break;
        case StreamState::resync:
            if (!playable) {
                sl.okRun = 0;
                if (!sl.down) { publish(sl, StreamState::absent); break; }
                publish(sl, sl.k + 1 - sl.downSince >= R.starveBlocks ? StreamState::starved : StreamState::gap);
            } else if (stale) {  // a backlog delivered faster than real time: drop it
                resetSource(sl);
                st.staleResets.fetch_add(1, std::memory_order_relaxed);
                sl.okRun = 0;
            } else if (++sl.okRun >= need || dropNow(sl, fill)) {
                if (excessAfterBurst(sl, fill)) {  // 4.5.5f: still silent here, no cut
                    resetSource(sl);
                    st.staleResets.fetch_add(1, std::memory_order_relaxed);
                    st.excessDrops.fetch_add(1, std::memory_order_relaxed);
                    sl.burst = 0;
                    sl.okRun = 0;
                } else {
                    promote();
                }
            }
            break;
        default: break;
        }
        const bool plays = sl.st == StreamState::playing;
        if (playable && !plays) st.heldBlocks.fetch_add(1, std::memory_order_relaxed);
        return plays;
    }

    // 4.5.5f: at the end of a resync after an outage, AOO's queue is its
    // nominal buffer of padding plus the block just in (measured: 3 blocks
    // with the 10 ms buffer); more than half a block beyond that came in a
    // burst after the stream returned (a sender's stall, a held path): its
    // play time has passed. Dropped while the slot is still silent (it
    // resyncs again), never played as a lasting delay. Only after a burst (3
    // or more datagrams in one RX tick during the outage; 2 occur when the
    // arrival phase crosses a tick): after a drift underrun AOO's own
    // recovery and the arrival reset both pad, which is not a backlog. Only
    // after an outage of a stream that played steadily before (its guard
    // reference settled, 1.5 s): a sender whose callbacks are so irregular
    // that it keeps underrunning refills with jitter it will need again
    // (dropping it measured worse, mdev `burst`).
    // BL-010, with supplyHoldMs only: such a burst is dropped at the first
    // tick that shows it, not after a full resync spent on it. Once per outage
    // and only for more datagrams at once than this sender delivers while it
    // plays: one whose callbacks span several blocks fills the queue in every
    // period, and dropping that each time would keep it out for good. After
    // that, and on a tick whose queue was just reset (okRun 0: `fill` is older),
    // the rule at the end of the resync decides alone.
    bool dropNow(Slot& sl, float fill) const noexcept {
        if (!cfg_.recovery.supplyHoldMs || sl.dropped || !sl.okRun || sl.burst <= sl.usual || !excessAfterBurst(sl, fill)) return false;
        sl.dropped = true;
        return true;
    }
    // BL-030: a sender whose device callback spans several blocks delivers as
    // many at once, every time. One such burst looks like the end of a network
    // stall; three, with hardly anything between, are its rhythm. More at once
    // than that is a backlog for it, too.
    void burstRhythm(Slot& sl, U arrived) noexcept {
        const U since = sl.k - std::min(sl.k, std::exchange(sl.arrivedAt, sl.k));
        // As in excessAfterBurst; or BL-037, fewer that last as long: one of 256
        // frames is a burst to a listener of 64.
        const double lasts = double(arrived) * sl.each;
        if (arrived >= 3 || lasts >= 3) {
            sl.bursts = lasts <= double(since + 1) && arrived <= 2 * sl.burstSize ? sl.bursts + 1 : 1;
            sl.burstSize = arrived;
            sl.between = 0;
            if (sl.bursts == 1 || sl.leastOf == 32) {  // of the last 32 whole ones, or those so far
                sl.leastWas = sl.bursts == 1 ? 0 : sl.least;
                sl.least = unsigned(arrived);
                sl.leastOf = 0;
            }
            sl.least = std::min(sl.least, unsigned(arrived));
            ++sl.leastOf;
        } else if (++sl.between > 3) {
            sl.bursts = 0;
        }
    }
    bool rhythmic(const Slot& sl, U arrived) const noexcept { return sl.bursts >= 3 && arrived <= sl.burstSize + 1; }
    // Half of what always comes at once (frames): the mean queue has that much on
    // top. Beyond what one tick takes: that many come in every one (BL-037).
    double onTop(const Slot& sl, U n) const noexcept { return std::max(0.0, double(n) * sl.each - 1) * double(cfg_.block) / 2; }
    // Where one block is a burst already, two that jitter has brought together
    // say nothing: as for the goal (BL-037 review: 2.7 ms that stayed).
    double halfBurst(const Slot& sl) const noexcept { return sl.each >= 3 ? steadyBurst(sl) : rhythmic(sl, 0) ? onTop(sl, sl.burstSize) : 0; }
    // The same for the goal, which stays: what came at once in each of the last 16 or more. An uneven
    // path delivers in bursts as well, each of another size: the largest of
    // them raised the goal until the next burst found no room in AOO's queue (APR-008 review).
    double steadyBurst(const Slot& sl) const noexcept {
        if (!rhythmic(sl, 0) || (!sl.leastWas && sl.leastOf < 16)) return 0;
        return onTop(sl, sl.leastWas ? std::min(sl.leastWas, sl.least) : sl.least);
    }
    bool excessAfterBurst(const Slot& sl, float fill) const noexcept {
        const auto& O = cfg_.occupancy;
        return !adaptive_ && O.mode && O.dropExcess && sl.down && sl.settledBefore && sl.burst >= 3 && !rhythmic(sl, sl.burst) && fill >= 0.f &&
               double(fill) * sl.capacity > sl.capacity + 1.5 * double(cfg_.block);
    }
    // Mode 5. A look at the socket that found new blocks: how early the newest
    // is. The clock is read after the socket: never earlier than it was.
    void seeHeadroom(Slot& sl) noexcept {
        if (!std::exchange(sl.headNew, false) || !sl.headSet || sl.headSteps != rxClock_.steps()) return;
        const double period = double(cfg_.block) * 1e6 / rxClock_.rate();
        const double left = sl.headUs + double(sl.newest - sl.headSeq) * period * sl.each - double(clock_.now(clock_.data));
        sl.headBest = std::max(sl.headBest, left * 1e-6 * rxClock_.rate());
    }
    // After tick sl.k, `queued` frames in AOO's queue (steady: it plays).
    void nextHeadroom(Slot& sl, bool steady, double queued) noexcept {
        if (!steady || sl.newest < 0) {
            sl.headSet = false;
            sl.headN = 0;
            if (!sl.headKnown) sl.headFirst = -1e18;  // it begins anew
            sl.headTicks = 0;
            sl.headBest = -1e18;
            sl.unused = 1e18;
            sl.unusedBefore = -1;
            return;
        }
        sl.unused = std::min(sl.unused, queued);
        sl.headUs = tickDue(sl.k + 1) + queued * 1e6 / rxClock_.rate();
        sl.headSeq = sl.newest;
        sl.headSteps = rxClock_.steps();
        sl.headSet = true;
        if (double(++sl.headTicks * cfg_.block) < rate_) return;
        sl.headTicks = 0;
        sl.unusedBefore = std::exchange(sl.unused, 1e18);
        // Nothing seen in a whole second of playing: nothing is known.
        if (sl.headBest < -1e17) sl.headN = 0;
        else {
            sl.headLeast[sl.headN % sl.headLeast.size()] = sl.unusedBefore;
            sl.head[sl.headN++ % sl.head.size()] = sl.headBest;
            if (!sl.headKnown && sl.headFirst < -1e17) sl.headFirst = sl.headBest;
        }
        sl.headBest = -1e18;
        // A backlog being drained is not the goal.
        if (!sl.headKnown && draining(sl) && !(kept(sl) && sl.occDir <= 0 && sl.u <= 0)) sl.headN = 0;
        // Not from the first seconds: the clock fit and AOO's still settle, by
        // more than a millisecond. The least of the last ones: rather too
        // little than a refill without need.
        if (!sl.headKnown && double(sl.headN) >= cfg_.occupancy.headSettleSec + double(sl.head.size())) {
            sl.headGoal = *std::min_element(sl.head.begin(), sl.head.end());
            // With large callbacks the mean is high and the drain above may have left
            // next to nothing before each delivery (BL-038): the stream would break
            // before a refill began. Up to what it began with, no more.
            const double few = leastAtGoal() - double(sl.extra * cfg_.block) - *std::min_element(sl.headLeast.begin(), sl.headLeast.end());
            if (few > 0) sl.headGoal = std::max(sl.headGoal, std::min(sl.headGoal + few, sl.headFirst));
            if (kept(sl)) {  // BL-043; both counted with the `extra` of now
                const double shift = (double(sl.headExtra) - double(sl.extra)) * double(cfg_.block);
                sl.headGoal = std::max(sl.headGoal, leastKept(sl) + shift);
                sl.headWas += shift;
            }
            sl.headExtra = sl.extra;
            sl.headKnown = true;
        }
    }
    // BL-040: so many frames were cut out of the queue: what was measured before is
    // less by as much. No goal yet: measured anew.
    void lowerHeadroom(Slot& sl, double frames) noexcept {
        sl.headUs -= frames * 1e6 / rxClock_.rate();
        sl.headBest -= frames;
        for (auto& h : sl.head) h -= frames;
        sl.headFirst -= frames;
        sl.occF -= frames;
        sl.occHigh -= frames;
        sl.occHighWas -= frames;
        if (!sl.headKnown) sl.headN = 0;
    }
    // The best of the last seconds: late blocks do not count, so jitter does not either.
    static double headroom(const Slot& sl) noexcept { return *std::max_element(sl.head.begin(), sl.head.end()); }
    bool headroomNow(const Slot& sl) const noexcept { return cfg_.occupancy.mode == 5 && sl.headKnown && sl.headN >= sl.head.size(); }
    static void forgetGoal(Slot& sl) noexcept {
        sl.occRef = sl.occGoal = sl.occBefore = sl.occLower = -1;
        sl.occLend = 0;
    }
    static void forgetHeadroom(Slot& sl) noexcept {
        measureHeadroom(sl);
        sl.headWas = -1e18;
    }
    static void measureHeadroom(Slot& sl) noexcept {  // anew
        sl.headKnown = false;
        sl.headN = 0;
        sl.headFirst = -1e18;
    }
    // BL-043. The format that opens a new stream can be lost. The ticks wait for the
    // next one, up to the lead and `extra`; if it comes in time nothing is heard of
    // it, but what was waited is gone from the reserve for good: it must not become
    // the goal. (One that was interrupted begins with a full buffer, above the least.)
    void nextStream(Slot& sl) noexcept {
        if (sl.headStream == sl.streams) return;
        const bool same = sl.headEach == sl.each && sl.headCapacity == sl.capacity;
        // The best of them: a block less each time would add up.
        if (!same) sl.headWas = -1e18;
        else if (sl.headKnown) sl.headWas = std::max(sl.headWas, sl.headGoal);
        sl.headStream = sl.streams;
        sl.headEach = sl.each;
        sl.headCapacity = sl.capacity;
    }
    static bool kept(const Slot& sl) noexcept { return sl.headWas > -1e17; }
    // The least the new stream's goal can be: a block (its phase) less than before,
    // and no more than any stream begins with on a calm line (measured, blocks of 64
    // to 256 either way: AOO's buffer, one block of the sender, and up to one of
    // mine): what an uneven line needed may be needed no more.
    double leastKept(const Slot& sl) const noexcept {
        const double B = double(cfg_.block);
        return std::min(sl.headWas - B, calmStart(sl));
    }
    double calmStart(const Slot& sl) const noexcept { return sl.capacity + double(cfg_.block) * sl.each; }
    // `adapt` hands back a block for good: it is not missed later. But a goal taken
    // while the reserve lay in such blocks counted on them: that of a stream after
    // another (BL-043) does not sink below a calm start with them.
    void handedBack(Slot& sl) const noexcept {
        if (!sl.headExtra) return;
        --sl.headExtra;
        if (!kept(sl)) return;
        const double B = double(cfg_.block), least = calmStart(sl);
        sl.headWas = std::max(sl.headWas, std::min(sl.headWas + B, least + B));
        if (sl.headKnown) sl.headGoal = std::max(sl.headGoal, std::min(sl.headGoal + B, least));
    }
    // Mode 5: the least a tick should leave in the queue (frames) when the goal is
    // taken: what is missing until a refill begins, as much again for the clocks
    // before it gets going, and half a block. docs/HEADROOM_BL004.md 10.
    double leastAtGoal() const noexcept {
        const double half = double(cfg_.block) / 2;
        return half + 2 * std::max(cfg_.occupancy.lowFrames, half);
    }
    // BL-040. AOO's queue is full, the newest block has just come: how many blocks can go.
    // Only what no tick has come near for a whole second at least, and only beyond the
    // goal, once that is known: on an uneven path the queue is full now and almost
    // empty a moment later, and all of it is needed; after this device stood still
    // everything stays late by as much. Half a block and more is left to the drain.
    // -1: the stream does not play, or another mode: AOO's rule.
    int surplus(const Slot& sl, float fill) const noexcept {
        if (cfg_.occupancy.mode != 5 || sl.st != StreamState::playing || !rxClock_.valid()) return -1;
        if (sl.unusedBefore < 0) return 0;  // not known yet
        const double B = double(cfg_.block);
        double over = std::min(sl.unusedBefore, sl.unused) - B;
        if (sl.headKnown)
            over = std::min(over, (tickDue(sl.k + 1) - double(clock_.now(clock_.data))) * 1e-6 * rxClock_.rate() + double(fill) * sl.capacity - sl.headGoal);
        return int(std::clamp(over / (sl.each * B) - 0.5, 0.0, 1e6));
    }
    // Mode 5: between the ticks, too, the worker looks at the socket: before one
    // tick in every five, drawn at random, at a random phase (17 steps). The
    // ticks alone would see a block up to a period after it came; a fixed
    // rhythm would miss the blocks of callbacks with a rhythm of their own (480
    // frames repeat every 15 ticks). 0: not before this tick.
    U headroomLook(double due, U now) const noexcept {
        if (cfg_.occupancy.mode != 5) return 0;
        U h = rxK_ / 5 + 0x9E3779B97F4A7C15ull;  // splitmix64
        h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ull;
        h = (h ^ (h >> 27)) * 0x94D049BB133111EBull;
        h ^= h >> 31;
        if (rxK_ % 5 != h % 5) return 0;
        const U at = U(std::max(0.0, due - double(periodUs()) * double((h >> 16) % 17 + 1) / 18));
        return at > now ? at : 0;
    }
    // 4.5.5f occupancy control of one slot, once per RX tick (RX worker).
    void occupancy(Slot& sl, bool steady, float fill) noexcept {
        const auto& O = cfg_.occupancy;
        if (!O.mode) return;
        if (O.mode == 5) nextHeadroom(sl, steady && fill >= 0.f, double(fill) * sl.capacity);
        if (!steady || fill < 0.f) {  // not playing: the reference is retaken after the resync
            sl.occN = 0;
            sl.occRef = -1;
            sl.occDir = 0;
            if (O.mode == 3 && sl.u != 0) {
                // A dose cut short by an outage: end the correction now, and
                // let what AOO still follows of it (~20 s) pass before another.
                sl.u = 0;
                sl.stats.corrMilliPpm.store(0, std::memory_order_relaxed);
                sl.occWait = U(O.doseWaitSec * (rate_ > 0 ? rate_ : 48000.0) / double(cfg_.block));
            }
            // BL-046: it was not the drain that emptied the queue; nothing came. What was
            // queued did not bridge that, and would stay as delay for good. It would bridge
            // shorter pauses, though, and without the hold one of those locks the output
            // (D-076): there the raised goal stays.
            if (const double was = std::exchange(sl.occBefore, -1); was >= 0 && cfg_.recovery.supplyHoldMs) sl.occGoal = was;
            if (sl.occGoal <= sl.occLower) sl.occLower = -1;
            sl.occLent = sl.occLend;  // BL-047: not a quiet time
            if (goalMode() && sl.u != 0) correct(sl, 0);  // no jump in the tags; what it still drains is seen after
            return;
        }
        const double tps = (rate_ > 0 ? rate_ : 48000.0) / double(cfg_.block);
        if (O.mode == 5) nextStream(sl);
        // Mode 4: another stream of the sender, taken over without an
        // interruption: how much it needs is not known yet.
        if (goalMode() && sl.occGoal >= 0 && sl.occStreams != sl.streams) {
            sl.occN = 0;
            forgetGoal(sl);
            sl.occDir = 0;
            measureHeadroom(sl);
        }
        // BL-013 C2: after a wait several ticks run at once; what they will
        // take is no excess.
        const double occ = double(fill) * sl.capacity - (adaptive_ && rxK_ > sl.k + 1 ? double((rxK_ - sl.k - 1) * cfg_.block) : 0.0);
        sl.occF = sl.occN++ ? sl.occF + (occ - sl.occF) / std::max(1.0, O.filterSec * tps) : occ;
        if (sl.occRef < 0) {
            if (double(sl.occN) < O.settleSec * tps) return;
            // Never hold a backlog. BL-030: half of what always comes at once is none.
            const double atOnce = halfBurst(sl);
            sl.occRef = std::max(0.0, std::min(sl.occF, sl.capacity + atOnce));
            sl.stats.occRef.store(U(std::lround(sl.occRef)), std::memory_order_relaxed);
            // Mode 4: the first mean within the band is the goal, else (it
            // came with a backlog) the reference.
            if (goalMode() && (sl.occGoal < 0 || sl.occStreams != sl.streams)) {
                sl.occGoal = sl.occF > sl.occRef + (1 + O.marginBlocks) * double(cfg_.block) ? sl.occRef : sl.occF;
                sl.occLower = -1;
                sl.occLend = 0;
                if (sl.occStreams != sl.streams) measureHeadroom(sl);  // a new stream after an outage
                sl.occStreams = sl.streams;
            }
        }
        const double B = double(cfg_.block);
        double want = 0;
        if (O.fixedPpm != 0) {
            want = O.fixedPpm;
        } else if (O.mode == 2) {
            want = std::clamp(O.gainPpm * (sl.occF - sl.occRef) / B, -O.maxPpm, O.maxPpm);
        } else if (O.mode == 3) {
            const double sum = sl.u / tps;  // ppm x s of the last tick
            // Excess to drain, as the integral of the correction. What was
            // applied so far has hardly reached the queue: it counts against it.
            const auto excess = [&] { return (sl.occF - sl.occRef) / ((rate_ > 0 ? rate_ : 48000.0) * 1e-6); };
            if (sl.occDir) {
                sl.occGiven += sum;
                sl.occDose -= sum;
                if (sl.occMeasure) {
                    --sl.occMeasure;
                    sl.occDose = excess() - sl.occGiven;
                }
            }
            if (sl.occWait) --sl.occWait;
            if (sl.occDir == 0 && !sl.occWait && sl.occF > sl.occRef + (1 + O.marginBlocks) * B) {
                sl.occDir = 1;
                // Correction still slewing back from before is part of the dose.
                sl.occDose = excess();
                sl.occGiven = 0;
                sl.occMeasure = U(O.doseMeasureSec * tps);
                sl.stats.guardActs.fetch_add(1, std::memory_order_relaxed);
            }
            if (sl.occDir && sl.occDose <= sl.u * std::fabs(sl.u) / (2 * O.slewPpmPerSec)) {
                sl.occDir = 0;
                sl.occWait = U(O.doseWaitSec * tps);
            }
            want = sl.occDir * O.maxPpm;
        } else if (goalMode()) {
            if (sl.occMeasure) --sl.occMeasure;
            // The sender's callbacks may have grown since the goal was taken:
            // what always comes at once is needed on top of the buffer.
            if (const double burst = steadyBurst(sl); burst > 0) {
                sl.occGoal = std::max(sl.occGoal, sl.capacity + burst);
                sl.occStop = std::max(sl.occStop, sl.capacity + burst);
                if (sl.occLower >= 0) sl.occLower = std::max(sl.occLower, sl.capacity + burst);
            }
            // Whatever the reason, less than half a block left after a tick is
            // the end of the drain, and the goal was too low.
            if (occ >= B / 2) sl.occBefore = -1;  // it went on: the goal stands
            if (sl.occDir > 0 && occ < B / 2) {
                sl.occDir = 0;
                if (sl.occBefore < 0) sl.occBefore = sl.occGoal;
                if (adaptive_ && cfg_.recovery.supplyHoldMs && sl.occLower < 0 && sl.occF > sl.occGoal) {
                    sl.occLower = sl.occGoal;
                    if (!sl.occLend) sl.occLend = std::max<U>(1, U(O.lendSec * tps));
                    sl.occLent = sl.occLend;
                    sl.occHigh = sl.occHighWas = sl.occF;
                    sl.occHighN = 0;
                }
                sl.occGoal = std::max(sl.occGoal, sl.occF);
            }
            // BL-047: one late moment is no reason for more delay for good; that reserve is
            // for `adapt` to keep. Nothing that the goal before would not have bridged as
            // well for so long: that one again, and the drain goes on. Only with `adapt` and
            // the hold (D-076): else nobody makes up for it, or the next such moment locks.
            if (sl.occLower >= 0) {
                // From what is queued on the whole, not from the goal: what is still being
                // drained would hide that it was needed. BL-054: nor from the goal when less was
                // queued for half a minute and more, because the sender's device stood still and
                // what was queued bridged that: it would look needed for ever, and the delay grow
                // up to it again. Until then from the goal, or a late moment would hide itself
                // (lateness that takes minutes to come does), and never from above it: jitter
                // lifts the most that was queued.
                if (double(++sl.occHighN) >= lendLookSec * tps) {
                    sl.occHighWas = std::exchange(sl.occHigh, sl.occF);
                    sl.occHighN = 0;
                }
                sl.occHigh = std::max(sl.occHigh, sl.occF);
                const double whole = std::max(sl.occF, std::min(sl.occGoal, std::max(sl.occHigh, sl.occHighWas)));
                if (occ - std::max(0.0, whole - sl.occLower) < B / 2) sl.occLent = sl.occLend;
                else if (!--sl.occLent) {
                    sl.occGoal = std::exchange(sl.occLower, -1);
                    sl.occLend = std::min(2 * sl.occLend, std::max<U>(1, U(8 * O.lendSec * tps)));  // should it be needed again
                }
            }
            // The correction, slewing back from here, still drains u^2 / (2 slew).
            const double rest = sl.u * std::fabs(sl.u) / (2 * O.goalSlewPpmPerSec) * (rate_ > 0 ? rate_ : 48000.0) * 1e-6;
            const double queued = sl.occF - rest;
            // Mode 5: the headroom as well must say that there is too much.
            // BL-043: until it has a goal of its own, a new stream has the least of it.
            const bool first = !sl.headKnown && kept(sl) && sl.headN >= sl.head.size();
            const bool known = headroomNow(sl) || first;
            const double head = known ? headroom(sl) - rest : 0;
            const double goal = first ? leastKept(sl) : sl.headGoal;
            // Half a block at least beyond the goal: not on and off at it.
            if (!sl.occDir && queued > std::max(sl.occRef + (1 + O.marginBlocks) * B, sl.occGoal + B / 2) && (!known || head > goal + B / 2)) {
                sl.occDir = 1;
                sl.occStop = sl.occGoal;
                sl.headStop = goal;
                sl.occMeasure = 0;
                sl.stats.guardActs.fetch_add(1, std::memory_order_relaxed);
            }
            if (sl.occDir > 0 && !sl.occMeasure && (queued <= sl.occStop || (known && head <= sl.headStop))) sl.occDir = 0;
            // What `adaptive` has put aside for late data counts: not twice.
            const double all = head + (double(sl.extra) - double(sl.headExtra)) * B;
            if (known && !sl.occDir && all < goal - (first ? B / 8 : std::max(O.lowFrames, B / 2))) {
                sl.occDir = -1;
                sl.stats.guardActs.fetch_add(1, std::memory_order_relaxed);
            }
            if (sl.occDir < 0 && (!known || all >= goal)) sl.occDir = 0;
            want = sl.occDir < 0 ? -O.lowMaxPpm : sl.occDir * O.maxPpm;
        } else {
            // Excess: beyond the reference by more than the sawtooth band.
            // Shortage (off by default): the mean queue under lowBlocks.
            const double band = (1 + O.marginBlocks) * B;
            if (sl.occDir == 0) {
                if (sl.occF > sl.occRef + band) { sl.occDir = 1; sl.stats.guardActs.fetch_add(1, std::memory_order_relaxed); }
                else if (O.lowBlocks > 0 && sl.occF < O.lowBlocks * B) { sl.occDir = -1; sl.stats.guardActs.fetch_add(1, std::memory_order_relaxed); }
            } else if ((sl.occDir > 0 && sl.occF <= sl.occRef) ||
                       (sl.occDir < 0 && sl.occF >= std::min(sl.occRef, (O.lowBlocks + 0.5) * B))) {
                sl.occDir = 0;
            }
            want = sl.occDir * O.maxPpm;
        }
        correct(sl, want);
    }
    // Moves the correction towards `want` (ppm) by one tick of its slew.
    void correct(Slot& sl, double want) noexcept {
        const double step = (goalMode() ? cfg_.occupancy.goalSlewPpmPerSec : cfg_.occupancy.slewPpmPerSec) * double(cfg_.block) / (rate_ > 0 ? rate_ : 48000.0);
        sl.u += std::clamp(want - sl.u, -step, step);
        const auto m = std::int64_t(std::llround(sl.u * 1000.0));
        sl.stats.corrMilliPpm.store(m, std::memory_order_relaxed);
        if (std::llabs(m) > sl.stats.corrMaxMilliPpm.load(std::memory_order_relaxed))
            sl.stats.corrMaxMilliPpm.store(std::llabs(m), std::memory_order_relaxed);
        if (sl.u != 0) sl.stats.corrTicks.fetch_add(1, std::memory_order_relaxed);
    }

    // BL-012 B3, once per RX tick of one slot (RX worker): is a whole block
    // more than the AOO buffer queued at every tick of the window?
    void watchSurplus(Slot& sl, bool steady, float fill) noexcept {
        const double tps = (rate_ > 0 ? rate_ : 48000.0) / double(cfg_.block);
        sl.trimSeen += steady;
        if (!steady || fill < 0.f || double(sl.trimSeen) > cfg_.trimStartSec * tps || sl.occDir || sl.occWait || sl.u != 0 ||
            session_.delivering()) {
            sl.trimN = 0;
            return;
        }
        const double q = double(fill) * sl.capacity;
        sl.trimMin = sl.trimN++ ? std::min(sl.trimMin, q) : q;
        if (double(sl.trimN) < cfg_.trimWindowSec * tps) return;
        // 1/8 block: the resampler's fraction (measured: 767 of 768 queued).
        sl.trimDue = sl.trimMin >= sl.capacity + 0.875 * double(cfg_.block);
        sl.trimN = 0;
    }

    void resetWorkers() {
        generation_ = timeline_.read(lastPoint_) ? lastPoint_.generation : generation_ + 1;
        txClock_ = StreamClock{cfg_.clockHorizonSec};
        rxClock_ = StreamClock{cfg_.clockHorizonSec};
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            sl.axis = TagAxis{};
            sl.shaper = TagShaper{};
            sl.headSet = false;
            sl.k = sl.slackSince = sl.lookAt = 0;
        }
        txAxis_ = TagAxis{};
        txSent_ = 0;
        rxK_ = playedTo_ = skipSeen_ = 0;
        slackSince_ = 0;
        rxStarted_ = false;
    }
    bool makeSink(Slot& sl) {
        sl.sink = aoo_sink_new(cfg_.aooId);
        if (!sl.sink) return false;
        int dyn = 1;
        return aoo_sink_setup(sl.sink, int32_t(rate_), int32_t(cfg_.block), 2) &&
               aoo_sink_set_buffersize(sl.sink, cfg_.aooBufferMs) &&
               aoo_sink_set_option(sl.sink, aoo_opt_dynamic_resampling, &dyn, sizeof(dyn)) &&
               aoo_sink_set_option(sl.sink, aoo_opt_resend_limit, &resendLimit_, sizeof(resendLimit_)) &&
               (!cfg_.occupancy.mode || !(cfg_.occupancy.sinkDllHz > 0.f) ||
                aoo_sink_set_option(sl.sink, aoo_opt_timefilter_bandwidth, &cfg_.occupancy.sinkDllHz, sizeof(float)));
    }
    // Owner, workers stopped: a new source, a new sink per active slot.
    // Removed slots are freed; the workers re-apply every slot at their
    // first step (seen epochs reset).
    bool setupAoo() {
        if (cfg_.sincResampler) (void)jamroom::SincTable::get(), (void)jamroom::FoldTable::get();  // built here, not on the RX worker
        src_ = aoo_source_new(cfg_.aooId);
        if (!src_) return false;
        aoo_format_pcm f{};
        f.header.codec = AOO_CODEC_PCM;
        f.header.samplerate = int32_t(rate_);
        const int32_t channels = int32_t(cfg_.sendChannels);
        // BL-015: a block stays one datagram as long as a path takes it whole (mono up
        // to 560 frames, stereo up to 280). In two, either one lost is the block lost.
        constexpr int32_t datagram = 1200;
        f.header.nchannels = channels;
        f.header.blocksize = int32_t(cfg_.block);
        f.bitdepth = AOO_PCM_INT16;
        int dyn = 1;
        if (!(aoo_source_setup(src_, int32_t(rate_), int32_t(cfg_.block), channels) && aoo_source_set_format(src_, &f.header) &&
              aoo_source_set_option(src_, aoo_opt_dynamic_resampling, &dyn, sizeof(dyn)) && aoo_source_set_packetsize(src_, datagram)))
            return false;
        if (cfg_.repeatAuto && !askEvery(RepeatRule::pingMs)) return false;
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
            sl.copying.store(false, std::memory_order_relaxed);
        }
    }
    void initThread() noexcept {
        if (threadInit_ && threadInit_() == 1) threadInitOk_.fetch_add(1);
    }
    void txWorker() {
        initThread();
        while (!quit_.load(std::memory_order_relaxed)) {
            txStep();
            sleeper_.until(sleeper_.data, clock_.now(clock_.data) + 50, Wake::sleep);
        }
    }
    void rxWorker() {
        initThread();
        while (!quit_.load(std::memory_order_relaxed)) {
            const U next = rxStep();
            if (next == 0) continue;
            const U now = clock_.now(clock_.data);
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
            input_.capture(nullptr, 0, 0);  // or the monitor would play the last one's again
            return;
        }
        input_.capture(ins, ch, n);
        captured_.fetch_add(n, std::memory_order_release);
        stats_.captureFrames.fetch_add(n, std::memory_order_relaxed);
    }
    // ---- BL-010: interruptions (device thread, no effect on the audio)
    U outputEndsSeen() const noexcept {
        U n = 0;
        for (std::size_t i = 1; i < outputEnds; ++i) n += session_.outputEndCount(OutputEnd(i));
        return n;
    }
    void endOutage(Slot& sl, Outage::Result result, U at) noexcept {
        if (!sl.outOpen) return;
        sl.outOpen = false;
        if (sl.out.heard && outputEndsSeen() != sl.outEnds) {  // before this callback: the output went first
            result = Outage::Result::locked;
            at = session_.lastOutputEndFrame();
            sl.out.end = session_.lastOutputEnd();
        }
        sl.out.result = result;
        sl.out.frames = at - std::min(at, sl.out.from);
        sl.out.silent = std::min(sl.out.silent, sl.out.frames);  // a lock counts from its callback on
        outages_.add(sl.out);
    }
    // One slot's read of the callback [begin, end).
    void trackOutage(unsigned i, Slot& sl, const FrameQueue::Read& r, U who, U begin, U end) noexcept {
        if (!sl.outOpen && r.gapAt == FrameQueue::Read::none && !(sl.tail.has && sl.tail.gap)) return;
        const U filled = r.played ? r.gapFilled : 0;  // else: settle
        if (sl.outOpen) sl.out.filled += filled;
        const bool open = session_.delivering();  // after the previous callback
        if (sl.outOpen) {
            if (sl.out.heard && outputEndsSeen() != sl.outEnds) {
                endOutage(sl, Outage::Result::locked, end);
            } else if (!sl.out.heard && open) {  // the output opened meanwhile: heard from here on
                sl.out.heard = true;
                sl.out.from = begin;
                sl.out.silent = 0;
                sl.outEnds = outputEndsSeen();
            }
        }
        if (sl.outOpen && r.backAt != FrameQueue::Read::none && !sl.tail.gap) {
            endOutage(sl, Outage::Result::resumed, r.backAt);
            return;
        }
        sl.outTo = end;
        // New, or still out after a lock and a Recover (the same cause).
        const bool fresh = r.gapAt != FrameQueue::Read::none;
        if (sl.outOpen || !(fresh || (open && sl.tail.has && sl.tail.gap))) return;
        const Shortage why = fresh ? r.why : sl.out.why;
        sl.out = Outage{};
        sl.out.who = who;
        sl.out.slot = i;
        sl.out.why = why;
        sl.out.from = fresh ? r.gapAt : begin;
        sl.out.heard = open;
        sl.out.filled = filled;
        sl.outEnds = outputEndsSeen();
        sl.outOpen = true;
        // Over within this very callback (larger than a block).
        if (!sl.tail.gap) endOutage(sl, Outage::Result::resumed, r.backAt);
    }
    // What the last callback counted for this participant, if it was heard:
    // whether the core and the device let it through is known only afterwards.
    void settle(Slot& sl) noexcept {
        if (session_.delivering()) {
            sl.stats.framesConcealed.fetch_add(sl.duringFilled, std::memory_order_relaxed);
            sl.stats.framesSilent.fetch_add(sl.duringSilent, std::memory_order_relaxed);
            if (sl.outOpen) sl.out.filled += sl.duringGap;
            if (sl.outOpen) sl.out.silent -= std::min(sl.out.silent, heldFill_);
        }
        sl.duringFilled = sl.duringGap = sl.duringSilent = 0;
    }
    // Owner, no callback can run: the device is closed.
    void endOutages() noexcept {
        for (auto& sl : *slots_) settle(sl);
        for (auto& sl : *slots_) endOutage(sl, Outage::Result::closed, sl.outTo);
    }
    // BL-022, skipStall, device thread: where in the participants' queues this
    // callback reads. `due_` is when it should have come, as the callbacks
    // before it came (slowly corrected: any rate, any jitter).
    // A late callback opens a stall. How much of it is lost for good is the
    // least any callback is late from then on, once that has not become less for
    // `calm`: a device may catch up, by some or by all of it, at any speed.
    // Until then the old sound goes on (the oldest there is), and the RX worker
    // is not told of any move. A device whose callbacks are never regular is left alone.
    enum class Skip { none, jump, wait, cut };
    U playAtNow(U first, std::size_t n, Skip& how) noexcept {
        DeviceTimeline::Point p{};
        if (!timeline_.read(p)) return first + skip_;
        const double us = 1e6 / (p.nominal > 0 ? p.nominal : 48000.0), now = double(p.us);
        if (p.generation != skipped_.generation()) {
            skipped_.begin(p.generation, p.nominal);
            due_ = now;
        }
        const double biggest = double(biggest_.load(std::memory_order_relaxed)) * us;
        const double step = std::max(StreamClock::stepUs, 2 * biggest), calm = std::max(6000.0, 2 * biggest) - 500;
        const double late = now - due_;  // against the RX worker's axis, whatever was moved since
        const double callback = double(callbackBefore_) * us;
        const U g = std::gcd(std::max<U>(1, callbackGcd_.load(std::memory_order_relaxed)), U(cfg_.block));
        const U was = skip_, at = first + skip_;
        const auto sound = [&](U frame) {
            for (unsigned i = 0; i < cfg_.peers; ++i) {
                auto& sl = (*slots_)[i];
                if (const U c = sl.ctl.load(std::memory_order_acquire); PeerState(c & 3) == PeerState::active && sl.queue.sound(frame, c >> 2)) return true;
            }
            return false;
        };
        const bool longOne = late - lateBefore_ > double(maxStallUs);  // on any device
        if (longOne || (late - lateBefore_ >= step && swing_ < step / 4)) {
            stalled_ = true;
            least_ = mark_ = late;
            leastAt_ = now;
            if (longOne) how = Skip::cut;
        }
        double gone = 0;  // the part of `late` that stays: never to be caught up
        if (stalled_) {
            if (late < mark_ - callback / 16 - 2 * swing_) {
                mark_ = late;
                leastAt_ = now;
            }
            least_ = std::min(least_, late);
            const double ahead = double(skip_ - told_) * us - late;
            if (now - leastAt_ >= calm) {
                // Whole callbacks: they go on beginning where slackLimit() takes them to.
                const U lost = least_ > std::max(callback / 2, 2 * swing_) ? U(std::llround(least_ / us / double(g))) * g : 0;
                // Not there yet: the RX worker is late as well; look again.
                if (const U to = first + told_ + lost; lost == skip_ - told_ || sound(to) || !sound(at) || now - leastAt_ > calm + 100000) {
                    skip_ = told_ + lost;
                    gone = double(lost) * us;
                    stalled_ = false;
                }
            } else if (how != Skip::cut && ahead >= callback / 2 && skip_ >= told_ + n) {
                // It catches up with more than there still is: nothing for this
                // one, and the next reads here.
                skip_ -= n;
                how = Skip::wait;
            } else if (const U by = ahead < 0 ? U(-ahead / us) : 0; by >= cfg_.block && !sound(at) && sound(at + by)) {
                // Overwritten: from the oldest on that stays long enough to be read.
                U back = 0;
                while (back + cfg_.block <= by && back < U(FrameQueue::slots - 4) * cfg_.block && sound(at + by - back - cfg_.block)) back += cfg_.block;
                back -= std::min<U>(back, 4 * cfg_.block);
                skip_ += (by - back) / g * g;
            }
        } else {
            // A stall that was left alone: the device's line is another one from then on.
            if (std::fabs(late) < step || std::fabs(late - lateBefore_) >= callback / 2) leastAt_ = now;
            else if (now - leastAt_ >= calm) gone = late;
            swing_ = std::max(std::min(std::fabs(late - gone), step), swing_ * (1 - double(n) * us / 1e6));  // forgotten over a second
        }
        if (how == Skip::none && skip_ != was) how = Skip::jump;
        lateBefore_ = late - gone;
        callbackBefore_ = n;
        due_ += gone + (stalled_ ? 0 : std::clamp(late - gone, -step, step) * 0.002) + double(n) * us;
        if (!stalled_) {
            if (skip_ != told_) {
                stats_.stallSkips.fetch_add(1, std::memory_order_relaxed);
                stats_.stallFrames.fetch_add(skip_ - told_, std::memory_order_relaxed);
                told_ = skip_;
                skipAt_.store(skipped_.count() + 1, std::memory_order_release);
            }
            skipped_.publish(first + skip_, p.us);
        }
        return how == Skip::wait ? at : first + skip_;
    }
    static void fillThunk(void* p, Packet& packet, std::size_t n) noexcept { static_cast<P2Engine*>(p)->fill(packet, n); }
    void fill(Packet& packet, std::size_t n) noexcept {
        lastCallback_.store(n, std::memory_order_relaxed);
        if (const U g = callbackGcd_.load(std::memory_order_relaxed); !g || n % g) callbackGcd_.store(std::gcd(g, U(n)), std::memory_order_relaxed);
        if (n > biggest_.load(std::memory_order_relaxed)) biggest_.store(n, std::memory_order_relaxed);
        if (cfg_.input != InputSource::device) synth(n);
        auto skip = Skip::none;
        const U first = packet.stamp.firstFrame;
        const U pos = cfg_.recovery.skipStall ? playAtNow(first, n, skip) : first;
        bool anyReady = false, supplyOut = false;
        const bool open = session_.outputOpen();
        // What is still queued from before a stall is not for an output that was
        // stopped or locked meanwhile: silent until the stall is over.
        stoppedInStall_ = stalled_ && (stoppedInStall_ || !open);
        if (stoppedInStall_) skip = Skip::cut;
        auto shape = shape_;
        if (shape.conceal) {
            // APR-006: where nobody plays, concealment is heard only within a
            // hold's budget, also in a callback that has an original elsewhere.
            // None of that (of supplyOut's kind or not) in one without a hold.
            std::fill_n(marks_.begin(), n, std::uint8_t(0));
            for (unsigned i = 0; i < cfg_.peers; ++i) {
                auto& sl = (*slots_)[i];
                if (const U c = sl.ctl.load(std::memory_order_acquire); PeerState(c & 3) == PeerState::active && skip != Skip::cut && skip != Skip::wait) sl.queue.mark(pos, n, c >> 2, marks_.data());
            }
            U left = cfg_.recovery.supplyHoldMs ? session_.supplyLeft() : 0, trailing = 0;
            for (std::size_t f = 0; f < n; ++f) {
                const bool nobody = marks_[f] == 0;
                packet.lost += marks_[f] == FrameQueue::plays;
                trailing = nobody ? trailing + 1 : 0;
                if (nobody && !left) marks_[f] = FrameQueue::mute;
                left -= nobody && left;
            }
            shape.marks = marks_.data();
            packet.outBefore = std::uint32_t(trailing_);
            trailing_ = trailing < n ? trailing : 0;
        }
        U heldFill = 0;
        U mask = 0;  // bit i: slot i played the whole callback; 8+i: some frame unplayed; 16+i: concealed
        U present = 0, missing = 0;
        bool partial = false;
        for (unsigned i = 0; i < cfg_.peers; ++i) {
            auto& sl = (*slots_)[i];
            float* plane = packet.planes[i].data();
            const U c = sl.ctl.load(std::memory_order_acquire);
            packet.ready[i] = packet.stereo[i] = false;
            packet.who[i] = 0;
            settle(sl);
            if (!open) sl.tail.forget();  // APR-006: nothing played before a Stop, lock or fault is used after it
            if (PeerState(c & 3) != PeerState::active) {
                sl.tail.forget();
                endOutage(sl, Outage::Result::left, first);
                std::fill(plane, plane + n, 0.f);
                sl.queue.skip(pos + n);
                continue;
            }
            const U who = sl.who.load(std::memory_order_relaxed);
            if (sl.tail.epoch != (c >> 2)) {  // 4.5.5e: a new participant starts with a fresh tail
                endOutage(sl, Outage::Result::left, first);
                sl.tail = FrameQueue::Tail{};
                sl.tail.epoch = c >> 2;
                sl.unplayed = 0;
            }
            const bool sounded = sl.tail.has && !sl.tail.gap;
            FrameQueue::Read r{};
            if (skip == Skip::cut || skip == Skip::wait) {  // cut: too long for sound to go on without a Recover
                sl.tail.forget();
                sl.tail.gap = sl.tail.missing = true;
                std::fill(plane, plane + n, 0.f);
                sl.queue.skip(skip == Skip::wait ? pos : pos + n);
                r.missing = n;
                r.silent = sl.tail.has ? n : 0;
            } else {
                if (skip == Skip::jump) FrameQueue::jump(sl.tail, shape);
                r = sl.queue.read(pos, n, plane, c >> 2, &sl.tail, shape, packet.right[i].data());
                // The log is in device frames, like all else that is told of the output.
                if (r.gapAt != FrameQueue::Read::none) r.gapAt = r.gapAt - pos + first;
                if (r.backAt != FrameQueue::Read::none) r.backAt = r.backAt - pos + first;
            }
            if (skip != Skip::none && sounded && !r.played && r.gapAt == FrameQueue::Read::none) {
                r.gapAt = first;
                r.why = Shortage::notWritten;
            }
            if (!open) sl.tail.forget();  // nor what is not (fully) heard now
            // The slot changed while it was read (removed and reused within
            // one callback): play nothing from it this callback.
            if (sl.ctl.load(std::memory_order_acquire) != c) {
                std::fill(plane, plane + n, 0.f);
                continue;
            }
            trackOutage(i, sl, r, who, first, first + n);
            packet.ready[i] = r.played > 0;  // stream PCM only (held, missing and concealed frames are not)
            // Concealment alone: the core mixes it beside a ready participant
            // or into a held output (APR-006), and else drops it.
            packet.fill[i] = packet.ready[i] ? 0 : r.concealed;
            packet.stereo[i] = r.stereo;
            packet.who[i] = who;  // a new participant gets a fresh core source (VirtualDevice::renew)
            anyReady |= packet.ready[i];
            const U was = sl.heard.load(std::memory_order_relaxed);
            sl.heard.store((c >> 2) << 2 | (packet.ready[i] ? 3 : (was >> 2) == (c >> 2) ? was & 2 : 0), std::memory_order_relaxed);
            // APR-002: out for no longer than a hold may last. A stream that
            // ended long ago does not make another one's absence a brief outage.
            sl.unplayed = packet.ready[i] ? 0 : sl.unplayed + n;
            supplyOut |= skip != Skip::cut && !packet.ready[i] && sl.tail.has && double(sl.unplayed) <= double(cfg_.recovery.supplyHoldMs) * rate_ / 1000;
            if (packet.ready[i]) mask |= (r.played == n ? 1u : 0u) << i;
            if (r.played < n) mask |= 1u << (8 + i);
            if (r.concealed) mask |= 1u << (16 + i);
            present += r.present;
            missing += r.missing;
            partial |= r.present && r.missing;
            sl.stats.callbacks.fetch_add(1, std::memory_order_relaxed);
            sl.stats.notReady.fetch_add(!packet.ready[i], std::memory_order_relaxed);
            sl.stats.framesPresent.fetch_add(r.present, std::memory_order_relaxed);
            sl.stats.framesMissing.fetch_add(r.missing, std::memory_order_relaxed);
            sl.stats.framesPlayed.fetch_add(r.played - r.zeroed, std::memory_order_relaxed);
            sl.stats.framesZeroed.fetch_add(r.zeroed, std::memory_order_relaxed);
            sl.stats.framesHeld.fetch_add(r.held, std::memory_order_relaxed);
            sl.duringFilled = r.concealed;
            sl.duringSilent = r.silent;
            sl.duringGap = r.played ? 0 : r.gapFilled;  // else: trackOutage
            if (!packet.ready[i]) heldFill = std::max<U>(heldFill, r.concealed);
            sl.stats.ramps.fetch_add(r.ramps, std::memory_order_relaxed);
        }
        if (!anyReady)
            for (unsigned i = 0; i < cfg_.peers; ++i) (*slots_)[i].out.silent += (*slots_)[i].outOpen ? n : 0;
        heldFill_ = anyReady ? 0 : heldFill;
        for (std::size_t f = 0; shape.conceal && f < n; ++f) packet.out += marks_[f] == FrameQueue::filled;  // nobody plays there
        // APR-002: a participant that has played and is still in its slot is
        // out; a removed or never heard one is not a brief outage.
        packet.supplyOut = !anyReady && supplyOut;
        if (trace_) trace_->log[trace::pushed].add(trace::nowNs(), packet.stamp.firstFrame, mask);  // 4.5.5e diagnostics: per-slot play mask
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
        float buf[maxFrames], right[maxFrames];
        const bool two = input_.channels() == 2;
        for (std::size_t i = 0; i < n; ++i) {
            const U f = synthFrame_ + i;
            float v = 0.f;
            if (cfg_.input == InputSource::ident) v = trace::ident(cfg_.seed, f, cfg_.amp);
            else if (cfg_.input == InputSource::tone)
                v = float(cfg_.amp * std::sin(2 * 3.14159265358979323846 * cfg_.hz * double(f % 48000) / 48000.0));
            buf[i] = v;
            if (two) right[i] = cfg_.input == InputSource::ident ? trace::ident(cfg_.seed + P2Config::rightSeed, f, cfg_.amp) : v;
        }
        synthFrame_ += n;
        const float* ins[]{buf, right};
        capture(ins, two ? 2 : 1, n);
    }
    // The AOO buffer in blocks of a device at `rate` (BL-035: it was counted as if
    // that were always 48 kHz). Workers stopped.
    void sizeBuffer(double rate) noexcept {
        const U B = cfg_.block, frames = U(double(std::max(0, cfg_.aooBufferMs)) * (rate > 0 ? rate : 48000.0) / 1000);
        aooCapacity_ = std::max<U>(1, (frames + B - 1) / B) * B;
        resendLimit_ = toDeadline_ ? 5 : cfg_.aooResendLimit >= 0 ? cfg_.aooResendLimit : frames < 3 * B ? 0 : 5;
        resyncNeed_ = cfg_.recovery.resyncBlocks ? cfg_.recovery.resyncBlocks : unsigned((frames + B - 1) / B) + 2;  // auto: blocks in the AOO sink buffer + 2
        for (auto& sl : *slots_) sl.capacity = double(aooCapacity_.load(std::memory_order_relaxed));
    }
    // APR-010, owner, between the device's answer and its start: the lead for
    // it. False: none is enough. Callbacks are taken to have the size of the
    // buffer, as those of a sound card; what the same device (name, rate, buffer)
    // did when it was open last is known better. Where the buffer is only an upper
    // bound (a DAW), one too long for any lead is judged by what comes.
    static bool acceptThunk(void* p, const Negotiated& n) { return static_cast<P2Engine*>(p)->accept(n); }
    bool accept(const Negotiated& n) {
        // How the device open last was called, that time only: one odd callback
        // is forgotten after a session without. Another device: all of it.
        if (const U largest = biggest_.load(std::memory_order_relaxed)) seen_.largest = largest, seen_.step = callbackGcd_.load(std::memory_order_relaxed);
        biggest_.store(0, std::memory_order_relaxed);
        callbackGcd_.store(0, std::memory_order_relaxed);
        const U buffer = U(n.buffer);
        lead_.callback = buffer;
        const bool known = seen_.largest && seen_.buffer == n.buffer && seen_.rate == n.rate && seen_.output == request_.output;
        if (cfg_.autoLead) {
            const unsigned plain = leadHere(buffer, buffer, n.rate);
            unsigned need = known ? leadHere(seen_.largest, seen_.step, n.rate) : plain;
            if (!need && !plain && !n.bufferIsMost) {
                lead_.used = 0;
                lead_.why = LeadInfo::Why::tooLong;
                return false;  // what is known of the last device stays
            }
            // Perhaps not as bad as announced, or as last time: opened, and its
            // callbacks decide whether there can be a Recover (submitRecover).
            if (!need) need = std::max(plain, 1u);
            if (need > cfg_.lead) {
                lead_.used = need;
                lead_.why = known && need != plain ? LeadInfo::Why::varying : LeadInfo::Why::callback;
                lead_.addedMs = double((need - cfg_.lead) * cfg_.block) * 1000 / n.rate;
            }
        }
        if (!known) seen_ = {request_.output, n.buffer, n.rate, 0, 0};
        return true;
    }
    // leadFor() for this engine. A lead set by the app that is enough stays so,
    // also a longer one: the frame queue has the room with `adaptive`.
    unsigned leadHere(U largest, U step, double rate) const noexcept {
        const double asked = leadAsked(cfg_.block, largest, step, rate, cfg_.rxPhase);
        const std::size_t room = adaptive_ ? FrameQueue::slots - 2 : FrameQueue::normal;
        if (cfg_.lead < room && asked <= double(cfg_.lead)) return unsigned(asked);
        return leadFor(cfg_.block, largest, step, rate, cfg_.rxPhase);
    }
    static void resetThunk(void* p) noexcept { static_cast<P2Engine*>(p)->resetDevice(); }
    void resetDevice() noexcept {  // DeviceSession::open, callbacks quiescent
        rate_ = session_.negotiated().rate;  // before the first callback, which reads both
        sizeBuffer(rate_);
        if (shape_.conceal) shape_.conceal = std::clamp(unsigned(rate_ / 100), 1u, cfg_.recovery.concealFrames);  // APR-006: 10 ms at any rate
        endOutages();
        for (auto& sl : *slots_) {
            sl.queue.reset(cfg_.block, adaptive_ ? FrameQueue::slots : FrameQueue::normal + (lead_.used - cfg_.lead), cfg_.recovery.skipStall);
            sl.tail = FrameQueue::Tail{};
            sl.heard.store(0, std::memory_order_relaxed);
            sl.unplayed = 0;
            sl.duringFilled = sl.duringGap = sl.duringSilent = 0;
        }
        trailing_ = heldFill_ = 0;
        skip_ = told_ = callbackBefore_ = 0;
        lateBefore_ = 0;
        stalled_ = stoppedInStall_ = false;
        swing_ = 0;
        skipAt_.store(0, std::memory_order_relaxed);
        input_.reset();
        captured_.store(0, std::memory_order_release);
        callbackGcd_.store(0, std::memory_order_relaxed);
        biggest_.store(0, std::memory_order_relaxed);
        lastCallback_.store(cfg_.block, std::memory_order_relaxed);
        synthFrame_ = 0;
    }

    P2Config cfg_;
    MonotonicClock clock_;
    Sleeper sleeper_;
    InputPath input_;
    DeviceTimeline timeline_;
    DeviceTimeline skipped_;  // BL-022, skipStall: see axis()
    DeviceSession session_;
    // BL-057, owner thread. enableSend() is refused until a later Recover was applied.
    void lockSend() noexcept {
        stopped_ = true;
        stoppedAt_ = session_.revision();  // every Recover asked for until now has this one at most
    }
    // An owner that is gone (revoked past revoke(), or no heartbeat() for a
    // second) is as a Stop. Looked for wherever the host comes back, also when
    // the first thing it does is to close or open the device again.
    void noteOwner() noexcept {
        if (stopped_ || session_.state() != DeviceState::open || session_.owned()) return;
        if (input_.enabled() && session_.fault() == DeviceFault::none) input_.disable(SendOff::controlLost);  // else the fault is what is told
        lockSend();
    }
    bool stopped_{};  // a Stop, revoke() or a lost owner, and no Recover applied since
    U stoppedAt_{};   // the output's revision just before it
    // Participant slots: allocated once with the engine (never on the device
    // thread), stable addresses for AOO endpoints.
    std::unique_ptr<std::array<Slot, maxPeers>> slots_;
    DeviceRequest request_{};
    Port tx_, rx_;
    NetPriority priority_;  // after the ports: gone before they are closed
    bool ports_{}, open_{};
    aoo_source* src_{};
    U nextWho_{};
    double rate_{48000};
    trace::Trace* trace_{};
    StreamLog* streamLog_{};
    P2Stats stats_;
    // device thread
    std::atomic<U> captured_{0}, lastCallback_{256};
    std::atomic<U> callbackGcd_{0};  // BL-001: common divisor of the callback sizes since open
    // BL-022: the largest one since open. Not stats_.maxCallback, which is never
    // reset: the deadlines would stay those of a larger buffer used before.
    std::atomic<U> biggest_{0};
    LeadInfo lead_{};  // owner, written while nothing runs
    struct { std::string output; int buffer{}; double rate{}; U step{}, largest{}; } seen_{};  // APR-010: the device open last
    U synthFrame_{};
    // APR-006: frames at the end of the last callback in which nobody played,
    // after somebody did; frames of it that were concealment alone (a hold).
    U trailing_{}, heldFill_{};
    std::array<std::uint8_t, maxFrames> marks_{};
    // BL-022, skipStall: frames skipped since open; how late the last callback was.
    static constexpr U maxStallUs = 500000;  // the longest supply hold
    U skip_{}, callbackBefore_{};
    U told_{};  // skip_ as the RX worker knows it
    double due_{}, lateBefore_{}, swing_{};  // swing_: how late or early callbacks are without a stall
    double least_{}, mark_{}, leastAt_{};  // mark_: at leastAt_
    bool stalled_{}, stoppedInStall_{};  // see playAtNow, fill
    std::atomic<U> skipAt_{0};  // skipped_.count() of the last change of skip_
    // owner / workers (workers own their part while running)
    std::thread txThread_, rxThread_;
    std::atomic<bool> quit_{false};
    bool running_{};
    int (*threadInit_)(){};
    std::atomic<unsigned> threadInitOk_{0};
    U generation_{};
    DeviceTimeline::Point lastPoint_{};
    StreamClock txClock_, rxClock_;  // TX and RX worker, one each
    TagAxis txAxis_;
    U txSent_{}, rxK_{};
    U skipSeen_{};    // RX worker: skipAt_ when last seen
    U playedTo_{};    // RX worker: ticks before this are counted in rxPlaying
    U readUs_{};  // the ports are open since
    U lookUs_{}, lastLookUs_{};  // BL-013 C1 RX worker: this look at the socket, the one before
    U slackSince_{};  // BL-001 RX worker: tick rxK_ has waited for data since (0: not)
    bool rxStarted_{};
    FrameQueue::Shape shape_{};
    std::atomic<unsigned> resyncNeed_{1};  // this and aooCapacity_: set at every open, read by any thread
    int32_t resendLimit_{};
    U kept_{};  // BL-057, TX worker: the permission of the sound AOO keeps to send again, 0: none
    U copyBlock_{}, copyToken_{}, copyAt_{};  // BL-050, TX worker: what is being sent
    bool copying_{};
    U refusedAt_{};                           // BL-051: since when nothing sent may be heard (0: it may)
    std::int64_t tagAhead_{};                 // of the last block: its tag minus its device time (us)
    int32_t askedMs_{};                       // the time between pings now
    bool toDeadline_{};  // BL-029: aooResendLimit -2
    bool adaptive_{};    // BL-013 C2
    int askAfter_{};     // C4: JamroomResend::after
    std::atomic<int> policy_{};  // C4: as asked for; policyIn_, budget_: in use (RX worker)
    int policyIn_{-1};
    P2Config::Adaptive::Budget budget_{};
    std::atomic<U> aooCapacity_{};  // 4.5.5f: AOO sink audio queue (samples): whole blocks of its buffer
    OutageLog outages_;  // BL-010
    // 4.5.5e research fault injection (RX worker after start)
    RxFault fault_{};
    std::vector<Held> held_;
    U heldSeq_{};
    std::size_t heldUsed_{};
};

}  // namespace jamroom::audio::p2
