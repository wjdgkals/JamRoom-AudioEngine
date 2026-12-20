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

struct Part {
    std::unique_ptr<ManualDevice> dev;
    std::unique_ptr<P2Engine> eng;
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
        q.eng = std::make_unique<P2Engine>(*q.dev, c, MonotonicClock{nullptr, vclock}, Sleeper{nullptr, vsleep});
        q.own.e = q.eng.get();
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

static bool solve(std::vector<double>& m, std::vector<double>& b, std::size_t k) {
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

struct PerSource {
    long lag{-1};
    U checked{}, failed{};
    double corrMin{1};
    double gM{}, gL{}, gR{};  // mean fitted gain over identified blocks (mono, left, right)
    double gMaxAbs{};         // largest |fitted gain| over all blocks (silence checks)
    long lagMin{-1}, lagMax{-1};
};
struct Analysis {
    std::vector<PerSource> src;
    double residualWorst{};  // worst block NMSE of the full fit (mono)
};

// Output of `listener` against the given participants, global frames [from, to).
// Each participant is modelled by three taps (lag-1, lag, lag+1): AOO's
// dynamic resampling delays a stream by a fraction of a frame (linear
// interpolation), which one integer lag cannot represent; with several
// participants the unrepresented part of the others would stay in every
// residual. Gain = sum of a participant's taps. Identified in a block: the
// residual without the other participants' fitted parts is explained by the
// participant's own taps with multiple correlation R >= 0.8. Lags are
// searched at `searchAt` (default: from) and tracked +-2 frames per block.
static Analysis analyse(const Sim& s, std::size_t listener, const std::vector<std::size_t>& who, U from, U to, U searchAt = 0) {
    if (!searchAt) searchAt = from;
    const auto& L = s.p[listener].dev->left;
    const auto& R = s.p[listener].dev->right;
    const std::size_t k = who.size();
    Analysis a;
    a.src.resize(k);
    if (L.size() < to) to = L.size();
    std::vector<float> mono(L.size());
    for (std::size_t i = 0; i < L.size(); ++i) mono[i] = 0.5f * (L[i] + R[i]);
    auto x = [&](std::size_t q, U f, long lag) -> double {
        const auto& P = s.p[who[q]];
        const long long idx = (long long)f - lag - (long long)P.dev->inOffset;
        return idx >= 0 && idx < (long long)P.ref.size() ? P.ref[std::size_t(idx)] : 0.0;
    };
    std::vector<long> lag(k, -1);
    for (std::size_t q = 0; q < k; ++q) {
        // Over 8192 frames the noise floor is ~0.011 (max over 9600 lags ~0.05);
        // one of 7 equal signals gives ~0.38, a participant at -14 dB in a mix of 3 ~0.13.
        double best = 0.08;
        for (long l = 1; l < 9600 && U(l) < searchAt; ++l) {
            double c = 0, pp = 0, yy = 0;
            for (U i = 0; i < 8192 && searchAt + i < mono.size(); ++i) {
                const double xv = x(q, searchAt + i, l), y = mono[searchAt + i];
                c += xv * y; pp += xv * xv; yy += y * y;
            }
            const double r = pp > 0 && yy > 0 ? c / std::sqrt(pp * yy) : 0;
            if (r > best) { best = r; lag[q] = l; }
        }
        a.src[q].lag = a.src[q].lagMin = a.src[q].lagMax = lag[q];
    }
    constexpr std::size_t T = 3;
    const std::size_t K = k * T;
    std::vector<double> m(K * K), bm(K), bl(K), br(K), gm(K), gl(K), gr(K);
    std::vector<double> xs(256 * K), fit(256);
    std::vector<U> idn(k, 0);
    // Regress `y` on taps cols (256 x n, column-major in xs at offset), returns R (multiple correlation).
    auto multiR = [&](const double* y, const double* cols, std::size_t n, double* coef) -> double {
        double mm[9]{}, bb[3]{}, yy = 0;
        for (U i = 0; i < 256; ++i) {
            yy += y[i] * y[i];
            for (std::size_t c = 0; c < n; ++c) {
                bb[c] += cols[c * 256 + i] * y[i];
                for (std::size_t d = 0; d < n; ++d) mm[c * n + d] += cols[c * 256 + i] * cols[d * 256 + i];
            }
        }
        std::vector<double> M(mm, mm + n * n), B(bb, bb + n);
        if (yy <= 0 || !solve(M, B, n)) return 0;
        double ss = 0;
        for (std::size_t c = 0; c < n; ++c) { ss += B[c] * bb[c]; if (coef) coef[c] = B[c]; }
        return ss > 0 ? std::sqrt(std::min(1.0, ss / yy)) : 0;
    };
    for (U f0 = from; f0 + 256 <= to; f0 += 256) {
        // Full fit at the current lags (absent participants: zero columns, pinned).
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
                for (U i = 0; i < 256; ++i) { bm[c] += xc[i] * mono[f0 + i]; bl[c] += xc[i] * L[f0 + i]; br[c] += xc[i] * R[f0 + i]; }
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
        build();
        std::vector<char> okBlock(k, 0);
        for (std::size_t q = 0; q < k; ++q) {
            auto& P = a.src[q];
            ++P.checked;
            if (lag[q] < 0) { ++P.failed; P.corrMin = 0; continue; }
            // Residual without the other participants' fitted parts.
            double res[256];
            for (U i = 0; i < 256; ++i) {
                double own = 0;
                for (std::size_t t = 0; t < T; ++t) own += gm[q * T + t] * xs[(q * T + t) * 256 + i];
                res[i] = mono[f0 + i] - fit[i] + own;
            }
            double bc = -1;
            long bl2 = lag[q];
            double cols[3 * 256];
            for (long d = -2; d <= 2; ++d) {
                const long l = lag[q] + d;
                if (l < 1) continue;
                for (std::size_t t = 0; t < T; ++t)
                    for (U i = 0; i < 256; ++i) cols[t * 256 + i] = x(q, f0 + i, l - 1 + long(t));
                const double r = multiR(res, cols, T, nullptr);
                // Prefer the centred lag on ties (the outer taps carry the fraction).
                if (r > bc + 1e-9 || (std::fabs(r - bc) <= 1e-9 && std::labs(d) < std::labs(bl2 - lag[q]))) { bc = r; bl2 = l; }
            }
            if (bc >= 0.8) lag[q] = bl2;
            P.corrMin = std::min(P.corrMin, bc);
            P.lagMin = std::min(P.lagMin, lag[q]);
            P.lagMax = std::max(P.lagMax, lag[q]);
            if (bc < 0.8) ++P.failed; else okBlock[q] = 1;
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
            if (okBlock[q]) { ++idn[q]; a.src[q].gM += sm; a.src[q].gL += sl; a.src[q].gR += sr; }
        }
    }
    for (std::size_t q = 0; q < k; ++q)
        if (idn[q]) { a.src[q].gM /= double(idn[q]); a.src[q].gL /= double(idn[q]); a.src[q].gR /= double(idn[q]); }
    return a;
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

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { std::fprintf(stderr, "winsock\n"); return 2; }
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
        auto near = [](double v, double want) { return std::fabs(v - want) < 0.01; };
        expect(clean(w1.src[0]) && near(w1.src[0].gL, 0.5) && near(w1.src[0].gR, 0.5), "mix: participant 1 at gain 0.5 on both channels");
        expect(clean(w1.src[1]) && near(w1.src[1].gL, 1.0) && near(w1.src[1].gR, 0.0), "mix: participant 2 panned hard left (L 1, R 0)");
        expect(w1.src[2].failed == w1.src[2].checked && w1.src[2].gMaxAbs < 0.01, "mix: participant 3 muted: absent from every block");
        expect(clean(w2.src[2]) && near(w2.src[2].gL, 1.0) && near(w2.src[2].gR, 1.0), "mix: participant 3 back at unity after unmute");
        expect(clean(w2.src[0]) && near(w2.src[0].gL, 0.5) && clean(w2.src[1]) && near(w2.src[1].gR, 0.0),
               "mix: participants 1 and 2 keep their mix (unmute of 3 touches only 3)");
        expect(w1.residualWorst < 1e-3 && w2.residualWorst < 1e-3, "mix: nothing but the fitted participants in the output (residual NMSE < 1e-3)");
        // The other listeners' mixes are untouched (personal mix).
        const auto other = analyse(*s, 1, others(4, 1), sec(11), sec(13.4));
        bool unity = true;
        for (const auto& p : other.src) unity &= clean(p) && near(p.gL, 1.0) && near(p.gR, 1.0);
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
        auto near = [](double v, double want) { return std::fabs(v - want) < 0.01; };
        expect(clean(a2.src[2]) && near(a2.src[2].gL, 1.0) && near(a2.src[2].gR, 1.0),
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
