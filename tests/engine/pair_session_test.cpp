// SPDX-License-Identifier: GPL-3.0-or-later
// BL-017: what tools/PairSession.hpp does and writes when something goes
// wrong. Two sessions in this process in real time, virtual devices, UDP on
// 127.0.0.1, nothing played.
//
//   pair_session_test held|reopen|silent|stall|self|leave|latency|echo|large DIR
//   pair_session_test options|own|three|back DIR      (BL-056: more than two)
//   pair_session_test keys DIR                        (BL-057: what the operator types)
//   pair_session_test console DIR                     (a console that takes nothing)
#include "ConsoleSession.hpp"
#include "Measure.hpp"
#include "PairSession.hpp"
#include "Recording.hpp"
#ifdef _WIN32
#include "WinTimer.hpp"
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include <fstream>
#include <iterator>
#include <tuple>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;

static std::atomic<int> failures{0};
static void expect(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    failures += !ok;
}

// The virtual device; its next open can be made to fail, as an unplugged one.
// cable >= 0: its input is its own output, one callback and so many frames later.
struct Device final : DeviceBackend, DeviceSink {
    int cable{-1};
    std::deque<float> wire;
    bool recorder{};  // BL-018: what a recorder at its input and output would take
    recording::Stereo taken;
    pair::eng::SimDevice d{{256}};
    std::atomic<bool> gone{false};
    DeviceSink* sink{};
    std::vector<std::string> outputs() override { return gone ? std::vector<std::string>{} : d.outputs(); }
    bool open(const DeviceRequest& r, Negotiated& a) override { return d.open(r, a); }
    bool start(DeviceSink& s) override { sink = &s; return d.start(cable < 0 && !recorder ? s : *this); }
    void stop() override { d.stop(); }
    void close() override { d.close(); }
    void started(double rate, int buffer) noexcept override { wire.assign(std::size_t(std::max(cable, 0) + buffer), 0.f); sink->started(rate, buffer); }
    void fault(DeviceFault f) noexcept override { sink->fault(f); }
    void capture(const float* const* ins, int channels, int frames) noexcept override {
        if (recorder) {
            if (taken.in.size() + std::size_t(frames) <= taken.in.capacity()) taken.in.insert(taken.in.end(), ins[0], ins[0] + frames);
            sink->capture(ins, channels, frames);
            return;
        }
        float x[4096]{};
        for (int i = 0; i < frames; ++i) { x[i] = -0.3f * wire.front(); wire.pop_front(); }  // quieter and turned over
        const float* in[]{x, x};
        sink->capture(in, channels, frames);
    }
    void render(float* const* outs, int channels, int frames) noexcept override {
        sink->render(outs, channels, frames);
        if (recorder) {
            if (taken.out.size() + std::size_t(frames) <= taken.out.capacity()) taken.out.insert(taken.out.end(), outs[0], outs[0] + frames);
            return;
        }
        wire.insert(wire.end(), outs[0], outs[0] + frames);
    }
};

struct Side {
    Device dev;
    std::string text;       // its log
    pair::Verdict v;
    std::string stallMs{"0"};
    pair::Options::Map more;       // further options
    bool otherClock{};             // this computer's clock is 3.7 s ahead of the other's and 60 ppm faster
    std::atomic<bool> mayRecover{true};
    std::function<char(double, const P2Engine&)> act;  // seconds, engine: an operator's key or 0
    void run(int port, int peerPort, double seconds, const std::string& path, U seed, bool toItself = false) {
        std::remove(path.c_str());
        pair::Options o;
        pair::Options::Map kv{{"peer", toItself ? "10.0.0.1" : "127.0.0.1"}, {"port", std::to_string(port)}, {"peer_port", std::to_string(peerPort)},
                      {"seconds", std::to_string(seconds)}, {"status_s", "2"}, {"stall_ms", stallMs}, {"log", path}};
        for (const auto& [k, x] : more) kv[k] = x;
        if (!o.parse(kv)) { expect(false, o.error); return; }
        if (toItself) inet_pton(AF_INET, "127.0.0.1", &o.peers.back().address.sin_addr);  // as one's own address in a network: every interface is open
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
            static const U begin = steadyUs(nullptr);
            if (otherClock) {
                static constexpr double fast = 1 + 60e-6;
                static constexpr U ahead = 3700000;
                h.clock = {nullptr, [](void*) noexcept -> U { return begin + ahead + U(double(steadyUs(nullptr) - begin) * fast); }};
                h.sleeper = {nullptr, [](void*, U until, Wake wake) {
                                 const U at = begin + U(double(until - std::min(until, begin + ahead)) / fast);
#ifdef _WIN32
                                 wintimer::winSleep(nullptr, at, wake);
#else
                                 steadySleep(nullptr, at, wake);
#endif
                             }};
            }
            const U t0 = steadyUs(nullptr);
            U next = 0;
            h.script = [&](const P2Engine& e) -> char {
                const U now = steadyUs(nullptr);
                if (act) if (const char k = act(double(now - t0) / 1e6, e)) return k;
                if (!mayRecover || now < next || e.session().outputOpen()) return 0;
                bool any = false;
                for (unsigned i = 0; i < e.peerSlots(); ++i) any |= e.peerStream(i) == StreamState::playing;
                if (!any) return 0;
                next = now + 500000;
                return 'r';
            };
            unsigned told = 0;
            h.messages = [&told] { ++told; };
            v = pair::run(dev, {"virtual", 48000, 0, 0, 1, 0, ""}, o, h, log);
            expect(!v.ran || told > 10, "the driver's messages are taken in every turn");
        }
        std::ifstream f(path);
        text.assign(std::istreambuf_iterator<char>(f), {});
    }
    bool has(const std::string& s) const { return text.find(s) != std::string::npos; }
    // The number after `key` in the summary line `line`, -1: not there. peer: "p2 " with several.
    double value(const std::string& line, const std::string& key, const std::string& peer = "") const {
        const auto a = text.find("PAIR " + peer + "summary " + line + " ");
        if (a == std::string::npos) return -1;
        const auto b = text.find(" " + key + "=", a);
        if (b == std::string::npos || b > text.find('\n', a)) return -1;
        return std::atof(text.c_str() + b + key.size() + 2);
    }
};

// BL-056: what peer= and peer_port= may be. No session, nothing is opened.
static void options() {
    const auto parse = [](const std::string& peer, const std::string& ports, const std::string& port, pair::Options& o, const std::string& echo = "0") {
        o = {};
        return o.parse({{"peer", peer}, {"peer_port", ports}, {"port", port}, {"echo", echo}});
    };
    pair::Options o;
    expect(parse("10.0.0.2", "", "47800", o) && o.peers.size() == 1 && o.peers[0].port == 47800 && o.cfg.peers == 1 && !o.loopback && o.cfg.net.anyInterface, "one address, as before");
    expect(parse("10.0.0.2", "", "50000", o) && o.peers[0].port == 50000, "port= is the peer's, too, unless peer_port= says otherwise");
    expect(parse("10.0.0.1,me,10.0.0.3,10.0.0.4,10.0.0.5,10.0.0.6", "", "47800", o) && o.peers.size() == 5 && o.me == 2 && o.cfg.peers == 5 && o.peers[0].number == 1 && o.peers[1].number == 3 &&
               o.peers[4].number == 6, "six musicians: the place in the list is the number, one's own is kept");
    expect(parse("10.0.0.1,10.0.0.2", "", "47800", o) && o.me == 0 && o.peers[1].number == 2, "me may be left out");
    expect(!parse("10.0.0.1,10.0.0.2,10.0.0.3,10.0.0.4,10.0.0.5,10.0.0.6", "", "47800", o), "a sixth peer is refused");
    for (const char* bad : {"", "me", "10.0.0.1,", ",10.0.0.1", "10.0.0.1,,10.0.0.2", "10.0.0.1, 10.0.0.2", "10.0.0.1,me,me", "10.0.0.1,name", "10.0.0.1,0.0.0.0", "10.0.0.1,224.0.0.1", "10.0.0.1,127.0.0.1", "127.0.0.1,10.0.0.1"})
        expect(!parse(bad, "", "47800", o), std::string("refused: peer=") + bad);
    expect(!parse("10.0.0.1,10.0.0.1", "", "47800", o) && !parse("10.0.0.1,10.0.0.1", "47800,47802", "47800", o), "the same address and ports twice");
    expect(parse("10.0.0.1,10.0.0.1", "47800,47803", "47800", o) && o.peers[1].port == 47803, "two computers behind one address, each with ports of its own");
    expect(!parse("127.0.0.1,127.0.0.1", "47810,47802", "47800", o) && !parse("127.0.0.1,127.0.0.1", "47810,47811", "47800", o) && parse("127.0.0.1,127.0.0.1", "47810,47820", "47800", o),
           "on one computer all ports are apart");
    expect(!parse("10.0.0.1,me,10.0.0.3", "1,2,3", "47800", o) && !parse("10.0.0.1,10.0.0.2", "47800,", "47800", o) && !parse("10.0.0.1,10.0.0.2", "47800,80", "47800", o), "refused: ports that are too many or impossible");
    expect(!parse("10.0.0.1,10.0.0.2", "", "47800", o, "1") && parse("10.0.0.1", "", "47800", o, "1"), "echo=1 with one peer only");
}

// A console that takes nothing, as the window's while text is selected in it:
// a pipe nobody reads. The file must have every line all the same (the window
// may be closed next), and whoever writes a line must not wait.
static void console(const std::string& path) {
#ifdef _WIN32
    const auto pipe = [](int* p) { return _pipe(p, 4096, _O_BINARY); };
    const auto dup = _dup, close = _close;
    const auto dup2 = _dup2;
    const auto number = _fileno;
    const auto read = [](int f, void* b, unsigned n) { return int(_read(f, b, n)); };
#else
    const auto number = fileno;
#endif
    constexpr int lines = 3000;  // more than any pipe holds
    std::remove(path.c_str());
    int ends[2];
    std::fflush(stdout);
    const int own = dup(number(stdout));
    if (own < 0 || pipe(ends) != 0) { expect(false, "a pipe"); return; }
    dup2(ends[1], number(stdout));
    close(ends[1]);
    std::size_t inFile = 0, taken = 0;
    double longestMs = 0;
    std::thread reader;
    {
        pair::Log log;
        const bool opened = log.open(path);
        for (int i = 0; opened && i < lines; ++i) {
            const U t = steadyUs(nullptr);
            log.line("line %04d ------------------------------------------------------------\n", i);
            longestMs = std::max(longestMs, double(steadyUs(nullptr) - t) / 1e3);
        }
        const auto count = [&] { std::ifstream f(path); std::string x; std::size_t n = 0; while (std::getline(f, x)) ++n; return n; };
        for (int i = 0; i < 500 && (inFile = count()) < std::size_t(lines); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        // The selection ends: the console takes everything after all.
        reader = std::thread([&] { char b[4096]; for (int n; (n = int(read(ends[0], b, sizeof b))) > 0;) taken += std::size_t(std::count(b, b + n, '\n')); });
    }
    dup2(own, number(stdout));  // the pipe's last writer: its reader ends
    close(own);
    reader.join();
    close(ends[0]);
    std::printf("     in the file while the console took nothing: %zu of %d; on the console afterwards: %zu; longest line() %.1f ms\n", inFile, lines, taken, longestMs);
    expect(inFile == std::size_t(lines), "a console that takes nothing does not hold up the log file");
    expect(taken == std::size_t(lines), "and gets every line once it takes them again");
    expect(longestMs < 100, "nor does it hold up who writes a line");
}

// BL-057: a Stop is never lost, and is done before what was typed around it.
static void keys() {
    const auto all = [](std::initializer_list<char> typed) {
        OperatorKeys k;
        for (const char c : typed) k.put(c);
        std::string t;
        while (const char c = k.take()) t += c;
        return t;
    };
    expect(all({}).empty() && all({'r'}) == "r", "one key is that key, once");
    expect(all({'s', 'i'}) == "si", "a key typed right after a Stop does not replace it");
    expect(all({'r', 's'}) == "s", "a Recover typed before a Stop is not done after it");
    expect(all({'s', 'r'}) == "sr", "a Recover typed after a Stop is done after it");
    expect(all({'q', 'i'}) == "qi" && all({'s', 'q'}) == "sq", "nor is the end of the session lost");
    expect(all({'i', 'b'}) == "b", "of the others the latest counts");
    // From another thread, as the console's: no Stop is missed.
    OperatorKeys k;
    std::atomic<bool> done{false};
    std::atomic<int> stops{0};
    constexpr int rounds = 2000;
    std::thread typist([&] {
        for (int i = 0; i < rounds; ++i) {
            const int seen = stops;
            k.put('r');
            k.put('s');
            k.put('i');
            while (stops == seen) std::this_thread::yield();
        }
        done = true;
    });
    while (!done) {
        const char c = k.take();
        if (!c) { std::this_thread::yield(); continue; }
        if (c == 's') ++stops;
    }
    typist.join();
    expect(stops == rounds, "every one of 2000 Stops from another thread arrives");
}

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
    Side a, b, c;
    const auto both = [&](double sa, double sb) {
        std::thread t([&] { b.run(port + 5, port, sb, dir + "-b.log", 2002); });
        a.run(port, port + 5, sa, dir + "-a.log", 1001);
        t.join();
    };
    if (s == "options") {
        options();
    } else if (s == "keys") {
        keys();
    } else if (s == "console") {
        console(dir + ".log");
#ifndef _WIN32
        static OperatorKeys key;
        const ConsoleSession session(key);
        std::raise(SIGINT);
        expect(key.take() == 'q', "Ctrl+C is the key q: the session ends with its summary");
#endif
    } else if (s == "own") {
        a.more = {{"peer", "10.0.0.1,10.0.0.2"}, {"peer_port", std::to_string(port + 5) + "," + std::to_string(port)}};
        a.run(port, port, 10, dir + "-a.log", 1001, true);
        expect(!a.v.ran && !a.v.everOpen && a.has("PAIR p2 error=peer= is this computer's own address") && a.dev.d.peak == 0.f, "one of several addresses is our own: an error, and never our own sound");
    } else if (s == "three") {
        // a and b from the start, c comes later and leaves before them. a has a
        // fourth address where a program listens that never answers.
        const auto ports = [&](std::initializer_list<int> p) { std::string t; for (const int x : p) t += (t.empty() ? "" : ",") + std::to_string(port + x); return t; };
        Port tx, rx, probe;
        expect(tx.open(false, std::uint16_t(port + 30)) && rx.open(false, std::uint16_t(port + 31)) && probe.open(false, std::uint16_t(port + 32)), "ports that never answer");
        a.more = {{"peer", "me,127.0.0.1,127.0.0.1,127.0.0.1"}, {"peer_port", ports({10, 20, 30})}};
        b.more = {{"peer", "127.0.0.1,me,127.0.0.1"}, {"peer_port", ports({0, 20})}};
        c.more = {{"peer", "127.0.0.1,127.0.0.1,me"}, {"peer_port", ports({0, 10})}};
        std::thread tb([&] { b.run(port + 10, port, 20, dir + "-b.log", 2002); });
        std::thread tc([&] { std::this_thread::sleep_for(std::chrono::seconds(4)); c.run(port + 20, port, 10, dir + "-c.log", 3003); });
        a.run(port, port, 20, dir + "-a.log", 1001);
        tb.join();
        tc.join();
        unsigned sound = 0, asked = 0;
        for (Port* p : {&tx, &rx, &probe})
            p->drain([&](char*, int n, const sockaddr_in&) { ++(p == &probe && n == probe::Message::size ? asked : sound); });
        std::printf("     to the silent address: %u questions, %u others\n", asked, sound);
        expect(sound == 0 && asked > 50 && a.has("PAIR p4 summary network the peer never answered") && a.has("PAIR p4 hint no answer") && !a.v.contact, "an address that never answers gets no sound, and does not hold up the others");
        bool calm = a.v.ends + b.v.ends + c.v.ends + a.v.outages + b.v.outages + c.v.outages == 0;
        for (auto [x, first, second] : {std::tuple{&a, "p2 ", "p3 "}, {&b, "p1 ", "p3 "}, {&c, "p1 ", "p2 "}})
            for (const char* p : {first, second}) calm &= x->value("quality", "lost_ms", p) + x->value("quality", "gap_ms", p) == 0;
        std::printf("     %s\n", calm ? "calm" : "disturbed: this computer was busy, only who was heard is checked");
        for (auto [x, first, second] : {std::tuple{&a, "p2 ", "p3 "}, {&b, "p1 ", "p3 "}, {&c, "p1 ", "p2 "}})
            for (const char* p : {first, second}) {
                expect(x->has(std::string("PAIR ") + p + "status") && x->value("quality", "original_pct", p) > (calm ? 99.9 : 1.0), std::string("each hears each: ") + p);
                expect(!calm || x->value("latency", "found", p) >= 1, "and finds its sound among the others'");
            }
        for (const auto* x : {&a, &b}) {
            expect(x->has("peer p3 answers") && x->has("peer p3 ended its session") && x->value("quality", "listened_s", "p3 ") > 4 && x->value("quality", "listened_s", "p3 ") < 11, "who comes later and leaves earlier is counted for that time");
            expect(!calm || (x->value("time", "recovers") == 1 && x->value("time", "counted_s") > 15), "heard without another r, and the others go on");
        }
        expect(c.v.contact && c.v.allHeard && !a.v.allHeard, "the verdict: everybody was heard, or not");
    } else if (s == "back") {
        // c ends its session and is started again; later its driver stops for good.
        const auto ports = [&](int p, int q) { return std::to_string(port + p) + "," + std::to_string(port + q); };
        Side again;
        a.more = {{"peer", "me,127.0.0.1,127.0.0.1"}, {"peer_port", ports(10, 20)}};
        b.more = {{"peer", "127.0.0.1,me,127.0.0.1"}, {"peer_port", ports(0, 20)}};
        c.more = again.more = {{"peer", "127.0.0.1,127.0.0.1,me"}, {"peer_port", ports(0, 10)}};
        again.act = [&, done = false](double t, const P2Engine&) mutable -> char {
            if (!done && t > 4) { done = true; again.mayRecover = false; again.dev.d.pause(); }
            return 0;
        };
        std::thread tb([&] { b.run(port + 10, port, 20, dir + "-b.log", 2002); });
        std::thread tc([&] {
            c.run(port + 20, port, 10, dir + "-c.log", 3003);
            std::this_thread::sleep_for(std::chrono::seconds(2));
            again.run(port + 20, port, 14, dir + "-c2.log", 4004);
        });
        a.run(port, port, 20, dir + "-a.log", 1001);
        tb.join();
        tc.join();
        for (const auto* x : {&a, &b}) {
            const char* other = x == &a ? "p2 " : "p1 ";
            const bool calm = x->v.ends == 0 && x->value("interruptions", "resumed", other) == 0;
            std::printf("     %s\n", calm ? "calm" : "disturbed: this computer was busy");
            expect(x->has("peer p3 ended its session") && x->has("peer p3 is back") && x->value("interruptions", "on_purpose", "p3 ") >= 1, "the time between its end and its return is on purpose");
            expect(!calm || x->value("interruptions", "resumed", "p3 ") == 0, "and no interruption of the line");
            expect(x->has("PAIR p3 t=") && x->has("result=not_back_at_the_end") && x->value("interruptions", "other", "p3 ") == 1 && x->value("quality", "lasting_silences", "p3 ") >= 1 && x->v.outages >= 1,
                   "who falls silent for good is counted, though the others keep the output open");
            expect(!calm || (x->value("interruptions", "other", other) == 0 && x->value("quality", "gap_ms", other) == 0), "and not booked on another");
        }
    } else if (s == "self") {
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
        expect(a.has("app output=fault action=reopen why=fault") && a.has("app output=closed action=reopen") && a.has("app output=open action=none"), "BL-023: the app's summary says to open it again");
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
        expect(a.has(limit ? "app output=fault action=reopen why=fault" : "app output=not_responding action=reopen") && a.has("app output=open action=none") && !b.has("app output=not_responding"), "BL-023: nor does the app's summary");
        expect(peak >= 0 && a.value("time", "recovers") == 2 && a.dev.d.peak > 0.01f, "opened again only with r, and the peer is heard");
    } else if (s == "leave") {
        both(14, 10);
        expect(a.has("peer ended its session") && a.v.ends == 0 && a.v.outages == 0, "the peer's end is no fault of the line");
        expect(a.value("locks", "no_ready_sources") == 0 && a.value("locks", "on_purpose") == 1 && a.value("interruptions", "locked") == 0 && a.value("sound", "stream_breaks") == 0,
               "nor in the summary");
        expect(a.value("quality", "listened_s") > 3 && a.value("quality", "locked_ms") == 0 && a.value("quality", "lasting_silences") == 0 && a.value("quality_output", "cpu_pct") > 0,
               "BL-025: nor in the quality of what was heard");
        for (const auto* x : {&a, &b}) expect(x->value("network", "lost") >= 0 && x->value("network", "lost") <= 2, "no question counts as lost on a whole line");
    } else if (s == "latency") {
        // Against the records of both devices, which share this computer's clock.
        trace::Trace ta, tb;
        for (auto [x, t] : {std::pair{&a, &ta}, {&b, &tb}}) { t->reserve(26, 256); x->dev.d.setTrace(t); }
        b.otherClock = true;
        both(25, 25);
        const auto truth = [](const trace::Trace& from, const trace::Trace& to, U seed) {
            const U n = to.output.count();
            auto m = measure::analyse(to.output, to.log[trace::handoff], from.log[trace::capture], seed, float(std::pow(10.0, -30 / 20.0)), n / 4, n - n / 8);
            std::printf("     device records: p50 %.2f ms, %.2f to %.2f\n", m.p50, m.minMs, m.maxMs);
            return m;
        };
        const auto mab = truth(ta, tb, 1001), mba = truth(tb, ta, 2002);
        const double ab = mab.p50, ba = mba.p50;
        // On a computer that is busy with something else the latency itself
        // jumps by whole callbacks: then what was measured must lie within
        // what there was (the exact values: path_latency).
        const bool calm = a.v.ends + b.v.ends + a.v.outages + b.v.outages == 0 && std::max(mab.maxMs - mab.minMs, mba.maxMs - mba.minMs) < 3;
        std::printf("     %s\n", calm ? "calm" : "disturbed: another comparison");
        const auto fits = [&](double x, const measure::Summary& m) { return calm ? std::fabs(x - m.p50) < 0.6 : x > m.minMs - 0.6 && x < m.maxMs + 0.6; };
        std::printf("     a->b %.2f ms, reported %.2f; b->a %.2f ms, reported %.2f\n", ab, b.value("latency", "p50"), ba, a.value("latency", "p50"));
        expect(fits(b.value("latency", "p50"), mab) && fits(a.value("latency", "p50"), mba), "each side reports the latency there was, whatever its clock shows");
        for (const auto* x : {&a, &b}) {
            const double mean = x->value("latency", "mean_of_both_ms");
            expect(calm ? std::fabs(mean - (ab + ba) / 2) < 0.6 : mean > (mab.minMs + mba.minMs) / 2 - 0.6 && mean < (mab.maxMs + mba.maxMs) / 2 + 0.6, "and the mean of both directions");
        }
        for (const auto* x : {&a, &b}) expect(x->value("latency", "found") >= 2 && x->value("latency", "found") >= x->value("latency", "of") - 1, "almost every piece is found");
        expect(a.has("latency_drivers peer_input_ms=unknown own_output_ms=unknown heard_with_drivers_ms=unknown"), "what no driver says is unknown, not 0");
    } else if (s == "echo") {
        a.more = {{"echo", "1"}};
        b.dev.cable = 480;
        a.dev.recorder = true;
        a.dev.taken.in.reserve(48000 * 40);
        a.dev.taken.out.reserve(48000 * 40);
        both(25, 25);
        const double device = a.value("latency_echo", "peer_device_ms"), is = (256 + 480) / 48.0;
        std::printf("     the peer's device and cable %.2f ms, reported %.2f\n", is, device);
        const bool calm = a.v.ends + b.v.ends + a.v.outages + b.v.outages == 0;
        std::printf("     %s\n", calm ? "calm" : "disturbed: a wider limit");
        expect(a.value("latency_echo", "found") >= 2 && std::fabs(device - is) < (calm ? 0.6 : 6), "a sound that comes back through the peer's cable gives the time of its device");
        expect(!b.has("latency_echo"), "only the side that asks");
        // BL-018: an outside recording of the same session, without its help.
        const auto rec = recording::measure(a.dev.taken, 600);
        const double back = a.value("latency_echo", "p50"), sum = 2 * a.value("latency", "mean_of_both_ms") + device;
        std::printf("     recorded there and back %.2f ms (found %u of %u, silences %u), the engine's own %.2f, both ways and the peer's device %.2f\n", rec.delay.middle(), rec.found, rec.tried,
                    rec.silences, back, sum);
        expect(rec.found >= 40 && std::fabs(rec.delay.middle() - back) < (calm ? 0.6 : 6) && std::fabs(rec.delay.middle() - sum) < (calm ? 1.2 : 12), "a recording from outside agrees with the engine's own measure");
    } else if (s == "large") {  // BL-041: the device takes 256 at once, with one block of 128 ahead
        a.more = {{"block", "128"}, {"lead", "1"}, {"autolead", "0"}};
        b.more = {{"block", "128"}, {"lead", "1"}};  // APR-010: opened with what it needs
        both(10, 10);
        const auto first = a.text.find("WARNING sound goes missing");
        expect(first != std::string::npos && a.has("the device takes 256 frames at once, too many for lead=1. Start again with lead=2 or a smaller device buffer"), "a device buffer that is too large for the lead is told");
        expect(first == std::string::npos || a.text.find("WARNING sound goes missing", first + 1) == std::string::npos, "once");
        expect(!b.has("WARNING sound goes missing"), "and not where it is not so");
        expect(a.has("lead set=1 used=1 added_ms=0.00 reason=as_set device_buffer=256 auto=0") && b.has("lead set=1 used=2 added_ms=2.67 reason=callback device_buffer=256 auto=1"), "the log has the lead set, the one used, and why");
    } else return 2;
    if (failures) std::printf("---- a\n%s---- b\n%s", a.text.c_str(), b.text.c_str());
    std::printf("SUMMARY failures=%d\n", failures.load());
    return failures ? 1 : 0;
}
