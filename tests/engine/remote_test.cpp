// SPDX-License-Identifier: GPL-3.0-or-later
// BL-017: two engines that know each other by address only, as on two
// computers. Deterministic virtual time, one thread, UDP on 127.0.0.1, no
// audio device. The second one starts later, goes away and comes back as a new
// engine on the same ports, while the first goes on.
//
//   remote_test late|restart|strangers|ports|clock|messages|hostile|cut|garbled|greedy|jump|formats|overrun|stale|bursts|priority
#include "PairSession.hpp"

#ifndef _WIN32
#include <sys/time.h>
#include <sys/uio.h>
#endif
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <ctime>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <string>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
using U = std::uint64_t;

static U vnow = 1000000000;
static U vclock(void*) noexcept { return vnow; }
static void vsleep(void*, U, Wake) {}
static int failures = 0;
static void expect(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    failures += !ok;
}

struct Device final : DeviceBackend {
    U seed{}, frame{}, pos{}, due{}, start_{};
    unsigned n{128};
    DeviceSink* sink{};
    std::vector<float> out;  // left channel, from this device's start on
    std::vector<std::string> outputs() override { return {"manual"}; }
    bool open(const DeviceRequest& r, Negotiated& a) override {
        a = {48000, int(n), 2, true, r.inputs == 0};
        a.inputs = r.inputs;
        a.exactInputs = true;
        return true;
    }
    bool start(DeviceSink& s) override {
        sink = &s;
        s.started(48000, int(n));
        start_ = due = vnow;
        pos = 0;
        return true;
    }
    void stop() override {}
    void close() override { sink = nullptr; }
    void tick() {
        float in[maxFrames], l[maxFrames], r[maxFrames];
        for (unsigned i = 0; i < n; ++i) in[i] = trace::ident(seed, frame + i, 0.05f);
        const float* ins[]{in};
        sink->capture(ins, 1, int(n));
        float* outs[]{l, r};
        sink->render(outs, 2, int(n));
        out.insert(out.end(), l, l + n);
        frame += n;
        pos += n;
        due = start_ + U(double(pos) * 1e6 / 48000);
    }
};

static sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}
// Four ports nobody uses now. Under the ranges the systems hand out themselves
// (other tests running at the same time get theirs there), another start per scenario.
static std::uint16_t nextPort = 0;
static std::array<std::uint16_t, 4> freePorts() {
    std::array<std::uint16_t, 4> n{};
    for (int i = 0; i < 4; ++nextPort) {
        Port p;
        if (p.open(true, nextPort)) n[std::size_t(i++)] = nextPort;
    }
    return n;
}

struct Side {
    Device dev;
    std::unique_ptr<P2Engine> eng;
    bool asked{}, applied{};
    int resend{-2};
    bool priority{};
    U nextId{};
    void make(U seed, unsigned block, std::uint16_t tx, std::uint16_t rx, std::uint16_t peerTx, std::uint16_t peerRx, bool any) {
        dev.seed = seed;
        dev.n = block;
        P2Config c{};
        c.block = block;
        c.aooBufferMs = block == 256 ? 10 : 5;
        c.net = {any, tx, rx, priority};
        c.aooResendLimit = resend;
        eng = std::make_unique<P2Engine>(dev, c, MonotonicClock{nullptr, vclock}, Sleeper{nullptr, vsleep});
        expect(eng->portsOpen(), "ports open");
        expect(eng->addRemote(loopback(peerRx), loopback(peerTx), 1) == 0, "peer added by address");
        expect(eng->open({"manual", 48000, int(block), 0, 1, 0, ""}) == OpenError::none, "device open");
    }
    void step() {
        if (!eng) return;
        if (dev.sink && vnow >= dev.due) dev.tick();
        eng->txStep();
        while (eng->rxStep() == 0) {}
    }
    void owner(bool mayRecover) {
        if (!eng) return;
        eng->heartbeat();
        eng->service();
        Result r{};
        while (eng->poll(r)) {
            if (r.command.kind != CommandKind::recover) continue;
            if (r.outcome == Outcome::applied) applied = eng->enableSend();
            if (r.reason == Reason::streamNotReady) asked = false;  // the operator presses again
        }
        if (mayRecover && !asked && eng->peerStream(0) == StreamState::playing) {
            asked = true;
            (void)eng->submitRecover(++nextId);
        }
    }
    U played() const { return eng->peerStats(0).framesPlayed.load(); }
};

// Part of the last second of `heard` that is the sender's own signal, in order.
static double identified(const Side& listener, const Side& sender) {
    const auto& o = listener.dev.out;
    if (o.size() < 48000) return 0;
    const std::size_t from = o.size() - 48000;
    // The lag on the first block, then the rest at it (+-2 frames of resampling per block).
    const unsigned B = 256;
    double best = 0;
    std::int64_t lag = 0;
    const auto corr = [&](std::size_t at, std::int64_t f0) {
        double xy = 0, xx = 0, yy = 0;
        for (unsigned i = 0; i < B; ++i) {
            const double a = o[at + i], b = f0 + i >= 0 ? trace::ident(sender.dev.seed, U(f0 + i), 0.05f) : 0;
            xy += a * b; xx += a * a; yy += b * b;
        }
        return xx > 0 && yy > 0 ? xy / std::sqrt(xx * yy) : 0;
    };
    const std::int64_t newest = std::int64_t(sender.dev.frame) - 48000;  // the sender's frame at `from`
    for (std::int64_t d = 0; d < 4800; ++d)
        if (const double c = corr(from, newest - d); c > best) { best = c; lag = d; }
    unsigned ok = 0, n = 0;
    for (std::size_t at = from; at + B <= o.size(); at += B, ++n) {
        double c = 0;
        std::int64_t next = lag;
        for (std::int64_t d = lag - 2; d <= lag + 2; ++d)
            if (const double x = corr(at, newest + std::int64_t(at - from) - d); x > c) { c = x; next = d; }
        lag = next;
        ok += c >= 0.5;  // white noise through a linear resampler between two frames
    }
    return n ? double(ok) / n : 0;
}

static void until(double seconds, U t0, std::vector<Side*> sides, bool recover = true) {
    U owner = 0;
    for (; vnow < t0 + U(seconds * 1e6); vnow += 100) {
        for (auto* s : sides) s->step();
        if (vnow >= owner) {
            owner = vnow + 2000;
            for (auto* s : sides) s->owner(recover);
        }
    }
}

static void lateOrRestart(bool restart) {
    for (const unsigned block : {256u, 128u, 64u})
        for (const bool any : {false, true}) {
            const std::string n = std::to_string(block) + (any ? " every interface: " : " loopback: ");
            const auto p = freePorts();
            const U t0 = vnow;
            Side a;
            auto b = std::make_unique<Side>();
            a.make(1001, block, p[0], p[1], p[2], p[3], any);
            until(6, t0, {&a, b.get()});  // nobody there
            expect(a.played() == 0 && !a.asked && a.eng->peerStream(0) == StreamState::absent, n + "alone: nothing heard, no stream");
            b->make(2002, block, p[2], p[3], p[0], p[1], any);
            until(16, t0, {&a, b.get()});
            expect(a.applied && b->applied, n + "both outputs opened after the second one started");
            expect(a.eng->session().outputOpen() && b->eng->session().outputOpen(), n + "and stay open");
            const double ab = identified(*b, a), ba = identified(a, *b);
            std::printf("INFO %sidentified a->b %.3f b->a %.3f unknown a %llu/%llu b %llu/%llu\n", n.c_str(), ab, ba,
                        (unsigned long long)a.eng->stats().rxUnknown.load(), (unsigned long long)a.eng->stats().txUnknown.load(),
                        (unsigned long long)b->eng->stats().rxUnknown.load(), (unsigned long long)b->eng->stats().txUnknown.load());
            for (auto* x : {&a, b.get()}) {
                const auto& q = x->eng->peerStats(0);
                std::printf("INFO %s%c: stream %s arrivals %llu rejected %llu ticks %llu playing %llu asked %d applied %d ends no_ready %llu deadline %llu\n", n.c_str(), x == &a ? 'a' : 'b',
                            streamStateName(x->eng->peerStream(0)), (unsigned long long)q.arrivals.load(), (unsigned long long)q.aooRejected.load(), (unsigned long long)q.ticks.load(),
                            (unsigned long long)q.playing.load(), x->asked, x->applied, (unsigned long long)x->eng->session().outputEndCount(OutputEnd::noReadySources),
                            (unsigned long long)x->eng->session().outputEndCount(OutputEnd::deadline));
            }
            expect(ab > 0.99 && ba > 0.99, n + "both hear the other's signal");
            if (!restart) continue;
            b->eng->close();
            b->eng.reset();
            b = std::make_unique<Side>();
            until(21, t0, {&a, b.get()});
            expect(!a.eng->session().outputOpen(), n + "the peer is gone: the output is locked (contract S7)");
            const std::size_t was = a.dev.out.size();
            b->make(3003, block, p[2], p[3], p[0], p[1], any);
            until(26, t0, {&a, b.get()});
            const bool silent = a.dev.out.size() > was + 4 * 48000 && std::all_of(a.dev.out.begin() + std::ptrdiff_t(was), a.dev.out.end(), [](float v) { return v == 0.f; });
            expect(!a.eng->session().outputOpen() && silent && a.eng->peerStream(0) == StreamState::playing, n + "it is back: still locked, no automatic start (contract S2)");
            a.asked = a.applied = false;
            until(36, t0, {&a, b.get()});
            expect(a.applied && b->applied, n + "an explicit Recover opens it again");
            const double ab2 = identified(*b, a), ba2 = identified(a, *b);
            std::printf("INFO %safter the restart: identified a->b %.3f b->a %.3f\n", n.c_str(), ab2, ba2);
            expect(ab2 > 0.99 && ba2 > 0.99, n + "both hear the other's signal again, the new one's");
        }
}

static void strangers() {
    const auto p = freePorts();
    const U t0 = vnow;
    Side a, b;
    a.make(1001, 128, p[0], p[1], p[2], p[3], true);
    b.make(2002, 128, p[2], p[3], p[0], p[1], true);
    until(8, t0, {&a, &b});
    // A third engine on other ports that sends to a, as an unknown sender would.
    const auto q = freePorts();
    Side c;
    c.make(4004, 128, q[0], q[1], p[0], p[1], true);
    until(14, t0, {&a, &b, &c});
    expect(a.eng->stats().rxUnknown > 100, "packets of an unknown address arrive");
    expect(a.eng->session().outputOpen() && a.eng->peerStats(0).gaps == 0 && identified(a, b) > 0.99, "they are dropped, the peer is heard whole");
    expect(c.played() == 0, "the unknown one hears nothing");
}

static void ports() {
    Device d;
    P2Config c{};
    {
        P2Engine e(d, c, {nullptr, vclock}, {nullptr, vsleep});
        expect(e.txPort().address().sin_addr.s_addr == htonl(INADDR_LOOPBACK) && e.rxPort().address().sin_addr.s_addr == htonl(INADDR_LOOPBACK),
               "default: loopback only");
        const auto ok = e.txPort().address();
        auto none = ok, any = ok, family = ok;
        none.sin_port = 0;
        any.sin_addr.s_addr = htonl(INADDR_ANY);
        family.sin_family = 0;
        expect(e.addRemote(none, ok, 1) < 0 && e.addRemote(ok, any, 1) < 0 && e.addRemote(family, ok, 1) < 0, "addresses that cannot be a peer are refused");
        c.net = {true, ntohs(e.txPort().address().sin_port), 0};
        P2Engine f(d, c, {nullptr, vclock}, {nullptr, vsleep});
        expect(!f.portsOpen() && f.addRemote(ok, ok, 1) < 0, "a port in use: no peer can be added");
    }
    c.net = {true, 0, 0};
    P2Engine g(d, c, {nullptr, vclock}, {nullptr, vsleep}), h(d, P2Config{}, {nullptr, vclock}, {nullptr, vsleep});
    expect(g.portsOpen() && h.addPeer(g, 1) < 0, "a peer on every interface has no address of its own: addRemote only");
}

// The clock difference from question and answer over a line with changing delay.
static void clockDifference() {
    for (const double ppm : {-60.0, -20.0, 0.0, 35.0, 100.0})
        for (int line = 0; line < 4; ++line) {
            // 0 quiet, 1 up to 8 ms of jitter each way, 2 the same with one way 15 ms longer, 3 busy for 1 of every 3 minutes
            std::mt19937_64 rng(7 + line);
            std::exponential_distribution<double> jitter(1.0 / (line ? 2500.0 : 60.0));
            probe::Peer a, b(2);
            const auto theirs = [&](double t) { return U(5e11 + t * (1 + ppm * 1e-6)); };
            std::uint64_t dropped = 0;
            for (double t = 1e9; t < 1e9 + 600e6; t += 100000) {
                char q[probe::Message::size], r[probe::Message::size];
                a.ask(U(t)).write(q);
                if (line && rng() % 50 == 0) { ++dropped; continue; }
                const double busy = line == 3 && std::fmod(t, 180e6) < 60e6 ? 30000 : 0;
                const double there = 5000 + std::min(jitter(rng), 8000.0) + busy, back = 5000 + std::min(jitter(rng), 8000.0) + (line == 2 ? 15000 : 0);
                probe::Message m;
                if (!b.take(q, sizeof q, theirs(t + there), m)) { expect(false, "question answered"); return; }
                m.t3 = theirs(t + there + 300);
                m.write(r);
                (void)a.take(r, sizeof r, U(t + there + 300 + back), m);
            }
            const auto f = a.clock.fit();
            std::printf("INFO clock %.0f ppm, line %d: measured %.2f over %.0f s, residual %.0f us, round trip %.1f/%.1f ms, lost %llu of %llu\n", ppm, line, f.ppm, f.spanS,
                        f.residualUs, a.all.ms(0.5), a.all.ms(0.99), (unsigned long long)a.lost, (unsigned long long)dropped);
            expect(f.valid && std::fabs(f.ppm - ppm) < (line ? 2.0 : 0.2), "the clock difference is measured within 2 ppm (quiet: 0.2)");
            a.finish(U(1e9 + 602e6));
            expect(a.lost == dropped && a.bad == 0, "unanswered questions are counted");
        }
    {
        probe::ClockDiff c;  // one answer 2.2 s late in one direction, then normal ones
        for (int i = 0; i < 300; ++i) {
            const double t = i * 1e6;
            c.add(t, t + 7e9 + (i == 200 ? 2.2e6 : 5e3), t + 7e9 + (i == 200 ? 2.2e6 : 5e3), t + 1e4 + (i == 200 ? 2.2e6 : 0));
        }
        expect(c.fit().valid && c.fit().spanS > 280 && std::fabs(c.fit().ppm) < 0.1, "one long stall does not throw the measurement away");
        probe::ClockDiff e;
        for (int i = 0; i < 100; ++i) e.add(i * 1e6, i * 1e6, i * 1e6, i * 1e6 + 100);
        expect(!e.fit().valid, "no value before two minutes");
    }
    probe::ClockDiff d;
    expect(!d.fit().valid, "nothing measured: no value");
    for (int i = 0; i < 100; ++i) d.add(i * 1e6, i * 1e6 + 9e9, i * 1e6 + 9e9, i * 1e6 + 100);
    for (int i = 100; i < 300; ++i) d.add(i * 1e6, i * 1e6 * 1.00005, i * 1e6 * 1.00005, i * 1e6 + 100);
    expect(std::fabs(d.fit().ppm - 50) < 1 && d.fit().spanS < 200, "the other computer restarted: only what came since counts");
}

static void messages() {
    probe::Peer p;
    probe::Message m, r;
    char b[probe::Message::size];
    p.ask(1000).write(b);
    probe::Message in;
    expect(in.read(b, sizeof b) && in.kind == 1 && in.seq == 1, "a question reads back");
    expect(!p.take(b, 10, 2000, r) && p.bad == 1, "a short one is refused");
    b[0] = 'x';
    expect(!p.take(b, sizeof b, 2000, r) && p.bad == 2, "another format is refused");
    const auto answer = [&](std::uint32_t seq, U t2, U t3, U now) {
        m.kind = 2; m.seq = seq; m.t2 = t2; m.t3 = t3;
        m.about = {-12345, 128, 1};
        m.write(b);
        return p.take(b, sizeof b, now, r);
    };
    answer(9, 5, 6, 2000);
    answer(1, 6, 5, 2000);
    answer(1, 0, ~U(0), 2000);
    answer(1, 0, 5000, 2000);
    answer(1, 5, 6, 500);
    expect(p.bad == 7 && p.answers == 0 && !p.contact, "answers to nothing, or with impossible times, are refused");
    answer(1, 5, 105, 2000);
    expect(p.answers == 1 && p.contact && p.all.maxUs == 900 && p.about.milliPpm == -12345 && p.about.block == 128 && p.about.flags == 1, "a real one counts");
    answer(1, 5, 105, 2100);
    expect(p.answers == 1 && p.bad == 8, "but only once");
    p.ask(3000).write(b);
    expect(!p.take(b, sizeof b, 3100, r) && p.self, "our own question coming back: peer= is this computer");
    // 5 s alone, 10 s together with one answer missing, 10 s away, 5 s together, then it ends its session.
    probe::Peer q, w(2);
    for (int i = 0; i < 320; ++i) {
        const U now = 1000000 + U(i) * 100000;
        q.ask(now).write(b);
        if (i < 50 || i == 100 || (i >= 150 && i < 250) || i >= 300) continue;
        probe::Message back;
        if (!w.take(b, sizeof b, now + 50, back)) { expect(false, "answered"); break; }
        back.t3 = now + 60;
        back.about.flags = i == 299 ? probe::About::leaving : 0;
        back.write(b);
        (void)q.take(b, sizeof b, now + 100, r);
    }
    q.finish(1000000 + 330 * 100000);
    std::printf("INFO answers %llu lost %llu away %llu\n", (unsigned long long)q.answers, (unsigned long long)q.lost, (unsigned long long)q.unansweredAway);
    expect(q.answers == 149 && q.lost == 1 && q.unansweredAway == 120, "lost, away, not there yet and gone on purpose are told apart");

    pair::QueueTrack k;
    const auto play = [&k](double from, double to, double at, double perMinute) {
        for (double t = from + 10; t <= to; t += 10) k.add(t, 10, at + (t - from) / 60 * perMinute + (t - from < 60 ? 5 : 0), 1);
    };
    play(0, 110, 10, 0);
    expect(!k.longest().valid(), "queue: nothing under two minutes");
    k.restart();
    play(200, 800, 20, -0.5);
    k.restart();
    play(900, 1100, 40, 3);
    expect(k.longest().valid() && std::fabs(k.longest().perMinute() + 0.5) < 0.01 && k.longest().span() == 540 && k.longest().high < 20, "queue: the longest unbroken time alone, without its first minute");
}

// BL-032: formats and packets that cannot be right, given to the sink itself.
// None may end the process, write outside a buffer (ASan) or be heard, and the
// stream that was there goes on.
struct Osc {
    std::string types = ",", args, address;
    static std::string be(std::uint64_t v, int n) { std::string s; for (int i = n - 1; i >= 0; --i) s += char(v >> (8 * i)); return s; }
    static std::string padded(std::string s) { do s += '\0'; while (s.size() % 4); return s; }
    Osc& i(std::int32_t v) { types += 'i'; args += be(std::uint32_t(v), 4); return *this; }
    Osc& d(double v) { std::uint64_t b; std::memcpy(&b, &v, 8); types += 'd'; args += be(b, 8); return *this; }
    Osc& s(const char* v) { types += 's'; args += padded(v); return *this; }
    Osc& b(std::string v) { types += 'b'; args += be(v.size(), 4); while (v.size() % 4) v += '\0'; args += v; return *this; }
    std::string text() const { return padded(address) + padded(types) + args; }
};
static void hostile() {
    static int endpoint = 0;
    const auto reply = [](void*, const char*, std::int32_t n) -> std::int32_t { return n; };
    struct Format { int channels, rate, block; const char* codec; int depth; };
    struct Data { int seq; double rate; int channel, total, parts, part, size; };
    const auto format = [](const Format& f, int salt) {
        Osc m;
        m.address = "/aoo/sink/1/format";
        return m.i(7).i(0x02000000).i(salt).i(f.channels).i(f.rate).i(f.block).s(f.codec).b(Osc::be(std::uint32_t(f.depth), 4)).text();
    };
    const auto data = [](const Data& d, int salt, char fill) {
        Osc m;
        m.address = "/aoo/sink/1/data";
        return m.i(7).i(salt).i(d.seq).d(d.rate).i(d.channel).i(d.total).i(d.parts).i(d.part).b(std::string(std::size_t(d.size), fill)).text();
    };
    constexpr int B = 256;
    struct Sink {
        aoo_sink* s = aoo_sink_new(1);
        U tag = U(1000) << 32;
        std::vector<float> l = std::vector<float>(B), r = std::vector<float>(B);
        Sink() { aoo_sink_setup(s, 48000, B, 2); aoo_sink_set_buffersize(s, 10); }
        ~Sink() { aoo_sink_free(s); }
        float peak() {
            float* out[]{l.data(), r.data()};
            tag += U(double(B) / 48000 * 4294967296.0);
            float p = 0;
            if (aoo_sink_process(s, out, B, tag) > 0) for (int i = 0; i < B; ++i) p = std::max({p, std::fabs(l[std::size_t(i)]), std::fabs(r[std::size_t(i)])});
            return p;
        }
    };
    const auto give = [&](Sink& k, const std::string& m) { return aoo_sink_handle_message(k.s, m.data(), std::int32_t(m.size()), &endpoint, reply); };
    const Format good{2, 48000, B, "pcm", 0};
    const int whole = 2 * B * 2;
    const Format formats[]{{0, 48000, B, "pcm", 0}, {-5, 48000, B, "pcm", 0}, {9, 48000, B, "pcm", 0}, {20000, 48000, B, "pcm", 0}, {INT32_MAX, 48000, B, "pcm", 0}, {2, 0, B, "pcm", 0}, {2, INT32_MAX, B, "pcm", 0},
                           {2, 48000, 0, "pcm", 0}, {2, 48000, -4, "pcm", 0}, {2, 48000, INT32_MAX, "pcm", 0}, {2, 48000, B, "pcm", 4}, {2, 48000, B, "pcm", -1}, {2, 48000, B, "none", 0}};
    bool refused = true, silent = true, goesOn = true;
    for (const auto& f : formats) {
        Sink fresh, playing;  // as the first message, and in the middle of a stream
        refused &= !give(fresh, format(f, 9));
        (void)give(playing, format(good, 5));
        for (int q = 1; q <= 12; ++q) {
            (void)give(fresh, data({q, 48000, 0, whole, 1, 0, whole}, 9, 0x20));
            silent &= fresh.peak() == 0;
            if (q == 6) refused &= !give(playing, format(f, 9));
            (void)give(playing, data({q, 48000, 0, whole, 1, 0, whole}, 5, 0x20));
            const float p = playing.peak();
            if (q > 6) goesOn &= p > 0.2f && p < 0.3f;
        }
    }
    expect(refused && silent, "hostile: a format that cannot be right is refused, and nothing of it is heard");
    expect(goesOn, "hostile: the stream that was there goes on");
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const Data packets[]{{0, 48000, 0, whole, 1, 0, 4}, {0, 48000, 0, 4, 1, 0, 4}, {0, 48000, 0, 4 * whole, 1, 0, 4 * whole}, {0, 48000, 0, -8, 1, 0, 4}, {0, 48000, 0, whole, 0, 0, whole}, {0, 48000, 0, whole, 2, 5, 512},
                         {0, 48000, 0, whole, 40, 30, 512}, {0, 48000, 0, whole, 2, -1, 512}, {0, 48000, 0, whole, 100, 70, 8}, {0, 48000, 0, whole, 2, 1, 2 * whole}, {0, 48000, 0, 0, 0, 0, 4},
                         {0, 1e300, 0, whole, 1, 0, whole}, {0, 1e-300, 0, whole, 1, 0, whole}, {0, nan, 0, whole, 1, 0, whole}, {-3, 48000, 0, whole, 1, 0, whole}};
    bool dropped = true, whole_ = true;
    for (const auto& bad : packets) {
        Sink k;
        (void)give(k, format(good, 5));
        for (int q = 1; q <= 24; ++q) {
            auto b = bad;
            if (b.seq >= 0) b.seq = q;
            dropped &= !give(k, data(b, 5, 0x60));  // louder: it would be heard
            (void)give(k, data({q, 48000, 0, whole, 1, 0, whole}, 5, 0x20));
            const float p = k.peak();
            whole_ &= p < 0.3f && (q < 6 || p > 0.2f);
        }
    }
    expect(dropped, "hostile: a packet that cannot be right is dropped");
    expect(whole_, "hostile: and the right one in its place is heard");
    Sink k;  // what senders do send: parts, any place for the channels, no rate
    (void)give(k, format(good, 5));
    bool taken = true;
    for (int q = 1; q <= 8; ++q) {
        taken &= give(k, data({q, 47990, 0, whole, 2, 0, 600}, 5, 0x20)) && give(k, data({q, 47990, 0, whole, 2, 1, whole - 600}, 5, 0x20));
        const float p = k.peak();
        taken &= q < 6 || p > 0.2f;
    }
    expect(taken, "hostile: a block in two parts is played");
}

// BL-032: a message that says it holds more bytes than came. The memory after it
// (here: loud samples) is not the sender's: it must be neither read nor played.
struct Listener {
    static constexpr int B = 256, whole = 2 * B;
    aoo_sink* s = aoo_sink_new(1);
    U tag = U(1000) << 32;
    std::vector<float> l = std::vector<float>(B), r = std::vector<float>(B);
    int endpoint = 0;
    Listener() { aoo_sink_setup(s, 48000, B, 2); aoo_sink_set_buffersize(s, 10); }
    ~Listener() { aoo_sink_free(s); }
    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;
    static std::int32_t reply(void*, const char*, std::int32_t n) { return n; }
    int give(const char* m, std::size_t n) { return aoo_sink_handle_message(s, m, std::int32_t(n), &endpoint, reply); }
    int give(const std::string& m) { return give(m.data(), m.size()); }
    float peak() {
        float* out[]{l.data(), r.data()};
        tag += U(double(B) / 48000 * 4294967296.0);
        float p = 0;
        if (aoo_sink_process(s, out, B, tag) > 0) for (int i = 0; i < B; ++i) p = std::max({p, std::fabs(l[std::size_t(i)]), std::fabs(r[std::size_t(i)])});
        return p;
    }
    static std::string format(int salt) {
        Osc m;
        m.address = "/aoo/sink/1/format";
        return m.i(7).i(0x02000000).i(salt).i(1).i(48000).i(B).s("pcm").b(Osc::be(0, 4)).text();
    }
    static std::string data(int salt, int seq, char fill) {
        Osc m;
        m.address = "/aoo/sink/1/data";
        return m.i(7).i(salt).i(seq).d(48000).i(0).i(whole).i(1).i(0).b(std::string(std::size_t(whole), fill)).text();
    }
    static std::string compact(int salt, int seq, char fill) {
        Osc m;
        m.address = "/d";
        return m.i(salt).i(seq).b(std::string(std::size_t(whole), fill)).text();
    }
};
static void cut() {
    for (const bool compact : {false, true}) {
        Listener k;
        (void)k.give(Listener::format(5));
        bool refused = true, right = true;
        for (int q = 1; q <= 24; ++q) {
            const auto one = [&](char fill) { return compact ? Listener::compact(5, q, fill) : Listener::data(5, q, fill); };
            std::string bad = one(0x60);
            for (int missing : {4, 256, Listener::whole}) refused &= !k.give(bad.data(), bad.size() - std::size_t(missing));
            (void)k.give(one(0x20));
            const float p = k.peak();
            right &= p < 0.3f && (q < 6 || p > 0.2f);
        }
        expect(refused, std::string(compact ? "short form" : "long form") + ": a block that is longer than its message is refused");
        expect(right, std::string(compact ? "short form" : "long form") + ": and nothing from behind the message is heard");
    }
    // The place of what follows such a part is computed from its size.
    Listener k;
    (void)k.give(Listener::format(5));  // or every short form would be refused
    bool refused = true;
    for (std::uint32_t size : {0x7ffffff0u, 0xffffffffu, 0xfffffffcu, 0x80000000u, 0x40000000u, 64u}) {
        std::string m = Osc::padded("/d") + Osc::padded(",iibb") + Osc::be(5, 4) + Osc::be(1, 4) + Osc::be(size, 4) + Osc::be(0, 4);
        refused &= !k.give(m);
    }
    expect(refused, "the part after one that is too long is not looked for");
}

// Every kind of message, with bytes changed, cut short or put together from two,
// for both the listening and the sending side. In memory of exactly its size, so
// that ASan sees every byte read behind it. Always the same ones.
static void garbled() {
    std::mt19937 rng(20261226);
    const auto below = [&](std::size_t n) { return std::size_t(rng() % n); };
    const auto msg = [](const char* address, const auto& fill) { Osc m; m.address = address; fill(m); return m.text(); };
    const auto spoil = [&](std::string m, const std::string& other) {
        const auto way = below(8);
        if (way == 0) m.resize(below(m.size() / 4 + 1) * 4);
        else if (way == 1) m = m.substr(0, below(m.size() / 4) * 4) + other.substr(below(other.size() / 4) * 4);
        else if (way == 2) m.resize(below(m.size() + 1));
        else for (std::size_t i = 0, n = 1 + below(4); i < n; ++i) {
            const auto at = below(std::min<std::size_t>(m.size(), 96)) & ~std::size_t(3);
            if (below(2)) m[at + below(4)] = char(rng());
            else {
                static const std::uint32_t edges[]{0, 1, 0x7fffffff, 0x80000000, 0xffffffff, 0x7ffffff0, 256, 4096};
                const std::string v = Osc::be(edges[below(8)], 4);
                if (at + 4 <= m.size()) m.replace(at, 4, v);
            }
        }
        return m;
    };
    const auto exactly = [](const std::string& m) { std::unique_ptr<char[]> p(new char[m.size()]); std::memcpy(p.get(), m.data(), m.size()); return p; };
    {
        Listener k;
        (void)k.give(Listener::format(5));
        const std::string ping = msg("/aoo/sink/1/ping", [](Osc& m) { m.i(7); m.types += 't'; m.args += Osc::be(1, 8); });
        for (int q = 1; q <= 20000; ++q) {
            // Not the stream's own block numbers and salt: a message that is right except for them would be right to play.
            const std::string from[]{Listener::format(9), Listener::data(9, 3, 0x60), Listener::compact(9, 3, 0x60), ping};
            for (int i = 0; i < 4; ++i) {
                const auto m = spoil(from[below(4)], from[below(4)]);
                (void)k.give(exactly(m).get(), m.size());
            }
            if (q % 500 == 0) (void)k.peak();
        }
        // It still listens: a new stream is heard. So many new ones came that its
        // format can be refused for up to 0.1 s: asked again, its sender answers.
        bool heard = true;
        for (int q = 1; q <= 48; ++q) {
            (void)k.give(Listener::format(77));
            (void)k.give(Listener::data(77, q, 0x20));
            const float p = k.peak();
            heard &= q < 36 || (p > 0.2f && p < 0.3f);
        }
        expect(heard, "garbled: 80000 messages later the listener plays a right stream");
    }
    struct Out { std::uint64_t sent{}, bytes{}; } out;
    const auto send = [](void* p, const char*, std::int32_t n) -> std::int32_t { auto& o = *static_cast<Out*>(p); ++o.sent; o.bytes += U(n); return n; };
    aoo_source* src = aoo_source_new(1);
    aoo_source_setup(src, 48000, 256, 1);
    aoo_format_pcm f{};
    f.header.codec = AOO_CODEC_PCM;
    f.header.nchannels = 1;
    f.header.samplerate = 48000;
    f.header.blocksize = 256;
    f.bitdepth = AOO_PCM_INT16;
    aoo_source_set_format(src, &f.header);
    aoo_source_add_sink(src, &out, 1, send);
    aoo_source_start(src);
    const std::string from[]{msg("/aoo/src/1/format", [](Osc& m) { m.i(1).i(0x02000000); }), msg("/aoo/src/1/data", [](Osc& m) { m.i(1).i(0).i(3).i(-1).i(4).i(0); }),
                             msg("/aoo/src/1/invite", [](Osc& m) { m.i(1).i(0); }), msg("/aoo/src/1/uninvite", [](Osc& m) { m.i(1); }),
                             msg("/aoo/src/1/ping", [](Osc& m) { m.i(1); m.types += "tt"; m.args += std::string(16, '\1'); m.i(2); }),
                             msg("/aoo/src/1/codecchange", [](Osc& m) { m.i(1).i(1).i(48000).i(INT32_MAX).s("pcm").b(Osc::be(0, 4)); })};
    std::vector<float> in(256, 0.25f);
    const float* ins[]{in.data()};
    U tag = U(1000) << 32;
    bool goesOn = true;
    for (int q = 1; q <= 20000; ++q) {
        const auto& a = from[below(6)];
        const auto m = below(4) ? spoil(a, from[below(6)]) : a;
        (void)aoo_source_handle_message(src, exactly(m).get(), std::int32_t(m.size()), &out, send);
        if (q % 8) continue;
        tag += U(256.0 / 48000 * 4294967296.0);
        (void)aoo_source_process(src, ins, 256, tag);
        const auto before = out.bytes;
        while (aoo_source_send(src)) {}
        goesOn &= out.bytes - before >= 512;
        aoo_source_handle_events(src, [](void*, const aoo_event**, std::int32_t n) -> std::int32_t { return n; }, nullptr);
    }
    aoo_source_free(src);
    expect(goesOn, "garbled: the sender goes on with its own format whatever it is asked");
}

// BL-032: a participant that asks for more than its share: a new source id with
// every message, and all the blocks of the last second again, over and over.
static void greedy() {
    {
        Listener k;
        (void)k.give(Listener::format(5));
        int more = 0;
        bool goesOn = true;
        for (int q = 1; q <= 2000; ++q) {
            for (const char* kind : {"format", "data"}) {
                Osc m;
                m.address = std::string("/aoo/sink/1/") + kind;
                const bool f = kind[0] == 'f';
                if (f) m.i(1000 + q).i(0x02000000).i(q + 100).i(1).i(48000).i(256).s("pcm").b(Osc::be(0, 4));
                else m.i(9000 + q).i(5).i(q).d(48000).i(0).i(512).i(1).i(0).b(std::string(512, 0x60));
                more += k.give(m.text()) != 0;
            }
            (void)k.give(Listener::data(5, q, 0x20));
            const float p = k.peak();
            goesOn &= q < 6 || (p > 0.2f && p < 0.3f);
        }
        std::printf("INFO further sources taken: %d\n", more);
        expect(more < 8, "greedy: a sink keeps few sources");
        expect(goesOn, "greedy: the one that plays goes on");
    }
    const auto p = freePorts();
    Port in, out;  // the greedy participant's: approved, but not this engine
    Side a;
    a.make(1001, 128, p[0], p[1], p[2], p[3], false);
    expect(in.open(false, p[3]) && out.open(false, p[2]), "its ports open");
    int salt = 0, newest = -1;
    U blocks = 0, resent = 0, most = 0;
    const auto number = [](const char* x) { std::uint32_t v = 0; for (int i = 0; i < 4; ++i) v = v << 8 | std::uint8_t(x[i]); return std::int32_t(v); };
    const auto listen = [&] {
        U again = 0;
        for (U was = ~U(0); was != in.received;) {
            was = in.received;
            in.drain([&](const char* x, int n, const sockaddr_in&) {
                // "/aoo/sink/1/data" ,iiidiiiib: id, salt, sequence (or the short form: salt, sequence)
                const std::string address(x, strnlen(x, std::size_t(n)));
                if (address != "/aoo/sink/1/data" && address != "/d") return;
                const std::size_t tags = Osc::padded(address).size();
                const std::size_t at = tags + Osc::padded(std::string(x + tags)).size() + (address == "/d" ? 0 : 4);
                salt = number(x + at);
                const int seq = number(x + at + 4);
                if (seq > newest) { newest = seq; ++blocks; }
                else ++again;
            });
        }
        resent += again;
        most = std::max(most, again);
    };
    Port::Endpoint to{&in, loopback(p[0])};
    const U t0 = vnow;
    bool asking = false;
    U asks = 0, next = 0, sentBefore = 0;
    for (; vnow < t0 + 4000000; vnow += 100) {
        a.step();
        listen();
        if (vnow > t0 + 2000000 && !asking) { asking = true; sentBefore = blocks; resent = most = 0; }
        if (asking && vnow >= next) {
            next = vnow + 1000;
            Osc m;
            m.address = "/aoo/src/1/data";
            m.i(1).i(salt);
            for (int i = 0; i < 350; ++i) m.i(newest - i % 300).i(-1);
            const auto x = m.text();
            for (int i = 0; i < 3; ++i, ++asks) Port::reply(&to, x.data(), std::int32_t(x.size()));
        }
    }
    const U sent = blocks - sentBefore;
    std::printf("INFO asked %llu times for 350 blocks; blocks %llu, sent again %llu, at once at most %llu, refused %llu\n", (unsigned long long)asks, (unsigned long long)sent,
                (unsigned long long)resent, (unsigned long long)most, (unsigned long long)a.eng->peerStats(0).resendRefused.load());
    expect(sent >= 740 && resent > 0, "greedy: new blocks go out all the time, and some of what it asks for");
    expect(resent <= 2 * sent + 128 && most <= 130, "greedy: never more than the bound");
    expect(a.eng->peerStats(0).resendRefused.load() > 1000, "greedy: what is refused is counted");
}

// BL-032: right messages with impossible numbers: after the first block some that
// are far ahead, the farthest first. AOO wrote down every block between as missing.
static void jump() {
    for (const int resend : {-2, -1}) {
        const std::string n = "resend " + std::to_string(resend) + ": ";
        const auto p = freePorts();
        Side a;
        a.resend = resend;
        a.make(1001, 128, p[0], p[1], p[2], p[3], false);
        Port out;
        expect(out.open(false, p[2]), n + "its port opens");
        Port::Endpoint to{&out, loopback(p[1])};
        const auto send = [&](const std::string& m) { Port::reply(&to, m.data(), std::int32_t(m.size())); };
        const auto block = [](int seq) {
            Osc m;
            m.address = "/aoo/sink/1/data";
            return m.i(7).i(5).i(seq).d(48000).i(0).i(256).i(1).i(0).b(std::string(256, 0x20)).text();
        };
        Osc f;
        f.address = "/aoo/sink/1/format";
        f.i(7).i(0x02000000).i(5).i(1).i(48000).i(128).s("pcm").b(Osc::be(0, 4));
        const U t0 = vnow;
        until(1, t0, {&a}, false);
        send(f.text());
        send(block(0));
        constexpr int distant = 3000000;  // enough to see it, not to end the computer
        for (int i = 0; i < 16; ++i) send(block(distant - i));
        const auto was = std::clock();  // the processor's time: other programs do not count (Windows: all time)
        until(1.05, t0, {&a}, false);
        const double ms = 1000.0 * double(std::clock() - was) / CLOCKS_PER_SEC;
        std::printf("INFO %s50 ms of the engine took %.1f ms\n", n.c_str(), ms);
        expect(a.eng->peerStats(0).arrivals.load() >= 18, n + "the messages arrived");
        expect(ms < 150, n + "a block far ahead costs no more than another");
        int q = distant;
        until(1.2, t0, {&a}, false);
        for (U next = vnow; vnow < t0 + 3000000; next += 2667) {
            send(block(++q));
            until(double(next + 2667 - t0) / 1e6, t0, {&a}, false);
        }
        expect(a.eng->peerStream(0) == StreamState::playing, n + "and the stream goes on from there");
    }
}

// BL-032: the same format more than once, and formats without end. A listener that
// has lost the format asks for it at every tick until it comes, so one comes back
// for each of these, a round trip long, while the first has begun the stream.
static void formats() {
    {
        Listener k;
        (void)k.give(Listener::format(5));
        bool goesOn = true;
        for (int q = 1; q <= 60; ++q) {
            if (q >= 20 && q % 4 == 0) (void)k.give(Listener::format(5));
            (void)k.give(Listener::data(5, q, 0x20));
            const float p = k.peak();
            goesOn &= q < 6 || (p > 0.2f && p < 0.3f);
        }
        expect(goesOn, "formats: the one that is there already changes nothing");
        bool begins = false;
        (void)k.give(Listener::format(6));
        for (int q = 0; q <= 12; ++q) {
            (void)k.give(Listener::data(6, q, 0x20));
            begins = k.peak() > 0.2f;
        }
        expect(begins, "formats: a new stream begins at once");
    }
    // A new stream with every message: each one makes the sink's memory anew, on the
    // worker all participants share. Counted, not timed: sanitizers are slow.
    {
        Listener k;
        (void)k.peak();  // its time begins
        int salt = 100, atOnce = 0, later = 0;
        for (int i = 0; i < 1000; ++i) atOnce += k.give(Listener::format(++salt)) != 0;
        for (int tick = 0; tick < 375; ++tick) {  // 2 s
            (void)k.peak();
            for (int i = 0; i < 20; ++i) later += k.give(Listener::format(++salt)) != 0;
        }
        std::printf("INFO new streams taken: %d at once, %d in the 2 s after\n", atOnce, later);
        expect(atOnce == 8, "formats: a few new streams at once are taken");
        expect(later >= 18 && later <= 21, "formats: then ten in a second");
        // The one after these is refused, too, and asked for by its data.
        bool heard = false;
        const int last = salt + 1;
        int taken = 0;
        for (int q = 0; q < 60; ++q) {
            taken += k.give(Listener::format(last)) != 0 && !heard;
            (void)k.give(Listener::data(last, q, 0x20));
            heard = k.peak() > 0.2f;
        }
        expect(taken > 0 && heard, "formats: the stream that stays is heard");
    }
    // A participant by hand, round trip 60 ms, whose own first format is always lost
    // (the listener was not there yet, or the network lost it). The listener asks for
    // it; the first of these, or the first answers, are lost too. At 3 s it begins a new
    // stream, as when its device is opened again.
    struct Lost { int asks, answers; };
    for (const Lost lost : {Lost{0, 0}, Lost{1, 0}, Lost{0, 1}, Lost{2, 2}}) {
        const std::string n = "formats: " + std::to_string(lost.asks) + " asks and " + std::to_string(lost.answers) + " answers lost: ";
        const auto p = freePorts();
        Side a;
        a.make(1001, 128, p[0], p[1], p[2], p[3], false);
        Port in, out;
        expect(in.open(false, p[3]) && out.open(false, p[2]), n + "its ports open");
        Port::Endpoint to{&out, loopback(p[1])};
        const auto send = [&](const std::string& m) { Port::reply(&to, m.data(), std::int32_t(m.size())); };
        std::deque<U> answers;
        for (const int salt : {5, 6}) {
            const U began = vnow;
            const std::size_t from = a.dev.out.size();
            int asks = 0, answered = 0, seq = 0;
            answers.clear();
            a.asked = false;  // the operator presses again: the stream was alone and has ended
            for (U next = vnow, owner = vnow; vnow < began + 3000000; vnow += 100) {
                a.step();
                if (vnow >= owner) { owner = vnow + 2000; a.owner(salt == 5 || vnow > began + 200000); }
                const auto hear = [&](const char* x, int size, const sockaddr_in&) {
                    if (std::string(x, strnlen(x, std::size_t(size))) == "/aoo/src/7/format" && ++asks > lost.asks) answers.push_back(vnow + 60000);
                };
                in.drain(hear);
                out.drain(hear);
                for (; !answers.empty() && vnow >= answers.front(); answers.pop_front()) {
                    Osc f;
                    f.address = "/aoo/sink/1/format";
                    if (++answered > lost.answers) send(f.i(7).i(0x02000000).i(salt).i(1).i(48000).i(128).s("pcm").b(Osc::be(0, 4)).text());
                }
                if (vnow >= next) {
                    next += 2667;
                    Osc m;
                    m.address = "/aoo/sink/1/data";
                    send(m.i(7).i(salt).i(seq++).d(48000).i(0).i(256).i(1).i(0).b(std::string(256, 0x20)).text());
                }
            }
            const auto quiet = [&](std::size_t i) { return std::fabs(a.dev.out[i]) < 0.2f; };
            std::size_t first = from + (salt == 5 ? 0 : 9600), silent = 0;  // the end of the old stream is not the new one
            while (first < a.dev.out.size() && quiet(first)) ++first;
            for (std::size_t i = first + 480; i < a.dev.out.size(); ++i) silent += quiet(i);
            const std::string k = n + (salt == 5 ? "joining: " : "begun again: ");
            std::printf("INFO %sasked %d times, heard after %.0f ms, silent after that %.1f ms\n", k.c_str(), asks, double(first - from) / 48, double(silent) / 48);
            expect(first < from + 14400, k + "it is heard soon");
            expect(asks <= 30, k + "and not asked for without end");
            expect(silent == 0, k + "and stays heard");
        }
    }
}

// BL-040: more blocks at once than AOO's queue took (10 here). It dropped them all.
// Each block has a level of its own, one step above the one before.
static void overrun() {
    for (const int channels : {1, 2})
        for (const int ask : {-2, -1, 0, 4}) {  // -2: nobody to ask
            const std::string n = "overrun, " + std::to_string(channels) + " ch, " + (ask == -2 ? std::string("no hook") : "surplus " + std::to_string(ask)) + ": ";
            struct Asked { int answer, calls, cuts; } asked{ask, 0, 0};
            const JamroomResend hooks{&asked, [](void*, std::int32_t) noexcept { return true; }, [](void*, std::int32_t) noexcept {}, 0,
                                      [](void* d, float fill) noexcept {
                                          auto& x = *static_cast<Asked*>(d);
                                          ++x.calls;
                                          const int now = fill > 4.f ? x.answer : 0;
                                          if (now > 0) x.answer = 0;  // that much, once
                                          return x.answer < 0 ? x.answer : now;
                                      },
                                      [](void* d) noexcept { ++static_cast<Asked*>(d)->cuts; }};
            Listener k;
            const int size = Listener::whole * channels;
            int seq = 0;
            const auto give = [&](int blocks) {
                if (ask != -2) jamroom_aoo_resend(&hooks);
                for (; blocks > 0; --blocks) {
                    ++seq;
                    std::string pcm;
                    for (int i = 0; i < Listener::B; ++i) { pcm.append(2, char(seq)); if (channels == 2) pcm.append(2, char(127 - seq)); }
                    Osc m;
                    m.address = "/aoo/sink/1/data";
                    (void)k.give(m.i(7).i(5).i(seq).d(48000).i(0).i(size).i(1).i(0).b(pcm).text());
                }
                jamroom_aoo_resend(nullptr);
            };
            Osc f;
            f.address = "/aoo/sink/1/format";
            (void)k.give(f.i(7).i(0x02000000).i(5).i(channels).i(48000).i(Listener::B).s("pcm").b(Osc::be(0, 4)).text());
            const float level = 257.f / 32768;
            float last = 0, most = 0, least = 1e9f;  // steps from sample to sample
            int silent = 0;
            const auto play = [&](bool look) {
                (void)k.peak();
                for (int i = 0; i < Listener::B; ++i) {
                    const float l = k.l[std::size_t(i)], r = k.r[std::size_t(i)];
                    if (look) {
                        most = std::max(most, std::fabs(l - last));
                        least = std::min(least, l - last);
                        silent += l < level / 2;
                        if (channels == 2 && std::fabs(l + r - 127 * level) > level / 4) silent += 1000;
                    }
                    last = l;
                }
            };
            for (int i = 0; i < 12; ++i) { give(1); play(false); }
            give(13);  // 2 in the audio queue, 10 fit, one more
            for (int i = 0; i < 24; ++i) { give(1); play(true); }
            std::printf("INFO %sasked %d times, %d cut; largest step %.2f levels, silent %d samples\n", n.c_str(), asked.calls, asked.cuts, double(most / level), silent);
            if (ask < 0) {
                expect(most > 9 * level && asked.cuts == 0, n + "AOO's own rule: all that had come is gone, with a step");
                continue;
            }
            expect(asked.calls > 0 && asked.cuts == ask, n + "what is not needed goes, no more");
            expect(silent == 0 && least > -level / 8 && most < 1.2f * level, n + "never silent, no step in the sound");
            // Far more than it may grow to, 20 blocks and 2 in the audio queue: AOO's rule in the end.
            give(40);
            for (int i = 0; i < 6; ++i) { give(1); play(false); }
            expect(last > level * float(seq - 24), n + "it does not grow without end, and it plays on");
        }
}

// BL-040, found by review: the queue has grown, a block is missing in front, and it
// comes just when something is dropped. It stayed there, before what had to be
// played next: silence for as long as the queue is, with all of it in there.
static void stale() {
    for (const int limit : {0, 5})
        for (const int answer : {0, 2, -1}) {
            int now = 0;
            const JamroomResend hooks{&now, [](void*, std::int32_t) noexcept { return true; }, [](void*, std::int32_t) noexcept {}, 0,
                                      [](void* d, float) noexcept { return *static_cast<int*>(d); }, [](void*) noexcept {}};
            Listener k;
            const std::int32_t most = limit;
            aoo_sink_set_option(k.s, aoo_opt_resend_limit, const_cast<std::int32_t*>(&most), sizeof most);
            (void)k.give(Listener::format(5));
            jamroom_aoo_resend(&hooks);
            const auto one = [&](int q) { (void)k.give(Listener::data(5, q, char(q))); };
            for (int q = 1; q <= 12; ++q) { one(q); (void)k.peak(); }
            for (int q = 13; q <= 30; ++q) if (q != 15) one(q);
            now = answer;
            one(15);
            now = 0;
            int silent = 0, heard = 0, last = 0;
            bool back = false;
            for (int q = 31; q <= 50; ++q) {
                (void)k.peak();
                const int level = int(std::lround(k.l[200] * 32768 / 257));
                silent += level == 0;
                heard += level > last;
                back |= level && level < last;
                if (level) last = level;
                one(q);
            }
            jamroom_aoo_resend(nullptr);
            std::printf("INFO stale, resend %d, surplus %d: %d blocks heard, %d silent, last %d\n", limit, answer, heard, silent, last);
            expect(silent <= 1 && !back && heard >= 16, "stale, resend " + std::to_string(limit) + ", surplus " + std::to_string(answer) + ": what is there is played, in order");
        }
}
// The same at random: bursts, loss, blocks late or in two parts, jumps, resets. Never
// more silence than with AOO's own rule (nor, with sanitizers and asserts, an error).
static void bursts() {
    long own = 0;
    for (int mode = 0; mode < 3; ++mode) {  // surplus -1, 0, anything
        long silent = 0, heard = 0, cuts = 0;
        for (unsigned seed = 0; seed < 300; ++seed) {
            std::mt19937 rng(seed);
            struct X { std::mt19937 rng; long* cuts; int mode; } x{std::mt19937(seed + 1), &cuts, mode};
            const JamroomResend hooks{&x, [](void*, std::int32_t) noexcept { return true; }, [](void*, std::int32_t) noexcept {}, 0,
                                      [](void* d, float) noexcept { auto& y = *static_cast<X*>(d); return y.mode < 2 ? y.mode - 1 : int(y.rng() % 40) / 4 - 1; },
                                      [](void* d) noexcept { ++*static_cast<X*>(d)->cuts; }};
            Listener k;
            std::int32_t limit = seed % 2 ? 5 : 0;
            aoo_sink_set_option(k.s, aoo_opt_resend_limit, &limit, sizeof limit);
            (void)k.give(Listener::format(5));
            struct Later { int at; std::string m; };
            std::vector<Later> later;
            const unsigned loss = seed % 5 * 3;  // percent
            int seq = 0;
            jamroom_aoo_resend(&hooks);
            for (int step = 0; step < 300; ++step) {
                const int burst = rng() % 12 == 0 ? int(rng() % 26) : int(rng() % 3);
                for (int i = 0; i < burst; ++i) {
                    ++seq;
                    if (rng() % 300 == 0) seq += int(rng() % 30);
                    const int parts = seed % 3 == 0 ? 2 : 1, v = seq * 3 + 200;
                    for (int part = 0; part < parts; ++part) {
                        std::string pcm;
                        for (int j = 0; j < Listener::B / parts; ++j) { pcm.push_back(char(v >> 8)); pcm.push_back(char(v)); }
                        Osc m;
                        m.address = "/aoo/sink/1/data";
                        const auto text = m.i(7).i(5).i(seq).d(48000).i(0).i(Listener::whole).i(parts).i(part).b(pcm).text();
                        if (rng() % 100 >= loss) (void)k.give(text);
                        else if (rng() % 2) later.push_back({step + 1 + int(rng() % 14), text});
                    }
                }
                for (std::size_t i = 0; i < later.size();)
                    if (later[i].at <= step) { (void)k.give(later[i].m); later.erase(later.begin() + long(i)); }
                    else ++i;
                for (int q = seq > 4 ? (rng() % 15 == 0 ? 0 : burst > 5 ? 5 : 1) : 0; q > 0; --q) {
                    (void)k.peak();
                    ++(k.l[128] * 32768 < 100 ? silent : heard);
                }
                if (rng() % 500 == 0) aoo_sink_reset(k.s);
                (void)aoo_sink_send(k.s);
            }
            jamroom_aoo_resend(nullptr);
        }
        std::printf("INFO bursts, surplus %s: %ld blocks heard, %ld silent, %ld cut\n", mode == 0 ? "-1" : mode == 1 ? "0" : "any", heard, silent, cuts);
        if (mode == 0) own = silent;
        expect(heard > silent && silent <= own && (cuts > 0) == (mode == 2), std::string("bursts, surplus ") + (mode == 0 ? "-1" : mode == 1 ? "0" : "any") + ": it plays on, no more silence than with AOO's own rule");
    }
}

// BL-052: what is sent is marked if asked for, and nothing else changes.
#ifndef _WIN32
static int tosOf(const Port& p) {
    int v = -1;
    socklen_t n = sizeof v;
    return ::getsockopt(p.socket(), IPPROTO_IP, IP_TOS, &v, &n) == 0 ? v : -1;
}
#endif
// A system whose calls take as long as the test lets them.
struct SlowSystem {
    std::mutex m;
    std::condition_variable changed;
    bool held{true}, opens{true};
    int opened{}, closed{}, entered{};
    std::vector<std::pair<NetPriority::Sock, std::uint16_t>> asked;
    std::thread::id thread{};
    bool sameThread{true};
    NetPriority::Api api() {
        return {this,
                [](void* x) { auto& s = *static_cast<SlowSystem*>(x); std::lock_guard<std::mutex> g(s.m); ++s.opened; s.thread = std::this_thread::get_id(); return s.opens; },
                [](void* x, NetPriority::Sock sock, const sockaddr_in& to) {
                    auto& s = *static_cast<SlowSystem*>(x);
                    std::unique_lock<std::mutex> g(s.m);
                    ++s.entered;
                    s.changed.notify_all();
                    s.changed.wait(g, [&] { return !s.held; });
                    s.sameThread &= s.thread == std::this_thread::get_id();
                    s.asked.push_back({sock, ntohs(to.sin_port)});
                    return ntohs(to.sin_port) != 3;  // this one is refused
                },
                [](void* x) { auto& s = *static_cast<SlowSystem*>(x); std::lock_guard<std::mutex> g(s.m); ++s.closed; s.sameThread &= s.thread == std::this_thread::get_id(); }, true};
    }
};
static void priority() {
    std::vector<float> heard[2];
    for (const bool on : {false, true}) {
        const auto n = freePorts();
        Side a, b;
        a.priority = b.priority = on;
        vnow = 1000000000;  // both runs alike
        a.make(11, 128, n[0], n[1], n[2], n[3], false);
        b.make(22, 128, n[2], n[3], n[0], n[1], false);
        for (int i = 0; i < 30000; ++i, vnow += 100) {
            a.step();
            b.step();
            if (i % 100 == 0) { a.owner(true); b.owner(true); }
        }
        expect(a.applied && b.applied && identified(a, b) > 0.99, on ? "on: the peer is heard" : "off: the peer is heard");
        heard[on] = a.dev.out;
        const auto s = a.eng->priority();
#ifdef _WIN32
        expect(s.asked == (on ? 2u : 0u) && s.accepted + s.refused <= s.asked, on ? "on: asked for both ports" : "off: nothing is asked");
#else
        expect(s.asked == (on ? 2u : 0u) && s.accepted == s.asked && !s.refused, on ? "on: asked for both ports" : "off: nothing is asked");
        const int want = on ? 46 << 2 : 0;
        expect(tosOf(a.eng->txPort()) == want && tosOf(a.eng->rxPort()) == want, on ? "on: both sockets mark" : "off: neither marks");
#endif
        std::printf("INFO priority=%d asked %u accepted %u refused %u\n", int(on), s.asked, s.accepted, s.refused);
    }
    // Virtual time runs far ahead of the real one: where the system delivers a
    // datagram a little later, the two runs may differ whatever the option does.
    const bool same = heard[0] == heard[1] && heard[0].size() > 48000;
#ifdef __linux__
    expect(same, "every sample the same with and without");
#else
    std::printf("INFO every sample the same with and without: %d\n", int(same));
#endif
#ifdef __linux__
    {   // What arrives, not only what the socket was told.
        const int in = ::socket(AF_INET, SOCK_DGRAM, 0);
        auto at = loopback(0);
        socklen_t len = sizeof at;
        const int yes = 1;
        const timeval most{5, 0};
        bool ok = ::bind(in, reinterpret_cast<sockaddr*>(&at), len) == 0 && ::getsockname(in, reinterpret_cast<sockaddr*>(&at), &len) == 0
                  && ::setsockopt(in, IPPROTO_IP, IP_RECVTOS, &yes, sizeof yes) == 0 && ::setsockopt(in, SOL_SOCKET, SO_RCVTIMEO, &most, sizeof most) == 0;
        Port out;
        NetPriority p;
        ok &= out.open();
        int got[2]{-1, -1};
        for (int k = 0; ok && k < 2; ++k) {
            if (k) p.add(out.socket(), at);
            Port::Endpoint e{&out, at};
            (void)Port::reply(&e, "x", 1);
            char byte, control[64];
            iovec v{&byte, 1};
            msghdr m{};
            m.msg_iov = &v; m.msg_iovlen = 1; m.msg_control = control; m.msg_controllen = sizeof control;
            if (::recvmsg(in, &m, 0) != 1) break;
            for (auto* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
                if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TOS) got[k] = *reinterpret_cast<unsigned char*>(CMSG_DATA(c));
        }
        ::close(in);
        expect(got[0] == 0 && got[1] == 46 << 2, "a datagram arrives marked after add(), not before");
    }
#endif
    SlowSystem slow;
    {
        NetPriority p(slow.api());
        const auto s1 = NetPriority::Sock(1), s2 = NetPriority::Sock(2);
        p.add(s1, loopback(1));
        {
            std::unique_lock<std::mutex> g(slow.m);
            expect(slow.changed.wait_for(g, std::chrono::seconds(20), [&] { return slow.entered == 1; }), "the system is asked");
        }
        // It does not answer. add() returning at all is the test: it would wait for ever.
        p.add(s1, loopback(2));
        p.add(s2, loopback(1));
        p.add(s1, loopback(3));
        p.add(s1, loopback(1));  // again
        expect(p.state().asked == 4 && !p.state().accepted && !p.state().refused, "asking does not wait for the answer, twice the same is once");
        { std::lock_guard<std::mutex> g(slow.m); slow.held = false; }
        slow.changed.notify_all();
        for (int i = 0; i < 2000 && p.state().accepted + p.state().refused < 4; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        expect(p.state().accepted == 3 && p.state().refused == 1, "one refusal does not stop the others");
        p.add(s1, loopback(1));  // accepted: not asked again
        p.add(s1, loopback(3));  // refused: asked again
        const auto done = [&] { for (int i = 0; i < 2000 && p.state().accepted + p.state().refused < p.state().asked; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10)); };
        done();
        { std::lock_guard<std::mutex> g(slow.m); expect(slow.entered == 5 && p.state().asked == 4 && p.state().refused == 1, "only the refused one is asked again, still one address"); }
        for (int i = 0; i < 100; ++i) p.add(s1, loopback(std::uint16_t(100 + i)));
        done();
        expect(p.state().asked == 104 && p.state().accepted == NetPriority::most - 1 && p.state().refused == 41, "a limit to the number, those beyond it are counted");
    }
    using Asked = decltype(slow.asked);
    expect(slow.opened == 1 && slow.closed == 1 && slow.sameThread && slow.asked.size() >= 4
               && Asked(slow.asked.begin(), slow.asked.begin() + 4) == Asked{{NetPriority::Sock(1), 1}, {NetPriority::Sock(1), 2}, {NetPriority::Sock(2), 1}, {NetPriority::Sock(1), 3}},
           "opened and closed once, in order, on one thread");
    SlowSystem none;
    none.opens = none.held = false;
    {
        NetPriority p(none.api());
        for (std::uint16_t i = 1; i < 4; ++i) p.add(NetPriority::Sock(1), loopback(i));
        for (int i = 0; i < 2000 && p.state().refused < 3; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        expect(p.state().refused == 3 && !p.state().accepted, "a system without it refuses all");
    }
    expect(none.opened == 1 && !none.closed && none.asked.empty(), "asked once whether it is there, nothing to close");
    { NetPriority unused; }
}

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 2;
#endif
    aoo_initialize();
    const std::string s = argc > 1 ? argv[1] : "";
    nextPort = std::uint16_t(14000 + std::random_device{}() % 8000);
    if (s == "late") lateOrRestart(false);
    else if (s == "restart") lateOrRestart(true);
    else if (s == "strangers") strangers();
    else if (s == "ports") ports();
    else if (s == "clock") clockDifference();
    else if (s == "messages") messages();
    else if (s == "hostile") hostile();
    else if (s == "cut") cut();
    else if (s == "garbled") garbled();
    else if (s == "greedy") greedy();
    else if (s == "jump") jump();
    else if (s == "formats") formats();
    else if (s == "overrun") overrun();
    else if (s == "stale") stale();
    else if (s == "bursts") bursts();
    else if (s == "priority") priority();
    else return 2;
    std::printf("SUMMARY failures=%d\n", failures);
    return failures ? 1 : 0;
}
