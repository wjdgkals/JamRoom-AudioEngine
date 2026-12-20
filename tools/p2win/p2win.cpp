// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5c CP4: Windows research shell for the P2 direct AOO engine on a
// real device (JUCE WASAPI shared/exclusive, or ASIO in a build with the
// official SDK supplied locally). Research only: not the product engine, no
// UI, no SonoBus processor. NOT TESTED on Windows (no Windows build or
// device run in this stage; see docs/PC_TEST_GUIDE.md).
//
//   p2win list
//   p2win run --allow-loopback-and-recover type=wasapi-shared device="<exact output name>" [key=value ...]
//
// One process, two P2 engines over loopback UDP (127.0.0.1) only:
//   A: the selected real device. Its input is synthetic by default
//      (input=ident|tone|silence, generated on the device thread at the
//      device's pace) or, only with input=device inputs=1, the device input.
//   B: an in-process virtual device (no sound) whose identification signal
//      is A's received stream: A's real output plays B's signal at level_db.
// Nothing leaves the machine. A's output starts locked; it opens only when
// the operator types `r` (explicit Recover). Faults and `s` (emergency Stop)
// never reopen by themselves; `t` restarts the device (new generation,
// locked again). Logs carry no device names, user names or paths.
//
// Keys: type=wasapi-shared|wasapi-exclusive|asio  device=<exact name>
//   input_device=<exact name> (default: device)  rate=48000  buffer=256
//   inputs=0|1  first_out=0  first_in=0  input=ident|tone|silence|device
//   level_db=-30 (synthetic level and B's signal; clamped to -60..-12)
//   lead=2  block=256  aoo_ms=10  seconds=120  log=<file>  status_s=2
#ifndef _WIN32
#error "Windows only (Linux uses tools/p2dev.cpp)"
#endif
#include "P2Engine.hpp"
#include "Measure.hpp"
#include "device/SimDevice.hpp"
#include "device/JuceWasapi.hpp"

#include <timeapi.h>
#include <avrt.h>

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
namespace wl = jamroom::audio::windows_lab;
namespace eng = jamroom::audio::windows_lab::engine;
using U = std::uint64_t;

namespace {

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
// Worker waits: a high-resolution waitable timer per thread (Windows 10
// 1803+), as the Stage 4.5.3c-2a producer; Sleep() wakes 1-2 ms late even
// with timeBeginPeriod(1). Coarse sleep to 0.5 ms before the time, then
// yield (hybrid) or one more short timer wait (sleep).
HANDLE waitTimer() {
    thread_local const HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    return t;
}
void timerSleepUs(U us) {
    const HANDLE t = waitTimer();
    LARGE_INTEGER due;
    due.QuadPart = -std::max<LONGLONG>(1, LONGLONG(us) * 10);  // relative, 100 ns units
    if (t && SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(t, INFINITE);
    else SwitchToThread();
}
void winSleep(void*, U until, Wake wake) {
    for (;;) {
        const U now = steadyUs(nullptr);
        if (now >= until) return;
        const U left = until - now;
        if (left > 700) timerSleepUs(left - 500);
        else if (wake == Wake::hybrid) SwitchToThread();
        else { timerSleepUs(left); return; }
    }
}
int joinMmcss() {
    DWORD task = 0;
    return AvSetMmThreadCharacteristicsW(L"Pro Audio", &task) != nullptr ? 1 : 0;
}

struct Log {
    std::FILE* f{};
    std::mutex m;
    void line(const char* fmt, ...) {
        char buf[2048];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof buf, fmt, ap);
        va_end(ap);
        std::lock_guard<std::mutex> g(m);
        std::fputs(buf, stdout);
        std::fflush(stdout);
        if (f) { std::fputs(buf, f); std::fflush(f); }
    }
};

std::unique_ptr<juce::AudioIODeviceType> makeType(const std::string& type) {
    if (type == "wasapi-shared") return wl::makeWasapi(wl::WasapiMode::shared);
    if (type == "wasapi-exclusive") return wl::makeWasapi(wl::WasapiMode::exclusive);
    if (type == "asio") return wl::makeAsio();  // null without the official SDK build
    return nullptr;
}

int list() {
    for (const char* t : {"wasapi-shared", "wasapi-exclusive", "asio"}) {
        auto type = makeType(t);
        if (!type) { std::printf("type=%s not available in this build\n", t); continue; }
        type->scanForDevices();
        for (const auto& n : type->getDeviceNames(false)) std::printf("type=%s output=\"%s\"\n", t, n.toRawUTF8());
        for (const auto& n : type->getDeviceNames(true)) std::printf("type=%s input=\"%s\"\n", t, n.toRawUTF8());
    }
    return 0;
}

const char* stateName(wl::DeviceState s) {
    switch (s) {
    case wl::DeviceState::closed: return "closed";
    case wl::DeviceState::open: return "open";
    case wl::DeviceState::faulted: return "faulted";
    }
    return "?";
}

}  // namespace

int main(int argc, char** argv) {
    juce::ScopedJuceInitialiser_GUI juceInit;
    if (argc >= 2 && std::string(argv[1]) == "list") return list();
    if (argc < 3 || std::string(argv[1]) != "run" || std::string(argv[2]) != "--allow-loopback-and-recover") {
        std::fprintf(stderr, "usage: p2win list | p2win run --allow-loopback-and-recover type=... device=... [key=value ...]\n");
        return 1;
    }
    std::map<std::string, std::string> kv{{"type", ""}, {"device", ""}, {"input_device", ""}, {"rate", "48000"},
                                          {"buffer", "256"}, {"inputs", "0"}, {"first_out", "0"}, {"first_in", "0"},
                                          {"input", "ident"}, {"level_db", "-30"}, {"lead", "2"}, {"block", "256"},
                                          {"aoo_ms", "10"}, {"seconds", "120"}, {"log", ""}, {"status_s", "2"}};
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        const auto eq = a.find('=');
        if (eq == std::string::npos || !kv.count(a.substr(0, eq))) { std::fprintf(stderr, "unknown argument %s\n", argv[i]); return 1; }
        kv[a.substr(0, eq)] = a.substr(eq + 1);
    }
    Log log;
    if (!kv["log"].empty()) log.f = std::fopen(kv["log"].c_str(), "w");
    const double levelDb = std::clamp(std::atof(kv["level_db"].c_str()), -60.0, -12.0);
    const float amp = float(std::pow(10.0, levelDb / 20.0));
    P2Config cfg{};
    cfg.lead = unsigned(std::atoi(kv["lead"].c_str()));
    cfg.block = unsigned(std::atoi(kv["block"].c_str()));
    cfg.aooBufferMs = std::atoi(kv["aoo_ms"].c_str());
    cfg.amp = amp;
    const std::string in = kv["input"];
    cfg.input = in == "device" ? InputSource::device : in == "tone" ? InputSource::tone : in == "silence" ? InputSource::silence : InputSource::ident;
    const int inputs = std::atoi(kv["inputs"].c_str());
    if (cfg.input == InputSource::device && inputs != 1) { std::fprintf(stderr, "input=device needs inputs=1\n"); return 1; }
    const double seconds = std::clamp(std::atof(kv["seconds"].c_str()), 10.0, 3600.0);

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { std::fprintf(stderr, "winsock\n"); return 1; }
    timeBeginPeriod(1);
    aoo_initialize();

    auto type = makeType(kv["type"]);
    if (!type) {
        log.line("P2WIN error=type %s not available in this build%s\n", kv["type"].c_str(),
                 kv["type"] == "asio" ? " (build with the official ASIO SDK, JAE_ASIO=ON)" : "");
        return 1;
    }
    wl::JuceBackend real(std::move(type));
    eng::SimDevice virt({unsigned(std::atoi(kv["buffer"].c_str()))});
    virt.setInput(3, 0, amp, 2002);
    trace::Trace trA, trB;
    trA.reserve(seconds + 2, 64);
    trB.reserve(seconds + 2, 64);
    virt.setTrace(&trB);

    P2Config ca = cfg, cb = cfg;
    ca.seed = 1001;
    cb.seed = 2002;
    cb.input = InputSource::device;  // the virtual device's identification input
    P2Engine A(real, ca, {nullptr, steadyUs}, {nullptr, winSleep});
    P2Engine B(virt, cb, {nullptr, steadyUs}, {nullptr, winSleep});
    A.setThreadInit(joinMmcss);
    B.setThreadInit(joinMmcss);
    A.setTrace(&trA);
    B.setTrace(&trB);
    if (!A.connect(B) || !B.connect(A)) { log.line("P2WIN error=loopback setup\n"); return 1; }

    wl::DeviceRequest ra{kv["device"], unsigned(std::atoi(kv["rate"].c_str())), std::atoi(kv["buffer"].c_str()),
                         std::atoi(kv["first_out"].c_str()), inputs, std::atoi(kv["first_in"].c_str()), kv["input_device"]};
    const wl::DeviceRequest rb{"virtual", 48000, 0, 0, 1, 0, ""};
    log.line("P2WIN config type=%s rate=%u buffer=%d inputs=%d input=%s level_db=%.1f lead=%u block=%u aoo_ms=%d seconds=%.0f\n",
             kv["type"].c_str(), ra.rate, ra.buffer, inputs, in.c_str(), levelDb, cfg.lead, cfg.block, cfg.aooBufferMs, seconds);
    auto e = A.open(ra);
    if (e != wl::OpenError::none) {
        log.line("P2WIN error=device open %s format_check=%d\n", eng::openErrorName(e), int(A.session().formatCheck()));
        return 1;
    }
    const auto& ng = A.session().negotiated();
    log.line("P2WIN device_open rate=%.0f buffer=%d outputs=%d inputs=%d\n", ng.rate, ng.buffer, ng.outputs, ng.inputs);
    if (B.open(rb) != wl::OpenError::none) { log.line("P2WIN error=virtual open\n"); return 1; }
    A.start();
    B.start();
    // B (virtual, silent) is recovered by the harness so it plays A's stream
    // into its in-memory trace; A's real output waits for the operator.
    bool bRequested = false, aRequested = false;
    U aId = 0;
    std::atomic<char> cmd{0};
    std::atomic<bool> quit{false};
    std::thread input([&] {
        std::string s;
        while (!quit && std::getline(std::cin, s))
            if (!s.empty()) cmd = s[0];
    });
    input.detach();
    log.line("P2WIN ready: r=Recover (opens A's output), s=emergency Stop, t=restart device, i=status, q=quit\n");
    const U t0 = steadyUs(nullptr);
    U nextStatus = t0;
    const U statusUs = U(std::max(0.5, std::atof(kv["status_s"].c_str())) * 1e6);
    for (;;) {
        const U now = steadyUs(nullptr);
        const double t = double(now - t0) / 1e6;
        if (t >= seconds) break;
        A.heartbeat();
        B.heartbeat();
        const auto st = A.service();
        B.service();
        if (!bRequested && t >= 2) { bRequested = true; B.submitRecover(1); }
        Result r{};
        while (B.poll(r)) if (r.outcome == Outcome::applied) B.enableSend();
        while (A.poll(r)) {
            if (r.command.id == aId && r.outcome == Outcome::applied) {
                A.enableSend();
                log.line("P2WIN t=%.3f recover applied (output open)\n", t);
            } else if (r.command.id == aId) {
                log.line("P2WIN t=%.3f recover not applied outcome=%d reason=%d\n", t, int(r.outcome), int(r.reason));
            }
        }
        switch (cmd.exchange(0)) {
        case 'r':
            aRequested = true;
            ++aId;
            log.line("P2WIN t=%.3f recover requested outcome=%d\n", t, int(A.submitRecover(aId).outcome));
            break;
        case 's': log.line("P2WIN t=%.3f emergency_stop ack=%d\n", t, int(A.emergencyStop())); break;
        case 't':
            e = A.restart();
            log.line("P2WIN t=%.3f restart %s generation=%llu (output locked: type r)\n", t, eng::openErrorName(e),
                     (unsigned long long)A.generation());
            break;
        case 'q': quit = true; break;
        case 'i': nextStatus = now; break;
        default: break;
        }
        if (quit) break;
        if (now >= nextStatus) {
            nextStatus = now + statusUs;
            const auto& s = A.stats();
            log.line("P2WIN status t=%.1f state=%s fault=%s gen=%llu callbacks=%llu cb=%llu..%llu handed=%llu silenced=%llu "
                     "missing=%llu not_ready=%llu tx_blocks=%llu tx_late=%llu rx_ticks=%llu rx_playing=%llu rx_late=%llu "
                     "rx_wake_late_max_us=%llu clock_ppm=%.2f steps=%llu skipped=%llu mmcss=%u\n",
                     t, stateName(st), eng::faultName(A.session().fault()), (unsigned long long)A.generation(),
                     (unsigned long long)s.callbacks.load(), (unsigned long long)s.minCallback.load(),
                     (unsigned long long)s.maxCallback.load(), (unsigned long long)A.session().handedOff(),
                     (unsigned long long)A.session().silenced(), (unsigned long long)s.framesMissing.load(),
                     (unsigned long long)s.notReady.load(), (unsigned long long)s.txBlocks.load(),
                     (unsigned long long)s.txLate.load(), (unsigned long long)s.rxTicks.load(),
                     (unsigned long long)s.rxPlaying.load(), (unsigned long long)s.rxLate.load(),
                     (unsigned long long)s.rxWakeLateMaxUs.load(), (A.rxClock().rate() / ng.rate - 1) * 1e6,
                     (unsigned long long)A.rxClock().steps(), (unsigned long long)A.rxClock().skipped(), A.threadInitOk());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    quit = true;
    A.emergencyStop();
    B.emergencyStop();
    A.close();
    B.close();
    (void)aRequested;
    // A -> B: the real device's input timing (synthetic or captured) to the
    // virtual output, both on this machine's steady clock. From 4 s (B open)
    // to the end; only meaningful while A's send was enabled (after `r`).
    const auto m = measure::analyse(trB.output, trB.log[trace::handoff], trA.log[trace::ring], 1001, amp, U(4 * 48000),
                                    trB.output.count());
    measure::print("P2WIN e2e a->b", m);
    if (log.f) measure::print("P2WIN e2e a->b", m, log.f);
    log.line("P2WIN trace_lost a=%llu b=%llu\n", (unsigned long long)trA.lost(), (unsigned long long)trB.lost());
    if (log.f) std::fclose(log.f);
    timeEndPeriod(1);
    WSACleanup();
    return 0;
}
