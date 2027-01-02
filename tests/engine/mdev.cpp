// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5d CP5: deterministic virtual-time test of the multi-participant
// P2 engine. One thread, scripted virtual time, real AOO and loopback UDP
// (127.0.0.1). No audio device is opened, nothing is played.
//
//   mdev [scenario ...]    (no argument: every scenario)
//
// N participants, each a P2Engine with N-1 (or more) participant slots and a
// scripted device whose input is its own identification noise (seed per
// participant). Every listener's stereo output is checked against every
// other participant's signal at once (docs/MULTIPEER.md section 5): per
// 256-frame block, a least-squares fit of the output to all participants'
// signals at their tracked lags; participant p is identified in a block if
// the residual without the others' fitted parts correlates with p's signal
// at >= 0.8 (with one participant this is the vdev criterion). The fitted
// coefficients estimate the gain and pan the personal mix applied.
#include "P2Engine.hpp"
#include "MultiMeasure.hpp"
#include "PlayingQuality.hpp"
#include "WinCrash.hpp"
#include "bridge/HostBackend.hpp"

#include <chrono>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <thread>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
using U = std::uint64_t;

// BL-059: past the engine. An app cannot (tests/consumer/main.cpp).
namespace jamroom::audio::p2 {
struct P2EngineTestAccess {
    static DeviceSession& session(P2Engine& e) { return e.session_; }
    static InputPath& input(P2Engine& e) { return e.input_; }
};
}
static DeviceSession& sessionOf(P2Engine& e) { return P2EngineTestAccess::session(e); }
static InputPath& inputOf(P2Engine& e) { return P2EngineTestAccess::input(e); }

static U vnow = 1000000000;  // virtual microseconds
static U g_t0 = 0;           // test origin (global frame 0)
static void vsleep(void*, U, Wake) {}
// 4.5.5f: a participant's own host clock (independent clocks), ppm off virtual time.
// InputPath takes a clock without context (its input lease): virtual time.
static U hclock(void* c) noexcept {
    if (!c) return vnow;
    const double h = *static_cast<const double*>(c);
    return U(double(vnow) + (double(vnow) - 1e9) * h * 1e-6);
}
// Back to virtual time: when a clock that is `h` ppm fast shows `at`.
static U ofClock(U at, double h) noexcept { return h == 0 ? at : U(std::ceil(1e9 + (double(at) - 1e9) / (1 + h * 1e-6))); }

// ------------------------------------------------------------ manual device

class ManualDevice final : public DeviceBackend {
public:
    std::vector<unsigned> sizes{256};
    U seed{};
    float amp{0.05f};
    std::function<float(U)> genRight;  // BL-015: second input (empty: identification noise of its own)
    std::function<float(U)> gen;  // 4.5.5f quality signals by input frame (empty: identification noise)
    U origin{};
    std::vector<float> left, right;  // as handed to the "driver", device frame index - base
    U base{};                        // 4.5.5f: global frame of left[0] (trimmed in long runs)
    U overCeiling{}, nonFinite{};
    // 4.5.5f clock model (docs/CLOCK_455F.md), deterministic. The device's
    // sample clock runs at 48000 (1 + ppm(t) 1e-6) against virtual time:
    // ppm(t) = ppm + ppmSlope t + ppmSine sin(2 pi t / ppmPeriod), t in s.
    double ppm{}, ppmSlope{}, ppmSine{}, ppmPeriod{600};
    double rate{48000};  // APR-006: nominal (sec() and the analysis count at 48000)
    U jitterUs{};  // callback entry up to this late (the frames are not)
    struct Stall { double at, ms; };
    std::vector<Stall> stalls;  // no callback in [at, at + ms)
    // After a stall: 0 catch up (every callback runs, late); 1 re-anchor like
    // SimDevice (no catch-up: the frame axis falls behind real time); 2 skip
    // like a hardware clock (the skipped frames are lost, the axis stays).
    int stallMode{0};
    unsigned stallQueued{0};  // modes 1 and 2: callbacks that come at once first
    unsigned atOnce_{0};
    unsigned burst{0};  // so many callbacks come at once, always (a host with a larger buffer)
    U gapUs{0}, lastTick_{0};  // callbacks at least this far apart: it catches up only so fast
    U reanchors{}, skippedFrames{}, behindFrames{};  // behindFrames: of mode 1, output and input behind the global axis

    std::vector<std::string> outputs() override { return {"manual"}; }
    bool open(const DeviceRequest& r, Negotiated& a) override {
        unsigned cap = 0;
        for (auto n : sizes) cap = std::max(cap, n);
        a = {rate, int(cap), 2, true, r.inputs == 0};
        a.inputs = inputs_ = r.inputs;
        a.exactInputs = true;
        return true;
    }
    bool start(DeviceSink& s) override {
        sink_ = &s;
        unsigned cap = 0;
        for (auto n : sizes) cap = std::max(cap, n);
        s.started(rate, int(cap));
        j_ = pos_ = 0;
        origin = vnow;
        exact_ = double(vnow);
        // Output and input frames on the global axis: a reopened device
        // continues where the global clock is, not at its old position.
        originFrame_ = U(double(vnow - g_t0) * rate / 1e6);
        if (!started_) inOffset = originFrame_;
        else inFrame_ = originFrame_ - inOffset;
        started_ = true;
        return true;
    }
    void stop() override {}
    void close() override { sink_ = nullptr; }
    void setInputs(int n) { inputs_ = n; }  // of a DAW's track (else: open)
    void fail() { if (sink_) sink_->fault(DeviceFault::error); }  // APR-002: a driver error
    double ppmAt(double us) const {
        const double t = (us - double(g_t0)) / 1e6;
        double v = ppm + ppmSlope * t;
        if (ppmSine != 0) v += ppmSine * std::sin(2 * 3.14159265358979323846 * t / ppmPeriod);
        return v;
    }
    U next() const {
        if (!sink_) return ~U(0);
        U at = U(exact_);
        if (burst) at = U(exact_ + double(burst - 1 - j_ % burst) * sizes[0] * 1e6 / rate);
        if (gapUs) at = std::max(at, lastTick_ + gapUs);
        if (jitterUs) {
            U z = (j_ + 1) * 0x9E3779B97F4A7C15ull ^ seed;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            at += (z ^ (z >> 31)) % (jitterUs + 1);
        }
        for (const auto& st : stalls) {
            const U a = g_t0 + U(st.at * 1e6), b = a + U(st.ms * 1e3);
            if (at < b && at + 1 >= a) at = std::max(at, b);
        }
        return at;
    }
    // Virtual time of a global output frame (the clock's ideal schedule).
    double timeOf(double frame) const {
        if (sched_.empty()) return 0;
        auto it = std::upper_bound(sched_.begin(), sched_.end(), frame, [](double f, const Sched& s) { return f < double(s.frame); });
        const Sched& k = it == sched_.begin() ? *it : *(it - 1);
        return k.us + (frame - double(k.frame)) * k.usPerFrame;
    }
    // Global output frame at a virtual time (inverse of timeOf).
    double frameAt(double us) const {
        if (sched_.empty()) return 0;
        auto it = std::upper_bound(sched_.begin(), sched_.end(), us, [](double t, const Sched& s) { return t < s.us; });
        const Sched& k = it == sched_.begin() ? *it : *(it - 1);
        return double(k.frame) + (us - k.us) / k.usPerFrame;
    }
    double usPerFrame() const { return sched_.empty() ? 1e6 / 48000.0 : sched_.back().usPerFrame; }
    void tick() {
        lastTick_ = vnow;
        const unsigned n = sizes[j_ % sizes.size()];
        const double upf = 1e6 / (rate * (1 + ppmAt(exact_) * 1e-6));
        if (sched_.empty() || std::fabs(sched_.back().usPerFrame - upf) > 1e-12 ||
            std::fabs(sched_.back().us + double(originFrame_ + pos_ - sched_.back().frame) * upf - exact_) > 0.5)
            sched_.push_back({originFrame_ + pos_, exact_, upf});
        const U globalFrame = originFrame_ + pos_;
        float in[maxFrames], in2[maxFrames], l[maxFrames], r[maxFrames];
        for (unsigned i = 0; i < n; ++i) in[i] = gen ? gen(inFrame_ + i) : trace::ident(seed, inFrame_ + i, amp);
        for (unsigned i = 0; inputs_ == 2 && i < n; ++i) in2[i] = genRight ? genRight(inFrame_ + i) : trace::ident(seed + P2Config::rightSeed, inFrame_ + i, amp);
        inFrame_ += n;
        const float* ins[]{in, in2};
        sink_->capture(ins, inputs_, int(n));
        for (unsigned i = 0; i < n; ++i) l[i] = r[i] = 7.f;
        float* outs[]{l, r};
        sink_->render(outs, 2, int(n));
        const U at = globalFrame - base;
        if (left.size() < at) { left.resize(at, 0.f); right.resize(at, 0.f); }
        left.resize(at);
        right.resize(at);
        for (unsigned i = 0; i < n; ++i) {
            if (!std::isfinite(l[i]) || !std::isfinite(r[i])) ++nonFinite;
            if (std::fabs(l[i]) > 0.5f || std::fabs(r[i]) > 0.5f) ++overCeiling;
            left.push_back(l[i]);
            right.push_back(r[i]);
        }
        pos_ += n;
        ++j_;
        exact_ += double(n) * upf;
        if (after) after();
        if (stallMode && double(vnow) > exact_ + 20000 + double(burst) * sizes[0] * 1e6 / rate && ++atOnce_ > stallQueued) {
            atOnce_ = 0;
            if (stallMode == 1) {  // SimDevice: re-anchor, the frames continue from where they were
                behindFrames += U((double(vnow) - exact_) / upf);
                exact_ = double(vnow);
                ++reanchors;
            } else {  // hardware: the clock went on; the missed frames are lost
                const U miss = U((double(vnow) - exact_) / upf);
                pos_ += miss;
                inFrame_ += miss;
                exact_ += double(miss) * upf;
                skippedFrames += miss;
            }
        }
    }
    // Drop stored output before global frame `keep` (long runs).
    void trim(U keep) {
        if (keep <= base) return;
        const U k = std::min<U>(keep - base, left.size());
        left.erase(left.begin(), left.begin() + std::ptrdiff_t(k));
        right.erase(right.begin(), right.begin() + std::ptrdiff_t(k));
        base += k;
    }
    U inOffset{};  // global frame of input frame 0
    std::function<void()> after;  // BL-012 B3: called after every callback

private:
    struct Sched { U frame; double us, usPerFrame; };
    std::vector<Sched> sched_;  // piecewise schedule: frame -> virtual time
    DeviceSink* sink_{};
    int inputs_{1};
    U j_{}, pos_{}, inFrame_{}, originFrame_{};
    double exact_{};
    bool started_{};
};

// BL-022: a DAW with the JamRoom Bridge plugin. The ManualDevice is the DAW's
// audio device; every callback of it is one process() call of the plugin, and
// the engine's device is the body's HostBackend, which is awake `lateUs` later.
namespace br = jamroom::bridge;
struct Daw {
    struct Track final : DeviceSink {
        br::BridgeClient* plugin{};
        float in[2][maxFrames]{};
        int channels{1};  // BL-015
        void started(double, int) noexcept override {}
        void fault(DeviceFault) noexcept override {}
        void capture(const float* const* ins, int ch, int n) noexcept override {
            channels = std::min(ch, 2);
            for (int c = 0; c < channels; ++c) std::copy(ins[c], ins[c] + n, in[c]);
        }
        void render(float* const* outs, int ch, int n) noexcept override {
            const float* ins[]{in[0], in[1]};
            plugin->process(ins, channels, outs, ch, n);
        }
    };
    static U time(void*) noexcept { return vnow; }
    std::unique_ptr<br::Region> region = std::make_unique<br::Region>();
    br::BridgeClient plugin{region.get(), 77};
    std::unique_ptr<br::HostBackend> host;
    Track track;
    U lateUs{300}, seen{}, due{};
    int inputs{1};  // BL-015: channels of the track
    unsigned opens{}, faults{};
    Daw() {
        br::HostOptions o;
        o.manual = true;
        o.clock = {nullptr, time};
        host = std::make_unique<br::HostBackend>(region.get(), o);
        plugin.setClock(o.clock);
        plugin.setMonitorInput(false);
        track.plugin = &plugin;
    }
    // prepareToPlay and the first callback; `most`: the block announced (0: the largest).
    void prepare(ManualDevice& d, unsigned most = 0) {
        if (!most) most = *std::max_element(d.sizes.begin(), d.sizes.end());
        plugin.activate(d.rate, int(most), inputs, true);
        d.setInputs(inputs);
        (void)d.start(track);
    }
    void halt(ManualDevice& d) { d.close(); }                         // no more process() calls
    void release(ManualDevice& d) { d.close(); plugin.deactivate(); }  // releaseResources
    void step() {
        if (const U w = region->upWrite.load(); w != seen) { seen = w; if (!due) due = vnow + lateUs; }
        if (vnow < due) return;
        due = 0;
        host->pump();
    }
};

// ----------------------------------------------------------------- harness

struct Owner {
    P2Engine* e{};
    U nextId{1000};
    U recoverId{};
    bool applied{};
    std::vector<Result> results;
    std::vector<Outage> outages;  // BL-010
    void tick() {
        e->heartbeat();
        Result r{};
        while (e->poll(r)) {
            results.push_back(r);
            if (r.command.kind == CommandKind::recover && r.command.id == recoverId && r.outcome == Outcome::applied)
                applied = e->enableSend();
        }
        Outage o{};
        while (e->takeOutage(o)) outages.push_back(o);
    }
    void recover() {
        recoverId = ++nextId;
        applied = false;
        (void)e->submitRecover(recoverId);
    }
    const Result* find(U id, Outcome o) const {
        for (const auto& r : results) if (r.command.id == id && r.outcome == o) return &r;
        return nullptr;
    }
};

// 4.5.5e: scripted faults at a listener's RX socket boundary, by slot and
// test time (s). mode 1 drop, 2 hold (released in order when the rule ends);
// loss > 0: drop that fraction, deterministically.
struct Rule {
    unsigned slot{};
    double from{}, to{};
    int mode{1};
    double loss{};
    U who{};  // 0: whoever is in the slot; else only that participant incarnation (P2Engine::peerWho)
};
struct FaultPlan {
    std::vector<Rule> rules;
    U n{};
    const P2Engine* eng{};
    // BL-029: the line itself. delayUs: every datagram arrives this much later
    // (a resent block is then one round trip away). Else every swapEvery-th
    // datagram arrives swapUs after its time, behind later ones.
    // cutAt: of the first two datagrams from then on, the first is dropped
    // (cutFirst) or passes, the second arrives swapUs late.
    U delayUs{}, swapEvery{}, swapUs{}, passed{}, cutAt{};
    unsigned cutN{}, cutParts{1};  // cutParts: so many datagrams are one block (BL-015)
    bool cutFirst{};
    // APR-005: a bottleneck that lets through this many datagrams a second,
    // `room` at once, and drops the rest: resent blocks take room from others.
    double perSecond{}, room{8}, level{8};
    U levelAt{}, squeezed{};
    // The round trip of a request alone: answers arrive this much later, the stream does not.
    U answerUs{};
    bool answer{};
    static void isBehind(void* d, bool yes) { static_cast<FaultPlan*>(d)->answer = yes; }
    bool lossByTime{};  // Rule::loss drawn by arrival time: the same blocks whatever else was resent
    std::deque<U> due;
    // BL-013 C4: nothing passes in [stallAt, stallTo); then what waited comes
    // one by one, `apartUs` apart, until the line has caught up.
    U stallAt{}, stallTo{}, apartUs{};
    // BL-037: until jitterTo each datagram takes up to jitterUs longer, in order.
    U jitterUs{}, jitterTo{};
    std::minstd_rand jitter{1};
    int pass(U now) {
        if (jitterUs && now < g_t0 + jitterTo) {
            const U at = now + jitter() % jitterUs;
            due.push_back(due.empty() ? at : std::max(at, due.back()));
            return 2;
        }
        if (stallTo && now >= g_t0 + stallAt && (now < g_t0 + stallTo || (!due.empty() && now < due.back()))) {
            due.push_back(due.empty() ? g_t0 + stallTo : due.back() + apartUs);
            return 2;
        }
        if (answerUs && answer) {
            due.push_back(now + answerUs);
            return 2;
        }
        if (perSecond > 0) {
            level = std::min(room, level + double(now - std::exchange(levelAt, now)) * perSecond / 1e6);
            if (level < 1) { ++squeezed; return 1; }
            level -= 1;
        }
        if (cutAt && now >= g_t0 + cutAt && cutN <= cutParts) {
            if (++cutN <= cutParts) return cutFirst ? 1 : 0;
            if (!swapUs) return 0;
            due.push_back(now + swapUs);
            return 2;
        }
        const bool late = delayUs || (swapEvery && ++passed % swapEvery == 0);
        if (late) due.push_back(now + (delayUs ? delayUs : swapUs));
        return late ? 2 : 0;
    }
    static double t(U now) { return double(now - g_t0) / 1e6; }
    bool on(const Rule& r, unsigned slot, U now) const {
        return r.slot == slot && t(now) >= r.from && t(now) < r.to && (!r.who || (eng && eng->peerWho(slot) == r.who));
    }
    static int verdict(void* d, unsigned slot, U now) {
        auto& p = *static_cast<FaultPlan*>(d);
        for (const auto& r : p.rules)
            if (p.on(r, slot, now)) {
                if (r.loss <= 0) return r.mode;
                U z = (p.lossByTime ? now - g_t0 : ++p.n) * 0x9E3779B97F4A7C15ull;  // splitmix64
                z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
                z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
                return double((z ^ (z >> 31)) % 1000000) < r.loss * 1e6 ? 1 : p.pass(now);
            }
        return p.pass(now);
    }
    static bool release(void* d, unsigned slot, U now) {
        auto& p = *static_cast<FaultPlan*>(d);
        if (!p.due.empty()) {  // not together with hold rules
            if (now < p.due.front()) return false;
            p.due.pop_front();
            return true;
        }
        for (const auto& r : p.rules)
            if (r.mode == 2 && p.on(r, slot, now)) return false;
        return true;
    }
};

// BL-024: every fault of a line at once, one line per sender at a listener.
// All of it follows from the seed and the times, so a run repeats exactly.
struct Path {
    U seed{1};
    static inline double until{21};  // research only: a longer time of trouble
    double from{11}, to{until};
    double jitterMs{};              // each datagram up to this late, order kept
    double spaceMs{};               // what waited comes no closer together than this
    double loss{};                  // fraction lost, one by one
    double aside{}, asideMs{};      // fraction set aside for so long: later ones overtake it
    std::vector<std::pair<double, double>> lost, paused;  // windows (s): nothing arrives; all of it arrives at the end
    U dropped{}, late{}, overtaken{}, waited{};  // waited: until the end of a pause
    U n{}, ownDue{};                // ownDue: the one set aside, alone in the queue
    std::deque<U> due;
    double draw() {
        U z = (seed * 1000003 + ++n) * 0x9E3779B97F4A7C15ull;  // splitmix64
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return double((z ^ (z >> 31)) % 1000000) * 1e-6;
    }
    // Windows of `ms` * (0.3 to 1), `every` seconds apart on average.
    std::vector<std::pair<double, double>> windows(double every, double ms) {
        std::vector<std::pair<double, double>> v;
        if (every <= 0 || ms <= 0) return v;
        for (double t = from + every * draw(); t < to; t += every * (0.5 + draw())) v.push_back({t, t + ms * (0.3 + 0.7 * draw()) / 1000});
        return v;
    }
    int pass(U now) {
        const double t = double(now - g_t0) / 1e6;
        const double a = draw(), b = draw(), c = draw();  // always as many
        const bool on = t >= from && t < to;
        for (const auto& w : lost) if (t >= w.first && t < w.second) { ++dropped; return 1; }
        if (on && a < loss) { ++dropped; return 1; }
        U at = now;
        for (const auto& w : paused) if (t >= w.first && t < w.second) at = std::max(at, g_t0 + U(w.second * 1e6));
        const bool stopped = at > now;
        waited += stopped;
        if (on && !stopped) {
            if (ownDue || (c < aside && !due.empty())) { ++overtaken; return 0; }  // past the one set aside, or past all that wait
            if (c < aside) {
                due.push_back(ownDue = now + U(asideMs * 1000));
                return 2;
            }
            at = now + U(jitterMs * 1000 * b);
        }
        if (spaceMs > 0 && !due.empty()) at = std::max(at, due.back() + U(spaceMs * 1000));
        if (due.empty() && at == now) return 0;
        ownDue = 0;
        due.push_back(due.empty() ? at : std::max(at, due.back()));
        ++late;
        return 2;
    }
    bool release(U now) {
        if (due.empty()) return true;
        if (now < due.front()) return false;
        due.pop_front();
        ownDue = 0;
        return true;
    }
};
struct Paths {
    std::vector<Path> at;  // by slot
    static int verdict(void* d, unsigned slot, U now) { auto& v = static_cast<Paths*>(d)->at; return slot < v.size() ? v[slot].pass(now) : 0; }
    static bool release(void* d, unsigned slot, U now) { auto& v = static_cast<Paths*>(d)->at; return slot >= v.size() || v[slot].release(now); }
};

struct Part {
    std::unique_ptr<ManualDevice> dev;
    std::unique_ptr<Daw> daw;            // BL-022: its device is a DAW's (set before make)
    double awayFrom{-1}, awayTo{-1};     // BL-057: the host calls nothing meanwhile (s)
    std::unique_ptr<P2Engine> eng;
    P2Config::Recovery rec{};            // 4.5.5e recovery settings of this participant
    std::unique_ptr<FaultPlan> fault;    // 4.5.5e faults at this listener (set before make)
    std::unique_ptr<Paths> paths;        // BL-024: or these (set before make)
    std::unique_ptr<trace::Trace> tr;    // 4.5.5e per-callback play mask (set `traced` before make)
    bool traced{};
    Owner own;
    U prevTx{}, maxInterval{}, bursts{}, longestBurst{};
    U seed{};
    float amp{0.05f};
    bool opened{};
    double recoverAt{8};
    std::vector<std::pair<double, double>> txStalls;  // BL-019: TX worker not run in [from, to) seconds
    std::vector<std::pair<double, double>> rxStalls;  // BL-012 B2: the same for the RX worker
    U rxNext{};                                       // Sim::wakeTimes: when it wakes next
    unsigned channels{1};  // BL-015: P2Config::sendChannels
    int inputs{1};         // BL-015: of its device
    bool sinc{};           // BL-016: P2Config::sincResampler
    bool limiter{};        // BL-049: P2Config::limiter
    int repeat{-1};        // BL-050: P2Config::repeatAfter (-1: default, autoRepeat: BL-051 repeatAuto)
    static constexpr int autoRepeat = 100;
    unsigned block{};  // BL-014: its own network block (0: Sim::block)
    double hostPpm{};  // 4.5.5f: this participant's engine clock runs ppm fast against virtual time
    std::vector<float> ref;  // identification signal by its own input frame index
    void press() { if (daw) daw->plugin.requestRecover(); else own.recover(); }  // Recover
};

// BL-016: with MDEV_SINC set every participant hears through the better
// resampler (P2Config::sincResampler). A lost block is then felt for so many
// frames more; the tests that count frames allow for them, and only then.
static U felt() { static const U n = std::getenv("MDEV_SINC") ? U(jamroom::SincTable::taps - 1) : 0; return n; }

struct Sim;
using Event = std::function<void(double t, Sim&)>;

struct Sim {
    std::vector<Part> p;
    U t0{};
    double seconds{18};
    Event event;
    Event fine;  // APR-006: every 50 us, after the devices
    U txSettleUs{10000000};
    bool pace{false};
    bool nominal{false};
    unsigned lead{2};
    int autoLead{-1};                          // APR-010: P2Config::autoLead (-1: default)
    int aooMs{10};
    unsigned block{256};                       // BL-001: network block
    int occ{-1};                               // BL-001: P2Config::Occupancy::mode (-1: default)
    bool dropExcess{true};                     // P2Config::Occupancy::dropExcess
    unsigned stallMs{};                        // BL-022: P2Config::deviceStallMs
    double headSettle{-1};                     // BL-004: P2Config::Occupancy::headSettleSec (-1: default)
    U openGapUs{667};                          // BL-001: device start phases
    int slack{-1};                             // BL-001: P2Config::leadSlack (-1: default)
    int txLate{-1};                            // BL-019: P2Config::txLateBlocks (-1: default)
    bool legacy{false};                        // APR-003: P2Config::previousDefaults()
    bool trim{false};                          // BL-012 B3: P2Config::trimStart
    double trimWindow{1.0};                    // P2Config::trimWindowSec
    int refill{-1};                            // BL-027: P2Config::steadyRefill (-1: default)
    static constexpr int unset = -100;
    int resend{unset};                         // BL-029: P2Config::aooResendLimit (unset: default)
    bool perPeer{false};                       // BL-012 B2: P2Config::slackPerPeer
    bool adapt{false};                         // BL-013 C2: P2Config::adaptive
    P2Config::Adaptive::Policy policy{P2Config::Adaptive::Policy::balanced};  // C4
    U rxLateUs{};                              // wakeTimes: and that much later than it asked for
    bool wakeTimes{false};                     // the RX step runs only when it asked to (rxWorker), not at every 50 us
    std::vector<std::vector<unsigned>> sizes;  // per participant (empty: 256)
    std::vector<std::vector<int>> slotOf;      // [listener][participant] -> slot (mesh)
    std::vector<double>* sendCost{};           // BL-054: real time (us) of every TX step of participant 0 that sent
    bool noRef{false};                         // 4.5.5f: no whole-run references (long runs)

    double now() const { return double(vnow - t0) / 1e6; }
    U frame() const { return U(double(vnow - t0) * 48000.0 / 1e6); }
    // What the owner of a body does (tools/p2bridge.cpp, mode=body).
    void body(Part& q) {
        unsigned stops = 0, recovers = 0;
        if (!q.opened) {
            if (q.daw->host->outputs().empty() || q.eng->open({br::HostBackend::kName, 0, 0, 0, q.inputs, 0, ""}) != OpenError::none) return;
            q.opened = true;
            ++q.daw->opens;
            q.daw->host->takeRequests(stops, recovers);  // what was pressed before does nothing
        } else if (q.eng->service() == DeviceState::faulted) {
            ++q.daw->faults;
            q.eng->close();
            q.opened = false;
        } else {
            q.daw->host->takeRequests(stops, recovers);
            if (stops) (void)q.eng->emergencyStop();
            if (recovers) q.own.recover();
        }
    }
    bool open(std::size_t i) {
        auto& q = p[i];
        if (q.daw) { q.daw->prepare(*q.dev); return true; }
        DeviceRequest r{"manual", unsigned(q.dev->rate), 0, 0, q.inputs, 0, ""};
        if (q.eng->open(r) != OpenError::none) return false;
        q.opened = true;
        return true;
    }
};

static std::unique_ptr<Sim> build(unsigned n, unsigned extra = 0) {
    auto s = std::make_unique<Sim>();
    vnow = 1000000000;  // as run() begins: the engines are made right before it
    s->p.resize(n + extra);
    return s;
}

static void make(Sim& s, unsigned slots) {
    for (std::size_t i = 0; i < s.p.size(); ++i) {
        auto& q = s.p[i];
        q.seed = 1001 + 1000 * i;
        q.dev = std::make_unique<ManualDevice>();
        q.dev->seed = q.seed;
        q.dev->amp = q.amp;
        if (i < s.sizes.size() && !s.sizes[i].empty()) q.dev->sizes = s.sizes[i];
        P2Config c{};
        c.block = q.block ? q.block : s.block;
        if (s.legacy || std::getenv("MDEV_LEGACY")) c.previousDefaults();
        if (s.slack >= 0) c.leadSlack = s.slack != 0;
        if (s.txLate >= 0) c.txLateBlocks = unsigned(s.txLate);
        if (s.occ >= 0) c.occupancy.mode = s.occ;
        c.occupancy.dropExcess = s.dropExcess;
        if (s.headSettle >= 0) c.occupancy.headSettleSec = s.headSettle;
        c.trimStart = s.trim || std::getenv("MDEV_TRIM");
        c.trimWindowSec = s.trimWindow;
        c.deviceStallMs = s.stallMs;
        if (const char* e = std::getenv("MDEV_REFILL")) c.steadyRefill = std::atoi(e) != 0;
        if (s.refill >= 0) c.steadyRefill = s.refill != 0;
        c.slackPerPeer = s.perPeer || std::getenv("MDEV_SLACK_PEER");
        c.adaptive.on = s.adapt;
        c.adaptive.policy = s.policy;
        if (const char* e = std::getenv("MDEV_ADAPT"); e && !s.adapt) (void)c.adaptive.set(e);
        if (s.pace) {
            c.txQuantum = c.block;
            for (auto n : q.dev->sizes) c.txQuantum = std::gcd(c.txQuantum, n);
        }
        // Research: one quantum for every participant, not derived from its
        // callback sizes (a device path whose size pattern is unknown).
        if (const char* e = std::getenv("MDEV_TXQ")) c.txQuantum = unsigned(std::atoi(e));
        c.input = InputSource::device;
        c.seed = q.seed;
        c.amp = q.amp;
        c.sendChannels = q.channels;
        c.sincResampler = q.sinc || std::getenv("MDEV_SINC");
        c.limiter = q.limiter || std::getenv("MDEV_LIMIT");
        if (const char* e = std::getenv("MDEV_REPEAT")) c.repeatAfter = unsigned(std::atoi(e));
        if (q.repeat == Part::autoRepeat) c.repeatAuto = true;
        else if (q.repeat >= 0) c.repeatAfter = unsigned(q.repeat);
        c.lead = s.lead;
        if (s.autoLead >= 0) c.autoLead = s.autoLead != 0;
        if (const char* e = std::getenv("MDEV_AUTOLEAD")) c.autoLead = std::atoi(e) != 0;
        c.aooBufferMs = s.aooMs;
        c.nominalTags = s.nominal;
        c.peers = slots;
        c.recovery = q.rec;
        if (s.resend != Sim::unset) c.aooResendLimit = s.resend;
        // Policy comparison only (docs/CLOCK_455F.md); unset in CTest: the defaults.
        //   A: 4.5.5d (no reset, hold 1, no ramp, AOO resend 5); B: 4.5.5e
        //   (reset at the first playable tick, hold, ramp, resend 5); C: 4.5.5f.
        if (const char* e = std::getenv("MDEV_POLICY")) {
            if (*e == 'A') { c.recovery.resetOnArrival = false; c.recovery.resetOnResume = false; c.recovery.resyncBlocks = 1; c.recovery.rampFrames = 0; c.aooResendLimit = 5; }
            if (*e == 'B') { c.recovery.resetOnArrival = false; c.aooResendLimit = 5; }
        }
        if (const char* e = std::getenv("MDEV_RESEND")) c.aooResendLimit = std::atoi(e);
        if (const char* e = std::getenv("MDEV_OCC")) c.occupancy.mode = std::atoi(e);  // 4.5.5f candidates: 0 off, 1 guard, 2 proportional
        if (const char* e = std::getenv("MDEV_OCC_MAX")) c.occupancy.maxPpm = std::atof(e);
        if (const char* e = std::getenv("MDEV_OCC_GAIN")) c.occupancy.gainPpm = std::atof(e);
        if (const char* e = std::getenv("MDEV_HORIZON")) c.clockHorizonSec = std::atof(e);
        if (const char* e = std::getenv("MDEV_DLL")) c.occupancy.sinkDllHz = float(std::atof(e));
        if (const char* e = std::getenv("MDEV_OCC_FIXED")) c.occupancy.fixedPpm = std::atof(e);
        if (const char* e = std::getenv("MDEV_DROPX")) c.occupancy.dropExcess = std::atoi(e) != 0;
        if (const char* e = std::getenv("MDEV_OCC_SLEW")) c.occupancy.slewPpmPerSec = c.occupancy.goalSlewPpmPerSec = std::atof(e);
        q.eng = std::make_unique<P2Engine>(q.daw ? static_cast<DeviceBackend&>(*q.daw->host) : *q.dev, c, MonotonicClock{&q.hostPpm, hclock}, Sleeper{nullptr, vsleep});
        q.own.e = q.eng.get();
        if (q.fault) q.fault->eng = q.eng.get();
        if (q.fault) q.eng->setRxFault({q.fault.get(), &FaultPlan::verdict, &FaultPlan::isBehind, &FaultPlan::release});
        if (q.paths) q.eng->setRxFault({q.paths.get(), &Paths::verdict, nullptr, &Paths::release});
        if (q.traced) {
            q.tr = std::make_unique<trace::Trace>();
            q.tr->reserve(s.seconds + 2, 64);
            q.eng->setTrace(q.tr.get());
        }
    }
}

// Full mesh among the first n participants.
static void mesh(Sim& s, unsigned n) {
    s.slotOf.assign(s.p.size(), std::vector<int>(s.p.size(), -1));
    for (unsigned i = 0; i < n; ++i)
        for (unsigned j = 0; j < n; ++j)
            if (i != j && (s.slotOf[i][j] = s.p[i].eng->addPeer(*s.p[j].eng, j + 1)) < 0) { std::printf("setup addPeer failed\n"); std::exit(2); }
}

// The scenarios run in virtual time, but the datagrams go through the system:
// on a busy machine it may hand them over later, and a millisecond then is much
// virtual time. What `i` sent is waited for, and it is said if that was needed.
struct Handover {
    U late{}, missing{};
    void after(const Sim& s, std::size_t i, unsigned sent) {
        if (!sent || missing > 20) return;  // some go to nobody here
        const auto there = [&] {
            std::size_t n = 0;
            for (std::size_t j = 0; j < s.p.size(); ++j) n += j != i && s.p[j].eng->rxPort().wait(0);
            return n >= std::min<std::size_t>(sent, s.p.size() - 1);
        };
        if (there()) return;
        for (int ms = 0; ms < 50; ++ms) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (there()) { ++late; return; }
        }
        ++missing;
    }
};

static void run(Sim& s, std::vector<std::size_t> openNow) {
    Handover handover;
    vnow = 1000000000;
    s.t0 = g_t0 = vnow;
    U nextOwner = vnow;
    const U end = s.t0 + U(s.seconds * 1e6);
    std::size_t opened = 0;
    while (vnow < end) {
        // Devices start at different phases (667 us apart), inside the loop.
        while (opened < openNow.size() && vnow >= s.t0 + s.openGapUs * opened) {
            if (!s.open(openNow[opened])) { std::printf("open failed\n"); std::exit(2); }
            ++opened;
        }
        for (auto& q : s.p)
        {
            while (q.dev->next() <= vnow) q.dev->tick();
            if (q.daw) q.daw->step();
        }
        if (s.fine) s.fine(s.now(), s);
        for (auto& q : s.p) {
            bool held = false;
            for (const auto& w : q.txStalls) held |= s.now() >= w.first && s.now() < w.second;
            const unsigned datagrams = q.eng->txPort().sent;
            const auto began = std::chrono::steady_clock::now();
            const auto sent = held ? 0u : q.eng->txStep();
            if (s.sendCost && &q == s.p.data() && q.eng->txPort().sent != datagrams)
                s.sendCost->push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - began).count());
            handover.after(s, std::size_t(&q - s.p.data()), q.eng->txPort().sent - datagrams);
            if (sent && vnow >= s.t0 + s.txSettleUs) {
                if (q.prevTx) q.maxInterval = std::max(q.maxInterval, vnow - q.prevTx);
                q.prevTx = vnow;
                q.bursts += sent > 1;
                q.longestBurst = std::max<U>(q.longestBurst, sent);
            }
        }
        for (auto& q : s.p) {
            bool held = false;
            for (const auto& w : q.rxStalls) held |= s.now() >= w.first && s.now() < w.second;
            if (held || (s.wakeTimes && vnow < q.rxNext)) continue;
            U next = 0;
            while ((next = q.eng->rxStep()) == 0) {}
            q.rxNext = next == 1 ? vnow + 500 : std::min(next == 2 ? next : ofClock(next, q.hostPpm) + s.rxLateUs, vnow + 5000);  // `next` is by its own clock
        }
        if (vnow >= nextOwner) {
            nextOwner += 10000;
            const double t = s.now();
            for (auto& q : s.p) {
                if (q.daw) s.body(q);
                if (!q.opened || (t >= q.awayFrom && t < q.awayTo)) continue;
                q.own.tick();
                q.eng->service();
                q.eng->reap();
                if (q.recoverAt >= 0 && t >= q.recoverAt) { q.press(); q.recoverAt = -1; }
            }
            if (s.event) s.event(t, s);
        }
        vnow += 50;
    }
    if (handover.missing) std::printf("INFO %llu times a datagram did not come within 50 ms (or went to nobody here)%s\n", (unsigned long long)handover.missing, handover.missing > 20 ? "; not waited for any more" : "");
    if (handover.late) std::printf("INFO %llu datagrams were handed over late by the system and waited for\n", (unsigned long long)handover.late);
    if (std::getenv("MDEV_HASH")) {  // to compare builds: every sample every participant was given
        U h = 1469598103934665603ull, n = 0;
        for (auto& q : s.p)
            for (const auto* v : {&q.dev->left, &q.dev->right})
                for (const float x : *v) { std::uint32_t b; std::memcpy(&b, &x, 4); h = (h ^ b) * 1099511628211ull; ++n; }
        std::printf("HASH %016llx %llu\n", (unsigned long long)h, (unsigned long long)n);
    }
    if (s.noRef) return;  // 4.5.5f windowed runs build their references per window
    const U total = s.frame() + 48000;
    for (auto& q : s.p) {
        q.ref.resize(total);
        for (U f = 0; f < total; ++f) q.ref[f] = trace::ident(q.seed, f, q.amp);
    }
}

// --------------------------------------------------------------- analysis

using PerSource = multimeasure::Source;
using Analysis = multimeasure::Result;

// Output of `listener` against the given participants, global frames [from,
// to): tools/MultiMeasure.hpp (three taps per participant, R >= 0.8), without
// re-acquisition (the scenarios' failed blocks are deliberate).
static Analysis analyse(const Sim& s, std::size_t listener, const std::vector<std::size_t>& who, U from, U to, U searchAt = 0, bool reacquire = false) {
    const auto& L = s.p[listener].dev->left;
    const auto& R = s.p[listener].dev->right;
    std::vector<float> mono(L.size());
    for (std::size_t i = 0; i < L.size(); ++i) mono[i] = 0.5f * (L[i] + R[i]);
    std::vector<multimeasure::Ref> refs;
    for (auto q : who) refs.push_back({s.p[q].ref.data(), U(s.p[q].ref.size()), (long long)s.p[q].dev->inOffset});
    multimeasure::Options o;
    o.searchAt = searchAt;
    o.reacquire = reacquire;
    return multimeasure::analyse(mono.data(), L.data(), R.data(), U(L.size()), refs, from, to, o);
}

static int failures = 0;
static void expect(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    failures += !ok;
}
static U sec(double t) { return U(t * 48000); }
static bool clean(const PerSource& p) { return p.lag >= 0 && p.failed == 0 && p.checked > 100; }
static std::vector<std::size_t> others(std::size_t n, std::size_t self) {
    std::vector<std::size_t> v;
    for (std::size_t i = 0; i < n; ++i) if (i != self) v.push_back(i);
    return v;
}
static void print(const char* name, std::size_t listener, const std::vector<std::size_t>& who, const Analysis& a) {
    for (std::size_t q = 0; q < who.size(); ++q) {
        const auto& p = a.src[q];
        std::printf("RESULT %s p%zu->p%zu lag_ms=%.3f lag_range=%ld..%ld checked=%llu failed=%llu corr_min=%.3f gain_m=%.3f gain_l=%.3f gain_r=%.3f\n",
                    name, who[q], listener, p.lag / 48.0, p.lagMin, p.lagMax, (unsigned long long)p.checked,
                    (unsigned long long)p.failed, p.corrMin, p.gM, p.gL, p.gR);
    }
}
static std::size_t hashOut(const Sim& s) {
    std::size_t h = 0;
    for (const auto& q : s.p) {
        for (float v : q.dev->left) h = h * 1000003u ^ std::hash<float>{}(v);
        for (float v : q.dev->right) h = h * 1000003u ^ std::hash<float>{}(v);
    }
    return h;
}

// 4.5.5e: one listener's per-slot stream state and recovery counters.
static void slotLine(const char* tag, std::size_t l, const P2Engine& e) {
    for (unsigned k = 0; k < e.peerSlots(); ++k) {
        const auto& p = e.peerStats(k);
        std::printf("SLOT %s p%zu slot=%u state=%s arrivals=%llu ticks=%llu playing=%llu held_blocks=%llu gaps=%llu starves=%llu "
                    "resyncs=%llu resumes=%llu resets=%llu stale_resets=%llu recover_ticks_max=%llu outage_ticks_max=%llu "
                    "aoo_lost=%llu aoo_stop=%llu aoo_play=%llu played=%llu held=%llu missing=%llu concealed=%llu ramps=%llu\n",
                    tag, l, k, streamStateName(e.peerStream(k)), (unsigned long long)p.arrivals.load(), (unsigned long long)p.ticks.load(),
                    (unsigned long long)p.playing.load(), (unsigned long long)p.heldBlocks.load(), (unsigned long long)p.gaps.load(),
                    (unsigned long long)p.starves.load(), (unsigned long long)p.resyncs.load(), (unsigned long long)p.resumes.load(),
                    (unsigned long long)p.resets.load(), (unsigned long long)p.staleResets.load(),
                    (unsigned long long)p.recoverTicksMax.load(), (unsigned long long)p.outageTicksMax.load(),
                    (unsigned long long)p.aooLost.load(), (unsigned long long)p.aooStop.load(), (unsigned long long)p.aooPlay.load(),
                    (unsigned long long)p.framesPlayed.load(), (unsigned long long)p.framesHeld.load(),
                    (unsigned long long)p.framesMissing.load(), (unsigned long long)p.framesConcealed.load(),
                    (unsigned long long)p.ramps.load());
    }
}

// ------------------------------------------------------------- scenarios

// Steady full mesh of n participants: every ordered pair, every block.
static std::size_t steady(unsigned n, bool print_ = true) {
    auto s = build(n);
    make(*s, n - 1);
    mesh(*s, n);
    std::vector<std::size_t> all;
    for (std::size_t i = 0; i < n; ++i) all.push_back(i);
    run(*s, all);
    const std::string tag = "n" + std::to_string(n);
    U pairs = 0, cleanPairs = 0, over = 0, nonfinite = 0, missOk = 0, slots = 0, late = 0, unknown = 0;
    double latMax = 0, residual = 0;
    for (std::size_t l = 0; l < n; ++l) {
        const auto who = others(n, l);
        const auto a = analyse(*s, l, who, sec(10), sec(17.5));
        if (print_) print(tag.c_str(), l, who, a);
        for (const auto& p : a.src) { ++pairs; cleanPairs += clean(p); latMax = std::max(latMax, p.lag / 48.0); }
        residual = std::max(residual, a.residualWorst);
        const auto& e = *s->p[l].eng;
        for (unsigned k = 0; k < e.peerSlots(); ++k) {
            ++slots;
            missOk += e.peerStats(k).framesMissing.load() == 768;
        }
        over += s->p[l].dev->overCeiling;
        nonfinite += s->p[l].dev->nonFinite;
        late += e.stats().txLate + e.stats().rxLate + e.stats().rxBusy + e.stats().rxOverflow;
        unknown += e.stats().rxUnknown + e.stats().txUnknown;
        if (print_)
            std::printf("STATS %s p%zu handed=%llu silenced=%llu tx_late=%llu rx_late=%llu rx_tick_max_us=%llu recovered=%d\n", tag.c_str(), l,
                        (unsigned long long)e.session().handedOff(), (unsigned long long)e.session().silenced(),
                        (unsigned long long)e.stats().txLate.load(), (unsigned long long)e.stats().rxLate.load(),
                        (unsigned long long)e.stats().rxTickMaxUs.load(), int(s->p[l].own.applied));
    }
    if (print_)
        for (std::size_t l = 0; l < n; ++l) slotLine(tag.c_str(), l, *s->p[l].eng);
    if (print_) {
        expect(cleanPairs == pairs, tag + ": every ordered pair identified in every checked block of the mixed output (" +
                                         std::to_string(cleanPairs) + "/" + std::to_string(pairs) + ")");
        expect(missOk == slots, tag + ": each participant slot misses only the 768 frames before its first RX block");
        expect(over == 0 && nonfinite == 0, tag + ": output ceiling 0.5 and finite on every listener");
        expect(late == 0 && unknown == 0, tag + ": no TX/RX deadline miss, queue busy/overflow or unknown sender");
        std::printf("INFO %s: worst block residual NMSE of the full fit %.3g, largest lag %.3f ms\n", tag.c_str(), residual, latMax);
    }
    return hashOut(*s);
}


// ------------------------------------------------------- 4.5.5e fault cases

static multimeasure::PlayLog playLog(const Part& q) {
    multimeasure::PlayLog L;
    if (!q.tr) return L;
    const auto& log = q.tr->log[trace::pushed];
    for (std::size_t i = 0; i < log.count(); ++i) { L.pos.push_back(log[i].a); L.mask.push_back(log[i].b); }
    L.offset = (long long)q.dev->inOffset;  // device output frame 0 = global frame of the first open
    return L;
}

// Listener 0's view of one participant over [from, to): every block, in order.
struct Track {
    std::vector<U> f0;
    std::vector<char> ok;
    std::vector<long> lag;
};
struct FaultView {
    Analysis a;
    std::vector<Track> tr;  // per analysed participant
};
static FaultView analyseTracked(const Sim& s, std::size_t listener, const std::vector<std::size_t>& who, U from, U to) {
    const auto& L = s.p[listener].dev->left;
    const auto& R = s.p[listener].dev->right;
    std::vector<float> mono(L.size());
    for (std::size_t i = 0; i < L.size(); ++i) mono[i] = 0.5f * (L[i] + R[i]);
    std::vector<multimeasure::Ref> refs;
    for (auto q : who) refs.push_back({s.p[q].ref.data(), U(s.p[q].ref.size()), (long long)s.p[q].dev->inOffset});
    FaultView v;
    v.tr.resize(who.size());
    multimeasure::Options o;
    o.reacquire = true;  // a stream may return at a smaller delay (its queue reset to AOO's nominal buffer)
    o.onBlock = [&](std::size_t q, U f0, long lag) { v.tr[q].f0.push_back(f0); v.tr[q].ok.push_back(1); v.tr[q].lag.push_back(lag); };
    o.onFail = [&](std::size_t q, U f0, long lag) { v.tr[q].f0.push_back(f0); v.tr[q].ok.push_back(0); v.tr[q].lag.push_back(lag); };
    v.a = multimeasure::analyse(mono.data(), L.data(), R.data(), U(L.size()), refs, from, to, o);
    for (auto& t : v.tr) {  // onBlock comes after onFail within a block row: order by frame
        std::vector<std::size_t> idx(t.f0.size());
        for (std::size_t i = 0; i < idx.size(); ++i) idx[i] = i;
        std::stable_sort(idx.begin(), idx.end(), [&](std::size_t x, std::size_t y) { return t.f0[x] < t.f0[y]; });
        Track u;
        for (auto i : idx) { u.f0.push_back(t.f0[i]); u.ok.push_back(t.ok[i]); u.lag.push_back(t.lag[i]); }
        t = u;
    }
    return v;
}

struct GapCase {
    std::string name;
    unsigned n{4};
    std::vector<std::size_t> out{3};  // participants faulted at listener 0
    double at{11}, ms{100};
    int mode{1};                      // 1 drop, 2 hold
    double loss{};                    // instead of an outage: drop this fraction for `ms`
    double ppm{};                     // 4.5.5f: device deviation of the other participants
    bool conceal{false};
    bool nominal{false};
    unsigned lead{2};
    int aooMs{10};
    std::vector<std::vector<unsigned>> sizes;
};
struct GapResult {
    U failedOut{}, engineUnplayed{}, measurementOnly{}, uncovered{}, othersFailed{}, othersInterfered{}, postFailed{}, preFailed{};
    double recoverMs{-1};  // fault end -> first identified block of every faulted participant (worst)
    long lagShift{-100000};       // lag after - lag before (worst; > 0: the delay grew, stale PCM)
    long lagFreshShift{-100000};  // the same with the lag searched again after the fault
    U silencedDuring{}, over{}, gaps{}, starves{}, resumes{}, resets{}, staleResets{}, concealed{}, recoverTicksMax{}, aooLost{}, arrivalResets{};
    U played{}, held{}, missing{};
    bool open{};
};

// No policy override in the environment: the engine defaults are under test.
static bool defaultPolicy() {
    for (const char* v : {"MDEV_LEGACY", "MDEV_POLICY", "MDEV_RESEND", "MDEV_RAMP", "MDEV_RESYNC", "MDEV_RESET", "MDEV_OCC", "MDEV_OCC_MAX", "MDEV_OCC_GAIN", "MDEV_HORIZON", "MDEV_DLL", "MDEV_OCC_FIXED", "MDEV_DROPX", "MDEV_OCC_SLEW", "MDEV_GAP_PPM", "MDEV_TXQ", "MDEV_CLOCK_SECONDS", "MDEV_CLOCK_EVERY"})
        if (std::getenv(v)) return false;
    return true;
}

static GapResult gapRun(const GapCase& c) {
    auto s = build(c.n);
    s->nominal = c.nominal;
    s->lead = c.lead;
    s->aooMs = c.aooMs;
    s->sizes = c.sizes;
    auto& L0 = s->p[0];
    L0.rec.conceal = c.conceal;
    // Policy comparison only (docs/TESTING.md 3c); unset in CTest: the defaults.
    if (const char* e = std::getenv("MDEV_RAMP")) L0.rec.rampFrames = unsigned(std::atoi(e));
    if (const char* e = std::getenv("MDEV_RESYNC")) L0.rec.resyncBlocks = unsigned(std::atoi(e));
    if (const char* e = std::getenv("MDEV_RESET")) L0.rec.resetOnResume = std::atoi(e);
    L0.traced = true;
    L0.fault = std::make_unique<FaultPlan>();
    for (auto q : c.out) L0.fault->rules.push_back({unsigned(q - 1), c.at, c.at + c.ms / 1000.0, c.mode, c.loss});
    make(*s, c.n - 1);
    // 4.5.5f: device deviation under the faults (ppm, -ppm, ppm/2, ... per participant).
    double gapPpm = c.ppm;
    if (const char* e = std::getenv("MDEV_GAP_PPM")) gapPpm = std::atof(e);
    for (std::size_t i = 1; i < s->p.size(); ++i) s->p[i].dev->ppm = (i % 2 ? 1 : -1) * gapPpm / double((i + 1) / 2);
    mesh(*s, c.n);
    U silencedAt = 0, silencedEnd = 0;
    std::vector<U> base(c.n * 9, 0);  // slot counters at 10.5 s (the start-up of the stream is not the fault)
    bool based = false;
    s->event = [&](double t, Sim& m) {
        if (!silencedAt && t >= 10) silencedAt = m.p[0].eng->session().silenced();
        if (!based && t >= 10.5 && (based = true))
            for (unsigned k = 0; k + 1 < c.n; ++k) {
                const auto& st = m.p[0].eng->peerStats(k);
                base[k * 9 + 0] = st.gaps; base[k * 9 + 1] = st.starves; base[k * 9 + 2] = st.resumes; base[k * 9 + 3] = st.resets;
                base[k * 9 + 4] = st.staleResets; base[k * 9 + 5] = st.framesConcealed; base[k * 9 + 6] = st.aooLost; base[k * 9 + 7] = 1;
                base[k * 9 + 8] = st.arrivalResets;
            }
        if (!silencedEnd && t >= 17.5) silencedEnd = m.p[0].eng->session().silenced();
    };
    std::vector<std::size_t> all;
    for (std::size_t i = 0; i < c.n; ++i) all.push_back(i);
    run(*s, all);
    const auto who = others(c.n, 0);
    const auto v = analyseTracked(*s, 0, who, sec(10), sec(17.5));
    print(c.name.c_str(), 0, who, v.a);
    const auto play = playLog(s->p[0]);
    GapResult r;
    r.recoverMs = -1;
    const U faultEnd = sec(c.at + c.ms / 1000.0), faultStart = sec(c.at);
    // Output frames where the fault's start and end arrive: + the stream's
    // delay before the fault (lags are by participant).
    for (std::size_t q = 0; q < who.size(); ++q) {
        const bool faulted = std::find(c.out.begin(), c.out.end(), who[q]) != c.out.end();
        const auto& t = v.tr[q];
        if (!faulted) {
            for (std::size_t i = 0; i < t.f0.size(); ++i) {
                if (t.ok[i]) continue;
                // A block of another participant that failed while a faulted
                // slot carried concealment or AOO loss fill: that signal is
                // in no reference, the fit leaves it in the residual.
                bool conc = false;
                for (auto o : c.out) conc |= play.any(t.f0[i], t.f0[i] + 256, 16 + unsigned(o - 1)) == 1;
                const bool inLoss = c.loss > 0 && t.f0[i] >= faultStart && t.f0[i] < faultEnd + sec(0.1);
                const bool played = play.played(t.f0[i], t.f0[i] + 256, unsigned(who[q] - 1)) == 1;
                if (played && (conc || inLoss)) ++r.othersInterfered;
                else ++r.othersFailed;
            }
            continue;
        }
        // Blocks are output frames; the fault acts at the receiver, so its
        // effect starts after faultStart (by the receive-side delay, less
        // than the lag) and ends before faultEnd + lag.
        long before = -1, after = -1;
        for (std::size_t i = 0; i < t.f0.size(); ++i)
            if (t.f0[i] + 256 <= faultStart && t.ok[i]) before = t.lag[i];
        const U arrStart = faultStart, arrEnd = faultEnd + U(std::max(0L, before));
        U lost = 0;
        for (std::size_t i = 0; i < t.f0.size(); ++i) {
            if (t.f0[i] >= arrEnd && t.ok[i] && after < 0) after = t.lag[i];
            if (!t.ok[i] && t.f0[i] + 256 > faultStart && after < 0) ++lost;
            if (!t.ok[i]) {
                ++r.failedOut;
                const int pl = play.played(t.f0[i], t.f0[i] + 256, unsigned(who[q] - 1));
                if (pl == 0) ++r.engineUnplayed;
                else if (pl == 1 && [&] {  // beside another faulted slot's concealed tail: same rule as above
                             bool conc = false;
                             for (auto o : c.out) conc |= o != who[q] && play.any(t.f0[i], t.f0[i] + 256, 16 + unsigned(o - 1)) == 1;
                             return conc;
                         }()) {
                    ++r.othersInterfered;
                } else if (pl == 1) {
                    ++r.measurementOnly;
                    std::printf("INFO %s: p%zu block at %.4f s failed although played (fault arrives %.4f..%.4f s)\n", c.name.c_str(), who[q],
                                double(t.f0[i]) / 48000, double(arrStart) / 48000, double(arrEnd) / 48000);
                } else ++r.uncovered;
                if (after >= 0) ++r.postFailed;  // after this participant's first identified block past the fault
                if (t.f0[i] + 256 <= arrStart) ++r.preFailed;
            }
        }
        if (before >= 0 && after >= 0) r.lagShift = std::max(r.lagShift, after - before);  // > 0: the delay grew
        // Audible cost of the fault: blocks not heard beyond the fault itself.
        if (after < 0) r.recoverMs = -1e9;
        else if (r.recoverMs > -1e9) r.recoverMs = std::max(r.recoverMs, double(lost) * 256 / 48.0 - (c.loss > 0 ? 0 : c.ms));
        const unsigned k = unsigned(who[q] - 1);
        const auto& st = s->p[0].eng->peerStats(k);
        const U* b = &base[k * 9];
        r.gaps += st.gaps - b[0]; r.starves += st.starves - b[1]; r.resumes += st.resumes - b[2]; r.resets += st.resets - b[3];
        r.staleResets += st.staleResets - b[4]; r.concealed += st.framesConcealed - b[5]; r.aooLost += st.aooLost - b[6];
        r.recoverTicksMax = std::max<U>(r.recoverTicksMax, st.recoverTicksMax);
        r.arrivalResets += st.arrivalResets - b[8];
        r.played += st.framesPlayed; r.held += st.framesHeld; r.missing += st.framesMissing;
    }
    // An independent lag search well after the fault: the stream's delay
    // after recovery, compared with the delay before it (stale PCM or a
    // grown queue would show as a larger lag).
    std::vector<std::size_t> outs(c.out.begin(), c.out.end());
    const U after0 = sec(std::min(17.0 - 8192.0 / 48000, c.at + c.ms / 1000.0 + 0.3));
    const auto fresh = analyse(*s, 0, outs, after0, sec(17.5));
    const auto prior = analyse(*s, 0, outs, sec(10), sec(c.at - 0.01));
    for (std::size_t q = 0; q < outs.size(); ++q) {
        std::printf("INFO %s: p%zu lag before %.3f ms, freshly searched after %.3f ms\n", c.name.c_str(), outs[q], prior.src[q].lag / 48.0,
                    fresh.src[q].lag / 48.0);
        r.lagFreshShift = std::max(r.lagFreshShift, fresh.src[q].lag - prior.src[q].lag);  // > 0: the delay grew
    }
    r.silencedDuring = silencedEnd - silencedAt;
    r.over = s->p[0].dev->overCeiling + s->p[0].dev->nonFinite;
    r.open = s->p[0].eng->session().state() == DeviceState::open;
    slotLine(c.name.c_str(), 0, *s->p[0].eng);
    std::printf("FAULT %s ms=%.1f mode=%s conceal=%d failed=%llu engine_unplayed=%llu measurement_only=%llu uncovered=%llu post_failed=%llu "
                "others_failed=%llu others_interfered=%llu pre_failed=%llu extra_silence_ms=%.2f lag_shift=%ld lag_fresh_shift=%ld locked_callbacks=%llu gaps=%llu starves=%llu resumes=%llu resets=%llu "
                "stale_resets=%llu arrival_resets=%llu recover_ticks_max=%llu concealed=%llu aoo_lost=%llu over=%llu\n",
                c.name.c_str(), c.ms, c.loss > 0 ? "loss" : c.mode == 2 ? "hold" : "drop", int(c.conceal), (unsigned long long)r.failedOut,
                (unsigned long long)r.engineUnplayed, (unsigned long long)r.measurementOnly, (unsigned long long)r.uncovered,
                (unsigned long long)r.postFailed, (unsigned long long)r.othersFailed, (unsigned long long)r.othersInterfered,
                (unsigned long long)r.preFailed, r.recoverMs, r.lagShift, r.lagFreshShift,
                (unsigned long long)r.silencedDuring, (unsigned long long)r.gaps, (unsigned long long)r.starves,
                (unsigned long long)r.resumes, (unsigned long long)r.resets, (unsigned long long)r.staleResets, (unsigned long long)r.arrivalResets,
                (unsigned long long)r.recoverTicksMax, (unsigned long long)r.concealed, (unsigned long long)r.aooLost,
                (unsigned long long)r.over);
    return r;
}

static bool occGuardOn() {
    P2Config c;
    if (const char* e = std::getenv("MDEV_OCC")) c.occupancy.mode = std::atoi(e);
    if (const char* e = std::getenv("MDEV_OCC_MAX")) c.occupancy.maxPpm = std::atof(e);
    return c.occupancy.mode != 0 && c.occupancy.maxPpm > 0;
}

// Shared verdict of an outage that one or more (not all) participants suffer.
static void expectOutage(const GapCase& c, const GapResult& r) {
    const std::string n = c.name + ": ";
    const double blockMs = 256 / 48.0;
    expect(r.othersFailed == 0, n + "the participants without the fault played and identified in every block (independent streams; "
                                    "blocks beside a concealed tail counted apart)");
    expect(r.silencedDuring == 0 && r.open && r.over == 0, n + "no output lock, output within the ceiling");
    // 4.5.5f: with the occupancy guard on, the resampling it applies moves a
    // stream's delay by a few frames (250 ppm: 12 frames a second); stale or
    // old PCM moves it by a block or more. Without the guard, +2 frames.
    const long tol = occGuardOn() ? 32 : 2;
    expect(r.recoverMs > -1e9 && r.postFailed == 0 && r.preFailed == 0 && r.lagShift <= tol && r.lagFreshShift <= tol,
           n + "the faulted stream returns and stays identified, its delay not grown (<= +2 frames, +32 with the guard: no stale or old PCM)");
    // 4.5.5f: AOO zero-fills a block it lost (resend limit 0) and reports it;
    // such a block plays as silence. Any other played-but-unidentified block fails.
    expect(r.measurementOnly <= r.aooLost,
           n + "every failed block is one the engine did not play or AOO reported lost (no unexplained failure)");
    expect(c.conceal ? r.concealed <= 256 * std::max<U>(1, r.gaps) : r.concealed == 0,
           n + (c.conceal ? "concealment within one block per gap" : "no concealment (off)"));
    if (c.ms >= 30 && c.loss <= 0) {
        expect(r.gaps == c.out.size() && r.resumes == c.out.size(), n + "one gap and one resume per faulted participant");
        const bool longGap = c.ms >= 19 * blockMs + 2 * c.aooMs;
        expect(longGap ? r.starves == c.out.size() : r.starves == 0, n + (longGap ? "gap became starved" : "gap stayed below the starved limit"));
        // Silence beyond the fault: AOO's buffer drains first (heard), then
        // the reset padding and the resync hold (AOO buffer blocks + 2).
        const double hold = (std::ceil(c.aooMs * 48.0 / 256) + 2) * blockMs;
        expect(r.recoverMs <= hold + 2 * blockMs, n + "extra silence beyond the fault within the resync hold + 2 blocks");
    }
}


// ------------------------------------------------- 4.5.5f clock deviation

// Real (virtual-time) delay of participant q's signal at listener l over the
// output window [W0, W1) (global frames of l): per identified block, the
// virtual time l's device played the block minus the time q's device took
// it in (each device's own schedule: its ppm, stalls). Bounded memory: local
// copies of the window and references made for it; the lag is searched near
// the previous window's delay (`expUs`, < 0: unknown), so a frame axis that
// drifts by hours of ppm stays within the search range.
struct WinPair {
    bool found{};
    double delayMs{}, minMs{}, maxMs{};
    U checked{}, failed{};
};
static std::vector<WinPair> windowDelay(const Sim& s, std::size_t l, const std::vector<std::size_t>& who, U W0, U W1,
                                        std::vector<double>& expUs) {
    const auto& D = *s.p[l].dev;
    constexpr U pre = 9700;
    std::vector<WinPair> out(who.size());
    if (W0 < D.base + pre || W1 > D.base + D.left.size()) return out;
    const U A = W0 - pre, cnt = W1 - A;
    std::vector<float> mono(cnt), L(cnt), R(cnt);
    for (U j = 0; j < cnt; ++j) {
        L[j] = D.left[A + j - D.base];
        R[j] = D.right[A + j - D.base];
        mono[j] = 0.5f * (L[j] + R[j]);
    }
    std::vector<std::vector<float>> xs(who.size());
    std::vector<multimeasure::Ref> refs;
    std::vector<long long> shift(who.size());
    for (std::size_t k = 0; k < who.size(); ++k) {
        const auto& S = *s.p[who[k]].dev;
        long long expLag = 0;
        if (expUs[k] >= 0) expLag = (long long)std::llround(double(W0) - S.frameAt(D.timeOf(double(W0)) - expUs[k]));
        const long long d = expUs[k] >= 0 ? expLag - 2000 : 0;  // the searched lag stays near 2000
        shift[k] = d;
        const long long io = (long long)S.inOffset;
        long long I0 = (long long)A - 9700 - d - io;
        if (I0 < 0) I0 = 0;
        const long long I1 = (long long)W1 - d - io + 16;
        if (I1 <= I0) return out;
        xs[k].resize(std::size_t(I1 - I0));
        for (long long i = 0; i < I1 - I0; ++i) xs[k][std::size_t(i)] = trace::ident(s.p[who[k]].seed, U(I0 + i), s.p[who[k]].amp);
        refs.push_back({xs[k].data(), U(xs[k].size()), d + io + I0 - (long long)A});
    }
    std::vector<double> sum(who.size()), mn(who.size(), 1e300), mx(who.size(), -1e300);
    std::vector<U> n(who.size());
    multimeasure::Options o;
    o.searchAt = pre;
    o.reacquire = true;
    o.onBlock = [&](std::size_t k, U f0, long lag) {
        const double f = double(A + f0);
        const double sf = f - double(lag + shift[k]);  // q's global frame (output f - lag)
        const double us = D.timeOf(f) - s.p[who[k]].dev->timeOf(sf);
        sum[k] += us; mn[k] = std::min(mn[k], us); mx[k] = std::max(mx[k], us); ++n[k];
    };
    const auto a = multimeasure::analyse(mono.data(), L.data(), R.data(), cnt, refs, pre, cnt, o);
    for (std::size_t k = 0; k < who.size(); ++k) {
        out[k].checked = a.src[k].checked;
        out[k].failed = a.src[k].failed;
        out[k].found = n[k] > 0;
        if (n[k]) {
            out[k].delayMs = sum[k] / double(n[k]) / 1000.0;
            out[k].minMs = mn[k] / 1000.0;
            out[k].maxMs = mx[k] / 1000.0;
            expUs[k] = sum[k] / double(n[k]);
        }
    }
    return out;
}

struct ClockCase {
    std::string name;
    unsigned n{4};
    std::vector<double> ppm, slope, sine, host;  // per participant (missing: 0)
    double sinePeriod{600};
    U jitterUs{};
    std::vector<std::vector<unsigned>> sizes;
    struct St { std::size_t who; double at, ms; };
    std::vector<St> stalls;
    int stallMode{0};
    double seconds{60}, window{2}, every{10}, settle{10};
    int aooMs{10};
    bool pace{false};
    bool quiet{false};
    bool legacy{false};  // P2Config::previousDefaults()
};
struct ClockPair {
    std::size_t l{}, q{};
    std::vector<double> t, delay;
    U checked{}, failed{}, windows{}, missing{};
    double first{}, last{}, lo{1e300}, hi{-1e300};
    double growth() const {  // largest rise of the delay above its lowest earlier value
        double g = 0, m = 1e300;
        for (double d : delay) { m = std::min(m, d); g = std::max(g, d - m); }
        return g;
    }
};
struct ClockResult {
    std::vector<ClockPair> pairs;
    double rangeMax{}, growthMax{}, endGrowthMax{}, delayMax{}, delayMed{}, estErrMax{};
    U excessDrops{}, guardActs{}, corrTicks{};
    double corrMax{};
    U failed{}, checked{}, missingWindows{}, aooLost{}, gaps{}, resets{}, missing{}, steps{}, over{}, silenced{}, late{};
    double fillMean{};
};
static double vec(const std::vector<double>& v, std::size_t i) { return i < v.size() ? v[i] : 0.0; }


struct ClockCount { U aooLost{}, gaps{}, resets{}, missing{}, steps{}, over{}, silenced{}, late{}, excessDrops{}, guardActs{}, corrTicks{}; };
static ClockCount clockCount(const Sim& s) {
    ClockCount k;
    for (std::size_t l = 0; l < s.p.size(); ++l) {
        const auto& E = *s.p[l].eng;
        for (unsigned j = 0; j < E.peerSlots(); ++j) {
            const auto& st = E.peerStats(j);
            k.aooLost += st.aooLost.load();
            k.gaps += st.gaps.load();
            k.resets += st.resets.load();
            k.missing += st.framesMissing.load();
            k.excessDrops += st.excessDrops.load();
            k.guardActs += st.guardActs.load();
            k.corrTicks += st.corrTicks.load();
        }
        k.steps += E.stats().clockSteps.load();
        k.over += s.p[l].dev->overCeiling + s.p[l].dev->nonFinite;
        k.silenced += E.session().silenced();
        k.late += E.stats().txLate + E.stats().rxLate + E.stats().rxBusy + E.stats().rxOverflow;
    }
    return k;
}

static ClockResult clockRun(const ClockCase& cIn) {
    // Research: a longer run of any clock scenario (its own checks then do
    // not apply where they count blocks of the 60 s run).
    ClockCase c = cIn;
    if (const char* e = std::getenv("MDEV_CLOCK_SECONDS")) { c.seconds = std::atof(e); c.quiet = true; }
    if (const char* e = std::getenv("MDEV_CLOCK_EVERY")) c.every = std::atof(e);
    auto s = build(c.n);
    s->seconds = c.seconds;
    s->aooMs = c.aooMs;
    s->sizes = c.sizes;
    s->noRef = true;
    s->pace = c.pace && !std::getenv("MDEV_UNPACED");
    s->legacy = c.legacy;
    for (std::size_t i = 0; i < c.n; ++i) s->p[i].hostPpm = vec(c.host, i);
    make(*s, c.n - 1);
    for (std::size_t i = 0; i < c.n; ++i) {
        auto& d = *s->p[i].dev;
        d.ppm = vec(c.ppm, i);
        d.ppmSlope = vec(c.slope, i);
        d.ppmSine = vec(c.sine, i);
        d.ppmPeriod = c.sinePeriod;
        d.jitterUs = c.jitterUs;
        d.stallMode = c.stallMode;
        for (const auto& st : c.stalls) if (st.who == i) d.stalls.push_back({st.at, st.ms});
    }
    mesh(*s, c.n);
    ClockResult res;
    std::vector<std::vector<double>> exp(c.n, std::vector<double>(c.n - 1, -1.0));
    for (std::size_t l = 0; l < c.n; ++l)
        for (auto q : others(c.n, l)) { ClockPair p; p.l = l; p.q = q; res.pairs.push_back(p); }
    std::vector<U> fillS0(c.n * c.n), fillN0(c.n * c.n);
    double nextWin = c.settle;
    U fs = 0, fn = 0;
    ClockCount base;
    bool based = false;
    s->event = [&](double t, Sim& m) {
        if (!based && t >= c.settle) { based = true; base = clockCount(m); }
        if (t < nextWin + c.window + 0.3) return;
        const double w0 = nextWin;
        nextWin += c.every;
        for (std::size_t l = 0; l < c.n; ++l) {
            auto& D = *m.p[l].dev;
            const U W0 = U(D.frameAt(double(g_t0) + w0 * 1e6)) / 256 * 256, W1 = W0 + U(c.window * 48000);
            const auto who = others(c.n, l);
            const auto w = windowDelay(m, l, who, W0, W1, exp[l]);
            const auto& E = *m.p[l].eng;
            // Estimated device rate (engine clock units) against the true one.
            const double trueRate = 48000.0 * (1 + D.ppmAt(double(vnow)) * 1e-6) / (1 + m.p[l].hostPpm * 1e-6);
            const double err = (E.rxClock().rate() / trueRate - 1) * 1e6;
            if (t > c.settle + 5) res.estErrMax = std::max(res.estErrMax, std::fabs(err));
            for (std::size_t k = 0; k < who.size(); ++k) {
                auto& P = *std::find_if(res.pairs.begin(), res.pairs.end(), [&](const ClockPair& x) { return x.l == l && x.q == who[k]; });
                ++P.windows;
                P.checked += w[k].checked;
                P.failed += w[k].failed;
                const int slot = m.slotOf[l][who[k]];
                const auto& st = E.peerStats(unsigned(slot));
                const U s1 = st.fillSum.load(), n1 = st.fillN.load();
                const std::size_t key = l * c.n + who[k];
                const double fill = n1 > fillN0[key] ? double(s1 - fillS0[key]) / double(n1 - fillN0[key]) / 1000.0 : -1;
                fs += s1 - fillS0[key]; fn += n1 - fillN0[key];
                fillS0[key] = s1; fillN0[key] = n1;
                if (!w[k].found) { ++P.missing; continue; }
                P.t.push_back(w0);
                P.delay.push_back(w[k].delayMs);
                if (P.delay.size() == 1) P.first = w[k].delayMs;
                P.last = w[k].delayMs;
                P.lo = std::min(P.lo, w[k].delayMs);
                P.hi = std::max(P.hi, w[k].delayMs);
                if (!c.quiet || l == 0)
                    std::printf("CLOCKWIN %s t=%.0f p%zu->p%zu delay_ms=%.3f in_window=%.3f..%.3f failed=%llu/%llu fill=%.3f est_err_ppm=%.2f "
                                "corr_ppm=%.1f occ_ref=%llu\n",
                                c.name.c_str(), w0, who[k], l, w[k].delayMs, w[k].minMs, w[k].maxMs, (unsigned long long)w[k].failed,
                                (unsigned long long)w[k].checked, fill, err, double(st.corrMilliPpm.load()) / 1000.0,
                                (unsigned long long)st.occRef.load());
            }
            D.trim(W1 > 2 * 48000 ? W1 - 2 * 48000 : 0);
        }
    };
    std::vector<std::size_t> all;
    for (std::size_t i = 0; i < c.n; ++i) all.push_back(i);
    run(*s, all);
    std::vector<double> lat;
    for (auto& P : res.pairs) {
        res.failed += P.failed;
        res.checked += P.checked;
        res.missingWindows += P.missing;
        if (!P.delay.empty()) {
            res.rangeMax = std::max(res.rangeMax, P.hi - P.lo);
            res.growthMax = std::max(res.growthMax, P.growth());
            res.endGrowthMax = std::max(res.endGrowthMax, P.last - P.first);
            res.delayMax = std::max(res.delayMax, P.hi);
            lat.push_back(P.last);
        }
        std::printf("CLOCKPAIR %s p%zu->p%zu windows=%llu first_ms=%.3f last_ms=%.3f range_ms=%.3f growth_ms=%.3f failed=%llu/%llu missing_windows=%llu\n",
                    c.name.c_str(), P.q, P.l, (unsigned long long)P.windows, P.first, P.last, P.delay.empty() ? -1.0 : P.hi - P.lo, P.growth(),
                    (unsigned long long)P.failed, (unsigned long long)P.checked, (unsigned long long)P.missing);
    }
    if (!lat.empty()) { std::sort(lat.begin(), lat.end()); res.delayMed = lat[lat.size() / 2]; }
    // Counters from the first window on (the start, the locked output before
    // Recover and the joins are not part of the deviation test).
    const auto end = clockCount(*s);
    res.aooLost = end.aooLost - base.aooLost;
    res.gaps = end.gaps - base.gaps;
    res.resets = end.resets - base.resets;
    res.missing = end.missing - base.missing;
    res.steps = end.steps - base.steps;
    res.over = end.over;
    res.silenced = end.silenced - base.silenced;
    res.late = end.late - base.late;
    res.excessDrops = end.excessDrops - base.excessDrops;
    res.guardActs = end.guardActs - base.guardActs;
    res.corrTicks = end.corrTicks - base.corrTicks;
    for (std::size_t l = 0; l < c.n; ++l)
        for (unsigned j = 0; j < s->p[l].eng->peerSlots(); ++j)
            res.corrMax = std::max(res.corrMax, double(s->p[l].eng->peerStats(j).corrMaxMilliPpm.load()) / 1000.0);
    res.fillMean = fn ? double(fs) / double(fn) / 1000.0 : -1;
    for (std::size_t l = 0; l < c.n; ++l) {
        const auto& E = *s->p[l].eng;
        const auto& D = *s->p[l].dev;
        auto& q = s->p[l];
        const auto& input = q.eng->input().probe;
        if (c.pace) {
            expect(!input.underrunSending && !input.overflowFrames && !E.stats().txEnqueueFail,
                   c.name + ": capture and enqueue intact");
            expect(q.longestBurst == 1 && q.maxInterval <= 5400,
                   c.name + ": at most one block per poll, gap <= one period plus poll");
        }
        using Count = unsigned long long;
        std::printf("SUPPLY p%zu cb=%llu..%llu captured=%llu input_underrun=%llu overflow=%llu tx_blocks=%llu tx_max_us=%llu bursts=%llu max_batch=%llu rate=%.4f\n",
                    l, Count(E.stats().minCallback.load()), Count(E.stats().maxCallback.load()), Count(input.frames.load()),
                    Count(input.underrunSending.load()), Count(input.overflowFrames.load()), Count(E.stats().txBlocks.load()),
                    Count(q.maxInterval), Count(q.bursts), Count(q.longestBurst), E.rxClock().rate());
        for (auto sender : others(c.n, l)) {
            const auto& st = E.peerStats(unsigned(s->slotOf[l][sender]));
            std::printf("SLOT_LIFETIME p%zu->p%zu aoo_lost=%llu gaps=%llu ahead_mean=%.2f fill=%.3f\n",
                        sender, l, Count(st.aooLost.load()), Count(st.gaps.load()),
                        double(st.aheadSum.load()) / std::max(1.0, double(st.aheadN.load())),
                        double(st.fillSum.load()) / std::max(1.0, double(st.fillN.load())) / 1000);
        }
        std::printf("CLOCKDEV %s p%zu clock_steps=%llu clock_skipped=%llu not_ready=%llu frames_missing=%llu rx_late=%llu rx_busy=%llu "
                    "rx_overflow=%llu tx_late=%llu rx_wake_late_ticks=%llu reanchors=%llu skipped_frames=%llu\n",
                    c.name.c_str(), l, (unsigned long long)E.stats().clockSteps.load(), (unsigned long long)E.stats().clockSkipped.load(),
                    (unsigned long long)E.stats().notReady.load(), (unsigned long long)E.stats().framesMissing.load(),
                    (unsigned long long)E.stats().rxLate.load(), (unsigned long long)E.stats().rxBusy.load(),
                    (unsigned long long)E.stats().rxOverflow.load(), (unsigned long long)E.stats().txLate.load(),
                    (unsigned long long)E.stats().rxWakeLateTicks.load(), (unsigned long long)D.reanchors,
                    (unsigned long long)D.skippedFrames);
    }
    std::printf("CLOCK %s seconds=%.0f windows_every=%.0f window_s=%.1f delay_med_ms=%.3f delay_max_ms=%.3f range_max_ms=%.3f growth_max_ms=%.3f end_growth_max_ms=%.3f failed=%llu/%llu "
                "missing_windows=%llu aoo_lost=%llu gaps=%llu resets=%llu missing_frames=%llu clock_steps=%llu est_err_max_ppm=%.2f fill_mean=%.3f "
                "over=%llu silenced=%llu late=%llu excess_drops=%llu guard_acts=%llu corr_ticks=%llu corr_max_ppm=%.1f\n",
                c.name.c_str(), c.seconds, c.every, c.window, res.delayMed, res.delayMax, res.rangeMax, res.growthMax, res.endGrowthMax, (unsigned long long)res.failed,
                (unsigned long long)res.checked, (unsigned long long)res.missingWindows, (unsigned long long)res.aooLost,
                (unsigned long long)res.gaps, (unsigned long long)res.resets, (unsigned long long)res.missing, (unsigned long long)res.steps,
                res.estErrMax, res.fillMean, (unsigned long long)res.over, (unsigned long long)res.silenced, (unsigned long long)res.late,
                (unsigned long long)res.excessDrops, (unsigned long long)res.guardActs, (unsigned long long)res.corrTicks, res.corrMax);
    return res;
}
// Stable under the deviation: every window identified, no supply failure, the
// delay of every pair within `range` ms over the run (no persistent growth).
static void expectStable(const ClockCase& c, const ClockResult& r, double range = 1.0) {
    const std::string n = c.name + ": ";
    // At 200 ppm a few blocks are played but not identified: the 3-tap fit
    // of a fractional delay moving 0.05 frame per block (no lost block,
    // gap or missing frame: checked below). At most 1 in 1000.
    expect(r.missingWindows == 0 && r.checked > 0 && r.failed * 1000 <= r.checked,
           n + "every pair identified in every window, at most 1/1000 blocks not (" + std::to_string(r.failed) + "/" +
               std::to_string(r.checked) + ")");
    expect(r.aooLost == 0 && r.gaps == 0 && r.missing == 0, n + "no lost block, stream gap or missing frame after the start");
    expect(r.growthMax <= range, n + "delay of every pair never rose more than " + std::to_string(range).substr(0, 4) +
                                     " ms above an earlier value (no growth; a drained start-up excess is a fall)");
    expect(r.over == 0 && r.silenced == 0, n + "no output lock, output within the ceiling");
}

// ------------------------------------------- 4.5.5f CP6: audio quality
// Synthetic signals only (no recording): sine, exponential sweep, impulses,
// a drum-like pattern (pitched kick, noise snare), multitone, silence; 4 s
// each after 10 s of identification noise on which the delay is found. One
// sender, one listener; the listener's output is measured against the
// signal (docs/CLOCK_455F.md, CP6).
namespace quality {
constexpr double Fs = 48000;
constexpr U Pre = 480000;  // 10 s identification noise (the output opens at 8 s: Recover)
constexpr U Seg = 192000;  // 4 s per signal
enum Kind { sine, sweep, impulse, drum, multitone, silence, kinds };
const char* const kindName[] = {"sine", "sweep", "impulse", "drum", "multitone", "silence"};
constexpr double tones[] = {100, 315, 1000, 3150, 6300, 10000, 15000};
constexpr double sineHz = 997, sineAmp = 0.25;
constexpr double twoPi = 6.283185307179586;

inline double noise(U i) {
    U z = (i + 77) * 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return double((z ^ (z >> 31)) >> 11) / double(1ull << 53) * 2 - 1;
}
inline double sig(U f, U seed) {
    if (f < Pre) return trace::ident(seed, f, 0.05f);
    const U k = (f - Pre) / Seg % kinds, j = (f - Pre) % Seg;
    const double t = double(j) / Fs;
    switch (k) {
    case sine: return sineAmp * std::sin(twoPi * sineHz * t);
    case sweep: {
        const double T = double(Seg) / Fs, L = std::log(20000.0 / 20.0);
        return 0.25 * std::sin(twoPi * 20.0 * T / L * (std::exp(t / T * L) - 1));
    }
    case impulse: return j % 4800 == 2400 ? 0.4 : 0.0;
    case drum: {
        const U h = j % 12000;
        const double th = double(h) / Fs;
        const double kick = 0.3 * std::sin(twoPi * (60 * th + 100 * 0.01 * (1 - std::exp(-th / 0.01)))) * std::exp(-th / 0.15);
        const double snare = h >= 6000 ? 0.15 * noise(f) * std::exp(-double(h - 6000) / Fs / 0.05) : 0.0;
        return kick + snare;
    }
    case multitone: {
        double v = 0;
        for (std::size_t i = 0; i < 7; ++i) v += 0.04 * std::sin(twoPi * tones[i] * t + double(i));
        return v;
    }
    default: return 0;
    }
}

// Least-squares fit of DC + sines at the given frequencies (Hz, output frame
// rate) to x[0..n): amplitudes and the residual power.
struct Fit { std::vector<double> amp; double resid{}; };
inline Fit fit(const float* x, std::size_t n, const std::vector<double>& hz) {
    const std::size_t k = 1 + 2 * hz.size();
    std::vector<double> m(k * k), b(k), row(k);
    for (std::size_t i = 0; i < n; ++i) {
        row[0] = 1;
        for (std::size_t q = 0; q < hz.size(); ++q) {
            const double ph = twoPi * hz[q] * double(i) / Fs;
            row[1 + 2 * q] = std::cos(ph);
            row[2 + 2 * q] = std::sin(ph);
        }
        for (std::size_t r = 0; r < k; ++r) {
            b[r] += row[r] * x[i];
            for (std::size_t c = 0; c < k; ++c) m[r * k + c] += row[r] * row[c];
        }
    }
    std::vector<double> c = b;
    Fit F;
    if (!multimeasure::solve(m, c, k)) { F.resid = 1e9; return F; }
    double e = 0;
    for (std::size_t i = 0; i < n; ++i) {
        double y = c[0];
        for (std::size_t q = 0; q < hz.size(); ++q) {
            const double ph = twoPi * hz[q] * double(i) / Fs;
            y += c[1 + 2 * q] * std::cos(ph) + c[2 + 2 * q] * std::sin(ph);
        }
        e += (x[i] - y) * (x[i] - y);
    }
    F.resid = e / double(n);
    for (std::size_t q = 0; q < hz.size(); ++q) F.amp.push_back(std::hypot(c[1 + 2 * q], c[2 + 2 * q]));
    return F;
}
// Frequency of the strongest sine near `hz` (+-0.5 Hz): grid, then golden section.
inline double findHz(const float* x, std::size_t n, double hz) {
    auto cost = [&](double f) { return fit(x, n, {f}).resid; };
    double best = hz, bc = 1e300;
    for (double f = hz - 0.5; f <= hz + 0.5; f += 0.02) {
        const double c = cost(f);
        if (c < bc) { bc = c; best = f; }
    }
    double a = best - 0.02, d = best + 0.02;
    const double g = 0.6180339887498949;
    double b = d - g * (d - a), c = a + g * (d - a), fb = cost(b), fc = cost(c);
    for (int i = 0; i < 40; ++i) {
        if (fb < fc) { d = c; c = b; fc = fb; b = d - g * (d - a); fb = cost(b); }
        else { a = b; b = c; fb = fc; c = a + g * (d - a); fc = cost(c); }
    }
    return 0.5 * (a + d);
}
inline void fft(std::vector<std::complex<double>>& a) {
    const std::size_t n = a.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const double ang = -twoPi / double(len);
        const std::complex<double> w(std::cos(ang), std::sin(ang));
        for (std::size_t i = 0; i < n; i += len) {
            std::complex<double> v(1);
            for (std::size_t j = 0; j < len / 2; ++j) {
                const auto u = a[i + j], t = a[i + j + len / 2] * v;
                a[i + j] = u + t;
                a[i + j + len / 2] = u - t;
                v *= w;
            }
        }
    }
}
// Third-octave band energies (25 Hz - 16 kHz) of x[0..n).
inline std::vector<double> bands(const std::vector<double>& x) {
    std::size_t N = 1;
    while (N < x.size()) N <<= 1;
    std::vector<std::complex<double>> a(N);
    for (std::size_t i = 0; i < x.size(); ++i) a[i] = x[i];
    fft(a);
    std::vector<double> e;
    for (int b = -16; b <= 12; ++b) {  // centres 1000 * 2^(b/3): 25 Hz .. 16 kHz
        const double c = 1000 * std::pow(2.0, b / 3.0), lo = c / std::pow(2.0, 1 / 6.0), hi = c * std::pow(2.0, 1 / 6.0);
        double s = 0;
        for (std::size_t i = std::size_t(lo * double(N) / Fs); i <= std::size_t(hi * double(N) / Fs) && i < N / 2; ++i) s += std::norm(a[i]);
        e.push_back(s);
    }
    return e;
}

struct Cond {
    std::string name;
    double ppmS{}, ppmL{};       // sender, listener device clocks
    double stallMs{};            // listener stall at 8.6 s (SimDevice re-anchor): the guard drains it
    double gapEvery{};           // one block of the stream dropped at the listener every so many s (from 11 s)
    int occ{-1};                 // Sim::occ
    double senderStallMs{};      // the same for the sender: its blocks come that much later from then on
    bool sinc{};                 // BL-016: P2Config::sincResampler
};
struct Stats {
    double ampErrDb{}, pitchCents{}, thdnDb{-300}, thdnGapDb{-300};  // worst over the segments (3.6 s fits: with timing wander)
    double refill{};             // BL-004: the correction at the end (ppm)
    double thdnShortDb{-300};    // worst 100 ms fit (phase free): distortion without the slow wander
    double clickStartMax{}, clickEndMax{};  // at the gap's start (first 1000 frames) / after (resume)
    double sweepDevDb{}, sweepDevHfDb{};
    double impEnergyMinDb{1e9}, impEnergyMaxDb{-1e9}, impPeakMin{1e9};
    double drumErrDb{};
    double mtAmpErrDb{}, mtResidDb{-300};
    double silencePeak{};
    U clicks{}, clicksInGaps{};
    double clickMax{};           // largest second difference at a gap / the sine's own
    U segs[kinds]{};
};

inline Stats run(const Cond& c, double seconds) {
    auto s = build(2);
    s->seconds = seconds;
    s->noRef = true;
    s->occ = c.occ;
    if (c.senderStallMs > 0) { s->wakeTimes = true; s->lead = 8; s->headSettle = 2; }
    if (c.gapEvery > 0) {
        s->p[0].fault = std::make_unique<FaultPlan>();
        for (double t = 11; t < seconds; t += c.gapEvery) s->p[0].fault->rules.push_back({0, t, t + 256.0 / 48000.0, 1, 0});
    }
    s->p[0].sinc = c.sinc;
    make(*s, 1);
    const U seed = s->p[1].seed;
    s->p[1].dev->gen = [seed](U f) { return float(sig(f, seed)); };
    s->p[0].dev->gen = [](U) { return 0.f; };
    s->p[1].dev->ppm = c.ppmS;
    s->p[0].dev->ppm = c.ppmL;
    if (c.stallMs > 0) { s->p[0].dev->stallMode = 1; s->p[0].dev->stalls.push_back({8.6, c.stallMs}); }
    if (c.senderStallMs > 0) { s->p[1].dev->stallMode = 1; s->p[1].dev->stalls.push_back({8.6, c.senderStallMs}); }
    mesh(*s, 2);
    run(*s, {0, 1});
    if (c.senderStallMs > 0) std::printf("INFO %s: correction now %.0f ppm, gaps %llu\n", c.name.c_str(), double(s->p[0].eng->peerStats(0).corrMilliPpm) / 1000, (unsigned long long)s->p[0].eng->peerStats(0).gaps);
    const auto& out = s->p[0].dev->left;
    const long long n = (long long)out.size();
    // Delay (output frame - input frame) on the identification noise.
    auto corrAt = [&](long long o0, long long len, long long D) {
        double xy = 0, xx = 0, yy = 0;
        for (long long o = o0; o < o0 + len; ++o) {
            const long long f = o - D;
            if (f < 0 || o >= n) return 0.0;
            const double y = sig(U(f), seed);
            xy += out[std::size_t(o)] * y; xx += double(out[std::size_t(o)]) * out[std::size_t(o)]; yy += y * y;
        }
        return xx > 0 && yy > 0 ? xy / std::sqrt(xx * yy) : 0.0;
    };
    long long D = -1;
    double best = 0;
    for (long long d = 0; d < 20000; ++d) {
        const double r = corrAt(460800, 2048, d);
        if (r > best) { best = r; D = d; }
    }
    Stats st;
    st.refill = double(s->p[0].eng->peerStats(0).corrMilliPpm) / 1000;
    if (D < 0 || best < 0.9) { std::printf("QUALITY %s no delay found (corr %.3f)\n", c.name.c_str(), best); st.ampErrDb = 1e9; return st; }
    const double ratio = (1 + c.ppmS * 1e-6) / (1 + c.ppmL * 1e-6);  // sender frames per listener frame
    const long long M = 9600;  // 0.2 s margins at each segment edge
    // Gaps at the listener, in output frames: excluded windows.
    std::vector<std::pair<long long, long long>> gaps;
    if (c.gapEvery > 0)
        for (const auto& r : s->p[0].fault->rules) {
            const long long o = (long long)s->p[0].dev->frameAt(double(g_t0) + r.from * 1e6) - (long long)s->p[0].dev->base;
            gaps.push_back({o, o + 4800});
        }
    auto inGap = [&](long long o) { for (auto& g : gaps) if (o >= g.first && o < g.second) return true; return false; };
    const double d2Sine = sineAmp * std::pow(twoPi * sineHz / Fs, 2);
    for (U k = 0;; ++k) {
        const U f0 = Pre + k * Seg;
        const long long o0 = (long long)f0 + D + M, o1 = (long long)(f0 + Seg) + D - M;
        if (o1 + 2000 >= n) break;
        const int kind = int(k % kinds);
        // Track the delay on broadband segments (+-300 frames).
        if (kind == sweep || kind == impulse || kind == drum) {
            long long bd = D;
            double br = 0;
            const long long mid = (o0 + o1) / 2 - 24000;
            for (long long d = D - 300; d <= D + 300; ++d) {
                const double r = corrAt(mid, 48000, d);
                if (r > br) { br = r; bd = d; }
            }
            if (br > 0.5) D = bd;
        }
        const long long a0 = (long long)f0 + D + M, a1 = (long long)(f0 + Seg) + D - M;
        ++st.segs[kind];
        std::vector<float> x(out.begin() + a0, out.begin() + a1);
        const bool anyGap = [&] { for (long long o = a0; o < a1; ++o) if (inGap(o)) return true; return false; }();
        switch (kind) {
        case sine: {
            // Clean stretches (outside gaps) for the fit; clicks over the whole.
            std::vector<float> clean;
            for (long long o = a0; o < a1; ++o) if (!inGap(o)) clean.push_back(out[std::size_t(o)]);
            const double hzExp = sineHz * ratio;
            if (!anyGap) {
                const double hz = findHz(clean.data(), clean.size(), hzExp);
                const auto F = fit(clean.data(), clean.size(), {hz});
                st.ampErrDb = std::max(st.ampErrDb, std::fabs(20 * std::log10(F.amp[0] / sineAmp)));
                st.pitchCents = std::max(st.pitchCents, std::fabs(1200 * std::log2(hz / hzExp)));
                st.thdnDb = std::max(st.thdnDb, 10 * std::log10(F.resid / (F.amp[0] * F.amp[0] / 2)));
                for (std::size_t w = 0; w + 4800 <= clean.size(); w += 4800) {
                    const auto G = fit(clean.data() + w, 4800, {hz});
                    st.thdnShortDb = std::max(st.thdnShortDb, 10 * std::log10(G.resid / (G.amp[0] * G.amp[0] / 2)));
                }
            } else {
                // Gap segments: 100 ms fits wholly between gaps (the stream
                // may resume at a new phase): distortion between the gaps.
                for (long long w = a0; w + 4800 <= a1; w += 4800) {
                    bool g = false;
                    for (long long o = w; o < w + 4800 && !g; o += 64) g = inGap(o);
                    if (g || inGap(w + 4799)) continue;
                    const auto G = fit(&out[std::size_t(w)], 4800, {hzExp});
                    st.thdnGapDb = std::max(st.thdnGapDb, 10 * std::log10(G.resid / (G.amp[0] * G.amp[0] / 2)));
                }
            }
            for (long long o = a0 + 2; o < a1; ++o) {
                const double d2 = std::fabs(double(out[std::size_t(o)]) - 2.0 * out[std::size_t(o - 1)] + out[std::size_t(o - 2)]);
                if (d2 > 4 * d2Sine) {
                    if (inGap(o)) ++st.clicksInGaps; else ++st.clicks;
                }
                if (inGap(o)) {
                    st.clickMax = std::max(st.clickMax, d2 / d2Sine);
                    for (auto& g : gaps)
                        if (o >= g.first && o < g.second) {
                            // The stream's last block plays ~lead blocks after the drop: start = first 2000 frames.
                            if (o < g.first + 2000) st.clickStartMax = std::max(st.clickStartMax, d2 / d2Sine);
                            else st.clickEndMax = std::max(st.clickEndMax, d2 / d2Sine);
                        }
                }
            }
            break;
        }
        case sweep: {
            if (anyGap) break;
            std::vector<double> xo(x.begin(), x.end()), xr(x.size());
            for (std::size_t i = 0; i < xr.size(); ++i) xr[i] = sig(U(a0 + (long long)i - D), seed);
            const auto bo = bands(xo), br = bands(xr);
            for (std::size_t b = 0; b < bo.size(); ++b) {
                const double dev = std::fabs(10 * std::log10(bo[b] / br[b]));
                st.sweepDevDb = std::max(st.sweepDevDb, dev);
                if (b >= 23) st.sweepDevHfDb = std::max(st.sweepDevHfDb, dev);  // 5 kHz and up
            }
            break;
        }
        case impulse: {
            for (U j = 2400; j < Seg; j += 4800) {
                const long long oe = (long long)(f0 + j) + D;
                if (oe < a0 + 200 || oe > a1 - 200 || inGap(oe) || inGap(oe - 2000)) continue;
                long long pk = oe;
                for (long long o = oe - 150; o <= oe + 150; ++o) if (std::fabs(out[std::size_t(o)]) > std::fabs(out[std::size_t(pk)])) pk = o;
                double e = 0;
                for (long long o = pk - 48; o <= pk + 48; ++o) e += double(out[std::size_t(o)]) * out[std::size_t(o)];
                const double db = 10 * std::log10(e / (0.4 * 0.4));
                st.impEnergyMinDb = std::min(st.impEnergyMinDb, db);
                st.impEnergyMaxDb = std::max(st.impEnergyMaxDb, db);
                st.impPeakMin = std::min(st.impPeakMin, std::fabs(out[std::size_t(pk)]) / 0.4);
            }
            break;
        }
        case drum: {
            for (U j = 0; j < Seg; j += 6000) {
                const long long oe = (long long)(f0 + j) + D;
                if (oe < a0 || oe + 480 > a1 || inGap(oe) || inGap(oe + 480) || inGap(oe - 2000)) continue;
                double eo = 0, er = 0;
                for (long long o = oe; o < oe + 480; ++o) {
                    eo += double(out[std::size_t(o)]) * out[std::size_t(o)];
                    const double y = sig(U(o - D), seed);
                    er += y * y;
                }
                st.drumErrDb = std::max(st.drumErrDb, std::fabs(10 * std::log10(eo / er)));
            }
            break;
        }
        case multitone: {
            if (anyGap) break;
            const double r = findHz(x.data(), x.size(), 1000 * ratio) / 1000;
            std::vector<double> hz;
            for (double t : tones) hz.push_back(t * r);
            const auto F = fit(x.data(), x.size(), hz);
            for (double a : F.amp) st.mtAmpErrDb = std::max(st.mtAmpErrDb, std::fabs(20 * std::log10(a / 0.04)));
            st.mtResidDb = std::max(st.mtResidDb, 10 * std::log10(F.resid / (7 * 0.04 * 0.04 / 2)));
            break;
        }
        case silence:
            for (float v : x) st.silencePeak = std::max(st.silencePeak, double(std::fabs(v)));
            break;
        }
    }
    const auto& P = s->p[0].eng->peerStats(0);
    std::printf("QUALITY %s segments=%llu amp_err_db=%.4f pitch_err_cents=%.4f thdn_db=%.1f thdn_between_gaps_db=%.1f sweep_dev_db=%.3f "
                "sweep_dev_hf_db=%.3f impulse_energy_db=%.3f..%.3f impulse_peak_min=%.3f drum_err_db=%.3f multitone_amp_err_db=%.4f "
                "multitone_resid_db=%.1f silence_peak=%.2e clicks=%llu clicks_in_gaps=%llu gap_click_max=%.1f (start %.1f, resume %.1f) thdn_100ms_db=%.1f corr_max_ppm=%.1f gaps=%llu\n",
                c.name.c_str(), (unsigned long long)(st.segs[0] + st.segs[1] + st.segs[2] + st.segs[3] + st.segs[4] + st.segs[5]),
                st.ampErrDb, st.pitchCents, st.thdnDb, st.thdnGapDb, st.sweepDevDb, st.sweepDevHfDb, st.impEnergyMinDb, st.impEnergyMaxDb,
                st.impPeakMin, st.drumErrDb, st.mtAmpErrDb, st.mtResidDb, st.silencePeak, (unsigned long long)st.clicks,
                (unsigned long long)st.clicksInGaps, st.clickMax, st.clickStartMax, st.clickEndMax, st.thdnShortDb, double(P.corrMaxMilliPpm.load()) / 1000, (unsigned long long)P.gaps.load());
    return st;
}
}  // namespace quality

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { std::fprintf(stderr, "winsock\n"); return 2; }
    jamroom::audio::testing::installCrashReport();
#endif
    aoo_initialize();
    std::map<std::string, std::function<void()>> tests;

    tests["n2"] = [] { steady(2); };
    tests["n3"] = [] { steady(3); };
    tests["n4"] = [] {
        const auto h = steady(4);
        expect(steady(4, false) == h, "n4: deterministic (identical output of all four listeners on rerun)");
    };
    tests["n6"] = [] { steady(6); };
    tests["n8"] = [] { steady(8); };

    // Personal mix: listener 0 sets gain, pan and mute per participant.
    tests["mix"] = [] {
        auto s = build(4);
        s->nominal = true;  // sample-exact transport: fitted gains are exact
        make(*s, 3);
        mesh(*s, 4);
        U idGain = 0, idPan = 0, idMute = 0, idUnmute = 0, idState = 0;
        bool a = false, b = false, c = false;
        s->event = [&](double t, Sim& m) {
            auto& e = *m.p[0].eng;
            auto& o = m.p[0].own;
            if (!a && t >= 10.5) {
                a = true;
                idGain = ++o.nextId; idPan = ++o.nextId; idMute = ++o.nextId;
                expect(e.submitMix(idGain, 0, CommandKind::gain, 0.5f).outcome == Outcome::accepted, "mix: gain 0.5 for slot 0 accepted");
                expect(e.submitMix(idPan, 1, CommandKind::pan, -1.f).outcome == Outcome::accepted, "mix: pan -1 for slot 1 accepted");
                expect(e.submitMix(idMute, 2, CommandKind::mute, 0.f, true).outcome == Outcome::accepted, "mix: mute slot 2 accepted");
            }
            if (!b && t >= 12) { b = true; idState = ++o.nextId; (void)e.submitState(idState); }
            if (!c && t >= 13.5) { c = true; idUnmute = ++o.nextId; (void)e.submitMix(idUnmute, 2, CommandKind::mute, 0.f, false); }
        };
        run(*s, {0, 1, 2, 3});
        const auto& o = s->p[0].own;
        expect(o.find(idGain, Outcome::applied) && o.find(idPan, Outcome::applied) && o.find(idMute, Outcome::applied) &&
               o.find(idUnmute, Outcome::applied), "mix: gain, pan, mute and unmute applied by the device callback");
        const auto who = others(4, 0);  // slot k = participant k+1 (added in order)
        const auto w1 = analyse(*s, 0, who, sec(11), sec(13.4));
        print("mix-a", 0, who, w1);
        const auto w2 = analyse(*s, 0, who, sec(14), sec(17.5));
        print("mix-b", 0, who, w2);
        auto approx = [](double v, double want) { return std::fabs(v - want) < 0.01; };
        expect(clean(w1.src[0]) && approx(w1.src[0].gL, 0.5) && approx(w1.src[0].gR, 0.5), "mix: participant 1 at gain 0.5 on both channels");
        expect(clean(w1.src[1]) && approx(w1.src[1].gL, 1.0) && approx(w1.src[1].gR, 0.0), "mix: participant 2 panned hard left (L 1, R 0)");
        expect(w1.src[2].failed == w1.src[2].checked && w1.src[2].gMaxAbs < 0.01, "mix: participant 3 muted: absent from every block");
        expect(clean(w2.src[2]) && approx(w2.src[2].gL, 1.0) && approx(w2.src[2].gR, 1.0), "mix: participant 3 back at unity after unmute");
        expect(clean(w2.src[0]) && approx(w2.src[0].gL, 0.5) && clean(w2.src[1]) && approx(w2.src[1].gR, 0.0),
               "mix: participants 1 and 2 keep their mix (unmute of 3 touches only 3)");
        expect(w1.residualWorst < 1e-3 && w2.residualWorst < 1e-3, "mix: nothing but the fitted participants in the output (residual NMSE < 1e-3)");
        // The other listeners' mixes are untouched (personal mix).
        const auto other = analyse(*s, 1, others(4, 1), sec(11), sec(13.4));
        bool unity = true;
        for (const auto& p : other.src) unity &= clean(p) && approx(p.gL, 1.0) && approx(p.gR, 1.0);
        expect(unity, "mix: listener 1 hears everyone at unity (listener 0's mix is personal)");
        if (const auto* st = o.find(idState, Outcome::applied)) {
            SourceHandle h0{}, h2{};
            const bool ok = s->p[0].eng->peerSource(0, h0) && s->p[0].eng->peerSource(2, h2);
            const auto& m0 = st->meters[h0.slot];
            const auto& m2 = st->meters[h2.slot];
            std::printf("INFO mix meters: slot0 peak=%.4f post=%.4f ready=%d; slot2 (muted) peak=%.4f post=%.4f ready=%d\n", m0.peak,
                        m0.postPeak, int(m0.ready), m2.peak, m2.postPeak, int(m2.ready));
            expect(ok && m0.ready && m2.ready && m0.peak > 0.01f && std::fabs(m0.postPeak - 0.5f * m0.peak) < 0.002f && m2.peak > 0.01f &&
                       m2.postPeak == 0.f && st->mixes[h2.slot].muted && st->mixes[h0.slot].gain == 0.5f,
                   "mix: per-participant meters (pre-fader peak, post-fader peak 0.5x for gain 0.5, 0 when muted) and mixes reported");
        } else {
            expect(false, "mix: state query applied");
        }
    };

    // One participant's supply ends (its engine closes): the others stay.
    tests["leave"] = [] {
        auto s = build(4);
        make(*s, 3);
        mesh(*s, 4);
        U handedAt = 0;
        bool closed = false;
        s->event = [&](double t, Sim& m) {
            if (!closed && t >= 12) { closed = true; m.p[3].eng->close(); }
            if (!handedAt && t >= 12.5) handedAt = m.p[0].eng->session().handedOff();
        };
        run(*s, {0, 1, 2, 3});
        for (std::size_t l = 0; l < 3; ++l) {
            const auto who = others(3, l);  // the participants still there
            const auto a = analyse(*s, l, who, sec(12.5), sec(17.5));
            print("leave", l, who, a);
            expect(clean(a.src[0]) && clean(a.src[1]), "leave: listener " + std::to_string(l) + " keeps both remaining participants in every block");
        }
        const auto& e = *s->p[0].eng;
        const U handed = e.session().handedOff() - handedAt;
        std::printf("INFO leave: listener 0 handed %llu blocks in the last 5.5 s (of ~1031), slot 2 not-ready callbacks %llu\n",
                    (unsigned long long)handed, (unsigned long long)e.peerStats(2).notReady.load());
        expect(handed >= 1025 && e.session().state() == DeviceState::open,
               "leave: listener 0's output stays open (ready participants remain; no lock)");
        expect(e.peerStats(2).notReady.load() > 900, "leave: the gone participant's slot reads as not ready (silent, counted)");
    };

    // Bursty sender: participant 3's callbacks vary up to 9.3 ms (the vdev
    // `variable` B side). Its stream underruns at the listeners; the others must not.
    tests["burst"] = [] {
        auto s = build(4);
        s->lead = 3;
        s->sizes = {{}, {}, {}, {240, 272, 64, 448}};
        make(*s, 3);
        mesh(*s, 4);
        run(*s, {0, 1, 2, 3});
        const auto who = others(4, 0);
        // 4.5.5f: participant 3 resyncs (a backlog after its stalls is
        // dropped): it plays again at a new lag. Tracked there (re-acquired),
        // or its mistimed reference would be counted against the others.
        const auto a = analyse(*s, 0, who, sec(10), sec(17.5), 0, true);
        print("burst", 0, who, a);
        expect(clean(a.src[0]) && clean(a.src[1]), "burst: participants 1 and 2 clean at listener 0 while 3 is bursty");
        const auto& e = *s->p[0].eng;
        std::printf("INFO burst: participant 3 at listener 0: failed %llu/%llu blocks, slot playing %llu/%llu ticks, listener silenced=%llu\n",
                    (unsigned long long)a.src[2].failed, (unsigned long long)a.src[2].checked, (unsigned long long)e.peerStats(2).playing.load(),
                    (unsigned long long)e.peerStats(2).ticks.load(), (unsigned long long)e.session().silenced());
        expect(e.session().state() == DeviceState::open && s->p[0].dev->overCeiling == 0, "burst: listener output open and within the ceiling");
    };

    // Every participant's supply ends: the whole-output lock contract holds
    // and nothing reopens it until an explicit Recover.
    tests["allgone"] = [] {
        auto s = build(3);
        make(*s, 2);
        mesh(*s, 3);
        U handedGone = 0, handedBack = 0, nzLocked = 0;
        U lockFrom = 0, lockTo = 0;
        bool gone = false, back = false, rec = false;
        s->event = [&](double t, Sim& m) {
            if (!gone && t >= 12) { gone = true; m.p[1].eng->close(); m.p[2].eng->close(); }
            if (!handedGone && t >= 12.5) { handedGone = m.p[0].eng->session().handedOff(); lockFrom = m.frame(); }
            if (!back && t >= 13) {  // the others return (explicit reopen + their own Recover)
                back = true;
                for (std::size_t i : {1, 2}) { m.open(i); m.p[i].recoverAt = 14; }
            }
            if (!handedBack && t >= 15.9) { handedBack = m.p[0].eng->session().handedOff(); lockTo = m.frame(); }
            if (!rec && t >= 16) { rec = true; m.p[0].own.recover(); }
        };
        run(*s, {0, 1, 2});
        const auto& out = s->p[0].dev->left;
        for (U f = lockFrom; f < lockTo && f < out.size(); ++f) nzLocked += out[f] != 0.f;
        std::printf("INFO allgone: listener 0 handed %llu blocks between 12.5 s and 15.9 s, nonzero frames %llu\n",
                    (unsigned long long)(handedBack - handedGone), (unsigned long long)nzLocked);
        expect(handedBack == handedGone && nzLocked == 0 && s->p[0].eng->session().state() == DeviceState::open,
               "allgone: no ready participant -> output locked, and it stays locked after they return (no automatic reopen)");
        const auto a = analyse(*s, 0, others(3, 0), sec(16.5), sec(17.5));
        print("allgone", 0, others(3, 0), a);
        expect(clean(a.src[0]) && clean(a.src[1]) && s->p[0].own.applied, "allgone: after the listener's explicit Recover both are heard again");
    };

    // Remove a participant, reuse its slot for a new one: no PCM or mix of
    // the previous participant survives.
    tests["reuse"] = [] {
        auto s = build(4, 1);  // participants 0..3 in a mesh, 4 joins later
        s->nominal = true;
        make(*s, 3);
        mesh(*s, 4);
        s->p[4].recoverAt = -1;  // no peer yet: a Recover would be refused (streamNotReady)
        // Participant 4 only ever talks to listener 0 (added at the switch).
        U idOld = 0;
        SourceHandle oldH{};
        bool a = false, b = false, c = false, d = false;
        int slot4 = -1;
        U unknownBefore = 0;
        s->event = [&](double t, Sim& m) {
            auto& e = *m.p[0].eng;
            auto& o = m.p[0].own;
            if (!a && t >= 10.5) {
                a = true;
                (void)e.submitMix(++o.nextId, 2, CommandKind::gain, 0.3f);
                (void)e.submitMix(++o.nextId, 2, CommandKind::pan, 0.7f);
                expect(e.peerSource(2, oldH), "reuse: slot 2 (participant 3) has a current source");
            }
            if (!b && t >= 12) {
                b = true;
                unknownBefore = e.stats().rxUnknown;
                expect(e.removePeer(2), "reuse: participant 3 removed from slot 2");
            }
            if (b && !c && e.peerState(2) == PeerState::vacant) {
                c = true;
                slot4 = e.addPeer(*m.p[4].eng, 5);
                expect(slot4 == 2, "reuse: the freed slot 2 is reused for participant 4");
                expect(m.p[4].eng->addPeer(e, 1) == 0, "reuse: participant 4 sends to listener 0");
                // Its Recover needs a ready stream (existing contract): only now that it has a peer.
                m.p[4].recoverAt = t + 1;
                std::printf("INFO reuse: slot 2 freed and reused at t=%.3f s\n", t);
            }
            if (!d && t >= 14) {
                d = true;
                idOld = ++o.nextId;
                Command cmd{};
                cmd.authority = e.authority();
                cmd.kind = CommandKind::gain;
                cmd.id = idOld;
                cmd.source = oldH;  // participant 3's source
                cmd.value = 0.1f;
                (void)sessionOf(e).submit(cmd);
            }
        };
        run(*s, {0, 1, 2, 3, 4});
        const auto& e = *s->p[0].eng;
        // Participant 3 must be absent from the first callback after removal on.
        // From the first callback after removal; lags searched at 14 s (participant 4 present, 3 gone).
        const auto gone = analyse(*s, 0, {1, 2, 3, 4}, sec(12.02), sec(17.5), sec(14));
        print("reuse-gone", 0, {1, 2, 3, 4}, gone);
        expect(gone.src[2].lag < 0 && gone.src[2].failed == gone.src[2].checked, "reuse: no PCM of the removed participant after removal");
        const auto before = analyse(*s, 0, {1, 2, 3}, sec(10.6), sec(11.95));
        print("reuse-before", 0, {1, 2, 3}, before);
        expect(clean(before.src[2]) && std::fabs(before.src[2].gL - 0.3 * 0.3) < 0.01 && std::fabs(before.src[2].gR - 0.3) < 0.01,
               "reuse: before removal participant 3 played at gain 0.3, pan 0.7 (L 0.09, R 0.3)");
        const auto a2 = analyse(*s, 0, {1, 2, 4}, sec(13.5), sec(17.5));  // participant 4 sends from its Recover (~13.01 s)
        print("reuse-new", 0, {1, 2, 4}, a2);
        auto approx = [](double v, double want) { return std::fabs(v - want) < 0.01; };
        expect(clean(a2.src[2]) && approx(a2.src[2].gL, 1.0) && approx(a2.src[2].gR, 1.0),
               "reuse: the new participant plays at the default mix (gain 0.3 / pan 0.7 of the previous one not inherited)");
        expect(clean(a2.src[0]) && clean(a2.src[1]) && clean(gone.src[0]) && clean(gone.src[1]),
               "reuse: participants 1 and 2 unaffected by the removal and the reuse");
        expect(e.session().renewals(2) == 1, "reuse: the slot's Audio Core source was renewed once");
        const auto* r = s->p[0].own.find(idOld, Outcome::rejected);
        expect(r && r->reason == Reason::staleSource, "reuse: a command to the previous participant's source is refused (staleSource)");
        expect(e.stats().rxUnknown > unknownBefore, "reuse: packets still arriving from the removed participant are dropped as unknown");
    };

    // Emergency Stop on one participant; explicit Recover only.
    tests["stop"] = [] {
        auto s = build(3);
        make(*s, 2);
        mesh(*s, 3);
        U from = 0, to = 0;
        bool st = false, rec = false;
        s->event = [&](double t, Sim& m) {
            // The callback already rendered (up to 256 frames ahead of now) is not recalled.
            if (!st && t >= 12) { st = true; expect(m.p[0].eng->emergencyStop(), "stop: emergency Stop acknowledged"); from = m.frame() + 256; }
            if (!rec && t >= 14) { rec = true; to = m.frame(); m.p[0].own.recover(); }
        };
        run(*s, {0, 1, 2});
        U nz = 0;
        for (U f = from; f < to; ++f) nz += s->p[0].dev->left[f] != 0.f || s->p[0].dev->right[f] != 0.f;
        expect(nz == 0, "stop: listener 0 silent from Stop until its explicit Recover");
        const auto back = analyse(*s, 0, others(3, 0), sec(14.5), sec(17.5));
        print("stop-back", 0, others(3, 0), back);
        expect(clean(back.src[0]) && clean(back.src[1]), "stop: after Recover listener 0 hears both again");
        const auto during = analyse(*s, 1, {2}, sec(12.2), sec(13.9));
        expect(clean(during.src[0]), "stop: the others keep hearing each other during listener 0's Stop");
        const auto zero = analyse(*s, 1, {0}, sec(12.2), sec(13.9));
        expect(zero.src[0].failed == zero.src[0].checked, "stop: listener 0 sends nothing during its Stop");
        const auto after = analyse(*s, 1, {0, 2}, sec(14.5), sec(17.5));
        expect(clean(after.src[0]), "stop: listener 0's send resumes after its Recover");
    };

    // BL-057: once the send is off by a Stop or because the owner is gone, only
    // an explicit Recover after it turns it on again, whatever the host does.
    // Participant 0 alone makes sound, so what 1 hears is what 0 sends.
    const auto sendOff = [](const std::string& name, int how) {
        auto s = build(3);
        make(*s, 2);
        for (auto& q : s->p) q.dev->gen = [](U) { return 0.f; };
        s->p[0].dev->gen = [](U k) { return float(0.2 * std::cos(6.283185307179586 * std::fmod(220 * double(k) / 48000, 1.0))); };
        mesh(*s, 3);
        s->noRef = true;
        auto& e = *s->p[0].eng;
        auto& own = s->p[0].own;
        const std::string n = name + ": ";
        U asked = 0;
        int k = 0;
        bool tried = false, sent = false;  // sent: enableSend() said yes when it must not
        // Seen right after the device's callback, before the host polls.
        s->fine = [&](double t, Sim& m) {
            const bool race = how == 0 || how == 4 || how == 5;
            if (race) {  // a Stop (4: revoke(), 5: another open()) overtakes the result of a Recover that was applied
                if (k == 0 && t >= 11) { ++k; expect(e.emergencyStop(), n + "Stop"); }
                if (k == 1 && t >= 11.5) { ++k; own.recover(); asked = own.recoverId; }
                if (k == 2 && e.session().outputOpen()) {
                    ++k;
                    expect(!own.applied && !own.find(asked, Outcome::applied), n + "the Recover opened the output, and the host has not read it");
                    expect(how == 0 ? e.emergencyStop() : how == 4 ? e.revoke() : e.restart() == OpenError::none, n + "overtaken");
                }
            }
            if (how == 1 && !k && t >= 12) { ++k; expect(e.revoke(), n + "revoked"); }
            if (how == 2 && !k && t >= 12) { ++k; expect(sessionOf(e).revoke(e.authority()), n + "revoked, past the engine"); }
            if (how == 3 && !k && t >= 12) { ++k; expect(e.emergencyStop() && e.restart() == OpenError::none, n + "stopped, and the device opened again"); }
            // A host that turns the send on without asking whether it may.
            // Once: each call is a new permission, and that alone is a moment of silence.
            if (!tried && t >= 13) { tried = true; sent = e.enableSend(); }
            if (how == 4 && k == 3 && t >= 14) { ++k; expect(e.restart() == OpenError::none, n + "the device opened again"); }
            if (how != 1 && how != 2 && k < 9 && t >= 14.5) { k = 9; m.p[0].own.recover(); }
            if ((how == 1 || how == 2) && k == 1 && t >= 14) { k = 8; expect(e.restart() == OpenError::none, n + "the device opened again"); }
            if ((how == 1 || how == 2) && k == 8 && t >= 14.5) { k = 9; m.p[0].own.recover(); }
        };
        SendOff why{};
        s->event = [&](double t, Sim&) { if (t < 13) why = e.input().offReason(); };
        run(*s, {0, 1, 2});
        const auto level = [&](double from, double to) {
            double sum = 0;
            for (U f = sec(from); f < sec(to); ++f) sum += double(s->p[1].dev->left[f]) * s->p[1].dev->left[f];
            return std::sqrt(sum / double(sec(to) - sec(from)));
        };
        const double before = level(9, 10.5), off = level(12.3, 14.5), after = level(16, 17.5);
        std::printf("INFO %sheard by the other: %.4f before, %.4f while off, %.4f after a new Recover; reason %s\n", n.c_str(), before, off, after, sendOffName(why));
        expect(before > 0.13 && off == 0, n + "nothing is sent any more");
        expect(!sent, n + "enableSend() is refused");
        expect(why == (how == 1 || how == 2 || how == 4 ? SendOff::controlLost : how == 3 || how == 5 ? SendOff::deviceGeneration : SendOff::emergencyStop), n + "the reason is told");
        if (how == 0 || how >= 4) expect(own.find(asked, Outcome::rejected) && own.find(asked, Outcome::rejected)->reason == (how == 0 ? Reason::unsafeRevision : Reason::staleAuthority), n + "the overtaken Recover is reported as rejected");
        expect(own.applied && after > 0.13, n + "an explicit Recover after it is heard and sent again");
    };
    tests["send-stop-race"] = [sendOff] { sendOff("send-stop-race", 0); };
    tests["send-revoke"] = [sendOff] { sendOff("send-revoke", 1); };
    tests["send-revoke-session"] = [sendOff] { sendOff("send-revoke-session", 2); };
    tests["send-stop-reopen"] = [sendOff] { sendOff("send-stop-reopen", 3); };
    tests["send-revoke-race"] = [sendOff] { sendOff("send-revoke-race", 4); };
    tests["send-reopen-race"] = [sendOff] { sendOff("send-reopen-race", 5); };
    // The permission ends, the device is opened again, and the host turns the send
    // on without a Recover. That is refused after revoke() and when the owner was
    // away for more than a second, as after a Stop. It is not after a mere
    // restart (plain) or a pause that only ended the lease (lease).
    //  fault    the device fails while the owner is away, and service() sees it first
    //  faulted  revoke() after the fault was seen; closed: when the device is closed
    for (const char* how : {"revoke", "session", "away", "told", "close", "fault", "faulted", "closed", "plain", "lease"}) tests[std::string("send-again-") + how] = [how = std::string(how)] {
        const std::string n = "send-again-" + how + ": ";
        auto s = build(3);  // two others: 1 alone with 0 would lock its output while 0 is closed (S7)
        make(*s, 2);
        for (auto& q : s->p) q.dev->gen = [](U) { return 0.f; };
        s->p[0].dev->gen = [](U k) { return float(0.2 * std::cos(6.283185307179586 * std::fmod(220 * double(k) / 48000, 1.0))); };
        mesh(*s, 3);
        s->noRef = true;
        auto& q = s->p[0];
        auto& e = *q.eng;
        const bool gone = how == "away" || how == "told" || how == "close" || how == "fault", may = how == "plain" || how == "lease";
        if (gone) { q.awayFrom = 12; q.awayTo = how == "told" ? 13.1 : 13.2; }
        if (how == "lease") { q.awayFrom = 12; q.awayTo = 12.5; }
        const double opened = gone ? 13.2 : how == "session" ? 12 : 12.5;
        int k = 0;
        bool yes = false, failed = false, off = false;
        s->fine = [&](double t, Sim&) {
            if (t >= 12.45 && !off) { off = true; expect(!e.summary().sending || how == "plain", n + "the send is off by itself"); }
            if (how == "fault" && !failed && t >= 12.05) { failed = true; q.dev->fail(); }  // before the lease ends
            if (k == 0 && t >= 12) {
                ++k;
                if (how == "faulted") {
                    q.dev->fail();
                    expect(e.service() == DeviceState::faulted && !e.revoke(), n + "revoked after the fault");
                }
                if (how == "closed") {
                    const auto again = e.session().request();
                    e.close();
                    expect(!e.revoke() && e.open(again) == OpenError::none, n + "revoked while closed, and opened");
                }
                if (how == "revoke") expect(e.revoke(), n + "revoked");
                if (how == "session") expect(sessionOf(e).revoke(e.authority()), n + "revoked, past the engine");
            }
            if (k == 1 && t >= opened) {  // the first thing the host does, but for told
                ++k;
                expect(e.session().owned() == (may || how == "closed"), n + "the owner is gone, or not");
                if (how == "fault") expect(e.service() == DeviceState::faulted && e.summary().sendOff == SendOff::deviceFault, n + "the fault is told as the reason");
                if (how == "close") {
                    const auto again = e.session().request();
                    e.close();
                    expect(e.open(again) == OpenError::none, n + "closed and opened");
                } else if (how != "lease" && how != "closed") {
                    expect(e.restart() == OpenError::none, n + "opened again");
                }
            }
            if (k == 2 && t >= 13.5) { ++k; yes = e.enableSend(); }
            if (k == 3 && t >= 16) { ++k; q.own.recover(); }
        };
        run(*s, {0, 1, 2});
        const auto level = [&](double from, double to) {
            double sum = 0;
            for (U f = sec(from); f < sec(to); ++f) sum += double(s->p[1].dev->left[f]) * s->p[1].dev->left[f];
            return std::sqrt(sum / double(sec(to) - sec(from)));
        };
        const double before = level(9, 11.5), then = level(14.5, 16), after = level(17, 18);
        std::printf("INFO %senableSend() %s; heard by the other: %.4f before, %.4f then, %.4f after a new Recover\n", n.c_str(), yes ? "taken" : "refused", before, then, after);
        expect(before > 0.13 && yes == may && (may ? then > 0.13 : then == 0), n + (may ? "the send may be turned on again without a Recover" : "nothing is sent before a new Recover"));
        expect(q.own.applied && after > 0.13, n + "after a new Recover it is heard");
    };
    // BL-059: every order of `depth` owner calls, each begun while it plays and
    // sends, against the rules of docs/INTEGRATION.md written down again here.
    // One engine for all of them; another one sends to it all the time.
    // atOnce: the calls follow each other without a heartbeat or a callback
    // between them (but for the gaps); else 20 ms of both after each.
    // Whether a Recover finds something to play is left open: the rules only say
    // when it must be refused.
    const auto sendOrders = [](unsigned depth, bool atOnce) {
        enum Op : unsigned { Recover, Send, Stop, Revoke, Restart, Close, Open, OpenTwice, LeaseGap, OwnerGap, Fault, Mute, RecoverStop, RecoverRestart, Idle, ops };
        static const char* const names[]{"recover", "send", "stop", "revoke", "restart", "close", "open", "open-twice", "lease-gap", "owner-gap", "fault", "mute", "recover-stop", "recover-restart", "idle"};
        vnow = g_t0 = 1000000000;
        P2Config c{};
        c.block = 64;
        c.peers = 1;
        c.input = InputSource::device;
        ManualDevice dev[2];
        std::unique_ptr<P2Engine> eng[2];
        for (int i = 0; i < 2; ++i) {
            dev[i].sizes = {64};
            dev[i].gen = [](U) { return 0.1f; };
            eng[i] = std::make_unique<P2Engine>(dev[i], c, MonotonicClock{nullptr, hclock}, Sleeper{nullptr, vsleep});
        }
        if (eng[0]->addPeer(*eng[1], 2) < 0 || eng[1]->addPeer(*eng[0], 1) < 0) { expect(false, "send-orders: setup"); return; }
        auto &e = *eng[0], &other = *eng[1];
        const DeviceRequest request{"manual", 48000, 0, 0, 1, 0, ""};
        if (e.open(request) != OpenError::none || other.open(request) != OpenError::none) { expect(false, "send-orders: opened"); return; }
        // The rules.
        enum { closed, opened, faulted } state = opened;
        bool owned = true, locked = false, sending = false, muted = false, mayHear = false;
        U beat = vnow, born = vnow;  // the last heartbeat, and open()
        U unsafe = 0, missing = 0, sentFor = 0, heardFor = 0, refused = 0, id = 0;
        std::string first;
        std::vector<unsigned> order(depth + 1, unsigned(Send));  // the last: whatever came before, may it?
        const auto wrong = [&](U& n, std::size_t at, const char* what) {
            if (!n++) {
                first += std::string("\n  ") + what + " after playing,";
                for (std::size_t i = 0; i <= at && i < order.size(); ++i) first += std::string(" ") + names[order[i]];
            }
        };
        const auto byTime = [&] {
            if (vnow - beat > 250000) sending = false;
            if (state == opened && vnow - std::max(beat, born) > 1000000) { owned = false; locked = true; sending = mayHear = false; }
        };
        U ownerAt = vnow;
        const auto pass = [&](U us, bool host) {
            for (const U end = vnow + us; vnow < end; vnow += 250) {
                for (int i = 0; i < 2; ++i) {
                    while (dev[i].next() <= vnow) dev[i].tick();
                    const unsigned sent = eng[i]->txPort().sent;
                    eng[i]->txStep();
                    if (eng[i]->txPort().sent != sent) (void)eng[1 - i]->rxPort().wait(50);  // the system hands it over in its own time
                    while (eng[i]->rxStep() == 0) {}
                }
                if (vnow < ownerAt) continue;
                ownerAt = vnow + 10000;
                other.heartbeat();
                other.service();
                if (!host) continue;
                byTime();
                e.heartbeat();
                e.service();
                beat = vnow;
            }
            byTime();
        };
        const auto read = [&](std::size_t at, bool mayBe) {  // what became of the Recovers
            bool yes = false;
            for (Result r{}; e.poll(r);) yes |= r.command.kind == CommandKind::recover && r.outcome == Outcome::applied;
            if (!yes) return false;
            if (!mayBe || state != opened || !owned) wrong(unsafe, at, "a Recover was taken");
            locked = false;
            mayHear = true;
            return true;
        };
        const auto openedNow = [&] { state = opened; owned = true; born = vnow; sending = mayHear = false; };
        const auto close = [&] { e.close(); state = closed; sending = mayHear = false; };
        const auto call = [&](std::size_t at, Op op) {
            switch (op) {
                case Recover: case RecoverStop: case RecoverRestart:
                    (void)e.submitRecover(++id);
                    pass(2000, false);  // the next callback answers
                    if (op == RecoverStop) { e.emergencyStop(); locked = true; sending = mayHear = false; }
                    if (op == RecoverRestart) { if (e.restart() != OpenError::none) wrong(missing, at, "restart() failed"); openedNow(); }
                    (void)read(at, op == Recover);
                    break;
                case Send: {
                    const bool may = state == opened && owned && !locked, is = e.enableSend();
                    if (is != may) wrong(is ? unsafe : missing, at, is ? "enableSend() was taken" : "enableSend() was refused");
                    refused += !may;
                    sending = may;
                    byTime();
                    break;
                }
                case Stop: e.emergencyStop(); locked = true; sending = mayHear = false; break;
                case Revoke: e.revoke(); locked = true; sending = mayHear = false; if (state == opened) owned = false; break;
                case Restart: if (e.restart() != OpenError::none) wrong(missing, at, "restart() failed"); openedNow(); break;
                case Close: close(); break;
                case Open: case OpenTwice:
                    for (int i = 0; i < 1 + (op == OpenTwice); ++i) {
                        const bool should = state == closed;
                        if ((e.open(request) == OpenError::none) != should) wrong(missing, at, "open() answered wrongly");
                        if (should) openedNow();
                    }
                    break;
                case LeaseGap: pass(300000, false); break;
                case OwnerGap: pass(1100000, false); break;
                case Fault: dev[0].fail(); e.service(); if (state == opened) { state = faulted; sending = mayHear = false; } break;
                case Mute: muted = !muted; e.input().setMute(muted); break;
                default: if (atOnce) pass(2000, true); break;
            }
        };
        const auto settle = [&](std::size_t at) {  // what the engine does from here on
            const auto& probe = e.input().probe;
            const U sent = probe.sentNonZero, handed = e.session().handedOff();
            pass(20000, true);
            const bool is = e.summary().sending;
            if (is != sending) wrong(is ? unsafe : missing, at, is ? "the send is on" : "the send is off");
            if (state == opened && e.input().enabled() != is) wrong(missing, at, "summary() and input() differ");
            const U came = probe.sentNonZero - sent, out = e.session().handedOff() - handed;
            if (came && (!sending || muted)) wrong(unsafe, at, "sound was sent");
            if (!came && sending && !muted) wrong(missing, at, "nothing was sent");
            if (out && !mayHear) wrong(unsafe, at, "the output was open");
            sentFor += came != 0;
            heardFor += out != 0;
            (void)read(at, false);  // all have been answered before
        };
        pass(50000, true);
        expect(other.enableSend(), "send-orders: the other sends");
        U orders = 1, began = 0;
        for (unsigned i = 0; i < depth; ++i) orders *= ops;
        for (U k = 0; k < orders; ++k) {
            for (U i = 0, rest = k; i < depth; ++i, rest /= ops) order[i] = unsigned(rest % ops);
            // Playing and sending.
            close();
            if (e.open(request) == OpenError::none) openedNow();
            if (muted) { muted = false; e.input().setMute(false); }
            for (int tries = 0; tries < 100 && !mayHear; ++tries) {
                pass(20000, true);
                (void)e.submitRecover(++id);
                pass(2000, true);
                (void)read(0, true);
            }
            sending = e.enableSend();
            began += sending && mayHear;
            settle(0);
            for (std::size_t at = 0; at < order.size(); ++at) {
                call(at, Op(order[at]));
                if (!atOnce || at + 1 == order.size()) settle(at);
            }
            for (auto& d : dev) if (d.left.size() > 9600) d.trim(d.base + d.left.size() - 4800);  // opened again it begins a little earlier
        }
        std::printf("INFO send-orders: every order of %u (%llu), %s; enableSend() refused %llu times, sending after %llu, output open after %llu; unsafe %llu, missing %llu%s\n", depth, (unsigned long long)orders,
                    atOnce ? "at once" : "20 ms apart", (unsigned long long)refused, (unsigned long long)sentFor, (unsigned long long)heardFor, (unsigned long long)unsafe, (unsigned long long)missing, first.c_str());
        expect(began == orders, "send-orders: each began playing and sending");
        expect(unsafe == 0, "send-orders: nothing is sent or heard without the permission");
        expect(missing == 0, "send-orders: what may be done is done");
        expect(sentFor > orders && heardFor > orders && refused > orders / 10, "send-orders: all of it happened");
    };
    tests["send-orders"] = [sendOrders] { sendOrders(3, false); };
    tests["send-orders-at-once"] = [sendOrders] { sendOrders(3, true); };
    tests["send-orders-4"] = [sendOrders] { sendOrders(4, false); };  // research, not in CTest: minutes
    tests["send-orders-at-once-4"] = [sendOrders] { sendOrders(4, true); };
    // BL-059: open() while the device is open is refused, and changes nothing.
    tests["open-busy"] = [] {
        auto s = build(2);
        s->p[0].channels = 2;  // as many as its device has: one
        make(*s, 1);
        mesh(*s, 2);
        bool tried = false;
        auto& e = *s->p[0].eng;
        s->event = [&](double t, Sim&) {
            if (tried || t < 12) return;
            tried = true;
            expect(e.open({"manual", 48000, 0, 0, 2, 0, ""}) == OpenError::busy && e.input().channels() == 1, "open-busy: refused, the input as it was");
        };
        run(*s, {0, 1});
        for (std::size_t i : {0, 1}) {
            const auto a = analyse(*s, i, {1 - i}, sec(12.1), sec(17.5), sec(14));
            expect(clean(a.src[0]) && s->p[i].eng->session().outputOpen(), "open-busy: both go on being heard");
        }
    };
    // The last blocks before a Stop are lost on the way, and the peer asks for
    // them after it: it does not get them. The peer's settings decide whether it asks.
    for (const char* how : {"on", "stop", "revoke", "mute"}) tests[std::string("send-resend-") + how] = [how = std::string(how)] {
        const std::string n = "send-resend-" + how + ": ";
        auto s = build(2);
        s->aooMs = 80;
        s->p[1].fault = std::make_unique<FaultPlan>();
        s->p[1].fault->delayUs = 20000;
        s->p[1].fault->rules = {{0, 11.985, 11.999, 1, 0}};
        make(*s, 1);
        mesh(*s, 2);
        auto& e = *s->p[0].eng;
        const auto& heard = s->p[1].eng->peerStats(0);
        bool done = false;
        U asked = 0, came = 0;
        s->fine = [&](double t, Sim&) {
            if (done || t < 12) return;
            done = true;
            asked = heard.resendAsked.load();
            came = heard.resendCame.load();
            if (how == "stop") (void)e.emergencyStop();
            if (how == "revoke") (void)e.revoke();
            if (how == "mute") e.input().setMute(true);
        };
        run(*s, {0, 1});
        asked = heard.resendAsked.load() - asked;
        came = heard.resendCame.load() - came;
        std::printf("INFO %sasked for %llu times, came %llu\n", n.c_str(), (unsigned long long)asked, (unsigned long long)came);
        expect(asked > 0, n + "the peer asks for what was lost");
        expect(how == "on" ? came > 0 : came == 0, n + (how == "on" ? "and gets it while the sender sends" : "and does not get what was played before"));
    };
    // The device's fault stays the reason that is told, however long it is closed.
    tests["send-fault"] = [] {
        auto s = build(2);
        make(*s, 1);
        mesh(*s, 2);
        bool failed = false;
        unsigned told = 0, wrong = 0;
        s->event = [&](double t, Sim& m) {
            if (!failed && t >= 11) { failed = true; m.p[0].dev->fail(); return; }
            if (t < 11.1) return;
            const auto r = m.p[0].eng->summary();
            ++told;
            wrong += r.sending || r.sendOff != SendOff::deviceFault;
        };
        run(*s, {0, 1});
        expect(told > 100 && wrong == 0, "send-fault: a device fault is told as the reason until the device is opened again");
    };

    // Explicit restart of one participant with two peers.
    tests["restart"] = [] {
        auto s = build(3);
        make(*s, 2);
        mesh(*s, 3);
        U from = 0, to = 0;
        bool r1 = false, r2 = false;
        s->event = [&](double t, Sim& m) {
            if (!r1 && t >= 12) {
                r1 = true;
                const U g = m.p[0].eng->generation();
                expect(m.p[0].eng->restart() == OpenError::none && m.p[0].eng->generation() == g + 1, "restart: new device generation");
                from = m.frame() + 256;
            }
            if (!r2 && t >= 13) { r2 = true; to = m.frame(); m.p[0].own.recover(); }
        };
        run(*s, {0, 1, 2});
        U nz = 0;
        for (U f = from; f < to && f < s->p[0].dev->left.size(); ++f) nz += s->p[0].dev->left[f] != 0.f;
        expect(nz == 0, "restart: output locked after restart until the explicit Recover");
        const auto a = analyse(*s, 0, others(3, 0), sec(13.5), sec(17.5));
        print("restart", 0, others(3, 0), a);
        expect(clean(a.src[0]) && clean(a.src[1]), "restart: both participants heard again on the new generation (sinks recreated)");
    };

    // Variable callback sizes on every device.
    tests["variable"] = [] {
        auto s = build(4);
        s->lead = 3;
        s->aooMs = 20;
        s->sizes = {{192, 320, 256, 128, 384}, {240, 272, 64, 448}, {128, 384}, {256}};
        make(*s, 3);
        mesh(*s, 4);
        run(*s, {0, 1, 2, 3});
        U pairs = 0, ok = 0;
        for (std::size_t l = 0; l < 4; ++l) {
            const auto a = analyse(*s, l, others(4, l), sec(10), sec(17.5));
            print("variable", l, others(4, l), a);
            for (const auto& p : a.src) { ++pairs; ok += clean(p); }
        }
        expect(ok == pairs, "variable: every ordered pair clean with variable callbacks (lead 3, AOO 20 ms)");
    };

    // Loud participants: the sum exceeds the ceiling; output stays within 0.5.
    tests["ceiling"] = [] {
        auto s = build(6);
        for (auto& q : s->p) q.amp = 0.25f;
        make(*s, 5);
        mesh(*s, 6);
        run(*s, {0, 1, 2, 3, 4, 5});
        U over = 0;
        for (const auto& q : s->p) over += q.dev->overCeiling + q.dev->nonFinite;
        expect(over == 0, "ceiling: five loud participants summed: every output sample within 0.5");
    };


    // ---- Stage 4.5.5f: device clock deviation (docs/CLOCK_455F.md). Four
    // participants, delays measured in virtual time per window (all 12 pairs).
    for (double x : {25.0, 50.0, 100.0, 200.0}) {
        const std::string name = "clock-ppm" + std::to_string(int(x));
        tests[name] = [x, name] {
            ClockCase c;
            c.name = name;
            c.ppm = {0, x, -x, x / 2};
            expectStable(c, clockRun(c), x >= 200 ? 2.0 : 1.0);  // 200 ppm: AOO alone 1.6 ms
        };
    }
    // Deviation that changes: a slope and a slow swing. The 20 s clock fit
    // lags (up to 77 ppm here, 1 ppm/s is extreme): within the guard band.
    tests["clock-slow"] = [] {
        ClockCase c;
        c.name = "clock-slow";
        c.seconds = 90;
        c.slope = {0, 1.0, -1.0, 0};       // ppm per second: 0 -> +-80 ppm
        c.sine = {0, 0, 0, 60};            // +-60 ppm, period 60 s
        c.sinePeriod = 60;
        expectStable(c, clockRun(c), 4.0);
    };
    // Independent host clocks as well as device clocks: AOO's ratio is off by
    // the host clocks' difference (up to 100 ppm here); the guard bounds the
    // delay to its band (1.25 blocks = 6.7 ms) instead of letting it run.
    tests["clock-host"] = [] {
        ClockCase c;
        c.name = "clock-host";
        c.seconds = 150;
        c.ppm = {0, 30, -20, 10};
        c.host = {0, 50, -50, 20};
        const auto r = clockRun(c);
        // The excess side is drained by the guard; a link drifting toward
        // shortage runs dry once (the queue read at the ticks cannot tell it
        // from a link at the bottom of its arrival-phase sawtooth, CLOCK_455F.md)
        // and the fast resync restores it: counted gaps, then back in band.
        std::printf("INFO %s: largest rise %.3f ms, at the end %.3f ms against the first window, gaps %llu\n", c.name.c_str(), r.growthMax,
                    r.endGrowthMax, (unsigned long long)r.gaps);
        expect(r.missingWindows == 0 && r.over == 0 && r.silenced == 0 && r.failed * 500 <= r.checked,
               c.name + ": every window identified, no output lock, at most 1/500 blocks not identified");
        // Bound: the band (1 block) + the phase sawtooth (1 block) = 10.7 ms.
        expect(r.endGrowthMax <= 2 * 256 / 48.0, c.name + ": at the end every pair within 2 blocks (10.7 ms) of its first delay");
        expect(r.gaps <= 4 && r.aooLost == 0, c.name + ": at most 4 drift underruns in 150 s (12 links, up to 100 ppm), no lost block");
        if (defaultPolicy()) expect(r.guardActs > 0 && r.corrMax <= 250.001, c.name + ": the guard acted, within its 250 ppm bound");
    };
    tests["clock-jitter"] = [] {  // callback entry up to 2 ms late (frames on time)
        ClockCase c;
        c.name = "clock-jitter";
        c.ppm = {0, 100, -100, 50};
        c.jitterUs = 2000;
        expectStable(c, clockRun(c));
    };
    // Short TX-only check with real loopback, before any Recover. The
    // variable source holds the last partial period at the end of the run.
    tests["tx-cadence"] = [] {
        auto s = build(2);
        s->pace = true;
        s->sizes = {{240, 272, 64, 448}, {256}};
        s->seconds = 2;
        s->txSettleUs = 500000;
        s->noRef = true;
        make(*s, 1);
        mesh(*s, 2);
        run(*s, {0, 1});
        for (auto& q : s->p) {
            const auto& st = q.eng->stats();
            const auto& in = q.eng->input().probe;
            expect(st.txBlocks >= 374 && st.txBlocks <= 375 && !st.txEnqueueFail && !st.txLate,
                   "tx-cadence: 2 s of timely TX");
            expect(!in.underrunSending && !in.overflowFrames && q.longestBurst == 1 &&
                   q.maxInterval >= 5300 && q.maxInterval <= 5400, "tx-cadence: continuous frame grid");
            expect(std::all_of(q.dev->left.begin(), q.dev->left.end(), [](float x) { return x == 0; }) &&
                   std::all_of(q.dev->right.begin(), q.dev->right.end(), [](float x) { return x == 0; }),
                   "tx-cadence: no output before Recover");
        }
    };
    tests["clock-fixed"] = [] {
        ClockCase c;
        c.name = "clock-fixed";
        expectStable(c, clockRun(c));
    };
    for (bool offset : {false, true}) {
        const std::string name = offset ? "clock-variable" : "clock-variable-same";
        tests[name] = [name, offset] {
            ClockCase c;
            c.name = name;
            if (offset) c.ppm = {0, 100, -100, 50};
            c.sizes = {{192, 320, 256, 128, 384}, {240, 272, 64, 448}, {128, 384}, {256}};
            c.pace = true;
            const auto r = clockRun(c);
            expectStable(c, r);
            expect(r.checked == 22500 && r.failed == 0 && r.late == 0 && r.delayMed <= 35,
                   name + ": all 22500 blocks identified, no late processing, last-window median <= 35 ms");
        };
    }
    // Short device stalls (15 ms, then every callback late: catch-up). The
    // stalled participant's late blocks reach the others in a burst after
    // their stream returned; 4.5.5f drops that burst once (else +15..22 ms
    // stayed, CLOCK_455F.md).
    tests["clock-stall"] = [] {
        ClockCase c;
        c.name = "clock-stall";
        c.ppm = {0, 50, -50, 25};
        c.stalls = {{0, 30.0, 15}, {1, 40.0, 15}};
        c.legacy = true;  // before APR-003: the streams go out and the burst is dropped
        const auto r = clockRun(c);
        expect(r.missingWindows == 0 && r.over == 0 && r.silenced == 0, c.name + ": every window identified, no output lock");
        expect(r.growthMax <= 7.5, c.name + ": delay of every pair at most the guard band (7.5 ms) above its earlier value after the stalls");
        if (defaultPolicy()) expect(r.excessDrops > 0, c.name + ": the late burst after a stall was dropped (not played as delay)");
        // The defaults (APR-003): leadSlack bridges the 15 ms, so no stream
        // goes out, no block is lost and there is no burst to drop.
        c.name = "clock-stall-default";
        c.legacy = false;
        const auto d = clockRun(c);
        expect(d.missingWindows == 0 && d.over == 0 && d.silenced == 0, c.name + ": every window identified, no output lock");
        expect(d.growthMax <= 7.5, c.name + ": delay of every pair at most the guard band (7.5 ms) above its earlier value after the stalls");
        if (defaultPolicy()) expect(d.gaps == 0 && d.failed == 0, c.name + ": no stream interrupted, every block heard");
    };
    // CP7: one hour of deviation (deterministic; windows every 60 s, bounded
    // memory). Label "long" in CTest: not in the default run.
    // CP6: audio quality of the path under the clock correction and the fast
    // recovery. Each condition: 10 s + two rounds of the six signals.
    tests["quality"] = [] {
        using namespace quality;
        const double secs = 10 + 2 * 24 + 1.5;
        const auto nom = run({"nominal", 0, 0, 0, 0}, secs);
        const auto up = run({"ppm+100", 100, 0, 0, 0}, secs);
        const auto dn = run({"ppm-200", -100, 100, 0, 0}, secs);
        const auto gd = run({"guard", 0, 0, 35, 0}, secs);
        const auto gp = run({"gaps", 0, 0, 0, 1.5}, secs);
        for (const auto* q : {&nom, &up, &dn, &gd, &gp})
            expect(q->segs[sine] >= 2 && q->segs[silence] >= 1 && q->silencePeak <= 1e-6, "quality: every segment measured; silence stays silent (peak <= 1e-6)");
        // Equal clocks: AOO copies (ratio 1), the path is transparent.
        expect(nom.thdnDb <= -80 && nom.sweepDevDb <= 0.1 && nom.ampErrDb <= 0.01 && nom.impEnergyMinDb >= -0.01 && nom.clicks == 0,
               "quality: equal clocks, transparent (THD+N <= -80 dB, response within 0.1 dB, impulses whole)");
        // Unequal clocks (every real pair of devices): AOO's dynamic
        // resampler interpolates linearly - pre-existing, with or without the
        // guard: up to ~3-4 dB less at 15 kHz, 100 ms THD+N at 1 kHz near
        // -50 dB. Bounds at the measured level (a regression would exceed them).
        for (const auto* q : {&up, &dn, &gd}) {
            expect(q->clicks == 0 && q->ampErrDb <= 0.1 && q->pitchCents <= 0.5,
                   "quality: resampled, no discontinuity, 1 kHz level within 0.1 dB, pitch within 0.5 cent (the guard's 250 ppm: 0.43)");
            expect(q->thdnShortDb <= -45 && q->sweepDevDb <= 5 && q->mtAmpErrDb <= 5 && q->drumErrDb <= 2 && q->impEnergyMinDb >= -3.5,
                   "quality: resampled within AOO's linear interpolation (100 ms THD+N <= -45 dB, response, tones <= 5 dB, hits <= 2 dB, impulses >= -3.5 dB)");
        }
        expect(gd.thdnShortDb <= std::max(up.thdnShortDb, dn.thdnShortDb) + 3 && gd.sweepDevDb <= std::max(up.sweepDevDb, dn.sweepDevDb) + 0.5,
               "quality: the guard's correction no worse than a 100-200 ppm clock difference (within 3 dB THD+N, 0.5 dB response)");
        expect(gp.clicksInGaps > 0, "quality: the gaps were measured");
        expect(gp.clicks == 0 && gp.thdnGapDb <= nom.thdnDb + 3, "quality: between gaps as clean as without them (no click outside a gap)");
        expect(gp.clickEndMax <= 4, "quality: the resume is ramped (curvature at most 4x the sine's own after the gap)");
        std::printf("INFO quality: loss onset step %.1fx the sine's curvature (AOO zero-fills the lost block: an unramped cut, 4.5.5e alike)\n", gp.clickStartMax);
    };

    // BL-011: the same bounds for the guard in mode 4, measured while it drains.
    tests["goal-quality"] = [] {
        using namespace quality;
        const double secs = 10 + 2 * 24 + 1.5;
        const auto up = run({"ppm+100", 100, 0, 0, 0}, secs), dn = run({"ppm-200", -100, 100, 0, 0}, secs), gd = run({"guard, mode 4", 0, 0, 35, 0, 4}, secs);
        expect(gd.segs[sine] >= 2 && gd.silencePeak <= 1e-6 && gd.clicks == 0 && gd.ampErrDb <= 0.1 && gd.pitchCents <= 0.5, "goal-quality: no discontinuity, 1 kHz level within 0.1 dB, pitch within 0.5 cent");
        expect(gd.thdnShortDb <= -45 && gd.sweepDevDb <= 5 && gd.mtAmpErrDb <= 5 && gd.drumErrDb <= 2 && gd.impEnergyMinDb >= -3.5, "goal-quality: within AOO's linear interpolation, the bounds of `quality`");
        expect(gd.thdnShortDb <= std::max(up.thdnShortDb, dn.thdnShortDb) + 3 && gd.sweepDevDb <= std::max(up.sweepDevDb, dn.sweepDevDb) + 0.5, "goal-quality: no worse than a 100-200 ppm clock difference (within 3 dB THD+N, 0.5 dB response)");
    };

    // BL-016: a sender at another rate. The filter reaches over 14 of its
    // frames, which last longer here (one more: the ratio moves): so much more
    // is filled per hole than with straight lines, and there is no step at its end.
    // Those are felt for one frame of a slower sender (BL-034), filled as 2.
    tests["sinc-rates"] = [] {
        for (const auto& [rate, reach] : {std::pair<double, U>{32000, 22 - 2}, {44100, 17 - 2}, {48000, 15}, {88200, 18}, {96000, 16}, {192000, 17}}) {
            U filled[2]{}, lost = 0;
            double bend[2]{}, quiet = 0;
            for (int k = 0; k < 3; ++k) {  // no loss, then loss: with the better one, with AOO's own
                auto s = build(2);
                s->noRef = true;
                s->seconds = 16;
                s->sizes.assign(2, {256});
                s->p[0].sinc = k < 2;
                s->p[0].rec.supplyHoldMs = 500;
                s->p[0].rec.conceal = true;
                auto f = std::make_unique<FaultPlan>();
                f->lossByTime = true;
                if (k) f->rules.push_back({0, 11.0, 14.0, 1, rate > 48000 ? 0.2 : 0.05});  // shorter blocks: more of them are sent again in time
                s->p[0].fault = std::move(f);
                make(*s, 1);
                s->p[1].dev->rate = rate;
                s->p[0].dev->gen = [](U) { return 0.f; };
                s->p[1].dev->gen = [rate = rate](U i) { return float(0.2 * std::sin(6.283185307179586 * std::fmod(220 * double(i) / rate, 1.0))); };
                mesh(*s, 2);
                run(*s, {0, 1});
                const auto& out = s->p[0].dev->left;
                double most = 0;
                for (U i = sec(10.5); i < sec(14.5); ++i) most = std::max(most, std::fabs(double(out[i]) - 2.0 * out[i - 1] + out[i - 2]));
                const auto& q = s->p[0].eng->peerStats(0);
                if (!k) { quiet = most; expect(q.framesPlayed > sec(5) && most > 0, "sinc-rates " + std::to_string(int(rate)) + ": heard"); continue; }
                filled[k - 1] = q.framesConcealed;
                bend[k - 1] = most;
                lost = q.aooLost;
            }
            const std::string n = "sinc-rates " + std::to_string(int(rate)) + ": ";
            const U more = filled[0] - filled[1];
            std::printf("INFO %slost %llu, filled %llu (AOO's own: %llu), bend %.5f (without loss %.5f; AOO's own %.5f)\n", n.c_str(), (unsigned long long)lost, (unsigned long long)filled[0], (unsigned long long)filled[1], bend[0], quiet, bend[1]);
            expect(lost > 5 && filled[0] > filled[1] && more % reach == 0 && more / reach <= lost, n + "each hole is filled as much longer as it is felt");
            expect(bend[0] < quiet + 4 * 0.2 / 64, n + "no step");
        }
    };

    // BL-034: senders at other rates, nothing lost: no tick where a block of theirs
    // ends (up to 155 times the tone's own curvature with AOO's own resampler).
    tests["rate-ticks"] = [] {
        for (double rate : {32000., 44100., 48000.})
            for (U B : {U(256), U(128), U(64)}) {
                auto s = build(2);
                s->block = unsigned(B);
                s->noRef = true;
                s->seconds = 14;
                s->sizes.assign(2, {unsigned(B)});
                make(*s, 1);
                s->p[1].dev->rate = rate;
                s->p[0].dev->gen = [](U) { return 0.f; };
                s->p[1].dev->gen = [rate = rate](U i) { return float(0.2 * std::sin(6.283185307179586 * std::fmod(220 * double(i) / rate, 1.0))); };
                mesh(*s, 2);
                run(*s, {0, 1});
                const auto& out = s->p[0].dev->left;
                double most = 0, top = 0;
                for (U i = sec(10.5); i < sec(13.5); ++i) {
                    most = std::max(most, std::fabs(double(out[i]) - 2.0 * out[i - 1] + out[i - 2]));
                    top = std::max(top, std::fabs(double(out[i])));
                }
                const double own = top * std::pow(6.283185307179586 * 220 / 48000, 2);
                const std::string n = "rate-ticks " + std::to_string(int(rate)) + ", " + std::to_string(B) + ": ";
                std::printf("INFO %stop %.4f, sharpest bend %.6f, %.1f times the tone's own\n", n.c_str(), top, most, most / own);
                expect(top > 0.05 && s->p[0].eng->peerStats(0).framesPlayed > sec(5), n + "heard");
                expect(most <= 4 * own, n + "no tick");
            }
    };

    // BL-036: a sender at 88.2 kHz and up plays 1 kHz, and with it a tone nobody can
    // hear that the change of rate puts at 5 kHz. Through the whole engine, with a
    // straight line (it is there, as loud as it was sent) and with the better
    // resampler (it is not); some blocks are lost, and the queue does the same in both.
    tests["rate-fold"] = [] {
        for (const auto& [mine, theirs] : {std::pair<double, double>{48000, 96000}, {48000, 88200}, {48000, 192000}, {44100, 96000}})
            for (unsigned B : {256u, 128u, 64u}) {
                const double high = mine - 5000;
                double heard[2]{}, folded[2]{};
                std::array<U, 5> did[2]{};
                for (int on = 0; on < 2; ++on) {
                    auto s = build(2);
                    s->block = B;
                    s->noRef = true;
                    s->wakeTimes = true;
                    s->seconds = 20;
                    s->sizes.assign(2, {B});
                    s->p[0].sinc = on;
                    s->p[0].rec.supplyHoldMs = 500;
                    s->p[0].fault = std::make_unique<FaultPlan>();
                    s->p[0].fault->lossByTime = true;
                    s->p[0].fault->rules.push_back({0, 14.0, 18.0, 1, 0.3});
                    make(*s, 1);
                    s->p[0].dev->rate = mine;
                    s->p[1].dev->rate = theirs;
                    s->p[1].dev->ppm = 80;
                    s->p[0].dev->gen = [](U) { return 0.f; };
                    s->p[1].dev->gen = [theirs = theirs, high](U k) {
                        const double t = double(k) / theirs;
                        return float(0.1 * std::sin(6.283185307179586 * std::fmod(1000 * t, 1.0)) + 0.1 * std::sin(6.283185307179586 * std::fmod(high * t, 1.0)));
                    };
                    mesh(*s, 2);
                    run(*s, {0, 1});
                    // One second, faded in and out: the level at `hz`, or within 20 Hz of it.
                    const auto at = [&](double hz) {
                        double most = 0;
                        for (double f = hz - 20; f <= hz + 20; f += 0.5) {
                            double re = 0, im = 0;
                            for (U i = 0; i < U(mine); ++i) {
                                const double w = 0.5 - 0.5 * std::cos(6.283185307179586 * double(i) / mine), a = 6.283185307179586 * f * double(i) / mine, v = s->p[0].dev->left[U(12 * mine) + i];
                                re += w * v * std::cos(a);
                                im += w * v * std::sin(a);
                            }
                            most = std::max(most, std::hypot(re, im) * 4 / mine);
                        }
                        return 20 * std::log10(most / 0.1 + 1e-9);
                    };
                    heard[on] = at(1000);
                    folded[on] = at(5000);
                    const auto& q = s->p[0].eng->peerStats(0);
                    did[on] = {U(q.framesPlayed), U(q.aooLost), U(q.gaps), U(q.staleResets), U(q.occRef)};
                }
                const std::string n = "rate-fold " + std::to_string(int(mine)) + " hears " + std::to_string(int(theirs)) + ", " + std::to_string(B) + ": ";
                std::printf("INFO %s%.0f Hz is heard at 5 kHz: %.1f dB, with the better resampler %.1f; 1 kHz %.2f and %.2f dB; lost %llu blocks\n", n.c_str(), high, folded[0], folded[1], heard[0], heard[1], (unsigned long long)did[1][1]);
                // Over a second the rate wanders a little (docs/RESAMPLER_BL016.md 4), in both alike.
                expect(heard[1] > -0.5 && std::fabs(heard[1] - heard[0]) < 0.05, n + "what was played is heard as loud as without it");
                expect(folded[0] > -10, n + "the tone is there to fold");
                expect(folded[1] < -60, n + "nothing is heard that was not played");
                expect(did[1][1] > 5, n + "blocks were lost");
                expect(did[0] == did[1], n + "the queue does the same as without it, also when blocks are lost");
            }
    };

    // BL-035: devices at rates far apart. Of a sender of more than about 1.5 times
    // its own rate a listener never heard anything: AOO's resampler had no room for
    // what one of its blocks takes. Both ways at once, in a quiet line and in a bad one.
    for (unsigned B : {256u, 128u, 64u}) tests["rate-far-" + std::to_string(B)] = [B] {
        struct Case { std::vector<double> rates; const char* bad; };
        std::vector<Case> cases;
        for (const char* bad : {"quiet", "loss", "stall", "late", "clocks"})
            for (const auto& [a, b] : {std::pair<double, double>{48000, 96000}, {48000, 88200}, {44100, 96000}, {48000, 192000}, {96000, 96000}})
                if (*bad == 'q' || b == 96000) cases.push_back({{a, b}, bad});
        cases.push_back({{48000, 96000, 44100}, "quiet"});
        cases.push_back({{48000, 96000, 44100}, "loss"});
        for (const auto& c : cases) {
            const std::string bad = c.bad;
            const std::size_t N = c.rates.size();
            auto s = build(unsigned(N));
            s->block = B;
            s->aooMs = B == 256 ? 10 : 5;
            s->noRef = true;
            s->wakeTimes = true;
            s->seconds = 26;
            s->sizes.assign(N, {B});
            for (auto& q : s->p) {
                q.rec.supplyHoldMs = 500;
                q.fault = std::make_unique<FaultPlan>();
                q.fault->lossByTime = true;
                if (bad == "loss") q.fault->rules.push_back({0, 12.0, 18.0, 1, 0.03});
                if (bad == "stall") { q.fault->stallAt = 12000000; q.fault->stallTo = 12045000; q.fault->apartUs = 20; }
                if (bad == "late") { q.fault->swapEvery = 50; q.fault->swapUs = 4000; }
            }
            make(*s, unsigned(N - 1));
            for (std::size_t i = 0; i < N; ++i) {
                s->p[i].dev->rate = c.rates[i];
                if (bad == "clocks") s->p[i].dev->ppm = i ? -80 : 80;
                // A tone of its own, silent for the first 0.1 s of every second.
                s->p[i].dev->gen = [rate = c.rates[i], hz = 220.0 * double(i + 1)](U k) {
                    const double t = std::fmod(double(k) / rate, 1.0) - 0.1;
                    return t < 0 ? 0.f : float(0.15 * std::sin(6.283185307179586 * hz * t));
                };
            }
            mesh(*s, unsigned(N));
            run(*s, [&] { std::vector<std::size_t> all(N); std::iota(all.begin(), all.end(), std::size_t(0)); return all; }());
            for (std::size_t i = 0; i < N; ++i) {
                const auto& out = s->p[i].dev->left;
                const double r = c.rates[i], mine = B * 1000 / r;
                // Where the tones begin again (the earliest sender), ms after they were played.
                const auto delay = [&](int sec) {
                    for (U k = U(sec * r + 0.1 * r); k < U(sec * r + 0.3 * r) && k < out.size(); ++k)
                        if (std::fabs(out[k]) > 0.01) return double(k) * 1000 / r - sec * 1000 - 100;
                    return -1.0;
                };
                double most = 0, top = 0;
                for (U k = U(10.2 * r); k < U(10.9 * r); ++k) {
                    most = std::max(most, std::fabs(double(out[k]) - 2.0 * out[k - 1] + out[k - 2]));
                    top = std::max(top, std::fabs(double(out[k])));
                }
                std::string who;
                double slowest = 0, own = 2.0 / 32768;  // the tones' own curvature, and the rounding to 16 bits
                for (std::size_t j = 0; j < N; ++j)
                    if (j != i) {
                        who += (who.empty() ? "" : "+") + std::to_string(int(c.rates[j]));
                        slowest = std::max(slowest, B * 1000 / c.rates[j]);
                        own += 0.15 * std::pow(6.283185307179586 * 220 * double(j + 1) / std::min(r, c.rates[j]), 2);
                    }
                const std::string n = "rate-far " + bad + " " + std::to_string(B) + ", " + std::to_string(int(r)) + " hears " + who + ": ";
                U gaps = 0, lost = 0, falses = 0;
                double played = 1e9;
                for (unsigned j = 0; j + 1 < N; ++j) {
                    const auto& q = s->p[i].eng->peerStats(j);
                    gaps += q.gaps;
                    falses += q.falseGaps;
                    lost += q.aooLost;
                    played = std::min(played, double(q.framesPlayed) / r);
                }
                const double before = delay(11), after = delay(24);
                std::printf("INFO %stop %.3f, bend %.1f times its own, delay %.2f then %.2f ms, played %.2f s, gaps %llu, lost %llu\n", n.c_str(), top, most / own, before, after, played, (unsigned long long)gaps, (unsigned long long)lost);
                expect(top > 0.14 && played > 25 && s->p[i].eng->session().outputOpen(), n + "heard to the end");
                expect(most <= 2 * own, n + "no tick");
                const double plan = mine * (P2Config{}.lead + 3) + s->aooMs + 2 * slowest;  // lead, tick and device; AOO's buffer in whole blocks, one of them on its way
                expect(before > 0 && before <= plan && after > 0 && after <= plan, n + "no more delay than its buffers");
                expect(falses == 0 && gaps == (bad == "stall" ? N - 1 : 0), n + "nothing interrupts it but the line");
            }
        }
    };

    // BL-035: other rates and other block sizes at once, up to 16 blocks of a sender
    // in one tick of the listener (more than 6 were taken for a backlog, for ever).
    // What the listener counts as queued is in its own frames: the guard's reference
    // is the buffer AOO really made.
    tests["rate-blocks"] = [] {
        struct Side { double rate; unsigned block; };
        const std::pair<Side, Side> pairs[]{{{48000, 256}, {96000, 64}}, {{48000, 256}, {88200, 64}}, {{48000, 256}, {192000, 128}}, {{48000, 256}, {192000, 64}},
                                            {{48000, 128}, {192000, 64}}, {{48000, 256}, {48000, 32}}, {{48000, 64}, {44100, 256}}, {{96000, 64}, {48000, 256}}, {{96000, 256}, {96000, 256}}};
        for (const auto& [a, b] : pairs) {
            const Side side[2]{a, b};
            auto s = build(2);
            s->aooMs = 10;
            s->noRef = true;
            s->wakeTimes = true;
            s->seconds = 20;
            s->sizes = {{a.block}, {b.block}};
            for (int i = 0; i < 2; ++i) s->p[i].block = side[i].block;
            make(*s, 1);
            for (int i = 0; i < 2; ++i) {
                s->p[i].dev->rate = side[i].rate;
                s->p[i].dev->gen = [rate = side[i].rate](U k) { return float(0.15 * std::sin(6.283185307179586 * std::fmod(220 * double(k) / rate, 1.0))); };
            }
            mesh(*s, 2);
            run(*s, {0, 1});
            for (int i = 0; i < 2; ++i) {
                const Side me = side[i], you = side[1 - i];
                const std::string n = "rate-blocks " + std::to_string(int(me.rate)) + "/" + std::to_string(me.block) + " hears " + std::to_string(int(you.rate)) + "/" + std::to_string(you.block) + ": ";
                const auto& q = s->p[i].eng->peerStats(0);
                double top = 0;
                for (U k = U(15 * me.rate); k < U(19 * me.rate); ++k) top = std::max(top, std::fabs(double(s->p[i].dev->left[k])));
                // AOO: whole blocks of the sender for 10 ms, at least one of mine.
                const unsigned theirs = std::max(unsigned(you.rate / 100), me.block), whole = (theirs + you.block - 1) / you.block * you.block;
                const double buffer = whole * me.rate / you.rate;
                std::printf("INFO %stop %.3f, played %.2f s, gaps %llu, stale %llu, reference %llu frames of a buffer of %.0f, %u blocks\n", n.c_str(), top, double(q.framesPlayed) / me.rate,
                            (unsigned long long)q.gaps, (unsigned long long)q.staleResets, (unsigned long long)q.occRef, buffer, s->p[i].eng->bufferBlocks());
                expect(top > 0.14 && double(q.framesPlayed) > 19 * me.rate && q.gaps == 0 && q.staleResets == 0, n + "heard, nothing interrupts it");
                // BL-037: and half of what comes at once beyond what one tick takes. Where one
                // block lasts three ticks or more that is always so; else it depends on the phase.
                const double each = you.block * me.rate / you.rate / me.block, top1 = std::max(0.0, std::ceil(1 / each) * each - 1) * me.block / 2;
                expect(double(q.occRef) >= buffer + (each >= 3 ? top1 : 0) - 2 && double(q.occRef) <= buffer + top1 + 2, n + "counted in its own frames");
                expect(s->p[i].eng->bufferBlocks() == (unsigned(me.rate / 100) + me.block - 1) / me.block, n + "its buffer in blocks at its own rate");
            }
        }
    };

    // BL-037: participants whose blocks are not of one length. What is counted in
    // blocks of the sender and what in blocks of the listener must meet in time.
    struct Pair {
        unsigned mine{}, theirs{};  // blocks (48 kHz)
        double rttMs{}, loss{}, stallMs{};
        int resend{-2}, aooMs{10};
        double seconds{21}, ppm{};
        bool adapt{};
        std::vector<Rule> late{};
        unsigned callback{};  // the sender's (0: its block)
        double mineRate{48000}, theirsRate{48000};
        double jitterMs{}, jitterSec{};  // until then
        unsigned seed{1};
        bool single{};        // loss: one datagram by itself, not a block
        double rateLater{};   // from 12 s on, the sender's device opened again (0: not)
        unsigned channels{1};  // the sender's
    };
    struct PairHeard {
        std::unique_ptr<Sim> s;
        U lost{}, asked{}, used{}, gaps{}, blocks{};  // from 11 s on
        double before{}, after{};                     // delay (ms) at 10 s and at the end
        const PeerStats& st() const { return s->p[0].eng->peerStats(0); }
    };
    const auto pairRun = [](const Pair& c) {
        PairHeard r;
        r.s = build(2);
        auto& s = *r.s;
        s.lead = 3; s.aooMs = c.aooMs; s.resend = c.resend; s.noRef = true; s.wakeTimes = true; s.seconds = c.seconds; s.adapt = c.adapt;
        s.p[0].block = c.mine; s.p[1].block = c.theirs;
        s.p[1].channels = c.channels; s.p[1].inputs = int(c.channels);
        s.sizes = {{c.mine}, {c.callback ? c.callback : c.theirs}};
        s.p[0].rec.supplyHoldMs = 500;
        s.p[0].fault = std::make_unique<FaultPlan>();
        auto& f = *s.p[0].fault;
        f.lossByTime = !c.single;
        f.answerUs = U(c.rttMs * 1000);
        f.rules = c.late;
        if (c.loss > 0) f.rules.push_back({0, 11.0, c.seconds, 1, c.loss});
        if (c.stallMs > 0) { f.stallAt = 12000000; f.stallTo = 12000000 + U(c.stallMs * 1000); f.apartUs = 20; }
        f.jitterUs = U(c.jitterMs * 1000); f.jitterTo = U(c.jitterSec * 1e6); f.jitter.seed(c.seed);
        make(s, 1);
        s.p[1].dev->ppm = c.ppm;
        s.p[0].dev->rate = c.mineRate;
        s.p[1].dev->rate = c.theirsRate;
        s.p[1].dev->gen = [rate = c.theirsRate](U k) {  // silent for the first 0.1 s of every second
            const double t = std::fmod(double(k) / rate, 1.0) - 0.1;
            return t < 0 ? 0.f : float(0.15 * std::cos(6.283185307179586 * 440 * t));
        };
        mesh(s, 2);
        std::array<U, 5> a{};
        const auto read = [&] { const auto& p = s.p[0].eng->peerStats(0); return std::array<U, 5>{p.aooLost, p.resendAsked, p.aooResent, p.gaps, p.arrivals}; };
        int step = 0;
        s.event = [&](double t, Sim& m) {
            if (t < 11) a = read();
            auto& q = m.p[1];
            if (c.rateLater > 0 && !step && t >= 12) {
                step = 1;
                q.eng->close();
                q.dev->rate = c.rateLater;
                expect(m.open(1), "pair: the sender's device opened again");
            }
            if (step == 1 && t >= 12.5) { step = 2; q.own.recover(); }
        };
        run(s, {0, 1});
        const auto b = read();
        r.lost = b[0] - a[0]; r.asked = b[1] - a[1]; r.used = b[2] - a[2]; r.gaps = b[3] - a[3]; r.blocks = b[4] - a[4];
        const auto& out = s.p[0].dev->left;
        const auto delay = [&](int sec) {
            const double R = c.mineRate;
            for (U k = U((sec + 0.1) * R); k < U((sec + 0.3) * R) && k < out.size(); ++k) if (std::fabs(out[k]) > 0.05) return double(k) * 1000 / R - sec * 1000 - 100;
            return -1.0;
        };
        r.before = delay(10);
        r.after = delay(int(c.seconds) - 1);
        return r;
    };
    static constexpr std::pair<unsigned, unsigned> unlike[]{{256, 64}, {256, 128}, {128, 64}, {128, 256}, {64, 128}, {64, 256}};
    const auto pairLine = [](const std::string& n, const PairHeard& r) {
        const auto& p = r.st();
        std::printf("INFO %slost %llu, asked %llu, of use %llu, interruptions %llu (%llu in all), delay %.2f -> %.2f ms, worst margin %.2f ms, advised %u\n", n.c_str(), (unsigned long long)r.lost, (unsigned long long)r.asked,
                    (unsigned long long)r.used, (unsigned long long)r.gaps, (unsigned long long)p.gaps, r.before, r.after, double(p.margin.worstUs) / 1000, r.s->p[0].eng->advisedBlocks(0));
    };
    const auto pairName = [](const char* what, const Pair& c) { return std::string(what) + " " + std::to_string(c.mine) + " hears " + std::to_string(c.theirs) + ": "; };
    // A device callback of many of the sender's blocks. Of 64 frames eight at once
    // are two ticks of a listener of 256: taken for a backlog and dropped, every
    // time, it was never heard. (16 at once, 1024 of 64, fill AOO's queue: BL-030.)
    for (const unsigned mine : {256u, 128u, 64u})
        tests["pair-callbacks-" + std::to_string(mine)] = [pairRun, pairLine, pairName, mine] {
            for (const auto& [m, t] : unlike)
                for (const unsigned cb : {480u, 512u, 768u, 1024u}) {
                    if (m != mine || cb / t > 12) continue;
                    Pair c;
                    c.mine = m; c.theirs = t; c.callback = cb; c.seconds = 26;
                    const auto r = pairRun(c);
                    const std::string n = pairName("pair-callbacks", c) + "callbacks of " + std::to_string(cb) + ": ";
                    pairLine(n, r);
                    expect(r.before > 0 && r.after > 0 && r.st().framesPlayed > U(25 * 48000) && r.st().gaps == 0 && r.lost == 0, n + "heard from the start, nothing interrupts it");
                }
        };
    // Lost blocks: asked for when the answer can still be of use, and only then.
    tests["pair-resend"] = [pairRun, pairLine, pairName] {
        for (const auto& [m, t] : unlike)
            for (const int aoo : {10, 20}) {
                Pair c;
                c.mine = m; c.theirs = t; c.aooMs = aoo; c.loss = 0.05; c.resend = 0;
                const auto never = pairRun(c);
                c.resend = -2;
                c.rttMs = 0.5;
                const auto fast = pairRun(c);
                c.rttMs = 40;
                const auto slow = pairRun(c);
                const std::string n = pairName("pair-resend", c) + std::to_string(aoo) + " ms: ";
                pairLine(n + "never: ", never); pairLine(n + "fast: ", fast); pairLine(n + "slow: ", slow);
                expect(fast.gaps <= never.gaps && slow.gaps <= never.gaps && fast.lost <= never.lost && slow.lost <= never.lost, n + "no worse than without asking");
                // Enough blocks of the sender behind it to ask, and time left.
                if (t < m && (aoo == 20 || (m == 128 && t == 64))) expect(fast.lost * 4 < never.lost, n + "most blocks are repaired");
                expect(slow.asked <= slow.blocks / 16 / 4 + 20, n + "hopeless requests are not made");
            }
    };
    // A sender of long blocks: more is queued on average, and that is no excess.
    // It was drained, and what the line's delays needed with it.
    tests["pair-rough"] = [pairRun, pairLine, pairName] {
        for (const unsigned cb : {256u, 512u}) for (const double most : {8.0, 14.0}) for (const unsigned seed : {1u, 2u}) {
            Pair c;
            c.mine = 64; c.theirs = 256; c.callback = cb; c.seconds = 60;
            std::minstd_rand rnd{seed};
            const auto u = [&] { return double(rnd() - 1) / double(std::minstd_rand::max()); };
            for (double at = 11; at < 58; at += 0.1 + 0.9 * u()) c.late.push_back({0, at, at + most * u() / 1000, 2, 0});
            const auto r = pairRun(c);
            const std::string n = pairName("pair-rough", c) + "callbacks of " + std::to_string(cb) + ", up to " + std::to_string(int(most)) + " ms, " + std::to_string(seed) + ": ";
            pairLine(n, r);
            expect(r.gaps == 0 && r.lost == 0, n + "not interrupted");
            expect(r.before > 0 && std::fabs(r.after - r.before) < 0.5, n + "the delay stays what it began with");
        }
    };
    // Late data against what the margin says: as for a sender of the listener's
    // own blocks. And the queue has room for the same time of shorter blocks.
    tests["pair-late"] = [pairRun, pairLine, pairName] {
        for (const auto& [m, t] : unlike) for (const bool adapt : {false, true}) for (const double ms : {25.0, 45.0}) {
            Pair c;
            c.mine = m; c.stallMs = ms; c.adapt = adapt; c.seconds = 26;
            c.theirs = m;
            const auto same = pairRun(c);
            c.theirs = t;
            const auto r = pairRun(c);
            const std::string n = pairName("pair-late", c) + std::to_string(int(ms)) + " ms" + (adapt ? ", adapt: " : ": ");
            pairLine(n, r);
            const int a = int(r.s->p[0].eng->advisedBlocks(0)), b = int(same.s->p[0].eng->advisedBlocks(0));
            const int one = int((std::max(m, t) + m - 1) / m);  // the longer block: its phase is another
            // Interrupted, `adapt` measures no more: only alike runs compare.
            if (r.gaps == same.gaps) expect(std::abs(a - b) <= one + 1, n + "advised " + std::to_string(a) + " blocks, for the same blocks " + std::to_string(b));
            expect(r.gaps <= 1 && r.after > 0, n + "one interruption at most, heard again");
            if (adapt) expect(r.lost == 0, n + "what came late at once is kept");
        }
    };

    // Other rates: a block of another length by a fraction of a tick.
    tests["pair-rates"] = [pairRun, pairLine, pairName] {
        struct Case { double mine, theirs; unsigned block, other; };
        for (const auto& [a, b, m, t] : {Case{44100, 48000, 64, 64}, Case{48000, 44100, 128, 128}, Case{48000, 96000, 128, 128}, Case{44100, 48000, 128, 64}}) {
            Pair c;
            c.mine = m; c.theirs = t; c.mineRate = a; c.theirsRate = b; c.aooMs = 20; c.loss = 0.05; c.resend = 0;
            const auto never = pairRun(c);
            c.resend = -2; c.rttMs = 4;
            const auto r = pairRun(c);
            const std::string n = pairName("pair-rates", c) + std::to_string(int(a)) + " from " + std::to_string(int(b)) + ": ";
            pairLine(n + "never: ", never); pairLine(n, r);
            expect(r.gaps == 0 && r.lost * 4 < never.lost, n + "most blocks are repaired");
        }
    };
    // The buffer advised starts from the one AOO made: three of 256 at 15 ms are
    // twelve of 64, not the eleven or so it was asked for.
    tests["pair-advice"] = [pairRun, pairLine, pairName] {
        for (const auto& [t, aoo, made] : {std::tuple<unsigned, int, int>{256, 11, 12}, {128, 11, 10}, {64, 11, 9}}) {
            Pair c;
            c.mine = 64; c.theirs = t; c.aooMs = aoo; c.seconds = 9;  // too short to advise less
            const auto r = pairRun(c);
            const auto& e = *r.s->p[0].eng;
            const std::string n = pairName("pair-advice", c);
            pairLine(n, r);
            expect(int(r.st().bufferFrames) == made * 64, n + "the buffer made: " + std::to_string(r.st().bufferFrames.load()) + " frames");
            expect(int(e.advisedBlocks(0)) == made && r.st().margin.seconds > 0, n + "advised from it");
        }
    };
    // BL-015: a block too long for one datagram comes in parts. They are one block:
    // as datagrams, two of 512 were a burst to a listener of 128, never its rhythm,
    // and what the queue needs for it was drained.
    for (const unsigned theirs : {512u, 1024u})
        tests["stereo-parts-" + std::to_string(theirs)] = [pairRun, pairLine, pairName, theirs] {
            for (const unsigned mine : {512u, 256u, 128u, 64u})
                for (const unsigned cb : {512u, 1024u})
                    for (const double ms : {0.0, 12.0, 60.0}) {
                        if (ms > 12 && theirs > 512) continue;  // docs/STEREO_BL015.md, section 6
                        Pair c;
                        c.mine = mine; c.theirs = theirs; c.callback = cb; c.seconds = 26; c.stallMs = ms; c.aooMs = 20;
                        const std::string n = pairName("stereo-parts", c) + "callbacks of " + std::to_string(cb) + ", " + std::to_string(int(ms)) + " ms late: ";
                        const auto one = pairRun(c);
                        c.channels = 2;
                        const auto two = pairRun(c);
                        pairLine(n + "mono ", one); pairLine(n + "stereo ", two);
                        if (ms > 12) {  // how much comes in the first tick after it depends on the number of datagrams
                            expect(two.st().gaps <= 1 && two.lost == 0 && two.after > 0 && two.after < two.before + 0.5, n + "one interruption, and no delay that stays");
                            continue;
                        }
                        expect(two.st().gaps == 0 && two.lost == 0 && two.before == one.before && two.after == one.after, n + "what mono gives");
                        // Two blocks at once to a listener of as long ones are drained a little in mono as well.
                        if (mine < 512) expect(two.after > 0 && std::fabs(two.after - two.before) < 0.5, n + "the delay stays what it began with");
                    }
        };
    // Late at random, and blocks lost whole: every part of an answer is of use.
    tests["stereo-parts-rough"] = [pairRun, pairLine, pairName] {
        for (const unsigned mine : {128u, 64u}) for (const unsigned seed : {1u, 2u, 3u}) {
            Pair c;
            c.mine = mine; c.theirs = 512; c.channels = 2; c.seconds = 60; c.aooMs = 20;
            std::minstd_rand rnd{seed};
            const auto u = [&] { return double(rnd() - 1) / double(std::minstd_rand::max()); };
            for (double at = 11; at < 58; at += 0.1 + 0.9 * u()) c.late.push_back({0, at, at + 24 * u() / 1000, 2, 0});
            const auto r = pairRun(c);
            const std::string n = pairName("stereo-parts-rough", c) + std::to_string(seed) + ": ";
            pairLine(n, r);
            expect(r.gaps == 0 && r.lost == 0 && r.before > 0 && std::fabs(r.after - r.before) < 0.5, n + "not interrupted, the delay stays");
        }
        for (const unsigned mine : {512u, 256u, 128u}) {
            Pair c;
            c.mine = mine; c.theirs = 512; c.channels = 2; c.seconds = 60; c.aooMs = 60; c.rttMs = 4;
            for (double at = 11; at < 58; at += 0.2) c.late.push_back({0, at, at + 0.0107, 1, 0});  // one block of nineteen: what new blocks earn
            const auto r = pairRun(c);
            const std::string n = pairName("stereo-parts-rough", c) + "one block of nineteen lost: ";
            pairLine(n, r);
            expect(r.gaps == 0 && r.used > 2 * 200 && r.lost * 10 < r.used / 2, n + "asked for and repaired");  // used: parts
        }
        for (const unsigned mine : {512u, 256u, 128u}) {  // one part of a block, the other is there
            Pair c;
            c.mine = mine; c.theirs = 512; c.channels = 2; c.seconds = 60; c.aooMs = 60; c.rttMs = 4; c.loss = 0.02; c.single = true;
            const auto r = pairRun(c);
            c.channels = 1; c.loss = 0.04;  // as many blocks
            const auto one = pairRun(c);
            const std::string n = pairName("stereo-parts-rough", c) + "single parts lost: ";
            pairLine(n + "mono ", one); pairLine(n + "stereo ", r);
            expect(r.gaps == 0 && r.used > 100 && r.lost * 5 < r.used && r.lost <= one.lost + 10, n + "asked for and repaired, as in mono");
        }
    };
    // The sender comes back with blocks of another length: nothing counted in the
    // old ones is used, and lost blocks are repaired again.
    tests["pair-change"] = [pairRun, pairLine, pairName] {
        for (const auto& [from, to] : {std::pair<double, double>{48000, 96000}, {96000, 48000}}) {
            Pair c;
            c.mine = c.theirs = 128; c.aooMs = 20; c.theirsRate = from; c.rateLater = to; c.loss = 0.05; c.rttMs = 4; c.seconds = 24;
            const auto r = pairRun(c);
            const std::string n = pairName("pair-change", c) + std::to_string(int(from)) + " then " + std::to_string(int(to)) + ": ";
            pairLine(n, r);
            expect(r.gaps <= 1 && r.st().framesPlayed > U(22 * 48000), n + "one interruption, heard again");
            expect(r.used > r.lost, n + "most blocks are repaired");
        }
    };
    // Found by review: blocks brought together by jitter while the stream begins
    // are no reason to keep more queued for good.
    tests["pair-start"] = [pairRun, pairLine, pairName] {
        for (unsigned seed = 1; seed <= 24; ++seed) {
            Pair c;
            c.mine = 64; c.theirs = 256; c.seconds = 16; c.jitterMs = 14; c.jitterSec = 14; c.seed = seed * 7919;
            const auto r = pairRun(c);
            const std::string n = pairName("pair-start", c) + std::to_string(seed) + ": ";
            pairLine(n, r);
            std::printf("INFO %sreference %llu\n", n.c_str(), (unsigned long long)r.st().occRef);
            expect(r.after > 0 && r.st().occRef <= 512 + 96 + 2, n + "no more is kept than one block needs");
        }
    };

    // BL-016: the same signals with the better resampler: what the clocks'
    // difference takes from the treble with AOO's own (3 to 4 dB) stays.
    tests["sinc-quality"] = [] {
        using namespace quality;
        const double secs = 10 + 2 * 24 + 1.5;
        Cond c[]{{"sinc, nominal", 0, 0, 0, 0}, {"sinc, ppm+100", 100, 0, 0, 0}, {"sinc, ppm-200", -100, 100, 0, 0}, {"sinc, guard", 0, 0, 35, 0, 4}};
        Stats r[4];
        for (int i = 0; i < 4; ++i) { c[i].sinc = true; r[i] = run(c[i], secs); }
        expect(r[0].thdnDb <= -80 && r[0].sweepDevDb <= 0.1 && r[0].ampErrDb <= 0.01 && r[0].impEnergyMinDb >= -0.01 && r[0].clicks == 0, "sinc-quality: equal clocks, transparent, as without it");
        for (const auto& q : r) expect(q.segs[sine] >= 2 && q.silencePeak <= 1e-6 && q.clicks == 0 && q.ampErrDb <= 0.01 && q.pitchCents <= 0.5 && q.thdnShortDb <= -45, "sinc-quality: no discontinuity, 1 kHz level within 0.01 dB, pitch and THD+N within the bounds of `quality`");
        for (int i = 1; i < 4; ++i) expect(r[i].sweepDevDb <= 1 && r[i].impEnergyMinDb >= -1 && r[i].drumErrDb <= 0.6, "sinc-quality: response within 1 dB (5 without), impulses -1 dB (-3.5), hits 0.6 dB (2)");
    };

    tests["clock-hour"] = [] {
        ClockCase c;
        c.name = "clock-hour";
        c.seconds = 3600;
        c.every = 60;
        c.quiet = true;
        c.ppm = {0, 100, -50, 25};
        c.sine = {20, 0, 30, 0};  // slow swings on top (period 15 min)
        c.sinePeriod = 900;
        const auto r = clockRun(c);
        // The guard drains only beyond one block above the reference, and a
        // shortage is left to the fast resync (docs/CLOCK_455F.md): over the
        // hour, the delay of every pair within that band (5.33 ms), at most
        // two drift gaps (each a fast resync), no lost block, no growth.
        const std::string n = c.name + ": ";
        expect(r.missingWindows == 0 && r.checked > 0 && r.failed * 1000 <= r.checked, n + "every pair identified in every window, at most 1/1000 blocks not");
        expect(r.aooLost == 0 && r.gaps <= 2, n + "no lost block; at most two drift gaps in the hour (fast resync)");
        expect(r.growthMax <= 5.4 && r.endGrowthMax <= 5.4, n + "delay of every pair within the guard band (5.33 ms) of an earlier value over the hour");
        expect(r.over == 0 && r.silenced == 0, n + "no output lock, output within the ceiling");
    };
    // CP5: a stall over 20 ms. mode 1 = the virtual device's re-anchor (its
    // frame axis falls behind real time by the stall: SimDevice); mode 2 = a
    // hardware clock (the frames of the stall are lost, the axis continues).
    for (int mode : {1, 2}) {
        for (int who : {0, 1}) {  // the listener's own device, or a sender's
            const std::string name = std::string("reanchor-") + (mode == 1 ? "sim" : "hw") + (who ? "-sender" : "-listener");
            tests[name] = [mode, who, name] {
                ClockCase c;
                c.name = name;
                c.seconds = 180;
                c.ppm = {0, 30, -30, 10};
                c.stallMode = mode;
                c.stalls = {{std::size_t(who), 30.0, 35}};
                const auto r = clockRun(c);
                expect(r.missingWindows == 0 && r.over == 0 && r.silenced == 0, c.name + ": every window identified, no output lock");
                std::printf("INFO %s: largest rise right after the stall %.3f ms; at the end %.3f ms above the first window\n", c.name.c_str(),
                            r.growthMax, r.endGrowthMax);
                expect(r.endGrowthMax <= 7.5, c.name + ": 140 s after the stall every pair is back within the guard band (7.5 ms) of its delay before");
                if (defaultPolicy()) expect(r.guardActs > 0 && r.corrMax <= 250.001, c.name + ": drained by the guard (no drop or repeat), within 250 ppm");
            };
        }
    }

    // ---- Stage 4.5.5e: per-participant faults and recovery (listener 0)
    struct Named { const char* name; double ms; };
    for (const auto& g : {Named{"gap1", 256 / 48.0}, Named{"gap2", 2 * 256 / 48.0}, Named{"gap5", 5 * 256 / 48.0},
                          Named{"gap10", 10 * 256 / 48.0}, Named{"gap50ms", 50}, Named{"gap100ms", 100}, Named{"gap500ms", 500},
                          Named{"gap3s", 3000}}) {
        tests[g.name] = [g] {
            GapCase c;
            c.name = g.name;
            c.ms = g.ms;
            const auto r = gapRun(c);
            expectOutage(c, r);
            if (defaultPolicy()) {  // 4.5.5f fast resync (docs/CLOCK_455F.md)
                const double blockMs = 256 / 48.0;
                const U faultBlocks = U(std::ceil(g.ms / blockMs - 1e-9));
                expect(r.recoverMs <= 3 * blockMs + 0.01,
                       c.name + ": fast resync: extra silence beyond the fault at most 3 blocks");
                expect(r.failedOut <= faultBlocks + 4,
                       c.name + ": fast resync: silent blocks at most the fault + 4 (one straddled block, 3 to resync)");
            }
        };
    }
    for (const auto& g : {Named{"conceal1", 256 / 48.0}, Named{"conceal10", 10 * 256 / 48.0}, Named{"conceal500ms", 500}}) {
        tests[g.name] = [g] {
            GapCase c;
            c.name = g.name;
            c.ms = g.ms;
            c.conceal = true;
            const auto r = gapRun(c);
            expectOutage(c, r);
            expect(c.ms < 30 || r.concealed > 0, c.name + ": concealment applied to the gap (counted, not as played PCM)");
        };
    }
    // Packet loss inside a running stream: 5 % of datagrams for 2 s.
    tests["loss5"] = [] {
        GapCase c;
        c.name = "loss5";
        c.ms = 2000;
        c.loss = 0.05;
        const auto r = gapRun(c);
        expect(r.othersFailed == 0 && r.silencedDuring == 0 && r.over == 0,
               "loss5: other participants played in every block (failures only beside the lossy stream during the loss), no output lock");
        expect(r.measurementOnly <= r.aooLost, "loss5: blocks played but not identified are at most AOO's zero-filled lost blocks");
        expect(r.aooLost + r.gaps > 0, "loss5: the losses are seen (AOO lost-block events or stream gaps)");
        expect(r.lagFreshShift <= 2 && r.preFailed == 0, "loss5: delay after the loss period not grown");
    };
    // A stalled path delivers 500 ms of datagrams at once: the backlog must
    // not play (it would add 500 ms of old PCM, or the latency would grow).
    tests["backlog"] = [] {
        GapCase c;
        c.name = "backlog";
        c.ms = 500;
        c.mode = 2;
        const auto r = gapRun(c);
        expectOutage(c, r);
        if (defaultPolicy())  // 4.5.5f: the arrival reset alone would play the backlog; the stale rule drops it
            expect(r.arrivalResets >= 1 && r.staleResets >= 1, "backlog: fast resync fell back to dropping the stale backlog");
    };
    tests["multi"] = [] {
        GapCase c;
        c.name = "multi";
        c.out = {2, 3};
        c.ms = 100;
        expectOutage(c, gapRun(c));
    };
    tests["lastone"] = [] {  // two of three gone for 500 ms: one participant keeps the output open
        GapCase c;
        c.name = "lastone";
        c.out = {2, 3};
        c.ms = 500;
        c.conceal = true;
        const auto r = gapRun(c);
        expectOutage(c, r);
        expect(r.othersInterfered <= 2, "lastone: at most one block per concealed tail is counted apart");
    };
    tests["lastone-plain"] = [] {  // the same without concealment: no signal beside the streams, nothing to except
        GapCase c;
        c.name = "lastone-plain";
        c.out = {2, 3};
        c.ms = 500;
        const auto r = gapRun(c);
        expectOutage(c, r);
        expect(r.measurementOnly == 0 && r.othersInterfered == 0, "lastone-plain: every block the engine played is identified");
    };
    tests["variable-gap"] = [] {
        GapCase c;
        c.name = "variable-gap";
        c.ms = 100;
        c.lead = 3;
        c.aooMs = 20;
        c.sizes = {{192, 320, 256, 128, 384}, {256}, {128, 384}, {240, 272, 256, 256}};
        expectOutage(c, gapRun(c));
    };

    // Every participant out at listener 0: the whole-output lock holds while
    // the streams resync, and only an explicit Recover reopens the output.
    tests["allout"] = [] {
        auto s = build(4);
        auto& L0 = s->p[0];
        L0.rec.conceal = true;  // concealment must not keep the output open
        L0.fault = std::make_unique<FaultPlan>();
        for (unsigned k = 0; k < 3; ++k) L0.fault->rules.push_back({k, 11.0, 11.5, 1, 0});
        make(*s, 3);
        mesh(*s, 4);
        U handed115 = 0, handed13 = 0, nz = 0, from = 0, to = 0;
        bool rec = false;
        StreamState back[3]{};
        s->event = [&](double t, Sim& m) {
            auto& e = *m.p[0].eng;
            if (!from && t >= 11.1) { from = m.frame(); handed115 = e.session().handedOff(); }
            if (!to && t >= 13.4) {
                to = m.frame();
                handed13 = e.session().handedOff();
                for (unsigned k = 0; k < 3; ++k) back[k] = e.peerStream(k);
            }
            if (!rec && t >= 13.5) { rec = true; m.p[0].own.recover(); }
        };
        run(*s, {0, 1, 2, 3});
        for (U f = from; f < to; ++f) nz += s->p[0].dev->left[f] != 0.f || s->p[0].dev->right[f] != 0.f;
        slotLine("allout", 0, *s->p[0].eng);
        std::printf("INFO allout: handed between 11.1 s and 13.4 s %llu, nonzero frames %llu, states at 13.4 s %s %s %s, silenced %llu\n",
                    (unsigned long long)(handed13 - handed115), (unsigned long long)nz, streamStateName(back[0]), streamStateName(back[1]),
                    streamStateName(back[2]), (unsigned long long)s->p[0].eng->session().silenced());
        expect(handed13 == handed115 && nz == 0,
               "allout: no participant ready -> whole output locked (concealment does not hold it open)");
        expect(back[0] == StreamState::playing && back[1] == StreamState::playing && back[2] == StreamState::playing,
               "allout: every stream resynced to playing while the output stays locked (no automatic reopen)");
        const auto a = analyse(*s, 0, others(4, 0), sec(14), sec(17.5));
        print("allout-back", 0, others(4, 0), a);
        expect(clean(a.src[0]) && clean(a.src[1]) && clean(a.src[2]) && s->p[0].own.applied,
               "allout: after the explicit Recover all three are heard again");
    };

    // BL-001: two participants, 128 frames (lead 3, AOO 5 ms), one short
    // interruption of the only sender at listener 0. The stream itself returns
    // within milliseconds, but one callback without playable PCM ends the
    // whole output (noReadySources, contract S7) until an explicit Recover:
    // the "one direction silent to the end" of the 120 s benches. Two causes:
    // datagrams dropped at the socket, and the sender's device stalling.
    for (const bool stall : {false, true})
        tests[stall ? "pair-stall" : "pair-gap"] = [stall] {
            const std::string name = stall ? "pair-stall" : "pair-gap";
            auto s = build(2);
            s->block = 128;
            s->lead = 3;
            s->aooMs = 5;
            s->seconds = 20;
            s->sizes = {{128}, {128}};
            if (!stall) {
                s->p[0].fault = std::make_unique<FaultPlan>();
                s->p[0].fault->rules.push_back({0, 11.0, 11.02, 1, 0});
            }
            make(*s, 1);
            if (stall) s->p[1].dev->stalls.push_back({11.0, 20});
            mesh(*s, 2);
            StreamLog log(4096);
            s->p[0].eng->setStreamLog(&log);
            U handed12 = 0, handed14 = 0;
            StreamState at14{};
            bool rec = false;
            OutputEnd why{};
            double endS = 0;
            U ends = 0, locks = 0, endsB = 0;
            s->event = [&](double t, Sim& m) {
                auto& e = *m.p[0].eng;
                if (!handed12 && t >= 12) handed12 = e.session().handedOff();
                if (!rec && t >= 14) {
                    rec = true;
                    handed14 = e.session().handedOff();
                    at14 = e.peerStream(0);
                    why = e.session().lastOutputEnd();
                    endS = double(e.session().lastOutputEndUs() - m.t0) / 1e6;
                    ends = e.session().outputEndCount(OutputEnd::noReadySources);
                    locks = e.session().deadlineLocks();
                    endsB = m.p[1].eng->session().outputEndCount(OutputEnd::noReadySources);
                    m.p[0].own.recover();
                }
            };
            run(*s, {0, 1});
            U gapAt = 0, backAt = 0;
            for (std::size_t i = 0; i < log.n.load(); ++i) {
                const auto& v = log.v[i];
                if (!gapAt && v.from == StreamState::playing && v.to == StreamState::gap) gapAt = v.us;
                if (gapAt && !backAt && v.to == StreamState::playing) backAt = v.us;
            }
            U nz = 0;
            for (U f = sec(12); f < sec(14); ++f) nz += s->p[0].dev->left[f] != 0.f;
            std::printf("INFO %s: stream out %.1f ms, output ended %s at %.4f s, deadline locks %llu, state at 14 s %s, handed 12..14 s %llu\n",
                        name.c_str(), double(backAt - gapAt) / 1e3, outputEndName(why), endS, (unsigned long long)locks,
                        streamStateName(at14), (unsigned long long)(handed14 - handed12));
            expect(gapAt && backAt && backAt - gapAt < 100000 && at14 == StreamState::playing,
                   name + ": the participant's stream plays again within 100 ms by itself");
            expect(why == OutputEnd::noReadySources && ends == 1 && locks == 0 && endS > 11 && endS < 11.05,
                   name + ": the output ended once, for noReadySources, and not for a deadline");
            expect(handed14 == handed12 && nz == 0, name + ": the output stays silent although the stream plays (no automatic reopen)");
            const auto a = analyse(*s, 0, {1}, sec(14.5), sec(19.5));
            print((name + "-back").c_str(), 0, {1}, a);
            expect(clean(a.src[0]) && s->p[0].own.applied, name + ": heard again after the explicit Recover");
            const auto b = analyse(*s, 1, {0}, sec(12), sec(19.5));
            print((name + "-other").c_str(), 1, {0}, b);
            // A receive gap touches nothing at the other listener. (A stalled
            // device also stops its own sound card clock: not judged here.)
            if (!stall) expect(clean(b.src[0]) && endsB == 0, name + ": the other direction is not affected by a receive gap");
        };

    // BL-001 leadSlack: the same interruption with the option off and on.
    // `hold`: the network keeps the datagrams for `ms`, then delivers them all.
    // `stall`: the sender's device stops for `ms`, then catches up (the blocks
    // it finishes late are sent as zeros, as before).
    struct SlackCase { unsigned block, lead; int aooMs; double ms; bool stall, slack; std::vector<std::vector<unsigned>> sizes; };
    struct SlackResult { U ends{}, notReady{}, missing{}, late{}, ticks{}, expired{}, maxUs{}; OutputEnd why{}; Analysis before, after, all; };
    const auto slackRun = [](const char* what, const SlackCase& c) {
        auto s = build(2);
        s->block = c.block;
        s->lead = c.lead;
        s->aooMs = c.aooMs;
        s->seconds = 16;
        s->slack = c.slack;
        s->sizes = c.sizes.empty() ? std::vector<std::vector<unsigned>>{{c.block}, {c.block}} : c.sizes;
        if (c.ms > 0 && !c.stall) {
            s->p[0].fault = std::make_unique<FaultPlan>();
            s->p[0].fault->rules.push_back({0, 11.0, 11.0 + c.ms / 1000, 2, 0});
        }
        make(*s, 1);
        if (c.ms > 0 && c.stall) s->p[1].dev->stalls.push_back({11.0, c.ms});
        mesh(*s, 2);
        run(*s, {0, 1});
        const auto& e = *s->p[0].eng;
        SlackResult r{};
        r.why = e.session().lastOutputEnd();
        r.ends = e.session().outputEndCount(OutputEnd::noReadySources);
        r.notReady = e.stats().notReady;
        r.missing = e.stats().framesMissing;
        r.late = e.stats().rxLate;
        r.ticks = e.stats().rxSlackTicks;
        r.expired = e.stats().rxSlackExpired;
        r.maxUs = e.stats().rxSlackMaxUs;
        r.before = analyse(*s, 0, {1}, sec(9), sec(10.9));
        r.after = analyse(*s, 0, {1}, sec(11.2), sec(15.5));
        r.all = analyse(*s, 0, {1}, sec(9), sec(15.5));
        std::printf("INFO %s block=%u lead=%u %s_ms=%.0f slack=%d: ends=%llu missing=%llu late=%llu slack_ticks=%llu expired=%llu max_wait_us=%llu\n", what, c.block,
                    c.lead, c.stall ? "stall" : "hold", c.ms, int(c.slack), (unsigned long long)r.ends, (unsigned long long)r.missing, (unsigned long long)r.late,
                    (unsigned long long)r.ticks, (unsigned long long)r.expired, (unsigned long long)r.maxUs);
        print(what, 0, {1}, r.all);
        return r;
    };
    // The AOO receive queue alone (AooPatch.cmake, BL-001), no option: 4 blocks
    // are queued at 128 frames and 5 ms, so datagrams 8 ms late cost nothing.
    // Before the patch AOO underran with 2 received blocks still waiting: the
    // output ended for good (841 of 1218 blocks silent).
    tests["pair-hold"] = [slackRun] {
        const auto r = slackRun("pair-hold", {128, 3, 5, 8, false, false, {}});
        expect(r.ends == 0 && r.why == OutputEnd::none && r.ticks == 0, "pair-hold: datagrams 8 ms late do not end the output");
        expect(clean(r.all.src[0]) && std::labs(r.after.src[0].lag - r.before.src[0].lag) <= 2, "pair-hold: every received block is heard, delay unchanged");
    };
    // BL-001: the occupancy guard at 128 frames without any fault or jitter.
    // With this start phase listener 1's queue settles more than one block
    // above the reference (2 blocks), so the guard drains it. Mode 1 (before APR-003)
    // goes on draining past the reference until AOO underruns: the output ends
    // though nothing was late (known defect, kept as evidence for the choice
    // of a default). Mode 3 drains the measured excess and stops.
    tests["guard-dose"] = [] {
        // Mode 3 without leadSlack (which would hide a dry queue), then the defaults.
        // BL-031 drops that start's excess before it is heard: kept here (first
        // three), so that the guard has something to drain. Last: the defaults.
        struct { int mode, slack; bool kept; } const runs[]{{1, 0, true}, {3, 0, true}, {3, -1, true}, {3, -1, false}};
        long started = 0, drained = 0;
        for (const auto& [mode, slack, kept] : runs) {
            auto s = build(2);
            s->dropExcess = !kept;
            s->slack = slack;
            s->block = 128;
            s->lead = 3;
            s->aooMs = 5;
            s->seconds = 130;
            s->legacy = mode == 1;  // before APR-003; leadSlack now hides the dry queue
            s->occ = mode;
            s->openGapUs = 2000;
            s->sizes = {{128}, {128}};
            make(*s, 1);
            mesh(*s, 2);
            run(*s, {0, 1});
            const auto& e = *s->p[1].eng;
            const auto a = analyse(*s, 1, {0}, sec(9), sec(10));
            const auto b = analyse(*s, 1, {0}, sec(120), sec(128));
            const long fell = a.src[0].lag - b.src[0].lag;
            const U ends = e.session().outputEndCount(OutputEnd::noReadySources), gaps = e.peerStats(0).gaps, acts = e.peerStats(0).guardActs;
            const U dry = e.stats().rxSlackTicks;
            std::printf("INFO guard-dose mode=%d slack=%d excess %s, ticks waited %llu: lag %ld at 9 s, %ld at 120 s, failed %llu, guard acts %llu, gaps %llu, output ends %llu\n", mode, slack, kept ? "kept" : "dropped", (unsigned long long)dry,
                        a.src[0].lag, b.src[0].lag, (unsigned long long)b.src[0].failed, (unsigned long long)acts, (unsigned long long)gaps,
                        (unsigned long long)ends);
            if (mode == 1) expect(acts >= 1 && gaps >= 1 && ends == 1, "guard-dose: mode 1 drains the queue dry without any fault (known defect)");
            else if (kept) {
                expect(acts == 1 && gaps == 0 && ends == 0 && dry == 0 && clean(b.src[0]) && fell > 0 && fell <= 384,
                       "guard-dose: mode 3 removes the excess once and the stream plays on (delay down by at most 3 blocks)");
                started = a.src[0].lag;
                drained = b.src[0].lag;
            } else {
                expect(acts == 0 && gaps == 0 && ends == 0 && dry == 0 && clean(a.src[0]) && clean(b.src[0]) && a.src[0].lag <= started - 128 + 8 && a.src[0].lag <= drained + 128 + 8 && std::labs(fell) <= 8,
                       "guard-dose: with the defaults it starts within a block of where the guard would end, and stays there");
            }
        }
    };
    // APR-003: a device stall of 35 ms at listener 0 (128 frames, re-anchored)
    // leaves ~2 blocks more at once. The dose must be the whole step, not the one block
    // seen when the filtered mean crosses the threshold, and must not drain
    // past the reference. The stall locks the only sender's output (S7), so
    // the user recovers at 31 s.
    tests["guard-step"] = [] {
        auto s = build(2);
        s->block = 128;
        s->lead = 3;
        s->aooMs = 5;
        s->seconds = 230;
        s->sizes = {{128}, {128}};
        make(*s, 1);
        s->p[0].dev->stallMode = 2;  // the frame axis goes on: delays stay comparable
        s->p[0].dev->stalls.push_back({30.0, 35});
        mesh(*s, 2);
        bool rec = false;
        U gaps31 = 0, slack31 = 0;
        s->event = [&](double t, Sim& m) {
            if (rec || t < 31) return;
            rec = true;
            gaps31 = m.p[0].eng->peerStats(0).gaps;
            slack31 = m.p[0].eng->stats().rxSlackTicks;
            m.p[0].own.recover();
        };
        run(*s, {0, 1});
        const auto& e = *s->p[0].eng;
        const auto a = analyse(*s, 0, {1}, sec(20), sec(29)), b = analyse(*s, 0, {1}, sec(32), sec(34)), c = analyse(*s, 0, {1}, sec(215), sec(228));
        const U gaps = e.peerStats(0).gaps - gaps31;
        std::printf("INFO guard-step: lag %ld before, %ld after the stall, %ld at 215 s, guard acts %llu, gaps after Recover %llu, output ends %llu\n",
                    a.src[0].lag, b.src[0].lag, c.src[0].lag, (unsigned long long)e.peerStats(0).guardActs.load(), (unsigned long long)gaps,
                    (unsigned long long)e.session().outputEndCount(OutputEnd::noReadySources));
        expect(clean(a.src[0]) && clean(b.src[0]) && b.src[0].lag > a.src[0].lag + 3 * 64, "guard-step: the stall leaves more than one and a half blocks of delay");
        expect(clean(c.src[0]) && c.src[0].lag <= a.src[0].lag + 128 && c.src[0].lag >= a.src[0].lag - 128, "guard-step: 180 s later the delay is within a block of the one before");
        expect(gaps == 0 && e.peerStats(0).guardActs == 1 && e.stats().rxSlackTicks == slack31, "guard-step: one dose for the whole step, no interruption and the queue never dry");
    };
    // BL-012 B3 (docs/START_TRIM.md): at 256 frames the stream p1 -> p0 starts
    // with one whole block more in its AOO queue than the buffer asks for (an
    // RX tick one sample short while the resampling ratio settles). With
    // trimStart the block is dropped while the output is still locked.
    struct TrimRun { std::unique_ptr<Sim> s; Analysis a, b; U trims0{}, trims1{}, gaps{}, ends{}; std::size_t out0{}, out1{}; };
    const auto trimRun = [](bool on, U gapUs, double recoverAt, double holdMs) {
        TrimRun r;
        r.s = build(2);
        auto& s = *r.s;
        s.seconds = 14;
        s.openGapUs = gapUs;
        s.trim = on;
        s.sizes = {{256}, {256}};
        s.p[0].recoverAt = s.p[1].recoverAt = recoverAt;
        if (holdMs > 0) {
            s.p[0].fault = std::make_unique<FaultPlan>();
            s.p[0].fault->rules.push_back({0, 11.0, 11.0 + holdMs / 1000, 2, 0});
        }
        make(s, 1);
        mesh(s, 2);
        U g0 = 0, g1 = 0;
        s.event = [&](double t, Sim& m) {
            if (t < recoverAt) { g0 = m.p[0].eng->peerStats(0).gaps; g1 = m.p[1].eng->peerStats(0).gaps; }
        };
        run(s, {0, 1});
        const auto &e0 = *s.p[0].eng, &e1 = *s.p[1].eng;
        r.trims0 = e0.peerStats(0).startTrims;
        r.trims1 = e1.peerStats(0).startTrims;
        r.gaps = e0.peerStats(0).gaps - g0 + e1.peerStats(0).gaps - g1;
        r.ends = e0.session().outputEndCount(OutputEnd::noReadySources) + e1.session().outputEndCount(OutputEnd::noReadySources);
        const U from = sec(recoverAt + 0.5);
        r.a = analyse(s, 0, {1}, from, sec(13.5));
        r.b = analyse(s, 1, {0}, from, sec(13.5));
        const auto hash = [](const ManualDevice& d) {
            std::size_t h = 0;
            for (float v : d.left) h = h * 1000003u ^ std::hash<float>{}(v);
            for (float v : d.right) h = h * 1000003u ^ std::hash<float>{}(v);
            return h;
        };
        r.out0 = hash(*s.p[0].dev);
        r.out1 = hash(*s.p[1].dev);
        return r;
    };
    tests["trim-start"] = [trimRun] {
        {   // This start phase leaves no surplus in either direction: nothing may change.
            const auto off = trimRun(false, 667, 8, 0), on = trimRun(true, 667, 8, 0);
            expect(on.trims0 == 0 && on.trims1 == 0 && on.out0 == off.out0 && on.out1 == off.out1 && clean(on.a.src[0]) && clean(on.b.src[0]),
                   "trim-start 667 us: no surplus: nothing removed, both outputs bit-identical");
        }
        for (const U gap : {U(2000), U(4000)}) {
            const auto off = trimRun(false, gap, 8, 0), on = trimRun(true, gap, 8, 0), held = trimRun(true, gap, 8, 8);
            const long fell = off.a.src[0].lag - on.a.src[0].lag;
            std::printf("INFO trim-start open_gap_us=%llu: lag p1->p0 %ld -> %ld, p0->p1 %ld -> %ld, trims %llu/%llu\n", (unsigned long long)gap,
                        off.a.src[0].lag, on.a.src[0].lag, off.b.src[0].lag, on.b.src[0].lag, (unsigned long long)on.trims0, (unsigned long long)on.trims1);
            const std::string n = "trim-start " + std::to_string(gap) + " us: ";
            expect(off.trims0 == 0 && off.trims1 == 0 && clean(off.a.src[0]) && clean(off.b.src[0]), n + "off: nothing is removed");
            expect(on.trims0 == 1 && std::labs(fell - 256) <= 2, n + "on: one block is removed once, the delay falls by one block");
            expect(clean(on.a.src[0]) && clean(on.b.src[0]) && on.gaps == 0 && on.ends == 0, n + "on: every block is heard, no interruption");
            expect(on.trims1 == 0 && on.out1 == off.out1, n + "the direction without a surplus is bit-identical");
            expect(clean(held.a.src[0]) && held.gaps == 0 && held.ends == 0, n + "on: datagrams 8 ms late still cost nothing");
        }
    };
    // A long locked wait: at -100 ppm the arrival phase drifts across the RX
    // tick and the queue read there rises by a block without any surplus
    // (found in review: removed at 106 s, and a 14 ms late arrival that is
    // harmless otherwise then ended the output).
    tests["trim-late"] = [] {
        for (const bool on : {false, true}) {
            auto s = build(2);
            s->block = 128;
            s->lead = 3;
            s->aooMs = 5;
            s->seconds = 160;
            s->noRef = true;
            s->trim = on;
            s->sizes = {{128}, {128}};
            s->p[0].recoverAt = 120;
            s->p[0].fault = std::make_unique<FaultPlan>();
            s->p[0].fault->rules.push_back({0, 150.0, 150.014, 2, 0});
            make(*s, 1);
            s->p[1].dev->ppm = -100;
            mesh(*s, 2);
            U early = 0;
            s->event = [&](double t, Sim& m) { if (t < 6) early = m.p[0].eng->peerStats(0).startTrims; };
            run(*s, {0, 1});
            const auto& e = *s->p[0].eng;
            const U trims = e.peerStats(0).startTrims, ends = e.session().outputEndCount(OutputEnd::noReadySources);
            std::printf("INFO trim-late trim=%d: removed %llu before 6 s, %llu in all, output ends %llu\n", int(on), (unsigned long long)early,
                        (unsigned long long)trims, (unsigned long long)ends);
            expect(trims == early && ends == 0 && s->p[0].own.applied, "trim-late: nothing removed after the start, a 14 ms late arrival costs nothing");
        }
    };
    // B3b: a stream that returned after an outage was one sample short again
    // while the resampling ratio settled: at its first tick (the surplus block
    // is back) and, at 128 frames with equal clocks, several more times (each a
    // gap of a few blocks). Three participants, so listener 0's output stays
    // open; slot 1 (p2) is faulted.
    struct Resync { std::unique_ptr<Sim> s; Analysis a, b; U gaps{}; bool open{}; };
    const auto resyncRun = [](unsigned block, unsigned lead, int aooMs, bool on, std::vector<Rule> rules, double ppm, double at, double back, U openGap = 667, bool refill = false) {
        Resync r;
        r.s = build(3);
        auto& s = *r.s;
        s.block = block;
        s.lead = lead;
        s.aooMs = aooMs;
        s.seconds = back + 3;
        s.openGapUs = openGap;
        s.trim = on;
        s.refill = refill;
        s.sizes = {{block}, {block}, {block}};
        s.p[0].fault = std::make_unique<FaultPlan>();
        s.p[0].fault->rules = std::move(rules);
        make(s, 2);
        s.p[2].dev->ppm = ppm;
        mesh(s, 3);
        U g0 = 0;
        s.event = [&](double t, Sim& m) { if (t < at - 1) g0 = m.p[0].eng->peerStats(1).gaps; };
        run(s, {0, 1, 2});
        const auto& e = *s.p[0].eng;
        r.gaps = e.peerStats(1).gaps - g0;
        r.open = e.session().outputEndCount(OutputEnd::noReadySources) == 0;
        r.a = analyse(s, 0, {1, 2}, sec(at - 1), sec(at - 0.05));
        r.b = analyse(s, 0, {1, 2}, sec(back + 0.3), sec(back + 2.5));
        return r;
    };
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}}) {
        tests["trim-resync-" + std::to_string(block)] = [resyncRun, block = block, lead = lead, aoo = aoo] {
            unsigned later = 0, more = 0;
            for (const U phase : {U(667), U(2000)})
                for (const double ms : {30.0, 300.0}) {
                    const double back = 11.0 + ms / 1000;
                    const std::vector<Rule> gap{{1, 11.0, back, 1, 0}};
                    auto late = gap;  // and datagrams 1.5 blocks late once the stream is back
                    late.push_back({1, back + 1.5, back + 1.5 + 1.5 * block / 48000.0, 2, 0});
                    const auto off = resyncRun(block, lead, aoo, false, gap, 0, 11, back, phase);
                    const auto on = resyncRun(block, lead, aoo, true, late, 0, 11, back, phase);
                    const std::string n = "trim-resync " + std::to_string(block) + " phase " + std::to_string(phase) + " us, " + std::to_string(int(ms)) + " ms: ";
                    std::printf("INFO %slag off %ld -> %ld, on %ld -> %ld, interruptions off %llu, on %llu\n", n.c_str(), off.a.src[1].lag, off.b.src[1].lag,
                                on.a.src[1].lag, on.b.src[1].lag, (unsigned long long)off.gaps, (unsigned long long)on.gaps);
                    later += off.b.src[1].lag - on.b.src[1].lag >= long(block) - 2;
                    more += off.gaps > 1;
                    expect(on.a.src[1].lag >= 0 && std::labs(on.b.src[1].lag - on.a.src[1].lag) <= 2, n + "the delay after the outage is the one before it");
                    expect(on.gaps == 1 && on.open, n + "one interruption, the outage itself");
                    expect(clean(on.b.src[0]) && clean(on.b.src[1]), n + "every block after the return is heard, datagrams 1.5 blocks late cost nothing");
                }
            // Kept as evidence that the runs meet the defect.
            expect(later > 0 && (block != 128 || more > 0), "trim-resync: without the option the surplus is back (128: and the stream drops out again)");
        };
    }
    // Clock differences and outages at several arrival phases (128 frames,
    // 100 ppm: the phase drifts by one block in 26.7 s).
    tests["trim-resync-phase"] = [resyncRun] {
        for (int i = 0; i < 8; ++i) {
            const double at = 20 + i * 3.4;
            const std::vector<Rule> gap{{1, at, at + 0.1, 1, 0}, {1, at + 1.5, at + 1.504, 2, 0}};
            const auto off = resyncRun(128, 3, 5, false, gap, i % 2 ? 100 : -100, at, at + 0.1);
            const auto on = resyncRun(128, 3, 5, true, gap, i % 2 ? 100 : -100, at, at + 0.1);
            std::printf("INFO trim-resync-phase at %.1f s: lag off %ld -> %ld, on %ld -> %ld, interruptions %llu/%llu\n", at, off.a.src[1].lag, off.b.src[1].lag,
                        on.a.src[1].lag, on.b.src[1].lag, (unsigned long long)off.gaps, (unsigned long long)on.gaps);
            expect(on.a.src[1].lag >= 0 && on.b.src[1].lag >= 0 && on.b.src[1].lag <= off.b.src[1].lag + 2, "trim-resync-phase: never later than without the option");
            expect(on.gaps == 1 && on.open && on.b.src[1].failed == 0, "trim-resync-phase: one interruption, datagrams 4 ms late after the return cost nothing");
        }
    };
    // Late bursts that keep coming (found in review): a stream that returned
    // without the surplus block dropped out at every one of them (14 and 20
    // interruptions; without the option the block came back and absorbed them).
    tests["trim-resync-burst"] = [resyncRun] {
        struct { unsigned block, lead; int aoo; double ms, every, from; bool outage; } const cases[]{
            {256, 2, 10, 18, 0.7, 11.5, false}, {128, 3, 5, 14, 2.0, 13.5, true}, {256, 2, 10, 18, 2.5, 13.5, true}, {128, 3, 5, 14, 0.7, 13.5, true}};
        for (const auto& c : cases) {
            std::vector<Rule> rules;
            if (c.outage) rules.push_back({1, 11.0, 11.1, 1, 0});
            for (double t = c.from; t < 48; t += c.every) rules.push_back({1, t, t + c.ms / 1000, 2, 0});
            const auto off = resyncRun(c.block, c.lead, c.aoo, false, rules, 0, 11, 45, 2000), on = resyncRun(c.block, c.lead, c.aoo, true, rules, 0, 11, 45, 2000);
            std::printf("INFO trim-resync-burst %u: %g ms late every %g s: interruptions off %llu, on %llu, lag off %ld, on %ld\n", c.block, c.ms, c.every,
                        (unsigned long long)off.gaps, (unsigned long long)on.gaps, off.b.src[1].lag, on.b.src[1].lag);
            expect(on.gaps <= off.gaps + 2 && on.open && clean(on.b.src[1]), "trim-resync-burst: at most two more interruptions than without the option, then steady");
        }
    };
    // Jittery arrivals (some datagrams 7 ms late all the time), three outages.
    // From the second on (within 30 s) the stream keeps the surplus block.
    tests["trim-resync-repeat"] = [resyncRun] {
        std::vector<Rule> rules{{1, 11.0, 11.1, 1, 0}, {1, 13.0, 13.1, 1, 0}, {1, 15.0, 15.1, 1, 0}};
        for (double t = 1; t < 18; t += 0.037) rules.push_back({1, t, t + 0.007, 2, 0});
        const auto off = resyncRun(256, 2, 10, false, rules, 0, 11, 15.1), on = resyncRun(256, 2, 10, true, rules, 0, 11, 15.1);
        std::printf("INFO trim-resync-repeat: lag off %ld -> %ld, on %ld -> %ld, interruptions %llu/%llu\n", off.a.src[1].lag, off.b.src[1].lag,
                    on.a.src[1].lag, on.b.src[1].lag, (unsigned long long)off.gaps, (unsigned long long)on.gaps);
        expect(on.gaps == 3 && on.open && clean(on.b.src[1]), "trim-resync-repeat: interrupted by the three outages only, heard afterwards");
        expect(on.b.src[1].lag <= on.a.src[1].lag + 258 && on.b.src[1].lag <= off.b.src[1].lag + 2, "trim-resync-repeat: at most one block later, never later than without the option");
    };
    // BL-027 (docs/START_TRIM.md 6): two devices that start together. Until
    // the clock fits become valid (2 s) both sides run at the nominal rate and
    // each tick uses exactly one queued block; then the resampling ratio falls
    // just under 1 and AOO reports an underrun with three blocks queued. If the
    // user has pressed Recover before that, the output of a pair ends (S7).
    tests["refill-start"] = [] {
        struct Run { U gaps[2]{}, ends{}, refills{}; Analysis a, b; };
        const auto go = [](unsigned block, unsigned lead, int aoo, double ppm, U gap, bool refill) {
            Run r;
            auto s = build(2);
            s->block = block;
            s->lead = lead;
            s->aooMs = aoo;
            s->sizes = {{block}, {block}};
            s->seconds = 6;
            s->openGapUs = gap;
            s->refill = refill;
            s->p[0].recoverAt = s->p[1].recoverAt = 1.0;
            make(*s, 1);
            s->p[1].dev->ppm = ppm;
            mesh(*s, 2);
            U g[2]{};
            s->event = [&](double t, Sim& m) { if (t < 1) for (std::size_t i = 0; i < 2; ++i) g[i] = m.p[i].eng->peerStats(0).gaps; };
            run(*s, {0, 1});
            for (std::size_t i = 0; i < 2; ++i) {
                r.gaps[i] = s->p[i].eng->peerStats(0).gaps - g[i];
                r.ends += s->p[i].eng->session().outputEndCount(OutputEnd::noReadySources);
                r.refills += s->p[i].eng->peerStats(0).refills;
            }
            r.a = analyse(*s, 0, {1}, sec(1.4), sec(5.5));
            r.b = analyse(*s, 1, {0}, sec(1.4), sec(5.5));
            return r;
        };
        unsigned met = 0;
        for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}})
            for (const double ppm : {-30.0, -1.0, 30.0})
                for (const U gap : {U(667), U(2000), U(3300)}) {
                    const auto off = go(block, lead, aoo, ppm, gap, false), on = go(block, lead, aoo, ppm, gap, true);
                    const std::string n = "refill-start " + std::to_string(block) + " ppm " + std::to_string(int(ppm)) + " phase " + std::to_string(gap) + " us: ";
                    std::printf("INFO %sinterruptions off %llu/%llu on %llu/%llu, output ends %llu/%llu, lag off %ld/%ld on %ld/%ld\n", n.c_str(),
                                (unsigned long long)off.gaps[0], (unsigned long long)off.gaps[1], (unsigned long long)on.gaps[0], (unsigned long long)on.gaps[1],
                                (unsigned long long)off.ends, (unsigned long long)on.ends, off.a.src[0].lag, off.b.src[0].lag, on.a.src[0].lag, on.b.src[0].lag);
                    met += off.ends > 0;
                    expect(on.gaps[0] + on.gaps[1] == 0 && on.ends == 0 && clean(on.a.src[0]) && clean(on.b.src[0]), n + "on: every block is heard through the first valid clock fit");
                    if (off.ends) expect(on.refills > 0 && off.refills == 0, n + "on: it was the refill that kept the stream playing");
                    if (!off.ends) expect(std::labs(on.a.src[0].lag - off.a.src[0].lag) <= 2 && std::labs(on.b.src[0].lag - off.b.src[0].lag) <= 2, n + "on: the delay is the same as off");
                }
        expect(met > 0, "refill-start: without the option an output ends in at least one of the runs");
    };
    // The same false underrun after an outage (128 frames, nearly equal
    // clocks: up to 13 more interruptions), alone and with recurring late bursts.
    tests["refill-outage"] = [resyncRun] {
        unsigned more = 0;
        for (const double ppm : {0.0, 1.0})
            for (const U phase : {U(667), U(1300), U(2000), U(3300)}) {
                const std::vector<Rule> gap{{1, 11.0, 11.1, 1, 0}};
                const auto off = resyncRun(128, 3, 5, false, gap, ppm, 11, 13, phase), on = resyncRun(128, 3, 5, false, gap, ppm, 11, 13, phase, true);
                const std::string n = "refill-outage ppm " + std::to_string(int(ppm)) + " phase " + std::to_string(phase) + " us: ";
                std::printf("INFO %sinterruptions off %llu on %llu, lag off %ld on %ld\n", n.c_str(), (unsigned long long)off.gaps, (unsigned long long)on.gaps,
                            off.b.src[1].lag, on.b.src[1].lag);
                more += off.gaps > 1;
                expect(on.gaps == 1 && on.open && clean(on.b.src[0]) && clean(on.b.src[1]), n + "on: one interruption, the outage itself");
                expect(on.a.src[1].lag == off.a.src[1].lag && on.b.src[1].lag <= off.b.src[1].lag + 2, n + "on: never later than off");
            }
        expect(more > 0, "refill-outage: without the option the stream drops out again in at least one of the runs");
        for (const auto& [block, lead, aoo, ms, every] : {std::tuple<unsigned, unsigned, int, double, double>{256, 2, 10, 18, 0.7}, {128, 3, 5, 14, 2.0}}) {
            std::vector<Rule> rules;
            for (double t = 11.5; t < 28; t += every) rules.push_back({1, t, t + ms / 1000, 2, 0});
            const auto off = resyncRun(block, lead, aoo, false, rules, 0, 11, 25, 2000), on = resyncRun(block, lead, aoo, false, rules, 0, 11, 25, 2000, true);
            const std::string n = "refill-outage " + std::to_string(block) + " late bursts: ";
            std::printf("INFO %sinterruptions off %llu on %llu, lag off %ld on %ld\n", n.c_str(), (unsigned long long)off.gaps, (unsigned long long)on.gaps,
                        off.b.src[1].lag, on.b.src[1].lag);
            expect(on.gaps <= off.gaps && on.open && on.b.src[1].lag <= off.b.src[1].lag + 2, n + "on: neither more interruptions nor more delay than off");
        }
    };
    // What the option costs, in runs where it acts (found in review). The false
    // underrun at 2 s changes the queue as well, by one block in either
    // direction, so without it the delay is up to one block below off (and a
    // late arrival that off just absorbs interrupts once) or above it, constant.
    tests["refill-late"] = [] {
        struct Run { U gaps{}, refills{}, ends{}; Analysis a, b; };
        const auto go = [](unsigned n, unsigned block, unsigned lead, int aoo, U phase, std::vector<double> ppm, double ms, bool refill) {
            Run r;
            auto s = build(n);
            s->block = block;
            s->lead = lead;
            s->aooMs = aoo;
            s->sizes.assign(n, {block});
            s->seconds = 14;
            s->openGapUs = phase;
            s->refill = refill;
            const std::size_t me = n - 2, slot = n - 2;  // the last but one listens to the last
            s->p[me].fault = std::make_unique<FaultPlan>();
            if (ms > 0) s->p[me].fault->rules.push_back({unsigned(slot), 9.0, 9.0 + ms / 1000, 2, 0});
            make(*s, n - 1);
            for (std::size_t i = 0; i < n; ++i) s->p[i].dev->ppm = ppm[i];
            mesh(*s, n);
            U g0 = 0;
            s->event = [&](double t, Sim& m) { if (t < 8) g0 = m.p[me].eng->peerStats(unsigned(slot)).gaps; };
            std::vector<std::size_t> all(n);
            for (std::size_t i = 0; i < n; ++i) all[i] = i;
            run(*s, all);
            const auto& e = *s->p[me].eng;
            r.gaps = e.peerStats(unsigned(slot)).gaps - g0;
            r.refills = e.peerStats(unsigned(slot)).refills;
            r.ends = e.session().outputEndCount(OutputEnd::noReadySources);
            std::vector<std::size_t> who{n - 1};  // the last first, then the others in the mix
            for (std::size_t i = 0; i < me; ++i) who.push_back(i);
            r.a = analyse(*s, me, who, sec(8.2), sec(8.95));
            r.b = analyse(*s, me, who, sec(9.5), sec(13.5));
            return r;
        };
        struct { unsigned n, block, lead; int aoo; U phase; std::vector<double> ppm; double ms; } const cases[]{
            {3, 128, 3, 5, 3300, {0, -10, 10}, 10}, {3, 128, 3, 5, 3300, {0, -10, 10}, 12},
            {3, 256, 2, 10, 4000, {0, -10, 10}, 16}, {3, 256, 2, 10, 4000, {0, -10, 10}, 24},
            {2, 128, 3, 5, 667, {0, 10}, 0}, {2, 128, 3, 5, 667, {0, 100}, 0}};
        U acted = 0;
        for (const auto& c : cases) {
            const auto off = go(c.n, c.block, c.lead, c.aoo, c.phase, c.ppm, c.ms, false), on = go(c.n, c.block, c.lead, c.aoo, c.phase, c.ppm, c.ms, true);
            const std::string n = "refill-late " + std::to_string(c.n) + " peers " + std::to_string(c.block) + ", " + std::to_string(int(c.ms)) + " ms late: ";
            std::printf("INFO %srefills %llu, interruptions off %llu on %llu, lag off %ld -> %ld, on %ld -> %ld\n", n.c_str(), (unsigned long long)on.refills,
                        (unsigned long long)off.gaps, (unsigned long long)on.gaps, off.a.src[0].lag, off.b.src[0].lag, on.a.src[0].lag, on.b.src[0].lag);
            acted += on.refills;
            const long d = on.a.src[0].lag - off.a.src[0].lag;
            expect(off.refills == 0 && on.a.src[0].lag >= 0 && std::labs(d) <= long(c.block) + 2, n + "the delay is at most one block from off");
            const bool shallow = c.ms == 10 || c.ms == 16 || c.ms == 0;  // within the margin of a stream at the AOO buffer
            expect(on.ends == 0 && clean(on.b.src[0]) && on.gaps <= off.gaps + (shallow ? 0 : 1), n + "at most one more interruption beyond the buffer's own margin, then steady");
        }
        expect(acted > 0, "refill-late: the option acts in these runs");
    };
    // APR-004: the default (on) with the other defaults (APR-003), 2 to 4
    // participants, clock differences, data that is late again and again and
    // an outage with its resync. Listener 0 hears the faults; the sum over
    // every direction of every participant.
    struct Mix { U gaps{}, falseGaps{}, refills{}, ends{}, failed{}, faulted{}; long lag{}, lagEnd{}; bool steady{true}; };
    const auto mixRun = [](unsigned n, unsigned block, unsigned lead, int aoo, U phase, double ppm, double lateMs, bool outage, int refill, U seed = 0, double loss = 0, int resend = Sim::unset) {
        Mix r;
        auto s = build(n);
        s->block = block;
        s->lead = lead;
        s->aooMs = aoo;
        s->sizes.assign(n, {block});
        s->seconds = 27;
        s->openGapUs = phase;
        s->resend = resend;
        s->refill = refill;
        const unsigned slot = n - 2;  // listener 0 hears participant n - 1 there
        auto f = std::make_unique<FaultPlan>();
        if (outage) f->rules.push_back({slot, 11.0, 11.1, 1, 0});
        if (loss > 0) f->rules.push_back({slot, 9.0, 20.0, 1, loss});
        if (seed) {  // irregular: up to lateMs late, 0.1 to 1 s apart
            std::minstd_rand rnd{unsigned(seed)};
            const auto u = [&] { return double(rnd() - 1) / double(std::minstd_rand::max()); };
            for (double t = 9; t < 22; t += 0.1 + 0.9 * u()) f->rules.push_back({slot, t, t + lateMs * u() / 1000, 2, 0});
        } else if (lateMs > 0) for (double t = 12.5; t < 22; t += 1.3) f->rules.push_back({slot, t, t + lateMs / 1000, 2, 0});
        s->p[0].fault = std::move(f);
        make(*s, n - 1);
        for (std::size_t i = 0; i < n; ++i) s->p[i].dev->ppm = i % 2 ? ppm : -ppm * double(i) / 2;
        mesh(*s, n);
        std::vector<std::vector<U>> g(n, std::vector<U>(n)), q = g;
        s->event = [&](double t, Sim& m) {
            if (t < 8.5) for (std::size_t i = 0; i < n; ++i) for (unsigned k = 0; k + 1 < n; ++k) {
                g[i][k] = m.p[i].eng->peerStats(k).gaps;
                q[i][k] = m.p[i].eng->peerStats(k).falseGaps;
            }
        };
        std::vector<std::size_t> all(n);
        for (std::size_t i = 0; i < n; ++i) all[i] = i;
        run(*s, all);
        for (std::size_t i = 0; i < n; ++i) {
            const auto& e = *s->p[i].eng;
            for (unsigned k = 0; k + 1 < n; ++k) {
                r.gaps += e.peerStats(k).gaps - g[i][k];
                r.falseGaps += e.peerStats(k).falseGaps - q[i][k];
                r.refills += e.peerStats(k).refills;
            }
            r.faulted = i == 0 ? e.peerStats(slot).gaps - g[0][slot] : r.faulted;
            r.ends += e.session().outputEndCount(OutputEnd::noReadySources);
            std::vector<std::size_t> who;
            for (std::size_t k = 0; k < n; ++k) if (k != i) who.push_back(k);
            const auto a = analyse(*s, i, who, sec(23), sec(26.5));
            for (const auto& x : a.src) { r.steady &= clean(x); r.failed += x.failed; }
            if (i == 0) r.lagEnd = a.src.back().lag;
            if (i == 0) r.lag = analyse(*s, i, who, sec(9), sec(10.9)).src.back().lag;
        }
        return r;
    };
    for (const unsigned n : {2u, 3u, 4u})
    for (const unsigned only : {256u, 128u})  // one block size per test: the sanitizer runs are slow
    tests["refill-mix-" + std::to_string(n) + "-" + std::to_string(only)] = [mixRun, n, only] {
        U falseOff = 0, falseOn = 0, gapsOff = 0, gapsOn = 0, refills = 0;
        for (const auto& [block, lead, aoo, late] : {std::tuple<unsigned, unsigned, int, double>{256, 2, 10, n == 2 ? 10.0 : 14.0}, {128, 3, 5, 9}})
                if (block == only)
                for (const double ppm : {0.0, 1.0, 80.0})
                    for (const U phase : {U(667), U(2000)}) {
                        const bool outage = n > 2;  // a pair's output ends at an outage (S7)
                        const auto off = mixRun(n, block, lead, aoo, phase, ppm, late, outage, 0), on = mixRun(n, block, lead, aoo, phase, ppm, late, outage, -1);
                        const std::string m = "refill-mix " + std::to_string(n) + " peers " + std::to_string(block) + " ppm " + std::to_string(int(ppm)) + " phase " + std::to_string(phase) + ": ";
                        std::printf("INFO %soff gaps %llu (false %llu, faulted stream %llu) ends %llu lag %ld -> %ld | on gaps %llu (false %llu, faulted %llu) ends %llu lag %ld -> %ld refills %llu\n", m.c_str(),
                                    (unsigned long long)off.gaps, (unsigned long long)off.falseGaps, (unsigned long long)off.faulted, (unsigned long long)off.ends, off.lag, off.lagEnd,
                                    (unsigned long long)on.gaps, (unsigned long long)on.falseGaps, (unsigned long long)on.faulted, (unsigned long long)on.ends, on.lag, on.lagEnd, (unsigned long long)on.refills);
                        falseOff += off.falseGaps; falseOn += on.falseGaps; gapsOff += off.gaps; gapsOn += on.gaps; refills += on.refills;
                        expect(on.falseGaps == 0, m + "on: no interruption with a block still queued");
                        expect(on.gaps <= off.gaps && on.ends <= off.ends, m + "on: no more interruptions than off");
                        if (outage) expect(on.gaps >= 1, m + "on: the outage itself is still an interruption");
                        expect(on.steady, m + "on: every block of every direction is heard afterwards");
                        expect(std::labs(on.lagEnd - off.lagEnd) <= long(block) + 2 || on.lagEnd < off.lagEnd, m + "on: at most one block later than off");
                    }
        std::printf("INFO refill-mix total: gaps %llu -> %llu, false %llu -> %llu, refills %llu\n", (unsigned long long)gapsOff, (unsigned long long)gapsOn,
                    (unsigned long long)falseOff, (unsigned long long)falseOn, (unsigned long long)refills);
        // A pair without an outage does not meet it above: irregular late data does.
        if (n == 2 && only == 128)
            for (U seed = 1; seed <= 8; ++seed) {
                const auto off = mixRun(2, 128, 3, 5, 667, 1, 16, false, 0, seed), on = mixRun(2, 128, 3, 5, 667, 1, 16, false, -1, seed);
                const std::string m = "refill-mix 2 peers 128 irregular " + std::to_string(seed) + ": ";
                std::printf("INFO %sgaps %llu -> %llu, false %llu -> %llu, output ends %llu -> %llu, refills %llu\n", m.c_str(), (unsigned long long)off.gaps, (unsigned long long)on.gaps,
                            (unsigned long long)off.falseGaps, (unsigned long long)on.falseGaps, (unsigned long long)off.ends, (unsigned long long)on.ends, (unsigned long long)on.refills);
                falseOff += off.falseGaps; refills += on.refills;
                expect(on.falseGaps == 0 && on.gaps <= off.gaps && on.ends <= off.ends, m + "on: no false interruption, no more of them than off");
            }
        // At 256 frames these runs refill but do not meet a false interruption.
        if (only == 128) expect(falseOff > 0 && refills > 0, "refill-mix: the runs meet the defect");
    };
    // Measurement, not in CTest (docs/START_TRIM.md 6.5): the delay and the
    // longest single late arrival a steady stream absorbs, off and on, for
    // listener n - 2 (its last slot), whose stream the start can change.
    for (const unsigned n : {2u, 3u, 4u})
        for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}})
            tests["refill-margin-" + std::to_string(n) + "-" + std::to_string(block)] = [n, block = block, lead = lead, aoo = aoo] {
                const auto one = [&](U phase, double ppm, double ms, int refill, long& lag, U& refills) {
                    auto s = build(n);
                    s->block = block; s->lead = lead; s->aooMs = aoo;
                    s->sizes.assign(n, {block});
                    s->seconds = 10; s->openGapUs = phase; s->refill = refill; s->noRef = ms > 0;
                    const std::size_t me = n - 2; const unsigned slot = n - 2;
                    s->p[me].fault = std::make_unique<FaultPlan>();
                    if (ms > 0) s->p[me].fault->rules.push_back({slot, 9.0, 9.0 + ms / 1000, 2, 0});
                    make(*s, n - 1);
                    for (std::size_t i = 0; i < n; ++i) s->p[i].dev->ppm = i % 2 ? ppm : -ppm;
                    mesh(*s, n);
                    U g0 = 0;
                    s->event = [&](double t, Sim& m) { if (t < 8.8) g0 = m.p[me].eng->peerStats(slot).gaps; };
                    std::vector<std::size_t> all(n);
                    for (std::size_t i = 0; i < n; ++i) all[i] = i;
                    run(*s, all);
                    if (ms == 0) { lag = analyse(*s, me, {n - 1}, sec(8.4), sec(9.4)).src[0].lag; refills = s->p[me].eng->peerStats(slot).refills; }
                    return s->p[me].eng->peerStats(slot).gaps == g0;
                };
                for (const double ppm : {0.0, 10.0})
                    for (const U phase : {U(667), U(2000), U(3300), U(4600)}) {
                        long lag[2]{}; int most[2]{}; U refills[2]{};
                        for (int r = 0; r < 2; ++r) {
                            one(phase, ppm, 0, r, lag[r], refills[r]);
                            int lo = 0, hi = 40;  // ms: lo absorbed, hi not
                            while (hi - lo > 1) { const int mid = (lo + hi) / 2; long l; U f; (one(phase, ppm, mid, r, l, f) ? lo : hi) = mid; }
                            most[r] = lo;
                        }
                        std::printf("INFO refill-margin n=%u block=%u ppm=%g phase=%llu refills=%llu lag %ld -> %ld late_ms %d -> %d\n", n, block, ppm,
                                    (unsigned long long)phase, (unsigned long long)refills[1], lag[0], lag[1], most[0], most[1]);
                    }
            };
    // A real lack of data stays one: the sender stops for longer than the
    // buffer and the lead (as its TX worker did in CI 51675864682). On or off,
    // the pair's output ends with less than a block queued, not a false gap.
    tests["refill-short"] = [mixRun] {
        for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}})
            for (const int refill : {0, -1}) {
                const auto r = mixRun(2, block, lead, aoo, 667, 0, 45, false, refill);
                std::printf("INFO refill-short %u refill=%d: faulted stream gaps %llu, false %llu, output ends %llu\n", block, refill ? 1 : 0,
                            (unsigned long long)r.faulted, (unsigned long long)r.falseGaps, (unsigned long long)r.ends);
                expect(r.faulted >= 1 && r.ends >= 1 && (refill == 0 || r.falseGaps == 0), "refill-short: a lack of data is reported as one and ends the output (S7)");
            }
    };
    // Packet loss with resend on (128 frames, 10 ms) and the rule before APR-005:
    // AOO waits for the lost block with others queued behind it. That is loss,
    // never a false underrun. With the default nothing is interrupted.
    tests["refill-loss"] = [mixRun] {
        for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{128, 3, 10}, {64, 4, 5}})
            for (const int refill : {0, -1}) {
                const auto r = mixRun(3, block, lead, aoo, 667, 10, 0, false, refill, 0, 0.03, -1), now = mixRun(3, block, lead, aoo, 667, 10, 0, false, refill, 0, 0.03);
                std::printf("INFO refill-loss %u refill=%d: gaps %llu, false %llu, refills %llu\n", block, refill ? 1 : 0, (unsigned long long)r.faulted,
                            (unsigned long long)r.falseGaps, (unsigned long long)r.refills);
                expect(r.faulted > 0 && (refill == 0 || r.falseGaps == 0) && r.steady, "refill-loss: a lost block interrupts and is not called a false underrun");
                expect(now.faulted == 0 && now.steady, "refill-loss: not with the default (APR-005)");
            }
    };
    // An output that is already open is never touched, whatever is queued.
    tests["trim-open"] = [trimRun] {
        const auto off = trimRun(false, 2000, 0.5, 0), on = trimRun(true, 2000, 0.5, 0);
        expect(on.trims0 == 0 && on.trims1 == 0 && on.out0 == off.out0 && on.out1 == off.out1 && clean(on.a.src[0]),
               "trim-open: Recover before the decision: nothing removed, both outputs bit-identical");
    };
    // Recover close to the moment of the removal (~1 s after the start): the
    // removed block is cross-faded into the next, so no step reaches the
    // FrameQueue even if the output opens on it. A 440 Hz tone is not periodic
    // in 256 frames: a plain cut would step by up to twice the amplitude.
    tests["trim-race"] = [] {
        unsigned removed = 0, kept = 0;
        const double w = 2 * 3.14159265358979323846 * 440 / 48000, amp = 0.05;
        // The tone's own slope, plus the fade-in over 64 frames.
        const double outBound = 1.3 * amp * (w + 1.0 / 64);
        // The decision moves by one RX tick (5.33 ms) per run, Recover is fixed:
        // before, between decision and removal, just after, and later.
        for (int i = 0; i < 16; ++i) {
            auto s = build(2);
            s->seconds = 3;
            s->trimWindow = 0.96 + i * 256 / 48000.0;
            s->openGapUs = 2000;
            s->trim = true;
            s->noRef = true;
            s->sizes = {{256}, {256}};
            s->p[0].recoverAt = 1.05;
            s->p[1].recoverAt = 0.5;  // the sender's tone starts well before
            make(*s, 1);
            for (auto& q : s->p) q.dev->gen = [=](U f) { return float(amp * std::sin(w * double(f))); };
            mesh(*s, 2);
            bool opened = false;
            U atOpen = 0;  // blocks removed when the output opened
            s->p[0].dev->after = [&, eng = s->p[0].eng.get()] {
                if (!opened && eng->session().delivering()) { opened = true; atOpen = eng->peerStats(0).startTrims; }
            };
            run(*s, {0, 1});
            const auto& e = *s->p[0].eng;
            const U trims = e.peerStats(0).startTrims;
            expect(opened && trims == atOpen, "trim-race: nothing is removed once the output is open");
            (trims ? removed : kept) += 1;
            double out = 0;
            const auto& L = s->p[0].dev->left;
            for (std::size_t f = 1; f < L.size(); ++f) out = std::max(out, double(std::fabs(L[f] - L[f - 1])));
            std::printf("INFO trim-race window=%.4f trims=%llu largest output step %.5f (bound %.5f) ends=%llu\n", s->trimWindow,
                        (unsigned long long)trims, out, outBound, (unsigned long long)e.session().outputEndCount(OutputEnd::noReadySources));
            expect(trims <= 1 && out <= outBound && e.session().outputEndCount(OutputEnd::noReadySources) == 0, "trim-race: no step in the output and no interruption");
        }
        expect(removed && kept, "trim-race: the sweep covers both a Recover before and after the removal");
    };
    // BL-029 (docs/RESEND_BL029.md): lost and reordered datagrams on the way
    // from participant 1 to listener 0. resend 0: never wait; -1: the rule before APR-005;
    // -2: wait until the block must play (the default).
    struct Line { unsigned block, lead; int aoo; double rttMs, loss; U swapEvery{}, swapUs{}; double ppm{}; bool together{}; };
    struct Lossy { std::unique_ptr<Sim> s; U gaps{}, held{}, ends{}, lost{}, resent{}, givenUp{}, dropped{}, reordered{}; long lag0{}, lag1{}; bool clean{true}; };
    const auto lossRun = [](const Line& c, int resend, unsigned n = 2) {
        Lossy r;
        r.s = build(n);
        auto& s = *r.s;
        s.block = c.block; s.lead = c.lead; s.aooMs = c.aoo; s.resend = resend;
        s.sizes.assign(n, {c.block});
        if (c.together) {  // with the other options that work on the same queue
            s.perPeer = s.trim = true;
            s.sizes[1] = {c.block, c.block / 2, 3 * c.block / 2};
        }
        s.seconds = 21;
        s.p[0].rec.supplyHoldMs = 500;
        auto f = std::make_unique<FaultPlan>();
        f->delayUs = U(c.rttMs * 1000);
        f->lossByTime = true;
        f->swapEvery = c.swapEvery; f->swapUs = c.swapUs;
        if (c.loss > 0) f->rules.push_back({0, 11.0, 17.0, 1, c.loss});
        s.p[0].fault = std::move(f);
        make(s, n - 1);
        for (std::size_t i = 0; i < n; ++i) s.p[i].dev->ppm = i % 2 ? c.ppm : -c.ppm;
        mesh(s, n);
        U g = 0, l = 0, re = 0, gu = 0, ro = 0;
        s.event = [&](double t, Sim& m) {
            const auto& p = m.p[0].eng->peerStats(0);
            if (t < 10.9) { g = p.gaps; l = p.aooLost; re = p.aooResent; gu = p.givenUp; ro = p.aooReordered; }
        };
        std::vector<std::size_t> all(n);
        for (std::size_t i = 0; i < n; ++i) all[i] = i;
        run(s, all);
        auto& e = *s.p[0].eng;
        const auto& p = e.peerStats(0);
        r.gaps = p.gaps - g; r.lost = p.aooLost - l; r.resent = p.aooResent - re; r.givenUp = p.givenUp - gu; r.dropped = p.faultDropped; r.reordered = p.aooReordered - ro;
        r.held = e.session().supplyHeldFrames();
        r.ends = e.session().outputEndCount(OutputEnd::noReadySources);
        const auto who = others(n, 0);
        r.lag0 = analyse(s, 0, who, sec(9), sec(10.9)).src[0].lag;
        const auto a = analyse(s, 0, who, sec(18.5), sec(20.5));
        r.lag1 = a.src[0].lag;
        for (const auto& x : a.src) r.clean &= clean(x);
        return r;
    };
    const auto lossLine = [](const std::string& n, int resend, const Lossy& r) {
        std::printf("INFO %sresend %d: dropped %llu, resent %llu, lost %llu (given up %llu), interruptions %llu, held %.1f ms, ends %llu, lag %ld -> %ld, clean %d\n", n.c_str(), resend,
                    (unsigned long long)r.dropped, (unsigned long long)r.resent, (unsigned long long)r.lost, (unsigned long long)r.givenUp, (unsigned long long)r.gaps,
                    double(r.held) / 48, (unsigned long long)r.ends, r.lag0, r.lag1, int(r.clean));
    };
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {128, 3, 10}, {64, 4, 5}, {64, 4, 10}})
        tests["resend-loss-" + std::to_string(block) + "-" + std::to_string(aoo)] = [lossRun, lossLine, block = block, lead = lead, aoo = aoo] {
            for (const double rtt : {0.0, 20.0}) {
                const Line c{block, lead, aoo, rtt, 0.05};
                const std::string n = "resend-loss " + std::to_string(block) + ", " + std::to_string(aoo) + " ms, round trip " + std::to_string(int(rtt)) + " ms: ";
                const auto never = lossRun(c, 0), now = lossRun(c, -1), upTo = lossRun(c, -2);
                lossLine(n, 0, never); lossLine(n, -1, now); lossLine(n, -2, upTo);
                expect(upTo.dropped > 20 && upTo.gaps <= never.gaps && upTo.ends == 0 && upTo.held <= never.held, n + "-2: no more interruptions than without waiting");
                // Drawn by arrival time: the first transmissions lost are the same.
                expect(upTo.lost <= never.lost && (rtt == 0 || upTo.lost + upTo.resent >= never.lost), n + "-2: no block lost more than without waiting, and they are counted");
                if (rtt == 0 && aoo == 10 && block < 256) expect(upTo.lost * 2 < upTo.dropped, n + "-2: most blocks are resent in time");
                expect(upTo.clean && upTo.lag1 <= upTo.lag0 + 2 && std::labs(upTo.lag0 - never.lag0) <= 2, n + "-2: the delay is that of not waiting, and does not grow");
            }
        };
    tests["resend-order"] = [lossRun, lossLine] {
        for (const auto& [block, lead, aoo, late] : {std::tuple<unsigned, unsigned, int, U>{256, 2, 10, 6000}, {128, 3, 5, 3500}, {64, 4, 5, 3000}}) {
            const Line c{block, lead, aoo, 0, 0, 40, late};
            const std::string n = "resend-order " + std::to_string(block) + ", " + std::to_string(late) + " us late: ";
            const auto never = lossRun(c, 0), now = lossRun(c, -1), upTo = lossRun(c, -2);
            lossLine(n, 0, never); lossLine(n, -1, now); lossLine(n, -2, upTo);
            expect(never.lost > 20, n + "without waiting a reordered block is lost although it arrives");
            if (late > 5000) expect(upTo.lost < never.lost && upTo.gaps == 0 && upTo.ends == 0, n + "-2: later than the queue lasts: fewer lost, no interruption");
            else expect(upTo.lost == 0 && upTo.gaps == 0 && upTo.ends == 0 && upTo.clean, n + "-2: it is played");
        }
    };
    // Two blocks missing in a row: each is waited for until its own time. The
    // second may be as late as when it is the only one missing.
    tests["resend-two"] = [] {
        const auto lost = [](bool first, U lateUs) {
            auto s = build(2);
            s->block = 256; s->lead = 2; s->aooMs = 10; s->resend = -2;  // given up before AOO asks for a resend s->noRef = true;
            s->sizes.assign(2, {256});
            s->seconds = 12;
            s->p[0].rec.supplyHoldMs = 500;
            s->p[0].fault = std::make_unique<FaultPlan>();
            s->p[0].fault->cutAt = 11000300; s->p[0].fault->cutFirst = first; s->p[0].fault->swapUs = lateUs;
            make(*s, 1);
            mesh(*s, 2);
            U before = 0;
            s->event = [&](double t, Sim& m) { if (t < 10.9) before = m.p[0].eng->peerStats(0).aooLost; };
            run(*s, {0, 1});
            const auto& p = s->p[0].eng->peerStats(0);
            expect(p.gaps == 0, "resend-two: no interruption");
            return p.aooLost - before;
        };
        long one = 0, two = 0;  // the latest arrival (us) that still plays
        for (U late = 4500; late <= 7000; late += 250) {  // around the limit: the sanitizer runs are slow
            if (lost(false, late) == 0) one = long(late);
            if (lost(true, late) == 1) two = long(late);
        }
        std::printf("INFO resend-two: plays when at most %ld us late alone, %ld us behind a lost block\n", one, two);
        expect(one > 5334 && one < 7000 && two > 4500 && std::labs(one - two) <= 250, "resend-two: the second block is waited for as long as if it were the only one");
    };
    // With clock differences, uneven callbacks, slackPerPeer and trimStart.
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}, {64, 4, 10}})
        tests["resend-mix-" + std::to_string(block) + "-" + std::to_string(aoo)] = [lossRun, lossLine, block = block, lead = lead, aoo = aoo] {
            for (const double ppm : {-80.0, 80.0}) {
                const Line c{block, lead, aoo, 20, 0.05, 0, 0, ppm, true};
                const std::string n = "resend-mix " + std::to_string(block) + ", " + std::to_string(aoo) + " ms, " + std::to_string(int(ppm)) + " ppm: ";
                const auto never = lossRun(c, 0, 3), upTo = lossRun(c, -2, 3);
                lossLine(n, 0, never); lossLine(n, -2, upTo);
                expect(upTo.gaps <= never.gaps && upTo.lost <= never.lost && upTo.ends == 0 && upTo.clean, n + "-2: no worse than without waiting, every participant heard afterwards");
                expect(std::labs(upTo.lag1 - never.lag1) <= long(block) + 2, n + "-2: the delay is within a block of not waiting");
            }
        };
    tests["resend-same"] = [lossRun] {  // nothing lost: nothing changes
        for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}}) {
            const Line c{block, lead, aoo, 0, 0};
            const auto a = lossRun(c, -1), b = lossRun(c, -2);
            expect(hashOut(*a.s) == hashOut(*b.s) && b.givenUp == 0, "resend-same " + std::to_string(block) + ": without loss both outputs are bit-identical");
        }
    };
    tests["resend-three"] = [lossRun, lossLine] {  // the others do not notice
        for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{128, 3, 5}, {64, 4, 5}}) {
            const auto r = lossRun({block, lead, aoo, 20, 0.05}, -2, 3);
            const std::string n = "resend-three " + std::to_string(block) + ": ";
            lossLine(n, -2, r);
            const auto a = analyse(*r.s, 0, {1, 2}, sec(11), sec(20.5));
            std::printf("INFO %sother participant: checked %llu, failed %llu, lost %llu, gaps %llu\n", n.c_str(), (unsigned long long)a.src[1].checked, (unsigned long long)a.src[1].failed,
                        (unsigned long long)r.s->p[0].eng->peerStats(1).aooLost.load(), (unsigned long long)r.s->p[0].eng->peerStats(1).gaps.load());
            expect(clean(a.src[1]) && r.s->p[0].eng->peerStats(1).aooLost == 0 && r.ends == 0 && r.clean, n + "every block of the other participant is heard");
        }
    };
    // APR-005: what waiting for lost blocks costs the network.
    struct Load { U lost{}, gaps{}, zeroed{}, asked{}, came{}, used{}, blocks{}, squeezed{}, ends{}; double down{}, up{}; };  // kbit/s to and from listener 0
    const auto loadRun = [](unsigned block, unsigned lead, int aoo, int resend, double rttMs, double loss, double capacity, double burstMs = 0, unsigned n = 2) {
        auto s = build(n);
        s->block = block; s->lead = lead; s->aooMs = aoo; s->resend = resend; s->noRef = true;
        s->sizes.assign(n, {block});
        s->seconds = 21;
        s->p[0].rec.supplyHoldMs = 500;
        auto f = std::make_unique<FaultPlan>();
        f->delayUs = U(rttMs * 1000);
        f->lossByTime = true;
        for (unsigned j = 0; j + 1 < n; ++j) {
            if (loss > 0) f->rules.push_back({j, 11.0, 21.0, 1, loss});
            if (burstMs > 0) for (double t = 11; t < 21; t += 0.5) f->rules.push_back({j, t, t + burstMs / 1000, 1, 0});
        }
        auto* plan = f.get();
        s->p[0].fault = std::move(f);
        make(*s, n - 1);
        mesh(*s, n);
        Load a{}, b{};
        const auto read = [&](Load& x) {
            const auto& e = *s->p[0].eng;
            x = {};
            for (unsigned i = 0; i + 1 < n; ++i) {
                const auto& p = e.peerStats(i);
                x.lost += p.aooLost; x.gaps += p.gaps; x.zeroed += p.framesZeroed; x.asked += p.resendAsked; x.came += p.resendCame;
                x.used += p.aooResent + p.aooReordered; x.blocks += p.arrivals;
            }
            x.down = double(e.rxPort().receivedBytes); x.up = double(e.rxPort().sentBytes);
        };
        bool started = false;
        s->event = [&](double t, Sim&) { if (!started && t >= 11) { started = true; read(a); if (capacity > 0) { plan->perSecond = capacity * (n - 1) * 48000.0 / block; plan->levelAt = vnow; } } };
        std::vector<std::size_t> all(n);
        for (std::size_t i = 0; i < n; ++i) all[i] = i;
        run(*s, all);
        read(b);
        Load r{b.lost - a.lost, b.gaps - a.gaps, b.zeroed - a.zeroed, b.asked - a.asked, b.came - a.came, b.used - a.used, b.blocks - a.blocks, plan->squeezed,
               s->p[0].eng->session().outputEndCount(OutputEnd::noReadySources), (b.down - a.down) * 8 / 10000, (b.up - a.up) * 8 / 10000};
        return r;
    };
    const auto loadLine = [](const std::string& n, const Load& r) {
        std::printf("INFO %slost %llu (zeros %.1f ms), interruptions %llu, asked %llu, came %llu, of use %llu, squeezed %llu, down %.0f up %.0f kbit/s\n", n.c_str(), (unsigned long long)r.lost,
                    double(r.zeroed) / 48, (unsigned long long)r.gaps, (unsigned long long)r.asked, (unsigned long long)r.came, (unsigned long long)r.used, (unsigned long long)r.squeezed, r.down, r.up);
    };
    // Requests that cannot help are not made, those that can are. `limit`: the
    // share an unanswered or late request may take (1/16 of the stream, 8 at once,
    // one probe a second).
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 10}, {64, 4, 5}, {64, 4, 10}})
        tests["resend-load-" + std::to_string(block) + "-" + std::to_string(aoo)] = [loadRun, loadLine, block = block, lead = lead, aoo = aoo] {
            const std::string n = "resend-load " + std::to_string(block) + ", " + std::to_string(aoo) + " ms, ";
            struct { const char* name; double rtt, loss, capacity, burst; unsigned peers; } const cases[]{
                {"answers at once, 5 %: ", 0, 0.05, 0, 0, 2}, {"answers after 5 ms, 5 %: ", 5, 0.05, 0, 0, 2}, {"answers after 20 ms, 1 %: ", 20, 0.01, 0, 0, 2},
                {"answers after 20 ms, 20 %: ", 20, 0.2, 0, 0, 2}, {"10 ms lost every 0.5 s: ", 20, 0, 0, 10, 2}, {"room for 80 %: ", 20, 0, 0.8, 0, 2},
                {"four, answers after 20 ms, 5 %: ", 20, 0.05, 0, 0, 4}, {"four, room for 90 %: ", 5, 0, 0.9, 0, 4}};
            for (const auto& c : cases) {
                const auto never = loadRun(block, lead, aoo, 0, c.rtt, c.loss, c.capacity, c.burst, c.peers), upTo = loadRun(block, lead, aoo, -2, c.rtt, c.loss, c.capacity, c.burst, c.peers);
                loadLine(n + c.name + "0: ", never);
                loadLine(n + c.name + "-2: ", upTo);
                const U limit = (c.peers - 1) * (U(480000 / block / 16) + 8);
                expect(upTo.gaps <= never.gaps && upTo.lost <= never.lost + never.lost / 50 && upTo.ends == 0, n + c.name + "no more interrupted or lost than without requests");
                expect(upTo.asked - std::min(upTo.asked, upTo.used) <= limit, n + c.name + "requests that did not help stay under 1/16 of the stream");
                if (c.rtt == 20 && !(c.capacity > 0)) expect(upTo.asked <= (c.peers - 1) * 24 && upTo.down < never.down * 1.01, n + c.name + "hopeless ones are only tried once in a while");
                if (c.rtt == 0 && aoo == 10 && block < 256) expect(upTo.lost * 4 < never.lost && upTo.used * 10 >= upTo.came * 9, n + c.name + "most blocks come back in time");
            }
        };
    // BL-050 (docs/REPEAT_BL050.md): every block once more, some blocks later.
    struct Twice {
        unsigned block{128}, lead{3}; int aoo{5}; unsigned repeat{};
        double loss{}, burstMs{}, rttMs{20}, capacity{}; unsigned n{2};
        std::function<void(Sim&)> with{};
    };
    struct TwiceRun { std::unique_ptr<Sim> s; U lost{}, gaps{}, ends{}, zeroed{}, twice{}, asked{}, sent{}, arrivals{}, blocks{}; double down{}; long lag0{}, lag1{}; bool clean{true}; };
    const auto twiceRun = [](const Twice& c) {
        TwiceRun r;
        r.s = build(c.n);
        auto& s = *r.s;
        s.block = c.block; s.lead = c.lead; s.aooMs = c.aoo;
        s.sizes.assign(c.n, {c.block});
        s.seconds = 25;
        s.p[0].rec.supplyHoldMs = 500;
        for (auto& q : s.p) q.repeat = int(c.repeat);
        auto f = std::make_unique<FaultPlan>();
        f->delayUs = U(c.rttMs * 1000);
        for (unsigned j = 0; j + 1 < c.n; ++j) {
            if (c.loss > 0) f->rules.push_back({j, 11.0, 21.0, 1, c.loss});
            if (c.burstMs > 0) for (double t = 11; t < 21; t += 0.25) f->rules.push_back({j, t, t + c.burstMs / 1000, 1, 0});
        }
        auto* plan = f.get();
        s.p[0].fault = std::move(f);
        if (c.with) c.with(s);
        make(s, c.n - 1);
        mesh(s, c.n);
        const auto read = [&](TwiceRun& x) {
            const auto& e = *s.p[0].eng;
            x.lost = x.gaps = x.zeroed = x.twice = x.asked = x.arrivals = 0;
            for (unsigned i = 0; i + 1 < c.n; ++i) {
                const auto& p = e.peerStats(i);
                x.lost += p.aooLost; x.gaps += p.gaps; x.zeroed += p.framesZeroed; x.twice += p.twice; x.asked += p.resendAsked; x.arrivals += p.arrivals;
            }
            x.down = double(e.rxPort().receivedBytes);
        };
        TwiceRun a, b;
        int at = 0;
        s.event = [&](double t, Sim&) {
            if (at == 0 && t >= 10.9) { at = 1; read(a); if (c.capacity > 0) { plan->perSecond = c.capacity * (c.n - 1) * 48000.0 / c.block; plan->levelAt = vnow; } }
            if (at == 1 && t >= 21.5) { at = 2; read(b); plan->perSecond = 0; }
        };
        std::vector<std::size_t> all(c.n);
        for (std::size_t i = 0; i < c.n; ++i) all[i] = i;
        run(s, all);
        r.lost = b.lost - a.lost; r.gaps = b.gaps - a.gaps; r.zeroed = b.zeroed - a.zeroed; r.twice = b.twice - a.twice; r.asked = b.asked - a.asked;
        r.arrivals = b.arrivals - a.arrivals; r.down = (b.down - a.down) * 8 / 10600;
        r.ends = s.p[0].eng->session().outputEndCount(OutputEnd::noReadySources);
        r.sent = s.p[1].eng->stats().txRepeats;
        const auto who = others(c.n, 0);
        r.lag0 = analyse(s, 0, who, sec(9), sec(10.8)).src[0].lag;
        const auto end = analyse(s, 0, who, sec(22.5), sec(24.5));
        r.lag1 = end.src[0].lag;
        for (const auto& x : end.src) r.clean &= clean(x);
        return r;
    };
    const auto twiceLine = [](const std::string& n, const Twice& c, const TwiceRun& r) {
        std::printf("INFO %srepeat %u: lost %llu (zeros %.1f ms), interruptions %llu, ends %llu, dropped as had %llu, asked %llu, down %.0f kbit/s, lag %ld -> %ld, clean %d\n", n.c_str(), c.repeat,
                    (unsigned long long)r.lost, double(r.zeroed) / 48, (unsigned long long)r.gaps, (unsigned long long)r.ends, (unsigned long long)r.twice, (unsigned long long)r.asked, r.down, r.lag0,
                    r.lag1, int(r.clean));
    };
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {128, 3, 10}, {64, 4, 5}, {64, 4, 10}})
        tests["repeat-loss-" + std::to_string(block) + "-" + std::to_string(aoo)] = [twiceRun, twiceLine, block = block, lead = lead, aoo = aoo] {
            for (const auto& [loss, burst] : {std::pair<double, double>{0.01, 0}, {0.05, 0}, {0, 3}}) {
                Twice c{block, lead, aoo, 0, loss, burst};
                const std::string n = "repeat-loss " + std::to_string(block) + ", " + std::to_string(aoo) + " ms, " + (burst > 0 ? "3 ms lost 4 times a second: " : std::to_string(int(loss * 100)) + " %: ");
                const auto off = twiceRun(c);
                twiceLine(n, c, off);
                for (unsigned k : {1u, 2u}) {  // later copies: `repeat-later`
                    c.repeat = k;
                    const auto on = twiceRun(c);
                    twiceLine(n, c, on);
                    const std::string m = n + "repeat " + std::to_string(k) + ": ";
                    // A run of losses as long as the copy is late takes both: 3 ms is 3 blocks of 64.
                    if (burst > 0) expect(k * block * 1000 < burst * 48000 ? on.lost < off.lost : on.lost == 0, m + "what was lost in a row comes with the copies behind it");
                    else expect(off.lost >= 15 && on.lost * 8 <= off.lost, m + "at most an eighth of the losses is left, whatever the round trip");
                    expect(on.gaps <= off.gaps && on.ends == 0 && on.clean, m + "no more interruptions");
                    expect(on.lag0 == off.lag0 && on.lag1 == off.lag1, m + "the same delay");
                    expect(on.down < off.down * 2.05, m + "at most twice the data");
                }
            }
        };
    // Research, not in CTest: copies later than most buffers hold; a line without room for them.
    tests["repeat-later"] = [twiceRun, twiceLine] {
        for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {128, 3, 10}, {64, 4, 5}})
            for (unsigned k = 0; k <= 4; ++k) {
                const Twice c{block, lead, aoo, k, 0, 5};
                twiceLine("repeat-later " + std::to_string(block) + ", " + std::to_string(aoo) + " ms, 5 ms lost 4 times a second: ", c, twiceRun(c));
            }
    };
    tests["repeat-narrow"] = [twiceRun, twiceLine] {
        for (const double room : {2.1, 1.5, 0.95})
            for (unsigned k : {0u, 2u}) {
                Twice c{128, 3, 5, k};
                c.capacity = room;
                twiceLine("repeat-narrow, room for " + std::to_string(int(room * 100)) + " %: ", c, twiceRun(c));
            }
    };
    // Nothing lost: the copies change nothing at all. The line also stops for
    // 8 to 60 ms and hands over everything at once, copies among it, once
    // longer than the buffer: none of them is taken for a backlog or a return.
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}})
        tests["repeat-same-" + std::to_string(block)] = [twiceRun, twiceLine, block = block, lead = lead, aoo = aoo] {
            for (const bool rough : {false, true})
                for (const bool adapt : {false, true}) {
                    Twice c{block, lead, aoo, 0};
                    c.rttMs = 0;
                    c.with = [rough, adapt](Sim& s) {
                        s.adapt = adapt;
                        const std::vector<std::pair<double, double>> stops{{12, 8}, {14, 25}, {16, 60}, {16.3, 25}};  // s, ms
                        if (rough) for (const auto& x : stops) s.p[0].fault->rules.push_back({0, x.first, x.first + x.second / 1000, 2, 0});
                    };
                    const std::string n = "repeat-same " + std::to_string(block) + (rough ? ", the line stops" : "") + (adapt ? ", adaptive: " : ": ");
                    const auto off = twiceRun(c);
                    twiceLine(n, c, off);
                    for (unsigned k : {1u, 2u, 4u}) {
                        c.repeat = k;
                        const auto on = twiceRun(c);
                        twiceLine(n, c, on);
                        const auto &p = off.s->p[0].eng->peerStats(0), &q = on.s->p[0].eng->peerStats(0);
                        expect(on.twice > 1000 && (!rough || off.gaps > 0), n + "copies came, and the stops are felt");
                        expect(hashOut(*on.s) == hashOut(*off.s), n + "bit-identical output with and without copies");
                        expect(on.arrivals == off.arrivals && q.staleResets == p.staleResets && q.margin.tooLate == p.margin.tooLate && q.margin.behind == p.margin.behind &&
                                   on.s->p[0].eng->advisedBlocks(0) == off.s->p[0].eng->advisedBlocks(0),
                               n + "nothing that is measured changes");
                    }
                }
        };
    // Stop: no copy of what was said before it. Recover: they go on.
    tests["repeat-stop"] = [] {
        for (const unsigned block : {256u, 128u, 64u}) {
            auto s = build(2);
            s->block = block; s->lead = 3; s->aooMs = 10; s->noRef = true;
            s->sizes.assign(2, {block});
            s->seconds = 16;
            for (auto& q : s->p) q.repeat = 4;
            make(*s, 1);
            mesh(*s, 2);
            U first = 0, stopped = 0, before = 0;
            bool did = false, again = false;
            auto& e = *s->p[1].eng;
            s->event = [&](double t, Sim& m) {
                if (!did && t >= 12) {
                    did = true;
                    first = e.stats().txRepeats;
                    (void)e.emergencyStop();
                }
                if (!again && t >= 13) { again = true; stopped = e.stats().txRepeats; m.p[1].press(); }
                if (t < 14) before = e.stats().txRepeats;
            };
            run(*s, {0, 1});
            const std::string n = "repeat-stop " + std::to_string(block) + ": ";
            std::printf("INFO %ssent again %llu before Stop, %llu until Recover, %llu a second later, %llu at the end\n", n.c_str(), (unsigned long long)first, (unsigned long long)stopped,
                        (unsigned long long)before, (unsigned long long)e.stats().txRepeats.load());
            expect(first > 100 && stopped == first, n + "after Stop nothing is sent again");
            expect(e.stats().txRepeats > before + 48000 / block, n + "after Recover blocks are sent twice again");
        }
    };
    // An outage, and the first block after it is lost as well: the copy that
    // comes first must not begin the stream, or it plays that much later for good.
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}, {512, 3, 20}})  // 512: stereo, in two parts
        tests["repeat-back-" + std::to_string(block)] = [twiceRun, twiceLine, block = block, lead = lead, aoo = aoo] {
            for (const bool more : {false, true}) {  // more: ten outages with random loss after them
                Twice c{block, lead, aoo, 0};
                c.rttMs = 0;
                c.with = [more, block](Sim& s) {
                    auto& f = *s.p[0].fault;
                    if (block > 256) { f.cutParts = 2; for (auto& q : s.p) q.channels = 2; }
                    for (int i = 0; i < (more ? 10 : 1); ++i) f.rules.push_back({0, 14.0 + i * 0.7, 14.06 + i * 0.7, 1, 0});
                    if (more) f.rules.push_back({0, 14.0, 21.0, 1, 0.2});
                    else { f.cutAt = 14060000; f.cutFirst = true; }
                };
                const std::string n = "repeat-back " + std::to_string(block) + (more ? ", ten times: " : ": ");
                const auto off = twiceRun(c);
                twiceLine(n, c, off);
                for (unsigned k = 1; k <= 4; ++k) {
                    c.repeat = k;
                    const auto on = twiceRun(c);
                    twiceLine(n, c, on);
                    const auto &p = off.s->p[0].eng->peerStats(0), &q = on.s->p[0].eng->peerStats(0);
                    std::printf("INFO %sstale resets %llu -> %llu, advised %d -> %d\n", n.c_str(), (unsigned long long)p.staleResets.load(), (unsigned long long)q.staleResets.load(),
                                int(off.s->p[0].eng->advisedBlocks(0)), int(on.s->p[0].eng->advisedBlocks(0)));
                    expect(off.gaps > 0 && on.clean && on.ends == 0 && on.lag1 <= (more ? std::max(off.lag0, off.lag1) : off.lag1) + 2, n + "repeat " + std::to_string(k) + ": no delay stays that was not there without copies (random loss: or before the outages)");
                    if (!more) expect(q.staleResets <= p.staleResets && on.gaps <= off.gaps, n + "repeat " + std::to_string(k) + ": it comes back at once");
                }
            }
        };
    // Answers to requests are the same bytes as well, and are not taken for copies.
    tests["repeat-answers"] = [twiceRun, twiceLine] {
        Twice c{64, 4, 100, 0, 0.05};
        c.rttMs = 30;
        c.with = [](Sim& s) { s.resend = -1; };
        const auto r = twiceRun(c);
        twiceLine("repeat-answers: ", c, r);
        const auto came = r.s->p[0].eng->peerStats(0).resendCame.load();
        std::printf("INFO repeat-answers: asked %llu, came %llu\n", (unsigned long long)r.asked, (unsigned long long)came);
        expect(r.asked > 1000 && r.s->p[0].eng->peerStats(0).twice == 0 && came * 10 >= r.asked * 8, "repeat-answers: every answer is counted, also the second to the same block");
    };
    // The sender's worker held up: what was to be repeated before is not sent so late.
    tests["repeat-stall"] = [twiceRun, twiceLine] {
        for (const unsigned k : {1u, 4u}) {
            Twice c{128, 3, 5, k};
            c.with = [](Sim& s) { s.p[1].txStalls = {{15, 15.3}}; };
            const auto r = twiceRun(c);
            twiceLine("repeat-stall: ", c, r);
            const auto late = r.s->p[1].eng->stats().txRepeatsLate.load();
            std::printf("INFO repeat-stall: %llu not sent\n", (unsigned long long)late);
            expect(late == k && r.sent > 1000 && r.clean, "repeat-stall: copies from before the stall stay unsent, those after it go out");
        }
    };
    // Together with everything else, and with blocks that take two datagrams.
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}})
        tests["repeat-options-" + std::to_string(block)] = [twiceRun, twiceLine, block = block, lead = lead, aoo = aoo] {
            const auto everything = [](Sim& s) {
                s.adapt = true;
                for (auto& q : s.p) { q.rec.supplyHoldMs = 500; q.rec.conceal = q.rec.skipStall = q.limiter = true; }
            };
            const auto uneven = [block](Sim& s) { s.sizes[1] = {block, block / 2, 3 * block / 2}; s.p[1].txStalls = {{13, 13.012}, {17, 17.012}}; };
            struct { const char* name; unsigned n; std::function<void(Sim&)> with; } const cases[]{
                {"adaptive, concealment, hold: ", 2, everything}, {"four: ", 4, {}}, {"uneven callbacks, a stalled sender: ", 2, uneven}};
            for (const auto& x : cases) {
                Twice c{block, lead, aoo, 0, 0.03};
                c.n = x.n;
                c.with = x.with;
                const std::string n = "repeat-options " + std::to_string(block) + ", " + x.name;
                const auto off = twiceRun(c);
                twiceLine(n, c, off);
                for (unsigned k : {1u, 2u}) {
                    c.repeat = k;
                    const auto on = twiceRun(c);
                    twiceLine(n, c, on);
                    // A sender that hands over two blocks at once and then none has the second copy late by that much.
                    const U part = k == 2 && x.name[0] == 'u' ? 1 : 4;
                    expect(off.lost > 20 && on.lost * part <= off.lost && on.gaps <= off.gaps && on.ends == 0 && on.clean && on.lag1 == off.lag1, n + "repeat " + std::to_string(k) + ": fewer losses, no more interruptions");
                }
            }
        };
    tests["repeat-parts"] = [twiceRun, twiceLine] {
        Twice c{512, 3, 20, 0, 0.03};
        c.with = [](Sim& s) { for (auto& q : s.p) q.channels = 2; };  // in mono 512 frames are one
        const auto off = twiceRun(c);
        twiceLine("repeat-parts: ", c, off);
        c.repeat = 1;
        const auto on = twiceRun(c);
        twiceLine("repeat-parts: ", c, on);
        expect(off.lost > 10 && on.twice > 1000 && on.lost * 4 <= off.lost && on.gaps <= off.gaps && on.ends == 0 && on.clean && on.lag1 == off.lag1, "repeat-parts: a block of two datagrams is mended part by part");
    };
    // Every third datagram overtaken by the next one, so also a block's first part by its second: nothing is late.
    tests["repeat-parts-swapped"] = [twiceRun, twiceLine] {
        for (const unsigned k : {0u, 1u}) {
            Twice c{512, 3, 20, k, 0};
            c.rttMs = 0;
            std::size_t hash[2]{};
            for (const bool swapped : {false, true}) {
                c.with = [swapped](Sim& s) {
                    for (auto& q : s.p) q.channels = 2;
                    if (swapped) { s.p[0].fault->swapEvery = 3; s.p[0].fault->swapUs = 300; }
                };
                const auto r = twiceRun(c);
                twiceLine("repeat-parts-swapped: ", c, r);
                hash[swapped] = hashOut(*r.s);
                const auto& p = r.s->p[0].eng->peerStats(0);
                std::printf("INFO repeat-parts-swapped: overtaken %llu, behind %llu\n", (unsigned long long)p.aooReordered.load(), (unsigned long long)p.margin.behind.load());
                expect(r.lost == 0 && r.gaps == 0 && p.margin.behind == 0 && p.resendCame == 0, "repeat-parts-swapped: a part of the newest block is not behind it, in whichever order they come");
            }
            expect(hash[0] == hash[1], "repeat-parts-swapped: the same output");
        }
    };
    // BL-051 (section 8 of the same document): copies only while they are of use. The line to
    // participant 0: random loss, bursts, and a bottleneck that queues (or, with
    // no room to queue, drops) what is above `rate` times one stream.
    struct Uplink {
        double loss{}, from{11}, to{1e9}, rate{}, queueMs{}, burstMs{};  // burstMs: lost twice a second
        U delayUs{10000}, n{}, dropped{};
        double perUs{}, freeAt{};          // datagrams a us; when the bottleneck is idle again
        std::array<std::deque<U>, 8> due;
        int only{-1};          // the slot it is for (-1: every one)
        static int verdict(void* d, unsigned slot, U now) {
            auto& p = *static_cast<Uplink*>(d);
            return p.only >= 0 && slot != unsigned(p.only) ? 0 : pass(p, p.due[slot], now);
        }
        static int pass(Uplink& p, std::deque<U>& q, U now) {
            const double t = double(now - g_t0) / 1e6;
            U at = now;
            if (t >= p.from && t < p.to) {
                U z = ++p.n * 0x9E3779B97F4A7C15ull;  // splitmix64
                z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
                z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
                if (double((z ^ (z >> 31)) % 1000000) < p.loss * 1e6) return 1;
                if (p.burstMs > 0 && std::fmod(t, 0.5) * 1000 < p.burstMs) return 1;
            }
            if (p.perUs > 0 && t >= 5) {
                p.freeAt = std::max(p.freeAt, double(now));
                if (p.freeAt - double(now) > p.queueMs * 1000) { ++p.dropped; return 1; }
                p.freeAt += 1 / p.perUs;
                at = U(p.freeAt);
            }
            q.push_back(std::max(at + p.delayUs, q.empty() ? 0 : q.back()));
            return 2;
        }
        static bool release(void* d, unsigned slot, U now) {
            auto& q = static_cast<Uplink*>(d)->due[slot];
            if (q.empty()) return true;
            if (now < q.front()) return false;
            q.pop_front();
            return true;
        }
    };
    // One line for all that one participant sends: at each listener, only that slot.
    struct Shared { Uplink* line{}; unsigned slot{}; std::deque<U> due; };
    static const auto sharedVerdict = [](void* d, unsigned slot, U now) { auto& v = *static_cast<Shared*>(d); return slot == v.slot ? Uplink::pass(*v.line, v.due, now) : 0; };
    static const auto sharedRelease = [](void* d, unsigned, U now) {
        auto& q = static_cast<Shared*>(d)->due;
        if (q.empty()) return true;
        if (now < q.front()) return false;
        q.pop_front();
        return true;
    };
    struct RuleRun { std::unique_ptr<Sim> s; std::unique_ptr<Uplink> line; U lost{}, gaps{}, ends{}, sent{}, trials{}, fails{}, zeroed{}; double onS{}, firstOn{-1}, waitMs{}; std::vector<std::pair<double, bool>> turns; };
    // `copies`: as Part::repeat. Counted from 11 s on, at participant 0 of what the others send.
    const auto ruleRun = [](unsigned block, unsigned lead, int aoo, int copies, double seconds, Uplink up, unsigned n = 2, std::function<void(Sim&)> with = {}) {
        RuleRun r;
        r.s = build(n);
        r.line = std::make_unique<Uplink>(std::move(up));
        auto& s = *r.s;
        s.block = block; s.lead = lead; s.aooMs = aoo; s.noRef = true;
        s.sizes.assign(n, {block});
        s.seconds = seconds;
        for (auto& q : s.p) { q.repeat = copies; q.rec.supplyHoldMs = 500; }
        if (r.line->rate > 0) r.line->perUs = r.line->rate * (n - 1) * 48000.0 / block / 1e6;
        if (with) with(s);
        make(s, n - 1);
        mesh(s, n);
        s.p[0].eng->setRxFault({r.line.get(), &Uplink::verdict, nullptr, &Uplink::release});
        U l0 = 0, g0 = 0, z0 = 0;
        const auto total = [&](U& l, U& g, U& z) {
            l = g = z = 0;
            for (unsigned i = 0; i + 1 < n; ++i) { const auto& p = s.p[0].eng->peerStats(i); l += p.aooLost; g += p.gaps; z += p.framesZeroed; }
        };
        bool started = false;
        double last = 0;
        U waits = 0;
        s.event = [&](double t, Sim& m) {
            if (!started && t >= 11) { started = true; total(l0, g0, z0); }
            const bool on = m.p[1].eng->sendsCopies(0);
            if (r.turns.empty() ? on : on != r.turns.back().second) r.turns.push_back({t, on});
            if (on && r.firstOn < 0) r.firstOn = t;
            if (on) r.onS += t - last;
            if (t > seconds - 2) { r.waitMs += m.p[0].eng->summary().peers[0].waitingMs; ++waits; }
            last = t;
        };
        std::vector<std::size_t> all(n);
        for (std::size_t i = 0; i < n; ++i) all[i] = i;
        run(s, all);
        U l = 0, g = 0, z = 0;
        total(l, g, z);
        r.lost = l - l0; r.gaps = g - g0; r.zeroed = z - z0;
        r.waitMs /= double(std::max<U>(1, waits));
        r.ends = s.p[0].eng->session().outputEndCount(OutputEnd::noReadySources);
        for (unsigned i = 1; i < n; ++i) { const auto& e = s.p[i].eng->stats(); r.sent += e.txRepeats; r.trials += e.txRepeatTrials; r.fails += e.txRepeatFails; }
        return r;
    };
    const auto ruleLine = [](const std::string& n, int copies, const RuleRun& r) {
        std::string turns;
        for (const auto& [t, on] : r.turns) { char b[32]; std::snprintf(b, sizeof b, " %s%.1f", on ? "+" : "-", t); turns += b; }
        std::printf("INFO %scopies %s: lost %llu, interruptions %llu, ends %llu, sent again %llu, trials %llu, failed %llu, waiting at the end %.1f ms, on %.1f s:%s\n", n.c_str(), copies == Part::autoRepeat ? "auto" : std::to_string(copies).c_str(),
                    (unsigned long long)r.lost, (unsigned long long)r.gaps, (unsigned long long)r.ends, (unsigned long long)r.sent, (unsigned long long)r.trials, (unsigned long long)r.fails, r.waitMs, r.onS, turns.c_str());
    };
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}}) {
        // Loss: nearly what copies all the time do. None: not one copy, and the same samples.
        tests["repeat-auto-loss-" + std::to_string(block)] = [ruleRun, ruleLine, block = block, lead = lead, aoo = aoo] {
            for (const auto& [loss, burst] : {std::pair<double, double>{0, 0}, {0.003, 0}, {0.01, 0}, {0.05, 0}, {0.2, 0}, {0, 2}}) {
                Uplink up;
                up.loss = loss; up.burstMs = burst;
                const std::string n = "repeat-auto-loss " + std::to_string(block) + (burst > 0 ? ", 2 ms twice a second: " : ", " + std::to_string(loss * 100).substr(0, 4) + " %: ");
                const auto off = ruleRun(block, lead, aoo, 0, 40, up), always = ruleRun(block, lead, aoo, 1, 40, up), self = ruleRun(block, lead, aoo, Part::autoRepeat, 40, up);
                ruleLine(n, 0, off); ruleLine(n, 1, always); ruleLine(n, Part::autoRepeat, self);
                if (loss <= 0 && burst <= 0) {
                    expect(self.trials == 0 && self.sent == 0 && hashOut(*self.s) == hashOut(*off.s), n + "nothing lost: no copies, bit-identical output");
                    continue;
                }
                const double sure = loss == 0.003 || burst > 0 ? 10 : 5;  // sparse losses take longer to be sure of
                expect(self.trials >= 1 && self.fails == 0 && self.firstOn < 11 + sure, n + "copies begin");
                expect(self.lost <= always.lost + off.lost * U(sure) / 29 + 1, n + "from there on as with copies all the time");
                expect(self.gaps <= off.gaps + 1 && self.ends == 0, n + "no more interruptions");
            }
        };
        // A line with no room for copies, with loss of its own: a short trial, then none for a minute,
        // five, twenty-five. Room for copies as well: they stay.
        for (const double queueMs : {10.0, 300.0}) tests["repeat-auto-narrow-" + std::to_string(block) + (queueMs > 100 ? "-queue" : "")] = [ruleRun, ruleLine, queueMs, block = block, lead = lead, aoo = aoo] {
            for (const double queue : {queueMs})
                for (const double rate : {1.2, 1.6, 2.4}) {
                    Uplink up;
                    up.loss = 0.01; up.rate = rate; up.queueMs = queue;
                    const std::string n = "repeat-auto-narrow " + std::to_string(block) + ", room for " + std::to_string(int(rate * 100)) + " %, a queue of " + std::to_string(int(queue)) + " ms: ";
                    const auto off = ruleRun(block, lead, aoo, 0, 50, up), always = ruleRun(block, lead, aoo, 1, 50, up), self = ruleRun(block, lead, aoo, Part::autoRepeat, 50, up);
                    ruleLine(n, 0, off); ruleLine(n, 1, always); ruleLine(n, Part::autoRepeat, self);
                    if (rate > 2) { expect(self.trials == 1 && self.fails == 0 && self.lost * 4 < off.lost, n + "copies stay"); continue; }
                    // 160 % with a short queue: what does not fit is lost evenly, and one of the two comes. They are of use.
                    expect(self.ends == 0 && self.gaps <= 10 && (self.fails == 1 ? self.trials == 1 && self.onS <= 4.2 : rate > 1.5 && queue < 11 && self.lost * 4 < off.lost),
                           n + "one trial, short, and none for a minute; or the copies are of use");
                    if (self.fails && queue > 100) expect(self.onS < 1, n + "over within a second");
                }
        };
    }
    // With everything else on, and Stop: no copy until the losses after Recover ask for them.
    tests["repeat-auto-options"] = [ruleRun, ruleLine] {
        for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}}) {
            const auto everything = [block = block](Sim& s) {
                s.adapt = true;
                for (auto& q : s.p) { q.rec.supplyHoldMs = 500; q.rec.conceal = q.rec.skipStall = q.limiter = true; }
                s.sizes[1] = {block, block / 2, 3 * block / 2};
                s.p[1].txStalls = {{16, 16.012}, {20, 20.3}};
            };
            Uplink up;
            up.loss = 0.03;
            const std::string n = "repeat-auto-options " + std::to_string(block) + ": ";
            const auto off = ruleRun(block, lead, aoo, 0, 35, up, 2, everything), self = ruleRun(block, lead, aoo, Part::autoRepeat, 35, up, 2, everything);
            ruleLine(n, 0, off); ruleLine(n, Part::autoRepeat, self);
            expect(self.trials == 1 && self.fails == 0 && self.lost * 2 < off.lost && self.gaps <= off.gaps + 1 && self.ends == 0, n + "copies begin and mend");
        }
    };
    tests["repeat-auto-stop"] = [ruleRun, ruleLine] {
        U atStop = 0, atRecover = 0;
        bool did = false, again = false;
        Uplink up;
        up.loss = 0.05;
        auto r = ruleRun(128, 3, 5, Part::autoRepeat, 30, up, 2, [&](Sim& s) {
            s.fine = [&](double t, Sim& m) {
                auto& e = *m.p[1].eng;
                if (!did && t >= 15) { did = true; atStop = e.stats().txRepeats; (void)e.emergencyStop(); }
                if (!again && t >= 18) { again = true; atRecover = e.stats().txRepeats; m.p[1].press(); }
            };
        });
        ruleLine("repeat-auto-stop: ", Part::autoRepeat, r);
        expect(atStop > 1000 && atRecover == atStop, "repeat-auto-stop: after Stop nothing is sent again");
        expect(r.turns.size() == 3 && !r.turns[1].second && r.turns[1].first < 15.5 && r.turns[2].first > 18 && r.turns[2].first < 20 && r.fails == 0, "repeat-auto-stop: forgotten with it, begun anew after Recover");
    };
    // The line is held up for 300 ms just before the trial: that must not make a queue of
    // that length pass for usual.
    tests["repeat-auto-spike"] = [ruleRun, ruleLine] {
        for (const bool adapt : {false, true})
            for (const double rate : {1.8, 1.95}) {
                Uplink up;
                up.loss = 0.03; up.rate = rate; up.queueMs = 3000;
                const auto go = [&](int copies, double& worst) {
                    Shared view;
                    Uplink line = up;
                    line.perUs = rate * 48000.0 / 128 / 1e6;
                    bool set = false, hit = false;
                    return ruleRun(128, 3, 5, copies, 50, up, 2, [&](Sim& s) {
                        s.adapt = adapt;
                        s.fine = [&](double t, Sim& m) {
                            if (!set) { set = true; view.line = &line; m.p[0].eng->setRxFault({&view, sharedVerdict, nullptr, sharedRelease}); }
                            if (!hit && t >= 11.3) { hit = true; line.freeAt = std::max(line.freeAt, double(vnow)) + 300000; }
                            if (t > 13) worst = std::max(worst, (line.freeAt - double(vnow)) / 1000);
                        };
                    });
                };
                double w0 = 0, w1 = 0;
                const auto off = go(0, w0), self = go(Part::autoRepeat, w1);
                const std::string n = std::string("repeat-auto-spike, ") + (adapt ? "adaptive" : "fixed") + ", room for " + std::to_string(int(rate * 100)) + " %: ";
                ruleLine(n, 0, off); ruleLine(n, Part::autoRepeat, self);
                std::printf("INFO %sworst queue %.0f ms, without copies %.0f\n", n.c_str(), w1, w0);
                expect(self.trials == 1 && self.fails == 1 && self.gaps <= off.gaps + 10 && w1 < 100, n + "given up once, before the queue is long");
            }
    };
    // The sender's own device drops out: not the line's doing.
    tests["repeat-auto-device"] = [ruleRun, ruleLine] {
        for (const double at : {12.3, 20.0})
            for (const double ms : {25.0, 60.0}) {
                Uplink up;
                up.loss = 0.03;
                bool set = false;
                const auto r = ruleRun(128, 3, 5, Part::autoRepeat, 35, up, 2, [&](Sim& s) {
                    s.fine = [&](double, Sim& m) { if (!set) { set = true; m.p[1].dev->stallMode = 1; m.p[1].dev->stalls.push_back({at, ms}); } };
                });
                const std::string n = "repeat-auto-device, " + std::to_string(int(ms)) + " ms at " + std::to_string(int(at)) + " s: ";
                ruleLine(n, Part::autoRepeat, r);
                expect(r.trials == 1 && r.fails == 0 && r.onS > 20, n + "copies stay");
            }
    };
    // Both send copies, one of them over a line without room: its answers are late on
    // the other's account as well. The other must have its copies in the end.
    tests["repeat-auto-both"] = [ruleRun, ruleLine] {
        Uplink good, bad;
        good.loss = bad.loss = 0.03;
        bad.rate = 1.4; bad.queueMs = 300; bad.perUs = 1.4 * 48000.0 / 128 / 1e6;
        Shared toBad;
        bool set = false;
        const auto r = ruleRun(128, 3, 5, Part::autoRepeat, 100, good, 2, [&](Sim& s) {
            s.fine = [&](double, Sim& m) { if (!set) { set = true; toBad.line = &bad; m.p[1].eng->setRxFault({&toBad, sharedVerdict, nullptr, sharedRelease}); } };
        });
        ruleLine("repeat-auto-both, the good direction: ", Part::autoRepeat, r);
        std::printf("INFO repeat-auto-both, the narrow one: trials %llu, failed %llu\n", (unsigned long long)r.s->p[0].eng->stats().txRepeatTrials, (unsigned long long)r.s->p[0].eng->stats().txRepeatFails);
        expect(r.onS > 80 && r.s->p[0].eng->stats().txRepeatFails == 2, "repeat-auto-both: the good direction keeps its copies, the narrow one gives them up");
    };
    // Who is in a trial leaves: nothing of it stays.
    tests["repeat-auto-leave"] = [ruleRun, ruleLine] {
        Uplink up;
        up.loss = 0.03;
        double left = 0;
        U before = 0;
        bool said = true;
        const auto r = ruleRun(128, 3, 5, Part::autoRepeat, 30, up, 3, [&](Sim& s) {
            s.fine = [&](double t, Sim& m) {
                auto& e = *m.p[1].eng;
                const unsigned slot = unsigned(m.slotOf[1][0]);
                if (left <= 0 && e.sendsCopies(slot)) { left = t; (void)e.removePeer(slot); }
                if (left > 0 && t > left + 1 && t < left + 1.1) said = e.sendsCopies(slot);
                if (t < 20) before = e.txPort().sent;
            };
        });
        const auto& e = *r.s->p[1].eng;
        const double each = double(e.txPort().sent - before) / 10;
        std::printf("INFO repeat-auto-leave: left at %.1f s, then %.1f datagrams a second for 375 blocks\n", left, each);
        expect(left > 11 && !said && each < 375 + 8, "repeat-auto-leave: no copies said to be sent, and pings as rare as before");
    };
    // Four: only who loses gets copies. Then one line for all that participant 0
    // sends, with room for copies to one of three: one keeps them, and the
    // trials of the others neither last nor take them away.
    tests["repeat-auto-four"] = [ruleRun, ruleLine] {
        for (const bool narrow : {false, true}) {
            const std::string n = std::string("repeat-auto-four, ") + (narrow ? "room for one: " : "one of them loses: ");
            Uplink line;
            std::array<Shared, 4> views;
            struct Turn { double t; unsigned to; bool on; };
            std::vector<Turn> turns;
            std::array<bool, 3> was{};
            std::array<double, 3> onS{};
            unsigned most = 0;
            bool set = false;
            line.loss = 0.01;
            if (narrow) { line.rate = 1; line.perUs = 1.45 * 3 * 48000.0 / 128 / 1e6; line.queueMs = 300; }
            const auto r = ruleRun(128, 3, 5, Part::autoRepeat, 40, {}, 4, [&](Sim& s) {
                s.fine = [&](double t, Sim& m) {
                    if (!set) {
                        set = true;
                        for (unsigned j = 1; j < (narrow ? 4u : 2u); ++j) {
                            views[j] = {&line, unsigned(m.slotOf[j][0]), {}};
                            m.p[j].eng->setRxFault({&views[j], sharedVerdict, nullptr, sharedRelease});
                        }
                    }
                    unsigned now = 0;
                    for (unsigned j = 1; j < 4; ++j) {
                        const bool on = m.p[0].eng->sendsCopies(unsigned(m.slotOf[0][j]));
                        if (on != was[j - 1]) turns.push_back({t, j, on});
                        was[j - 1] = on;
                        now += on;
                        onS[j - 1] += on ? 50e-6 : 0;
                    }
                    most = std::max(most, now);
                };
            });
            const auto& e = *r.s->p[0].eng;
            std::string text;
            for (const auto& x : turns) { char b[32]; std::snprintf(b, sizeof b, " %s%u at %.1f", x.on ? "+" : "-", x.to, x.t); text += b; }
            std::printf("INFO %strials %llu, failed %llu, on %.1f %.1f %.1f s:%s\n", n.c_str(), (unsigned long long)e.stats().txRepeatTrials, (unsigned long long)e.stats().txRepeatFails, onS[0], onS[1], onS[2], text.c_str());
            if (!narrow) expect(turns.size() == 1 && turns[0].to == 1 && turns[0].t < 21, n + "copies to that one alone");
            else {
                std::sort(onS.begin(), onS.end());
                const auto off = std::count_if(turns.begin(), turns.end(), [](const Turn& x) { return !x.on; });
                expect(onS[2] > 20 && onS[1] < 3 && most == 2, n + "one keeps them, one trial at a time");
                expect(U(off) == e.stats().txRepeatFails, n + "the trials of the others do not take them away");
            }
        }
    };
    // BL-054: six. All that participant 0 sends shares one line, with room for no copies, for
    // copies to one of the five, or to all. Whatever is tried, the five hear 0 again as without
    // copies, and what they hear of each other does not change by a sample's worth of delay.
    for (const unsigned block : {256u, 128u})
    for (const bool candidate : {false, true})
        tests[(candidate ? "six-full-line-" : "repeat-auto-six-") + std::to_string(block)] = [ruleRun, block, candidate] {
            const std::string name = candidate ? "six-full-line " : "repeat-auto-six ";
            struct Heard { U lost{}, gaps{}, ends{}, late{}, elsewhere{}, sent{}, trials{}, fails{}, dropped{}; double wait{}, most{}, delay{}; };
            const auto go = [&](int copies, double room, double seconds = 40) {
                Uplink line;
                std::array<Shared, 6> views;
                line.loss = 0.01;
                line.rate = 1; line.queueMs = 300;
                line.perUs = room * 5 * 48000.0 / block / 1e6;
                bool set = false;
                Heard h, was;
                U waits = 0;
                double next = 10;
                const auto total = [block](Sim& m) {
                    Heard x;
                    for (std::size_t j = 1; j < 6; ++j) {
                        const auto& e = *m.p[j].eng;
                        for (std::size_t i = 0; i < 6; ++i) {
                            if (i == j) continue;
                            const auto& p = e.peerStats(unsigned(m.slotOf[j][i]));
                            if (i) x.elsewhere += p.gaps + p.aooLost;
                            else { x.lost += p.aooLost; x.gaps += p.gaps; }
                        }
                        x.ends += e.session().outputEndCount(OutputEnd::noReadySources);
                    }
                    const auto& e = m.p[0].eng->stats();
                    x.sent = e.txRepeats; x.trials = e.txRepeatTrials; x.fails = e.txRepeatFails;
                    return x;
                };
                const auto r = ruleRun(block, block == 256 ? 2 : 3, block == 256 ? 10 : 5, copies, seconds, {}, 6, [&](Sim& s) {
                    if (candidate) {  // BL-023: with the rest of the set proposed for the product
                        s.adapt = true; s.stallMs = 5000;
                        for (auto& q : s.p) { q.rec.conceal = q.rec.skipStall = q.sinc = q.limiter = true; q.channels = 2; q.inputs = 2; }
                    }
                    s.fine = [&](double t, Sim& m) {
                        if (!set) {
                            set = true;
                            for (unsigned j = 1; j < 6; ++j) { views[j] = {&line, unsigned(m.slotOf[j][0]), {}}; m.p[j].eng->setRxFault({&views[j], sharedVerdict, nullptr, sharedRelease}); }
                        }
                        if (t < 10.9) was = total(m);
                        h.most = std::max(h.most, (line.freeAt - double(vnow)) / 1000);
                        if (seconds > 40 && t >= next) {
                            next += 15;
                            const auto x = total(m);
                            double ms = 0;
                            for (std::size_t j = 1; j < 6; ++j) ms = std::max(ms, m.p[j].eng->summary().peers[std::size_t(m.slotOf[j][0])].waitingMs);
                            std::printf("INFO %s%u, room for %.0f %%: %3.0f s: 0 waits %.1f ms at most, interrupted %llu, trials %llu\n", name.c_str(), block, room * 100, t, ms, (unsigned long long)(x.gaps - was.gaps), (unsigned long long)x.trials);
                        }
                        if (t < seconds - 2) return;
                        ++waits;
                        h.wait += std::max(0.0, line.freeAt - double(vnow)) / 1000;
                        if (waits % 200 == 0) for (std::size_t j = 1; j < 6; ++j) h.delay += m.p[j].eng->summary().peers[std::size_t(m.slotOf[j][0])].waitingMs / 5 * 200;
                    };
                });
                const auto now = total(*r.s);
                h.lost = now.lost - was.lost; h.gaps = now.gaps - was.gaps; h.ends = now.ends - was.ends; h.elsewhere = now.elsewhere - was.elsewhere;
                h.sent = now.sent; h.trials = now.trials; h.fails = now.fails; h.dropped = line.dropped;
                h.wait /= double(std::max<U>(waits, 1)); h.delay /= double(std::max<U>(waits, 1));
                std::printf("INFO %s%u, room for %.0f %%, copies %s: 0 is lost %llu times, interrupted %llu, ends %llu; among the others %llu; sent again %llu, trials %llu, failed %llu; the line is behind by %.1f ms at most, %.1f at the end, refused %llu; 0 waits %.1f ms with them\n", name.c_str(), block, room * 100, copies ? "auto" : "none",
                            (unsigned long long)h.lost, (unsigned long long)h.gaps, (unsigned long long)h.ends, (unsigned long long)h.elsewhere, (unsigned long long)h.sent, (unsigned long long)h.trials, (unsigned long long)h.fails, h.most, h.wait, (unsigned long long)h.dropped, h.delay);
                return h;
            };
            if (const char* e = std::getenv("SEC")) {  // research: how long what a trial left stays; ROOM
                const char* room = std::getenv("ROOM");
                go(Part::autoRepeat, room ? std::atof(room) : 1.1, std::atof(e));
                return;
            }
            for (const double room : candidate ? std::vector<double>{1.3, 2.2} : std::vector<double>{1.1, 1.3, 2.2}) {
                const std::string n = name + std::to_string(block) + ", room for " + std::to_string(int(room * 100 + 0.5)) + " %: ";
                const auto off = go(0, room), on = go(Part::autoRepeat, room);
                expect(off.elsewhere == 0 && on.elsewhere == 0 && on.ends == 0, n + "nothing among the others, nobody's output ends");
                expect(on.wait < 5 && on.trials > 0, n + "tried, and the line is not left full");
                if (room > 2) expect(on.fails == 0 && on.lost * 2 < off.lost && on.gaps <= off.gaps, n + "copies to all five stay, and help");
                else expect(on.fails > 0, n + "what has no room is given up");
            }
        };
    // The line becomes faster, then slow again: requests follow within seconds.
    tests["resend-follows"] = [] {
        auto s = build(2);
        s->block = 64; s->lead = 4; s->aooMs = 10; s->noRef = true;
        s->sizes.assign(2, {64});
        s->seconds = 36;
        s->p[0].rec.supplyHoldMs = 500;
        s->p[0].fault = std::make_unique<FaultPlan>();
        auto* f = s->p[0].fault.get();
        f->delayUs = 20000;
        f->lossByTime = true;
        f->rules.push_back({0, 11.0, 36.0, 1, 0.05});
        make(*s, 1);
        mesh(*s, 2);
        struct At { double t; U asked, used, gaps; };
        std::vector<At> at;
        double next = 12;
        s->event = [&](double t, Sim& m) {
            if (t < next) return;
            const auto& p = m.p[0].eng->peerStats(0);
            at.push_back({t, p.resendAsked, p.aooResent, p.gaps});
            next += 4;
            if (at.size() == 2) f->delayUs = 1000;
            if (at.size() == 4) f->delayUs = 20000;
        };
        run(*s, {0, 1});
        for (std::size_t i = 1; i < at.size(); ++i) std::printf("INFO resend-follows %.0f-%.0f s: asked %llu, of use %llu\n", at[i - 1].t, at[i].t, (unsigned long long)(at[i].asked - at[i - 1].asked), (unsigned long long)(at[i].used - at[i - 1].used));
        expect(at.size() == 6 && at[1].asked - at[0].asked <= 8, "resend-follows: slow line: hardly any request");
        expect(at.size() == 6 && at[3].used - at[2].used > 80, "resend-follows: faster line: blocks are repaired again");
        expect(at.size() == 6 && at[5].asked - at[4].asked <= 16, "resend-follows: slow again: hardly any request");
    };
    // Found by the independent review of APR-005 (only the answers are delayed, not
    // the stream). What was learned in a short slow spell, or from the answer to
    // a second request, must not stop the repairs for good.
    struct Answer { double t, ms; };
    const auto answerRun = [](unsigned block, unsigned lead, int aoo, int resend, double loss, std::vector<Answer> plan, double seconds, U swapEvery = 0, U swapUs = 0) {
        auto s = build(2);
        s->block = block; s->lead = lead; s->aooMs = aoo; s->resend = resend; s->noRef = true;
        s->sizes.assign(2, {block});
        s->seconds = seconds;
        s->p[0].rec.supplyHoldMs = 500;
        s->p[0].fault = std::make_unique<FaultPlan>();
        auto* f = s->p[0].fault.get();
        f->lossByTime = true;
        f->swapEvery = swapEvery; f->swapUs = swapUs;
        if (loss > 0) f->rules.push_back({0, 11.0, seconds, 1, loss});
        make(*s, 1);
        mesh(*s, 2);
        std::array<U, 5> a{}, b{};
        s->event = [&](double t, Sim& m) {
            for (const auto& x : plan) if (t >= x.t) f->answerUs = U(x.ms * 1000);
            const auto& p = m.p[0].eng->peerStats(0);
            if (t < 15) a = {p.aooLost, p.resendAsked, p.resendCame, p.gaps, p.arrivals};
        };
        run(*s, {0, 1});
        const auto& p = s->p[0].eng->peerStats(0);
        b = {p.aooLost, p.resendAsked, p.resendCame, p.gaps, p.arrivals};
        for (std::size_t i = 0; i < b.size(); ++i) b[i] -= a[i];
        return b;  // lost, asked, came, interruptions, arrivals from 15 s on
    };
    tests["resend-spell"] = [answerRun] {
        for (const double loss : {0.05, 0.1}) {
            const auto even = answerRun(64, 4, 10, -2, loss, {{0, 1}}, 27);
            for (const double ms : {5.0, 7.0, 8.0}) {
                const auto r = answerRun(64, 4, 10, -2, loss, {{0, 1}, {12, ms}, {14, 1}}, 27);
                const std::string n = "resend-spell " + std::to_string(int(loss * 100 + .5)) + " %, " + std::to_string(int(ms)) + " ms for 2 s: ";
                std::printf("INFO %slost %llu (without it %llu), asked %llu (%llu)\n", n.c_str(), (unsigned long long)r[0], (unsigned long long)even[0], (unsigned long long)r[1], (unsigned long long)even[1]);
                expect(r[3] == 0 && r[0] * 10 <= even[0] * 13 + 60, n + "afterwards blocks are repaired as before");
            }
        }
    };
    tests["resend-again"] = [answerRun] {  // buffers with time for a second request
        for (const int aoo : {20, 30}) {
            const auto never = answerRun(64, 4, aoo, 0, 0.05, {{0, 1}}, 23);
            for (const double ms : {4.0, 8.0, 11.0, 14.0}) {
                const auto r = answerRun(64, 4, aoo, -2, 0.05, {{0, ms}}, 23);
                const std::string n = "resend-again " + std::to_string(aoo) + " ms, answers after " + std::to_string(int(ms)) + " ms: ";
                std::printf("INFO %slost %llu of %llu, asked %llu, came %llu\n", n.c_str(), (unsigned long long)r[0], (unsigned long long)never[0], (unsigned long long)r[1], (unsigned long long)r[2]);
                expect(r[3] <= never[3] && (aoo == 20 && ms > 12 ? r[0] <= never[0] : r[0] * 5 < never[0]), n + "most blocks are repaired");
            }
        }
    };
    // Out of order, nothing lost: a request then only fetches a duplicate.
    tests["resend-needless"] = [answerRun] {
        for (const U every : {U(20), U(10), U(5)}) {
            const auto r = answerRun(64, 4, 10, -2, 0, {{0, 1}}, 25, every, 5000);
            const U blocks = 10 * 750, dup = r[4] - std::min(r[4], blocks + 20);
            std::printf("INFO resend-needless every %llu: asked %llu, duplicates %llu, lost %llu\n", (unsigned long long)every, (unsigned long long)r[1], (unsigned long long)dup, (unsigned long long)r[0]);
            expect(r[0] == 0 && r[3] == 0 && dup <= blocks / 16 + 20, "resend-needless: requests that fetch only duplicates stay under 1/16 of the stream");
        }
    };
    // No interruption is not no loss: a lost block is counted apart, to the frame.
    tests["resend-zeros"] = [loadRun] {
        for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}}) {
            const auto none = loadRun(block, lead, aoo, -2, 20, 0, 0), some = loadRun(block, lead, aoo, -2, 20, 0.01, 0);
            std::printf("INFO resend-zeros %u: lost %llu blocks, zeros %.1f blocks, interruptions %llu\n", block, (unsigned long long)some.lost, double(some.zeroed) / block, (unsigned long long)some.gaps);
            expect(none.lost == 0 && none.zeroed == 0, "resend-zeros " + std::to_string(block) + ": nothing lost, no zeros");
            expect(some.gaps == 0 && some.lost > 10 && some.zeroed % block == 0 && some.zeroed / block <= some.lost && some.zeroed / block + 1 >= some.lost,
                   "resend-zeros " + std::to_string(block) + ": not interrupted, and every lost block is counted as zeros, not as played");
        }
    };
    // APR-005 with each option of APR-003 and APR-004 on and off, loss and late
    // data together: never more interruptions than without waiting. And for
    // every buffer an adaptive one (BL-013 C2) could choose; the margin
    // measurement it will go by does not take a resent block for a late one.
    const auto optionRun = [](unsigned block, unsigned aooBlocks, int resend, int off, double lateMs) {
        auto s = build(2);
        s->block = block; s->lead = block == 256 ? 2 : block == 128 ? 3 : 4; s->aooMs = int(aooBlocks * block / 48); s->resend = resend; s->noRef = true;
        s->sizes.assign(2, {block});
        s->seconds = 21;
        if (off == 1) s->slack = 0;
        if (off == 2) s->occ = 1;
        if (off == 3) s->txLate = 0;
        if (off == 4) s->refill = 0;
        s->p[0].rec.supplyHoldMs = 500;
        s->p[0].fault = std::make_unique<FaultPlan>();
        auto& f = *s->p[0].fault;
        f.lossByTime = true;
        for (double t = 11.3; lateMs > 0 && t < 21; t += 0.7) f.rules.push_back({0, t, t + lateMs / 1000, 2, 0});
        f.rules.push_back({0, 11.0, 21.0, 1, 0.05});
        make(*s, 1);
        s->p[1].dev->ppm = 60;
        mesh(*s, 2);
        run(*s, {0, 1});
        return s;
    };
    for (const unsigned block : {256u, 128u, 64u})
        tests["resend-options-" + std::to_string(block)] = [optionRun, block] {
            const unsigned blocks = block == 64 ? 6 : 3;
            for (int off = 0; off <= 4; ++off) {
                const char* names[]{"all on", "leadSlack off", "occupancy mode 1", "txLateBlocks 0", "steadyRefill off"};
                const auto a = optionRun(block, blocks, 0, off, 4), b = optionRun(block, blocks, -2, off, 4);
                const auto &x = a->p[0].eng->peerStats(0), &y = b->p[0].eng->peerStats(0);
                const std::string n = "resend-options " + std::to_string(block) + ", " + names[off] + ": ";
                std::printf("INFO %sinterruptions %llu -> %llu, lost %llu -> %llu, worst margin %.2f -> %.2f ms\n", n.c_str(), (unsigned long long)x.gaps, (unsigned long long)y.gaps,
                            (unsigned long long)x.aooLost, (unsigned long long)y.aooLost, double(x.margin.worstUs) / 1000, double(y.margin.worstUs) / 1000);
                expect(y.gaps <= x.gaps && y.aooLost <= x.aooLost, n + "no worse than without waiting");
            }
        };
    tests["resend-buffer"] = [optionRun] {
        for (const unsigned block : {128u, 64u})
            for (unsigned blocks = 1; blocks <= 8; ++blocks) {
                const auto a = optionRun(block, blocks, 0, 0, 0), b = optionRun(block, blocks, -2, 0, 0);
                const auto &x = a->p[0].eng->peerStats(0), &y = b->p[0].eng->peerStats(0);
                const std::string n = "resend-buffer " + std::to_string(block) + ", " + std::to_string(blocks) + " blocks: ";
                std::printf("INFO %sinterruptions %llu -> %llu, lost %llu -> %llu, advised %u -> %u\n", n.c_str(), (unsigned long long)x.gaps, (unsigned long long)y.gaps,
                            (unsigned long long)x.aooLost, (unsigned long long)y.aooLost, a->p[0].eng->advisedBlocks(0), b->p[0].eng->advisedBlocks(0));
                expect(y.gaps <= x.gaps && y.aooLost <= x.aooLost && y.margin.tooLate <= x.margin.tooLate && b->p[0].eng->advisedBlocks(0) <= std::max(blocks, a->p[0].eng->advisedBlocks(0)),
                       n + "no worse than without waiting, no more buffer asked for");
            }
    };
    // APR-003 (D-032): the defaults, the way back, and what must stay as it was.
    tests["defaults"] = [] {
        const P2Config d{};
        P2Config o{};
        o.previousDefaults();
        expect(d.leadSlack && d.occupancy.mode == 5 && d.txLateBlocks >= d.lead && d.steadyRefill, "defaults: leadSlack, occupancy mode 5 (APR-008), txLateBlocks up to the lead, steadyRefill (APR-004)");
        expect(d.aooResendLimit == -2 && o.aooResendLimit == -1, "defaults: lost blocks waited for until they must play (APR-005), the rule before it with previousDefaults()");
        expect(!o.leadSlack && o.occupancy.mode == 1 && o.txLateBlocks == 0 && !o.steadyRefill, "defaults: previousDefaults() turns them back");
        expect(d.block == 256 && d.lead == 2 && d.aooBufferMs == 10 && d.recovery.supplyHoldMs == 0 && !d.recovery.conceal && !d.trimStart && !d.slackPerPeer,
               "defaults: 256 frames, lead 2, AOO 10 ms, supply hold, concealment, trimStart and slackPerPeer off");
    };
    // BL-026: every other scenario presses Recover at 8 s. A user (and the
    // bridge test host) presses it within the first seconds, while the clock
    // fit is not valid yet (2 s) and AOO's resampling ratio still settles.
    // The sender has been running for 4 s when the listener opens (its socket
    // then holds a backlog), the listener recovers 1 s later. Clock offsets,
    // callback jitter and a 3 ms sender stall just after the fit becomes valid
    // must not interrupt the stream or end the output.
    tests["early-recover"] = [] {
        for (const unsigned block : {256u, 128u})
            for (const double ppm : {-100.0, 0.0, 100.0}) {
                auto s = build(2);
                s->block = block;
                s->lead = block == 256 ? 2 : 3;
                s->aooMs = block == 256 ? 10 : 5;
                s->sizes = {{block}, {block}};
                s->seconds = 12;
                s->p[0].recoverAt = 5.0;
                s->p[1].recoverAt = 4.5;
                make(*s, 1);
                mesh(*s, 2);
                s->p[1].dev->ppm = ppm;
                s->p[0].dev->jitterUs = s->p[1].dev->jitterUs = 200;
                s->p[1].dev->stalls.push_back({6.1, 3});
                bool opened = true;
                U played5 = 0;
                s->event = [&](double t, Sim& m) {
                    if (!m.p[0].opened && t >= 4) opened = m.open(0);
                    if (!played5 && t >= 5.1) played5 = m.p[0].eng->session().handedOff();
                };
                run(*s, {1});
                const auto& e = *s->p[0].eng;
                const auto a = analyse(*s, 0, {1}, sec(5.2), sec(11.5));
                const std::string name = "early-recover " + std::to_string(block) + " ppm " + std::to_string(int(ppm));
                std::printf("INFO %s: handed at 5.1 s %llu, gaps %llu, output ended %s, identified %llu of %llu\n", name.c_str(), (unsigned long long)played5,
                            (unsigned long long)e.peerStats(0).gaps.load(), outputEndName(e.session().lastOutputEnd()),
                            (unsigned long long)(a.src[0].checked - a.src[0].failed), (unsigned long long)a.src[0].checked);
                expect(opened && s->p[0].own.applied && played5 > 0, name + ": the output opens on the Recover 1 s after the device");
                expect(e.peerStats(0).gaps == 0 && e.session().lastOutputEnd() == OutputEnd::none && clean(a.src[0]),
                       name + ": the stream plays on through the first valid clock fit");
            }
    };
    // Late data the lead can absorb: off, the output ends for good; on, every
    // block plays and the delay is the same as before the interruption.
    tests["slack-hold"] = [slackRun] {
        const SlackCase cases[]{{128, 3, 5, 12, false, false, {}}, {64, 4, 5, 7, false, false, {}}, {256, 2, 10, 14, false, false, {}}};
        for (SlackCase c : cases) {
            const std::string n = "slack-hold " + std::to_string(c.block);
            const auto off = slackRun("slack-hold-off", c);
            expect(off.ends == 1 && off.why == OutputEnd::noReadySources && off.ticks == 0, n + ": off, the output ends (noReadySources), nothing waited");
            c.slack = true;
            const auto on = slackRun("slack-hold-on", c);
            expect(on.ends == 0 && on.late == 0 && on.ticks > 0 && on.expired == 0, n + ": on, the output stays open and no block is late");
            expect(clean(on.all.src[0]) && std::labs(on.after.src[0].lag - on.before.src[0].lag) <= 2, n + ": on, every block heard, delay unchanged");
        }
    };
    tests["slack-stall"] = [slackRun] {  // the sender's device
        SlackCase c{128, 3, 5, 12, true, false, {}};
        const auto off = slackRun("slack-stall-off", c);
        expect(off.ends == 1 && off.why == OutputEnd::noReadySources, "slack-stall: off, the output ends (noReadySources)");
        c.slack = true;
        const auto on = slackRun("slack-stall-on", c);
        expect(on.ends == 0 && on.late == 0 && clean(on.after.src[0]) && std::labs(on.after.src[0].lag - on.before.src[0].lag) <= 2,
               "slack-stall: on, the output stays open, heard again at the same delay");
    };
    // Beyond the lead the contract is unchanged; without faults nothing changes.
    tests["slack-limit"] = [slackRun] {
        const auto gone = slackRun("slack-limit", {128, 3, 5, 20, false, true, {}});
        expect(gone.ends == 1 && gone.why == OutputEnd::noReadySources && gone.expired >= 1, "slack-limit: 20 ms late, the output ends as without the option");
        const auto off = slackRun("slack-none-off", {128, 3, 5, 0, false, false, {}});
        const auto on = slackRun("slack-none-on", {128, 3, 5, 0, false, true, {}});
        expect(on.ends == 0 && on.late == 0 && clean(on.all.src[0]) && on.all.src[0].lag == off.all.src[0].lag && on.ticks == 0 && on.missing == off.missing,
               "slack-limit: no fault, same delay as with the option off");
        // Callbacks larger than B and not aligned to it: a waiting tick must
        // still write its block before the first callback that reads it
        // (missing frames: only those before the stream's start, as when off).
        const SlackCase uneven[]{{128, 5, 10, 18, false, true, {{192, 64, 256, 128}, {128}}},
                                 {128, 5, 10, 18, false, true, {{64, 256, 192}, {128}}},
                                 {256, 3, 10, 14, false, true, {{480}, {256}}}};
        for (SlackCase c : uneven) {
            const auto v = slackRun("slack-variable", c);
            c.ms = 0;
            c.slack = false;
            const auto base = slackRun("slack-variable-base", c);
            expect(v.ends == 0 && v.ticks > 0 && v.missing == base.missing && clean(v.all.src[0]),
                   "slack-limit: uneven callbacks (" + std::to_string(c.sizes[0][0]) + ", ...), no frame missing because of the wait");
        }
    };

    // One of two senders is held past the limit: the tick that waited for it
    // must still write the other sender's block before the first callback that
    // reads it (480-frame callbacks, B 256: up to 448 frames before the block).
    tests["slack-other"] = [] {
        U missing[2]{}, ticks = 0, expired = 0;
        for (int on = 0; on < 2; ++on) {
            auto s = build(3);
            s->lead = 3;
            s->seconds = 16;
            s->slack = on != 0;
            s->sizes = {{480}, {256}, {256}};
            s->p[0].fault = std::make_unique<FaultPlan>();
            for (double t = 11; t < 14; t += 0.5) s->p[0].fault->rules.push_back({0, t, t + 0.04, 2, 0});
            make(*s, 2);
            mesh(*s, 3);
            run(*s, {0, 1, 2});
            const auto& e = *s->p[0].eng;
            missing[on] = e.peerStats(1).framesMissing;
            ticks = e.stats().rxSlackTicks;
            expired = e.stats().rxSlackExpired;
            std::printf("INFO slack-other slack=%d: healthy slot missing frames %llu, slack ticks %llu, expired %llu, output ends %llu\n", on,
                        (unsigned long long)missing[on], (unsigned long long)ticks, (unsigned long long)expired,
                        (unsigned long long)e.session().outputEndCount(OutputEnd::noReadySources));
        }
        expect(ticks > 0 && expired > 0 && missing[1] == missing[0], "slack-other: waiting for one participant costs the other no frame");
    };

    // BL-012 B2 slackPerPeer (docs/PLAYOUT_DEADLINE.md). Three participants;
    // listener 0's network holds participant 1 for `ms` every 0.5 s, within
    // what leadSlack absorbs, and its RX worker does not run for `stall` ms at
    // the moment the held data is due.
    struct SlotCase { unsigned block, lead; int aooMs; double ms, stall; bool slack, perPeer; unsigned n; };
    struct SlotResult { U ends{}, ticks{}, expired{}, aheadMin{}, lost{}, sickLost{}, gaps{}, notPlayed{}; PerSource sick{}, second{}, healthy{}; std::size_t hash{}; };
    const auto slotRun = [](const char* what, const SlotCase& c, bool leave = false) {
        auto s = build(c.n);
        s->block = c.block;
        s->lead = c.lead;
        s->aooMs = c.aooMs;
        s->seconds = 16;
        s->slack = c.slack;
        s->perPeer = c.perPeer;
        s->wakeTimes = true;
        s->sizes.assign(c.n, {c.block});
        auto& q = s->p[0];
        if (c.ms > 0) q.fault = std::make_unique<FaultPlan>();
        for (double t = 11; t < 14; t += 0.5) {
            if (c.ms > 0) q.fault->rules.push_back({0, t, t + c.ms / 1000, 2, 0});
            // Four participants: a second one is late too, 1 ms after the
            // first (held data leaves in arrival order, so the first one waits that long as well).
            if (c.ms > 0 && c.n > 3) q.fault->rules.push_back({1, t + 0.001, t + 0.001 + c.ms / 1000, 2, 0});
            if (c.stall > 0) q.rxStalls.push_back({t + (c.ms - 1) / 1000, t + (c.ms - 1 + c.stall) / 1000});
        }
        make(*s, c.n - 1);
        mesh(*s, c.n);
        bool left = false;
        // The participant leaves while the RX worker waits for it (the owner
        // looks every 10 ms, the first time >= 11.01 s: inside the hold).
        if (leave) s->event = [&left](double t, Sim& x) { if (!left && t >= 11.01) left = x.p[0].eng->removePeer(x.slotOf[0][1]); };
        std::vector<std::size_t> all;
        for (std::size_t i = 0; i < c.n; ++i) all.push_back(i);
        run(*s, all);
        const auto& e = *q.eng;
        SlotResult r{};
        r.ends = e.session().outputEndCount(OutputEnd::noReadySources);
        r.ticks = e.stats().rxSlackTicks;
        r.expired = e.stats().rxSlackExpired;
        r.sickLost = e.peerStats(0).late;
        r.hash = hashOut(*s);
        const auto a = analyse(*s, 0, others(c.n, 0), sec(9), sec(15.5));
        r.sick = a.src[0];
        if (c.n > 2) {
            r.lost = e.peerStats(c.n - 2).late;
            r.aheadMin = e.peerStats(c.n - 2).aheadMin;
            r.gaps = e.peerStats(c.n - 2).gaps;
            r.notPlayed = e.peerStats(c.n - 2).framesMissing + e.peerStats(c.n - 2).framesHeld;
            r.healthy = a.src[c.n - 2];
            if (c.n > 3) r.second = a.src[1];
        }
        std::printf("INFO %s n=%u block=%u hold_ms=%.0f rx_stall_ms=%.0f slack=%d per_peer=%d: ends=%llu slack_ticks=%llu expired=%llu late sick=%llu healthy=%llu healthy_ahead_min=%llu healthy_gaps=%llu healthy_not_played=%llu\n", what,
                    c.n, c.block, c.ms, c.stall, int(c.slack), int(c.perPeer), (unsigned long long)r.ends, (unsigned long long)r.ticks, (unsigned long long)r.expired,
                    (unsigned long long)r.sickLost, (unsigned long long)r.lost, (unsigned long long)r.aheadMin, (unsigned long long)r.gaps, (unsigned long long)r.notPlayed);
        print(what, 0, others(c.n, 0), a);
        return r;
    };
    tests["slot-wait"] = [slotRun] {
        for (SlotCase c : {SlotCase{128, 3, 5, 11, 5, true, false, 3}, SlotCase{256, 2, 10, 12, 6, true, false, 3}, SlotCase{64, 4, 5, 8, 4, true, false, 3}}) {
            const std::string n = "slot-wait " + std::to_string(c.block);
            const auto off = slotRun("slot-wait-off", c);
            expect(off.lost > 0 && off.healthy.failed > 0 && off.ends > 0, n + ": off, waiting for one participant while the worker is late loses the other's blocks too and ends the output");
            c.perPeer = true;
            const auto on = slotRun("slot-wait-on", c);
            expect(on.ticks > 0 && on.lost == 0 && clean(on.healthy) && on.ends == 0, n + ": on, the other participant loses nothing and the output stays open");
            // Without the worker's delay: everybody is heard whole either way,
            // at the same delay; the other participant's blocks are ready earlier.
            c.stall = 0;
            const auto calm = slotRun("slot-wait-calm-on", c);
            c.perPeer = false;
            const auto base = slotRun("slot-wait-calm-off", c);
            expect(calm.ticks > 0 && calm.expired == base.expired && clean(calm.sick) && clean(calm.healthy) && calm.ends == 0, n + ": on, a late participant within the limit is heard whole");
            expect(clean(base.sick) && clean(base.healthy) && calm.sick.lag == base.sick.lag && calm.healthy.lag == base.healthy.lag, n + ": same delay as with the option off");
            expect(calm.aheadMin >= base.aheadMin + c.block, n + ": on, the other participant keeps at least one more block of margin");
        }
    };
    // Two of three senders late in overlapping holds: each waits on its own.
    tests["slot-two"] = [slotRun] {
        for (SlotCase c : {SlotCase{128, 3, 5, 9, 0, true, true, 4}, SlotCase{256, 2, 10, 12, 0, true, true, 4}}) {
            const std::string n = "slot-two " + std::to_string(c.block);
            const auto on = slotRun("slot-two-on", c);
            c.perPeer = false;
            const auto off = slotRun("slot-two-off", c);
            expect(on.ticks > off.ticks, n + ": the two wait separately");
            expect(on.ends == 0 && clean(on.sick) && clean(on.second) && clean(on.healthy), n + ": everybody is heard whole");
            expect(on.aheadMin >= off.aheadMin + c.block, n + ": the third keeps at least one more block of margin");
        }
    };
    tests["slot-same"] = [slotRun] {
        // One other participant, or nobody late: the option changes no sample.
        for (SlotCase c : {SlotCase{128, 3, 5, 12, 0, true, false, 2}, SlotCase{256, 2, 10, 14, 4, true, false, 2}, SlotCase{128, 3, 5, 20, 0, true, false, 2},
                           SlotCase{128, 3, 5, 0, 0, true, false, 3}, SlotCase{256, 2, 10, 0, 0, true, false, 4}}) {
            const auto off = slotRun("slot-same-off", c);
            c.perPeer = true;
            const auto on = slotRun("slot-same-on", c);
            expect(on.hash == off.hash && on.ends == off.ends && on.ticks == off.ticks,
                   "slot-same n=" + std::to_string(c.n) + " " + std::to_string(c.block) + ", " + std::to_string(int(c.ms)) + " ms late: the output is the same sample for sample");
        }
        // Without leadSlack the option does nothing.
        SlotCase c{128, 3, 5, 12, 5, false, false, 3};
        const auto off = slotRun("slot-same-noslack-off", c);
        c.perPeer = true;
        expect(slotRun("slot-same-noslack-on", c).hash == off.hash, "slot-same: without leadSlack nothing changes");
    };
    // Past the limit the late participant drops out and returns (then at its own
    // delay, so the correlation of the other one is disturbed: its frames are
    // counted instead, against a run without the fault).
    tests["slot-limit"] = [slotRun] {
        const auto none = slotRun("slot-limit-none", {128, 3, 5, 0, 0, true, true, 3});
        const auto gone = slotRun("slot-limit", {128, 3, 5, 40, 0, true, true, 3});
        expect(gone.expired > 0 && gone.sick.failed > 0, "slot-limit: 40 ms late, that participant is interrupted");
        expect(gone.lost == 0 && gone.gaps == 0 && gone.notPlayed == none.notPlayed && gone.aheadMin == none.aheadMin && gone.ends == 0,
               "slot-limit: every frame of the other one plays, with its whole margin");
        // It leaves while the worker waits for it.
        const auto left = slotRun("slot-leave", {128, 3, 5, 40, 0, true, true, 3}, true);
        expect(left.ticks == 1 && clean(left.healthy) && left.lost == 0 && left.ends == 0, "slot-limit: a participant that leaves while it is waited for does not disturb the other");
    };

    // BL-019: the sender's TX worker does not run for a few milliseconds every
    // 0.5 s; its device goes on. The receiver absorbs the delay (leadSlack), but
    // without txLateBlocks the blocks past their deadline carry zeros. `txLate` keeps
    // their PCM: same packets, same times, so the same delay.
    struct TxLateResult { U zeroed{}, sent{}, maxUs{}, ends{}, blocks{}, notReady{}; PerSource heard{}, after{}; std::vector<float> left; };
    struct TxLateSender { std::vector<unsigned> sizes; bool quantum; int occ; };  // sender callbacks (empty: the block), txQuantum = their gcd, occupancy mode
    const auto txLateRun = [](unsigned block, unsigned lead, double ms, unsigned txLate, bool stop = false, const TxLateSender& sender = {{}, false, -1}) {
        auto s = build(2);
        s->block = block;
        s->lead = lead;
        s->aooMs = block == 256 ? 10 : 5;
        s->seconds = 16;
        s->slack = true;
        s->txLate = int(txLate);
        s->sizes = {{block}, sender.sizes.empty() ? std::vector<unsigned>{block} : sender.sizes};
        s->pace = sender.quantum;
        s->occ = sender.occ;
        if (ms > 0)
            for (double t = 11; t < 14; t += 0.5) s->p[1].txStalls.push_back({t, t + ms / 1000});
        make(*s, 1);
        mesh(*s, 2);
        // Stop between the pull of the first late block (its approval already
        // read, its PCM copied) and the approval check before sending.
        struct StopAt { P2Engine* e; U at; bool done; } stopAt{s->p[1].eng.get(), 1000000000 + 11001000, false};
        if (stop)
            inputOf(*s->p[1].eng).setTestSeam([](void* c, int point) {
                auto& x = *static_cast<StopAt*>(c);
                if (point == 2 && !x.done && vnow >= x.at) x.done = x.e->emergencyStop();
            }, &stopAt);
        run(*s, {0, 1});
        const auto &e = *s->p[0].eng, &tx = *s->p[1].eng;
        TxLateResult r{};
        r.zeroed = tx.stats().txLate;
        r.sent = tx.stats().txLateSent;
        r.maxUs = tx.stats().txLateMaxUs;
        r.blocks = tx.stats().txBlocks;
        r.ends = e.session().outputEndCount(OutputEnd::noReadySources);
        r.notReady = e.stats().notReady;
        const auto a = analyse(*s, 0, {1}, sec(9), sec(15.5));
        r.heard = a.src[0];
        const auto c = analyse(*s, 0, {1}, sec(11.2), sec(15.5));
        r.after = c.src[0];
        r.left.assign(s->p[0].dev->left.begin(), s->p[0].dev->left.begin() + long(sec(15.5)));
        std::printf("INFO txlate block=%u stall_ms=%.1f txLateBlocks=%u stop=%d: zeroed=%llu late_sent=%llu late_max_us=%llu output_ends=%llu lag=%ld failed=%llu/%llu\n",
                    block, ms, txLate, int(stopAt.done), (unsigned long long)r.zeroed, (unsigned long long)r.sent, (unsigned long long)r.maxUs,
                    (unsigned long long)r.ends, r.heard.lag, (unsigned long long)r.heard.failed, (unsigned long long)r.heard.checked);
        return r;
    };
    tests["txlate-stall"] = [txLateRun] {
        struct { unsigned block, lead; double ms; } const cases[]{{128, 3, 7}, {64, 4, 5}, {256, 2, 12}};
        for (const auto& c : cases) {
            const std::string n = "txlate-stall " + std::to_string(c.block);
            const auto off = txLateRun(c.block, c.lead, c.ms, 0);
            expect(off.ends == 0 && off.zeroed >= 6 && off.sent == 0 && off.heard.failed > 0, n + ": off, the output stays open but late blocks are silent");
            const auto on = txLateRun(c.block, c.lead, c.ms, c.lead);
            expect(on.ends == 0 && on.zeroed == 0 && on.sent == off.zeroed && clean(on.heard), n + ": on, every block is heard");
            expect(on.heard.lag == off.heard.lag && on.blocks == off.blocks && on.maxUs == off.maxUs, n + ": on, same delay, packets and lateness");
        }
    };
    tests["txlate-limit"] = [txLateRun] {
        // Nothing late: the output is sample for sample that of the option off.
        const auto off = txLateRun(128, 3, 0, 0), on = txLateRun(128, 3, 0, 3);
        expect(clean(on.heard) && on.sent == 0 && on.zeroed == 0 && on.left == off.left, "txlate-limit: no stall, bit-identical output");
        // Beyond the bound: zeros as before; a value over `lead` is held to it.
        const auto beyond = txLateRun(128, 3, 40, 3), over = txLateRun(128, 3, 40, 1000);
        expect(beyond.zeroed > 0 && beyond.sent == 6 * 3 && beyond.maxUs > 8000, "txlate-limit: 40 ms, only the 3 newest blocks of each stall are within the lead");
        expect(over.zeroed == beyond.zeroed && over.sent == beyond.sent, "txlate-limit: the bound is never more than the lead");
        const auto one = txLateRun(128, 3, 7, 1), all = txLateRun(128, 3, 7, 3);
        expect(one.sent > 0 && one.zeroed > 0 && one.sent + one.zeroed == all.sent, "txlate-limit: a bound of one block sends only the blocks within it");
        const auto stop = txLateRun(128, 3, 7, 3, true);
        expect(all.sent > 0 && stop.maxUs > 0 && stop.sent == 0 && stop.after.checked > 100 && stop.after.failed == stop.after.checked,
               "txlate-limit: Stop between pull and send, no late block carries PCM and nothing is heard");
    };

    // The sender's callbacks vary (a DAW) or are larger than the network block,
    // without and with txQuantum, and with the full option set of APR-003
    // (leadSlack, occupancy mode 3, txLateBlocks).
    tests["txlate-variable"] = [txLateRun] {
        struct { unsigned block, lead; double ms; std::vector<unsigned> sizes; } const cases[]{
            {128, 3, 7, {96, 160, 64, 192}}, {128, 3, 7, {256}}, {256, 2, 12, {240, 272, 64, 448}}};
        for (const auto& c : cases)
            for (const bool quantum : {false, true}) {
                const TxLateSender sender{c.sizes, quantum, 3};
                const std::string n = "txlate-variable " + std::to_string(c.block) + " callbacks " + std::to_string(c.sizes[0]) + (quantum ? ",.. quantum" : ",..");
                const auto off = txLateRun(c.block, c.lead, c.ms, 0, false, sender);
                const auto on = txLateRun(c.block, c.lead, c.ms, c.lead, false, sender);
                const auto calm = txLateRun(c.block, c.lead, 0, c.lead, false, sender);
                const auto calmOff = txLateRun(c.block, c.lead, 0, 0, false, sender);
                expect(off.ends == 0 && off.zeroed > 0 && off.sent == 0, n + ": off, late blocks are zeros");
                expect(on.ends == 0 && on.zeroed == 0 && on.sent == off.zeroed && clean(on.heard), n + ": on, every block is heard");
                expect(on.heard.lag == off.heard.lag && on.blocks == off.blocks && on.maxUs == off.maxUs, n + ": on, same delay, packets and lateness");
                expect(calm.zeroed == 0 && calm.sent == 0 && clean(calm.heard) && calm.left == calmOff.left, n + ": no stall, no late block and bit-identical output");
            }
    };

    // APR-002: supplyHoldMs, two participants at 128 frames. Listener 0's only
    // sender drops out (dropped datagrams, or `held`: delivered later at once).
    struct HoldRun {
        std::unique_ptr<Sim> s;
        StreamLog log{65536};
        P2Engine& e() { return *s->p[0].eng; }
        U ends(OutputEnd w) { return e().session().outputEndCount(w); }
        U zeros(double a, double b) { U n = 0; for (U f = sec(a); f < sec(b); ++f) n += s->p[0].dev->left[f] == 0.f; return n; }
    };
    const auto holdRun = [](unsigned holdMs, std::vector<Rule> rules, double seconds, Event ev = {}) {
        auto r = std::make_unique<HoldRun>();
        r->s = build(2);
        auto& s = *r->s;
        s.block = 128;
        s.lead = 3;
        s.aooMs = 5;
        s.seconds = seconds;
        s.sizes = {{128}, {128}};
        s.p[0].rec.supplyHoldMs = holdMs;
        s.p[0].fault = std::make_unique<FaultPlan>();
        s.p[0].fault->rules = std::move(rules);
        make(s, 1);
        mesh(s, 2);
        s.p[0].eng->setStreamLog(&r->log);
        s.event = std::move(ev);
        run(s, {0, 1});
        const auto& x = r->e().session();
        std::printf("INFO hold=%u: holds %llu, held %.1f ms, ends no_ready %llu stopped %llu fault %llu, last end %s at %.4f s\n", holdMs,
                    (unsigned long long)x.supplyHolds(), double(x.supplyHeldFrames()) / 48, (unsigned long long)r->ends(OutputEnd::noReadySources),
                    (unsigned long long)r->ends(OutputEnd::stopped), (unsigned long long)r->ends(OutputEnd::fault), outputEndName(x.lastOutputEnd()),
                    double(x.lastOutputEndUs() - s.t0) / 1e6);
        return r;
    };
    tests["hold-return"] = [holdRun] {
        // No fault: the option changes no sample, so no latency either.
        const auto a = holdRun(0, {}, 16), b = holdRun(500, {}, 16);
        expect(a->s->p[0].dev->left == b->s->p[0].dev->left && b->e().session().supplyHolds() == 0, "hold-return: no outage, bit-identical output");
        for (const double ms : {20.0, 300.0}) {
            const std::string n = "hold-return " + std::to_string(int(ms)) + " ms";
            const auto r = holdRun(500, {{0, 11.0, 11.0 + ms / 1000, 1, 0}}, 16);
            const auto& x = r->e().session();
            expect(r->ends(OutputEnd::noReadySources) == 0 && x.supplyHolds() == 1 && !x.supplyHeld(), n + ": one hold, the output never locked");
            expect(double(x.supplyHeldFrames()) / 48 <= ms + 20, n + ": plays again within 20 ms of the supply");
            const auto before = analyse(*r->s, 0, {1}, sec(9), sec(10.9)), after = analyse(*r->s, 0, {1}, sec(11.0 + ms / 1000 + 0.1), sec(15.5));
            print("hold-before", 0, {1}, before);
            print("hold-after", 0, {1}, after);
            expect(clean(before.src[0]) && clean(after.src[0]) && after.src[0].lag <= before.src[0].lag + 2 && after.src[0].lag >= before.src[0].lag - 256,
                   n + ": heard again without Recover, delay not grown (at most two blocks less: AOO's queue restarts at its nominal depth)");
            // The return: a fade-in from silence, never above ramp x level.
            const auto& o = r->s->p[0].dev->left;
            U z = 0, last = 0;
            for (U f = sec(11.0); f < sec(11.5); ++f) { z = o[f] == 0.f ? z + 1 : 0; if (z >= 128) last = f; }
            bool smooth = last > 0;
            for (U i = 0; i < 64; ++i) smooth &= std::fabs(o[last + 1 + i]) <= 0.05f * float(i + 1) / 64.f + 1e-4f;
            expect(smooth && r->s->p[0].dev->overCeiling == 0, n + ": returns with a fade-in, output within the ceiling");
        }
    };
    tests["hold-old"] = [holdRun] {  // 300 ms of datagrams delivered at once: none of it is played late
        const auto r = holdRun(500, {{0, 11.0, 11.3, 2, 0}}, 16);
        const auto before = analyse(*r->s, 0, {1}, sec(9), sec(10.9)), after = analyse(*r->s, 0, {1}, sec(11.4), sec(15.5));
        expect(r->ends(OutputEnd::noReadySources) == 0 && clean(after.src[0]) && after.src[0].lag - before.src[0].lag <= 2,
               "hold-old: the backlog of the outage is not played, the delay has not grown");
        // The first PCM heard on the return is already at a delay not above the old one.
        const auto& o = r->s->p[0].dev->left;
        U back = sec(11.05);
        while (back < sec(11.5) && o[back] == 0.f) ++back;
        const auto mid = analyse(*r->s, 0, {1}, back + 256, back + 256 + 4096);
        expect(back > sec(11.29) && mid.src[0].lag >= 0 && mid.src[0].failed == 0 && mid.src[0].lag - before.src[0].lag <= 2,
               "hold-old: silent until the stream is back, and the first PCM heard is current");
    };
    tests["hold-timeout"] = [holdRun] {
        U handed = 0;
        const auto r = holdRun(500, {{0, 11.0, 11.8, 1, 0}}, 18, [&](double t, Sim& m) {
            if (!handed && t >= 13.5) { handed = m.p[0].eng->session().handedOff(); m.p[0].own.recover(); }
        });
        const auto& x = r->e().session();
        const double heldMs = double(x.supplyHeldFrames()) / 48;
        expect(r->ends(OutputEnd::noReadySources) == 1 && x.supplyHolds() == 1 && heldMs <= 500 && heldMs > 497, "hold-timeout: locks after 500 ms, never more");
        expect(r->zeros(11.6, 13.5) == sec(13.5) - sec(11.6), "hold-timeout: the stream is back at 11.8 s, the output stays locked");
        const auto after = analyse(*r->s, 0, {1}, sec(14), sec(17.5));
        expect(handed && r->s->p[0].own.applied && clean(after.src[0]), "hold-timeout: heard again after the explicit Recover");
    };
    tests["hold-repeat"] = [holdRun] {
        std::vector<Rule> bad, rare;
        for (double t = 11; t < 17; t += 0.25) bad.push_back({0, t, t + 0.08, 1, 0});
        for (double t = 11; t < 17; t += 1.0) rare.push_back({0, t, t + 0.02, 1, 0});
        const auto r = holdRun(500, bad, 18);
        const auto& x = r->e().session();
        const double endS = double(x.lastOutputEndUs() - r->s->t0) / 1e6, heldMs = double(x.supplyHeldFrames()) / 48;
        expect(r->ends(OutputEnd::noReadySources) == 1 && x.supplyHolds() > 2 && heldMs <= 500 + (endS - 11) * 100 && endS < 14.5,
               "hold-repeat: 80 ms outages every 250 ms use the shared budget up, the output locks");
        expect(r->zeros(endS + 0.01, 17.9) == sec(17.9) - sec(endS + 0.01), "hold-repeat: and stays locked although the stream keeps returning");
        const auto q = holdRun(500, rare, 18);
        const auto after = analyse(*q->s, 0, {1}, sec(16.2), sec(17.5));
        print("hold-rare", 0, {1}, after);
        expect(q->ends(OutputEnd::noReadySources) == 0 && q->e().session().supplyHolds() == 6 && clean(after.src[0]),
               "hold-repeat: a short outage once a second never uses it up");
    };
    tests["hold-stop"] = [holdRun] {
        bool wasHeld = false, done = false;
        const auto r = holdRun(500, {{0, 11.0, 11.3, 1, 0}}, 16, [&](double t, Sim& m) {
            if (!done && t >= 11.15) { done = true; wasHeld = m.p[0].eng->session().supplyHeld(); m.p[0].eng->emergencyStop(); }
        });
        expect(wasHeld && r->e().peerStream(0) == StreamState::playing && !r->e().session().supplyHeld(), "hold-stop: Stop while held, the stream returns later");
        expect(r->zeros(11.15, 15.9) == sec(15.9) - sec(11.15) && r->ends(OutputEnd::noReadySources) + r->ends(OutputEnd::stopped) == 1,
               "hold-stop: the output stays silent, nothing resumes by itself");
    };
    tests["hold-fault"] = [holdRun] {
        bool wasHeld = false, done = false;
        const auto r = holdRun(500, {{0, 11.0, 11.3, 1, 0}}, 16, [&](double t, Sim& m) {
            if (!done && t >= 11.15) { done = true; wasHeld = m.p[0].eng->session().supplyHeld(); m.p[0].dev->fail(); }
        });
        expect(wasHeld && r->e().session().state() == DeviceState::faulted && r->ends(OutputEnd::fault) == 1 && !r->e().session().supplyHeld(),
               "hold-fault: a device fault while held closes the device");
        const auto& o = r->s->p[0].dev->left;
        U nz = 0;
        for (U f = sec(11.15); f < o.size(); ++f) nz += o[f] != 0.f;
        expect(nz == 0, "hold-fault: nothing is heard after it");
    };
    tests["hold-leave"] = [holdRun] {  // removed on purpose: not a brief outage
        bool done = false;
        const auto r = holdRun(500, {}, 13, [&](double t, Sim& m) {
            if (!done && t >= 11) { done = true; m.p[0].eng->removePeer(0); }
        });
        expect(r->ends(OutputEnd::noReadySources) == 1 && r->e().session().supplyHolds() == 0, "hold-leave: a removed participant locks at once, as before");
    };

    // Three participants: 1's stream ended a second ago but it is still in its
    // slot; 2, the only one heard, is removed. That is not a brief outage.
    tests["hold-stale"] = [] {
        auto s = build(3);
        s->seconds = 14;
        s->p[0].rec.supplyHoldMs = 500;
        s->p[0].fault = std::make_unique<FaultPlan>();
        s->p[0].fault->rules.push_back({0, 10.5, 14.0, 1, 0});
        make(*s, 2);
        mesh(*s, 3);
        bool done = false;
        s->event = [&](double t, Sim& m) { if (!done && t >= 11.5) { done = true; m.p[0].eng->removePeer(1); } };
        run(*s, {0, 1, 2});
        const auto& x = s->p[0].eng->session();
        const double endS = double(x.lastOutputEndUs() - s->t0) / 1e6;
        std::printf("INFO hold-stale: holds %llu, output ended %s at %.4f s\n", (unsigned long long)x.supplyHolds(), outputEndName(x.lastOutputEnd()), endS);
        expect(x.supplyHolds() == 0 && x.lastOutputEnd() == OutputEnd::noReadySources && endS < 11.52, "hold-stale: locks at once");
    };

    // BL-010 R1 (docs/RECOVERY_BL010.md): injected faults on the way to
    // listener 0, whose only sender is participant 1, supplyHoldMs off and on.
    // Off: a gap in the output ends it until Recover. On: every one of these
    // is over within the budget and goes by without the user. The interruption
    // log (P2Engine::takeOutage) must tell the same story as the output.
    struct Inject {
        std::string name;
        std::vector<Rule> rules;                         // datagrams (FaultPlan)
        std::vector<std::pair<double, double>> tx, rx;   // the sender's TX worker, the listener's RX worker
        std::vector<ManualDevice::Stall> dev;            // the sender's device
        Shortage why{};
        bool again{};                                    // more than one interruption
    };
    struct Recovered {
        std::unique_ptr<Sim> s;
        std::vector<Outage> heard;  // interruptions of the open output, from 10.5 s on
        U ends{}, held{}, holds{}, longest{}, lasting{};
        long lag0{}, lag1{};
        bool clean{};
    };
    const auto recoverRun = [](unsigned block, const Inject& f, unsigned hold, double seconds = 20, Event ev = {}, unsigned peers = 2, unsigned sender = 0, double recoverAt = 8) {
        Recovered r;
        r.s = build(peers);
        auto& s = *r.s;
        s.block = block;
        s.lead = block == 256 ? 2 : block == 128 ? 3 : 4;
        s.aooMs = block == 256 ? 10 : 5;
        s.seconds = seconds;
        s.sizes.assign(peers, {block});
        if (sender) s.sizes[1] = {sender};
        s.p[0].recoverAt = recoverAt;
        s.p[0].rec.supplyHoldMs = hold;
        s.p[0].fault = std::make_unique<FaultPlan>();
        s.p[0].fault->rules = f.rules;
        s.p[0].rxStalls = f.rx;
        s.p[1].txStalls = f.tx;
        make(s, peers - 1);
        s.p[1].dev->stalls = f.dev;
        mesh(s, peers);
        s.event = std::move(ev);
        std::vector<std::size_t> all(peers);
        for (std::size_t i = 0; i < peers; ++i) all[i] = i;
        run(s, all);
        auto& e = *s.p[0].eng;
        r.ends = e.session().outputEndCount(OutputEnd::noReadySources);
        r.held = e.session().supplyHeldFrames();
        r.holds = e.session().supplyHolds();
        e.close();  // the owner's order: close, then the rest of the log
        s.p[0].own.tick();
        for (const auto& o : s.p[0].own.outages)
            if (o.heard && o.from >= sec(10.5)) {
                r.heard.push_back(o);
                r.longest = std::max(r.longest, o.frames);
                r.lasting += o.lasting();
            }
        const auto who = others(peers, 0);  // participant 1 first
        if (recoverAt < 9) r.lag0 = analyse(s, 0, who, sec(9), sec(10.9)).src[0].lag;
        const auto a = analyse(s, 0, who, sec(seconds - 2.5), sec(seconds - 0.5));
        r.lag1 = a.src[0].lag;
        r.clean = true;
        for (const auto& x : a.src) r.clean &= clean(x);
        return r;
    };
    const auto injections = [] {
        std::vector<Inject> v;
        const auto at = [](double ms) { return std::pair<double, double>{11.0, 11.0 + ms / 1000}; };
        v.push_back({"none", {}, {}, {}, {}, {}, false});
        // CI 51675864682: the sender stopped for 13.5 ms, the listener was silent for 28 s.
        for (const double ms : {13.5, 22.0, 30.0}) v.push_back({"sender worker " + std::to_string(int(ms)) + " ms", {}, {at(ms)}, {}, {}, {}, false});
        for (const double ms : {13.5, 19.0}) v.push_back({"sender device " + std::to_string(int(ms)) + " ms", {}, {}, {}, {{11.0, ms}}, {}, false});
        for (const double ms : {20.0, 40.0, 300.0}) v.push_back({"own worker " + std::to_string(int(ms)) + " ms", {}, {}, {at(ms)}, {}, Shortage::notWritten, false});
        for (const double ms : {20.0, 200.0}) v.push_back({"loss " + std::to_string(int(ms)) + " ms", {{0, 11.0, 11.0 + ms / 1000, 1, 0}}, {}, {}, {}, {}, false});
        for (const double ms : {20.0, 40.0, 200.0}) v.push_back({"late " + std::to_string(int(ms)) + " ms", {{0, 11.0, 11.0 + ms / 1000, 2, 0}}, {}, {}, {}, {}, false});
        Inject rep{"loss 20 ms every 0.4 s", {}, {}, {}, {}, {}, true};
        for (double t = 11; t < 16; t += 0.4) rep.rules.push_back({0, t, t + 0.02, 1, 0});
        v.push_back(rep);
        return v;
    };
    const auto irregular = [](U seed, double ms) {  // up to `ms` late, 0.1 to 1 s apart
        Inject f{"irregular, up to " + std::to_string(int(ms)) + " ms late, " + std::to_string(seed), {}, {}, {}, {}, {}, true};
        std::minstd_rand rnd{unsigned(seed)};
        const auto u = [&] { return double(rnd() - 1) / double(std::minstd_rand::max()); };
        for (double t = 11; t < 17; t += 0.1 + 0.9 * u()) f.rules.push_back({0, t, t + ms * u() / 1000, 2, 0});
        return f;
    };
    const auto judge = [recoverRun](unsigned block, const Inject& f) {
        const auto off = recoverRun(block, f, 0);
        auto on = recoverRun(block, f, 500);
        const std::string n = "recover " + std::to_string(block) + ", " + f.name + ": ";
        U silent = 0, wrong = 0;
        bool went = true;
        for (const auto& o : on.heard) { silent += o.silent; went &= o.recovered(); wrong += o.why != f.why; }
        std::printf("INFO %soff: ends %llu | on: interruptions %zu (%s), longest %.1f ms, silent %.1f ms, lag %ld -> %ld\n", n.c_str(), (unsigned long long)off.ends,
                    on.heard.size(), on.heard.empty() ? "-" : shortageName(on.heard[0].why), double(on.longest) / 48, double(on.held) / 48, on.lag0, on.lag1);
        expect(on.ends == 0 && went && on.clean, n + "on: goes on without Recover, every block heard afterwards");
        expect(on.heard.size() == on.holds && silent == on.held && wrong == 0, n + "on: the log has each interruption, its silence and its cause");
        const auto& a = off.s->p[0].dev->left;
        const auto& b = on.s->p[0].dev->left;
        if (on.holds) {
            expect(off.ends == 1 && off.lasting == 1 && off.heard.size() == 1 && off.heard[0].end == OutputEnd::noReadySources && off.heard[0].from == on.heard[0].from,
                   n + "off: the first interruption ends the output for good, and is logged as lasting");
            const auto to = std::ptrdiff_t(on.heard[0].from);
            expect(std::equal(a.begin(), a.begin() + to, b.begin()), n + "bit-identical up to it");
        } else {
            expect(off.ends == 0 && off.heard.empty() && a == b, n + "no interruption, bit-identical output");
        }
        if (!f.again) expect(on.lag1 <= on.lag0 + 2 && on.heard.size() <= 1, n + "on: one interruption at most, delay not grown");
        expect(on.s->p[0].dev->overCeiling == 0, n + "output within the ceiling");
        return on;
    };
    for (const unsigned block : {256u, 128u, 64u})
        tests["recover-" + std::to_string(block)] = [judge, injections, block] {
            U met = 0;
            for (const auto& f : injections()) met += judge(block, f).holds > 0;
            expect(met >= 9, "recover: the faults do interrupt the output");
        };
    // The irregular late data that locked 8 of 8 runs (START_TRIM.md 6.5) and
    // more. While interruptions follow each other within 1.5 s, the late data
    // stays queued as delay (the margin is the business of BL-013): bounded here.
    for (const unsigned block : {256u, 128u, 64u})
        tests["recover-irregular-" + std::to_string(block)] = [judge, irregular, block] {
            U met = 0;
            for (U seed = 1; seed <= 8; ++seed) {
                const auto r = judge(block, irregular(seed, block == 256 ? 24 : block == 128 ? 24 : 16));
                met += r.holds > 0;
                expect(r.lag1 <= r.lag0 + long(sec(0.0267)) + 2, "recover-irregular: the delay left behind is not more than the late data");
            }
            expect(met >= 6, "recover-irregular: the faults do interrupt the output");
        };
    // A burst that must be dropped is dropped at once, not after a resync
    // spent on it: 32 ms of silence, 48 ms with the drop at its end.
    tests["recover-burst"] = [recoverRun] {
        const auto r = recoverRun(256, {"", {{0, 11.0, 11.02, 2, 0}}, {}, {}, {}, {}, false}, 500);
        const U drops = r.s->p[0].eng->peerStats(0).excessDrops;
        std::printf("INFO recover-burst: %.1f ms, bursts dropped %llu\n", double(r.longest) / 48, (unsigned long long)drops);
        expect(r.heard.size() == 1 && r.clean && r.lag1 <= r.lag0 + 2 && drops == 1, "recover-burst: the burst is dropped, the delay is as before");
        expect(r.longest <= sec(0.040), "recover-burst: one resync of silence, not two");
    };
    // A sender whose callbacks span several network blocks delivers a burst in
    // every period. That is its normal arrival and must not keep it out.
    tests["recover-callbacks"] = [recoverRun] {
        struct { unsigned block, sender; } const sizes[]{{64, 256}, {128, 512}, {256, 480}};
        for (const auto& c : sizes)
            for (const unsigned peers : {2u, 3u})
                for (const int mode : {1, 2}) {
                    const auto r = recoverRun(c.block, {"", {{0, 11.0, 11.04, mode, 0}}, {}, {}, {}, {}, false}, 500, 15, {}, peers, c.sender);
                    U out = 0;
                    bool back = !r.heard.empty();
                    for (const auto& o : r.heard) if (o.slot == 0) { out = std::max(out, o.frames); back &= o.recovered(); }
                    const std::string n = "recover-callbacks " + std::to_string(c.sender) + " on " + std::to_string(c.block) + ", " + std::to_string(peers) + " peers, " + (mode == 1 ? "lost" : "late") + ": ";
                    std::printf("INFO %sout %.1f ms, %zu logged, drops %llu\n", n.c_str(), double(out) / 48, r.heard.size(), (unsigned long long)r.s->p[0].eng->peerStats(0).excessDrops.load());
                    expect(r.ends == 0 && back && r.clean && out <= sec(0.1), n + "back by itself within 100 ms");
                }
    };
    // How an interruption ends when it does not simply pass. None of these
    // opens the output again, whatever the stream does afterwards.
    tests["recover-ends"] = [recoverRun] {
        const auto silentAfter = [](const Recovered& r, double t) {
            const auto& o = r.s->p[0].dev->left;
            for (U f = sec(t); f < o.size(); ++f) if (o[f] != 0.f) return false;
            return o.size() > sec(t);
        };
        const Inject shortOne{"", {{0, 11.0, 11.3, 1, 0}}, {}, {}, {}, {}, false};
        const auto once = [](double when, std::function<void(Sim&)> what) {
            return [=, done = false](double t, Sim& m) mutable { if (!done && t >= when) { done = true; what(m); } };
        };
        const auto check = [&](const char* n, const Recovered& r, Outage::Result res, OutputEnd end, double ms) {
            const bool one = r.heard.size() == 1;
            const auto o = one ? r.heard[0] : Outage{};
            std::printf("INFO recover-ends %s: %zu logged, %s, %s, %.1f ms\n", n, r.heard.size(), outageResultName(o.result), outputEndName(o.end), double(o.frames) / 48);
            expect(one && o.result == res && o.end == end && std::fabs(double(o.frames) / 48 - ms) <= 15 && !o.recovered(), std::string("recover-ends: ") + n);
        };
        const auto out = recoverRun(128, {"", {{0, 11.0, 11.8, 1, 0}}, {}, {}, {}, {}, false}, 500, 14);
        check("budget used up", out, Outage::Result::locked, OutputEnd::noReadySources, 500);
        expect(silentAfter(out, 11.6), "recover-ends: the stream is back at 11.8 s, the output stays locked");
        const auto stop = recoverRun(128, shortOne, 500, 14, once(11.15, [](Sim& m) { m.p[0].eng->emergencyStop(); }));
        check("Stop", stop, Outage::Result::locked, OutputEnd::stopped, 140);
        expect(silentAfter(stop, 11.02), "recover-ends: Stop, silent for good");
        const auto fault = recoverRun(128, shortOne, 500, 14, once(11.15, [](Sim& m) { m.p[0].dev->fail(); }));
        check("device fault", fault, Outage::Result::locked, OutputEnd::fault, 140);
        const auto closed = recoverRun(128, shortOne, 500, 11.15);
        check("device closed", closed, Outage::Result::closed, OutputEnd::none, 140);
        // Beside another participant: the output stays open, no silence.
        const auto left = recoverRun(128, shortOne, 500, 14, once(11.15, [](Sim& m) { m.p[0].eng->removePeer(0); }), 3);
        check("participant removed", left, Outage::Result::left, OutputEnd::none, 140);
        expect(left.ends == 0 && left.held == 0 && left.heard.size() == 1 && left.heard[0].silent == 0, "recover-ends: removed, the other one played on");
    };
    // What was not heard is not counted: out before the output opened, and out
    // across a Stop and the Recover after it.
    tests["recover-unheard"] = [recoverRun] {
        const auto early = recoverRun(256, {"", {{0, 10.0, 12.1, 1, 0}}, {}, {}, {}, {}, false}, 500, 16, {}, 3, 0, 12.0);
        expect(early.heard.size() == 1 && early.heard[0].recovered() && early.heard[0].from >= sec(11.99) && early.heard[0].frames < sec(0.2),
               "recover-unheard: out since 10 s, the output opened at 12 s: counted from there");
        int step = 0;
        const auto again = recoverRun(256, {"", {{0, 11.0, 13.0, 1, 0}}, {}, {}, {}, {}, false}, 500, 16, [&](double t, Sim& m) {
            if (step == 0 && t >= 11.2) { step = 1; m.p[0].eng->emergencyStop(); }
            if (step == 1 && t >= 11.5) { step = 2; m.p[0].own.recover(); }
        }, 3);
        const auto& h = again.heard;
        const bool two = h.size() == 2;
        if (two) std::printf("INFO recover-unheard: %.1f ms %s, then %.1f ms %s\n", double(h[0].frames) / 48, outputEndName(h[0].end), double(h[1].frames) / 48, outageResultName(h[1].result));
        expect(two && h[0].lasting() && h[0].end == OutputEnd::stopped && h[1].recovered() && h[1].from >= sec(11.49) && h[1].from + h[1].frames >= sec(12.99) &&
                   h[1].from + h[1].frames <= sec(13.1), "recover-unheard: still out after Stop and Recover: a second entry until it is back");
    };
    // Three participants: one out beside another that plays, and a stall of
    // the listener's own RX worker, which takes both away.
    tests["recover-three"] = [recoverRun] {
        for (const unsigned hold : {0u, 500u}) {
            const auto one = recoverRun(256, {"", {{0, 11.0, 11.05, 1, 0}}, {}, {}, {}, {}, false}, hold, 16, {}, 3);
            expect(one.ends == 0 && one.held == 0 && one.heard.size() == 1 && one.heard[0].slot == 0 && one.heard[0].silent == 0 && one.heard[0].recovered(),
                   "recover-three: one participant out, logged, no silence, no hold");
            // 1 may come back at another delay: it is searched again there, or its
            // mistimed reference would be counted against 2.
            const auto a = analyse(*one.s, 0, {1, 2}, sec(10.5), sec(15), 0, true);
            print("recover-three", 0, {1, 2}, a);
            const auto& st = one.s->p[0].eng->peerStats(1);
            std::printf("INFO recover-three: participant 2 gaps %llu, output ends %llu\n", (unsigned long long)st.gaps.load(), (unsigned long long)one.ends);
            expect(clean(a.src[1]) && a.src[1].lag == analyse(*one.s, 0, {1, 2}, sec(9), sec(10.9)).src[1].lag, "recover-three: the other one is heard throughout, at the same delay");
        }
        const auto both = recoverRun(256, {"", {}, {}, {{11.0, 11.05}}, {}, Shortage::notWritten, false}, 500, 16, {}, 3);
        expect(both.ends == 0 && both.holds == 1 && both.heard.size() == 2 && both.clean,
               "recover-three: the own worker stalls, both are back without Recover");
        for (const auto& o : both.heard) expect(o.why == Shortage::notWritten && o.recovered() && o.silent > 0, "recover-three: logged as the own worker's delay");
    };
    tests["recover-log"] = [] {
        OutageLog log;
        Outage o{};
        for (U i = 0; i < OutageLog::size + 10; ++i) { o.from = i; log.add(o); }
        U n = 0;
        bool order = true;
        while (log.take(o)) order &= o.from == n++;
        expect(n == OutageLog::size && log.lost() == 10 && order, "recover-log: a full log keeps the oldest and counts the rest");
        o.from = 7;
        log.add(o);
        expect(log.take(o) && o.from == 7 && !log.take(o), "recover-log: goes on after it was read");
    };

    // BL-013 C1 (docs/ADAPTIVE_BL013.md): the measured margin against what
    // really happens. Two participants, faults on the way to listener 0.
    struct Net {
        std::vector<Rule> rules;
        std::vector<std::pair<double, double>> rx;  // the listener's own RX worker
        U swapEvery{}, swapUs{};
        double ppm{};       // the sender's device
        bool wakeTimes{};   // the worker looks only when it asked to, as the real one
        bool slack{true};
        unsigned sender{};  // its callback size (0: the block)
    };
    struct Margin {
        std::unique_ptr<Sim> s;
        const MarginStats& m() const { return s->p[0].eng->peerStats(0).margin; }
        U gaps() const { return s->p[0].eng->peerStats(0).gaps; }
        unsigned advised() const { return s->p[0].eng->advisedBlocks(0); }
    };
    const auto marginRun = [](unsigned block, unsigned aooBlocks, const Net& f, double seconds = 14) {
        Margin r;
        r.s = build(2);
        auto& s = *r.s;
        s.noRef = true;
        s.block = block;
        s.lead = block == 256 ? 2 : block == 128 ? 3 : 4;
        s.aooMs = int(aooBlocks * block / 48);
        s.seconds = seconds;
        s.slack = f.slack;
        s.wakeTimes = f.wakeTimes;
        s.sizes = {{block}, {f.sender ? f.sender : block}};
        s.p[0].fault = std::make_unique<FaultPlan>();
        s.p[0].fault->rules = f.rules;
        s.p[0].fault->swapEvery = f.swapEvery;
        s.p[0].fault->swapUs = f.swapUs;
        s.p[0].rxStalls = f.rx;
        make(s, 1);
        s.p[1].dev->ppm = f.ppm;
        mesh(s, 2);
        run(s, {0, 1});
        return r;
    };
    const auto usual = [](unsigned block) { return block == 256 ? 2u : block == 128 ? 2u : 4u; };  // 10, 5, 5 ms
    // Data held up once for longer and longer: measured as too late exactly in
    // the runs in which the stream is interrupted.
    for (const unsigned block : {256u, 128u, 64u})
        tests["margin-hold-" + std::to_string(block)] = [marginRun, usual, block] {
            for (const bool slack : {true, false}) {
                U broke = 0, agreed = 0, runs = 0;
                double last = 0, first = 0;
                for (double ms = 3; ms <= 22; ms += 2.3) {  // finer and longer: ADAPTIVE_BL013.md 3
                    Net f;
                    f.rules = {{0, 11.0, 11.0 + ms / 1000, 2, 0}};
                    f.slack = slack;
                    const auto r = marginRun(block, usual(block), f, 13);
                    // Within 0.1 ms of the edge (the simulation steps by 0.05 ms) either may come first.
                    const bool gap = r.gaps() > 0, late = std::llabs(r.m().worstUs) < 100 ? gap : r.m().tooLate > 0;
                    ++runs;
                    agreed += gap == late;
                    broke += gap;
                    if (gap != late) std::printf("INFO margin-hold: %.1f ms: gaps %llu, worst %.2f ms\n", ms, (unsigned long long)r.gaps(), double(r.m().worstUs) / 1000);
                    if (!gap) last = ms; else if (first == 0) first = ms;
                }
                std::printf("INFO margin-hold %u slack %d: %llu runs, %llu interrupted, held %.1f ms goes by, %.1f ms does not\n", block, int(slack), (unsigned long long)runs,
                            (unsigned long long)broke, last, first);
                expect(agreed == runs && broke >= 2 && runs - broke >= 2, "margin-hold " + std::to_string(block) + (slack ? "" : ", no slack") + ": too late if and only if interrupted");
            }
        };
    // A block of buffer more is a period of margin more.
    tests["margin-buffer"] = [marginRun] {
        for (const unsigned block : {256u, 128u, 64u}) {
            double before = 0;
            for (unsigned b = 3; b <= 7; ++b) {  // below: at 64 a start surplus of one block (START_TRIM.md)
                const auto r = marginRun(block, b, {}, 12);
                const double worst = double(r.m().worstUs) / 1000;
                expect(r.gaps() == 0 && (b == 3 || std::fabs(worst - before - block / 48.0) < 0.1),
                       "margin-buffer " + std::to_string(block) + ", " + std::to_string(b) + " blocks: worst " + std::to_string(worst) + " ms");
                before = worst;
            }
        }
    };
    // The advised buffer against the same irregular line: enough, and with one
    // block less (in one of the runs two) it is not.
    for (const unsigned block : {256u, 128u, 64u})
        tests["margin-advice-" + std::to_string(block)] = [marginRun, usual, block] {
            U more = 0, less = 0, exact = 0;
            for (U seed = 1; seed <= 6; ++seed) {
                Net f;
                std::minstd_rand rnd{unsigned(seed)};
                const auto u = [&] { return double(rnd() - 1) / double(std::minstd_rand::max()); };
                const double ms = seed <= 4 ? 28 : 8;  // seeds 7 and 8: as 5 and 6
                for (double t = 11; t < 27; t += 0.1 + 0.9 * u()) f.rules.push_back({0, t, t + ms * u() / 1000, 2, 0});
                const auto r = marginRun(block, usual(block), f, 28);
                const unsigned a = r.advised();
                more += a > usual(block);
                less += a < usual(block);
                const auto with = marginRun(block, a, f, 28);
                const std::string n = "margin-advice " + std::to_string(block) + ", " + std::to_string(int(ms)) + " ms, " + std::to_string(seed) + ": ";
                std::printf("INFO %sworst %.2f ms, %u -> %u blocks, gaps %llu -> %llu", n.c_str(), double(r.m().worstUs) / 1000, usual(block), a, (unsigned long long)r.gaps(), (unsigned long long)with.gaps());
                std::printf("\n");
                expect(with.gaps() == 0, n + "no interruption with the advised buffer");
                if (a > usual(block)) {
                    const bool one = marginRun(block, a - 1, f, 28).gaps() > 0;
                    exact += one;
                    expect(one || marginRun(block, a - 2, f, 28).gaps() > 0, n + "at most one block more than needed");
                }
            }
            expect(more == 4 && exact >= 3 && less == 2, "margin-advice: more for the four rough lines (to the block), less for the two easy ones");
            std::printf("INFO margin-advice %u: more in %llu, less in %llu of 6\n", block, (unsigned long long)more, (unsigned long long)less);
        };
    // What is not the sender's lateness is not measured as such.
    for (const unsigned block : {256u, 128u, 64u})
        tests["margin-other-" + std::to_string(block)] = [marginRun, usual, block] {
            const std::string n = "margin-other " + std::to_string(block) + ": ";
            const double T = block / 48.0;
            const auto show = [&](const char* what, const Margin& r) {
                const auto& m = r.m();
                std::printf("INFO %s%s: worst %.2f ms, blocks %llu, too late %llu, behind %llu, unsure %llu, seconds %llu, gaps %llu, advised %u\n", n.c_str(), what, double(m.worstUs) / 1000,
                            (unsigned long long)m.blocks, (unsigned long long)m.tooLate, (unsigned long long)m.behind, (unsigned long long)m.unsure, (unsigned long long)m.seconds,
                            (unsigned long long)r.gaps(), r.advised());
            };
            const auto quiet = marginRun(block, usual(block), {}, 24);
            show("quiet", quiet);
            const double base = double(quiet.m().worstUs);
            expect(quiet.gaps() == 0 && quiet.m().tooLate == 0 && quiet.m().seconds >= 20 && quiet.m().blocks > 20 * 48000 / block, n + "quiet: every block measured, none late");
            Net f;
            f.rules = {{0, 5, 24, 1, 0.05}};
            const auto loss = marginRun(block, usual(block), f, 24);
            show("5 % loss", loss);
            expect(loss.m().tooLate == 0 && loss.advised() <= usual(block), n + "loss is not lateness");
            f = {};
            f.rules = {{0, 11.0, 13.5, 1, 0}, {0, 16.0, 16.05, 1, 0}};  // longer than the seconds it compares
            const auto away = marginRun(block, usual(block), f, 24);
            show("2.5 s and 50 ms lost", away);
            expect(away.gaps() >= 2 && away.m().tooLate == 0 && away.advised() <= usual(block), n + "nor is a long outage");
            f = {};
            f.rx = {{11.0, 11.04}};
            const auto own = marginRun(block, usual(block), f, 24);
            show("own worker 40 ms", own);
            expect(own.gaps() + own.m().unsure > 0 && own.m().tooLate == 0, n + "the own worker's delay is not the sender's");
            f = {};
            f.wakeTimes = true;
            const auto real = marginRun(block, usual(block), f, 24);
            show("looking only at ticks", real);
            expect(real.m().tooLate == 0 && real.m().unsure == 0 && real.m().worstUs <= base + 100 && real.m().worstUs >= base - T * 1000 - 600,
                   n + "seen only at the ticks: at most a block pessimistic");
            f = {};
            f.sender = 2 * block;
            const auto big = marginRun(block, usual(block), f, 24);
            show("sender callback 2 blocks", big);
            expect(big.m().tooLate == 0 || big.gaps() > 0, n + "a larger sender callback");
            f = {};
            f.ppm = 100;
            const auto drift = marginRun(block, usual(block), f, 24);
            show("sender +100 ppm", drift);
            expect(drift.gaps() == 0 && drift.m().tooLate == 0, n + "a clock difference is not lateness");
            f = {};
            f.swapEvery = 50;
            f.swapUs = U(1.5 * T * 1000);
            const auto order = marginRun(block, usual(block), f, 24);
            show("order", order);
            expect(order.m().behind > 0, n + "blocks out of order are counted apart");
        };

    // BL-028 (docs/RECOVERY_BL010.md section 6): listener 1's own device thread
    // is held up, four participants. Late before a callback begins: the
    // callback is on time by its own entry and the output goes on. Inside a
    // callback for a block or longer: the block is past its deadline and the
    // output locks (S2) until Recover. Neither depends on steadyRefill or on
    // supplyHoldMs, and no other participant's output ends.
    enum class Held { before, mixing, copying };
    struct Hold {
        Sim* s{};
        U from{}, us{}, back{};
        static void inside(void* d) noexcept {  // time passes for this callback only: the others' devices run on
            auto& h = *static_cast<Hold*>(d);
            if (h.back || vnow < g_t0 + h.from) return;
            h.back = vnow;
            vnow += h.us;
        }
    };
    const auto deviceHeld = [](unsigned block, Held where, double ms, int refill, unsigned hold) {
        auto s = build(4);
        s->block = block;
        s->lead = block == 256 ? 2 : 3;
        s->aooMs = block == 256 ? 10 : 5;
        s->seconds = 14;
        s->refill = refill;
        s->sizes.assign(4, {block});
        s->p[1].rec.supplyHoldMs = hold;
        make(*s, 3);
        mesh(*s, 4);
        auto h = std::make_unique<Hold>();
        h->from = 11000000;
        h->us = U(ms * 1000);
        auto& d = *s->p[1].dev;
        auto& x = sessionOf(*s->p[1].eng);
        if (where == Held::before) d.stalls.push_back({11.0, ms});
        if (where == Held::mixing) x.setBoundary(&Hold::inside, h.get());
        if (where == Held::copying) x.setCopySeams(nullptr, &Hold::inside, h.get());
        bool returned = false;
        d.after = [&] {
            if (!h->back || returned) return;
            returned = true;
            vnow = h->back;
            d.stalls.push_back({double(vnow - g_t0) / 1e6, ms});  // the thread's next callbacks wait for this one
        };
        bool again = false;
        s->event = [&](double t, Sim& m) { if (!again && t >= 12.5) { again = true; m.p[1].own.recover(); } };
        run(*s, {0, 1, 2, 3});
        d.after = {};
        x.setBoundary(nullptr, nullptr);
        x.setCopySeams(nullptr, nullptr, nullptr);
        return s;
    };
    for (const unsigned block : {256u, 128u})
        tests["device-held-" + std::to_string(block)] = [deviceHeld, block] {
            const double period = block / 48.0;
            struct { const char* name; Held where; double ms; bool locks; } const cases[]{
                {"20.4 ms before a callback", Held::before, 20.4, false},  // CI 51684470337: the longest seen there
                {"0.7 block while mixing", Held::mixing, 0.7 * period, false},
                {"1.1 blocks while mixing", Held::mixing, 1.1 * period, true},
                {"1.1 blocks after the copy", Held::copying, 1.1 * period, true}};
            for (const auto& c : cases) {
                U endFrame[3]{};
                for (int k = 0; k < 3; ++k) {  // refill on, off, on with a supply hold
                    const auto s = deviceHeld(block, c.where, c.ms, k == 1 ? 0 : 1, k == 2 ? 500 : 0);
                    const auto& x = s->p[1].eng->session();
                    const std::string n = "device-held " + std::to_string(block) + ", " + c.name + (k == 0 ? "" : k == 1 ? ", refill off" : ", supply hold on") + ": ";
                    U ends = 0, others = 0;
                    for (std::size_t e = 1; e < outputEnds; ++e) {
                        ends += x.outputEndCount(OutputEnd(e));
                        for (const std::size_t i : {0, 2, 3}) others += s->p[i].eng->session().outputEndCount(OutputEnd(e));
                    }
                    endFrame[k] = x.lastOutputEndFrame();
                    std::printf("INFO %sends %llu (%s) at %.4f s, not ready %llu, holds %llu\n", n.c_str(), (unsigned long long)ends, outputEndName(x.lastOutputEnd()),
                                double(endFrame[k]) / 48000, (unsigned long long)s->p[1].eng->stats().notReady.load(), (unsigned long long)x.supplyHolds());
                    if (c.locks) {
                        const auto& o = s->p[1].dev->left;
                        bool silent = true;
                        for (U f = sec(11.03); f < sec(12.49); ++f) silent &= o[f] == 0.f;
                        expect(ends == 1 && x.lastOutputEnd() == OutputEnd::deadline && x.supplyHolds() == 0, n + "locked, by the deadline");
                        expect(silent, n + "silent until Recover");
                    } else {
                        expect(ends == 0 && x.supplyHolds() == 0, n + "the output goes on");
                    }
                    const auto a = analyse(*s, 1, ::others(4, 1), sec(13), sec(13.9), 0, true);
                    bool heard = true;
                    for (const auto& q : a.src) heard &= q.lag >= 0 && q.failed == 0;
                    expect(heard, n + "everyone is heard at the end");
                    expect(others == 0, n + "no other participant's output ends");
                    expect(s->p[1].dev->overCeiling == 0, n + "within the ceiling");
                }
                expect(endFrame[0] == endFrame[1] && endFrame[0] == endFrame[2], "device-held: the same block whatever the options");
            }
        };

    // Silence the sender sends is a stream, not a shortage.
    tests["silence"] = [] {
        auto s = build(4);
        s->p[3].amp = 0.f;
        s->p[0].rec.conceal = true;
        make(*s, 3);
        mesh(*s, 4);
        U g0 = 0, c0 = 0, n0 = 0;
        bool snap = false;
        s->event = [&](double t, Sim& m) {
            if (!snap && t >= 10) {
                snap = true;
                const auto& st = m.p[0].eng->peerStats(2);
                g0 = st.gaps; c0 = st.framesConcealed; n0 = st.notReady;
            }
        };
        run(*s, {0, 1, 2, 3});
        const auto& e = *s->p[0].eng;
        const auto& st = e.peerStats(2);
        slotLine("silence", 0, e);
        const auto a = analyse(*s, 0, {1, 2}, sec(10), sec(17.5));
        expect(clean(a.src[0]) && clean(a.src[1]), "silence: the two sounding participants identified in every block");
        expect(e.peerStream(2) == StreamState::playing && st.gaps == g0 && st.framesConcealed == c0 && st.notReady.load() == n0,
               "silence: from 10 s the silent participant's stream stays playing (ready every callback, no gap, nothing concealed)");
    };
    tests["silence-all"] = [] {  // every other participant silent: the output stays open (silence is supply)
        auto s = build(3);
        s->p[1].amp = s->p[2].amp = 0.f;
        make(*s, 2);
        mesh(*s, 3);
        U h10 = 0, h17 = 0;
        s->event = [&](double t, Sim& m) {
            if (!h10 && t >= 10) h10 = m.p[0].eng->session().handedOff();
            if (!h17 && t >= 17) h17 = m.p[0].eng->session().handedOff();
        };
        run(*s, {0, 1, 2});
        const auto& e = *s->p[0].eng;
        std::printf("INFO silence-all: listener 0 handed %llu blocks from 10 s to 17 s (of ~1312), silenced %llu\n",
                    (unsigned long long)(h17 - h10), (unsigned long long)e.session().silenced());
        expect(s->p[0].own.applied && h17 - h10 >= 1300 && e.peerStream(0) == StreamState::playing && e.peerStream(1) == StreamState::playing,
               "silence-all: all others silent -> Recover applied and output open (no noReadySources lock)");
    };

    // Slot reuse while the previous participant is in an outage with held
    // datagrams: none of them, and no state of it, reach the new participant.
    tests["reuse-gap"] = [] {
        auto s = build(4, 1);
        s->nominal = true;
        auto& L0 = s->p[0];
        L0.rec.conceal = true;
        L0.fault = std::make_unique<FaultPlan>();
        make(*s, 3);
        mesh(*s, 4);
        // participant 3 (slot 2 of listener 0) held from 11.0 s; it is removed at 11.2 s, its rule ends at 11.3 s
        L0.fault->rules.push_back({2, 11.0, 11.3, 2, 0, s->p[0].eng->peerWho(2)});
        s->p[4].recoverAt = -1;
        bool a = false, b = false;
        int slot4 = -1;
        StreamState right{};
        U ident = 0, discarded = 0, released = 0;
        s->event = [&](double t, Sim& m) {
            auto& e = *m.p[0].eng;
            if (!a && t >= 11.2) { a = true; expect(e.removePeer(2), "reuse-gap: participant 3 removed during its outage"); }
            if (a && !b && e.peerState(2) == PeerState::vacant) {
                b = true;
                discarded = e.peerStats(2).faultDiscarded;  // the old participant's counters, before the slot is reused
                released = e.peerStats(2).faultReleased;
                slot4 = e.addPeer(*m.p[4].eng, 5);
                right = e.peerStream(2);  // before the RX worker saw the new participant
                ident = e.peerWho(2);
                (void)m.p[4].eng->addPeer(e, 1);
                m.p[4].recoverAt = t + 1;
            }
        };
        run(*s, {0, 1, 2, 3, 4});
        const auto& e = *s->p[0].eng;
        const auto& st = e.peerStats(2);
        slotLine("reuse-gap", 0, e);
        expect(slot4 == 2 && right == StreamState::absent,
               "reuse-gap: the reused slot reads absent for the new participant (the old participant's state is not carried)");
        std::printf("INFO reuse-gap: old participant: held datagrams discarded %llu, released %llu; new participant released %llu\n",
                    (unsigned long long)discarded, (unsigned long long)released, (unsigned long long)st.faultReleased.load());
        expect(discarded > 0 && released == 0 && st.faultReleased.load() == 0,
               "reuse-gap: the old participant's held datagrams were discarded, none handed to the new participant's sink");
        expect(st.framesConcealed.load() == 0, "reuse-gap: no concealment from the old participant's last sample into the new one");
        const auto gone = analyse(*s, 0, {1, 2, 3, 4}, sec(11.3), sec(17.5), sec(14));
        print("reuse-gap", 0, {1, 2, 3, 4}, gone);
        expect(gone.src[2].lag < 0 && gone.src[2].failed == gone.src[2].checked, "reuse-gap: no PCM of the removed participant after removal");
        const auto now = analyse(*s, 0, {1, 2, 4}, sec(13.5), sec(17.5));
        expect(clean(now.src[0]) && clean(now.src[1]) && clean(now.src[2]) && std::fabs(now.src[2].gL - 1.0) < 0.01 &&
                   e.peerStream(2) == StreamState::playing && e.peerWho(2) == ident,
               "reuse-gap: the new participant plays at the default mix, the others are unaffected");
    };

    // Emergency Stop of the listener while a participant is resyncing.
    tests["stop-resync"] = [] {
        auto s = build(4);
        s->p[0].fault = std::make_unique<FaultPlan>();
        s->p[0].fault->rules.push_back({2, 11.0, 11.5, 1, 0});
        make(*s, 3);
        mesh(*s, 4);
        U from = 0, to = 0, nz = 0;
        bool st = false, rec = false;
        StreamState at{};
        s->event = [&](double t, Sim& m) {
            auto& e = *m.p[0].eng;
            if (!st && t >= 11.5 && e.peerStream(2) == StreamState::resync) {
                st = true;
                at = e.peerStream(2);
                (void)e.emergencyStop();
                from = m.frame() + 256;
            }
            if (!rec && t >= 13) { rec = true; to = m.frame(); m.p[0].own.recover(); }
        };
        run(*s, {0, 1, 2, 3});
        for (U f = from; f < to; ++f) nz += s->p[0].dev->left[f] != 0.f;
        std::printf("INFO stop-resync: Stop at state %s, nonzero frames until Recover %llu\n", streamStateName(at), (unsigned long long)nz);
        expect(st && nz == 0, "stop-resync: Stop during a participant's resync silences the output until the explicit Recover");
        const auto a = analyse(*s, 0, others(4, 0), sec(13.5), sec(17.5));
        print("stop-resync", 0, others(4, 0), a);
        expect(clean(a.src[0]) && clean(a.src[1]) && clean(a.src[2]), "stop-resync: after Recover all three heard, the resynced one included");
    };

    // Explicit restart of the listener while a participant is out.
    tests["restart-gap"] = [] {
        auto s = build(4);
        s->p[0].fault = std::make_unique<FaultPlan>();
        s->p[0].fault->rules.push_back({2, 11.0, 11.6, 1, 0});
        make(*s, 3);
        mesh(*s, 4);
        U from = 0, to = 0, nz = 0;
        bool r1 = false, r2 = false;
        s->event = [&](double t, Sim& m) {
            if (!r1 && t >= 11.2) { r1 = true; expect(m.p[0].eng->restart() == OpenError::none, "restart-gap: restart during the outage"); from = m.frame() + 256; }
            if (!r2 && t >= 12.5) { r2 = true; to = m.frame(); m.p[0].own.recover(); }
        };
        run(*s, {0, 1, 2, 3});
        for (U f = from; f < to && f < s->p[0].dev->left.size(); ++f) nz += s->p[0].dev->left[f] != 0.f;
        slotLine("restart-gap", 0, *s->p[0].eng);
        expect(nz == 0, "restart-gap: output locked from the restart until the explicit Recover");
        const auto a = analyse(*s, 0, others(4, 0), sec(13), sec(17.5));
        print("restart-gap", 0, others(4, 0), a);
        expect(clean(a.src[0]) && clean(a.src[1]) && clean(a.src[2]) && s->p[0].eng->peerStream(2) == StreamState::playing,
               "restart-gap: new sinks, every participant (the one that was out included) heard after Recover");
    };

    // Concealment shape (3 participants, sample-exact transport): with
    // participant 1 subtracted, listener 0's output is participant 2 alone.
    // Its signal is noise, so nothing repeats: BL-014 fades within 128 frames.
    tests["conceal-shape"] = [] {
        for (int on = 0; on < 2; ++on) {
            auto s = build(3);
            s->nominal = true;
            s->p[0].rec.conceal = on;
            s->p[0].fault = std::make_unique<FaultPlan>();
            s->p[0].fault->rules.push_back({1, 11.0, 11.05, 1, 0});
            make(*s, 2);
            mesh(*s, 3);
            run(*s, {0, 1, 2});
            const auto a = analyse(*s, 0, {1, 2}, sec(10), sec(10.9));
            const auto& out = s->p[0].dev->left;
            const auto& p1 = s->p[1];
            auto res = [&](U f) { return double(out[f]) - double(p1.ref[f - U(a.src[0].lag) - p1.dev->inOffset]); };
            // the last frame that carries participant 2, then the gap
            const auto& p2 = s->p[2];
            const long lag2 = a.src[1].lag;
            U lastPlayed = 0;
            for (U f = sec(10.95); f < sec(11.2); ++f)
                if (std::fabs(res(f) - double(p2.ref[f - U(lag2) - p2.dev->inOffset])) < 1e-3) lastPlayed = f;
                else break;
            const double last = res(lastPlayed);
            double own = 0, peak = 0;  // the signal's largest step and sample just before
            for (U i = 0; i < 1500; ++i) {
                own = std::max(own, std::fabs(res(lastPlayed - i) - res(lastPlayed - i - 1)));
                peak = std::max(peak, std::fabs(res(lastPlayed - i)));
            }
            double worst = 0, zeroWorst = 0;  // beyond the fading envelope (off: 0)
            for (U i = 0; i < 128; ++i) worst = std::max(worst, std::fabs(res(lastPlayed + 1 + i)) - (on ? peak * (1.0 - double(i + 1) / 128.0) : 0.0));
            for (U i = 128; i < 2000; ++i) zeroWorst = std::max(zeroWorst, std::fabs(res(lastPlayed + 1 + i)));
            const double step = std::fabs(res(lastPlayed + 1) - last);
            std::printf("INFO conceal-shape conceal=%d: gap at %.4f s, last sample %.5f, step at gap %.5f (own %.5f), beyond the envelope %.2g, "
                        "largest |x| 128..2000 frames into the gap %.2g, concealed %llu\n",
                        on, double(lastPlayed + 1) / 48000, last, step, own, worst, zeroWorst,
                        (unsigned long long)s->p[0].eng->peerStats(1).framesConcealed.load());
            // tolerance: PCM16 transport of both participants (2 x 2^-15) plus the held sample's own rounding
            expect(lastPlayed > sec(11) && worst < 5e-4 && zeroWorst < 1e-4 && (on ? step <= own + 1e-3 : true),
                   std::string("conceal-shape: ") + (on ? "no step beyond the signal's own, fading to 0 over 128 frames, then 0"
                                                       : "off: the gap is 0 from its first frame"));
        }
    };

    // BL-014 (docs/CONCEAL_BL014.md): a played chord to listener 0 with lost
    // blocks, three times under the same conditions: nothing lost, concealment
    // off, on. The first is what should have been heard.
    struct Filled { std::unique_ptr<Sim> s; U gaps{}, lost{}, zeroed{}, played{}, held{}, concealed{}, refills{}, ends{}, holds{}, heldFrames{}, notReady{}, playedFrom11{}, from11{}; };
    struct FillCase { unsigned block, lead; int aoo; double ppm; bool together{}; double lateMs{}; double loss{0.05}; unsigned sent{}; double until{14}; };
    const auto fillRun = [](const FillCase& c, bool lossy, bool on, unsigned n = 2) {
        Filled r;
        r.s = build(n);
        auto& s = *r.s;
        s.block = c.block; s.lead = c.lead; s.aooMs = c.aoo; s.noRef = true;
        s.sizes.assign(n, {c.block});
        if (c.together) { s.perPeer = s.trim = true; s.sizes[0] = {c.block, c.block / 2, 3 * c.block / 2}; }
        s.seconds = c.until + 1;
        s.p[1].block = c.sent;
        s.p[0].rec.supplyHoldMs = 500;
        s.p[0].rec.conceal = on;
        auto f = std::make_unique<FaultPlan>();
        if (!(c.lateMs > 0)) f->delayUs = 10000;  // not together with hold rules (FaultPlan::release)
        f->lossByTime = true;
        for (double t = 11.3; lossy && c.lateMs > 0 && t < c.until; t += 0.7) f->rules.push_back({0, t, t + c.lateMs / 1000, 2, 0});
        if (lossy && c.loss > 0) f->rules.push_back({0, 11.0, c.until, 1, c.loss});
        s.p[0].fault = std::move(f);
        make(s, n - 1);
        for (std::size_t i = 0; i < n; ++i) s.p[i].dev->ppm = i % 2 ? c.ppm : -c.ppm;
        s.p[1].dev->gen = [](U at) {
            double v = 0;
            for (const double hz : {110.0, 164.8, 220.0}) for (int h = 1; h <= 8; ++h) v += std::sin(2 * 3.14159265358979323846 * std::fmod(hz * h * double(at) / 48000, 1.0)) / (h * h);
            return float(0.06 * v);
        };
        if (n > 2) s.p[2].dev->gen = [](U) { return 0.f; };
        mesh(s, n);
        std::vector<std::size_t> all(n);
        for (std::size_t i = 0; i < n; ++i) all[i] = i;
        U at11 = 0, frame11 = 0;
        s.event = [&](double t, Sim& m) { if (!frame11 && t >= 11) { frame11 = m.p[0].dev->left.size(); at11 = m.p[0].eng->peerStats(0).framesPlayed; } };
        run(s, all);
        const auto& e = *s.p[0].eng;
        const auto& p = e.peerStats(0);
        r.playedFrom11 = p.framesPlayed - at11;
        r.from11 = frame11;
        r.gaps = p.gaps; r.lost = p.aooLost; r.zeroed = p.framesZeroed; r.played = p.framesPlayed; r.held = p.framesHeld; r.concealed = p.framesConcealed;
        r.refills = p.refills; r.notReady = p.notReady;
        r.ends = e.session().outputEndCount(OutputEnd::noReadySources); r.holds = e.session().supplyHolds(); r.heldFrames = e.session().supplyHeldFrames();
        return r;
    };
    // Concealment is heard, never counted as original, and steers nothing.
    const auto sameCounts = [](const Filled& a, const Filled& b) {
        return a.gaps == b.gaps && a.lost == b.lost && a.zeroed == b.zeroed && a.played == b.played && a.held == b.held && a.refills == b.refills && a.notReady == b.notReady &&
               a.ends == b.ends && a.holds == b.holds && a.heldFrames == b.heldFrames;
    };
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}})
        for (const int ppm : {-80, 0, 80})
            tests["conceal-loss-" + std::to_string(block) + (ppm < 0 ? "-slow" : ppm ? "-fast" : "")] = [fillRun, sameCounts, block = block, lead = lead, aoo = aoo, ppm] {
                const FillCase c{block, lead, aoo, double(ppm)};
                const auto ref = fillRun(c, false, false), off = fillRun(c, true, false), on = fillRun(c, true, true);
                const auto &x = ref.s->p[0].dev->left, &y = off.s->p[0].dev->left, &z = on.s->p[0].dev->left;
                const auto bend = [](const std::vector<float>& v, U i) { return std::fabs(double(v[i + 1]) - 2 * double(v[i]) + double(v[i - 1])); };
                double own = 0, bendOff = 0, bendOn = 0, sig = 0, errOff = 0, errOn = 0, early = 0;
                for (U i = sec(9); i < sec(14.5); ++i) {
                    if (i < sec(10.9)) early = std::max(early, std::fabs(double(z[i]) - double(y[i])));
                    own = std::max(own, bend(x, i)); bendOff = std::max(bendOff, bend(y, i)); bendOn = std::max(bendOn, bend(z, i));
                    const double a = double(y[i]) - double(x[i]), b = double(z[i]) - double(x[i]);
                    if (a != 0 || b != 0) { sig += double(x[i]) * double(x[i]); errOff += a * a; errOn += b * b; }
                }
                const std::string n = "conceal-loss " + std::to_string(block) + ", " + std::to_string(ppm) + " ppm: ";
                std::printf("INFO %slost %llu, zeros %.1f ms, filled %.1f ms, bend %.4f (own %.4f, unfilled %.4f), error %.1f dB (unfilled %.1f dB)\n", n.c_str(), (unsigned long long)on.lost,
                            double(on.zeroed) / 48, double(on.concealed) / 48, bendOn, own, bendOff, 10 * std::log10(errOn / sig), 10 * std::log10(errOff / sig));
                expect(on.lost > 10 && sameCounts(on, off) && off.concealed == 0 && early == 0, n + "the same blocks count as lost and nothing else changes");
                // Two lost in a row can be longer than the 480 frames that are filled.
                expect(on.concealed * 10 >= on.zeroed * 9 && on.concealed <= on.zeroed + on.lost * (4 + felt()), n + "lost frames are filled, up to 10 ms at a time");
                expect(bendOff > 100 * own && bendOn * 40 < bendOff && bendOn < 5 * own, n + "no step at either end of a lost block");
                expect(errOn * 4 < errOff, n + "at least 6 dB nearer to what was sent");
            };
    // The largest curvature of listener 0's output: a step of size s gives s.
    const auto bends = [](const Filled& r, double from, double to) {
        const auto& v = r.s->p[0].dev->left;
        double m = 0;
        for (U i = sec(from); i < sec(to); ++i) m = std::max(m, std::fabs(double(v[i + 1]) - 2 * double(v[i]) + double(v[i - 1])));
        return m;
    };
    // A silent third participant keeps the output open, so that every gap of
    // the chord is heard: with concealment nothing in it is a step. Interrupted
    // every 0.7 s, some lost blocks lie across the end of a resync. And the
    // frames counted as the sender's are those that are not zeros.
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}})
        for (const bool together : {false, true})
            tests[std::string("conceal-resync-") + (together ? "mix-" : "") + std::to_string(block)] = [fillRun, sameCounts, bends, block = block, lead = lead, aoo = aoo, together] {
                const FillCase c{block, lead, aoo, together ? 60.0 : 0.0, together, 40, 0.1, 0, 41};
                const auto off = fillRun(c, true, false, 3), on = fillRun(c, true, true, 3);
                const double own = bends(on, 9, 10.9), left = bends(on, 11, 41.5), cut = bends(off, 11, 41.5);
                const auto& y = off.s->p[0].dev->left;
                U original = 0;
                for (std::size_t i = off.from11; i < y.size(); ++i) original += y[i] != 0;
                float peak = 0;
                for (U i = sec(9); i < sec(10.9); ++i) peak = std::max(peak, std::fabs(y[i]));
                // The two joints (into the repeated cycle, back into the original)
                // spread a difference of at most twice the peak over 64 frames each.
                const double joints = own + 4 * double(peak) / 64;
                const std::string n = std::string("conceal-resync ") + (together ? "mix " : "") + std::to_string(block) + ": ";
                std::printf("INFO %slost %llu, interruptions %llu, filled %.1f ms, bend %.4f (own %.4f, unfilled %.4f), not zero %llu frames, counted as original %llu\n", n.c_str(), (unsigned long long)on.lost, (unsigned long long)on.gaps,
                            double(on.concealed) / 48, left, own, cut, (unsigned long long)original, (unsigned long long)off.playedFrom11);
                expect(on.gaps > 30 && on.ends == 0 && sameCounts(on, off), n + "the same interruptions and losses");
                expect(left <= joints && left * 10 < cut, n + "no step anywhere");
                // A lost block has a frame at its edge that the resampler blends.
                expect(off.playedFrom11 <= original + 3 * block && original <= off.playedFrom11 + off.lost * (1 + felt()) + 3 * block, n + "only what is not zero counts as original");
            };
    // The sender's blocks have another size than the receiver's.
    for (const auto& [sent, block, lead, aoo] : {std::tuple<unsigned, unsigned, unsigned, int>{64, 256, 2, 10}, {128, 256, 2, 10}, {256, 128, 4, 10}, {256, 64, 8, 10}})
        tests["conceal-sizes-" + std::to_string(sent) + "-" + std::to_string(block)] = [fillRun, sameCounts, bends, sent = sent, block = block, lead = lead, aoo = aoo] {
            const FillCase c{block, lead, aoo, 0, false, 0, 0.05, sent};
            const auto off = fillRun(c, true, false, 3), on = fillRun(c, true, true, 3);
            const auto &y = off.s->p[0].dev->left, &z = on.s->p[0].dev->left;
            U holes = 0, zeros = 0, replaced = 0, unfilled = 0;
            for (U i = sec(11); i < sec(14.5);) {
                U j = i;
                while (y[j] == 0) ++j;
                if (j - i < 32) { replaced += z[i] != y[i]; ++i; continue; }
                ++holes;
                zeros += j - i;
                for (U k = i; k < std::min(j, i + 470); ++k) unfilled += z[k] == 0;
                i = j + 66;  // the cross-fade
            }
            const std::string n = "conceal-sizes " + std::to_string(sent) + " to " + std::to_string(block) + ": ";
            const double own = bends(on, 9, 10.9), left = bends(on, 11, 14.5);
            std::printf("INFO %slost %llu, holes %llu, zeros %llu frames (counted %llu), left unfilled %llu, originals replaced %llu, bend %.4f (own %.4f)\n", n.c_str(), (unsigned long long)on.lost, (unsigned long long)holes,
                        (unsigned long long)zeros, (unsigned long long)on.zeroed, (unsigned long long)unfilled, (unsigned long long)replaced, left, own);
            expect(holes > 5 && sameCounts(on, off), n + "the same blocks count as lost");
            expect(unfilled <= holes && replaced <= (2 + 2 * felt()) * holes && left < 5 * own, n + "filled where there is no original, and only there");
            expect(std::llabs((long long)on.zeroed - (long long)(zeros + felt() * holes)) <= (long long)(block + (felt() ? 2 * holes : 0)), n + "zeros counted by their length");
        };
    // With clock differences, uneven callbacks, the queue options, loss and
    // late data together.
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}})
        tests["conceal-mix-" + std::to_string(block)] = [fillRun, sameCounts, block = block, lead = lead, aoo = aoo] {
            const FillCase c{block, lead, aoo, 60, true, 30};
            for (unsigned n = 2; n <= 3; ++n) {
                const auto off = fillRun(c, true, false, n), on = fillRun(c, true, true, n);
                const std::string m = "conceal-mix " + std::to_string(block) + ", " + std::to_string(n) + " participants: ";
                std::printf("INFO %slost %llu, interruptions %llu, holds %llu, filled %.1f ms\n", m.c_str(), (unsigned long long)on.lost, (unsigned long long)on.gaps, (unsigned long long)on.holds, double(on.concealed) / 48);
                expect(on.gaps > 0 && on.concealed > 0 && sameCounts(on, off) && on.s->p[0].dev->overCeiling == 0 && on.s->p[0].dev->nonFinite == 0, m + "the same interruptions, losses, holds and locks");
            }
        };
    // One sender, with a hold: concealment changes nothing about it, and a
    // callback without original PCM sounds only at its beginning (APR-006).
    tests["conceal-pair"] = [fillRun, sameCounts] {
        for (const unsigned block : {256u, 128u, 64u}) {
            const FillCase c{block, block == 256 ? 2u : block == 128 ? 3u : 4u, block == 256 ? 10 : 5, 0, false, 40, 0};
            const auto off = fillRun(c, true, false), on = fillRun(c, true, true);
            const auto &y = off.s->p[0].dev->left, &z = on.s->p[0].dev->left;
            U sounding = 0;
            for (std::size_t i = 0; i < y.size(); ++i) sounding += y[i] == 0 && std::fabs(z[i]) > 1e-9f;
            const std::string n = "conceal-pair " + std::to_string(block) + ": ";
            std::printf("INFO %sholds %llu, held %.1f ms, silent frames that sound with it %llu\n", n.c_str(), (unsigned long long)on.holds, double(on.heldFrames) / 48, (unsigned long long)sounding);
            expect(on.holds > 0 && sameCounts(on, off) && sounding > 0 && sounding <= on.holds * 480, n + "the same holds, at most their first 10 ms sound");
        }
    };

    // APR-006 (docs/CONCEAL_BL014.md 6): listener 0's only sender (or all of
    // them) is out, supplyHoldMs 500, concealment off and on.
    struct Gone {
        std::unique_ptr<Sim> s;
        std::vector<Outage> outages;
        U held{}, filled{}, holds{}, noReady{};
        P2Engine& e() { return *s->p[0].eng; }
        const std::vector<float>& out() { return s->p[0].dev->left; }
    };
    struct GoneCase {
        unsigned block{128}, lead{3};
        int aoo{5};
        std::vector<Rule> rules{};
        double seconds{13};
        std::vector<unsigned> sizes{};
        unsigned n{2};
        unsigned hold{500};
        Event fine{};
        double rate{48000};
    };
    const auto chord = [](U at) {
        double v = 0;
        for (const double hz : {110.0, 164.8, 220.0}) for (int h = 1; h <= 8; ++h) v += std::sin(2 * 3.14159265358979323846 * std::fmod(hz * h * double(at) / 48000, 1.0)) / (h * h);
        return float(0.06 * v);
    };
    const auto goneRun = [chord](const GoneCase& c, bool conceal) {
        Gone r;
        r.s = build(c.n);
        auto& s = *r.s;
        s.block = c.block; s.lead = c.lead; s.aooMs = c.aoo; s.seconds = c.seconds; s.noRef = true;
        s.sizes.assign(c.n, {c.block});
        if (!c.sizes.empty()) s.sizes[0] = c.sizes;
        s.p[0].rec.supplyHoldMs = c.hold;
        s.p[0].rec.conceal = conceal;
        s.p[0].fault = std::make_unique<FaultPlan>();
        s.p[0].fault->rules = c.rules;
        make(s, c.n - 1);
        s.p[1].dev->gen = chord;
        if (c.n > 2) s.p[2].dev->gen = [](U) { return 0.f; };
        for (auto& q : s.p) q.dev->rate = c.rate;
        mesh(s, c.n);
        s.fine = c.fine;
        std::vector<std::size_t> all(c.n);
        for (std::size_t i = 0; i < c.n; ++i) all[i] = i;
        run(s, all);
        const auto& x = r.e().session();
        r.held = x.supplyHeldFrames(); r.filled = x.supplyFilledFrames(); r.holds = x.supplyHolds(); r.noReady = x.outputEndCount(OutputEnd::noReadySources);
        s.p[0].own.tick();
        for (const auto& o : s.p[0].own.outages) if (o.heard) r.outages.push_back(o);
        return r;
    };
    // Frames silent without concealment that sound with it, per run of them;
    // never louder than the 32 ms played before, and no step.
    struct Fills { std::vector<U> at, length; double loudest{}, bend{}, own{}, peak{}; bool elsewhere{}; };
    const auto fillsOf = [](const std::vector<float>& y, const std::vector<float>& z) {
        Fills f;
        for (U i = sec(9); i < sec(10.9); ++i) {
            f.peak = std::max(f.peak, double(std::fabs(y[i])));
            f.own = std::max(f.own, std::fabs(double(y[i + 1]) - 2 * double(y[i]) + double(y[i - 1])));
        }
        U end = 0;  // of the last fill
        for (U i = sec(10.9); i + 1 < y.size(); ++i) {
            if (y[i] == 0 && z[i] != 0) {
                if (f.at.empty() || i > end + 8) { f.at.push_back(i); f.length.push_back(0); }  // 8: it may cross zero
                f.length.back() = i + 1 - f.at.back();
                end = i;
                double before = 0;
                for (U k = f.at.back() - 1536; k < f.at.back(); ++k) before = std::max(before, double(std::fabs(y[k])));
                f.loudest = std::max(f.loudest, double(std::fabs(z[i])) / before);
            } else if (z[i] != y[i] && i > end + 64) {
                f.elsewhere = true;
            }
            f.bend = std::max(f.bend, std::fabs(double(z[i + 1]) - 2 * double(z[i]) + double(z[i - 1])));
        }
        return f;
    };
    const auto fillLine = [](const std::string& n, Gone& off, Gone& on, const Fills& f) {
        U longest = 0;
        for (auto l : f.length) longest = std::max(longest, l);
        std::printf("INFO %sholds %llu, held %.1f -> %.1f ms, of it filled %.1f ms in %zu (longest %.2f ms), loudest %.2f of before, bend %.4f (own %.4f), ends %llu -> %llu\n", n.c_str(), (unsigned long long)on.holds,
                    double(off.held) / 48, double(on.held) / 48, double(on.filled) / 48, f.at.size(), double(longest) / 48, f.loudest, f.bend, f.own, (unsigned long long)off.noReady, (unsigned long long)on.noReady);
        return longest;
    };
    // Every frame after the output opened is original, filled, or silent.
    const auto accounted = [](Gone& r, U callbacksFrom, U original, U concealed, U silent) {
        const auto& p = r.e().peerStats(0);
        return p.framesPlayed - original + p.framesConcealed - concealed + p.framesSilent - silent == r.out().size() - callbacksFrom;
    };
    const std::tuple<unsigned, unsigned, int> plans[]{{256, 2, 10}, {128, 3, 5}, {64, 4, 5}};
    for (const auto& [block, lead, aoo] : plans)
        tests["fill-return-" + std::to_string(block)] = [goneRun, fillsOf, fillLine, accounted, block = block, lead = lead, aoo = aoo] {
            for (const double ms : {30.0, 60.0, 300.0}) {
                U from = 0, original = 0, concealed = 0, silent = 0;
                GoneCase c{block, lead, aoo, {{0, 11.0, 11.0 + ms / 1000, 1, 0}}};
                auto off = goneRun(c, false);
                c.fine = [&](double t, Sim& m) {
                    if (from || t < 10) return;
                    const auto& p = m.p[0].eng->peerStats(0);
                    from = m.p[0].dev->left.size(); original = p.framesPlayed; concealed = p.framesConcealed; silent = p.framesSilent;
                };
                auto on = goneRun(c, true);
                const auto f = fillsOf(off.out(), on.out());
                const std::string n = "fill-return " + std::to_string(block) + ", " + std::to_string(int(ms)) + " ms: ";
                const U longest = fillLine(n, off, on, f);
                expect(on.holds == 1 && on.held == off.held && on.noReady == 0 && off.noReady == 0 && off.filled == 0, n + "the same hold, heard again without Recover");
                expect(f.at.size() == 1 && longest <= 480 && longest > 470 && on.filled == 480 && !f.elsewhere, n + "10 ms from the first missing frame on, nothing else differs");
                expect(f.loudest <= 1 && f.bend <= f.own + 4 * f.peak / 64, n + "not louder than before, no step");
                expect(on.outages.size() == 1 && on.outages[0].recovered() && on.outages[0].filled == 480 && on.outages[0].silent + 480 == on.outages[0].frames &&
                           on.outages[0].frames == off.outages.at(0).frames && off.outages[0].filled == 0 && off.outages[0].silent == off.outages[0].frames &&
                           on.outages[0].from == f.at[0], n + "recorded: when, how long until it recovered, how much of it was filled");
                expect(accounted(on, from, original, concealed, silent) && on.e().peerStats(0).framesPlayed == off.e().peerStats(0).framesPlayed && on.e().peerStats(0).framesZeroed == 0,
                       n + "original, filled and silent frames add up; what was filled is no original");
            }
        };
    tests["fill-repeat"] = [goneRun, fillsOf, fillLine] {  // the budget and the limit hold however often
        for (const double every : {0.25, 0.1}) {
            GoneCase c;
            c.seconds = 16;
            for (double t = 11; t < 15; t += every) c.rules.push_back({0, t, t + 0.04 + every / 6, 1, 0});
            auto off = goneRun(c, false), on = goneRun(c, true);
            const auto f = fillsOf(off.out(), on.out());
            const std::string n = "fill-repeat " + std::to_string(int(every * 1000)) + " ms: ";
            const U longest = fillLine(n, off, on, f);
            const auto ended = [](Gone& r) { return r.e().session().lastOutputEndFrame(); };
            expect(on.noReady == 1 && off.noReady == 1 && ended(on) <= ended(off) && ended(off) <= ended(on) + 128, n + "locks when the budget is spent, not later than without");
            expect(on.holds > 2 && longest <= 480 && on.filled <= on.holds * 480 && on.filled <= on.held, n + "at most 10 ms each, all within the held time");
            U after = 0;
            for (U i = ended(on); i < on.out().size(); ++i) after += on.out()[i] != 0;
            expect(after == 0 && on.outages.back().lasting(), n + "silent for good once locked, although the stream comes back");
        }
    };
    // BL-025: what tools/PlayingQuality.hpp says of a session, against the output itself.
    for (const auto& [block, lead, aoo] : plans)
        tests["heard-" + std::to_string(block)] = [goneRun, block = block, lead = lead, aoo = aoo] {
            struct Heard { Gone g; playing::Listening l; playing::TickMeter m; playing::Breaks b; };
            const auto go = [&](std::vector<Rule> rules, unsigned hold, bool conceal, double again = 0) {
                auto h = std::make_unique<Heard>();
                double last = 0;
                GoneCase c{block, lead, aoo, std::move(rules), 14};
                c.hold = hold;
                c.fine = [&](double t, Sim& s) {
                    auto& q = s.p[0];
                    if (again > 0 && t >= again) { again = 0; q.press(); }
                    h->l.step(t - std::exchange(last, t), t > 8, q.eng->session().outputOpen(), playing::framesOf(q.eng->peerStats(0)));
                };
                h->g = goneRun(c, conceal);
                const auto& y = h->g.out();
                h->m.push(&y[sec(9)], &y[sec(9)], y.size() - sec(9));
                for (const auto& o : h->g.outages) h->b.add(o, 1.0 / 48);
                std::printf("INFO heard-%u hold %u conceal %d: %s %s\n", block, hold, int(conceal), playing::soundText(h->l, h->b, 48000).c_str(), playing::ticksText(h->m, 48000).c_str());
                return h;
            };
            const std::string n = "heard-" + std::to_string(block) + ": ";
            const auto within = [](double a, double b, double by) { return std::fabs(a - b) <= by; };
            const auto total = [](const Heard& h) { const auto& f = h.l.frames(); return f.original + f.zeroed + f.gap; };
            const auto clean = go({}, 500, false);
            expect(clean->l.originalPct(48000) == 100 && clean->m.cuts() == 0 && clean->m.starts() == 0 && clean->m.silentFrames() == 0 && within(clean->l.cleanSeconds(), clean->l.seconds(), 1e-3),
                   n + "nothing wrong: all of it original, no tick");
            const std::vector<Rule> rules{{0, 11.0, 11.04, 1, 0}, {0, 11.5, 12.5, 1, 0.05}};
            const auto off = go(rules, 500, false), on = go(rules, 500, true);
            for (const auto* h : {off.get(), on.get()}) {
                const auto& f = h->l.frames();
                expect(within(double(total(*h)) / 48000, h->l.openSeconds(), 1.5 * block / 48000) && within(double(f.filled + f.silent), double(f.zeroed + f.gap), block + double(felt() * f.lostBlocks)), n + "original, lost and gap frames are the whole time; the missing ones filled or silent");
                expect(h->l.lockedSeconds() == 0 && h->b.lasting == 0 && !h->b.backMs.empty() && f.zeroed > 0 && f.lostBlocks > 0, n + "short interruptions and lost blocks, never locked");
            }
            const auto &a = off->l.frames(), &b = on->l.frames();
            expect(a.original == b.original && a.zeroed == b.zeroed && a.gap == b.gap && a.filled == 0 && b.filled > 0, n + "concealment changes nothing of what counts as original or missing");
            expect(within(double(off->m.silentFrames()), double(a.zeroed + a.gap), (8.0 + double(felt())) * double(a.lostBlocks + 4)), n + "the output is silent for as long as is missing");  // the sound may be 0 beside a gap, a fade-in begins at 0
            expect(off->m.cuts() > 0 && on->m.cuts() == 0 && on->m.starts() == 0, n + "ticks without concealment, none with it");
            const auto locked = go({rules[0]}, 0, false, 12.5);
            expect(locked->b.lasting == 1 && within(locked->l.lockedSeconds(), 1.47, 0.05) && within(locked->l.originalPct(48000), 100 * (1 - locked->l.lockedSeconds() / locked->l.seconds()), 0.7),
                   n + "without a hold it is silent until Recover, and that time counts as missing");
        };
    tests["fill-long"] = [goneRun, fillsOf, fillLine] {
        GoneCase c;
        c.rules = {{0, 11.0, 11.8, 1, 0}};
        auto off = goneRun(c, false), on = goneRun(c, true);
        const auto f = fillsOf(off.out(), on.out());
        const U longest = fillLine("fill-long: ", off, on, f);
        U after = 0;
        for (U i = f.at.at(0) + 480; i < on.out().size(); ++i) after += on.out()[i] != 0;
        expect(on.noReady == 1 && on.held == off.held && double(on.held) / 48 <= 500 && f.at.size() == 1 && longest <= 480 && after == 0,
               "fill-long: 10 ms, then silence, then locked after 500 ms in all");
        expect(on.outages.size() == 1 && on.outages[0].lasting() && on.outages[0].filled == 480 && on.e().peerStream(0) == StreamState::playing, "fill-long: recorded as lasting silence, 10 ms of it filled");
    };
    // What ends the output while it is being filled ends the fill: Stop, a
    // device fault, the owner gone, the participant removed.
    for (const auto& [name, how] : {std::pair<const char*, int>{"stop", 0}, {"fault", 1}, {"revoke", 2}, {"leave", 3}})
        tests[std::string("fill-") + name] = [goneRun, name = std::string(name), how = how] {
            for (const unsigned blocks : {1u, 2u, 3u}) {  // callbacks into the hold
                GoneCase c;
                c.rules = {{0, 11.0, 11.1, 1, 0}};
                U at = 0, filledThen = 0;
                bool recovered = false;
                c.fine = [&](double t, Sim& m) {
                    auto& e = *m.p[0].eng;
                    if (!at && e.session().supplyHeldFrames() >= blocks * 128) {
                        at = m.p[0].dev->left.size();
                        filledThen = e.session().supplyFilledFrames();
                        if (how == 0) e.emergencyStop();
                        if (how == 1) m.p[0].dev->fail();
                        if (how == 2) sessionOf(e).revoke(e.authority());
                        if (how == 3) e.removePeer(0);
                    }
                    if (how == 0 && !recovered && t >= 12) { recovered = true; m.p[0].own.recover(); }
                };
                auto on = goneRun(c, true);
                const auto& z = on.out();
                U sounding = 0;
                const U until = how == 0 ? std::min<U>(z.size(), sec(12)) : z.size();
                for (U i = at; i < until; ++i) sounding += z[i] != 0;
                U back = 0;
                for (U i = sec(12.2); i < z.size(); ++i) back += z[i] != 0;
                const std::string n = "fill-" + name + ", " + std::to_string(blocks) + " callbacks in: ";
                std::printf("INFO %sfilled %llu frames until then, %llu of the frames after sound, last end %s\n", n.c_str(), (unsigned long long)filledThen, (unsigned long long)sounding,
                            outputEndName(on.e().session().lastOutputEnd()));
                expect(at && filledThen == blocks * 128 && sounding == 0 && on.filled == filledThen, n + "silent from the next callback on");
                if (how == 0) expect(on.e().peerStats(0).framesConcealed == filledThen && on.outages.size() == 1 && on.outages[0].filled == filledThen && on.outages[0].lasting(), n + "what was heard of it is recorded");
                expect(how == 0 ? back > 30000 : back == 0, n + (how == 0 ? "an explicit Recover brings the stream back" : "and it stays so"));
            }
        };
    // Stop while another participant is being filled, and Recover at once: the
    // one that plays is heard (it is silent here), the rest of the fill is not.
    tests["fill-again"] = [goneRun] {
        {
            GoneCase c;
            c.n = 3;
            c.rules = {{0, 11.0, 11.5, 1, 0}};
            c.seconds = 11.4;
            U at = 0;
            c.fine = [&](double t, Sim& m) {
                auto& e = *m.p[0].eng;
                if (at || t < 11.0 || e.peerStream(0) == StreamState::playing) return;
                // The device plays `lead` blocks after the stream's end.
                const auto& z = m.p[0].dev->left;
                if (e.peerStats(0).framesConcealed < 128) return;
                at = z.size();
                e.emergencyStop();
                m.p[0].own.recover();
            };
            auto on = goneRun(c, true);
            const auto& z = on.out();
            U sounding = 0;
            for (U i = at; i < z.size(); ++i) sounding += z[i] != 0;
            const std::string n = "fill-again, Stop and Recover: ";
            std::printf("INFO %sat %.4f s, %llu frames after it sound, output open %d\n", n.c_str(), double(at) / 48000, (unsigned long long)sounding, int(on.e().session().delivering()));
            expect(at && sounding == 0 && on.e().session().delivering(), n + "the output is open and nothing of the old fill is in it");
        }
    };
    // A slot taken over by somebody else (silent) while the one before was
    // being filled: nothing of that one is heard any more.
    tests["fill-takeover"] = [chord] {
        for (const unsigned block : {128u, 64u}) {
            auto s = build(3, 1);
            s->block = block; s->lead = block == 128 ? 3 : 4; s->aooMs = 5; s->seconds = 13; s->noRef = true;
            s->sizes.assign(4, {block});
            s->p[0].rec.supplyHoldMs = 500;
            s->p[0].rec.conceal = true;
            s->p[3].recoverAt = -1;
            s->p[0].fault = std::make_unique<FaultPlan>();
            s->p[0].fault->rules = {{0, 11.0, 11.02, 1, 0}};
            make(*s, 2);
            s->p[1].dev->gen = chord;
            s->p[2].dev->gen = s->p[3].dev->gen = [](U) { return 0.f; };
            mesh(*s, 3);
            U at = 0;
            int added = -1;
            s->fine = [&](double t, Sim& m) {
                auto& e = *m.p[0].eng;
                if (t < 11) return;
                if (!at && e.peerStats(0).framesConcealed >= 128) { at = m.p[0].dev->left.size(); e.removePeer(0); }
                if (!at || added >= 0) return;
                e.reap();
                if ((added = e.addPeer(*m.p[3].eng, 9)) >= 0) (void)m.p[3].eng->addPeer(e, 1);
            };
            run(*s, {0, 1, 2, 3});
            const auto& e = *s->p[0].eng;
            const auto& z = s->p[0].dev->left;
            U sounding = 0;
            for (U i = at; i < z.size(); ++i) sounding += z[i] != 0;
            std::printf("INFO fill-takeover %u: left at %.4f s, slot %d taken over, it played %llu frames, %llu frames after the leave sound\n", block, double(at) / 48000, added, (unsigned long long)e.peerStats(0).framesPlayed.load(), (unsigned long long)sounding);
            expect(at && added == 0 && e.peerStats(0).framesPlayed > 1000 && e.session().delivering() && sounding == 0, "fill-takeover " + std::to_string(block) + ": nothing of the participant before");
        }
    };
    // Callbacks larger than a block, the outage at every phase of them: the
    // time concealed counts in the 500 ms also where a callback still played.
    tests["fill-budget"] = [goneRun] {
        for (int phase = 0; phase < 7; ++phase) {
            GoneCase c;
            c.block = 256; c.lead = 5; c.aoo = 30;
            c.sizes = {1024};
            c.rules = {{0, 11 + 0.003 * phase, 11.8 + 0.003 * phase, 1, 0}};
            auto off = goneRun(c, false), on = goneRun(c, true);
            const U beside = on.e().peerStats(0).framesConcealed - on.filled;
            std::printf("INFO fill-budget %d: held %llu -> %llu frames, filled %llu, %llu of them in a callback that played\n", phase, (unsigned long long)off.held, (unsigned long long)on.held, (unsigned long long)(on.filled + beside), (unsigned long long)beside);
            expect(off.held == 23 * 1024 && off.noReady == 1 && on.noReady == 1 && on.held + beside <= 24000 && on.held + beside + 1024 > 24000 && on.filled + beside == 480, "fill-budget " + std::to_string(phase) + ": 500 ms with the fill, a hold alone as ever");
        }
    };
    // The counts against the output itself, with loss, gaps, uneven callbacks
    // and a third participant; and the play mask the tools judge by.
    tests["fill-account"] = [chord] {
        for (const unsigned n : {2u, 3u}) {
            std::unique_ptr<Sim> runs[2];
            for (int on = 0; on < 2; ++on) {
                auto& s = runs[on] = build(n);
                s->seconds = 16; s->noRef = true; s->block = 128; s->lead = 9; s->aooMs = 5;
                s->sizes.assign(n, {128});
                s->sizes[0] = {48, 160, 96, 333, 1, 130};
                s->p[0].rec.supplyHoldMs = 500;
                s->p[0].rec.conceal = on;
                s->p[0].traced = true;
                s->p[0].fault = std::make_unique<FaultPlan>();
                s->p[0].fault->lossByTime = true;
                s->p[0].fault->rules = {{0, 11.5, 11.6, 1, 0}, {0, 12.5, 12.55, 1, 0}, {0, 13.4, 13.6, 1, 0}, {0, 14.2, 14.24, 1, 0}, {0, 11, 15, 1, 0.05}};
                make(*s, n - 1);
                s->p[1].dev->gen = chord;
                if (n > 2) s->p[2].dev->gen = [](U) { return 0.f; };
                mesh(*s, n);
                std::vector<std::size_t> all(n);
                for (std::size_t i = 0; i < n; ++i) all[i] = i;
                run(*s, all);
                s->p[0].own.tick();
            }
            const auto &y = runs[0]->p[0].dev->left, &z = runs[1]->p[0].dev->left;
            const auto &p = runs[0]->p[0].eng->peerStats(0), &q = runs[1]->p[0].eng->peerStats(0);
            U zeros = 0, silent = 0, gapFilled = 0, recorded = 0;
            for (U i = sec(9), run = 0; i < y.size(); ++i) {
                run = y[i] == 0 ? run + 1 : 0;
                if (run < 3) continue;  // a zero crossing
                zeros += run == 3 ? 3 : 1;
                silent += (run == 3 ? (z[i - 1] == 0) + (z[i - 2] == 0) : 0) + (z[i] == 0);
            }
            for (const auto& o : runs[1]->p[0].own.outages) if (o.heard && o.from > sec(10.5)) { recorded += o.filled; ++gapFilled; }
            const U slack = (4 + 2 * felt()) * (q.aooLost + 8);  // felt: fewer zeros in the output, and more counted
            const std::string m = "fill-account, " + std::to_string(n) + " participants: ";
            std::printf("INFO %swithout an original %llu frames in the output, %llu counted; silent %llu, %llu counted; filled %llu in all, %llu in %llu gaps\n", m.c_str(), (unsigned long long)zeros, (unsigned long long)(q.framesConcealed + q.framesSilent),
                        (unsigned long long)silent, (unsigned long long)q.framesSilent.load(), (unsigned long long)q.framesConcealed.load(), (unsigned long long)recorded, (unsigned long long)gapFilled);
            const auto alike = [&](U a, U b) { return (a > b ? a - b : b - a) <= slack; };
            expect(alike(zeros, q.framesConcealed + q.framesSilent) && alike(zeros, p.framesSilent) && p.framesConcealed == 0 && alike(silent, q.framesSilent), m + "as in the output");
            expect(gapFilled == 4 && recorded <= gapFilled * 480 && recorded > gapFilled * 300 && recorded < q.framesConcealed, m + "a gap's record holds what filled the gap, not what filled lost blocks");
            expect(p.framesPlayed == q.framesPlayed && p.framesZeroed == q.framesZeroed, m + "no more original with concealment");
            const auto a = playLog(runs[0]->p[0]), b = playLog(runs[1]->p[0]);
            bool same = a.mask.size() == b.mask.size();
            for (std::size_t i = 0; same && i < a.mask.size(); ++i) same = (a.mask[i] & 0xFFFF) == (b.mask[i] & 0xFFFF);
            expect(same, m + "a filled callback is not marked as played");
        }
    };
    // Callbacks of any size, also longer than the fill or ending inside it.
    tests["fill-variable"] = [goneRun, fillsOf, fillLine] {
        for (const auto& sizes : {std::vector<unsigned>{48, 160, 96, 333, 1, 130}, {512, 64, 1024}, {480}, {1024}}) {
            GoneCase c;
            const bool large = *std::max_element(sizes.begin(), sizes.end()) > 480;
            c.block = large ? 256 : 128;
            c.lead = large ? 5 : 9; c.aoo = 30;  // for the largest callback
            c.rules = {{0, 11.0, 11.08, 1, 0}, {0, 11.4, 11.6, 1, 0}, {0, 12.0, 12.06, 1, 0}};
            c.sizes = sizes;
            auto off = goneRun(c, false), on = goneRun(c, true);
            const auto f = fillsOf(off.out(), on.out());
            const std::string n = "fill-variable " + std::to_string(sizes.size()) + " sizes from " + std::to_string(sizes[0]) + ": ";
            const U longest = fillLine(n, off, on, f);
            expect(on.holds == off.holds && on.held == off.held && on.noReady == off.noReady && on.noReady == 0, n + "the same holds");
            expect(f.at.size() == on.outages.size() && f.at.size() == 3 && longest <= 480 && !f.elsewhere && f.loudest <= 1 && f.bend <= f.own + 4 * f.peak / 64, n + "at most 10 ms each, also across callbacks that still play");
            U filled = 0;
            for (const auto& o : on.outages) filled += o.filled;
            expect(filled == on.e().peerStats(0).framesConcealed && filled <= 3 * 480 && on.filled <= filled, n + "every filled frame is recorded");
        }
    };
    // Nobody left: the two senders stop 6 ms apart. The time counts from there.
    tests["fill-both"] = [goneRun, fillsOf, fillLine] {
        for (const double apart : {-0.006, 0.0, 0.006, 0.05}) {
            GoneCase c;
            c.n = 3;
            c.rules = {{0, 11.0, 11.1, 1, 0}, {1, 11.0 + apart, 11.1 + apart, 1, 0}};
            auto off = goneRun(c, false), on = goneRun(c, true);
            const auto f = fillsOf(off.out(), on.out());
            const std::string n = "fill-both " + std::to_string(int(apart * 1000)) + " ms: ";
            const U longest = fillLine(n, off, on, f);
            expect(on.holds == off.holds && on.held == off.held && on.noReady == 0 && longest <= 480 && f.at.size() == 1 && !f.elsewhere && f.bend <= f.own + 4 * f.peak / 64, n + "one fill, no step, the same hold");
        }
    };
    // Outages shorter than a callback never lock the output (APR-002), but
    // concealment in them uses the same budget: 500 ms and a tenth of the time played.
    tests["fill-flap"] = [goneRun, fillLine, fillsOf] {
        for (const unsigned size : {1024u, 128u}) {
            GoneCase c;
            if (size > 128) c.lead = 10;
            for (double t = 11; t < 26; t += 0.06) c.rules.push_back({0, t, t + (size > 128 ? 0.034 : 0.014), 1, 0});
            c.sizes = {size};
            c.seconds = 26;
            c.fine = [](double t, Sim& m) { if (t >= 8.5 && t < 8.6 && !m.p[1].own.applied) { m.p[1].eng->enableSend(); m.p[1].own.applied = true; } };  // its Recover needs a stream; ours comes in large bursts
            auto off = goneRun(c, false), on = goneRun(c, true);
            const auto f = fillsOf(off.out(), on.out());
            const std::string n = "fill-flap " + std::to_string(size) + ": ";
            const U longest = fillLine(n, off, on, f);
            const auto& p = on.e().peerStats(0);
            const double filled = double(p.framesConcealed) / 48, silent = double(p.framesSilent) / 48;
            std::printf("INFO %sinterruptions %zu, filled %.1f ms, silent %.1f ms, locked %llu\n", n.c_str(), on.outages.size(), filled, silent, (unsigned long long)on.noReady);
            const double original = double(p.framesPlayed) / 48;
            expect(on.outages.size() > 20 && filled <= 500 + original / 10 && longest <= 480 && on.noReady == off.noReady, n + "no more than the budget allows");
            expect(on.noReady || double(on.outages.size()) * 10 > 1.2 * (500 + original / 10), n + "there was more to fill than that");
        }
    };
    tests["fill-rate"] = [goneRun] {  // 10 ms, and the end of the fade, at any device rate
        for (const double rate : {44100.0, 32000.0, 96000.0})
            for (const unsigned size : {128u, 512u}) {
                GoneCase c;
                c.rate = rate;
                c.sizes = {size};
                c.lead = 7; c.aoo = 20;
                c.rules = {{0, 11.0, 11.2, 1, 0}};
                auto off = goneRun(c, false), on = goneRun(c, true);
                const auto &y = off.out(), &z = on.out();
                U first = 0, last = 0;
                double bend = 0, own = 0, peak = 0;
                const auto b2 = [&](U i) { return std::fabs(double(z[i + 1]) - 2 * double(z[i]) + double(z[i - 1])); };
                for (U i = U(9 * rate); i < U(10.9 * rate); ++i) { own = std::max(own, b2(i)); peak = std::max(peak, double(std::fabs(y[i]))); }
                for (U i = U(10.9 * rate); i + 1 < z.size(); ++i) {
                    if (y[i] == 0 && z[i] != 0) { first = first ? first : i; last = i; }
                    bend = std::max(bend, b2(i));
                }
                const std::string n = "fill-rate " + std::to_string(int(rate)) + ", callbacks of " + std::to_string(size) + ": ";
                std::printf("INFO %sfilled for %.2f ms, holds %llu, bend %.4f (own %.4f)\n", n.c_str(), double(last + 1 - first) * 1000 / rate, (unsigned long long)on.holds, bend, own);
                expect(first && on.holds == 1 && double(last + 1 - first) <= rate / 100 && last + 1 - first > 200 && bend <= own + 4 * peak / 64, n + "at most 10 ms, no step");
            }
    };
    // The sender starts another stream without a pause, and that one is cut
    // soon after: the fill is made of the new one only.
    tests["fill-restart"] = [chord] {
        for (const int cut : {4, 8, 10, 14, 24}) {
            auto s = build(3);
            s->block = 64; s->lead = 4; s->aooMs = 5; s->seconds = 13; s->noRef = true;
            s->sizes.assign(3, {64});
            s->p[0].rec.supplyHoldMs = 500;
            s->p[0].rec.conceal = true;
            s->p[0].fault = std::make_unique<FaultPlan>();
            s->p[0].fault->rules = {{0, 11.0 + cut / 1000.0, 11.1 + cut / 1000.0, 1, 0}};
            make(*s, 2);
            s->p[1].dev->gen = [](U at) { return float(0.3 * std::sin(2 * 3.14159265358979323846 * 200 * double(at % 48000) / 48000)); };
            s->p[2].dev->gen = [](U) { return 0.f; };
            mesh(*s, 3);
            U at = 0;
            bool sends = false;
            s->fine = [&](double t, Sim& m) {
                if (at || t < 11) return;
                at = m.p[0].dev->left.size();
                m.p[1].dev->gen = [](U k) { return float(0.05 * std::sin(2 * 3.14159265358979323846 * 100 * double(k % 48000) / 48000)); };
                sends = m.p[1].eng->restart() == OpenError::none && m.p[1].eng->enableSend();
            };
            run(*s, {0, 1, 2});
            const auto& z = s->p[0].dev->left;
            // The old stream ends with zeros of AOO's, longer than a zero crossing.
            U end = 0;
            for (U i = at; !end && i + 8 < z.size(); ++i) end = std::all_of(z.begin() + long(i), z.begin() + long(i) + 8, [](float v) { return v == 0; }) ? i : 0;
            U loud = 0, sounding = 0;
            for (U i = end; i < z.size(); ++i) { loud += std::fabs(z[i]) > 0.0501f; sounding += z[i] != 0; }
            const auto& p = s->p[0].eng->peerStats(0);
            std::printf("INFO fill-restart, cut after %d ms: the old stream ends %.1f ms after the restart, frames after it louder than the new one %llu, filled %llu, lost %llu\n", cut, double(end - at) / 48, (unsigned long long)loud,
                        (unsigned long long)p.framesConcealed, (unsigned long long)p.framesZeroed);
            expect(sends && end && loud == 0 && sounding > 1000 && p.framesZeroed > 0, "fill-restart, cut after " + std::to_string(cut) + " ms: nothing of the old stream, and its padding is no original");
        }
    };
    // Each option alone is as before: concealment does not hold the output.
    tests["fill-options"] = [goneRun] {
        GoneCase c;
        c.rules = {{0, 11.0, 11.1, 1, 0}};
        c.hold = 0;
        auto none = goneRun(c, false), conceal = goneRun(c, true);
        expect(none.noReady == 1 && none.out() == conceal.out() && conceal.filled == 0, "fill-options: concealment alone: locks at once, bit-identical output");
        expect(conceal.e().peerStats(0).framesConcealed == 0 && conceal.outages.at(0).filled == 0 && none.e().peerStats(0).framesSilent == 0, "fill-options: what a lock drops is not counted as heard");
        for (const auto& sizes : {std::vector<unsigned>{1024}, {512, 64, 1024}}) {  // also at the end of a callback that still plays
            c.sizes = sizes;
            c.block = 256; c.lead = 5; c.aoo = 30;
            auto a = goneRun(c, false), b = goneRun(c, true);
            U sounding = 0;
            for (std::size_t i = 0; i < a.out().size(); ++i) sounding += a.out()[i] == 0 && b.out()[i] != 0;
            expect(a.noReady == 1 && b.noReady == 1 && sounding == 0 && b.e().peerStats(0).framesConcealed == 0, "fill-options: concealment alone, callbacks of " + std::to_string(sizes[0]) + ": nothing sounds that was silent");
        }
        c = GoneCase{};
        c.rules = {{0, 11.0, 11.1, 1, 0}};
        const auto hold = goneRun(c, false);
        expect(hold.filled == 0 && hold.holds == 1, "fill-options: a hold alone is silent");
        const P2Config d{};
        expect(!d.recovery.conceal && d.recovery.supplyHoldMs == 0, "fill-options: both are off by default");
    };

    // BL-013 C2 and BL-010 R2 (docs/ADAPTIVE_BL013.md 7): late data at listener
    // 0 with the extra lead off and on; concealment and hold on in both.
    struct Late {
        std::unique_ptr<Sim> s;
        std::vector<Outage> outages;
        U out{}, longest{}, filled{}, lasting{}, ends{}, waits{}, gaps{}, back{}, late{}, most{}, now{}, lost{}, played{}, silent{}, concealed{}, zeroed{}, from{};
        U dropped{};        // C4: blocks dropped after a wait
        double reserve{};   // C4: mean extra lead (ms) from 10.5 s on
        double bend{}, own{}, peak{};
        std::vector<std::pair<double, U>> extra;  // when it changed
        const std::vector<float>& z() const { return s->p[0].dev->left; }
    };
    struct LateCase {
        unsigned block{128};
        std::vector<Rule> rules{};
        double seconds{20};
        double ppm{30};
        unsigned n{2};
        unsigned hold{500};
        std::vector<unsigned> sizes{};
        std::vector<std::pair<double, double>> rx{};
        double jitterMs{};
        bool noise{};       // identification noise instead of the chord
        bool conceal{true};
        bool wake{};        // the RX step runs only when it asked to, as the real worker does
        P2Config::Adaptive::Policy policy{P2Config::Adaptive::Policy::balanced};
        Event fine{};
        std::function<void(Sim&)> more{};
    };
    const auto lateRun = [chord](const LateCase& c, bool adapt) {
        Late r;
        r.s = build(c.n);
        auto& s = *r.s;
        s.block = c.block; s.lead = c.block == 256 ? 2 : c.block == 128 ? 3 : 4; s.aooMs = c.block == 256 ? 10 : 5;
        s.seconds = c.seconds; s.noRef = !c.noise; s.adapt = adapt; s.policy = c.policy; s.perPeer = true;
        if (const char* e = std::getenv("MDEV_BUDGET")) s.policy = P2Config::Adaptive::Policy(std::atoi(e));  // every scenario with this policy  // off: the same waiting, but for the extra lead
        s.sizes.assign(c.n, {c.block});
        if (!c.sizes.empty()) s.sizes[0] = c.sizes;
        s.p[0].rec.supplyHoldMs = c.hold;
        s.p[0].rec.conceal = c.conceal;
        s.wakeTimes = c.wake;
        s.p[0].fault = std::make_unique<FaultPlan>();
        s.p[0].fault->lossByTime = true;
        s.p[0].fault->rules = c.rules;
        s.p[0].rxStalls = c.rx;
        if (c.more) c.more(s);
        make(s, c.n - 1);
        if (!c.noise) s.p[1].dev->gen = chord;
        for (std::size_t i = 0; i < c.n; ++i) { s.p[i].dev->ppm = i % 2 ? -c.ppm : c.ppm; s.p[i].dev->jitterUs = U(c.jitterMs * 1000); }
        mesh(s, c.n);
        U last = 0, p0 = 0, s0 = 0, c0 = 0, z0 = 0, sum = 0, looks = 0;
        s.fine = [&](double t, Sim& m) {
            const auto& p = m.p[0].eng->peerStats(0);
            if (const U x = p.extraNow; x != last) r.extra.push_back({t, last = x});
            if (!r.from && t >= 10.5) { r.from = m.p[0].dev->left.size(); p0 = p.framesPlayed; s0 = p.framesSilent; c0 = p.framesConcealed; z0 = p.framesZeroed; }
            if (r.from) { sum += last; ++looks; }
            if (c.fine) c.fine(t, m);
        };
        std::vector<std::size_t> all(c.n);
        for (std::size_t i = 0; i < c.n; ++i) all[i] = i;
        run(s, all);
        auto& e = *s.p[0].eng;
        const auto& p = e.peerStats(0);
        r.waits = p.waits; r.gaps = p.gaps; r.back = p.extraBack; r.late = p.lateDropped; r.most = p.extraMax; r.now = p.extraNow; r.lost = p.aooLost;
        r.played = p.framesPlayed - p0; r.silent = p.framesSilent - s0; r.concealed = p.framesConcealed - c0; r.zeroed = p.framesZeroed - z0;
        r.ends = e.session().outputEndCount(OutputEnd::noReadySources);
        r.dropped = p.waitDropped;
        r.reserve = looks ? double(sum) / double(looks) * c.block / 48 : 0;
        e.close();
        s.p[0].own.tick();
        for (const auto& o : s.p[0].own.outages)
            if (o.heard && o.from >= sec(10.5)) {
                r.outages.push_back(o);
                r.out += o.frames; r.filled += o.filled; r.lasting += o.lasting();
                r.longest = std::max(r.longest, o.frames);
            }
        const auto& z = r.z();
        const auto b2 = [&](U i) { return std::fabs(double(z[i + 1]) - 2 * double(z[i]) + double(z[i - 1])); };
        for (U i = sec(9); i < sec(10.5); ++i) { r.own = std::max(r.own, b2(i)); r.peak = std::max(r.peak, double(std::fabs(z[i]))); }
        U where = 0;
        for (U i = sec(10.5); i + 1 < z.size(); ++i)
            if (b2(i) > r.bend) { r.bend = b2(i); where = i; }
        if (std::getenv("MDEV_WHERE")) {
            std::printf("WHERE %.5f (frame %llu, %llu in its block) bend %.4f:", double(where) / 48000, (unsigned long long)where, (unsigned long long)(where % c.block), r.bend);
            for (U i = where - 4; i < where + 5; ++i) std::printf(" %.4f", double(z[i]));
            std::printf("\n");
            for (const auto& [at, x] : r.extra) std::printf("  extra %.5f %llu\n", at, (unsigned long long)x);
            for (const auto& o : s.p[0].own.outages) std::printf("  out %.5f %llu frames, why %d\n", double(o.from) / 48000, (unsigned long long)o.frames, int(o.why));
        }
        return r;
    };
    const auto lateLine = [](const std::string& n, const Late& r) {
        std::printf("INFO %sout %zu times, %.1f ms in all, longest %.1f, filled %.1f, lasting %llu; waited %llu, gaps %llu; extra blocks: most %llu, handed back %llu, now %llu; late blocks dropped %llu; bend %.4f (own %.4f)\n", n.c_str(), r.outages.size(), double(r.out) / 48,
                    double(r.longest) / 48, double(r.filled) / 48, (unsigned long long)r.lasting, (unsigned long long)r.waits, (unsigned long long)r.gaps, (unsigned long long)r.most, (unsigned long long)r.back,
                    (unsigned long long)r.now, (unsigned long long)r.late, r.bend, r.own);
    };
    // No joint makes a step: conceal-resync's bound.
    const auto smooth = [](const Late& r) { return r.bend <= r.own + 4 * r.peak / 64; };
    const auto allAccounted = [](const Late& r) {
        const U sum = r.played + r.silent + r.concealed, all = r.z().size() - r.from;
        if (sum != all) std::printf("INFO not accounted: %lld of %llu\n", (long long)(all - sum), (unsigned long long)all);
        // Lost blocks are counted a frame wider on either side (addHole).
        // Zeros are counted by whole blocks (slotBlock): of one that was partly
        // skipped after a wait, up to half a block is still to be counted.
        const U due = r.dropped || r.s->p[0].eng->peerStats(0).waitLost ? r.s->block / 2 : 0;
        return sum == all || (sum > all && sum - all <= (2 + felt()) * r.lost + 2 + due);
    };
    const auto uneven = [](U seed, double ms, double until = 21) {  // up to `ms` late, 0.1 to 1 s apart
        std::vector<Rule> v;
        U x = seed * 7919 + 13;
        const auto next = [&x] { x = x * 6364136223846793005ull + 1442695040888963407ull; return double((x >> 33) % 100000) / 100000; };
        for (double t = 11 + next(); t < until; t += 0.1 + 0.9 * next()) v.push_back({0, t, t + ms * next() / 1000, 2, 0});
        return v;
    };
    for (const unsigned block : {256u, 128u, 64u})
        tests["adapt-late-" + std::to_string(block)] = [lateRun, lateLine, uneven, smooth, allAccounted, block] {
            U off = 0, on = 0, offN = 0, onN = 0;
            const double ms = block == 64 ? 20 : 28;
            for (U seed = 1; seed <= 4; ++seed) {
                LateCase c;
                c.block = block;
                c.rules = uneven(seed, ms);
                c.seconds = 24;
                const auto a = lateRun(c, false), b = lateRun(c, true);
                const std::string n = "adapt-late " + std::to_string(block) + ", " + std::to_string(seed) + ": ";
                lateLine(n + "off: ", a);
                lateLine(n + "on: ", b);
                off += a.out; on += b.out; offN += a.outages.size(); onN += b.outages.size();
                expect(b.ends == 0 && b.lasting == 0 && b.gaps == 0 && smooth(b), n + "the stream never stops, no step");
                expect(allAccounted(b), n + "original, blended in, filled and silent frames add up");
            }
            for (const bool wake : {false, true}) {  // without concealment; the worker wakes only when it asked to
                LateCase c;
                c.block = block;
                c.rules = uneven(5, ms);
                c.seconds = 24;
                c.conceal = wake;
                c.wake = wake;
                const auto a = lateRun(c, false), b = lateRun(c, true);
                const std::string n = "adapt-late " + std::to_string(block) + (wake ? ", worker wakes when asked: " : ", no concealment: ");
                lateLine(n + "off: ", a);
                lateLine(n + "on: ", b);
                expect(b.ends == 0 && b.lasting == 0 && b.gaps == 0 && b.out * 3 < a.out && allAccounted(b) && (wake || b.concealed == 0), n + "the stream never stops, less than a third of the time out");
            }
            std::printf("INFO adapt-late %u: out %.1f -> %.1f ms, %llu -> %llu times\n", block, double(off) / 48, double(on) / 48, (unsigned long long)offN, (unsigned long long)onN);
            expect(offN >= 5 && on * 4 < off && onN <= offN, "adapt-late " + std::to_string(block) + ": less than a quarter of the time without sound");
        };
    // Late once: out for as long as it is too late and no longer, nothing is
    // lost. Then the reserve is handed back: the delay goes back slowly, by
    // resampling only.
    for (const auto& [block, ms] : {std::pair<unsigned, double>{256, 25}, {128, 20}, {128, 30}, {64, 14}, {64, 20}})
        tests["adapt-once-" + std::to_string(block) + "-" + std::to_string(int(ms))] = [lateRun, lateLine, block, ms] {
            LateCase c;
            c.block = block;
            c.rules = {{0, 11.003, 11.003 + ms / 1000, 2, 0}};
            c.seconds = 160;
            c.noise = true;
            c.ppm = 0;
            const auto b = lateRun(c, true);
            c.seconds = 14;
            const auto a = lateRun(c, false);
            const std::string n = "adapt-once " + std::to_string(block) + ", " + std::to_string(int(ms)) + " ms: ";
            lateLine(n + "off: ", a);
            lateLine(n + "on: ", b);
            const auto at = [&](double from, double to) { return analyse(*b.s, 0, {1}, sec(from), sec(to)).src[0]; };
            const auto was = at(9, 10.9), held = at(12, 30), end = at(157, 159.5);
            std::printf("INFO %sdelay %.1f, %.1f, %.1f ms\n", n.c_str(), double(was.lag) / 48, double(held.lag) / 48, double(end.lag) / 48);
            expect(a.outages.size() == 1 && b.outages.size() == 1 && b.waits == 1 && b.gaps == 0 && b.out * 3 < a.out * 2 && b.out == b.most * block, n + "out only for the blocks that were too late");
            expect(clean(was) && clean(held) && std::labs(held.lag - was.lag - long(b.most * block)) <= 8, n + "later by just that, whole");
            double first = 0;
            for (std::size_t i = 1; i < b.extra.size() && !first; ++i) if (b.extra[i].second < b.extra[i - 1].second) first = b.extra[i].first;
            expect(first >= 31, n + "kept for 20 s at least");
            expect(b.now == 0 && b.back == b.most && b.s->p[0].eng->peerStats(0).guardActs == 1 && clean(end) && std::labs(end.lag - was.lag) <= long(block) + 8, n + "back at the delay before, by one dose");
        };
    // Longer than the reserve can grow, or simply lost: out no longer than
    // without it, and back at the delay before (BL-010 R2), whatever came late.
    tests["adapt-long"] = [lateRun, lateLine] {
        for (const auto& [block, ms, mode] : {std::tuple<unsigned, double, int>{256, 80, 2}, {128, 60, 2}, {128, 300, 2}, {64, 60, 2}, {128, 60, 1}, {64, 300, 1}}) {
            LateCase c;
            c.block = block;
            c.rules = {{0, 11.003, 11.003 + ms / 1000, mode, 0}};
            c.seconds = 16;
            c.noise = true;
            c.ppm = 0;
            const auto a = lateRun(c, false), b = lateRun(c, true);
            const std::string n = "adapt-long " + std::to_string(block) + ", " + std::to_string(int(ms)) + (mode == 1 ? " ms lost: " : " ms: ");
            lateLine(n + "off: ", a);
            lateLine(n + "on: ", b);
            const auto lag = [](const Late& x, double from, double to) { return analyse(*x.s, 0, {1}, sec(from), sec(to)).src[0]; };
            const auto was = lag(b, 9, 10.9), is = lag(b, 11.8, 15.5), other = lag(a, 11.8, 15.5);
            std::printf("INFO %sdelay before %.1f, after %.1f (without: %.1f) ms\n", n.c_str(), double(was.lag) / 48, double(is.lag) / 48, double(other.lag) / 48);
            expect(b.most * block < 960 + block && (mode == 1 || b.late > 0), n + "the reserve grows by 20 ms at most (whole blocks), what came late is dropped");
            expect(b.gaps == 1 && b.now == 0 && b.out <= a.out && clean(is) && is.lag <= was.lag + 8 && is.lag >= other.lag - 8, n + "not out for longer, then the delay as without it, no longer than before");
        }
    };
    // Late once, then a long stall: what was learned before the stall is kept,
    // for 20 s from the last change on.
    tests["adapt-kept"] = [lateRun, lateLine] {
        for (const auto& [block, ms] : {std::pair<unsigned, double>{256, 25}, {128, 20}, {64, 14}}) {
            LateCase c;
            c.block = block;
            c.rules = {{0, 11.003, 11.003 + ms / 1000, 2, 0}, {0, 20.003, 20.15, 2, 0}, {0, 29.003, 29.013 + ms / 1000, 2, 0}};
            c.seconds = 120;
            const auto b = lateRun(c, true);
            const std::string n = "adapt-kept " + std::to_string(block) + ": ";
            lateLine(n, b);
            U learned = 0, stalled = 0, grown = 0;
            double grew = 0, back = 0;
            for (const auto& [t, x] : b.extra) {
                if (t < 19) learned = x;
                if (t < 28) stalled = x;
                if (t > 29 && x > grown && !back) { grown = x; grew = t; }
                if (t > 29 && x < grown && !back) back = t;
            }
            std::printf("INFO %slearned %llu, after the stall %llu, grown again to %llu at %.2f s, handed back from %.2f s on\n", n.c_str(), (unsigned long long)learned, (unsigned long long)stalled, (unsigned long long)grown, grew, back);
            expect(learned > 0 && stalled == learned && grown > learned && back >= grew + 19.9, n + "as learned, also after the stall, and 20 s from the last change on");
        }
    };
    // The next participant in the slot starts without the last one's reserve.
    tests["adapt-reuse"] = [lateRun, lateLine] {
        LateCase c;
        c.rules = {{0, 11.003, 11.025, 2, 0}, {0, 16.003, 16.025, 2, 0}};  // the second one: the next participant's
        c.seconds = 18;
        U before = 0, after = 99;
        int slot = -1;
        c.fine = [&](double t, Sim& m) {
            auto& e = *m.p[0].eng;
            if (t < 13 || slot >= 0) return;
            if (!before) { before = e.peerStats(0).extraNow; e.removePeer(0); return; }
            e.reap();
            if ((slot = e.addPeer(*m.p[1].eng, 9)) >= 0) after = ~U(0);
        };
        const auto b = lateRun(c, true);
        after = b.s->p[0].eng->peerStats(0).extraMax;
        std::printf("INFO adapt-reuse: %llu blocks before, at most %llu after the same lateness, in slot %d, played %.1f ms\n", (unsigned long long)before, (unsigned long long)after, slot, double(b.s->p[0].eng->peerStats(0).framesPlayed) / 48);
        expect(before > 0 && slot == 0 && after > 0 && b.s->p[0].eng->peerStats(0).waitBlocks == after && b.s->p[0].eng->peerStats(0).framesPlayed > sec(3), "adapt-reuse: a new participant starts without a reserve");
    };
    // The report of C1 is against the configured buffer, as without the option.
    tests["adapt-margin"] = [lateRun] {
        for (const unsigned block : {256u, 128u, 64u}) {
            LateCase c;
            c.block = block;
            c.rules = {{0, 11.003, 11.028, 2, 0}};
            c.seconds = 16;
            const auto a = lateRun(c, false), b = lateRun(c, true);
            const auto &x = a.s->p[0].eng->peerStats(0).margin, &y = b.s->p[0].eng->peerStats(0).margin;
            const auto p = a.s->p[0].eng->advisedBlocks(0), q = b.s->p[0].eng->advisedBlocks(0);
            std::printf("INFO adapt-margin %u: too late %llu, %llu; worst %.1f, %.1f ms; advised %d, %d blocks\n", block, (unsigned long long)x.tooLate, (unsigned long long)y.tooLate, double(x.worstUs) / 1000, double(y.worstUs) / 1000, int(p), int(q));
            expect(x.tooLate > 0 && y.tooLate > 0 && std::abs(double(x.worstUs) - double(y.worstUs)) <= 1500 && std::abs(int(p) - int(q)) <= 1, "adapt-margin " + std::to_string(block) + ": the same report as without it");
        }
    };
    // Again and again nothing for a while: the only sender's silence is paid from
    // the 500 ms, waited for or lost, and the output locks (S7, APR-002, APR-006).
    tests["adapt-budget"] = [lateRun, lateLine] {
        for (const auto& [block, ms] : {std::pair<unsigned, double>{256, 24}, {128, 14}, {64, 14}}) {
            LateCase c;
            c.block = block;
            for (double t = 11; t < 26; t += 0.06) c.rules.push_back({0, t, t + ms / 1000, 1, 0});
            c.seconds = 26;
            U at = 0, held = 0, filled = 0, played = 0;
            c.fine = [&](double, Sim& m) {
                const auto& e = *m.p[0].eng;
                if (at || !e.session().outputEndCount(OutputEnd::noReadySources)) return;
                at = m.p[0].dev->left.size(); held = e.session().supplyHeldFrames(); filled = e.peerStats(0).framesConcealed; played = e.peerStats(0).framesPlayed;
            };
            const auto repaired = lateRun(c, true);  // answers come at once: out for less, out of the same budget
            const U last = at ? at : U(repaired.z().size());
            if (!at) held = repaired.s->p[0].eng->session().supplyHeldFrames();
            expect(held <= sec(0.5) + (last - sec(8)) / 10, "adapt-budget " + std::to_string(block) + ": also with repairs the hold keeps to its budget");
            c.more = [](Sim& s) { s.p[0].fault->answerUs = 80000; };  // too late: what is lost stays lost
            at = 0;
            const auto a = lateRun(c, false);
            const U off = std::exchange(at, 0);
            const auto b = lateRun(c, true);
            const std::string n = "adapt-budget " + std::to_string(block) + ": ";
            lateLine(n + "off: ", a);
            lateLine(n + "on: ", b);
            std::printf("INFO %slocked at %.2f s without, %.2f s with; held %.1f ms, filled %.1f ms\n", n.c_str(), double(off) / 48000, double(at) / 48000, double(held) / 48, double(filled) / 48);
            expect(off && at && at - sec(11) <= (off - sec(11)) * 3 / 2 && held <= sec(0.5) + (at - sec(8)) / 10 && filled <= held, n + "locks when the budget is spent");
        }
    };
    tests["adapt-lost"] = [lateRun, lateLine, smooth, allAccounted] {  // a short pause of which nothing ever comes: not played as zeros once more
        for (const auto& [block, ms] : {std::pair<unsigned, double>{256, 25}, {128, 20}, {64, 15}}) {
            LateCase c;
            c.block = block;
            c.rules = {{0, 11.003, 11.003 + ms / 1000, 1, 0}};
            c.seconds = 14;
            const auto a = lateRun(c, false), b = lateRun(c, true);
            const std::string n = "adapt-lost " + std::to_string(block) + ": ";
            lateLine(n + "off: ", a);
            lateLine(n + "on: ", b);
            const auto missing = [](const Late& r) { return r.silent + r.concealed; };
            std::printf("INFO %swithout an original %.1f -> %.1f ms\n", n.c_str(), double(missing(a)) / 48, double(missing(b)) / 48);
            expect(b.gaps == 0 && b.now == 0 && smooth(b) && missing(b) < missing(a) && double(missing(b)) / 48 <= ms + 2 * block / 48.0, n + "no longer than the pause, no delay left");
            expect(b.outages.size() == 1 && b.out + 2 * block >= missing(b) && allAccounted(b), n + "one interruption, all of it recorded");
        }
    };
    // Late and partly lost, again and again: no block counts as an original that
    // was none (found by review: up to a block for each wait that ended in loss).
    tests["adapt-account"] = [lateRun, lateLine, uneven, allAccounted] {
        for (const unsigned block : {256u, 128u, 64u}) {
            U lost = 0;
            for (U seed = 1; seed <= 3; ++seed) {
                LateCase c;
                c.block = block;
                c.rules = uneven(seed, 30);
                for (std::size_t i = 0; i < c.rules.size(); ++i) if (i % 3) c.rules[i].mode = 1, c.rules[i].loss = i % 3 == 1 ? 0 : 0.5;
                c.seconds = 23;
                const auto b = lateRun(c, true);
                const std::string n = "adapt-account " + std::to_string(block) + ", " + std::to_string(seed) + ": ";
                lateLine(n, b);
                lost += b.s->p[0].eng->peerStats(0).waitLost;
                std::printf("INFO %swaited for in vain %llu\n", n.c_str(), (unsigned long long)b.s->p[0].eng->peerStats(0).waitLost);
                expect(allAccounted(b), n + "original, filled and silent frames add up");
            }
            expect(lost > 0, "adapt-account " + std::to_string(block) + ": there were waits that ended in loss");
        }
    };
    // Nothing late: nothing changes, also with loss, another clock, uneven
    // callbacks, and a held-up worker of one's own (that is not the network).
    tests["adapt-same"] = [lateRun, lateLine] {
        for (int k = 0; k < 5; ++k) {
            LateCase c;
            const char* names[]{"nothing", "loss", "100 ppm", "uneven callbacks", "own worker held up"};
            if (k == 1) {  // no requests: those have more time with it (answer-*)
                c.rules = {{0, 11, 17, 1, 0.05}};
                c.more = [](Sim& s) { s.resend = 0; };
            }
            if (k == 2) c.ppm = 100;
            if (k == 3) c.sizes = {192, 64, 128, 256, 32, 96};
            if (k == 4) c.rx = {{11, 11.02}, {13, 13.04}};
            const auto a = lateRun(c, false), b = lateRun(c, true);
            const std::string n = std::string("adapt-same, ") + names[k] + ": ";
            lateLine(n, b);
            // Held up itself, more of what came meanwhile is still there to play.
            expect(b.most == 0 && b.waits == 0 && (k == 4 ? b.out <= a.out : a.z() == b.z()), n + (k == 4 ? "out no longer, no extra lead" : "bit-identical output, no extra lead"));
        }
    };
    // Data that comes later and later: one block at a time.
    tests["adapt-ramp"] = [lateRun, lateLine, smooth, allAccounted] {
        for (const unsigned block : {256u, 128u, 64u}) {
            LateCase c;
            c.block = block;
            for (int i = 0; i < 60; ++i) c.rules.push_back({0, 11 + 0.25 * i, 11 + 0.25 * i + (4 + 0.4 * i) / 1000, 2, 0});
            c.seconds = 27;
            const auto a = lateRun(c, false), b = lateRun(c, true);
            const std::string n = "adapt-ramp " + std::to_string(block) + ": ";
            lateLine(n + "off: ", a);
            lateLine(n + "on: ", b);
            expect(a.outages.size() >= 3 && b.out * 5 < a.out && smooth(b) && allAccounted(b), n + "less than a fifth of the time out, no step");
        }
    };
    // Late every 30 s: the reserve is given up too soon once, then kept.
    tests["adapt-again"] = [lateRun, lateLine] {
        LateCase c;
        for (double t = 11; t < 290; t += 30) c.rules.push_back({0, t, t + 0.022, 2, 0});
        c.seconds = 300;
        const auto b = lateRun(c, true);
        lateLine("adapt-again: ", b);
        U late = 0;
        for (const auto& o : b.outages) late += o.from > sec(200);
        expect(b.outages.size() >= 2 && b.outages.size() <= 5 && b.back > 0 && late == 0, "adapt-again: learns to keep it");
    };
    // Three: only the late one's delay changes, the other one's output is the same.
    tests["adapt-three"] = [lateRun, lateLine] {
        LateCase c;
        c.n = 3;
        c.noise = true;
        c.ppm = 0;
        c.rules = {{0, 11.003, 11.025, 2, 0}, {0, 13, 13.03, 2, 0}};
        c.seconds = 18;
        const auto b = lateRun(c, true);
        lateLine("adapt-three: ", b);
        const auto& q = b.s->p[0].eng->peerStats(1);
        const auto back = analyse(*b.s, 0, {1, 2}, sec(15), sec(17.5));
        const auto first = analyse(*b.s, 0, {1, 2}, sec(9), sec(10.9));
        print("adapt-three", 0, {1, 2}, back);
        const long before = first.src[0].lag;
        expect(b.waits == 2 && q.extraMax == 0 && q.waits == 0 && q.gaps == 0 && q.framesSilent == 0 && q.framesConcealed == 0 && clean(back.src[1]) && back.src[1].lag == first.src[1].lag,
               "adapt-three: the other participant is heard whole, at its own delay");
        expect(clean(back.src[0]) && std::labs(back.src[0].lag - before - long(b.now * 128)) <= 8, "adapt-three: the late one is heard again, later by the extra lead");
    };
    // BL-010 R2: trouble while the reserve changes, more of it while the stream
    // comes back, Stop, and a participant that leaves meanwhile.
    static constexpr const char* troubles[]{"policy-trouble-low", "adapt-trouble", "policy-trouble-stability"};
    static constexpr const char* stops[]{"policy-stop-low", "adapt-stop", "policy-stop-stability"};
    for (int k = 0; k < 3; ++k) tests[troubles[k]] = [lateRun, lateLine, smooth, allAccounted, k] {
        struct { const char* name; std::vector<Rule> rules; } const cases[]{
            {"late again while it grows", {{0, 11.003, 11.017, 2, 0}, {0, 11.03, 11.06, 2, 0}, {0, 11.07, 11.10, 2, 0}}},
            {"late again right after the wait", {{0, 11.003, 11.025, 2, 0}, {0, 11.027, 11.05, 2, 0}, {0, 11.052, 11.08, 2, 0}}},
            {"lost while late", {{0, 11.003, 11.02, 2, 0}, {0, 11.02, 11.03, 1, 0}, {0, 11.03, 11.045, 2, 0}}},
            {"stops while late, late while it comes back", {{0, 11.003, 11.02, 2, 0}, {0, 11.02, 11.1, 1, 0}, {0, 11.115, 11.13, 2, 0}, {0, 11.14, 11.17, 2, 0}}},
            {"late while blocks are handed back", {{0, 11.003, 11.028, 2, 0}, {0, 33, 33.03, 2, 0}, {0, 40, 40.025, 2, 0}, {0, 52, 52.03, 2, 0}}},
            {"5 % lost and late", {{0, 11, 11.01, 2, 0}, {0, 11.01, 11.5, 1, 0.05}, {0, 11.5, 11.525, 2, 0}, {0, 11.525, 12.5, 1, 0.05}, {0, 12.5, 12.53, 2, 0}, {0, 12.53, 14, 1, 0.05}}}};
        for (const unsigned block : {256u, 128u, 64u})
            for (const auto& x : cases) {
                LateCase c;
                c.block = block;
                c.rules = x.rules;
                c.seconds = x.rules.back().to > 20 ? 56 : 20;
                c.policy = P2Config::Adaptive::Policy(k);
                const auto a = lateRun(c, false), b = lateRun(c, true);
                const std::string n = std::string(troubles[k]) + " " + std::to_string(block) + ", " + x.name + ": ";
                lateLine(n + "off: ", a);
                lateLine(n + "on: ", b);
                expect(b.ends == 0 && b.lasting == 0 && b.out <= a.out && smooth(b) && allAccounted(b) && b.s->p[0].dev->overCeiling == 0, n + "heard again by itself, not out for longer than without, no step");
            }
    };
    // Stop, a device fault, a lost lease, and the participant leaving, each
    // while the reserve grows, is handed back, and while the stream comes back.
    for (int k = 0; k < 3; ++k) tests[stops[k]] = [lateRun, lateLine, k] {
        const char* hows[]{"Stop", "device fault", "lease revoked", "leaves"};
        const char* whens[]{"while it waits", "while it is handed back", "while it comes back"};
        for (int when = 0; when < 3; ++when)
            for (int how = 0; how < 4; ++how) {
                LateCase c;
                c.rules = {{0, 11.003, 11.003 + (when == 2 ? 0.08 : k == 2 ? 0.038 : 0.028), 2, 0}};
                c.policy = P2Config::Adaptive::Policy(k);
                c.seconds = when == 1 ? (k == 2 ? 150 : 60) : 14;
                U at = 0;
                double since = 0;
                bool recovered = false;
                c.fine = [&](double t, Sim& m) {
                    auto& e = *m.p[0].eng;
                    const auto& p = e.peerStats(0);
                    const bool now = when == 0 ? p.waitBlocks >= 2 : when == 1 ? p.extraBack >= 1 : p.lateDropped >= 1;
                    if (!at && now) {
                        at = m.p[0].dev->left.size();
                        since = t;
                        if (how == 0) e.emergencyStop();
                        if (how == 1) m.p[0].dev->fail();
                        if (how == 2) sessionOf(e).revoke(e.authority());
                        if (how == 3) e.removePeer(0);
                    }
                    if (at && how == 0 && !recovered && t >= since + 0.5) { recovered = true; m.p[0].own.recover(); }
                };
                const auto b = lateRun(c, true);
                const auto& z = b.z();
                const U until = how == 0 ? at + sec(0.49) : U(z.size());  // Recover: from the next callback on
                U sounding = 0, back = 0;
                for (U i = at; i < until; ++i) sounding += z[i] != 0;
                for (U i = until + sec(0.3); i < z.size(); ++i) back += z[i] != 0;
                const std::string n = std::string(stops[k]) + ", " + hows[how] + " " + whens[when] + ": ";
                lateLine(n, b);
                std::printf("INFO %sat %.4f s, %llu frames sound after it, %llu later\n", n.c_str(), double(at) / 48000, (unsigned long long)sounding, (unsigned long long)back);
                expect(at && sounding == 0 && (how != 0 || back > sec(0.9)), n + "silent from the next callback on, until an explicit Recover");
            }
    };
    // The other end has blocks of another size, a clock 100 ppm away, or
    // callbacks of uneven size: late, lost, and out for long.
    tests["adapt-mixed"] = [lateRun, lateLine, uneven] {
        struct { const char* name; unsigned block, sent; double ppm; std::vector<unsigned> sizes; } const cases[]{
            {"256 to 64", 64, 256, 30, {}}, {"64 to 256", 256, 64, 30, {}}, {"128 to 64, 100 ppm", 64, 128, 100, {}}, {"-100 ppm", 128, 128, -100, {}},
            {"uneven callbacks", 128, 128, 30, {192, 64, 128, 256, 32, 96}}, {"callbacks of 512", 128, 128, 30, {512}}, {"callbacks of 48", 64, 64, 30, {48}}};
        for (const auto& x : cases) {
            LateCase c;
            c.block = x.block;
            c.ppm = x.ppm;
            c.sizes = x.sizes;
            c.rules = uneven(3, 26, 19);
            c.rules.push_back({0, 21.003, 21.2, 2, 0});
            c.rules.push_back({0, 22.003, 22.1, 1, 0});
            c.seconds = 26;
            c.more = [&x](Sim& s) {
                s.p[1].block = x.sent;
                s.sizes[1] = {x.sent};
                if (!x.sizes.empty() && x.sizes[0] == 512) s.lead = 6;
            };
            const auto a = lateRun(c, false), b = lateRun(c, true);
            const std::string n = std::string("adapt-mixed, ") + x.name + ": ";
            lateLine(n + "off: ", a);
            lateLine(n + "on: ", b);
            U end = 0;
            for (U i = sec(24); i < b.z().size(); ++i) end += b.z()[i] != 0;
            expect(b.lasting == 0 && b.ends == 0 && b.out <= a.out && end > sec(1.9) && b.bend <= b.own + 4 * b.peak / 64, n + "heard again by itself every time, out for less, no step");
        }
    };
    // BL-030: a sender whose device callback spans many network blocks: they
    // come at once, every time. That is no backlog: it is heard, also after an
    // outage. Listener 0 has small callbacks and a lead that covers the bursts.
    for (const auto& [block, size] : {std::pair<unsigned, unsigned>{128, 1024}, {64, 512}, {64, 1024}, {128, 512}, {128, 384}, {256, 768}, {128, 768}, {64, 192}})
        for (const bool on : {false, true}) {
            if (size / block > 12 && !on) continue;  // more at once than AOO's queue holds
            tests["resync-bursts-" + std::to_string(size) + "-" + std::to_string(block) + (on ? "-adapt" : "")] = [lateRun, lateLine, block, size, on] {
                LateCase c;
                c.block = block;
                c.noise = true;
                c.ppm = 0;
                c.seconds = 24;
                c.rules = {{0, 12.003, 12.1, 1, 0}, {0, 16.003, 16.1, 2, 0}};
                c.more = [block, size](Sim& s) {
                    s.sizes[1] = {size};
                    s.lead = size / block + 2;
                };
                const auto b = lateRun(c, on);
                const std::string n = "resync-bursts " + std::to_string(size) + "/" + std::to_string(block) + (on ? ", adaptive: " : ": ");
                lateLine(n, b);
                const auto& p = b.s->p[0].eng->peerStats(0);
                const auto x = analyse(*b.s, 0, {1}, sec(19), sec(23.5)).src[0], w = analyse(*b.s, 0, {1}, sec(9), sec(11.9)).src[0];
                std::printf("INFO %sstale resets %llu, delay %.1f, %.1f ms\n", n.c_str(), (unsigned long long)p.staleResets, double(w.lag) / 48, double(x.lag) / 48);
                expect(b.outages.size() >= 1 && b.outages.size() <= 3 && b.lasting == 0 && clean(w) && clean(x) && b.out < sec(0.3) && x.lag <= w.lag + 2 * long(block) + 8 && x.lag >= w.lag - 2 * long(block) - 8, n + "heard, and again after an outage, at the delay before");
            };
        }
    // Data that always comes in bursts, which the stream plays through, and an
    // outage: it comes back (found by review: never, with the option on).
    tests["adapt-return"] = [lateRun, lateLine] {
        for (const auto& [block, held, every] : {std::tuple<unsigned, double, double>{128, 8, 11.8}, {128, 8, 13}, {128, 9, 13.9}, {256, 15, 21}, {256, 18, 24}, {64, 6, 10}}) {
            LateCase c;
            c.block = block;
            for (double t = 9; t < 11; t += every / 1000) c.rules.push_back({0, t, t + held / 1000, 2, 0});
            c.rules.push_back({0, 11, 11.1, 1, 0});
            for (double t = 11.1; t < 15; t += every / 1000) c.rules.push_back({0, t, t + held / 1000, 2, 0});
            c.seconds = 15;
            const auto a = lateRun(c, false), b = lateRun(c, true);
            const std::string n = "adapt-return " + std::to_string(block) + ", " + std::to_string(held).substr(0, 4) + " of " + std::to_string(every).substr(0, 4) + " ms: ";
            lateLine(n + "off: ", a);
            lateLine(n + "on: ", b);
            expect(b.lasting == 0 && b.ends == 0 && b.longest <= a.longest + 4 * block, n + "back as soon as without it");
        }
    };
    // What is not such a rhythm: two ordinary stalls in a row, the second one
    // before the stream is back. Their backlog must not stay as a delay (found
    // by review: +48 ms for minutes).
    tests["resync-twice"] = [lateRun, lateLine] {
        for (const auto& [block, a, b, c0, d] : {std::tuple<unsigned, double, double, double, double>{256, 11.003, 11.04193, 11.05367, 11.10433},
                                                 {128, 11.003, 11.02247, 11.02567, 11.04833}, {64, 11.003, 11.01273, 11.01433, 11.03100}})
            for (const bool on : {false, true}) {
                LateCase c;
                c.block = block;
                c.noise = true;
                c.ppm = 0;
                c.seconds = 17;
                c.rules = {{0, a, b, 2, 0}, {0, c0, d, 2, 0}};
                const auto x = lateRun(c, on);
                const std::string n = "resync-twice " + std::to_string(block) + (on ? ", adaptive: " : ": ");
                lateLine(n, x);
                const auto w = analyse(*x.s, 0, {1}, sec(9), sec(10.9)).src[0], e = analyse(*x.s, 0, {1}, sec(12), sec(16.5)).src[0];
                std::printf("INFO %sdelay %.1f, %.1f ms\n", n.c_str(), double(w.lag) / 48, double(e.lag) / 48);
                expect(!x.outages.empty() && x.lasting == 0 && clean(w) && clean(e) && e.lag <= w.lag + long(x.now * block) + 8, n + "no backlog left as a delay");
            }
    };
    // The rhythm for long: the occupancy control must not take it for an excess
    // and drain it until the stream breaks (found by review, after 6 minutes).
    tests["resync-bursts-long"] = [lateRun, lateLine] {
        LateCase c;
        c.noise = true;
        c.ppm = 0;
        c.seconds = 450;
        c.more = [](Sim& s) { s.sizes[1] = {1024}; s.lead = 10; s.noRef = true; };
        const auto b = lateRun(c, false);
        lateLine("resync-bursts-long: ", b);
        const auto& p = b.s->p[0].eng->peerStats(0);
        std::printf("INFO resync-bursts-long: occupancy control %llu times\n", (unsigned long long)p.guardActs);
        expect(b.gaps == 0 && b.outages.empty() && b.ends == 0 && b.played > sec(439), "resync-bursts-long: heard all the time");
    };
    // Uneven callbacks and an outage every 3.3 s: each is over as soon as without
    // the option, the 20th like the first (found by review: AOO's queue was cut
    // a little shorter each time, until it ran out by itself).
    tests["adapt-often"] = [lateRun, lateLine] {
        for (const auto& [block, jitter, ms] : {std::tuple<unsigned, double, double>{64, 5, 60}, {64, 3, 60}, {128, 3, 60}, {256, 2, 80}}) {
            LateCase c;
            c.block = block;
            c.jitterMs = jitter;
            for (int i = 0; i < 20; ++i) c.rules.push_back({0, 11 + 3.31 * i, 11 + 3.31 * i + ms / 1000, 2, 0});
            c.seconds = 80;
            const auto a = lateRun(c, false), b = lateRun(c, true);
            const std::string n = "adapt-often " + std::to_string(block) + ", " + std::to_string(int(jitter)) + " ms: ";
            lateLine(n + "off: ", a);
            lateLine(n + "on: ", b);
            expect(b.lasting == 0 && b.ends == 0 && b.out <= a.out && b.longest <= a.longest + 2 * block, n + "each as short as without it");
        }
    };
    // The participant's very first data comes late in a burst: that is no reserve.
    tests["adapt-first"] = [lateRun, lateLine] {
        for (const unsigned block : {256u, 128u, 64u}) {
            LateCase intime;
            intime.block = block;
            intime.noise = true;
            intime.ppm = 0;
            intime.seconds = 12;
            const auto r = lateRun(intime, false);
            const auto start = analyse(*r.s, 0, {1}, sec(9), sec(11.5)).src[0];
            for (const double ms : {50.0, 100.0, 200.0}) {
                LateCase c;
                c.block = block;
                c.noise = true;
                c.ppm = 0;
                c.rules = {{0, 0, 1 + ms / 1000, 2, 0}};
                c.seconds = 12;
                const auto a = lateRun(c, false), b = lateRun(c, true);
                const std::string n = "adapt-first " + std::to_string(block) + ", " + std::to_string(int(ms)) + " ms: ";
                const auto x = analyse(*a.s, 0, {1}, sec(9), sec(11.5)).src[0], y = analyse(*b.s, 0, {1}, sec(9), sec(11.5)).src[0];
                std::printf("INFO %sdelay without %.1f, with %.1f ms\n", n.c_str(), double(x.lag) / 48, double(y.lag) / 48);
                // BL-031: without the option neither. A start in time, or the one
                // block more that some starts leave (docs/START_TRIM.md).
                expect(clean(x) && clean(y) && x.lag <= start.lag + long(block) + 8 && y.lag <= start.lag + long(block) + 8, n + "as a start in time, with and without it");
            }
        }
    };
    // BL-031, default options: the first data of a participant comes 20-250 ms
    // late, all at once. Its time is past before it is ever heard: it must not
    // stay as a delay (before: up to 48 ms more, for minutes). What follows is
    // even (0), uneven (1), or always in clumps (2).
    for (const unsigned block : {256u, 128u, 64u})
        tests["first-late-" + std::to_string(block)] = [lateRun, block] {
            LateCase intime;
            intime.block = block;
            intime.noise = true;
            intime.ppm = 0;
            intime.seconds = 12;
            const auto r = lateRun(intime, false);
            const auto start = analyse(*r.s, 0, {1}, sec(9), sec(11.5)).src[0];
            expect(clean(start) && r.late == 0 && r.gaps == 0, "first-late " + std::to_string(block) + ": a start in time loses nothing");
            U dropped = 0;
            const double period = double(block) / 48, held = 2 * period;
            for (int kind = 0; kind < 3; ++kind) {
                long most = 0, least = 1 << 20;
                U gaps = 0;
                bool good = true;
                for (const int seed : {0, 2, 4, 6}) {
                    LateCase c = intime;
                    c.ppm = seed % 3 * 10;
                    U x = U(seed + 1) * 7919 + 13;
                    const auto next = [&x] { x = x * 6364136223846793005ull + 1442695040888963407ull; return double((x >> 33) % 100000) / 100000; };
                    const double from = 1.02 + 0.23 * next();
                    c.rules = {{0, 0, from, 2, 0}};
                    if (kind == 1) for (double t = 1.3; t < 12; t += 0.1 + 0.4 * next()) c.rules.push_back({0, t, t + 1.7 * period * next() / 1000, 2, 0});
                    if (kind == 2) for (double t = from + 0.001; t < 12; t += (held + period * (0.7 + 2 * next())) / 1000) c.rules.push_back({0, t, t + held * (0.6 + 0.4 * next()) / 1000, 2, 0});
                    const auto a = lateRun(c, false);
                    const auto w = analyse(*a.s, 0, {1}, sec(9), sec(11.5)).src[0];
                    good &= clean(w);
                    most = std::max(most, long(w.lag));
                    least = std::min(least, long(w.lag));
                    gaps += a.gaps;
                    dropped += a.late;
                }
                const std::string n = "first-late " + std::to_string(block) + ", then " + (kind == 0 ? "even" : kind == 1 ? "uneven" : "in clumps") + ": ";
                std::printf("INFO %sdelay %.1f to %.1f ms (in time %.1f), %llu gaps\n", n.c_str(), double(least) / 48, double(most) / 48, double(start.lag) / 48, (unsigned long long)gaps);
                // Uneven, clumps: what never ran out in 100 ms goes, the rest stays.
                expect(good && gaps == 0 && least >= start.lag - long(block) - 8 && most <= start.lag + long(kind == 0 ? 1 : 3) * long(block) + 8, n + "no delay left, no gap");
            }
            // 128: these starts leave none behind; first-late-join has them.
            expect(dropped > 0 || block == 128, "first-late " + std::to_string(block) + ": late blocks were dropped");
        };
    // The same for one who joins while the others are heard: nothing of theirs
    // is touched, and it plays without a gap from its first block on.
    tests["first-late-join"] = [lateRun] {
        for (const unsigned block : {256u, 128u, 64u}) {
            LateCase c;
            c.block = block;
            c.noise = true;
            c.ppm = 0;
            c.n = 3;
            c.hold = 0;
            c.seconds = 14.5;
            c.rules = {{1, 0, 11, 1, 0}};  // the second slot of listener 0
            const auto a = lateRun(c, false);  // joins in time
            const auto x = analyse(*a.s, 0, {1, 2}, sec(12), sec(14));
            U dropped = 0;
            // The path stalls just after the first data (what comes before the
            // format is known is never queued): up to staleArrivals (6) blocks
            // at once, and more.
            for (const double after : {4.0, 9.0})
                for (const double blocks : {5.0, 6.5, 24.0}) {
                    c.rules.resize(1);
                    c.rules.push_back({1, 11 + after / 1000, 11 + after / 1000 + blocks * block / 48000, 2, 0});
                    const auto b = lateRun(c, false);
                    const std::string n = "first-late-join " + std::to_string(block) + ", " + std::to_string(int(blocks)) + " blocks after " + std::to_string(int(after)) + " ms: ";
                    const auto y = analyse(*b.s, 0, {1, 2}, sec(12), sec(14));
                    const auto& p = b.s->p[0].eng->peerStats(1);
                    dropped += p.lateDropped;
                    std::printf("INFO %sdelay of who joins: in time %.1f, late %.1f ms; %llu late blocks dropped\n", n.c_str(), double(x.src[1].lag) / 48, double(y.src[1].lag) / 48, (unsigned long long)p.lateDropped.load());
                    expect(clean(y.src[0]) && y.src[0].lag == x.src[0].lag && b.gaps == 0 && b.ends == 0, n + "the other goes on as before");
                    // A stall that begins once it plays is an ordinary outage: one gap.
                    expect(clean(x.src[1]) && clean(y.src[1]) && p.gaps <= (p.lateDropped ? 0u : 1u) && y.src[1].lag <= x.src[1].lag + long(block) + 8, n + "heard, no later than one in time");
                }
            expect(dropped > 0, "first-late-join " + std::to_string(block) + ": late blocks were dropped");
        }
    };
    // What is queued only because data always comes in clumps is needed: not
    // dropped (found by review: the first rule looked at the short resync alone,
    // and this one then had 278 gaps in 9 s). Default options, no hold: a gap
    // would lock the output. The last: a late first burst, then more stalls.
    tests["first-late-needed"] = [] {
        struct Case { const char* name; unsigned block; double from, held, every, stall; U most; };
        for (const auto& k : {Case{"clumps", 128, 3.0168031283797334, 0.017593226666666666, 0.03226730666666666, 0, 0},
                              Case{"clumps, late", 128, 3.0168031283797334, 0.017593226666666666, 0.03226730666666666, 0.043, 0},
                              Case{"late, uneven", 256, 3.009, 0, 0, 0.032, 99}}) {
            auto s = build(2);
            s->block = k.block;
            s->lead = k.block == 256 ? 2 : 3;
            s->aooMs = k.block == 256 ? 10 : 5;
            s->sizes = {{k.block}, {k.block}};
            s->seconds = 12;
            s->p[0].fault = std::make_unique<FaultPlan>();
            auto& rules = s->p[0].fault->rules;
            s->p[0].fault->lossByTime = true;
            const double join = k.every > 0 ? 3.0148345 : 3;
            rules.push_back({0, 0, join, 1, 0});
            double t = k.from;
            if (k.stall > 0) { rules.push_back({0, t, t + k.stall, 2, 0}); t += k.stall + 0.002; }
            U x = 40 * 7919 + 13;
            const auto next = [&x] { x = x * 6364136223846793005ull + 1442695040888963407ull; return double((x >> 33) % 100000) / 100000; };
            while (t < 12) {
                const double held = k.every > 0 ? k.held : 0.008 * next();
                rules.push_back({0, t, t + held, 2, 0});
                t += k.every > 0 ? k.every : held + 0.05 * next() + 0.0002;
            }
            make(*s, 1);
            s->p[1].dev->ppm = 19.5744;
            s->p[0].recoverAt = join + 0.4;
            s->p[1].recoverAt = 1;
            mesh(*s, 2);
            run(*s, {0, 1});
            const auto& e = *s->p[0].eng;
            const auto& p = e.peerStats(0);
            const auto w = analyse(*s, 0, {1}, sec(5), sec(11.5)).src[0];
            const std::string n = std::string("first-late-needed, ") + k.name + ": ";
            std::printf("INFO %sdelay %.1f ms, %llu gaps, %llu late blocks dropped\n", n.c_str(), double(w.lag) / 48, (unsigned long long)p.gaps.load(), (unsigned long long)p.lateDropped.load());
            expect(clean(w) && p.gaps == 0 && e.session().outputEndCount(OutputEnd::noReadySources) == 0 && p.lateDropped <= k.most, n + "no gap, no lock");
            if (k.most) expect(p.lateDropped > 0, n + "late blocks were dropped");
        }
    };
    // Clocks apart for good: the occupancy control is at work again and again.
    // The reserve is handed back all the same.
    tests["adapt-drift"] = [lateRun, lateLine] {
        for (const double ppm : {50.0, -50.0}) {
            LateCase c;
            c.rules = {{0, 11.003, 11.025, 2, 0}};
            c.seconds = 300;
            c.more = [ppm](Sim& s) { s.p[1].hostPpm = ppm; };
            const auto b = lateRun(c, true);
            const std::string n = "adapt-drift " + std::to_string(int(ppm)) + " ppm: ";
            lateLine(n, b);
            U most = 0;
            for (const auto& [t, x] : b.extra) if (t > 200) most = std::max(most, x);
            std::printf("INFO %soccupancy control %llu times, at most %llu blocks after 200 s\n", n.c_str(), (unsigned long long)b.s->p[0].eng->peerStats(0).guardActs, (unsigned long long)most);
            expect(b.back > 0 && (ppm < 0 || (b.now == 0 && most == 0)), n + "the reserve is handed back");
        }
    };
    // Without a hold a wait is still an output without a source: it locks (S7).
    tests["adapt-hold-off"] = [lateRun, lateLine] {
        LateCase c;
        c.rules = {{0, 11.003, 11.025, 2, 0}};
        c.hold = 0;
        c.seconds = 14;
        const auto a = lateRun(c, false), b = lateRun(c, true);
        lateLine("adapt-hold-off: ", b);
        expect(a.ends == 1 && b.ends == 1 && a.z() == b.z(), "adapt-hold-off: locks at the same callback");
        const P2Config d{};
        expect(!d.adaptive.on && !d.slackPerPeer, "adapt-hold-off: off by default");
    };

    // BL-011 (docs/OCCUPANCY_BL011.md): the delay goes back to the one before, no
    // further, and what comes while it does is not left for minutes. Listener
    // 0's device stands still for 35 ms (hardware clock) at `at`; both modes.
    struct GoalRun { std::vector<std::pair<double, long>> lag; long before{}, top{}, least{}, end{}; double backAt{-1}; U acts{}, gaps{}, bad{}, ends{}, dry{}; };
    const auto goalRun = [](unsigned block, int occ, std::vector<double> at, double seconds, double ppm, double hostPpm = 0, double jitterMs = 0, U phase = 667, double stallMs = 35) {
        auto s = build(2);
        s->openGapUs = phase;
        s->block = block;
        s->lead = block == 256 ? 2 : block == 128 ? 3 : 4;
        s->aooMs = block == 256 ? 10 : 5;
        s->seconds = seconds;
        s->occ = occ;
        s->sizes = {{block}, {block}};
        s->p[0].rec.supplyHoldMs = 500;
        make(*s, 1);
        s->p[0].dev->stallMode = 2;
        for (const double t : at) s->p[0].dev->stalls.push_back({t, stallMs});
        s->p[0].dev->ppm = ppm;
        s->p[1].dev->ppm = -ppm;
        s->p[1].hostPpm = hostPpm;
        for (auto& q : s->p) q.dev->jitterUs = U(jitterMs * 1000);
        mesh(*s, 2);
        U gaps = 0;
        s->fine = [&, last = at.back()](double t, Sim& m) { if (t < last + 1) gaps = m.p[0].eng->peerStats(0).gaps; };
        run(*s, {0, 1});
        GoalRun r;
        const auto& e = *s->p[0].eng;
        r.acts = e.peerStats(0).guardActs; r.gaps = e.peerStats(0).gaps - gaps; r.ends = e.session().outputEndCount(OutputEnd::noReadySources); r.dry = e.stats().rxSlackTicks;
        const auto w = [&](double from, double to) { const auto x = analyse(*s, 0, {1}, sec(from), sec(to)).src[0]; r.bad += !clean(x); return x.lag; };
        r.before = w(at.front() - 3, at.front() - 1);
        r.least = std::numeric_limits<long>::max();
        for (double t = at.back() + 1; t + 2 <= seconds; t += 4) {
            // The lag is in frames of two devices: without what their rates alone add since `before`.
            const long x = w(t, t + 1) - std::lround((t + 2 - at.front()) * 48000 * 2 * ppm * 1e-6);
            r.lag.push_back({t - at.back(), x});
            r.top = std::max(r.top, x);
            r.least = std::min(r.least, x);
            if (r.backAt < 0 && x <= r.before + long(block)) r.backAt = t - at.back();
            r.end = x;
        }
        return r;
    };
    const auto goalLine = [](const std::string& n, const GoalRun& r) {
        std::printf("INFO %sdelay %ld frames before, most %ld, least %ld, at the end %ld; within a block after %.0f s; doses %llu, gaps %llu, output ends %llu, ticks waited %llu, windows not whole %llu\n", n.c_str(), r.before, r.top, r.least, r.end, r.backAt,
                    (unsigned long long)r.acts, (unsigned long long)r.gaps, (unsigned long long)r.ends, (unsigned long long)r.dry, (unsigned long long)r.bad);
        if (std::getenv("MDEV_WHERE")) { for (const auto& [t, x] : r.lag) std::printf(" %.0f:%ld", t, x); std::printf("\n"); }
    };
    // Two stalls of listener 0's device, 10 s apart. Mode 3 (the default) fixes
    // its dose while AOO still follows the one before: too much is drained,
    // too late, or the rest waits for minutes. At 256 the queue runs dry a
    // minute later: an interruption without any fault (known defect, kept as
    // evidence for the choice of a default). Mode 4 drains what is there.
    for (const unsigned block : {256u, 128u, 64u})
        tests["goal-" + std::to_string(block)] = [goalRun, goalLine, block] {
            const long B = long(block);
            for (const bool twice : {false, true}) {
                const std::string n = "goal " + std::to_string(block) + (twice ? ", two stalls, " : ", one stall, ");
                const std::vector<double> at = twice ? std::vector<double>{20, 30} : std::vector<double>{20};
                const auto a = goalRun(block, 3, at, at.back() + 150, 0), b = goalRun(block, 4, at, at.back() + 150, 0);
                goalLine(n + "mode 3: ", a);
                goalLine(n + "mode 4: ", b);
                if (block == 256 && twice) expect(a.gaps == 1 && a.dry > 0, n + "mode 3 drains the queue dry (known defect)");
                expect(b.bad == 0 && b.gaps == 0 && b.ends == 0 && b.dry == 0, n + "mode 4: heard whole, never dry");
                expect(b.least >= b.before - B && b.end <= b.before + B && b.end - b.least <= 8, n + "mode 4: back within a block of the delay before, not past it");
                expect(b.backAt >= 0 && b.backAt <= 5 + double(b.top - b.before) / 48000 / 250e-6 + 21, n + "mode 4: as soon as 250 ppm allow");
            }
        };
    // The clocks of the two machines differ, the devices do, callbacks are uneven.
    tests["goal-drift"] = [goalRun, goalLine] {
        struct { const char* name; unsigned block; double ppm, host, jitter; } const cases[]{{"256, clock +60 ppm", 256, 0, 60, 0}, {"128, devices 100 ppm apart", 128, 50, 0, 0}, {"128, uneven", 128, 0, 0, 3}};
        for (const auto& c : cases) {
            const auto b = goalRun(c.block, 4, {20, 30}, 180, c.ppm, c.host, c.jitter);
            const std::string n = std::string("goal-drift ") + c.name + ": ";
            goalLine(n, b);
            expect(b.bad == 0 && b.gaps == 0 && b.ends == 0 && b.dry == 0 && b.least >= b.before - long(c.block) && b.end <= b.before + 2 * long(c.block), n + "heard whole, within a block below and two above the delay before");
        }
    };
    // BL-004: the two machines' own clocks differ (nothing else is wrong): the
    // queue of one of them runs down by that much, 128 frames in 133 s at 20 ppm.
    struct HostRun { std::vector<std::pair<double, long>> lag; std::unique_ptr<Sim> s; U gaps{}, ends{}, bad{}; double first{-1}; long before{}, least{}, most{}, end{}, frames{}; double corr{}; };
    const auto hostRun = [](unsigned block, int occ, double hostPpm, double seconds, double hold, double jitterMs = 0, double devPpm = 0, std::function<void(Sim&)> more = {}, Event also = {}, bool adapt = false, std::function<void(Sim&)> before = {}) {
        HostRun r;
        r.s = build(2);
        auto& s = *r.s;
        s.block = block;
        s.lead = block == 256 ? 2 : block == 128 ? 3 : 4;
        s.aooMs = block == 256 ? 10 : 5;
        s.seconds = seconds;
        s.occ = occ;
        s.adapt = adapt;
        s.sizes = {{block}, {block}};
        if (hold > 0) s.p[0].rec.supplyHoldMs = unsigned(hold);
        s.wakeTimes = true;  // the worker looks only when it asked to, as the real one
        s.p[1].hostPpm = hostPpm;  // before make: the engine's clock
        if (before) before(s);
        make(s, 1);
        s.p[0].dev->ppm = devPpm;
        for (auto& q : s.p) q.dev->jitterUs = U(jitterMs * 1000);
        if (more) more(s);
        mesh(s, 2);
        s.fine = [&](double t, Sim& m) { if (r.first < 0 && t > 10 && m.p[0].eng->peerStats(0).gaps) r.first = t; if (also) also(t, m); };
        run(s, {0, 1});
        const auto& p = s.p[0].eng->peerStats(0);
        r.gaps = p.gaps; r.ends = s.p[0].eng->session().outputEndCount(OutputEnd::noReadySources); r.corr = double(p.corrMaxMilliPpm) / 1000;
        r.least = std::numeric_limits<long>::max();
        for (double t = 12; t + 2 <= seconds; t += 5) {
            const auto x = analyse(s, 0, {1}, sec(t), sec(t + 1)).src[0];
            r.bad += !clean(x);
            if (x.lag < 0) { r.lag.push_back({t, -1}); r.least = r.end = -1; continue; }  // not heard (or, devices far apart, beyond what can be measured)
            const long lag = x.lag - std::lround((t - 12) * 48000 * devPpm * 1e-6);
            if (r.lag.empty()) r.before = lag;
            r.lag.push_back({t, lag});
            r.least = std::min(r.least, lag); r.most = std::max(r.most, lag); r.end = lag;
        }
        return r;
    };
    const auto hostLine = [](const std::string& n, const HostRun& r) {
        std::printf("INFO %sdelay %ld frames at first, %ld to %ld, at the end %ld; gaps %llu (first at %.0f s), output ends %llu, windows not whole %llu, ticks waited %llu, correction at most %.0f ppm\n", n.c_str(), r.before, r.least, r.most, r.end,
                    (unsigned long long)r.gaps, r.first, (unsigned long long)r.ends, (unsigned long long)r.bad, (unsigned long long)r.s->p[0].eng->stats().rxSlackTicks.load(), r.corr);
        if (std::getenv("MDEV_WHERE")) { for (const auto& [t, x] : r.lag) std::printf(" %.0f:%ld", t, x); std::printf("\n"); }
    };
    // Without a refill (modes 3, 4) the stream breaks and the output is locked,
    // with nothing wrong but the clocks (known defect of the defaults, kept as
    // evidence). Mode 5 holds the delay it began with, either way.
    for (const unsigned block : {256u, 128u, 64u})
        tests["headroom-" + std::to_string(block)] = [hostRun, hostLine, block] {
            const std::string n = "headroom " + std::to_string(block);
            const long B = long(block), low = std::max(64l, B / 2);
            const double fast = block == 256 ? -100 : -60;
            const auto a = hostRun(block, 3, fast, 280, 0);
            hostLine(n + ", mode 3: ", a);
            expect(a.gaps == 1 && a.ends == 1, n + ": mode 3 runs dry and locks (known defect)");
            for (const double ppm : {fast, -20.0, 60.0}) {
                const auto b = hostRun(block, 5, ppm, ppm == fast ? 280 : 180, 0);
                const std::string m = n + ", " + std::to_string(int(ppm)) + " ppm: ";
                hostLine(m, b);
                expect(b.bad == 0 && b.gaps == 0 && b.ends == 0 && b.corr <= (ppm < 0 ? 150.001 : 250.001), m + "heard whole, never locked");
                // The goal is taken after 14 s; a refill takes seconds to get going.
                const long lag = std::lround(std::fabs(ppm) * 0.048 * 18) + 24;
                expect(b.least >= b.before - low - lag && b.most <= b.before + (ppm > 0 ? B + lag : 24), m + "the delay stays near the one at first");
            }
        };
    // The devices differ as well, so the arrivals drift through all phases; the
    // callbacks are uneven; the sender's callbacks are large.
    tests["headroom-mixed"] = [hostRun, hostLine] {
        struct { const char* name; double host, jitter, dev; unsigned block, size; } const cases[]{
            {"devices +80", -50, 0, 80, 128, 0}, {"devices -80", -50, 0, -80, 128, 0}, {"uneven", -50, 2, 40, 128, 0}, {"no host drift, uneven", 0, 2, 60, 128, 0},
            {"callbacks of 256", -50, 0, 30, 128, 256}, {"callbacks of 480", -50, 0, 30, 128, 480}, {"callbacks of 640", -60, 0, 40, 128, 640},
            // Found by review: looks with a fixed rhythm took these for a loss.
            {"no host drift, 480 at 256", 0, 0, -30, 256, 480}, {"no host drift, 640", 0, 0, -60, 128, 640}, {"no host drift, 896", 0, 0, -60, 128, 896}};
        for (const auto& c : cases) {
            const auto b = hostRun(c.block, 5, c.host, 140, 0, c.jitter, c.dev, [&c](Sim& s) { if (c.size) { s.p[1].dev->sizes = {c.size}; } if (c.size > 640) s.lead = 8; });
            const std::string n = std::string("headroom-mixed, ") + c.name + ": ";
            hostLine(n, b);
            expect(b.bad == 0 && b.gaps == 0 && b.ends == 0 && b.least >= b.before - 64 - 68 && b.most <= b.before + 64, n + "heard whole, the delay stays near the one at first");
            if (c.host == 0) expect(b.corr == 0, n + "nothing is missing, nothing refilled");
        }
    };
    // An outage, lost data and a pause of the sender on top of the drift: the
    // goal outlasts them. Without a refill the delay falls all the time.
    tests["headroom-trouble"] = [hostRun, hostLine] {
        for (const auto& [block, occ] : {std::pair<unsigned, int>{256, 5}, {128, 5}, {64, 5}, {128, 4}}) {
            const auto b = hostRun(block, occ, -60, block == 256 ? 340 : 240, 500, 0, 0, [](Sim& s) {
                s.p[0].fault = std::make_unique<FaultPlan>();
                s.p[0].fault->eng = s.p[0].eng.get();
                s.p[0].fault->rules = {{0, 50.003, 50.06, 1, 0}, {0, 61.003, 61.008, 1, 0}};
                s.p[0].eng->setRxFault({s.p[0].fault.get(), &FaultPlan::verdict, &FaultPlan::isBehind, &FaultPlan::release});
                s.p[1].dev->stallMode = 1;
                s.p[1].dev->stalls.push_back({90, 30});
            });
            const std::string n = "headroom-trouble " + std::to_string(block) + (occ == 4 ? ", mode 4: " : ": ");
            hostLine(n, b);
            long lo = std::numeric_limits<long>::max(), hi = 0;
            for (const auto& [t, x] : b.lag) if (t > (block == 256 ? 270 : 125)) { lo = std::min(lo, x); hi = std::max(hi, x); }
            const long low = std::max(64l, long(block) / 2);
            std::printf("INFO %sdelay after the last fault %ld to %ld\n", n.c_str(), lo, hi);
            if (occ == 4) expect(hi - lo > low + 76, n + "the delay runs down");
            else expect(b.bad == 0 && b.ends == 0 && b.gaps >= 1 && b.gaps <= 3 && b.corr > 0 && hi - lo <= low + 76, n + "comes back by itself, the delay stays");
        }
    };
    // With the adaptive reserve: a path that is 20 ms slower from 40 s on. What
    // the reserve holds for that is not refilled once more (found by review).
    tests["headroom-adapt"] = [hostRun, hostLine] {
        for (const double ppm : {0.0, -60.0}) {
            long end[2]{}, most[2]{};
            for (const int occ : {4, 5}) {
                const auto b = hostRun(128, occ, ppm, 160, 500, 0, 0, [](Sim& s) {
                    s.p[0].fault = std::make_unique<FaultPlan>();
                    s.p[0].fault->eng = s.p[0].eng.get();
                    s.p[0].eng->setRxFault({s.p[0].fault.get(), &FaultPlan::verdict, &FaultPlan::isBehind, &FaultPlan::release});
                }, [](double t, Sim& m) { m.p[0].fault->delayUs = t > 40 ? 20000 : 0; }, true);
                const std::string n = "headroom-adapt, " + std::to_string(int(ppm)) + " ppm, mode " + std::to_string(occ) + ": ";
                hostLine(n, b);
                std::printf("INFO %sreserve at most %llu, now %llu\n", n.c_str(), (unsigned long long)b.s->p[0].eng->peerStats(0).extraMax, (unsigned long long)b.s->p[0].eng->peerStats(0).extraNow);
                expect(b.ends == 0, n + "never locked");
                end[occ - 4] = b.end; most[occ - 4] = b.most;
            }
            // What the reserve holds is not refilled once more: that would be 300 frames on top.
            expect(most[1] <= most[0] + 700, "headroom-adapt, " + std::to_string(int(ppm)) + " ppm: at most the slower path more than mode 4");
            (void)end;
        }
    };
    // Research: B, O, P (host ppm), S, H, J, D. Not in CTest.
    tests["host-look"] = [hostRun, hostLine] {
        const auto num = [](const char* v, double d) { const char* e = std::getenv(v); return e ? std::atof(e) : d; };
        const auto r = hostRun(unsigned(num("B", 128)), int(num("O", 3)), num("P", -20), num("S", 300), num("H", 0), num("J", 0), num("D", 0), [&](Sim& s) { if (num("Z", 0) > 0) s.p[1].dev->sizes = {unsigned(num("Z", 0))}; });
        hostLine("host-look: ", r);
    };
    // Nothing wrong: nothing is refilled, nor drained. (Mode 4 does drain at
    // -50 ppm: the arrival phase alone lifts the queue read at the ticks past
    // its band. Known; the headroom does not take it for an excess. Even so not
    // the same samples: the clock fit sees the device a little more often.)
    tests["headroom-idle"] = [hostRun, hostLine] {
        for (const double jitter : {0.0, 2.0})
            for (const double dev : {50.0, -50.0}) {
                const auto a = hostRun(128, 4, 0, 90, 0, jitter, dev), b = hostRun(128, 5, 0, 90, 0, jitter, dev);
                hostLine("headroom-idle, mode 4: ", a);
                hostLine("headroom-idle, mode 5: ", b);
                expect(b.corr == 0 && b.bad == 0 && b.gaps == 0 && b.least >= b.before - 48 && b.most <= b.before + 48, "headroom-idle: nothing refilled or drained");
            }
    };
    // APR-008: the two machines' clocks 60 ppm apart (100 at 256 frames), with each
    // option the default has to work with, against the default before it. The path
    // loses 5 % for 4 s; `reopen`: listener 0's device is closed for 1 s.
    for (const char* option : {"plain", "adapt", "conceal", "stereo", "sinc", "all", "reopen"})
        tests[std::string("drift-") + option] = [hostRun, hostLine, o = std::string(option)] {
            for (const unsigned block : {256u, 128u, 64u}) {
                const bool all = o == "all", reopen = o == "reopen" || all;
                HostRun r[2];
                for (const int occ : {3, 5}) {
                    int step = 0;
                    r[occ == 5] = hostRun(block, occ, block == 256 ? -100 : -60, 230, all || o == "conceal" || o == "adapt" ? 500 : 0, 0, 0, [&](Sim& s) {
                        auto& e = s.p[0];
                        e.fault = std::make_unique<FaultPlan>();
                        e.fault->eng = e.eng.get();
                        e.fault->lossByTime = true;
                        e.fault->rules = {{0, 60, 64, 1, 0.05}};
                        e.eng->setRxFault({e.fault.get(), &FaultPlan::verdict, &FaultPlan::isBehind, &FaultPlan::release});
                    }, [&](double t, Sim& m) {
                        if (o == "adapt") m.p[0].fault->delayUs = t > 70 ? 10000 : 0;  // for good: the reserve is used
                        if (!reopen) return;
                        if (step == 0 && t >= 100) { step = 1; m.p[0].eng->close(); }
                        if (step == 1 && t >= 101) { step = 2; if (!m.open(0)) expect(false, "drift: opened again"); }
                        if (step == 2 && t >= 103) { step = 3; m.p[0].own.recover(); }
                    }, all || o == "adapt", [&](Sim& s) {
                        s.p[0].rec.conceal = all || o == "conceal";
                        s.p[0].sinc = all || o == "sinc";
                        if (all || o == "stereo") s.p[1].channels = 2;
                    });
                }
                const std::string n = "drift-" + o + " " + std::to_string(block);
                hostLine(n + ", mode 3: ", r[0]);
                hostLine(n + ", mode 5: ", r[1]);
                const auto& b = r[1];
                long lo = std::numeric_limits<long>::max(), hi = 0;
                U lost = 0;
                // The goal of a stream that began anew is taken after 14 s.
                for (const auto& [t, x] : b.lag) if (t > (o == "adapt" ? 190 : reopen ? 118 : 66)) { lo = std::min(lo, x); hi = std::max(hi, x); lost += x < 0; }
                std::printf("INFO %s, mode 5: %ld to %ld frames in the end\n", n.c_str(), lo, hi);
                expect(b.ends == 0 && lost == 0, n + ": never locked, heard to the end");
                if (o == "adapt" && block != 256) expect(b.s->p[0].eng->peerStats(0).extraMax > 0, n + ": the reserve was used");
                expect(b.gaps <= r[0].gaps, n + ": no more interruptions than before");
                expect(hi - lo <= std::max(64l, long(block) / 2) + 76, n + ": the delay stays");
            }
        };
    struct Way {  // each datagram up to `most` ms late at random, in order
        std::deque<U> due;
        U n{};
        double most{};
        double until{1e9};  // s: calm from then on
        static int verdict(void* d, unsigned, U now) {
            auto& w = *static_cast<Way*>(d);
            U z = ++w.n * 0x9E3779B97F4A7C15ull;  // splitmix64
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            const U at = now + 1000 + U((double(now - g_t0) < w.until * 1e6 ? w.most * 1000 : 0.0) * double((z ^ (z >> 31)) % 1000000) / 1e6);
            w.due.push_back(w.due.empty() ? at : std::max(at, w.due.back()));  // in order
            return 2;
        }
        static bool release(void* d, unsigned, U now) {
            auto& w = *static_cast<Way*>(d);
            if (w.due.empty()) return true;
            if (now < w.due.front()) return false;
            w.due.pop_front();
            return true;
        }
    };
    // Research, not in CTest: two devices at other rates (B block, O mode, Q ppm of the
    // sender's clock, RA listener, RB sender, ZA ZB their callbacks, L lead, S s, HOLD ms, J ms of jitter; MS each block up to so late,
    // until CALM s; N seed; SKIP: only the sum from then on). MDEV_ADAPT as anywhere.
    tests["rate-drift-look"] = [] {
        const auto env = [](const char* k, double d) { const char* v = std::getenv(k); return v ? std::atof(v) : d; };
        auto s = build(2);
        s->block = unsigned(env("B", 128));
        s->lead = unsigned(env("L", s->block == 256 ? 2 : s->block == 128 ? 3 : 4));
        s->aooMs = s->block == 256 ? 10 : 5;
        s->seconds = env("S", 300);
        s->occ = int(env("O", 5));
        s->noRef = true;
        s->wakeTimes = true;
        s->sizes = {{unsigned(env("ZA", s->block))}, {unsigned(env("ZB", s->block))}};
        for (auto& q : s->p) q.rec.supplyHoldMs = unsigned(env("HOLD", 0));
        s->p[1].hostPpm = env("Q", -60);
        make(*s, 1);
        s->p[0].dev->rate = env("RA", 44100);
        s->p[1].dev->rate = env("RB", 48000);
        for (auto& q : s->p) q.dev->jitterUs = U(env("J", 0) * 1000);
        mesh(*s, 2);
        Way w[2];  // MS: each block up to so late, both ways; N: seed
        for (unsigned i = 0; env("MS", 0) > 0 && i < 2; ++i) {
            w[i].most = env("MS", 0);
            w[i].until = env("CALM", 1e9);
            w[i].n = U(env("N", 0) * 2 + i) * 1000003;
            s->p[i].eng->setRxFault({&w[i], &Way::verdict, nullptr, &Way::release});
        }
        double next = env("SKIP", 0) > 0 ? 1e9 : 5;  // SKIP: from then on into the sum line only
        U low[2]{~U(0), ~U(0)}, high[2]{};
        double sum[2]{}, n[2]{};
        U was[2][3]{};
        bool begun = false;
        const auto now3 = [](const PeerStats& q, U (&v)[3]) { v[0] = q.gaps; v[1] = q.waitBlocks; v[2] = q.framesPlayed; };
        s->fine = [&](double t, Sim& m) {
            for (int i = 0; i < 2; ++i) { const U v = m.p[i].eng->peerStats(0).waitingFrames; low[i] = std::min(low[i], v); high[i] = std::max(high[i], v); }
            if (t >= env("SKIP", 5)) {
                for (int i = 0; i < 2; ++i) {
                    if (!begun) now3(m.p[i].eng->peerStats(0), was[i]);
                    sum[i] += double(m.p[i].eng->peerStats(0).waitingFrames);
                    ++n[i];
                }
                begun = true;
            }
            if (t < next) return;
            next += env("STEP", 15);
            for (int i = 0; i < 2; ++i) {
                const auto& q = m.p[i].eng->peerStats(0);
                std::printf("t %3.0f %c waiting %4llu-%4llu corr %6.1f acts %llu gaps %llu false %llu lost %llu locks %llu refills %llu | ", t, "ab"[i], (unsigned long long)low[i], (unsigned long long)high[i], double(q.corrMilliPpm) / 1000, (unsigned long long)q.guardActs, (unsigned long long)q.gaps, (unsigned long long)q.falseGaps, (unsigned long long)q.aooLost,
                            (unsigned long long)m.p[i].eng->session().outputEndCount(OutputEnd::noReadySources), (unsigned long long)q.refills);
                low[i] = ~U(0); high[i] = 0;
            }
            std::printf("\n");
        };
        run(*s, {0, 1});
        // Heard by a, and by b: interruptions, blocks waited for, ms without the
        // sender's sound, locks, mean of what waits to be played (ms), blocks in reserve at most.
        for (int i = 0; i < 2; ++i) {
            const auto& q = s->p[i].eng->peerStats(0);
            U v[3]{};
            now3(q, v);
            const double rate = s->p[i].dev->rate, from = env("SKIP", 5);
            std::printf("SUM %c gaps %llu waited %llu missing %.0f ms locks %llu delay %.1f ms reserve %llu\n", "ab"[i], (unsigned long long)(v[0] - was[i][0]), (unsigned long long)(v[1] - was[i][1]),
                        std::max(0.0, (s->seconds - from) * 1000 - double(v[2] - was[i][2]) * 1000 / rate), (unsigned long long)s->p[i].eng->session().outputEndCount(OutputEnd::noReadySources), sum[i] / std::max(1.0, n[i]) * 1000 / rate, (unsigned long long)q.extraMax);
        }
    };
    // BL-038: large callbacks (10 ms: what most devices give) leave next to nothing
    // in the queue before each delivery, but its mean is high, all the more at
    // 44.1 kHz. The occupancy control drained that mean before a goal was known, the
    // clocks (60 ppm) took the rest, and with nothing wrong the output was locked
    // within 70 to 90 s. Both ways; nothing holds the output.
    for (const unsigned block : {256u, 128u})
        tests["drift-callbacks-" + std::to_string(block)] = [block] {
            struct { double hears, from; unsigned mine, theirs; double late; } const cases[]{
                {44100, 48000, 441, 480, 0}, {44100, 48000, 448, 480, 0}, {44100, 48000, 512, 512, 0}, {44100, 48000, 441, 480, 3}, {48000, 48000, 480, 480, 3}};
            for (const auto& c : cases) {
                auto s = build(2);
                s->block = block;
                s->lead = block == 256 ? 2 : 5;  // the listener's callback takes up to 4 of these blocks
                s->aooMs = block == 256 ? 10 : 5;
                s->seconds = 200;
                s->noRef = true;
                s->wakeTimes = true;
                s->sizes = {{c.mine}, {c.theirs}};
                s->p[1].hostPpm = -60;
                make(*s, 1);
                s->p[0].dev->rate = c.hears;
                s->p[1].dev->rate = c.from;
                mesh(*s, 2);
                Way w;
                w.most = c.late;
                if (c.late > 0) s->p[0].eng->setRxFault({&w, &Way::verdict, nullptr, &Way::release});
                const auto& q = s->p[0].eng->peerStats(0);
                double first = -1;
                U began = 0, top[2]{};  // the most that waits to be played: early, and at the end
                s->fine = [&](double t, Sim&) {
                    if (t < 10) began = q.gaps;
                    else if (first < 0 && q.gaps > began) first = t;
                    if (t > 3 && t < 6) top[0] = std::max<U>(top[0], q.waitingFrames);
                    if (t > 190) top[1] = std::max<U>(top[1], q.waitingFrames);
                };
                run(*s, {0, 1});
                const U ends = s->p[0].eng->session().outputEndCount(OutputEnd::noReadySources);
                const std::string n = "drift-callbacks " + std::to_string(block) + ", " + std::to_string(int(c.hears)) + " in " + std::to_string(c.mine) + " hears " + std::to_string(int(c.from)) + " in " + std::to_string(c.theirs) + ", up to " + std::to_string(int(c.late)) + " ms late: ";
                std::printf("INFO %sinterrupted %llu times (first at %.0f s), locked %llu times, played %.1f s, waiting at most %llu frames early, %llu at the end\n", n.c_str(), (unsigned long long)(q.gaps - began), first, (unsigned long long)ends, double(q.framesPlayed) / c.hears, (unsigned long long)top[0], (unsigned long long)top[1]);
                expect(q.gaps == began && ends == 0 && s->p[0].eng->session().outputOpen() && double(q.framesPlayed) > 195 * c.hears, n + "heard to the end");
                expect(top[1] <= top[0] + block, n + "no more delay than it began with");
            }
        };
    // BL-038: large callbacks (480) of the sender and a path up to 8 ms uneven, the
    // clocks 60 ppm apart. What decides is how long a tick may wait for late data:
    // the lead less the listener's own callback. With a lead leadFor() names nothing
    // is interrupted, but for 480 at both ends with 128 frames: next to nothing is
    // left to wait there, and `adaptive` has to put a little aside.
    for (const unsigned block : {256u, 128u})
        tests["uneven-callbacks-" + std::to_string(block)] = [block] {
            struct { unsigned mine; bool adapt; } const cases[]{{block, false}, {480, false}, {480, true}};
            for (const auto& c : cases)
                for (const double ppm : {-60.0, 60.0}) {
                    const bool tight = block == 128 && c.mine == 480;
                    if (c.adapt && !tight) continue;
                    U gaps = 0, waited = 0, ends = 0, least = ~U(0);
                    for (const U seed : {0, 1, 2}) {
                        auto s = build(2);
                        s->block = block;
                        s->lead = std::max(block == 256 ? 2u : 3u, P2Engine::leadFor(block, c.mine, c.mine, 48000));
                        s->aooMs = block == 256 ? 10 : 5;
                        s->seconds = 120;
                        s->noRef = true;
                        s->wakeTimes = true;
                        s->adapt = c.adapt;
                        s->sizes = {{c.mine}, {480}};
                        for (auto& q : s->p) q.rec.supplyHoldMs = 500;
                        s->p[1].hostPpm = ppm;
                        make(*s, 1);
                        mesh(*s, 2);
                        Way w;
                        w.most = 8;
                        w.n = seed * 1000003;
                        s->p[0].eng->setRxFault({&w, &Way::verdict, nullptr, &Way::release});
                        const auto& q = s->p[0].eng->peerStats(0);
                        U before = 0;
                        s->fine = [&](double t, Sim&) { if (t < 10) before = q.gaps; };
                        run(*s, {0, 1});
                        gaps += q.gaps - before;
                        waited += q.waitBlocks;
                        ends += s->p[0].eng->session().outputEndCount(OutputEnd::noReadySources);
                        least = std::min<U>(least, q.framesPlayed);
                    }
                    const std::string n = "uneven-callbacks " + std::to_string(block) + ", heard in " + std::to_string(c.mine) + ", " + std::to_string(int(ppm)) + " ppm" + (c.adapt ? ", adaptive: " : ": ");
                    std::printf("INFO %sinterrupted %llu times, waited for %llu blocks, locked %llu times, played at least %.1f s\n", n.c_str(), (unsigned long long)gaps, (unsigned long long)waited, (unsigned long long)ends, double(least) / 48000);
                    expect(ends == 0, n + "never locked");
                    // Known (BL-038), reported only: 480 at both ends, 128 frames, nothing put aside.
                    if (!tight || c.adapt) expect(gaps == 0 && waited <= (c.adapt ? 6 : 0) && double(least) > 115 * 48000.0, n + "heard to the end");
                }
        };
    // Found by review: a first version of the fix above did not drain what an uneven
    // path at first, or one late moment, seemed to need. It stayed for good, up to
    // 17 ms. An uneven path that calms down after 14 s; a device that stood still
    // at 3 s, and one hold of the network while its backlog is drained.
    tests["drift-calms"] = [hostRun, hostLine] {
        struct Pause : Way {
            double from{}, to{};  // s: nothing comes through
            static bool letGo(void* d, unsigned i, U now) {
                auto& h = *static_cast<Pause*>(d);
                const double t = double(now - g_t0) / 1e6;
                return !(t >= h.from && t < h.to) && Way::release(static_cast<Way*>(d), i, now);
            }
        };
        for (const bool stall : {false, true}) {
            Pause w;
            w.most = stall ? 0 : 20;
            w.n = 4 * 1000003;
            w.until = 14;
            if (stall) { w.from = 40; w.to = 40.03; }
            const auto b = hostRun(stall ? 256 : 128, 5, 0, stall ? 180 : 90, 500, 0, 0, [&](Sim& s) {
                s.p[0].eng->setRxFault({static_cast<Way*>(&w), &Way::verdict, nullptr, stall ? &Pause::letGo : &Way::release});
                if (stall) { s.p[0].dev->stallMode = 1; s.p[0].dev->stalls.push_back({3, 35}); }
            });
            const std::string n = stall ? "drift-calms, a backlog and one late moment: " : "drift-calms, uneven at first: ";
            hostLine(n, b);
            expect(b.gaps <= 1 && b.ends == 0 && b.end > 0, n + "heard");
            expect(stall ? b.end <= b.before - 700 : b.end <= b.before - 400, n + "what is not needed does not stay");
        }
    };
    // BL-041: a listener whose callbacks have `sizes`, an ordinary peer. What it
    // did not get in time once it played: frames of a stream that is there.
    struct Large { double part{}; U missing{}, gaps{}, ends{}; EngineSummary say{}; bool open{}; };
    const auto largeRun = [](unsigned block, unsigned lead, std::vector<unsigned> sizes, double rate = 48000, U lateUs = 0, double seconds = 12) {
        auto s = build(2);
        s->autoLead = 0;
        s->block = block;
        s->lead = lead;
        s->aooMs = block == 256 ? 10 : 5;
        s->seconds = seconds;
        s->noRef = true;
        s->wakeTimes = true;
        s->rxLateUs = lateUs;
        s->sizes = {sizes, {block}};
        s->p[0].recoverAt = s->p[1].recoverAt = 2;
        make(*s, 1);
        s->p[0].dev->rate = rate;
        mesh(*s, 2);
        const auto& q = s->p[0].eng->peerStats(0);
        U missing = 0, played = 0, gaps = 0;
        bool began = false;
        s->event = [&](double t, Sim&) {
            if (began || t < 4) return;
            began = true;
            missing = q.framesMissing; played = q.framesPlayed; gaps = q.gaps;
        };
        run(*s, {0, 1});
        s->event = nullptr;
        Large r{};
        r.missing = q.framesMissing - missing;
        r.part = double(r.missing) / double(std::max<U>(1, r.missing + q.framesPlayed - played));
        r.gaps = q.gaps - gaps;
        r.ends = s->p[0].eng->session().outputEndCount(OutputEnd::noReadySources);
        r.say = s->p[0].eng->summary();
        r.open = s->p[0].eng->session().outputOpen();
        return r;
    };
    // Whenever sound goes missing the summary says so, and the lead it names is
    // enough, also with a worker that wakes 0.9 ms late.
    for (const unsigned block : {256u, 128u, 64u})
        tests["callback-long-" + std::to_string(block)] = [largeRun, block] {
            const unsigned lead = block == 256 ? 2 : block == 128 ? 3 : 4;  // as used with these blocks
            struct Case { std::vector<unsigned> sizes; double rate; };
            for (const Case& c : {Case{{block}, 48000}, {{256}, 48000}, {{441}, 44100}, {{480}, 48000}, {{512}, 48000}, {{768}, 48000}, {{1024}, 48000}, {{192, 512, 320}, 48000}}) {
                std::string n = "callback-long " + std::to_string(block) + ", in";
                for (const unsigned x : c.sizes) n += " " + std::to_string(x);
                n += ": ";
                const auto a = largeRun(block, lead, c.sizes, c.rate, 900);
                std::printf("INFO %slead %u, %.1f %% missing, too long %d, needs %u\n", n.c_str(), lead, 100 * a.part, int(a.say.callbackTooLong), a.say.leadNeeded);
                expect(a.say.callbackTooLong || a.missing == 0, n + "what goes missing is told");
                expect(a.open && a.gaps == 0 && a.ends == 0 && a.say.output == EngineSummary::Output::open, n + "nothing else tells of it");
                if (c.sizes.front() >= 768) expect(a.part > 0.3 && a.say.callbackTooLong, n + "a third or more is missing");
                if (c.sizes.size() == 1 && c.sizes[0] <= 256) expect(!a.say.callbackTooLong && a.say.leadNeeded == 0, n + "nothing to tell");
                if (!a.say.callbackTooLong) continue;
                if (!a.say.leadNeeded) { expect(block == 64 && c.sizes[0] == 1024, n + "only that has no lead"); continue; }
                const auto b = largeRun(block, a.say.leadNeeded, c.sizes, c.rate, 900);
                expect(b.missing == 0 && b.gaps == 0 && b.ends == 0 && b.open && !b.say.callbackTooLong, n + "the lead it names is enough");
                if (c.sizes.size() == 1) {
                    const auto less = largeRun(block, a.say.leadNeeded - 1, c.sizes, c.rate, 1500);
                    expect(less.missing > 0, n + "and one less is not");
                }
            }
            if (block == 64) {  // before a device is open
                expect(P2Engine::leadFor(256, 256, 256, 48000) <= 2 && P2Engine::leadFor(256, 480, 480, 48000) == 3 && P2Engine::leadFor(256, 1024, 1024, 48000) == 4 &&
                           P2Engine::leadFor(128, 128, 128, 48000) <= 3 && P2Engine::leadFor(64, 256, 256, 48000) == 4 && P2Engine::leadFor(64, 1024, 1024, 48000) == 0, "callback-long: asked beforehand");
            }
        };
    // APR-010: the lead follows the device. `hears`: what the listener's device is.
    struct Auto { std::unique_ptr<Sim> s; U missing{}, gaps{}, ends{}; };
    const auto autoRun = [](unsigned block, unsigned lead, int on, std::vector<unsigned> sizes, double rate, U lateUs, const std::function<void(Sim&)>& before = {}, const Event& step = {}, double seconds = 10) {
        Auto r{build(2)};
        auto& s = *r.s;
        s.block = block;
        s.lead = lead;
        s.autoLead = on;
        s.aooMs = block == 256 ? 10 : 5;
        s.seconds = seconds;
        s.noRef = true;
        s.wakeTimes = true;
        s.rxLateUs = lateUs;
        s.sizes = {sizes, {block}};
        s.p[0].recoverAt = s.p[1].recoverAt = 2;
        if (before) before(s);
        make(s, 1);
        s.p[0].dev->rate = rate;
        mesh(s, 2);
        const auto& q = s.p[0].eng->peerStats(0);
        U missing = 0, gaps = 0;
        bool began = false;
        s.event = [&](double t, Sim& m) {
            if (!began && t >= 4) { began = true; missing = q.framesMissing; gaps = q.gaps; }
            if (step) step(t, m);
        };
        run(s, {0, 1});
        s.event = nullptr;
        r.missing = q.framesMissing - missing;
        r.gaps = q.gaps - gaps;
        r.ends = s.p[0].eng->session().outputEndCount(OutputEnd::noReadySources);
        return r;
    };
    using Why = LeadInfo::Why;
    for (const unsigned block : {256u, 128u, 64u}) {
        const unsigned usualLead = block == 256 ? 2 : block == 128 ? 3 : 4;
        // Where the lead is enough every sample is as without it: sound cards at 64,
        // 128 and 256 with every block, also with the other options.
        tests["autolead-same-" + std::to_string(block)] = [autoRun, block, usualLead] {
            struct Case { const char* name; std::function<void(Sim&)> with; double rate; };
            const Case cases[]{{"", {}, 48000}, {", 44.1 kHz", {}, 44100}, {", 96 kHz", {}, 96000},
                               {", adapt, conceal, hold, skip", [](Sim& s) { s.adapt = true; for (auto& q : s.p) { q.rec.conceal = q.rec.skipStall = true; q.rec.supplyHoldMs = 500; } }, 48000},
                               {", clocks 60 ppm apart, stereo", [](Sim& s) { s.p[1].hostPpm = -60; s.p[1].channels = 2; }, 48000}};
            for (const unsigned size : {64u, 128u, 256u})
                for (const auto& c : cases) {
                    // 1 ms is twice as long there: one block of 64 more (0.67 ms) for 256. autolead-long.
                    if (c.rate > 90000 && block == 64 && size == 256) { expect(P2Engine::leadFor(64, 256, 256, 96000) == 5, "autolead-same 64, in 256 at 96 kHz: 5"); continue; }
                    const std::string n = "autolead-same " + std::to_string(block) + ", in " + std::to_string(size) + c.name + ": ";
                    const auto a = autoRun(block, usualLead, 0, {size}, c.rate, 300, c.with, {}, 7), b = autoRun(block, usualLead, 1, {size}, c.rate, 300, c.with, {}, 7);
                    const auto& l = b.s->p[0].eng->lead();
                    expect(l.set == usualLead && l.used == usualLead && l.addedMs == 0 && l.why == Why::asSet && l.callback == size, n + "the lead is as set");
                    expect(b.s->p[0].eng->session().outputOpen() && b.s->p[0].eng->peerStats(0).framesPlayed > U(4.5 * c.rate), n + "heard");
                    expect(hashOut(*a.s) == hashOut(*b.s), n + "every sample is the same");
                }
        };
        // Where it is not: the least that is, and nothing more. The same samples as
        // with that lead set by hand; adaptive adds nothing for the callbacks again.
        tests["autolead-long-" + std::to_string(block)] = [autoRun, block, usualLead] {
            struct Case { unsigned size; double rate; };
            for (const Case c : {Case{441, 44100}, Case{480, 48000}, Case{512, 48000}, Case{768, 48000}, Case{1024, 48000}, Case{960, 96000}, Case{256, 96000}}) {
                const unsigned need = P2Engine::leadFor(block, c.size, c.size, c.rate);
                if (!need) continue;  // autolead-refused
                for (const bool adapt : {false, true}) {
                    const std::string n = "autolead-long " + std::to_string(block) + ", in " + std::to_string(c.size) + " at " + std::to_string(int(c.rate)) + (adapt ? ", adapt: " : ": ");
                    const auto with = [adapt](Sim& s) { s.adapt = adapt; };
                    const auto b = autoRun(block, usualLead, 1, {c.size}, c.rate, 900, with, {}, 8);
                    const auto& e = *b.s->p[0].eng;
                    const auto say = e.summary();
                    const unsigned used = std::max(need, usualLead);
                    std::printf("INFO %slead %u of %u, +%.2f ms (%s), missing %llu\n", n.c_str(), e.lead().used, e.lead().set, e.lead().addedMs, leadWhyName(e.lead().why), (unsigned long long)b.missing);
                    expect(e.lead().used == used && e.lead().set == usualLead && e.lead().why == (used > usualLead ? Why::callback : Why::asSet) && std::fabs(e.lead().addedMs - (used - usualLead) * block * 1000.0 / c.rate) < 1e-9, n + "the least that is enough");
                    expect(b.missing == 0 && b.gaps == 0 && b.ends == 0 && e.session().outputOpen(), n + "nothing is missing");
                    expect(!say.callbackTooLong && say.leadNeeded == 0 && say.lead.used == used && say.lead.why == e.lead().why, n + "the summary says so");
                    expect(e.peerStats(0).extraMax == 0, n + "no reserve on top of it");
                    expect(b.s->p[1].eng->lead().used == usualLead, n + "the other side's is its own");
                    const auto a = autoRun(block, used, 0, {c.size}, c.rate, 900, [&](Sim& s) { with(s); s.txLate = int(usualLead); }, {}, 8);
                    expect(a.s->p[0].dev->left == b.s->p[0].dev->left && a.s->p[0].dev->right == b.s->p[0].dev->right, n + "the same samples as with that lead set");
                }
            }
        };
        // Callbacks of several sizes: open() cannot know, so it is told, and the next
        // open uses it. Another buffer: forgotten, and the lead goes down again.
        tests["autolead-vary-" + std::to_string(block)] = [autoRun, block, usualLead] {
            const std::string n = "autolead-vary " + std::to_string(block) + ": ";
            int k = 0;
            EngineSummary first{}, second{}, third{};
            U was = 0, during = 0, wasThird = 0;
            const auto r = autoRun(block, usualLead, 1, {192, 512, 320}, 48000, 900, {}, [&](double t, Sim& m) {
                auto& q = m.p[0];
                const auto& st = q.eng->peerStats(0);
                if (k == 0 && t >= 5) { ++k; first = q.eng->summary(); if (q.eng->restart() != OpenError::none) expect(false, n + "opened again"); }
                if (k == 1 && t >= 7) { ++k; q.own.recover(); }
                if (k == 2 && t >= 8) { ++k; was = st.framesMissing; }
                if (k == 3 && t >= 10) {
                    ++k;
                    during = st.framesMissing - was;
                    second = q.eng->summary();
                    q.eng->close();
                    q.dev->sizes = {128};
                    if (!m.open(0)) expect(false, n + "opened with another buffer");
                }
                if (k == 4 && t >= 12) { ++k; q.own.recover(); }
                if (k == 5 && t >= 13) { ++k; wasThird = st.framesMissing; }
                if (k == 6 && t >= 14.9) { ++k; third = q.eng->summary(); wasThird = st.framesMissing - wasThird; }
            }, 15);
            const unsigned fixed = std::max(usualLead, P2Engine::leadFor(block, 512, 512, 48000)), need = P2Engine::leadFor(block, 512, 64, 48000);
            std::printf("INFO %slead %u, then %u (%s), then %u\n", n.c_str(), first.lead.used, second.lead.used, leadWhyName(second.lead.why), third.lead.used);
            expect(first.lead.used == fixed && first.callbackTooLong == (need > fixed) && (need <= fixed || first.leadNeeded == need), n + "told that they vary");
            expect(second.output == EngineSummary::Output::open && during == 0 && !second.callbackTooLong && second.lead.used == std::max(fixed, need) && (need <= fixed || second.lead.why == Why::varying), n + "opened again: enough");
            expect(third.output == EngineSummary::Output::open && wasThird == 0 && third.lead.used == usualLead && third.lead.why == Why::asSet && third.lead.callback == 128, n + "another buffer: as set");
            (void)r;
        };
        // The device is closed and opened with another size and rate, again and again.
        tests["autolead-reopen-" + std::to_string(block)] = [autoRun, block, usualLead] {
            const std::string n = "autolead-reopen " + std::to_string(block) + ": ";
            struct Dev { unsigned size; double rate; };
            const std::vector<Dev> devs{{480, 48000}, {128, 48000}, {441, 44100}, {512, 48000}, {256, 48000}, {480, 48000}};
            std::size_t at = 0;
            U was = 0;
            int k = 0;
            const auto r = autoRun(block, usualLead, 1, {256}, 48000, 900, [](Sim& s) { s.adapt = true; s.p[1].hostPpm = -60; }, [&](double t, Sim& m) {
                auto& q = m.p[0];
                const double x = t - 3 - 4 * double(at);
                if (at >= devs.size() || x < 0) return;
                const std::string h = n + std::to_string(devs[at].size) + " at " + std::to_string(int(devs[at].rate)) + ": ";
                const auto& st = q.eng->peerStats(0);
                if (k == 0) {
                    ++k;
                    q.eng->close();
                    q.dev->sizes = {devs[at].size};
                    q.dev->rate = devs[at].rate;
                    if (!m.open(0)) expect(false, h + "opened");
                    const unsigned need = P2Engine::leadFor(block, devs[at].size, devs[at].size, devs[at].rate);
                    expect(q.eng->lead().used == std::max(usualLead, need), h + "its own lead");
                }
                if (k == 1 && x >= 1.5) { ++k; expect(!q.eng->session().outputOpen(), h + "locked until Recover"); q.own.recover(); }
                if (k == 2 && x >= 2.5) { ++k; was = st.framesMissing; }
                if (k == 3 && x >= 3.9) { k = 0; ++at; expect(st.framesMissing == was && q.eng->session().outputOpen(), h + "heard whole"); }
            }, 3 + 4 * double(devs.size()));
            expect(at == devs.size() && r.ends == 0, n + "all of them");
        };
        // The DAW's block instead of a sound card's buffer.
        tests["autolead-daw-" + std::to_string(block)] = [autoRun, block, usualLead] {
            for (const unsigned size : {128u, 256u, 480u, 512u}) {
                const std::string n = "autolead-daw " + std::to_string(block) + ", in " + std::to_string(size) + ": ";
                const auto r = autoRun(block, usualLead, 1, {size}, 48000, 300, [](Sim& s) { s.p[0].daw = std::make_unique<Daw>(); });
                const auto& e = *r.s->p[0].eng;
                expect(e.lead().used == std::max(usualLead, P2Engine::leadFor(block, size, size, 48000)) && e.lead().callback == size, n + "the lead for it");
                expect(r.missing == 0 && r.gaps == 0 && e.session().outputOpen() && !e.summary().callbackTooLong, n + "heard whole");
            }
        };
    }
    for (const unsigned block : {256u, 128u, 64u}) {
        const unsigned usualLead = block == 256 ? 2 : block == 128 ? 3 : 4;
        // A DAW may announce much more than it sends. It opens for what is announced
        // (or as set if nothing would be enough); its blocks are known then.
        tests["autolead-announced-" + std::to_string(block)] = [autoRun, block, usualLead] {
            for (const auto& [most, size] : {std::pair<unsigned, unsigned>{1024, 64}, {1024, 256}, {1024, 480}, {512, 128}}) {
                const std::string n = "autolead-announced " + std::to_string(block) + ", " + std::to_string(most) + " but " + std::to_string(size) + ": ";
                const unsigned plain = P2Engine::leadFor(block, most, most, 48000), real = std::max(usualLead, P2Engine::leadFor(block, size, size, 48000));
                int k = 0;
                EngineSummary first{};
                U was = 0;
                const auto r = autoRun(block, usualLead, 1, {size}, 48000, 300, [](Sim& s) { s.p[0].daw = std::make_unique<Daw>(); s.p[0].recoverAt = -1; }, [&, most = most](double t, Sim& m) {
                    auto& q = m.p[0];
                    if (k == 0 && t >= 0.5) {
                        ++k;
                        q.eng->close();
                        q.opened = false;
                        q.daw->release(*q.dev);
                        q.daw->prepare(*q.dev, most);
                    }
                    if (k == 1 && t >= 3) { ++k; first = q.eng->summary(); if (q.eng->restart() != OpenError::none) expect(false, n + "opened again"); }
                    if (k == 2 && t >= 5) { ++k; q.press(); }
                    if (k == 3 && t >= 6) { ++k; was = q.eng->peerStats(0).framesMissing; }
                });
                const auto& e = *r.s->p[0].eng;
                expect(first.lead.used == (plain ? std::max(usualLead, plain) : usualLead) && first.lead.enough == real && first.lead.callback == most, n + "opened, and what would do is told");
                expect(e.session().outputOpen() && e.lead().used == real && e.peerStats(0).framesMissing == was && !e.summary().callbackTooLong, n + "opened again with that, heard whole");
            }
        };
        // One odd callback counts for the next open, not for good.
        tests["autolead-odd-" + std::to_string(block)] = [autoRun, block, usualLead] {
            const std::string n = "autolead-odd " + std::to_string(block) + ": ";
            const unsigned fixed = std::max(usualLead, P2Engine::leadFor(block, 512, 512, 48000)), odd = std::max(usualLead, P2Engine::leadFor(block, 512, 1, 48000));
            int k = 0;
            std::vector<unsigned> used;
            const auto r = autoRun(block, usualLead, 1, {512}, 48000, 300, {}, [&](double t, Sim& m) {
                auto& q = m.p[0];
                if (k < 4 && t >= 2 + 2 * k) {
                    used.push_back(q.eng->lead().used);
                    q.dev->sizes = {512};
                    if (k == 0) { q.dev->sizes = {512, 511}; }  // for a moment
                    else if (q.eng->restart() != OpenError::none) expect(false, n + "opened again");
                    ++k;
                }
                if (k == 1 && t >= 2.1) q.dev->sizes = {512};
            }, 9);
            used.push_back(r.s->p[0].eng->lead().used);
            for (const unsigned u : used) std::printf("INFO %slead %u\n", n.c_str(), u);
            expect(used.size() == 5 && used[0] == fixed && used[1] == fixed && used[2] == odd && used[3] == fixed && used[4] == fixed, n + "one block more once, then as before");
        };
        // The raised lead and what late data, the device and adaptive do to it: as
        // with the same lead set by hand, and adaptive needs no more than there.
        tests["autolead-rough-" + std::to_string(block)] = [autoRun, block, usualLead] {
            for (const unsigned size : {480u, block == 64 ? 768u : 1024u})
                for (const bool adapt : {false, true})
                    for (const bool stall : {false, true}) {
                        const std::string n = "autolead-rough " + std::to_string(block) + ", in " + std::to_string(size) + (adapt ? ", adapt" : "") + (stall ? ", the device stands still: " : ", an uneven path: ");
                        const unsigned need = std::max(usualLead, P2Engine::leadFor(block, size, size, 48000));
                        U lost[2]{}, gaps[2]{}, extra[2]{};
                        for (const int on : {0, 1}) {
                            Way w;
                            w.most = stall ? 3 : 14;
                            w.n = 7;
                            const auto r = autoRun(block, on ? usualLead : need, on, {size}, 48000, 300, [&](Sim& s) {
                                s.adapt = adapt;
                                s.txLate = int(usualLead);
                                s.p[0].rec.supplyHoldMs = 500;
                                s.p[0].rec.skipStall = stall;
                            }, [&, begun = false](double, Sim& m) mutable {
                                if (std::exchange(begun, true)) return;
                                m.p[0].eng->setRxFault({&w, &Way::verdict, nullptr, &Way::release});
                                m.p[0].dev->stallMode = 2;
                                if (stall) m.p[0].dev->stalls = {{6, 60}, {9, 25}};
                            }, 14);
                            lost[on] = r.missing; gaps[on] = r.gaps; extra[on] = r.s->p[0].eng->peerStats(0).extraMax;
                            expect(r.s->p[0].eng->lead().used == need && r.s->p[0].eng->session().outputOpen(), n + "open at the end");
                        }
                        std::printf("INFO %slead %u, missing %llu and %llu, interrupted %llu and %llu, reserve %llu and %llu\n", n.c_str(), need, (unsigned long long)lost[0], (unsigned long long)lost[1], (unsigned long long)gaps[0], (unsigned long long)gaps[1], (unsigned long long)extra[0], (unsigned long long)extra[1]);
                        expect(lost[1] <= lost[0] && gaps[1] <= gaps[0] && extra[1] <= extra[0], n + "no worse than with that lead set");
                    }
        };
    }
    // A raised lead has as much room behind it in the frame queue as the one set had:
    // what comes while the device stands still is not thrown away for it.
    tests["autolead-queue"] = [autoRun] {
        U lost[2]{};
        for (const int on : {0, 1}) {
            const auto r = autoRun(64, on ? 4 : 13, on, {832}, 48000, 300, [](Sim& s) { s.txLate = 4; s.p[0].rec.supplyHoldMs = 500; }, [begun = false](double, Sim& m) mutable {
                if (std::exchange(begun, true)) return;
                m.p[0].dev->stallMode = 2;
                m.p[0].dev->stalls = {{5, 60}, {8, 150}};
            }, 14);
            lost[on] = r.missing;
            expect(r.s->p[0].eng->lead().used == 13, "autolead-queue: 13 blocks");
        }
        std::printf("INFO autolead-queue: missing %llu with the lead set by hand, %llu\n", (unsigned long long)lost[0], (unsigned long long)lost[1]);
        expect(lost[1] < lost[0], "autolead-queue: less is lost after a stall than in a queue for a small lead");
    };
    // No lead is enough: not opened, nothing played, and it is told. Another
    // buffer opens. With the option off it opens as before.
    tests["autolead-refused"] = [autoRun] {
        {
            const bool daw = false;
            const std::string n = "autolead-refused, a sound card: ";
            int k = 0;
            const auto r = autoRun(64, 4, 1, {256}, 48000, 300, [daw](Sim& s) { if (daw) s.p[0].daw = std::make_unique<Daw>(); }, [&](double t, Sim& m) {
                auto& q = m.p[0];
                if (k == 0 && t >= 4) {
                    ++k;
                    q.eng->close();
                    q.opened = false;
                    if (daw) q.daw->release(*q.dev);
                    q.dev->sizes = {1024};
                    if (daw) q.daw->prepare(*q.dev);
                    const std::size_t heard = q.dev->left.size();
                    const auto e = q.eng->open({daw ? br::HostBackend::kName : "manual", 48000, 0, 0, 1, 0, ""});
                    const auto x = q.eng->summary();
                    expect(e == OpenError::callback && q.dev->left.size() == heard, n + "not opened");
                    expect(x.output == EngineSummary::Output::closed && x.action == EngineSummary::Action::reopen && x.callbackTooLong && x.leadNeeded == 0 && x.lead.why == Why::tooLong && x.lead.used == 0 && x.lead.callback == 1024 && !x.sending, n + "told why");
                    expect(q.eng->restart() == OpenError::callback, n + "nor by a restart");
                    if (daw) q.daw->release(*q.dev);
                    q.dev->sizes = {256};
                    if (daw) q.daw->prepare(*q.dev);
                    else if (!m.open(0)) expect(false, n + "opened with another buffer");
                }
                if (k == 1 && t >= 6) { ++k; q.press(); }
            });
            const auto& e = *r.s->p[0].eng;
            expect(e.session().outputOpen() && e.lead().used == 4 && e.lead().why == Why::asSet && !e.summary().callbackTooLong, n + "opened with another buffer");
        }
        {   // A DAW that announces and sends 1024: opened, but no Recover opens the output.
            U id = 0;
            const auto r = autoRun(64, 4, 1, {1024}, 48000, 300, [](Sim& s) { s.p[0].daw = std::make_unique<Daw>(); s.p[0].recoverAt = -1; }, [&](double t, Sim& m) {
                if (!id && t >= 4) { id = 1; const auto x = m.p[0].eng->submitRecover(id); expect(x.outcome == Outcome::rejected && x.reason == Reason::outputUnavailable && x.command.id == id, "autolead-refused, a DAW: Recover is refused"); }
            });
            const auto x = r.s->p[0].eng->summary();
            float loudest = 0;
            for (const float v : r.s->p[0].dev->left) loudest = std::max(loudest, std::fabs(v));
            expect(!r.s->p[0].eng->session().outputOpen() && loudest == 0 && x.output == EngineSummary::Output::locked && x.action == EngineSummary::Action::reopen && x.callbackTooLong && x.leadNeeded == 0, "autolead-refused, a DAW: silent, and told");
        }
        {   // A lead set by hand that is enough is never refused.
            const auto with = [](Sim& s) { s.adapt = true; };
            const auto r = autoRun(64, 18, 1, {1024}, 48000, 300, with), a = autoRun(64, 18, 0, {1024}, 48000, 300, with);
            const auto x = r.s->p[0].eng->summary();
            expect(x.output == EngineSummary::Output::open && x.lead.used == 18 && x.lead.why == Why::asSet && !x.callbackTooLong && r.missing == 0 && hashOut(*r.s) == hashOut(*a.s), "autolead-refused, 18 blocks set by hand, adapt: as before");
        }
        const auto off = autoRun(64, 4, 0, {1024}, 48000, 300);
        expect(off.s->p[0].eng->session().outputOpen() && off.missing > 0 && off.s->p[0].eng->summary().callbackTooLong && off.s->p[0].eng->lead().used == 4, "autolead-refused, the option off: as before");
        P2Config c{};
        expect(c.autoLead, "autolead-refused: on by default");
        c.previousDefaults();
        expect(!c.autoLead, "autolead-refused: off with the defaults before");
    };
    // Research, not in CTest: RA rate, LATE us the worker wakes late.
    tests["callback-look"] = [largeRun] {
        const double rate = std::getenv("RA") ? std::atof(std::getenv("RA")) : 48000;
        const U late = std::getenv("LATE") ? U(std::atoi(std::getenv("LATE"))) : 0;
        for (const unsigned block : {256u, 128u, 64u})
            for (const unsigned n : {64u, 128u, 192u, 256u, 384u, 441u, 448u, 480u, 512u, 768u, 1024u}) {
                std::printf("INFO %3u, callback %4u:", block, n);
                for (unsigned lead = block == 256 ? 1 : 2; lead <= 20; ++lead) {
                    const unsigned g = std::gcd(n, block);
                    const double room = double(lead * block) - double(n - g) - block / 4.0;
                    if (room < -300 || room > 300) continue;
                    const auto r = largeRun(block, lead, {n}, rate, late, 8);
                    std::printf(" %u(%+.0f) %.1f%%%s", lead, room, 100 * r.part, r.ends || r.gaps ? "!" : "");
                }
                std::printf("\n");
            }
    };
    // BL-040: a burst on an uneven path filled AOO's queue, and it dropped all of it,
    // 10 to 13 blocks: an interruption with the sound already there. The seeds are
    // some where that happened. With `stall` the listener's device stands still, too:
    // then what nobody needs any more has to go, but not the rest.
    for (const auto& [block, stall] : {std::pair<unsigned, bool>{128, false}, {64, false}, {128, true}, {64, true}})
        tests[std::string("overrun-") + (stall ? "stall-" : "late-") + std::to_string(block)] = [hostRun, hostLine, block = block, stall = stall] {
            Way w;
            w.most = stall ? 14 : block == 128 ? 25 : 20;
            w.n = !stall && block == 128 ? 2000006 : 0;
            U gaps = 0, lost = 0;
            const auto b = hostRun(block, 5, stall ? 30 : 60, stall ? 70 : block == 128 ? 300 : 200, 500, 0, 0, [&](Sim& s) {
                s.p[0].eng->setRxFault({&w, &Way::verdict, nullptr, &Way::release});
                if (stall) { s.p[0].dev->stallMode = 2; for (const double at : {30.0, 40.0}) s.p[0].dev->stalls.push_back({at, block == 128 ? 45.0 : 22.0}); }
            }, [&](double t, Sim& m) { if (t < 9) { gaps = m.p[0].eng->peerStats(0).gaps; lost = m.p[0].eng->peerStats(0).aooLost; } });  // before Recover: not heard
            const std::string n = std::string("overrun-") + (stall ? "stall " : "late ") + std::to_string(block) + ": ";
            hostLine(n, b);
            const auto& p = b.s->p[0].eng->peerStats(0);
            std::printf("INFO %slost %llu blocks, %llu of them cut out\n", n.c_str(), (unsigned long long)(p.aooLost - lost), (unsigned long long)p.overrunCut.load());
            expect(b.gaps == gaps && b.ends == 0, n + "no interruption, never locked");
            if (stall) expect(p.overrunCut > 0 && b.end <= b.before + long(3 * block), n + "what is not needed goes, the delay does not stay");
            else expect(p.aooLost == lost, n + "nothing that came was dropped");
        };
    // Research, not in CTest: a listener whose path is uneven (E: B block, O mode, MS most,
    // Q ppm, N seed, FROM s when it begins, S s in all, HOLD ms, STALL ms of the listener's device, twice).
    tests["overrun-look"] = [hostRun, hostLine] {
        const auto env = [](const char* k, double d) { const char* v = std::getenv(k); return v ? std::atof(v) : d; };
        Way w;
        const double most = env("MS", 25), from = env("FROM", 0);
        w.most = from > 0 ? 0.2 : most;
        w.n = U(env("N", 0)) * 1000003;
        U gaps = 0;
        const auto b = hostRun(unsigned(env("B", 128)), int(env("O", 5)), env("Q", 60), env("S", 300), env("HOLD", 500), 0, 0, [&w](Sim& s) { s.p[0].eng->setRxFault({&w, &Way::verdict, nullptr, &Way::release});
                                   if (const char* v = std::getenv("STALL")) { s.p[0].dev->stallMode = 2; for (const double at : {30.0, 40.0}) s.p[0].dev->stalls.push_back({at, std::atof(v)}); } },
                               [&](double t, Sim& m) { if (t < 9) gaps = m.p[0].eng->peerStats(0).gaps; if (from > 0 && t >= from) w.most = most; });
        hostLine("overrun-look: ", b);
        const auto& p = b.s->p[0].eng->peerStats(0);
        std::printf("RESULT gaps %llu ends %llu lost %llu trimmed %llu end %ld most %ld\n", (unsigned long long)(b.gaps - gaps), (unsigned long long)b.ends, (unsigned long long)p.aooLost.load(), (unsigned long long)p.overrunCut.load(), b.end, b.most);
    };
    // Found by review (APR-008): each block 0 to 25 ms late at random, the queue on
    // the rise. The largest burst raised the goal, for good; then AOO's queue had no
    // room for the next one and dropped everything in it: 5 interruptions, none with mode 3.
    for (const unsigned block : {128u, 64u})
        tests["drift-bursts-" + std::to_string(block)] = [hostRun, hostLine, block] {
            Way way[2];
            const double most = block == 128 ? 25 : 13;
            U gaps[2]{};
            for (const int occ : {3, 5}) {
                auto& w = way[occ == 5];
                w.most = most;
                const auto b = hostRun(block, occ, 30, 400, 500, 0, 0, [&w](Sim& s) { s.p[0].eng->setRxFault({&w, &Way::verdict, nullptr, &Way::release}); },
                                       [&, o = occ == 5](double t, Sim& m) { if (t < 9) gaps[o] = m.p[0].eng->peerStats(0).gaps; });  // before Recover: not heard
                const std::string n = "drift-bursts " + std::to_string(block) + ", mode " + std::to_string(occ) + ": ";
                hostLine(n, b);
                std::printf("INFO %slost %llu blocks\n", n.c_str(), (unsigned long long)b.s->p[0].eng->peerStats(0).aooLost.load());
                gaps[occ == 5] = b.gaps - gaps[occ == 5];
                if (occ == 5) expect(b.s->p[0].eng->peerStats(0).aooLost == 0 && b.ends == 0, n + "nothing that came was dropped, never locked");
            }
            expect(gaps[1] <= gaps[0], "drift-bursts " + std::to_string(block) + ": no more interruptions than with mode 3");
        };
    // Found while BL-038 was designed: the sender's network blocks are smaller than the
    // listener's. The headroom counted each as one of the listener's: a goal nobody
    // can reach, refilled until AOO's queue ran over and dropped sound that could be played.
    for (const auto& [theirs, mine] : {std::pair<unsigned, unsigned>{64, 256}, {128, 256}, {64, 128}, {256, 128}})
        tests["drift-blocks-" + std::to_string(theirs) + "-" + std::to_string(mine)] = [hostRun, hostLine, theirs = theirs, mine = mine] {
            for (const double ppm : {0.0, 60.0}) {
                Way w;
                w.most = 20;
                w.until = 60;
                U lost = 0;
                const auto b = hostRun(mine, 5, ppm, 300, 500, 0, 0, [&w](Sim& s) { s.p[0].eng->setRxFault({&w, &Way::verdict, nullptr, &Way::release}); },
                                       [&](double t, Sim& m) { if (t < 70) lost = m.p[0].eng->peerStats(0).aooLost; }, false,
                                       [theirs](Sim& s) { s.p[1].block = theirs; s.sizes[1] = {theirs}; });
                const std::string n = "drift-blocks " + std::to_string(theirs) + " to " + std::to_string(mine) + ", " + std::to_string(int(ppm)) + " ppm: ";
                hostLine(n, b);
                long lo = std::numeric_limits<long>::max(), hi = 0;
                for (const auto& [t, x] : b.lag) if (t > 180) { lo = std::min(lo, x); hi = std::max(hi, x); }
                lost = b.s->p[0].eng->peerStats(0).aooLost - lost;
                std::printf("INFO %slost %llu blocks on the calm path, %ld to %ld frames from 180 s on\n", n.c_str(), (unsigned long long)lost, lo, hi);
                expect(lost == 0 && b.ends == 0, n + "nothing dropped once the path is calm, never locked");
                expect(lo > 0 && hi - lo <= long(mine) / 2 + 76, n + "the delay stays");
            }
        };
    // Found by review (APR-008): another policy while the reserve is in use. Its
    // floor is no reason to refill the same once more (8 ms that stayed).
    tests["headroom-policy"] = [hostRun, hostLine] {
        long end[2]{};
        for (const bool change : {false, true}) {
            bool done = false;
            const auto b = hostRun(128, 5, 0, 240, 500, 0, 0, [](Sim& s) {
                s.p[0].fault = std::make_unique<FaultPlan>();
                s.p[0].fault->eng = s.p[0].eng.get();
                s.p[0].eng->setRxFault({s.p[0].fault.get(), &FaultPlan::verdict, &FaultPlan::isBehind, &FaultPlan::release});
            }, [&](double t, Sim& m) {
                m.p[0].fault->delayUs = t > 40 ? 20000 : 0;
                if (change && !done && t > 60) { done = true; m.p[0].eng->setAdaptivePolicy(P2Config::Adaptive::Policy::stability); }
            }, true);
            hostLine(std::string("headroom-policy, ") + (change ? "stability from 60 s on: " : "balanced: "), b);
            expect(b.ends == 0 && b.s->p[0].eng->peerStats(0).extraMax > 0, "headroom-policy: the reserve is used, never locked");
            end[change] = b.end;
        }
        expect(end[1] <= end[0] + 128 + 8, "headroom-policy: the change adds no more than its floor");
    };
    // The refill at its fastest: the bounds of `quality`.
    // Research: Q = clock difference (ppm), no control at work. Not in CTest.
    tests["quality-look"] = [] {
        const char* q = std::getenv("Q");
        (void)quality::run({"clock difference", q ? std::atof(q) : 150, 0, 0, 0}, 10 + 2 * 24 + 1.5);
    };
    tests["headroom-quality"] = [] {
        using namespace quality;
        const double secs = 10 + 2 * 24 + 1.5;
        // The response depends on where between two samples AOO reads: 2.1 to 4.3 dB for
        // plain differences of 100-200 ppm (quality-look). Compared with one of the refill's sign.
        const auto up = run({"ppm-100", -100, 0, 0, 0}, secs), dn = run({"ppm-200", -100, 100, 0, 0}, secs), gd = run({"refill, mode 5", 0, 0, 0, 0, 5, 35}, secs);
        expect(gd.refill <= -149, "headroom-quality: refilled at 150 ppm all the time");
        expect(gd.segs[sine] >= 2 && gd.silencePeak <= 1e-6 && gd.clicks == 0 && gd.ampErrDb <= 0.1 && gd.pitchCents <= 0.5, "headroom-quality: no discontinuity, 1 kHz level within 0.1 dB, pitch within 0.5 cent");
        expect(gd.thdnShortDb <= -45 && gd.sweepDevDb <= 5 && gd.mtAmpErrDb <= 5 && gd.drumErrDb <= 2 && gd.impEnergyMinDb >= -3.5, "headroom-quality: within AOO's linear interpolation, the bounds of `quality`");
        expect(gd.thdnShortDb <= std::max(up.thdnShortDb, dn.thdnShortDb) + 3 && gd.sweepDevDb <= std::max(up.sweepDevDb, dn.sweepDevDb) + 0.5, "headroom-quality: no worse than a 100-200 ppm clock difference (within 3 dB THD+N, 0.5 dB response)");
    };
    // Nothing to drain: the output is the one of mode 3.
    tests["goal-same"] = [] {
        std::vector<float> was;
        for (const int occ : {3, 4}) {
            auto s = build(2);
            s->block = 128; s->lead = 3; s->aooMs = 5; s->seconds = 20; s->occ = occ;
            s->sizes = {{128}, {128}};
            make(*s, 1);
            s->p[0].dev->ppm = 50;
            mesh(*s, 2);
            run(*s, {0, 1});
            expect(s->p[0].eng->peerStats(0).guardActs == 0 && s->p[0].eng->peerStats(0).framesPlayed > sec(8), "goal-same: played, nothing drained");
            if (occ == 3) was = s->p[0].dev->left;
            else expect(was == s->p[0].dev->left, "goal-same: the same output as mode 3");
        }
    };
    // With the adaptive reserve: handed back in one dose, exactly, and an outage
    // in the middle of it does not make it lose the goal.
    tests["goal-adapt"] = [lateRun, lateLine] {
        for (const unsigned block : {256u, 128u, 64u})
            for (const bool cut : {false, true}) {
                LateCase c;
                c.block = block;
                c.rules = {{0, 11.003, 11.028, 2, 0}};
                if (cut) c.rules.push_back({0, 60.003, 60.2, 1, 0});
                c.seconds = 170;
                c.noise = true;
                c.ppm = 0;
                c.more = [](Sim& s) { s.occ = 4; };
                double at = -1;  // the correction when the stream is cut
                c.fine = [&](double t, Sim& m) { if (at < 0 && t >= 60) at = double(m.p[0].eng->peerStats(0).corrMilliPpm) / 1000; };
                const auto b = lateRun(c, true);
                const std::string n = "goal-adapt " + std::to_string(block) + (cut ? ", cut: " : ": ");
                lateLine(n, b);
                const auto was = analyse(*b.s, 0, {1}, sec(9), sec(10.9)).src[0], end = analyse(*b.s, 0, {1}, sec(167), sec(169.5)).src[0];
                const auto& p = b.s->p[0].eng->peerStats(0);
                std::printf("INFO %sdelay %ld, %ld frames, %.0f ppm at 60 s, doses %llu\n", n.c_str(), was.lag, end.lag, at, (unsigned long long)p.guardActs);
                // cut: AOO fills its queue anew, up to a block of phase apart, and
                // what the correction drains while it slews back comes on top.
                const double rest = at * at / (2 * P2Config{}.occupancy.goalSlewPpmPerSec) * 0.048;
                expect(b.lasting == 0 && b.ends == 0 && b.now == 0 && b.gaps == U(cut) && clean(end) && std::labs(end.lag - was.lag) <= (cut ? long(block) + 8 + long(rest) : 24) && at > 50 && p.corrMilliPpm == 0, n + "back at the delay before");
            }
    };
    // A sender whose blocks always come eight at once: no excess.
    tests["goal-bursts"] = [lateRun, lateLine] {
        LateCase c;
        c.noise = true;
        c.ppm = 0;
        c.seconds = 200;
        c.more = [](Sim& s) { s.sizes[1] = {1024}; s.lead = 10; s.noRef = true; s.occ = 4; };
        const auto b = lateRun(c, false);
        lateLine("goal-bursts: ", b);
        expect(b.gaps == 0 && b.outages.empty() && b.ends == 0 && b.played > sec(189), "goal-bursts: heard all the time");
    };
    // The sender's callbacks grow to many blocks while it plays (found by
    // review): the goal from before cannot be reached any more, and draining
    // for it took the lead until the stream broke.
    tests["goal-rhythm"] = [] {
        for (const auto& [lead, size, restart, stall] : {std::tuple<unsigned, unsigned, bool, double>{10, 1024, true, 0}, {10, 1024, false, 0}, {8, 768, true, 0}, {12, 1024, true, 60}}) {
            auto s = build(2);
            s->block = 128; s->lead = lead; s->aooMs = 5; s->noRef = true; s->seconds = 200; s->occ = 4;
            s->sizes = {{128}, {128}};
            s->p[0].rec.supplyHoldMs = 500;
            make(*s, 1);
            s->p[0].dev->stallMode = 2;
            if (stall > 0) s->p[0].dev->stalls.push_back({stall, 35});
            mesh(*s, 2);
            bool changed = false, again = false;
            U gaps = 0;
            s->event = [&, size = size, restart = restart, after = stall > 0 ? stall + 1 : 22.0](double t, Sim& m) {
                if (!changed && t >= 20) { changed = true; m.p[1].dev->sizes = {size}; if (restart) (void)m.p[1].eng->restart(); }
                if (!again && t >= 21) { again = true; m.p[1].own.recover(); }
                if (t < after) gaps = m.p[0].eng->peerStats(0).gaps;
            };
            run(*s, {0, 1});
            const auto& p = s->p[0].eng->peerStats(0);
            const std::string n = "goal-rhythm, lead " + std::to_string(lead) + ", callbacks of " + std::to_string(size) + (restart ? ", new stream: " : ": ");
            std::printf("INFO %sgaps %llu, doses %llu, correction at the end %.1f ppm\n", n.c_str(), (unsigned long long)(p.gaps - gaps), (unsigned long long)p.guardActs, double(p.corrMilliPpm) / 1000);
            expect(changed && p.gaps == gaps && p.corrMilliPpm == 0 && p.guardActs <= 4 && s->p[0].eng->session().outputEndCount(OutputEnd::noReadySources) == 0, n + "heard all the time, the drain ends");
        }
    };
    // The next participant in the slot does not get the last one's correction
    // (found by review: its new sink knows nothing of the shaped tags).
    tests["goal-reuse"] = [] {
        auto s = build(3);
        s->block = 64; s->lead = 4; s->aooMs = 5; s->noRef = true; s->seconds = 170; s->occ = 4;
        s->sizes = {{64}, {64}, {64}};
        s->p[0].rec.supplyHoldMs = 500;
        make(*s, 2);
        s->p[0].dev->stallMode = 2;
        for (double t = 15; t < 110; t += 10) s->p[0].dev->stalls.push_back({t, 60});
        mesh(*s, 3);
        bool gone = false, back = false;
        double ppm = 0, mean[2]{};
        U sum = 0, n = 0;
        int window = 0;
        s->event = [&](double t, Sim& m) {
            auto& e = *m.p[0].eng;
            const auto& p = e.peerStats(1);
            if (!gone && t >= 110) { gone = true; ppm = double(p.corrMilliPpm) / 1000; e.removePeer(1); }
            if (gone && !back && e.peerState(1) == PeerState::vacant) back = e.addPeer(*m.p[2].eng, 3) == 1;
            for (const auto& [from, i] : {std::pair<double, int>{113, 0}, {160, 1}}) {
                if (window == 2 * i && t >= from) { ++window; sum = p.fillSum; n = p.fillN; }
                if (window == 2 * i + 1 && t >= from + 5) { ++window; mean[i] = double(p.fillSum - sum) / double(p.fillN - n) / 1000 * 256; }
            }
        };
        run(*s, {0, 1, 2});
        std::printf("INFO goal-reuse: %.0f ppm when it left; queue of the next one %.0f frames, %.0f after 47 s\n", ppm, mean[0], mean[1]);
        expect(back && window == 4 && ppm > 100 && std::fabs(mean[0] - mean[1]) <= 16, "goal-reuse: the next participant's queue stays as it is");
    };
    // BL-013 C4 (docs/ADAPTIVE_BL013.md 9): one control, three budgets of delay.
    using Policy = P2Config::Adaptive::Policy;
    static constexpr Policy policies[]{Policy::lowLatency, Policy::balanced, Policy::stability};
    static constexpr const char* policyNames[]{"low", "balanced", "stability"};
    const auto lagOf = [](const Late& x, double from, double to) { return analyse(*x.s, 0, {1}, sec(from), sec(to)).src[0]; };
    // Nothing late: `low` gives the same output as none, `stability` the same
    // sound later by its floor. Both also with lost blocks.
    tests["policy-same"] = [lateRun, lateLine, lagOf] {
        for (const unsigned block : {256u, 128u, 64u})
            for (const bool loss : {false, true}) {
                LateCase c;
                c.block = block;
                c.seconds = 16;
                c.noise = true;
                c.ppm = 0;
                if (loss) c.rules = {{0, 11, 12, 1, 0.05}};
                const auto off = lateRun(c, false);
                c.policy = Policy::lowLatency;
                const auto low = lateRun(c, true);
                c.policy = Policy::stability;
                const auto safe = lateRun(c, true);
                const std::string n = "policy-same " + std::to_string(block) + (loss ? ", loss: " : ": ");
                lateLine(n + "stability: ", safe);
                const auto w = lagOf(off, 12.5, 15.5), x = lagOf(safe, 12.5, 15.5);
                const long floor = long((480 + block - 1) / block * block);
                std::printf("INFO %sdelay %.1f, stability %.1f ms\n", n.c_str(), double(w.lag) / 48, double(x.lag) / 48);
                if (!loss) expect(low.z() == off.z() && low.most == 0, n + "low latency: bit-identical output");
                const auto y = lagOf(low, 12.5, 15.5);  // lost blocks are waited for a little longer (section 10)
                expect(low.most == 0 && clean(y) && y.lag == w.lag && low.lost <= off.lost && low.zeroed <= off.zeroed, n + "low latency: the same delay, no more is lost");
                expect(clean(x) && x.lag == w.lag + floor && safe.now * block == U(floor) && safe.waits == 0 && safe.outages.empty() && safe.ends == 0, n + "stability: whole, later by the floor");
                expect(safe.zeroed <= off.zeroed, n + "stability: no more is lost");
            }
    };
    // Uneven lateness: the larger the budget, the less time out.
    for (const unsigned block : {256u, 128u, 64u})
        tests["policy-late-" + std::to_string(block)] = [lateRun, lateLine, uneven, smooth, allAccounted, block] {
            U out[4]{};
            double reserve[4]{};
            for (U seed = 1; seed <= 3; ++seed)
                for (int k = -1; k < 3; ++k) {
                    LateCase c;
                    c.block = block;
                    c.rules = uneven(seed, block == 64 ? 22 : 28);
                    c.seconds = 24;
                    if (k >= 0) c.policy = policies[k];
                    const auto b = lateRun(c, k >= 0);
                    const std::string n = "policy-late " + std::to_string(block) + ", " + std::to_string(seed) + ", " + (k < 0 ? "off" : policyNames[k]) + ": ";
                    lateLine(n, b);
                    out[k + 1] += b.out;
                    reserve[k + 1] += b.reserve / 3;
                    if (k >= 0) expect(b.ends == 0 && b.lasting == 0 && b.gaps == 0 && smooth(b) && allAccounted(b) && b.s->p[0].dev->overCeiling == 0, n + "the stream never stops, no step, all accounted");
                }
            std::printf("INFO policy-late %u: out %.1f / %.1f / %.1f / %.1f ms, mean reserve %.1f / %.1f / %.1f ms\n", block, double(out[0]) / 48, double(out[1]) / 48, double(out[2]) / 48, double(out[3]) / 48,
                        reserve[1], reserve[2], reserve[3]);
            expect(out[1] * 2 < out[0] && out[2] <= out[1] && out[3] < out[2], "policy-late " + std::to_string(block) + ": less time out with each larger budget");
            expect(reserve[1] < reserve[2] && reserve[2] < reserve[3] && reserve[1] <= 6, "policy-late " + std::to_string(block) + ": and more delay");
        };
    // Late once: `low` is out as long as `balanced` and keeps at most its 5 ms
    // of it if what waited comes at once; if it comes one by one, what has come
    // when the next block must play decides: never more delay than `balanced`.
    for (const unsigned block : {256u, 128u, 64u})
        tests["policy-once-" + std::to_string(block)] = [lateRun, lateLine, lagOf, allAccounted, block] {
            const double ms = block == 256 ? 31 : block == 128 ? 27 : 22;
            const U keep = (240 + block - 1) / block;
            for (const U apart : {U(0), U(150), U(400)}) {
                U dropped = 0, more = 0;
                for (int phase = 0; phase < (apart ? 4 : 1); ++phase) {
                    LateCase c;
                    c.block = block;
                    c.seconds = apart ? 16 : 90;
                    c.noise = true;
                    c.ppm = 0;
                    c.more = [=](Sim& s) { auto& f = *s.p[0].fault; f.stallAt = 11003000; f.stallTo = f.stallAt + U(ms * 1000) - U(phase) * s.block * 1000 / 192; f.apartUs = apart; };
                    const auto a = lateRun(c, true);
                    c.policy = Policy::lowLatency;
                    const auto b = lateRun(c, true);
                    const std::string n = "policy-once " + std::to_string(block) + ", " + std::to_string(apart) + " us apart, " + std::to_string(phase) + ": ";
                    lateLine(n + "low: ", b);
                    const auto was = lagOf(b, 9, 10.9), held = lagOf(b, 12, 15.5), other = lagOf(a, 12, 15.5);
                    std::printf("INFO %sdelay %.1f, then low %.1f, balanced %.1f ms; dropped %llu\n", n.c_str(), double(was.lag) / 48, double(held.lag) / 48, double(other.lag) / 48, (unsigned long long)b.dropped);
                    expect(a.outages.size() == 1 && b.outages.size() == 1 && b.out == a.out && b.gaps == 0 && allAccounted(b), n + "out as long as with the larger budget");
                    expect(clean(was) && clean(held) && std::labs(other.lag - held.lag - long(b.dropped * block)) <= 8, n + "less delay by what was dropped");
                    dropped += b.dropped;
                    more += a.most - keep;
                    if (apart) continue;
                    const auto end = lagOf(b, 86, 89.5);
                    std::printf("INFO %sat the end %.1f ms\n", n.c_str(), double(end.lag) / 48);
                    expect(b.dropped == a.most - keep && held.lag <= was.lag + long(keep * block) + 8, n + "late by no more than its budget");
                    expect(b.now == 0 && clean(end) && std::labs(end.lag - was.lag) <= std::max(long(block), 100L) + 8, n + "back at the delay before");
                }
                std::printf("INFO policy-once %u, %llu us apart: dropped %llu of %llu\n", block, (unsigned long long)apart, (unsigned long long)dropped, (unsigned long long)more);
                if (apart == 150) expect(dropped > 0, "policy-once " + std::to_string(block) + ": also of what comes one by one");
            }
        };
    // Late from now on, for good (another route): nothing is dropped again and
    // again to get back under the budget. Also with callbacks of many blocks.
    tests["policy-step"] = [lateRun, lateLine, lagOf] {
        for (const auto& [block, big, ms] : {std::tuple<unsigned, unsigned, double>{256, 256, 30}, {128, 128, 25}, {64, 64, 20}, {128, 512, 25}, {64, 256, 20}, {128, 128, 12}})
            for (int k = 0; k < 3; ++k) {
                LateCase c;
                c.block = block;
                c.seconds = 45;
                c.noise = true;
                c.ppm = 0;
                c.policy = policies[k];
                c.more = [big = big](Sim& s) { s.sizes[1] = {big}; };
                c.fine = [ms = ms](double t, Sim& m) { if (t >= 11) m.p[0].fault->delayUs = U(ms * 1000); };
                const auto b = lateRun(c, true);
                const std::string n = "policy-step " + std::to_string(big) + "/" + std::to_string(block) + ", " + std::to_string(int(ms)) + " ms, " + policyNames[k] + ": ";
                lateLine(n, b);
                const auto end = lagOf(b, 35, 44);
                U later = 0;
                for (const auto& o : b.outages) later += o.from > sec(12) ? o.frames : 0;
                std::printf("INFO %sdropped %llu, out later %.1f ms\n", n.c_str(), (unsigned long long)b.dropped, double(later) / 48);
                expect(b.ends == 0 && b.lasting == 0 && clean(end) && b.outages.size() <= 3 && b.out < sec(0.1), n + "heard again, whole");
            }
    };
    // Late in a rhythm (found by review: `low` dropped what each wait had
    // brought and so had to wait at every one, for good; once it even locked).
    tests["policy-rhythm"] = [lateRun, lateLine] {
        for (const auto& [block, held, every] : {std::tuple<unsigned, double, double>{256, 22, 25}, {256, 20, 40}, {128, 20, 40}, {64, 20, 40}, {128, 22, 100}, {128, 22, 400}, {64, 18, 900}}) {
            LateCase c;
            c.block = block;
            c.ppm = 0;
            c.seconds = 22;
            for (double t = 11.003; t < 21; t += every / 1000) c.rules.push_back({0, t, t + held / 1000, 2, 0});
            const auto off = lateRun(c, false);
            c.policy = Policy::lowLatency;
            const auto b = lateRun(c, true);
            const std::string n = "policy-rhythm " + std::to_string(block) + ", " + std::to_string(int(held)) + " of " + std::to_string(int(every)) + " ms: ";
            lateLine(n + "off: ", off);
            lateLine(n + "low: ", b);
            std::printf("INFO %sout %.1f -> %.1f ms, dropped %llu, locks %llu -> %llu\n", n.c_str(), double(off.out) / 48, double(b.out) / 48, (unsigned long long)b.dropped, (unsigned long long)off.ends, (unsigned long long)b.ends);
            expect(b.ends == 0 && b.gaps == 0 && b.out < sec(0.08) && (off.ends || b.out <= off.out), n + "out a few times, then it stays");
        }
    };
    // Changed while it plays, waits, hands back or is out: no stream restarts,
    // nothing is cut, and each budget is reached.
    tests["policy-switch"] = [lateRun, lateLine, lagOf, smooth] {
        for (const unsigned block : {256u, 128u, 64u}) {
            const std::string n = "policy-switch " + std::to_string(block) + ": ";
            const U floor = (480 + block - 1) / block;
            const auto change = [](std::vector<std::pair<double, Policy>> at) {
                return [at, i = std::size_t(0)](double t, Sim& m) mutable { if (i < at.size() && t >= at[i].first) m.p[0].eng->setAdaptivePolicy(at[i++].second); };
            };
            LateCase c;  // nothing late: the floor is handed back, not heard
            c.block = block;
            c.noise = true;
            c.ppm = 0;
            c.seconds = 110;
            for (const int occ : {3, 4}) {
                c.policy = Policy::stability;
                c.more = [occ](Sim& s) { s.occ = occ; };
                c.fine = change({{12, Policy::lowLatency}});
                const auto down = lateRun(c, true);
                lateLine(n + "stability to low: ", down);
                const auto before = lagOf(down, 9, 11.5), after = lagOf(down, 100, 109);
                std::printf("INFO %sdelay %.1f, then %.1f ms\n", n.c_str(), double(before.lag) / 48, double(after.lag) / 48);
                expect(down.outages.empty() && down.now == 0 && down.back == floor && clean(before) && clean(after) && std::labs(before.lag - after.lag - long(floor * block)) <= std::max(long(block), 100L) + 8, n + "stability to low: the floor goes, unheard");
            }
            c.more = nullptr;
            c.policy = Policy::lowLatency;  // up: from the next outage on
            c.seconds = 16;
            c.rules = {{0, 13, 13.1, 1, 0}};
            c.fine = change({{12, Policy::stability}});
            const auto up = lateRun(c, true);
            lateLine(n + "low to stability, out: ", up);
            c.fine = nullptr;
            const auto stays = lateRun(c, true);
            const auto w = lagOf(stays, 13.6, 15.5), x = lagOf(up, 13.6, 15.5);
            std::printf("INFO %sdelay after the outage without a change %.1f, with it the outage %.1f ms, clean %d\n", n.c_str(), double(w.lag) / 48, double(x.lag) / 48, int(clean(x)));
            expect(up.outages.size() == 1 && up.now == floor && clean(x) && std::labs(x.lag - w.lag - long(floor * block)) <= 8, n + "low to stability: the floor is there after the next outage");
            c.noise = false;  // back and forth every 37 ms through waits, an outage and its return
            c.ppm = 30;
            c.seconds = 16;
            c.rules = {{0, 11.003, 11.03, 2, 0}, {0, 11.06, 11.09, 2, 0}, {0, 12, 12.09, 2, 0}, {0, 12.12, 12.145, 2, 0}, {0, 13, 13.03, 2, 0}};
            std::vector<std::pair<double, Policy>> often;
            for (int i = 0; i < 100; ++i) often.push_back({10.9 + 0.037 * i, policies[(i * 7 + i / 3) % 3]});
            c.fine = change(often);
            const auto mixed = lateRun(c, true);
            const auto off = lateRun(c, false);
            lateLine(n + "often: ", mixed);
            lateLine(n + "often, off: ", off);
            expect(mixed.ends == 0 && mixed.lasting == 0 && mixed.out <= off.out && smooth(mixed) && mixed.s->p[0].dev->overCeiling == 0, n + "often: out no longer than without, no step");
        }
    };
    // Three: the one that is late alone is dropped from.
    tests["policy-three"] = [lateRun, lateLine] {
        for (int k = 0; k < 3; k += 2) {
            LateCase c;
            c.n = 3;
            c.noise = true;
            c.ppm = 0;
            c.policy = policies[k];
            c.rules = {{0, 11.003, 11.03, 2, 0}, {0, 13, 13.04, 2, 0}};
            c.seconds = 18;
            const auto b = lateRun(c, true);
            const std::string n = std::string("policy-three, ") + policyNames[k] + ": ";
            lateLine(n, b);
            const auto& q = b.s->p[0].eng->peerStats(1);
            const auto first = analyse(*b.s, 0, {1, 2}, sec(9), sec(10.9)), back = analyse(*b.s, 0, {1, 2}, sec(15), sec(17.5));
            expect(q.waits == 0 && q.waitDropped == 0 && q.framesSilent == 0 && clean(back.src[1]) && back.src[1].lag == first.src[1].lag, n + "the other participant is heard whole, at its own delay");
            expect(clean(back.src[0]) && b.waits > 0 && (k != 0 || b.dropped > 0), n + "the late one is heard again");
        }
    };
    // Lost blocks, the answer to a request one round trip away (the stream is on time).
    const auto answerCase = [](unsigned block, double ms, double loss) {
        LateCase c;
        c.block = block;
        c.rules = {{0, 11, 21, 1, loss}};
        c.seconds = 23;
        c.more = [ms](Sim& s) { s.p[0].fault->answerUs = U(ms * 1000); };
        return c;
    };
    // Without a request (P2Config::aooResendLimit 0) every lost block is zeros.
    const auto noRequests = [](LateCase c) {
        c.more = [was = c.more](Sim& s) { if (was) was(s); s.resend = 0; };
        return c;
    };
    const auto answerLine = [](const std::string& n, const Late& r) {
        const auto& p = r.s->p[0].eng->peerStats(0);
        std::printf("INFO %slost %llu, zeros %.1f ms, out %.1f ms, asked %llu, came %llu, of use %llu, ticks that waited %llu, corrections %llu, gaps %llu, ends %llu\n", n.c_str(), (unsigned long long)r.lost,
                    double(r.zeroed) / 48, double(r.out) / 48, (unsigned long long)p.resendAsked.load(), (unsigned long long)p.resendCame.load(), (unsigned long long)p.aooResent.load(),
                    (unsigned long long)p.resendWaits.load(), (unsigned long long)p.guardActs.load(), (unsigned long long)r.gaps, (unsigned long long)r.ends);
    };
    // A lost block may use the reserve of `stability`, too. Same delay; a hopeless line is hardly asked or waited for.
    for (const unsigned block : {256u, 128u, 64u})
        tests["answer-" + std::to_string(block)] = [lateRun, answerCase, answerLine, allAccounted, lagOf, block] {
            enum { no, yes, depends };  // without a reserve: on the start phase
            struct { double ms; Policy policy; int helps; } const cases[]{
                {1, Policy::lowLatency, depends}, {block == 64 ? 8.0 : 5.0, Policy::stability, yes}, {30, Policy::lowLatency, no}, {30, Policy::stability, no}};
            for (const auto& x : cases)
                for (const bool wake : {false, true}) {  // wake: the worker looks only when it asked to
                    auto c = answerCase(block, x.ms, 0.05);
                    c.noise = true;
                    c.ppm = 0;
                    c.wake = wake;
                    c.policy = x.policy;
                    const auto off = lateRun(c, false), on = lateRun(c, true);
                    const std::string n = "answer " + std::to_string(block) + ", " + policyNames[int(x.policy)] + ", " + std::to_string(int(x.ms)) + " ms" + (wake ? ", worker wakes when asked: " : ": ");
                    answerLine(n + "off: ", off);
                    answerLine(n + "on: ", on);
                    const auto& p = on.s->p[0].eng->peerStats(0);
                    const auto a = lagOf(on, 9, 10.9), b = lagOf(on, 21.2, 22.8);
                    const long more = long((on.now - (x.policy == Policy::stability ? (480 + block - 1) / block : 0)) * block);  // for a run of losses longer than the buffer
                    expect(on.gaps == 0 && on.ends == 0 && on.out <= off.out && allAccounted(on) && clean(a) && clean(b) && b.lag == a.lag + more, n + "not interrupted more, the delay stays");
                    if (x.helps == yes) expect(on.lost * 5 < off.lost && on.zeroed * 5 < off.zeroed, n + "most blocks come back in time");
                    else  // wake: the losses are drawn when the worker looks, so `off` has others
                        expect((wake ? on.zeroed <= p.faultDropped * block : on.zeroed + on.out <= off.zeroed + off.out) && (x.helps == depends || (p.resendAsked <= 20 && p.resendWaits <= 60)), n + "no worse, hopeless requests are only tried once in a while");
                }
        };
    // For a minute, clocks apart: what waits meanwhile is no excess to drain.
    tests["answer-steady"] = [lateRun, answerCase, answerLine] {
        for (const unsigned block : {256u, 128u, 64u}) {
            auto c = answerCase(block, 6, 0.05);
            c.rules[0].to = 71;
            c.seconds = 72;
            c.policy = Policy::stability;
            const auto b = lateRun(c, true);
            const auto& p = b.s->p[0].eng->peerStats(0);
            const std::string n = "answer-steady " + std::to_string(block) + ": ";
            answerLine(n, b);
            expect(b.gaps == 0 && b.waits == 0 && b.outages.empty() && b.lost * 8 < p.resendAsked && p.guardActs == 0 && b.now == b.most && p.margin.tooLate == 0, n + "repaired all along, the queue is left as it is");
        }
    };
    // Found by the review: its own worker held up for a moment, at other phases,
    // without the hold (one block missing locks the output). A tick that waits
    // for a lost block must leave the lead to the worker.
    tests["answer-held"] = [lateRun, answerCase, noRequests] {
        for (const auto& [block, k, ms] : {std::tuple<unsigned, int, double>{128, 0, 3}, {128, 0, 5}, {128, 1, 4}, {128, 2, 2}, {128, 2, 5}, {256, 2, 8}, {64, 2, 5}}) {
            U was = 0, now = 0, late = 0, lateWas = 0, lost = 0, lostWas = 0;
            for (int phase = 0; phase < 4; ++phase) {
                auto c = answerCase(block, 5, 0.03);
                c.policy = policies[k];
                c.hold = 0;
                c.conceal = false;
                c.ppm = 0;
                c.seconds = 21;
                for (double t = 11.2 + phase * 0.0011; t < 21; t += 0.0937) c.rx.push_back({t, t + ms / 1000});
                const auto a = lateRun(noRequests(c), true), b = lateRun(c, true);
                was += a.ends; now += b.ends; lostWas += a.lost; lost += b.lost;
                lateWas += a.s->p[0].eng->peerStats(0).late; late += b.s->p[0].eng->peerStats(0).late;
            }
            const std::string n = "answer-held " + std::to_string(block) + ", " + policyNames[k] + ", " + std::to_string(int(ms)) + " ms: ";
            std::printf("INFO %slocked %llu (no requests %llu) of 4, blocks too late %llu (%llu), lost %llu (%llu)\n", n.c_str(), (unsigned long long)now, (unsigned long long)was, (unsigned long long)late, (unsigned long long)lateWas,
                        (unsigned long long)lost, (unsigned long long)lostWas);
            expect(now <= was && late <= lateWas && lost <= lostWas, n + "no more locked or late than without requests");
        }
    };
    // Lost and late at once, all policies: compared with the same without requests.
    tests["answer-late"] = [lateRun, answerCase, answerLine, noRequests, uneven, smooth, allAccounted] {
        for (const unsigned block : {256u, 128u, 64u})
            for (int k = 0; k < 3; ++k) {
                U was = 0, now = 0;
                for (U seed = 1; seed <= 2; ++seed) {
                    auto c = answerCase(block, 0, 0.08);
                    const auto late = uneven(seed, block == 64 ? 22 : 28);
                    c.rules.insert(c.rules.begin(), late.begin(), late.end());  // the first that applies
                    c.more = nullptr;  // answers at once, unless the line is late
                    c.policy = policies[k];
                    const auto a = lateRun(noRequests(c), true), b = lateRun(c, true);
                    const std::string n = "answer-late " + std::to_string(block) + ", " + policyNames[k] + ", " + std::to_string(seed) + ": ";
                    answerLine(n + "no requests: ", a);
                    answerLine(n, b);
                    was += a.zeroed + a.out;
                    now += b.zeroed + b.out;
                    expect(b.ends == 0 && b.lasting == 0 && b.gaps <= a.gaps && smooth(b) && allAccounted(b), n + "the stream never stops, no step, all accounted");
                }
                expect(k == 2 ? now * 3 < was : now <= was, "answer-late " + std::to_string(block) + ", " + policyNames[k] + (k == 2 ? ": less than a third without the original" : ": no more without the original"));
            }
    };
    // Its own worker held up, three participants, other callbacks and clocks.
    tests["answer-mixed"] = [lateRun, answerCase, answerLine, noRequests, allAccounted] {
        struct { const char* name; unsigned block, sent; double ppm; unsigned n; std::vector<unsigned> sizes; bool stalls; } const cases[]{
            {"worker held up", 128, 128, 30, 2, {}, true}, {"three", 128, 128, 30, 3, {}, false}, {"100 ppm", 64, 64, 100, 2, {}, false}, {"256 to 64", 64, 256, 30, 2, {}, false},
            {"64 to 256", 256, 64, 30, 2, {}, false}, {"uneven callbacks", 128, 128, 30, 2, {192, 64, 128, 256, 32, 96}, false}};
        for (const auto& x : cases) {
            auto c = answerCase(x.block, 6, 0.05);
            c.n = x.n;
            c.ppm = x.ppm;
            c.sizes = x.sizes;
            c.policy = Policy::stability;
            if (x.stalls) for (double t = 11.2; t < 21; t += 0.37) c.rx.push_back({t, t + 0.004});
            c.more = [&x, was = c.more](Sim& s) { was(s); s.p[1].block = x.sent; s.sizes[1] = {x.sent}; };
            const auto a = lateRun(noRequests(c), true), b = lateRun(c, true);
            const std::string n = std::string("answer-mixed, ") + x.name + ": ";
            answerLine(n + "no requests: ", a);
            answerLine(n, b);
            expect(b.ends == 0 && b.gaps <= a.gaps && b.out <= a.out && (x.sent > x.block ? b.lost <= a.lost : b.lost * 3 < a.lost) && (x.block != x.sent || allAccounted(b)), n + (x.sent > x.block ? "a loss shows too late to repair it, no worse" : "repaired, not interrupted more often"));
            if (x.n == 3) {
                const auto& q = b.s->p[0].eng->peerStats(1);
                expect(q.aooLost == 0 && q.gaps == 0 && q.framesZeroed == 0 && q.framesSilent == 0 && q.resendWaits == 0, n + "the other participant is heard whole");
            }
        }
    };
    // Asking after one later block instead of three costs more where blocks are
    // merely out of order, and a line without room must not be loaded further.
    tests["answer-load"] = [lateRun, answerCase, answerLine, noRequests] {
        for (const unsigned block : {256u, 128u, 64u})
            for (int kind = 0; kind < 3; ++kind) {
                auto c = answerCase(block, 5, 0.0001);
                c.rules.clear();
                c.policy = Policy::stability;
                const double per = 48000.0 / block;
                c.more = [kind, per](Sim& s) {
                    auto& f = *s.p[0].fault;
                    if (kind < 2) { f.swapEvery = kind ? 5 : 20; f.swapUs = U(1.4e6 / per); }
                    else { f.delayUs = 5000; f.rules.push_back({0, 11, 23, 1, 1e-9}); }
                };
                c.fine = [kind, per](double t, Sim& s) { auto& f = *s.p[0].fault; if (kind == 2 && t >= 11 && f.perSecond == 0) { f.perSecond = 0.8 * per; f.levelAt = vnow; } };
                const auto a = lateRun(noRequests(c), true), b = lateRun(c, true);
                const auto& p = b.s->p[0].eng->peerStats(0);
                const U blocks = U(23 * per), more = p.arrivals - std::min<U>(p.arrivals, a.s->p[0].eng->peerStats(0).arrivals);
                const std::string n = "answer-load " + std::to_string(block) + (kind == 0 ? ", 1 of 20 out of order: " : kind == 1 ? ", 1 of 5 out of order: " : ", room for 80 %: ");
                answerLine(n + "no requests: ", a);
                answerLine(n, b);
                std::printf("INFO %s%llu datagrams more than without\n", n.c_str(), (unsigned long long)more);
                expect(b.gaps <= a.gaps && b.ends == 0 && b.lost <= a.lost + a.lost / 50 && more <= blocks / 16 + 20, n + "no more is lost, what is asked for in vain stays under 1/16 of the stream");
            }
    };
    // Stop, a fault, a lost lease, a participant that leaves: while a tick waits.
    tests["answer-stop"] = [lateRun, answerCase, answerLine] {
        const char* hows[]{"Stop", "device fault", "lease revoked", "leaves", "the policy changes"};
        for (const unsigned block : {256u, 64u})
            for (int how = 0; how < 5; ++how) {
                auto c = answerCase(block, 10, 0.2);
                c.policy = Policy::stability;
                c.seconds = 14;
                U at = 0;
                c.fine = [&](double t, Sim& m) {
                    auto& e = *m.p[0].eng;
                    if (at || t < 11.5 || e.peerStats(0).resendWaits < 5) return;
                    at = m.p[0].dev->left.size();
                    if (how == 0) e.emergencyStop();
                    if (how == 1) m.p[0].dev->fail();
                    if (how == 2) sessionOf(e).revoke(e.authority());
                    if (how == 3) e.removePeer(0);
                    if (how == 4) e.setAdaptivePolicy(Policy::lowLatency);
                };
                const auto b = lateRun(c, true);
                U sounding = 0;
                for (U i = at; i < b.z().size(); ++i) sounding += b.z()[i] != 0;
                const std::string n = "answer-stop " + std::to_string(block) + ", " + hows[how] + ": ";
                answerLine(n, b);
                if (how < 4) expect(at && sounding == 0, n + "silent from the next callback on");
                else expect(at && b.gaps == 0 && b.ends == 0 && b.outages.empty(), n + "goes on without an interruption");
            }
    };
    // Research, not in CTest: B block, L loss (%).
    tests["answer-sweep"] = [lateRun, answerCase] {
        const unsigned block = unsigned(std::atoi(std::getenv("B")));
        const double loss = std::atof(std::getenv("L")) / 100;
        for (const double ms : {1.0, 5.0, 10.0, 15.0, 20.0, 30.0}) {
            std::printf("INFO answer-sweep %u, %.0f %%, %.0f ms:", block, loss * 100, ms);
            for (int k = -1; k < 3; ++k) {
                auto c = answerCase(block, ms, loss);
                if (k >= 0) c.policy = policies[k];
                const auto b = lateRun(c, k >= 0);
                const auto& p = b.s->p[0].eng->peerStats(0);
                std::printf("  %s lost %llu asked %llu of use %llu out %zu gaps %llu ends %llu reserve %.1f;", k < 0 ? "off" : policyNames[k], (unsigned long long)b.lost, (unsigned long long)p.resendAsked.load(),
                            (unsigned long long)p.aooResent.load(), b.outages.size(), (unsigned long long)b.gaps, (unsigned long long)b.ends, b.reserve);
            }
            std::printf("\n");
        }
    };
    // Research, not in CTest: B block, J up to so many ms late, E apart (s).
    tests["policy-sweep"] = [lateRun, lateLine, uneven, smooth, allAccounted] {
        const unsigned block = unsigned(std::atoi(std::getenv("B")));
        const double ms = std::atof(std::getenv("J"));
        for (int k = -1; k < 3; ++k) {
            U out = 0, n = 0, gaps = 0, dropped = 0, bad = 0;
            double reserve = 0;
            for (U seed = 1; seed <= 4; ++seed) {
                LateCase c;
                c.block = block;
                c.rules = uneven(seed, ms, 38);
                c.seconds = 40;
                if (k >= 0) c.policy = policies[k];
                const auto b = lateRun(c, k >= 0);
                out += b.out; n += b.outages.size(); gaps += b.gaps; dropped += b.dropped; reserve += b.reserve / 4;
                bad += !smooth(b) || !allAccounted(b) || b.ends || b.lasting;
            }
            std::printf("INFO policy-sweep %u, %.0f ms, %s: out %.1f ms, %llu times; streams ended %llu; mean reserve %.1f ms; dropped %llu; bad %llu\n", block, ms, k < 0 ? "off" : policyNames[k],
                        double(out) / 48, (unsigned long long)n, (unsigned long long)gaps, reserve, (unsigned long long)dropped, (unsigned long long)bad);
        }
    };
    // BL-042: the sender starts its stream anew twice, soon after another; or once,
    // and what still comes of the old stream comes with the new one. On a calm line
    // the margin and what is advised from it are as without that.
    for (const unsigned block : {256u, 128u, 64u})
        tests["stream-again-" + std::to_string(block)] = [lateRun, lagOf, block] {
            for (const int k : {-1, 2}) {
                int advised = 0;
                double least = 0;
                struct { const char* name; int times; double apart; bool late; } const cases[]{
                    {"not at all", 0, 0, false}, {"once", 1, 0, false}, {"twice, 40 ms apart", 2, 0.04, false}, {"twice, 0.5 s apart", 2, 0.5, false}, {"three times, 0.2 s apart", 3, 0.2, false}, {"once, the line late", 1, 0, true}};
                for (const auto& x : cases) {
                    LateCase c;
                    c.block = block; c.noise = true; c.ppm = 0; c.seconds = 16;
                    if (k >= 0) c.policy = policies[k];
                    if (x.late) c.rules = {{0, 10.997, 11.001, 2, 0}};
                    int done = 0;
                    c.fine = [&](double t, Sim& m) {
                        if (t < 10.9) const_cast<PeerStats&>(m.p[0].eng->peerStats(0)).margin.reset();
                        if (done >= x.times || t < 11 + done * x.apart) return;
                        ++done;
                        if (m.p[1].eng->restart() != OpenError::none || !m.p[1].eng->enableSend()) expect(false, "stream-again: started anew");
                    };
                    const auto r = lateRun(c, k >= 0);
                    const auto& g = r.s->p[0].eng->peerStats(0).margin;
                    const int now = int(r.s->p[0].eng->advisedBlocks(0));
                    const double worst = double(g.worstUs) / 1000;
                    if (!x.times) { advised = now; least = worst; }
                    const std::string n = "stream-again " + std::to_string(block) + ", " + (k < 0 ? "defaults" : policyNames[k]) + ", " + x.name + ": ";
                    std::printf("INFO %sworst margin %.2f ms, too late %llu, behind %llu, advised %d, out %.1f ms, ends %llu\n", n.c_str(), worst, (unsigned long long)g.tooLate, (unsigned long long)g.behind, now, double(r.out) / 48, (unsigned long long)r.ends);
                    expect(done == x.times && r.ends == 0 && clean(lagOf(r, 13, 15.8)), n + "heard whole again, never locked");
                    expect(g.blocks > 0 && g.seconds > 0 && g.tooLate == 0 && g.behind == 0 && worst > least - 1000.0 * block / 48000 - (x.late ? 4 : 0) && now <= advised + 1 + (x.late ? int(4 * 48 / block) : 0), n + "no block is taken for late, the advice stays");
                }
            }
        };
    // The same while the line loses some and holds some up: what is measured stays
    // near what the line does (at most 12 ms late).
    for (const unsigned block : {256u, 128u, 64u})
        tests["stream-again-rough-" + std::to_string(block)] = [lateRun, block] {
            double worst = 1e9;
            int advised = 0;
            for (U seed = 1; seed <= 25; ++seed) {
                U x = seed * 104729 + 7;
                const auto next = [&x] { x = x * 6364136223846793005ull + 1442695040888963407ull; return double((x >> 33) % 100000) / 100000; };
                LateCase c;
                c.block = block; c.noise = true; c.ppm = 0; c.seconds = 14;
                const double at = 11 + 0.01 * next(), apart = next() < 0.5 ? 0.012 * next() : 0.15 * next(), ms = 0.012 * next();
                const double from = at - 0.01 + 0.03 * next();
                if (next() < 0.7) c.rules.push_back({0, from, from + ms, 2, 0});
                if (next() < 0.7) c.rules.push_back({0, at - 0.02, at + 0.2, 1, 0.02 + 0.3 * next()});
                int done = 0;
                c.fine = [&](double t, Sim& m) {
                    if (t < 10.9) const_cast<PeerStats&>(m.p[0].eng->peerStats(0)).margin.reset();
                    if (done >= 2 || t < at + done * apart) return;
                    ++done;
                    if (m.p[1].eng->restart() != OpenError::none || !m.p[1].eng->enableSend()) expect(false, "stream-again-rough: started anew");
                };
                const auto r = lateRun(c, false);
                const auto& g = r.s->p[0].eng->peerStats(0).margin;
                expect(g.blocks > 100, "stream-again-rough " + std::to_string(block) + ", " + std::to_string(seed) + ": measured");
                worst = std::min(worst, double(g.worstUs) / 1000);
                advised = std::max(advised, int(r.s->p[0].eng->advisedBlocks(0)));
            }
            std::printf("INFO stream-again-rough %u: worst margin %.2f ms, advised at most %d blocks\n", block, worst, advised);
            expect(worst > -6, "stream-again-rough " + std::to_string(block) + ": the margin is that of the line");
        };
    // BL-043: the sender starts anew at each of `at`, and from then on nothing comes
    // through for `lost` s, the format of its new stream neither. What is left before the
    // deadline (the worst block of 2 s, with what `adapt` holds back; ms): before the first
    // one, after the last one, and at the end.
    struct AgainCase {
        unsigned block{128}, sent{128}, size{128}, sizeAfter{0};
        int policy{-1};  // -1: defaults
        std::vector<double> at{30};
        double lost{0.007}, after{60}, hostPpm{}, rough{}, roughFrom{8.5}, roughTo{14};  // rough: up to so many ms late, then
    };
    struct Again { double before{}, then{}, end{}; U out{}, ends{}, corrected{}; std::string line; std::vector<double> margins; int advised{}; };  // margins, advised: BL-044
    const auto againRun = [lateRun](const AgainCase& a) {
        Again r;
        LateCase c;
        c.block = a.block; c.ppm = 0; c.noise = false; c.seconds = a.at.back() + a.after;
        if (a.policy >= 0) c.policy = P2Config::Adaptive::Policy(a.policy);
        for (const double at : a.at) if (a.lost > 0) c.rules.push_back({0, at - 0.0005, at + a.lost, 1, 0});
        if (a.rough > 0) {
            U x = 104729;
            const auto next = [&x] { x = x * 6364136223846793005ull + 1442695040888963407ull; return double((x >> 33) % 100000) / 100000; };
            for (double t = a.roughFrom; t < a.roughTo; t += 0.05 + 0.3 * next()) c.rules.push_back({0, t, t + a.rough / 1000 * next(), 2, 0});
        }
        c.more = [&](Sim& s) { s.p[1].block = a.sent; s.sizes[1] = {a.size}; s.p[1].hostPpm = a.hostPpm; };
        std::size_t done = 0;
        double next = 6;
        const auto all = std::make_unique<MarginStats>();
        c.fine = [&](double t, Sim& m) {
            const auto& p = m.p[0].eng->peerStats(0);
            if (t >= next) {
                auto& g = const_cast<PeerStats&>(p).margin;
                const double left = double(g.worstUs) / 1000 + double(p.extraNow * a.block) / 48;
                if (next > a.at.back() + 4) {  // BL-044: as reported, and the seconds of all that time together
                    r.margins.push_back(double(g.worstUs) / 1000);
                    for (int i = 0; i < 2 * MarginStats::half; ++i) all->bins[i] += g.bins[i];
                    all->seconds += g.seconds;
                    r.advised = all->advise(1000.0 * a.block / 48);
                }
                g.reset();
                if (next <= a.at[0] - 0.4) r.before = left;
                if (next <= a.at.back() + 4) r.then = left;
                r.end = left;
                char x[40];
                std::snprintf(x, sizeof x, " %.1f", left);
                if (next > a.at[0] - 3) r.line += x;
                next = next < a.at[0] - 0.5 && next + 2 > a.at[0] - 0.5 ? a.at[0] - 0.5 : next + 2;
            }
            if (done == a.at.size() || t < a.at[done]) return;
            ++done;
            if (a.sizeAfter) m.p[1].dev->sizes = {a.sizeAfter};
            if (m.p[1].eng->restart() != OpenError::none || !m.p[1].eng->enableSend()) expect(false, "again-lost: started anew");
        };
        const auto l = lateRun(c, a.policy >= 0);
        r.out = l.out; r.ends = l.ends; r.corrected = l.s->p[0].eng->peerStats(0).corrTicks;
        return r;
    };
    const auto againLine = [](const std::string& n, const Again& r) {
        std::printf("INFO %sspare %.1f ms before, %.1f after, %.1f at the end; out %.1f ms, ends %llu, corrected for %llu ticks\n", n.c_str(), r.before, r.then, r.end, double(r.out) / 48, (unsigned long long)r.ends, (unsigned long long)r.corrected);
        if (std::getenv("MDEV_WHERE")) std::printf("  every 2 s:%s\n", r.line.c_str());
    };
    // What was waited comes back within a minute, to a block less than before at most (more to
    // come back with Stability: two minutes), also when the sender does it again and again.
    struct AgainTest { const char* name; AgainCase c; };
    const auto againLost = [&tests, againRun, againLine](const std::string& name, std::vector<AgainTest> cases) {
        tests[name] = [againRun, againLine, name, cases] {
            for (const auto& [what, c] : cases) {
                const auto r = againRun(c);
                const std::string n = name + ", " + what + ": ";
                againLine(n, r);
                expect(r.out == 0 && r.ends == 0 && r.then < r.before - 1.4 * c.block / 48, n + "the reserve was used, nothing was heard of it");
                expect(r.end >= r.before - 1.05 * c.block / 48 && r.end <= r.before + 0.1, n + "it is back, and no more than that");
            }
        };
    };
    const auto againCase = [](unsigned block, unsigned sent, double lost, auto&& more) {
        AgainCase c;
        c.block = block; c.sent = c.size = sent; c.lost = lost;
        more(c);
        return c;
    };
    againLost("again-lost-128", {{"defaults", {}}, {"blocks of 64", againCase(128, 64, 0.007, [](AgainCase&) {})}});
    againLost("again-lost-64", {{"blocks of 256", againCase(64, 256, 0.005, [](AgainCase&) {})},
                                {"twice", againCase(64, 256, 0.005, [](AgainCase& c) { c.at = {30, 95}; c.after = 65; })},
                                {"clocks 20 ppm apart", againCase(64, 256, 0.003, [](AgainCase& c) { c.after = 62; c.hostPpm = 20; })}});
    againLost("again-lost-uneven", {{"an uneven line at first, Stability", againCase(128, 128, 0.007, [](AgainCase& c) { c.policy = 2; c.after = 120; c.rough = 25; })}});
    // Found by review: `adapt` holds blocks back when the sender starts anew, and hands them
    // back later. The goal sank with each of them, for good.
    tests["again-lost-extra"] = [againRun, againLine] {
        AgainCase c;
        c.policy = 1; c.after = 200; c.rough = 25; c.roughFrom = 24; c.roughTo = 29.5;
        const auto lost = againRun(c);
        c.lost = 0;
        const auto calm = againRun(c);
        againLine("again-lost-extra: ", lost);
        againLine("again-lost-extra, nothing lost: ", calm);
        expect(lost.out == calm.out && lost.ends == 0 && lost.then < calm.then - 1.4 * c.block / 48, "again-lost-extra: the reserve was used, nothing was heard of it");
        expect(std::fabs(lost.end - calm.end) <= 1.05 * c.block / 48, "again-lost-extra: it ends like one that lost nothing");
    };
    // BL-044: what `adapt` handed back is drained for tens of seconds. All that time the
    // margin is that of the line and the buffer: within a block of what it is once the drain
    // is over, and so is what is advised from it. It sank by what had been drained.
    struct DrainTest { unsigned block; int policy; double rough, ppm, after; };
    const auto marginDrain = [&tests, againRun, againLine](const std::string& name, std::vector<DrainTest> cases) {
        tests[name] = [againRun, againLine, name, cases] {
            for (const auto& x : cases) {
                AgainCase c;
                c.block = c.sent = c.size = x.block; c.policy = x.policy; c.hostPpm = x.ppm;
                c.lost = 0; c.after = x.after; c.rough = x.rough; c.roughFrom = 24; c.roughTo = 29.5;
                const auto r = againRun(c);
                const std::string n = name + ", policy " + std::to_string(x.policy) + ", " + std::to_string(int(x.ppm)) + " ppm: ";
                againLine(n, r);
                const auto [least, most] = std::minmax_element(r.margins.begin(), r.margins.end());
                std::printf("INFO %sreported %.1f to %.1f ms, %.1f at the end; advised %+d blocks\n", n.c_str(), *least, *most, r.end, r.advised);
                const double block = 1.05 * c.block / 48;
                expect(r.corrected > 0 && r.ends == 0, n + "there was something to drain, nothing broke");
                expect(*least >= r.end - block && *most <= r.end + block, n + "the margin is right while it is drained");
                expect(r.advised <= 0, n + "no more is advised than is needed");
            }
        };
    };
    marginDrain("margin-drain-256", {{256, 1, 40, 0, 140}, {256, 1, 40, 20, 140}});
    marginDrain("margin-drain-128", {{128, 1, 25, 0, 130}, {128, 1, 25, 20, 130}, {128, 1, 25, -20, 130}});
    marginDrain("margin-drain-64", {{64, 1, 15, 0, 130}, {64, 0, 15, 0, 130}});
    // Nothing lost: the delay stays, not a tick is corrected.
    tests["again-calm"] = [againRun, againLine] {
        for (const auto& [block, sent, size] : {std::tuple<unsigned, unsigned, unsigned>{256, 256, 256}, {128, 128, 128}, {64, 64, 64}, {128, 256, 256}, {128, 128, 480}, {128, 128, 0}}) {
            AgainCase c;
            c.block = block; c.sent = sent; c.size = size; c.lost = 0; c.at = {25, 26}; c.after = 25;
            if (!size) { c.size = 480; c.sizeAfter = 128; c.at = {25}; }  // large callbacks needed more; it is not needed any more
            const auto r = againRun(c);
            const std::string n = "again-calm " + std::to_string(block) + ", blocks of " + std::to_string(sent) + ", callbacks of " + std::to_string(size) + ": ";
            againLine(n, r);
            expect(r.out == 0 && r.ends == 0 && r.corrected == 0 && std::fabs(r.end - r.then) < 0.1, n + "as before");
        }
    };
    // Research, not in CTest: any of these conditions.
    tests["again-look"] = [againRun, againLine] {
        const auto env = [](const char* n, double v) { const char* e = std::getenv(n); return e ? std::atof(e) : v; };
        AgainCase a;
        a.block = unsigned(env("B", 128)); a.sent = unsigned(env("SENT", a.block)); a.size = unsigned(env("SIZE", a.sent)); a.sizeAfter = unsigned(env("SIZE2", 0));
        a.policy = int(env("K", -1)); a.lost = env("LOST", 7) / 1000; a.after = env("AFTER", 60); a.hostPpm = env("PPM", 0); a.rough = env("ROUGH", 0);
        a.at = {env("AT", 30)};
        for (int i = 1; i < int(env("N", 1)); ++i) a.at.push_back(a.at.back() + env("APART", 60));
        againLine("again-look: ", againRun(a));
    };
    // BL-042: losses, late data, any callbacks, a sender with blocks of another length.
    // Played, silent and filled frames fall short of the callbacks by half a block at most (and a
    // frame for each interruption), not by half a block for each. B, SENT, S0 to S1: other conditions.
    tests["account-blocks"] = [lateRun, answerCase, uneven] {
        const auto env = [](const char* n, unsigned v) { const char* e = std::getenv(n); return e ? unsigned(std::atoi(e)) : v; };
        struct Case { unsigned block, sent; U from, to; };
        const std::vector<Case> cases = std::getenv("B") ? std::vector<Case>{{env("B", 0), env("SENT", env("B", 0)), env("S0", 1), env("S1", 12)}}
                                                         : std::vector<Case>{{256, 128, 37, 37}, {256, 128, 53, 55}, {256, 128, 61, 61}, {128, 64, 27, 29}, {64, 128, 25, 27}, {128, 256, 25, 26}, {256, 256, 25, 26}};
        for (const auto& [block, sent, first, last] : cases) for (U seed = first; seed <= last; ++seed) {
            U x = seed * 104729 + 7;
            const auto next = [&x] { x = x * 6364136223846793005ull + 1442695040888963407ull; return double((x >> 33) % 100000) / 100000; };
            const double loss = next() < 0.25 ? 0 : 0.4 * next(), answer = 12 * next(), ms = next() < 0.3 ? 0 : 30 * next();
            const int k = int(3 * next());
            const bool conceal = next() < 0.6;
            const int size = int(3 * next());
            auto c = answerCase(block, answer, loss);
            const auto late = uneven(seed, ms);
            if (loss == 0) c.rules.clear();  // 0: all of it
            c.rules.insert(c.rules.begin(), late.begin(), late.end());
            c.policy = policies[k];
            c.conceal = conceal;
            if (size == 1) c.sizes = {block * 2};
            if (size == 2) c.sizes = {block, block / 2, block * 2, block / 4};
            c.more = [sent = sent, before = c.more](Sim& m) { before(m); m.p[1].block = sent; m.sizes[1] = {sent}; };
            const auto r = lateRun(c, true);
            const U sum = r.played + r.silent + r.concealed, all = r.z().size() - r.from;
            const long long missing = (long long)all - (long long)sum;
            std::printf("INFO account-blocks %u to %u, seed %llu, %s, loss %.2f, answer %.1f ms, late %.1f ms, conceal %d, callbacks %d: missing %lld, out %zu times, lost %llu, gaps %llu, ends %llu\n", sent, block, (unsigned long long)seed, policyNames[k],
                        loss, answer, ms, int(conceal), size, missing, r.outages.size(), (unsigned long long)r.lost, (unsigned long long)r.gaps, (unsigned long long)r.ends);
            expect(r.ends || missing <= (long long)(block / 2 + 2 + r.outages.size()), "account-blocks " + std::to_string(sent) + " to " + std::to_string(block) + ", " + std::to_string(seed) + ": all accounted but half a block and a frame for each interruption");
        }
    };
    // Research, not in CTest: mode MDEV_OCC over start phases, stalls and their distance.
    tests["goal-sweep"] = [goalRun, goalLine] {
        const unsigned block = unsigned(std::atoi(std::getenv("B")));
        const int occ = std::atoi(std::getenv("O"));
        for (const double apart : {6.0, 14.0, 25.0})
            for (const double ms : {25.0, 45.0}) {
                const U phase = U(apart * 100 + ms * 20);
                goalLine("sweep " + std::to_string(block) + " mode " + std::to_string(occ) + " apart " + std::to_string(int(apart)) + " ms " + std::to_string(int(ms)) + ": ",
                         goalRun(block, occ, {20, 20 + apart}, 150 + apart, 0, 0, 0, phase, ms));
            }
    };

    // BL-024: jitter, loss, order, pauses, workers held up, a device that
    // stops and clocks apart, all at the same time and in both directions,
    // for 10 s; then nothing more. With the hold on, whatever happened must be
    // over by itself, and the sound whole again at about the delay before.
    struct Trouble {
        const char* name{};
        double jitterMs{}, loss{}, aside{}, asideMs{};
        double burstEvery{}, burstMs{};    // nothing arrives
        double pauseEvery{}, pauseMs{};    // it arrives late, together
        double txEvery{}, txMs{};          // each sender's worker
        double rxEvery{}, rxMs{};          // each listener's worker
        double devEvery{}, devMs{};        // each device
        double ppm{}, hostPpm{};           // participant 1's device and engine clock
    };
    // Long enough that the next datagram does come first.
    const auto asideMs = [](const Trouble& f, unsigned block) { return f.aside > 0 ? std::max(f.asideMs, 1.5 * block / 48) : 0; };
    struct TroubleSide {
        U ends{}, lasting{}, times{}, out{}, longest{}, falseGaps{}, missing{}, played{}, silent{}, concealed{}, zeroed{}, all{}, extra{}, lost{}, over{};
        long lag0{}, lag1{};
        bool clean{}, counted{};
        U dropped{}, late{}, overtaken{}, waited{}, reordered{};  // what the line did, and AOO's own count of the order
    };
    struct TroubleRun { std::unique_ptr<Sim> s; std::vector<TroubleSide> side; std::size_t hash{}; };
    // `all`: every option on (reserve, concealment, headroom); else the defaults and the hold.
    const auto troubleRun = [asideMs](unsigned block, unsigned n, const Trouble& f, U seed, bool all, bool oneLine = false,
                                      const std::function<void(Sim&, bool made)>& tune = {}) {
        TroubleRun r;
        r.s = build(n);
        auto& s = *r.s;
        s.block = block; s.lead = block == 256 ? 2 : block == 128 ? 3 : 4; s.aooMs = block == 256 ? 10 : 5;
        s.seconds = 25;
        s.wakeTimes = true;
        s.adapt = all;
        s.perPeer = all;
        if (all) s.occ = 5;
        s.sizes.assign(n, {block});
        std::vector<std::vector<ManualDevice::Stall>> stalls(n);
        for (std::size_t i = 0; i < n; ++i) {
            auto& q = s.p[i];
            q.rec.supplyHoldMs = 500;
            q.rec.conceal = all;
            q.paths = std::make_unique<Paths>();
            q.paths->at.resize(n - 1);
            Path own;  // draws the windows of the workers and the device
            own.seed = seed * 100 + 90 + i;
            const bool struck = !oneLine || i == 1;  // oneLine: only participant 1's own trouble and its line to 0
            if (struck) {
                q.txStalls = own.windows(f.txEvery, f.txMs);
                if (!oneLine) q.rxStalls = own.windows(f.rxEvery, f.rxMs);
                for (const auto& w : own.windows(f.devEvery, f.devMs)) stalls[i].push_back({w.first, (w.second - w.first) * 1000});
            }
            for (std::size_t k = 0; k + 1 < n; ++k) {
                auto& l = q.paths->at[k];
                l.seed = seed * 100 + i * 10 + k;
                if (oneLine && (i != 0 || k != 0)) continue;
                l.jitterMs = f.jitterMs; l.loss = f.loss; l.aside = f.aside; l.asideMs = asideMs(f, block);
                l.lost = l.windows(f.burstEvery, f.burstMs);
                l.paused = l.windows(f.pauseEvery, f.pauseMs);
            }
        }
        s.p[1].hostPpm = f.hostPpm;
        if (tune) tune(s, false);
        make(s, n - 1);
        if (tune) tune(s, true);
        s.p[1].dev->ppm = f.ppm;
        for (std::size_t i = 0; i < n; ++i) s.p[i].dev->stalls = stalls[i];
        mesh(s, n);
        struct At { U frames, played, silent, concealed, zeroed, lost; };
        std::vector<At> base;
        s.event = [&](double t, Sim& m) {
            if (!base.empty() || t < 10.5) return;
            for (auto& q : m.p)
                for (unsigned k = 0; k + 1 < n; ++k) {
                    const auto& p = q.eng->peerStats(k);
                    base.push_back({q.dev->left.size() - q.dev->skippedFrames, p.framesPlayed, p.framesSilent, p.framesConcealed, p.framesZeroed, p.aooLost});
                }
        };
        std::vector<std::size_t> ids(n);
        for (std::size_t i = 0; i < n; ++i) ids[i] = i;
        run(s, ids);
        r.hash = hashOut(s);
        for (std::size_t i = 0; i < n; ++i) {
            auto& q = s.p[i];
            auto& e = *q.eng;
            const U ends = e.session().outputEndCount(OutputEnd::noReadySources);
            const bool open = e.session().lastOutputEnd() == OutputEnd::none;
            std::vector<TroubleSide> v(n - 1);
            for (unsigned k = 0; k + 1 < n; ++k) {
                const auto& p = e.peerStats(k);
                const auto& b = base[i * (n - 1) + k];
                auto& x = v[k];
                x.ends = ends + !open;  // whatever ended it
                const auto& l = q.paths->at[k];
                x.dropped = l.dropped; x.late = l.late; x.overtaken = l.overtaken; x.waited = l.waited; x.reordered = p.aooReordered + p.aooResent;
                x.falseGaps = p.falseGaps; x.extra = p.extraNow; x.lost = p.aooLost - b.lost;
                x.played = p.framesPlayed - b.played; x.silent = p.framesSilent - b.silent; x.concealed = p.framesConcealed - b.concealed; x.zeroed = p.framesZeroed - b.zeroed;
                x.all = q.dev->left.size() - q.dev->skippedFrames - b.frames;  // of a skip (stallMode 2) the engine was never asked
                x.over = q.dev->overCeiling + q.dev->nonFinite;
            }
            e.close();
            q.own.tick();
            for (const auto& o : q.own.outages)
                if (o.heard && o.from >= sec(10.5)) {
                    auto& x = v[o.slot];
                    ++x.times; x.out += o.frames; x.longest = std::max(x.longest, o.frames); x.lasting += o.lasting();
                }
            // Zeros are counted by whole blocks, once half of one is due
            // (slotBlock): each interruption, and the end, may leave up to half
            // a block on either side. A lost block is filled or silent for a
            // frame more at both ends (addHole), with BL-016 15 more at its end.
            for (auto& x : v) {
                const long long off = (long long)(x.played + x.silent + x.concealed) - (long long)x.all;
                const long long grain = (long long)((x.times + 1) * block / 2);
                x.counted = off >= -grain && off <= grain + (q.sinc ? 17 : 2 + (long long)felt()) * (long long)x.lost + 2;
            }
            const auto who = others(n, i);
            const auto was = analyse(s, i, who, sec(9), sec(10.9)), now = analyse(s, i, who, sec(22.5), sec(24.5));
            for (std::size_t k = 0; k < who.size(); ++k) { v[k].lag0 = was.src[k].lag; v[k].lag1 = now.src[k].lag; v[k].clean = clean(now.src[k]); }
            r.side.insert(r.side.end(), v.begin(), v.end());
        }
        return r;
    };
    const auto troubleLine = [](const std::string& n, const TroubleSide& x) {
        std::printf("INFO %sout %llu times, %.1f ms in all, longest %.1f, lasting %llu, ends %llu, false %llu; lost %llu; ms: played %.0f silent %.1f concealed %.1f zeroed %.1f of %.0f%s; delay %.1f -> %.1f ms (reserve %llu)%s\n", n.c_str(),
                    (unsigned long long)x.times, double(x.out) / 48, double(x.longest) / 48, (unsigned long long)x.lasting, (unsigned long long)x.ends, (unsigned long long)x.falseGaps, (unsigned long long)x.lost,
                    double(x.played) / 48, double(x.silent) / 48, double(x.concealed) / 48, double(x.zeroed) / 48, double(x.all) / 48, x.counted ? "" : (" NOT COUNTED by " + std::to_string((long long)(x.played + x.silent + x.concealed) - (long long)x.all)).c_str(), double(x.lag0) / 48, double(x.lag1) / 48, (unsigned long long)x.extra, x.clean ? "" : " NOT CLEAN");
    };
    static constexpr Trouble mixes[]{
        {"wireless", 6, 0.02, 0.03, 4, 0, 0, 1.5, 25, 0, 0, 0, 0, 0, 0, 60, 0},
        {"lossy", 2, 0.01, 0.05, 6, 0.8, 30, 0, 0, 0, 0, 0, 0, 0, 0, -60, -40},
        {"busy", 1, 0, 0, 0, 0, 0, 0, 0, 0.7, 15, 0.7, 15, 1.5, 15, 80, -50},
        {"everything", 5, 0.02, 0.03, 5, 2, 40, 2, 30, 1.5, 15, 1.5, 15, 3, 20, 100, -60}};
    // What AOO writes to stderr, it writes from the workers: a console that
    // does not take it would stop them (docs/MIXED_BL024.md). Nothing may come.
    struct Quiet final : std::streambuf {
        std::size_t n{};
        std::streambuf* was;
        Quiet() : was(std::cerr.rdbuf(this)) {}
        ~Quiet() override { std::cerr.rdbuf(was); }
        int_type overflow(int_type c) override { ++n; return traits_type::not_eof(c); }
    };
    const auto troubleJudge = [asideMs](const std::string& n, const Trouble& f, unsigned block, const TroubleSide& x) {
        expect(x.ends == 0 && x.lasting == 0 && x.clean && x.over == 0, n + "never locked, heard whole afterwards, within the ceiling");
        expect(x.falseGaps == 0 && x.counted, n + "no interruption with data at hand; original, filled and silent frames add up");
        const double most = std::max({f.pauseMs, f.txMs, f.rxMs, f.devMs}) + f.jitterMs + asideMs(f, block) + 2 * block / 48.0;
        expect(double(x.lag1 - x.lag0) / 48 <= most, n + "later by no more than what was late, and two blocks");
    };
    for (std::size_t k = 0; k < std::size(mixes); ++k)
        for (const unsigned block : {256u, 128u, 64u})
            tests[std::string("mixed-") + mixes[k].name + "-" + std::to_string(block)] = [troubleRun, troubleLine, troubleJudge, k, block] {
                const Quiet quiet;
                U out[2]{}, times[2]{}, dropped = 0, late = 0, overtaken = 0, waited = 0, reordered = 0;
                for (U seed = 1; seed <= 4; ++seed)
                    for (const bool all : {false, true}) {
                        const auto r = troubleRun(block, 2, mixes[k], seed, all);
                        for (std::size_t i = 0; i < r.side.size(); ++i) {
                            const std::string n = std::string("mixed-") + mixes[k].name + " " + std::to_string(block) + ", " + std::to_string(seed) + (all ? ", all options, p" : ", defaults and hold, p") + std::to_string(i) + ": ";
                            troubleLine(n, r.side[i]);
                            troubleJudge(n, mixes[k], block, r.side[i]);
                            out[all] += r.side[i].out;
                            times[all] += r.side[i].times;
                            const auto& x = r.side[i];
                            dropped += x.dropped; late += x.late; overtaken += x.overtaken; waited += x.waited; reordered += x.reordered;
                        }
                    }
                const std::string n = std::string("mixed-") + mixes[k].name + " " + std::to_string(block) + ": ";
                std::printf("INFO %sout %.1f ms (%llu times) with the defaults and hold, %.1f ms (%llu) with all options\n", n.c_str(), double(out[0]) / 48, (unsigned long long)times[0], double(out[1]) / 48, (unsigned long long)times[1]);
                expect(times[0] >= 5, n + "the faults do interrupt the sound");
                const auto& f = mixes[k];
                std::printf("INFO %sdatagrams dropped %llu, late %llu, held by a pause %llu, overtaking %llu; behind later ones for AOO %llu\n", n.c_str(), (unsigned long long)dropped, (unsigned long long)late,
                            (unsigned long long)waited, (unsigned long long)overtaken, (unsigned long long)reordered);
                expect((dropped >= 100) == (f.loss > 0) && late >= 100 && (waited >= 50) == (f.pauseEvery > 0) && (overtaken >= 100 && reordered >= 100) == (f.aside > 0), n + "every fault it is made of did happen");
                // Lost bursts are longer than any reserve: there it only must not be worse (10 %).
                expect(k == 1 ? out[1] * 10 <= out[0] * 11 : k == 3 ? out[1] < out[0] : out[1] * 2 < out[0], n + (k == 1 ? "all options: not longer without sound" : k == 3 ? "all options: less without sound" : "all options: less than half the time without sound"));
                expect(quiet.n == 0, n + "nothing written to stderr by the workers");
            };
    // With the defaults every tick waits for the late one, and occupancy mode 3
    // takes the other's queue for too full: 15 frames less at 256 (known; not
    // with mode 4 or 5, nor with slackPerPeer).
    // Three participants, all of it at one of them and on its line to 0: 0 hears the third whole.
    for (const unsigned block : {256u, 128u, 64u})
        tests["mixed-other-" + std::to_string(block)] = [troubleRun, troubleLine, troubleJudge, block] {
            for (const bool all : {false, true}) {
                const auto r = troubleRun(block, 3, mixes[3], 5, all, true);
                const auto calm = troubleRun(block, 3, {}, 5, all);
                const std::string n = "mixed-other " + std::to_string(block) + (all ? ", all options: " : ", defaults and hold: ");
                troubleLine(n + "the one: ", r.side[0]);
                troubleLine(n + "the other: ", r.side[1]);
                troubleLine(n + "the other without trouble: ", calm.side[1]);
                troubleJudge(n + "the one: ", mixes[3], block, r.side[0]);
                expect(r.side[0].times >= 2, n + "the one is interrupted");
                const auto& x = r.side[1];
                expect(x.times == 0 && x.played == x.all && x.lost == 0 && x.clean && std::labs(x.lag1 - calm.side[1].lag1) <= (all ? 2 : 16), n + "the other is heard whole, at the delay it has without any trouble");
            }
        };
    // Research, not in CTest: B block, N seeds; how far the other's delay moves with the defaults.
    tests["mixed-other-sweep"] = [troubleRun] {
        const unsigned block = unsigned(std::atoi(std::getenv("B")));
        const auto calm = troubleRun(block, 3, {}, 1, false);
        std::printf("INFO mixed-other-sweep %u:", block);
        for (U seed = 1; seed <= U(std::atoi(std::getenv("N"))); ++seed) {
            const auto r = troubleRun(block, 3, mixes[3], seed, false, true);
            std::printf(" %ld (out %llu)", r.side[1].lag1 - calm.side[1].lag1, (unsigned long long)r.side[1].times);
        }
        std::printf("\n");
    };
    tests["mixed-repeat"] = [troubleRun] {  // the same again: a failure can be looked into
        const auto a = troubleRun(128, 2, mixes[3], 1, true), b = troubleRun(128, 2, mixes[3], 1, true), c = troubleRun(128, 2, mixes[3], 2, true);
        expect(a.hash == b.hash && a.hash != c.hash, "mixed-repeat: the same samples for the same seed, others for another");
    };
    // BL-023 (docs/OPTIONS_BL023.md): the set proposed for the product, everything
    // in it at once and in both directions, against today's defaults, which lock
    // (one other participant: contract S7). The device of each stands still, too.
    static constexpr Trouble strikes[]{
        {},
        {"wireless", 6, 0.02, 0.03, 4, 0, 0, 1.5, 25, 0, 0, 0, 0, 4, 60, 60, 0},
        {"everything", 5, 0.02, 0.03, 5, 2, 40, 2, 30, 1.5, 15, 1.5, 15, 3, 60, 100, -60}};
    enum Part23 : unsigned { holds = 1, conceals = 2, adapts = 4, skips = 8, sincs = 16, stereos = 32, whole = 63, limits = 64, repeats = 128, full = 255, louds = 256 };
    const auto candidateRun = [troubleRun](unsigned block, const Trouble& f, U seed, unsigned parts, unsigned n = 2, bool oneLine = false, double seconds = 25) {
        return troubleRun(block, n, f, seed, false, oneLine, [parts, seconds](Sim& s, bool made) {
            s.seconds = seconds;
            s.adapt = parts & adapts;
            if (parts & skips) s.stallMs = 5000;
            for (auto& q : s.p) {
                if (made) {  // both sides the same sound, which the analysis takes together
                    q.dev->stallMode = 2;
                    q.dev->genRight = [d = q.dev.get()](U at) { return trace::ident(d->seed, at, d->amp); };
                    continue;
                }
                q.rec.supplyHoldMs = parts & holds ? 500 : 0;
                q.rec.conceal = parts & conceals;
                q.rec.skipStall = parts & skips;
                q.sinc = parts & sincs;
                q.channels = parts & stereos ? 2 : 1;
                q.inputs = int(q.channels);
                q.limiter = parts & limits;
                if (parts & repeats) q.repeat = Part::autoRepeat;
                if (parts & louds) q.amp = 0.25f;  // five of them are above the ceiling
            }
        });
    };
    for (const unsigned block : {256u, 128u, 64u})
        tests["candidate-" + std::to_string(block)] = [candidateRun, troubleLine, troubleJudge, block] {
            U ends[2]{}, skipped = 0, faults = 0;
            for (std::size_t k = 1; k < std::size(strikes); ++k)
                for (U seed = 1; seed <= 3; ++seed)
                    for (const bool all : {false, true}) {
                        const auto r = candidateRun(block, strikes[k], seed, all ? unsigned(whole) : 0u);
                        for (const auto& q : r.s->p) {
                            skipped += q.eng->stats().stallSkips;
                            faults += q.eng->service() == DeviceState::faulted;
                        }
                        for (std::size_t i = 0; i < r.side.size(); ++i) {
                            const std::string n = "candidate " + std::to_string(block) + ", " + strikes[k].name + " " + std::to_string(seed) + (all ? ", the candidate, p" : ", the defaults, p") + std::to_string(i) + ": ";
                            troubleLine(n, r.side[i]);
                            ends[all] += r.side[i].ends > 0;
                            if (all) troubleJudge(n, strikes[k], block, r.side[i]);
                        }
                    }
            const std::string n = "candidate " + std::to_string(block) + ": ";
            std::printf("INFO %slocked %llu of 12 with the defaults, %llu with the candidate; %llu stalls skipped\n", n.c_str(), (unsigned long long)ends[0], (unsigned long long)ends[1], (unsigned long long)skipped);
            expect(ends[0] >= 6 && skipped >= 6 && faults == 0, n + "the faults are such that the defaults lock; stalls are skipped, not a fault of the device");
            // With nothing wrong it costs the delay of the resampler and no more.
            const auto a = candidateRun(block, strikes[0], 1, 0), b = candidateRun(block, strikes[0], 1, whole);
            for (std::size_t i = 0; i < 2; ++i) {
                const std::string m = n + "nothing wrong, p" + std::to_string(i) + ": ";
                troubleLine(m + "the defaults, ", a.side[i]);
                troubleLine(m + "the candidate, ", b.side[i]);
                expect(b.side[i].clean && b.side[i].times == 0 && b.side[i].played == b.side[i].all && b.side[i].lag1 == a.side[i].lag1 + jamroom::SincTable::delay, m + "heard whole, 7 frames later");
            }
        };
    // BL-046: a calm line, the defaults and the hold, three participants. The listener's device stands
    // still once; while that is drained the device of one sender does, too, and its sound
    // breaks off. Nothing kept would have bridged that: the delay goes back to what it was
    // and does not stay where the queue happened to be. Whose clock is faster must not matter.
    struct GapRun { double before{}, after{}, other{}; U times{}, otherTimes{}; bool clean{}, locked{}; };
    const auto goalGap = [](unsigned block, double ppm, double at, double seconds, double ownMs) {
        auto sp = build(3);
        auto& s = *sp;
        s.block = block; s.lead = block == 256 ? 2 : block == 128 ? 3 : 4; s.aooMs = block == 256 ? 10 : 5;
        s.seconds = seconds;
        s.wakeTimes = true;
        s.sizes.assign(3, {block});
        for (auto& q : s.p) q.rec.supplyHoldMs = 500;
        make(s, 2);
        for (auto& q : s.p) q.dev->stallMode = 2;  // the frame axis goes on
        s.p[0].dev->ppm = ppm;
        s.p[0].dev->stalls.push_back({30, ownMs});
        s.p[1].dev->stalls.push_back({at, 60});
        mesh(s, 3);
        run(s, {0, 1, 2});
        GapRun r;
        const std::vector<std::size_t> who{1, 2};
        const auto was = analyse(s, 0, who, sec(26), sec(28)), now = analyse(s, 0, who, sec(seconds - 3), sec(seconds - 1));
        const double apart = ppm * (seconds - 29) / 1000;  // ms by which the two frame axes moved apart: not delay
        r.before = double(was.src[0].lag) / 48;
        r.after = double(now.src[0].lag) / 48 - apart;
        r.other = double(now.src[1].lag - was.src[1].lag) / 48 - apart;
        r.clean = clean(was.src[0]) && clean(was.src[1]) && clean(now.src[0]) && clean(now.src[1]);
        s.p[0].eng->close();
        s.p[0].own.tick();
        r.locked = s.p[0].eng->session().lastOutputEnd() != OutputEnd::none || s.p[0].eng->session().outputEndCount(OutputEnd::noReadySources);
        for (const auto& o : s.p[0].own.outages) if (o.heard && o.from >= sec(29)) ++(int(o.slot) == s.slotOf[0][1] ? r.times : r.otherTimes);
        return r;
    };
    // Conditions that kept up to 15.7 ms (256), 3.4 (128) and 2.3 (64) before.
    struct GoalGap { unsigned block; double ownMs, ppm; std::vector<double> at; };
    for (const auto& c : {GoalGap{256, 40, 60, {33, 37, 40}}, GoalGap{128, 35, 60, {32}}, GoalGap{128, 35, -60, {33, 34}}, GoalGap{64, 30, 60, {33, 35}}})
        tests["goal-gap-" + std::to_string(c.block) + (c.ppm < 0 ? "-slow" : "")] = [goalGap, c] {
            const std::string h = "goal-gap " + std::to_string(c.block) + ", " + std::to_string(int(c.ppm)) + " ppm: ";
            const auto calm = goalGap(c.block, c.ppm, 1000, 130, c.ownMs);  // the sender's never does
            std::printf("INFO %sthe listener's own only: delay %.1f -> %.1f ms\n", h.c_str(), calm.before, calm.after);
            for (const double at : c.at) {
                const auto r = goalGap(c.block, c.ppm, at, 130, c.ownMs);
                const std::string n = h + "at " + std::to_string(int(at)) + ": ";
                std::printf("INFO %sdelay %.1f -> %.1f ms, the other %+.1f; interrupted %llu and %llu times\n", n.c_str(), r.before, r.after, r.other, (unsigned long long)r.times, (unsigned long long)r.otherTimes);
                expect(calm.clean && !calm.locked && r.clean && !r.locked && r.times == calm.times + 1 && r.otherTimes == calm.otherTimes, n + "one of them broke off once, both are heard whole again");
                expect(r.after <= std::min(calm.after + 1, r.before + c.block / 48.0), n + "nothing of it stays as delay");
            }
        };
    // BL-047: the listener's device stands still once; while that is drained the line holds everything
    // up for a moment that what is queued just bridges. `pauses`: when and how long (s, ms).
    struct SpareRun { double before{}; std::vector<double> delay; U times{}, frames{}, locks{}; bool clean{true}; std::size_t hash{}; };
    const auto spareRun = [](unsigned block, double ppm, double ownMs, std::vector<std::pair<double, double>> pauses, double seconds, std::vector<double> look, unsigned holdMs, bool adapt = false, double jitterMs = 0, U seed = 1, std::vector<double> ownAt = {30}, double theirMs = 0, double hostPpm = 0, double jitterTo = 1e9) {  // theirMs: the sender's device stands still at 60 s; hostPpm: the listener's clock
        auto sp = build(2);
        auto& s = *sp;
        s.block = block; s.lead = block == 256 ? 2 : block == 128 ? 3 : 4; s.aooMs = block == 256 ? 10 : 5;
        s.seconds = seconds;
        s.wakeTimes = true;
        s.adapt = adapt;
        s.sizes.assign(2, {block});
        const double until = std::exchange(Path::until, seconds);  // before the paths are made: the jitter goes on to the end
        for (auto& q : s.p) {
            q.rec.supplyHoldMs = holdMs;
            q.paths = std::make_unique<Paths>();
            q.paths->at.resize(1);
        }
        auto& l = s.p[0].paths->at[0];
        l.seed = seed;
        l.jitterMs = jitterMs;
        l.to = std::min(l.to, jitterTo);
        for (const auto& w : pauses) l.paused.push_back({w.first, w.first + w.second / 1000});
        s.p[0].hostPpm = hostPpm;
        make(s, 1);
        for (auto& q : s.p) q.dev->stallMode = 2;  // the frame axis goes on
        s.p[0].dev->ppm = ppm;
        if (ownMs > 0) for (const double t : ownAt) s.p[0].dev->stalls.push_back({t, ownMs});
        if (theirMs > 0) s.p[1].dev->stalls.push_back({60, theirMs});
        mesh(s, 2);
        s.event = [](double t, Sim& m) {  // a lock is counted, and opened again half a second later
            static thread_local double shut;
            auto& q = m.p[0];
            if (t < 11) { shut = 0; return; }
            if (q.eng->session().lastOutputEnd() == OutputEnd::none) shut = 0;
            else if (shut == 0) shut = t;
            else if (t > shut + 0.5) { q.own.recover(); shut = 0; }
        };
        run(s, {0, 1});
        Path::until = until;
        SpareRun r;
        r.hash = hashOut(s);
        const auto lag = [&](double t) {
            const auto a = analyse(s, 0, {1}, sec(t - 2), sec(t));
            r.clean = r.clean && clean(a.src[0]);
            return double(a.src[0].lag) / 48 - ppm * (t - 29) / 1000;  // the frame axes move apart: not delay
        };
        r.before = lag(29);
        for (const double t : look) r.delay.push_back(lag(t));
        s.p[0].eng->close();
        s.p[0].own.tick();
        r.locks = s.p[0].eng->session().outputEndCount(OutputEnd::noReadySources);
        for (const auto& o : s.p[0].own.outages) if (o.heard && o.from >= sec(29)) { ++r.times; r.frames += o.frames; }
        return r;
    };
    // Lent, not given: 160 s in which the goal before would have done as well, and the delay is what it was.
    tests["goal-lent"] = [spareRun] {
        for (const double jitter : {0.0, 10.0}) {
            const std::string n = "goal-lent, " + std::to_string(int(jitter)) + " ms of jitter until 21 s: ";
            const auto r = spareRun(256, 60, 40, {{33, 40}}, 420, {60, 180, 419}, 500, true, jitter, 1, {30}, 0, 0, 21);
            std::printf("INFO %s%.1f -> %.1f, %.1f, %.1f ms; interrupted %llu times\n", n.c_str(), r.before, r.delay[0], r.delay[1], r.delay[2], (unsigned long long)r.times);
            expect(r.clean && !r.locks && !r.times && r.delay[1] > r.before + 15, n + "the moment is bridged, and what bridged it is kept at first");
            expect(r.delay[2] <= r.before + 256 / 48.0, n + "unused, it does not stay as delay");
        }
        // Jitter to the end uses some of it now and then: given back later, if at all (docs/BAND_BL046.md 6).
        const auto rough = spareRun(256, 60, 40, {{33, 40}}, 700, {180, 699}, 500, true, 10);
        std::printf("INFO goal-lent, 10 ms of jitter to the end: %.1f -> %.1f, %.1f ms; interrupted %llu times\n", rough.before, rough.delay[0], rough.delay[1], (unsigned long long)rough.times);
        expect(rough.clean && !rough.locks && !rough.times && rough.delay[1] < rough.delay[0] - 10, "goal-lent, jitter to the end: given back, nothing interrupted");
        const auto held = spareRun(256, 60, 40, {{33, 40}}, 420, {419}, 500);
        std::printf("INFO goal-lent, without the reserve: %.1f -> %.1f ms\n", held.before, held.delay[0]);
        expect(held.delay[0] > held.before + 15, "goal-lent: without `adapt`, which would make up for it, it stays (known, D-098)");
    };
    tests["goal-lent-used"] = [spareRun] {  // every 100 s a pause that the goal before would not have bridged
        const auto r = spareRun(256, 60, 40, {{33, 40}, {133, 30}, {233, 30}, {333, 30}, {433, 30}}, 520, {180, 519}, 500, true);
        std::printf("INFO goal-lent-used: %.1f -> %.1f, %.1f ms; interrupted %llu times\n", r.before, r.delay[0], r.delay[1], (unsigned long long)r.times);
        expect(r.clean && !r.locks && !r.times && r.delay[1] > r.delay[0] - 1, "goal-lent-used: what is used stays, and nothing is interrupted");
    };
    tests["goal-lent-again"] = [spareRun] {  // needed once more just after it was given back: twice as long
        const auto r = spareRun(256, 60, 40, {{33, 40}, {233, 30}}, 760, {232, 460, 540, 759}, 500, true);
        std::printf("INFO goal-lent-again: %.1f -> %.1f; again %.1f, %.1f, %.1f ms; interrupted %llu times\n", r.before, r.delay[0], r.delay[1], r.delay[2], r.delay[3], (unsigned long long)r.times);
        expect(r.clean && !r.locks && !r.times && r.delay[0] < 48, "goal-lent-again: being given back, nothing interrupted");
        expect(r.delay[1] > r.before + 10 && r.delay[2] > r.delay[1] - 1 && r.delay[3] <= r.before + 256 / 48.0, "goal-lent-again: kept for 320 s the second time, then given back");
    };
    tests["goal-lent-backlog"] = [spareRun] {  // the same use while much more is queued, and drained: it counts
        std::vector<std::pair<double, double>> pauses{{33, 60}};
        for (double t = 78; t < 637; t += 45) pauses.push_back({t, 28});
        const auto r = spareRun(256, 60, 60, pauses, 640, {639}, 500, true, 0, 1, {30, 50});
        std::printf("INFO goal-lent-backlog: %.1f -> %.1f ms; interrupted %llu times\n", r.before, r.delay[0], (unsigned long long)r.times);
        expect(r.clean && !r.locks && !r.times, "goal-lent-backlog: what every pause needs is not given back");
    };
    // BL-054: what is queued bridges a stall of the sender's device as well, and is less by that for
    // good. The goal lent before was then never out of use, and the delay grew back up to it.
    tests["goal-lent-stood"] = [spareRun] {
        for (const double jitter : {0.0, 5.0}) {
            const auto r = spareRun(256, 40, 40, {{33, 40}}, 600, {59, 80, 300, 360, 420, 480, 540, 599}, 500, true, jitter, 1, {30}, 30, -20);
            const std::string n = "goal-lent-stood, " + std::to_string(int(jitter)) + " ms of jitter: ";
            std::printf("INFO %s%.1f -> %.1f, %.1f; later", n.c_str(), r.before, r.delay[0], r.delay[1]);
            for (std::size_t i = 2; i < r.delay.size(); ++i) std::printf(" %.1f", r.delay[i]);
            std::printf(" ms; interrupted %llu times\n", (unsigned long long)r.times);
            expect(r.clean && !r.locks && !r.times && r.delay[0] > r.before + 15 && r.delay[1] < r.before + 8, n + "the goal is lent, and the stall is bridged by what is queued");
            // Jitter puts the goal back later, and the band half a block higher.
            expect(*std::max_element(r.delay.begin() + 2, r.delay.end()) <= r.before + (jitter > 0 ? 2 : 1.5) * 256 / 48, n + "the delay does not grow back up to the goal lent");
            expect(r.delay.back() < r.delay[r.delay.size() - 2] || *std::min_element(r.delay.begin() + 4, r.delay.end()) < r.delay[3] - 3, n + "it is drained again");
        }
    };
    // Research, not in CTest: B block, HOLD ms, PPM, OWN ms, AT s, MS, then every EVERY s one of AGAIN ms; J jitter (ms); OWN2 s: its own device once more; THEIRS ms, HOST ppm: see spareRun.
    tests["spare-look"] = [spareRun] {
        const auto env = [](const char* k, double v) { const char* e = std::getenv(k); return e ? std::atof(e) : v; };
        const double at = env("AT", 33), end = env("SEC", 130), every = env("EVERY", 0), from = env("FROM", at + every), to = env("TO", end);
        std::vector<std::pair<double, double>> w{{at, env("MS", 40)}};
        if (every > 0) for (double t = from; t < to - 3; t += every) w.push_back({t, env("AGAIN", 20)});
        std::vector<double> look;
        for (double t = 60; t < end; t += env("STEP", 60)) look.push_back(t);
        look.push_back(end - 1);
        const auto r = spareRun(unsigned(env("B", 256)), env("PPM", 60), env("OWN", 40), w, end, look, unsigned(env("HOLD", 500)), env("ADAPT", 0) != 0, env("J", 0), U(env("SEED", 1)), {30, env("OWN2", 1e6)}, env("THEIRS", 0), env("HOST", 0));
        std::printf("INFO spare-look B %g ppm %g hold %g own %g at %g ms %g every %g again %g adapt %g jitter %g seed %g: %.1f ->", env("B", 256), env("PPM", 60), env("HOLD", 500), env("OWN", 40), at, env("MS", 40), every, env("AGAIN", 20), env("ADAPT", 0), env("J", 0), env("SEED", 1), r.before);
        for (const double d : r.delay) std::printf(" %.1f", d);
        std::printf(" ms; out %llu times, %.1f ms, locks %llu%s hash %zx\n", (unsigned long long)r.times, double(r.frames) / 48, (unsigned long long)r.locks, r.clean ? "" : ", some of it not whole", r.hash);
    };
    // BL-046: four participants, the product candidate, everything at once on every line and at
    // every one; then all of it on one line only, and the others do not hear any of it.
    for (const unsigned block : {256u, 128u, 64u})
        tests["band-" + std::to_string(block)] = [candidateRun, troubleLine, troubleJudge, block] {
            for (std::size_t k = 1; k < std::size(strikes); ++k) {
                const auto r = candidateRun(block, strikes[k], 1, whole, 4);
                U times = 0;
                for (std::size_t i = 0; i < r.side.size(); ++i) {
                    const std::string n = "band " + std::to_string(block) + ", " + strikes[k].name + ", p" + std::to_string(i / 3) + " hears the " + std::to_string(i % 3 + 1) + ". of three: ";
                    troubleLine(n, r.side[i]);
                    troubleJudge(n, strikes[k], block, r.side[i]);
                    times += r.side[i].times;
                }
                expect(times >= 12, "band " + std::to_string(block) + ", " + strikes[k].name + ": the faults do interrupt the sound");
            }
            const auto r = candidateRun(block, strikes[2], 1, whole, 4, true), calm = candidateRun(block, strikes[0], 1, whole, 4);
            const std::string n = "band " + std::to_string(block) + ", one line: ";
            for (std::size_t i = 0; i < 3; ++i) troubleLine(n + "p0 hears the " + std::to_string(i + 1) + ". of three: ", r.side[i]);
            troubleJudge(n, strikes[2], block, r.side[0]);
            expect(r.side[0].times >= 2, n + "the one is interrupted");
            for (std::size_t i = 1; i < 3; ++i) {
                const auto& x = r.side[i];
                expect(x.times == 0 && x.played == x.all && x.lost == 0 && x.clean && std::labs(x.lag1 - calm.side[i].lag1) <= 2, n + "the others are heard whole, at the delay they have without any trouble");
            }
        };
    // Research, not in CTest: N participants, parts P, seeds S.
    tests["band-look"] = [candidateRun, troubleLine] {
        const auto env = [](const char* k, unsigned v) { const char* e = std::getenv(k); return e ? unsigned(std::atoi(e)) : v; };
        const unsigned block = env("B", 128), n = env("N", 4), parts = env("P", whole), k = env("K", 1), one = env("ONE", 0), seconds = env("SEC", 25);
        Path::until = env("UNTIL", 21);
        const Trouble f = k < std::size(strikes) ? strikes[k] : mixes[k - std::size(strikes)];  // 3 to 6: wireless, lossy, busy, everything
        U ends = 0, times = 0, out = 0, bad = 0, falseGaps = 0, lost = 0; double grew = 0, most = -1e9; std::size_t sides = 0;
        for (U seed = env("S0", 1); seed <= env("S1", 3); ++seed) {
            const auto r = candidateRun(block, f, seed, parts, n, one, seconds);
            for (std::size_t i = 0; i < r.side.size(); ++i) {
                const auto& x = r.side[i];
                if (env("V", 0)) troubleLine("band-look seed " + std::to_string(seed) + " p" + std::to_string(i / (n - 1)) + " slot " + std::to_string(i % (n - 1)) + ": ", x);
                ends += x.ends > 0; times += x.times; out += x.out; lost += x.lost; falseGaps += x.falseGaps; bad += !x.clean || !x.counted || x.lasting || x.over;
                if (seconds > 25 && !x.ends) {
                    std::printf("INFO band-look seed %llu p%zu slot %zu: delay %.1f before;", (unsigned long long)seed, i / (n - 1), i % (n - 1), double(x.lag0) / 48);
                    const auto who = others(n, i / (n - 1));
                    for (double t = 24.5; t < seconds; t += (seconds - 25) / 6) {
                        const auto a = analyse(*r.s, i / (n - 1), who, sec(t - 2), sec(t));
                        // Frames of one device against those of another: their clocks' difference is not delay.
                        const double apart = (r.s->p[i / (n - 1)].dev->ppm - r.s->p[who[i % (n - 1)]].dev->ppm) * (t - 11) / 1000;
                        std::printf(" %.0f s: %.1f%s", t, double(a.src[i % (n - 1)].lag) / 48 - apart, clean(a.src[i % (n - 1)]) ? "" : "!");
                    }
                    std::printf("; stalls of its own device %.0f ms\n", [&] { double ms = 0; for (const auto& w : r.s->p[i / (n - 1)].dev->stalls) ms += w.ms; return ms; }());
                }
                const double g = double(x.lag1 - x.lag0) / 48; grew += g; most = std::max(most, g); ++sides;
            }
        }
        std::printf("INFO band-look %u, n %u, parts %u, %s%s: sides %zu locked %llu, times %llu, out %.0f ms, per side %.1f, false %llu, bad %llu, delay +%.1f mean %.1f most, lost %llu\n", block, n, parts, f.name ? f.name : "calm", one ? " one line" : "", sides,
                    (unsigned long long)ends, (unsigned long long)times, double(out) / 48, double(out) / 48 / double(sides), (unsigned long long)falseGaps, (unsigned long long)bad, grew / double(sides), most, (unsigned long long)lost);
    };
    // BL-054 (docs/SIX_PLAYERS.md): six, the official most. The product candidate, everything at
    // once on all 30 ways. Then only participant 1 is in trouble (its device, its sending worker,
    // its line to 0): it keeps its output, and the other five hear each other as if nothing were.
    for (const unsigned block : {256u, 128u, 64u})
        tests["six-" + std::to_string(block)] = [candidateRun, troubleLine, troubleJudge, block] {
            const std::string b = "six " + std::to_string(block) + ", ";
            const auto way = [](std::size_t i) { const auto l = i / 5; return "p" + std::to_string(l) + " hears p" + std::to_string(others(6, l)[i % 5]) + ": "; };
            for (std::size_t k = 1; k < std::size(strikes); ++k) {
                const auto r = candidateRun(block, strikes[k], 1, whole, 6);
                U times = 0;
                for (std::size_t i = 0; i < r.side.size(); ++i) {
                    const std::string n = b + strikes[k].name + ", " + way(i);
                    troubleLine(n, r.side[i]);
                    troubleJudge(n, strikes[k], block, r.side[i]);
                    times += r.side[i].times;
                }
                expect(times >= 30, b + strikes[k].name + ": the faults do interrupt the sound");
            }
            const auto r = candidateRun(block, strikes[2], 1, whole, 6, true), calm = candidateRun(block, strikes[0], 1, whole, 6);
            U apart = 0, struck = 0;
            for (std::size_t i = 0; i < r.side.size(); ++i) {
                const auto &x = r.side[i], &y = calm.side[i];
                const std::string n = b + "one in trouble, " + way(i);
                expect(y.times == 0 && y.played == y.all && y.lost == 0 && y.clean && y.ends == 0, n + "whole when nobody is");
                if (i / 5 == 1 || others(6, i / 5)[i % 5] == 1) {
                    troubleLine(n, x);
                    troubleJudge(n, strikes[2], block, x);
                    struck += x.times;
                    continue;
                }
                ++apart;
                expect(x.times == 0 && x.played == x.all && x.lost == 0 && x.clean && x.ends == 0 && x.lag1 == y.lag1, n + "heard whole, at the delay without any trouble");
            }
            expect(apart == 20 && struck >= 10, b + "one in trouble: its own ten ways are interrupted, twenty are not");
        };
    // BL-023: the limiter and the copies on demand on top of that candidate, six participants.
    // Nothing wrong: not one sample differs. Everything at once: nobody locks. Most of that is not
    // for copies to mend (workers and devices that stand still, 40 ms without a line): not worse.
    // Too loud a sum on top of it: within the ceiling, turned down, and not one frame more or
    // less from anyone (what is lost and filled does not depend on how loud it is).
    for (const unsigned block : {256u, 128u})
        tests["six-full-" + std::to_string(block)] = [candidateRun, troubleLine, troubleJudge, block] {
            const std::string b = "six-full " + std::to_string(block) + ", ";
            const auto copies = [](const TroubleRun& r) { U n = 0; for (const auto& q : r.s->p) n += q.eng->stats().txRepeats; return n; };
            const auto total = [](const TroubleRun& r) { std::array<U, 3> v{}; for (const auto& x : r.side) { v[0] += x.lost; v[1] += x.times; v[2] += x.out; } return v; };
            {
                const auto was = candidateRun(block, strikes[0], 1, whole, 6), is = candidateRun(block, strikes[0], 1, full, 6);
                expect(was.hash == is.hash && copies(is) == 0, b + "nothing wrong: the same samples, and no copy");
            }
            const auto was = candidateRun(block, strikes[2], 1, whole, 6), is = candidateRun(block, strikes[2], 1, full, 6);
            for (std::size_t i = 0; i < is.side.size(); ++i) {
                const std::string n = b + "everything, p" + std::to_string(i / 5) + " hears p" + std::to_string(others(6, i / 5)[i % 5]) + ": ";
                troubleLine(n, is.side[i]);
                troubleJudge(n, strikes[2], block, is.side[i]);
            }
            const auto x = total(was), y = total(is);
            std::printf("INFO %severything: lost %llu, with both %llu; interrupted %llu, %llu; out %.0f ms, %.0f; sent again %llu\n", b.c_str(), (unsigned long long)x[0], (unsigned long long)y[0], (unsigned long long)x[1], (unsigned long long)y[1],
                        double(x[2]) / 48, double(y[2]) / 48, (unsigned long long)copies(is));
            expect(copies(is) > 1000 && y[0] * 4 <= x[0] * 5 && y[1] * 10 <= x[1] * 11, b + "everything: copies are sent, and it is not worse for them");
            const auto loud = candidateRun(block, strikes[2], 1, full | louds, 6);
            bool same = true, whole6 = true, turned = true;
            for (std::size_t i = 0; i < loud.side.size(); ++i) {
                const auto &u = loud.side[i], &v = is.side[i];
                same = same && u.played == v.played && u.silent == v.silent && u.concealed == v.concealed && u.zeroed == v.zeroed && u.lost == v.lost && u.times == v.times && u.out == v.out;
                whole6 = whole6 && u.ends == 0 && u.lasting == 0 && u.falseGaps == 0 && u.counted && u.over == 0;
            }
            for (const auto& q : loud.s->p) turned = turned && q.eng->session().reducedFrames() > 0;
            for (const auto& q : is.s->p) turned = turned && q.eng->session().reducedFrames() == 0;
            expect(turned && whole6, b + "too loud as well: turned down within the ceiling, nobody locks");
            expect(same, b + "too loud as well: the same frames are heard, filled and silent as when it is not");
        };
    // Research, not in CTest: what sending to N - 1 costs the worker, in real time: B block, C channels.
    tests["send-cost"] = [] {
        const auto env = [](const char* k, unsigned v) { const char* e = std::getenv(k); return e ? unsigned(std::atoi(e)) : v; };
        const unsigned block = env("B", 128), n = env("N", 6), channels = env("C", 1);
        for (const int copies : {0, 1, 0, 1}) {
            auto s = build(n);
            s->block = block; s->lead = block == 256 ? 2 : block == 128 ? 3 : 4; s->aooMs = block == 256 ? 10 : 5;
            s->noRef = true;
            s->sizes.assign(n, {block});
            for (auto& q : s->p) { q.repeat = copies; q.channels = channels; q.inputs = int(channels); }
            std::vector<double> us;
            s->sendCost = &us;
            make(*s, n - 1);
            mesh(*s, n);
            std::vector<std::size_t> all(n);
            std::iota(all.begin(), all.end(), std::size_t(0));
            run(*s, all);
            std::sort(us.begin(), us.end());
            const auto at = [&](double q) { return us[std::size_t(q * double(us.size() - 1))]; };
            std::printf("INFO send-cost %u, to %u, channels %u, copies %d: %zu steps, %u datagrams; us: median %.1f, 99 %% %.1f, 99.9 %% %.1f, most %.1f; a block is %.0f\n", block, n - 1, channels, copies, us.size(), s->p[0].eng->txPort().sent, at(0.5), at(0.99), at(0.999), us.back(), block / 0.048);
        }
    };
    // Six devices of different buffers, rates, channels and clocks; no trouble. What each hears is
    // the sum of tones of known pitch, one per side of each sender, and nothing else.
    for (const unsigned block : {256u, 128u, 64u})
        for (const bool candidate : {false, true})
            tests["six-mixed-" + std::to_string(block) + (candidate ? "-options" : "")] = [block, candidate] {
                const std::string b = "six-mixed " + std::to_string(block) + (candidate ? ", the candidate, " : ", the defaults, ");
                static constexpr struct { double rate; unsigned size; unsigned channels; double ppm, host; } kinds[6]{
                    {48000, 0, 1, 0, 0}, {44100, 256, 1, 60, -20}, {48000, 480, 2, -60, 10}, {48000, 128, 2, 30, 40}, {44100, 441, 2, -80, 0}, {48000, 0, 1, 90, -40}};
                auto s = build(6);
                s->block = block; s->lead = block == 256 ? 2 : block == 128 ? 3 : 4; s->aooMs = block == 256 ? 10 : 5;
                s->noRef = true;
                s->wakeTimes = true;
                s->seconds = 90;
                s->adapt = candidate;
                s->sizes.resize(6);
                for (std::size_t i = 0; i < 6; ++i) {
                    auto& q = s->p[i];
                    const auto& k = kinds[i];
                    if (i == 5) s->sizes[i] = {block, block / 2, block + block / 2};  // varies
                    else s->sizes[i] = {k.size ? k.size : block};
                    q.channels = k.channels;
                    q.inputs = int(k.channels);
                    q.hostPpm = k.host;
                    if (candidate) { q.rec.supplyHoldMs = 500; q.rec.conceal = q.rec.skipStall = q.sinc = true; }
                }
                make(*s, 5);
                const auto hz = [](std::size_t i, bool right) { return 300.0 + 170 * double(i) + (right && kinds[i].channels == 2 ? 1100 : 0); };
                for (std::size_t i = 0; i < 6; ++i) {
                    auto& d = *s->p[i].dev;
                    d.rate = kinds[i].rate;
                    d.ppm = kinds[i].ppm;
                    const auto tone = [r = d.rate](double f) { return [r, f](U k) { return float(0.06 * std::sin(6.283185307179586 * std::fmod(f * double(k) / r, 1.0))); }; };
                    d.gen = tone(hz(i, false));
                    d.genRight = tone(hz(i, true));
                }
                mesh(*s, 6);
                U gaps[6][5]{}, lost[6][5]{};
                bool based = false;
                s->event = [&](double t, Sim& m) {
                    if (!based && t >= 12) { based = true; for (std::size_t i = 0; i < 6; ++i) for (unsigned k = 0; k < 5; ++k) { const auto& p = m.p[i].eng->peerStats(k); gaps[i][k] = p.gaps; lost[i][k] = p.aooLost; } }
                };
                run(*s, {0, 1, 2, 3, 4, 5});
                for (std::size_t i = 0; i < 6; ++i) {
                    const auto& e = *s->p[i].eng;
                    const double rate = kinds[i].rate;
                    const auto who = others(6, i);
                    // Each 50 ms: the best sum of the five waves of a side, and what is left beside
                    // it. Their pitch is that of the sender's clock on the listener's; their phase
                    // tells how the delay moves (from an unknown start, below a period).
                    const auto& D = *s->p[i].dev;
                    double left = 0, all = 0, worst = 0, off = 0, delay[5]{}, first[5]{}, last[5]{}, most[5]{};
                    for (const bool right : {false, true}) {
                        const auto& x = right ? s->p[i].dev->right : s->p[i].dev->left;
                        const U len = U(rate / 20);
                        for (U w = U(12 * rate); w + len < U(89 * rate); w += len) {
                            double A[10][11]{}, v[10];
                            const auto waves = [&](U j) { for (std::size_t k = 0; k < 5; ++k) { const double p = 6.283185307179586 * hz(who[k], right) * (1 + (s->p[who[k]].dev->ppm - D.ppm) * 1e-6) * (double(j) - double(len) / 2) / rate; v[2 * k] = std::sin(p); v[2 * k + 1] = std::cos(p); } };
                            for (U j = 0; j < len; ++j) { waves(j); for (int r = 0; r < 10; ++r) { for (int c = 0; c < 10; ++c) A[r][c] += v[r] * v[c]; A[r][10] += v[r] * x[w + j]; } }
                            for (int c = 0; c < 10; ++c)  // positive definite: no pivoting
                                for (int r = 0; r < 10; ++r) if (r != c) { const double f = A[r][c] / A[c][c]; for (int m = c; m < 11; ++m) A[r][m] -= f * A[c][m]; }
                            double rest = 0, sum = 0;
                            for (U j = 0; j < len; ++j) { waves(j); double y = 0; for (int r = 0; r < 10; ++r) y += A[r][10] / A[r][r] * v[r]; const double d = x[w + j] - y; rest += d * d; sum += double(x[w + j]) * x[w + j]; }
                            left += rest; all += sum; worst = std::max(worst, rest / (sum + 1e-12));
                            for (std::size_t k = 0; k < 5; ++k) {
                                const double a = A[2 * k][10] / A[2 * k][2 * k], c = A[2 * k + 1][10] / A[2 * k + 1][2 * k + 1];
                                off = std::max(off, std::fabs(std::hypot(a, c) / 0.06 - 1));
                                if (right) continue;
                                const auto& S = *s->p[who[k]].dev;
                                const double at = D.timeOf(double(w) + double(len) / 2), turn = hz(who[k], false) * (S.frameAt(at - delay[k]) - double(S.inOffset)) / S.rate - std::atan2(c, a) / 6.283185307179586;
                                delay[k] += (turn - std::round(turn)) / hz(who[k], false) * 1e6;  // us: its phase is behind by so much more
                                const double sec = double(w) / rate;
                                if (sec < 13.999) { first[k] += delay[k] / 40; continue; }
                                most[k] = std::max(most[k], delay[k] - first[k]);
                                if (sec >= 86.999) last[k] += (delay[k] - first[k]) / 40;
                            }
                        }
                    }
                    const std::string n = b + "p" + std::to_string(i) + ": ";
                    std::printf("INFO %slead %u; beside the tones %.1f dB, at worst %.1f; level off by %.2f %% at most; delay after 75 s (most in between)", n.c_str(), e.summary().lead.used, 10 * std::log10(left / all + 1e-12), 10 * std::log10(worst + 1e-12), off * 100);
                    bool whole = true, steady = true;
                    for (unsigned k = 0; k < 5; ++k) {
                        const auto& p = e.peerStats(k);
                        std::printf(" p%zu %+.2f (%+.2f)", who[k], last[k] / 1000, most[k] / 1000);
                        whole = whole && p.gaps == gaps[i][k] && p.falseGaps == 0 && p.aooLost == lost[i][k] && e.peerChannels(k) == kinds[who[k]].channels;
                        // Mode 5 drains from a block above its goal and refills from the larger of half a
                        // block and lowFrames below it, as much again until it gets going. Less than at
                        // first it may be by more: what the start left too much is drained.
                        steady = steady && most[k] / 1000 <= (block + 2 * std::max(P2Config::Occupancy{}.lowFrames, block / 2.0)) / 44.1;
                    }
                    std::printf(" ms\n");
                    expect(whole && e.session().outputOpen() && s->p[i].dev->overCeiling == 0 && s->p[i].dev->nonFinite == 0, n + "nothing lost or interrupted, the channels known, within the ceiling");
                    expect(worst < 1e-3 && off < 0.02, n + "everyone is heard on the right side at the right level, and nothing else");
                    expect(steady, n + "the delay does not grow beyond the band the occupancy rule keeps");
                }
            };
    // One leaves and comes back with a new engine, one changes the buffer of its device: the other
    // four hear each other as before, and in the end everyone hears everyone.
    for (const unsigned block : {256u, 128u, 64u})
        tests["six-leave-" + std::to_string(block)] = [block] {
            const std::string b = "six-leave " + std::to_string(block) + ": ";
            auto s = build(6, 1);  // participant 6 is participant 5 come back
            s->block = block; s->lead = block == 256 ? 2 : block == 128 ? 3 : 4; s->aooMs = block == 256 ? 10 : 5;
            s->wakeTimes = true;
            s->seconds = 30;
            s->adapt = true;
            s->stallMs = 5000;
            s->sizes.assign(7, {block});
            for (auto& q : s->p) { q.rec.supplyHoldMs = 500; q.rec.conceal = q.rec.skipStall = q.sinc = true; }
            make(*s, 5);
            mesh(*s, 6);
            s->p[6].recoverAt = -1;
            int step = 0;
            bool added[5]{};
            double back = 0;
            U gaps[4]{};
            const auto count = [](const Sim& m, std::size_t i) { U n = 0; for (unsigned k = 0; k < 5; ++k) if (others(6, i)[k] < 4) n += m.p[i].eng->peerStats(k).gaps; return n; };
            s->event = [&](double t, Sim& m) {
                if (step == 0 && t >= 11) { ++step; for (std::size_t i = 0; i < 4; ++i) gaps[i] = count(m, i); }
                if (step == 1 && t >= 12) { ++step; for (std::size_t i = 0; i < 5; ++i) expect(m.p[i].eng->removePeer(m.slotOf[i][5]), b + "removed"); m.p[5].eng->close(); m.p[5].opened = false; }
                if (step == 2 && t >= 14) {
                    bool all = true;
                    for (std::size_t i = 0; i < 5; ++i) {
                        auto& e = *m.p[i].eng;
                        if (!added[i] && e.peerState(unsigned(m.slotOf[i][5])) == PeerState::vacant) {
                            added[i] = true;
                            expect(e.addPeer(*m.p[6].eng, 6) == m.slotOf[i][5], b + "back in the same slot");
                            expect(m.p[6].eng->addPeer(e, i + 1) >= 0, b + "knows the others");
                        }
                        all = all && added[i];
                    }
                    if (all) { ++step; back = t; m.p[6].recoverAt = t + 1; }
                }
                if (step == 3 && t >= 18) { ++step; m.p[4].eng->close(); m.p[4].opened = false; m.p[4].dev->sizes = {2 * block}; }
                if (step == 4 && t >= 19) { ++step; expect(m.open(4), b + "opened again"); }
                if (step == 5 && t >= 21) { ++step; m.p[4].press(); }
            };
            run(*s, {0, 1, 2, 3, 4, 5, 6});
            std::printf("INFO %sback after %.2f s\n", b.c_str(), back - 12);
            expect(step == 6, b + "all of it happened");
            for (std::size_t i = 0; i < 4; ++i) {
                const std::string n = b + "p" + std::to_string(i) + ": ";
                expect(count(*s, i) == gaps[i] && s->p[i].eng->session().outputOpen(), n + "the other three are never interrupted, the output stays open");
                const std::vector<std::size_t> stay = [&] { std::vector<std::size_t> v; for (std::size_t j = 0; j < 4; ++j) if (j != i) v.push_back(j); return v; }();
                auto before = stay, after = stay;
                before.insert(before.end(), {4, 5}); after.insert(after.end(), {4, 6});  // they sound, too
                const auto was = analyse(*s, i, before, sec(9), sec(10.9)), now = analyse(*s, i, after, sec(24), sec(29));
                for (std::size_t k = 0; k < 3; ++k) expect(clean(was.src[k]) && clean(now.src[k]) && now.src[k].lag == was.src[k].lag, n + "at the delay they had");
            }
            for (const std::size_t i : {0u, 1u, 2u, 3u, 4u, 6u}) {
                std::vector<std::size_t> who;
                for (const std::size_t j : {0u, 1u, 2u, 3u, 4u, 6u}) if (j != i) who.push_back(j);
                const auto a = analyse(*s, i, who, sec(24), sec(29));
                std::printf("INFO %sp%zu hears", b.c_str(), i);
                bool all = true;
                for (std::size_t k = 0; k < who.size(); ++k) { all = all && clean(a.src[k]); std::printf(" p%zu at %.1f ms", who[k], double(a.src[k].lag) / 48); }
                std::printf("\n");
                expect(all && s->p[i].dev->overCeiling == 0 && s->p[i].dev->nonFinite == 0, b + "in the end p" + std::to_string(i) + " hears all five");
            }
        };
    // BL-048: the sender's device stands still at `at` for `ms`: that sound never was, nothing of it comes
    // late. `before`: a pause of the line that made the listener's reserve grow.
    struct NeverRun { std::vector<double> delay; U times{}, frames{}; bool clean{true}, locked{}; };
    const auto neverRun = [](unsigned block, double ms, double at, double before, double jitterMs, double ppm, unsigned parts, double seconds, std::vector<double> look, bool show = false, U seed = 1, double workerMs = 0, unsigned from = 0) {
        auto sp = build(2);
        auto& s = *sp;
        s.block = block; s.lead = block == 256 ? 2 : block == 128 ? 3 : 4; s.aooMs = block == 256 ? 10 : 5;
        s.seconds = seconds;
        s.wakeTimes = true;
        s.adapt = parts & adapts;
        if (parts & skips) s.stallMs = 5000;
        s.sizes.assign(2, {block});
        if (from) { s.sizes[1] = {from}; s.p[1].block = from; s.noRef = true; }  // the sender's
        const double until = std::exchange(Path::until, seconds);
        for (auto& q : s.p) {
            q.rec.supplyHoldMs = 500;
            q.rec.conceal = parts & conceals;
            q.rec.skipStall = parts & skips;
            q.paths = std::make_unique<Paths>();
            q.paths->at.resize(1);
        }
        auto& l = s.p[0].paths->at[0];
        l.seed = seed;
        l.jitterMs = jitterMs;
        if (before > 0) l.paused.push_back({12, 12 + before / 1000});
        if (workerMs > 0) for (double t = at + 1; t < seconds - 1; t += 1.0137) s.p[0].rxStalls.push_back({t, t + workerMs / 1000});
        make(s, 1);
        for (auto& q : s.p) q.dev->stallMode = 2;
        s.p[1].dev->ppm = ppm;
        s.p[1].dev->stalls.push_back({at, ms});
        mesh(s, 2);
        double next = 0;
        if (show) s.event = [&](double t, Sim& m) {
            if (t < at - 2 || t < next) return;
            next = t + 1;
            const auto& p = m.p[0].eng->peerStats(0);
            std::printf("INFO   %.1f s: extra %llu, waits %llu of %llu blocks, lost %llu, dropped %llu, back %llu, late dropped %llu, gaps %llu, corr %.0f ppm, ref %llu\n", t, (unsigned long long)p.extraNow, (unsigned long long)p.waits, (unsigned long long)p.waitBlocks, (unsigned long long)p.waitLost,
                        (unsigned long long)p.waitDropped, (unsigned long long)p.extraBack, (unsigned long long)p.lateDropped, (unsigned long long)p.gaps, double(p.corrMilliPpm) / 1000, (unsigned long long)p.occRef);
        };
        run(s, {0, 1});
        Path::until = until;
        NeverRun r;
        std::vector<double> expUs(1, -1);
        for (const double t : look) {
            const auto w = windowDelay(s, 0, {1}, sec(t - 1), sec(t), expUs)[0];
            r.clean = r.clean && w.found && !w.failed;
            r.delay.push_back(w.found ? w.delayMs : -1);
        }
        s.p[0].eng->close();
        s.p[0].own.tick();
        r.locked = s.p[0].eng->session().outputEndCount(OutputEnd::noReadySources) > 0;
        for (const auto& o : s.p[0].own.outages) if (o.heard && o.from >= sec(at - 1)) { ++r.times; r.frames += o.frames; if (show) std::printf("INFO   out at %.3f s for %.1f ms, %s\n", double(o.from) / 48000, double(o.frames) / 48, shortageName(o.why)); }
        return r;
    };
    // What the lead is for: the listener's own worker is late for a moment, again and again. That is
    // never heard, before such a stall or after it.
    for (const unsigned block : {256u, 128u, 64u})
        tests["never-" + std::to_string(block)] = [neverRun, block] {
            const double worker = 1.5 * block / 48;
            for (const double before : {0.0, 20.0})
                for (const double ms : {20.0, 25.0, 30.0, 35.0, 60.0}) {
                    const auto r = neverRun(block, ms, 30, before, 0, 0, whole & ~unsigned(stereos | sincs), 60, {29, 32, 59}, false, 1, worker);
                    const std::string n = "never " + std::to_string(block) + ", " + std::to_string(int(ms)) + " ms" + (before > 0 ? ", with some reserve: " : ": ");
                    std::printf("INFO %sout %llu times, %.1f ms; delay %.1f -> %.1f, %.1f ms\n", n.c_str(), (unsigned long long)r.times, double(r.frames) / 48, r.delay[0], r.delay[1], r.delay[2]);
                    expect(r.clean && !r.locked && r.times <= 1, n + "the stall itself at most, not this worker's delays after it");
                }
        };
    // Found by review: after a pause the backlog comes in block by block, faster than it plays, not at
    // once. At first that looks like a line that is longer for good; the lead given back for that
    // stayed as delay (128: 14.6 -> 17 to 25 ms).
    tests["never-paced"] = [] {
        for (const auto& [block, space, most] : {std::tuple<unsigned, double, double>{128, 1.6, 28}, {64, 0.9, 24}}) {
            for (U seed = 6; seed <= 8; ++seed) {
                auto sp = build(2);
                auto& s = *sp;
                s.block = block; s.lead = block == 128 ? 3 : 4; s.aooMs = 5; s.seconds = 260; s.wakeTimes = true; s.adapt = true; s.stallMs = 5000;
                s.sizes.assign(2, {block});
                const double until = std::exchange(Path::until, 60.0);
                for (auto& q : s.p) {
                    q.rec.supplyHoldMs = 500; q.rec.conceal = q.rec.skipStall = true;
                    q.paths = std::make_unique<Paths>();
                    q.paths->at.resize(1);
                }
                auto& l = s.p[0].paths->at[0];
                l.seed = seed; l.jitterMs = 3; l.spaceMs = space;
                l.paused = l.windows(4, most);
                make(s, 1);
                for (auto& q : s.p) q.dev->stallMode = 2;
                mesh(s, 2);
                run(s, {0, 1});
                Path::until = until;
                std::vector<double> expUs(1, -1);
                const auto was = windowDelay(s, 0, {1}, sec(9), sec(10.9), expUs)[0], now = windowDelay(s, 0, {1}, sec(257), sec(259), expUs)[0];
                s.p[0].eng->close();
                s.p[0].own.tick();
                U times = 0;
                for (const auto& o : s.p[0].own.outages) times += o.heard && o.from >= sec(10.5);
                const std::string n = "never-paced " + std::to_string(block) + ", " + std::to_string(seed) + ": ";
                std::printf("INFO %sout %llu times; delay %.1f -> %.1f ms\n", n.c_str(), (unsigned long long)times, was.delayMs, now.delayMs);
                expect(was.found && now.found && !now.failed && times >= 1 && now.delayMs <= was.delayMs + 1, n + "nothing of it stays as delay");
            }
        }
    };
    // Found by review: blocks of 256 to a listener of 64 with the small budget. Silence spent to give
    // the lead back brought the next large block, and what it had won was dropped again: interrupted
    // 6 times instead of once.
    tests["never-larger"] = [] {
        auto sp = build(2);
        auto& s = *sp;
        s.block = 64; s.lead = 4; s.aooMs = 5; s.seconds = 60; s.wakeTimes = true; s.adapt = true; s.noRef = true; s.stallMs = 5000;
        s.policy = P2Config::Adaptive::Policy::lowLatency;
        s.sizes = {{64}, {256}};
        s.p[1].block = 256;
        const double until = std::exchange(Path::until, 55.0);
        for (auto& q : s.p) {
            q.rec.supplyHoldMs = 500; q.rec.conceal = q.rec.skipStall = true;
            q.paths = std::make_unique<Paths>();
            q.paths->at.resize(1);
        }
        s.p[0].paths->at[0].seed = 11;
        s.p[0].paths->at[0].jitterMs = 4;
        make(s, 1);
        for (auto& q : s.p) q.dev->stallMode = 2;
        Path w;
        w.seed = 11 * 77 + 5;
        for (const auto& x : w.windows(5, 30)) s.p[1].dev->stalls.push_back({x.first, (x.second - x.first) * 1000});
        mesh(s, 2);
        run(s, {0, 1});
        Path::until = until;
        s.p[0].eng->close();
        s.p[0].own.tick();
        U times = 0, frames = 0;
        for (const auto& o : s.p[0].own.outages) if (o.heard && o.from >= sec(10.5)) { ++times; frames += o.frames; }
        std::printf("INFO never-larger: out %llu times, %.1f ms; %llu blocks dropped\n", (unsigned long long)times, double(frames) / 48, (unsigned long long)s.p[0].eng->peerStats(0).waitDropped);
        expect(times <= 2 && !s.p[0].eng->session().outputEndCount(OutputEnd::noReadySources), "never-larger: no more than without giving the lead back");
    };
    // Found by review: a device of large callbacks needs a long lead, and giving all of it back on
    // top of the reserve went beyond what the frame queue is meant to hold (13 blocks instead of 10;
    // no block was refused here).
    tests["never-holds"] = [] {
        constexpr unsigned block = 64, lead = 12, callback = 480;
        constexpr U most = FrameQueue::slots - 2 - lead - (callback + block - 1) / block;
        for (const auto policy : {P2Config::Adaptive::Policy::balanced, P2Config::Adaptive::Policy::stability}) {
            auto sp = build(2);
            auto& s = *sp;
            s.block = block; s.lead = lead; s.aooMs = 5; s.seconds = 45; s.wakeTimes = true; s.adapt = true; s.noRef = true;
            s.policy = policy;
            s.sizes = {{callback}, {block}};
            for (auto& q : s.p) { q.rec.supplyHoldMs = 500; q.rec.conceal = true; }
            make(s, 1);
            s.p[1].dev->stallMode = 2;
            for (double t = 12; t < 40; t += 7.0013) s.p[1].dev->stalls.push_back({t, 25});
            mesh(s, 2);
            run(s, {0, 1});
            s.p[0].eng->close();
            const auto& p = s.p[0].eng->peerStats(0);
            const std::string n = std::string("never-holds, ") + (policy == P2Config::Adaptive::Policy::balanced ? "balanced: " : "stability: ");
            std::printf("INFO %sreserve at most %llu blocks of %llu, %llu refused\n", n.c_str(), (unsigned long long)p.extraMax, (unsigned long long)most, (unsigned long long)p.overflow);
            expect(p.waits > 0 && p.extraMax <= most && p.overflow == 0, n + "no more than the frame queue holds");
        }
    };
    // The rule above is not for a sender with larger blocks. It does without: the stall is heard once.
    tests["never-from"] = [neverRun] {
        for (const auto& [block, from] : {std::pair<unsigned, unsigned>{128, 256}, {64, 128}, {64, 256}})
            for (const double ms : {25.0, 30.0, 35.0}) {
                const auto r = neverRun(block, ms, 30, 0, 0, 0, whole & ~unsigned(stereos | sincs), 60, {29, 32, 59}, false, 1, 1.5 * block / 48, from);
                const std::string n = "never-from " + std::to_string(from) + " to " + std::to_string(block) + ", " + std::to_string(int(ms)) + " ms: ";
                std::printf("INFO %sout %llu times, %.1f ms; delay %.1f -> %.1f, %.1f ms\n", n.c_str(), (unsigned long long)r.times, double(r.frames) / 48, r.delay[0], r.delay[1], r.delay[2]);
                expect(r.clean && !r.locked && r.times == 1, n + "the stall itself, not this worker's delays after it");
            }
    };
    // Research, not in CTest.
    tests["never-look"] = [neverRun] {
        const auto env = [](const char* k, double v) { const char* e = std::getenv(k); return e ? std::atof(e) : v; };
        const double at = env("AT", 30), end = env("SEC", 90);
        std::vector<double> look;
        for (double t = at - 1; t < end; t += env("STEP", 4)) look.push_back(t);
        const auto r = neverRun(unsigned(env("B", 128)), env("MS", 40), at, env("BEFORE", 0), env("J", 3), env("PPM", 0), unsigned(env("P", 15)), end, look, env("V", 0) != 0, U(env("SEED", 1)), env("W", 0), unsigned(env("FROM", 0)));
        std::printf("INFO never-look B %g ms %g before %g J %g ppm %g P %g seed %g: out %llu times, %.1f ms%s; delay", env("B", 128), env("MS", 40), env("BEFORE", 0), env("J", 3), env("PPM", 0), env("P", 15), env("SEED", 1), (unsigned long long)r.times, double(r.frames) / 48, r.locked ? ", LOCKED" : "");
        for (const double d : r.delay) std::printf(" %.1f", d);
        std::printf(" ms\n");
    };
    // BL-048: ten minutes of playing with a line and devices that fail now and then, not all the
    // time, then ten that are calm. The product candidate never locks, and what the bad moments
    // left of delay is gone in the end, whoever's clock is faster.
    for (const auto& [n, block] : {std::pair<unsigned, unsigned>{2, 256}, {2, 128}, {2, 64}, {6, 256}, {6, 128}})  // six: BL-054
        tests[(n == 6 ? "session-six-" : "session-") + std::to_string(block)] = [candidateRun, n = n, block = block] {
            constexpr double seconds = 1200;
            const double until = std::exchange(Path::until, 600.0);
            const Trouble f{"session", 3, 0.001, 0, 0, 0, 0, 100, 40, 0, 0, 0, 0, 250, 40, 40, -20};
            const auto r = candidateRun(block, f, 1, whole & ~unsigned(stereos | sincs), n, false, seconds);
            Path::until = until;
            U times = 0;
            // Where a stream begins is a matter of phase: at 256 up to two blocks apart
            // (docs/LATENCY_B1.md 2). One that broke off begins anew, so among six it may end
            // where any of the thirty began, too.
            double starts = 0;
            struct End { std::string way; double first, last; };
            std::vector<End> ends;
            for (std::size_t i = 0; i < r.side.size(); ++i) {
                const auto& x = r.side[i];
                const auto me = i / (n - 1), from = i % (n - 1);
                const auto who = others(n, me);
                const std::string m = "session " + std::to_string(block) + ", " + std::to_string(n) + " play, p" + std::to_string(me) + " hears p" + std::to_string(who[from]) + ": ";
                std::vector<double> expUs(who.size(), -1), delay;
                bool whole = true;
                for (const double t : {10.5, 60., 120., 180., 240., 300., 360., 420., 480., 540., 600., 660., 720., 780., 840., 900., 960., 1020., 1080., 1140., seconds - 0.5}) {
                    const auto w = windowDelay(*r.s, me, who, sec(t - 2), sec(t), expUs)[from];
                    whole = whole && w.found && (t < 700 || w.failed == 0);
                    delay.push_back(w.delayMs);
                }
                std::printf("INFO %sout %llu times, %.0f ms, longest %.1f; delay", m.c_str(), (unsigned long long)x.times, double(x.out) / 48, double(x.longest) / 48);
                for (const double d : delay) std::printf(" %.1f", d);
                const auto& p = r.s->p[me].eng->peerStats(unsigned(from));
                std::printf(" ms; in reserve %llu blocks, goal of the queue %llu, streams begun %llu\n", (unsigned long long)x.extra, (unsigned long long)p.occRef, (unsigned long long)p.gaps + 1);
                times += x.times;
                expect(x.ends == 0 && x.lasting == 0 && x.falseGaps == 0 && x.over == 0, m + "never locked, no interruption with data at hand, within the ceiling");
                expect(whole, m + "heard all the time, and whole once the line is calm");
                starts = std::max(starts, delay.front());
                ends.push_back({m, delay.front(), delay.back()});
            }
            for (const auto& e : ends) expect(e.last <= std::max(e.first + block / 48.0, n > 2 ? starts : 0), e.way + "nothing of it stays as delay: within a block of the start");
            expect(times >= n, "session " + std::to_string(block) + ": the faults do interrupt the sound");
        };
    // BL-048: a whole session. Research, not in CTest: B block, N participants, P parts, SEC s; a line that
    // is good most of the time (J ms of jitter, LOSS) and holds everything up every PE s for up to PM ms;
    // a device stands still every DE s for up to DM ms. The delay over the time.
    tests["session-look"] = [candidateRun] {
        const auto env = [](const char* k, double v) { const char* e = std::getenv(k); return e ? std::atof(e) : v; };
        const unsigned block = unsigned(env("B", 256)), n = unsigned(env("N", 2)), parts = unsigned(env("P", 15));
        const double seconds = env("SEC", 600), step = env("STEP", 60);
        Trouble f{"session", env("J", 3), env("LOSS", 0.001), 0, 0, 0, 0, env("PE", 60), env("PM", 40), 0, 0, 0, 0, env("DE", 300), env("DM", 40), env("PPM", 40), env("HOST", -20)};
        const double until = std::exchange(Path::until, env("UNTIL", seconds - 4));
        for (U seed = U(env("S0", 1)); seed <= U(env("S1", 1)); ++seed) {
            const auto r = candidateRun(block, f, seed, parts, n, false, seconds);
            for (std::size_t i = 0; i < r.side.size(); ++i) {
                const auto& x = r.side[i];
                const auto me = i / (n - 1), k = i % (n - 1);
                const auto who = others(n, me);
                std::printf("INFO session-look B %u n %u P %u seed %llu p%zu slot %zu: out %llu times, %.0f ms, longest %.1f, ends %llu, false %llu; delay", block, n, parts, (unsigned long long)seed, me, k, (unsigned long long)x.times, double(x.out) / 48, double(x.longest) / 48, (unsigned long long)x.ends, (unsigned long long)x.falseGaps);
                std::vector<double> expUs(who.size(), -1);  // in time, not frames: the two clocks part by more than the search spans
                for (double t = env("FROM", 10.5); t < seconds; t += step) {
                    const auto w = windowDelay(*r.s, me, who, sec(t - 2), sec(t), expUs)[k];
                    if (w.found) std::printf(" %.1f%s", w.delayMs, w.failed ? "!" : "");
                    else std::printf(" none");
                }
                std::printf(" ms\n");
                if (env("V", 0)) {
                    for (const auto& o : r.s->p[me].own.outages)
                        if (o.slot == k && o.heard) std::printf("INFO   out at %.3f s for %.1f ms, %s\n", double(o.from) / 48000, double(o.frames) / 48, shortageName(o.why));
                    for (const auto& w : r.s->p[me].dev->stalls) std::printf("INFO   device stands still at %.3f s for %.1f ms\n", w.at, w.ms);
                    for (const auto& w : r.s->p[who[k]].dev->stalls) std::printf("INFO   the other's device stands still at %.3f s for %.1f ms\n", w.at, w.ms);
                    for (const auto& w : r.s->p[me].paths->at[k].paused) std::printf("INFO   line holds up at %.3f s for %.1f ms\n", w.first, (w.second - w.first) * 1000);
                }
            }
        }
        Path::until = until;
    };
    // BL-023: what the summary for the app says, at every owner tick (10 ms), and
    // whether what it says to do works.
    struct Told {
        std::vector<std::pair<double, EngineSummary>> at;
        // Every one in [from, to) as `ok` says; at least one.
        bool all(double from, double to, const std::function<bool(const EngineSummary&)>& ok) const {
            std::size_t n = 0;
            for (const auto& x : at)
                if (x.first >= from && x.first < to) {
                    ++n;
                    if (ok(x.second)) continue;
                    const auto& r = x.second;
                    std::printf("INFO at %.2f: output %s, action %s, why %s, participant %s (%llu, %llu), sending %d %s\n", x.first, summaryName(r.output), summaryName(r.action), outputEndName(r.why), summaryName(r.peers[0].sound),
                                (unsigned long long)r.peers[0].who, (unsigned long long)r.peers[0].id, int(r.sending), sendOffName(r.sendOff));
                    return false;
                }
            return n > 0;
        }
    };
    using Say = EngineSummary;
    const auto told = [](unsigned block, bool ask, const std::function<void(Sim&)>& before, const Event& step) {
        auto s = build(2);
        s->block = block;
        s->aooMs = block == 256 ? 10 : 5;
        s->sizes = {{block}, {block}};
        s->p[0].recoverAt = -1;  // the test presses
        s->p[1].recoverAt = 2;
        if (before) before(*s);
        make(*s, 1);
        s->p[0].dev->stallMode = 2;
        Told r{};
        if (ask) r.at.push_back({-1, s->p[0].eng->summary()});
        mesh(*s, 2);
        s->event = [&, ask](double t, Sim& m) {
            if (ask) r.at.push_back({t, m.p[0].eng->summary()});
            if (step) step(t, m);
        };
        run(*s, {0, 1});
        s->event = nullptr;
        return std::make_pair(std::move(r), std::move(s));
    };
    const auto isSay = [](Say::Output o, Say::Action a) { return [o, a](const Say& r) { return r.output == o && r.action == a; }; };
    for (const unsigned block : {256u, 128u, 64u}) {
        // Opening, Recover, Stop, a line that is out: the whole of an ordinary session.
        tests["summary-" + std::to_string(block)] = [told, isSay, block] {
            const std::string n = "summary " + std::to_string(block) + ": ";
            for (const bool hold : {false, true}) {
                const auto go = [&, hold](bool ask) {
                    int k = 0;
                    std::vector<U> ids;
                    auto x = told(block, ask, [hold](Sim& s) {
                        s.seconds = 16;
                        s.p[0].fault = std::make_unique<FaultPlan>();
                        s.p[0].fault->rules = {{0, 0, 1, 1, 0}, {0, 9, 9.3, 1, 0}, {0, 12, 13, 1, 0}};  // the peer starts late, two outages
                        s.p[0].rec.supplyHoldMs = hold ? 500 : 0;
                    }, [&](double t, Sim& m) {
                        auto& o = m.p[0].own;
                        const auto press = [&] { o.recover(); ids.push_back(o.recoverId); };
                        if (k == 0 && t >= 0.5) { ++k; press(); }  // too early
                        if (k == 1 && t >= 3) { ++k; press(); }
                        if (k == 2 && t >= 6) { ++k; (void)m.p[0].eng->emergencyStop(); }
                        if (k == 3 && t >= 7) { ++k; press(); }
                        if (k == 4 && t >= 9.2) { ++k; if (!hold) press(); }  // out
                        if (k == 5 && t >= 10.5) { ++k; if (!hold) press(); }
                        if (k == 6 && t >= 15) { ++k; (void)m.p[0].eng->removePeer(0); }
                        if (k == 7 && t >= 15.5) { ++k; m.p[0].eng->close(); m.p[0].opened = false; }
                    });
                    return std::make_tuple(std::move(x.first), std::move(x.second), ids);
                };
                const auto [r, s, ids] = go(true);
                const std::string h = n + (hold ? "with a hold, " : "");
                using O = Say::Output;
                using A = Say::Action;
                const auto sound = [](Say::Sound w) { return [w](const Say& x) { return x.peers[0].sound == w; }; };
                expect(r.at[0].second.output == O::closed && r.at[0].second.action == A::reopen && r.at[0].second.peers[0].sound == Say::Sound::none && !r.at[0].second.sending, h + "not opened: closed, open it");
                expect(r.all(0.1, 1, [&](const Say& x) { return isSay(O::locked, A::wait)(x) && x.why == OutputEnd::none && x.peers[0].sound == Say::Sound::starting && x.peers[0].who && x.peers[0].id == 2 && !x.sending; }), h + "nothing has come yet: wait");
                expect(r.all(1.5, 3, [&](const Say& x) { return isSay(O::locked, A::recover)(x) && x.why == OutputEnd::none && sound(Say::Sound::playing)(x) && x.peers[0].channels == 1 && x.peers[0].stream == StreamState::playing; }), h + "it comes: Recover");
                const auto isOpen = [&](const Say& x) { return isSay(O::open, A::none)(x) && x.why == OutputEnd::none && sound(Say::Sound::playing)(x) && x.peers[0].waitingMs > 0 && x.peers[0].waitingMs < 60; };
                expect(r.all(3.1, 6, isOpen) && r.all(3.1, 6, [](const Say& x) { return x.sending; }), h + "open, and sending");
                expect(r.all(6.02, 7, [&](const Say& x) { return isSay(O::locked, A::recover)(x) && x.why == OutputEnd::stopped && !x.sending && x.sendOff == SendOff::emergencyStop && sound(Say::Sound::playing)(x); }), h + "stopped by the user: Recover");
                expect(r.all(7.1, 9, isOpen), h + "open again");
                expect(r.all(9.1, 9.3, [&](const Say& x) { return isSay(hold ? O::waiting : O::locked, hold ? A::none : A::wait)(x) && x.why == (hold ? OutputEnd::none : OutputEnd::noReadySources) && sound(Say::Sound::interrupted)(x) && x.peers[0].waitingMs < 0; }), h + "the line is out");
                expect(r.all(9.6, 10.5, [&](const Say& x) { return hold ? isOpen(x) : isSay(O::locked, A::recover)(x) && x.why == OutputEnd::noReadySources; }), h + "the line is back");
                expect(r.all(10.6, 12, isOpen), h + "open again after the outage");
                expect(r.all(12.7, 13, [&](const Say& x) { return isSay(O::locked, A::wait)(x) && x.why == OutputEnd::noReadySources; }), h + "out for too long");
                expect(r.all(15.02, 15.5, [](const Say& x) { return x.peers[0].sound == Say::Sound::none && x.action == A::wait; }), h + "the participant left");
                expect(r.all(15.52, 16, [&](const Say& x) { return isSay(O::closed, A::reopen)(x) && x.why == OutputEnd::none && !x.sending; }), h + "closed");
                // What it says of Recover is what happens to one.
                const auto& o = s->p[0].own;
                const auto refused = [&](std::size_t i) { const auto* q = o.find(ids[i], Outcome::rejected); return q && q->reason == Reason::streamNotReady; };
                expect(refused(0) && o.find(ids[1], Outcome::applied) && o.find(ids[2], Outcome::applied), h + "Recover is refused where it says wait and applied where it says Recover");
                if (!hold) expect(refused(3) && o.find(ids[4], Outcome::applied), h + "the same after an outage");
                expect(hashOut(*s) == hashOut(*std::get<1>(go(false))), h + "asking changes no sample");
            }
        };
        // The device: a driver that hangs, a fault, an owner that was away.
        tests["summary-device-" + std::to_string(block)] = [told, isSay, block] {
            const std::string n = "summary-device " + std::to_string(block) + ": ";
            using O = Say::Output;
            using A = Say::Action;
            struct Hung { const char* name; bool skip; unsigned limit; double ms; };
            for (const Hung w : {Hung{"3 s", false, 0, 3000}, Hung{"3 s, skipStall", true, 5000, 3000}, Hung{"3 s, a limit", false, 500, 3000}, Hung{"0.1 s, skipStall", true, 5000, 100}}) {
                const std::string h = n + w.name + ": ";
                int k = 0;
                const double back = 6 + w.ms / 1000;
                A then{};
                const auto x = told(block, true, [&](Sim& s) {
                    s.seconds = 14;
                    s.stallMs = w.limit;
                    s.p[0].rec.skipStall = w.skip;
                }, [&](double t, Sim& m) {
                    auto& q = m.p[0];
                    if (k == 0) { q.dev->stalls.push_back({6, w.ms}); ++k; }
                    if (k == 1 && t >= 3) { ++k; q.own.recover(); }
                    if (k == 2 && t >= back + 0.5) {  // does what it is told
                        ++k;
                        then = q.eng->summary().action;
                        if (then == A::reopen && q.eng->restart() != OpenError::none) expect(false, h + "opened again");
                        if (then == A::recover) q.own.recover();
                    }
                    if (k == 3 && t >= back + 2) { ++k; if (then == A::reopen) q.own.recover(); }
                });
                const auto& r = x.first;
                const bool brief = w.ms < 250;
                if (brief) {
                    expect(then == A::none && r.all(3.1, 14, isSay(O::open, A::none)), h + "nothing to tell");
                    continue;
                }
                if (w.limit == 500) {
                    expect(r.all(6.3, 6.5, isSay(O::notResponding, A::wait)) && r.all(6.55, back + 0.5, [&](const Say& q) { return isSay(O::fault, A::reopen)(q) && q.fault == DeviceFault::stalled && !q.sending && q.why == OutputEnd::fault; }), h + "a fault");
                } else {
                    expect(r.all(6.3, 7, [&](const Say& q) { return isSay(O::notResponding, A::wait)(q) && q.quietUs > 250000 && q.fault == DeviceFault::none && q.peers[0].sound == Say::Sound::interrupted; }) &&
                               r.all(7.05, back - 0.02, isSay(O::notResponding, A::reopen)), h + "does not respond, and that is no fault");
                }
                expect(then == (w.skip ? A::recover : A::reopen), h + "what helps when it is back");
                expect(r.all(back + 2.2, 14, isSay(O::open, A::none)), h + "doing it opens the output");
                const auto a = analyse(*x.second, 0, {1}, sec(back + 2.3), sec(13.5));
                expect(clean(a.src[0]), h + "and the participant is heard");
            }
            {   // The owner's thread stood still: no command is taken any more.
                int k = 0;
                U id = 0;
                const auto x = told(block, true, [](Sim& s) { s.seconds = 10; }, [&](double t, Sim& m) {
                    auto& q = m.p[0];
                    if (k == 0 && t >= 3) { ++k; q.own.recover(); }
                    if (k == 1 && t >= 4) { ++k; q.opened = false; }
                    if (k == 2 && t >= 5.5) { ++k; q.opened = true; }
                    if (k == 3 && t >= 6) { ++k; id = q.own.nextId + 1; q.own.recover(); }
                    if (k == 4 && t >= 6.5) { ++k; if (q.eng->restart() != OpenError::none) expect(false, n + "opened again"); }
                    if (k == 5 && t >= 8) { ++k; q.own.recover(); }
                });
                expect(x.first.all(4, 4.9, isSay(O::open, A::none)) && x.first.all(5.1, 6.5, [&](const Say& q) { return isSay(O::locked, A::reopen)(q) && q.ownerLost && q.why == OutputEnd::stopped; }), n + "without a heartbeat for a second: open it again");
                expect(!x.second->p[0].own.find(id, Outcome::applied) && x.first.all(7.5, 8, [&](const Say& q) { return isSay(O::locked, A::recover)(q) && !q.ownerLost && q.why == OutputEnd::none; }) && x.first.all(8.1, 10, isSay(O::open, A::none)), n + "a Recover does not help before that, and does after it");
            }
        };
        // The time its sound waits here is the part of the delay the buffer makes.
        tests["summary-waiting-" + std::to_string(block)] = [told, block] {
            const std::string n = "summary-waiting " + std::to_string(block) + ": ";
            double mean[2]{}, delay[2]{};
            for (int i = 0; i < 2; ++i) {
                double sum = 0;
                U times = 0;
                const auto x = told(block, true, [i](Sim& s) { s.seconds = 12; s.aooMs = i ? 32 : 11; s.p[0].recoverAt = 3; }, {});
                for (const auto& q : x.first.at)
                    if (q.first > 6) { sum += q.second.peers[0].waitingMs; ++times; }
                mean[i] = sum / double(std::max<U>(times, 1));
                const auto a = analyse(*x.second, 0, {1}, sec(6), sec(11.5));
                expect(clean(a.src[0]), n + "heard");
                delay[i] = double(a.src[0].lag) / 48;
            }
            std::printf("INFO %swaiting %.1f and %.1f ms, delay %.1f and %.1f ms\n", n.c_str(), mean[0], mean[1], delay[0], delay[1]);
            expect(delay[1] - delay[0] > 15 && std::fabs(mean[0] - delay[0]) < 1 && std::fabs(mean[1] - delay[1]) < 1, n + "with no network between them it is the whole delay");
        };
    }
    // BL-049 (docs/LOUDNESS_BL049.md): four play, each at a level that is fine alone (peak
    // 0.45); together they are above the ceiling. The same session at an eighth of the level is
    // what it should sound like. `line`: the line of one breaks off and loses packets, two only.
    for (const auto& [play, block] : {std::pair<unsigned, unsigned>{4, 256}, {4, 128}, {4, 64}, {6, 256}, {6, 128}})  // six: BL-054
        tests[(play == 6 ? "loud-six-" : "loud-") + std::to_string(block)] = [play = play, block = block] {
            const std::string n = "loud " + std::to_string(block) + (play == 6 ? ", six: " : ": ");
            const auto go = [play, block](double level, bool limiter, bool line) {
                auto s = build(line ? 2 : play);
                s->block = block; s->lead = block == 256 ? 2 : block == 128 ? 3 : 4; s->aooMs = block == 256 ? 10 : 5;
                s->noRef = true;
                s->seconds = 18;
                s->sizes.assign(s->p.size(), {block});
                s->p[0].limiter = limiter;
                if (line) {
                    s->p[0].rec.supplyHoldMs = 500;
                    s->p[0].rec.conceal = true;
                    s->p[0].fault = std::make_unique<FaultPlan>();
                    s->p[0].fault->lossByTime = true;
                    s->p[0].fault->rules = {{0, 11, 11.1, 1, 0}, {0, 12, 15, 1, 0.05}};
                }
                make(*s, unsigned(s->p.size()) - 1);
                for (std::size_t i = 0; i < s->p.size(); ++i)
                    s->p[i].dev->gen = [i, level](U k) {  // bass, chord, drum; the listener's own is not heard
                        const double t = double(k) / 48000, beat = std::fmod(t, 0.5), w = 6.283185307179586;
                        if (i == 1) return float(level * 0.45 * std::exp(-beat / 0.4) * std::sin(w * 55 * t));
                        if (i == 2) return float(level * 0.15 * (std::sin(w * 220 * t) + std::sin(w * 277.2 * t) + std::sin(w * 329.6 * t)));
                        if (i == 3) return float(level * 0.45 * std::exp(-beat / 0.06) * std::sin(w * 90 * beat));
                        if (i == 4) return float(level * 0.45 * std::sin(w * 440 * t));
                        if (i == 5) return float(level * 0.3 * (std::sin(w * 110 * t) + 0.5 * std::sin(w * 165 * t)));
                        return 0.f;
                    };
                if (line) s->p[1].dev->gen = [level](U k) { return float(level * 0.9 * std::sin(6.283185307179586 * std::fmod(220 * double(k) / 48000, 1.0))); };
                mesh(*s, unsigned(s->p.size()));
                double most = 0;
                s->event = [&](double t, Sim& m) { if (t > 10) most = std::max(most, m.p[0].eng->summary().overDb); };
                std::vector<std::size_t> all(s->p.size());
                std::iota(all.begin(), all.end(), std::size_t(0));
                run(*s, all);
                s->event = nullptr;
                return std::make_pair(std::move(s), most);
            };
            const auto [ref, none] = go(0.125, false, false);
            const auto [same, still] = go(0.125, true, false);
            expect(hashOut(*ref) == hashOut(*same) && none == 0 && still == 0 && same->p[0].eng->session().reducedFrames() == 0, n + "below the ceiling the limiter changes no sample");
            const auto [cut, cutDb] = go(1, false, false);
            const auto [turned, turnedDb] = go(1, true, false);
            // What is left of the output after the best gain, a straight line over each 10 ms.
            double peak = 0;
            const auto& x = ref->p[0].dev->left;
            const auto wrong = [&](const Sim& s) {
                const auto &y = s.p[0].dev->left;
                double e = 0, all = 0;
                for (U b = sec(10); b + 480 <= sec(17); b += 480) {
                    double a00 = 0, a01 = 0, a11 = 0, b0 = 0, b1 = 0, g = 0, h = 0;
                    const auto at = [&](U i) { const double r = double(i) / 480; return std::pair{(1 - r) * x[b + i], r * x[b + i]}; };
                    for (U i = 0; i < 480; ++i) {
                        const auto [u, v] = at(i);
                        a00 += u * u; a01 += u * v; a11 += v * v; b0 += u * y[b + i]; b1 += v * y[b + i];
                        peak = std::max(peak, 8 * std::fabs(double(x[b + i])));
                    }
                    if (const double d = a00 * a11 - a01 * a01; d > 1e-15) { g = (b0 * a11 - b1 * a01) / d; h = (a00 * b1 - a01 * b0) / d; }
                    for (U i = 0; i < 480; ++i) {
                        const auto [u, v] = at(i);
                        const double r = y[b + i] - g * u - h * v;
                        e += r * r; all += double(y[b + i]) * y[b + i];
                    }
                }
                return 10 * std::log10(e / all + 1e-14);
            };
            const double was = wrong(*cut), is = wrong(*turned), over = 20 * std::log10(peak / 0.5);
            const auto &a = cut->p[0].eng->session(), &b = turned->p[0].eng->session();
            std::printf("INFO %smix up to %.2f (%.1f dB over); above the ceiling %.0f ms; distortion %.1f dB cut, %.1f dB turned down for %.0f ms\n", n.c_str(), peak, over, double(a.overFrames()) / 48, was, is, double(b.reducedFrames()) / 48);
            expect(was > -26 && is < was - 8, n + "cut it distorts, turned down 8 dB less or better");  // measured: 10.0 to 12.0
            expect(a.overFrames() > 4800 && a.reducedFrames() == 0 && b.overFrames() == a.overFrames() && b.reducedFrames() > b.overFrames(), n + "counted");
            expect(std::fabs(cutDb - over) < 0.2 && std::fabs(turnedDb - over) < 0.2, n + "the summary says by how much");
            for (const auto* s : {cut.get(), turned.get()}) expect(s->p[0].dev->overCeiling == 0 && s->p[0].dev->nonFinite == 0, n + "within the ceiling");
            // Beside a hold, concealment and lost packets: the same interruptions, no other silence, no louder.
            const auto [plain, xDb] = go(1, false, true);
            const auto [soft, yDb] = go(1, true, true);
            const auto &l = plain->p[0].dev->left, &r = soft->p[0].dev->left;
            U apart = 0, louder = 0;
            for (U i = sec(10); i < sec(17); ++i) { apart += (l[i] == 0) != (r[i] == 0); louder += std::fabs(r[i]) > std::fabs(l[i]) + 1e-7f; }
            const auto &p0 = plain->p[0].eng->peerStats(0), &p1 = soft->p[0].eng->peerStats(0);
            expect(p0.gaps > 0 && p0.gaps == p1.gaps && p0.framesZeroed > 0 && p0.framesZeroed == p1.framesZeroed && p0.framesConcealed == p1.framesConcealed && plain->p[0].own.outages.size() == soft->p[0].own.outages.size(), n + "a bad line: the same interruptions");
            expect(apart == 0 && louder == 0 && soft->p[0].dev->overCeiling == 0 && xDb > 5 && yDb > 5, n + "a bad line: silent when it was, never louder than cut");
        };
    // BL-053 (docs/INPUT_BL053.md): what the listener hears while the player changes the own
    // input gain, mutes and unmutes it. No tick but the one of the mute itself, which stays
    // immediate; everything else as without it. And what the player's app is told.
    for (const unsigned block : {256u, 128u, 64u})
        tests["input-" + std::to_string(block)] = [block] {
            const std::string n = "input " + std::to_string(block) + ": ";
            struct Level { double db{}, over{}; bool full{}; };
            const auto go = [block](bool touch, std::map<int, Level>* say) {
                auto s = build(2);
                s->block = block; s->lead = block == 256 ? 2 : block == 128 ? 3 : 4; s->aooMs = block == 256 ? 10 : 5;
                s->noRef = true;
                s->seconds = 16;
                s->sizes.assign(2, {block});
                make(*s, 1);
                for (auto& q : s->p) q.dev->gen = [](U k) { return float(0.2 * std::cos(6.283185307179586 * std::fmod(220 * double(k) / 48000, 1.0))); };
                mesh(*s, 2);
                int k = 0, at = 6;
                s->event = [&](double t, Sim& m) {
                    auto in = m.p[1].eng->input();
                    if (touch) {
                        if (k == 0 && t >= 6.0) { ++k; in.setGain(2.f); }
                        if (k == 1 && t >= 7.5) { ++k; in.setGain(0.25f); }
                        if (k == 2 && t >= 9.0) { ++k; in.setGain(1.f); }
                        if (k == 3 && t >= 10.0) { ++k; in.setMute(true); }
                        if (k == 4 && t >= 11.0) { ++k; in.setMute(false); }
                        if (k == 5 && t >= 12.0) { ++k; in.setGain(4.f); m.p[1].dev->gen = [](U i) { return float(0.4 * std::cos(6.283185307179586 * std::fmod(220 * double(i) / 48000, 1.0))); }; }
                        if (k == 6 && t >= 14.0) { ++k; in.setGain(0.1f); m.p[1].dev->gen = [](U i) { return float(std::cos(6.283185307179586 * std::fmod(220 * double(i) / 48000, 1.0))); }; }
                    }
                    if (say && t >= at) { const auto x = m.p[1].eng->summary(); (*say)[at++] = {x.inputDb, x.inputOverDb, x.inputFull}; }
                };
                run(*s, {0, 1});
                s->event = nullptr;
                return s;
            };
            std::map<int, Level> say;
            const auto plain = go(false, nullptr), s = go(true, &say);
            const auto &x = s->p[0].dev->left, &y = plain->p[0].dev->left;
            const auto bend = [&](double from, double to) {
                double most = 0;
                for (U i = sec(from); i < sec(to); ++i) most = std::max(most, std::fabs(double(x[i + 1]) - 2.0 * x[i] + x[i - 1]));
                return most;
            };
            const auto same = [&](double from, double to) { for (U i = sec(from); i < sec(to); ++i) if (x[i] != y[i]) return false; return true; };
            const double w = 6.283185307179586 * 220 / 48000, most = 0.4 * w * w + 2.5 * 0.4 / 480 + 3.0 / 32768;  // the tone, a change over 10 ms, 16 bits
            const double steps = bend(5, 9.9), back = bend(10.9, 11.9);
            std::printf("INFO %sbend heard: gain %.4f, mute off %.4f (a clean change: at most %.4f), mute on %.4f\n", n.c_str(), steps, back, most, bend(9.9, 10.9));
            expect(steps <= most && back <= most, n + "no tick at a new gain, nor when unmuted");
            expect(same(5, 6) && same(9.5, 10) && same(11.5, 12), n + "every sample as without it, before and after");
            bool silent = true;
            for (U i = sec(10.3); i < sec(10.95); ++i) silent = silent && x[i] == 0;
            expect(silent, n + "muted: silent");
            expect(s->p[0].eng->peerStats(0).gaps == plain->p[0].eng->peerStats(0).gaps && s->p[0].own.outages.size() == plain->p[0].own.outages.size(), n + "no interruption by it");
            const auto says = [&](int t, double db, double over, bool full) { const auto& a = say[t]; return std::fabs(a.db - db) < 0.1 && std::fabs(a.over - over) < 0.1 && a.full == full; };
            expect(says(6, -13.98, 0, false) && says(11, -13.98, 0, false), n + "the summary: the input's level, also muted");
            expect(says(13, -7.96, 4.08, false), n + "the summary: the own gain is too much, by how much");
            expect(say[15].full && std::fabs(say[15].db) < 0.1, n + "the summary: the converter is at its end");
            for (const auto* q : {s.get(), plain.get()}) expect(q->p[0].dev->overCeiling == 0 && q->p[0].dev->nonFinite == 0, n + "within the ceiling");
        };
    // BL-023: the level bars of an app. Three play; the listener opens late, changes the mix and stops.
    for (const unsigned block : {256u, 128u, 64u})
        tests["summary-level-" + std::to_string(block)] = [block] {
            const std::string n = "summary-level " + std::to_string(block) + ": ";
            std::vector<std::pair<double, EngineSummary>> at;
            const auto go = [&](bool ask) {
                auto s = build(3);
                s->block = block; s->lead = block == 256 ? 2 : block == 128 ? 3 : 4; s->aooMs = block == 256 ? 10 : 5;
                s->noRef = true;
                s->seconds = 14;
                s->sizes.assign(3, {block});
                s->p[0].recoverAt = 3;
                s->p[1].recoverAt = s->p[2].recoverAt = 1;
                make(*s, 2);
                for (std::size_t i = 0; i < 3; ++i)
                    s->p[i].dev->gen = [i](U k) { return i ? float((i == 1 ? 0.2 : 0.1) * std::cos(6.283185307179586 * std::fmod((i == 1 ? 220 : 457) * double(k) / 48000, 1.0))) : 0.f; };  // no multiples: their peaks meet in every 0.1 s, whatever the delays
                mesh(*s, 3);
                int k = 0;
                s->event = [&, ask](double t, Sim& m) {
                    auto& q = m.p[0];
                    const auto mix = [&](unsigned slot, CommandKind c, float v, bool muted) { expect(q.eng->submitMix(++q.own.nextId, slot, c, v, muted).outcome == Outcome::accepted, n + "accepted"); };
                    if (k == 0 && t >= 6) { ++k; mix(0, CommandKind::gain, 0.5f, false); }
                    if (k == 1 && t >= 8) { ++k; mix(1, CommandKind::mute, 0.f, true); }
                    if (k == 2 && t >= 10) { ++k; m.p[2].dev->gen = [](U) { return 0.f; }; }
                    if (k == 3 && t >= 12) { ++k; (void)q.eng->emergencyStop(); }
                    if (ask) at.push_back({t, q.eng->summary()});
                };
                run(*s, {0, 1, 2});
                s->event = nullptr;
                return s;
            };
            const auto s = go(true);
            const auto all = [&](double from, double to, double out, double one, double two) {
                std::size_t c = 0;
                for (const auto& [t, x] : at)
                    if (t >= from && t < to) {
                        ++c;
                        const auto is = [](double a, double b) { return std::fabs(a - b) < 0.1; };
                        if (is(x.outputDb, out) && is(x.peers[0].levelDb, one) && is(x.peers[1].levelDb, two) && x.peers[2].levelDb == EngineSummary::silent) continue;
                        std::printf("INFO %sat %.2f: output %.2f, participants %.2f and %.2f dB\n", n.c_str(), t, x.outputDb, x.peers[0].levelDb, x.peers[1].levelDb);
                        return false;
                    }
                return c > 0;
            };
            const double none = EngineSummary::silent;
            expect(all(0, 0.02, none, none, none), n + "nothing has come yet");
            expect(all(2, 3, none, -13.98, -20), n + "locked: who plays is seen before the Recover");
            expect(all(3.3, 6, -10.46, -13.98, -20), n + "open: the sum");
            expect(all(6.3, 8, -13.98, -13.98, -20), n + "turned down: only the output");
            expect(all(8.3, 10, -20, -13.98, -20), n + "muted: seen, not heard");
            expect(all(10.4, 12, -20, -13.98, none), n + "plays nothing: no level");
            expect(all(12.3, 14, none, -13.98, none), n + "stopped: no output");
            expect(hashOut(*s) == hashOut(*go(false)), n + "asking changes no sample");
        };
    // Research, not in CTest: B block. What each part of it does.
    tests["candidate-parts"] = [candidateRun] {
        const unsigned block = unsigned(std::atoi(std::getenv("B")));
        const struct { const char* name; unsigned parts; } sets[]{
            {"defaults", 0}, {"hold", holds}, {"hold conceal", holds | conceals}, {"hold skip", holds | skips}, {"hold adapt", holds | adapts}, {"hold conceal adapt", holds | conceals | adapts}, {"hold conceal skip", holds | conceals | skips},
            {"hold conceal skip adapt", holds | conceals | skips | adapts}, {"all", whole}, {"all but hold", whole & ~holds}, {"adapt skip", adapts | skips}};
        for (const auto& x : sets) {
            U locked = 0, times = 0, out = 0, silent = 0;
            double delay = 0;
            for (std::size_t k = 1; k < std::size(strikes); ++k)
                for (U seed = 1; seed <= 3; ++seed)
                    for (const auto& q : candidateRun(block, strikes[k], seed, x.parts).side) {
                        locked += q.ends > 0; times += q.times; out += q.out; silent += q.silent;
                        delay += double(q.lag1 - q.lag0) / 48 / 12;
                    }
            std::printf("INFO candidate-parts %u, %s: locked %llu of 12; interruptions %llu, silent %.0f ms in all", block, x.name, (unsigned long long)locked, (unsigned long long)times, double(silent) / 48);
            if (locked) std::printf("\n");  // no delay of what is not heard
            else std::printf("; delay %+.1f ms after it\n", delay);
        }
    };
    // Research, not in CTest: B block, N seeds, K the mix (none: all).
    tests["mixed-sweep"] = [troubleRun, troubleLine] {
        const unsigned block = unsigned(std::atoi(std::getenv("B")));
        const int seeds = std::getenv("N") ? std::atoi(std::getenv("N")) : 4;
        for (int k = 0; k < 4; ++k) {
            if (std::getenv("K") && std::atoi(std::getenv("K")) != k) continue;
            for (U seed = 1; seed <= U(seeds); ++seed)
                for (const bool all : {false, true}) {
                    const auto r = troubleRun(block, 2, mixes[k], seed, all);
                    for (std::size_t i = 0; i < r.side.size(); ++i) troubleLine(std::string(mixes[k].name) + " " + std::to_string(block) + " " + std::to_string(seed) + (all ? " all" : " def") + " p" + std::to_string(i) + ": ", r.side[i]);
                }
        }
    };

    // BL-022 (docs/LIFECYCLE_BL022.md): participant 0's device is closed at 12 s
    // and opened again `closed` ms later, with callbacks of another size. Both
    // Recover 2 s after that. From 18 s on participant 0 gets its data `late` ms
    // late, or participant 1's TX worker is held up for `txLate` ms, twice a second.
    struct Life { unsigned block, before, after; double closed{}, late{}, txLate{}; bool reopen{true}; U gapUs{667};
                  bool daw{}, keep{}; unsigned most{}; U wakeUs{300}; };  // daw: its device is a DAW's; keep: prepared again without a release; most: the block the DAW announces
    struct LifeSide { PerSource quiet{}; U gaps{}, ends{}, missing{}; };
    struct LifeRun { LifeSide side[2]; U discarded{}, nonZeroLocked{}, slackTicks{}, slackExpired{}, txLate{}, over{}; unsigned opens{}, faults{}, L{}; U underruns{}; };
    const auto lifeRun = [](const Life& c) {
        auto s = build(2);
        s->block = c.block;
        s->aooMs = c.block == 256 ? 10 : 5;
        s->seconds = 24;
        s->openGapUs = c.gapUs;
        s->wakeTimes = true;
        if (c.block == 64 && c.before == 1024) s->autoLead = 0;  // APR-010: with 64 a buffer of 1024 is not opened (autolead-refused); not what is looked at here
        s->sizes = {{c.before}, {c.block}};
        auto& q = s->p[0];
        if (c.daw) { q.daw = std::make_unique<Daw>(); q.daw->lateUs = c.wakeUs; }
        if (c.late > 0) q.fault = std::make_unique<FaultPlan>();
        for (double t = 18; t < 23; t += 0.5) {
            if (c.late > 0) q.fault->rules.push_back({0, t, t + c.late / 1000, 2, 0});
            if (c.txLate > 0) q.txStalls.push_back({t, t + c.txLate / 1000});
        }
        make(*s, 1);
        mesh(*s, 2);
        LifeRun r{};
        U locked = 0, opened = 0, gaps[2]{}, ends[2]{}, missing[2]{};
        int step = 0;
        s->event = [&](double t, Sim& m) {
            auto& e = *m.p[0].eng;
            if (step == 0 && t >= 12 && c.reopen) { step = 1;
                if (!c.daw) { e.close(); m.p[0].opened = false; }
                else if (c.keep) m.p[0].daw->halt(*m.p[0].dev);
                else m.p[0].daw->release(*m.p[0].dev);
                locked = m.frame() + c.before; m.p[0].dev->sizes = {c.after}; }
            if (step == 1 && t >= 12 + c.closed / 1000) { step = 2; if (c.daw) m.p[0].daw->prepare(*m.p[0].dev, c.most); else if (!m.open(0)) expect(false, "life: opened again"); }
            if (step == 2 && t >= 14 + c.closed / 1000) { step = 3; opened = m.frame(); for (auto& p : m.p) p.press(); }
            if (step != 4 && t >= 17.5) {
                step = 4;
                for (int i = 0; i < 2; ++i) {
                    gaps[i] = m.p[std::size_t(i)].eng->peerStats(0).gaps;
                    missing[i] = m.p[std::size_t(i)].eng->peerStats(0).framesMissing;
                    for (int k = 1; k < int(outputEnds); ++k) ends[i] += m.p[std::size_t(i)].eng->session().outputEndCount(OutputEnd(k));
                }
                r.slackTicks = e.stats().rxSlackTicks;
                r.slackExpired = e.stats().rxSlackExpired;
                r.txLate = e.stats().txLateSent + e.stats().txLate;
            }
        };
        run(*s, {0, 1});
        for (int i = 0; i < 2; ++i) {
            const auto& e = *s->p[std::size_t(i)].eng;
            auto& x = r.side[i];
            x.gaps = e.peerStats(0).gaps - gaps[i];
            x.missing = e.peerStats(0).framesMissing - missing[i];
            for (int k = 1; k < int(outputEnds); ++k) x.ends += e.session().outputEndCount(OutputEnd(k));
            x.ends -= ends[i];
            x.quiet = analyse(*s, std::size_t(i), {std::size_t(1 - i)}, sec(16.5), sec(17.8)).src[0];
            r.over += s->p[std::size_t(i)].dev->overCeiling;
        }
        r.slackTicks = s->p[0].eng->stats().rxSlackTicks - r.slackTicks;
        r.slackExpired = s->p[0].eng->stats().rxSlackExpired - r.slackExpired;
        r.txLate = s->p[0].eng->stats().txLateSent + s->p[0].eng->stats().txLate - r.txLate;
        r.discarded = s->p[0].eng->rxPort().discarded;
        if (c.daw) { r.opens = q.daw->opens; r.faults = q.daw->faults; r.L = q.daw->host->latencyFrames(); r.underruns = q.daw->region->downUnderrun.load(); }
        for (U f = locked; f < opened && f < q.dev->left.size(); ++f) r.nonZeroLocked += q.dev->left[f] != 0.f;
        return r;
    };
    const auto lifeLine = [](const std::string& n, const LifeRun& r) {
        std::printf("INFO %s:", n.c_str());
        for (int i = 0; i < 2; ++i)
            std::printf(" p%d hears at %ld (failed %llu/%llu), later gaps %llu ends %llu missing %llu;", i, r.side[i].quiet.lag, (unsigned long long)r.side[i].quiet.failed, (unsigned long long)r.side[i].quiet.checked,
                        (unsigned long long)r.side[i].gaps, (unsigned long long)r.side[i].ends, (unsigned long long)r.side[i].missing);
        std::printf(" p0 waits in vain %llu, tx late %llu, not silent while locked %llu\n", (unsigned long long)r.slackExpired, (unsigned long long)r.txLate, (unsigned long long)r.nonZeroLocked);
    };
    // As if the device had had the small buffer all along: data as late as the
    // lead absorbs is waited for, and late sending is judged by its size.
    for (const unsigned block : {256u, 128u, 64u})
        tests["life-size-" + std::to_string(block)] = [lifeRun, lifeLine, block] {
            const auto compare = [&](const Life& c, const std::string& n) {
                auto same = c;
                same.before = block;
                const auto a = lifeRun(same), b = lifeRun(c);
                lifeLine(n + ", same size before", a);
                lifeLine(n + ", 1024 before", b);
                bool equal = a.slackExpired == b.slackExpired && a.txLate == b.txLate;
                for (int i = 0; i < 2; ++i) equal &= a.side[i].gaps == b.side[i].gaps && a.side[i].ends == b.side[i].ends && a.side[i].quiet.lag == b.side[i].quiet.lag;
                expect(equal, n + ": plays as with the small buffer from the start");
                expect(clean(b.side[0].quiet) && clean(b.side[1].quiet) && b.nonZeroLocked == 0 && b.over == 0, n + ": both are heard after Recover, nothing before it");
                return b;
            };
            const auto late = compare({block, 1024, block, 100, block == 256 ? 14.0 : 8.0}, "life-size " + std::to_string(block) + ", data late");
            expect(late.side[0].gaps == 0 && late.side[0].ends == 0 && late.slackTicks > 0, "life-size " + std::to_string(block) + ": late data is waited for, no interruption");
            const auto tx = compare({block, 1024, block, 100, 0, 12}, "life-size " + std::to_string(block) + ", sending late");
            expect(tx.txLate > 0, "life-size " + std::to_string(block) + ": blocks sent late are known to be late");
        };
    // The reserve of `adaptive` has the room the small buffer gives it.
    tests["life-adapt"] = [] {
        U most[2]{};
        for (const unsigned before : {64u, 1024u}) {
            auto s = build(2);
            s->block = 64;
            s->aooMs = 5;
            s->seconds = 21;
            s->adapt = true;
            s->sizes = {{before}, {64}};
            s->autoLead = 0;  // APR-010: with 64 a buffer of 1024 is not opened (autolead-refused)
            auto& q = s->p[0];
            q.rec.supplyHoldMs = 500;
            q.fault = std::make_unique<FaultPlan>();
            q.fault->rules.push_back({0, 17, 17.045, 2, 0});
            make(*s, 1);
            mesh(*s, 2);
            int step = 0;
            s->event = [&](double t, Sim& m) {
                if (step == 0 && t >= 12) { step = 1; m.p[0].eng->close(); m.p[0].dev->sizes = {64}; if (!m.open(0)) expect(false, "life-adapt: opened again"); }
                if (step == 1 && t >= 14) { step = 2; for (auto& p : m.p) p.own.recover(); }
            };
            run(*s, {0, 1});
            most[before == 1024] = q.eng->peerStats(0).extraMax;
        }
        std::printf("INFO life-adapt: largest reserve %llu blocks, after 1024 %llu\n", (unsigned long long)most[0], (unsigned long long)most[1]);
        expect(most[0] > 12 && most[1] == most[0], "life-adapt: as much reserve after a larger buffer as without one");
    };
    // A driver hangs for `ms` and comes back by itself (deviceStallMs).
    struct Hang { bool faulted{}, heard{}, open{}; U after{}; std::size_t hash{}; };
    const auto hangRun = [](unsigned block, double ms, unsigned limit) {
        auto s = build(2);
        s->block = block;
        s->aooMs = block == 256 ? 10 : 5;
        s->seconds = 24;
        s->stallMs = limit;
        s->sizes = {{block}, {block}};
        make(*s, 1);
        mesh(*s, 2);
        auto& q = s->p[0];
        q.dev->stallMode = 2;
        if (ms > 0) q.dev->stalls.push_back({12, ms});
        Hang r{};
        int step = 0;
        s->event = [&](double t, Sim& m) {
            auto& e = *m.p[0].eng;
            if (step == 0 && t >= 17) {
                step = 1;
                r.faulted = e.session().state() == DeviceState::faulted && e.session().fault() == DeviceFault::stalled;
                r.open = e.session().outputOpen();
                const auto& out = m.p[0].dev->left;
                for (U f = sec(12 + ms / 1000) - m.p[0].dev->base; f < out.size(); ++f) r.after += out[f] != 0.f;
                if (r.faulted && e.restart() != OpenError::none) expect(false, "life-hang: opened again");
            }
            if (step == 1 && t >= 18.5) { step = 2; if (r.faulted) for (auto& p : m.p) p.own.recover(); }
        };
        run(*s, {0, 1});
        const auto a = analyse(*s, 0, {1}, sec(20), sec(23.5));
        r.heard = clean(a.src[0]);
        r.hash = hashOut(*s);
        std::printf("INFO life-hang %u, %.0f ms, limit %u: faulted %d, output open %d, non-zero frames after it %llu, heard after restart and Recover %d (delay %ld)\n", block, ms, limit, int(r.faulted), int(r.open), (unsigned long long)r.after, int(r.heard), a.src[0].lag);
        return r;
    };
    for (const unsigned block : {256u, 128u, 64u})
        tests["life-hang-" + std::to_string(block)] = [hangRun, block] {
            const std::string n = "life-hang " + std::to_string(block) + ": ";
            const auto off = hangRun(block, 3000, 0), on = hangRun(block, 3000, 500);
            expect(off.after > 0, n + "off, sound from before the hang is played after it (known)");
            expect(on.faulted && !on.open && on.after == 0 && on.heard, n + "on, a fault: silent until restart and Recover, then heard whole");
            const auto brief = hangRun(block, 60, 500), briefOff = hangRun(block, 60, 0), none = hangRun(block, 0, 500), noneOff = hangRun(block, 0, 0);
            expect(!brief.faulted && brief.hash == briefOff.hash && none.hash == noneOff.hash, n + "on, a short hang or none: the output is the same sample for sample");
        };
    // What each of the two does about a device that stops calling, and both together
    // (docs/LIFECYCLE_BL022.md 10). Recover 1 s after it; `fault`: the
    // device has to be opened again first.
    for (const unsigned block : {256u, 128u, 64u})
        tests["life-stall-policy-" + std::to_string(block)] = [block] {
            struct Seen { bool fault{}, open{}, recovered{}, reopened{}; U old{}, silent{}, ends{}; };
            const auto go = [block](double ms, bool skip, unsigned limit) {
                auto s = build(2);
                s->block = block;
                s->aooMs = block == 256 ? 10 : 5;
                s->seconds = 24;
                s->stallMs = limit;
                s->p[0].rec.skipStall = skip;
                s->sizes = {{block}, {block}};
                make(*s, 1);
                mesh(*s, 2);
                s->p[0].dev->stallMode = 2;
                s->p[0].dev->stalls.push_back({12, ms});
                const double back = 12 + ms / 1000;
                Seen r{};
                int step = 0;
                s->event = [&](double t, Sim& m) {
                    auto& e = *m.p[0].eng;
                    if (step == 0 && t >= back + 1) {
                        step = 1;
                        r.fault = e.session().state() == DeviceState::faulted;
                        r.open = e.session().outputOpen();
                        const auto& out = m.p[0].dev->left;
                        const U from = sec(back) - m.p[0].dev->base;
                        for (U f = from; f < from + sec(0.5) && f < out.size(); ++f) r.old += out[f] != 0.f;
                        r.silent = sec(0.5) - r.old;
                        if (!r.open) m.p[0].own.recover();
                    }
                    if (step == 1 && t >= back + 2.5) {
                        step = 2;
                        r.recovered = e.session().outputOpen();  // still, or by Recover alone
                        if (r.fault) { if (e.restart() != OpenError::none) expect(false, "life-stall-policy: opened again"); }
                    }
                    if (step == 2 && t >= back + 4) { step = 3; if (r.fault) m.p[0].own.recover(); }
                };
                run(*s, {0, 1});
                r.reopened = clean(analyse(*s, 0, {1}, sec(back + 5), sec(back + 6)).src[0]);
                r.ends = s->p[0].eng->session().outputEndCount(OutputEnd::noReadySources);
                std::printf("INFO life-stall-policy %u, %4.0f ms, skip %d, limit %3u: fault %d, still open %d, %llu ms of sound and %llu ms silent in the 500 ms after it, open after Recover alone %d, heard in the end %d\n",
                            block, ms, int(skip), limit, int(r.fault), int(r.open), (unsigned long long)(r.old / 48), (unsigned long long)(r.silent / 48), int(r.recovered), int(r.reopened));
                return r;
            };
            const std::string n = "life-stall-policy " + std::to_string(block) + ": ";
            for (const double ms : {60., 300., 2000.}) {
                const auto skip = go(ms, true, 0), limit = go(ms, false, 500), both = go(ms, true, 500);
                (void)go(ms, false, 0);  // neither: for the table
                if (ms < 500) {
                    expect(skip.open && !skip.silent && skip.recovered, n + "a short stall, skipStall: goes on, nothing silent");
                    expect(!limit.fault && both.open && !both.silent && !both.fault, n + "a short stall, both: as skipStall alone");
                } else {
                    expect(!skip.open && !skip.fault && !skip.old && skip.recovered && skip.reopened, n + "a long one, skipStall: locked, nothing old, Recover alone is enough");
                    expect(limit.fault && !limit.old && !limit.recovered && limit.reopened, n + "a long one, deviceStallMs: a fault, to be opened again and recovered");
                    expect(both.fault && !both.old && !both.recovered && both.reopened, n + "a long one, both: as deviceStallMs alone, Recover alone is not enough");
                    // As a later step, for a driver that does not come back: does not get in its way.
                    const auto later = go(ms, true, 5000);
                    expect(!later.fault && !later.open && !later.old && later.recovered && later.reopened, n + "a long one, both, the fault only after 5 s: as skipStall alone");
                }
            }
        };
    // Participant 0's device does not call for `ms` at 12 s and goes on
    // (Recovery::skipStall): on a clock that went on (mode 2), that did not (1),
    // or with every callback it missed at once (0).
    struct Short {
        unsigned block;
        double ms;
        int mode{2};
        bool skip{true};
        unsigned hold{}, n{2};
        double again{};               // and again so many seconds later
        std::vector<unsigned> sizes{};  // its callbacks (none: one block)
        bool all{};                   // adaptive, occupancy mode 5, concealment
        bool workers{};               // its workers stand still as well
        U jitterUs{};
        double loss{};
        bool recover{};               // Recover 1 s after it
        bool stop{};                  // Stop a third into it and Recover two thirds into it
        bool cut{};                   // no data for 300 ms at 15 s
        unsigned queued{};            // so many callbacks come at once first, the rest is lost
        unsigned burst{}, lead{2};    // ManualDevice::burst
        U gapUs{};                    // ManualDevice::gapUs
        unsigned times{1};            // so many stalls, 0.4 s apart
        double later{};               // one more of lastMs so many seconds after the last
        double lastMs{};              // the last of them (0: as the others)
    };
    struct ShortRun {
        U gaps{}, ends{}, silent{}, old{}, over{}, skips{}, skipped{}, otherFailed{}, late{};
        long before{}, after{};
        U logged{}, locked{}, loggedFrames{};  // interruptions in the log, those that ended locked
        bool heard{}, open{};
        double backAt{-1};  // first sound after the Recover (s)
        std::size_t hash{};
    };
    const auto shortRun = [](const Short& c) {
        auto s = build(c.n);
        s->block = c.block;
        s->aooMs = c.block == 256 ? 10 : 5;
        s->seconds = 19;
        s->lead = c.lead;
        s->sizes.assign(c.n, {c.block});
        if (!c.sizes.empty()) s->sizes[0] = c.sizes;
        if (c.block == 64 && c.sizes == std::vector<unsigned>{1024}) s->autoLead = 0;  // APR-010: with 64 a buffer of 1024 is not opened (autolead-refused); not what is looked at here
        auto& q = s->p[0];
        q.rec.supplyHoldMs = c.all ? 500 : c.hold;
        q.rec.skipStall = c.skip;
        if (c.all) {
            q.rec.conceal = s->adapt = true;
            s->occ = 5;
        }
        if (c.loss > 0) {
            q.fault = std::make_unique<FaultPlan>();
            q.fault->rules.push_back({0, 10, 19, 1, c.loss});
        }
        if (c.cut) {
            q.fault = std::make_unique<FaultPlan>();
            q.fault->rules.push_back({0, 15, 15.3, 1, 0});
        }
        std::vector<double> at;
        if (c.ms > 0) at.push_back(12);
        if (c.again > 0) at.push_back(12 + c.again);
        for (unsigned k = 1; k < c.times; ++k) at.push_back(12 + 0.4 * k);
        if (c.workers)
            for (const double t : at) q.rxStalls.push_back({t, t + c.ms / 1000}), q.txStalls.push_back({t, t + c.ms / 1000});
        make(*s, c.n - 1);
        mesh(*s, c.n);
        q.dev->stallMode = c.mode;
        q.dev->stallQueued = c.queued;
        q.dev->jitterUs = c.jitterUs;
        q.dev->burst = c.burst;
        q.dev->gapUs = c.gapUs;
        const double lastMs = c.lastMs > 0 ? c.lastMs : c.ms;
        for (const double t : at) q.dev->stalls.push_back({t, t == at.back() ? lastMs : c.ms});
        if (c.later > 0) {
            at.push_back(at.back() + c.later);
            q.dev->stalls.push_back({at.back(), lastMs});
        }
        const double back = (at.empty() ? 12 : at.back()) + lastMs / 1000;
        if (c.recover) s->event = [&, done = false](double t, Sim& m) mutable { if (!done && t >= back + 1) { done = true; m.p[0].own.recover(); } };
        if (c.stop)
            s->event = [&, step = 0](double t, Sim& m) mutable {
                if (step == 0 && t >= 12 + c.ms / 3000) { step = 1; m.p[0].eng->emergencyStop(); }
                if (step == 1 && t >= 12 + c.ms / 1500) { step = 2; m.p[0].own.recover(); }
                if (step == 2 && t >= 13) { step = 3; if (!m.p[0].eng->session().outputOpen()) m.p[0].own.recover(); }
            };
        std::vector<std::size_t> everyone;
        for (std::size_t i = 0; i < c.n; ++i) everyone.push_back(i);
        run(*s, everyone);
        ShortRun r{};
        r.gaps = q.eng->peerStats(0).gaps;
        for (int k = 1; k < int(outputEnds); ++k) r.ends += q.eng->session().outputEndCount(OutputEnd(k));
        r.open = q.eng->session().outputOpen();
        r.skips = q.eng->stats().stallSkips;
        r.skipped = q.eng->stats().stallFrames;
        r.late = q.eng->stats().rxLate;
        for (const auto& o : q.own.outages) {
            ++r.logged;
            r.locked += o.result == Outage::Result::locked;
            r.loggedFrames += o.frames;
        }
        for (auto& p : s->p) r.over += p.dev->overCeiling;
        const auto a = analyse(*s, 0, {1}, sec(10), sec(11.9)).src[0];
        r.before = a.lag;
        for (std::size_t i = 1; i < c.n; ++i) s->p[i].dev->inOffset -= q.dev->behindFrames;  // its frames after the stall are of a later time
        const auto w = others(c.n, 0);
        const auto b = analyse(*s, 0, w, sec(back + 2.5) - q.dev->behindFrames, sec(18.8) - q.dev->behindFrames);
        r.after = b.src[0].lag;
        r.heard = clean(b.src[0]);
        for (std::size_t i = 1; i < b.src.size(); ++i) r.otherFailed += !clean(b.src[i]);
        r.hash = hashOut(*s);
        // The 250 ms after it, 128 frames at a time: silent, or how old.
        const auto& out = q.dev->left;
        const U from = sec(back) - q.dev->behindFrames;
        for (U f = from; f + 128 <= std::min<U>(from + sec(0.25), out.size()); f += 128) {
            double e = 0, top = 0;
            for (U i = 0; i < 128; ++i) e += double(out[f + i]) * out[f + i];
            if (e < 1e-7) { r.silent += 128; continue; }
            if (c.n > 2) continue;  // how old: only with one other
            long best = -1;
            for (long lag = 0; lag < long(std::max(c.ms, c.lastMs) * 48) + 3000; ++lag) {
                const long long k = (long long)f - (long long)s->p[1].dev->inOffset - lag;
                double d = 0, p = 0;
                for (U i = 0; i < 128; ++i) { const double v = s->p[1].ref[U(k) + i]; d += v * out[f + i]; p += v * v; }
                if (const double cc = d / std::sqrt(e * p + 1e-30); cc > top) { top = cc; best = lag; }
            }
            if (top > 0.7 && best > a.lag + 480) r.old += 128;  // 10 ms later than before
        }
        for (U f = sec(back + 1); c.recover && f < out.size() && r.backAt < 0; ++f) if (out[f] != 0.f) r.backAt = double(f) / 48000 - back - 1;
        std::printf("INFO life-short %u, %.0f ms, mode %d, skip %d%s%s, n %u, hold %u: gaps %llu ends %llu open %d, silent %.1f old %.1f ms, delay %ld -> %ld heard %d, skipped %llu (%llu times), back %.3f\n", c.block, c.ms, c.mode, int(c.skip),
                    c.all ? ", all" : "", c.workers ? ", workers too" : "", c.n, q.rec.supplyHoldMs, (unsigned long long)r.gaps, (unsigned long long)r.ends, int(r.open), double(r.silent) / 48, double(r.old) / 48, r.before, r.after, int(r.heard),
                    (unsigned long long)r.skipped, (unsigned long long)r.skips, r.backAt);
        return r;
    };
    // Sound goes on at once. How much of it is old: until it is clear that the
    // device does not catch up (6 ms or two callbacks), and one callback more.
    // with the delay it had (the phase of the device is another one: a block).
    const auto shortJudge = [](const std::string& n, const Short& c, const ShortRun& r) {
        const long size = c.sizes.empty() ? long(c.block) : long(c.sizes[0]);
        expect(r.ends == 0 && r.open && r.gaps == 0 && r.silent == 0 && r.old <= std::max<U>(288, U(size) * 2) + U(size) + 384, n + "goes on at once, never locked, no more old sound than it takes to be sure");
        expect(r.heard && r.otherFailed == 0 && std::labs(r.after - r.before) <= std::max(long(c.block), size) + 2 && r.over == 0, n + "then heard whole, with the delay it had");
        expect(r.skips == 1 + (c.again > 0), n + "skipped once per stall");
    };
    for (const unsigned block : {256u, 128u, 64u}) {
        const std::string b = std::to_string(block);
        tests["life-short-" + b] = [shortRun, shortJudge, block, b] {
            U locked = 0, old = 0;
            for (const double ms : {30., 60., 120., 300.}) {
                const Short c{block, ms}, off{block, ms, 2, false};
                const auto x = shortRun(off);
                locked += !x.open;
                old += x.old;
                shortJudge("life-short " + b + ", " + std::to_string(int(ms)) + " ms: ", c, shortRun(c));
            }
            expect(locked >= 2 && old > 0, "life-short " + b + ": off, old sound and locks (known)");
        };
        tests["life-short-slip-" + b] = [shortRun, shortJudge, block, b] {  // the device's own clock stood still
            for (const double ms : {30., 60., 300.}) shortJudge("life-short-slip " + b + ", " + std::to_string(int(ms)) + " ms: ", {block, ms, 1}, shortRun({block, ms, 1}));
        };
        // Nothing to skip: not one sample is another.
        tests["life-short-same-" + b] = [shortRun, block, b] {
            const auto same = [&](Short c, const std::string& n) {
                c.skip = false;
                const auto off = shortRun(c);
                c.skip = true;
                const auto on = shortRun(c);
                expect(on.skips == 0 && on.hash == off.hash, "life-short-same " + b + ", " + n + ": the same output, sample for sample");
            };
            same({block, 0}, "no stall");
            same({block, 0, 2, true, 500, 2, 0, {}, true, false, 3000, 0.03}, "every option, jitter and loss");
            same({block, 0, 2, true, 0, 2, 0, {64, 448, 32, 480}}, "uneven callbacks");
            same({block, 0, 2, true, 0, 2, 0, {1024}}, "large callbacks");
        };
        // Longer than a hold may last: locked, nothing old, and a Recover is heard at once.
        tests["life-short-long-" + b] = [shortRun, block, b] {
            for (const unsigned hold : {0u, 500u})
                for (const double ms : {600., 2000.}) {
                    Short c{block, ms, 2, true, hold};
                    c.recover = true;
                    const auto on = shortRun(c);
                    const std::string n = "life-short-long " + b + ", " + std::to_string(int(ms)) + " ms, hold " + std::to_string(hold) + ": ";
                    expect(on.ends == 1 && on.old == 0 && on.silent >= sec(0.24), n + "locked by its first callback, nothing old");
                    expect(on.logged == 1 && on.locked == 1, n + "in the log as what locked it");
                    expect(on.open && on.heard && on.backAt >= 0 && on.backAt < 0.1, n + "a Recover is heard within 100 ms");
                }
        };
        // With everything else that works on the queue.
        tests["life-short-mix-" + b] = [shortRun, shortJudge, block, b] {
            const auto go = [&](const Short& c, const std::string& n) { shortJudge("life-short-mix " + b + ", " + n + ": ", c, shortRun(c)); };
            Short c{block, 60};
            c.all = true;
            go(c, "all options");
            c.again = 0.4;
            go(c, "twice");
            c = {block, 60};
            c.n = 3;
            go(c, "three participants");
            c = {block, 60};
            c.jitterUs = 2000;
            go(c, "jitter");
            c = {block, 60};
            c.sizes = {block * 2};
            go(c, "callbacks of two blocks");
            c.sizes = {block / 2};
            go(c, "callbacks of half a block");
        };
        // Devices that are not regular, or catch up slowly: never worse than off.
        tests["life-short-rough-" + b] = [shortRun, block, b] {
            const auto go = [&](Short c, const std::string& n) {
                c.skip = false;
                const auto off = shortRun(c);
                c.skip = true;
                const auto on = shortRun(c);
                expect(on.ends <= off.ends && on.gaps <= off.gaps && (!off.open || on.silent <= off.silent + 128) && (on.heard || !off.heard) && (!off.open || !on.open || on.after <= off.after + long(block) + 2) &&
                           (!on.open || on.after >= on.before - long(block) - 2), "life-short-rough " + b + ", " + n + ": no worse than without the option");
                return on;
            };
            for (const unsigned hold : {0u, 500u}) {
                const std::string h = ", hold " + std::to_string(hold);
                for (const double speed : {1.1, 1.3, 1.67, 3.}) {
                    Short c{block, block == 64 ? 15. : 24., 0, true, hold};
                    c.gapUs = U(block / 48.0 * 1000 / speed);
                    const auto r = go(c, "catches up at " + std::to_string(int(speed * 100)) + " %" + h);
                    expect(r.skips == 0, "life-short-rough " + b + ": it caught up, nothing skipped");
                }
                for (const unsigned burst : {2u, 4u}) {
                    Short c{block, 60, 2, true, hold};
                    c.burst = burst;
                    c.lead = 2 * burst;
                    (void)go(c, std::to_string(burst) + " callbacks at once, always" + h);
                }
                for (const U jitter : {3000u, 5000u}) {
                    Short c{block, 14, 0, true, hold};
                    c.jitterUs = jitter;
                    c.times = 10;
                    (void)go(c, "late now and then, jitter " + std::to_string(jitter) + h);
                }
                Short c{block, 30, 2, true, hold};
                c.times = 2;
                c.lastMs = 600;
                const auto r = shortRun(c);
                expect(!r.open && r.ends == 1 && r.old == 0, "life-short-rough " + b + h + ": the long one locks");
                // Also where short ones are left alone.
                c = {block, 600, 2, true, hold};
                c.burst = 4;
                c.lead = 8;
                const auto often = shortRun(c);
                c = {block, 9, 0, true, hold};
                c.times = 2;
                c.lastMs = 600;
                c.mode = 2;
                const auto after = shortRun(c);
                expect(!often.open && often.ends == 1 && often.old == 0 && !after.open && after.ends == 1 && after.old == 0, "life-short-rough " + b + h + ": a long one locks with callbacks in bursts, and soon after a late one");
            }
        };
        // Stopped while the device stands still: nothing from before is played.
        tests["life-short-stop-" + b] = [shortRun, block, b] {
            for (const double ms : {60., 300.}) {
                Short c{block, ms};
                c.stop = true;
                const auto on = shortRun(c);
                expect(on.old == 0 && on.open && on.heard, "life-short-stop " + b + ", " + std::to_string(int(ms)) + " ms: nothing old after the Stop, heard after a Recover");
            }
            // A stall that was left alone keeps no later one from being skipped.
            Short c{block, 9};
            c.again = 0.1;
            c.lastMs = 60;
            c.hold = 500;
            c.times = 1;
            c.later = 3;
            const auto r = shortRun(c);
            expect(r.skips == 1 && r.open, "life-short-stop " + b + ": 3 s after a stall that was left alone the next one is skipped");
        };
        // An interruption after a skip is logged as long as without one.
        tests["life-short-log-" + b] = [shortRun, block, b] {
            Short c{block, 0, 2, true, 100};
            c.cut = true;
            const auto plain = shortRun(c);
            c.ms = 200;
            const auto after = shortRun(c);
            std::printf("INFO life-short-log %s: %llu frames, after a skip %llu\n", b.c_str(), (unsigned long long)plain.loggedFrames, (unsigned long long)after.loggedFrames);
            expect(plain.logged == 1 && plain.locked == 1 && after.logged == 1 && after.locked == 1 && plain.loggedFrames >= sec(0.09) &&
                   after.loggedFrames + block >= plain.loggedFrames && after.loggedFrames <= plain.loggedFrames + block, "life-short-log " + b + ": locked after as long as without a skip before");
        };
        // The device catches up with a part of it, then with all of it, also
        // when that is more than the queue holds.
        tests["life-short-catch-" + b] = [shortRun, block, b] {
            for (const double ms : {30., 60., 100., 200.}) {
                for (const unsigned queued : {1u, 2u, 3u, 4u, 6u}) {
                    if (queued * block * 1000 / 48 + 20000 > ms * 1000) continue;
                    Short c{block, ms};
                    c.queued = queued;
                    const auto on = shortRun(c);
                    const std::string n = "life-short-catch " + b + ", " + std::to_string(int(ms)) + " ms, " + std::to_string(queued) + " at once: ";
                    expect(on.ends == 0 && on.gaps == 0 && on.heard && std::labs(on.after - on.before) <= long(block) + 2 && on.late == 0, n + "goes on, with the delay it had");
                }
                Short c{block, ms, 0, false, 500};
                const auto off = shortRun(c);
                c.skip = true;
                const auto on = shortRun(c);
                const std::string n = "life-short-catch " + b + ", " + std::to_string(int(ms)) + " ms, all at once: ";
                expect(on.open && on.heard && on.ends == 0 && on.gaps == off.gaps && on.silent <= off.silent + 128 && std::labs(on.after - off.after) <= 2 && on.skipped == 0, n + "no worse than without the option, nothing skipped for good");
            }
        };
        // The whole program stands still: AOO's queue runs out as it does without
        // the option, so this takes a hold. It is silent for less long.
        tests["life-short-workers-" + b] = [shortRun, block, b] {
            Short c{block, 60, 2, false, 500};
            c.workers = true;
            const auto off = shortRun(c);
            c.skip = true;
            const auto on = shortRun(c);
            expect(on.open && on.ends == 0 && on.heard && on.old <= off.old && (on.silent == 0 || on.silent * 2 < off.silent), "life-short-workers " + b + ": goes on by itself, never silent or less than half as long as without it");  // BL-040: at 256 neither is any more
        };
    }
    // Research, not in CTest: how that compares; callbacks of other sizes. Then B block, M mode, SKIP.
    tests["life-short-workers"] = [shortRun] {
        for (const unsigned block : {256u, 128u, 64u})
            for (const unsigned hold : {0u, 500u})
                for (const bool skip : {false, true})
                    for (const double ms : {20., 40., 60.}) {
                        Short c{block, ms, 2, skip, hold};
                        c.workers = true;
                        (void)shortRun(c);
                    }
        for (const unsigned block : {256u, 128u, 64u})
            for (const unsigned size : {block / 2 * 3, block * 2, block / 2}) {
                Short c{block, 0};
                c.sizes = {size};
                std::printf("%u: ", size);
                (void)shortRun(c);
            }
    };
    tests["life-short-sweep"] = [shortRun] {
        for (const unsigned hold : {0u, 500u})
            for (const double ms : {12., 15., 20., 30., 45., 60., 90., 120., 200., 300., 450.})
                (void)shortRun({unsigned(std::atoi(std::getenv("B"))), ms, std::atoi(std::getenv("M")), std::getenv("SKIP") != nullptr, hold});
    };
    // However long it was closed, what came meanwhile stays as no delay: at most
    // a block above what the first opening gives at any phase of the devices.
    for (const unsigned block : {256u, 128u, 64u})
        tests["life-closed-" + std::to_string(block)] = [lifeRun, block] {
            long most[2]{};
            for (int k = 0; k < 8; ++k) {
                Life c{block, block, block};
                c.reopen = false;
                c.gapUs = U(k * (block / 48.0) * 125);
                const auto r = lifeRun(c);
                for (int i = 0; i < 2; ++i) most[i] = std::max(most[i], r.side[i].quiet.lag);
            }
            const long limit = std::max(most[0], most[1]) + long(block);  // the block a start can leave on top (docs/LATENCY_B1.md)
            long first = 0;
            for (const double closed : {0., 20., 300., 1000., 2000.}) {
                const auto r = lifeRun({block, block, block, closed});
                const std::string n = "life-closed " + std::to_string(block) + ", " + std::to_string(int(closed)) + " ms: ";
                std::printf("INFO %sdelay %ld and %ld, first opening at most %ld and %ld\n", n.c_str(), r.side[0].quiet.lag, r.side[1].quiet.lag, most[0], most[1]);
                expect(clean(r.side[0].quiet) && clean(r.side[1].quiet) && r.side[0].quiet.lag <= limit && r.side[1].quiet.lag <= limit, n + "heard, at most a block above the first opening");
                const long both = r.side[0].quiet.lag + r.side[1].quiet.lag;
                if (closed == 20) first = both;
                if (closed > 20) expect(both <= first + long(block), n + "no more than after 20 ms: nothing piled up");
                expect(r.nonZeroLocked == 0 && r.over == 0, n + "silent until Recover");
                // Else it depends on the system's buffers whether that is heard (CI 51872422636).
                expect((r.discarded > 0) == (closed > 100), n + "what the peer sent meanwhile is thrown away");
            }
        };
    // The same with a DAW that changes its buffer: plugin, shared memory, body
    // and engine. The body notices by itself and opens again, locked.
    for (const unsigned block : {256u, 128u, 64u}) {
        tests["life-daw-size-" + std::to_string(block)] = [lifeRun, lifeLine, block] {
            const auto compare = [&](Life c, const std::string& n) {
                c.daw = true;
                auto same = c;
                same.before = block;
                const auto a = lifeRun(same), b = lifeRun(c);
                lifeLine(n + ", same size before", a);
                lifeLine(n + ", 1024 before", b);
                std::printf("INFO %s: body opened %u times, faults %u, return path %u frames, underruns %llu\n", n.c_str(), b.opens, b.faults, b.L, (unsigned long long)b.underruns);
                bool equal = a.slackExpired == b.slackExpired && a.txLate == b.txLate;
                for (int i = 0; i < 2; ++i) equal &= a.side[i].gaps == b.side[i].gaps && a.side[i].ends == b.side[i].ends && a.side[i].quiet.lag == b.side[i].quiet.lag;
                expect(equal, n + ": plays as with the small buffer from the start");
                expect(clean(b.side[0].quiet) && clean(b.side[1].quiet) && b.nonZeroLocked == 0 && b.over == 0, n + ": both are heard after Recover, nothing before it");
                expect(b.opens == 2 && b.faults == 1 && b.L == block && b.underruns == 0, n + ": opened again once, by the new block, no underrun");
                return b;
            };
            const std::string b = "life-daw-size " + std::to_string(block);
            // At 64 less than in life-size: the body starts at another phase, with a block (1.3 ms) less in hand.
            const auto late = compare({block, 1024, block, 100, block == 256 ? 14.0 : block == 128 ? 8.0 : 6.5}, b + ", data late");
            expect(late.side[0].gaps == 0 && late.side[0].ends == 0 && late.slackTicks > 0, b + ": late data is waited for, no interruption");
            const auto tx = compare({block, 1024, block, 100, 0, 12}, b + ", sending late");
            expect(tx.txLate > 0, b + ": blocks sent late are known to be late");
        };
        // With and without a release, for any time. The limits: what a first
        // opening of the devices alone can come to, a block that any start can
        // leave on top (docs/LATENCY_B1.md), and the bridge's block on its return.
        tests["life-daw-closed-" + std::to_string(block)] = [lifeRun, block] {
            long most = 0;
            for (int k = 0; k < 8; ++k) {
                Life c{block, block, block};
                c.reopen = false;
                c.gapUs = U(k * (block / 48.0) * 125);
                const auto r = lifeRun(c);
                most = std::max({most, r.side[0].quiet.lag, r.side[1].quiet.lag});
            }
            for (const double closed : {0., 20., 300., 2000.})
                for (const bool keep : {false, true}) {
                    Life c{block, 1024, block, closed};
                    c.daw = true;
                    c.keep = keep;
                    const auto r = lifeRun(c);
                    const std::string n = "life-daw-closed " + std::to_string(block) + ", " + std::to_string(int(closed)) + " ms" + (keep ? ", not released: " : ": ");
                    std::printf("INFO %sdelay %ld and %ld, without a DAW at most %ld; opened %u times, faults %u, underruns %llu\n", n.c_str(), r.side[0].quiet.lag, r.side[1].quiet.lag, most, r.opens, r.faults, (unsigned long long)r.underruns);
                    expect(clean(r.side[0].quiet) && clean(r.side[1].quiet) && r.side[0].quiet.lag <= most + long(2 * block) && r.side[1].quiet.lag <= most + long(block), n + "heard, nothing piled up");
                    expect(r.nonZeroLocked == 0 && r.over == 0 && r.underruns == 0 && r.L == block, n + "silent until Recover, no underrun, the return path is the new block");
                    expect(r.faults == r.opens - 1 && (keep ? r.opens >= 2 && r.opens <= 4 : r.opens == 2), n + "the body opened again by itself");
                }
        };
        // Many changes: all sizes, a rate that is refused, two within one look of
        // the body, a Recover pressed before the body is back.
        tests["life-daw-often-" + std::to_string(block)] = [block] {
            const std::string n = "life-daw-often " + std::to_string(block) + ": ";
            auto s = build(2);
            s->block = block;
            if (block == 64) s->autoLead = 0;  // APR-010: with 64 no Recover opens the output over callbacks of 1024 (autolead-refused)
            s->aooMs = block == 256 ? 10 : 5;
            s->seconds = 33.5;
            s->wakeTimes = true;
            s->sizes = {{block}, {block}};
            s->p[0].daw = std::make_unique<Daw>();
            make(*s, 1);
            mesh(*s, 2);
            struct Change { unsigned size; double rate; unsigned most; };
            const std::vector<Change> changes{{64, 48000, 0}, {1024, 48000, 0}, {128, 48000, 1024}, {480, 44100, 0}, {480, 96000, 0}, {480, 48000, 0}, {256, 48000, 0}, {block, 48000, 0}};
            std::size_t k = 0;
            double at = -1;
            bool early = false, refused = false, heard = true, last = false;
            U gaps[2]{}, before = 0;
            s->event = [&](double t, Sim& m) {
                auto& d = *m.p[0].daw;
                auto& e = *m.p[0].eng;
                if (k < changes.size() && t >= 10 + 1.5 * double(k)) {
                    const auto& c = changes[k];
                    if (k > 0 && changes[k - 1].rate != 96000) heard &= e.session().outputOpen() && e.peerStats(0).framesPlayed.load() > before + 4800;
                    d.halt(*m.p[0].dev);
                    m.p[0].dev->sizes = {333};
                    if (k % 2) d.prepare(*m.p[0].dev);  // the DAW tries another size first
                    d.halt(*m.p[0].dev);
                    m.p[0].dev->sizes = {c.size};
                    m.p[0].dev->rate = c.rate;
                    d.plugin.requestRecover();  // too early: not for the session to come
                    d.prepare(*m.p[0].dev, c.most);
                    ++k;
                    at = t + 0.7;
                }
                if (at > 0 && t >= at) {
                    at = -1;
                    early |= m.p[0].opened && e.session().outputOpen();
                    if (changes[k - 1].rate == 96000) refused = !m.p[0].opened && d.host->refusal() == br::Refusal::rate;
                    before = m.p[0].opened ? e.peerStats(0).framesPlayed.load() : 0;
                    for (auto& p : m.p) p.press();
                }
                if (!last && t >= 24.5) { last = true; for (std::size_t i = 0; i < 2; ++i) gaps[i] = m.p[i].eng->peerStats(0).gaps; }
            };
            run(*s, {0, 1});
            const auto& d = *s->p[0].daw;
            std::printf("INFO %sbody opened %u times, faults %u, underruns %llu\n", n.c_str(), d.opens, d.faults, (unsigned long long)d.region->downUnderrun.load());
            expect(!early, n + "a Recover from before the change does not open the output");
            expect(refused, n + "96 kHz is refused and said");
            expect(heard, n + "the peer is heard after every change and Recover");
            expect(d.opens == changes.size() && d.faults == d.opens - 1 && d.region->downUnderrun.load() == 0 && s->p[0].dev->overCeiling == 0, n + "opened once per change it can serve, no underrun");
            for (std::size_t i = 0; i < 2; ++i) {
                const auto a = analyse(*s, i, {1 - i}, sec(24.5), sec(32.5)).src[0];
                std::printf("INFO %sp%zu delay %ld (failed %llu/%llu)\n", n.c_str(), i, a.lag, (unsigned long long)a.failed, (unsigned long long)a.checked);
                expect(clean(a) && s->p[i].eng->peerStats(0).gaps == gaps[i] && a.lag <= long(block == 64 ? 9 : 7) * long(block), n + "p" + std::to_string(i) + " hears the original afterwards, no delay piled up");
            }
        };
    }
    // BL-055: a project at 44.1 kHz: plugin, shared memory, body and engine.
    for (const unsigned block : {256u, 128u, 64u}) {
        // Between two devices at 44.1 kHz: every sample is the original, as late in
        // frames as at 48 kHz, and the bridge costs one DAW block, on its return.
        tests["daw-rate-same-" + std::to_string(block)] = [block] {
            const std::string n = "daw-rate-same " + std::to_string(block) + ": ";
            long lag[2][2][2]{};  // [rate][daw][listener]
            for (const bool low : {false, true})
                for (const bool daw : {false, true}) {
                    auto s = build(2);
                    s->block = block;
                    s->aooMs = block == 256 ? 10 : 5;
                    s->seconds = 20;
                    s->wakeTimes = true;
                    s->openGapUs = 0;
                    s->sizes = {{block}, {block}};
                    if (daw) { s->p[0].daw = std::make_unique<Daw>(); s->p[0].daw->lateUs = 100; }
                    make(*s, 1);
                    for (auto& q : s->p) q.dev->rate = low ? 44100 : 48000;
                    mesh(*s, 2);
                    run(*s, {0, 1});
                    const std::string w = n + (low ? "44.1" : "48") + (daw ? " kHz, DAW" : " kHz, device");
                    for (std::size_t i = 0; i < 2; ++i) {
                        const auto a = analyse(*s, i, {1 - i}, sec(10), sec(17)).src[0];  // 17 s at 48 kHz are 18.5 s at 44.1
                        lag[low][daw][i] = a.lag;
                        const auto& e = *s->p[i].eng;
                        std::printf("INFO %s, p%zu delay %ld (failed %llu/%llu), gaps %llu, rate %.0f\n", w.c_str(), i, a.lag, (unsigned long long)a.failed, (unsigned long long)a.checked, (unsigned long long)e.peerStats(0).gaps, e.rate());
                        expect(clean(a) && e.peerStats(0).gaps == 0 && e.rate() == (low ? 44100 : 48000), w + ", p" + std::to_string(i) + " hears the original at that rate");
                    }
                    if (daw) expect(s->p[0].daw->opens == 1 && s->p[0].daw->faults == 0 && s->p[0].daw->region->downUnderrun.load() == 0 && s->p[0].daw->host->latencyFrames() == block, w + ": no underrun, one block on the return path");
                }
            for (int i = 0; i < 2; ++i) {
                const long more = lag[1][1][i] - lag[1][0][i];
                std::printf("INFO %sp%d: the DAW adds %ld frames at 44.1 kHz, %ld at 48 kHz\n", n.c_str(), i, more, lag[0][1][i] - lag[0][0][i]);
                expect(more <= long((i == 0 ? 2 : 1) * block) && more >= -long(block), n + "p" + std::to_string(i) + ": no more delay than the bridge's block, and one a start can leave");
            }
        };
        // Against a device at another rate, in a quiet line and in bad ones; and the
        // other way round. As rate-far, with a DAW at participant 0.
        tests["daw-rate-other-" + std::to_string(block)] = [block] {
            for (const std::string bad : {"quiet", "loss", "stall", "clocks"})
                for (const auto& [a, b] : {std::pair<double, double>{44100, 48000}, {48000, 44100}}) {
                    const double rates[2]{a, b};
                    auto s = build(2);
                    s->block = block;
                    s->aooMs = block == 256 ? 10 : 5;
                    s->noRef = true;
                    s->wakeTimes = true;
                    s->seconds = 26;
                    s->sizes = {{block}, {block}};
                    s->p[0].daw = std::make_unique<Daw>();
                    for (auto& q : s->p) {
                        q.rec.supplyHoldMs = 500;
                        q.fault = std::make_unique<FaultPlan>();
                        q.fault->lossByTime = true;
                        if (bad == "loss") q.fault->rules.push_back({0, 12.0, 18.0, 1, 0.03});
                        if (bad == "stall") { q.fault->stallAt = 12000000; q.fault->stallTo = 12045000; q.fault->apartUs = 20; }
                    }
                    make(*s, 1);
                    for (int i = 0; i < 2; ++i) {
                        s->p[i].dev->rate = rates[i];
                        if (bad == "clocks") s->p[i].dev->ppm = i ? -80 : 80;
                        // A tone of its own, silent for the first 0.1 s of every second.
                        s->p[i].dev->gen = [rate = rates[i], hz = 220.0 * (i + 1)](U k) {
                            const double t = std::fmod(double(k) / rate, 1.0) - 0.1;
                            return t < 0 ? 0.f : float(0.15 * std::sin(6.283185307179586 * hz * t));
                        };
                    }
                    mesh(*s, 2);
                    run(*s, {0, 1});
                    for (int i = 0; i < 2; ++i) {
                        const auto& out = s->p[i].dev->left;
                        const double r = rates[i], mine = block * 1000 / r, yours = block * 1000 / rates[1 - i];
                        const auto delay = [&](int at) {
                            for (U k = U(at * r + 0.1 * r); k < U(at * r + 0.3 * r) && k < out.size(); ++k)
                                if (std::fabs(out[k]) > 0.01) return double(k) * 1000 / r - at * 1000 - 100;
                            return -1.0;
                        };
                        double most = 0, top = 0;
                        for (U k = U(10.2 * r); k < U(10.9 * r); ++k) {
                            most = std::max(most, std::fabs(double(out[k]) - 2.0 * out[k - 1] + out[k - 2]));
                            top = std::max(top, std::fabs(double(out[k])));
                        }
                        const double own = 2.0 / 32768 + 0.15 * std::pow(6.283185307179586 * 220 * (2 - i) / std::min(a, b), 2);
                        const auto& e = *s->p[i].eng;
                        const auto& q = e.peerStats(0);
                        const std::string n = "daw-rate-other " + bad + " " + std::to_string(block) + ", " + (i ? "device at " : "DAW at ") + std::to_string(int(r)) + ": ";
                        const double before = delay(11), after = delay(24), played = double(q.framesPlayed) / r;
                        std::printf("INFO %stop %.3f, bend %.1f times its own, delay %.2f then %.2f ms, played %.2f s, gaps %llu, lost %llu, underruns %llu\n", n.c_str(), top, most / own, before, after, played,
                                    (unsigned long long)q.gaps, (unsigned long long)q.aooLost, (unsigned long long)s->p[0].daw->region->downUnderrun.load());
                        expect(top > 0.14 && played > 24.9 && e.session().outputOpen() && e.rate() == r, n + "heard to the end");
                        expect(most <= 2 * own, n + "no tick");
                        const double plan = mine * (P2Config{}.lead + 3) + s->aooMs + 2 * yours + (i ? 0.0 : mine) + 0.3;  // rate-far's; the bridge's return, and the body wakes up later
                        expect(before > 0 && before <= plan && after > 0 && after <= plan, n + "no more delay than its buffers");
                        expect(q.falseGaps == 0 && q.gaps == (bad == "stall" ? 1 : 0), n + "nothing interrupts it but the line");
                    }
                    const auto& d = *s->p[0].daw;
                    expect(d.opens == 1 && d.faults == 0 && d.region->downUnderrun.load() == 0 && s->p[0].dev->overCeiling + s->p[1].dev->overCeiling == 0, "daw-rate-other " + bad + " " + std::to_string(block) + ": opened once, no underrun, nothing over the ceiling");
                }
        };
    }
    // Many times, with other sizes and rates: how the last one plays.
    struct Often { unsigned block; std::vector<unsigned> sizes; std::vector<double> rates; bool both, compare{true}; };  // compare: both at one rate
    const auto oftenRun = [](const Often& c, const std::string& n) {
        auto s = build(2);
        s->block = c.block;
        s->aooMs = c.block == 256 ? 10 : 5;
        if (c.block == 64 && std::count(c.sizes.begin(), c.sizes.end(), 1024u)) s->autoLead = 0;  // APR-010: with 64 a buffer of 1024 is not opened (autolead-refused); not what is looked at here
        const double from = 10, each = 1.5;
        const double end = from + each * double(c.sizes.size());
        s->seconds = end + 12;
        s->wakeTimes = true;
        s->sizes = {{c.block}, {c.block}};
        make(*s, 1);
        mesh(*s, 2);
        std::size_t k = 0;
        double at = -1;
        U gaps[2]{}, ends[2]{};
        bool marked = false;
        s->event = [&](double t, Sim& m) {
            if (k < c.sizes.size() && t >= from + each * double(k)) {
                for (std::size_t i = 0; i < (c.both ? 2u : 1u); ++i) {
                    m.p[i].eng->close();
                    m.p[i].dev->sizes = {c.sizes[k]};
                    m.p[i].dev->rate = c.rates[k % c.rates.size()];
                    if (!m.open(i)) expect(false, n + ": opened again");
                }
                ++k;
                at = t + 0.7;
            }
            if (at > 0 && t >= at) { at = -1; for (auto& p : m.p) p.own.recover(); }
            if (!marked && t >= end + 2) {
                marked = true;
                for (std::size_t i = 0; i < 2; ++i) {
                    gaps[i] = m.p[i].eng->peerStats(0).gaps;
                    for (int j = 1; j < int(outputEnds); ++j) ends[i] += m.p[i].eng->session().outputEndCount(OutputEnd(j));
                }
            }
        };
        run(*s, {0, 1});
        for (std::size_t i = 0; i < 2; ++i) {
            const auto& e = *s->p[i].eng;
            U now = 0;
            for (int j = 1; j < int(outputEnds); ++j) now += e.session().outputEndCount(OutputEnd(j));
            const auto a = analyse(*s, i, {1 - i}, sec(end + 2), sec(end + 6)).src[0];
            const auto& p = e.peerStats(0);
            double power = 0;  // of the ident noise, whatever the rates are
            const auto& out = s->p[i].dev->left;
            for (std::size_t f = out.size() - 96000; f < out.size(); ++f) power += double(out[f]) * out[f] / 96000;
            std::printf("INFO %s: p%zu open %d stream %s delay %ld..%ld (failed %llu/%llu) gaps %llu ends %llu queue %.2f corr %.1f ppm, level %.4f\n", n.c_str(), i, int(e.session().outputOpen()), streamStateName(e.peerStream(0)), a.lag, a.lagEnd,
                        (unsigned long long)a.failed, (unsigned long long)a.checked, (unsigned long long)(p.gaps - gaps[i]), (unsigned long long)(now - ends[i]), double(p.fillSum) / 1000 / double(std::max<U>(1, p.fillN)), double(p.corrMilliPpm) / 1000, std::sqrt(power));
            expect(e.session().outputOpen() && e.peerStream(0) == StreamState::playing && p.gaps == gaps[i] && now == ends[i] && power > 1e-5 && s->p[i].dev->overCeiling == 0, n + ": p" + std::to_string(i) + " hears the other without interruption");
            if (c.compare) expect(clean(a) && a.lag <= long(c.block == 64 ? 8 : 6) * long(c.block), n + ": p" + std::to_string(i) + ", the original, no delay piled up");
        }
    };
    for (const unsigned block : {256u, 128u, 64u})
        tests["life-often-" + std::to_string(block)] = [oftenRun, block] {
            const std::string b = "life-often " + std::to_string(block);
            oftenRun({block, {64, 1024, 128, 480, 256, 1024, block}, {48000}, false}, b + " sizes");
            oftenRun({block, {64, 1024, 128, 480, 256, 1024, block}, {48000}, true}, b + " sizes, both");
            oftenRun({block, {block}, {44100}, false, false}, b + " to 44100");
            oftenRun({block, {block, block}, {44100, 48000}, false}, b + " to 44100 and back");
            oftenRun({block, {block}, {44100}, true, false}, b + " both to 44100");
        };

    // ---------------------------------------------- BL-015: stereo (docs/STEREO_BL015.md)
    // One side of listener `l` against the sources of one side each: {who, right side}.
    const auto oneSide = [](const Sim& s, std::size_t l, bool right, const std::vector<std::pair<std::size_t, bool>>& who, U from, U to) {
        const auto& x = right ? s.p[l].dev->right : s.p[l].dev->left;
        std::vector<std::vector<float>> own;
        std::vector<multimeasure::Ref> refs;
        for (const auto& [q, r] : who) {
            const auto& p = s.p[q];
            std::vector<float> v(p.ref.size());
            for (U f = 0; f < v.size(); ++f) v[f] = r ? trace::ident(p.seed + P2Config::rightSeed, f, p.amp) : p.ref[f];
            own.push_back(std::move(v));
        }
        for (std::size_t k = 0; k < own.size(); ++k) refs.push_back({own[k].data(), U(own[k].size()), (long long)s.p[who[k].first].dev->inOffset});
        multimeasure::Options o;
        o.reacquire = false;
        return multimeasure::analyse(x.data(), x.data(), x.data(), U(x.size()), refs, from, to, o);
    };
    // Not identified in any block (a search may still pick some lag of the noise).
    const auto absent = [](const PerSource& p) { return p.lag < 0 || (p.failed == p.checked && p.checked > 100); };
    // Mono, stereo, and stereo asked of a device with one input, all at once.
    // Every side of everyone is heard where it belongs and nowhere else, both
    // sides at the same frame, and as late as if all were mono.
    for (const unsigned block : {256u, 128u, 64u})
        for (const bool variable : {false, true})
            tests[std::string("stereo-mixed-") + (variable ? "variable-" : "") + std::to_string(block)] = [oneSide, absent, block, variable] {
                std::vector<long> lags[2];
                const std::string n = std::string("stereo-mixed ") + (variable ? "variable " : "") + std::to_string(block) + ": ";
                for (const bool stereo : {false, true}) {
                    auto s = build(3);
                    s->block = block;
                    s->lead = block == 256 ? 2 : block == 128 ? 3 : 4;
                    s->aooMs = block == 256 ? 10 : 5;
                    s->sizes.assign(3, {block});
                    if (variable) s->sizes.assign(3, {block, block / 2, block + block / 2});
                    if (stereo) { s->p[1].channels = s->p[2].channels = 2; s->p[1].inputs = 2; }
                    make(*s, 2);
                    mesh(*s, 3);
                    run(*s, {0, 1, 2});
                    for (std::size_t l = 0; l < 3; ++l) {
                        const auto who = others(3, l);
                        std::vector<std::pair<std::size_t, bool>> left, right;
                        for (auto q : who) { left.push_back({q, false}); right.push_back({q, stereo && q == 1}); }
                        const auto a = oneSide(*s, l, false, left, sec(10), sec(17.5)), b = oneSide(*s, l, true, right, sec(10), sec(17.5));
                        for (std::size_t k = 0; k < who.size(); ++k) {
                            const auto &x = a.src[k], &y = b.src[k];
                            lags[stereo].push_back(x.lag);
                            if (!stereo) continue;
                            const std::string at = n + "p" + std::to_string(who[k]) + " at p" + std::to_string(l) + ", ";
                            std::printf("INFO %sdelay %ld and %ld, failed %llu and %llu of %llu, gain %.4f and %.4f\n", at.c_str(), x.lag, y.lag, (unsigned long long)x.failed, (unsigned long long)y.failed, (unsigned long long)x.checked, x.gM, y.gM);
                            expect(clean(x) && clean(y) && std::fabs(x.gM - 1) < 0.02 && std::fabs(y.gM - 1) < 0.02, at + "both sides are the original");
                            expect(x.lag == y.lag && x.lagMin == y.lagMin && x.lagMax == y.lagMax, at + "both at the same frame");
                            expect(s->p[l].eng->peerChannels(unsigned(k)) == (who[k] == 0 ? 1u : 2u), at + "the stream says how many channels it has");
                        }
                        if (stereo && l != 1) {  // p1's other side
                            const auto c = oneSide(*s, l, false, {{1, true}}, sec(10), sec(17.5)).src[0], d = oneSide(*s, l, true, {{1, false}}, sec(10), sec(17.5)).src[0];
                            expect(absent(c) && absent(d), n + "nothing of a side on the other, at p" + std::to_string(l));
                        }
                        const auto& e = *s->p[l].eng;
                        U bad = e.stats().txLate + e.stats().rxLate + e.stats().rxBusy + e.stats().rxOverflow + e.stats().rxUnknown + s->p[l].dev->overCeiling + s->p[l].dev->nonFinite;
                        for (unsigned k = 0; k < 2; ++k) bad += e.peerStats(k).gaps;
                        std::printf("INFO %s%s p%zu: tx late %llu, rx late %llu busy %llu overflow %llu unknown %llu, gaps %llu %llu lost %llu %llu\n", n.c_str(), stereo ? "stereo" : "mono", l, (unsigned long long)e.stats().txLate, (unsigned long long)e.stats().rxLate, (unsigned long long)e.stats().rxBusy,
                                    (unsigned long long)e.stats().rxOverflow, (unsigned long long)e.stats().rxUnknown, (unsigned long long)e.peerStats(0).gaps, (unsigned long long)e.peerStats(1).gaps, (unsigned long long)e.peerStats(0).aooLost, (unsigned long long)e.peerStats(1).aooLost);
                        expect(bad == 0, n + (stereo ? "stereo" : "mono") + ": nothing late, lost or over the ceiling at p" + std::to_string(l));
                    }
                }
                expect(lags[0] == lags[1], n + "the delay is that of mono");
            };
    // A stereo track of a DAW: plugin, shared memory, body, engine, line, and the
    // other way round, with one of the DAW's buffer changes on the way.
    for (const unsigned block : {256u, 128u, 64u})
        tests["stereo-daw-" + std::to_string(block)] = [oneSide, absent, block] {
            const std::string n = "stereo-daw " + std::to_string(block) + ": ";
            auto s = build(2);
            s->block = block; s->lead = block == 256 ? 2 : block == 128 ? 3 : 4; s->aooMs = block == 256 ? 10 : 5;
            s->seconds = 22;
            s->sizes = {{2 * block}, {block}};
            s->p[0].daw = std::make_unique<Daw>();
            s->p[0].daw->inputs = 2;
            for (auto& q : s->p) { q.channels = 2; q.inputs = 2; }
            make(*s, 1);
            mesh(*s, 2);
            int step = 0;
            s->event = [&](double t, Sim& m) {
                if (step == 0 && t >= 10) { ++step; m.p[0].daw->release(*m.p[0].dev); m.p[0].dev->sizes = {block}; m.p[0].daw->prepare(*m.p[0].dev); }
                if (step == 1 && t >= 11) { ++step; for (auto& p : m.p) p.press(); }  // p1's output locked, too
            };
            run(*s, {0, 1});
            for (std::size_t l = 0; l < 2; ++l) {
                const auto a = oneSide(*s, l, false, {{1 - l, false}}, sec(13), sec(21)).src[0], b = oneSide(*s, l, true, {{1 - l, true}}, sec(13), sec(21)).src[0];
                const auto c = oneSide(*s, l, false, {{1 - l, true}}, sec(13), sec(21)).src[0], d = oneSide(*s, l, true, {{1 - l, false}}, sec(13), sec(21)).src[0];
                const std::string at = n + (l ? "from the DAW, " : "to the DAW, ");
                std::printf("INFO %sdelay %ld and %ld, failed %llu and %llu; sending %d, opened %u, played %llu\n", at.c_str(), a.lag, b.lag, (unsigned long long)a.failed, (unsigned long long)b.failed, int(s->p[1 - l].eng->input().enabled()), s->p[0].daw->opens, (unsigned long long)s->p[l].eng->peerStats(0).framesPlayed.load());
                expect(clean(a) && clean(b) && a.lag == b.lag, at + "both sides are the original, at the same frame");
                expect(absent(c) && absent(d), at + "nothing of a side on the other");
            }
            expect(s->p[0].daw->region->downUnderrun.load() == 0 && s->p[0].dev->overCeiling + s->p[1].dev->overCeiling == 0, n + "no underrun, nothing over the ceiling");
        };
    // Everything that can go wrong, with both sides the same sound: whatever is
    // lost, filled, held, skipped or resampled, it is the same frame for frame
    // on both sides, and what mono would have given.
    for (const unsigned block : {256u, 128u, 64u})
        tests["stereo-same-" + std::to_string(block)] = [troubleRun, troubleLine, block] {
            for (const bool all : {false, true}) {
                TroubleRun r[2];
                for (const bool stereo : {false, true})
                    r[stereo] = troubleRun(block, 2, mixes[3], 1, all, false, [stereo](Sim& s, bool made) {
                        for (auto& q : s.p) {
                            q.channels = stereo ? 2 : 1;
                            q.inputs = int(q.channels);
                            if (made) q.dev->genRight = [d = q.dev.get()](U f) { return trace::ident(d->seed, f, d->amp); };
                        }
                    });
                for (std::size_t i = 0; i < 2; ++i) {
                    const std::string n = "stereo-same " + std::to_string(block) + (all ? ", all options, p" : ", defaults and hold, p") + std::to_string(i) + ": ";
                    troubleLine(n + "mono ", r[0].side[i]);
                    troubleLine(n + "stereo ", r[1].side[i]);
                    const auto &m = *r[0].s->p[i].dev, &d = *r[1].s->p[i].dev;
                    std::size_t differ = 0;
                    for (std::size_t f = 0; f < std::min(m.left.size(), d.left.size()); ++f) differ += m.left[f] != d.left[f];
                    std::printf("INFO %s%zu frames are not those of mono; datagrams %u and %u\n", n.c_str(), differ, r[0].s->p[i].eng->rxPort().received, r[1].s->p[i].eng->rxPort().received);
                    expect(r[1].s->p[i].eng->peerChannels(0) == 2 && d.left == d.right, n + "both sides the same, frame for frame");
                    const auto &a = r[0].side[i], &b = r[1].side[i];
                    expect(a.times == b.times && a.lost == b.lost && a.played == b.played && a.silent == b.silent && a.concealed == b.concealed && a.ends == b.ends && a.lag1 == b.lag1 && differ == 0, n + "what mono gives");
                    expect(b.clean && b.counted && b.lasting == 0 && b.over == 0, n + "whole again afterwards");
                }
            }
        };
    // BL-016: one of the two hears through the better resampler, with everything
    // that can go wrong. Nothing about its stream is decided differently: what is
    // lost, held, skipped and played is the same, 7 frames later. The other one
    // hears what it would have heard, frame for frame.
    for (const unsigned block : {256u, 128u, 64u})
        tests["sinc-same-" + std::to_string(block)] = [troubleRun, troubleLine, block] {
            for (const bool all : {false, true}) {
                TroubleRun r[2];
                for (const bool sinc : {false, true})
                    r[sinc] = troubleRun(block, 2, mixes[3], 1, all, false, [sinc](Sim& s, bool) { s.p[0].sinc = sinc; });
                for (std::size_t i = 0; i < 2; ++i) {
                    const std::string n = "sinc-same " + std::to_string(block) + (all ? ", all options, p" : ", defaults and hold, p") + std::to_string(i) + ": ";
                    troubleLine(n + "off ", r[0].side[i]);
                    troubleLine(n + (i ? "off, p0 on " : "on "), r[1].side[i]);
                    const auto &m = *r[0].s->p[i].dev, &d = *r[1].s->p[i].dev;
                    const auto &a = r[0].side[i], &b = r[1].side[i];
                    if (i) expect(m.left == d.left, n + "the other one's output is the same, frame for frame");
                    else expect(m.left != d.left && b.lag1 == a.lag1 + jamroom::SincTable::delay, n + "7 frames later");
                    expect(a.times == b.times && a.lost == b.lost && a.played == b.played && a.ends == b.ends, n + "as many interruptions, as long, as much lost and played");
                    // A lost block is filled, or silent past the 10 ms, 15 frames
                    // longer: that far the better one feels it.
                    const U was = a.silent + a.concealed, is = b.silent + b.concealed;
                    expect(a.out == b.out && a.zeroed == b.zeroed && is >= was && is <= was + (all && !i ? 15 * U(b.lost + b.times) : 0), n + "no longer interruptions, and no more zeros than the 15 frames after each loss");
                    expect(b.clean && b.counted && b.lasting == 0 && b.over == 0, n + "whole again afterwards");
                }
            }
        };
    // Two different chords, or nothing on the right, with lost blocks and
    // interruptions: filled on both sides at the same frames, no step on either,
    // and a silent side stays exactly silent.
    for (const auto& [block, lead, aoo] : {std::tuple<unsigned, unsigned, int>{256, 2, 10}, {128, 3, 5}, {64, 4, 5}})
        tests["stereo-loss-" + std::to_string(block)] = [block = block, lead = lead, aoo = aoo] {
            for (const bool silent : {false, true}) {
                const auto go = [&](bool lossy, bool conceal) {
                    auto s = build(2);
                    s->block = block; s->lead = lead; s->aooMs = aoo; s->noRef = true;
                    s->sizes.assign(2, {block});
                    s->p[1].channels = 2;
                    s->p[1].inputs = 2;
                    s->p[0].rec.supplyHoldMs = 500;
                    s->p[0].rec.conceal = conceal;
                    auto f = std::make_unique<FaultPlan>();
                    f->lossByTime = true;
                    if (lossy) f->rules.push_back({0, 11.0, 14.0, 1, 0.05});
                    if (lossy) f->rules.push_back({0, 14.5, 14.54, 1, 0});
                    s->p[0].fault = std::move(f);
                    make(*s, 1);
                    const auto twoNotes = [](double a, double b, double level) {
                        return [=](U at) {
                            double v = 0;
                            for (const double hz : {a, b}) for (int h = 1; h <= 8; ++h) v += std::sin(2 * 3.14159265358979323846 * std::fmod(hz * h * double(at) / 48000, 1.0)) / (h * h);
                            return float(level * v);
                        };
                    };
                    s->p[1].dev->gen = twoNotes(110, 164.8, 0.08);
                    s->p[1].dev->genRight = silent ? std::function<float(U)>([](U) { return 0.f; }) : twoNotes(196, 246.9, 0.05);
                    mesh(*s, 2);
                    run(*s, {0, 1});
                    return s;
                };
                const auto ref = go(false, false), off = go(true, false), on = go(true, true);
                const std::string n = "stereo-loss " + std::to_string(block) + (silent ? ", right side silent: " : ": ");
                const auto &pf = off->p[0].eng->peerStats(0), &po = on->p[0].eng->peerStats(0);
                expect(po.aooLost > 10 && po.gaps > 0 && po.aooLost == pf.aooLost && po.gaps == pf.gaps && po.framesPlayed == pf.framesPlayed && po.framesZeroed == pf.framesZeroed && po.framesConcealed > 0, n + "the same blocks are lost, filled or not");
                const auto bend = [](const std::vector<float>& v, U i) { return std::fabs(double(v[i + 1]) - 2 * double(v[i]) + double(v[i - 1])); };
                for (const bool right : {false, true}) {
                    const auto side = [&](const std::unique_ptr<Sim>& s) -> const std::vector<float>& { return right ? s->p[0].dev->right : s->p[0].dev->left; };
                    const auto &x = side(ref), &y = side(off), &z = side(on);
                    double own = 0, cut = 0, filled = 0, sig = 0, errOff = 0, errOn = 0, all = 0;
                    for (U i = sec(9); i < sec(16.5); ++i) {
                        own = std::max(own, bend(x, i)); cut = std::max(cut, bend(y, i)); filled = std::max(filled, bend(z, i));
                        all = std::max(all, double(std::fabs(z[i])));
                        if (i >= sec(14.4)) continue;
                        const double a = double(y[i]) - double(x[i]), b = double(z[i]) - double(x[i]);
                        if (a != 0 || b != 0) { sig += double(x[i]) * double(x[i]); errOff += a * a; errOn += b * b; }
                    }
                    if (right && silent) {
                        double any = 0;
                        for (const auto* s : {&ref, &off, &on}) for (const float v : (*s)->p[0].dev->right) any = std::max(any, double(std::fabs(v)));
                        expect(any == 0 && all == 0, n + "not one frame of the left side on the right");
                        continue;
                    }
                    const std::string at = n + (right ? "right, " : "left, ");
                    std::printf("INFO %sbend %.5f (own %.5f, unfilled %.5f), error %.1f dB (unfilled %.1f dB)\n", at.c_str(), filled, own, cut, 10 * std::log10(errOn / sig), 10 * std::log10(errOff / sig));
                    expect(cut > 50 * own && filled * 20 < cut && filled < own + 4 * all / 64, at + "no step at either end");
                    expect(errOn * (felt() ? 2.8 : 3) < errOff, at + "nearer to what was sent than silence");
                }
                if (!silent) {
                    // Without concealment a lost frame is zero: on both sides or on none. A
                    // sample beside a hole can be zero by itself.
                    const auto &l = off->p[0].dev->left, &r = off->p[0].dev->right;
                    U one = 0, both = 0;
                    for (U i = sec(11); i < sec(14.6); ++i) {
                        const auto hole = [&](const std::vector<float>& v) { return v[i - 1] == 0 && v[i] == 0 && v[i + 1] == 0; };
                        one += hole(l) != hole(r);
                        both += hole(l) && hole(r);
                    }
                    std::printf("INFO %sframes of silence on both sides %llu, on one %llu\n", n.c_str(), (unsigned long long)both, (unsigned long long)one);
                    expect(both > 5 * block && one * 1000 < both, n + "both sides are lost at the same frames");
                }
            }
        };
    // The personal mix: the pan of a stereo participant is a balance.
    tests["stereo-balance"] = [oneSide] {
        auto s = build(3);
        s->nominal = true;
        s->p[1].channels = s->p[2].channels = 2;
        s->p[1].inputs = s->p[2].inputs = 2;
        make(*s, 2);
        mesh(*s, 3);
        int step = 0;
        s->event = [&](double t, Sim& m) {
            auto& e = *m.p[0].eng;
            const auto set = [&](CommandKind k, float v, bool muted = false) { expect(e.submitMix(++m.p[0].own.nextId, 0, k, v, muted).outcome == Outcome::accepted, "stereo-balance: accepted"); };
            if (step == 0 && t >= 10.5) { ++step; set(CommandKind::pan, 0.5f); }
            if (step == 1 && t >= 12) { ++step; set(CommandKind::pan, -1.f); set(CommandKind::gain, 0.5f); }
            if (step == 2 && t >= 13.5) { ++step; set(CommandKind::mute, 0.f, true); }
            if (step == 3 && t >= 15) { ++step; set(CommandKind::mute, 0.f, false); set(CommandKind::pan, 0.f); set(CommandKind::gain, 1.f); }
        };
        run(*s, {0, 1, 2});
        const struct { double from, left, right; const char* what; } want[]{
            {9, 1, 1, "centre"}, {11, 0.5, 1, "half to the right: less of the left side only"}, {12.5, 0.5, 0, "all to the left, gain 0.5"}, {14, 0, 0, "muted"}, {15.5, 1, 1, "back"}};
        for (const auto& w : want)
            for (const bool right : {false, true}) {
                const double gain = right ? w.right : w.left;
                const auto a = oneSide(*s, 0, right, {{1, right}, {2, right}}, sec(w.from), sec(w.from + 0.9));
                const double got = a.src[0].lag < 0 ? 0 : a.src[0].gM;
                std::printf("INFO stereo-balance: %s, %s: %.4f (other %.4f)\n", w.what, right ? "right" : "left", got, a.src[1].gM);
                expect(std::fabs(got - gain) < 0.01 && clean(a.src[1]) && std::fabs(a.src[1].gM - 1) < 0.01, std::string("stereo-balance: ") + w.what + (right ? ", right" : ", left") + "; the other participant unchanged");
            }
    };
    // A participant changes what it sends (it opens its device again), there and
    // back, while the listener goes on; all options on or none.
    tests["stereo-change"] = [oneSide, absent] {
        for (const bool all : {false, true}) {
            auto s = build(3);
            s->seconds = 26;
            s->adapt = s->perPeer = s->trim = all;
            if (all) s->occ = 5;
            for (auto& q : s->p) { q.inputs = 2; q.rec.conceal = q.rec.skipStall = all; q.rec.supplyHoldMs = all ? 500 : 0; }
            make(*s, 2);
            mesh(*s, 3);
            const std::string n = std::string("stereo-change") + (all ? ", all options: " : ": ");
            int step = 0;
            unsigned seen[3]{};
            s->event = [&](double t, Sim& m) {
                auto& q = m.p[1];
                const double at[]{10, 15};
                for (int k = 0; k < 2; ++k) {
                    if (step == 2 * k && t >= at[k]) {
                        ++step;
                        seen[k] = m.p[0].eng->peerChannels(0);
                        q.eng->setSendChannels(k == 0 ? 2 : 1);
                        expect(q.eng->restart() == OpenError::none, n + "opened again");
                    }
                    if (step == 2 * k + 1 && t >= at[k] + 0.5) { ++step; q.own.recover(); }
                }
            };
            run(*s, {0, 1, 2});
            seen[2] = s->p[0].eng->peerChannels(0);
            expect(seen[0] == 1 && seen[1] == 2 && seen[2] == 1, n + "the listener follows");
            for (std::size_t l : {std::size_t(0), std::size_t(2)}) {
                const auto a = oneSide(*s, l, true, {{1, true}, {2 - l, false}}, sec(12), sec(14.8)).src[0], b = oneSide(*s, l, false, {{1, false}, {2 - l, false}}, sec(12), sec(14.8)).src[0];
                const auto c = oneSide(*s, l, true, {{1, false}, {2 - l, false}}, sec(17), sec(25)).src[0], d = oneSide(*s, l, true, {{1, true}}, sec(17), sec(25)).src[0];
                std::printf("INFO %sp%zu: failed %llu %llu %llu\n", n.c_str(), l, (unsigned long long)a.failed, (unsigned long long)b.failed, (unsigned long long)c.failed);
                expect(clean(a) && clean(b) && a.lag == b.lag, n + "then both sides, at p" + std::to_string(l));
                expect(clean(c) && absent(d), n + "and mono on both again, at p" + std::to_string(l));
                expect(s->p[l].eng->session().outputEndCount(OutputEnd::noReadySources) == 0 && s->p[l].dev->overCeiling == 0 && s->p[l].dev->nonFinite == 0, n + "the output stayed open");
            }
            bool other = true;  // in every state participant 1 is in
            for (const auto& [from, to, right] : {std::tuple<double, double, bool>{9, 9.9, false}, {12, 14.8, true}, {17, 25, false}})
                other &= clean(oneSide(*s, 0, true, {{2, false}, {1, right}}, sec(from), sec(to)).src[0]);
            other &= s->p[0].eng->peerStats(1).gaps == 0 && s->p[2].eng->peerStats(0).gaps == 0;
            expect(other, n + "the other participant is not touched");
        }
    };
    // Stop, a lock and a leaving participant while a stereo stream is being
    // filled: silent at once on both sides, and nothing of it afterwards.
    tests["stereo-stop"] = [] {
        for (int how = 0; how < 3; ++how) {
            auto s = build(2, 1);
            for (auto& q : s->p) { q.channels = 2; q.inputs = 2; q.rec.conceal = true; q.rec.supplyHoldMs = 500; }
            s->p[2].channels = 1;
            s->p[0].fault = std::make_unique<FaultPlan>();
            s->p[0].fault->rules.push_back({0, 11.0, 11.2, 1, 0});
            s->p[0].fault->rules.push_back({0, 13.0, 13.2, 1, 0});
            make(*s, 2);
            // After the Stop the right side is silent: what is heard there would be old.
            s->p[1].dev->genRight = [](U at) { return at > sec(11.3) ? 0.f : float(0.1 * std::sin(2 * 3.14159265358979323846 * 200 * double(at % 48000) / 48000)); };
            s->p[1].dev->gen = [](U at) { return float(0.1 * std::sin(2 * 3.14159265358979323846 * 200 * double(at % 48000) / 48000)); };
            mesh(*s, 2);
            const char* const names[]{"Stop", "device fault", "participant leaves"};
            const std::string n = std::string("stereo-stop, ") + names[how] + ": ";
            U at = 0, again = 0;
            s->fine = [&](double t, Sim& m) {
                auto& e = *m.p[0].eng;
                // Stop, the peer still out: Recover while the stream is silent, then it plays and is lost again.
                if (at && how == 0 && !again && t >= 11.5) { again = m.p[0].dev->left.size(); m.p[0].own.recover(); }
                if (at || t < 11 || e.session().supplyFilledFrames() == 0) return;
                at = m.p[0].dev->left.size();
                if (how == 0) (void)e.emergencyStop();
                if (how == 1) m.p[0].dev->fail();
                if (how == 2) (void)e.removePeer(0);
            };
            run(*s, {0, 1});
            U after = 0, before = 0;
            const auto& d = *s->p[0].dev;
            for (U f = at; f < (again ? again : d.left.size()); ++f) after += d.left[f] != 0 || d.right[f] != 0;
            if (how == 0) {
                U left = 0, right = 0;
                for (U f = again; f < d.left.size(); ++f) { left += d.left[f] != 0; right += d.right[f] != 0; }
                expect(again && left > 48000 && right == 0, n + "after a Recover and another gap, nothing of what the right side was before");
            }
            for (U f = at ? at - 256 : 0; f < at; ++f) before += d.left[f] != 0 && d.right[f] != 0;
            std::printf("INFO %sfilled frames heard before %llu, frames not silent after %llu\n", n.c_str(), (unsigned long long)before, (unsigned long long)after);
            expect(at && before > 100 && after == 0, n + "both sides silent at once, until a Recover");
        }
    };
    // One datagram for each block, as in mono: the receiver's rules count them.
    tests["stereo-load"] = [] {
        for (const unsigned block : {256u, 128u, 64u}) {
            double rate[2]{};
            unsigned count[2]{};
            for (const bool stereo : {false, true}) {
                auto s = build(2);
                s->block = block; s->lead = block == 256 ? 2 : block == 128 ? 3 : 4; s->aooMs = block == 256 ? 10 : 5; s->noRef = true;
                s->sizes.assign(2, {block});
                for (auto& q : s->p) { q.channels = stereo ? 2 : 1; q.inputs = int(q.channels); }
                make(*s, 1);
                mesh(*s, 2);
                run(*s, {0, 1});
                const auto& e = *s->p[0].eng;
                rate[stereo] = double(e.txPort().sentBytes + 28 * U(e.txPort().sent)) * 8 / s->seconds / 1e6;  // with IP and UDP headers
                count[stereo] = e.txPort().sent;
            }
            std::printf("INFO stereo-load %u: to one peer %.3f Mbit/s mono, %.3f stereo; datagrams %u and %u\n", block, rate[0], rate[1], count[0], count[1]);
            expect(count[1] <= count[0] + 4 && count[0] <= count[1] + 4 && rate[1] < 2 * rate[0], "stereo-load " + std::to_string(block) + ": as many datagrams as mono");
        }
    };

    std::vector<std::string> names;
    for (int i = 1; i < argc; ++i) names.push_back(argv[i]);
    if (names.empty()) for (auto& [k, v] : tests) names.push_back(k);
    for (auto& n : names) {
        auto it = tests.find(n);
        if (it == tests.end()) { std::printf("unknown scenario %s\n", n.c_str()); return 2; }
        std::fprintf(stderr, "SCENARIO %s\n", n.c_str());
        it->second();
    }
    std::printf("SUMMARY failures=%d\n", failures);
    return failures ? 1 : 0;
}
