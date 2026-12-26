// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.5j CP3: the PCM bridge between the JamRoom Bridge VST3 plugin
// (inside the DAW process; the DAW owns the audio device) and the JamRoom
// body (its own process; it owns the P2 engine and the network). One shared
// memory region with fixed layout and preallocated rings:
//
//   up   (plugin -> body): one record per DAW process() call: the DAW frame
//        position, the frame count (1..maxBlock) and two planes of PCM.
//   down (body -> plugin): a sample ring addressed by DAW frame position; the
//        body writes the output for record position p at p + L (L = the DAW's
//        maximum block), so the plugin can read its next call's frames
//        without waiting. Bridge cost: exactly L frames on the return path.
//
// Every record and the down ring carry the plugin's session epoch (one per
// activation); the plugin plays down PCM only of its own epoch and only for
// the position it is at, so stale PCM (an earlier activation, an earlier
// body, a late write) is never played. Both sides publish heartbeats; one
// plugin instance owns the bridge at a time (claim token).
//
// Real-time side (BridgeClient::process, the DAW audio thread): no
// allocation, lock, wait, file/console output or socket, and no system call
// unless the body asks for a wake signal (4.5.5j.1 research, event wake): then
// one non-blocking kernel signal per record (Linux FUTEX_WAKE, Windows
// SetEvent), only while the body is waiting. The body side runs on its own
// (non-DAW) thread (HostBackend).
//
// Trust: the region is shared by processes of the same user. Both sides
// treat what they read as untrusted: frame counts are clamped, non-finite
// samples become 0, and the plugin limits remote PCM to the engine's output
// ceiling (0.5) whatever the body wrote.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#include <ctime>
#endif
#endif

namespace jamroom::bridge {

using U = std::uint64_t;

inline constexpr std::uint32_t kMagic = 0x4A524231;  // "JRB1"
inline constexpr std::uint32_t kVersion = 2;  // 2: 4.5.5j.1 wake signal fields
inline constexpr int kChannels = 2;                  // the bridge is stereo end to end
inline constexpr std::uint32_t kMaxBlock = 1024;     // = the engine's maxFrames
inline constexpr std::uint32_t kUpSlots = 32;
inline constexpr std::uint32_t kDownFrames = 8192;   // power of two, >= 2 * kMaxBlock
inline constexpr float kCeiling = 0.5f;              // the engine's output ceiling
inline constexpr U kPosBits = 40;                    // down end: epoch (24 bits) | position (40 bits)
inline constexpr U kPosMask = (U(1) << kPosBits) - 1;

inline U packEnd(U epoch, U pos) noexcept { return ((epoch & 0xFFFFFF) << kPosBits) | (pos & kPosMask); }
inline U endEpoch(U v) noexcept { return v >> kPosBits; }
inline U endPos(U v) noexcept { return v & kPosMask; }

inline U nowUs() noexcept {
    using namespace std::chrono;
    return U(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

// BL-022: the time both sides of a bridge go by. Tests of the whole engine run
// on virtual time; everything else leaves it empty: nowUs().
struct BridgeClock {
    void* data{};
    U (*now)(void*) noexcept {};
    U operator()() const noexcept { return now ? now(data) : nowUs(); }
};

// Record flags (plugin -> body).
enum : std::uint32_t {
    fMonoIn = 1u << 0,      // the DAW input was mono (both planes carry it)
    fSendOff = 1u << 1,     // send disabled or plugin bypassed: zeros, keeps the timing
    fUnderrun = 1u << 2,    // the plugin found no down PCM for its previous call
};

// Plugin mode bits.
enum : std::uint32_t { mRealtime = 1u << 0, mOffline = 1u << 1 };

// Body (host) states.
enum : std::uint32_t { hNone = 0, hOpen = 1, hRunning = 2 };

struct UpRecord {
    U epoch;
    U pos;
    U tUs;               // the plugin's callback entry (steady clock: one machine)
    std::uint32_t n;
    std::uint32_t flags;
    float pcm[kChannels][kMaxBlock];
};

struct alignas(64) Region {
    std::atomic<std::uint32_t> init;  // 0 new, 1 initializing, 2 ready
    std::uint32_t magic, version, bytes;
    // plugin side (written by the owning plugin instance)
    alignas(64) std::atomic<U> pluginEpoch;
    std::atomic<U> pluginBeatUs;
    std::atomic<U> pluginClaim;       // owner token, 0 free
    std::atomic<std::uint32_t> pluginRate, pluginMaxBlock, pluginMode, pluginInputs;
    std::atomic<U> pluginPos;         // next position the plugin reads (its epoch's axis)
    std::atomic<U> upOverflow, downUnderrun, downCopied, callbacks, zeroCalls, busyInstances;
    std::atomic<U> recoverRequests, stopRequests;  // user actions in the plugin UI (counters)
    // 4.5.5j.1 wake signal: bumped after every record (a futex word on Linux);
    // signals sent while the body waited, and their cost on the DAW thread.
    std::atomic<std::uint32_t> upSignal;
    std::atomic<U> wakeSignals, wakeSignalNsSum, wakeSignalNsMax;
    // body side
    alignas(64) std::atomic<U> hostEpoch;
    std::atomic<U> hostBeatUs;
    std::atomic<std::uint32_t> hostState, hostRate, hostLatency, hostServing;  // hostServing: low 32 bits of the served plugin epoch
    std::atomic<std::uint32_t> hostRefusal, hostRefusedRate;  // why the body did not open (HostBackend Refusal), for the plugin UI
    std::atomic<std::uint32_t> hostOutputOn;  // the body's output gate (1 after an applied Recover), for the plugin UI only
    std::atomic<U> hostFirstPos, hostRecords, hostStale, hostGaps;
    std::atomic<std::uint32_t> hostWaiting;  // 4.5.5j.1: 1 while the body waits for a wake signal
    // up ring (SPSC: plugin writes upWrite, body writes upRead)
    alignas(64) std::atomic<U> upWrite;
    alignas(64) std::atomic<U> upRead;
    UpRecord up[kUpSlots];
    // down ring (SPSC by position)
    alignas(64) std::atomic<U> downEnd;  // packEnd(epoch, end position written)
    float down[kChannels][kDownFrames];
};

static_assert(std::atomic<U>::is_always_lock_free, "64-bit atomics must be lock-free (shared between processes)");
static_assert(std::atomic<std::uint32_t>::is_always_lock_free, "32-bit atomics must be lock-free");
static_assert((kDownFrames & (kDownFrames - 1)) == 0 && kDownFrames >= 4 * kMaxBlock, "down ring size");

inline void initRegion(Region& r) noexcept {
    // Called once by the side that won init 0 -> 1, on zeroed memory.
    r.magic = kMagic;
    r.version = kVersion;
    r.bytes = std::uint32_t(sizeof(Region));
    r.init.store(2, std::memory_order_release);
}

// ---------------------------------------------------------------- mapping

// Owner thread only (never the audio thread): open or create the named
// region. Both sides may start first. A region with another layout is not used.
class SharedRegion {
public:
    SharedRegion() = default;
    SharedRegion(const SharedRegion&) = delete;
    SharedRegion& operator=(const SharedRegion&) = delete;
    ~SharedRegion() { close(); }

    // name: "jamroom-bridge-v1" by default; tests add a unique suffix.
    // create=false: only an existing region (a check that leaves nothing behind).
    bool open(const std::string& name, bool create = true) {
        close();
        name_ = name;
        bool created = false;
#ifdef _WIN32
        const std::string full = "Local\\" + name;
        if (create) {
            map_ = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(sizeof(Region)), full.c_str());
            if (!map_) return false;
            created = GetLastError() != ERROR_ALREADY_EXISTS;
        } else {
            map_ = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, full.c_str());
            if (!map_) return false;
        }
        void* p = MapViewOfFile(map_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Region));
        if (!p) { close(); return false; }
        // 4.5.5j.1 wake signal (auto-reset; either side may create it).
        wake_ = CreateEventA(nullptr, FALSE, FALSE, (full + "-up").c_str());
#else
        const std::string full = "/" + name;
        int fd = create ? shm_open(full.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600) : -1;
        if (fd >= 0) created = true;
        else fd = shm_open(full.c_str(), O_RDWR, 0600);
        if (fd < 0) return false;
        if (created && ftruncate(fd, off_t(sizeof(Region))) != 0) { ::close(fd); shm_unlink(full.c_str()); return false; }
        struct stat st {};
        if (fstat(fd, &st) != 0) { ::close(fd); return false; }
        if (!created && std::size_t(st.st_size) < sizeof(Region)) {
            // The creator has not sized it yet: wait briefly (owner thread).
            for (int i = 0; i < 200 && std::size_t(st.st_size) < sizeof(Region); ++i) {
                usleep(1000);
                if (fstat(fd, &st) != 0) break;
            }
            if (std::size_t(st.st_size) < sizeof(Region)) { ::close(fd); return false; }
        }
        void* p = mmap(nullptr, sizeof(Region), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (p == MAP_FAILED) return false;
#endif
        region_ = static_cast<Region*>(p);
        created_ = created;
        std::uint32_t zero = 0;
        if (region_->init.compare_exchange_strong(zero, 1)) initRegion(*region_);
        for (int i = 0; i < 2000 && region_->init.load(std::memory_order_acquire) != 2; ++i) sleepMs(1);
        if (region_->init.load(std::memory_order_acquire) != 2 || region_->magic != kMagic || region_->version != kVersion ||
            region_->bytes != sizeof(Region)) {
            close();
            return false;
        }
        return true;
    }

    void close() noexcept {
#ifdef _WIN32
        if (region_) UnmapViewOfFile(region_);
        if (map_) CloseHandle(map_);
        if (wake_) CloseHandle(wake_);
        map_ = nullptr;
        wake_ = nullptr;
#else
        if (region_) munmap(region_, sizeof(Region));
#endif
        region_ = nullptr;
    }

    // POSIX: remove the name (tests; a running peer keeps its mapping). No-op on Windows.
    static void unlink(const std::string& name) noexcept {
#ifndef _WIN32
        shm_unlink(("/" + name).c_str());
#else
        (void)name;
#endif
    }

    Region* get() const noexcept { return region_; }
    bool created() const noexcept { return created_; }
    // 4.5.5j.1: the wake signal object (Windows event handle; null on POSIX,
    // where the futex word in the region is the signal).
    void* wakeHandle() const noexcept {
#ifdef _WIN32
        return wake_;
#else
        return nullptr;
#endif
    }

private:
    static void sleepMs(int ms) {
#ifdef _WIN32
        Sleep(DWORD(ms));
#else
        usleep(useconds_t(ms) * 1000);
#endif
    }
    Region* region_{};
    bool created_{};
    std::string name_;
#ifdef _WIN32
    HANDLE map_{};
    HANDLE wake_{};
#endif
};

// 4.5.5j.1 wake signal. signalBody: the DAW thread, non-blocking. waitSignal:
// the body thread, until `seen` != upSignal or the timeout.
inline bool wakeSupported(void* handle) noexcept {
#ifdef _WIN32
    return handle != nullptr;
#elif defined(__linux__)
    (void)handle;
    return true;
#else
    (void)handle;
    return false;
#endif
}
inline void signalBody(Region& r, void* handle) noexcept {
#ifdef _WIN32
    (void)r;
    if (handle) SetEvent(HANDLE(handle));
#elif defined(__linux__)
    (void)handle;
    syscall(SYS_futex, reinterpret_cast<std::uint32_t*>(&r.upSignal), FUTEX_WAKE, 1, nullptr, nullptr, 0);
#else
    (void)r;
    (void)handle;
#endif
}
inline void waitSignal(Region& r, void* handle, std::uint32_t seen, U timeoutUs) noexcept {
#ifdef _WIN32
    (void)r;
    (void)seen;
    if (handle) WaitForSingleObject(HANDLE(handle), DWORD((timeoutUs + 999) / 1000));
#elif defined(__linux__)
    (void)handle;
    timespec ts{time_t(timeoutUs / 1000000), long(timeoutUs % 1000000) * 1000};
    syscall(SYS_futex, reinterpret_cast<std::uint32_t*>(&r.upSignal), FUTEX_WAIT, seen, &ts, nullptr, 0);
#else
    (void)r;
    (void)handle;
    (void)seen;
    (void)timeoutUs;
#endif
}

inline const char* defaultName() noexcept { return "jamroom-bridge-v1"; }

// Owner side of the body (non-RT): is a plugin instance attached and alive?
// Used to refuse an ASIO Direct open while a DAW owns the device through the bridge.
// A heartbeat is fresh if it is newer than `staleUs`. A beat slightly ahead
// of `now` (the other side stored a newer time after `now` was read) is fresh.
inline bool fresh(U beat, U now, U staleUs) noexcept { return beat && (now <= beat || now - beat < staleUs); }

inline bool pluginAlive(const Region& r, U now, U staleUs = 500000) noexcept {
    const U beat = r.pluginBeatUs.load(std::memory_order_acquire);
    return r.pluginClaim.load() != 0 && (r.pluginMode.load() & mRealtime) && fresh(beat, now, staleUs);
}

// Owner thread of a Standalone (ASIO Direct) body: is a JamRoom Bridge plugin
// active in a DAW on this machine (user session)? Then the DAW owns the audio
// device and Standalone must not open one.
inline bool bridgePluginActive(const char* name = nullptr) {
    SharedRegion m;
    if (!m.open(name ? name : defaultName(), false)) return false;
    return pluginAlive(*m.get(), nowUs());
}

inline bool hostAlive(const Region& r, U now, U staleUs = 250000) noexcept {
    const U beat = r.hostBeatUs.load(std::memory_order_acquire);
    return r.hostState.load(std::memory_order_acquire) == hRunning && fresh(beat, now, staleUs);
}

// ---------------------------------------------------------------- plugin side

// One per plugin instance. activate()/deactivate() on the DAW's
// non-real-time thread (prepareToPlay / releaseResources); process() on the
// audio thread. User actions (send/receive/monitor, Recover, Stop) from the
// message thread through atomics.
class BridgeClient {
public:
    struct Status {
        bool owner{}, hostAlive{}, serving{}, offline{}, localStop{};
        std::uint32_t hostRefusal{}, hostRefusedRate{}, latencyFrames{};
        bool outputOn{};
        U epoch{}, underruns{}, overflows{}, copied{};
    };

    explicit BridgeClient(Region* region, U token) noexcept : r_(region), token_(token ? token : 1) {}
    ~BridgeClient() { deactivate(); }

    // Non-RT. Claims the bridge if free or if the owner's heartbeat is stale;
    // otherwise this instance stays a pass-through (busy). A new epoch on every
    // activation (sample rate or block size change, resume after release).
    bool activate(double rate, int maxBlock, int inputs, bool realtime) noexcept {
        if (!r_) return false;
        rate_ = std::uint32_t(rate > 0 && rate < 1e6 ? rate : 0);
        maxBlock_ = std::uint32_t(std::clamp(maxBlock, 1, int(kMaxBlock)));
        oversize_ = maxBlock > int(kMaxBlock);
        const U now = clock_();
        U cur = r_->pluginClaim.load();
        // BL-022: the heartbeat before the claim. Another instance that finds
        // this claim then finds it alive, and does not take it over at once.
        // Another claim every time: of two that replace the same one, one does.
        if ((owner_ && cur == claim_) || cur == 0 || !fresh(r_->pluginBeatUs.load(), now, 500000)) {
            r_->pluginBeatUs.store(now, std::memory_order_release);
            const U next = nextClaim();
            owner_ = r_->pluginClaim.compare_exchange_strong(cur, next);
            if (owner_) claim_ = next;
        } else {
            owner_ = false;
        }
        if (!owner_) { r_->busyInstances.fetch_add(1); return false; }
        r_->pluginRate.store(rate_);
        r_->pluginMaxBlock.store(maxBlock_);
        r_->pluginInputs.store(std::uint32_t(std::clamp(inputs, 1, 2)));
        r_->pluginPos.store(0);
        pos_ = 0;
        underrunRun_ = 0;
        prevUnderrun_ = false;
        offline_.store(!realtime);
        r_->pluginMode.store(realtime ? mRealtime : mOffline);
        epoch_ = r_->pluginEpoch.fetch_add(1) + 1;  // published last: the body reopens on this
        r_->pluginBeatUs.store(now, std::memory_order_release);
        return true;
    }

    void setRealtime(bool realtime) noexcept {
        offline_.store(!realtime);
        if (owns()) r_->pluginMode.store(realtime ? mRealtime : mOffline);
    }

    // Non-RT: give the bridge up (the body sees the claim go and faults).
    void deactivate() noexcept {
        if (!r_ || !owner_) return;
        // The claim alone (BL-022): the mode may be another instance's by now.
        U mine = claim_;
        r_->pluginClaim.compare_exchange_strong(mine, 0);
        owner_ = false;
    }

    // Message thread.
    void setSend(bool on) noexcept { send_.store(on, std::memory_order_relaxed); }
    void setReceive(bool on) noexcept { receive_.store(on, std::memory_order_relaxed); }
    void setMonitorInput(bool on) noexcept { monitor_.store(on, std::memory_order_relaxed); }
    void setBypassed(bool on) noexcept { bypass_.store(on, std::memory_order_relaxed); }
    // Safety stop: the plugin mutes remote PCM at once (locally) and asks the
    // body to stop its output. Only an explicit Recover lifts the local mute,
    // and the body's own output stays locked until the body applies Recover.
    void requestStop() noexcept {
        localStop_.store(true);
        if (r_ && owner_) r_->stopRequests.fetch_add(1);
    }
    void requestRecover() noexcept {
        localStop_.store(false);
        if (owns()) r_->recoverRequests.fetch_add(1);
    }

    Status status() const noexcept {
        Status s{};
        s.owner = owns();
        s.offline = offline_.load();
        s.localStop = localStop_.load();
        s.epoch = epoch_;
        if (r_) {
            const U now = clock_();
            s.hostAlive = hostAlive(*r_, now);
            s.serving = s.hostAlive && r_->hostServing.load() == std::uint32_t(epoch_);
            s.underruns = r_->downUnderrun.load();
            s.overflows = r_->upOverflow.load();
            s.copied = r_->downCopied.load();
            s.hostRefusal = r_->hostRefusal.load();
            s.hostRefusedRate = r_->hostRefusedRate.load();
            s.latencyFrames = r_->hostLatency.load();
            s.outputOn = s.serving && r_->hostOutputOn.load() != 0;
        }
        return s;
    }
    // Non-RT, before activate: the wake signal object (SharedRegion::wakeHandle).
    void setWakeHandle(void* h) noexcept { wake_ = h; }
    void setClock(BridgeClock c) noexcept { clock_ = c; }  // tests, before activate
    U epoch() const noexcept { return epoch_; }
    U position() const noexcept { return pos_; }
    bool owner() const noexcept { return owner_; }

    // Audio thread. ins: inCh (1 or 2) planes, outs: outCh (1 or 2) planes, n
    // frames (0 allowed). ins and outs may alias (in-place DAW buffers).
    // Output = (monitor ? input : 0) + remote (remote: stereo, ceiling 0.5).
    void process(const float* const* ins, int inCh, float* const* outs, int outCh, int n) noexcept {
        if (n <= 0) {
            if (r_ && owner_) r_->zeroCalls.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // Bypass (the DAW's or ours): the plugin acts as if absent, output =
        // input; records keep flowing (zeros) so the body's device time runs on.
        const bool bypass = bypass_.load(std::memory_order_relaxed);
        const bool monitor = bypass || monitor_.load(std::memory_order_relaxed);
        // Pass-through (or silence) when this instance cannot use the bridge.
        const bool usable = owns() && !offline_.load(std::memory_order_relaxed) && !oversize_ && n <= int(maxBlock_) && rate_;
        if (!usable) {
            dryOnly(ins, inCh, outs, outCh, n, monitor);
            return;
        }
        const U now = clock_();
        r_->pluginBeatUs.store(now, std::memory_order_release);
        r_->callbacks.fetch_add(1, std::memory_order_relaxed);
        const U p = pos_;
        const auto un = U(n);
        const bool host = hostAlive(*r_, now);

        // --- send: one record per call while a body is alive (it drives the
        // body's device callbacks: zeros when send is off or bypassed).
        if (host) {
            const U w = r_->upWrite.load(std::memory_order_relaxed);
            const U rd = r_->upRead.load(std::memory_order_acquire);
            if (w - rd < kUpSlots) {
                UpRecord& rec = r_->up[w % kUpSlots];
                rec.epoch = epoch_;
                rec.pos = p;
                rec.tUs = now;
                rec.n = std::uint32_t(n);
                std::uint32_t flags = prevUnderrun_ ? std::uint32_t(fUnderrun) : 0u;
                const bool sending = send_.load(std::memory_order_relaxed) && !bypass;
                if (!sending || !ins || inCh < 1) {
                    flags |= fSendOff;
                    for (int c = 0; c < kChannels; ++c) std::memset(rec.pcm[c], 0, sizeof(float) * un);
                } else {
                    if (inCh == 1) flags |= fMonoIn;
                    for (int c = 0; c < kChannels; ++c) {
                        const float* src = ins[std::min(c, inCh - 1)];
                        for (U i = 0; i < un; ++i) rec.pcm[c][i] = src ? finite(src[i]) : 0.f;
                    }
                }
                rec.flags = flags;
                r_->upWrite.store(w + 1, std::memory_order_release);
                // 4.5.5j.1: wake the body only if it waits for a signal
                // (event wake). Sequentially consistent with the body's
                // hostWaiting store and ring re-check: no lost wake-up.
                r_->upSignal.fetch_add(1, std::memory_order_seq_cst);
                if (r_->hostWaiting.load(std::memory_order_seq_cst)) {
                    const auto t0 = std::chrono::steady_clock::now();
                    signalBody(*r_, wake_);
                    const U ns = U(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                    r_->wakeSignals.fetch_add(1, std::memory_order_relaxed);
                    r_->wakeSignalNsSum.fetch_add(ns, std::memory_order_relaxed);
                    if (ns > r_->wakeSignalNsMax.load(std::memory_order_relaxed)) r_->wakeSignalNsMax.store(ns, std::memory_order_relaxed);
                }
            } else {
                r_->upOverflow.fetch_add(1, std::memory_order_relaxed);
            }
        }

        // --- receive: frames [p, p+n) of this epoch, if written and not overwritten.
        const U end = r_->downEnd.load(std::memory_order_acquire);
        const bool mine = endEpoch(end) == (epoch_ & 0xFFFFFF);
        const U e = endPos(end);
        const bool have = host && mine && e >= p + un && e - p <= kDownFrames;
        const bool play = have && !bypass && receive_.load(std::memory_order_relaxed) && !localStop_.load(std::memory_order_relaxed);
        // Read the remote planes before writing outs (outs may alias ins).
        float remote[kChannels][kMaxBlock];
        if (play) {
            for (int c = 0; c < kChannels; ++c)
                for (U i = 0; i < un; ++i) remote[c][i] = std::clamp(finite(r_->down[c][(p + i) & (kDownFrames - 1)]), -kCeiling, kCeiling);
            // The body may have overwritten while we copied only if it ran a
            // whole ring ahead: re-check the end (never play a torn block).
            const U end2 = r_->downEnd.load(std::memory_order_acquire);
            if (endEpoch(end2) != endEpoch(end) || endPos(end2) - p > kDownFrames) {
                dryOnly(ins, inCh, outs, outCh, n, monitor);
                finish(p, un, true, host);
                return;
            }
            r_->downCopied.fetch_add(un, std::memory_order_relaxed);
        }
        mix(ins, inCh, outs, outCh, n, monitor, play ? remote : nullptr);
        // An underrun counts only while a body serves this epoch (the first
        // call(s) after attach have nothing yet: L frames are prefilled).
        finish(p, un, host && mine && !have, host);
    }

private:
    // Still the owner: another instance may have taken the bridge over while
    // this one was not called (BL-022). Then it passes through until activated.
    bool owns() const noexcept { return r_ && owner_ && r_->pluginClaim.load(std::memory_order_acquire) == claim_; }
    // Differs by instance (token_) and activation (splitmix64, never 0).
    U nextClaim() noexcept {
        U z = token_ + ++activations_ * 0x9E3779B97F4A7C15ull;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        return z ? z : 1;
    }
    static float finite(float v) noexcept { return std::isfinite(v) ? v : 0.f; }

    void finish(U p, U un, bool underrun, bool host) noexcept {
        if (underrun) {
            r_->downUnderrun.fetch_add(1, std::memory_order_relaxed);
            ++underrunRun_;
        } else {
            underrunRun_ = 0;
        }
        prevUnderrun_ = underrun;
        (void)host;
        pos_ = p + un;
        r_->pluginPos.store(pos_, std::memory_order_release);
    }

    // Pass-through for an instance that cannot use the bridge: any block size
    // (also larger than kMaxBlock), in place allowed (chunked through mix).
    static void dryOnly(const float* const* ins, int inCh, float* const* outs, int outCh, int n, bool monitor) noexcept {
        for (int off = 0; off < n; off += int(kMaxBlock)) {
            const int m = std::min(int(kMaxBlock), n - off);
            const float* in2[kChannels]{};
            float* out2[kChannels]{};
            for (int c = 0; c < std::min(inCh, kChannels); ++c) in2[c] = ins && ins[c] ? ins[c] + off : nullptr;
            for (int c = 0; c < std::min(outCh, kChannels); ++c) out2[c] = outs && outs[c] ? outs[c] + off : nullptr;
            mix(ins ? in2 : nullptr, std::min(inCh, kChannels), out2, std::min(outCh, kChannels), m, monitor, nullptr);
        }
        for (int c = kChannels; outs && c < outCh; ++c)  // extra output channels: silence
            if (outs[c]) for (int i = 0; i < n; ++i) outs[c][i] = 0.f;
    }

    // outs[c] = (monitor ? in[c] : 0) + remote[c]; a mono output gets (L+R)/2
    // of the remote (no clipping), a mono input feeds both output channels.
    // The dry input is copied first: the DAW may pass the same buffers as
    // ins and outs (in place).
    static void mix(const float* const* ins, int inCh, float* const* outs, int outCh, int n, bool monitor,
                    const float (*remote)[kMaxBlock]) noexcept {
        if (!outs || outCh < 1 || n > int(kMaxBlock)) return;
        float dry[kChannels][kMaxBlock];
        const bool haveDry = monitor && ins && inCh > 0;
        if (haveDry)
            for (int c = 0; c < kChannels; ++c) {
                const float* in = ins[std::min(c, inCh - 1)];
                for (int i = 0; i < n; ++i) dry[c][i] = in ? in[i] : 0.f;
            }
        for (int c = 0; c < outCh; ++c) {
            float* o = outs[c];
            if (!o) continue;
            if (c >= kChannels) { for (int i = 0; i < n; ++i) o[i] = 0.f; continue; }
            const int cc = c;
            for (int i = 0; i < n; ++i) {
                float v = haveDry ? (outCh == 1 && inCh > 1 ? 0.5f * (dry[0][i] + dry[1][i]) : dry[cc][i]) : 0.f;
                if (remote) v += outCh == 1 ? 0.5f * (remote[0][i] + remote[1][i]) : remote[cc][i];
                o[i] = v;
            }
        }
    }

    Region* r_{};
    U token_{}, claim_{}, activations_{};  // claim_: what this instance wrote into pluginClaim
    BridgeClock clock_{};
    void* wake_{};  // 4.5.5j.1 wake signal object (Windows event; unused on POSIX)
    bool owner_{}, oversize_{};
    std::atomic<bool> offline_{false};  // setNonRealtime may come from another host thread
    std::uint32_t rate_{}, maxBlock_{};
    U epoch_{}, pos_{};
    unsigned underrunRun_{};
    bool prevUnderrun_{};
    std::atomic<bool> send_{true}, receive_{true}, monitor_{true}, bypass_{false}, localStop_{false};
};

}  // namespace jamroom::bridge
