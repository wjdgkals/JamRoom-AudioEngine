// SPDX-License-Identifier: GPL-3.0-or-later
// BL-017: `p2win pair` without a real device (Linux and Windows): one side of a
// session between two processes or computers on the virtual device. Nothing is
// played. It checks the network path and the log before a real device is used.
//
//   p2pair --allow-network-and-recover peer=<IPv4 address>[,<address>...] [key=value ...]
//
// BL-056: up to five peers, peer_port= then takes one port for each.
// Keys: those of tools/PairSession.hpp, and
//   buffer=<block>  the virtual device's callback
//   ppm=0           the virtual device's clock
//   clock_ppm=0     this side's clock runs so much faster: two processes on one
//                   computer then differ like two computers (BL-004)
//   auto=0          type r by itself, at most so many times, whenever the peer
//                   can be heard and the output is locked (scripted tests)
//   check=0         1: exit 3 unless the output opened, stayed open and was
//                   never interrupted
//   start_s=0       wait this long first
//   quiet=0         1: only the log file; the keyboard is not read
#include "EngineHost.hpp"
#include "PairSession.hpp"
#ifdef _WIN32
#include "WinTimer.hpp"
#endif

#include <iostream>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;

int main(int argc, char** argv) {
    if (argc < 3 || std::string(argv[1]) != "--allow-network-and-recover") {
        std::fprintf(stderr, "usage: p2pair --allow-network-and-recover peer=<IPv4 address>[,<address>...] [key=value ...]\n");
        return 2;
    }
    pair::Options::Map kv{{"buffer", ""}, {"ppm", "0"}, {"clock_ppm", "0"}, {"auto", "0"}, {"check", "0"}, {"start_s", "0"}, {"quiet", "0"}};
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        const auto eq = a.find('=');
        const auto k = a.substr(0, eq);
        if (eq == std::string::npos || (!kv.count(k) && !pair::Options::keys().count(k))) { std::fprintf(stderr, "unknown argument %s\n", argv[i]); return 2; }
        kv[k] = a.substr(eq + 1);
    }
    pair::Options o;
    if (!o.parse(kv)) { std::fprintf(stderr, "bad argument: %s\n", o.error.c_str()); return 2; }
    double buffer = o.cfg.block, ppm = 0, clockPpm = 0, autoN = 0, check = 0, startS = 0, quiet = 0;
    if ((!kv["buffer"].empty() && !pair::Options::number(kv["buffer"], 16, 2048, buffer)) || !pair::Options::number(kv["ppm"], -1000, 1000, ppm) ||
        !pair::Options::number(kv["clock_ppm"], -1000, 1000, clockPpm) ||
        !pair::Options::number(kv["auto"], 0, 100, autoN) || !pair::Options::number(kv["check"], 0, 1, check) || !pair::Options::number(kv["start_s"], 0, 600, startS) ||
        !pair::Options::number(kv["quiet"], 0, 1, quiet)) {
        std::fprintf(stderr, "bad argument: buffer=, ppm=, clock_ppm=, auto=, check=, start_s= or quiet=\n");
        return 2;
    }
    const EngineHost engineHost;  // as a program that uses the engine (docs/INTEGRATION.md)
    if (!engineHost.ok()) { std::fprintf(stderr, "winsock\n"); return 2; }
    pair::Log log;
    if (!log.open(o.log)) { std::fprintf(stderr, "log file exists already or cannot be written\n"); return 2; }
    if (quiet == 1) log.quiet();
    std::this_thread::sleep_for(std::chrono::milliseconds(long(startS * 1000)));
    pair::eng::SimDevice dev({unsigned(buffer)});
    dev.setInput(o.input == "silence" ? 0 : o.input == "tone" ? 1 : 3, 375, o.cfg.amp, o.cfg.seed);
    dev.setPpm(ppm);
    o.cfg.input = InputSource::device;  // the virtual device's own signal
    pair::Host host;
    host.sleeper = EngineHost::sleeper();
    static double fast;
    static U origin;
    fast = 1 + clockPpm * 1e-6;
    origin = steadyUs(nullptr);
    if (clockPpm != 0) {
        host.clock = {nullptr, [](void*) noexcept -> U { return origin + U(double(steadyUs(nullptr) - origin) * fast); }};
        host.sleeper = {nullptr, [](void*, U until, Wake wake) {
                            const U at = origin + U(double(until - std::min(until, origin)) / fast);
#ifdef _WIN32
                            wintimer::winSleep(nullptr, at, wake);
#else
                            steadySleep(nullptr, at, wake);
#endif
                        }};
    }
    static std::atomic<char> key{0};
    host.command = [] { return key.exchange(0); };
    if (quiet == 0)
        std::thread([] {
            std::string s;
            while (std::getline(std::cin, s)) if (!s.empty()) key = s[0];
        }).detach();
    U nextTry = 0;
    int left = int(autoN);
    host.script = [&](const P2Engine& e) -> char {
        const U now = steadyUs(nullptr);
        if (left <= 0 || now < nextTry || e.session().outputOpen()) return 0;
        bool any = false;  // those that come later are heard without another r
        for (unsigned i = 0; i < e.peerSlots(); ++i) any |= e.peerStream(i) == StreamState::playing;
        if (!any) return 0;
        nextTry = now + 1000000;
        --left;
        return 'r';
    };
    const auto v = pair::run(dev, {"virtual", 48000, 0, 0, 1, 0, ""}, o, host, log);
    const bool safe = dev.overCeiling == 0;
    log.line("PAIR virtual peak=%.4f over_ceiling=%llu device_schedule_slips=%llu\n", double(dev.peak.load()), pair::ull(dev.overCeiling.load()), pair::ull(dev.late.load()));
    const bool ok = v.ran && v.contact && v.allHeard && v.everOpen && v.ends == 0 && v.outages == 0 && v.sentAll && safe && dev.peak > o.cfg.amp / 2;
    if (check == 1) log.line("PAIR check %s\n", ok ? "PASS" : "FAIL");
    return !v.ran ? 2 : check == 1 && !ok ? 3 : 0;
}
