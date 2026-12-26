// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5j CP6: the P2 engine through the PCM bridge, against the same
// engine on a direct device. Linux/Windows research fixture: loopback UDP
// only, no audio device, nothing played.
//
//   p2bridge --allow-loopback-and-recover SECONDS mode=bridge|direct [key=value ...]
//     block=256 lead=2 aoo_ms=10 daw=256 sizes_b=256 margin=0 amp=0.1 monitor=0 axis=body
//   axis=body|daw (4.5.5j.1): the engine's device time axis is the body's
//   processing time of each record (4.5.5j) or the DAW's callback entry time.
//   wake=poll|event|hybrid (4.5.5j.1 CP3): the body thread's wait (HostBackend WakeMode).
//   daw_sizes=a,b,.. daw_ppm=X body_jitter_us=U body_jitter_every=N: variable DAW
//   callbacks, DAW clock offset, injected late body wake-ups (time-axis tests).
//   b_retry_ms=500 (mode=body): the virtual peer's Recover retry period.
//
// Peer A is the JamRoom body. mode=bridge: A's device is HostBackend; a mock
// DAW thread (its own shared memory mapping, as a separate process would)
// calls BridgeClient::process every `daw` frames on the wall clock, with the
// identification input on both channels. mode=direct: A's device is the
// virtual device (SimDevice) at `daw` frames, as p2dev. Peer B is always a
// virtual device. Recover (explicit, scripted) at 8 s, emergency Stop at
// SECONDS-1.
//
// Measured, both modes on the same axis (device callback entry -> device
// output handed over):
//   e2e a->b  A's input (bridge: the DAW's input at the plugin call) to B's output
//   e2e b->a  B's input to A's output (bridge: the DAW's output after the plugin)
//   self a->a A's own input in A's output (remote part; monitor=0): must not be identified
//   self b->b B's input in B's output (no re-send of received PCM): must not be identified
//
// Exit: 0 all checks held; 3 a check failed; 2 setup error.
//
//   p2bridge --allow-loopback-and-recover SECONDS mode=body [block= lead= aoo_ms= tone_hz=440 amp=0.1]
//
// mode=body: for a real DAW (docs/DAW_TEST_GUIDE_KO.md). No mock DAW: the
// body waits for the JamRoom Bridge plugin, opens peer A on it (output
// locked), and applies the plugin's Stop (emergency stop) and Recover
// (explicit Recover, then send on) buttons. Peer B (loopback, in this
// process) sends a quiet test tone (right channel inverted) and reports the
// level it receives from the DAW. On a bridge fault the body closes A and
// reopens it locked when the plugin is back. One status line per second.
// Nothing is resumed without a Recover pressed in the plugin.
#include "P2Engine.hpp"
#include "Measure.hpp"
#include "PlayingQuality.hpp"
#include "SilenceReport.hpp"
#include "bridge/HostBackend.hpp"
#include "device/SimDevice.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <string>
#ifdef _WIN32
#include <process.h>
#include <winsock2.h>
#include "WinTimer.hpp"
#include <avrt.h>
#else
#include <unistd.h>
#endif

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
namespace eng = jamroom::audio::windows_lab::engine;
namespace br = jamroom::bridge;
namespace wl = jamroom::audio::windows_lab;
using U = std::uint64_t;

// Bounded analysis time: a signal that is absent (a failed run) is reported
// as unidentified instead of costing minutes of full lag searches.
static constexpr U kSearchCap = 64;

// Short waits: the body's poll and the mock DAW's pacing. Windows: the
// high-resolution waitable timer (std::this_thread::sleep_for rounds up to
// the 1 ms tick or worse).
static void napUs(U us) {
#ifdef _WIN32
    wintimer::timerSleepUs(us);
#else
    std::this_thread::sleep_for(std::chrono::microseconds(us));
#endif
}
static void napThunk(void*, U us) { napUs(us); }
// 4.5.5j.1 fault injection for the time-axis comparison: every `every`-th
// body poll sleep also waits `us` more (a late body wake-up; the records of
// that time are then handled back to back). Deterministic.
struct Jitter { U us{}, every{}, n{}; };
static void jitterThunk(void* d, U us) {
    auto* j = static_cast<Jitter*>(d);
    napUs(us);
    if (j->every && ++j->n % j->every == 0) napUs(j->us);
}
// The body's bridge thread (and the mock DAW's audio thread) in the Windows
// "Pro Audio" scheduling class, as a DAW's audio thread would be.
static void proAudio(void*) {
#ifdef _WIN32
    DWORD task = 0;
    AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
#endif
}

static std::vector<unsigned> sizesOf(const std::string& s) {
    std::vector<unsigned> v;
    std::stringstream in(s);
    std::string item;
    while (std::getline(in, item, ',')) v.push_back(unsigned(std::atoi(item.c_str())));
    return v;
}

// The mock DAW: one audio thread calling the plugin's process() on schedule.
struct MockDaw {
    br::SharedRegion map;
    std::unique_ptr<br::BridgeClient> plugin;
    trace::Trace tr;  // ring = DAW input (a frame, b frames), handoff + output = DAW output
    std::atomic<bool> run{false};
    std::thread th;
    unsigned block{};
    std::vector<unsigned> sizes;  // call sizes, cycled (4.5.5j.1: variable callbacks); default {block}
    double ppm{};                 // the DAW's clock vs the steady clock (+: fast)
    U seed{};
    float amp{};
    U lateCalls{}, calls{};
    U missedCalls{};  // calls that ended after their own block period: a real device would have dropped out, bridge or not
    U markFrame{};  // the DAW frame of the mark (read after stop())
    std::atomic<bool> afterStop{false};
    // Measurement axis: the DAW runs before the peers open. Its input is
    // silent and nothing is traced until `mark` (set when A has opened); the
    // traced frame index counts from there, like a device opened then.
    std::atomic<bool> mark{false};
    std::atomic<U> nonZeroAfterStop{0};
    std::atomic<float> peak{0.f};
    std::atomic<U> overCeiling{0};

    bool start(const std::string& name, unsigned b, U sd, float a, bool monitor, double seconds) {
        if (!map.open(name)) return false;
        plugin = std::make_unique<br::BridgeClient>(map.get(), 0xDA0001);
        plugin->setWakeHandle(map.wakeHandle());
        plugin->setMonitorInput(monitor);
        if (sizes.empty()) sizes = {b};
        for (unsigned v : sizes) b = std::max(b, v);  // the plugin's maximum block
        block = b;
        seed = sd;
        amp = a;
        tr.reserve(seconds + 1, b);
        if (!plugin->activate(48000, int(b), 2, true)) return false;
        run.store(true);
        th = std::thread([this] { loop(); });
        return true;
    }
    void loop() {
        proAudio(nullptr);
        std::vector<float> inL(block), inR(block), outL(block), outR(block);
        // Exactly 48 kHz on the steady clock (an integer period would run the
        // DAW tens of ppm fast; the engine corrects drift, but this bench
        // compares the bridge, not drift correction), or off by `ppm`.
        const double usPerFrame = 1e6 / 48000.0 * (1.0 - ppm * 1e-6);
        const U start = br::nowUs() + 2000;
        U next = start, f = 0, f0 = 0;
        bool marked = false;
        std::size_t si = 0;
        while (run.load(std::memory_order_relaxed)) {
            const unsigned n = sizes[si++ % sizes.size()];
            const double periodUs = double(n) * usPerFrame;
            while (br::nowUs() + 1200 < next) napUs(500);
            while (br::nowUs() < next) {}
            const U entry = br::nowUs();
            if (double(entry) > double(next) + periodUs / 2) ++lateCalls;
            if (!marked && mark.load(std::memory_order_acquire)) { marked = true; f0 = f; markFrame = f; }
            const U g = f - f0;  // traced frame
            for (unsigned i = 0; i < n; ++i) inL[i] = inR[i] = marked ? trace::ident(seed, g + i, amp) : 0.f;
            if (marked) tr.log[trace::ring].add(trace::nowNs(), g, n);  // the DAW input at the plugin call
            const float* ins[2]{inL.data(), inR.data()};
            float* outs[2]{outL.data(), outR.data()};
            plugin->process(ins, 2, outs, 2, int(n));
            if (double(br::nowUs()) > double(next) + periodUs) ++missedCalls;
            float pk = 0;
            U nz = 0, over = 0;
            for (unsigned i = 0; i < n; ++i) {
                const float a = std::max(std::fabs(outL[i]), std::fabs(outR[i]));
                pk = std::max(pk, a);
                nz += a != 0.f;
                over += a > 0.5f + 1e-6f;
            }
            if (pk > peak.load(std::memory_order_relaxed)) peak.store(pk, std::memory_order_relaxed);
            if (over) overCeiling.fetch_add(over, std::memory_order_relaxed);
            if (afterStop.load(std::memory_order_relaxed)) nonZeroAfterStop.fetch_add(nz, std::memory_order_relaxed);
            if (marked) {
                const auto at = tr.output.add(outL.data(), n, 0.5f, outR.data());
                tr.log[trace::handoff].add(trace::nowNs(), g, at);
            }
            f += n;
            ++calls;
            next = start + U(double(f) * usPerFrame);
        }
    }
    void stop() {
        run.store(false);
        if (th.joinable()) th.join();
        if (plugin) plugin->deactivate();
    }
};

struct Side {
    const char* name{};
    std::unique_ptr<eng::SimDevice> dev;
    std::unique_ptr<br::HostBackend> host;
    std::unique_ptr<P2Engine> eng;
    trace::Trace tr;
    bool requested{}, applied{}, stopAck{};
    std::unique_ptr<StreamLog> streamLog;  // BL-001
    silence::Ends ends;
    silence::Outages outages;  // BL-010
    playing::Listening heard;  // BL-025
    U silencedAtOpen{}, silencedAtStop{}, notReadyAtOpen{}, notReadyAtStop{}, missingAtOpen{}, missingAtStop{}, zeroedAtOpen{}, zeroedAtStop{};
};

// 4.5.5j.1 CP2: the Recover sequence as timed events. abs_us is the
// system-wide monotonic clock shared with the plugin's process
// (PcmBridge nowUs), so a host's own log lines can be placed on it.
static const char* reasonName(Reason r) {
    switch (r) {
        case Reason::none: return "none";
        case Reason::staleAuthority: return "stale_authority";
        case Reason::duplicate: return "duplicate";
        case Reason::badValue: return "bad_value";
        case Reason::queueFull: return "queue_full";
        case Reason::resultsFull: return "results_full";
        case Reason::expired: return "expired";
        case Reason::staleSource: return "stale_source";
        case Reason::unsafeRevision: return "unsafe_revision";
        case Reason::outputUnavailable: return "output_unavailable";
        case Reason::streamNotReady: return "stream_not_ready";
    }
    return "?";
}
static void event(U t0, const char* what, const char* detail = "") {
    const U now = br::nowUs();
    std::printf("event t_ms=%.3f abs_us=%llu %s %s\n", double(now - t0) / 1e3, (unsigned long long)now, what, detail);
    std::fflush(stdout);
}

static int runBody(const P2Config& cfg, double seconds, double toneHz, float amp, bool dawAxis, U bRetryUs, br::WakeMode wake) {
    const U seeds[2]{1001, 2002};
    br::SharedRegion map;
    if (!map.open(br::defaultName())) { std::fprintf(stderr, "shared memory\n"); return 2; }
    Side A, B;
    A.name = "a";
    B.name = "b";
    br::HostOptions o;
    o.dawTime = dawAxis;
    o.wake = wake;
    o.wakeHandle = map.wakeHandle();
    o.sleepUs = napThunk;
    o.threadInit = proAudio;
    A.host = std::make_unique<br::HostBackend>(map.get(), o);
    B.dev = std::make_unique<eng::SimDevice>(std::vector<unsigned>{unsigned(cfg.block)});
    B.dev->setInput(1, toneHz, amp, 0);
    for (int i = 0; i < 2; ++i) {
        auto& s = i == 0 ? A : B;
        P2Config c = cfg;
        c.seed = seeds[i];
        c.input = InputSource::device;
        DeviceBackend& backend = i == 0 ? static_cast<DeviceBackend&>(*A.host) : static_cast<DeviceBackend&>(*B.dev);
#ifdef _WIN32
        s.eng = std::make_unique<P2Engine>(backend, c, MonotonicClock{nullptr, steadyUs}, Sleeper{nullptr, wintimer::winSleep});
#else
        s.eng = std::make_unique<P2Engine>(backend, c);
#endif
    }
    // BL-026: A's stream interruptions and the reason its output ended (report only).
    StreamLog aLog(4096);
    std::size_t aLogSeen = 0;
    U aEndSeen = 0;
    A.eng->setStreamLog(&aLog);
    if (!A.eng->connect(*B.eng) || !B.eng->connect(*A.eng)) { std::fprintf(stderr, "loopback setup failed\n"); return 2; }
    if (B.eng->open(DeviceRequest{"virtual", 48000, 0, 0, 1, 0, ""}) != OpenError::none) { std::fprintf(stderr, "peer b\n"); return 2; }
    B.eng->start();
    std::printf("body waiting for the JamRoom Bridge plugin (48 kHz, blocks up to 1024)\n");
    std::fflush(stdout);
    const U t0 = steadyUs(nullptr), t0Abs = br::nowUs();
    bool aOpen = false, bApplied = false, bPending = false, aAppliedSeen = false;
    U aPlayedAtApply = 0;
    struct { bool bArr, bPlay, aArr, aPlay, aOut; } seen{};
    U bRecoverId = 0, bNextTry = 0;
    U nextLine = t0, cmd = 10, recoverId = 0;
    br::Refusal lastRefusal = br::Refusal::none;
    while (double(steadyUs(nullptr) - t0) / 1e6 < seconds) {
        B.eng->heartbeat();
        B.eng->service();
        Result r{};
        while (B.eng->poll(r))
            if (r.command.id == bRecoverId && r.outcome != Outcome::accepted) {
                if (r.outcome == Outcome::applied) bApplied = B.eng->enableSend();
                bPending = false;
                char d[96];
                std::snprintf(d, sizeof d, "id=%llu outcome=%s reason=%s send=%d", (unsigned long long)r.command.id,
                              r.outcome == Outcome::applied ? "applied" : "rejected", reasonName(r.reason), int(bApplied));
                event(t0Abs, "peer_b_recover_result", d);
            }
        // First signs of each stream (A: B's PCM to the DAW; B: A's PCM from the DAW).
        if (aOpen) {
            const auto& pa = A.eng->peerStats(0);
            const auto& pb = B.eng->peerStats(0);
                        if (!seen.bArr && pb.arrivals.load()) { seen.bArr = true; event(t0Abs, "peer_b_first_arrival_from_a"); }
            if (!seen.bPlay && pb.playing.load()) { seen.bPlay = true; event(t0Abs, "peer_b_stream_playing"); }
            if (!seen.aArr && pa.arrivals.load()) { seen.aArr = true; event(t0Abs, "a_first_arrival_from_b"); }
            if (!seen.aPlay && pa.playing.load()) { seen.aPlay = true; event(t0Abs, "a_stream_playing"); }
            if (recoverId && !seen.aOut && pa.framesPlayed.load() > aPlayedAtApply && aAppliedSeen) {
                seen.aOut = true;
                event(t0Abs, "a_first_remote_frames_to_daw");
            }
        }
        for (const std::size_t n = aLog.n.load(std::memory_order_acquire); aLogSeen < n; ++aLogSeen) {
            const auto& g = aLog.v[aLogSeen];
            if (g.from == g.to) continue;
            char d[192];
            std::snprintf(d, sizeof d, "from=%s to=%s tick=%llu at_ms=%.1f arrived=%u since_arrival_ms=%.2f wake_late_ms=%.2f fill=%.3f corr_ppm=%.1f",
                          streamStateName(g.from), streamStateName(g.to), (unsigned long long)g.tick, (double(g.us) - double(t0)) / 1e3, g.arrived,
                          g.sinceArrivalUs == ~U(0) ? -1.0 : double(g.sinceArrivalUs) / 1e3, double(g.wakeLateUs) / 1e3, double(g.fill), g.corrPpm);
            event(t0Abs, "a_stream", d);
        }
        if (const auto x = silence::ends(*A.eng); x.last != wl::OutputEnd::none && x.us != aEndSeen) {
            aEndSeen = x.us;
            char d[96];
            std::snprintf(d, sizeof d, "reason=%s at_ms=%.1f frame=%llu", wl::outputEndName(x.last), (double(x.us) - double(t0)) / 1e3, (unsigned long long)x.frame);
            event(t0Abs, "a_output_ended", d);
        }
        if (!aOpen) {
            if (!A.host->outputs().empty()) {
                const auto e = A.eng->open(DeviceRequest{br::HostBackend::kName, 48000, 0, 0, int(cfg.sendChannels), 0, ""});
                if (e == OpenError::none) {
                    A.eng->start();
                    aOpen = true;
                    unsigned st = 0, rc = 0;
                    A.host->takeRequests(st, rc);  // baseline: earlier presses do nothing
                    std::printf("bridge_open rate=48000 daw_max_block=%u bridge_latency_frames=%u output=locked (press Recover in the plugin)\n",
                                map.get()->pluginMaxBlock.load(), A.host->latencyFrames());
                    event(t0Abs, "a_open");
                    lastRefusal = br::Refusal::none;
                } else if (A.host->refusal() != lastRefusal) {
                    lastRefusal = A.host->refusal();
                    std::printf("bridge_refused reason=%s rate=%u\n", br::refusalName(lastRefusal), A.host->refusedRate());
                }
            }
        } else {
            A.eng->heartbeat();
            if (A.eng->service() == DeviceState::faulted) {
                const auto f = A.eng->session().fault();
                std::printf("bridge_fault reason=%s stall=%s -> closed; reopens locked when the plugin is back\n",
                            eng::faultName(f), br::stallName(A.host->stallCause()));
                A.host->publishOutputOn(false);
                A.eng->close();
                aOpen = false;
                bApplied = false;  // B lost A's stream: recovered again when A is back
                seen = {};
                aAppliedSeen = false;
                recoverId = 0;
            } else {
                unsigned stops = 0, recovers = 0;
                A.host->takeRequests(stops, recovers);
                if (stops) {
                    std::printf("plugin_stop -> emergency_stop=%d\n", int(A.eng->emergencyStop()));
                    A.host->publishOutputOn(false);
                }
                                if (recovers) {
                    event(t0Abs, "plugin_recover_seen");
                    recoverId = ++cmd;
                    const auto res = A.eng->submitRecover(recoverId);
                    char d[64];
                    std::snprintf(d, sizeof d, "outcome=%s reason=%s", res.outcome == Outcome::accepted ? "accepted" : "rejected", reasonName(res.reason));
                    event(t0Abs, "a_recover_submitted", d);
                    std::printf("plugin_recover -> %s\n", res.outcome == Outcome::accepted ? "accepted" : "rejected");
                }
                Result ra{};
                while (A.eng->poll(ra))
                    if (ra.command.id == recoverId && ra.outcome != Outcome::accepted) {
                        if (ra.outcome == Outcome::applied) {
                            aPlayedAtApply = A.eng->peerStats(0).framesPlayed.load();
                            aAppliedSeen = true;
                            const int send = int(A.eng->enableSend());
                            char d[64];
                            std::snprintf(d, sizeof d, "send=%d", send);
                            event(t0Abs, "a_recover_applied", d);
                            std::printf("recover_applied send=%d\n", send);
                            A.host->publishOutputOn(true);
                        } else {
                            char d[64];
                            std::snprintf(d, sizeof d, "reason=%s", reasonName(ra.reason));
                            event(t0Abs, "a_recover_rejected", d);
                        }
                    }
            }
        }
        // The virtual peer is this harness's own (it plays nowhere): its
        // Recover needs A's stream, so it is asked while A is open, with a new
        // id every 500 ms until applied, and again after A reopens.
        if (aOpen && !bApplied && !bPending && steadyUs(nullptr) >= bNextTry) {
            bRecoverId = ++cmd;
            const auto res = B.eng->submitRecover(bRecoverId);
            bPending = res.outcome == Outcome::accepted;
            bNextTry = steadyUs(nullptr) + bRetryUs;
            char d[96];
            std::snprintf(d, sizeof d, "id=%llu outcome=%s reason=%s", (unsigned long long)bRecoverId,
                          bPending ? "accepted" : "rejected", reasonName(res.reason));
            event(t0Abs, "peer_b_recover_submitted", d);
        }
        const U now = steadyUs(nullptr);
        if (now >= nextLine) {
            nextLine = now + 1000000;
            const auto* rg = map.get();
            std::printf("status t=%.0f open=%d peer_b=%d plugin_alive=%d records=%llu underruns=%llu overflows=%llu daw_peak_at_peer=%.4f\n",
                        double(now - t0) / 1e6, int(aOpen), int(bApplied), int(br::pluginAlive(*rg, br::nowUs())),
                        (unsigned long long)rg->hostRecords.load(), (unsigned long long)rg->downUnderrun.load(),
                        (unsigned long long)rg->upOverflow.load(), double(B.dev->peak.exchange(0.f)));
            std::fflush(stdout);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (aOpen) { A.eng->emergencyStop(); A.eng->close(); }
    B.eng->emergencyStop();
    B.eng->close();
    A.host->close();
    br::printUnderruns(*A.host, t0Abs);  // BL-002: every session of this body
    std::printf("body done\n");
    return 0;
}

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { std::fprintf(stderr, "winsock\n"); return 2; }
    const wintimer::TimerResolution timerResolution;
#endif
    if (argc < 4 || std::string(argv[1]) != "--allow-loopback-and-recover") {
        std::fprintf(stderr, "usage: p2bridge --allow-loopback-and-recover SECONDS mode=bridge|direct [key=value ...]\n");
        return 2;
    }
    const double seconds = std::atof(argv[2]);
    if (!(seconds >= 14 && seconds <= 3600)) { std::fprintf(stderr, "seconds 14..3600\n"); return 2; }
    P2Config cfg{};
    std::string mode, sb = "256";
    unsigned daw = 256, margin = 0;
    float amp = 0.1f;
    double toneHz = 440;
    bool monitor = false, dawAxis = false;
    std::vector<unsigned> dawSizes;
    double dawPpm = 0;
    U bRetryMs = 500;  // body mode: the virtual peer's Recover retry (test harness policy)
    br::WakeMode wake = br::WakeMode::poll;
    U guardUs = 300;
    Jitter jitter;
    for (int i = 3; i < argc; ++i)  // before the other keys, whatever the order
        if (std::string(argv[i]) == "legacy=1") cfg.previousDefaults();
    for (int i = 3; i < argc; ++i) {
        std::string kv = argv[i];
        const auto eq = kv.find('=');
        if (eq == std::string::npos) { std::fprintf(stderr, "bad %s\n", argv[i]); return 2; }
        const auto k = kv.substr(0, eq), v = kv.substr(eq + 1);
        if (k == "mode") mode = v;
        else if (k == "lead") cfg.lead = unsigned(std::atoi(v.c_str()));
        else if (k == "block") cfg.block = unsigned(std::atoi(v.c_str()));
        else if (k == "aoo_ms") cfg.aooBufferMs = std::atoi(v.c_str());
        else if (k == "daw") daw = unsigned(std::atoi(v.c_str()));
        else if (k == "sizes_b") sb = v;
        else if (k == "margin") margin = unsigned(std::atoi(v.c_str()));
        else if (k == "amp") amp = float(std::atof(v.c_str()));
        else if (k == "monitor") monitor = v == "1";
        else if (k == "tone_hz") toneHz = std::atof(v.c_str());
        else if (k == "axis" && (v == "body" || v == "daw")) dawAxis = v == "daw";
        else if (k == "daw_sizes") dawSizes = sizesOf(v);
        else if (k == "b_retry_ms") bRetryMs = U(std::atoll(v.c_str()));
        else if (k == "wake" && (v == "poll" || v == "event" || v == "hybrid"))
            wake = v == "poll" ? br::WakeMode::poll : v == "event" ? br::WakeMode::event : br::WakeMode::hybrid;
        else if (k == "guard_us") guardUs = U(std::atoll(v.c_str()));
        else if (k == "occ") cfg.occupancy.mode = std::atoi(v.c_str());  // 0 off, 1 guard (before APR-003), 3 measured dose (before APR-008), 5 goal and refill (default)
        else if (k == "hold_ms") cfg.recovery.supplyHoldMs = unsigned(std::atoi(v.c_str()));  // APR-002 research, 0: off
        else if (k == "skip") cfg.recovery.skipStall = v == "1";  // BL-022 research: after a stall of the own device go on with the sound of now
        else if (k == "stereo") cfg.sendChannels = v == "1" ? 2 : 1;  // BL-015: everyone sends two channels (the same signal on both)
        else if (k == "sinc") cfg.sincResampler = v == "1";  // BL-016 research
        else if (k == "conceal") cfg.recovery.conceal = v == "1";  // BL-014 research
        else if (k == "refill") cfg.steadyRefill = v == "1";  // BL-027 (default 1, APR-004): no false underrun while playing
        else if (k == "trim") cfg.trimStart = v == "1";  // BL-012 B3 research: drop a start surplus block while the output is locked
        else if (k == "legacy") {}  // 1: the defaults before APR-003 and APR-004 (applied above)
        else if (k == "resend") cfg.aooResendLimit = std::atoi(v.c_str());  // -2 (default, APR-005): wait for a lost block until it must play; -1: the rule before
        else if (k == "adapt") { if (!cfg.adaptive.set(v)) { std::fprintf(stderr, "adapt=0|1|low|balanced|stability\n"); return 2; } }  // BL-013 C2, C4 research
        else if (k == "slack_peer") cfg.slackPerPeer = v == "1";  // BL-012 B2 research: only the late participant waits
        else if (k == "slack") cfg.leadSlack = v == "1";  // BL-001 research: wait for late data inside the lead
        else if (k == "txlate") cfg.txLateBlocks = unsigned(std::atoi(v.c_str()));  // BL-019 research: periods past the deadline that keep their PCM
        else if (k == "daw_ppm") dawPpm = std::atof(v.c_str());
        else if (k == "body_jitter_us") jitter.us = U(std::atoll(v.c_str()));
        else if (k == "body_jitter_every") jitter.every = U(std::atoll(v.c_str()));
        else { std::fprintf(stderr, "unknown key %s\n", k.c_str()); return 2; }
    }
    if (mode != "bridge" && mode != "direct" && mode != "body") { std::fprintf(stderr, "mode=bridge|direct|body\n"); return 2; }
    if (mode != "body" && seconds > 660) { std::fprintf(stderr, "seconds 14..660 (bench)\n"); return 2; }
    if (!(amp > 0 && amp <= 0.25f) || daw < 16 || daw > 1024) { std::fprintf(stderr, "amp 0..0.25, daw 16..1024\n"); return 2; }
    const bool bridge = mode == "bridge";
    aoo_initialize();
    if (mode == "body") return runBody(cfg, seconds, toneHz, amp, dawAxis, bRetryMs * 1000, wake);
    const U seeds[2]{1001, 2002};
    // Destroyed last: the engines' sessions (HostBackend) and the DAW use the mappings.
    br::SharedRegion bodyMap;
    MockDaw dawSide;
    Side A, B;
    A.name = "a";
    B.name = "b";
    Side* S[2]{&A, &B};
#ifdef _WIN32
    const std::string shm = "jamroom-bridge-bench-" + std::to_string(_getpid());
#else
    const std::string shm = "jamroom-bridge-bench-" + std::to_string(getpid());
#endif
    if (bridge) {
        if (!bodyMap.open(shm)) { std::fprintf(stderr, "shared memory\n"); return 2; }
        dawSide.sizes = dawSizes;
        dawSide.ppm = dawPpm;
        if (!dawSide.start(shm, daw, seeds[0], amp, monitor, seconds)) { std::fprintf(stderr, "plugin activate\n"); return 2; }
    }
    for (int i = 0; i < 2; ++i) {
        auto& s = *S[i];
        s.tr.reserve(seconds + 1, 64);
        P2Config c = cfg;
        c.seed = seeds[i];
        c.input = InputSource::device;
        DeviceBackend* backend{};
        if (i == 0 && bridge) {
            br::HostOptions o;
            o.marginFrames = margin;
            o.dawTime = dawAxis;
            o.wake = wake;
            o.wakeHandle = bodyMap.wakeHandle();
            o.guardUs = guardUs;
            o.sleepUs = jitter.every ? jitterThunk : napThunk;
            o.sleepData = &jitter;
            o.threadInit = proAudio;
            s.host = std::make_unique<br::HostBackend>(bodyMap.get(), o);
            s.host->setTrace(&s.tr);  // the body's device axis: capture, handoff, output
            backend = s.host.get();
        } else {
            s.dev = std::make_unique<eng::SimDevice>(sizesOf(i == 0 ? std::to_string(daw) : sb));
            s.dev->setInput(3, 0, amp, seeds[i]);
            s.dev->setTrace(&s.tr);
            backend = s.dev.get();
        }
#ifdef _WIN32
        s.eng = std::make_unique<P2Engine>(*backend, c, MonotonicClock{nullptr, steadyUs}, Sleeper{nullptr, wintimer::winSleep});
#else
        s.eng = std::make_unique<P2Engine>(*backend, c);
#endif
        s.eng->setTrace(&s.tr);
        s.streamLog = std::make_unique<StreamLog>(4096);
        s.eng->setStreamLog(s.streamLog.get());
    }
    if (!A.eng->connect(*B.eng) || !B.eng->connect(*A.eng)) { std::fprintf(stderr, "loopback setup failed\n"); return 2; }
    const U t0 = steadyUs(nullptr), t0Bridge = br::nowUs();
    for (auto* s : S) {
        const DeviceRequest req{s == &A && bridge ? br::HostBackend::kName : "virtual", 48000, 0, 0, s == &A && bridge ? int(cfg.sendChannels) : 1, 0, ""};
        if (s == &A && bridge)  // the plugin needs a moment to beat (it was activated above)
            for (int k = 0; k < 100 && !br::pluginAlive(*bodyMap.get(), br::nowUs()); ++k) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const auto e = s->eng->open(req);
        if (e != OpenError::none) {
            std::fprintf(stderr, "open %s failed %s%s%s\n", s->name, eng::openErrorName(e), s->host ? " refusal=" : "",
                         s->host ? br::refusalName(s->host->refusal()) : "");
            dawSide.stop();
            return 2;
        }
        s->eng->start();
        if (s == &A && bridge) dawSide.mark.store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::microseconds(2667));
    }
    bool stopped = false;
    const double cpu0 = playing::cpuSeconds();
    double qualityT = double(steadyUs(nullptr) - t0) / 1e6;
    const double qualityT0 = qualityT;
    for (;;) {
        const U now = steadyUs(nullptr);
        const double t = double(now - t0) / 1e6;
        const double passed = t - std::exchange(qualityT, t);
        for (auto* s : S) s->heard.step(passed, s->applied && !stopped, s->eng->session().outputOpen(), playing::framesOf(s->eng->peerStats(0)));
        if (t >= seconds) break;
        for (auto* s : S) {
            s->eng->heartbeat();
            s->eng->service();
            if (!s->requested && t >= 8) {
                s->requested = true;
                if (s->eng->submitRecover(1).outcome != Outcome::accepted) std::printf("recover_rejected peer=%s\n", s->name);
            }
            Result r{};
            while (s->eng->poll(r))
                if (r.command.id == 1 && r.outcome == Outcome::applied && !s->applied) {
                    s->applied = s->eng->enableSend();
                    s->silencedAtOpen = s->eng->session().silenced();
                    s->zeroedAtOpen = s->eng->peerStats(0).framesZeroed;
                    s->notReadyAtOpen = s->eng->stats().notReady;
                    s->missingAtOpen = s->eng->stats().framesMissing;
                }
        }
        if (!stopped && t >= seconds - 1) {
            stopped = true;
            for (auto* s : S) {
                s->ends = silence::ends(*s->eng);
                s->outages = silence::outages(*s->eng);
                s->silencedAtStop = s->eng->session().silenced();
                s->zeroedAtStop = s->eng->peerStats(0).framesZeroed;
                s->notReadyAtStop = s->eng->stats().notReady;
                s->missingAtStop = s->eng->stats().framesMissing;
                s->stopAck = s->eng->emergencyStop();
            }
            // In flight: the callback running now, and (bridge) the L frames
            // already written ahead in the down ring, plus the DAW's next call.
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            if (bridge) dawSide.afterStop.store(true);
            for (auto* s : S)
                if (s->dev) s->dev->clearMeters();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const double cpuPct = 100 * (playing::cpuSeconds() - cpu0) / (qualityT - qualityT0);
    U nonZeroAfterStopA = 0, nonZeroAfterStopB = B.dev->nonZero;
    if (bridge) {
        nonZeroAfterStopA = dawSide.nonZeroAfterStop.load();
    } else {
        nonZeroAfterStopA = A.dev->nonZero;
    }
    for (auto* s : S) s->eng->stopWorkers();
    const auto underruns = bridge ? bodyMap.get()->downUnderrun.load() : 0;
    const auto overflows = bridge ? bodyMap.get()->upOverflow.load() : 0;
    const bool hostFaulted = bridge && A.host->faulted();
    const auto stall = bridge ? A.host->stallCause() : br::StallCause::none;
    const unsigned Lframes = bridge ? A.host->latencyFrames() : 0;
    const U firstPos = bridge ? bodyMap.get()->hostFirstPos.load() : 0;
    const U lateRecords = bridge ? A.host->lateRecords() : 0;
    const U bodyWaits = bridge ? A.host->waits() : 0;
    const U sigN = bridge ? bodyMap.get()->wakeSignals.load() : 0, sigSum = bridge ? bodyMap.get()->wakeSignalNsSum.load() : 0,
            sigMax = bridge ? bodyMap.get()->wakeSignalNsMax.load() : 0;
    // 4.5.5j.1: each engine's device clock (RX fit) and A's time axis source.
    for (int i = 0; i < 2; ++i) {  // 4.5.5j.1: each peer's receive stream state and its sender's TX state
        const auto& e = *S[i]->eng;
        const auto& p = e.peerStats(0);
        std::printf("stream peer=%s rx_from_other arrivals=%llu aoo_lost=%llu aoo_gap=%llu gaps=%llu starves=%llu resyncs=%llu resets=%llu "
                    "recover_ticks_max=%llu outage_ticks_max=%llu concealed=%llu guard_acts=%llu corr_max_ppm=%.1f corr_now_ppm=%.1f occ_ref=%llu start_trims=%llu refills=%llu false_gaps=%llu given_up=%llu | "
                    "tx_zero=%llu tx_late=%llu tx_late_sent=%llu tx_late_max_us=%llu tx_no_clock=%llu capture_dropped=%llu\n",
                    S[i]->name, (unsigned long long)p.arrivals.load(), (unsigned long long)p.aooLost.load(), (unsigned long long)p.aooGap.load(),
                    (unsigned long long)p.gaps.load(), (unsigned long long)p.starves.load(), (unsigned long long)p.resyncs.load(),
                    (unsigned long long)p.resets.load(), (unsigned long long)p.recoverTicksMax.load(), (unsigned long long)p.outageTicksMax.load(),
                    (unsigned long long)p.framesConcealed.load(), (unsigned long long)p.guardActs.load(),
                    double(p.corrMaxMilliPpm.load()) / 1000.0, double(p.corrMilliPpm.load()) / 1000.0, (unsigned long long)p.occRef.load(), (unsigned long long)p.startTrims.load(), (unsigned long long)p.refills.load(), (unsigned long long)p.falseGaps.load(), (unsigned long long)p.givenUp.load(),
                    (unsigned long long)e.stats().txZero.load(), (unsigned long long)e.stats().txLate.load(),
                    (unsigned long long)e.stats().txLateSent.load(), (unsigned long long)e.stats().txLateMaxUs.load(),
                    (unsigned long long)e.stats().txNoClock.load(), (unsigned long long)e.stats().captureDropped.load());
    }
    struct ClockInfo { double ppm; U steps, skipped, supplied, rejected, wakeLateMax, wakeLateTicks; };
    ClockInfo clk[2];
    for (int i = 0; i < 2; ++i) {
        const auto& e = *S[i]->eng;
        clk[i] = {(e.rxClock().rate() / 48000.0 - 1) * 1e6, e.rxClock().steps(), e.rxClock().skipped(), e.session().axisSupplied(),
                  e.session().axisRejected(), e.stats().rxWakeLateMaxUs.load(), e.stats().rxWakeLateTicks.load()};
    }
    for (auto* s : S) s->eng->close();
    for (auto* s : S) silence::finish(*s->eng, s->outages);
    // BL-020: the backend thread writes the histograms (not atomic) and stores
    // its CPU time when it ends, so these are read only after close() joined it.
    const auto wakeQ = [&](double p) { return bridge ? A.host->wake().q(p) : 0; };
    const auto slackQ = [&](double p) { return bridge ? A.host->slack().q(p) : 0; };
    const double wakeP50 = wakeQ(0.5), wakeP95 = wakeQ(0.95), wakeP99 = wakeQ(0.99), wakeP999 = wakeQ(0.999);
    const double slackP01 = slackQ(0.01), slackP50 = slackQ(0.5);
    const U wakeMax = bridge ? A.host->wake().maxUs : 0;
    const U bodyCpu = bridge ? A.host->cpuUs() : 0;
    if (bridge) dawSide.stop();

    std::printf("options %s\n", optionsText(cfg).c_str());
    std::printf("config mode=%s seconds=%.0f lead=%u block=%u aoo_ms=%d daw=%u sizes_b=%s margin=%u amp=%g monitor=%d axis=%s daw_sizes=%zu daw_ppm=%g "
                "body_jitter_us=%llu every=%llu wake=%s\n", mode.c_str(), seconds, cfg.lead, cfg.block, cfg.aooBufferMs, daw, sb.c_str(), margin, double(amp),
                int(monitor), dawAxis ? "daw" : "body", dawSizes.size(), dawPpm, (unsigned long long)jitter.us, (unsigned long long)jitter.every,
                br::wakeName(wake));
    for (int i = 0; i < 2; ++i)
        std::printf("clock peer=%s ppm=%.2f steps=%llu skipped=%llu axis_supplied=%llu axis_rejected=%llu rx_wake_late_max_us=%llu rx_wake_late_ticks=%llu\n",
                    S[i]->name, clk[i].ppm, (unsigned long long)clk[i].steps, (unsigned long long)clk[i].skipped,
                    (unsigned long long)clk[i].supplied, (unsigned long long)clk[i].rejected, (unsigned long long)clk[i].wakeLateMax,
                    (unsigned long long)clk[i].wakeLateTicks);
    if (bridge) {
        std::printf("deadline late_records=%llu slack_us p01=%.0f p50=%.0f\n", (unsigned long long)lateRecords, slackP01, slackP50);
        std::printf("wake mode=%s p50=%.0f p95=%.0f p99=%.0f p999=%.0f max=%llu body_cpu_ms=%.1f body_cpu_pct=%.2f body_waits=%llu "
                    "daw_signals=%llu daw_signal_ns_mean=%.0f max=%llu\n", br::wakeName(wake), wakeP50, wakeP95, wakeP99, wakeP999,
                    (unsigned long long)wakeMax, double(bodyCpu) / 1e3, double(bodyCpu) / 1e4 / seconds, (unsigned long long)bodyWaits,
                    (unsigned long long)sigN, sigN ? double(sigSum) / double(sigN) : 0.0, (unsigned long long)sigMax);
    }
    if (bridge)
        std::printf("bridge latency_frames=%u latency_ms=%.3f up_wake_us p50=%.0f p95=%.0f p99=%.0f max=%llu underruns=%llu overflows=%llu "
                    "daw_calls=%llu daw_late_calls=%llu daw_missed_calls=%llu fault=%d stall=%s peak=%g over_ceiling=%llu\n",
                    Lframes, double(Lframes) * 1000.0 / 48000.0, wakeP50, wakeP95, wakeP99, (unsigned long long)wakeMax,
                    (unsigned long long)underruns, (unsigned long long)overflows, (unsigned long long)dawSide.calls,
                    (unsigned long long)dawSide.lateCalls, (unsigned long long)dawSide.missedCalls, int(hostFaulted), br::stallName(stall), double(dawSide.peak.load()),
                    (unsigned long long)dawSide.overCeiling.load());
    if (bridge) br::printUnderruns(*A.host, t0Bridge);  // BL-002 (closed above)
    bool ok = true;
    const U from = U(9.5 * 48000), to = U((seconds - 2) * 48000);
    // A's output and input logs: the DAW's in bridge mode, the device's/engine's in direct mode.
    const trace::Pcm& outA = bridge ? dawSide.tr.output : A.tr.output;
    const trace::Log& handA = bridge ? dawSide.tr.log[trace::handoff] : A.tr.log[trace::handoff];
    const trace::Log& ringA = bridge ? dawSide.tr.log[trace::ring] : A.tr.log[trace::ring];
    const auto ab = measure::analyse(B.tr.output, B.tr.log[trace::handoff], ringA, seeds[0], amp, from, to, 48000, 19200, kSearchCap);
    const auto ba = measure::analyse(outA, handA, B.tr.log[trace::ring], seeds[1], amp, from, to, 48000, 19200, kSearchCap);
    measure::print("e2e a->b", ab);
    measure::print("e2e b->a", ba);
    double growths[2]{};  // b->a (heard by a), a->b
    {   // 4.5.5j.1 latency growth: p50 of the first and last third of the window.
        const U third = (to - from) / 3;
        const auto ab1 = measure::analyse(B.tr.output, B.tr.log[trace::handoff], ringA, seeds[0], amp, from, from + third, 48000, 19200, kSearchCap);
        const auto ab3 = measure::analyse(B.tr.output, B.tr.log[trace::handoff], ringA, seeds[0], amp, to - third, to, 48000, 19200, kSearchCap);
        const auto ba1 = measure::analyse(outA, handA, B.tr.log[trace::ring], seeds[1], amp, from, from + third, 48000, 19200, kSearchCap);
        const auto ba3 = measure::analyse(outA, handA, B.tr.log[trace::ring], seeds[1], amp, to - third, to, 48000, 19200, kSearchCap);
        std::printf("growth a->b first_p50=%.3f last_p50=%.3f delta_ms=%.3f lag=%ld..%ld b->a first_p50=%.3f last_p50=%.3f delta_ms=%.3f lag=%ld..%ld\n",
                    ab1.p50, ab3.p50, ab3.p50 - ab1.p50, ab.lagMin, ab.lagMax, ba1.p50, ba3.p50, ba3.p50 - ba1.p50, ba.lagMin, ba.lagMax);
        growths[0] = ba3.p50 - ba1.p50;
        growths[1] = ab3.p50 - ab1.p50;
    }
    silence::print("a", A.ends, outA, from, to, *A.streamLog, A.tr, &B.tr, t0);
    silence::print("b", B.ends, B.tr.output, from, to, *B.streamLog, B.tr, &A.tr, t0);
    silence::print("a", A.outages);
    silence::print("b", B.outages);
    silence::margins("a", *A.eng);
    silence::margins("b", *B.eng);
    silence::losses("a", *A.eng);
    silence::losses("b", *B.eng);
    for (int i = 0; i < 2; ++i) {  // BL-025: the engine's streams from Recover to Stop; the output (a DAW's behind the bridge) and the latency of this window
        const auto& m = i == 0 ? ba : ab;
        const auto& out = i == 0 ? outA : B.tr.output;
        playing::Breaks b;
        for (const auto& x : S[i]->outages.v) b.add(x, 1.0 / 48);
        playing::TickMeter ticks;
        const U last = std::min<U>(to, out.count());
        if (last > from) ticks.push(out.data() + from, out.data() + from, last - from);
        std::printf("quality %s %s latency_ms_p50=%s p95=%s p99=%s growth_ms=%s latency_kind=virtual_devices\n", i == 0 ? "b->a" : "a->b", playing::soundText(S[i]->heard, b, 48000).c_str(),
                    playing::number(m.p50, 2).c_str(), playing::number(m.p95, 2).c_str(), playing::number(m.p99, 2).c_str(), playing::number(growths[i], 2).c_str());
        std::printf("quality_output listener=%s %s cpu_pct=%.1f cpu_of=both_participants_and_virtual_devices\n", S[i]->name, playing::ticksText(ticks, 48000).c_str(), cpuPct);
    }
    if (bridge) {
        // The same two directions at the body's device (HostBackend callbacks):
        // the engine's own result; the difference to the lines above is the bridge.
        // The engine's ring frames count from its first capture; the DAW frame of
        // ring frame k is hostFirstPos + k (the ident index is the DAW frame).
        trace::Log ringBody;
        const auto& rl = A.tr.log[trace::ring];
        ringBody.reserve(rl.count() + 1);
        for (std::size_t i = 0; i < rl.count(); ++i)
            if (rl[i].a + firstPos >= dawSide.markFrame) ringBody.add(rl[i].t, rl[i].a + firstPos - dawSide.markFrame, rl[i].b);
        const auto abBody = measure::analyse(B.tr.output, B.tr.log[trace::handoff], ringBody, seeds[0], amp, from, to, 48000, 19200, kSearchCap);
        const auto baBody = measure::analyse(A.tr.output, A.tr.log[trace::handoff], B.tr.log[trace::ring], seeds[1], amp, from, to, 48000, 19200, kSearchCap);
        measure::print("body a->b", abBody);
        measure::print("body b->a", baBody);
        std::printf("bridge_cost a->b_ms p50=%.3f b->a_ms p50=%.3f p99=%.3f max=%.3f roundtrip_p50=%.3f\n", ab.p50 - abBody.p50,
                    ba.p50 - baBody.p50, ba.p99 - baBody.p99, ba.maxMs - baBody.maxMs, (ab.p50 - abBody.p50) + (ba.p50 - baBody.p50));
        ok &= abBody.identified == abBody.blocks && baBody.identified == baBody.blocks;
    }
    // Self checks: the remote part must not carry one's own input (A: monitor
    // off; B: no re-send of what A received from B).
    // Best correlation of one's own input over all lags (0..400 ms) at three
    // points: an absent signal stays far below the 0.8 identification level.
    const auto selfCorr = [&](const trace::Pcm& out, U seed) {
        double best = 0;
        for (U at : {from, (from + to) / 2, to - 4096})
            for (long lag = 0; lag < 19200 && at >= U(lag); ++lag)
                best = std::max(best, measure::corrAt(out.data(), at, 2048, seed, amp, lag));
        return best;
    };
    const double aa = selfCorr(outA, seeds[0]), bb = selfCorr(B.tr.output, seeds[1]);
    std::printf("self a->a corr_max=%.3f (monitor=%d) b->b corr_max=%.3f\n", aa, int(monitor), bb);
    for (int i = 0; i < 2; ++i) {
        auto& s = *S[i];
        const auto& st = s.eng->stats();
        const U locked = s.silencedAtStop - s.silencedAtOpen, notReady = s.notReadyAtStop - s.notReadyAtOpen,
                missing = s.missingAtStop - s.missingAtOpen;
        const U nzStop = i == 0 ? nonZeroAfterStopA : nonZeroAfterStopB;
        std::printf("peer=%s recover=%d stop_ack=%d callbacks=%llu silenced_after_recover=%llu not_ready_after=%llu missing_after=%llu "
                    "tx_late=%llu rx_late=%llu tx_enqueue_fail=%llu nonzero_after_stop=%llu trace_lost=%llu output_locks=%llu lock_after_us_max=%llu\n",
                    s.name, s.applied, s.stopAck, (unsigned long long)st.callbacks.load(), (unsigned long long)locked,
                    (unsigned long long)notReady, (unsigned long long)missing, (unsigned long long)st.txLate.load(),
                    (unsigned long long)st.rxLate.load(), (unsigned long long)st.txEnqueueFail.load(), (unsigned long long)nzStop,
                    (unsigned long long)s.tr.lost(), (unsigned long long)s.eng->session().deadlineLocks(),
                    (unsigned long long)s.eng->session().lockAfterUsMax());
        ok &= s.applied && s.stopAck && locked == 0 && notReady == 0 && missing == 0 && st.txEnqueueFail == 0 && nzStop == 0 &&
              s.tr.lost() == 0;
    }
    const bool e2eOk = ab.blocks > 0 && ab.identified == ab.blocks && ba.blocks > 0 && ba.identified == ba.blocks;
    const bool selfOk = bb < 0.5 && (monitor || aa < 0.5);
    // Underruns fail the run (ACCEPTANCE.md 4): the identification blocks do not
    // cover every frame, so a silent block can leave identified at 100 %.
    const bool bridgeOk = !bridge || (!hostFaulted && underruns == 0 && overflows == 0 && dawSide.overCeiling.load() == 0 && dawSide.tr.lost() == 0);
    // APR-005: nor is a lost block played as zeros the sender's sound.
    const U zeroed = A.zeroedAtStop - A.zeroedAtOpen + B.zeroedAtStop - B.zeroedAtOpen;
    std::printf("verdict e2e=%s self=%s bridge=%s (underruns counted: %llu) original=%s (frames of lost blocks: %llu)\n", e2eOk ? "PASS" : "FAIL", selfOk ? "PASS" : "FAIL",
                bridgeOk ? "PASS" : "FAIL", (unsigned long long)underruns, zeroed ? "FAIL" : "PASS", (unsigned long long)zeroed);
    ok &= e2eOk && selfOk && bridgeOk && !zeroed;
    std::printf("verdict %s\n", ok ? "PASS" : "FAIL");
    if (bridge) br::SharedRegion::unlink(shm);
    return ok ? 0 : 3;
}
