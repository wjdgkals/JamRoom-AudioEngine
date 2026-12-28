// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// BL-017 (docs/PAIR_TEST_GUIDE_KO.md): one side of a session between two
// computers, and its log. Shared by `p2win pair` (a real device) and p2pair (a
// virtual one, for the tests). Each side runs its own; nothing is merged here.
//
// The output starts locked and opens only when the operator types r (explicit
// Recover); nothing reopens it by itself. UDP goes to the one address given
// with peer=, unencrypted and without authentication: known peers only.
// The log carries no addresses, device names, user names or paths.
#include "PathLatency.hpp"
#include "PeerProbe.hpp"
#include "PlayingQuality.hpp"
#include "SilenceReport.hpp"
#include "device/SimDevice.hpp"  // faultName, openErrorName

#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <numeric>
#include <string>
#include <utility>

namespace jamroom::audio::p2::pair {

namespace eng = jamroom::audio::windows_lab::engine;
using ull = unsigned long long;

// Lines go to the console and the file on a thread of their own: a console
// that does not take them (text selected in its window) must not hold up the
// owner, whose heartbeat the engine needs four times a second.
class Log {
public:
    Log() : writer_([this] { write(); }) {}
    ~Log() {
        { std::lock_guard<std::mutex> g(m_); done_ = true; }
        more_.notify_one();
        writer_.join();
        if (f_) std::fclose(f_);
    }
    // Before the first line. An earlier log is never overwritten.
    bool open(const std::string& path) {
        if (path.empty()) return true;
        if (auto* old = std::fopen(path.c_str(), "r")) { std::fclose(old); return false; }
        return (f_ = std::fopen(path.c_str(), "w")) != nullptr;
    }
    void quiet() { console_ = false; }
    void line(const char* fmt, ...) {
        char b[2048];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(b, sizeof b, fmt, ap);
        va_end(ap);
        { std::lock_guard<std::mutex> g(m_); lines_.emplace_back(b); }
        more_.notify_one();
    }
private:
    void write() {
        std::unique_lock<std::mutex> g(m_);
        for (;;) {
            more_.wait(g, [this] { return done_ || !lines_.empty(); });
            if (lines_.empty()) return;
            const std::string s = std::move(lines_.front());
            lines_.pop_front();
            g.unlock();
            if (f_) { std::fputs(s.c_str(), f_); std::fflush(f_); }
            if (console_) { std::fputs(s.c_str(), stdout); std::fflush(stdout); }
            g.lock();
        }
    }
    std::FILE* f_{};
    std::atomic<bool> console_{true};
    std::mutex m_;
    std::condition_variable more_;
    std::deque<std::string> lines_;
    bool done_{};
    std::thread writer_;
};

struct Options {
    P2Config cfg{};
    sockaddr_in peer{};       // address only, the port is peerPort
    int port{47800}, peerPort{47800};  // three in a row: the engine sends from the first, receives on the second, the probe has the third
    double seconds{600}, statusS{10}, levelDb{-30};
    std::string input{"ident"}, log;
    bool echo{};              // BL-017: the peer sends our sound back through a cable; time it
    bool loopback{};          // the peer is on this computer: loopback only
    std::string error;

    using Map = std::map<std::string, std::string>;
    static const Map& keys() {
        static const Map k{{"peer", ""}, {"port", "47800"}, {"peer_port", ""}, {"seconds", "600"}, {"status_s", "10"}, {"level_db", "-30"},
                           {"input", "ident"}, {"log", ""}, {"block", "256"}, {"lead", "2"}, {"autolead", ""}, {"aoo_ms", ""}, {"occ", ""}, {"adapt", ""},
                           {"hold_ms", ""}, {"conceal", ""}, {"resend", ""}, {"stall_ms", ""}, {"skip", ""}, {"stereo", "0"}, {"sinc", "0"}, {"limit", "0"}, {"repeat", "0"}, {"prio", "0"}, {"echo", "0"}, {"legacy", "0"}};
        return k;
    }
    static bool number(const std::string& s, double lo, double hi, double& v) {
        char* end = nullptr;
        v = std::strtod(s.c_str(), &end);
        return !s.empty() && end && !*end && v >= lo && v <= hi;
    }
    // Every key with a value: refused if it is not a possible one, never replaced by another.
    bool parse(const Map& kv) {
        const auto get = [&](const char* k) { const auto i = kv.find(k); return i == kv.end() ? keys().at(k) : i->second; };
        const auto num = [&](const char* k, double lo, double hi, double& v) {
            if (number(get(k), lo, hi, v)) return true;
            error = std::string(k) + "=" + get(k) + " (from " + std::to_string(int(lo)) + " to " + std::to_string(int(hi)) + ")";
            return false;
        };
        double v = 0;
        peer.sin_family = AF_INET;
        const std::string ip = get("peer");
        const bool parsed = inet_pton(AF_INET, ip.c_str(), &peer.sin_addr) == 1;
        const U a = parsed ? ntohl(peer.sin_addr.s_addr) : 0;
        if (!parsed || a >> 24 == 0 || a >> 28 >= 14) { error = "peer= must be the other computer's IPv4 address"; return false; }
        loopback = a >> 24 == 127;
        if (!num("port", 1024, 65533, v)) return false;
        port = peerPort = int(v);
        if (!get("peer_port").empty()) {
            if (!num("peer_port", 1024, 65533, v)) return false;
            peerPort = int(v);
        }
        if (loopback && std::abs(port - peerPort) < 3) { error = "two sessions on one computer need ports at least 3 apart (port=, peer_port=)"; return false; }
        if (!num("seconds", 10, 7200, seconds) || !num("status_s", 1, 600, statusS) || !num("level_db", -60, -12, levelDb)) return false;
        if (get("legacy") == "1") cfg.previousDefaults();
        else if (get("legacy") != "0") { error = "legacy=0|1"; return false; }
        if (!num("block", 64, 256, v)) return false;
        cfg.block = unsigned(v);
        if (cfg.block != 64 && cfg.block != 128 && cfg.block != 256) { error = "block=64|128|256"; return false; }
        if (!num("lead", 1, 15, v)) return false;
        cfg.lead = unsigned(v);
        if (!get("autolead").empty()) { if (!num("autolead", 0, 1, v)) return false; cfg.autoLead = v == 1; }  // APR-010
        cfg.aooBufferMs = cfg.block == 256 ? 10 : 5;
        if (!get("aoo_ms").empty()) { if (!num("aoo_ms", 1, 100, v)) return false; cfg.aooBufferMs = int(v); }
        if (!get("occ").empty()) { if (!num("occ", 0, 5, v)) return false; cfg.occupancy.mode = int(v); }
        if (!get("resend").empty()) { if (!num("resend", -2, 64, v)) return false; cfg.aooResendLimit = int(v); }
        if (!get("hold_ms").empty()) { if (!num("hold_ms", 0, 500, v)) return false; cfg.recovery.supplyHoldMs = unsigned(v); }
        if (!get("stall_ms").empty()) { if (!num("stall_ms", 0, 5000, v)) return false; cfg.deviceStallMs = unsigned(v); }
        if (!get("skip").empty()) { if (!num("skip", 0, 1, v)) return false; cfg.recovery.skipStall = v == 1; }
        if (!num("stereo", 0, 1, v)) return false;
        cfg.sendChannels = v == 1 ? 2 : 1;  // BL-015
        if (!num("sinc", 0, 1, v)) return false;
        cfg.sincResampler = v == 1;  // BL-016
        if (!num("limit", 0, 1, v)) return false;
        cfg.limiter = v == 1;  // BL-049
        cfg.repeatAuto = get("repeat") == "auto";  // BL-051
        if (!cfg.repeatAuto) {
            if (!num("repeat", 0, 4, v)) return false;
            cfg.repeatAfter = unsigned(v);  // BL-050
        }
        if (!num("prio", 0, 1, v)) return false;
        const bool priority = v == 1;  // BL-052
        if (!num("echo", 0, 1, v)) return false;
        echo = v == 1;
        if (!get("conceal").empty()) { if (!num("conceal", 0, 1, v)) return false; cfg.recovery.conceal = v == 1; }
        if (!get("adapt").empty() && !cfg.adaptive.set(get("adapt"))) { error = "adapt=0|1|low|stability"; return false; }
        input = get("input");
        if (input != "ident" && input != "tone" && input != "silence" && input != "device") { error = "input=ident|tone|silence|device"; return false; }
        cfg.input = input == "device" ? InputSource::device : input == "tone" ? InputSource::tone : input == "silence" ? InputSource::silence : InputSource::ident;
        cfg.seed = std::random_device{}() | 1u;  // not the peer's noise: a sound must be found in one place only
        cfg.amp = float(std::pow(10.0, levelDb / 20.0));
        cfg.net = {!loopback, std::uint16_t(port), std::uint16_t(port + 1), priority};
        log = get("log");
        return true;
    }
    sockaddr_in at(int offset) const {
        auto a = peer;
        a.sin_port = htons(std::uint16_t(peerPort + offset));
        return a;
    }
};

// What the program around it provides.
struct Host {
    MonotonicClock clock{nullptr, steadyUs};
    Sleeper sleeper{nullptr, steadySleep};
    int (*threadInit)(){};
    std::function<char()> command;        // the operator's next key, 0: none
    std::function<char(const P2Engine&)> script;  // p2pair's virtual device only: keys without an operator
    std::function<bool()> deviceIsFree;   // false: another program owns the device (checked before every open)
    std::function<std::pair<int, int>()> latency;  // what the driver of the open device says: input, output frames; -1: unknown
    std::function<void(Log&)> opened;     // after every successful open (driver latency)
};

struct Verdict {
    bool ran{}, everOpen{}, contact{};
    U ends{}, outages{};  // locks and interruptions, not those after an end on purpose (peer or operator)
    bool sentAll{};       // the input was sent all the time the output was open
    double openS{};
};

// The mean queue per status interval, over the longest time the sound went on
// without a break. The first minute is left out: the engine still takes away
// what piled up at the start.
class QueueTrack {
public:
    static constexpr double skipS = 60;
    struct Part {
        double n{}, sx{}, sy{}, sxx{}, sxy{}, corr{}, first{}, last{}, low{1e9}, high{-1}, from{}, to{};
        double span() const { return n ? to - from : 0; }
        bool valid() const { return n >= 6; }
        double perMinute() const { const double d = n * sxx - sx * sx; return d > 0 ? 60 * (n * sxy - sx * sy) / d : 0; }
    };
    void restart() { now_ = {}; begun_ = -1; }  // the output opened, the device or the stream started again
    void add(double t, double intervalS, double queueMs, double correctionPpm) {
        if (begun_ < 0) begun_ = t - intervalS;
        if (t - intervalS - begun_ < skipS) return;
        auto& p = now_;
        if (!p.n) { p.from = t - intervalS; p.first = queueMs; }
        const double x = t - p.from;
        ++p.n; p.sx += x; p.sy += queueMs; p.sxx += x * x; p.sxy += x * queueMs; p.corr += correctionPpm;
        p.last = queueMs;
        p.low = std::min(p.low, queueMs);
        p.high = std::max(p.high, queueMs);
        p.to = t;
        if (p.span() > best_.span()) best_ = p;
    }
    const Part& longest() const { return best_; }
private:
    Part now_{}, best_{};
    double begun_{-1};
};

// Middle of the values given (the rate estimates of the last 20 s move by some ppm).
struct Middle {
    std::vector<double> v;
    void add(double x) { v.push_back(x); }
    std::string text() const {
        if (v.empty()) return "unknown";
        auto w = v;
        std::nth_element(w.begin(), w.begin() + std::ptrdiff_t(w.size() / 2), w.end());
        return number(w[w.size() / 2]);
    }
    static std::string number(double x) {
        char b[32];
        std::snprintf(b, sizeof b, "%.2f", x);
        return b;
    }
};

inline Verdict run(DeviceBackend& device, const DeviceRequest& request, const Options& o, const Host& host, Log& log) {
    Verdict v;
    const auto fail = [&](const char* why) { log.line("PAIR error=%s\n", why); return v; };
    const auto clock = [&] { return host.clock.now(host.clock.data); };
    probe::Link link(host.clock);
    if (!link.open(!o.loopback, std::uint16_t(o.port + 2))) return fail("port in use (port= gives the first of three)");
    NetPriority linkPriority;  // after the link: gone before its port
    if (o.cfg.net.priority) link.prioritize(linkPriority, o.at(2));
    playing::MeteredDevice metered(device);  // BL-025: destroyed after the engine that uses it
    metered.meter().watch(false);
    latency::Tap tap(metered, host.clock);  // BL-017
    P2Engine e(tap, o.cfg, host.clock, host.sleeper);
    if (o.cfg.input != InputSource::device) tap.synthetic(&e);
    latency::Meter meter(tap, link, host.clock, o.echo);
    meter.listen();
    if (!e.portsOpen()) return fail("port in use (port= gives the first of three)");
    if (host.threadInit) e.setThreadInit(host.threadInit);
    if (e.addRemote(o.at(1), o.at(0), 1) != 0) return fail("peer address");
    const auto free = [&] { return !host.deviceIsFree || host.deviceIsFree(); };
    if (!free()) return fail("daw_bridge_active (a JamRoom Bridge plugin is active in a DAW; the DAW owns the audio device)");
    log.line("PAIR config rate=%u buffer=%d inputs=%d input=%s level_db=%.1f block=%u lead=%u aoo_ms=%d seconds=%.0f same_computer=%d echo=%d stall_ms=%u %s\n", request.rate, request.buffer,
             request.inputs, o.input.c_str(), o.levelDb, o.cfg.block, o.cfg.lead, o.cfg.aooBufferMs, o.seconds, int(o.loopback), int(o.echo), o.cfg.deviceStallMs, optionsText(o.cfg).c_str());
    auto err = e.open(request);
    if (err != OpenError::none) {
        log.line("PAIR error=device open %s\n", eng::openErrorName(err));
        if (err == OpenError::callback) log.line("PAIR %s\n", silence::leadText(e).c_str());
        return v;
    }
    std::pair<int, int> driver{-1, -1};  // BL-017: input, output frames; no input: none to tell
    const auto opened = [&] {
        if (host.latency) driver = host.latency();
        if (o.cfg.input != InputSource::device) driver.first = -1;
        const auto& g = e.session().negotiated();
        log.line("PAIR device_open rate=%.0f buffer=%d outputs=%d inputs=%d\n", g.rate, g.buffer, g.outputs, g.inputs);
        log.line("PAIR %s\n", silence::leadText(e).c_str());
        if (host.opened) host.opened(log);
    };
    opened();
    e.start();
    link.start(o.at(2), std::uint16_t(o.cfg.block));
    meter.start();
    log.line("PAIR ready: r=Recover (opens the output), s=emergency Stop, t=restart device, i=status, q=quit\n");

    const double toMs = 1000.0 / (e.rate() > 0 ? e.rate() : 48000.0);
    const auto& p = e.peerStats(0);
    const auto& st = e.stats();
    struct Counts {
        U lost{}, zeroed{}, late{}, asked{}, resent{}, breaks{}, txLate{}, rxLate{}, fillSum{}, fillN{};
        Counts& operator+=(const Counts& b) { return apply(b, 1); }
        Counts operator-(const Counts& b) const { Counts a = *this; a.apply(b, ~U(0)); return a; }
    private:
        Counts& apply(const Counts& b, U k) {
            lost += k * b.lost; zeroed += k * b.zeroed; late += k * b.late; asked += k * b.asked; resent += k * b.resent; breaks += k * b.breaks;
            txLate += k * b.txLate; rxLate += k * b.rxLate; fillSum += k * b.fillSum; fillN += k * b.fillN;
            return *this;
        }
    };
    const auto counts = [&] {
        Counts c;
        c.lost = p.aooLost; c.zeroed = p.framesZeroed; c.late = p.margin.tooLate; c.asked = p.resendAsked; c.resent = p.aooResent; c.breaks = p.gaps;
        c.txLate = st.txLate; c.rxLate = st.rxLate; c.fillSum = p.fillSum; c.fillN = p.fillN;
        return c;
    };
    // What counts for the summary: while the output is open and the peer has not ended its session.
    Counts was{}, from{}, total{};
    unsigned channels = 0;  // BL-015: of the peer's stream
    bool counting = false, open = false, left = false, there = false, sending = false, openWhole = false, wasSending = true;
    double countS = 0, openS = 0, openSince = 0, countSince = 0, silentS = 0, awayS = 0, lastT = 0, longestPause = 0, statusAt = 0;
    double nextStatus = o.statusS;
    U pauses = 0, sendOffs = 0, recovers = 0, recoverId = 0, deviceSince = steadyUs(nullptr);
    U ends[6]{}, meant[6]{};  // locks by reason; meant: after the peer's or the operator's own end
    U seen[6]{};
    U outN[4]{}, outWhy[4]{}, outMeant = 0, outLong = 0, outFrames = 0;
    QueueTrack queue;
    playing::Listening heard;
    playing::Breaks breaks;
    const double cpu0 = playing::cpuSeconds();
    Middle devicePpm, peerPpm;
    bool stoppedByOperator = false, faulted = false, deviceSilent = false;
    U callbacksWere = 0, callbackAt = steadyUs(nullptr);
    constexpr OutputEnd reasons[]{OutputEnd::none, OutputEnd::noReadySources, OutputEnd::deadline, OutputEnd::stopped, OutputEnd::fault, OutputEnd::other};
    const auto takeOutages = [&](double t) {
        Outage x{};
        while (e.takeOutage(x)) {
            if (!x.heard) continue;  // the output was locked: nobody heard it
            if (left || stoppedByOperator) { ++outMeant; continue; }
            breaks.add(x, toMs);
            ++outN[std::size_t(x.result) & 3];
            ++outWhy[std::size_t(x.why) & 3];
            if (x.lasting()) log.line("PAIR t=%.1f interruption why=%s result=locked (silent until r)\n", t, shortageName(x.why));
            else {
                outLong = std::max(outLong, x.frames);
                outFrames += x.frames;
                log.line("PAIR t=%.1f interruption ms=%.1f why=%s result=%s silent_ms=%.1f filled_ms=%.1f\n", t, double(x.frames) * toMs, shortageName(x.why), outageResultName(x.result),
                         double(x.silent) * toMs, double(x.filled) * toMs);
            }
        }
    };
    const auto noteEnds = [&](double t) {
        for (int i = 1; i < 6; ++i) {
            const U n = e.session().outputEndCount(reasons[i]);
            if (n == seen[i]) continue;
            const bool onPurpose = left || stoppedByOperator;
            (onPurpose ? meant : ends)[i] += n - seen[i];
            seen[i] = n;
            log.line("PAIR t=%.1f output_locked reason=%s%s\n", t, outputEndName(reasons[i]), left ? " (the peer ended its session)" : " (type r to open it again)");
        }
    };
    // Counting begins or ends when the output opens or closes, or the peer leaves or comes back.
    const auto count = [&](bool yes, double t) {
        if (yes == counting) return;
        counting = yes;
        if (yes) { from = counts(); countSince = t; }
        else { total += counts() - from; countS += t - countSince; }
    };
    // BL-023: what an app would show, told once it has stayed so for a while.
    struct { EngineSummary::Output output{}; EngineSummary::Action action{}; OutputEnd why{}; bool lost{}; double since{-1}; bool said{}; } app;
    std::string tooLong;  // BL-041: as told
    const auto tellApp = [&](double t) {
        const auto r = e.summary();
        if (const auto x = silence::callbackText(e, r); !x.empty() && x != tooLong) log.line("PAIR t=%.1f %s\n", t, (tooLong = x).c_str());
        if (app.since < 0 || r.output != app.output || r.action != app.action || r.why != app.why || r.ownerLost != app.lost) app = {r.output, r.action, r.why, r.ownerLost, t, false};
        if (app.said || t - app.since < 0.25) return;
        app.said = true;
        log.line("PAIR t=%.1f app output=%s action=%s why=%s owner_lost=%d peer=%s\n", t, summaryName(r.output), summaryName(r.action), outputEndName(r.why), int(r.ownerLost), summaryName(r.peers[0].sound));
    };
    const U t0 = steadyUs(nullptr);
    double t = 0;
    for (bool quit = false; !quit;) {
        t = double(steadyUs(nullptr) - t0) / 1e6;
        if (t >= o.seconds) break;
        const double pause = t - std::exchange(lastT, t);
        e.heartbeat();
        if (pause > 0.2) {  // the engine stops sending after 0.25 s without its owner
            ++pauses;
            longestPause = std::max(longestPause, pause);
            log.line("PAIR t=%.1f this program was held up for %.0f ms\n", t, pause * 1000);
        }
        if (link.self()) {
            log.line("PAIR error=peer= is this computer's own address\n");
            break;
        }
        const auto state = e.service();
        // Said when it happens: the next status line may come after a restart.
        if (const bool f = state == DeviceState::faulted; f != faulted) {
            faulted = f;
            if (f) log.line("PAIR t=%.1f device_fault reason=%s (type t to open it again, then r)\n", t, eng::faultName(e.session().fault()));
        }
        // A driver can stop calling without saying so: the session stays open.
        const U callbacks = st.callbacks.load(), at = steadyUs(nullptr);
        const bool moved = callbacks != callbacksWere || state != DeviceState::open;
        if (moved) {
            if (deviceSilent && state == DeviceState::open) log.line("PAIR t=%.1f device calls again after %.1f s (type t, then r: without t nothing is heard for as long again)\n", t, double(at - callbackAt) / 1e6);
            deviceSilent = false;
            callbacksWere = callbacks;
            callbackAt = at;
        } else if (!deviceSilent && at - callbackAt > 1000000) {
            deviceSilent = true;
            log.line("PAIR t=%.1f device open but silent for 1 s: its driver does not call (type t, then r)\n", t);
        }
        Result r{};
        while (e.poll(r)) {
            if (r.command.kind != CommandKind::recover || r.command.id != recoverId) continue;
            if (r.outcome == Outcome::applied) {
                (void)e.enableSend();
                stoppedByOperator = false;
                ++recovers;
                log.line("PAIR t=%.1f recover applied (output open)\n", t);
            } else {
                log.line("PAIR t=%.1f recover not applied%s (reason %d)\n", t, r.reason == Reason::streamNotReady ? ": nothing to play from the peer yet, type r again" : "", int(r.reason));
            }
        }
        const U answered = link.lastAnswerUs();
        char key = host.command ? host.command() : 0;
        if (!key && host.script) key = host.script(e);
        switch (key) {
        case 'r': {
            // Until the peer has answered it could be this computer itself: its own sound in its own output.
            if (!answered) { log.line("PAIR t=%.1f recover refused: the peer has not answered yet, type r again when it has\n", t); break; }
            const auto q = e.submitRecover(++recoverId);
            log.line("PAIR t=%.1f recover requested%s\n", t, q.outcome == Outcome::accepted ? "" : ": refused");
            break;
        }
        case 's':
            stoppedByOperator = true;
            metered.meter().watch(false);
            log.line("PAIR t=%.1f emergency_stop ack=%d\n", t, int(e.emergencyStop()));
            break;
        case 't':
            if (!free()) { log.line("PAIR t=%.1f restart refused: daw_bridge_active\n", t); break; }
            if (e.session().outputOpen()) { stoppedByOperator = true; metered.meter().watch(false); }
            err = e.restart();
            if (err == OpenError::none) e.start();  // restart() starts the workers only if they ran: not after one that failed
            deviceSince = callbackAt = steadyUs(nullptr);
            deviceSilent = faulted = false;  // another device now: said again if it is no better
            queue.restart();
            log.line("PAIR t=%.1f restart %s (output locked: type r)\n", t, eng::openErrorName(err));
            if (err == OpenError::none) opened();
            else if (err == OpenError::callback) log.line("PAIR t=%.1f %s\n", t, silence::leadText(e).c_str());
            break;
        case 'q': quit = true; break;
        case 'i': nextStatus = t; break;
        default: break;
        }
        if (link.peerLeft() != left) {
            left = !left;
            log.line("PAIR t=%.1f peer %s\n", t, left ? "ended its session" : "is back");
        }
        const U now = clock();
        const bool isThere = answered && now - std::min(now, answered) < 3000000;
        if (isThere != there) {
            there = isThere;
            log.line("PAIR t=%.1f peer %s\n", t, there ? "answers" : "has not answered for 3 s");
        }
        if (answered && !there && !left) awayS += pause;
        tellApp(t);
        const bool isOpen = e.session().outputOpen();
        if (isOpen != open) {
            open = isOpen;
            openWhole = false;
            queue.restart();
            if (open) openSince = t;
            else openS += t - openSince;
        }
        v.everOpen |= open;
        count(open && !left, t);
        // From the first r on: the output is meant to be open, unless the operator or the peer ended it.
        const bool due = v.everOpen && !left && !stoppedByOperator;
        heard.step(pause, due, open, playing::framesOf(p));
        metered.meter().watch(due);
        noteEnds(t);
        takeOutages(t);
        const bool nowSending = e.input().enabled() && state == DeviceState::open;  // a closed or faulted device sends nothing
        if (sending && !nowSending) {
            log.line("PAIR t=%.1f sending stopped reason=%s: the peer hears silence%s\n", t, sendOffName(e.input().enabled() ? SendOff::deviceFault : e.input().offReason()), open ? " (type r)" : "");
            ++sendOffs;
        }
        sending = nowSending;
        if (counting && !sending && t - countSince > 0.1) { silentS += pause; wasSending = false; }
        // The rate of a device that is open: from 25 s on its estimate has settled.
        const bool deviceOpen = state == DeviceState::open;
        if (const unsigned n = e.peerChannels(0)) channels = n;
        const std::int64_t ppm = deviceOpen ? st.clockMilliPpm.load(std::memory_order_relaxed) : INT64_MIN;
        const bool ppmKnown = ppm != INT64_MIN && steadyUs(nullptr) - deviceSince > 25000000;
        link.tell(ppmKnown ? ppm : INT64_MIN, open, sending);
        meter.state(sending && !left, open && !left, driver.first);
        if (t >= nextStatus) {
            nextStatus = t + o.statusS;
            const auto s = link.state();
            link.clearRecent();
            const auto c = counts(), d = c - was;
            const double over = t - std::exchange(statusAt, t);
            const double queued = deviceOpen && d.fillN ? double(d.fillSum) / 1000 / double(d.fillN) * double(e.bufferBlocks() * o.cfg.block) * toMs : -1;
            const double corr = double(p.corrMilliPpm.load()) / 1000;
            if (d.breaks) queue.restart();
            else if (open && openWhole && queued >= 0 && over > 0.5) queue.add(t, over, queued, corr);
            openWhole = open;
            if (ppmKnown) devicePpm.add(double(ppm) / 1000);
            const bool peerKnown = there && s.about.milliPpm != INT32_MIN;
            if (peerKnown) peerPpm.add(double(s.about.milliPpm) / 1000);
            char rtt[48] = "none";
            if (s.recent.n) std::snprintf(rtt, sizeof rtt, "%.1f/%.1f/%.1f", s.recent.ms(0.5), s.recent.ms(0.99), s.recent.maxUs / 1000);
            const auto f = s.clock.fit();
            const auto flags = s.about.flags;
            const auto lat = meter.report();
            log.line("PAIR status t=%.0f over_s=%.1f state=%s%s output=%s sending=%s stream=%s peer=%s peer_output=%s peer_sending=%s rtt_ms=%s queue_ms=%s reserve_ms=%.1f lost=%llu zeroed_ms=%.1f "
                     "late=%llu asked=%llu resent=%llu breaks=%llu tx_late=%llu rx_late=%llu device_ppm=%s peer_device_ppm=%s peer_clock_ppm=%s correction_ppm=%.1f heard_after_ms=%s callbacks_total=%llu\n",
                     t, over, deviceOpen ? "open" : state == DeviceState::faulted ? "faulted:" : "closed", state == DeviceState::faulted ? eng::faultName(e.session().fault()) : "",
                     open ? "open" : "locked", sending ? "yes" : "no", deviceOpen ? streamStateName(e.peerStream(0)) : "unknown", left ? "ended" : there ? "there" : answered ? "away" : "no_answer",
                     !there ? "unknown" : flags & probe::About::outputOpen ? "open" : "locked", !there ? "unknown" : flags & probe::About::sending ? "yes" : "no", rtt,
                     queued >= 0 ? Middle::number(queued).c_str() : "none", double(p.extraNow.load()) * o.cfg.block * toMs, ull(d.lost), double(d.zeroed) * toMs, ull(d.late), ull(d.asked),
                     ull(d.resent), ull(d.breaks), ull(d.txLate), ull(d.rxLate), ppmKnown ? Middle::number(double(ppm) / 1000).c_str() : "unknown",
                     peerKnown ? Middle::number(double(s.about.milliPpm) / 1000).c_str() : "unknown", f.valid ? Middle::number(f.ppm).c_str() : "unknown", corr,
                     lat.heard.ms.empty() ? "unknown" : Middle::number(lat.heard.ms.back()).c_str(), ull(st.callbacks.load()));
            if (!answered && t < 4 * o.statusS)
                log.line("PAIR hint no answer from the peer: is its program running, is its address right, does its firewall let UDP ports %d-%d in?\n", o.peerPort, o.peerPort + 2);
            if (!answered && (link.strangers() || st.rxUnknown.load() || st.txUnknown.load()))
                log.line("PAIR hint packets come from another address or port than peer= says (a router in between changes them: use a VPN, docs/PAIR_TEST_GUIDE_KO.md)\n");
            was = c;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (open) openS += t - openSince;
    count(false, t);
    noteEnds(t);
    takeOutages(t);
    metered.meter().watch(false);
    const double cpuPct = t > 0 ? 100 * (playing::cpuSeconds() - cpu0) / t : playing::unknown;
    meter.stop();
    if (!link.self()) link.goodbye();  // the engine goes on until the peer knows
    (void)e.emergencyStop();
    e.close();
    link.stop();
    const auto s = link.state();
    const auto f = s.clock.fit();
    log.line("PAIR summary time seconds=%.0f output_open_s=%.1f counted_s=%.1f recovers=%llu (counted: output open, peer not at its end)\n", t, openS, countS, ull(recovers));
    log.line("PAIR summary locks no_ready_sources=%llu deadline=%llu fault=%llu stopped=%llu other=%llu on_purpose=%llu (on_purpose: after s or t, or the peer's end)\n", ull(ends[1]), ull(ends[2]),
             ull(ends[4]), ull(ends[3]), ull(ends[5]), ull(std::accumulate(std::begin(meant), std::end(meant), U(0))));
    log.line("PAIR summary copies repeat=%s sent=%llu begun=%llu given_up=%llu now=%d (what this side sends a second time; begun, given_up: repeat=auto)\n",
             o.cfg.repeatAuto ? "auto" : std::to_string(o.cfg.repeatAfter).c_str(), ull(st.txRepeats.load()), ull(st.txRepeatTrials.load()), ull(st.txRepeatFails.load()), int(e.sendsCopies(0)));
    if (o.cfg.net.priority) {
        const auto a = e.priority(), b = linkPriority.state();
        log.line("PAIR summary priority asked=%u accepted=%u refused=%u (what this computer's system answered; whether the router looks at it is not known)\n", a.asked + b.asked, a.accepted + b.accepted, a.refused + b.refused);
    }
    log.line("PAIR summary sending stopped_times=%llu silent_while_open_s=%.1f program_held_up=%llu longest_ms=%.0f\n", ull(sendOffs), silentS, ull(pauses), longestPause * 1000);
    if (s.all.n)
        log.line("PAIR summary network rtt_ms_min=%.2f p50=%.1f p99=%.1f max=%.1f questions=%llu lost=%llu peer_away_s=%.1f refused=%llu unknown_senders=%llu udp_errors=%u\n", s.all.minUs / 1000,
                 s.all.ms(0.5), s.all.ms(0.99), s.all.maxUs / 1000, ull(s.lost + s.answers), ull(s.lost), awayS, ull(s.bad),
                 ull(link.strangers() + st.rxUnknown.load() + st.txUnknown.load()), e.txPort().errors + e.rxPort().errors);
    else log.line("PAIR summary network the peer never answered, unknown_senders=%llu\n", ull(link.strangers() + st.rxUnknown.load() + st.txUnknown.load()));
    if (f.valid) log.line("PAIR summary clock peer_clock_ppm=%.2f (above 0: the peer's clock runs faster) over_s=%.0f residual_us=%.0f\n", f.ppm, f.spanS, f.residualUs);
    else log.line("PAIR summary clock peer_clock_ppm=unknown (needs two minutes of answers)\n");
    log.line("PAIR summary devices device_ppm=%s peer_device_ppm=%s (each against its own computer's clock, middle of %zu and %zu status values)\n", devicePpm.text().c_str(), peerPpm.text().c_str(),
             devicePpm.v.size(), peerPpm.v.size());
    if (const auto& q = queue.longest(); q.valid())
        log.line("PAIR summary queue over_s=%.0f first_ms=%.2f last_ms=%.2f lowest_ms=%.2f highest_ms=%.2f trend_ms_per_min=%.3f mean_correction_ppm=%.1f (longest time without a break, from its second minute on)\n",
                 q.span(), q.first, q.last, q.low, q.high, q.perMinute(), q.corr / q.n);
    else log.line("PAIR summary queue unknown (never two minutes without a break)\n");
    log.line("PAIR summary sound lost_blocks=%llu zeroed_ms=%.1f late_blocks=%llu asked_again=%llu resent=%llu stream_breaks=%llu (in counted_s)\n", ull(total.lost),
             double(total.zeroed) * toMs, ull(total.late), ull(total.asked), ull(total.resent), ull(total.breaks));
    log.line("PAIR summary interruptions resumed=%llu locked=%llu other=%llu longest_ms=%.1f total_ms=%.1f why data_short=%llu false_underrun=%llu missing_block=%llu not_written=%llu on_purpose=%llu "
             "not_logged=%llu (ms: of those that resumed)\n",
             ull(outN[0]), ull(outN[1]), ull(outN[2] + outN[3]), double(outLong) * toMs, double(outFrames) * toMs, ull(outWhy[0]), ull(outWhy[1]), ull(outWhy[2]), ull(outWhy[3]), ull(outMeant),
             ull(e.outagesLost()));
    log.line("PAIR summary engine tx_late=%llu rx_late=%llu (in counted_s) rx_wake_late_max_ms=%.2f clock_steps=%llu advised_buffer_blocks=%u of %u threads_priority=%u own_stalls_skipped=%llu skipped_ms=%.1f\n", ull(total.txLate),
             ull(total.rxLate), double(st.rxWakeLateMaxUs.load()) / 1000, ull(st.clockSteps.load()), e.advisedBlocks(0), e.bufferBlocks(), e.threadInitOk(), ull(st.stallSkips.load()),
             double(st.stallFrames.load()) * toMs);
    const double rate = 1000 / toMs;
    log.line("PAIR summary channels sent=%u heard=%u (0: unknown)\n", o.cfg.sendChannels, channels);
    const auto lat = meter.report();
    const double mine = lat.heard.middle();
    {
        // One way needs the difference of the two clocks, which an asymmetric
        // line falsifies: by as much too little here as too much at the peer.
        const bool both = !lat.heard.ms.empty() && lat.peerHearsMs >= 0;
        const double mean = both ? (mine + lat.peerHearsMs) / 2 : playing::unknown;
        const auto frames = [&](int n) { return n < 0 ? playing::unknown : double(n) * toMs; };
        log.line("PAIR summary latency heard_ms %s found=%zu of=%u unsure_ms=%.2f peer_hears_ms=%s mean_of_both_ms=%s (callback to callback; mean_of_both: exact whatever the line, the others +-unsure)\n",
                 lat.heard.text().c_str(), lat.heard.ms.size(), lat.heardTried, lat.unsureMs, playing::number(lat.peerHearsMs >= 0 ? lat.peerHearsMs : playing::unknown, 2).c_str(),
                 playing::number(mean, 2).c_str());
        const double in = frames(lat.peerInput), out = frames(driver.second);
        log.line("PAIR summary latency_drivers peer_input_ms=%s own_output_ms=%s heard_with_drivers_ms=%s (what the drivers say, not measured)\n", playing::number(in, 2).c_str(),
                 playing::number(out, 2).c_str(), playing::number(lat.heard.ms.empty() ? playing::unknown : mine + in + out, 2).c_str());
        if (o.echo)
            log.line("PAIR summary latency_echo there_and_back_ms %s found=%zu of=%u peer_device_ms=%s (measured through the peer's cable; peer_device: its output, cable and input)\n",
                     lat.echo.text().c_str(), lat.echo.ms.size(), lat.echoTried, playing::number(both && !lat.echo.ms.empty() ? lat.echo.middle() - 2 * mean : playing::unknown, 2).c_str());
    }
    log.line("PAIR summary quality %s latency_ms=%s\n", playing::soundText(heard, breaks, rate).c_str(), lat.heard.ms.empty() ? "not_measured" : playing::number(mine, 2).c_str());
    log.line("PAIR summary quality_output %s %s cpu_pct=%.1f cpu_of=this_program (from the first r on, while neither side had ended it)\n", playing::ticksText(metered.meter(), rate).c_str(), playing::loudText(e.session(), rate).c_str(), cpuPct);
    {   // BL-053: of the whole run
        const auto& in = e.input().probe;
        log.line("PAIR summary input full_scale_ms=%.1f cut_by_gain_ms=%.1f (own input, all channels, since the program started: the first: turn the interface down, the second: the gain)\n", double(in.clipIn.load()) * toMs, double(in.clipOut.load()) * toMs);
    }
    v.ran = !link.self();
    v.contact = s.contact;
    v.ends = std::accumulate(std::begin(ends), std::end(ends), U(0));
    v.outages = outN[0] + outN[1] + outN[2] + outN[3];
    v.sentAll = wasSending;
    v.openS = openS;
    return v;
}

}  // namespace jamroom::audio::p2::pair
