// SPDX-License-Identifier: GPL-3.0-or-later
// BL-025: tools/PlayingQuality.hpp on signals and counters whose answer is
// known. No device, no engine, no time.
//
//   playing_quality_test ticks|listening|device
#include "PlayingQuality.hpp"

#include <functional>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
using playing::Frames;
using playing::Listening;
using playing::TickMeter;

static int failures = 0;
static void expect(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    failures += !ok;
}
using Sound = std::function<float(U)>;
static float sine(double hz, U f) { return float(0.1 * std::sin(2 * 3.14159265358979323846 * hz * double(f) / 48000)); }

struct Gap { U at, length; unsigned out, in; };  // frames; fades before and after (0: at once)
static std::vector<float> with(const Sound& s, U n, const std::vector<Gap>& gaps) {
    std::vector<float> v(n);
    for (U i = 0; i < n; ++i) {
        float x = s(i);
        for (const auto& g : gaps) {
            if (i >= g.at && i < g.at + g.length) x = 0;
            else if (g.out && i < g.at && i + g.out >= g.at) x *= float(g.at - i) / float(g.out);
            else if (g.in && i >= g.at + g.length && i < g.at + g.length + g.in) x *= float(i - g.at - g.length + 1) / float(g.in);
        }
        v[i] = x;
    }
    return v;
}
struct Count { U cuts, starts, silent; bool operator==(const Count& o) const { return cuts == o.cuts && starts == o.starts && silent == o.silent; } };
static Count meter(const std::vector<float>& v, const std::vector<unsigned>& sizes = {128}) {
    TickMeter m;
    std::size_t j = 0;
    for (std::size_t i = 0; i < v.size(); ++j) {
        const auto n = std::min<std::size_t>(sizes[j % sizes.size()], v.size() - i);
        m.push(&v[i], &v[i], n);
        i += n;
    }
    return {m.cuts(), m.starts(), m.silentFrames()};
}

static void ticks() {
    const std::pair<const char*, Sound> sounds[]{
        {"110 Hz", [](U f) { return sine(110, f + 109); }},  // cut away from its zero crossings
        {"1 kHz", [](U f) { return sine(1000, f + 7); }},
        {"noise", [](U f) { return trace::ident(7, f, 0.1f); }},
        {"soft noise", [](U f) { return trace::ident(7, f, 0.001f); }}};
    for (const auto& [name, s] : sounds) {
        const std::string n = std::string(name) + ": ";
        const auto is = [&](const Count& c, U cuts, U starts, U silent, const char* what) {
            std::printf("INFO %s%s: cuts %llu starts %llu silent %llu\n", n.c_str(), what, (unsigned long long)c.cuts, (unsigned long long)c.starts, (unsigned long long)c.silent);
            expect(c.cuts == cuts && c.starts == starts && c.silent + 2 >= silent && c.silent <= silent + 2, n + what);  // the sound may itself be 0 beside the gap
        };
        is(meter(with(s, 48000, {})), 0, 0, 0, "whole");
        is(meter(with(s, 48000, {{9600, 1308, 0, 0}})), 1, 1, 1308, "off and on at once");  // three periods of 110 Hz: the same phase again
        is(meter(with(s, 48000, {{9600, 1308, 0, 64}})), 1, 0, 1308, "off at once, on in 64 frames");
        is(meter(with(s, 48000, {{9600, 1308, 480, 64}})), 0, 0, 1308, "off in 10 ms, on in 64 frames");
        is(meter(with(s, 48000, {{9600, 1308, 0, 0}, {19200, 1308, 480, 64}, {28800, 1308, 0, 64}})), 2, 1, 3924, "three gaps");
        const auto v = with(s, 48000, {{9600, 1308, 0, 0}, {19200, 1308, 0, 64}});
        const auto whole = meter(v, {48000});
        expect(meter(v, {64}) == whole && meter(v, {1}) == whole && meter(v, {17, 480, 31, 1024}) == whole, n + "the same in callbacks of any size");
    }
    const Sound s = sounds[1].second;
    expect(meter(with(s, 9600, {{4800, 31, 0, 0}})) == Count{0, 0, 0}, "31 zeros are no silence");
    expect(meter(with(s, 9600, {{4800, 33, 0, 0}})).cuts == 1, "33 are");
    expect(meter(with([](U f) { return sine(1000, f + 7) * 1e-4f; }, 9600, {{4800, 480, 0, 0}})).cuts == 0, "below -80 dBFS nothing is heard");
    expect(meter(with([](U f) { return f < 4800 ? 0.f : sine(1000, f + 7); }, 9600, {})) == Count{0, 0, 4800}, "the first sound of all is no tick");
    expect(meter(with(s, 9600, {{4800, 480, 0, 0}, {5300, 480, 0, 0}})).cuts == 2, "a sound of 20 frames between two gaps breaks off too");
    TickMeter m;
    const auto v = with(s, 9600, {{4800, 480, 0, 0}});
    m.watch(false);
    m.push(v.data(), v.data(), v.size());
    expect(m.cuts() == 0 && m.starts() == 0 && m.silentFrames() == 0, "not watched: nothing counts");
    m.watch(true);
    m.push(v.data(), v.data(), v.size());
    expect(m.cuts() == 1 && m.starts() == 1 && m.silentFrames() == 480, "watched again");
    TickMeter side;
    const std::vector<float> none(9600, 0.f);
    side.push(v.data(), none.data(), v.size());
    expect(side.cuts() == 1 && side.silentFrames() == 480, "a sound on one side only");
}

static bool about(double a, double b) { return std::fabs(a - b) < 1e-6; }
static void listening() {
    Listening l;
    Frames f;
    const auto go = [&](int n, bool due, bool open, Frames each) {  // n steps of 1 ms
        for (int i = 0; i < n; ++i) {
            f.original += each.original; f.zeroed += each.zeroed; f.gap += each.gap; f.filled += each.filled; f.silent += each.silent; f.lostBlocks += each.lostBlocks;
            l.step(0.001, due, open, f);
        }
    };
    const Frames sound{48, 0, 0, 0, 0, 0}, away{0, 0, 48, 0, 48, 0};
    go(100, false, false, sound);
    expect(l.seconds() == 0 && std::isnan(l.originalPct(48000)), "before Recover nothing is heard, and that is not 0 %");
    go(50, true, true, away);
    expect(l.seconds() == 0, "it begins with the first sound");
    go(1000, true, true, sound);
    const double s0 = l.seconds();
    expect(s0 > 0.998 && s0 < 1.002 && about(l.originalPct(48000), 100) && about(l.cleanSeconds(), s0), "all of it original");
    go(10, true, true, {0, 48, 0, 40, 8, 1});
    go(20, true, true, {0, 0, 48, 12, 36, 0});
    go(970, true, true, sound);
    expect(l.frames().zeroed == 480 && l.frames().gap == 960 && l.frames().filled == 640 && l.frames().silent == 800 && l.frames().lostBlocks == 10, "lost blocks and gaps apart");
    expect(std::fabs(l.originalPct(48000) - 98.5) < 0.01 && about(l.cleanSeconds(), s0), "30 ms of 2 s are missing, filled or not; the longest clean time is the one before");
    go(1000, true, false, sound);  // locked: the stream plays, nobody hears it
    expect(std::fabs(l.lockedSeconds() - 0.999) < 1e-6 && std::fabs(l.originalPct(48000) - 100 * 1.971 / 3.0) < 0.05, "a locked output is time without the sender's sound");
    go(500, true, true, sound);
    const double before = l.seconds(), pct = l.originalPct(48000);
    go(1, false, true, sound);
    go(3000, false, false, away);
    expect(std::fabs(l.seconds() - before - 0.001) < 1e-6 && std::fabs(l.originalPct(48000) - pct) < 0.05, "after a Stop on purpose nothing counts");
    f = {};  // the slot has another participant: its counters begin again
    go(10, true, true, sound);
    expect(l.frames().original < U(1) << 40 && std::fabs(l.originalPct(48000) - pct) < 0.2, "counters that begin again are no huge number");
    playing::Breaks b;
    Outage o;
    for (const U n : {480u, 4800u, 960u}) { o.heard = true; o.frames = n; o.result = Outage::Result::resumed; b.add(o, 1.0 / 48); }
    o.result = Outage::Result::locked;
    b.add(o, 1.0 / 48);
    o.heard = false;
    b.add(o, 1.0 / 48);
    const auto t = playing::soundText(l, b, 48000);
    std::printf("INFO %s\n", t.c_str());
    expect(t.find(" interruptions=4 ") != std::string::npos && t.find(" back_ms_p50=20.0 back_ms_max=100.0 lasting_silences=1 ") != std::string::npos, "interruptions that came back and one that lasted");
    const auto none = playing::soundText(Listening{}, {}, 48000);
    expect(none.find("original_pct=unknown") != std::string::npos && none.find("back_ms_p50=unknown") != std::string::npos && none.find("nan") == std::string::npos, "not measured is unknown");
}

// The wrapper hands everything on and changes no sample.
struct Script final : DeviceBackend {
    DeviceSink* sink{};
    bool stopped{}, closed{};
    std::vector<std::string> outputs() override { return {"x"}; }
    bool open(const DeviceRequest&, Negotiated& a) override { a.rate = 48000; a.buffer = 64; a.outputs = 2; return true; }
    bool start(DeviceSink& s) override { sink = &s; return true; }
    void stop() override { stopped = true; }
    void close() override { closed = true; }
};
struct Session final : DeviceSink {
    double rate{};
    int captured{}, rendered{};
    U entry{};
    DeviceFault why{DeviceFault::none};
    void started(double r, int) noexcept override { rate = r; }
    void render(float* const* o, int ch, int n) noexcept override {
        ++rendered;
        if (o && ch >= 2 && o[0] && o[1]) for (int i = 0; i < n; ++i) { o[0][i] = sine(1000, U(i) + 7); o[1][i] = -o[0][i]; }
    }
    void fault(DeviceFault f) noexcept override { why = f; }
    void capture(const float* const*, int, int n) noexcept override { captured += n; }
    void entryTime(std::uint64_t us) noexcept override { entry = us; }
};
static void device() {
    Script d;
    Session s;
    playing::MeteredDevice m(d);
    Negotiated a;
    expect(m.outputs().size() == 1 && m.open({}, a) && a.buffer == 64 && m.start(s) && d.sink == &m, "open and start go through");
    float l[64], r[64];
    float* outs[]{l, r};
    float* half[]{l, nullptr};
    const float* ins[]{l};
    d.sink->started(48000, 64);
    d.sink->entryTime(5);
    d.sink->capture(ins, 1, 64);
    d.sink->render(outs, 2, 64);
    bool same = true;
    for (int i = 0; i < 64; ++i) same &= l[i] == sine(1000, U(i) + 7) && r[i] == -l[i];
    expect(s.rate == 48000 && s.entry == 5 && s.captured == 64 && s.rendered == 1 && same, "every call goes on, the samples as they were");
    d.sink->render(nullptr, 2, 64);
    d.sink->render(half, 2, 64);
    d.sink->render(outs, 1, 64);
    d.sink->render(outs, 2, 0);
    d.sink->render(outs, 2, -1);
    expect(s.rendered == 6, "a driver's bad buffers are for the session to judge, the meter does not touch them");
    d.sink->fault(DeviceFault::disconnected);
    m.stop();
    m.close();
    expect(s.why == DeviceFault::disconnected && d.stopped && d.closed, "fault, stop and close go through");
}

int main(int argc, char** argv) {
    const std::string s = argc > 1 ? argv[1] : "";
    if (s == "ticks") ticks();
    else if (s == "listening") listening();
    else if (s == "device") device();
    else return 2;
    std::printf("SUMMARY failures=%d\n", failures);
    return failures ? 1 : 0;
}
