// SPDX-License-Identifier: GPL-3.0-or-later
// BL-016 (docs/RESAMPLER_BL016.md): the sink's resampler alone, against AOO's own.
//   same       what can be read and written is the same at every step (rates up to its own)
//   response   level and error of a sine, 100 Hz to 20 kHz, 1 to 200 ppm
//   copy       equal clocks: the same samples, 7 frames later
//   channels   each channel as if it were alone; nothing old after clear()
//   edge       another rate, any block size: a read is never out of reach (BL-035), every sample lies on the straight line
//              between two of the sender's (BL-034), also at the end of what has come
//   cost       time per block (report only)
#include "JamroomResampler.hpp"

#include <chrono>
#include <cstdio>
#include <random>
#include <string>

namespace {
int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    failures += !ok;
}
constexpr double pi = 3.14159265358979323846;
constexpr int late = jamroom::SincTable::delay;

struct Pair {
    aoo::dynamic_resampler own;
    jamroom::Resampler sinc;
    Pair(int from, int to, int channels) {
        own.setup(from, to, 48000, 48000, channels);
        sinc.setup(from, to, 48000, 48000, channels, true);
    }
};

void same() {
    std::mt19937 rng(7);
    for (int channels : {1, 2, 3, 8})
        for (auto [from, to] : {std::pair{256, 256}, {128, 128}, {64, 64}, {64, 256}, {256, 64}, {441, 256}, {4096, 256}, {2, 64}}) {
            Pair p(from, to, channels);
            jamroom::Resampler off;
            off.setup(from, to, 48000, 48000, channels, false);
            std::vector<float> in(std::size_t(from * channels)), a(std::size_t(to * channels)), b = a, c = a;
            bool ok = true, exact = true;
            long reads = 0, in_ = 0;
            double at = 0;  // where the next read begins, in frames of the sender
            // AOO's ring ends within a frame for these: its channels change places (`edge`).
            const bool whole = int(std::max(from, to) * channels * 2.5) % channels == 0;
            for (int step = 0; step < 20000; ++step) {
                // Rates as the time filters give them, now and then equal or far off.
                const double off1 = step % 50 == 0 ? 0 : double(int(rng() % 4001) - 2000) * 1e-6;
                const double to2 = step % 997 == 0 ? 52000.0 : 48000.0 * (1 + off1);
                p.own.update(48000.0, to2);
                p.sinc.update(48000.0, to2);
                off.update(48000.0, to2);
                const auto equal = [&] {
                    return p.own.read_available() == p.sinc.read_available() && p.own.write_available() == p.sinc.write_available() &&
                           p.own.read_available() == off.read_available() && p.own.write_available() == off.write_available();
                };
                ok = ok && equal();
                while (p.own.read_available() < to * channels && p.own.write_available() >= from * channels) {
                    for (auto& v : in) v = float(int(rng() % 2001) - 1000) * 1e-3f;
                    p.own.write(in.data(), from * channels);
                    p.sinc.write(in.data(), from * channels);
                    off.write(in.data(), from * channels);
                    in_ += from;
                    ok = ok && equal();
                }
                if (p.own.read_available() >= to * channels) {
                    p.own.read(a.data(), to * channels);
                    p.sinc.read(b.data(), to * channels);
                    off.read(c.data(), to * channels);
                    for (int i = 0; i < to; ++i) {
                        // Between the last frame and the next: BL-034, see `edge`.
                        const bool ahead = at > double(in_ - 1) + 1e-9;
                        for (int ch = 0; ch < channels && whole && !ahead; ++ch) exact = exact && std::fabs(a[std::size_t(i * channels + ch)] - c[std::size_t(i * channels + ch)]) <= 1e-6f;
                        at += 48000.0 / to2;
                    }
                    ++reads;
                }
                ok = ok && equal();
                if (step % 5000 == 4999) { p.own.clear(); p.sinc.clear(); off.clear(); at = 0; in_ = 0; }
            }
            const std::string n = std::to_string(channels) + " ch, " + std::to_string(from) + " to " + std::to_string(to);
            // A slower sender, read one frame later: counted the same.
            aoo::dynamic_resampler own;
            own.setup(from, to, 44100, 48000, channels);
            off.setup(from, to, 44100, 48000, channels, false);
            for (int step = 0; step < 5000; ++step) {
                const double sr = 48000.0 * (1 + double(int(rng() % 2001) - 1000) * 1e-6);
                own.update(44100.0, sr);
                off.update(44100.0, sr);
                while (own.read_available() < to * channels && own.write_available() >= from * channels) {
                    own.write(in.data(), from * channels);
                    off.write(in.data(), from * channels);
                }
                if (own.read_available() >= to * channels) {
                    own.read(a.data(), to * channels);
                    off.read(c.data(), to * channels);
                }
                ok = ok && own.read_available() == off.read_available() && own.write_available() == off.write_available();
            }
            expect(ok && reads > 1000, "same: as much to read and to write at every step (" + n + ")");
            if (whole) expect(exact, "same: off, the samples are AOO's own (" + n + ")");
        }
}

struct Tone { double levelDb, errorDb; };
// Level and error of what comes out for a sine, against the same sine `lag` frames late.
template <class R> Tone tone(R& r, double hz, double ppm, int lag) {
    const int B = 256;
    const double out = 48000.0 * (1 + ppm * 1e-6), w = 2 * pi * hz / 48000;
    std::vector<float> x(B), y(B);
    long in = 0, got = 0;
    double ss = 0, sc = 0, cc = 0, ys = 0, yc = 0, yy = 0, err = 0;
    r.update(48000.0, out);
    while (got < long(3e6 / ppm) + 9600) {  // the fraction goes round three times
        while (r.read_available() < B) {
            for (auto& v : x) v = float(0.5 * std::sin(w * double(in++)));
            r.write(x.data(), B);
        }
        r.read(y.data(), B);
        for (float v : y) {
            const double t = double(got++) / (1 + ppm * 1e-6) - lag, s = std::sin(w * t), c = std::cos(w * t);
            if (got < 1000) continue;
            ss += s * s; sc += s * c; cc += c * c; ys += v * s; yc += v * c; yy += double(v) * v;
            err += (v - 0.5 * s) * (v - 0.5 * s);
        }
    }
    const double det = ss * cc - sc * sc, a = (ys * cc - yc * sc) / det, b = (yc * ss - ys * sc) / det;
    return {20 * std::log10(std::hypot(a, b) / 0.5), 10 * std::log10(err / (0.25 * ss))};
}

void response() {
    std::printf("INFO response, 100 ppm: Hz, level and error (dB), AOO's own and the better one\n");
    for (double hz : {100., 1000., 4000., 8000., 10000., 12000., 15000., 16000., 18000., 20000.}) {
        Pair p(256, 256, 1);
        const Tone a = tone(p.own, hz, 100, 0), b = tone(p.sinc, hz, 100, late);
        std::printf("INFO response %5.0f: own %6.2f %6.1f, sinc %6.3f %6.1f\n", hz, a.levelDb, a.errorDb, b.levelDb, b.errorDb);
        const std::string n = "response " + std::to_string(int(hz)) + " Hz: ";
        if (hz <= 16000) expect(std::fabs(b.levelDb) <= 0.01 && b.errorDb <= -70, n + "level within 0.01 dB, error at most -70 dB");
        else if (hz <= 18000) expect(std::fabs(b.levelDb) <= 0.06 && b.errorDb <= -40, n + "level within 0.06 dB, error at most -40 dB");
        else expect(std::fabs(b.levelDb) <= 1, n + "level within 1 dB");
        // Near the bottom both are at the rounding of the samples.
        expect(b.errorDb < std::max(a.errorDb, -80.0), n + "nearer to the original than AOO's own, or below -80 dB");
    }
    for (double ppm : {20., 200., 2000.}) {
        Pair p(256, 256, 1);
        const Tone b = tone(p.sinc, 15000, ppm, late);
        expect(std::fabs(b.levelDb) <= 0.01 && b.errorDb <= -70, "response 15000 Hz: the same at " + std::to_string(int(ppm)) + " ppm");
    }
}

void copy() {
    Pair p(128, 128, 2);
    std::mt19937 rng(3);
    std::vector<float> in, out, x(256);
    for (int k = 0; k < 500; ++k) {
        for (auto& v : x) v = float(int(rng() % 65536) - 32768) / 32768.f;
        in.insert(in.end(), x.begin(), x.end());
        p.sinc.write(x.data(), 256);
        p.sinc.read(x.data(), 256);
        out.insert(out.end(), x.begin(), x.end());
    }
    bool same = true, silent = true;
    for (std::size_t i = 0; i < out.size(); ++i)
        if (i < 2 * late) silent = silent && out[i] == 0.f;
        else same = same && out[i] == in[i - 2 * late];
    expect(same, "copy: equal clocks, the same samples bit for bit, 7 frames later");
    expect(silent, "copy: nothing before them");
}

void channels() {
    jamroom::Resampler both, left, right;
    both.setup(128, 128, 48000, 48000, 2, true);
    left.setup(128, 128, 48000, 48000, 1, true);
    right.setup(128, 128, 48000, 48000, 1, true);
    std::mt19937 rng(5);
    std::vector<float> x(256), l(128), r(128);
    bool same = true;
    for (int k = 0; k < 2000; ++k) {
        for (auto* q : {&both, &left, &right}) q->update(48000, 48000 * (1 + 150e-6 * std::sin(k * 0.01)));
        while (left.read_available() < 128) {
            for (int i = 0; i < 128; ++i) {
                x[std::size_t(2 * i)] = l[std::size_t(i)] = float(int(rng() % 2001) - 1000) * 1e-3f;
                x[std::size_t(2 * i + 1)] = r[std::size_t(i)] = float(int(rng() % 2001) - 1000) * 1e-3f;
            }
            both.write(x.data(), 256);
            left.write(l.data(), 128);
            right.write(r.data(), 128);
        }
        both.read(x.data(), 256);
        left.read(l.data(), 128);
        right.read(r.data(), 128);
        for (std::size_t i = 0; i < 128; ++i) same = same && x[2 * i] == l[i] && x[2 * i + 1] == r[i];
    }
    expect(same, "channels: each as if it were alone");
    // A stream that begins anew: nothing of the one before.
    both.clear();
    std::fill(x.begin(), x.end(), 0.f);
    both.update(48000, 48010);
    both.write(x.data(), 256);
    both.write(x.data(), 256);
    std::fill(x.begin(), x.end(), 1.f);
    both.read(x.data(), 256);
    bool silent = true;
    for (float v : x) silent = silent && v == 0.f;
    expect(silent, "channels: nothing old after clear()");
}

// BL-034. The last sample of a read can lie between the last frame written and
// the one after it. AOO's own took what the ring held there, 2.5 blocks old.
// Noise: every wrong sample shows, and so does a peak above the sender's.
void edge() {
    for (int channels : {1, 2, 3})
        for (double rate : {8000., 32000., 44100., 47995.2, 48000., 48004.8, 88200., 96000., 192000.})
            for (auto [from, to] : {std::pair{256, 256}, {128, 128}, {64, 64}, {441, 256}, {64, 256}}) {
                const bool other = std::fabs(rate - 48000) > 100, behind = other && rate < 48000;
                jamroom::Resampler r;
                r.setup(from, to, other ? int(rate) : 48000, 48000, channels, false);
                std::mt19937 rng(11);
                std::vector<float> x(std::size_t(from * channels)), y(std::size_t(to * channels)), sent(std::size_t(channels), 0.f);
                long ahead = 0;
                double most = 0, peak = 0, part = 0;
                long whole = behind ? 0 : 1;  // whole + part: where the next sample is read, in frames of the sender
                bool dry = false;
                // BL-035: there is always room for the block that completes a read.
                // The clocks: 200 ppm apart, one way and the other.
                for (int k = 0; k < 3000; ++k) {
                    const double sr = other && rate > 48000 ? 48000 * (1 + (k / 100 % 2 ? 1 : -1) * 200e-6) : 48000;
                    r.update(rate, sr);
                    while (r.read_available() < to * channels && r.write_available() >= from * channels) {
                        for (auto& v : x) v = float(int(rng() % 2001) - 1000) * 1e-3f;
                        sent.insert(sent.end(), x.begin(), x.end());  // after one silent frame
                        r.write(x.data(), from * channels);
                    }
                    if ((dry = r.read_available() < to * channels)) break;
                    r.read(y.data(), to * channels);
                    const long last = long(sent.size()) / channels - 1;
                    for (int i = 0; i < to; ++i) {
                        const long n = whole;
                        const double f = part;
                        part += rate / sr;
                        whole += long(part);
                        part -= double(long(part));
                        ahead += double(n - last) + f > 1e-9;
                        for (int c = 0; c < channels; ++c) {
                            const double a = sent[std::size_t(n * channels + c)], b = sent[std::size_t(std::min(n + 1, last) * channels + c)], v = y[std::size_t(i * channels + c)];
                            most = std::max(most, std::fabs(v - (a + f * (b - a))));
                            peak = std::max(peak, std::fabs(v));
                        }
                    }
                }
                const std::string n = "edge " + std::to_string(int(rate)) + ", " + std::to_string(channels) + " ch, " + std::to_string(from) + " to " + std::to_string(to);
                expect(!dry, n + ": always room for what a read takes");
                if (dry) continue;
                std::printf("INFO %s: %ld samples before the next frame had come, furthest off %.6f, peak %.3f\n", n.c_str(), ahead, most, peak);
                expect(most <= 1e-5 && peak <= 1 + 1e-6, n + ": on the line, never above the sender's peak");
                expect(!other || !ahead, n + ": both ends of the line had come");
            }
}

void cost() {
    for (int B : {64, 128, 256}) {
        std::vector<float> x(std::size_t(B), 0.1f);
        const auto time = [&](auto& r) {
            r.update(48000, 48005);
            const auto t = std::chrono::steady_clock::now();
            for (int k = 0; k < 20000; ++k) {
                while (r.read_available() < B) r.write(x.data(), B);
                r.read(x.data(), B);
            }
            return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count() / 20000;
        };
        Pair p(B, B, 1);
        jamroom::Resampler line;
        line.setup(B, B, 48000, 48000, 1, false);
        const double a = time(p.own), l = time(line), b = time(p.sinc);
        std::printf("INFO cost %3d frames: AOO's %.2f us, the line %.2f us, sinc %.2f us (%.3f %% of the block)\n", B, a, l, b, b / (B / 0.048) * 100);
    }
}
}  // namespace

int main(int argc, char** argv) {
    const std::string s = argc > 1 ? argv[1] : "";
    if (s == "same" || s.empty()) same();
    if (s == "response" || s.empty()) response();
    if (s == "copy" || s.empty()) copy();
    if (s == "channels" || s.empty()) channels();
    if (s == "edge" || s.empty()) edge();
    if (s == "cost" || s.empty()) cost();
    std::printf("%s\n", failures ? "FAILED" : "OK");
    return failures != 0;
}
