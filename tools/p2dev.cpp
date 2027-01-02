// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5c CP5: real-time loopback run of two P2 engines, each on the
// existing threaded virtual device (EngineCore SimDevice), in one process.
// Linux research fixture: loopback UDP only, no audio device, nothing played.
//
//   p2dev --allow-loopback-and-recover SECONDS [key=value ...]
//     lead=2  block=256  aoo_ms=10  sizes_a=256  sizes_b=256  wake=sleep|hybrid
//     nominal_tags=0  amp=0.1
//
// Identification input (ident, seeds 1001/2002) on each device's capture.
// Recover (explicit, scripted by this harness) at 8 s, emergency Stop at
// SECONDS-1. Output is judged from 9.5 s to SECONDS-2 s.
// Exit: 0 all checks held; 3 a check failed; 2 setup error. Lock, missing,
// not-ready and TX/RX lateness are judged from Recover applied to Stop
// (before 4.5.5c base10 they were counted from open: see RESULTS).
#include "P2Engine.hpp"
#include "Measure.hpp"
#include "device/SimDevice.hpp"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <sstream>
#include <string>
#ifdef _WIN32
#include <winsock2.h>
#include "WinTimer.hpp"
#else
#include <sys/resource.h>
#endif

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
namespace eng = jamroom::audio::windows_lab::engine;
using U = std::uint64_t;

static std::vector<unsigned> sizesOf(const std::string& s) {
    std::vector<unsigned> v;
    std::stringstream in(s);
    std::string item;
    while (std::getline(in, item, ',')) v.push_back(unsigned(std::atoi(item.c_str())));
    return v;
}

struct Side {
    const char* name{};
    std::unique_ptr<eng::SimDevice> dev;
    std::unique_ptr<P2Engine> eng;
    trace::Trace tr;
    U id{};
    bool requested{}, applied{}, stopAck{};
    U silencedAtOpen{}, silencedAtStop{}, notReadyAtOpen{}, notReadyAtStop{}, missingAtOpen{}, missingAtStop{};
    U txLateAtOpen{}, txLateAtStop{}, rxLateAtOpen{}, rxLateAtStop{};
    U nonZeroAfterStop{};
};

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa{};  // Windows port: sockets need Winsock started (as p2win does)
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { std::fprintf(stderr, "winsock\n"); return 2; }
    const wintimer::TimerResolution timerResolution;  // 1 ms tick for the run (as p2win)
#endif
    if (argc < 3 || std::string(argv[1]) != "--allow-loopback-and-recover") {
        std::fprintf(stderr, "usage: p2dev --allow-loopback-and-recover SECONDS [key=value ...]\n");
        return 2;
    }
    const double seconds = std::atof(argv[2]);
    if (!(seconds >= 14 && seconds <= 660)) { std::fprintf(stderr, "seconds 14..660\n"); return 2; }
    P2Config cfg{};
    std::string sa = "256", sb = "256";
    float amp = 0.1f;
    for (int i = 3; i < argc; ++i)  // before the other keys, whatever the order
        if (std::string(argv[i]) == "legacy=1") cfg.previousDefaults();
    for (int i = 3; i < argc; ++i) {
        std::string kv = argv[i];
        const auto eq = kv.find('=');
        if (eq == std::string::npos) { std::fprintf(stderr, "bad %s\n", argv[i]); return 2; }
        const auto k = kv.substr(0, eq), v = kv.substr(eq + 1);
        if (k == "lead") cfg.lead = unsigned(std::atoi(v.c_str()));
        else if (k == "block") cfg.block = unsigned(std::atoi(v.c_str()));
        else if (k == "aoo_ms") cfg.aooBufferMs = std::atoi(v.c_str());
        else if (k == "sizes_a") sa = v;
        else if (k == "sizes_b") sb = v;
        else if (k == "wake") cfg.wake = v == "hybrid" ? Wake::hybrid : Wake::sleep;
        else if (k == "nominal_tags") cfg.nominalTags = v == "1";
        else if (k == "autolead") cfg.autoLead = v == "1";  // APR-010 (default 1): enough lead for the device's callbacks
        else if (k == "refill") cfg.steadyRefill = v == "1";  // BL-027 (default 1, APR-004)
        else if (k == "legacy") {}  // 1: the defaults before APR-003 and APR-004 (applied above)
        else if (k == "amp") amp = float(std::atof(v.c_str()));
        else { std::fprintf(stderr, "unknown key %s\n", k.c_str()); return 2; }
    }
    std::printf("options %s\n", optionsText(cfg).c_str());
    if (!(amp > 0 && amp <= 0.25f)) { std::fprintf(stderr, "amp 0..0.25\n"); return 2; }
    aoo_initialize();
    Side A, B;
    A.name = "a";
    B.name = "b";
    Side* S[2]{&A, &B};
    const U seeds[2]{1001, 2002};
    const std::string sizes[2]{sa, sb};
    for (int i = 0; i < 2; ++i) {
        auto& s = *S[i];
        s.dev = std::make_unique<eng::SimDevice>(sizesOf(sizes[i]));
        s.dev->setInput(3, 0, amp, seeds[i]);
        s.tr.reserve(seconds + 1, 64);
        s.dev->setTrace(&s.tr);  // capture, handoff, output (device thread)
        P2Config c = cfg;
        c.seed = seeds[i];
        c.input = InputSource::device;
#ifdef _WIN32
        s.eng = std::make_unique<P2Engine>(*s.dev, c, MonotonicClock{nullptr, steadyUs}, Sleeper{nullptr, wintimer::winSleep});
#else
        s.eng = std::make_unique<P2Engine>(*s.dev, c);
#endif
        s.eng->setTrace(&s.tr);  // ring, pull, core, enqueue, produced (other logs)
    }
    if (!A.eng->connect(*B.eng) || !B.eng->connect(*A.eng)) { std::fprintf(stderr, "loopback setup failed\n"); return 2; }
    const DeviceRequest req{"virtual", 48000, 0, 0, 1, 0, ""};
    const U t0 = steadyUs(nullptr);
    for (auto* s : S) {
        const auto e = s->eng->open(req);
        if (e != OpenError::none) { std::fprintf(stderr, "open %s failed %s\n", s->name, eng::openErrorName(e)); return 2; }
        s->eng->start();
        std::this_thread::sleep_for(std::chrono::microseconds(2667));  // B half a period later
    }
#ifdef _WIN32
    const double cpu0 = wintimer::processCpuSeconds();  // std::clock() is wall time on MSVC
#else
    const auto cpu0 = std::clock();
#endif
    bool stopped = false;
    for (;;) {
        const U now = steadyUs(nullptr);
        const double t = double(now - t0) / 1e6;
        if (t >= seconds) break;
        for (auto* s : S) {
            s->eng->heartbeat();
            s->eng->service();
            if (!s->requested && t >= 8) {
                s->requested = true;
                s->id = 1;
                if (s->eng->submitRecover(1).outcome != Outcome::accepted) std::printf("recover_rejected peer=%s\n", s->name);
            }
            Result r{};
            while (s->eng->poll(r))
                if (r.command.id == 1 && r.outcome == Outcome::applied && !s->applied) {
                    s->applied = s->eng->enableSend();
                    s->silencedAtOpen = s->eng->session().silenced();
                    s->notReadyAtOpen = s->eng->stats().notReady;
                    s->missingAtOpen = s->eng->stats().framesMissing;
                    s->txLateAtOpen = s->eng->stats().txLate;
                    s->rxLateAtOpen = s->eng->stats().rxLate;
                }
        }
        if (!stopped && t >= seconds - 1) {
            stopped = true;
            for (auto* s : S) {
                s->silencedAtStop = s->eng->session().silenced();
                s->notReadyAtStop = s->eng->stats().notReady;
                s->missingAtStop = s->eng->stats().framesMissing;
                s->txLateAtStop = s->eng->stats().txLate;
                s->rxLateAtStop = s->eng->stats().rxLate;
                s->stopAck = s->eng->emergencyStop();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));  // the callback in flight
            for (auto* s : S) s->dev->clearMeters();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    for (auto* s : S) s->nonZeroAfterStop = s->dev->nonZero;
    const double wall = double(steadyUs(nullptr) - t0) / 1e6;
#ifdef _WIN32
    const double cpuPct = 100.0 * (wintimer::processCpuSeconds() - cpu0) / wall;
#else
    const double cpuPct = 100.0 * double(std::clock() - cpu0) / CLOCKS_PER_SEC / wall;
#endif
    for (auto* s : S) s->eng->stopWorkers();
    for (auto* s : S) s->eng->close();
    long maxrssKb = 0;  // Windows port: not measured there (printed as 0)
#ifndef _WIN32
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    maxrssKb = ru.ru_maxrss;
#endif
    std::printf("config seconds=%.0f lead=%u block=%u aoo_ms=%d sizes_a=%s sizes_b=%s wake=%s nominal_tags=%d amp=%g\n", seconds,
                cfg.lead, cfg.block, cfg.aooBufferMs, sa.c_str(), sb.c_str(), cfg.wake == Wake::hybrid ? "hybrid" : "sleep",
                int(cfg.nominalTags), double(amp));
    std::printf("wall_s=%.3f cpu_pct=%.2f maxrss_kb=%ld\n", wall, cpuPct, maxrssKb);
    bool ok = true;
    for (int i = 0; i < 2; ++i) {
        auto& s = *S[i];
        auto& o = *S[1 - i];
        const auto& st = s.eng->stats();
        const U lockedAfterOpen = s.silencedAtStop - s.silencedAtOpen;
        const U notReadyAfter = s.notReadyAtStop - s.notReadyAtOpen;
        const U missingAfter = s.missingAtStop - s.missingAtOpen;
        std::printf("peer=%s recover=%d stop_ack=%d callbacks=%llu cb=%llu..%llu silenced_after_recover=%llu not_ready_after=%llu "
                    "missing_after=%llu tx_late_after=%llu rx_late_after=%llu tx_blocks=%llu tx_late=%llu tx_enqueue_fail=%llu rx_ticks=%llu rx_playing=%llu rx_late=%llu "
                    "rx_busy=%llu rx_overflow=%llu rx_wake_late_max_us=%llu clock_steps=%llu clock_skipped=%llu clock_ppm=%.2f "
                    "over_ceiling=%llu nonzero_after_stop=%llu peak=%g sim_late=%llu udp_tx=%u udp_rx=%u io_errors=%u trace_lost=%llu\n",
                    s.name, s.applied, s.stopAck, (unsigned long long)st.callbacks.load(), (unsigned long long)st.minCallback.load(),
                    (unsigned long long)st.maxCallback.load(), (unsigned long long)lockedAfterOpen, (unsigned long long)notReadyAfter,
                    (unsigned long long)missingAfter, (unsigned long long)(s.txLateAtStop - s.txLateAtOpen),
                    (unsigned long long)(s.rxLateAtStop - s.rxLateAtOpen), (unsigned long long)st.txBlocks.load(), (unsigned long long)st.txLate.load(),
                    (unsigned long long)st.txEnqueueFail.load(), (unsigned long long)st.rxTicks.load(),
                    (unsigned long long)st.rxPlaying.load(), (unsigned long long)st.rxLate.load(), (unsigned long long)st.rxBusy.load(),
                    (unsigned long long)st.rxOverflow.load(), (unsigned long long)st.rxWakeLateMaxUs.load(),
                    (unsigned long long)s.eng->rxClock().steps(), (unsigned long long)s.eng->rxClock().skipped(),
                    (s.eng->rxClock().rate() / 48000 - 1) * 1e6, (unsigned long long)s.dev->overCeiling.load(),
                    (unsigned long long)s.nonZeroAfterStop, double(s.dev->peak.load()), (unsigned long long)s.dev->late.load(),
                    s.eng->txPort().sent, s.eng->rxPort().received, s.eng->txPort().errors + s.eng->rxPort().errors,
                    (unsigned long long)s.tr.lost());
        // Direction other -> s: s's output against the other's ring log.
        const U from = U(9.5 * 48000), to = U((seconds - 2) * 48000);
        const auto m = measure::analyse(s.tr.output, s.tr.log[trace::handoff], o.tr.log[trace::ring], seeds[1 - i], amp, from, to);
        std::printf("trace peer=%s output_frames=%zu handoff=%zu ring_of_sender=%zu\n", s.name, s.tr.output.count(), s.tr.log[trace::handoff].count(), o.tr.log[trace::ring].count());
        char label[32];
        std::snprintf(label, sizeof label, "e2e %s->%s", o.name, s.name);
        measure::print(label, m);
        const bool peerOk = s.applied && s.stopAck && lockedAfterOpen == 0 && notReadyAfter == 0 && missingAfter == 0 &&
                            s.txLateAtStop == s.txLateAtOpen && s.rxLateAtStop == s.rxLateAtOpen && st.txEnqueueFail == 0 && s.dev->overCeiling == 0 &&
                            s.nonZeroAfterStop == 0 && s.tr.lost() == 0 && m.blocks > 0 && m.identified == m.blocks &&
                            s.eng->txPort().errors + s.eng->rxPort().errors == 0;
        std::printf("verdict peer=%s %s\n", s.name, peerOk ? "PASS" : "FAIL");
        ok &= peerOk;
    }
    std::printf("verdict %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 3;
}
