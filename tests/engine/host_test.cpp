// SPDX-License-Identifier: GPL-3.0-or-later
// BL-045: what a program gets that follows docs/INTEGRATION.md. Wall clock.
//   waits:  how late a worker wakes, with the engine's default wait and with
//           EngineHost's, 5.333 ms apart as the ticks of 256 frames
//   engine: an engine set up that way; both workers took the thread setup
#include "EngineHost.hpp"
#include "SimDevice.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
namespace eng = jamroom::audio::windows_lab::engine;
using U = std::uint64_t;

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}

// The median of how late, in us, 600 waits were (3.2 s).
static U late(const char* name, Sleeper s, int (*init)()) {
    std::vector<U> v;
    int joined = 0;
    std::thread([&] {
        joined = init ? init() : 0;
        U at = steadyUs(nullptr) + 5333;
        for (int i = 0; i < 600; ++i, at += 5333) {
            s.until(s.data, at, Wake::sleep);
            const U now = steadyUs(nullptr);
            v.push_back(now > at ? now - at : 0);
            // A wait that ended after the next time: from here on, not a row of no waits.
            if (now > at + 5333) at = now;
        }
    }).join();
    std::sort(v.begin(), v.end());
    const auto q = [&](double p) { return (unsigned long long)v[std::size_t(p * double(v.size() - 1))]; };
    std::printf("INFO wait %s: late median=%llu p95=%llu p99=%llu max=%llu us, thread_setup=%d\n", name, q(.5), q(.95), q(.99), q(1), joined);
    return v[v.size() / 2];
}

static void waits() {
    // Before any EngineHost: as a program that knows nothing of it.
    late("default", {nullptr, steadySleep}, nullptr);
    const EngineHost host;
    std::printf("INFO unthrottled=%d\n", int(host.unthrottled()));
    // The median: a shared computer stops any thread now and then.
    check(late("EngineHost", EngineHost::sleeper(), EngineHost::threadInit) < 1000, "a worker wakes less than 1 ms late (median)");
}

static void setUp() {
    const EngineHost host;
    check(host.ok(), "the host is ready");
    if (!host.ok()) return;
    eng::SimDevice dev({256});
    P2Engine e(dev, P2Config{}, {nullptr, steadyUs}, EngineHost::sleeper());
    e.setThreadInit(EngineHost::threadInit);
    check(e.portsOpen(), "its ports are open");
    check(e.open({"virtual", 48000, 0, 0, 1, 0, ""}) == OpenError::none, "the device opens");
    e.start();
    for (int i = 0; i < 100; ++i) {
        e.heartbeat();
        e.service();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const U ticks = e.stats().rxTicks.load(), worst = e.stats().rxWakeLateMaxUs.load();
    std::printf("INFO engine: rx_ticks=%llu rx_wake_late_max_us=%llu workers_set_up=%u\n", (unsigned long long)ticks, (unsigned long long)worst, e.threadInitOk());
#ifdef _WIN32
    check(e.threadInitOk() == 2, "both workers joined MMCSS");
    check(KeepAwake().ok(), "Windows takes the request not to put the computer to sleep");
    check(KeepAwake().ok(), "and again after it was given back");
#else
    check(e.threadInitOk() == 0, "nothing to set up here");
#endif
    check(ticks > 200, "the receiving worker runs");
    check(!e.session().outputOpen(), "the output stays locked without Recover");
    e.close();
}

int main(int argc, char** argv) {
    const std::string s = argc > 1 ? argv[1] : "";
    if (s == "waits") waits();
    else if (s == "engine") setUp();
    else { std::fprintf(stderr, "usage: host_test waits|engine\n"); return 2; }
    std::printf("%s\n", failures ? "FAILED" : "OK");
    return failures ? 1 : 0;
}
