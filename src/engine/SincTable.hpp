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
        const float g = float(p - i);
        const auto &a = c_[std::size_t(i)], &b = c_[std::size_t(i) + 1];
        float s[4]{};
        for (std::size_t k = 0; k < taps; k += 4)
            for (std::size_t j = 0; j < 4; ++j) s[j] += x[k + j] * (a[k + j] + g * (b[k + j] - a[k + j]));
        return (s[0] + s[1]) + (s[2] + s[3]);
    }

private:
    SincTable() noexcept {
        constexpr double pi = 3.14159265358979323846, band = 2 * edge;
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

}  // namespace jamroom
