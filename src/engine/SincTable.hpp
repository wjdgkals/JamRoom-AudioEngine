// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// BL-016 (docs/RESAMPLER_BL016.md): a sample between two others, from the 16
// around it: the least squares fit of a fractional delay up to 17 kHz. What is
// below 200 Hz counts as much again as all of it: a level that wavers with the
// fraction would be heard on a long low note first.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace jamroom {

class SincTable {
public:
    static constexpr int taps = 16, phases = 256;
    static constexpr double edge = 17000.0 / 48000.0, low = 200.0 / 48000.0;  // of the sender's rate
    static constexpr int delay = taps / 2 - 1;           // frames
    // Built at the first call (allocates nothing, but takes a while and may
    // wait for another thread at it): the engine calls it before its workers run.
    static const SincTable& get() noexcept {
        static const SincTable t;
        return t;
    }
    // The sample `fract` (0..1) after x[delay], from x[0..taps).
    float at(const float* x, double fract) const noexcept {
        const double p = fract * phases;
        const int i = std::min(int(p), phases - 1);
        return blend(x, c_[std::size_t(i)].data(), c_[std::size_t(i) + 1].data(), taps, float(p - i));
    }
    // x[0..n) through the filter `g` (0..1) of the way from a to b; n: whole fours.
    static float blend(const float* x, const float* a, const float* b, std::size_t n, float g) noexcept {
        float s[4]{};
        for (std::size_t k = 0; k < n; k += 4)
            for (std::size_t j = 0; j < 4; ++j) s[j] += x[k + j] * (a[k + j] + g * (b[k + j] - a[k + j]));
        return (s[0] + s[1]) + (s[2] + s[3]);
    }

private:
    SincTable() noexcept {
        // static: MSVC without /permissive- (an app's default) reads no other one in a lambda.
        static constexpr double pi = 3.14159265358979323846, band = 2 * edge;
        const auto sinc = [](double x) { return std::fabs(x) < 1e-12 ? 1.0 : std::sin(pi * x) / (pi * x); };
        const auto fit = [&](double x) { return band * sinc(band * x) + sinc(2 * low * x); };
        // The error over the band is least where R h = r (Cholesky, R = L L').
        double l[taps][taps]{};
        for (int i = 0; i < taps; ++i)
            for (int j = 0; j <= i; ++j) {
                double v = fit(i - j) + (i == j ? 1e-9 : 0.0);
                for (int k = 0; k < j; ++k) v -= l[i][k] * l[j][k];
                l[i][j] = i == j ? std::sqrt(v) : v / l[j][j];
            }
        for (int p = 0; p <= phases; ++p) {
            double y[taps];
            for (int i = 0; i < taps; ++i) {
                y[i] = fit(i - delay - double(p) / phases);
                for (int k = 0; k < i; ++k) y[i] -= l[i][k] * y[k];
                y[i] /= l[i][i];
            }
            for (int i = taps - 1; i >= 0; --i) {
                for (int k = i + 1; k < taps; ++k) y[i] -= l[k][i] * y[k];
                y[i] /= l[i][i];
            }
            for (int i = 0; i < taps; ++i) c_[std::size_t(p)][std::size_t(i)] = float(y[i]);
        }
        // On a sample: that sample, bit for bit.
        c_.front().fill(0.f);
        c_.back().fill(0.f);
        c_.front()[delay] = c_.back()[delay + 1] = 1.f;
    }
    std::array<std::array<float, taps>, phases + 1> c_{};
};

// BL-036 (docs/RESAMPLER_BL016.md 10): the sender's rate is so much higher that
// what lies above the range of this device would come back in it, below 20 kHz
// (88.2 kHz and up at 48 kHz; not 48 at 44.1 kHz, where it lands above 20.1 kHz).
// When the filter is used, not all it stops: at 44.1 kHz, what lands from 18.5 to
// 20 kHz is only 30 to 60 dB down.
constexpr bool soundFolds(int from, int to) noexcept { return from > to && from / 2.0 + 20000.0 > to; }

// A low pass as long as the other table (16 frames, but of this device: the same
// time) for any rate of the sender: a windowed sinc, taken at the times of
// the sender's frames. Flat to 0.35 of this device's rate, 60 dB down from 0.58.
class FoldTable {
public:
    static constexpr int half = SincTable::taps / 2, steps = 512;  // frames of this device; entries per frame
    static constexpr int most = 192;                               // taps: a rate 12 times mine (192 to 16 kHz). Above that the filter soon lets all through
    static constexpr double cut = 0.46, beta = 6;
    static const FoldTable& get() noexcept {  // built at the first call, as SincTable
        static const FoldTable t;
        return t;
    }
    static constexpr int taps(int from, int to) noexcept {  // whole fours
        const double n = double(half) * from / to / 2;
        const int whole = n >= most / 4 ? most / 4 : int(n);
        return 4 * (whole + (whole < n && whole < most / 4 ? 1 : 0));
    }
    // The filters for a sender whose frame lasts `step` of this device's: `n` taps
    // for each of phases + 1 places between two of its frames, x[n / 2 - 1] and the
    // next, one after the other in `c`.
    static constexpr int phases = 128;
    void spread(float* c, int n, double step) const noexcept {
        for (int p = 0; p <= phases; ++p)
            for (int k = 0; k < n; ++k) {
                const double t = std::min(double(half), std::fabs(n / 2 - 1 + double(p) / phases - k) * step) * steps;
                const int i = int(t);
                *c++ = float(step * (h_[std::size_t(i)] + (t - i) * (h_[std::size_t(i) + 1] - h_[std::size_t(i)])));
            }
    }

private:
    FoldTable() noexcept {
        constexpr double pi = 3.14159265358979323846;
        const auto bessel = [](double x) {
            double s = 1, t = 1;
            for (int k = 1; t > 1e-12 * s; ++k) { t *= x * x / (4.0 * k * k); s += t; }
            return s;
        };
        for (int i = 0; i < half * steps; ++i) {
            const double t = double(i) / steps, x = 2 * pi * cut * t, u = t / half;
            h_[std::size_t(i)] = float(2 * cut * (i ? std::sin(x) / x : 1.0) * bessel(beta * std::sqrt(1 - u * u)) / bessel(beta));
        }
    }
    std::array<float, half * steps + 2> h_{};  // the last two: 0
};

// How many of the sender's frames the better resampler makes one of mine of. The
// sound is half of them, less one, later.
constexpr int soundTaps(int from, int to) noexcept { return soundFolds(from, to) ? FoldTable::taps(from, to) : SincTable::taps; }

}  // namespace jamroom
