// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// BL-001 / BL-003: why and when a listener went silent, from the research
// logs of a finished run (workers stopped). Shared by p2bridge and p2multi.
// Report only: no verdict depends on it.

#include "P2Engine.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace jamroom::audio::p2::silence {

namespace tr = jamroom::audio::windows_lab::trace;
using jamroom::audio::windows_lab::OutputEnd;
using jamroom::audio::windows_lab::outputEndName;
using ull = unsigned long long;

// Read before the bench's own Stop, which ends the output too.
struct Ends {
    U holds{}, heldFrames{}, filledFrames{};  // APR-002, APR-006 (of heldFrames)
    U slackTicks{}, slackExpired{}, slackMaxUs{};  // leadSlack
    U noReady{}, deadline{}, stopped{}, fault{}, other{}, frame{}, us{};
    OutputEnd last{OutputEnd::none};
};
inline Ends ends(const P2Engine& e) {
    const auto& s = e.session();
    return {s.supplyHolds(), s.supplyHeldFrames(), s.supplyFilledFrames(), e.stats().rxSlackTicks.load(), e.stats().rxSlackExpired.load(), e.stats().rxSlackMaxUs.load(),
            s.outputEndCount(OutputEnd::noReadySources), s.outputEndCount(OutputEnd::deadline), s.outputEndCount(OutputEnd::stopped),
            s.outputEndCount(OutputEnd::fault), s.outputEndCount(OutputEnd::other), s.lastOutputEndFrame(), s.lastOutputEndUs(), s.lastOutputEnd()};
}

// BL-041: what the user has to change when the device takes more at once than
// the lead has ready (empty: nothing). No interruption is counted for that.
inline std::string callbackText(const P2Engine& e, const EngineSummary& r) {
    if (!r.callbackTooLong || r.lead.why == LeadInfo::Why::tooLong) return {};  // refused: leadText
    const std::string buffer = std::to_string(e.largestCallback());
    const std::string what = "WARNING sound goes missing at every callback, or does whenever a worker is late: the device takes " + buffer + " frames at once, ";
    if (!r.leadNeeded) return what + "too many for block=" + std::to_string(e.config().block) + ". Start again with a smaller device buffer or a larger block";
    if (e.config().autoLead) return what + "in callbacks of several sizes. Restart the device: lead=" + std::to_string(r.leadNeeded) + " is used then";
    return what + "too many for lead=" + std::to_string(e.config().lead) + ". Start again with lead=" + std::to_string(r.leadNeeded) + " or a smaller device buffer";
}

// APR-010: the lead that is used, and why; for the log after every open().
inline std::string leadText(const P2Engine& e) {
    const auto& l = e.lead();
    char ms[32];
    std::snprintf(ms, sizeof ms, "%.2f", l.addedMs);
    std::string s = "lead set=" + std::to_string(l.set) + " used=" + std::to_string(l.used) + " added_ms=" + ms + " reason=" + leadWhyName(l.why) + " device_buffer=" + std::to_string(l.callback) +
                    " auto=" + std::to_string(int(e.config().autoLead));
    if (l.why == LeadInfo::Why::tooLong)
        s += " NOT OPENED: the device takes " + std::to_string(l.callback) + " frames at once, too many for block=" + std::to_string(e.config().block) + ". Use a smaller device buffer or a larger block";
    return s;
}

// BL-010: the engine's own interruption log (docs/RECOVERY_BL010.md), read
// together with ends(). Only what was out while the output was open. A short
// interruption went by without the user (its ms: the time until the engine recovered by itself); a lasting one is silent until an
// explicit Recover (end: why). They are never added up.
// atEnd: still out when the bench stopped the output.
struct Outages { std::vector<Outage> v, atEnd; U lost{}; };
inline Outages outages(P2Engine& e) {
    Outages r;
    Outage o{};
    while (e.takeOutage(o)) if (o.heard) r.v.push_back(o);
    r.lost = e.outagesLost();
    return r;
}
// After close(): what had not ended at outages(). The bench's own Stop (or the
// close) ended it, except a device fault, which is a lasting one.
inline void finish(P2Engine& e, Outages& r) {
    auto more = outages(e);
    for (const auto& o : more.v)
        (o.end == OutputEnd::stopped || o.result == Outage::Result::closed ? r.atEnd : r.v).push_back(o);
    r.lost = more.lost;
}
inline void print(const char* name, const Outages& x) {
    U shortN = 0, shortMax = 0, shortSum = 0, silent = 0, filled = 0, lasting = 0;
    for (const auto& o : x.v) {
        if (o.recovered()) { ++shortN; shortSum += o.frames; shortMax = std::max(shortMax, o.frames); silent += o.silent; filled += o.filled; }
        lasting += o.lasting();
    }
    std::printf("outages peer=%s short=%llu short_max_ms=%.1f short_total_ms=%.1f short_silent_ms=%.1f short_filled_ms=%.1f lasting=%llu other=%llu out_at_end=%zu log_lost=%llu\n", name, (ull)shortN,
                double(shortMax) / 48, double(shortSum) / 48, double(silent) / 48, double(filled) / 48, (ull)lasting, (ull)(x.v.size() - shortN - lasting), x.atEnd.size(), (ull)x.lost);
    for (const auto& o : x.atEnd)
        std::printf("outage peer=%s slot=%u at_s=%.3f ms=%.1f kind=%s result=out_at_end\n", name, o.slot, double(o.from) / 48000, double(o.frames) / 48, shortageName(o.why));
    std::size_t shown = 0;
    for (const auto& o : x.v) {  // the lasting ones always
        if (!o.lasting() && shown >= 8) continue;
        ++shown;
        std::printf("outage peer=%s slot=%u at_s=%.3f ms=%.1f silent_ms=%.1f filled_ms=%.1f kind=%s result=%s end=%s\n", name, o.slot, double(o.from) / 48000, double(o.frames) / 48,
                    double(o.silent) / 48, double(o.filled) / 48, shortageName(o.why), outageResultName(o.result), outputEndName(o.end));
    }
}

// BL-013 C1: how long before it was needed each participant's data came in.
// Report only, not part of any verdict.
inline void margins(const char* name, const P2Engine& e) {
    for (unsigned i = 0; i < e.peerSlots(); ++i) {
        const auto& m = e.peerStats(i).margin;
        const U n = m.seconds.load();
        if (!n) continue;
        const auto at = [&](double q) {  // lower edge (ms) of the bin that holds this share of the seconds
            U seen = 0;
            for (int b = 0; b < 2 * MarginStats::half; ++b)
                if (double(seen += m.bins[b].load()) > q * double(n)) return double(b - MarginStats::half) * MarginStats::binUs / 1000;
            return double(MarginStats::half) * MarginStats::binUs / 1000;
        };
        std::printf("margin peer=%s slot=%u seconds=%llu blocks=%llu too_late=%llu behind=%llu unsure=%llu worst_ms=%.2f p01_ms=%.1f p10_ms=%.1f p50_ms=%.1f buffer_blocks=%u advised=%u advised_p01=%u\n",
                    name, i, (ull)n, (ull)m.blocks.load(), (ull)m.tooLate.load(), (ull)m.behind.load(), (ull)m.unsure.load(), double(m.worstUs.load()) / 1000,
                    at(0.01), at(0.1), at(0.5), e.bufferBlocks(), e.advisedBlocks(i), e.advisedBlocks(i, n / 100));
    }
}

// APR-005: no interruption is not no loss. interruptions: the stream stopped.
// lost: blocks that never came in time while it went on; they were heard as
// zeros (zeroed_ms) and are no part of original_ms, the sender's own sound.
// filled_ms: concealment in place of either (BL-014), no original. silent_ms:
// neither. asked/came: requests, blocks behind later ones; of_use: those still played. twice: datagrams that had come already (BL-050), dropped.
inline void losses(const char* name, const P2Engine& e) {
    for (unsigned i = 0; i < e.peerSlots(); ++i) {
        const auto& p = e.peerStats(i);
        if (!p.framesPlayed.load()) continue;
        std::printf("loss peer=%s slot=%u interruptions=%llu lost=%llu given_up=%llu zeroed_ms=%.1f original_ms=%.1f filled_ms=%.1f silent_ms=%.1f asked=%llu came=%llu of_use=%llu twice=%llu\n", name, i, (ull)p.gaps.load(),
                    (ull)p.aooLost.load(), (ull)p.givenUp.load(), double(p.framesZeroed.load()) / 48, double(p.framesPlayed.load()) / 48,
                    double(p.framesConcealed.load()) / 48, double(p.framesSilent.load()) / 48, (ull)p.resendAsked.load(),
                    (ull)p.resendCame.load(), (ull)(p.aooResent.load() + p.aooReordered.load()), (ull)p.twice.load());
        if (p.overrunCut.load())  // BL-040: of `lost`, not in zeroed_ms: skipped, not silent
            std::printf("overrun peer=%s slot=%u cut_blocks=%llu\n", name, i, (ull)p.overrunCut.load());  // blocks of the sender
        if (p.waits.load() || p.lateDropped.load() || p.extraMax.load())  // BL-013 C2, BL-010 R2 (adapt=1); late_dropped also BL-031
            std::printf("margin_reserve peer=%s slot=%u extra_blocks=%llu extra_max=%llu waits=%llu wait_blocks=%llu of_them_lost=%llu handed_back=%llu late_dropped=%llu wait_dropped=%llu\n", name, i, (ull)p.extraNow.load(),
                        (ull)p.extraMax.load(), (ull)p.waits.load(), (ull)p.waitBlocks.load(), (ull)p.waitLost.load(), (ull)p.extraBack.load(), (ull)p.lateDropped.load(), (ull)p.waitDropped.load());
    }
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
                  const tr::Trace& self, const tr::Trace* sender, U startUs) {
    const auto ms = [&](U us) { return us >= startUs ? double(us - startUs) / 1e3 : 0.0; };
    const auto r = zeroRuns(out, from, to, 32);
    std::printf("silence peer=%s runs=%llu longest_ms=%.1f total_ms=%.1f first_s=%.3f to_end=%d end_reason=%s end_ms=%.1f ends no_ready=%llu "
                "deadline=%llu stopped=%llu fault=%llu other=%llu stream_events=%zu lost=%llu slack_ticks=%llu slack_expired=%llu slack_max_ms=%.2f holds=%llu held_ms=%.1f held_filled_ms=%.1f\n",
                name, (ull)r.n, double(r.longest) / 48.0, double(r.total) / 48.0, r.n ? double(r.first) / 48000.0 : -1.0, int(r.toEnd),
                outputEndName(x.last), x.last == OutputEnd::none ? -1.0 : ms(x.us), (ull)x.noReady, (ull)x.deadline, (ull)x.stopped,
                (ull)x.fault, (ull)x.other, log.n.load(), (ull)log.lost.load(), (ull)x.slackTicks, (ull)x.slackExpired, double(x.slackMaxUs) / 1e3, (ull)x.holds, double(x.heldFrames) / 48.0, double(x.filledFrames) / 48.0);
    // Each entry into `gap`: what AOO lacked (kind), and the thread stalls just
    // before it: which side stopped (sender device, sender TX worker, this RX
    // worker, this device).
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
                    "kind=%s stall_ms self_dev=%.2f self_rx=%.2f sender_dev=%.2f sender_tx=%.2f stream_back_ms=%.1f output_ended_ms=%.1f\n",
                    name, g.slot, ms(g.us), (ull)g.tick, g.sinceArrivalUs == ~U(0) ? -1.0 : double(g.sinceArrivalUs) / 1e3,
                    double(g.wakeLateUs) / 1e3, double(g.fill), g.corrPpm,
                    shortageName(g.why), maxInterval(self.log[tr::capture], t0, t1),
                    maxInterval(self.log[tr::decoded], t0, t1), sender ? maxInterval(sender->log[tr::capture], t0, t1) : -1.0,
                    sender ? maxInterval(sender->log[tr::pull], t0, t1) : -1.0, j < n ? double(log.v[j].us - g.us) / 1e3 : -1.0,
                    x.last != OutputEnd::none && x.us + 1000 >= g.us ? (double(x.us) - double(g.us)) / 1e3 : -1.0);
    }
}

}  // namespace jamroom::audio::p2::silence
