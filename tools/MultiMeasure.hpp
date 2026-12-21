// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.5d: identification of several participants in one mixed output
// (docs/MULTIPEER.md section 5), shared by the deterministic test (mdev) and
// the real-time tool (p2multi). Offline, after a run.
//
// Each participant q has a known reference signal ref_q (its identification
// noise by its own input frame); output frame f carries ref_q[f - lag_q -
// offset_q] times the gain the listener's mix applied. Per 256-frame block:
//  1. least-squares fit of the output to every participant, three taps each
//     (lag-1, lag, lag+1): AOO's dynamic resampling delays a stream by a
//     fraction of a frame, which one integer lag cannot represent;
//  2. for each q, the residual without the other participants' fitted parts
//     is regressed on q's three taps at lag+d (d = -2..2); q is identified in
//     the block if the multiple correlation R >= 0.8 (one participant: at
//     least as strict as the 1:1 criterion, best single-lag correlation);
//  3. q's gain = sum of its taps (mono, left, right).
// Every block in [from, to) is counted; failed blocks stay in the
// denominator. After 8 failed blocks in a row a participant's lag is searched
// again (a device schedule slip moves it at once).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <vector>

namespace jamroom::audio::p2::multimeasure {

using U = std::uint64_t;

struct Ref {
    const float* x{};      // reference by the participant's input frame
    U n{};
    long long offset{};    // output frame f, lag l -> input frame f - l - offset
    // Failed blocks in a row before the lag is searched again (Options::
    // reacquire). A negative control, never identified, is searched rarely
    // (4.5.5f: every 8 blocks made the analysis of a 10-minute run take hours).
    unsigned reacquireAfter{8};
};

struct Source {
    long lag{-1};          // first lag found (frames)
    U checked{}, failed{}, reacquired{}, missingCapture{};
    double corrMin{1};
    double gM{}, gL{}, gR{};  // mean fitted gain over identified blocks
    double gMaxAbs{};         // largest |fitted gain| over all blocks
    long lagMin{-1}, lagMax{-1};
    long lagEnd{-1};          // lag tracked at the end of the window (4.5.5e: before/after an outage)
};
struct Result {
    std::vector<Source> src;
    double residualWorst{};   // worst block NMSE of the full fit (mono)
};

inline bool solve(std::vector<double>& m, std::vector<double>& b, std::size_t k) {
    for (std::size_t c = 0; c < k; ++c) {
        std::size_t piv = c;
        for (std::size_t r = c + 1; r < k; ++r) if (std::fabs(m[r * k + c]) > std::fabs(m[piv * k + c])) piv = r;
        if (std::fabs(m[piv * k + c]) < 1e-12) return false;
        if (piv != c) {
            for (std::size_t j = 0; j < k; ++j) std::swap(m[c * k + j], m[piv * k + j]);
            std::swap(b[c], b[piv]);
        }
        for (std::size_t r = 0; r < k; ++r) {
            if (r == c) continue;
            const double f = m[r * k + c] / m[c * k + c];
            for (std::size_t j = c; j < k; ++j) m[r * k + j] -= f * m[c * k + j];
            b[r] -= f * b[c];
        }
    }
    for (std::size_t c = 0; c < k; ++c) b[c] /= m[c * k + c];
    return true;
}

struct Options {
    U searchAt{};          // where lags are first searched (0: from)
    long maxLag{9600};
    bool reacquire{true};  // search again after 8 failed blocks in a row
    std::function<void(std::size_t, U, long)> onBlock;  // (q, f0, lag) per identified block
    std::function<void(std::size_t, U, long)> onFail;   // (q, f0, lag) per failed block (4.5.5e)
};

// Stage 4.5.5e: which output frames the engine played from a participant's
// stream (P2Engine per-callback diagnostics: trace::pushed, a = output frame,
// b = bit i: slot i played the whole callback). Tells a failed block the
// engine did not play (supply) from one it played but the analysis did not
// identify (measurement or timing).
struct PlayLog {
    std::vector<U> pos, mask;  // per device callback, in output order
    long long offset{};        // analysed frame = callback frame + offset
    // 1: every frame of [from, to) was in a callback where `slot` played whole;
    // 0: some was not; -1: not covered by the log.
    int played(U from, U to, unsigned slot) const {
        if (pos.empty()) return -1;
        const long long f0 = (long long)from - offset, f1 = (long long)to - offset;
        if (f0 < (long long)pos.front()) return -1;
        auto it = std::upper_bound(pos.begin(), pos.end(), U(f0));
        std::size_t i = std::size_t(it - pos.begin()) - 1;
        for (; i < pos.size() && (long long)pos[i] < f1; ++i) {
            if (i + 1 == pos.size()) return -1;  // last callback: its length is unknown
            if (!((mask[i] >> slot) & 1)) return 0;
        }
        return 1;
    }
    // Any callback overlapping [from, to) with mask bit `bit` set (e.g. 16 +
    // slot: that slot carried concealment); -1 not covered.
    int any(U from, U to, unsigned bit) const {
        if (pos.empty()) return -1;
        const long long f0 = (long long)from - offset, f1 = (long long)to - offset;
        if (f0 < (long long)pos.front()) return -1;
        auto it = std::upper_bound(pos.begin(), pos.end(), U(f0));
        for (std::size_t i = std::size_t(it - pos.begin()) - 1; i < pos.size() && (long long)pos[i] < f1; ++i)
            if ((mask[i] >> bit) & 1) return 1;
        return 0;
    }
};

inline Result analyse(const float* mono, const float* left, const float* right, U count, const std::vector<Ref>& refs, U from, U to,
                      const Options& o = {}) {
    U searchAt = o.searchAt;
    const long maxLag = o.maxLag;
    const auto& onBlock = o.onBlock;
    if (!searchAt) searchAt = from;
    const std::size_t k = refs.size();
    Result a;
    a.src.resize(k);
    if (from >= to) return a;
    const U end = std::min(count, to);
    auto x = [&](std::size_t q, U f, long lag) -> double {
        const long long idx = (long long)f - lag - refs[q].offset;
        return idx >= 0 && idx < (long long)refs[q].n ? refs[q].x[std::size_t(idx)] : 0.0;
    };
    // Over 8192 frames the noise floor is ~0.011 (max over 9600 lags ~0.05);
    // one of 7 equal signals gives ~0.38, one at -14 dB in a mix of three ~0.13.
    auto search = [&](std::size_t q, U at) -> long {
        if (at >= end) return -1;
        const U n = std::min<U>(8192, end - at);
        if (std::all_of(mono + at, mono + at + n, [](float v) { return v == 0.f; })) return -1;
        double best = 0.08;
        long found = -1;
        for (long l = 1; l < maxLag && U(l) < at; ++l) {
            double c = 0, pp = 0, yy = 0;
            for (U i = 0; i < n; ++i) {
                const double xv = x(q, at + i, l), y = mono[at + i];
                c += xv * y; pp += xv * xv; yy += y * y;
            }
            const double r = pp > 0 && yy > 0 ? c / std::sqrt(pp * yy) : 0;
            if (r > best) { best = r; found = l; }
        }
        return found;
    };
    std::vector<long> lag(k, -1);
    std::vector<unsigned> miss(k, 0);
    for (std::size_t q = 0; q < k; ++q) {
        lag[q] = search(q, searchAt);
        a.src[q].lag = a.src[q].lagMin = a.src[q].lagMax = lag[q];
    }
    constexpr std::size_t T = 3;
    const std::size_t K = k * T;
    std::vector<double> m(K * K), bm(K), bl(K), br(K), gm(K), gl(K), gr(K);
    std::vector<double> xs(256 * K), fit(256);
    std::vector<U> idn(k, 0);
    auto multiR = [&](const double* y, const double* cols, double* coef) -> double {
        std::vector<double> M(T * T, 0.0), B(T, 0.0);
        double yy = 0;
        for (U i = 0; i < 256; ++i) {
            yy += y[i] * y[i];
            for (std::size_t c = 0; c < T; ++c) {
                B[c] += cols[c * 256 + i] * y[i];
                for (std::size_t d = 0; d < T; ++d) M[c * T + d] += cols[c * 256 + i] * cols[d * 256 + i];
            }
        }
        const auto b0 = B;
        if (yy <= 0 || !solve(M, B, T)) return 0;
        double ss = 0;
        for (std::size_t c = 0; c < T; ++c) { ss += B[c] * b0[c]; if (coef) coef[c] = B[c]; }
        return ss > 0 ? std::sqrt(std::min(1.0, ss / yy)) : 0;
    };
    std::vector<char> okBlock(k);
    bool refine = true;
    // A truncated capture still owes a failure for every scheduled block.
    for (U f0 = from; f0 <= to && to - f0 >= 256; f0 += 256) {
        if (f0 + 256 > end) {
            for (std::size_t q = 0; q < k; ++q) {
                auto& src = a.src[q];
                ++src.checked;
                ++src.failed;
                ++src.missingCapture;
                src.corrMin = 0;
                if (o.onFail) o.onFail(q, f0, -1);
            }
            continue;
        }
        auto build = [&]() {
            for (std::size_t q = 0; q < k; ++q)
                for (std::size_t t = 0; t < T; ++t)
                    for (U i = 0; i < 256; ++i)
                        xs[(q * T + t) * 256 + i] = lag[q] >= 0 ? x(q, f0 + i, lag[q] - 1 + long(t)) : 0.0;
            std::fill(m.begin(), m.end(), 0.0);
            std::fill(bm.begin(), bm.end(), 0.0);
            std::fill(bl.begin(), bl.end(), 0.0);
            std::fill(br.begin(), br.end(), 0.0);
            for (std::size_t c = 0; c < K; ++c) {
                const double* xc = &xs[c * 256];
                for (U i = 0; i < 256; ++i) { bm[c] += xc[i] * mono[f0 + i]; bl[c] += xc[i] * left[f0 + i]; br[c] += xc[i] * right[f0 + i]; }
                for (std::size_t d = c; d < K; ++d) {
                    const double* xd = &xs[d * 256];
                    double v = 0;
                    for (U i = 0; i < 256; ++i) v += xc[i] * xd[i];
                    m[c * K + d] = m[d * K + c] = v;
                }
            }
            for (std::size_t q = 0; q < k; ++q)
                if (lag[q] < 0)
                    for (std::size_t t = 0; t < T; ++t) {
                        const std::size_t c = q * T + t;
                        for (std::size_t d = 0; d < K; ++d) m[c * K + d] = m[d * K + c] = 0;
                        m[c * K + c] = 1;
                        bm[c] = bl[c] = br[c] = 0;
                    }
            auto m1 = m, m2 = m, m3 = m;
            gm = bm; gl = bl; gr = br;
            if (!solve(m1, gm, K) || !solve(m2, gl, K) || !solve(m3, gr, K)) {
                std::fill(gm.begin(), gm.end(), 0.0); std::fill(gl.begin(), gl.end(), 0.0); std::fill(gr.begin(), gr.end(), 0.0);
            }
            for (U i = 0; i < 256; ++i) {
                double v = 0;
                for (std::size_t c = 0; c < K; ++c) v += gm[c] * xs[c * 256 + i];
                fit[i] = v;
            }
        };
        const auto localFit = [&](std::size_t q, long& bl2) {
            double res[256];
            for (U i = 0; i < 256; ++i) {
                double own = 0;
                for (std::size_t t = 0; t < T; ++t) own += gm[q * T + t] * xs[(q * T + t) * 256 + i];
                res[i] = mono[f0 + i] - fit[i] + own;
            }
            double bc = -1;
            std::vector<double> cols(T * 256);
            for (long d = -2; d <= 2; ++d) {
                const long l = lag[q] + d;
                if (l < 1) continue;
                for (std::size_t t = 0; t < T; ++t)
                    for (U i = 0; i < 256; ++i) cols[t * 256 + i] = x(q, f0 + i, l - 1 + long(t));
                const double r = multiR(res, cols.data(), nullptr);
                if (r > bc + 1e-9 || (std::fabs(r - bc) <= 1e-9 && std::labs(d) < std::labs(bl2 - lag[q]))) { bc = r; bl2 = l; }
            }
            return bc;
        };
        build();
        // The 8192-frame search estimates an average lag. With relative
        // drift that centre can miss a peer's first-block taps, leaving
        // its energy in every other residual. Refine the nuisance model
        // once on acquisition. Score once against the original +/-2
        // neighbourhood and R threshold; do not credit provisional lags.
        if (refine && k > 1) {
            auto centres = lag;
            for (std::size_t q = 0; q < k; ++q)
                if (lag[q] >= 0) localFit(q, centres[q]);
            if (centres != lag) {
                lag.swap(centres);
                build();
                lag.swap(centres);
            }
        }
        refine = false;
        std::fill(okBlock.begin(), okBlock.end(), 0);
        for (std::size_t q = 0; q < k; ++q) {
            auto& P = a.src[q];
            ++P.checked;
            auto fail = [&] {
                ++P.failed;
                if (o.onFail) o.onFail(q, f0, lag[q]);
                if (o.reacquire && ++miss[q] >= refs[q].reacquireAfter && f0 + 512 <= end) {
                    const long again = search(q, f0 + 256);
                    if (again >= 0 && again != lag[q]) {
                        if (P.lag < 0) P.lag = P.lagMin = P.lagMax = again;
                        lag[q] = again;
                        ++P.reacquired;
                        refine = true;
                    }
                    miss[q] = 0;
                }
            };
            if (lag[q] < 0) { P.corrMin = 0; fail(); continue; }
            long bl2 = lag[q];
            const double bc = localFit(q, bl2);
            P.corrMin = std::min(P.corrMin, bc);
            if (bc >= 0.8) {
                lag[q] = bl2;
                okBlock[q] = 1;
                miss[q] = 0;
                P.lagMin = std::min(P.lagMin, lag[q]);
                P.lagMax = std::max(P.lagMax, lag[q]);
            } else {
                fail();
            }
        }
        build();  // final fit at the tracked lags
        double e = 0, py = 0;
        for (U i = 0; i < 256; ++i) {
            e += (mono[f0 + i] - fit[i]) * (mono[f0 + i] - fit[i]);
            py += double(mono[f0 + i]) * mono[f0 + i];
        }
        if (py > 1e-12) a.residualWorst = std::max(a.residualWorst, e / py);
        for (std::size_t q = 0; q < k; ++q) {
            double sm = 0, sl = 0, sr = 0;
            for (std::size_t t = 0; t < T; ++t) { sm += gm[q * T + t]; sl += gl[q * T + t]; sr += gr[q * T + t]; }
            a.src[q].gMaxAbs = std::max({a.src[q].gMaxAbs, std::fabs(sl), std::fabs(sr)});
            if (okBlock[q]) {
                ++idn[q];
                a.src[q].gM += sm; a.src[q].gL += sl; a.src[q].gR += sr;
                if (onBlock) onBlock(q, f0, lag[q]);
            }
        }
    }
    for (std::size_t q = 0; q < k; ++q) a.src[q].lagEnd = lag[q];
    for (std::size_t q = 0; q < k; ++q)
        if (idn[q]) { a.src[q].gM /= double(idn[q]); a.src[q].gL /= double(idn[q]); a.src[q].gR /= double(idn[q]); }
    return a;
}

}  // namespace jamroom::audio::p2::multimeasure
