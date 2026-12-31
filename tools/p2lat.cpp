// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5i CP2/CP3: latency decomposition of the real P2 engine
// (src/engine/P2Engine.hpp, unchanged) in deterministic virtual time.
// Research fixture: one thread, real AOO (the engine's SonoBus copy) and real
// loopback UDP sockets (127.0.0.1), no audio device, nothing played.
//
//   p2lat [key=value ...]
//     n=2  dev=128 (device callback frames; dev=64,128 cycles a pattern)
//     block=128 (network/AOO block B)  lead=2  aoo_ms=10  seconds=20
//     net_ms=1  jitter_ms=1  loss=0 (per datagram, at each listener)
//     ppm=0,30,..  (per participant device clock)  seed=1
//     dev_jitter_us=0 (device callback entry up to this late; frames are not)
//     verbose=0 (1: a stage line for every direction)
//     open_gap_us=667 (participant i opens i gaps after the first: start phase)
//     legacy=0 (1: the engine defaults before APR-003)
//     trim=0 (1: P2Config::trimStart, docs/START_TRIM.md)
//
// The device model is ASIO-like: one callback per period hands n input
// frames (recorded during the previous period) and takes n output frames
// (played during the next period). Every participant sends its
// identification noise (seed 1001 + 1000 i) and listens to all others. The
// network delays each datagram at the listener's RX socket boundary (the
// engine's research fault hook: hold, release when due; order kept), so the
// engine's own receive path, AOO sink and FrameQueue are measured as built.
//
// For each identified 256-frame block of a directed pair (MultiMeasure,
// R >= 0.8) the frame's path is followed through times taken in the harness:
//   in_buf     sample time -> capture callback entry (device input buffer)
//   blk_fill   capture callback entry -> callback that completes TX block s
//   tx_wake    that callback -> the TX step that sent block s (worker poll)
//   net        send -> due at the listener's socket (model)
//   rx_wait    due -> the RX tick k that wrote the frame's output block
//              (AOO sink buffer + RX tick phase); aoo_fill = AOO's own queue
//   fq_wait    RX tick -> the render callback that reads the frame (FrameQueue lead)
//   out_buf    render callback entry -> the frame is played (device output buffer)
// and total = played - sampled (their sum; also computed directly as a check).
// lat_* is this total, with both device buffers in it. engine_p50 is from the
// callback that took the frame in to the one that hands it out, as every other
// tool measures (docs/TESTING.md 1a): smaller by the two device buffers.
// Output: one `pair` line per direction, one `stage` line per direction, one
// `result` line (verdict pass: every block identified, no lost/missing/late,
// no gap after Recover). Exit 1 on fail, 2 on a setup error.
#include "P2Engine.hpp"
#include "MultiMeasure.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#ifdef _WIN32
#include <winsock2.h>
#endif

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
using U = std::uint64_t;

static U vnow = 1000000000;  // virtual us
static U vclock(void*) noexcept { return vnow; }
static void vsleep(void*, U, Wake) {}

static U mix64(U x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// ------------------------------------------------------------------ device

struct Callback { double entry; U first; unsigned n; };

class LatDevice final : public DeviceBackend {
public:
    std::vector<unsigned> sizes{128};
    U seed{};
    float amp{0.05f};
    double ppm{};
    U jitterUs{};
    U jseed{};
    std::vector<Callback> cbs;   // per callback: entry (virtual us), first frame since open, size
    std::vector<float> out;      // mono (L+R)/2 by frame since open
    U overCeiling{}, nonFinite{};

    std::vector<std::string> outputs() override { return {"lat"}; }
    bool open(const DeviceRequest& r, Negotiated& a) override {
        a = {48000, int(cap()), 2, true, r.inputs == 0};
        a.inputs = r.inputs;
        a.exactInputs = true;
        return true;
    }
    bool start(DeviceSink& s) override {
        sink_ = &s;
        s.started(48000, int(cap()));
        exact_ = double(vnow);
        pos_ = j_ = 0;
        return true;
    }
    void stop() override {}
    void close() override { sink_ = nullptr; }
    double upf() const { return 1e6 / (48000.0 * (1 + ppm * 1e-6)); }
    U next() const {
        if (!sink_) return ~U(0);
        U at = U(std::ceil(exact_));
        if (jitterUs) at += mix64(jseed * 1315423911ull + j_) % (jitterUs + 1);
        return at;
    }
    void tick() {
        const unsigned n = sizes[j_ % sizes.size()];
        float in[maxFrames], l[maxFrames], r[maxFrames];
        for (unsigned i = 0; i < n; ++i) in[i] = trace::ident(seed, pos_ + i, amp);
        const float* ins[]{in};
        cbs.push_back({double(vnow), pos_, n});
        sink_->capture(ins, 1, int(n));
        for (unsigned i = 0; i < n; ++i) l[i] = r[i] = 7.f;
        float* outs[]{l, r};
        sink_->render(outs, 2, int(n));
        for (unsigned i = 0; i < n; ++i) {
            if (!std::isfinite(l[i]) || !std::isfinite(r[i])) ++nonFinite;
            if (std::fabs(l[i]) > 0.5f || std::fabs(r[i]) > 0.5f) ++overCeiling;
            out.push_back(0.5f * (l[i] + r[i]));
        }
        pos_ += n;
        ++j_;
        exact_ += double(n) * upf();
    }
    // The callback containing frame f (since open), or nullptr.
    const Callback* at(U f) const {
        auto it = std::upper_bound(cbs.begin(), cbs.end(), f, [](U x, const Callback& c) { return x < c.first; });
        if (it == cbs.begin()) return nullptr;
        const Callback& c = *(it - 1);
        return f < c.first + c.n ? &c : nullptr;
    }

private:
    unsigned cap() const { unsigned c = 0; for (auto n : sizes) c = std::max(c, n); return c; }
    DeviceSink* sink_{};
    double exact_{};
    U pos_{}, j_{};
};

// ----------------------------------------------------------------- network

// Per listener: datagrams from each slot are held until due (order kept per
// slot; the engine releases held datagrams in arrival order).
struct Net {
    double netMs{1}, jitterMs{1}, loss{};
    U seed{1}, count{};
    std::vector<std::deque<double>> fifo;      // per slot: due times
    std::vector<double> lastDue;
    std::vector<std::vector<std::pair<U, double>>> dueAt;  // per slot: (hold time, due)
    U dropped{};
    static int verdict(void* d, unsigned slot, U now) {
        auto& n = *static_cast<Net*>(d);
        const U z = mix64(n.seed * 0x100000001B3ull + ++n.count);
        if (n.loss > 0 && double(z % 1000000) < n.loss * 1e6) { ++n.dropped; return 1; }
        const double j = n.jitterMs > 0 ? double((z >> 20) % 1000001) / 1e6 * n.jitterMs : 0.0;
        double due = double(now) + (n.netMs + j) * 1000.0;
        due = std::max(due, n.lastDue[slot]);
        n.lastDue[slot] = due;
        n.fifo[slot].push_back(due);
        auto& v = n.dueAt[slot];
        if (!v.empty() && v.back().first == now) v.back().second = std::max(v.back().second, due);
        else v.push_back({now, due});
        return 2;
    }
    static bool release(void* d, unsigned slot, U now) {
        auto& n = *static_cast<Net*>(d);
        auto& q = n.fifo[slot];
        if (q.empty() || q.front() > double(now)) return false;
        q.pop_front();
        return true;
    }
    double dueOf(unsigned slot, U holdTime) const {
        const auto& v = dueAt[slot];
        auto it = std::lower_bound(v.begin(), v.end(), std::make_pair(holdTime, -1.0));
        return it != v.end() && it->first == holdTime ? it->second : -1;
    }
};

// ------------------------------------------------------------------ harness

struct Part {
    std::unique_ptr<LatDevice> dev;
    std::unique_ptr<P2Engine> eng;
    std::unique_ptr<Net> net;
    std::vector<double> sendAt;  // TX block s -> virtual us
    std::vector<double> tickAt;  // RX tick k -> virtual us
    U seed{};
    U recoverId{};
    bool applied{};
    std::vector<int> slotOf;     // participant -> slot at this listener
};

static std::vector<double> listD(const std::string& s) {
    std::vector<double> v;
    std::stringstream in(s);
    std::string it;
    while (std::getline(in, it, ',')) v.push_back(std::atof(it.c_str()));
    return v;
}

static double pct(std::vector<double> v, double p) {
    if (v.empty()) return NAN;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, std::size_t(p * double(v.size())))];
}
static double mean(const std::vector<double>& v) {
    double s = 0;
    for (double x : v) s += x;
    return v.empty() ? NAN : s / double(v.size());
}

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 2;
#endif
    std::map<std::string, std::string> kv{{"n", "2"}, {"dev", "128"}, {"block", "128"}, {"lead", "2"}, {"aoo_ms", "10"},
                                          {"seconds", "20"}, {"net_ms", "1"}, {"jitter_ms", "1"}, {"loss", "0"},
                                          {"ppm", "0,30,-20,10,-30,20"}, {"seed", "1"}, {"dev_jitter_us", "0"}, {"verbose", "0"},
                                          {"resend", ""}, {"legacy", "0"}, {"trim", "0"}, {"refill", ""}, {"autolead", ""}, {"open_gap_us", "667"}};
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto eq = a.find('=');
        if (eq == std::string::npos || !kv.count(a.substr(0, eq))) { std::fprintf(stderr, "unknown argument %s\n", argv[i]); return 2; }
        kv[a.substr(0, eq)] = a.substr(eq + 1);
    }
    const unsigned n = unsigned(std::atoi(kv["n"].c_str()));
    if (n < 2 || n > 6) { std::fprintf(stderr, "n 2..6\n"); return 2; }
    std::vector<unsigned> sizes;
    for (double d : listD(kv["dev"])) sizes.push_back(unsigned(d));
    const double seconds = std::max(12.0, std::atof(kv["seconds"].c_str()));
    const auto ppm = listD(kv["ppm"]);
    const bool verbose = kv["verbose"] == "1";
    P2Config cfg{};
    cfg.block = unsigned(std::atoi(kv["block"].c_str()));
    cfg.lead = unsigned(std::atoi(kv["lead"].c_str()));
    cfg.aooBufferMs = std::atoi(kv["aoo_ms"].c_str());
    if (kv["legacy"] == "1") cfg.previousDefaults();
    if (!kv["resend"].empty()) cfg.aooResendLimit = std::atoi(kv["resend"].c_str());
    cfg.trimStart = kv["trim"] == "1";
    if (!kv["autolead"].empty()) cfg.autoLead = kv["autolead"] == "1";  // default: on, APR-010
    if (!kv["refill"].empty()) cfg.steadyRefill = kv["refill"] == "1";  // default: the engine's (on, APR-004)
    std::printf("options %s\n", optionsText(cfg).c_str());
    cfg.input = InputSource::device;
    cfg.peers = n - 1;
    aoo_initialize();

    std::vector<Part> P(n);
    for (unsigned i = 0; i < n; ++i) {
        auto& q = P[i];
        q.seed = 1001 + 1000 * i;
        q.dev = std::make_unique<LatDevice>();
        q.dev->sizes = sizes;
        q.dev->seed = q.seed;
        q.dev->ppm = i < ppm.size() ? ppm[i] : 0;
        q.dev->jitterUs = U(std::atoll(kv["dev_jitter_us"].c_str()));
        q.dev->jseed = 77 + i;
        P2Config c = cfg;
        c.seed = q.seed;
        c.amp = q.dev->amp;
        q.eng = std::make_unique<P2Engine>(*q.dev, c, MonotonicClock{nullptr, vclock}, Sleeper{nullptr, vsleep});
        q.net = std::make_unique<Net>();
        q.net->netMs = std::atof(kv["net_ms"].c_str());
        q.net->jitterMs = std::atof(kv["jitter_ms"].c_str());
        q.net->loss = std::atof(kv["loss"].c_str());
        q.net->seed = U(std::atoll(kv["seed"].c_str())) * 7919 + i;
        q.net->fifo.resize(n);
        q.net->lastDue.assign(n, 0);
        q.net->dueAt.resize(n);
        q.eng->setRxFault({q.net.get(), &Net::verdict, nullptr, &Net::release});
    }
    for (unsigned i = 0; i < n; ++i) {
        P[i].slotOf.assign(n, -1);
        for (unsigned j = 0; j < n; ++j)
            if (i != j && (P[i].slotOf[j] = P[i].eng->addPeer(*P[j].eng, j + 1)) < 0) { std::fprintf(stderr, "addPeer\n"); return 2; }
    }
    const U t0 = vnow;
    const DeviceRequest req{"lat", 48000, 0, 0, 1, 0, ""};
    const U openGap = U(std::atoll(kv["open_gap_us"].c_str()));
    const double recoverAt = 4, from = 6, to = seconds - 1;
    std::vector<P2Stats> snap0(n);
    std::vector<std::vector<U>> peer0(n, std::vector<U>(n * 8, 0));
    auto peerSnap = [&](unsigned l, std::vector<U>& v) {
        for (unsigned j = 0; j < n; ++j) {
            if (P[l].slotOf[j] < 0) continue;
            const auto& s = P[l].eng->peerStats(unsigned(P[l].slotOf[j]));
            const U x[8]{s.framesMissing.load(), s.framesHeld.load(), s.gaps.load(), s.aooLost.load(), s.late.load(),
                         s.busy.load(), s.overflow.load(), s.aooResent.load()};
            for (int k = 0; k < 8; ++k) v[j * 8 + k] = x[k];
        }
    };
    bool snapped = false;
    std::vector<std::vector<U>> peer1(n, std::vector<U>(n * 8, 0));
    std::vector<U> tx1(n), rx1(n);
    std::size_t opened = 0;
    U nextOwner = vnow;
    const U end = t0 + U(seconds * 1e6);
    while (vnow < end) {
        while (opened < n && vnow >= t0 + openGap * opened) {
            if (P[opened].eng->open(req) != OpenError::none) { std::fprintf(stderr, "open\n"); return 2; }
            ++opened;
        }
        for (auto& q : P) while (q.dev->next() <= vnow) q.dev->tick();
        for (auto& q : P) {
            const U before = q.eng->txSent();
            q.eng->txStep();
            for (U s = before; s < q.eng->txSent(); ++s) q.sendAt.push_back(double(vnow));
        }
        for (unsigned l = 0; l < n; ++l) {
            auto& q = P[l];
            while (q.eng->rxStep() == 0) {
                q.tickAt.resize(q.eng->rxTick(), -1);
                q.tickAt[q.eng->rxTick() - 1] = double(vnow);
            }
        }
        if (vnow >= nextOwner) {
            nextOwner += 10000;
            const double t = double(vnow - t0) / 1e6;
            for (unsigned i = 0; i < opened; ++i) {
                auto& q = P[i];
                q.eng->heartbeat();
                q.eng->service();
                Result r{};
                while (q.eng->poll(r))
                    if (r.command.kind == CommandKind::recover && r.command.id == q.recoverId && r.outcome == Outcome::applied)
                        q.applied = q.eng->enableSend();
                if (t >= recoverAt && !q.recoverId) { q.recoverId = 1; (void)q.eng->submitRecover(1); }
            }
            if (!snapped && t >= from) {
                snapped = true;
                for (unsigned l = 0; l < n; ++l) {
                    peerSnap(l, peer0[l]);
                    tx1[l] = P[l].eng->stats().txLate.load();
                    rx1[l] = P[l].eng->stats().rxLate.load();
                }
            }
        }
        vnow += 50;
    }
    for (unsigned l = 0; l < n; ++l) peerSnap(l, peer1[l]);

    // ---------------------------------------------------------- analysis
    // Supply failures are judged from the engine's own counters first: a run
    // that lost, held or missed PCM in the window fails without the (slow)
    // signal analysis of blocks that cannot be identified.
    {
        U bad = 0;
        for (unsigned l = 0; l < n; ++l)
            for (unsigned j = 0; j < n; ++j)
                if (P[l].slotOf[j] >= 0)
                    for (int k : {0, 1, 2, 3, 4}) bad += peer1[l][j * 8 + k] - peer0[l][j * 8 + k];
        U late = 0;
        for (unsigned l = 0; l < n; ++l) late += P[l].eng->stats().txLate.load() - tx1[l] + P[l].eng->stats().rxLate.load() - rx1[l];
        if (bad || late) {
            for (unsigned l = 0; l < n; ++l)
                for (unsigned j = 0; j < n; ++j) {
                    if (P[l].slotOf[j] < 0) continue;
                    const U* a = &peer0[l][j * 8];
                    const U* b = &peer1[l][j * 8];
                    std::printf("pair %u->%u supply missing=%llu held=%llu gaps=%llu aoo_lost=%llu rx_late=%llu FAIL\n", j, l,
                                (unsigned long long)(b[0] - a[0]), (unsigned long long)(b[1] - a[1]), (unsigned long long)(b[2] - a[2]),
                                (unsigned long long)(b[3] - a[3]), (unsigned long long)(b[4] - a[4]));
                }
            for (auto& q : P) q.eng->close();
            std::printf("result n=%u dev=%s block=%u lead=%u aoo_ms=%d net_ms=%s jitter_ms=%s loss=%s supply_failures=%llu late=%llu verdict=fail\n",
                        n, kv["dev"].c_str(), cfg.block, cfg.lead, cfg.aooBufferMs, kv["net_ms"].c_str(), kv["jitter_ms"].c_str(),
                        kv["loss"].c_str(), (unsigned long long)bad, (unsigned long long)late);
            return 1;
        }
    }
    std::vector<std::vector<float>> ref(n);
    U maxFrames_ = 0;
    for (auto& q : P) maxFrames_ = std::max<U>(maxFrames_, q.dev->out.size());
    for (unsigned i = 0; i < n; ++i) {
        ref[i].resize(maxFrames_ + 48000);
        for (U f = 0; f < ref[i].size(); ++f) ref[i][f] = trace::ident(P[i].seed, f, P[i].dev->amp);
    }
    const char* stageName[]{"in_buf", "blk_fill", "tx_wake", "net", "rx_wait", "fq_wait", "out_buf"};
    bool pass = true;
    std::vector<double> allTotal, allEngine;
    U blocksAll = 0, identAll = 0;
    double worstP99 = 0, worstEnd = 0;
    for (unsigned l = 0; l < n; ++l) {
        auto& L = P[l];
        const auto& out = L.dev->out;
        std::vector<unsigned> who;
        std::vector<multimeasure::Ref> refs;
        for (unsigned j = 0; j < n; ++j)
            if (j != l) { who.push_back(j); refs.push_back({ref[j].data(), U(ref[j].size()), 0, 64}); }
        // Frames since the listener's open for the window [from, to).
        const auto fAt = [&](double t) {
            const double us = double(t0) + t * 1e6;
            for (const auto& c : L.dev->cbs) if (c.entry >= us) return c.first;
            return U(out.size());
        };
        const U f0 = fAt(from), f1 = std::min<U>(fAt(to), out.size());
        std::vector<std::vector<std::vector<double>>> st(who.size(), std::vector<std::vector<double>>(8));
        std::vector<std::vector<double>> tot(who.size()), direct(who.size()), engine(who.size());
        std::vector<long> lagLast(who.size(), -1);
        multimeasure::Options o;
        o.maxLag = 9600;
        o.onBlock = [&](std::size_t qi, U fb, long lag) {
            const unsigned p = who[qi];
            auto& S = P[p];
            lagLast[qi] = lag;
            for (U f = fb; f < fb + 256; f += 16) {  // 16 points per block
                if ((long long)f - lag < 0) continue;
                const U fin = f - U(lag);
                const Callback* cc = S.dev->at(fin);
                const Callback* cr = L.dev->at(f);
                if (!cc || !cr) continue;
                const double upfS = S.dev->upf(), upfL = L.dev->upf();
                const double sample = cc->entry - double(cc->first + cc->n - fin) * upfS;
                const U s = fin / S.eng->config().block;
                const Callback* cf = S.dev->at((s + 1) * S.eng->config().block - 1);
                if (!cf || s >= S.sendAt.size()) continue;
                const double send = S.sendAt[s];
                const double due = L.net->dueOf(unsigned(L.slotOf[p]), U(send));
                const U kOut = f / L.eng->config().block;
                if (kOut < L.eng->lead().used) continue;
                const U k = kOut - L.eng->lead().used;
                if (k >= L.tickAt.size() || L.tickAt[k] < 0 || due < 0) continue;
                const double tick = L.tickAt[k];
                const double played = cr->entry + double(cr->n + (f - cr->first)) * upfL;
                const double v[7]{cc->entry - sample, cf->entry - cc->entry, send - cf->entry, due - send, tick - due,
                                  cr->entry - tick, played - cr->entry};
                double sum = 0;
                for (int i = 0; i < 7; ++i) { st[qi][i].push_back(v[i] / 1000.0); sum += v[i]; }
                tot[qi].push_back(sum / 1000.0);
                direct[qi].push_back((played - sample) / 1000.0);
                engine[qi].push_back((cr->entry - cc->entry) / 1000.0);
            }
        };
        const auto res = multimeasure::analyse(out.data(), out.data(), out.data(), U(out.size()), refs, f0, f1, o);
        for (std::size_t qi = 0; qi < who.size(); ++qi) {
            const unsigned p = who[qi];
            const auto& r = res.src[qi];
            const U* a = &peer0[l][p * 8];
            const U* b = &peer1[l][p * 8];
            const U missing = b[0] - a[0], held = b[1] - a[1], gaps = b[2] - a[2], lost = b[3] - a[3], late = b[4] - a[4];
            const U resent = b[7] - a[7];
            const auto& ps = L.eng->peerStats(unsigned(L.slotOf[p]));
            const double fillMs = ps.fillN.load() ? double(ps.fillSum.load()) / double(ps.fillN.load()) / 1000.0 *
                                                        double(((U(cfg.aooBufferMs) * 48 + cfg.block - 1) / cfg.block) * cfg.block) / 48.0
                                                  : NAN;
            double dmax = 0;
            for (std::size_t i = 0; i < tot[qi].size(); ++i) dmax = std::max(dmax, std::fabs(tot[qi][i] - direct[qi][i]));
            // Latency at the end of the window: median of the last 40 points.
            std::vector<double> tail(tot[qi].end() - std::min<std::ptrdiff_t>(40, std::ptrdiff_t(tot[qi].size())), tot[qi].end());
            const double endMs = pct(tail, 0.5);
            const bool ok = r.checked > 0 && r.failed == 0 && missing == 0 && held == 0 && gaps == 0 && lost == 0 && late == 0;
            pass &= ok;
            blocksAll += r.checked;
            identAll += r.checked - r.failed;
            allTotal.insert(allTotal.end(), tot[qi].begin(), tot[qi].end());
            allEngine.insert(allEngine.end(), engine[qi].begin(), engine[qi].end());
            worstP99 = std::max(worstP99, pct(tot[qi], 0.99));
            worstEnd = std::max(worstEnd, endMs);
            std::printf("pair %u->%u blocks=%llu ident=%llu lat_p50=%.3f p95=%.3f p99=%.3f max=%.3f lat_end=%.3f engine_p50=%.3f "
                        "missing=%llu held=%llu gaps=%llu aoo_lost=%llu aoo_resent=%llu rx_late=%llu aoo_fill_ms=%.2f sum_check_ms=%.4f %s\n",
                        p, l, (unsigned long long)r.checked, (unsigned long long)(r.checked - r.failed), pct(tot[qi], 0.5),
                        pct(tot[qi], 0.95), pct(tot[qi], 0.99), tot[qi].empty() ? NAN : *std::max_element(tot[qi].begin(), tot[qi].end()),
                        endMs, pct(engine[qi], 0.5), (unsigned long long)missing, (unsigned long long)held, (unsigned long long)gaps,
                        (unsigned long long)lost, (unsigned long long)resent, (unsigned long long)late, fillMs, dmax, ok ? "ok" : "FAIL");
            if (verbose || (l == 1 && qi == 0)) {
            std::printf("stage %u->%u", p, l);
            for (int i = 0; i < 7; ++i) std::printf(" %s=%.3f/%.3f", stageName[i], mean(st[qi][i]), pct(st[qi][i], 0.99));
            std::printf(" (mean/p99 ms)\n");
            }
        }
    }
    U txLate = 0, rxLate = 0, over = 0, notReady = 0;
    double tickMax = 0, tickMean = 0;
    for (unsigned l = 0; l < n; ++l) {
        const auto& s = P[l].eng->stats();
        txLate += s.txLate.load() - tx1[l];
        rxLate += s.rxLate.load() - rx1[l];
        over += P[l].dev->overCeiling + P[l].dev->nonFinite;
        notReady += s.notReady.load();
        tickMax = std::max(tickMax, double(s.rxTickMaxUs.load()));
        tickMean += s.rxTicks.load() ? double(s.rxTickSumUs.load()) / double(s.rxTicks.load()) : 0;
    }
    pass &= txLate == 0 && rxLate == 0 && over == 0;
    for (auto& q : P) q.eng->close();
    std::printf("result n=%u dev=%s block=%u lead=%u aoo_ms=%d net_ms=%s jitter_ms=%s loss=%s blocks=%llu ident=%llu lat_p50=%.3f "
                "p95=%.3f p99=%.3f max=%.3f worst_pair_p99=%.3f worst_lat_end=%.3f engine_p50=%.3f tx_late=%llu rx_late=%llu over=%llu verdict=%s\n",
                n, kv["dev"].c_str(), cfg.block, cfg.lead, cfg.aooBufferMs, kv["net_ms"].c_str(), kv["jitter_ms"].c_str(),
                kv["loss"].c_str(), (unsigned long long)blocksAll, (unsigned long long)identAll, pct(allTotal, 0.5),
                pct(allTotal, 0.95), pct(allTotal, 0.99), allTotal.empty() ? NAN : *std::max_element(allTotal.begin(), allTotal.end()),
                worstP99, worstEnd, pct(allEngine, 0.5), (unsigned long long)txLate, (unsigned long long)rxLate, (unsigned long long)over,
                pass ? "pass" : "fail");
    (void)notReady; (void)tickMax; (void)tickMean; (void)verbose;
#ifdef _WIN32
    WSACleanup();
#endif
    return pass ? 0 : 1;
}
