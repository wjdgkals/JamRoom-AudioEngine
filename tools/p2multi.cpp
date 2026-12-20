// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5d CP6: real-time loopback run of N P2 engines in a full mesh,
// each on its own threaded virtual device (EngineCore SimDevice), in one
// process. Research fixture: loopback UDP only, no audio device, nothing
// played, synthetic mono input.
//
//   p2multi --allow-loopback-and-recover PARTICIPANTS SECONDS [key=value ...]
//     lead=2  block=256  aoo_ms=10  wake=sleep|hybrid  amp=0.05
//     mmcss=1 (Windows only: TX/RX workers join MMCSS "Pro Audio", as p2win
//              does; 0 = normal priority. No effect elsewhere.)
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
// CPU and memory are the whole process: the N virtual devices, the traces
// and the analysis buffers are included.
// Exit: 0 every target held; 3 a target failed; 2 setup error.
//   verdict (4.5.5d targets): each direction identified >= 99.9 %, no output
//     lock after Recover, no sample over the ceiling, silence after Stop, no
//     socket or trace loss, every Recover applied and Stop acknowledged; the
//     listener's own signal (absent: negative control) never identified.
//   strict (as p2dev): additionally 100 % identified and no not-ready,
//     missing, TX- or RX-late block after Recover (reported, not the exit code).
#include "P2Engine.hpp"
#include "Measure.hpp"
#include "MultiMeasure.hpp"
#include "device/SimDevice.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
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
    U silenced{}, notReady{}, missing{}, txLate{}, rxLate{};
};
struct SlotSnap {
    U notReady{}, missing{}, late{}, busy{}, overflow{}, aheadSum{}, aheadN{};
};

struct Side {
    std::string name;
    U seed{};
    std::unique_ptr<eng::SimDevice> dev;
    std::unique_ptr<P2Engine> eng;
    trace::Trace tr;
    bool requested{}, applied{}, stopAck{};
    Snap atOpen, atStop;
    std::vector<int> slotOf;              // sender index -> slot (-1: self)
    std::vector<SlotSnap> slotOpen, slotStop;
    U nonZeroAfterStop{};
};

static Snap snap(const Side& s) {
    const auto& st = s.eng->stats();
    return {s.eng->session().silenced(), st.notReady.load(), st.framesMissing.load(), st.txLate.load(), st.rxLate.load()};
}
static SlotSnap snapSlot(const Side& s, int slot) {
    const auto& p = s.eng->peerStats(unsigned(slot));
    return {p.notReady.load(), p.framesMissing.load(), p.late.load(), p.busy.load(), p.overflow.load(), p.aheadSum.load(), p.aheadN.load()};
}
#ifdef _WIN32
static int joinMmcss() {
    DWORD task = 0;
    return AvSetMmThreadCharacteristicsW(L"Pro Audio", &task) != nullptr ? 1 : 0;
}
#endif
static double pct(std::vector<double>& v, double q) {
    if (v.empty()) return 0;
    return v[std::min(v.size() - 1, std::size_t(double(v.size()) * q))];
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
    bool mmcss = true;
    for (int i = 4; i < argc; ++i) {
        std::string kv = argv[i];
        const auto eq = kv.find('=');
        if (eq == std::string::npos) { std::fprintf(stderr, "bad %s\n", argv[i]); return 2; }
        const auto k = kv.substr(0, eq), v = kv.substr(eq + 1);
        if (k == "lead") cfg.lead = unsigned(std::atoi(v.c_str()));
        else if (k == "block") cfg.block = unsigned(std::atoi(v.c_str()));
        else if (k == "aoo_ms") cfg.aooBufferMs = std::atoi(v.c_str());
        else if (k == "wake") cfg.wake = v == "hybrid" ? Wake::hybrid : Wake::sleep;
        else if (k == "amp") amp = float(std::atof(v.c_str()));
        else if (k == "mmcss") mmcss = v == "1";
        else { std::fprintf(stderr, "unknown key %s\n", k.c_str()); return 2; }
    }
    // The sum of N-1 participants at the default mix stays under the 0.5 ceiling.
    if (!(amp > 0 && amp * float(n - 1) <= 0.45f)) { std::fprintf(stderr, "amp: 0 < amp*(N-1) <= 0.45\n"); return 2; }
    aoo_initialize();
    std::vector<Side> S(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        auto& s = S[std::size_t(i)];
        s.name = "p" + std::to_string(i);
        s.seed = U(1001 + 1000 * i);
        s.dev = std::make_unique<eng::SimDevice>(std::vector<unsigned>{256});
        s.dev->setInput(3, 0, amp, s.seed);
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
#ifdef _WIN32
        if (mmcss) s.eng->setThreadInit(joinMmcss);
#endif
    }
    for (int i = 0; i < n; ++i) {
        auto& s = S[std::size_t(i)];
        s.slotOf.assign(std::size_t(n), -1);
        for (int j = 0; j < n; ++j) {
            if (j == i) continue;
            const int slot = s.eng->addPeer(*S[std::size_t(j)].eng, U(j + 1));
            if (slot < 0) { std::fprintf(stderr, "mesh setup failed\n"); return 2; }
            s.slotOf[std::size_t(j)] = slot;
        }
        s.slotOpen.resize(std::size_t(n));
        s.slotStop.resize(std::size_t(n));
    }
    const DeviceRequest req{"virtual", 48000, 0, 0, 1, 0, ""};
    const U t0 = steadyUs(nullptr);
    for (auto& s : S) {
        const auto e = s.eng->open(req);
        if (e != OpenError::none) { std::fprintf(stderr, "open %s failed %s\n", s.name.c_str(), eng::openErrorName(e)); return 2; }
        s.eng->start();
        std::this_thread::sleep_for(std::chrono::microseconds(5333 / n));  // device phases spread over one period
    }
#ifdef _WIN32
    const double cpu0 = wintimer::processCpuSeconds();
#else
    const auto cpu0 = std::clock();
#endif
    bool stopped = false;
    for (;;) {
        const U now = steadyUs(nullptr);
        const double t = double(now - t0) / 1e6;
        if (t >= seconds) break;
        for (auto& s : S) {
            s.eng->heartbeat();
            s.eng->service();
            if (!s.requested && t >= 8) {
                s.requested = true;
                if (s.eng->submitRecover(1).outcome != Outcome::accepted) std::printf("recover_rejected peer=%s\n", s.name.c_str());
            }
            Result r{};
            while (s.eng->poll(r))
                if (r.command.id == 1 && r.outcome == Outcome::applied && !s.applied) {
                    s.applied = s.eng->enableSend();
                    s.atOpen = snap(s);
                    for (int j = 0; j < n; ++j)
                        if (s.slotOf[std::size_t(j)] >= 0) s.slotOpen[std::size_t(j)] = snapSlot(s, s.slotOf[std::size_t(j)]);
                }
        }
        if (!stopped && t >= seconds - 1) {
            stopped = true;
            for (auto& s : S) {
                s.atStop = snap(s);
                for (int j = 0; j < n; ++j)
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
    std::printf("config participants=%d seconds=%.0f lead=%u block=%u aoo_ms=%d wake=%s amp=%g peers_per_engine=%d mmcss=%d "
                "mmcss_threads=%u/%d\n",
                n, seconds, cfg.lead, cfg.block, cfg.aooBufferMs, cfg.wake == Wake::hybrid ? "hybrid" : "sleep", double(amp), n - 1,
                mmcssAsked, mmcssThreads, 2 * n);
    std::printf("process wall_s=%.3f cpu_pct=%.2f peak_rss_kb=%ld (whole process: %d virtual devices, traces included)\n", wall,
                cpuPct, peakKb, n);

    // Identification references: the senders' input signal by input frame.
    U maxOut = 0;
    for (auto& s : S) maxOut = std::max<U>(maxOut, s.tr.output.count());
    std::vector<std::vector<float>> ref(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        ref[std::size_t(i)].resize(maxOut + 48000);
        for (U f = 0; f < ref[std::size_t(i)].size(); ++f) ref[std::size_t(i)][f] = trace::ident(S[std::size_t(i)].seed, f, amp);
    }
    const U from = U(9.5 * 48000), to = U((seconds - 2) * 48000);
    bool ok = true, strict = true;
    double worstDelivery = 100, latMaxAll = 0;
    std::vector<double> allLat;
    for (int i = 0; i < n; ++i) {
        auto& s = S[std::size_t(i)];
        const auto& st = s.eng->stats();
        const U locked = s.atStop.silenced - s.atOpen.silenced;
        const U nrAfter = s.atStop.notReady - s.atOpen.notReady, missAfter = s.atStop.missing - s.atOpen.missing;
        const U txLateAfter = s.atStop.txLate - s.atOpen.txLate, rxLateAfter = s.atStop.rxLate - s.atOpen.rxLate;
        const U ioErr = s.eng->txPort().errors + s.eng->rxPort().errors;
        const double txKbps = double(s.eng->txPort().sentBytes + s.eng->rxPort().sentBytes) * 8 / 1000 / wall;
        const double rxKbps = double(s.eng->txPort().receivedBytes + s.eng->rxPort().receivedBytes) * 8 / 1000 / wall;
        std::printf("peer=%s recover=%d stop_ack=%d callbacks=%llu silenced_after_recover=%llu not_ready_after=%llu missing_after=%llu "
                    "tx_late_after=%llu rx_late_after=%llu tx_blocks=%llu tx_enqueue_fail=%llu tx_unknown=%llu rx_ticks=%llu "
                    "rx_unknown=%llu rx_wake_late_max_us=%llu rx_tick_mean_us=%.1f rx_tick_max_us=%llu clock_ppm=%.2f over_ceiling=%llu "
                    "nonzero_after_stop=%llu peak=%g sim_late=%llu net_tx_kbps=%.1f net_rx_kbps=%.1f udp_tx=%u udp_rx=%u io_errors=%llu "
                    "trace_lost=%llu\n",
                    s.name.c_str(), s.applied, s.stopAck, (ull)st.callbacks.load(), (ull)locked, (ull)nrAfter, (ull)missAfter,
                    (ull)txLateAfter, (ull)rxLateAfter, (ull)st.txBlocks.load(), (ull)st.txEnqueueFail.load(),
                    (ull)st.txUnknown.load(), (ull)st.rxTicks.load(), (ull)st.rxUnknown.load(), (ull)st.rxWakeLateMaxUs.load(),
                    st.rxTicks ? double(st.rxTickSumUs.load()) / double(st.rxTicks.load()) : 0.0, (ull)st.rxTickMaxUs.load(),
                    (s.eng->rxClock().rate() / 48000 - 1) * 1e6, (ull)s.dev->overCeiling.load(), (ull)s.nonZeroAfterStop,
                    double(s.dev->peak.load()), (ull)s.dev->late.load(), txKbps, rxKbps, s.eng->txPort().sent,
                    s.eng->rxPort().received, (ull)ioErr, (ull)s.tr.lost());
        bool peerOk = s.applied && s.stopAck && locked == 0 && s.dev->overCeiling == 0 && s.nonZeroAfterStop == 0 &&
                      s.tr.lost() == 0 && ioErr == 0 && st.txEnqueueFail == 0;
        bool peerStrict = nrAfter == 0 && missAfter == 0 && txLateAfter == 0 && rxLateAfter == 0;

        // Every other participant in this listener's output at once.
        std::vector<int> who;
        std::vector<mm::Ref> refs;
        for (int j = 0; j < n; ++j)
            if (j != i) {
                who.push_back(j);
                refs.push_back({ref[std::size_t(j)].data(), U(ref[std::size_t(j)].size()), 0});
            }
        // Negative control: the listener's own signal is never in its output
        // (no local monitor); the same analysis must not identify it.
        refs.push_back({ref[std::size_t(i)].data(), U(ref[std::size_t(i)].size()), 0});
        std::vector<std::vector<double>> lat(who.size() + 1);
        mm::Options o;
        o.maxLag = 19200;
        o.onBlock = [&](std::size_t q, U f0, long lag) {
            double tOut = 0, tIn = 0;
            const auto& ring = S[std::size_t(who[q])].tr.log[trace::ring];
            if (f0 >= U(lag) && measure::frameTime(s.tr.log[trace::handoff], f0, 48000, tOut, false) &&
                measure::frameTime(ring, f0 - U(lag), 48000, tIn, true))
                lat[q].push_back((tOut - tIn) / 1e6);
        };
        const float* out = s.tr.output.data();
        const auto a = mm::analyse(out, out, out, s.tr.output.count(), refs, from, to, o);
        const auto& ctl = a.src.back();
        const U ctlIdent = ctl.checked - ctl.failed;
        std::printf("analysis listener=%s output_frames=%zu residual_nmse_worst=%.3g control_own_signal lag=%ld identified=%llu/%llu gain_max_abs=%.4f\n",
                    s.name.c_str(), s.tr.output.count(), a.residualWorst, ctl.lag, (ull)ctlIdent, (ull)ctl.checked, ctl.gMaxAbs);
        peerOk &= ctlIdent == 0;
        for (std::size_t q = 0; q < who.size(); ++q) {
            const auto& r = a.src[q];
            const int j = who[q];
            const int slot = s.slotOf[std::size_t(j)];
            const auto& p = s.eng->peerStats(unsigned(slot));
            const auto& o0 = s.slotOpen[std::size_t(j)];
            const auto& o1 = s.slotStop[std::size_t(j)];
            const U ident = r.checked - r.failed;
            const double delivery = r.checked ? 100.0 * double(ident) / double(r.checked) : 0.0;
            auto& L = lat[q];
            std::sort(L.begin(), L.end());
            allLat.insert(allLat.end(), L.begin(), L.end());
            const U aheadN = o1.aheadN - o0.aheadN;
            std::printf("pair %s->%s slot=%d blocks=%llu identified=%llu delivery_pct=%.3f corr_min=%.3f lag_range=%ld..%ld reacquired=%llu "
                        "gain=%.3f latency_n=%zu latency_ms_p50=%.3f p95=%.3f p99=%.3f max=%.3f min=%.3f "
                        "slot_not_ready_after=%llu slot_missing_after=%llu slot_rx_late_after=%llu slot_busy_after=%llu "
                        "slot_overflow_after=%llu queue_ahead_mean_after=%.1f queue_ahead_min_run=%llu queue_ahead_max_run=%llu\n",
                        S[std::size_t(j)].name.c_str(), s.name.c_str(), slot, (ull)r.checked, (ull)ident, delivery, r.corrMin, r.lagMin,
                        r.lagMax, (ull)r.reacquired, r.gM, L.size(), pct(L, 0.5), pct(L, 0.95), pct(L, 0.99), L.empty() ? 0.0 : L.back(),
                        L.empty() ? 0.0 : L.front(), (ull)(o1.notReady - o0.notReady), (ull)(o1.missing - o0.missing),
                        (ull)(o1.late - o0.late), (ull)(o1.busy - o0.busy), (ull)(o1.overflow - o0.overflow),
                        aheadN ? double(o1.aheadSum - o0.aheadSum) / double(aheadN) : 0.0,
                        (ull)(p.aheadMin.load() == ~U(0) ? 0 : p.aheadMin.load()), (ull)p.aheadMax.load());
            worstDelivery = std::min(worstDelivery, delivery);
            if (!L.empty()) latMaxAll = std::max(latMaxAll, L.back());
            peerOk &= r.checked > 0 && delivery >= 99.9 && !L.empty();
            peerStrict &= r.checked > 0 && r.failed == 0 && o1.notReady == o0.notReady && o1.missing == o0.missing && o1.late == o0.late;
        }
        std::printf("verdict peer=%s %s strict=%s\n", s.name.c_str(), peerOk ? "PASS" : "FAIL", peerOk && peerStrict ? "PASS" : "FAIL");
        ok &= peerOk;
        strict &= peerOk && peerStrict;
    }
    std::sort(allLat.begin(), allLat.end());
    std::printf("summary participants=%d directions=%d delivery_pct_worst=%.3f latency_ms_all_p50=%.3f p95=%.3f p99=%.3f max=%.3f "
                "cpu_pct=%.2f peak_rss_kb=%ld\n",
                n, n * (n - 1), worstDelivery, pct(allLat, 0.5), pct(allLat, 0.95), pct(allLat, 0.99), latMaxAll, cpuPct, peakKb);
    std::printf("verdict %s strict=%s\n", ok ? "PASS" : "FAIL", strict ? "PASS" : "FAIL");
    return ok ? 0 : 3;
}
