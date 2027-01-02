// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// BL-014 and APR-006 (docs/CONCEAL_BL014.md): sound for the frames a
// participant's stream cannot supply, whether a lost block played as zeros or a
// stream that stopped. The last cycle of the sender's own sound goes on and
// fades out; the caller cross-fades from it into the first original frames that
// follow. Device thread: fixed memory, no allocation, bounded work (one search
// and one filter, about 70 000 additions at most, for a hole that begins; twice that in stereo;
// the caller has at most one made in `apart` frames, BL-033).
//
// Below and above about 2 kHz (at 48 kHz), each is repeated only as far as it did repeat:
// a string goes on whole, of a drum its tone goes on and its noise does not.
// Noise repeated is another noise beside the lost one: worse than none.
//
// What it may use and for how long:
// - Only original frames that were played, of the last `memory` frames. Holes
//   in them stay marked as holes: neither its own output nor zeros are ever
//   taken for sound. Never louder than what it uses was heard.
// - At most `longest` frames for one hole, and never more in all than original
//   frames were played since: `longest` at once, one frame back per original.
// - reset() forgets everything (another participant, a stream that stopped and
//   came back, an output that was not open: Stop, fault, lock, close).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>

namespace jamroom::audio::p2 {

class Concealer {
public:
    static constexpr unsigned longest = 480;               // 10 ms at 48 kHz (APR-006)
    static constexpr unsigned memory = 2048;               // 43 ms, holes included
    static constexpr unsigned minLag = 96, maxLag = 1200;  // 500 Hz (or a multiple of a shorter cycle) to 40 Hz
    static constexpr unsigned match = 256;                 // original frames compared,
    static constexpr unsigned reach = 512;                 // out of at most so many
    static constexpr unsigned join = 64;                   // a step into or within the repeated cycle is spread over this many
    static constexpr unsigned apart = 64;                  // BL-033: from one search to the next, at least
    static constexpr unsigned quick = 16;                  // the shortest cross-fade into the originals

    void reset() noexcept { known_ = credit_ = 0; fade_ = join; stop(); }
    // The fill going on ends here.
    void stop() noexcept { length_ = pos_ = 0; }
    // 0 to 1 without a corner at either end: a change of level or slope made
    // along it is no click.
    static float bend(float x) noexcept { return x * x * (3 - 2 * x); }
    // The stream had stopped and plays again, perhaps from another start of the
    // sender: what it played before serves only the cross-fade going on.
    void returned() noexcept { known_ = 0; }

    // An original frame, played at this level (it may be fading in) as part of
    // what the device was given, `heard`. A sample that is no number must not
    // spread from here (the core skips it), and one too small to hear would only
    // make the search slow (denormals). Far above full scale it is held there,
    // so that no sum overflows.
    void original(float x) noexcept { original(x, 1.f, x); }
    void original(float x, float level, float heard) noexcept {
        const float a = std::fabs(x);
        const float kept = a > 1e-9f && a <= std::numeric_limits<float>::max() ? std::clamp(x, -16.f, 16.f) : 0.f;
        // BL-039: in a cross-fade the fill may take away from it (then `heard`
        // is less) or add to it, but what it adds is not the sender's sound.
        put(kept, 1.f, std::min(std::fabs(kept) * level, std::fabs(heard)));
        credit_ += credit_ < longest;
    }
    // Frames without an original went by, `filled` of them filled.
    void missing(std::size_t n, std::size_t filled) noexcept {
        for (std::size_t i = std::min<std::size_t>(n, memory); i; --i) put(0.f, 0.f, 0.f);
        credit_ -= unsigned(std::min<std::size_t>(credit_, filled));
        gone_ += unsigned(std::min<std::size_t>(n, longest + 1 - std::min(gone_, longest + 1)));
    }

    // The next frame has no original: fill at most `frames`. `last`: the frame
    // the device was given before it.
    void begin(unsigned frames, float last) noexcept {
        Past x, have;
        recall(x, have);
        const Cycle found = cycle(x, have);
        start(frames, last, x, have, found);
    }
    // BL-015: the two sides of one stereo stream, which had their originals and
    // holes at the same frames. The fills begin, fade out and are left together.
    // The cycle of the louder side serves both, so that the image does not
    // move, unless the other side repeats clearly better at another one: then
    // it is another sound (an instrument to each side), with a cycle of its own.
    static void begin(Concealer& left, Concealer& right, unsigned frames, float lastLeft, float lastRight) noexcept {
        Past x, have, y, haveY;
        left.recall(x, have);
        right.recall(y, haveY);
        const bool second = loudness(y) > loudness(x);
        Cycle one = cycle(x, have), two = cycle(y, haveY);
        if (second) follow(one, two, x, have);
        else follow(two, one, y, haveY);
        one.repeats = two.repeats = one.repeats || two.repeats;  // for how long: together
        left.start(frames, lastLeft, x, have, one);
        right.start(frames, lastRight, y, haveY, two);
        // A side without sound says nothing about how long the seam must be.
        if (left.peak_ > 0 && right.peak_ > 0) left.fade_ = right.fade_ = std::max(left.fade_, right.fade_);
        else (left.peak_ > 0 ? right : left).fade_ = (left.peak_ > 0 ? left : right).fade_;
    }
    // BL-033: the same without a search: what was heard last only dies away. For
    // a hole so soon after another that looking again would cost the device's
    // thread more than it is worth; the last search still says how to come back.
    void brief(unsigned frames, float last) noexcept {
        if (!std::isfinite(last)) last = 0;
        lag_ = minLag;
        std::fill_n(cycle_.begin(), lag_, 0.f);
        start_ = {last};
        wrap_ = {};
        peak_ = std::fabs(last);
        length_ = std::min({frames, credit_, join});
        pos_ = gone_ = 0;
    }
    bool active() const noexcept { return pos_ < length_; }
    // How long the cross-fade into the originals should be. It takes from them,
    // so it is short where noise hides the seam: not after a long hole, nor where
    // nothing of the fill was to be heard.
    unsigned fade() const noexcept { return length_ && gone_ <= longest ? fade_ : join; }
    float next() noexcept {
        if (!active()) return 0.f;
        const unsigned j = pos_ % lag_;
        float v = cycle_[j];
        if (pos_ < join) v += start_.at(pos_);
        else if (j < join) v += wrap_.at(j);
        ++pos_;
        return std::clamp(v, -peak_, peak_) * (1.f - float(pos_) / float(length_));
    }

private:
    using Past = std::array<float, memory>;
    // The last frames in order; have: 1 where there is an original.
    void recall(Past& x, Past& have) const noexcept {
        for (unsigned i = 0, k = at_; i < memory; ++i, k = k + 1 == memory ? 0 : k + 1) {
            const bool on = i >= memory - known_;
            x[i] = on ? past_[k] : 0.f;
            have[i] = on ? have_[k] : 0.f;
        }
    }
    static float loudness(const Past& x) noexcept {
        float all = 0;
        for (unsigned i = memory - 2 * reach; i < memory; ++i) all += x[i] * x[i];
        return all;
    }
    // Two pieces of sound that do not fit: the difference between the end of
    // one and where the other would have begun, given up over its first frames.
    struct Joint {
        float level{};
        float at(unsigned i) const noexcept { return level * bend(1.f - float(i + 1) / float(join)); }
    };
    void put(float x, float have, float loud) noexcept {
        past_[at_] = x;
        loud_[at_] = loud;
        have_[at_] = have;
        at_ = at_ + 1 == memory ? 0 : at_ + 1;
        known_ += known_ < memory;
    }
    // How alike two stretches are where both have originals, a little less for
    // every one of the `all` in the first that has none in the second; -1: too few.
    static float alike(const float* a, const float* ha, const float* b, const float* hb, unsigned n, float all) noexcept {
        float ab = 0, aa = 1e-9f, bb = 1e-9f, both = 0;
        for (unsigned i = 0; i < n; ++i) {  // x is 0 where there is no original
            ab += a[i] * b[i];
            aa += a[i] * a[i] * hb[i];
            bb += b[i] * b[i] * ha[i];
            both += ha[i] * hb[i];
        }
        return both >= std::max(4.f, all / 4) ? ab / std::sqrt(aa * bb) - 0.02f * (1.f - both / all) : -1.f;
    }
    struct Cycle { unsigned lag, window; float originals; bool repeats; float likeness; };
    // `quiet`, the cycle found in x, gives way to the louder side's if that fits x about as well.
    static void follow(Cycle& quiet, const Cycle& loud, const Past& x, const Past& have) noexcept {
        const unsigned at = memory - quiet.window;
        if (alike(&x[at], &have[at], &x[at - loud.lag], &have[at - loud.lag], quiet.window, quiet.originals) >= quiet.likeness - 0.1f) quiet.lag = loud.lag;
    }
    // Takes `x` apart. The cycle to repeat may be that of the stream's other side.
    void start(unsigned frames, float last, Past& x, const Past& have, const Cycle& found) noexcept {
        if (!std::isfinite(last)) last = 0;
        lag_ = found.lag;
        fade_ = keepRepeating(x, have, found);
        peak_ = std::fabs(last);
        // The last cycle; where it has holes, the cycle before it, and so on.
        const auto source = [&](unsigned t) noexcept {
            while (have[t] == 0.f && t >= lag_) t -= lag_;
            return have[t] != 0.f ? t : memory;
        };
        unsigned from = source(memory - 1 - lag_), left = 0;
        const float before = from < memory ? x[from] : 0.f;  // the frame that came before the cycle
        float y = before;
        Joint seam;
        for (unsigned j = 0; j < lag_; ++j) {
            const unsigned t = source(memory - lag_ + j);
            if (t >= memory) {  // never played
                y *= 1.f - 1.f / float(join);
                from = memory;
            } else {
                if (t != from + 1) {  // another cycle: no step here either
                    // The frame before it there; behind a hole, where it would have been.
                    const float prior = t && have[t - 1] != 0.f ? x[t - 1] : t + 1 < memory && have[t + 1] != 0.f ? 2 * x[t] - x[t + 1] : x[t];
                    seam = {y - prior};
                    left = join;
                }
                y = x[t] + (left ? seam.at(join - left) : 0.f);
                left -= left > 0;
                peak_ = std::max(peak_, loud_[(at_ + t) % memory]);  // as it was heard: a part of a sound can be louder than the sound
                from = t;
            }
            cycle_[j] = y;
        }
        start_ = {last - before};
        wrap_ = {y - before};
        // Nothing repeats (a drum hit, noise): only a short fade.
        length_ = std::min({frames, credit_, found.repeats ? longest : 2 * join});
        pos_ = gone_ = 0;
    }
    // Takes out of `x` what does not repeat at this lag; how long to cross-fade.
    static unsigned keepRepeating(Past& x, const Past& have, const Cycle& c) noexcept {
        // The frames within 7 of each, the nearest most (a triangle: about
        // 2 kHz, no delay), over originals only.
        std::array<float, memory + 16> sum{}, weight{};
        std::copy(x.begin(), x.end(), sum.begin() + 7);
        std::copy(have.begin(), have.end(), weight.begin() + 7);
        spread(sum);
        spread(weight);
        Past low, high;
        for (unsigned i = 0; i < memory; ++i) {
            low[i] = sum[i] / std::max(weight[i], 1.f) * have[i];
            high[i] = x[i] - low[i];
        }
        const unsigned at = memory - c.window;
        const auto gain = [&](const Past& p) noexcept {
            return std::clamp((alike(&p[at], &have[at], &p[at - c.lag], &have[at - c.lag], c.window, c.originals) - 0.3f) / 0.6f, 0.f, 1.f);
        };
        const float gl = gain(low), gh = gain(high);
        float noise = 0, all = 1e-9f;
        for (unsigned i = at; i < memory; ++i) {
            noise += high[i] * high[i];
            all += x[i] * x[i];
        }
        for (unsigned i = 0; i < memory; ++i) x[i] = gl * low[i] + gh * high[i];
        // A quarter of the level that is noise hides it.
        return join - unsigned(float(join - quick) * std::min(1.f, 4 * (1 - gh) * std::sqrt(noise / all)));
    }
    template <std::size_t step> static void add(std::array<float, memory + 16>& v) noexcept {
        for (std::size_t i = 0; i < memory + 12; ++i) v[i] += v[i + step];  // zeros after memory + 7
    }
    static void spread(std::array<float, memory + 16>& v) noexcept {
        for (int twice = 0; twice < 2; ++twice) { add<1>(v); add<2>(v); add<4>(v); }
    }
    // The lag at which the last frames were played before.
    static Cycle cycle(const Past& x, const Past& have) noexcept {
        constexpr unsigned d = 8, m = memory / d;
        std::array<float, m> c, h;  // every eighth frame (the sum of eight)
        for (unsigned i = 0; i < m; ++i) {
            const float* p = &x[i * d];
            const float* q = &have[i * d];
            float all = 1, sum = 0;
            for (unsigned j = 0; j < d; ++j) { all *= q[j]; sum += p[j]; }
            h[i] = all;
            c[i] = sum * all;
        }
        unsigned w = 0;
        float n = 0;
        for (; w < reach / d && n < float(match / d); ++w) n += h[m - 1 - w];
        std::array<float, maxLag / d + 1> s{};
        const unsigned longestLag = std::min(maxLag / d, m - w);
        float best = -1;
        for (unsigned l = minLag / d; l <= longestLag; ++l) best = std::max(best, s[l] = alike(&c[m - w], &h[m - w], &c[m - w - l], &h[m - w - l], w, n));
        // The most recent of (almost) equal ones.
        unsigned l = minLag / d;
        while (l < longestLag && s[l] < best - 0.005f) ++l;
        while (l < longestLag && s[l + 1] > s[l]) ++l;
        unsigned at = l * d;
        float top = -2;
        for (unsigned k = std::max(minLag, l * d - d); k <= std::min(longestLag * d, l * d + d); ++k) {
            const unsigned a = memory - w * d;
            if (const float v = alike(&x[a], &have[a], &x[a - k], &have[a - k], w * d, n * d); v > top) { top = v; at = k; }
        }
        return {at, w * d, n * d, top > 0.5f, top};
    }
    Past past_{}, have_{}, loud_{};       // the last frames; have_: 1 original, 0 a hole; loud_: the most a fill may take from each
    std::array<float, maxLag> cycle_{};   // the cycle being repeated
    Joint start_{}, wrap_{};
    float peak_{};
    unsigned at_{}, known_{};             // past_: where the next goes, how many are of this stream
    unsigned lag_{minLag}, length_{}, pos_{}, credit_{}, fade_{join};
    unsigned gone_{};                     // frames of this hole so far, up to longest + 1
};

}  // namespace jamroom::audio::p2
