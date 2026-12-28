// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5d CP6: real-time loopback run of N P2 engines in a full mesh,
// each on its own threaded virtual device (EngineCore SimDevice), in one
// process. Research fixture: loopback UDP only, no audio device, nothing
// played, synthetic mono input.
// Stage 4.5.5e CP7: scripted faults at the RX socket boundary (P2Engine
// RxFault: drop, hold, loss) and participant churn while the workers run.
//
//   p2multi --allow-loopback-and-recover PARTICIPANTS SECONDS [key=value ...]
//     lead=2  block=256  aoo_ms=10  wake=sleep|hybrid  amp=0.05
//     dev=256 (4.5.5i: virtual device callback frames; a list cycles)
//     mmcss=1 (Windows only: TX/RX workers join MMCSS "Pro Audio", as p2win
//              does; 0 = normal priority. No effect elsewhere.)
//     4.5.5e:
//     fault=none|gap|backlog|loss  scheduled faults, one directed pair at a
//              time, from 10 s every fault_every s (rotating over the pairs)
//     fault_ms=100  fault_every=2  fault_width=1 (k: k senders at once at
//              the listener)  loss=0.05 (fault=loss: fraction dropped)
//     churn=0|1  the last participant leaves at 11 s (removed at every
//              listener, its send stopped); a new participant joins at 12 s
//              and takes the freed slot at every listener (slot reuse while
//              the workers run); its Recover from 12.5 s
//     conceal=0|1  resync=0 (0: auto)  reset=1   (P2Config::recovery)
//     4.5.5f:
//     occ=3 (occupancy guard mode, P2Config::occupancy; 0 off), legacy=1 (defaults before APR-003)
//     vdev_spin_us=1500 (virtual device wait: yield-spin over the last so
//              many us before a callback, sleep before; 0 = sleep only)
//     win_s=60 (latency medians per window of so many seconds: growth)
//     growth_limit_ms=0 (> 0: a pair whose window median rose more than
//              this above an earlier window fails the run)
//     4.5.5f.2 (research):
//     signed_lag=1|0  1 (default since 4.5.5h): search the frame-index lag
//              over -9600..19199 frames (Ref::offset -9600), 0: 1..19199 as
//              4.5.5f. A frame-index lag is not a latency: the latency is
//              the listener's handoff time minus the sender's ring time. A virtual device that
//              re-anchors after a stall does not count the stalled frames,
//              so the listener's frame-index lag can turn negative.
//     xval=0|1  also run the 4.5.5f analyser and both lag ranges of the
//              current analyser on the same output: one xval line per pair
//     vdev_stall=P:S:MS  participant P's device thread stalls MS once at
//              callback S*187.5 (a re-anchor when MS > 20)
//
// Participant i sends the identification signal (seed 1001 + 1000 i) and
// receives every other participant in its own slot (peers = N - 1), mixed at
// the default personal mix (gain 1, centre, unmuted). Recover (explicit,
// scripted by this harness) at 8 s, emergency Stop at SECONDS-1. Every
// listener's output from 9.5 s to SECONDS-2 is analysed against all other
// participants at once (tools/MultiMeasure.hpp: three taps per participant,
// identified if R >= 0.8, every block counted). Latency of a directed pair:
// listener handoff time of the block - the sender's ring time of the matched
// input frame (same steady clock, one process).
// With faults, the blocks of a faulted pair from the fault's start to 0.3 s
// after its end are fault blocks (reported apart: silence, recovery); every
// other block is a normal block and counts for delivery. A failed normal
// block is classified (CP1): the engine did not play the slot whole
// (supply), or it did (measurement or timing), or the listener's whole
// output was zero (a global lock: output_silenced); near a device stall (> 8 ms
// between callbacks) or a late RX tick; failed for every sender at once.
// A failed block of another sender at the faulted listener, during the
// fault, that the engine played whole is `interfered` (the fault disturbs the
// joint identification): reported apart, neither delivered nor failed.
// CPU and memory are the whole process: the virtual devices, the traces, before
// allocation of the offline analysis buffers.
// Exit: 0 every target held; 3 a target failed; 2 setup error.
//   verdict: each direction's normal blocks identified >= 99.9 %, no output
//     lock after Recover, no sample over the ceiling, silence after Stop, no
//     socket or trace loss, every Recover applied and Stop acknowledged; the
//     listener's own signal (absent: negative control) never identified;
//     churn: the participant that left is never identified after it left,
//     and the newcomer took its slot at every listener.
//   strict (as p2dev): additionally 100 % of the normal blocks identified
//     and, without faults or churn, no not-ready, missing, TX- or RX-late
//     block after Recover (reported, not the exit code).
#include "P2Engine.hpp"
#include "Measure.hpp"
#include "MultiMeasure.hpp"
#include "PlayingQuality.hpp"
#include "SilenceReport.hpp"
#include "legacy/MultiMeasure455f.hpp"
#include "device/SimDevice.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <string>
#include <vector>
#ifdef _WIN32
#include <winsock2.h>
#include <psapi.h>
#include <avrt.h>
#include "WinTimer.hpp"
#else
#include <sys/resource.h>
#endif

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
namespace eng = jamroom::audio::windows_lab::engine;
namespace mm = jamroom::audio::p2::multimeasure;
using U = std::uint64_t;
using ull = unsigned long long;

struct Snap {  // engine counters at Recover applied / at Stop
    U silenced{}, notReady{}, missing{}, txLate{}, rxLate{};  // txLate: every late block, zeroed or sent (BL-019)
};
struct SlotSnap {
    U notReady{}, missing{}, late{}, busy{}, overflow{}, aheadSum{}, aheadN{};
    U zeroed{}, played{};  // APR-005: frames of lost blocks played as zeros / of the sender's sound
};

// 4.5.5e: scheduled faults at one listener's RX socket boundary. Filled
// before the workers start, read-only afterwards (the loss counter is only
// touched by that listener's RX worker).
struct Plan {
    struct R {
        unsigned slot{};
        U from{}, to{};  // steady us
        int mode{1};     // 1 drop, 2 hold, 3 loss
        double loss{};
    };
    std::vector<R> rules;
    U n{};
    static int verdict(void* d, unsigned slot, U now) {
        auto& p = *static_cast<Plan*>(d);
        for (const auto& r : p.rules)
            if (r.slot == slot && now >= r.from && now < r.to) {
                if (r.mode != 3) return r.mode;
                U z = ++p.n * 0x9E3779B97F4A7C15ull;
                z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
                z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
                return double((z ^ (z >> 31)) % 1000000) < r.loss * 1e6 ? 1 : 0;
            }
        return 0;
    }
    static bool release(void* d, unsigned slot, U now) {
        for (const auto& r : static_cast<Plan*>(d)->rules)
            if (r.slot == slot && r.mode == 2 && now >= r.from && now < r.to) return false;
        return true;
    }
};
struct Fault {
    int listener{}, sender{};
    double from{}, to{};  // seconds from the run's origin
};

struct Side {
    std::string name;
    U seed{};
    std::unique_ptr<eng::SimDevice> dev;
    std::unique_ptr<P2Engine> eng;
    trace::Trace tr;
    Plan plan;
    bool requested{}, applied{}, stopAck{};
    double recoverAt{8}, retryUntil{8};
    Snap atOpen, atStop;
    std::unique_ptr<StreamLog> streamLog;  // BL-001
    silence::Ends ends;
    silence::Outages outages;  // BL-010
    std::vector<int> slotOf;              // sender index -> slot (-1: none)
    std::vector<SlotSnap> slotOpen, slotStop;
    std::vector<playing::Listening> heard;  // BL-025, by sender
    std::vector<U> who;                     // its Outage::who
    U nonZeroAfterStop{};
    U recoverRejected{};
};

static Snap snap(const Side& s) {
    const auto& st = s.eng->stats();
    return {s.eng->session().silenced(), st.notReady.load(), st.framesMissing.load(), st.txLate.load() + st.txLateSent.load(), st.rxLate.load()};
}
static SlotSnap snapSlot(const Side& s, int slot) {
    const auto& p = s.eng->peerStats(unsigned(slot));
    return {p.notReady.load(), p.framesMissing.load(), p.late.load(), p.busy.load(), p.overflow.load(), p.aheadSum.load(), p.aheadN.load(),
            p.framesZeroed.load(), p.framesPlayed.load()};
}
static double pct(std::vector<double>& v, double q) {
    if (v.empty()) return measure::Summary::unavailable;
    return v[std::min(v.size() - 1, std::size_t(double(v.size()) * q))];
}
// First output frame handed at or after steady time `us` (listener's handoff log).
static U frameAt(const trace::Log& h, U us) {
    std::size_t lo = 0, hi = h.count();
    while (lo < hi) {
        const std::size_t mid = (lo + hi) / 2;
        if (h[mid].t < us * 1000) lo = mid + 1; else hi = mid;
    }
    return lo < h.count() ? h[lo].a : (h.count() ? h[h.count() - 1].a : 0);
}
// A device stall near output frame f: > 8 ms between two of the callbacks
// within 4 records of the one that handed f.
static bool stallNear(const trace::Log& h, U f) {
    std::size_t lo = 0, hi = h.count();
    while (lo < hi) {
        const std::size_t mid = (lo + hi) / 2;
        if (h[mid].a <= f) lo = mid + 1; else hi = mid;
    }
    const std::size_t i = lo ? lo - 1 : 0;
    for (std::size_t j = i >= 4 ? i - 4 : 1; j <= i + 4 && j < h.count(); ++j)
        if (j && h[j].t - h[j - 1].t > 8000000) return true;
    return false;
}
// The RX tick that wrote output block b (or the next) ran more than half a period late.
static bool rxLateNear(const trace::Log& d, U b, unsigned lead, U periodUs) {
    if (b < lead) return false;
    const U k = b - lead;
    std::size_t lo = 0, hi = d.count();
    while (lo < hi) {
        const std::size_t mid = (lo + hi) / 2;
        if (d[mid].a < k) lo = mid + 1; else hi = mid;
    }
    for (std::size_t j = lo; j < d.count() && d[j].a <= k + 1; ++j)
        if (d[j].b * 2 > periodUs) return true;
    return false;
}

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { std::fprintf(stderr, "winsock\n"); return 2; }
    const wintimer::TimerResolution timerResolution;  // 1 ms tick for the run (as p2dev, p2win)
#endif
    if (argc < 4 || std::string(argv[1]) != "--allow-loopback-and-recover") {
        std::fprintf(stderr, "usage: p2multi --allow-loopback-and-recover PARTICIPANTS SECONDS [key=value ...]\n");
        return 2;
    }
    const int n = std::atoi(argv[2]);
    const double seconds = std::atof(argv[3]);
    if (!(n >= 2 && n <= int(P2Engine::maxPeers) + 1)) { std::fprintf(stderr, "participants 2..%zu\n", P2Engine::maxPeers + 1); return 2; }
    if (!(seconds >= 14 && seconds <= 660)) { std::fprintf(stderr, "seconds 14..660\n"); return 2; }
    P2Config cfg{};
    float amp = 0.05f;
    bool mmcss = true, churn = false;
    U spinUs = 1500;
    double winS = 60, growthLimit = 0;
    bool signedLag = true, xval = false;  // 4.5.5h CP0: signed lag search by default
    int stallPeer = -1;
    double stallAt = 0, stallMs = 0;
    std::string fault = "none";
    std::vector<unsigned> devSizes{256};  // 4.5.5i: virtual device callback sizes (cycled)
    double faultMs = 100, faultEvery = 2, loss = 0.05;
    int faultWidth = 1;
    for (int i = 4; i < argc; ++i)  // before the other keys, whatever the order
        if (std::string(argv[i]) == "legacy=1") cfg.previousDefaults();
    for (int i = 4; i < argc; ++i) {
        std::string kv = argv[i];
        const auto eq = kv.find('=');
        if (eq == std::string::npos) { std::fprintf(stderr, "bad %s\n", argv[i]); return 2; }
        const auto k = kv.substr(0, eq), v = kv.substr(eq + 1);
        if (k == "lead") cfg.lead = unsigned(std::atoi(v.c_str()));
        else if (k == "block") cfg.block = unsigned(std::atoi(v.c_str()));
        else if (k == "aoo_ms") cfg.aooBufferMs = std::atoi(v.c_str());
        else if (k == "dev") {
            devSizes.clear();
            for (std::size_t a = 0; a <= v.size();) {
                const auto b = std::min(v.find(',', a), v.size());
                devSizes.push_back(unsigned(std::atoi(v.substr(a, b - a).c_str())));
                a = b + 1;
            }
            for (auto d : devSizes) if (d < 16 || d > maxFrames) { std::fprintf(stderr, "dev 16..%zu\n", maxFrames); return 2; }
        }
        else if (k == "wake") cfg.wake = v == "hybrid" ? Wake::hybrid : Wake::sleep;
        else if (k == "amp") amp = float(std::atof(v.c_str()));
        else if (k == "mmcss") mmcss = v == "1";
        else if (k == "occ") cfg.occupancy.mode = std::atoi(v.c_str());
        else if (k == "hold_ms") cfg.recovery.supplyHoldMs = unsigned(std::atoi(v.c_str()));  // APR-002 research, 0: off
        else if (k == "skip") cfg.recovery.skipStall = v == "1";  // BL-022 research: after a stall of the own device go on with the sound of now
        else if (k == "stereo") cfg.sendChannels = v == "1" ? 2 : 1;  // BL-015: everyone sends two channels (the same signal on both)
        else if (k == "autolead") cfg.autoLead = v == "1";  // APR-010 (default 1): enough lead for the device's callbacks
        else if (k == "refill") cfg.steadyRefill = v == "1";  // BL-027 (default 1, APR-004): no false underrun while playing
        else if (k == "trim") cfg.trimStart = v == "1";  // BL-012 B3 research: drop a start surplus block while the output is locked
        else if (k == "legacy") {}  // 1: the defaults before APR-003 and APR-004 (applied above)
        else if (k == "resend") cfg.aooResendLimit = std::atoi(v.c_str());  // -2 (default, APR-005): wait for a lost block until it must play; -1: the rule before
        else if (k == "adapt") { if (!cfg.adaptive.set(v)) { std::fprintf(stderr, "adapt=0|1|low|balanced|stability\n"); return 2; } }  // BL-013 C2, C4 research
        else if (k == "slack_peer") cfg.slackPerPeer = v == "1";  // BL-012 B2 research: only the late participant waits
        else if (k == "slack") cfg.leadSlack = v == "1";  // BL-001 research: wait for late data inside the lead
        else if (k == "txlate") cfg.txLateBlocks = unsigned(std::atoi(v.c_str()));  // BL-019 research: periods past the deadline that keep their PCM
        else if (k == "vdev_spin_us") spinUs = U(std::atoll(v.c_str()));
        else if (k == "win_s") winS = std::atof(v.c_str());
        else if (k == "growth_limit_ms") growthLimit = std::atof(v.c_str());
        else if (k == "signed_lag") signedLag = v == "1";
        else if (k == "xval") xval = v == "1";
        else if (k == "vdev_stall") {
            if (std::sscanf(v.c_str(), "%d:%lf:%lf", &stallPeer, &stallAt, &stallMs) != 3) { std::fprintf(stderr, "vdev_stall=P:S:MS\n"); return 2; }
        }
        else if (k == "fault") fault = v;
        else if (k == "fault_ms") faultMs = std::atof(v.c_str());
        else if (k == "fault_every") faultEvery = std::atof(v.c_str());
        else if (k == "fault_width") faultWidth = std::atoi(v.c_str());
        else if (k == "loss") loss = std::atof(v.c_str());
        else if (k == "churn") churn = v == "1";
        else if (k == "sinc") cfg.sincResampler = v == "1";  // BL-016 research
        else if (k == "limit") cfg.limiter = v == "1";  // BL-049 research
        else if (k == "repeat" && v == "auto") cfg.repeatAuto = true;  // BL-051
        else if (k == "repeat") cfg.repeatAfter = unsigned(std::clamp(std::atoi(v.c_str()), 0, 4));  // BL-050 research: a second copy so many blocks later
        else if (k == "conceal") cfg.recovery.conceal = v == "1";
        else if (k == "resync") cfg.recovery.resyncBlocks = unsigned(std::atoi(v.c_str()));
        else if (k == "reset") cfg.recovery.resetOnResume = v == "1";
        else { std::fprintf(stderr, "unknown key %s\n", k.c_str()); return 2; }
    }
    const int faultMode = fault == "gap" ? 1 : fault == "backlog" ? 2 : fault == "loss" ? 3 : 0;
    if (fault != "none" && !faultMode) { std::fprintf(stderr, "fault=none|gap|backlog|loss\n"); return 2; }
    if (faultMode && churn) { std::fprintf(stderr, "fault and churn: one at a time\n"); return 2; }
    if (churn && (n < 3 || seconds < 18)) { std::fprintf(stderr, "churn: participants >= 3, seconds >= 18\n"); return 2; }
    if (!(faultWidth >= 1 && faultWidth <= std::max(1, n - 2))) { std::fprintf(stderr, "fault_width 1..N-2 (one sender stays)\n"); return 2; }
    if (!(faultEvery > 0 && faultMs > 0 && loss >= 0 && loss < 1)) { std::fprintf(stderr, "bad fault parameters\n"); return 2; }
    // The sum of N-1 participants at the default mix stays under the 0.5 ceiling.
    if (!(amp > 0 && amp * float(n - 1) <= 0.45f)) { std::fprintf(stderr, "amp: 0 < amp*(N-1) <= 0.45\n"); return 2; }
    aoo_initialize();
    // churn: participant n (the newcomer) also runs from the start, without peers.
    const int engines = n + (churn ? 1 : 0);
    const int leaver = n - 1, comer = n;
    std::vector<Side> S(static_cast<std::size_t>(engines));
    for (int i = 0; i < engines; ++i) {
        auto& s = S[std::size_t(i)];
        s.name = "p" + std::to_string(i);
        s.seed = U(1001 + 1000 * i);
        s.dev = std::make_unique<eng::SimDevice>(devSizes);
        s.dev->setInput(3, 0, amp, s.seed);
        s.dev->setSpinUs(spinUs);
        if (i == stallPeer && stallMs > 0) s.dev->setStall(U(stallAt * 187.5), U(stallMs * 1000));
        s.tr.reserve(seconds + 1, 64);
        s.dev->setTrace(&s.tr);
        P2Config c = cfg;
        c.seed = s.seed;
        c.input = InputSource::device;
        c.peers = unsigned(n - 1);
#ifdef _WIN32
        s.eng = std::make_unique<P2Engine>(*s.dev, c, MonotonicClock{nullptr, steadyUs}, Sleeper{nullptr, wintimer::winSleep});
#else
        s.eng = std::make_unique<P2Engine>(*s.dev, c);
#endif
        s.eng->setTrace(&s.tr);
        s.streamLog = std::make_unique<StreamLog>(4096);
        s.eng->setStreamLog(s.streamLog.get());
#ifdef _WIN32
        if (mmcss) s.eng->setThreadInit(EngineHost::threadInit);
#endif
        if (faultMode) s.eng->setRxFault({&s.plan, &Plan::verdict, nullptr, &Plan::release});
        s.slotOf.assign(std::size_t(engines), -1);
        s.slotOpen.resize(std::size_t(engines));
        s.slotStop.resize(std::size_t(engines));
    }
    if (churn) { S[std::size_t(comer)].recoverAt = 12.5; S[std::size_t(comer)].retryUntil = 14; }
    for (int i = 0; i < n; ++i) {
        auto& s = S[std::size_t(i)];
        for (int j = 0; j < n; ++j) {
            if (j == i) continue;
            const int slot = s.eng->addPeer(*S[std::size_t(j)].eng, U(j + 1));
            if (slot < 0) { std::fprintf(stderr, "mesh setup failed\n"); return 2; }
            s.slotOf[std::size_t(j)] = slot;
        }
    }
    // Fault schedule: one listener at a time (fault_width of its senders),
    // rotating over listeners and senders.
    std::vector<Fault> faults;
    const U t0 = steadyUs(nullptr) + 200000;  // run origin: the engines open from here
    if (faultMode) {
        int k = 0;
        for (double at = 10; at + faultMs / 1000 + 0.6 < seconds - 2; at += faultEvery, ++k) {
            const int l = k % n;
            for (int w = 0; w < faultWidth; ++w) {
                const int j = (l + 1 + (k / n + w) % (n - 1)) % n;
                faults.push_back({l, j, at, at + faultMs / 1000});
                auto& p = S[std::size_t(l)].plan;
                p.rules.push_back({unsigned(S[std::size_t(l)].slotOf[std::size_t(j)]), t0 + U(at * 1e6), t0 + U((at + faultMs / 1000) * 1e6),
                                   faultMode, loss});
            }
        }
    }
    while (steadyUs(nullptr) < t0) std::this_thread::sleep_for(std::chrono::microseconds(200));
    const DeviceRequest req{"virtual", 48000, 0, 0, 1, 0, ""};
    for (auto& s : S) {
        const auto e = s.eng->open(req);
        if (e != OpenError::none) { std::fprintf(stderr, "open %s failed %s\n", s.name.c_str(), eng::openErrorName(e)); return 2; }
        s.eng->start();
        std::this_thread::sleep_for(std::chrono::microseconds(5333 / engines));  // device phases spread over one period
    }
#ifdef _WIN32
    const double cpu0 = wintimer::processCpuSeconds();
#else
    const auto cpu0 = std::clock();
#endif
    bool stopped = false, left = false, joined = false;
    U leftUs = 0, joinedUs = 0;
    int reused = 0, joinFailed = 0;
    std::vector<char> joinedAt(std::size_t(engines), 0);
    for (auto& s : S) { s.heard.resize(std::size_t(engines)); s.who.resize(std::size_t(engines)); }
    double qualityT = double(steadyUs(nullptr) - t0) / 1e6;
    for (;;) {
        const U now = steadyUs(nullptr);
        const double t = double(now - t0) / 1e6;
        const double passed = t - std::exchange(qualityT, t);
        for (int i = 0; i < engines; ++i)
            for (int j = 0; j < engines; ++j) {
                auto& s = S[std::size_t(i)];
                const int slot = s.slotOf[std::size_t(j)];
                const bool gone = left && (i == leaver || j == leaver);
                if (slot < 0 || gone) continue;
                s.who[std::size_t(j)] = s.eng->peerWho(unsigned(slot));
                s.heard[std::size_t(j)].step(passed, s.applied && !stopped, s.eng->session().outputOpen(), playing::framesOf(s.eng->peerStats(unsigned(slot))));
            }
        if (t >= seconds) break;
        for (auto& s : S) {
            s.eng->heartbeat();
            s.eng->service();
            s.eng->reap();
            if (!s.applied && !s.requested && t >= s.recoverAt && t <= s.retryUntil + 0.5) {
                s.requested = true;
                if (s.eng->submitRecover(1).outcome != Outcome::accepted) std::printf("recover_rejected peer=%s\n", s.name.c_str());
            }
            Result r{};
            while (s.eng->poll(r)) {
                if (r.command.id != 1 || r.command.kind != CommandKind::recover) continue;
                if (r.outcome == Outcome::applied && !s.applied) {
                    s.applied = s.eng->enableSend();
                    s.atOpen = snap(s);
                    for (int j = 0; j < engines; ++j)
                        if (s.slotOf[std::size_t(j)] >= 0) s.slotOpen[std::size_t(j)] = snapSlot(s, s.slotOf[std::size_t(j)]);
                } else if (r.outcome == Outcome::rejected) {
                    ++s.recoverRejected;  // e.g. streamNotReady: asked again only until retryUntil (the newcomer)
                    if (t + 0.25 <= s.retryUntil) { s.requested = false; s.recoverAt = t + 0.25; }
                }
            }
        }
        if (churn && !left && t >= 11) {  // the last participant leaves: removed at every listener, its send stopped
            left = true;
            leftUs = now;
            for (int i = 0; i < n - 1; ++i) {
                auto& s = S[std::size_t(i)];
                if (!s.eng->removePeer(s.slotOf[std::size_t(leaver)])) std::printf("churn_remove_failed listener=%s\n", s.name.c_str());
            }
            (void)S[std::size_t(leaver)].eng->emergencyStop();
        }
        if (churn && left && !joined && t >= 12) {  // the newcomer takes the freed slot at every listener
            bool all = true;
            for (int i = 0; i < n - 1; ++i) {
                auto& s = S[std::size_t(i)];
                if (joinedAt[std::size_t(i)]) continue;
                const int old = s.slotOf[std::size_t(leaver)];
                if (s.eng->peerState(unsigned(old)) != PeerState::vacant) { all = false; continue; }
                const int slot = s.eng->addPeer(*S[std::size_t(comer)].eng, U(comer + 1));
                joinedAt[std::size_t(i)] = 1;
                if (slot < 0) { ++joinFailed; continue; }
                reused += slot == old;
                s.slotOf[std::size_t(comer)] = slot;
                s.slotOpen[std::size_t(comer)] = snapSlot(s, slot);
                auto& c = S[std::size_t(comer)];
                const int back = c.eng->addPeer(*s.eng, U(i + 1));
                if (back < 0) ++joinFailed;
                c.slotOf[std::size_t(i)] = back;
            }
            if (all) { joined = true; joinedUs = now; }
        }
        if (!stopped && t >= seconds - 1) {
            stopped = true;
            for (auto& s : S) {
                s.atStop = snap(s);
                s.ends = silence::ends(*s.eng);
                s.outages = silence::outages(*s.eng);
                for (int j = 0; j < engines; ++j)
                    if (s.slotOf[std::size_t(j)] >= 0) s.slotStop[std::size_t(j)] = snapSlot(s, s.slotOf[std::size_t(j)]);
                s.stopAck = s.eng->emergencyStop();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            for (auto& s : S) s.dev->clearMeters();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    for (auto& s : S) s.nonZeroAfterStop = s.dev->nonZero;
    const double wall = double(steadyUs(nullptr) - t0) / 1e6;
#ifdef _WIN32
    const double cpuPct = 100.0 * (wintimer::processCpuSeconds() - cpu0) / wall;
#else
    const double cpuPct = 100.0 * double(std::clock() - cpu0) / CLOCKS_PER_SEC / wall;
#endif
    for (auto& s : S) s.eng->stopWorkers();
    for (auto& s : S) s.eng->close();
    for (auto& s : S) silence::finish(*s.eng, s.outages);
    long peakKb = 0;  // before the analysis buffers
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) peakKb = long(pmc.PeakWorkingSetSize / 1024);
#else
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    peakKb = ru.ru_maxrss;
#endif
    unsigned mmcssThreads = 0;
    for (auto& s : S) mmcssThreads += s.eng->threadInitOk();
#ifdef _WIN32
    const int mmcssAsked = int(mmcss);
#else
    const int mmcssAsked = 0;  // Windows only
    (void)mmcss;
#endif
    const P2Engine& e0 = *S[0].eng;
    std::printf("options %s\n", optionsText(cfg).c_str());
    std::printf("config participants=%d seconds=%.0f dev=%u lead=%u block=%u aoo_ms=%d wake=%s amp=%g peers_per_engine=%d mmcss=%d "
                "mmcss_threads=%u/%d fault=%s fault_ms=%g fault_every=%g fault_width=%d loss=%g faults=%zu churn=%d conceal=%d "
                "resync_blocks=%u reset_on_resume=%d ramp_frames=%u occ=%d occ_max_ppm=%g vdev_spin_us=%llu win_s=%g growth_limit_ms=%g signed_lag=%d xval=%d vdev_stall=%d:%g:%g\n",
                n, seconds, devSizes[0], cfg.lead, cfg.block, cfg.aooBufferMs, cfg.wake == Wake::hybrid ? "hybrid" : "sleep", double(amp), n - 1,
                mmcssAsked, mmcssThreads, 2 * engines, fault.c_str(), faultMs, faultEvery, faultWidth, faultMode == 3 ? loss : 0.0,
                faults.size(), int(churn), int(cfg.recovery.conceal), e0.resyncBlocks(), int(cfg.recovery.resetOnResume),
                e0.config().recovery.rampFrames, cfg.occupancy.mode, cfg.occupancy.maxPpm, (ull)spinUs, winS, growthLimit, int(signedLag), int(xval), stallPeer, stallAt, stallMs);
    std::printf("process wall_s=%.3f cpu_pct=%.2f peak_rss_kb=%ld (whole process: %d virtual devices, traces included)\n", wall,
                cpuPct, peakKb, engines);
    bool churnOk = true;
    if (churn) {
        churnOk = joined && reused == n - 1 && joinFailed == 0;
        std::printf("churn left_s=%.3f joined_s=%.3f slots_reused=%d/%d join_failed=%d newcomer_recover=%d newcomer_recover_rejected=%llu\n",
                    double(leftUs - t0) / 1e6, joined ? double(joinedUs - t0) / 1e6 : -1.0, reused, n - 1, joinFailed,
                    int(S[std::size_t(comer)].applied), (ull)S[std::size_t(comer)].recoverRejected);
    }

    // Identification references: the senders' input signal by input frame.
    U maxOut = 0;
    for (auto& s : S) maxOut = std::max<U>(maxOut, s.tr.output.count());
    std::vector<std::vector<float>> ref(static_cast<std::size_t>(engines));
    for (int i = 0; i < engines; ++i) {
        ref[std::size_t(i)].resize(maxOut + 48000);
        for (U f = 0; f < ref[std::size_t(i)].size(); ++f) ref[std::size_t(i)][f] = trace::ident(S[std::size_t(i)].seed, f, amp);
    }
    bool ok = churnOk, strict = churnOk;
    double worstDelivery = 100, worstRaw = 100, latMaxAll = 0, growthMax = 0;
    U planned = 0, matched = 0, captureMissing = 0, uncovered = 0;
    unsigned timedDirections = 0, growingDirections = 0;
    U excessDropsAll = 0;
    std::vector<double> allLat;
    const U period = e0.periodUs();
    U diagSilenced = 0, diagInterfered = 0, diagFailed = 0, diagUnplayed = 0, diagPlayed = 0, diagWide = 0, diagStall = 0, diagRxLate = 0;
    double faultSilenceSum = 0, faultSilenceMax = 0;
    U faultPairs = 0;

    // One listener, one window: every sender in `who` at once; `controls`
    // must never be identified.
    auto window = [&](int i, const char* label, U from, U to, const std::vector<int>& who, const std::vector<int>& controls,
                      bool& peerOk, bool& peerStrict, bool countsStrict) {
        auto& s = S[std::size_t(i)];
        std::vector<mm::Ref> refs;
        const long long off = signedLag ? -9600 : 0;  // 4.5.5f.2: frame-index lag = searched lag + off
        for (int j : who) refs.push_back({ref[std::size_t(j)].data(), U(ref[std::size_t(j)].size()), off});
        for (int j : controls) refs.push_back({ref[std::size_t(j)].data(), U(ref[std::size_t(j)].size()), off, 375});  // controls: every 2 s
        std::vector<std::vector<double>> lat(who.size());
        std::vector<std::vector<std::pair<U, double>>> latAt(who.size());  // 4.5.5f: (output frame, latency) for windows
        std::vector<std::vector<std::pair<U, char>>> blocks(refs.size());
        mm::Options o;
        o.maxLag = signedLag ? 28800 : 19200;  // signed: -9600..19199 (the positive range of 4.5.5f kept)
        o.onBlock = [&](std::size_t q, U f0, long lag) {
            blocks[q].push_back({f0, 1});
            if (q >= who.size()) return;
            double tOut = 0, tIn = 0;
            const auto& ring = S[std::size_t(who[q])].tr.log[trace::ring];
            const long long inF = (long long)f0 - lag - off;
            if (inF >= 0 && measure::frameTime(s.tr.log[trace::handoff], f0, 48000, tOut, false) &&
                measure::frameTime(ring, U(inF), 48000, tIn, true))
            {
                lat[q].push_back((tOut - tIn) / 1e6);
                latAt[q].push_back({f0, (tOut - tIn) / 1e6});
            }
        };
        o.onFail = [&](std::size_t q, U f0, long) { blocks[q].push_back({f0, 0}); };
        const float* out = s.tr.output.data();
        const auto a = mm::analyse(out, out, out, s.tr.output.count(), refs, from, to, o);
        // 4.5.5f.2 CP3: the output PCM itself over the judged range (not the
        // queue's play mask): all-zero 256-frame blocks and the longest run.
        {
            U blocksN = 0, silent = 0, run = 0, longest = 0;
            for (U f0 = from; f0 + 256 <= std::min<U>(to, s.tr.output.count()); f0 += 256, ++blocksN) {
                const bool z = std::all_of(out + f0, out + f0 + 256, [](float v) { return v == 0.f; });
                silent += z;
                run = z ? run + 1 : 0;
                longest = std::max(longest, run);
            }
            playing::TickMeter ticks;  // BL-025
            const U last = std::min<U>(to, s.tr.output.count());
            if (last > from) ticks.push(out + from, out + from, last - from);
            std::printf("quality_output%s listener=%s %s %s cpu_pct=%.1f cpu_of=all_participants_and_virtual_devices\n", label, s.name.c_str(), playing::ticksText(ticks, 48000).c_str(), playing::loudText(s.eng->session(), 48000).c_str(), cpuPct);
            std::printf("outpcm%s listener=%s blocks=%llu silent_blocks=%llu longest_silent_run=%llu\n", label, s.name.c_str(),
                        (ull)blocksN, (ull)silent, (ull)longest);
        }
        // 4.5.5f.2 CP2: the same output through the 4.5.5f analyser and both
        // lag ranges of the current one (identification only, no latency).
        if (xval) {
            auto refsAt = [&](long long o2) { auto r = refs; for (auto& x : r) x.offset = o2; return r; };
            namespace m0 = jamroom::audio::p2::multimeasure455f;
            std::vector<m0::Ref> legacyRefs;
            for (const auto& r : refsAt(0)) legacyRefs.push_back({r.x, r.n, r.offset, r.reacquireAfter});
            m0::Options lo;
            lo.maxLag = 19200;
            const auto la = m0::analyse(out, out, out, s.tr.output.count(), legacyRefs, from, to, lo);
            mm::Options no, so;
            no.maxLag = 19200;
            so.maxLag = 28800;
            const auto na = off == 0 ? a : mm::analyse(out, out, out, s.tr.output.count(), refsAt(0), from, to, no);
            const auto sa = off != 0 ? a : mm::analyse(out, out, out, s.tr.output.count(), refsAt(-9600), from, to, so);
            for (std::size_t q = 0; q < who.size(); ++q) {
                auto id = [&](const auto& r) { return (ull)(r.src[q].checked - r.src[q].failed); };
                std::printf("xval%s %s->%s legacy=%llu/%llu reacq=%llu lag_end=%ld current=%llu/%llu reacq=%llu lag_end=%ld "
                            "signed=%llu/%llu reacq=%llu lag_end=%lld\n",
                            label, S[std::size_t(who[q])].name.c_str(), s.name.c_str(), id(la), (ull)la.src[q].checked,
                            (ull)la.src[q].reacquired, la.src[q].lagEnd, id(na), (ull)na.src[q].checked, (ull)na.src[q].reacquired,
                            na.src[q].lagEnd, id(sa), (ull)sa.src[q].checked, (ull)sa.src[q].reacquired,
                            sa.src[q].lagEnd < 0 ? -1LL : (long long)sa.src[q].lagEnd - 9600);
            }
        }
        for (std::size_t q = who.size(); q < refs.size(); ++q) {
            const auto& c = a.src[q];
            const U ident = c.checked - c.failed;
            const int ctl = controls[q - who.size()];
            std::printf("analysis%s listener=%s output_frames=%zu residual_nmse_worst=%.3g control=%s lag=%ld identified=%llu/%llu gain_max_abs=%.4f\n",
                        label, s.name.c_str(), s.tr.output.count(), a.residualWorst, ctl == i ? "own_signal" : S[std::size_t(ctl)].name.c_str(),
                        c.lag, (ull)ident, (ull)c.checked, c.gMaxAbs);
            peerOk &= ident == 0;
        }
        mm::PlayLog play;  // this listener's per-callback play mask (diagnostics)
        const auto& pl = s.tr.log[trace::pushed];
        for (std::size_t r = 0; r < pl.count(); ++r) { play.pos.push_back(pl[r].a); play.mask.push_back(pl[r].b); }
        std::vector<std::vector<char>> isFault(who.size());
        std::vector<std::pair<U, U>> anyFault;  // any fault at this listener (output frames)
        for (const auto& f : faults)
            if (f.listener == i)
                anyFault.push_back({frameAt(s.tr.log[trace::handoff], t0 + U(f.from * 1e6)),
                                    frameAt(s.tr.log[trace::handoff], t0 + U((f.to + 0.3) * 1e6))});
        auto inAnyFault = [&](U f0) {
            for (const auto& r : anyFault)
                if (f0 + 256 > r.first && f0 < r.second) return true;
            return false;
        };
        std::map<U, std::size_t> failedAt;  // normal-block failures per output block, all senders
        for (std::size_t q = 0; q < who.size(); ++q) {
            const int j = who[q];
            auto& B = blocks[q];
            std::sort(B.begin(), B.end());
            isFault[q].assign(B.size(), 0);
            for (const auto& f : faults) {
                if (f.listener != i || f.sender != j) continue;
                const U a0 = frameAt(s.tr.log[trace::handoff], t0 + U(f.from * 1e6));
                const U a1 = frameAt(s.tr.log[trace::handoff], t0 + U((f.to + 0.3) * 1e6));
                for (std::size_t b = 0; b < B.size(); ++b)
                    if (B[b].first + 256 > a0 && B[b].first < a1) isFault[q][b] = 1;
            }
            for (std::size_t b = 0; b < B.size(); ++b)
                if (!B[b].second && !isFault[q][b]) ++failedAt[B[b].first];
        }
        for (std::size_t q = 0; q < who.size(); ++q) {
            const int j = who[q];
            const auto& r = a.src[q];
            const int slot = s.slotOf[std::size_t(j)];
            const auto& p = s.eng->peerStats(unsigned(slot));
            const auto& o0 = s.slotOpen[std::size_t(j)];
            const auto& o1 = s.slotStop[std::size_t(j)];
            const auto& B = blocks[q];
            const U expected = to > from ? (to - from) / 256 : 0;
            peerOk &= expected > 0 && B.size() == expected && r.missingCapture == 0;
            planned += expected;
            matched += r.checked - r.failed;
            captureMissing += r.missingCapture;
            U interfered = 0, silencedOut = 0;
            U normal = 0, normalOk = 0, fb = 0, fFailed = 0, unplayed = 0, playedFail = 0, wide = 0, stall = 0, rxl = 0;
            for (std::size_t b = 0; b < B.size(); ++b) {
                if (isFault[q][b]) { ++fb; fFailed += !B[b].second; continue; }
                ++normal;
                if (B[b].second) { ++normalOk; continue; }
                const U f0 = B[b].first;
                if (f0 + 256 > s.tr.output.count()) continue; // missing trace, not evidence of silence
                const int pf = play.played(f0, f0 + 256, unsigned(slot));
                if (pf < 0) ++uncovered;
                // Another sender's fault at this listener disturbs the joint fit
                // (AOO zero fill, partial blocks): played whole, so not a loss
                // of this sender. Counted apart, not as delivered or failed.
                if (pf == 1 && inAnyFault(f0)) { ++interfered; --normal; continue; }
                // The listener's whole output was exactly zero in that block
                // (a global output lock, e.g. noReadySources): not a
                // measurement failure of a played slot.
                bool zero = f0 + 256 <= s.tr.output.count();
                for (U k = f0; zero && k < f0 + 256; ++k) zero = out[k] == 0.0f;
                if (zero) ++silencedOut;
                else if (pf == 0) ++unplayed;
                else if (pf == 1) ++playedFail;
                wide += who.size() > 1 && failedAt[f0] == who.size();
                stall += stallNear(s.tr.log[trace::handoff], f0);
                rxl += rxLateNear(s.tr.log[trace::decoded], f0 / 256, s.eng->lead().used, period);
            }
            diagInterfered += interfered;
            diagSilenced += silencedOut;
            diagFailed += normal - normalOk; diagUnplayed += unplayed; diagPlayed += playedFail; diagWide += wide; diagStall += stall; diagRxLate += rxl;
            // APR-005: zeros in place of a lost block are not the sender's sound,
            // even where the 256 frames around them are still identified.
            // Counted from Recover to Stop: with injected faults or a participant
            // changed on the way they do not belong to this window, and the
            // delivery is that of the identified blocks alone (`loss` lines: all).
            const bool counted = countsStrict && !faultMode;
            const U zeroed = counted ? o1.zeroed - o0.zeroed : 0, sound = counted ? o1.played - o0.played : 0;
            const double original = zeroed + sound ? 100.0 * double(sound) / double(zeroed + sound) : 0.0;
            const double identified = normal ? 100.0 * double(normalOk) / double(normal) : 0.0;
            const double delivery = counted ? std::min(identified, original) : identified;
            if (counted) std::printf("original%s %s->%s identified_pct=%.3f original_pct=%.3f zeroed_ms=%.1f\n", label, S[std::size_t(j)].name.c_str(), s.name.c_str(), identified, original, double(zeroed) / 48);
            else std::printf("original%s %s->%s identified_pct=%.3f original_pct=NA\n", label, S[std::size_t(j)].name.c_str(), s.name.c_str(), identified);
            const double raw = normal + interfered ? 100.0 * double(normalOk) / double(normal + interfered) : 0;
            worstRaw = std::min(worstRaw, raw);
            auto& L = lat[q];
            timedDirections += !L.empty();
            std::printf("coverage%s %s->%s planned=%llu identified_all=%llu capture_missing=%llu raw_normal_pct=%.4f adjusted_normal_pct=%.4f latency_status=%s\n",
                        label, S[std::size_t(j)].name.c_str(), s.name.c_str(), (ull)expected, (ull)(r.checked - r.failed),
                        (ull)r.missingCapture, raw, delivery, L.empty() ? "NA" : "ok");
            std::sort(L.begin(), L.end());
            allLat.insert(allLat.end(), L.begin(), L.end());
            const U aheadN = o1.aheadN - o0.aheadN;
            // Silence of a faulted pair beyond the faults themselves (drop / hold).
            double extra = 0;
            if (fb && faultMode != 3) {
                U nf = 0;
                for (const auto& f : faults) nf += f.listener == i && f.sender == j;
                extra = (double(fFailed) * 256 / 48.0 - double(nf) * faultMs) / double(std::max<U>(1, nf));
                faultSilenceSum += extra;
                faultSilenceMax = std::max(faultSilenceMax, extra);
                ++faultPairs;
            }
            std::printf("pair%s %s->%s slot=%d blocks=%llu identified=%llu delivery_pct=%.3f corr_min=%.3f lag_range=%ld..%ld lag_end=%ld "
                        "reacquired=%llu gain=%.3f latency_n=%zu latency_ms_p50=%.3f p95=%.3f p99=%.3f max=%.3f min=%.3f "
                        "slot_not_ready_after=%llu slot_missing_after=%llu slot_rx_late_after=%llu slot_busy_after=%llu "
                        "slot_overflow_after=%llu queue_ahead_mean_after=%.1f queue_ahead_min_run=%llu queue_ahead_max_run=%llu "
                        "fault_blocks=%llu fault_failed=%llu extra_silence_ms_per_fault=%.1f gaps=%llu starves=%llu resumes=%llu resets=%llu "
                        "stale_resets=%llu recover_ticks_mean=%.1f recover_ticks_max=%llu outage_ticks_max=%llu concealed=%llu "
                        "aoo_lost=%llu aoo_stop=%llu aoo_play=%llu held_blocks=%llu resyncs=%llu fault_dropped=%llu fault_held=%llu interfered=%llu failed_output_silenced=%llu failed_unplayed=%llu failed_played=%llu failed_all_senders=%llu "
                        "failed_near_stall=%llu failed_near_rx_late=%llu\n",
                        label, S[std::size_t(j)].name.c_str(), s.name.c_str(), slot, (ull)normal, (ull)normalOk, delivery, r.corrMin,
                        r.lagMin < 0 ? -1L : long(r.lagMin + off), r.lagMax < 0 ? -1L : long(r.lagMax + off),
                        r.lagEnd < 0 ? -1L : long(r.lagEnd + off), (ull)r.reacquired, r.gM, L.size(), pct(L, 0.5), pct(L, 0.95), pct(L, 0.99),
                        L.empty() ? measure::Summary::unavailable : L.back(), L.empty() ? measure::Summary::unavailable : L.front(), (ull)(o1.notReady - o0.notReady),
                        (ull)(o1.missing - o0.missing), (ull)(o1.late - o0.late), (ull)(o1.busy - o0.busy),
                        (ull)(o1.overflow - o0.overflow), aheadN ? double(o1.aheadSum - o0.aheadSum) / double(aheadN) : 0.0,
                        (ull)(p.aheadMin.load() == ~U(0) ? 0 : p.aheadMin.load()), (ull)p.aheadMax.load(), (ull)fb, (ull)fFailed,
                        extra, (ull)p.gaps.load(), (ull)p.starves.load(), (ull)p.resumes.load(), (ull)p.resets.load(),
                        (ull)p.staleResets.load(), p.recoverN ? double(p.recoverTicksSum.load()) / double(p.recoverN.load()) : 0.0,
                        (ull)p.recoverTicksMax.load(), (ull)p.outageTicksMax.load(), (ull)p.framesConcealed.load(),
                        (ull)p.aooLost.load(), (ull)p.aooStop.load(), (ull)p.aooPlay.load(), (ull)p.heldBlocks.load(),
                        (ull)p.resyncs.load(), (ull)p.faultDropped.load(), (ull)p.faultHeld.load(), (ull)interfered, (ull)silencedOut, (ull)unplayed, (ull)playedFail,
                        (ull)wide, (ull)stall, (ull)rxl);
            // 4.5.5f: latency median per window; growth = the largest rise of
            // a window median above an earlier one (a drained excess is a fall).
            {
                const U W = U(std::max(1.0, winS) * 48000);
                std::map<U, std::vector<double>> win;
                for (const auto& [f, v] : latAt[q]) win[f / W].push_back(v);
                double lo = 1e300, growth = 0;
                unsigned validWindows = 0;
                std::string meds;
                for (auto& [k, v] : win) {
                    if (v.size() < 20) continue;
                    std::sort(v.begin(), v.end());
                    ++validWindows;
                    const double m = pct(v, 0.5);
                    lo = std::min(lo, m);
                    growth = std::max(growth, m - lo);
                    char b[32];
                    std::snprintf(b, sizeof b, "%s%.2f", meds.empty() ? "" : ",", m);
                    meds += b;
                }
                if (validWindows < 2) {
                    growth = measure::Summary::unavailable;
                    if (growthLimit > 0) peerOk = false;
                } else ++growingDirections;
                std::printf("pairwin%s %s->%s win_s=%g medians_ms=%s growth_ms=%.3f corr_max_ppm=%.1f corr_ppm_end=%.1f guard_acts=%llu start_trims=%llu "
                            "refills=%llu false_gaps=%llu given_up=%llu excess_drops=%llu corr_ticks=%llu fill_mean=%.3f occ_ref=%llu\n",
                            label, S[std::size_t(j)].name.c_str(), s.name.c_str(), winS, meds.c_str(), growth,
                            double(p.corrMaxMilliPpm.load()) / 1000, double(p.corrMilliPpm.load()) / 1000, (ull)p.guardActs.load(), (ull)p.startTrims.load(), (ull)p.refills.load(), (ull)p.falseGaps.load(), (ull)p.givenUp.load(),
                            (ull)p.excessDrops.load(), (ull)p.corrTicks.load(),
                            p.fillN ? double(p.fillSum.load()) / 1000 / double(p.fillN.load()) : 0.0, (ull)p.occRef.load());
                growthMax = std::max(growthMax, growth);
                excessDropsAll += p.excessDrops.load();
                {   // BL-025, from Recover to Stop; the latency: of this window
                    playing::Breaks br;
                    for (const auto& x : s.outages.v) if (x.who == s.who[std::size_t(j)]) br.add(x, 1.0 / 48);
                    std::printf("quality%s %s->%s %s latency_ms_p50=%s p95=%s p99=%s growth_ms=%s latency_kind=virtual_devices\n", label, S[std::size_t(j)].name.c_str(), s.name.c_str(),
                                playing::soundText(s.heard[std::size_t(j)], br, 48000).c_str(), playing::number(pct(L, 0.5), 2).c_str(), playing::number(pct(L, 0.95), 2).c_str(),
                                playing::number(pct(L, 0.99), 2).c_str(), playing::number(growth, 2).c_str());
                }
                if (growthLimit > 0 && growth > growthLimit) peerOk = false;
            }
            worstDelivery = std::min(worstDelivery, delivery);
            if (!L.empty()) latMaxAll = std::max(latMaxAll, L.back());
            peerOk &= normal > 0 && delivery >= 99.9 && !L.empty();
            peerStrict &= normal > 0 && normalOk == normal && !zeroed;
            if (countsStrict) peerStrict &= o1.notReady == o0.notReady && o1.missing == o0.missing && o1.late == o0.late;
        }
    };

    const U endF = U((seconds - 2) * 48000);
    for (int i = 0; i < engines; ++i) {
        auto& s = S[std::size_t(i)];
        if (churn && i == leaver) continue;  // left at 11 s: its output is not judged
        const auto& st = s.eng->stats();
        const U locked = s.atStop.silenced - s.atOpen.silenced;
        const U nrAfter = s.atStop.notReady - s.atOpen.notReady, missAfter = s.atStop.missing - s.atOpen.missing;
        const U txLateAfter = s.atStop.txLate - s.atOpen.txLate, rxLateAfter = s.atStop.rxLate - s.atOpen.rxLate;
        const U ioErr = s.eng->txPort().errors + s.eng->rxPort().errors;
        const double txKbps = double(s.eng->txPort().sentBytes + s.eng->rxPort().sentBytes) * 8 / 1000 / wall;
        const double rxKbps = double(s.eng->txPort().receivedBytes + s.eng->rxPort().receivedBytes) * 8 / 1000 / wall;
        std::printf("peer=%s recover=%d stop_ack=%d callbacks=%llu silenced_after_recover=%llu not_ready_after=%llu missing_after=%llu "
                    "tx_late_after=%llu rx_late_after=%llu tx_blocks=%llu tx_enqueue_fail=%llu tx_unknown=%llu rx_ticks=%llu "
                    "rx_unknown=%llu rx_wake_late_max_us=%llu rx_wake_late_ticks=%llu rx_tick_mean_us=%.1f rx_tick_max_us=%llu "
                    "clock_ppm=%.2f clock_steps=%llu over_ceiling=%llu nonzero_after_stop=%llu peak=%g sim_late=%llu net_tx_kbps=%.1f "
                    "net_rx_kbps=%.1f udp_tx=%u udp_rx=%u io_errors=%llu trace_lost=%llu tx_late_sent=%llu tx_late_max_us=%llu\n",
                    s.name.c_str(), s.applied, s.stopAck, (ull)st.callbacks.load(), (ull)locked, (ull)nrAfter, (ull)missAfter,
                    (ull)txLateAfter, (ull)rxLateAfter, (ull)st.txBlocks.load(), (ull)st.txEnqueueFail.load(),
                    (ull)st.txUnknown.load(), (ull)st.rxTicks.load(), (ull)st.rxUnknown.load(), (ull)st.rxWakeLateMaxUs.load(),
                    (ull)st.rxWakeLateTicks.load(), st.rxTicks ? double(st.rxTickSumUs.load()) / double(st.rxTicks.load()) : 0.0,
                    (ull)st.rxTickMaxUs.load(), (s.eng->rxClock().rate() / 48000 - 1) * 1e6, (ull)st.clockSteps.load(),
                    (ull)s.dev->overCeiling.load(), (ull)s.nonZeroAfterStop, double(s.dev->peak.load()), (ull)s.dev->late.load(),
                    txKbps, rxKbps, s.eng->txPort().sent, s.eng->rxPort().received, (ull)ioErr, (ull)s.tr.lost(),
                    (ull)st.txLateSent.load(), (ull)st.txLateMaxUs.load());
        // BL-001 / BL-003 (two participants: the one sender's stalls are shown too)
        silence::print(s.name.c_str(), s.ends, s.tr.output, U(9.5 * 48000), endF, *s.streamLog, s.tr,
                       engines == 2 ? &S[std::size_t(1 - i)].tr : nullptr, t0);
        silence::print(s.name.c_str(), s.outages);
        silence::margins(s.name.c_str(), *s.eng);
        silence::losses(s.name.c_str(), *s.eng);
        // 4.5.5f CP8: the virtual device's own wake (entry after its due time)
        // apart from the engine's time in render.
        const U cb = s.dev->callbacks.load();
        std::printf("vdev peer=%s callbacks=%llu reanchors=%llu entry_late_max_us=%llu entry_late_over_2ms=%llu render_mean_us=%.1f render_max_us=%llu\n",
                    s.name.c_str(), (ull)cb, (ull)s.dev->late.load(), (ull)s.dev->entryLateMaxUs.load(), (ull)s.dev->entryLate2ms.load(),
                    cb ? double(s.dev->renderSumUs.load()) / double(cb) : 0.0, (ull)s.dev->renderMaxUs.load());
        // APR-002: a held outage is an outage: it fails as the lock it replaces did.
        bool peerOk = s.applied && s.stopAck && locked == 0 && s.ends.holds == 0 && s.dev->overCeiling == 0 && s.nonZeroAfterStop == 0 &&
                      s.tr.lost() == 0 && ioErr == 0 && st.txEnqueueFail == 0;
        bool peerStrict = !faultMode && !churn ? nrAfter == 0 && missAfter == 0 && txLateAfter == 0 && rxLateAfter == 0 : true;
        if (!churn) {
            std::vector<int> who;
            for (int j = 0; j < n; ++j) if (j != i) who.push_back(j);
            window(i, "", U(9.5 * 48000), endF, who, {i}, peerOk, peerStrict, !faultMode);
        } else if (i == comer) {  // the newcomer: every continuing participant from 13.5 s
            std::vector<int> who;
            for (int j = 0; j < n - 1; ++j) who.push_back(j);
            window(i, "_after", frameAt(s.tr.log[trace::handoff], t0 + 13500000), endF, who, {i, leaver}, peerOk, peerStrict, false);
        } else {  // continuing: before the leave with the leaver; after the join with the newcomer
            std::vector<int> before, after;
            for (int j = 0; j < n; ++j) if (j != i) before.push_back(j);
            for (int j = 0; j < n - 1; ++j) if (j != i) after.push_back(j);
            after.push_back(comer);
            const U a1 = frameAt(s.tr.log[trace::handoff], t0 + 10900000);
            const U b0 = frameAt(s.tr.log[trace::handoff], t0 + 13500000);
            window(i, "_before", U(9.5 * 48000), a1, before, {i}, peerOk, peerStrict, false);
            // the leaver is a negative control after it left (its slot reused by the newcomer)
            window(i, "_after", b0, endF, after, {i, leaver}, peerOk, peerStrict, false);
            const int slot = s.slotOf[std::size_t(comer)];
            std::printf("churn_listener=%s newcomer_slot=%d leaver_slot=%d slot_state=%s slot_renewals=%llu\n", s.name.c_str(), slot,
                        s.slotOf[std::size_t(leaver)], slot >= 0 ? streamStateName(s.eng->peerStream(unsigned(slot))) : "none",
                        slot >= 0 ? (ull)s.eng->session().renewals(unsigned(slot)) : 0ull);
            peerOk &= slot >= 0 && slot == s.slotOf[std::size_t(leaver)];
        }
        std::printf("verdict peer=%s %s strict=%s\n", s.name.c_str(), peerOk ? "PASS" : "FAIL", peerOk && peerStrict ? "PASS" : "FAIL");
        ok &= peerOk;
        strict &= peerOk && peerStrict;
    }
    std::sort(allLat.begin(), allLat.end());
    std::printf("diag normal_failed=%llu engine_unplayed=%llu played_unidentified=%llu all_senders_same_block=%llu near_device_stall=%llu "
                "near_rx_late=%llu others_interfered=%llu output_silenced=%llu\n",
                (ull)diagFailed, (ull)diagUnplayed, (ull)diagPlayed, (ull)diagWide, (ull)diagStall, (ull)diagRxLate, (ull)diagInterfered, (ull)diagSilenced);
    if (faultMode)
        std::printf("faults count=%zu faulted_pairs=%llu extra_silence_ms_per_fault_mean=%.1f max=%.1f\n", faults.size(), (ull)faultPairs,
                    faultPairs ? faultSilenceSum / double(faultPairs) : 0.0, faultSilenceMax);
    if (allLat.empty()) latMaxAll = measure::Summary::unavailable;
    if (!growingDirections) growthMax = measure::Summary::unavailable;
    std::printf("coverage_total planned=%llu identified_all=%llu missing_capture=%llu mask_unknown=%llu raw_worst_pct=%.4f timed_directions=%u latency_status=%s\n",
                (ull)planned, (ull)matched, (ull)captureMissing, (ull)uncovered, worstRaw, timedDirections, allLat.empty() ? "NA" : "available");
    std::printf("summary participants=%d directions=%d delivery_pct_worst=%.3f latency_ms_all_p50=%.3f p95=%.3f p99=%.3f max=%.3f "
                "cpu_pct=%.2f peak_rss_kb=%ld latency_growth_ms_max=%.3f excess_drops=%llu\n",
                n, n * (n - 1), worstDelivery, pct(allLat, 0.5), pct(allLat, 0.95), pct(allLat, 0.99), latMaxAll, cpuPct, peakKb, growthMax,
                (ull)excessDropsAll);
    std::printf("verdict %s strict=%s\n", ok ? "PASS" : "FAIL", strict ? "PASS" : "FAIL");
    return ok ? 0 : 3;
}
