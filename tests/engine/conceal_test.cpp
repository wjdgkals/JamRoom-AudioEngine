// SPDX-License-Identifier: GPL-3.0-or-later
// BL-014 (docs/CONCEAL_BL014.md): FrameQueue and Concealer without a network.
//   quality    synthetic instruments with 5 % of the blocks lost: the error
//              against the original, and its curvature (clicks), filled or not
//   drums      drums, cymbals and a kit with a band, the same way
//   callbacks  the same output for every callback size, holes at any offset
//   limits     length, level, silence, and a new participant
//   stereo     two sides, filled together (BL-015)
//   seams      a second hole right after the first one's seam (BL-039)
//   work       holes as often as a sender likes: bounded work in the callback (BL-033)
#include "P2Engine.hpp"

#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace jamroom::audio::p2;

namespace {
int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    failures += !ok;
}
constexpr double tau = 6.283185307179586;

// A string: harmonics, slightly stretched, the high ones shorter.
double pluck(double hz, double t, double stretch, double decay, int harmonics) {
    double v = 0;
    for (int h = 1; h <= harmonics; ++h) {
        const double f = hz * h * std::sqrt(1 + stretch * h * h);
        if (f > 18000) break;
        v += std::sin(tau * f * t + h) * std::pow(h, -1.2) * std::exp(-t * decay * (1 + 0.25 * h));
    }
    return v;
}
const char* const names[]{"clean guitar", "distorted guitar", "bass", "piano", "drums", "voice", "all"};
std::vector<float> instrument(int which, std::size_t frames) {
    std::vector<float> x(frames);
    std::mt19937 rng(7);
    double low = 0;
    const double notes[]{82.4, 110, 146.8, 196, 246.9, 329.6, 440, 220};
    for (std::size_t i = 0; i < frames; ++i) {
        const double at = double(i) / 48000, t = at - 0.5 * std::floor(at * 2), hz = notes[std::size_t(at * 2) % 8];
        const auto guitar = [&] { return 0.12 * pluck(hz, t, 5e-5, 2, 24); };
        const auto bass = [&] { return 0.2 * pluck(std::max(41.2, hz / 2), t, 2e-5, 1.5, 10); };
        const auto drums = [&] {
            const double w = double(rng()) / 2147483648.0 - 1;
            low += 0.5 * (w - low);
            return 0.2 * std::exp(-t * 25) * low + 0.3 * std::exp(-t * 12) * std::sin(tau * (55 * t + 3 * (1 - std::exp(-t * 30))));
        };
        const auto voice = [&] {
            const double phase = tau * hz * 1.5 * at + 0.8 * std::sin(tau * 5.5 * at);
            double v = 0;
            for (int h = 1; h < 20; ++h) {
                const double f = hz * 1.5 * h;
                v += (std::exp(-std::pow((f - 700) / 300, 2)) + 0.6 * std::exp(-std::pow((f - 1200) / 300, 2)) + 0.3 * std::exp(-std::pow((f - 2800) / 500, 2)) + 0.05 / h) * std::sin(h * phase);
            }
            return 0.12 * v;
        };
        double v = 0;
        switch (which) {
        case 0: v = guitar(); break;
        case 1: v = 0.18 * std::tanh(4 * pluck(hz, t, 5e-5, 2, 24) + 2 * pluck(hz * 1.5, t, 5e-5, 2, 24)); break;
        case 2: v = bass(); break;
        case 3: v = 0.08 * (pluck(hz * 2, t, 3e-4, 3, 20) + pluck(hz * 2.52, t, 3e-4, 3, 20) + pluck(hz * 3, t, 3e-4, 3, 20)); break;
        case 4: v = drums(); break;
        case 5: v = voice(); break;
        default: v = 0.5 * (guitar() + bass() + drums() + voice());
        }
        x[i] = float(v);
    }
    return x;
}

struct Lost { std::size_t from, to; };
// The device's side: blocks of `block` written one ahead, lost ranges as zeros
// at any offset, read in callbacks of `sizes`.
std::vector<float> play(const std::vector<float>& x, const std::vector<Lost>& lost, unsigned block, const std::vector<unsigned>& sizes, FrameQueue::Shape shape, U* filled = nullptr,
                        const std::function<bool(U)>& stopped = {}) {
    auto q = std::make_unique<FrameQueue>();
    q->reset(block);
    FrameQueue::Tail tail{};
    std::vector<float> z = x, y(x.size());
    for (const auto& l : lost) std::fill(z.begin() + long(l.from), z.begin() + long(l.to), 0.f);
    U written = 0;
    std::size_t pos = 0, l = 0;
    for (std::size_t k = 0; pos + 1024 <= x.size(); ++k) {
        const std::size_t n = sizes[k % sizes.size()];
        while (written * block < pos + n) {
            const std::size_t a = written * block, b = a + block;
            Holes holes{};
            while (l < lost.size() && lost[l].to <= a) ++l;
            for (std::size_t m = l; m < lost.size() && lost[m].from < b; ++m) holes.add(int(std::max(lost[m].from, a) - a), int(std::min(lost[m].to, b) - a));
            q->write(written, z.data() + a, !stopped || !stopped(written), 0, nullptr, Shortage::data, false, holes);
            ++written;
        }
        const auto r = q->read(pos, n, y.data() + pos, 0, &tail, shape);
        if (filled) *filled += r.concealed;
        pos += n;
    }
    return y;
}
std::vector<Lost> losses(std::size_t frames, unsigned block, unsigned offset, unsigned oneIn, unsigned seed) {  // block: the sender's
    std::vector<Lost> v;
    std::mt19937 rng(seed);
    for (std::size_t b = 4096 / block; (b + 2) * block < frames; ++b)
        if (rng() % oneIn == 0) {
            const std::size_t at = b * block + offset;
            if (!v.empty() && v.back().to == at) v.back().to += block;
            else v.push_back({at, at + block});
        }
    return v;
}

// Noise made as a drummer makes it. 0 kick, 1 snare, 2 hi-hat, 3 tom, 4 ride, 5 all, 6 with a band.
const char* const kitNames[]{"kick", "snare", "hi-hat", "tom", "ride", "drum kit", "drum kit and band"};
std::vector<float> kit(int which, std::size_t frames) {
    std::vector<float> x(frames), band(frames);
    if (which == 6)
        for (const int k : {0, 2, 5}) {
            const auto part = instrument(k, frames);
            for (std::size_t i = 0; i < frames; ++i) band[i] += part[i];
        }
    std::mt19937 rng(3);
    double low = 0, before = 0;
    for (std::size_t i = 0; i < frames; ++i) {
        const double at = double(i) / 48000, w = double(rng()) / 2147483648.0 - 1, high = w - before;
        before = w;
        low += 0.45 * (w - low);
        const auto since = [&](double every, double first) { return at < first ? 9.0 : at - first - every * std::floor((at - first) / every); };
        const auto wave = [](double turns) { return std::sin(tau * turns); };
        const auto kick = [&] { const double t = since(0.5, 0.01); return 0.4 * std::exp(-t * 10) * wave(50 * t + 3.5 * (1 - std::exp(-t * 35))) + 0.1 * std::exp(-t * 400) * w; };
        const auto snare = [&] { const double t = since(1, 0.51); return 0.15 * std::exp(-t * 22) * (wave(190 * t) + 0.6 * wave(331 * t)) + 0.22 * std::exp(-t * 16) * low; };
        const auto hat = [&] { return 0.06 * std::exp(-since(0.25, 0.01) * 50) * high + 0.05 * std::exp(-since(2, 1.76) * 8) * high; };
        const auto tom = [&] { const double t = since(0.5, 0.26); return 0.3 * std::exp(-t * 9) * wave(110 * t + 0.8 * (1 - std::exp(-t * 20))) + 0.05 * std::exp(-t * 200) * w; };
        const auto ride = [&] {
            const double t = since(0.5, 0.01);
            double v = 0;
            for (int k = 0; k < 14; ++k) v += wave((410 * std::pow(1.23, k) + 37 * (k * k % 7)) * t + 0.13 * k);
            return 0.015 * std::exp(-t * 3) * v + 0.02 * std::exp(-t * 4) * high;
        };
        double v = 0;
        switch (which) {
        case 0: v = kick(); break;
        case 1: v = snare(); break;
        case 2: v = hat(); break;
        case 3: v = tom(); break;
        case 4: v = ride(); break;
        case 5: v = kick() + snare() + hat(); break;
        default: v = 0.6 * (kick() + snare() + hat() + double(band[i]));
        }
        x[i] = float(v);
    }
    return x;
}

struct Errors { double error[2], curvature[2]; };  // over the signal, dB; 0: zeros, 1: filled
Errors compare(const std::vector<float>& x, unsigned block, std::initializer_list<unsigned> seeds, unsigned oneIn = 20) {
    double sig = 0, e[2]{}, c[2]{};
    for (const unsigned seed : seeds) {
        const auto lost = losses(x.size(), block, block / 3, oneIn, seed);
        const std::vector<float> y[2]{play(x, lost, block, {block}, {64, 0}), play(x, lost, block, {block}, {64, 480})};
        for (const auto& l : lost)
            for (std::size_t i = l.from; i < std::min(l.to + 64, x.size() - 1024); ++i) {
                sig += double(x[i]) * double(x[i]);
                for (int m = 0; m < 2; ++m) {
                    const auto err = [&](std::size_t j) { return double(y[m][j]) - double(x[j]); };
                    e[m] += err(i) * err(i);
                    const double b = err(i + 1) - 2 * err(i) + err(i - 1);
                    c[m] += b * b;
                }
            }
    }
    const auto db = [&](double v) { return 10 * std::log10(v / sig); };
    return {{db(e[0]), db(e[1])}, {db(c[0]), db(c[1])}};
}

// What cannot be predicted must not gain clicks or hiss by filling it. The error
// of cymbals is still up to 1.5 dB above that of zeros: the cross-fade takes
// from the originals, and nothing predicts them.
void drums() {
    std::printf("INFO drums: as in quality\n");
    for (int k = 0; k < 7; ++k) {
        const auto x = kit(k, 48000 * 8);
        for (const unsigned block : {64u, 128u, 256u})
            for (const unsigned oneIn : {20u, 4u}) {
                const auto r = compare(x, block, {9, 21}, oneIn);
                const std::string n = std::string(kitNames[k]) + ", " + std::to_string(block) + ", one in " + std::to_string(oneIn) + " lost";
                std::printf("INFO drums %-40s error %6.1f -> %6.1f, curvature %6.1f -> %6.1f\n", n.c_str(), r.error[0], r.error[1], r.curvature[0], r.curvature[1]);
                expect(r.curvature[1] < r.curvature[0] + 0.5, "drums: " + n + ": no more clicks and hiss than zeros");
                if (k == 2 || k == 4) expect(r.error[1] < r.error[0] + 2, "drums: " + n + ": not much farther from the original than zeros");
                else expect(r.error[1] < r.error[0] + 0.1, "drums: " + n + ": no farther from the original than zeros");
            }
    }
}

void quality() {
    std::printf("INFO quality: error over the signal in lost blocks and the 64 frames after, dB; the same for its curvature\n");
    for (const unsigned block : {64u, 128u, 256u})
        for (int k = 0; k < 7; ++k) {
            const auto x = instrument(k, 48000 * 6);
            const auto r = compare(x, block, {9});
            std::printf("INFO quality %3u %-16s error %6.1f -> %6.1f, curvature %6.1f -> %6.1f\n", block, names[k], r.error[0], r.error[1], r.curvature[0], r.curvature[1]);
            // Drums and a full mix cannot be predicted: no worse than zeros (0.75 dB: the cross-fade).
            const bool tonal = k < 4 || k == 5;
            expect(tonal ? r.error[1] < r.error[0] - 3 && r.curvature[1] < r.curvature[0] : r.error[1] < r.error[0] && r.curvature[1] < r.curvature[0] + 0.75,
                   std::string("quality: ") + names[k] + ", " + std::to_string(block) + (tonal ? ": at least 3 dB nearer to the original, fewer clicks" : ": nearer to the original than zeros"));
        }
}

void callbacks() {
    const std::vector<float> sounds[]{instrument(0, 48000 * 3), kit(1, 48000 * 3)};  // a long and a short cross-fade
    for (const bool snare : {false, true})
    for (const auto& [block, sent] : {std::pair<unsigned, unsigned>{64, 64}, {128, 128}, {256, 256}, {256, 64}, {64, 256}, {1024, 64}, {64, 16}, {256, 32}, {64, 8}})  // the last: more than one hole in 64 frames
        for (const unsigned offset : {0u, 1u, 37u, sent - 1}) {
            const auto& x = sounds[snare];
            const auto lost = losses(x.size(), sent, offset, 8, 3);
            const auto a = play(x, lost, block, {block}, {64, 480}), b = play(x, lost, block, {48, 160, 1, 333, 96}, {64, 480});
            const std::string n = std::string(snare ? "callbacks, snare: " : "callbacks: ") + std::to_string(block) + ", sender " + std::to_string(sent) + ", holes at +" + std::to_string(offset);
            const std::size_t end = x.size() - 2048;
            expect(std::equal(a.begin(), a.begin() + long(end), b.begin()), n + ": bit-identical for every callback size");
            // Untouched beyond the cross-fade.
            bool same = true;
            std::size_t l = 0;
            for (std::size_t i = 0; i < end; ++i) {
                while (l < lost.size() && lost[l].to + 64 <= i) ++l;
                if ((l == lost.size() || i < lost[l].from) && i >= 64) same &= a[i] == x[i];  // 64: the stream's own fade-in
            }
            expect(same, n + ": every other original frame is untouched");
        }
}

void limits() {
    const auto x = instrument(5, 48000 * 2);
    // One second of nothing, as lost blocks and as a stopped stream.
    for (const bool stop : {false, true}) {
        const std::size_t from = 256 * 100, to = from + 256 * 180;
        U filled = 0;
        const auto y = play(x, stop ? std::vector<Lost>{} : std::vector<Lost>{{from, to}}, 256, {128}, {64, 480}, &filled,
                            stop ? std::function<bool(U)>([&](U b) { return b >= from / 256 && b < to / 256; }) : std::function<bool(U)>{});
        const std::string n = stop ? "limits, stream stopped: " : "limits, blocks lost: ";
        float before = 0, during = 0, later = 0;
        for (std::size_t i = from - Concealer::maxLag; i < from; ++i) before = std::max(before, std::fabs(x[i]));
        for (std::size_t i = from; i < from + 480; ++i) during = std::max(during, std::fabs(y[i]));
        for (std::size_t i = from + 480; i < to; ++i) later = std::max(later, std::fabs(y[i]));
        expect(filled == 480 && during > 0 && later == 0, n + "480 frames filled, then zeros");
        expect(during <= before, n + "never louder than what was heard before");
        bool ramp = true;
        for (std::size_t i = 0; i < 64; ++i) ramp &= std::fabs(y[to + i] - x[to + i] * float(i + 1) / 64.f) < 1e-6f;
        expect(ramp && y[to + 64] == x[to + 64], n + "the return fades in over 64 frames");
    }
    // Silence and a stream that never played make no sound.
    {
        const std::vector<float> none(48000, 0.f);
        const auto y = play(none, {{9000, 9256}, {20000, 20512}}, 256, {256}, {64, 480});
        expect(std::all_of(y.begin(), y.end(), [](float v) { return v == 0; }), "limits: silence stays silent");
        const auto z = play(x, {}, 256, {256}, {64, 480}, nullptr, [](U b) { return b < 50; });
        expect(std::all_of(z.begin(), z.begin() + 50 * 256, [](float v) { return v == 0; }), "limits: nothing before a stream has played");
    }
    // A sample that is no number stays where it is: it neither spreads nor
    // takes the originals after it.
    for (const float bad : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        auto b = instrument(0, 48000);
        const auto lost = losses(b.size(), 64, 0, 2, 5);
        std::size_t put = 0, seen = 0;
        for (std::size_t k = 0; k < lost.size(); k += 7) b[lost[k].from - 1] = bad;
        for (std::size_t i = 0; i < b.size() - 2048; ++i) {
            bool gone = false;
            for (const auto& l : lost) gone |= i >= l.from && i < l.to;
            put += !std::isfinite(b[i]) && !gone;
        }
        const auto y = play(b, lost, 64, {64}, {64, 480});
        for (std::size_t i = 0; i < y.size() - 2048; ++i) seen += !std::isfinite(y[i]);
        expect(put > 10 && seen <= put, "limits: a non-finite sample does not spread");
    }
    // Numbers far out of range (another process or the network) do not overflow
    // into something that is no number, and later sound is repeated as ever.
    {
        auto b = instrument(0, 48000);
        for (std::size_t i = 20000; i < 20200; ++i) b[i] = i % 3 ? 3e38f : -3e38f;
        const auto y = play(b, losses(b.size(), 64, 0, 4, 5), 64, {64}, {64, 480});
        expect(std::all_of(y.begin(), y.end(), [](float v) { return std::isfinite(v); }), "limits: enormous samples stay numbers");
    }
    // A stream whose first blocks are lost counts as heard, filled or not.
    for (const unsigned conceal : {0u, 480u}) {
        auto q = std::make_unique<FrameQueue>();
        q->reset(64);
        FrameQueue::Tail tail{};
        std::vector<float> none(64, 0.f), out(64);
        Holes all{};
        all.add(0, 64);
        q->write(0, none.data(), true, 0, nullptr, Shortage::data, true, all);
        (void)q->read(0, 64, out.data(), 0, &tail, {64, conceal});
        const auto r = q->read(64, 64, out.data(), 0, &tail, {64, conceal});
        expect(tail.has && r.gapAt == 64, "limits: a gap right after a stream's first, lost block is recorded, conceal " + std::to_string(conceal));
    }
    // Never louder than it was played: a sound that was over before the fade-in
    // let it through does not come back in full.
    {
        std::vector<float> hit(64 * 40, 0.f);
        const std::size_t at = 64 * 20;
        for (std::size_t i = 0; i < 64; ++i) hit[at + i] = float(0.5 * std::exp(-double(i) / 6) * std::cos(double(i)));
        const auto y = play(hit, {}, 64, {64}, {64, 480}, nullptr, [&](U b) { return b == 21 || (b >= 10 && b < 20); });
        float played = 0, filled = 0;
        for (std::size_t i = at; i < at + 64; ++i) played = std::max(played, std::fabs(y[i]));
        for (std::size_t i = at + 64; i < at + 128; ++i) filled = std::max(filled, std::fabs(y[i]));
        std::printf("INFO limits: played %.4f after a fade-in, filled %.4f\n", double(played), double(filled));
        expect(played > 0 && filled <= played, "limits: not louder than it was heard");
    }
    // Another stream of the sender, without a gap in between: the old one is
    // not used, not even for the cross-fade. And no fill where it is muted.
    for (const bool muted : {false, true}) {
        auto q = std::make_unique<FrameQueue>();
        q->reset(64);
        FrameQueue::Tail tail{};
        std::vector<float> loud(64, 0.4f), none(64, 0.f), out(64);
        std::vector<std::uint8_t> mute(64, FrameQueue::mute);
        Holes all{};
        all.add(0, 64);
        std::size_t filled = 0;
        float peak = 0;
        for (U b = 0; b < 40; ++b) {
            const bool lost = b >= 30 && b < 32;
            q->write(b, lost ? none.data() : loud.data(), true, 0, nullptr, Shortage::data, lost, lost ? all : Holes{}, !muted && b >= 30 ? 1 : 0);
            const auto r = q->read(b * 64, 64, out.data(), 0, &tail, {64, 480, muted ? mute.data() : nullptr});
            filled += r.concealed;
            for (float v : out) if (lost) peak = std::max(peak, std::fabs(v));
        }
        expect(filled == 0 && peak == 0, muted ? "limits: muted frames are not filled" : "limits: nothing of the sender's stream before this one");
    }
    // Never louder than what was played, also where only a part of it repeats:
    // a dip that comes back in waves that do not (found by review).
    {
        std::mt19937 rng(1);
        unsigned louder = 0;
        for (int k = 0; k < 3000; ++k) {
            const int period = 100 + int(rng() % 300), width = 10 + int(rng() % 40), dip = 1 + int(rng() % 5), flat = 20 + int(rng() % 20);
            Concealer c;
            float from = 0.4f, to = from, v = 0;
            for (int i = 0, left = 0; i < 2400; ++i) {
                const int at = i % period;
                if (left-- <= 0) { from = to; to = rng() & 1 ? 0.4f : -0.4f; left = width; }
                v = from + (to - from) * Concealer::bend(1 - float(left) / float(width));
                if (at < 2 * flat + dip) v = at >= flat && at < flat + dip ? -0.4f : 0.4f;
                if (at == 2 * flat + dip) { from = to = 0.4f; left = 0; }
                c.original(v);
            }
            float peak = 0;
            c.begin(480, v);
            while (c.active()) peak = std::max(peak, std::fabs(c.next()));
            louder += peak > 0.4f;
        }
        expect(louder == 0, "limits: never louder than what was played, whatever repeats");
    }
    // The cross-fade back is long for a tone and short in noise, but not when
    // nothing was heard of the fill or the hole was longer than 10 ms.
    {
        std::mt19937 rng(2);
        for (const bool noise : {false, true}) {
            const auto after = [&](unsigned gone, bool heard) {
                Concealer c;
                for (int i = 0; i < 4000; ++i) c.original(noise ? float(rng() % 2000) / 5000.f - 0.2f : float(0.4 * std::sin(tau * 200 * i / 48000)));
                c.begin(480, 0);
                if (!heard) c.stop();
                c.missing(gone, 0);
                return c.fade();
            };
            const unsigned shortest = noise ? Concealer::quick : Concealer::join;
            expect(after(64, true) == shortest && after(480, true) == shortest, noise ? "limits: a short cross-fade in noise" : "limits: a tone keeps the long cross-fade");
            expect(after(64, false) == Concealer::join && after(481, true) == Concealer::join, "limits: the long one after a muted or a long hole");
        }
    }
    // Only what the sender's stream gave goes into it, for as long as it was
    // played, and for no longer than 10 ms at once (APR-006).
    {
        std::vector<float> tone(4000);
        for (std::size_t i = 0; i < tone.size(); ++i) tone[i] = float(0.4 * std::sin(tau * 200 * double(i) / 48000));
        const auto fill = [](Concealer& c, unsigned n, float last) {
            unsigned frames = 0;
            c.begin(n, last);
            while (c.active()) { (void)c.next(); ++frames; }
            c.missing(n, frames);
            return frames;
        };
        Concealer c;
        expect(fill(c, 480, 0) == 0, "limits: nothing played, nothing filled");
        const auto play = [&c](const std::vector<float>& from, std::size_t n) { for (std::size_t i = 0; i < n; ++i) c.original(from[i]); };
        play(tone, 100);
        expect(fill(c, 480, tone[99]) == 100, "limits: never more filled than was played");
        play(tone, 4000);
        expect(fill(c, 5000, tone[3999]) == Concealer::longest, "limits: at most 480 frames at once");
        U total = 0;
        for (int i = 0; i < 1000; ++i) { play(tone, 16); total += fill(c, 480, tone[15]); }
        expect(total <= 16 * 1000, "limits: a stream that flaps gets one filled frame for each original one");
        play(tone, 4000);
        c.reset();
        expect(fill(c, 480, 0) == 0, "limits: nothing is left after a reset");
        // After the stream has stopped, an old cycle does not come back.
        play(tone, 4000);
        (void)fill(c, 480, tone[3999]);
        c.returned();
        const std::vector<float> quiet(64, 0.f);
        play(quiet, quiet.size());
        c.begin(480, 0);
        float peak = 0;
        while (c.active()) peak = std::max(peak, std::fabs(c.next()));
        expect(peak == 0, "limits: what was played before an interruption is not used after it");
    }
}

// BL-015. Lost ranges of a stream with two sides, read in callbacks of `size`.
struct Sides { std::vector<float> left, right; U filled{}; bool stereo{true}; };
Sides playSides(const std::vector<float>& l, const std::vector<float>& r, const std::vector<Lost>& lost, unsigned block, unsigned size, FrameQueue::Shape shape) {
    auto q = std::make_unique<FrameQueue>();
    q->reset(block);
    auto tail = std::make_unique<FrameQueue::Tail>();
    std::vector<float> a = l, b = r;
    for (const auto& x : lost) { std::fill(a.begin() + long(x.from), a.begin() + long(x.to), 0.f); std::fill(b.begin() + long(x.from), b.begin() + long(x.to), 0.f); }
    Sides y;
    y.left.resize(l.size());
    y.right.resize(l.size());
    U written = 0;
    for (std::size_t pos = 0; pos + 1024 <= l.size(); pos += size) {
        while (written * block < pos + size) {
            const std::size_t at = written * block, end = at + block;
            Holes holes{};
            for (const auto& x : lost) if (x.from < end && x.to > at) holes.add(int(std::max(x.from, at) - at), int(std::min(x.to, end) - at));
            q->write(written++, a.data() + at, true, 0, nullptr, Shortage::data, false, holes, 1, b.data() + at);
        }
        const auto res = q->read(pos, size, y.left.data() + pos, 0, tail.get(), shape, y.right.data() + pos);
        y.filled += res.concealed;
        y.stereo &= res.stereo;
    }
    return y;
}
// BL-039: a fill is no louder than what the device was given of the sound
// before it. Where the fill before and the originals after it cancel out in the
// cross-fade, that is less than the originals alone. Waves that grow and turn
// over, so that the loudest of them is in a cross-fade.
void seams() {
    constexpr std::size_t rounds = 400, each = 4096;
    for (const unsigned block : {48u, 64u, 128u}) {
        const std::size_t first = 2048 / block * block;
        std::vector<float> x(rounds * each), right(rounds * each);
        std::vector<Lost> lost;
        std::mt19937 rng(block);
        for (std::size_t k = 0; k < rounds; ++k) {
            const double hz = 100 + double(rng() % 400), turn = double(rng() % 628) / 100, grow = 1.5 + double(rng() % 40) / 10;
            const std::size_t at = k * each / block * block + first, back = at + block * (1 + rng() % 2), again = back + block;
            for (std::size_t i = 0; i < again - k * each; ++i) {
                const std::size_t f = k * each + i;
                const double t = tau * hz * double(i) / 48000;
                x[f] = float(f < at ? 0.08 * std::sin(t) : 0.08 * grow * std::sin(t + turn));
                right[f] = float(f < at ? 0.06 * std::sin(1.5 * t) : 0.06 * grow * std::sin(1.5 * t - turn));
            }
            lost.push_back({at, back});
            lost.push_back({again, again + 480});
        }
        const Sides y = playSides(x, right, lost, block, 64, {64, 480});
        const auto mono = play(x, lost, block, {64}, {64, 480});
        unsigned holes = 0, louder = 0, softer = 0;
        float worst = 0;
        const std::vector<float>* const outputs[]{&mono, &y.left, &y.right};
        for (const auto* out : outputs)
            for (std::size_t k = 1; k + 2 < lost.size(); k += 2) {
                float before = 0, during = 0, sent = 0;
                for (std::size_t i = lost[k].from - Concealer::memory; i < lost[k].from; ++i) before = std::max(before, std::fabs((*out)[i]));
                for (std::size_t i = lost[k].from; i < lost[k].to; ++i) during = std::max(during, std::fabs((*out)[i]));
                for (std::size_t i = lost[k - 1].to; i < lost[k].from; ++i) sent = std::max(sent, std::fabs((out == &y.right ? right : x)[i]) * std::min(1.f, float(i - lost[k - 1].to + 1) / 64.f));
                ++holes;
                softer += before < 0.98f * sent;  // the seam did take something away
                louder += during > before;
                worst = std::max(worst, during / before);
            }
        std::printf("INFO seams %u: %u of %u fills louder than what was heard, at most %.3f times; %u seams cancelled\n", block, louder, holes, double(worst), softer);
        expect(louder == 0 && (block > Concealer::join || softer > 20), "seams: no louder than the device was given, blocks of " + std::to_string(block));
    }
}

void stereo() {
    const std::size_t frames = 48000 * 4;
    const auto one = instrument(0, frames), other = instrument(5, frames), beat = kit(5, frames);
    const std::vector<float> none(frames, 0.f);
    std::vector<float> minus(frames), faint(frames);
    for (std::size_t i = 0; i < frames; ++i) { minus[i] = -one[i]; faint[i] = other[i] / 16; }
    for (const unsigned block : {64u, 256u}) {
        const std::string n = "stereo " + std::to_string(block) + ": ";
        const auto lost = losses(frames, block, block / 3, 20, 5);
        const auto mono = [&](const std::vector<float>& x) { return play(x, lost, block, {block}, {64, 480}); };
        const auto error = [&](const std::vector<float>& x, const std::vector<float>& y) {
            double e = 0, s = 1e-12;
            for (const auto& l : lost) for (std::size_t i = l.from; i < std::min(l.to + 64, frames - 1024); ++i) { e += (double(y[i]) - double(x[i])) * (double(y[i]) - double(x[i])); s += double(x[i]) * double(x[i]); }
            return 10 * std::log10(e / s);
        };
        // One sound on both sides, in phase or not, and on one side alone: as in mono.
        const auto same = playSides(one, one, lost, block, block, {64, 480});
        expect(same.stereo && same.filled > 0 && same.left == same.right && same.left == mono(one), n + "the same sound on both sides is filled as in mono");
        const auto apart = playSides(one, minus, lost, block, block, {64, 480});
        bool opposite = true;
        for (std::size_t i = 0; i < frames; ++i) opposite &= apart.right[i] == -apart.left[i];
        expect(opposite && apart.left == mono(one), n + "out of phase it stays out of phase");
        for (const bool right : {false, true}) {
            const auto x = right ? playSides(none, beat, lost, block, block, {64, 480}) : playSides(beat, none, lost, block, block, {64, 480});
            expect((right ? x.left : x.right) == none && (right ? x.right : x.left) == mono(beat), n + (right ? "left" : "right") + " silent: exactly silent, the other as in mono");
        }
        // Two sounds: neither is farther from its original than silence is.
        for (const auto* second : std::initializer_list<const std::vector<float>*>{&other, &faint, &beat}) {
            const auto x = playSides(one, *second, lost, block, block, {64, 480}), y = playSides(one, *second, lost, block, block, {64, 0});
            const double l = error(one, x.left), r = error(*second, x.right), l0 = error(one, y.left), r0 = error(*second, y.right);
            const std::string what = n + (second == &beat ? "guitar and drums" : second == &faint ? "guitar and a quiet voice" : "guitar and voice");
            std::printf("INFO %s: error left %.1f (silence %.1f), right %.1f (%.1f) dB\n", what.c_str(), l, l0, r, r0);
            expect(l < l0 && r < r0 + 0.5, what + ": no farther from the originals than silence");
        }
        // In other callbacks the same.
        const auto cut = playSides(one, other, lost, block, 96, {64, 480}), whole = playSides(one, other, lost, block, block, {64, 480});
        const auto until = [&](const std::vector<float>& v) { return std::vector<float>(v.begin(), v.end() - 2048); };
        expect(until(cut.left) == until(whole.left) && until(cut.right) == until(whole.right), n + "whatever the callbacks");
    }
    // APR-006: where the hold's budget is gone (mute), neither side goes on; and
    // after forget() (Stop, fault, another participant) nothing of either is left.
    for (const bool muted : {false, true}) {
        auto q = std::make_unique<FrameQueue>();
        q->reset(64);
        auto tail = std::make_unique<FrameQueue::Tail>();
        std::vector<float> l(64), r(64);
        std::vector<std::uint8_t> marks(64);
        double fill[2]{}, after[2]{};
        for (U b = 0; b < 60; ++b) {
            const std::size_t at = 48000 + std::size_t(b) * 64;
            (void)q->write(b, one.data() + at, b < 50, 0, nullptr, Shortage::data, false, Holes{}, 1, b < 50 ? other.data() + at : nullptr);
            std::fill(marks.begin(), marks.end(), std::uint8_t(b == 51 && muted ? FrameQueue::mute : 0));
            if (b == 52 && !muted) tail->forget();
            (void)q->read(b * 64, 64, l.data(), 0, tail.get(), {64, 480, marks.data()}, r.data());
            for (std::size_t i = 0; i < 64; ++i) {
                if (b == 50) { fill[0] += std::fabs(l[i]); fill[1] += std::fabs(r[i]); }
                if (b >= (muted ? 51u : 52u)) { after[0] += std::fabs(l[i]); after[1] += std::fabs(r[i]); }
            }
        }
        expect(fill[0] > 0 && fill[1] > 0 && after[0] == 0 && after[1] == 0, muted ? "stereo: a muted fill ends on both sides" : "stereo: a forgotten one, too");
    }
    // A stream of one kind after one of the other, within one callback, a hole
    // in each: the right side is that of the frame it stands beside.
    for (const bool first : {false, true})
        for (const unsigned conceal : {0u, 480u}) {
            auto q = std::make_unique<FrameQueue>();
            q->reset(64);
            auto tail = std::make_unique<FrameQueue::Tail>();
            const std::string n = std::string("stereo, ") + (first ? "then mono" : "after mono") + (conceal ? ", filled: " : ": ");
            std::vector<float> l(1024), r(1024, 7.f);
            bool good = true, told = true;
            for (U b = 0; b < 32; ++b) {
                const bool two = (b < 9) == first, there = b != 5 && b != 14;
                const std::vector<float> x(64, 0.1f), y(64, -0.2f);
                (void)q->write(b, x.data(), there, 0, nullptr, Shortage::data, false, Holes{}, b < 9 ? 1u : 2u, two && there ? y.data() : nullptr);
                if (b % 8 != 7) continue;
                const auto res = q->read((b - 7) * 64, 512, l.data(), 0, tail.get(), {64, conceal}, r.data());
                told &= res.stereo == (b == 15 || (b < 9) == first);
                for (unsigned i = 0; i < 512; ++i) {
                    const U at = b - 7 + i / 64;
                    const float right = res.stereo ? r[i] : l[i], want = (at < 9) == first ? -2 * l[i] : l[i];
                    good &= std::fabs(right - want) < 1e-6f && std::fabs(l[i]) <= 0.1f + 1e-6f;
                }
            }
            expect(told, n + "stereo is told of a callback that has any");
            expect(good, n + "each frame has its own right side");
        }
}

// BL-033. What a hole costs is a search; how many there are in a callback must
// not be up to the sender. `length` of every `every` frames lost.
void work() {
    const std::size_t frames = 48000 * 2;
    const auto x = instrument(0, frames), other = instrument(5, frames);
    for (const unsigned block : {64u, 256u})
        for (const auto& [every, length] : {std::pair<unsigned, unsigned>{8, 3}, {32, 18}, {63, 34}, {64, 34}, {128, 66}})
            for (const bool two : {false, true}) {
                std::vector<float> first;
                for (const unsigned size : {16u, 64u, 256u, 1024u}) {
                    auto q = std::make_unique<FrameQueue>();
                    q->reset(block, FrameQueue::slots);  // 1024 frames of the smallest
                    auto tail = std::make_unique<FrameQueue::Tail>();
                    std::vector<float> l(block), r(block), a(frames), b(frames);
                    std::size_t most = 0, searches = 0, filled = 0, gone = 0;
                    bool lengthened = false;
                    U written = 0;
                    for (std::size_t pos = 0; pos + 2048 <= frames; pos += size) {
                        for (; written * block < pos + size; ++written) {
                            Holes holes{};
                            const std::size_t at = written * block;
                            for (std::size_t i = 0; i < block; ++i) {
                                const bool lost = at + i >= 4096 && (at + i) % every < length;
                                l[i] = lost ? 0.f : x[at + i];
                                r[i] = lost ? 0.f : other[at + i];
                                gone += lost;
                                if (!lost) continue;
                                if (holes.n && holes.at[holes.n - 1].to == i) ++holes.at[holes.n - 1].to;
                                else holes.add(int(i), int(i) + 1);
                            }
                            (void)q->write(written, l.data(), true, 0, nullptr, Shortage::data, false, holes, 1, two ? r.data() : nullptr);
                        }
                        const auto res = q->read(pos, size, a.data() + pos, 0, tail.get(), {64, 480}, b.data() + pos);
                        most = std::max(most, res.searches);
                        lengthened |= res.searches > (size + 63) / 64;
                        searches += res.searches;
                        filled += res.concealed;
                    }
                    const std::string n = "work: " + std::to_string(length) + " of " + std::to_string(every) + " frames lost, " + std::to_string(block) + (two ? " stereo" : "") + ", callback " + std::to_string(size);
                    std::printf("INFO %s: at most %zu searches in a callback, %zu in all, %zu of %zu frames filled\n", n.c_str(), most, searches, filled, gone);
                    expect(!lengthened && searches > 0, n + ": one search in 64 frames at most");
                    if (every >= 64) expect(searches + 1 >= (frames - 4096 - 2048) / every - size / every, n + ": holes 64 frames apart have a search each");
                    a.resize(frames - 2048);
                    b.resize(frames - 2048);
                    a.insert(a.end(), b.begin(), b.end());
                    if (first.empty()) first = a;
                    // The last callbacks reach different ends.
                    expect(std::equal(first.begin(), first.begin() + long(frames - 4096), a.begin()) &&
                               std::equal(first.begin() + long(frames - 2048), first.end() - 2048, a.begin() + long(frames - 2048)), n + ": the same sound");
                }
            }
    // What is heard of the short ones: no louder than the sound was, never over
    // more than 64 frames.
    for (const unsigned block : {64u, 256u}) {
        std::vector<Lost> lost;
        for (std::size_t i = 8192; i + 4096 < frames; i += 1000) { lost.push_back({i, i + 8}); lost.push_back({i + 20, i + 600}); }
        U filled = 0;
        const auto y = play(x, lost, block, {block}, {64, 480}, &filled);
        bool quiet = true, silent = true, step = false;
        for (std::size_t k = 1; k < lost.size(); k += 2) {
            const std::size_t from = lost[k].from;
            float peak = 0;
            for (std::size_t i = from - 1200; i < from; ++i) peak = std::max(peak, std::fabs(y[i]));
            // It begins where the sound was, and goes nowhere from there but down.
            step |= std::fabs(y[from] - y[from - 1]) > 0.05f * std::fabs(y[from - 1]) + 1e-6f;
            for (std::size_t i = from; i < from + 64; ++i) {
                step |= std::fabs(y[i]) > std::fabs(y[i - 1]) + 1e-6f;
                quiet &= std::fabs(y[i]) <= peak;
            }
            for (std::size_t i = from + 64; i < lost[k].to; ++i) silent &= y[i] == 0.f;
        }
        expect(filled == lost.size() / 2 * (8 + 64), "work: a second hole soon after is left within 64 frames, " + std::to_string(block));
        expect(quiet && silent && !step, "work: without a step and never louder, then silent, " + std::to_string(block));
    }
    {
        Concealer c;
        for (std::size_t i = 0; i < 4000; ++i) c.original(x[i]);
        c.brief(480, std::numeric_limits<float>::quiet_NaN());
        bool none = true;
        while (c.active()) none &= c.next() == 0.f;
        c.brief(480, x[3999]);
        c.reset();
        expect(none && !c.active() && c.next() == 0.f, "work: no number spreads from it, nothing is left after a reset");
        c.brief(480, 0.4f);
        expect(!c.active(), "work: nothing played, nothing filled");
        // How to come back was found out for another sound: not after a reset.
        std::mt19937 rng(2);
        for (int i = 0; i < 4000; ++i) c.original(float(rng() % 2000) / 5000.f - 0.2f);
        c.begin(480, 0);
        const unsigned noisy = c.fade();
        c.reset();
        for (int i = 0; i < 100; ++i) c.original(x[std::size_t(i)]);
        c.brief(480, x[99]);
        expect(noisy == Concealer::quick && c.active() && c.fade() == Concealer::join, "work: another stream is not cross-faded as the one before");
    }
    // The right side has its own sound in a short fill, too.
    {
        std::vector<float> right(frames);
        for (std::size_t i = 0; i < frames; ++i) right[i] = -x[i];
        const auto y = playSides(x, right, losses(frames, 16, 5, 3, 4), 64, 64, {64, 480});
        bool apart = y.stereo && y.filled > 0;
        for (std::size_t i = 0; i < frames; ++i) apart &= y.right[i] == -y.left[i];
        expect(apart, "work: both sides are filled together, each from its own");
    }
    // Neither another stream nor a device that jumps on is a way around it.
    {
        auto q = std::make_unique<FrameQueue>();
        q->reset(64);
        auto tail = std::make_unique<FrameQueue::Tail>();
        std::vector<float> out(16);
        std::size_t searches = 0;
        const FrameQueue::Shape shape{64, 480};
        for (U b = 0; b < 8; ++b) {
            Holes holes{};
            if (b == 7) holes.add(0, 4);
            (void)q->write(b, x.data() + b * 64, true, 0, nullptr, Shortage::data, false, holes);
        }
        for (U pos = 0; pos < 7 * 64 + 16; pos += 16) searches += q->read(pos, 16, out.data(), 0, tail.get(), shape).searches;
        const unsigned since = tail->searched;
        tail->forget();
        const bool kept = searches == 1 && since == 16 && tail->searched == since;
        (void)q->read(7 * 64 + 16, 16, out.data(), 0, tail.get(), shape);
        FrameQueue::jump(*tail, shape);
        expect(kept && tail->missing && tail->fill.active() && tail->searched == 32, "work: no other way to a search within 64 frames");
    }
}
}  // namespace

int main(int argc, char** argv) {
    const std::string s = argc > 1 ? argv[1] : "";
    if (s == "quality" || s.empty()) quality();
    if (s == "drums" || s.empty()) drums();
    if (s == "callbacks" || s.empty()) callbacks();
    if (s == "limits" || s.empty()) limits();
    if (s == "stereo" || s.empty()) stereo();
    if (s == "seams" || s.empty()) seams();
    if (s == "work" || s.empty()) work();
    std::printf("SUMMARY failures=%d\n", failures);
    return failures ? 1 : 0;
}
