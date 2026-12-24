// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// BL-001 / BL-003: why and when a listener went silent, from the research
// logs of a finished run (workers stopped). Shared by p2bridge and p2multi.
// Report only: no verdict depends on it.

#include "P2Engine.hpp"

#include <algorithm>
#include <cstdio>
#include <string>

namespace jamroom::audio::p2::silence {

namespace tr = jamroom::audio::windows_lab::trace;
using jamroom::audio::windows_lab::OutputEnd;
using jamroom::audio::windows_lab::outputEndName;
using ull = unsigned long long;

// Read before the bench's own Stop, which ends the output too.
struct Ends {
    U holds{}, heldFrames{};  // APR-002
    U slackTicks{}, slackExpired{}, slackMaxUs{};  // leadSlack
    U noReady{}, deadline{}, stopped{}, fault{}, other{}, frame{}, us{};
    OutputEnd last{OutputEnd::none};
};
inline Ends ends(const P2Engine& e) {
    const auto& s = e.session();
    return {s.supplyHolds(), s.supplyHeldFrames(), e.stats().rxSlackTicks.load(), e.stats().rxSlackExpired.load(), e.stats().rxSlackMaxUs.load(),
            s.outputEndCount(OutputEnd::noReadySources), s.outputEndCount(OutputEnd::deadline), s.outputEndCount(OutputEnd::stopped),
            s.outputEndCount(OutputEnd::fault), s.outputEndCount(OutputEnd::other), s.lastOutputEndFrame(), s.lastOutputEndUs(), s.lastOutputEnd()};
}

// Exactly-zero runs of at least `minRun` frames in the output PCM [from, to).
struct Runs { U n{}, longest{}, first{~U(0)}, total{}; bool toEnd{}; };
inline Runs zeroRuns(const tr::Pcm& out, U from, U to, U minRun) {
    Runs r{};
    const U end = std::min<U>(to, out.count());
    U run = 0;
    const auto close = [&](U at) {
        if (run >= minRun) {
            ++r.n;
            r.total += run;
            r.longest = std::max(r.longest, run);
            r.first = std::min(r.first, at - run);
        }
        run = 0;
    };
    for (U f = from; f < end; ++f) {
        if (out.data()[f] == 0.f) ++run;
        else close(f);
    }
    r.toEnd = run >= minRun;
    close(end);
    return r;
}

// Longest time (ms) between two successive records of a log that overlaps
// [t0, t1] (ns): a stall of the thread that writes the log.
inline double maxInterval(const tr::Log& log, U t0, U t1) {
    std::size_t lo = 0, hi = log.count();
    while (lo < hi) {  // first record at or after t0 (one writer: times never decrease)
        const std::size_t mid = (lo + hi) / 2;
        if (log[mid].t < t0) lo = mid + 1; else hi = mid;
    }
    U worst = 0;
    for (std::size_t i = std::max<std::size_t>(1, lo); i < log.count() && log[i - 1].t < t1; ++i) worst = std::max(worst, log[i].t - log[i - 1].t);
    return double(worst) / 1e6;
}

inline void print(const char* name, const Ends& x, const tr::Pcm& out, U from, U to, const StreamLog& log,
                  const tr::Trace& self, const tr::Trace* sender, U startUs, unsigned block) {
    const auto ms = [&](U us) { return us >= startUs ? double(us - startUs) / 1e3 : 0.0; };
    const auto r = zeroRuns(out, from, to, 32);
    std::printf("silence peer=%s runs=%llu longest_ms=%.1f total_ms=%.1f first_s=%.3f to_end=%d end_reason=%s end_ms=%.1f ends no_ready=%llu "
                "deadline=%llu stopped=%llu fault=%llu other=%llu stream_events=%zu lost=%llu slack_ticks=%llu slack_expired=%llu slack_max_ms=%.2f holds=%llu held_ms=%.1f\n",
                name, (ull)r.n, double(r.longest) / 48.0, double(r.total) / 48.0, r.n ? double(r.first) / 48000.0 : -1.0, int(r.toEnd),
                outputEndName(x.last), x.last == OutputEnd::none ? -1.0 : ms(x.us), (ull)x.noReady, (ull)x.deadline, (ull)x.stopped,
                (ull)x.fault, (ull)x.other, log.n.load(), (ull)log.lost.load(), (ull)x.slackTicks, (ull)x.slackExpired, double(x.slackMaxUs) / 1e3, (ull)x.holds, double(x.heldFrames) / 48.0);
    // Each entry into `gap` with the thread stalls just before it: which side
    // had less than a block to play (data_short) or more (false_underrun, BL-027), and
    // stopped (sender device, sender TX worker, this RX worker, this device).
    const std::size_t n = log.n.load();
    std::size_t shown = 0;
    for (std::size_t i = 0; i < n && shown < 8; ++i) {
        const auto& g = log.v[i];
        if (g.from != StreamState::playing || g.to != StreamState::gap) continue;
        ++shown;
        std::size_t j = i + 1;
        while (j < n && !(log.v[j].slot == g.slot && log.v[j].to == StreamState::playing)) ++j;
        const U t1 = g.us * 1000 + 1000000, t0 = t1 > 41000000 ? t1 - 41000000 : 0;
        std::printf("silence_gap peer=%s slot=%u t_ms=%.1f tick=%llu since_arrival_ms=%.2f rx_wake_late_ms=%.2f fill=%.2f corr_ppm=%.1f "
                    "queued=%ld kind=%s stall_ms self_dev=%.2f self_rx=%.2f sender_dev=%.2f sender_tx=%.2f stream_back_ms=%.1f output_ended_ms=%.1f\n",
                    name, g.slot, ms(g.us), (ull)g.tick, g.sinceArrivalUs == ~U(0) ? -1.0 : double(g.sinceArrivalUs) / 1e3,
                    double(g.wakeLateUs) / 1e3, double(g.fill), g.corrPpm, g.queued,
                    g.queued < 0 ? "unknown" : g.queued > long(block) ? "false_underrun" : "data_short", maxInterval(self.log[tr::capture], t0, t1),
                    maxInterval(self.log[tr::decoded], t0, t1), sender ? maxInterval(sender->log[tr::capture], t0, t1) : -1.0,
                    sender ? maxInterval(sender->log[tr::pull], t0, t1) : -1.0, j < n ? double(log.v[j].us - g.us) / 1e3 : -1.0,
                    x.last != OutputEnd::none && x.us + 1000 >= g.us ? (double(x.us) - double(g.us)) / 1e3 : -1.0);
    }
}

}  // namespace jamroom::audio::p2::silence
