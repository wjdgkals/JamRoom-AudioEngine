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
#include "PeerProbe.hpp"
#include "device/SimDevice.hpp"  // faultName, openErrorName

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>

namespace jamroom::audio::p2::pair {

namespace eng = jamroom::audio::windows_lab::engine;
using ull = unsigned long long;

class Log {
public:
    ~Log() { if (f_) std::fclose(f_); }
    bool open(const std::string& path) { return path.empty() || (f_ = std::fopen(path.c_str(), "w")) != nullptr; }
    void quiet() { console_ = false; }
    void line(const char* fmt, ...) {
        char b[2048];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(b, sizeof b, fmt, ap);
        va_end(ap);
        if (console_) { std::fputs(b, stdout); std::fflush(stdout); }
        if (f_) { std::fputs(b, f_); std::fflush(f_); }
    }
private:
    std::FILE* f_{};
    bool console_{true};
};

struct Options {
    P2Config cfg{};
    sockaddr_in peer{};       // address only, the port is peerPort
    int port{47800}, peerPort{47800};  // three in a row: the engine sends from the first, receives on the second, the probe has the third
    double seconds{600}, statusS{10}, levelDb{-30};
    std::string input{"ident"}, log;
    bool loopback{};          // the peer is on this computer: loopback only
    std::string error;

    using Map = std::map<std::string, std::string>;
    static const Map& keys() {
        static const Map k{{"peer", ""}, {"port", "47800"}, {"peer_port", ""}, {"seconds", "600"}, {"status_s", "10"}, {"level_db", "-30"},
                           {"input", "ident"}, {"log", ""}, {"block", "256"}, {"lead", "2"}, {"aoo_ms", ""}, {"occ", ""}, {"adapt", ""},
                           {"hold_ms", ""}, {"conceal", ""}, {"resend", ""}, {"legacy", "0"}};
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
        if (!num("lead", 1, 8, v)) return false;
        cfg.lead = unsigned(v);
        cfg.aooBufferMs = cfg.block == 256 ? 10 : 5;
        if (!get("aoo_ms").empty()) { if (!num("aoo_ms", 1, 100, v)) return false; cfg.aooBufferMs = int(v); }
        if (!get("occ").empty()) { if (!num("occ", 0, 5, v)) return false; cfg.occupancy.mode = int(v); }
        if (!get("resend").empty()) { if (!num("resend", -2, 64, v)) return false; cfg.aooResendLimit = int(v); }
        if (!get("hold_ms").empty()) { if (!num("hold_ms", 0, 500, v)) return false; cfg.recovery.supplyHoldMs = unsigned(v); }
        if (!get("conceal").empty()) { if (!num("conceal", 0, 1, v)) return false; cfg.recovery.conceal = v == 1; }
        if (!get("adapt").empty() && !cfg.adaptive.set(get("adapt"))) { error = "adapt=0|1|low|stability"; return false; }
        input = get("input");
        if (input != "ident" && input != "tone" && input != "silence" && input != "device") { error = "input=ident|tone|silence|device"; return false; }
        cfg.input = input == "device" ? InputSource::device : input == "tone" ? InputSource::tone : input == "silence" ? InputSource::silence : InputSource::ident;
        cfg.amp = float(std::pow(10.0, levelDb / 20.0));
        cfg.net = {!loopback, std::uint16_t(port), std::uint16_t(port + 1)};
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
    std::function<void(Log&)> opened;     // after every successful open (driver latency)
};

struct Verdict {
    bool ran{}, everOpen{};
    U ends{}, outages{};                  // locks and interruptions until this or the peer's session was ended on purpose
    double openS{};
    probe::ClockDiff::Fit clock;
    bool contact{};
};

// Least squares slope of y over x (per unit of x).
struct Trend {
    double n{}, sx{}, sy{}, sxx{}, sxy{};
    void add(double x, double y) { ++n; sx += x; sy += y; sxx += x * x; sxy += x * y; }
    bool valid() const { return n >= 6; }
    double slope() const { const double d = n * sxx - sx * sx; return d > 0 ? (n * sxy - sx * sy) / d : 0; }
};

inline std::string ppmText(std::int64_t milli) {
    if (milli == INT64_MIN) return "unknown";
    char b[32];
    std::snprintf(b, sizeof b, "%.2f", double(milli) / 1000);
    return b;
}

inline Verdict run(DeviceBackend& device, const DeviceRequest& request, const Options& o, const Host& host, Log& log) {
    Verdict v;
    const auto fail = [&](const char* why) { log.line("PAIR error=%s\n", why); return v; };
    probe::Link link;
    if (!link.open(!o.loopback, std::uint16_t(o.port + 2))) return fail("port in use (port= gives the first of three)");
    P2Engine e(device, o.cfg, host.clock, host.sleeper);
    if (!e.portsOpen()) return fail("port in use (port= gives the first of three)");
    if (host.threadInit) e.setThreadInit(host.threadInit);
    if (e.addRemote(o.at(1), o.at(0), 1) != 0) return fail("peer address");
    const auto free = [&] { return !host.deviceIsFree || host.deviceIsFree(); };
    if (!free()) return fail("daw_bridge_active (a JamRoom Bridge plugin is active in a DAW; the DAW owns the audio device)");
    log.line("PAIR config rate=%u buffer=%d inputs=%d input=%s level_db=%.1f block=%u lead=%u aoo_ms=%d seconds=%.0f same_computer=%d %s\n", request.rate, request.buffer,
             request.inputs, o.input.c_str(), o.levelDb, o.cfg.block, o.cfg.lead, o.cfg.aooBufferMs, o.seconds, int(o.loopback), optionsText(o.cfg).c_str());
    auto err = e.open(request);
    if (err != OpenError::none) {
        log.line("PAIR error=device open %s\n", eng::openErrorName(err));
        return v;
    }
    const auto opened = [&] {
        const auto& g = e.session().negotiated();
        log.line("PAIR device_open rate=%.0f buffer=%d outputs=%d inputs=%d\n", g.rate, g.buffer, g.outputs, g.inputs);
        if (host.opened) host.opened(log);
    };
    opened();
    e.start();
    link.start(o.at(2), std::uint16_t(o.cfg.block));
    log.line("PAIR ready: r=Recover (opens the output), s=emergency Stop, t=restart device, i=status, q=quit\n");

    const double toMs = 1000.0 / (e.rate() > 0 ? e.rate() : 48000.0);
    const auto& p = e.peerStats(0);
    const auto& st = e.stats();
    const auto endsOf = [&] { U n = 0; for (auto w : {OutputEnd::noReadySources, OutputEnd::deadline, OutputEnd::stopped, OutputEnd::fault, OutputEnd::other}) n += e.session().outputEndCount(w); return n; };
    // At the last status line, for the values of each interval.
    struct Before { U fillSum, fillN, lost, zeroed, silent, late, asked, resent, gaps; } was{};
    const auto counters = [&] {
        return Before{p.fillSum, p.fillN, p.aooLost, p.framesZeroed, p.framesSilent, p.margin.tooLate, p.resendAsked, p.aooResent, p.gaps};
    };
    // Since the output last opened; closed parts are added to the sums.
    Before openedAt{}, total{};
    const auto addOpenPart = [&] {
        const auto c = counters();
        total.lost += c.lost - openedAt.lost;
        total.zeroed += c.zeroed - openedAt.zeroed;
        total.late += c.late - openedAt.late;
        total.asked += c.asked - openedAt.asked;
        total.resent += c.resent - openedAt.resent;
        total.gaps += c.gaps - openedAt.gaps;
    };
    double openS = 0, openSince = 0, firstQueue = -1, lastQueue = -1, lowQueue = 1e9, highQueue = -1;
    Trend queueTrend;
    U outN[4]{}, outWhy[4]{}, outLong = 0, outFrames = 0, endsSeen = 0, recoverId = 0;
    bool open = false, contactSaid = false, awaySaid = false;
    const U t0 = steadyUs(nullptr);
    double nextStatus = o.statusS, openInterval = 0;
    const auto takeOutages = [&](double t) {
        Outage x{};
        while (e.takeOutage(x)) {
            if (!x.heard) continue;  // the output was locked: nobody heard it
            ++outN[std::size_t(x.result) & 3];
            ++outWhy[std::size_t(x.why) & 3];
            outLong = std::max(outLong, x.frames);
            outFrames += x.frames;
            if (x.lasting()) log.line("PAIR t=%.1f interruption why=%s result=locked (silent until r)\n", t, shortageName(x.why));
            else log.line("PAIR t=%.1f interruption ms=%.1f why=%s result=%s silent_ms=%.1f filled_ms=%.1f\n", t, double(x.frames) * toMs, shortageName(x.why), outageResultName(x.result),
                          double(x.silent) * toMs, double(x.filled) * toMs);
        }
    };
    const auto noteEnds = [&](double t) {
        const U n = endsOf();
        if (n == endsSeen) return;
        endsSeen = n;
        log.line("PAIR t=%.1f output_locked reason=%s (type r to open it again)\n", t, outputEndName(e.session().lastOutputEnd()));
    };
    bool left = false;
    const auto note = [&] {
        v.ends = endsSeen;
        v.outages = outN[0] + outN[1] + outN[2] + outN[3];
    };
    for (bool quit = false; !quit;) {
        const double t = double(steadyUs(nullptr) - t0) / 1e6;
        if (t >= o.seconds) break;
        e.heartbeat();
        const auto state = e.service();
        Result r{};
        while (e.poll(r)) {
            if (r.command.kind != CommandKind::recover || r.command.id != recoverId) continue;
            if (r.outcome == Outcome::applied) {
                (void)e.enableSend();
                log.line("PAIR t=%.1f recover applied (output open)\n", t);
            } else {
                log.line("PAIR t=%.1f recover not applied%s (reason %d)\n", t, r.reason == Reason::streamNotReady ? ": nothing to play from the peer yet, type r again" : "", int(r.reason));
            }
        }
        char key = host.command ? host.command() : 0;
        if (!key && host.script) key = host.script(e);
        switch (key) {
        case 'r': {
            const auto q = e.submitRecover(++recoverId);
            log.line("PAIR t=%.1f recover requested%s\n", t, q.outcome == Outcome::accepted ? "" : ": refused");
            break;
        }
        case 's': log.line("PAIR t=%.1f emergency_stop ack=%d\n", t, int(e.emergencyStop())); break;
        case 't':
            if (!free()) { log.line("PAIR t=%.1f restart refused: daw_bridge_active\n", t); break; }
            err = e.restart();
            log.line("PAIR t=%.1f restart %s (output locked: type r)\n", t, eng::openErrorName(err));
            if (err == OpenError::none) opened();
            break;
        case 'q': quit = true; break;
        case 'i': nextStatus = t; break;
        default: break;
        }
        const bool isOpen = e.session().outputOpen();
        if (isOpen && !open) {
            openSince = t;
            openedAt = was = counters();
            openInterval = t;
        }
        if (!isOpen && open) {
            openS += t - openSince;
            addOpenPart();
        }
        open = isOpen;
        v.everOpen |= open;
        if (link.peerLeft() != left) {
            left = !left;
            log.line("PAIR t=%.1f peer %s\n", t, left ? "ended its session" : "is back");
        }
        noteEnds(t);
        takeOutages(t);
        if (!left) note();
        link.tell(st.clockMilliPpm.load(std::memory_order_relaxed), open);
        if (t >= nextStatus) {
            nextStatus = t + o.statusS;
            const auto s = link.state();
            link.clearRecent();
            const U now = steadyUs(nullptr);
            const bool there = s.contact && now - std::min(now, s.lastUs) < 3000000;
            if (there && (!contactSaid || awaySaid)) log.line("PAIR t=%.1f peer answers block=%u\n", t, s.about.block);
            if (contactSaid && !there && !awaySaid) log.line("PAIR t=%.1f peer no longer answers\n", t);
            awaySaid = contactSaid && !there;
            contactSaid |= there;
            const auto c = counters();
            // Mean frames in AOO's queue while the output was open for the whole interval.
            const double queue = c.fillN > was.fillN ? double(c.fillSum - was.fillSum) / 1000 / double(c.fillN - was.fillN) * double(e.bufferBlocks() * o.cfg.block) * toMs : -1;
            const bool whole = open && openInterval < t - 0.9 * o.statusS && c.gaps == was.gaps;
            if (whole && queue >= 0) {
                if (firstQueue < 0) firstQueue = queue;
                lastQueue = queue;
                lowQueue = std::min(lowQueue, queue);
                highQueue = std::max(highQueue, queue);
                queueTrend.add(t / 60, queue);
            }
            const auto f = s.clock.fit();
            log.line("PAIR status t=%.0f state=%s%s output=%s stream=%s peer=%s peer_output=%s rtt_ms=%.1f/%.1f/%.1f queue_ms=%.2f reserve_ms=%.1f lost=%llu zeroed_ms=%.1f late=%llu "
                     "asked=%llu resent=%llu gaps=%llu device_ppm=%s peer_device_ppm=%s peer_clock_ppm=%s correction_ppm=%.1f tx_late=%llu rx_late=%llu callbacks=%llu\n",
                     t, state == DeviceState::open ? "open" : state == DeviceState::faulted ? "faulted:" : "closed", state == DeviceState::faulted ? eng::faultName(e.session().fault()) : "",
                     open ? "open" : "locked", streamStateName(e.peerStream(0)), there ? "there" : s.contact ? "gone" : "no_answer", there && (s.about.flags & 1) ? "open" : there ? "locked" : "unknown",
                     s.recent.n ? s.recent.ms(0.5) : 0, s.recent.n ? s.recent.ms(0.99) : 0, s.recent.maxUs / 1000, queue, double(p.extraNow.load()) * o.cfg.block * toMs, ull(c.lost - was.lost),
                     double(c.zeroed - was.zeroed) * toMs, ull(c.late - was.late), ull(c.asked - was.asked), ull(c.resent - was.resent), ull(c.gaps - was.gaps),
                     ppmText(st.clockMilliPpm).c_str(), there && s.about.milliPpm != INT32_MIN ? ppmText(s.about.milliPpm).c_str() : "unknown",
                     f.valid ? ppmText(std::llround(f.ppm * 1000)).c_str() : "unknown", double(p.corrMilliPpm.load()) / 1000, ull(st.txLate.load()), ull(st.rxLate.load()), ull(st.callbacks.load()));
            if (!s.contact && t < 4 * o.statusS)
                log.line("PAIR hint no answer from the peer: is its program running, is its address right, does its firewall let UDP ports %d-%d in?\n", o.peerPort, o.peerPort + 2);
            if (!s.contact && (link.strangers() || st.rxUnknown.load() || st.txUnknown.load()))
                log.line("PAIR hint packets come from another address or port than peer= says (a router in between changes them: use a VPN, docs/PAIR_TEST_GUIDE_KO.md)\n");
            was = c;
            openInterval = t;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const double t = double(steadyUs(nullptr) - t0) / 1e6;
    if (open) {
        openS += t - openSince;
        addOpenPart();
    }
    noteEnds(t);
    takeOutages(t);
    if (!left) note();
    link.goodbye();
    (void)e.emergencyStop();
    e.close();
    link.stop();
    Outage rest{};
    while (e.takeOutage(rest)) {}  // cut off by our own Stop
    const auto s = link.state();
    const auto f = s.clock.fit();
    log.line("PAIR summary time seconds=%.0f output_open_s=%.1f output_locked_times=%llu\n", t, openS, ull(endsSeen));
    log.line("PAIR summary network answered=%d rtt_ms_min=%.2f p50=%.1f p99=%.1f max=%.1f questions_lost=%llu of %llu refused=%llu unknown_senders=%llu udp_errors=%u\n", int(s.contact),
             s.all.n ? s.all.minUs / 1000 : 0, s.all.ms(0.5), s.all.ms(0.99), s.all.maxUs / 1000, ull(s.lost), ull(s.lost + s.answers), ull(s.bad),
             ull(link.strangers() + st.rxUnknown.load() + st.txUnknown.load()), e.txPort().errors + e.rxPort().errors);
    if (f.valid)
        log.line("PAIR summary clock peer_clock_ppm=%.2f (above 0: the peer's clock runs faster) over_s=%.0f residual_us=%.0f device_ppm=%s peer_device_ppm=%s\n", f.ppm, f.spanS, f.residualUs,
                 ppmText(st.clockMilliPpm).c_str(), s.about.milliPpm != INT32_MIN ? ppmText(s.about.milliPpm).c_str() : "unknown");
    else log.line("PAIR summary clock peer_clock_ppm=unknown (needs half a minute of answers)\n");
    if (firstQueue >= 0)
        log.line("PAIR summary queue first_ms=%.2f last_ms=%.2f lowest_ms=%.2f highest_ms=%.2f trend_ms_per_min=%s%.3f\n", firstQueue, lastQueue, lowQueue, highQueue,
                 queueTrend.valid() ? "" : "(too short) ", queueTrend.slope());
    log.line("PAIR summary sound lost_blocks=%llu zeroed_ms=%.1f late_blocks=%llu asked_again=%llu resent=%llu stream_breaks=%llu (while the output was open)\n", ull(total.lost),
             double(total.zeroed) * toMs, ull(total.late), ull(total.asked), ull(total.resent), ull(total.gaps));
    log.line("PAIR summary interruptions resumed=%llu locked=%llu other=%llu longest_ms=%.1f total_ms=%.1f why data_short=%llu false_underrun=%llu missing_block=%llu not_written=%llu not_logged=%llu\n",
             ull(outN[0]), ull(outN[1]), ull(outN[2] + outN[3]), double(outLong) * toMs, double(outFrames) * toMs, ull(outWhy[0]), ull(outWhy[1]), ull(outWhy[2]), ull(outWhy[3]), ull(e.outagesLost()));
    log.line("PAIR summary engine tx_blocks=%llu tx_late=%llu rx_late=%llu rx_wake_late_max_ms=%.2f clock_steps=%llu late_callbacks_locked=%llu advised_buffer_blocks=%u of %u threads_priority=%u\n",
             ull(st.txBlocks.load()), ull(st.txLate.load()), ull(st.rxLate.load()), double(st.rxWakeLateMaxUs.load()) / 1000, ull(st.clockSteps.load()),
             ull(e.session().outputEndCount(OutputEnd::deadline)), e.advisedBlocks(0), e.bufferBlocks(), e.threadInitOk());
    v.ran = true;
    v.openS = openS;
    v.clock = f;
    v.contact = s.contact;
    return v;
}

}  // namespace jamroom::audio::p2::pair
