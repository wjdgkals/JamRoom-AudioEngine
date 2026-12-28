// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// The JamRoom body for a real DAW (docs/DAW_TEST_GUIDE_KO.md; p2bridge
// mode=body) and what it writes down. Peer A plays through the JamRoom Bridge
// plugin, peer B is a virtual participant in this process that sends a quiet
// tone. The output starts locked and opens only by Recover in the plugin.
//
// BL-017: one log for the whole test. Everything is counted for the step of
// the guide the operator says is going on (keys 1..7), so that one run through
// the guide gives one line per step. Report only: no verdict, and nothing in
// the engine depends on it. The log carries no names, addresses or paths.
#include "PairSession.hpp"  // Log
#include "SilenceReport.hpp"
#include "bridge/HostBackend.hpp"

#include <array>
#include <functional>
#include <memory>
#include <string>

namespace jamroom::audio::p2::body {

namespace br = jamroom::bridge;
namespace wl = jamroom::audio::windows_lab;
namespace eng = jamroom::audio::windows_lab::engine;
using ull = unsigned long long;

struct Options {
    P2Config cfg{};
    double seconds{1800}, toneHz{440};
    float amp{0.1f};
    bool dawAxis{};
    U peerRetryUs{500000};
    br::WakeMode wake{br::WakeMode::poll};
    std::string shared{br::defaultName()};  // tests: a region of their own
};
struct Host {
    void (*sleepUs)(void*, U){};     // the bridge thread's short sleep
    void (*threadInit)(void*){};
    Sleeper sleeper{nullptr, steadySleep};
    std::function<char()> command;   // 1..7, x, q or 0
};

inline const char* reasonName(Reason r) {
    switch (r) {
        case Reason::none: return "none";
        case Reason::staleAuthority: return "stale_authority";
        case Reason::duplicate: return "duplicate";
        case Reason::badValue: return "bad_value";
        case Reason::queueFull: return "queue_full";
        case Reason::resultsFull: return "results_full";
        case Reason::expired: return "expired";
        case Reason::staleSource: return "stale_source";
        case Reason::unsafeRevision: return "unsafe_revision";
        case Reason::outputUnavailable: return "output_unavailable";
        case Reason::streamNotReady: return "stream_not_ready";
    }
    return "?";
}

// Counters that only go up, until their owner starts again from 0.
struct Counters {
    enum { underruns, overflows, records, calls, otherSize, bunched, late, sendOffFrames, monoFrames, secondPlugin, noReady, deadline, ticksCut, ticksStart, count };
    std::array<U, count> v{};
    // What came since `was`. A smaller value is a new count: all of it.
    Counters since(const Counters& was) const {
        Counters d;
        for (int i = 0; i < count; ++i) d.v[i] = v[i] >= was.v[i] ? v[i] - was.v[i] : v[i];
        return d;
    }
    Counters& operator+=(const Counters& b) { for (int i = 0; i < count; ++i) v[i] += b.v[i]; return *this; }
};

// BL-055: the plugin's frames are the project's, whose rate can change within a
// step. Counted here as frames of 48 kHz, so that they can be added up.
class At48 {
public:
    playing::Frames operator()(const playing::Frames& now, double rate) {
        static constexpr U playing::Frames::*of[parts]{&playing::Frames::original, &playing::Frames::zeroed, &playing::Frames::gap, &playing::Frames::filled, &playing::Frames::silent};
        bool back = now.lostBlocks < was_.lostBlocks;  // counted from 0 again: nothing to add
        for (const auto m : of) back |= now.*m < was_.*m;
        for (std::size_t i = 0; i < parts; ++i) {
            if (!back) sum_[i] += double(now.*of[i] - was_.*of[i]) * 48000 / rate;
            out_.*of[i] = U(sum_[i] + 0.5);
        }
        if (!back) out_.lostBlocks += now.lostBlocks - was_.lostBlocks;
        was_ = now;
        return out_;
    }

private:
    static constexpr std::size_t parts = 5;
    playing::Frames was_{}, out_{};
    double sum_[parts]{};
};

// One step of the guide. 0: before the first key.
struct Step {
    bool used{};
    double sendOffS{}, oneChannelS{};
    double seconds{}, connectedS{}, openS{}, cleanS{}, longestCleanS{};
    Counters n;
    U recoverPressed{}, recoverApplied{}, stopPressed{}, marks{}, opened{}, refused{};
    std::array<U, 8> faults{};  // by DeviceFault
    float dawPeak{};
    playing::Listening tone, daw;  // the tone in the DAW; the DAW at the peer
    playing::Breaks toneBreaks, dawBreaks;
    // `clean`: the output was open and nothing was missing in it.
    void time(double s, bool connected, bool open, bool clean) {
        seconds += s;
        if (connected) connectedS += s;
        if (open) openS += s;
        cleanS = open && clean ? cleanS + s : 0;
        longestCleanS = std::max(longestCleanS, cleanS);
    }
};

inline void report(pair::Log& log, int i, const Step& s) {
    const auto n = [&](int k) { return ull(s.n.v[std::size_t(k)]); };
    const auto fault = [&](DeviceFault f) { return ull(s.faults[std::size_t(f)]); };
    using C = Counters;
    log.line("BODY step=%d seconds=%.1f connected_s=%.1f output_open_s=%.1f longest_clean_s=%.1f underruns=%llu dropped_blocks=%llu locks no_ready=%llu deadline=%llu you_marked=%llu\n", i,
             s.seconds, s.connectedS, s.openS, s.longestCleanS, n(C::underruns), n(C::overflows), n(C::noReady), n(C::deadline), ull(s.marks));
    log.line("BODY step=%d events opened=%llu recover_pressed=%llu recover_applied=%llu stop_pressed=%llu refused=%llu second_plugin=%llu faults restarted=%llu disconnected=%llu stopped=%llu stalled=%llu view=%llu\n",
             i, ull(s.opened), ull(s.recoverPressed), ull(s.recoverApplied), ull(s.stopPressed), ull(s.refused), n(C::secondPlugin), fault(DeviceFault::restarted),
             fault(DeviceFault::disconnected), fault(DeviceFault::stopped), fault(DeviceFault::stalled), fault(DeviceFault::view));
    log.line("BODY step=%d daw calls=%llu other_size=%llu bunched=%llu late=%llu send_off_s=%.1f one_channel_s=%.1f peak_at_peer=%.4f\n", i, n(C::calls), n(C::otherSize), n(C::bunched), n(C::late),
             s.sendOffS, s.oneChannelS, double(s.dawPeak));
    if (s.tone.seconds() > 0)
        log.line("quality step=%d peer->daw %s original_s=%.2f ticks_cut=%llu ticks_start=%llu\n", i, playing::soundText(s.tone, s.toneBreaks, 48000).c_str(), double(s.tone.frames().original) / 48000, n(C::ticksCut), n(C::ticksStart));
    if (s.daw.seconds() > 0) log.line("quality step=%d daw->peer %s\n", i, playing::soundText(s.daw, s.dawBreaks, 48000).c_str());
}

inline int run(const Options& o, const Host& host, pair::Log& log) {
    br::SharedRegion map;
    if (!map.open(o.shared)) { log.line("BODY error=shared memory (is another version of the plugin loaded?)\n"); return 2; }
    const br::Region& region = *map.get();
    br::HostOptions ho;
    ho.dawTime = o.dawAxis;
    ho.wake = o.wake;
    ho.wakeHandle = map.wakeHandle();
    ho.sleepUs = host.sleepUs;
    ho.threadInit = host.threadInit;
    br::HostBackend bridge(map.get(), ho);
    playing::MeteredDevice metered(bridge);  // what the engine hands to the bridge
    const std::vector<unsigned> peerSizes{unsigned(o.cfg.block)};
    eng::SimDevice peerDevice(peerSizes);
    peerDevice.setInput(1, o.toneHz, o.amp, 0);
    const auto config = [&](U seed) { P2Config c = o.cfg; c.seed = seed; c.input = InputSource::device; return c; };
    StreamLog aLog(4096);  // BL-026: before the engine that writes it
    P2Engine a(metered, config(1001), MonotonicClock{nullptr, steadyUs}, host.sleeper);
    P2Engine b(peerDevice, config(2002), MonotonicClock{nullptr, steadyUs}, host.sleeper);
    a.setStreamLog(&aLog);
    if (!a.connect(b) || !b.connect(a)) { log.line("BODY error=loopback setup failed\n"); return 2; }
    if (b.open(DeviceRequest{"virtual", 48000, 0, 0, 1, 0, ""}) != OpenError::none) { log.line("BODY error=peer b\n"); return 2; }
    b.start();
    const U t0 = steadyUs(nullptr), t0Abs = br::nowUs();
    // 4.5.5j.1 CP2: timed events. abs_us is the system-wide monotonic clock
    // shared with the plugin's process (PcmBridge nowUs), so a host's own log
    // lines can be placed on it.
    const auto event = [&](const char* what, const std::string& detail = "") {
        const U now = br::nowUs();
        log.line("event t_ms=%.3f abs_us=%llu %s %s\n", double(now - t0Abs) / 1e3, ull(now), what, detail.c_str());
    };
    log.line("BODY build commit=%s\n", JAE_BUILD_COMMIT);
    log.line("BODY config block=%u lead=%u aoo_ms=%d seconds=%.0f axis=%s wake=%s bridge_version=%u %s\n", o.cfg.block, o.cfg.lead, o.cfg.aooBufferMs, o.seconds, o.dawAxis ? "daw" : "body",
             br::wakeName(o.wake), br::kVersion, optionsText(o.cfg).c_str());
    log.line("body waiting for the JamRoom Bridge plugin (48 or 44.1 kHz, blocks up to 1024)\n");
    log.line("BODY keys, then Enter: 1..7=this step of the guide begins, x=something sounded wrong, q=end with a summary\n");

    bool aOpen = false, aHears = false, bApplied = false, bPending = false, aAppliedSeen = false;
    U aPlayedAtApply = 0, aEndSeen = 0;
    std::size_t aLogSeen = 0, underrunsShown = 0;
    struct { bool bArr, bPlay, aArr, aPlay, aOut; } seen{};
    U bRecoverId = 0, bNextTry = 0, nextLine = t0, cmd = 10, recoverId = 0;
    br::Refusal lastRefusal = br::Refusal::none;
    unsigned lastRefusedRate = 0;
    std::array<Step, 8> steps{};
    int step = 0;
    steps[0].used = true;
    unsigned sessions = 0;
    double sessionSince = 0, lastT = 0;
    float statusPeak = 0;
    std::string tooLong;  // BL-041: as told
    U refusedEpoch = 0;   // APR-010: the DAW's setting that is too long for any lead. Not tried again until it changes
    U resizedEpoch = 0;   // the one that was opened again for its real blocks
    double rate = 48000;  // BL-055: the project's, of the connection open now or the last one
    At48 at48;
    const auto counters = [&] {
        const auto& d = bridge.dawCalls();
        Counters c;
        c.v = {region.downUnderrun, region.upOverflow, region.hostRecords, d.calls, d.otherSize, d.bunched, d.late, d.sendOffFrames, d.monoFrames, region.busyInstances,
               a.session().outputEndCount(OutputEnd::noReadySources), a.session().outputEndCount(OutputEnd::deadline), metered.meter().cuts(), metered.meter().starts()};
        return c;
    };
    Counters was = counters(), sessionTotal;
    std::array<U, 3> missing{};  // of A's stream: lost, interrupted, breaks
    const auto takeOutages = [&] {
        Outage x{};
        while (a.takeOutage(x)) steps[std::size_t(step)].toneBreaks.add(x, 1000 / rate);
        while (b.takeOutage(x)) if (bApplied) steps[std::size_t(step)].dawBreaks.add(x, 1.0 / 48);
    };
    // Everything since the last call belongs to the step going on.
    const auto account = [&](double t) {
        auto& s = steps[std::size_t(step)];
        const auto now = counters();
        const auto d = now.since(was);
        was = now;
        s.n += d;
        s.sendOffS += double(d.v[Counters::sendOffFrames]) / rate;
        s.oneChannelS += double(d.v[Counters::monoFrames]) / rate;
        sessionTotal += d;
        const auto& pa = a.peerStats(0);
        const std::array<U, 3> m{pa.framesZeroed, pa.framesMissing + pa.framesHeld, pa.gaps};
        const bool whole = m == std::exchange(missing, m) && !d.v[Counters::underruns] && !d.v[Counters::overflows];
        const double passed = t - std::exchange(lastT, t);
        s.time(passed, aOpen, aOpen && a.session().outputOpen(), whole);
        const auto heard = at48(playing::framesOf(pa), rate);
        for (auto& x : steps) {  // each follows the streams, one of them counts
            const bool on = &x == &s;
            x.tone.step(passed, on && aHears && !bridge.faulted(), a.session().outputOpen(), heard);
            x.daw.step(passed, on && bApplied, b.session().outputOpen(), playing::framesOf(b.peerStats(0)));
        }
        const float peak = peerDevice.peak.exchange(0.f);
        s.dawPeak = std::max(s.dawPeak, peak);
        statusPeak = std::max(statusPeak, peak);
        takeOutages();
    };
    // After a.close(): the bridge thread has ended, its histograms can be read.
    const auto sessionEnded = [&](double t, const std::string& why) {
        const auto& d = bridge.dawCalls();
        const auto n = [&](int k) { return ull(sessionTotal.v[std::size_t(k)]); };
        using C = Counters;
        log.line("BODY session=%u from_s=%.1f to_s=%.1f ended=%s rate=%.0f daw_max_block=%u bridge_latency_ms=%.2f records=%llu underruns=%llu dropped_blocks=%llu daw_calls=%llu size_min=%u size_max=%u other_size=%llu "
                 "bunched=%llu late=%llu longest_ms=%.2f body_wake_us p50=%.0f p99=%.0f max=%llu late_records=%llu\n",
                 sessions, sessionSince, t, why.c_str(), rate, bridge.latencyFrames(), double(bridge.latencyFrames()) * 1000 / rate, n(C::records), n(C::underruns), n(C::overflows), n(C::calls),
                 d.smallest.load(), d.largest.load(), n(C::otherSize), n(C::bunched), n(C::late), double(d.longestUs.load()) / 1e3, bridge.wake().q(0.5), bridge.wake().q(0.99),
                 ull(bridge.wake().maxUs), ull(bridge.lateRecords()));
        for (std::size_t k = underrunsShown; k < std::min(underrunsShown + 40, bridge.underrunLogged()); ++k) log.line("%s\n", br::underrunText(bridge.underrun(k), t0Abs).c_str());
        underrunsShown = bridge.underrunLogged();
        bridge.clearWake();
        sessionTotal = {};
    };

    for (;;) {
        const double t = double(steadyUs(nullptr) - t0) / 1e6;
        account(t);
        if (t >= o.seconds) break;
        const char key = host.command ? host.command() : 0;
        if (key == 'q') break;
        if (key == 'x') {
            ++steps[std::size_t(step)].marks;
            log.line("BODY t=%.1f step=%d mark (you heard something wrong)\n", t, step);
        } else if (key >= '1' && key <= '7') {
            step = key - '0';
            auto& s = steps[std::size_t(step)];
            s.used = true;
            s.cleanS = 0;
            log.line("BODY t=%.1f step=%d begins\n", t, step);
        } else if (key) {
            log.line("BODY t=%.1f unknown key (1..7, x or q)\n", t);
        }
        auto& now = steps[std::size_t(step)];
        b.heartbeat();
        b.service();
        Result r{};
        while (b.poll(r))
            if (r.command.id == bRecoverId && r.outcome != Outcome::accepted) {
                if (r.outcome == Outcome::applied) bApplied = b.enableSend();
                bPending = false;
                event("peer_b_recover_result", "id=" + std::to_string(r.command.id) + " outcome=" + (r.outcome == Outcome::applied ? "applied" : "rejected") + " reason=" + reasonName(r.reason) +
                                                   " send=" + std::to_string(int(bApplied)));
            }
        // First signs of each stream (A: B's PCM to the DAW; B: A's PCM from the DAW).
        if (aOpen) {
            const auto& pa = a.peerStats(0);
            const auto& pb = b.peerStats(0);
            const auto first = [&](bool& had, bool has, const char* what) { if (!had && has) { had = true; event(what); } };
            first(seen.bArr, pb.arrivals.load() > 0, "peer_b_first_arrival_from_a");
            first(seen.bPlay, pb.playing.load(), "peer_b_stream_playing");
            first(seen.aArr, pa.arrivals.load() > 0, "a_first_arrival_from_b");
            first(seen.aPlay, pa.playing.load(), "a_stream_playing");
            first(seen.aOut, recoverId && aAppliedSeen && pa.framesPlayed.load() > aPlayedAtApply, "a_first_remote_frames_to_daw");
        }
        for (const std::size_t n = aLog.n.load(std::memory_order_acquire); aLogSeen < n; ++aLogSeen) {
            const auto& g = aLog.v[aLogSeen];
            if (g.from == g.to) continue;
            char d[224];
            std::snprintf(d, sizeof d, "from=%s to=%s tick=%llu at_ms=%.1f arrived=%u since_arrival_ms=%.2f wake_late_ms=%.2f fill=%.3f corr_ppm=%.1f",
                          streamStateName(g.from), streamStateName(g.to), ull(g.tick), (double(g.us) - double(t0)) / 1e3, unsigned(g.arrived),
                          g.sinceArrivalUs == ~U(0) ? -1.0 : double(g.sinceArrivalUs) / 1e3, double(g.wakeLateUs) / 1e3, double(g.fill), g.corrPpm);
            event("a_stream", d);
        }
        if (const auto x = silence::ends(a); x.last != wl::OutputEnd::none && x.us != aEndSeen) {
            aEndSeen = x.us;
            char d[96];
            std::snprintf(d, sizeof d, "reason=%s at_ms=%.1f frame=%llu", wl::outputEndName(x.last), (double(x.us) - double(t0)) / 1e3, ull(x.frame));
            event("a_output_ended", d);
        }
        if (!aOpen) {
            if (const U epoch = region.pluginEpoch.load(std::memory_order_acquire); !bridge.outputs().empty() && epoch != refusedEpoch) {
                const auto e = a.open(DeviceRequest{br::HostBackend::kName, 0, 0, 0, int(o.cfg.sendChannels), 0, ""});
                if (e == OpenError::none) {
                    rate = a.rate();  // the project's
                    was = counters();  // the calls are counted from 0 again; none came yet
                    a.start();
                    aOpen = true;
                    ++sessions;
                    ++now.opened;
                    sessionSince = t;
                    unsigned st = 0, rc = 0;
                    bridge.takeRequests(st, rc);  // baseline: earlier presses do nothing
                    log.line("bridge_open rate=%.0f daw_max_block=%u bridge_latency_frames=%u output=locked (press Recover in the plugin)\n", rate, region.pluginMaxBlock.load(), bridge.latencyFrames());
                    event("a_open");
                    log.line("BODY t=%.1f %s\n", t, silence::leadText(a).c_str());
                    lastRefusal = br::Refusal::none;
                } else if (e == OpenError::callback) {
                    refusedEpoch = epoch;
                    bridge.refuseBlock();
                    ++now.refused;
                    log.line("BODY t=%.1f %s\n", t, silence::leadText(a).c_str());
                } else if (bridge.refusal() != lastRefusal || bridge.refusedRate() != lastRefusedRate) {
                    lastRefusal = bridge.refusal();
                    lastRefusedRate = bridge.refusedRate();
                    ++now.refused;
                    log.line("bridge_refused reason=%s rate=%u\n", br::refusalName(lastRefusal), bridge.refusedRate());
                }
            }
        } else {
            a.heartbeat();
            const auto say = a.summary();
            // APR-010: what the DAW announces need not be what it sends. Before the
            // first Recover its real blocks can still be taken into account.
            const U epoch = region.pluginEpoch.load(std::memory_order_acquire);
            const bool never = a.unservable();
            const bool other = epoch != resizedEpoch && say.lead.enough && say.lead.enough != say.lead.used && say.why == OutputEnd::none && !recoverId;
            if (o.cfg.autoLead && say.output == EngineSummary::Output::locked && t - sessionSince > 0.5 && (never || other)) {
                resizedEpoch = epoch;  // once for each setting
                log.line("BODY t=%.1f the DAW sends %llu frames at once at most, announced %llu: %s\n", t, ull(a.largestCallback()), ull(say.lead.callback),
                         !never ? "opened again for that" : ("NOT SERVED, too many for block=" + std::to_string(o.cfg.block) + ". Use a smaller DAW block or a larger block").c_str());
                a.close();
                account(double(steadyUs(nullptr) - t0) / 1e6);
                sessionEnded(t, never ? "not_served" : "resized");
                aOpen = aHears = false;
                bApplied = false;
                seen = {};
                aAppliedSeen = false;
                recoverId = 0;
                if (never) {
                    refusedEpoch = epoch;
                    bridge.refuseBlock();
                    ++now.refused;
                }
                continue;
            }
            if (const auto w = silence::callbackText(a, a.summary()); !w.empty() && w != tooLong) log.line("BODY t=%.1f %s\n", t, (tooLong = w).c_str());
            if (a.service() == DeviceState::faulted) {
                const auto f = a.session().fault();
                ++now.faults[std::min(std::size_t(f), now.faults.size() - 1)];
                log.line("bridge_fault reason=%s stall=%s -> closed; reopens locked when the plugin is back\n", eng::faultName(f), br::stallName(bridge.stallCause()));
                bridge.publishOutputOn(false);
                a.close();
                account(double(steadyUs(nullptr) - t0) / 1e6);
                sessionEnded(t, eng::faultName(f));
                aOpen = aHears = false;
                bApplied = false;  // B lost A's stream: recovered again when A is back
                seen = {};
                aAppliedSeen = false;
                recoverId = 0;
            } else {
                unsigned stops = 0, recovers = 0;
                bridge.takeRequests(stops, recovers);
                now.stopPressed += stops;
                now.recoverPressed += recovers;
                if (stops) {
                    aHears = false;
                    log.line("plugin_stop -> emergency_stop=%d\n", int(a.emergencyStop()));
                    bridge.publishOutputOn(false);
                }
                if (recovers) {
                    event("plugin_recover_seen");
                    recoverId = ++cmd;
                    const auto res = a.submitRecover(recoverId);
                    const char* outcome = res.outcome == Outcome::accepted ? "accepted" : "rejected";
                    event("a_recover_submitted", std::string("outcome=") + outcome + " reason=" + reasonName(res.reason));
                    log.line("plugin_recover -> %s\n", outcome);
                }
                Result ra{};
                while (a.poll(ra))
                    if (ra.command.id == recoverId && ra.outcome != Outcome::accepted) {
                        if (ra.outcome == Outcome::applied) {
                            aPlayedAtApply = a.peerStats(0).framesPlayed.load();
                            aAppliedSeen = aHears = true;
                            ++now.recoverApplied;
                            const int send = int(a.enableSend());
                            event("a_recover_applied", "send=" + std::to_string(send));
                            log.line("recover_applied send=%d\n", send);
                            bridge.publishOutputOn(true);
                        } else {
                            event("a_recover_rejected", std::string("reason=") + reasonName(ra.reason));
                        }
                    }
            }
        }
        // The virtual peer is this harness's own (it plays nowhere): its
        // Recover needs A's stream, so it is asked while A is open, with a new
        // id every peerRetryUs until applied, and again after A reopens.
        if (aOpen && !bApplied && !bPending && steadyUs(nullptr) >= bNextTry) {
            bRecoverId = ++cmd;
            const auto res = b.submitRecover(bRecoverId);
            bPending = res.outcome == Outcome::accepted;
            bNextTry = steadyUs(nullptr) + o.peerRetryUs;
            event("peer_b_recover_submitted", "id=" + std::to_string(bRecoverId) + " outcome=" + (bPending ? "accepted" : "rejected") + " reason=" + reasonName(res.reason));
        }
        if (const U at = steadyUs(nullptr); at >= nextLine) {
            nextLine = at + 1000000;
            log.line("status t=%.0f open=%d peer_b=%d plugin_alive=%d records=%llu underruns=%llu overflows=%llu daw_peak_at_peer=%.4f\n", double(at - t0) / 1e6, int(aOpen), int(bApplied),
                     int(br::pluginAlive(region, br::nowUs())), ull(region.hostRecords.load()), ull(region.downUnderrun.load()), ull(region.upOverflow.load()), double(std::exchange(statusPeak, 0.f)));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (aOpen) {
        a.emergencyStop();
        bridge.publishOutputOn(false);
        a.close();
        sessionEnded(lastT, "end_of_test");
    }
    b.emergencyStop();
    b.close();
    bridge.close();
    log.line("%s\n", br::underrunCausesText(bridge).c_str());  // BL-002: every session of this body
    log.line("BODY summary seconds=%.1f sessions=%u (send this whole file; docs/DAW_TEST_GUIDE_KO.md 5 says how to read it)\n", lastT, sessions);
    for (std::size_t i = 0; i < steps.size(); ++i)
        if (steps[i].used && steps[i].seconds > 0) report(log, int(i), steps[i]);
    log.line("body done\n");
    return 0;
}

}  // namespace jamroom::audio::p2::body
