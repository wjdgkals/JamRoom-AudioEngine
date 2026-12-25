// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// BL-014 (docs/CONCEAL_BL014.md): sound for the frames a participant's stream
// cannot supply, whether a lost block played as zeros or a stream that stopped.
// The last cycle heard goes on and fades out; the caller cross-fades from it
// into the first original frames that follow. Device thread: fixed memory, no
// allocation, bounded work (one search of about 20 000 multiply-adds when a
// hole begins). It only knows the last `memory` frames of its own output, zeros
// included, so nothing older can ever sound again.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>

namespace jamroom::audio::p2 {

class Concealer {
public:
    static constexpr unsigned memory = 1536;             // frames heard (32 ms)
    static constexpr unsigned minLag = 96, maxLag = 1200;  // 500 Hz (or a multiple of a shorter cycle) to 40 Hz
    static constexpr unsigned match = 256;               // frames compared
    static constexpr unsigned join = 64;                 // the step into the repeated cycle is spread over this many

    // What the device was given: originals and filled frames alike. A sample
    // that is no number must not spread from here (the core skips it), and one
    // too small to hear would only make the search slow (denormals).
    void heard(const float* x, std::size_t n) noexcept {
        for (std::size_t i = 0; i < n; ++i) {
            const float a = std::fabs(x[i]);
            past_[at_] = a > 1e-9f && a <= std::numeric_limits<float>::max() ? x[i] : 0.f;
            at_ = at_ + 1 == memory ? 0 : at_ + 1;
        }
    }
    // The next frame has no original: fill at most `frames` of them.
    void begin(unsigned frames) noexcept {
        std::array<float, memory> x;
        std::copy(past_.begin() + at_, past_.end(), x.begin());
        std::copy(past_.begin(), past_.begin() + at_, x.end() - at_);
        bool alike = false;
        lag_ = cycle(x, alike);
        std::copy(x.end() - lag_, x.end(), cycle_.begin());
        step_ = x[memory - 1] - x[memory - 1 - lag_];
        peak_ = 0;
        for (unsigned i = 0; i < lag_; ++i) peak_ = std::max(peak_, std::fabs(cycle_[i]));
        // Nothing repeats (a drum hit, noise): only a short fade.
        length_ = alike ? frames : std::min(frames, 2 * join);
        pos_ = 0;
    }
    bool active() const noexcept { return pos_ < length_; }
    float next() noexcept {
        if (!active()) return 0.f;
        const unsigned j = pos_ % lag_;
        float v = cycle_[j];
        if (j < join) v += step_ * (1.f - float(j + 1) / float(join));
        ++pos_;
        return std::clamp(v, -peak_, peak_) * (1.f - float(pos_) / float(length_));
    }
    void stop() noexcept { length_ = pos_ = 0; }
    unsigned lag() const noexcept { return lag_; }

private:
    // The lag at which the last `match` frames were heard before.
    static unsigned cycle(const std::array<float, memory>& x, bool& alike) noexcept {
        constexpr unsigned d = 4, m = memory / d, w = match / d;
        std::array<float, m> c;
        for (unsigned i = 0; i < m; ++i) c[i] = x[i * d] + x[i * d + 1] + x[i * d + 2] + x[i * d + 3];
        const auto score = [](const float* a, const float* b, unsigned n) noexcept {
            float ab = 0, aa = 1e-9f, bb = 1e-9f;
            for (unsigned i = 0; i < n; ++i) { ab += a[i] * b[i]; aa += a[i] * a[i]; bb += b[i] * b[i]; }
            return ab / std::sqrt(aa * bb);
        };
        std::array<float, maxLag / d + 1> s{};
        float best = -1;
        for (unsigned l = minLag / d; l <= maxLag / d; ++l) best = std::max(best, s[l] = score(&c[m - w], &c[m - w - l], w));
        // The most recent of (almost) equal ones.
        unsigned l = minLag / d;
        while (l < maxLag / d && s[l] < best - 0.02f * std::fabs(best)) ++l;
        while (l < maxLag / d && s[l + 1] > s[l]) ++l;
        unsigned at = l * d;
        float top = -2;
        for (unsigned k = std::max(minLag, l * d - d); k <= std::min(maxLag, l * d + d); ++k)
            if (const float v = score(&x[memory - match], &x[memory - match - k], match); v > top) { top = v; at = k; }
        alike = top > 0.5f;
        return at;
    }
    std::array<float, memory> past_{};
    std::array<float, maxLag> cycle_{};
    float step_{}, peak_{};
    unsigned at_{}, lag_{minLag}, length_{}, pos_{};
};

}  // namespace jamroom::audio::p2
