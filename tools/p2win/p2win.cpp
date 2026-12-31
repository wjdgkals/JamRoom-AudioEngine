// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5c CP4: Windows research shell for the P2 direct AOO engine on a
// real device (JUCE WASAPI shared/exclusive, or ASIO in a build with the
// official SDK supplied locally). Research only: not the product engine, no
// UI, no SonoBus processor. Builds under MSVC in Windows CI; NOT TESTED on
// a real device (see docs/PC_TEST_GUIDE.md).
//
//   p2win list
//   p2win probe type=asio device="<exact name>" [rate=48000 buffer=128 inputs=1]
//     (4.5.5i) opens the device without starting it (no callback, no sound)
//     and prints what the driver negotiated and offers: sample rates, buffer
//     sizes, input/output latency it reports, bit depth, channel names
//     (console only), then closes it.
//   p2win run --allow-loopback-and-recover type=wasapi-shared device="<exact output name>" [key=value ...]
//
//   p2win pair --allow-network-and-recover peer=<IPv4 address>[,<address>...] type=... device="<exact output name>" [key=value ...]
//     (BL-017) one side of a session between two computers, on the real
//     device: docs/PAIR_TEST_GUIDE_KO.md, keys in tools/PairSession.hpp. The
//     only mode that sends anything to another computer: to the one address
//     given, unencrypted.
//
// run: one process, two P2 engines over loopback UDP (127.0.0.1) only:
//   A: the selected real device. Its input is synthetic by default
//      (input=ident|tone|silence, generated on the device thread at the
//      device's pace) or, only with input=device inputs=1, the device input.
//   B: an in-process virtual device (no sound) whose identification signal
//      is A's received stream: A's real output plays B's signal at level_db.
// Nothing leaves the machine (run). A's output starts locked; it opens only when
// the operator types `r` (explicit Recover). Faults and `s` (emergency Stop)
// never reopen by themselves; `t` restarts the device (new generation,
// locked again). Logs carry no device names, user names or paths.
//
// Keys: type=wasapi-shared|wasapi-exclusive|asio  device=<exact name>
//   input_device=<exact name> (default: device)  rate=48000  buffer=256
//   inputs=0|1 (`pair` with stereo=1: 2 for a stereo pair)  first_out=0  first_in=0  input=ident|tone|silence|device
//   level_db=-30 (synthetic level and B's signal; clamped to -60..-12)
//   lead=2  block=256  aoo_ms=10  seconds=120  log=<file>  status_s=2
//   buffers=64,128,256 (4.5.5i: `b` reopens the device at the next size in
//     this list; output locked again until `r`)
// 4.5.5i: the log records the driver's reported input/output latency at
// every open, and at the end the callback timeline (sizes, intervals, late
// callbacks) and a one-way estimate: the engine path A->B plus the driver's
// input and output latency (the peer assumed on the same driver and buffer;
// network delay not included).
// 4.5.5j: ASIO Direct and VST3 Bridge are never active together. While a
// JamRoom Bridge plugin is active in a DAW (its heartbeat in the bridge's
// shared memory), the DAW owns the audio device: probe, run, `t` and `b`
// refuse to open a device (error=daw_bridge_active).
#ifndef _WIN32
#error "Windows only (Linux uses tools/p2dev.cpp)"
#endif
#include "P2Engine.hpp"
#include "Measure.hpp"
#include "device/SimDevice.hpp"
#include "device/JuceWasapi.hpp"
#include "WinTimer.hpp"
#include "BuildId.hpp"
#include "ConsoleSession.hpp"
#include "ConsoleText.hpp"
#include "bridge/PcmBridge.hpp"
#include "PairSession.hpp"

#include <timeapi.h>
#include <avrt.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
namespace wl = jamroom::audio::windows_lab;
namespace eng = jamroom::audio::windows_lab::engine;
using U = std::uint64_t;

namespace {

// Worker waits and MMCSS: EngineHost, as a program that uses the engine.

std::unique_ptr<juce::AudioIODeviceType> makeType(const std::string& type) {
    if (type == "wasapi-shared") return wl::makeWasapi(wl::WasapiMode::shared);
    if (type == "wasapi-exclusive") return wl::makeWasapi(wl::WasapiMode::exclusive);
    if (type == "asio") return wl::makeAsio();  // null without the official SDK build
    return nullptr;
}

// The value of argument `i`, key=value. A device name in UTF-8, as JUCE has it.
std::string valueOf(const std::string& key, int i, int argc, char** argv) {
    const bool name = key == "device" || key == "input_device";
    return (name ? utf8Argument(i, argc, argv[i]) : std::string(argv[i])).substr(key.size() + 1);
}

int list() {
    for (const char* t : {"wasapi-shared", "wasapi-exclusive", "asio"}) {
        auto type = makeType(t);
        if (!type) { std::printf("type=%s not available in this build\n", t); continue; }
        type->scanForDevices();
        const auto outs = type->getDeviceNames(false), ins = type->getDeviceNames(true);
        std::printf("type=%s available outputs=%d inputs=%d\n", t, outs.size(), ins.size());  // 4.5.5i: also with no device
        for (const auto& n : outs) std::printf("type=%s output=\"%s\"\n", t, n.toRawUTF8());
        for (const auto& n : ins) std::printf("type=%s input=\"%s\"\n", t, n.toRawUTF8());
    }
    return 0;
}

std::vector<int> intList(const std::string& s) {
    std::vector<int> v;
    std::size_t a = 0;
    while (a < s.size()) {
        const auto b = std::min(s.find(',', a), s.size());
        if (b > a) v.push_back(std::atoi(s.substr(a, b - a).c_str()));
        a = b + 1;
    }
    return v;
}

// Opens the device without starting it: nothing is rendered or captured.
int probeDevice(int argc, char** argv) {
    std::map<std::string, std::string> kv{{"type", ""}, {"device", ""}, {"input_device", ""}, {"rate", "48000"},
                                          {"buffer", "128"}, {"inputs", "0"}, {"first_out", "0"}, {"first_in", "0"}};
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        const auto eq = a.find('=');
        if (eq == std::string::npos || !kv.count(a.substr(0, eq))) { std::fprintf(stderr, "unknown argument %s\n", argv[i]); return 1; }
        kv[a.substr(0, eq)] = valueOf(a.substr(0, eq), i, argc, argv);
    }
    auto type = makeType(kv["type"]);
    if (!type) { std::printf("P2WIN probe error=type %s not available in this build\n", kv["type"].c_str()); return 1; }
    if (jamroom::bridge::bridgePluginActive()) {
        std::printf("P2WIN probe error=daw_bridge_active (a JamRoom Bridge plugin is active in a DAW; the DAW owns the audio device)\n");
        return 1;
    }
    wl::JuceBackend dev(std::move(type));
    const wl::DeviceRequest req{kv["device"], unsigned(std::atoi(kv["rate"].c_str())), std::atoi(kv["buffer"].c_str()),
                                std::atoi(kv["first_out"].c_str()), std::atoi(kv["inputs"].c_str()), std::atoi(kv["first_in"].c_str()),
                                kv["input_device"]};
    wl::Negotiated ng{};
    if (!dev.open(req, ng)) {
        std::printf("P2WIN probe error=open requested_rate=%u requested_buffer=%d reason=\"%s\"\n", req.rate, req.buffer,
                    dev.lastError().toRawUTF8());
        return 1;
    }
    const int il = dev.inputLatency(), ol = dev.outputLatency();
    std::printf("P2WIN probe type=%s requested_rate=%u requested_buffer=%d rate=%.0f buffer=%d outputs=%d exact_outputs=%d inputs=%d "
                "exact_inputs=%d input_latency_frames=%d (%.2f ms) output_latency_frames=%d (%.2f ms) bit_depth=%d\n",
                kv["type"].c_str(), req.rate, req.buffer, ng.rate, ng.buffer, ng.outputs, int(ng.exactOutputs), ng.inputs,
                int(ng.exactInputs), il, ng.rate > 0 ? 1000.0 * il / ng.rate : 0.0, ol, ng.rate > 0 ? 1000.0 * ol / ng.rate : 0.0,
                dev.bitDepth());
    dev.details([](const char* key, const juce::String& value) { std::printf("P2WIN probe %s=%s\n", key, value.toRawUTF8()); });
    dev.close();
    return 0;
}

// BL-017, BL-056: one side of a session between computers.
int runPair(int argc, char** argv) {
    pair::Options::Map kv{{"type", ""}, {"device", ""}, {"input_device", ""}, {"rate", "48000"}, {"buffer", ""},
                          {"inputs", "0"}, {"first_out", "0"}, {"first_in", "0"}};
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        const auto eq = a.find('=');
        const auto k = a.substr(0, eq);
        if (eq == std::string::npos || (!kv.count(k) && !pair::Options::keys().count(k))) { std::fprintf(stderr, "unknown argument %s\n", argv[i]); return 1; }
        kv[k] = valueOf(k, i, argc, argv);
    }
    pair::Options o;
    if (!o.parse(kv)) { std::fprintf(stderr, "bad argument: %s\n", o.error.c_str()); return 1; }
    double buffer = o.cfg.block, inputs = 0, firstOut = 0, firstIn = 0;
    if ((!kv["buffer"].empty() && !pair::Options::number(kv["buffer"], 16, 4096, buffer)) || !pair::Options::number(kv["inputs"], 0, 2, inputs) ||
        !pair::Options::number(kv["first_out"], 0, 64, firstOut) || !pair::Options::number(kv["first_in"], 0, 64, firstIn)) {
        std::fprintf(stderr, "bad argument: buffer=, inputs=, first_out= or first_in=\n");
        return 1;
    }
    if (o.cfg.input == InputSource::device && inputs < 1) { std::fprintf(stderr, "input=device needs inputs=1 (or 2, with stereo=1)\n"); return 1; }
    if (inputs == 2 && o.cfg.sendChannels != 2) { std::fprintf(stderr, "inputs=2 needs stereo=1: else only the first one is sent\n"); return 1; }
    if (kv["rate"] != "48000") { std::fprintf(stderr, "pair runs at rate=48000 only\n"); return 1; }
    static std::atomic<char> key{0};
    const ConsoleSession console(key);  // before the log: until it is written
    pair::Log log;
    if (!log.open(o.log)) { std::fprintf(stderr, "log file exists already or cannot be written\n"); return 1; }
    auto type = makeType(kv["type"]);
    if (!type) { log.line("PAIR error=type %s not available in this build\n", kv["type"].c_str()); return 1; }
    const EngineHost engineHost;
    if (!engineHost.ok()) { std::fprintf(stderr, "winsock\n"); return 1; }
    wl::JuceBackend dev(std::move(type));
    std::thread([] {
        std::string s;
        while (std::getline(std::cin, s)) if (!s.empty()) key = s[0];
    }).detach();
    pair::Host host;
    host.sleeper = EngineHost::sleeper();
    host.threadInit = EngineHost::threadInit;
    host.messages = wl::pumpMessages;
    host.command = [] { return key.exchange(0); };
    host.deviceIsFree = [] { return !jamroom::bridge::bridgePluginActive(); };
    host.latency = [&] { return std::pair{dev.inputLatency(), dev.outputLatency()}; };
    host.opened = [&](pair::Log& l) {
        const int il = dev.inputLatency(), ol = dev.outputLatency();
        l.line("PAIR driver type=%s input_latency_frames=%d (%.2f ms) output_latency_frames=%d (%.2f ms) bit_depth=%d\n", kv["type"].c_str(), il, il / 48.0, ol, ol / 48.0, dev.bitDepth());
    };
    const wl::DeviceRequest req{kv["device"], 48000, int(buffer), int(firstOut), int(inputs), int(firstIn), kv["input_device"]};
    const KeepAwake awake;
    log.line("PAIR keep_awake=%d (1: Windows does not put this computer to sleep meanwhile)\n", int(awake.ok()));
    const auto v = pair::run(dev, req, o, host, log);
    return v.ran ? 0 : 1;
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
    const Utf8Console text;  // device names (list, probe)
    juce::ScopedJuceInitialiser_GUI juceInit;
    if (argc >= 2 && std::string(argv[1]) == "list") return list();
    if (argc >= 2 && std::string(argv[1]) == "probe") return probeDevice(argc, argv);
    if (argc >= 3 && std::string(argv[1]) == "pair" && std::string(argv[2]) == "--allow-network-and-recover") return runPair(argc, argv);
    if (argc < 3 || std::string(argv[1]) != "run" || std::string(argv[2]) != "--allow-loopback-and-recover") {
        std::fprintf(stderr, "usage: p2win list | p2win probe ... | p2win run --allow-loopback-and-recover type=... device=... [key=value ...]\n"
                             "       p2win pair --allow-network-and-recover peer=<IPv4 address>[,<address>...] type=... device=... [key=value ...]\n");
        return 1;
    }
    std::map<std::string, std::string> kv{{"type", ""}, {"device", ""}, {"input_device", ""}, {"rate", "48000"},
                                          {"buffer", "256"}, {"inputs", "0"}, {"first_out", "0"}, {"first_in", "0"},
                                          {"input", "ident"}, {"level_db", "-30"}, {"lead", "2"}, {"block", "256"},
                                          {"aoo_ms", "10"}, {"seconds", "120"}, {"log", ""}, {"status_s", "2"}, {"buffers", ""}, {"legacy", "0"}, {"refill", ""}, {"autolead", ""}};
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        const auto eq = a.find('=');
        if (eq == std::string::npos || !kv.count(a.substr(0, eq))) { std::fprintf(stderr, "unknown argument %s\n", argv[i]); return 1; }
        kv[a.substr(0, eq)] = valueOf(a.substr(0, eq), i, argc, argv);
    }
    static std::atomic<char> cmd{0};
    const ConsoleSession console(cmd);  // before the log: until it is written
    pair::Log log;  // a selection in the window holds up neither the owner below nor the file
    if (!log.open(kv["log"])) { std::fprintf(stderr, "log file exists already or cannot be written\n"); return 1; }
    const double levelDb = std::clamp(std::atof(kv["level_db"].c_str()), -60.0, -12.0);
    const float amp = float(std::pow(10.0, levelDb / 20.0));
    P2Config cfg{};
    cfg.lead = unsigned(std::atoi(kv["lead"].c_str()));
    cfg.block = unsigned(std::atoi(kv["block"].c_str()));
    cfg.aooBufferMs = std::atoi(kv["aoo_ms"].c_str());
    if (kv["legacy"] == "1") cfg.previousDefaults();  // the behaviour before APR-003 and APR-004
    if (!kv["autolead"].empty()) cfg.autoLead = kv["autolead"] == "1";  // APR-010 (default 1)
    if (!kv["refill"].empty()) cfg.steadyRefill = kv["refill"] == "1";  // BL-027 (default 1)
    cfg.amp = amp;
    const std::string in = kv["input"];
    cfg.input = in == "device" ? InputSource::device : in == "tone" ? InputSource::tone : in == "silence" ? InputSource::silence : InputSource::ident;
    const int inputs = std::atoi(kv["inputs"].c_str());
    if (cfg.input == InputSource::device && inputs != 1) { std::fprintf(stderr, "input=device needs inputs=1\n"); return 1; }
    const double seconds = std::clamp(std::atof(kv["seconds"].c_str()), 10.0, 3600.0);

    const EngineHost engineHost;
    if (!engineHost.ok()) { std::fprintf(stderr, "winsock\n"); return 1; }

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
    P2Engine A(real, ca, {nullptr, steadyUs}, EngineHost::sleeper());
    P2Engine B(virt, cb, {nullptr, steadyUs}, EngineHost::sleeper());
    A.setThreadInit(EngineHost::threadInit);
    B.setThreadInit(EngineHost::threadInit);
    A.setTrace(&trA);
    B.setTrace(&trB);
    if (!A.connect(B) || !B.connect(A)) { log.line("P2WIN error=loopback setup\n"); return 1; }

    wl::DeviceRequest ra{kv["device"], unsigned(std::atoi(kv["rate"].c_str())), std::atoi(kv["buffer"].c_str()),
                         std::atoi(kv["first_out"].c_str()), inputs, std::atoi(kv["first_in"].c_str()), kv["input_device"]};
    const wl::DeviceRequest rb{"virtual", 48000, 0, 0, 1, 0, ""};
    const KeepAwake awake;
    log.line("P2WIN build commit=%s keep_awake=%d\n", JAE_BUILD_COMMIT, int(awake.ok()));
    log.line("P2WIN config type=%s rate=%u buffer=%d inputs=%d input=%s level_db=%.1f lead=%u block=%u aoo_ms=%d seconds=%.0f\n",
             kv["type"].c_str(), ra.rate, ra.buffer, inputs, in.c_str(), levelDb, cfg.lead, cfg.block, cfg.aooBufferMs, seconds);
    if (jamroom::bridge::bridgePluginActive()) {
        log.line("P2WIN error=daw_bridge_active (a JamRoom Bridge plugin is active in a DAW; the DAW owns the audio device)\n");
        return 1;
    }
    auto e = A.open(ra);
    if (e != wl::OpenError::none) {
        log.line("P2WIN error=device open %s format_check=%d\n", eng::openErrorName(e), int(A.session().formatCheck()));
        if (e == wl::OpenError::callback) log.line("P2WIN %s\n", silence::leadText(A).c_str());
        return 1;
    }
    const auto& ng = A.session().negotiated();
    log.line("P2WIN device_open rate=%.0f buffer=%d outputs=%d inputs=%d\n", ng.rate, ng.buffer, ng.outputs, ng.inputs);
    int inLat = -1, outLat = -1;
    const auto logDriver = [&] {
        const auto& g = A.session().negotiated();
        inLat = real.inputLatency();
        outLat = real.outputLatency();
        log.line("P2WIN driver rate=%.0f buffer=%d input_latency_frames=%d (%.2f ms) output_latency_frames=%d (%.2f ms) bit_depth=%d\n",
                 g.rate, g.buffer, inLat, g.rate > 0 ? 1000.0 * inLat / g.rate : 0.0, outLat, g.rate > 0 ? 1000.0 * outLat / g.rate : 0.0,
                 real.bitDepth());
    };
    logDriver();
    log.line("P2WIN %s\n", silence::leadText(A).c_str());
    const std::vector<int> buffers = intList(kv["buffers"]);
    std::size_t bufAt = buffers.size() - 1;
    for (std::size_t i = 0; i < buffers.size(); ++i) if (buffers[i] == ra.buffer) bufAt = i;
    if (B.open(rb) != wl::OpenError::none) { log.line("P2WIN error=virtual open\n"); return 1; }
    A.start();
    B.start();
    // B (virtual, silent) is recovered by the harness so it plays A's stream
    // into its in-memory trace; A's real output waits for the operator.
    bool bRequested = false, aRequested = false;
    U aId = 0;
    static std::atomic<bool> quit{false};  // the thread below may outlive this function
    // What A sends is silence until the operator's first r: judged from 1 s after it.
    U judgeFrom = 0;
    std::thread input([] {
        std::string s;
        while (!quit && std::getline(std::cin, s))
            if (!s.empty()) cmd = s[0];
    });
    input.detach();
    log.line("P2WIN ready: r=Recover (opens A's output), s=emergency Stop, t=restart device, i=status, q=quit\n");
    const U t0 = steadyUs(nullptr);
    U nextStatus = t0;
    std::string tooLong;  // BL-041: as told
    const U statusUs = U(std::max(0.5, std::atof(kv["status_s"].c_str())) * 1e6);
    for (;;) {
        const U now = steadyUs(nullptr);
        const double t = double(now - t0) / 1e6;
        if (t >= seconds) break;
        A.heartbeat();
        B.heartbeat();
        wl::pumpMessages();  // a changed buffer or rate, a device that went away
        const auto st = A.service();
        B.service();
        if (const auto w = silence::callbackText(A, A.summary()); !w.empty() && w != tooLong) log.line("P2WIN t=%.1f %s\n", t, (tooLong = w).c_str());
        if (!bRequested && t >= 2) { bRequested = true; B.submitRecover(1); }
        Result r{};
        while (B.poll(r)) if (r.outcome == Outcome::applied) B.enableSend();
        while (A.poll(r)) {
            if (r.command.id == aId && r.outcome == Outcome::applied) {
                A.enableSend();
                if (!judgeFrom) judgeFrom = trB.output.count() + 48000;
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
            if (jamroom::bridge::bridgePluginActive()) { log.line("P2WIN t=%.3f restart refused: daw_bridge_active\n", t); break; }
            e = A.restart();
            if (e == wl::OpenError::none) A.start();  // not started by restart() after one that failed
            log.line("P2WIN t=%.3f restart %s generation=%llu (output locked: type r)\n", t, eng::openErrorName(e),
                     (unsigned long long)A.generation());
            log.line("P2WIN t=%.3f %s\n", t, silence::leadText(A).c_str());
            break;
        case 'b':
            if (buffers.empty()) { log.line("P2WIN t=%.3f no buffers= list\n", t); break; }
            if (jamroom::bridge::bridgePluginActive()) { log.line("P2WIN t=%.3f buffer_change refused: daw_bridge_active\n", t); break; }
            bufAt = (bufAt + 1) % buffers.size();
            ra.buffer = buffers[bufAt];
            A.close();
            e = A.open(ra);
            if (e == wl::OpenError::none) A.start();
            log.line("P2WIN t=%.3f buffer_change requested=%d %s generation=%llu (output locked: type r)\n", t, ra.buffer,
                     eng::openErrorName(e), (unsigned long long)A.generation());
            if (e == wl::OpenError::none) logDriver();
            log.line("P2WIN t=%.3f %s\n", t, silence::leadText(A).c_str());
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
    const U judgeTo = trB.output.count();  // before the stop, whose silence is no fault
    A.emergencyStop();
    B.emergencyStop();
    A.close();
    B.close();
    (void)aRequested;
    // A -> B: the real device's input timing (synthetic or captured) to the
    // virtual output, both on this machine's steady clock. From 1 s after the
    // first `r` to the end: a later s, t or b of the operator counts against it.
    measure::Summary m{};
    // Only input=ident can be recognised at B: in anything else it would be
    // searched for in vain, minutes for each minute played.
    if (cfg.input != InputSource::ident) {
        log.line("P2WIN e2e a->b not measured: input=%s has nothing to recognise (only input=ident has)\n", in.c_str());
    } else if (judgeFrom && judgeFrom < judgeTo) {
        m = measure::analyse(trB.output, trB.log[trace::handoff], trA.log[trace::ring], 1001, amp, judgeFrom, judgeTo);
        log.line("%s", measure::text("P2WIN e2e a->b", m).c_str());
    } else log.line("P2WIN e2e a->b not measured: the output was never opened with r\n");
    log.line("P2WIN trace_lost a=%llu b=%llu\n", (unsigned long long)trA.lost(), (unsigned long long)trB.lost());
    // 4.5.5i: A's callback timeline (one core record per callback: host time, frames).
    {
        const auto& cl = trA.log[trace::core];
        std::vector<double> iv;
        U late = 0, nmin = ~U(0), nmax = 0;
        const double rate = ng.rate > 0 ? ng.rate : 48000.0;
        for (std::size_t i = 0; i < cl.count(); ++i) {
            nmin = std::min<U>(nmin, cl[i].b);
            nmax = std::max<U>(nmax, cl[i].b);
            if (!i) continue;
            const double d = double(cl[i].t - cl[i - 1].t) / 1e6;
            iv.push_back(d);
            late += d > 1.5 * 1000.0 * double(cl[i - 1].b) / rate;
        }
        std::sort(iv.begin(), iv.end());
        const auto q = [&](double p) { return iv.empty() ? 0.0 : iv[std::min(iv.size() - 1, std::size_t(p * double(iv.size())))]; };
        log.line("P2WIN callbacks n=%zu frames=%llu..%llu interval_ms_p50=%.3f p99=%.3f p999=%.3f max=%.3f late_over_1.5x=%llu "
                 "(restarts and buffer changes included)\n", cl.count(), (unsigned long long)(cl.count() ? nmin : 0),
                 (unsigned long long)nmax, q(0.5), q(0.99), q(0.999), iv.empty() ? 0.0 : iv.back(), (unsigned long long)late);
    }
    if (m.latencyN && inLat >= 0 && outLat >= 0) {
        const double rate = ng.rate > 0 ? ng.rate : 48000.0;
        const double il = 1000.0 * inLat / rate, ol = 1000.0 * outLat / rate;
        log.line("P2WIN estimate one_way_ms_p50=%.2f = engine a->b %.2f + driver input %.2f + driver output %.2f "
                 "(peer assumed on the same driver and buffer; network delay not included)\n", m.p50 + il + ol, m.p50, il, ol);
    }
    return 0;
}
