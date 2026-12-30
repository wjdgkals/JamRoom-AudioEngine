// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stage 4.5.5c: offline end-to-end measurement after a run (owner thread,
// every writer stopped). The sender's input is the identification signal
// trace::ident(seed, ring frame, amp); its InputPath ring log gives the host
// time each ring frame entered the engine. The receiver's device output
// (L+R)/2 with its handoff log gives the host time each output frame was
// handed to the driver. Latency of an output block = handoff time of its
// first frame - ring time of the matched input frame. Same host clock
// (steady_clock) for both: one process, or one machine.

#include "device/Trace.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include <limits>

namespace jamroom::audio::p2::measure {

namespace tr = jamroom::audio::windows_lab::trace;
using U = std::uint64_t;

struct Summary {
    long lag0{-1};            // first identified lag (frames, output index - input frame)
    U blocks{}, identified{};
    double minCorr{1};
    long lagMin{0}, lagMax{0};
    static constexpr double unavailable = std::numeric_limits<double>::quiet_NaN();
    double p50{unavailable}, p95{unavailable}, p99{unavailable}, maxMs{unavailable}, minMs{unavailable};
    U missingCapture{};
    U latencyN{};
    U reacquired{};           // lag searched again after 8 unidentified blocks in a row
    U searches{};             // full lag searches made after a miss run (4.5.5j: may be capped by the caller)
    U compared{};             // lags tried in full searches: what the analysis costs
};

// Host ns at frame `f` of a log of (t, firstFrame, frames) records, the record
// containing f, plus the frame offset inside it at `rate`. false if none.
inline bool frameTime(const tr::Log& log, U f, double rate, double& ns, bool framesInB) {
    // Records are in frame order (one writer, increasing frames): binary search.
    std::size_t lo = 0, hi = log.count();
    while (lo < hi) {
        const std::size_t mid = (lo + hi) / 2;
        if (log[mid].a <= f) lo = mid + 1; else hi = mid;
    }
    if (!lo) return false;
    const auto& r = log[lo - 1];
    if (framesInB && f >= r.a + r.b) return false;  // not inside the record (gap)
    ns = double(r.t) + double(f - r.a) * 1e9 / rate;
    return true;
}

inline double corrAt(const float* out, U f0, std::size_t n, U seed, float amp, long lag) {
    double c = 0, p = 0, q = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const double x = tr::ident(seed, f0 + i - U(lag), amp), y = out[f0 + i];
        c += x * y; p += x * x; q += y * y;
    }
    return p > 0 && q > 0 ? c / std::sqrt(p * q) : 0;
}

// out: receiver output PCM; from/to: output frames to judge; handoff: receiver
// log (a = output frame, b = PCM offset; blocks of `block` frames assumed only
// for the record lookup by frame); ring: sender InputPath ring log (a = ring
// frame, b = frames). Lag search 0..maxLag frames (corr >= 0.8 on 2048), then
// tracking +-2 frames per 256-frame block (AOO resampling moves it).
inline Summary analyse(const tr::Pcm& outPcm, const tr::Log& handoff, const tr::Log& ring, U seed, float amp, U from, U to,
                       double rate = 48000, long maxLag = 19200, U maxSearches = ~U(0)) {
    Summary s{};
    const float* out = outPcm.data();
    if (to <= from) return s;
    const U end = std::min<U>(to, outPcm.count());
    const U planned = (to - from) / 256;
    const U captured = end > from ? (end - from) / 256 : 0;
    s.missingCapture = planned - captured;
    s.blocks = s.missingCapture;
    if (!captured) return s;
    const auto search = [&](U at) {
        const U samples = std::min<U>(2048, end - at);
        // Nothing but zeros (a locked output) is like nothing at any lag. The
        // same answer at once, not after 0.15 s: there are 23 searches in each
        // second of silence.
        if (std::all_of(out + at, out + at + samples, [](float x) { return x == 0; })) return -1L;
        double best = 0.8;
        long found = -1;
        for (long lag = 0; lag < maxLag && at >= U(lag); ++lag, ++s.compared) {
            const double r = corrAt(out, at, samples, seed, amp, lag);
            if (r > best) { best = r; found = lag; }
        }
        return found;
    };
    s.lag0 = search(from);
    long lag = s.lag0;
    unsigned miss = 0;
    s.lagMin = s.lagMax = lag;
    std::vector<double> lat;
    lat.reserve(std::size_t(captured));
    for (U f0 = from; f0 + 256 <= end; f0 += 256) {
        double bc = 0;
        long bl = lag;
        for (long d = -2; lag >= 0 && d <= 2; ++d) {
            if (lag + d < 0 || f0 < U(lag + d)) continue;
            const double c = corrAt(out, f0, 256, seed, amp, lag + d);
            if (c > bc) { bc = c; bl = lag + d; }
        }
        ++s.blocks;
        s.minCorr = std::min(s.minCorr, bc);
        if (bc < 0.8) {
            // A device schedule slip moves the frame lag at once: search again.
            if (++miss >= 8 && f0 + 512 <= end && s.searches < maxSearches) {
                ++s.searches;
                const long again = search(f0 + 256);
                if (again >= 0) {
                    if (s.lag0 < 0) s.lag0 = s.lagMin = s.lagMax = again;
                    lag = again; ++s.reacquired;
                }
                miss = 0;
            }
            continue;
        }
        miss = 0;
        lag = bl;
        ++s.identified;
        s.lagMin = std::min(s.lagMin, lag);
        s.lagMax = std::max(s.lagMax, lag);
        double tOut = 0, tIn = 0;
        // Handoff record a = output frame; ring record a = ring frame, b = frames.
        if (frameTime(handoff, f0, rate, tOut, false) && frameTime(ring, f0 - U(lag), rate, tIn, true))
            lat.push_back((tOut - tIn) / 1e6);
    }
    if (!lat.empty()) {
        std::sort(lat.begin(), lat.end());
        s.latencyN = lat.size();
        s.p50 = lat[lat.size() / 2];
        s.p95 = lat[std::min(lat.size() - 1, lat.size() * 95 / 100)];
        s.p99 = lat[std::min(lat.size() - 1, lat.size() * 99 / 100)];
        s.maxMs = lat.back();
        s.minMs = lat.front();
    }
    return s;
}

inline std::string text(const char* what, const Summary& s) {
    char b[1024];
    std::snprintf(b, sizeof b, "%s lag0_frames=%ld blocks=%llu identified=%llu identified_pct=%.3f corr_min=%.3f lag_range=%ld..%ld "
                "capture_missing=%llu latency_n=%llu latency_status=%s latency_ms_p50=%.3f p95=%.3f p99=%.3f min=%.3f max=%.3f reacquired=%llu\n",
                what, s.lag0, (unsigned long long)s.blocks, (unsigned long long)s.identified,
                s.blocks ? 100.0 * double(s.identified) / double(s.blocks) : 0.0, s.minCorr, s.lagMin, s.lagMax,
                (unsigned long long)s.missingCapture, (unsigned long long)s.latencyN, s.latencyN ? "ok" : "NA", s.p50, s.p95, s.p99, s.minMs, s.maxMs, (unsigned long long)s.reacquired);
    return b;
}
inline void print(const char* what, const Summary& s) { std::fputs(text(what, s).c_str(), stdout); }

}  // namespace jamroom::audio::p2::measure
