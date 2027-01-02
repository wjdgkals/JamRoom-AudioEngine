// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5c CP5: deterministic virtual-time test of P2Engine behind the
// reused DeviceSession. One thread, scripted virtual time, real AOO and
// loopback UDP (127.0.0.1). No audio device is opened, nothing is played.
//
//   vdev [scenario ...]    (no argument: every scenario)
//
// A ManualDevice (DeviceBackend) calls capture+render synchronously at
// scripted times with scripted callback sizes, clock rate and lateness. Both
// engines' TX and RX steps run between callbacks. A->B and B->A are checked
// by matching each receiver's device output against the sender's
// identification input (lag search, NMSE per block).
#include "P2Engine.hpp"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
using U = std::uint64_t;

static U vnow = 1000000000;  // virtual microseconds
static U vclock(void*) noexcept { return vnow; }
static void vsleep(void*, U, Wake) {}  // workers are not threads here

// ------------------------------------------------------------ manual device

struct Late {  // callback j enters `us` late; catchUp: the next callbacks return to schedule
    U callback;
    U us;
    bool catchUp;
};

class ManualDevice final : public DeviceBackend {
public:
    std::vector<unsigned> sizes{256};
    double ppm{0};
    U seed{1001};
    float amp{0.1f};
    std::vector<Late> late;
    U origin{};
    std::vector<float> out;  // (L+R)/2 as handed to the "driver"
    U overCeiling{}, nonFinite{}, nonZeroLocked{};
    bool faultNext{};
    DeviceFault faultKind{DeviceFault::disconnected};

    std::vector<std::string> outputs() override { return {"manual"}; }
    bool open(const DeviceRequest& r, Negotiated& a) override {
        unsigned cap = 0;
        for (auto n : sizes) cap = std::max(cap, n);
        a = {48000, int(cap), 2, true, r.inputs == 0};
        a.inputs = r.inputs;
        a.exactInputs = true;
        inputs_ = r.inputs;
        return true;
    }
    bool start(DeviceSink& s) override {
        sink_ = &s;
        unsigned cap = 0;
        for (auto n : sizes) cap = std::max(cap, n);
        s.started(48000, int(cap));
        j_ = 0;
        pos_ = 0;
        slip_ = 0;
        origin = vnow;
        return true;
    }
    void stop() override {}
    void close() override { sink_ = nullptr; }

    // Next callback entry time (virtual us), ~0 if not running.
    U next() const {
        if (!sink_) return ~U(0);
        const double t = double(pos_) * 1e6 / (48000.0 * (1 + ppm * 1e-6));
        U at = origin + U(t) + slip_;
        for (const auto& l : late) if (l.callback == j_) at += l.us;
        return at;
    }
    void tick() {
        const unsigned n = sizes[j_ % sizes.size()];
        for (const auto& l : late) if (l.callback == j_ && !l.catchUp) slip_ += l.us;  // schedule shifts for good
        if (faultNext) { faultNext = false; sink_->fault(faultKind); }
        float inL[maxFrames], outL[maxFrames], outR[maxFrames];
        if (inputs_) {
            for (unsigned i = 0; i < n; ++i) inL[i] = trace::ident(seed, inFrame_ + i, amp);
            inFrame_ += n;
            const float* ins[]{inL};
            sink_->capture(ins, 1, int(n));
        }
        for (unsigned i = 0; i < n; ++i) outL[i] = outR[i] = 7.f;
        float* outs[]{outL, outR};
        sink_->render(outs, 2, int(n));
        for (unsigned i = 0; i < n; ++i) {
            const float y = 0.5f * (outL[i] + outR[i]);
            if (!std::isfinite(y)) ++nonFinite;
            if (std::fabs(outL[i]) > 0.5f || std::fabs(outR[i]) > 0.5f) ++overCeiling;
            out.push_back(y);
        }
        pos_ += n;
        ++j_;
    }
    U frames() const { return pos_; }

private:
    DeviceSink* sink_{};
    int inputs_{};
    U j_{}, pos_{}, slip_{}, inFrame_{};
};

// ----------------------------------------------------------------- scenario

struct Side {
    std::vector<unsigned> sizes{256};
    double ppm{0};
    std::vector<Late> late;
    InputSource input{InputSource::device};
    float amp{0.1f};
    unsigned lead{2};
    bool nominalTags{false};
    int aooMs{10};
    unsigned resync{2};  // 4.5.5e P2Config::recovery.resyncBlocks (1: play from the first playable tick, as 4.5.5d)
    bool resetOnResume{true};  // 4.5.5e P2Config::recovery.resetOnResume (false: as 4.5.5d)
};
struct Script {
    std::string name;
    Side a, b;
    U offsetUs{2667};  // B's device starts half a 256-frame period later
    bool autoLead{true};  // P2Config::autoLead
    double seconds{18};
    std::function<void(double t, P2Engine& a, P2Engine& b, ManualDevice& da, ManualDevice& db)> event;
    std::function<void(ManualDevice& da, ManualDevice& db)> post;
};

static Script mk(const char* n) { Script s; s.name = n; return s; }

struct Match {
    long lag{-1};
    double worst{1};      // worst NMSE at the lag (sample-exact transport: < 1e-3)
    double minCorr{0};    // lowest normalized correlation per block
    U checked{}, failed{}, inexact{};
    long lagMin{-1}, lagMax{-1}, lagEnd{-1};
};
static double block(const std::vector<float>& out, U seed, float amp, U f0, long lag, double& corr) {
    double e = 0, p = 0, q = 0, c = 0;
    for (U i = 0; i < 256; ++i) {
        const double x = trace::ident(seed, f0 + i - U(lag), amp), y = out[f0 + i];
        e += (x - y) * (x - y);
        p += x * x;
        q += y * y;
        c += x * y;
    }
    corr = p > 0 && q > 0 ? c / std::sqrt(p * q) : 0;
    return p > 0 ? e / p : 1;
}
// Lag: best correlation (>= 0.8) over 2048 frames at `from` (0..400 ms). Then every
// 256-frame block is identified at the best lag within +-2 frames of the
// previous block's (tracking: AOO's dynamic resampling moves the delay by
// fractions of a frame, and by whole frames over seconds when the two device
// rates differ). Identified: correlation >= 0.8 (linear interpolation at half
// a frame gives sqrt(0.75) = 0.866 for this signal). Sample-exact: NMSE < 1e-3
// at the tracked lag (reported, required only where tags are exact).
static Match match(const std::vector<float>& out, U seed, float amp, U from, U to) {
    Match m{};
    if (out.size() < to) to = out.size();
    double best = 0.8;  // same bound as per block (half-frame interpolation: 0.866)
    for (long lag = 0; lag < 19200 && from > U(lag); ++lag) {
        double c = 0, p = 0, q = 0;
        for (U i = 0; i < 2048; ++i) {
            const double x = trace::ident(seed, from + i - U(lag), amp), y = out[from + i];
            c += x * y; p += x * x; q += y * y;
        }
        const double r = p > 0 && q > 0 ? c / std::sqrt(p * q) : 0;
        if (r > best) { best = r; m.lag = lag; }
    }
    if (m.lag < 0) return m;
    m.worst = 0;
    m.minCorr = 1;
    m.lagMin = m.lagMax = m.lag;
    long lag = m.lag;
    for (U f0 = from; f0 + 256 <= to; f0 += 256) {
        double bc = -2, br = 1;
        long bl = lag;
        for (long d = -2; d <= 2; ++d) {
            if (f0 < U(lag + d) || lag + d < 0) continue;
            double corr = 0;
            const double r = block(out, seed, amp, f0, lag + d, corr);
            if (corr > bc) { bc = corr; br = r; bl = lag + d; }
        }
        if (bc >= 0.8) lag = bl;  // follow only an identified block
        m.lagMin = std::min(m.lagMin, lag);
        m.lagMax = std::max(m.lagMax, lag);
        m.worst = std::max(m.worst, br);
        m.minCorr = std::min(m.minCorr, bc);
        m.failed += bc < 0.8;
        m.inexact += br >= 1e-3;
        ++m.checked;
    }
    m.lagEnd = lag;
    return m;
}

struct Run {
    Match ab, ba;
    U genA{}, genB{};
    P2Stats* sa{};
    U missA{}, missB{}, rxLateA{}, rxLateB{}, txLateA{}, txLateB{}, stepsA{}, stepsB{}, skippedA{}, skippedB{};
    double rateA{}, rateB{};
    U overCeiling{}, nonFinite{};
    std::size_t hash{};
    bool recoveredA{}, recoveredB{};
    U lockedNonZeroA{};  // output frames != 0 while A was known locked (after restart, before Recover)
    DeviceState stateA{};
    U rxPlayingA{}, rxTicksA{}, handedA{};
};

struct Owner {
    P2Engine& e;
    U id{};
    bool applied{}, pending{};
    void tick() {
        e.heartbeat();
        Result r{};
        while (e.poll(r))
            if (r.command.id == id && r.outcome == Outcome::applied) { applied = e.enableSend(); pending = false; }
    }
    void recover() {
        ++id;
        applied = false;
        pending = e.submitRecover(id).outcome == Outcome::accepted;
    }
};

static Run simulate(const Script& sc, bool verbose) {
    vnow = 1000000000;
    ManualDevice da, db;
    da.sizes = sc.a.sizes; da.ppm = sc.a.ppm; da.late = sc.a.late; da.seed = 1001; da.amp = sc.a.amp;
    db.sizes = sc.b.sizes; db.ppm = sc.b.ppm; db.late = sc.b.late; db.seed = 2002; db.amp = sc.b.amp;
    P2Config ca{}, cb{};
    ca.input = sc.a.input; ca.seed = 1001; ca.amp = sc.a.amp; ca.lead = sc.a.lead; ca.nominalTags = sc.a.nominalTags; ca.aooBufferMs = sc.a.aooMs;
    cb.input = sc.b.input; cb.seed = 2002; cb.amp = sc.b.amp; cb.lead = sc.b.lead; cb.nominalTags = sc.b.nominalTags; cb.aooBufferMs = sc.b.aooMs;
    ca.autoLead = cb.autoLead = sc.autoLead;
    ca.recovery.resyncBlocks = sc.a.resync; cb.recovery.resyncBlocks = sc.b.resync;
    ca.recovery.resetOnResume = sc.a.resetOnResume; cb.recovery.resetOnResume = sc.b.resetOnResume;
    P2Engine a(da, ca, {nullptr, vclock}, {nullptr, vsleep});
    P2Engine b(db, cb, {nullptr, vclock}, {nullptr, vsleep});
    Run o{};
    if (!a.connect(b) || !b.connect(a)) { std::printf("setup connect failed\n"); std::exit(2); }
    DeviceRequest ra{"manual", 48000, 0, 0, sc.a.input == InputSource::device ? 1 : 0, 0, ""};
    DeviceRequest rb{"manual", 48000, 0, 0, sc.b.input == InputSource::device ? 1 : 0, 0, ""};
    if (a.open(ra) != OpenError::none) { std::printf("open A failed\n"); std::exit(2); }
    vnow += sc.offsetUs;
    if (b.open(rb) != OpenError::none) { std::printf("open B failed\n"); std::exit(2); }
    const U t0 = vnow;
    Owner oa{a}, ob{b};
    bool recovered = false;
    U nextOwner = vnow;
    const U end = t0 + U(sc.seconds * 1e6);
    double lastEvent = -1;
    while (vnow < end) {
        // Device callbacks due now.
        while (da.next() <= vnow) da.tick();
        while (db.next() <= vnow) db.tick();
        a.txStep(); b.txStep();
        while (a.rxStep() == 0) {}
        while (b.rxStep() == 0) {}
        if (vnow >= nextOwner) {
            oa.tick(); ob.tick();
            a.service(); b.service();
            nextOwner += 10000;
            const double t = double(vnow - t0) / 1e6;
            if (!recovered && t >= 8) { oa.recover(); ob.recover(); recovered = true; }
            if (sc.event && t > lastEvent) { sc.event(t, a, b, da, db); lastEvent = t; }
        }
        vnow += 50;
    }
    o.recoveredA = oa.applied; o.recoveredB = ob.applied;
    if (sc.post) sc.post(da, db);
    if (const char* d = std::getenv("VDEV_DUMP")) {
        std::FILE* f = std::fopen((std::string(d) + "/" + sc.name + ".b.f32").c_str(), "wb");
        if (f) { std::fwrite(db.out.data(), 4, db.out.size(), f); std::fclose(f); }
        f = std::fopen((std::string(d) + "/" + sc.name + ".a.f32").c_str(), "wb");
        if (f) { std::fwrite(da.out.data(), 4, da.out.size(), f); std::fclose(f); }
    }
    const U from = 10 * 48000, to = U((sc.seconds - 0.5) * 48000);
    o.ab = match(db.out, 1001, sc.a.amp, from, to);
    o.ba = match(da.out, 2002, sc.b.amp, from, to);
    const auto& A = a.stats();
    const auto& B = b.stats();
    o.missA = A.framesMissing; o.missB = B.framesMissing;
    o.rxLateA = A.rxLate; o.rxLateB = B.rxLate; o.txLateA = A.txLate; o.txLateB = B.txLate;
    o.stepsA = a.rxClock().steps(); o.stepsB = b.rxClock().steps();
    o.skippedA = a.rxClock().skipped(); o.skippedB = b.rxClock().skipped();
    o.rateA = a.rxClock().rate(); o.rateB = b.rxClock().rate();
    o.overCeiling = da.overCeiling + db.overCeiling;
    o.nonFinite = da.nonFinite + db.nonFinite;
    o.genA = a.generation(); o.genB = b.generation();
    o.stateA = a.session().state();
    o.rxPlayingA = A.rxPlaying; o.rxTicksA = A.rxTicks; o.handedA = a.session().handedOff();
    std::size_t h = 0;
    for (float v : db.out) h = h * 1000003u ^ std::hash<float>{}(v);
    for (float v : da.out) h = h * 1000003u ^ std::hash<float>{}(v);
    o.hash = h;
    if (verbose && std::getenv("VDEV_DEBUG"))
        for (P2Engine* e : {&a, &b})
            std::printf("DEBUGENG %c handed=%llu silenced=%llu state=%d fault=%d present=%llu missing=%llu notReady=%llu partial=%llu rxPlaying=%llu rxTicks=%llu txBlocks=%llu txZero=%llu txLate=%llu\n",
                e == &a ? 'A' : 'B', (unsigned long long)e->session().handedOff(), (unsigned long long)e->session().silenced(),
                int(e->session().state()), int(e->session().fault()), (unsigned long long)e->stats().framesPresent.load(),
                (unsigned long long)e->stats().framesMissing.load(), (unsigned long long)e->stats().notReady.load(),
                (unsigned long long)e->stats().partial.load(), (unsigned long long)e->stats().rxPlaying.load(),
                (unsigned long long)e->stats().rxTicks.load(), (unsigned long long)e->stats().txBlocks.load(),
                (unsigned long long)e->stats().txZero.load(), (unsigned long long)e->stats().txLate.load());
    if (verbose && std::getenv("VDEV_DEBUG")) {
        U nz=0; float pk=0; for (float v: db.out) { nz += v!=0.f; pk=std::max(pk,std::fabs(v)); }
        std::printf("DEBUG b_out=%zu nonzero=%llu peak=%g rxPlayingB=%llu rxTicksB=%llu txBlocksA=%llu udpA=%u/%u udpB=%u/%u present=%llu\n", db.out.size(), (unsigned long long)nz, pk,
            (unsigned long long)B.rxPlaying.load(), (unsigned long long)B.rxTicks.load(), (unsigned long long)A.txBlocks.load(), a.txPort().sent, a.rxPort().received, b.txPort().sent, b.rxPort().received, (unsigned long long)B.framesPresent.load());
    }
    if (verbose)
        std::printf("RESULT %s ab_lag_ms=%.3f ab_nmse_worst=%.3g ab_corr_min=%.3f ab_checked=%llu ab_failed=%llu ab_inexact=%llu ab_lag_range=%ld..%ld ba_lag_ms=%.3f ba_nmse_worst=%.3g "
                    "ba_corr_min=%.3f ba_checked=%llu ba_failed=%llu ba_inexact=%llu ba_lag_range=%ld..%ld missA=%llu missB=%llu rx_lateA=%llu rx_lateB=%llu tx_lateA=%llu "
                    "tx_lateB=%llu tx_zeroA=%llu stepsA=%llu skippedA=%llu rateA_ppm=%.2f rateB_ppm=%.2f genA=%llu "
                    "over=%llu nonfinite=%llu wake_late_maxA_us=%llu cb=%llu..%llu hash=%zx\n",
                    sc.name.c_str(), o.ab.lag / 48.0, o.ab.worst, o.ab.minCorr, (unsigned long long)o.ab.checked,
                    (unsigned long long)o.ab.failed, (unsigned long long)o.ab.inexact, o.ab.lagMin, o.ab.lagMax, o.ba.lag / 48.0, o.ba.worst, o.ba.minCorr, (unsigned long long)o.ba.checked,
                    (unsigned long long)o.ba.failed, (unsigned long long)o.ba.inexact, o.ba.lagMin, o.ba.lagMax, (unsigned long long)o.missA, (unsigned long long)o.missB,
                    (unsigned long long)o.rxLateA, (unsigned long long)o.rxLateB, (unsigned long long)o.txLateA,
                    (unsigned long long)o.txLateB, (unsigned long long)A.txZero.load(), (unsigned long long)o.stepsA,
                    (unsigned long long)o.skippedA, (o.rateA / 48000 - 1) * 1e6, (o.rateB / 48000 - 1) * 1e6,
                    (unsigned long long)o.genA, (unsigned long long)o.overCeiling, (unsigned long long)o.nonFinite,
                    (unsigned long long)A.rxWakeLateMaxUs.load(), (unsigned long long)A.minCallback.load(),
                    (unsigned long long)A.maxCallback.load(), o.hash);
    return o;
}

static int failures = 0;
static void expect(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    failures += !ok;
}
static bool clean(const Match& m) { return m.lag >= 0 && m.failed == 0 && m.checked > 1000; }

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa{};  // Windows port: sockets need Winsock started (as p2win does)
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { std::fprintf(stderr, "winsock\n"); return 2; }
#endif
    aoo_initialize();
    std::map<std::string, std::function<void()>> tests;

    tests["fixed256"] = [] {
        Script s = mk("fixed256");
        auto o = simulate(s, true);
        expect(o.recoveredA && o.recoveredB, "fixed256: explicit Recover applied on both");
        expect(clean(o.ab) && clean(o.ba), "fixed256: A->B and B->A identified in every checked block (tracked, corr >= 0.8)");
        expect(o.missA == 768 && o.missB == 768, "fixed256: missing frames only before the first RX block (1 + lead = 3 blocks = 768 frames)");
        expect(o.overCeiling == 0 && o.nonFinite == 0, "fixed256: output ceiling 0.5 and finite");
        auto o2 = simulate(s, false);
        expect(o2.hash == o.hash && o2.ab.lag == o.ab.lag, "fixed256: deterministic (identical output on rerun)");
    };
    tests["nominal"] = [] {
        Script s = mk("nominal");
        s.a.nominalTags = s.b.nominalTags = true;
        auto o = simulate(s, true);
        expect(clean(o.ab) && clean(o.ba) && o.ab.inexact == 0 && o.ba.inexact == 0,
               "nominal: nominal-rate tags give sample-exact transport (every block NMSE < 1e-3)");
    };
    tests["synthetic"] = [] {
        Script s = mk("synthetic");
        s.a.input = s.b.input = InputSource::ident;  // no capture endpoint: generated on the device thread
        auto o = simulate(s, true);
        expect(clean(o.ab) && clean(o.ba), "synthetic: ident generated in fill (inputs=0) reaches the peer");
    };
    // BL-001: B's callbacks 60 ms late every 12th callback, then on schedule.
    const auto stops = [] {
        decltype(Side::late) v;
        for (U k = 12; k < 4000; k += 12) v.push_back({k, 60000, true});
        return v;
    };
    tests["variable"] = [stops] {
        Script s = mk("variable");
        s.a.sizes = {192, 320, 256, 128, 384};  // mean 256, max 384 (8 ms)
        s.b.sizes = {240, 272, 64, 448};        // mean 256, max 448 (9.3 ms burst after 1.3 ms)
        s.a.lead = s.b.lead = 3;                // lead*B - B/4 must exceed the largest callback
        // The 4.5.5d checks below, with the 4.5.5d rule that a stream plays
        // from its first playable tick (A's one Recover finds a momentarily
        // ready B stream). The 4.5.5e default is checked in `variable-resync`.
        s.a.resync = s.b.resync = 1;
        s.a.resetOnResume = s.b.resetOnResume = false;
        auto o = simulate(s, true);
        expect(clean(o.ab), "variable: A->B clean (sender callbacks up to 8 ms, AOO sink buffer 10 ms)");
        expect(o.stepsA == 0 && o.stepsB == 0, "variable: no device-clock axis step from size variation");
        expect(o.missA <= 1024 && o.missB <= 1024, "variable: no missing queue frames after start (<= 1 + lead blocks)");
        // BL-001: 9.3 ms sender bursts fit the 10 ms AOO sink. Before the
        // receive queue patch (AooPatch.cmake) AOO underran here with received
        // blocks still waiting, and A's output locked.
        expect(clean(o.ba) && o.stateA == DeviceState::open, "variable: B->A clean with 9.3 ms sender bursts inside the 10 ms AOO sink");
        // A real shortage still locks the output: B's callbacks stop for 60 ms
        // again and again and then catch up.
        Script t = s;
        t.name = "variable-short";
        t.b.late = stops();
        auto q = simulate(t, true);
        expect(!clean(q.ba) && q.rxPlayingA < q.rxTicksA && q.stateA == DeviceState::open && q.handedA < 100,
               "variable: 60 ms sender stops underrun the AOO sink -> no ready source -> output locked, not reopened (documented supply shortage)");
    };
    // 4.5.5e default resync rule. 10 ms sink: the bursty stream plays (BL-001,
    // as in `variable`). B stopping 60 ms at a time: a real shortage; the stream
    // flaps and plays at A only in short resynced runs. It is not ready when
    // A's one Recover is applied, so the Recover is refused (streamNotReady),
    // A's output never opens and A does not send: locked, not reopened.
    tests["variable-resync"] = [stops] {
        Script s = mk("variable-resync2");
        s.a.sizes = {192, 320, 256, 128, 384};
        s.b.sizes = {240, 272, 64, 448};
        s.a.lead = s.b.lead = 3;
        auto o = simulate(s, true);
        expect(clean(o.ab) && clean(o.ba) && o.recoveredA, "variable-resync: 10 ms sink, both directions clean with the default resync rule");
        Script t = s;
        t.name = "variable-resync-short";
        t.b.late = stops();
        auto q = simulate(t, true);
        std::printf("INFO variable-resync-short: A plays B in %llu of %llu RX ticks, A handed %llu blocks, A recovered %d\n",
                    (unsigned long long)q.rxPlayingA, (unsigned long long)q.rxTicksA, (unsigned long long)q.handedA, int(q.recoveredA));
        expect(!clean(q.ba) && q.rxPlayingA < q.rxTicksA / 2 && !q.recoveredA && q.handedA == 0 && q.stateA == DeviceState::open &&
                   q.overCeiling == 0,
               "variable-resync: the flapping stream plays only in short resynced runs; A stays locked (Recover refused, nothing handed)");
    };
    tests["variable20"] = [] {
        Script s = mk("variable-aoo20");
        s.a.sizes = {192, 320, 256, 128, 384};
        s.b.sizes = {240, 272, 64, 448};
        s.a.lead = s.b.lead = 3;
        s.a.aooMs = s.b.aooMs = 20;
        auto o = simulate(s, true);
        expect(clean(o.ab) && clean(o.ba), "variable20: with a 20 ms AOO sink buffer both directions clean");
    };
    tests["wasapi480"] = [] {
        Script s = mk("wasapi480-lead2");
        s.a.sizes = s.b.sizes = {480};
        s.autoLead = false;  // APR-010
        auto o = simulate(s, true);
        expect(o.missA > 1024 || o.missB > 1024, "wasapi480: lead 2 (448 frames ahead) cannot cover 480-frame callbacks (missing > 0, documented)");
        Script u = mk("wasapi480-auto");
        u.a.sizes = u.b.sizes = {480};
        const auto q = simulate(u, true);
        expect(clean(q.ab) && clean(q.ba) && q.missA <= 1024 && q.missB <= 1024, "wasapi480: opened with lead 3 by itself (missing only at start)");
        Script t = mk("wasapi480-lead3");
        t.a.sizes = t.b.sizes = {480};
        t.a.lead = t.b.lead = 3;
        auto p = simulate(t, true);
        expect(clean(p.ab) && clean(p.ba) && p.missA <= 1024 && p.missB <= 1024, "wasapi480: lead 3 clean with 480-frame callbacks (missing only at start)");
    };
    tests["ppm"] = [] {
        Script s = mk("ppm");
        s.b.ppm = 100;  // B's device clock 100 ppm fast
        s.seconds = 24;
        auto o = simulate(s, true);
        expect(std::fabs((o.rateB / 48000 - 1) * 1e6 - 100) < 2, "ppm: DeviceClock estimates B at +100 ppm (+-2)");
        expect(std::fabs((o.rateA / 48000 - 1) * 1e6) < 2, "ppm: DeviceClock estimates A at 0 ppm (+-2)");
        expect(clean(o.ab) && clean(o.ba), "ppm: both directions identified in every block with 100 ppm skew (tracked)");
        std::printf("INFO ppm: frame lag A->B %ld..%ld, B->A %ld..%ld over 14 s (a constant host-time delay moves the frame lag by ~100 ppm; AOO DLL convergence, not drift correction)\n",
                    o.ab.lagMin, o.ab.lagMax, o.ba.lagMin, o.ba.lagMax);
    };
    tests["latecb"] = [] {
        Script s = mk("latecb");
        s.a.late = {{3000, 12000, true}};  // callback 3000 ~ 16 s, 12 ms late, then back on schedule (burst)
        auto o = simulate(s, true);
        expect(o.stepsA == 0, "latecb: a late callback that catches up is not an axis step");
        expect(std::fabs((o.rateA / 48000 - 1) * 1e6) < 2, "latecb: DeviceClock rate unaffected (+-2 ppm)");
        std::printf("INFO latecb: DeviceClock skipped=%llu (the timeline is a latest-point mailbox: catch-up callbacks overwrite the late point)\n", (unsigned long long)o.skippedA);
        expect(o.recoveredA && o.stateA == DeviceState::open, "latecb: no device fault, output not reopened by itself");
        std::printf("INFO latecb: tx_late=%llu (blocks handled after their deadline, sent as zeros), A->B failed %llu/%llu\n",
                    (unsigned long long)o.txLateA, (unsigned long long)o.ab.failed, (unsigned long long)o.ab.checked);
    };
    tests["slip"] = [] {
        Script s = mk("slip");
        s.a.late = {{3000, 30000, false}};  // A's schedule slips 30 ms for good (driver lost time)
        auto o = simulate(s, true);
        expect(o.stepsA == 1, "slip: a 30 ms schedule slip is one confirmed axis step");
        expect(o.ab.lag >= 0, "slip: A->B identified before/after the slip");
        expect(o.stateA == DeviceState::open, "slip: not a device fault; no reopen");
    };
    tests["earlyslip"] = [] {
        Script s = mk("earlyslip");
        s.a.late = {{100, 30000, false}};  // A's schedule slips 30 ms at ~0.5 s, before the fit is valid
        auto o = simulate(s, true);
        expect(o.stepsA == 1, "earlyslip: a slip before the first valid fit is a confirmed axis step (StreamClock)");
        expect(std::fabs((o.rateA / 48000 - 1) * 1e6) < 2, "earlyslip: the slip does not bias the rate (+-2 ppm)");
        expect(clean(o.ab) && clean(o.ba), "earlyslip: both directions clean after the early slip");
    };
    tests["restart"] = [] {
        Script s = mk("restart");
        U nonZeroBefore = 0;
        std::size_t mark = 0;
        bool done = false;
        s.event = [&](double t, P2Engine& a, P2Engine&, ManualDevice& da, ManualDevice&) {
            if (!done && t >= 12) {
                done = true;
                const U g = a.generation();
                expect(a.restart() == OpenError::none, "restart: explicit restart opens again");
                expect(a.generation() == g + 1, "restart: new timeline generation");
                mark = da.out.size();
            }
            if (done && t >= 13 && t < 13.01) {
                for (std::size_t i = mark; i < da.out.size(); ++i) nonZeroBefore += da.out[i] != 0.f;
                expect(nonZeroBefore == 0, "restart: output silent (locked) after restart until an explicit Recover");
                Owner o{a, 100};
                o.recover();
                expect(o.pending, "restart: Recover accepted on the new generation");
            }
        };
        auto o = simulate(s, true);
        expect(o.genA == 2 && o.ba.lag >= 0, "restart: B->A identified again on A's new generation after Recover");
    };
    tests["stop"] = [] {
        Script s = mk("stop");
        std::size_t markA = 0, markB = 0;
        s.event = [&](double t, P2Engine& a, P2Engine&, ManualDevice& da, ManualDevice& db) {
            if (!markA && t >= 12) { expect(a.emergencyStop(), "stop: emergency Stop acknowledged"); markA = da.out.size(); markB = db.out.size(); }
        };
        U nzA = 0, nzB = 0;
        s.post = [&](ManualDevice& da, ManualDevice& db) {
            for (std::size_t i = markA; i < da.out.size(); ++i) nzA += da.out[i] != 0.f;
            // B hears A's send path: after the send is off only zeros arrive (allow 100 ms in flight).
            for (std::size_t i = markB + 4800; i < db.out.size(); ++i) nzB += db.out[i] != 0.f;
        };
        auto o = simulate(s, true);
        expect(o.recoveredA, "stop: Recover had been applied before Stop");
        expect(nzA == 0, "stop: A's output silent from Stop on (never resumes by itself)");
        expect(nzB == 0, "stop: A's send off from Stop on (B receives only zeros from A after 100 ms)");
    };
    tests["fault"] = [] {
        Script s = mk("fault");
        bool sent = false;
        s.event = [&](double t, P2Engine&, P2Engine&, ManualDevice& da, ManualDevice&) {
            if (!sent && t >= 12) { da.faultNext = true; sent = true; }
        };
        auto o = simulate(s, true);
        expect(o.stateA == DeviceState::faulted, "fault: disconnect -> faulted (closed), never reopened");
    };
    tests["ceiling"] = [] {
        Script s = mk("ceiling");
        s.a.amp = 0.9f;  // sender input near full scale
        auto o = simulate(s, true);
        expect(o.overCeiling == 0, "ceiling: Audio Core keeps every output sample within 0.5");
    };

    std::vector<std::string> names;
    for (int i = 1; i < argc; ++i) names.push_back(argv[i]);
    if (names.empty()) for (auto& [k, v] : tests) names.push_back(k);
    for (auto& n : names) {
        auto it = tests.find(n);
        if (it == tests.end()) { std::printf("unknown scenario %s\n", n.c_str()); return 2; }
        it->second();
    }
    std::printf("SUMMARY failures=%d\n", failures);
    return failures ? 1 : 0;
}
