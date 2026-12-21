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
#include "WinCrash.hpp"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <string>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
using U = std::uint64_t;

static U vnow = 1000000000;  // virtual microseconds
static U g_t0 = 0;           // test origin (global frame 0)
static U vclock(void*) noexcept { return vnow; }
static void vsleep(void*, U, Wake) {}

// ------------------------------------------------------------ manual device

class ManualDevice final : public DeviceBackend {
public:
    std::vector<unsigned> sizes{256};
    U seed{};
    float amp{0.05f};
    U origin{};
    std::vector<float> left, right;  // as handed to the "driver", device frame index
    U overCeiling{}, nonFinite{};

    std::vector<std::string> outputs() override { return {"manual"}; }
    bool open(const DeviceRequest& r, Negotiated& a) override {
        unsigned cap = 0;
        for (auto n : sizes) cap = std::max(cap, n);
        a = {48000, int(cap), 2, true, r.inputs == 0};
        a.inputs = r.inputs;
        a.exactInputs = true;
        return true;
    }
    bool start(DeviceSink& s) override {
        sink_ = &s;
        unsigned cap = 0;
        for (auto n : sizes) cap = std::max(cap, n);
        s.started(48000, int(cap));
        j_ = pos_ = 0;
        origin = vnow;
        // Output and input frames on the global axis: a reopened device
        // continues where the global clock is, not at its old position.
        originFrame_ = U(double(vnow - g_t0) * 48000.0 / 1e6);
        if (!started_) inOffset = originFrame_;
        else inFrame_ = originFrame_ - inOffset;
        started_ = true;
        return true;
    }
    void stop() override {}
    void close() override { sink_ = nullptr; }
    U next() const { return sink_ ? origin + U(double(pos_) * 1e6 / 48000.0) : ~U(0); }
    void tick() {
        const U globalFrame = originFrame_ + pos_;
        const unsigned n = sizes[j_ % sizes.size()];
        float in[maxFrames], l[maxFrames], r[maxFrames];
        for (unsigned i = 0; i < n; ++i) in[i] = trace::ident(seed, inFrame_ + i, amp);
        inFrame_ += n;
        const float* ins[]{in};
        sink_->capture(ins, 1, int(n));
        for (unsigned i = 0; i < n; ++i) l[i] = r[i] = 7.f;
        float* outs[]{l, r};
        sink_->render(outs, 2, int(n));
        if (left.size() < globalFrame) { left.resize(globalFrame, 0.f); right.resize(globalFrame, 0.f); }
        left.resize(globalFrame);
        right.resize(globalFrame);
        for (unsigned i = 0; i < n; ++i) {
            if (!std::isfinite(l[i]) || !std::isfinite(r[i])) ++nonFinite;
            if (std::fabs(l[i]) > 0.5f || std::fabs(r[i]) > 0.5f) ++overCeiling;
            left.push_back(l[i]);
            right.push_back(r[i]);
        }
        pos_ += n;
        ++j_;
    }
    U inOffset{};  // global frame of input frame 0

private:
    DeviceSink* sink_{};
    U j_{}, pos_{}, inFrame_{}, originFrame_{};
    bool started_{};
};

// ----------------------------------------------------------------- harness

struct Owner {
    P2Engine* e{};
    U nextId{1000};
    U recoverId{};
    bool applied{};
    std::vector<Result> results;
    void tick() {
        e->heartbeat();
        Result r{};
        while (e->poll(r)) {
            results.push_back(r);
            if (r.command.kind == CommandKind::recover && r.command.id == recoverId && r.outcome == Outcome::applied)
                applied = e->enableSend();
        }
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
    static double t(U now) { return double(now - g_t0) / 1e6; }
    bool on(const Rule& r, unsigned slot, U now) const {
        return r.slot == slot && t(now) >= r.from && t(now) < r.to && (!r.who || (eng && eng->peerWho(slot) == r.who));
    }
    static int verdict(void* d, unsigned slot, U now) {
        auto& p = *static_cast<FaultPlan*>(d);
        for (const auto& r : p.rules)
            if (p.on(r, slot, now)) {
                if (r.loss <= 0) return r.mode;
                U z = ++p.n * 0x9E3779B97F4A7C15ull;  // splitmix64
                z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
                z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
                return double((z ^ (z >> 31)) % 1000000) < r.loss * 1e6 ? 1 : 0;
            }
        return 0;
    }
    static bool release(void* d, unsigned slot, U now) {
        const auto& p = *static_cast<FaultPlan*>(d);
        for (const auto& r : p.rules)
            if (r.mode == 2 && p.on(r, slot, now)) return false;
        return true;
    }
};

struct Part {
    std::unique_ptr<ManualDevice> dev;
    std::unique_ptr<P2Engine> eng;
    P2Config::Recovery rec{};            // 4.5.5e recovery settings of this participant
    std::unique_ptr<FaultPlan> fault;    // 4.5.5e faults at this listener (set before make)
    std::unique_ptr<trace::Trace> tr;    // 4.5.5e per-callback play mask (set `traced` before make)
    bool traced{};
    Owner own;
    U seed{};
    float amp{0.05f};
    bool opened{};
    double recoverAt{8};
    std::vector<float> ref;  // identification signal by its own input frame index
};

struct Sim;
using Event = std::function<void(double t, Sim&)>;

struct Sim {
    std::vector<Part> p;
    U t0{};
    double seconds{18};
    Event event;
    bool nominal{false};
    unsigned lead{2};
    int aooMs{10};
    std::vector<std::vector<unsigned>> sizes;  // per participant (empty: 256)

    double now() const { return double(vnow - t0) / 1e6; }
    U frame() const { return U(double(vnow - t0) * 48000.0 / 1e6); }
    bool open(std::size_t i) {
        auto& q = p[i];
        DeviceRequest r{"manual", 48000, 0, 0, 1, 0, ""};
        if (q.eng->open(r) != OpenError::none) return false;
        q.opened = true;
        return true;
    }
};

static std::unique_ptr<Sim> build(unsigned n, unsigned extra = 0) {
    auto s = std::make_unique<Sim>();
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
        c.input = InputSource::device;
        c.seed = q.seed;
        c.amp = q.amp;
        c.lead = s.lead;
        c.aooBufferMs = s.aooMs;
        c.nominalTags = s.nominal;
        c.peers = slots;
        c.recovery = q.rec;
        // Policy comparison only (docs/CLOCK_455F.md); unset in CTest: the defaults.
        //   A: 4.5.5d (no reset, hold 1, no ramp, AOO resend 5); B: 4.5.5e
        //   (reset at the first playable tick, hold, ramp, resend 5); C: 4.5.5f.
        if (const char* e = std::getenv("MDEV_POLICY")) {
            if (*e == 'A') { c.recovery.resetOnArrival = false; c.recovery.resetOnResume = false; c.recovery.resyncBlocks = 1; c.recovery.rampFrames = 0; c.aooResendLimit = 5; }
            if (*e == 'B') { c.recovery.resetOnArrival = false; c.aooResendLimit = 5; }
        }
        if (const char* e = std::getenv("MDEV_RESEND")) c.aooResendLimit = std::atoi(e);
        q.eng = std::make_unique<P2Engine>(*q.dev, c, MonotonicClock{nullptr, vclock}, Sleeper{nullptr, vsleep});
        q.own.e = q.eng.get();
        if (q.fault) q.fault->eng = q.eng.get();
        if (q.fault) q.eng->setRxFault({q.fault.get(), &FaultPlan::verdict, &FaultPlan::release});
        if (q.traced) {
            q.tr = std::make_unique<trace::Trace>();
            q.tr->reserve(s.seconds + 2, 64);
            q.eng->setTrace(q.tr.get());
        }
    }
}

// Full mesh among the first n participants.
static void mesh(Sim& s, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        for (unsigned j = 0; j < n; ++j)
            if (i != j && s.p[i].eng->addPeer(*s.p[j].eng, j + 1) < 0) { std::printf("setup addPeer failed\n"); std::exit(2); }
}

static void run(Sim& s, std::vector<std::size_t> openNow) {
    vnow = 1000000000;
    s.t0 = g_t0 = vnow;
    U nextOwner = vnow;
    const U end = s.t0 + U(s.seconds * 1e6);
    std::size_t opened = 0;
    while (vnow < end) {
        // Devices start at different phases (667 us apart), inside the loop.
        while (opened < openNow.size() && vnow >= s.t0 + 667 * opened) {
            if (!s.open(openNow[opened])) { std::printf("open failed\n"); std::exit(2); }
            ++opened;
        }
        for (auto& q : s.p)
            while (q.dev->next() <= vnow) q.dev->tick();
        for (auto& q : s.p) q.eng->txStep();
        for (auto& q : s.p) while (q.eng->rxStep() == 0) {}
        if (vnow >= nextOwner) {
            nextOwner += 10000;
            const double t = s.now();
            for (auto& q : s.p) {
                if (!q.opened) continue;
                q.own.tick();
                q.eng->service();
                q.eng->reap();
                if (q.recoverAt >= 0 && t >= q.recoverAt) { q.own.recover(); q.recoverAt = -1; }
            }
            if (s.event) s.event(t, s);
        }
        vnow += 50;
    }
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
static Analysis analyse(const Sim& s, std::size_t listener, const std::vector<std::size_t>& who, U from, U to, U searchAt = 0) {
    const auto& L = s.p[listener].dev->left;
    const auto& R = s.p[listener].dev->right;
    std::vector<float> mono(L.size());
    for (std::size_t i = 0; i < L.size(); ++i) mono[i] = 0.5f * (L[i] + R[i]);
    std::vector<multimeasure::Ref> refs;
    for (auto q : who) refs.push_back({s.p[q].ref.data(), U(s.p[q].ref.size()), (long long)s.p[q].dev->inOffset});
    multimeasure::Options o;
    o.searchAt = searchAt;
    o.reacquire = false;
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
    for (const char* v : {"MDEV_POLICY", "MDEV_RESEND", "MDEV_RAMP", "MDEV_RESYNC", "MDEV_RESET"})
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
                else if (pl == 1) {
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

// Shared verdict of an outage that one or more (not all) participants suffer.
static void expectOutage(const GapCase& c, const GapResult& r) {
    const std::string n = c.name + ": ";
    const double blockMs = 256 / 48.0;
    expect(r.othersFailed == 0, n + "the participants without the fault played and identified in every block (independent streams; "
                                    "blocks beside a concealed tail counted apart)");
    expect(r.silencedDuring == 0 && r.open && r.over == 0, n + "no output lock, output within the ceiling");
    expect(r.recoverMs > -1e9 && r.postFailed == 0 && r.preFailed == 0 && r.lagShift <= 2 && r.lagFreshShift <= 2,
           n + "the faulted stream returns and stays identified, its delay not grown (<= +2 frames: no stale or old PCM)");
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
        const auto a = analyse(*s, 0, who, sec(10), sec(17.5));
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
                (void)e.session().submit(cmd);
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
        expectOutage(c, gapRun(c));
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
            double worst = 0, zeroWorst = 0;
            for (U i = 0; i < 256; ++i) {
                const double want = on ? last * (1.0 - double(i + 1) / 256.0) : 0.0;
                worst = std::max(worst, std::fabs(res(lastPlayed + 1 + i) - want));
            }
            for (U i = 256; i < 2000; ++i) zeroWorst = std::max(zeroWorst, std::fabs(res(lastPlayed + 1 + i)));
            const double step = std::fabs(res(lastPlayed + 1) - last);
            std::printf("INFO conceal-shape conceal=%d: gap at %.4f s, last sample %.5f, step at gap %.5f, worst deviation %.2g, "
                        "largest |x| 256..2000 frames into the gap %.2g, concealed %llu\n",
                        on, double(lastPlayed + 1) / 48000, last, step, worst, zeroWorst,
                        (unsigned long long)s->p[0].eng->peerStats(1).framesConcealed.load());
            // tolerance: PCM16 transport of both participants (2 x 2^-15) plus the held sample's own rounding
            expect(lastPlayed > sec(11) && worst < 5e-4 && zeroWorst < 1e-4 && (on ? step < 1e-3 : true),
                   std::string("conceal-shape: ") + (on ? "hold-and-fade from the last played sample to 0 over 256 frames, then 0"
                                                       : "off: the gap is 0 from its first frame"));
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
