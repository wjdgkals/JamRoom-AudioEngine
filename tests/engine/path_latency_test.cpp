// SPDX-License-Identifier: GPL-3.0-or-later
// BL-017: tools/PathLatency.hpp without threads or sockets: finding a piece of
// sound, what is not trusted from the peer, the clocks' offset, the tap.
#include "PathLatency.hpp"

#include <cstdio>
#include <tuple>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
using namespace jamroom::audio::p2::latency;

static int failures = 0;
static void expect(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}

template <class Fn> static std::pair<Snippet, std::vector<float>> scene(Fn f, std::size_t at, std::size_t n, float gain) {
    Snippet s;
    for (std::size_t i = 0; i < Snippet::frames; ++i) s.x[i] = f(i + 5000);
    std::vector<float> y(n);
    for (std::size_t i = 0; i < n; ++i) y[i] = gain * f(i + 5000 - at);
    return {s, y};
}

static void finding() {
    const auto noise = [](std::size_t i) { return trace::ident(7, i, 0.03f); };
    auto [s, y] = scene(noise, 3000, 20000, 1);
    expect(find(s, y).at == 3000, "noise is found to the sample");
    for (auto& v : y) v *= -0.01f;
    expect(find(s, y).at == 3000, "also much quieter and turned over");
    std::fill_n(y.begin() + 3256, 256, 0.f);
    expect(find(s, y).at == 3000, "also with a lost block in it");
    for (std::size_t i = 0; i < y.size(); ++i) y[i] = trace::ident(8, i, 0.03f);
    expect(find(s, y).at == -1, "not in other noise");
    expect(find(s, std::vector<float>(20000)).at == -1 && find(s, std::vector<float>(100)).at == -1, "nor in silence, nor in too little");
    // BL-056: five equally loud participants, of which this is one.
    std::vector<float> many(20000), others(20000);
    for (std::size_t i = 0; i < many.size(); ++i) {
        for (U k = 0; k < 4; ++k) others[i] += trace::ident(20 + k, i, 0.03f);
        many[i] = trace::ident(7, i + 5000 - 3000, 0.03f) + others[i];
    }
    const auto among = find(s, many, 4);
    std::printf("     one of five: at %ld like %.3f next %.3f\n", among.at, among.like, among.next);
    expect(among.at == 3000, "noise is found among that of four others");
    expect(find(s, others, 4).at == -1, "and not where only the others are");
    expect(find(s, many).at == -1, "with one peer the rule is as strict as it was");
    const auto tone = scene([](std::size_t i) { return float(0.1 * std::sin(double(i) * 2 * 3.14159265358979 * 220 / 48000)); }, 3000, 20000, 1);
    expect(find(tone.first, tone.second).at == -1, "a steady tone fits everywhere: no answer rather than a wrong one");
    expect(find(tone.first, tone.second, 4).at == -1, "nor with others");
    const auto pluck = scene([](std::size_t i) {  // struck at 5200: a string with 12 partials, silence before
        if (i < 5200) return 0.f;
        double v = 0;
        const double t = double(i - 5200) / 48000;
        for (int k = 1; k <= 12; ++k) v += std::exp(-t * 6 * k) * std::sin(2 * 3.14159265358979 * 196 * k * t * (1 + 0.0002 * k * k)) / k;
        return float(0.1 * v);
    }, 3000, 20000, 0.5f);
    auto gone = pluck.second;
    std::fill_n(gone.begin() + 3000, 700, 0.f);
    expect(find(pluck.first, gone).at == -1, "a string whose beginning was lost: not a period later instead");
    const auto m = find(pluck.first, pluck.second);
    std::printf("     plucked string: at %ld like %.3f next %.3f\n", m.at, m.like, m.next);
    expect(m.at == 3000, "the beginning of a plucked string is found");
}

static void pieces() {
    Piece p, q;
    p.id = 77; p.index = 3; p.at = 123456789012; p.inputFrames = 288; p.hearsUs = 17250;
    for (std::size_t i = 0; i < Piece::part; ++i) p.x[i] = std::int16_t(int(i) * 200 - 25000);
    char b[Piece::size + 1]{};
    p.write(b);
    expect(q.read(b, Piece::size) && q.id == p.id && q.index == 3 && q.at == p.at && q.inputFrames == 288 && q.hearsUs == 17250 && q.x == p.x, "a piece is read as it was written");
    expect(!q.read(b, Piece::size - 1) && !q.read(b, Piece::size + 1) && !q.read(b, 0), "not one of another length");
    auto bad = p;
    bad.index = Piece::pieces;
    bad.write(b);
    expect(!q.read(b, Piece::size), "nor a fifth quarter");
    bad = p;
    bad.at = ~U(0);
    bad.write(b);
    expect(!q.read(b, Piece::size), "nor an impossible time");
    bad = p;
    bad.inputFrames = INT32_MAX; bad.hearsUs = INT32_MIN;
    bad.write(b);
    expect(q.read(b, Piece::size) && q.inputFrames == Piece::unknown && q.hearsUs == Piece::unknown, "impossible latencies are unknown");
    probe::Message m;
    expect(!m.read(b, Piece::size), "the probe does not take one for its own");
}

// 9 ms there and 3 ms back; the peer's clock 5 s ahead and 80 ppm faster.
static void clocks() {
    probe::ClockDiff mine, theirs;
    double us = 0, half = 0;
    expect(!mine.offset(0, us, half), "no offset before the first answer");
    const auto peer = [](double t) { return 5e6 + t * (1 + 80e-6); };
    double t = 0;
    const auto early = [&] {
        double a = 0, h = 0;
        return mine.offset(t, a, h) && std::fabs(a - (peer(t) - t) - 3000) < 100 && h < 6200;
    };
    bool soon = true;
    for (; t < 200e6; t += 1e5) {
        if (t > 5e6 && t < 60e6) soon &= early();
        const double wait = std::fmod(t, 7e5) / 100;  // up to 6 ms in a queue, now and then none
        mine.add(t, peer(t + 9000 + wait), peer(t + 9000 + wait), t + 12000 + wait);
        theirs.add(peer(t), t + 3000 + wait, t + 3000 + wait, peer(t + 12000 + wait));
    }
    expect(soon, "an old answer is not used while the rates are not known");
    double back = 0, half2 = 0;
    expect(mine.offset(t, us, half) && theirs.offset(peer(t), back, half2), "an offset on both sides");
    const double truth = peer(t) - t;
    std::printf("     offset wrong by %.0f us (at most %.0f), of the peer by %.0f\n", us - truth, half, back + truth);
    expect(std::fabs(us - truth) <= half + 50 && std::fabs(us - truth) > 2500, "wrong by the asymmetry, never by more than half the round trip");
    expect(std::fabs(us + back) < 100, "both sides by the same: the mean of both directions is right");
}

struct Still final : DeviceBackend {  // calls come from the test
    std::vector<std::string> outputs() override { return {"x"}; }
    bool open(const DeviceRequest&, Negotiated&) override { return true; }
    bool start(DeviceSink&) override { return true; }
    void stop() override {}
    void close() override {}
};
struct Noise final : DeviceSink {
    U f{};
    void started(double, int) noexcept override {}
    void fault(DeviceFault) noexcept override {}
    void capture(const float* const*, int, int) noexcept override {}
    void render(float* const* o, int, int n) noexcept override { for (int i = 0; i < n; ++i, ++f) o[0][i] = o[1][i] = trace::ident(3, f, 0.1f); }
};

static void tap() {
    static U now;
    Still still;
    Tap t(still, {nullptr, [](void*) noexcept -> U { return now; }});
    Noise sink;
    (void)t.start(sink);
    static_cast<DeviceSink&>(t).started(48000, 480);
    float l[480], r[480], in[480];
    float* outs[]{l, r};
    const float* ins[]{in};
    U taken = 0;
    bool same = true;
    const auto run = [&](int calls) {
        for (int k = 0; k < calls; ++k, now += 10000) {
            for (int i = 0; i < 480; ++i) in[i] = trace::ident(9, taken + U(i), 0.1f);
            taken += 480;
            t.capture(ins, 1, 480);
            const U f = sink.f;
            t.render(outs, 2, 480);
            for (int i = 0; i < 480; ++i) same &= l[i] == trace::ident(3, f + U(i), 0.1f) && r[i] == l[i];
        }
    };
    now = 1000000;
    Tap::Heard h;
    expect(!t.heard(0, 1, h), "nothing heard before the first callback");
    run(100);
    Snippet s;
    expect(!t.take(s), "no input unless it was asked for");
    t.ask();
    const U asked = taken, at = now;
    run(3);
    bool right = t.take(s) && s.at == at;
    for (std::size_t i = 0; i < Snippet::frames; ++i) right &= s.x[i] == trace::ident(9, asked + i, 0.1f);
    expect(right && !t.take(s), "a piece of the input, with the time of its first frame, once");
    expect(t.heard(1500000, 1600000, h) && h.at.front().second == 1500000 && h.at.size() == 11 && h.x.size() == 11 * 480, "the output of a given time");
    expect(h.x[485] == trace::ident(3, 50 * 480 + 485, 0.1f) && std::fabs(h.timeUs(485) - (1510000 + 5e6 / 48000)) < 0.01, "every frame of it with its time");
    run(400);
    expect(!t.heard(1500000, 1600000, h) && t.heard(now - 2000000, now, h), "what was overwritten is not given out as heard");
    expect(same, "the output passes unchanged");
}

// The whole way in virtual time: what one device takes in comes out of another
// one a known time later, whose clock shows something else.
static void known() {
    static U now;
    for (const auto& [block, late, ahead] : {std::tuple{64u, 611u, 0.0}, {128u, 1000u, 3.7e6}, {256u, 2307u, -2.9e6}, {441u, 24000u, 5e7}}) {
        Still x, y;
        Tap in(x, {nullptr, [](void*) noexcept -> U { return now; }});
        Tap out(y, {nullptr, [](void*) noexcept -> U { return now; }});
        struct Line final : DeviceSink {
            U f{}, late{};
            void started(double, int) noexcept override {}
            void fault(DeviceFault) noexcept override {}
            void capture(const float* const*, int, int) noexcept override {}
            void render(float* const* o, int, int n) noexcept override { for (int i = 0; i < n; ++i, ++f) o[0][i] = o[1][i] = f < late ? 0.f : trace::ident(5, f - late, 0.03f); }
        } from, to;
        to.late = late;
        (void)in.start(from);
        (void)out.start(to);
        float l[512], r[512], c[512];
        float* outs[]{l, r};
        const float* ins[]{c};
        Snippet s;
        bool have = false;
        U f = 0;
        for (double t = 6e7; f < 90000; f += block, t = 6e7 + double(f) * 1e6 / 48000) {
            for (unsigned i = 0; i < block; ++i) c[i] = trace::ident(5, f + i, 0.03f);
            if (f > 20000 && !have) in.ask();
            now = U(t);
            in.capture(ins, 1, int(block));
            have |= in.take(s);
            now = U(t + ahead);  // the listener's clock
            out.render(outs, 2, int(block));
        }
        const auto ms = have ? Meter::search(out, s, double(s.at) + ahead, 5000, 650000) : std::nullopt;
        std::printf("     block %u: %.3f ms, reported %.3f\n", block, late / 48.0, ms.value_or(-1));
        expect(ms && std::fabs(*ms - late / 48.0) < 0.03, "a known delay is reported to a sample");
        expect(!Meter::search(out, s, double(s.at) + ahead - 3e5, 5000, 100000), "none where the sound is not");
    }
}

int main() {
    finding();
    known();
    pieces();
    clocks();
    tap();
    std::printf("SUMMARY failures=%d\n", failures);
    return failures ? 1 : 0;
}
