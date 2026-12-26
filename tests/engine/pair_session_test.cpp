// SPDX-License-Identifier: GPL-3.0-or-later
// BL-017: what tools/PairSession.hpp does and writes when something goes
// wrong. Two sessions in this process in real time, virtual devices, UDP on
// 127.0.0.1, nothing played.
//
//   pair_session_test held|reopen|silent|stall|self|leave DIR
#include "PairSession.hpp"
#ifdef _WIN32
#include "WinTimer.hpp"
#endif

#include <fstream>
#include <iterator>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;

static std::atomic<int> failures{0};
static void expect(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    failures += !ok;
}

// The virtual device; its next open can be made to fail, as an unplugged one.
struct Device final : DeviceBackend {
    pair::eng::SimDevice d{{256}};
    std::atomic<bool> gone{false};
    DeviceSink* sink{};
    std::vector<std::string> outputs() override { return gone ? std::vector<std::string>{} : d.outputs(); }
    bool open(const DeviceRequest& r, Negotiated& a) override { return d.open(r, a); }
    bool start(DeviceSink& s) override { sink = &s; return d.start(s); }
    void stop() override { d.stop(); }
    void close() override { d.close(); }
};

struct Side {
    Device dev;
    std::string text;       // its log
    pair::Verdict v;
    std::string stallMs{"0"};
    std::atomic<bool> mayRecover{true};
    std::function<char(double, const P2Engine&)> act;  // seconds, engine: an operator's key or 0
    void run(int port, int peerPort, double seconds, const std::string& path, U seed, bool toItself = false) {
        std::remove(path.c_str());
        pair::Options o;
        if (!o.parse({{"peer", toItself ? "10.0.0.1" : "127.0.0.1"}, {"port", std::to_string(port)}, {"peer_port", std::to_string(peerPort)},
                      {"seconds", std::to_string(seconds)}, {"status_s", "2"}, {"stall_ms", stallMs}, {"log", path}})) { expect(false, o.error); return; }
        if (toItself) inet_pton(AF_INET, "127.0.0.1", &o.peer.sin_addr);  // as one's own address in a network: every interface is open
        {
            pair::Log log;
            expect(log.open(path), "log opened");
            pair::Log again;
            expect(!again.open(path), "a log that exists is not overwritten");
            log.quiet();
            dev.d.setInput(3, 0, o.cfg.amp, seed);
            o.cfg.input = InputSource::device;
            pair::Host h;
#ifdef _WIN32
            h.sleeper = {nullptr, wintimer::winSleep};
#endif
            const U t0 = steadyUs(nullptr);
            U next = 0;
            h.script = [&](const P2Engine& e) -> char {
                const U now = steadyUs(nullptr);
                if (act) if (const char k = act(double(now - t0) / 1e6, e)) return k;
                if (!mayRecover || now < next || e.session().outputOpen() || e.peerStream(0) != StreamState::playing) return 0;
                next = now + 500000;
                return 'r';
            };
            v = pair::run(dev, {"virtual", 48000, 0, 0, 1, 0, ""}, o, h, log);
        }
        std::ifstream f(path);
        text.assign(std::istreambuf_iterator<char>(f), {});
    }
    bool has(const std::string& s) const { return text.find(s) != std::string::npos; }
    // The number after `key` in the summary line `line`, -1: not there.
    double value(const std::string& line, const std::string& key) const {
        const auto a = text.find("PAIR summary " + line + " ");
        if (a == std::string::npos) return -1;
        const auto b = text.find(" " + key + "=", a);
        if (b == std::string::npos || b > text.find('\n', a)) return -1;
        return std::atof(text.c_str() + b + key.size() + 2);
    }
};

int main(int argc, char** argv) {
    if (argc < 3) return 2;
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 2;
    const wintimer::TimerResolution timerResolution;
#endif
    aoo_initialize();
    const std::string s = argv[1], dir = std::string(argv[2]) + "/pair-session-" + argv[1];
    const int port = 23000 + int(std::random_device{}() % 700) * 10;
    Side a, b;
    const auto both = [&](double sa, double sb) {
        std::thread t([&] { b.run(port + 5, port, sb, dir + "-b.log", 2002); });
        a.run(port, port + 5, sa, dir + "-a.log", 1001);
        t.join();
    };
    if (s == "self") {
        a.run(port, port, 10, dir + "-a.log", 1001, true);
        expect(!a.v.ran && !a.v.everOpen && a.has("this computer's own address") && a.dev.d.peak == 0.f, "peer= is our own address: an error, and never our own sound");
    } else if (s == "held") {
        // a's owner is held up once; b must be able to see that it hears nothing.
        a.act = [&, done = false](double t, const P2Engine&) mutable -> char {
            if (t > 4) a.mayRecover = false;
            if (!done && t > 5) { done = true; std::this_thread::sleep_for(std::chrono::milliseconds(600)); }
            return 0;
        };
        both(12, 12);
        expect(a.has("held up for") && a.has("sending stopped reason=owner_lease") && a.has("sending=no"), "a says that it stopped sending, and why");
        expect(b.has("peer_sending=no"), "b says that the peer sends silence");
        expect(!a.v.sentAll && a.value("sending", "silent_while_open_s") > 3, "the summary has the silent time");
    } else if (s == "reopen") {
        // Everything counts from when the output has been open for a while (t1).
        a.act = [&, step = 0, t1 = 0.0](double t, const P2Engine& e) mutable -> char {
            if (step == 0 && t > 3 && e.session().outputOpen()) { step = 1; t1 = t; a.dev.gone = true; a.dev.sink->fault(DeviceFault::disconnected); return 0; }
            if (step == 1 && t > t1 + 0.5) { step = 2; return 'i'; }  // the status now: the regular one may just have been written
            if (step == 2 && t > t1 + 1) { step = 3; return 't'; }
            if (step == 3 && t > t1 + 2) { step = 4; a.dev.gone = false; return 't'; }
            if (step == 4 && t > t1 + 9) { step = 5; a.dev.d.clearMeters(); }
            return 0;
        };
        both(16, 16);
        expect(a.has("restart not_listed") && a.has("restart none"), "one restart failed, the next one worked");
        expect(a.dev.d.peak > 0.01f && a.has("device_fault reason=disconnected") && a.has("state=faulted:disconnected") && a.has("stream=unknown"), "the peer is heard again after r");
        expect(a.has("state=faulted:disconnected output=locked sending=no") && b.has("peer_sending=no"), "neither side takes the closed device for one that sends");
        expect(a.value("locks", "fault") == 1, "the lock is counted as a fault");
        expect(a.value("quality", "locked_ms") > 1500 && a.value("quality", "original_pct") < 95 && a.value("quality_output", "output_silent_ms") >= 0,
               "BL-025: the time without the device until r is no time the peer was heard");
    } else if (s == "silent" || s == "stall") {
        // The driver stops calling for 3 s and says nothing; t and r a second later.
        const bool limit = s == "stall";
        if (limit) a.stallMs = "500";
        float peak = -1;
        a.act = [&, step = 0, t1 = 0.0](double t, const P2Engine& e) mutable -> char {
            if (step == 0 && t > 3 && e.session().outputOpen()) { step = 1; t1 = t; a.mayRecover = false; a.dev.d.pause(); }
            if (step == 1 && t > t1 + 2.9) { step = 2; a.dev.d.clearMeters(); }
            if (step == 2 && t > t1 + 3) { step = 3; a.dev.d.resume(); }
            if (step == 3 && t > t1 + 4) { step = 4; peak = a.dev.d.peak; return 't'; }
            if (step == 4 && t > t1 + 4.5) { step = 5; a.mayRecover = true; }
            if (step == 5 && t > t1 + 8) { step = 6; a.dev.d.clearMeters(); }
            return 0;
        };
        both(16, 16);
        if (limit) expect(a.has("device_fault reason=stalled") && a.value("locks", "fault") == 1 && peak == 0.f, "a fault: nothing is played when the driver comes back");
        else expect(a.has("device open but silent") && a.has("device calls again after") && !a.has("device_fault"), "a says that its driver does not call");
        expect(!b.has("device open but silent") && !b.has("device_fault"), "b does not");
        expect(peak >= 0 && a.value("time", "recovers") == 2 && a.dev.d.peak > 0.01f, "opened again only with r, and the peer is heard");
    } else if (s == "leave") {
        both(14, 10);
        expect(a.has("peer ended its session") && a.v.ends == 0 && a.v.outages == 0, "the peer's end is no fault of the line");
        expect(a.value("locks", "no_ready_sources") == 0 && a.value("locks", "on_purpose") == 1 && a.value("interruptions", "locked") == 0 && a.value("sound", "stream_breaks") == 0,
               "nor in the summary");
        expect(a.value("quality", "listened_s") > 3 && a.value("quality", "locked_ms") == 0 && a.value("quality", "lasting_silences") == 0 && a.value("quality_output", "cpu_pct") > 0,
               "BL-025: nor in the quality of what was heard");
        for (const auto* x : {&a, &b}) expect(x->value("network", "lost") >= 0 && x->value("network", "lost") <= 2, "no question counts as lost on a whole line");
    } else return 2;
    if (failures) std::printf("---- a\n%s---- b\n%s", a.text.c_str(), b.text.c_str());
    std::printf("SUMMARY failures=%d\n", failures.load());
    return failures ? 1 : 0;
}
