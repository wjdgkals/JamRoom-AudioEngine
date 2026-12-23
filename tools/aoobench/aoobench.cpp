// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5h research bench: the legacy (SonoBus) and the official AOO
// under one deterministic virtual timeline, built twice (aoobench_legacy,
// aoobench_official) from this one source; AooAdapter.hpp selects the
// library. No socket, no audio device, no wall clock: every participant's
// device callback, every packet and every NTP time tag is simulated, so a
// run gives the same numbers on every machine and both builds see exactly
// the same input, network and device timeline.
//
// AOO is called the way a direct (ASIO-style) engine would call it: in the
// device callback, with the device block (dev, or variable sizes) and the
// network block as AOO's format block (net); AOO reblocks between them.
// P2Engine's TX/RX workers (fixed B ticks over FrameQueue) are not modelled
// here: with dev == net this is the AOO core of that path without the
// engine's queues.
//
// Device model (double-buffered, ASIO-like): the callback at t gets the
// input captured over [t - n/fs, t) and its output plays over
// [t + n/fs, t + 2n/fs) (fixed sizes: from the next callback on).
//
// Usage: aoobench_<impl> key=value ...
//   n=2 sr=48000 dev=128 net=128 buf_ms=10 secs=20 warm_s=2
//   dev_var=0          1: callback sizes vary in [16, dev] (VST3-like host)
//   dyn=1              dynamic resampling
//   resample=-1        official: 0 hold, 1 linear, 2 cubic (-1 default)
//   resend=1 resend_limit=-1
//   net_ms=0.3 jitter_ms=0.5 loss=0     one-way delay, + uniform jitter
//   ppm=a,b,...        device clock error per participant (ppm)
//   stall=P:S:MS       participant P's callbacks pause MS at second S, the
//                      device then continues without catch-up (re-anchor)
//   rebuf=P:S:DEV      participant P's device buffer changes to DEV at S
//                      (setup() again, as after an ASIO reset)
//   burst=S:MS         every packet in [S, S+MS) is lost (supply fault)
//   signal=clicks      clicks (latency, identification) | sine | sweep |
//                      impulse | drum | music (quality: aligned residual)
//   freq=1000          sine frequency
//   seed=1             network jitter/loss and variable-size sequence
//   verbose=0
// Output: one "pair" line per direction and one "result" line.
#include "AooAdapter.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <queue>
#include <string>
#include <vector>
#ifndef _WIN32
#include <sys/resource.h>
#endif

namespace {

using namespace aoobench;

constexpr double kPi = 3.14159265358979323846;
constexpr int kClickPeriod = 2400;  // 50 ms at 48 kHz
constexpr int kClickLen = 48;       // Hann burst
constexpr int kLevels = 7;          // amplitude code: 0.2 + 0.1 * (n % 7)
constexpr double kWindowS = 0.35;   // click n is decoded within 7 periods

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
    double next() {  // [0, 1)
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return double(s >> 11) / double(1ull << 53);
    }
};

float hashNoise(int64_t i, int salt) {
    uint64_t x = uint64_t(i) * 0x9E3779B97F4A7C15ull ^ (uint64_t(salt) << 32);
    x ^= x >> 31;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    return float(double(x >> 11) / double(1ull << 53) * 2.0 - 1.0);
}

enum class Sig { clicks, sine, sweep, impulse, drum, music };

struct Gen {
    Sig sig = Sig::clicks;
    double freq = 1000, sr = 48000;
    int64_t noiseUntil = 0;  // quality signals: broadband noise before this frame (the analyser locks its lag on it)
    float operator()(int64_t i, int who) const {
        const double t = double(i) / sr;
        if (i < noiseUntil) return 0.3f * hashNoise(i, who + 55);
        switch (sig) {
            case Sig::clicks: {
                // a click every 50 ms over a continuous noise bed (0.01):
                // a run of zeros in the output is PCM the path did not
                // deliver, wherever it falls (the clicks cover 2%)
                const int64_t n = i / kClickPeriod, k = i % kClickPeriod;
                const float bed = 0.01f * hashNoise(i, who + 101);
                if (k >= kClickLen) return bed;
                const double a = 0.2 + 0.1 * double(n % kLevels);
                return bed + float(a * 0.5 * (1 - std::cos(2 * kPi * (double(k) + 0.5) / kClickLen)));
            }
            case Sig::sine: return float(0.5 * std::sin(2 * kPi * freq * t));
            case Sig::sweep: {
                const double T = 4.0, f0 = 20, f1 = 20000, tt = std::fmod(t, T), L = std::log(f1 / f0);
                return float(0.4 * std::sin(2 * kPi * f0 * T / L * (std::exp(tt / T * L) - 1)));
            }
            case Sig::impulse: return (i % int64_t(sr / 4)) == 0 ? 0.8f : 0.f;
            case Sig::drum: return drum(i, t, who);
            case Sig::music: {
                static const double roots[4] = {220.0, 174.61, 261.63, 196.0};
                const double r = roots[int64_t(t) % 4];
                double v = 0;
                for (double m : {1.0, 1.25, 1.5, 2.0})
                    for (int h = 1; h <= 6; ++h) v += std::sin(2 * kPi * r * m * h * t + h) / (h * 1.6);
                return float(std::clamp(0.06 * v + 0.5 * drum(i, t, who), -0.9, 0.9));
            }
        }
        return 0.f;
    }
    float drum(int64_t i, double t, int who) const {
        const double beat = 0.5, tb = std::fmod(t, beat), th = std::fmod(t, beat / 4), ts = std::fmod(t + beat / 2, beat * 2);
        double v = 0;
        if (tb < 0.15) v += 0.7 * std::exp(-tb * 25) * std::sin(2 * kPi * (45 + 60 * std::exp(-tb * 40)) * tb);
        if (ts < 0.12) v += 0.4 * std::exp(-ts * 30) * (0.6 * hashNoise(i, who) + 0.4 * std::sin(2 * kPi * 200 * ts));
        if (th < 0.03) v += 0.15 * std::exp(-th * 150) * (hashNoise(i, who + 7) - hashNoise(i - 1, who + 7));
        return float(std::clamp(v, -0.9, 0.9));
    }
};

uint64_t ntpOf(double s) {  // NTP: era offset in whole seconds, fraction from s itself (sub-ns)
    const double hi = std::floor(s);
    return ((uint64_t(hi) + 3900000000ull) << 32) | uint64_t((s - hi) * 4294967296.0);
}

// Per participant device timeline: per block, first frame, its capture start
// (input) and the callback time; output play start.
struct Block {
    int64_t idx;
    double capture, callback, play;
    int n;
};

struct Device {
    double next = 0, fp = 1.0 / 48000;  // true frame period
    int64_t idx = 0;
    int dev = 128;
    std::vector<Block> blocks;
    double timeOfInput(int64_t i) const {  // capture time of input frame i
        auto it = std::upper_bound(blocks.begin(), blocks.end(), i, [](int64_t v, const Block& b) { return v < b.idx; });
        if (it == blocks.begin()) return -1;
        --it;
        return it->capture + double(i - it->idx) * fp;
    }
    const Block* blockOf(int64_t i) const {
        auto it = std::upper_bound(blocks.begin(), blocks.end(), i, [](int64_t v, const Block& b) { return v < b.idx; });
        if (it == blocks.begin()) return nullptr;
        return &*(it - 1);
    }
    int64_t inputAt(double t) const {  // the input frame captured at t (or the last before)
        auto it = std::upper_bound(blocks.begin(), blocks.end(), t, [](double v, const Block& b) { return v < b.capture; });
        if (it == blocks.begin()) return -1;
        --it;
        return it->idx + int64_t((t - it->capture) / fp);
    }
};

double pct(std::vector<double> v, double p) {
    if (v.empty()) return -1;
    std::sort(v.begin(), v.end());
    const size_t k = std::min(v.size() - 1, size_t(p / 100.0 * double(v.size() - 1) + 0.5));
    return v[k];
}

struct PairStats {
    // clicks
    std::vector<double> lat, inWait, outWait;
    std::vector<char> seen;
    uint64_t detected = 0, corrupt = 0, dup = 0, expected = 0;
    // burst detection state
    bool inBurst = false;
    float peak = 0;
    double peakT = 0;
    int quiet = 0;
    int64_t peakIdx = 0;
    double peakCallback = 0;
    // playability
    bool started = false;
    uint64_t gapFrames = 0, gapEvents = 0, curGap = 0, maxGap = 0;
    // zero runs (>= 16 samples) in the output after start: undelivered PCM
    uint64_t zeroRun = 0, zeroFrames = 0, zeroEvents = 0, maxZero = 0;
    SinkStats atWarm;
    bool warmSnap = false;
    double fillSum = 0, fillMin = 9, fillMax = -9;
    uint64_t fillN = 0;
    // quality
    std::vector<float> out;
};

struct Pkt {
    double at;
    uint64_t seq;
    int from, to;
    std::vector<uint8_t> data;
    bool operator>(const Pkt& o) const { return at != o.at ? at > o.at : seq > o.seq; }
};

struct SimNet : Net {
    std::priority_queue<Pkt, std::vector<Pkt>, std::greater<Pkt>> q;
    double now = 0, delay = 0.0003, jitter = 0.0005, loss = 0, burstAt = -1, burstLen = 0;
    uint64_t seq = 0, sent = 0, lost = 0, bytes = 0;
    Rng rng{7};
    void post(int from, int to, const uint8_t* d, int n) override {
        ++sent;
        bytes += uint64_t(n);
        const double u = rng.next(), l = rng.next();
        if (l < loss || (now >= burstAt && now < burstAt + burstLen)) {
            ++lost;
            return;
        }
        q.push(Pkt{now + delay + jitter * u, seq++, from, to, std::vector<uint8_t>(d, d + n)});
    }
};

}  // namespace

int main(int argc, char** argv) {
    std::map<std::string, std::string> kv;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        const auto e = a.find('=');
        if (e == std::string::npos) {
            std::fprintf(stderr, "bad argument %s\n", a.c_str());
            return 2;
        }
        kv[a.substr(0, e)] = a.substr(e + 1);
    }
    auto num = [&](const char* k, double d) { return kv.count(k) ? std::atof(kv[k].c_str()) : d; };
    const int n = int(num("n", 2)), sr = int(num("sr", 48000));
    const int dev = int(num("dev", 128)), net = int(num("net", 128));
    const double secs = num("secs", 20), warm = num("warm_s", 2);
    const bool devVar = num("dev_var", 0) != 0, verbose = num("verbose", 0) != 0;
    PeerConfig pc;
    pc.sampleRate = sr;
    pc.maxBlock = dev;
    pc.fixedBlock = !devVar;
    pc.netBlock = net;
    pc.bufferMs = num("buf_ms", 10);
    pc.dynamicResampling = num("dyn", 1) != 0;
    pc.resampleMethod = int(num("resample", -1));
    pc.resend = num("resend", 1) != 0;
    pc.resendLimit = int(num("resend_limit", -1));
    Gen gen;
    gen.sr = sr;
    gen.freq = num("freq", 1000);
    const std::string sig = kv.count("signal") ? kv["signal"] : "clicks";
    if (sig == "clicks") gen.sig = Sig::clicks;
    else if (sig == "sine") gen.sig = Sig::sine;
    else if (sig == "sweep") gen.sig = Sig::sweep;
    else if (sig == "impulse") gen.sig = Sig::impulse;
    else if (sig == "drum") gen.sig = Sig::drum;
    else if (sig == "music") gen.sig = Sig::music;
    else {
        std::fprintf(stderr, "unknown signal\n");
        return 2;
    }
    if (n < 2 || n > 16 || dev < 16 || net < 16 || sr < 8000) {
        std::fprintf(stderr, "bad configuration\n");
        return 2;
    }
    std::vector<double> ppm(size_t(n), 0.0);
    if (kv.count("ppm")) {
        std::string s = kv["ppm"];
        size_t i = 0, p = 0;
        while (i < size_t(n) && p <= s.size()) {
            const size_t c = s.find(',', p);
            ppm[i++] = std::atof(s.substr(p, c == std::string::npos ? std::string::npos : c - p).c_str());
            if (c == std::string::npos) break;
            p = c + 1;
        }
    }
    int stallP = -1, rebufP = -1, rebufDev = 0;
    double stallAt = 0, stallMs = 0, rebufAt = 0;
    if (kv.count("stall")) std::sscanf(kv["stall"].c_str(), "%d:%lf:%lf", &stallP, &stallAt, &stallMs);
    if (kv.count("rebuf")) std::sscanf(kv["rebuf"].c_str(), "%d:%lf:%d", &rebufP, &rebufAt, &rebufDev);

    SimNet simnet;
    simnet.delay = num("net_ms", 0.3) / 1000.0;
    simnet.jitter = num("jitter_ms", 0.5) / 1000.0;
    simnet.loss = num("loss", 0);
    const uint64_t seed = uint64_t(num("seed", 1));
    simnet.rng = Rng(7 + seed * 1000);
    if (kv.count("burst")) {
        double s = 0, ms = 0;
        std::sscanf(kv["burst"].c_str(), "%lf:%lf", &s, &ms);
        simnet.burstAt = s;
        simnet.burstLen = ms / 1000.0;
    }

    initLibrary();
    std::vector<std::unique_ptr<Participant>> parts;
    std::vector<Device> devs(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        parts.emplace_back(new Participant(i, n, pc, simnet));
        devs[size_t(i)].fp = 1.0 / (double(sr) * (1.0 + ppm[size_t(i)] * 1e-6));
        devs[size_t(i)].next = 0.001 + 0.00037 * i;  // callback phases differ
        devs[size_t(i)].dev = dev;
    }
    std::vector<PairStats> ps(size_t(n * n));
    auto P = [&](int from, int to) -> PairStats& { return ps[size_t(from * n + to)]; };
    const bool quality = gen.sig != Sig::clicks;
    if (quality) gen.noiseUntil = int64_t((warm - 0.2) * sr);
    const int64_t maxClicks = int64_t(secs * sr / kClickPeriod) + 8;
    for (auto& s : ps) {
        s.seen.assign(size_t(maxClicks), 0);
        if (quality) s.out.reserve(size_t(secs * sr) + 4096);
    }

    Rng sizes(11 + seed * 1000);
    std::vector<float> in(size_t(dev) * 4), out(size_t(dev) * 4);
    std::vector<char> stalled(size_t(n), 0), rebuffered(size_t(n), 0);
    double cpu = 0;
    uint64_t callbacks = 0;
    const std::clock_t c0 = std::clock();

    for (;;) {
        int p = 0;
        for (int i = 1; i < n; ++i)
            if (devs[size_t(i)].next < devs[size_t(p)].next) p = i;
        auto& d = devs[size_t(p)];
        const double now = d.next;
        if (now >= secs) break;
        simnet.now = now;
        while (!simnet.q.empty() && simnet.q.top().at <= now) {
            Pkt k = simnet.q.top();
            simnet.q.pop();
            parts[size_t(k.to)]->deliver(k.from, k.data.data(), int(k.data.size()));
        }
        if (p == rebufP && !rebuffered[size_t(p)] && now >= rebufAt) {
            rebuffered[size_t(p)] = 1;
            d.dev = rebufDev;
            in.resize(std::max(in.size(), size_t(rebufDev)));
            out.resize(std::max(out.size(), size_t(rebufDev)));
            parts[size_t(p)]->resetup(rebufDev, !devVar);
        }
        const int frames = devVar ? 16 + int(sizes.next() * double(d.dev - 16 + 1)) : d.dev;
        const double dur = frames * d.fp;
        Block b{d.idx, now - dur, now, now + dur, frames};
        d.blocks.push_back(b);
        for (int k = 0; k < frames; ++k) in[size_t(k)] = gen(d.idx + k, p);
        const std::clock_t t0 = std::clock();
        parts[size_t(p)]->txProcess(in.data(), frames, ntpOf(now));
        for (int q = 0; q < n; ++q) {
            if (q == p) continue;
            bool played = false;
            std::fill(out.begin(), out.begin() + frames, 0.f);
            parts[size_t(p)]->rxProcess(q, out.data(), frames, ntpOf(now), played);
            auto& s = P(q, p);
            if (now >= warm) {
                const double fr = parts[size_t(p)]->fillRatio(q);
                if (fr >= 0) {
                    s.fillSum += fr;
                    s.fillN++;
                    s.fillMin = std::min(s.fillMin, fr);
                    s.fillMax = std::max(s.fillMax, fr);
                }
            }
            if (played) s.started = true;
            if (s.started && now >= warm) {
                if (!played) {
                    if (s.curGap == 0) ++s.gapEvents;
                    s.curGap += uint64_t(frames);
                    s.gapFrames += uint64_t(frames);
                    s.maxGap = std::max(s.maxGap, s.curGap);
                } else {
                    s.curGap = 0;
                }
            }
            if (!s.warmSnap && now >= warm) {
                s.atWarm = parts[size_t(p)]->stats(q);
                s.warmSnap = true;
            }
            if (s.started && now >= warm && !quality) {
                for (int k = 0; k < frames; ++k) {
                    if (out[size_t(k)] == 0.f) {
                        if (++s.zeroRun == 16) {
                            ++s.zeroEvents;
                            s.zeroFrames += 16;
                        } else if (s.zeroRun > 16) {
                            ++s.zeroFrames;
                        }
                        s.maxZero = std::max(s.maxZero, s.zeroRun);
                    } else {
                        s.zeroRun = 0;
                    }
                }
            }
            if (quality) {
                s.out.insert(s.out.end(), out.begin(), out.begin() + frames);
                continue;
            }
            // click detection on this block
            for (int k = 0; k < frames; ++k) {
                const float a = std::fabs(out[size_t(k)]);
                if (!s.inBurst) {
                    if (a > 0.08f) {
                        s.inBurst = true;
                        s.peak = 0;
                        s.quiet = 0;
                    } else {
                        continue;
                    }
                }
                if (a > s.peak) {
                    s.peak = a;
                    s.peakIdx = d.idx + k;
                    s.peakT = b.play + k * d.fp;
                    s.peakCallback = now;
                }
                if (a < 0.02f) {
                    if (++s.quiet >= 16) {
                        s.inBurst = false;
                        // decode the click: amplitude code, then the click
                        // captured within kWindowS before the play time
                        const double L = (double(s.peak) - 0.2) / 0.1;
                        const int li = int(std::lround(L));
                        if (s.peakT < warm || li < 0 || li >= kLevels || std::fabs(L - li) > 0.3) {
                            if (s.peakT >= warm) ++s.corrupt;
                            continue;
                        }
                        const auto& src = devs[size_t(q)];
                        const int64_t iNow = src.inputAt(s.peakT);
                        if (iNow < 0) {
                            ++s.corrupt;
                            continue;
                        }
                        int64_t cn = (iNow - kClickLen / 2) / kClickPeriod;
                        while (cn >= 0 && (cn % kLevels) != li) --cn;
                        const double tin = cn >= 0 ? src.timeOfInput(cn * kClickPeriod + kClickLen / 2) : -1;
                        if (cn < 0 || tin < 0 || s.peakT - tin > kWindowS || s.peakT - tin <= 0 || cn >= maxClicks) {
                            ++s.corrupt;
                            continue;
                        }
                        if (s.seen[size_t(cn)]) {
                            ++s.dup;
                            continue;
                        }
                        s.seen[size_t(cn)] = 1;
                        ++s.detected;
                        s.lat.push_back((s.peakT - tin) * 1000.0);
                        const Block* ib = src.blockOf(cn * kClickPeriod + kClickLen / 2);
                        if (ib) s.inWait.push_back((ib->callback - tin) * 1000.0);
                        s.outWait.push_back((s.peakT - s.peakCallback) * 1000.0);
                    }
                } else {
                    s.quiet = 0;
                }
            }
        }
        parts[size_t(p)]->send();
        cpu += double(std::clock() - t0);
        ++callbacks;
        d.idx += frames;
        d.next = now + dur;
        if (p == stallP && !stalled[size_t(p)] && d.next >= stallAt) {
            stalled[size_t(p)] = 1;
            d.next += stallMs / 1000.0;  // no catch-up: frames continue at the same index
        }
    }
    const double wall = double(std::clock() - c0) / CLOCKS_PER_SEC;

    // ---------------------------------------------------------------- report
    std::printf("config impl=%s version=\"%s\" n=%d sr=%d dev=%d dev_var=%d net=%d buf_ms=%g dyn=%d resample=%d resend=%d "
                "net_ms=%g jitter_ms=%g loss=%g secs=%g signal=%s stall=%d:%g:%g rebuf=%d:%g:%d\n",
                implName(), implVersion(), n, sr, dev, int(devVar), net, pc.bufferMs, int(pc.dynamicResampling),
                pc.resampleMethod, int(pc.resend), simnet.delay * 1000, simnet.jitter * 1000, simnet.loss, secs, sig.c_str(),
                stallP, stallAt, stallMs, rebufP, rebufAt, rebufDev);
    std::vector<double> allLat, allAoo;
    double latEnd = -1;  // worst pair's median over its last 40 clicks (2 s): after a fault
    uint64_t exp = 0, det = 0, cor = 0, dup = 0, gapF = 0, gapE = 0, maxGap = 0, zF = 0, zE = 0, maxZ = 0;
    SinkStats tot;
    bool fail = false;
    double worstSnr = 1e9, worstP5 = 1e9;
    for (int to = 0; to < n; ++to)
        for (int from = 0; from < n; ++from) {
            if (from == to) continue;
            auto& s = P(from, to);
            // AOO counters after warm-up (the start-up is not judged)
            SinkStats st = parts[size_t(to)]->stats(from);
            st.lost -= s.atWarm.lost;
            st.resent -= s.atWarm.resent;
            st.dropped -= s.atWarm.dropped;
            st.stops -= s.atWarm.stops;
            st.underruns -= s.atWarm.underruns;
            st.xrun -= s.atWarm.xrun;
            zF += s.zeroFrames;
            zE += s.zeroEvents;
            maxZ = std::max(maxZ, s.maxZero);
            tot.lost += st.lost;
            tot.resent += st.resent;
            tot.dropped += st.dropped;
            tot.underruns += st.underruns;
            tot.overruns += st.overruns;
            tot.stops += st.stops;
            tot.xrun += st.xrun;
            gapF += s.gapFrames;
            gapE += s.gapEvents;
            maxGap = std::max(maxGap, s.maxGap);
            const double fill = s.fillN ? s.fillSum / double(s.fillN) : -1;
            if (!quality) {
                // expected: clicks captured in [warm, secs - 0.5) at the sender
                const auto& src = devs[size_t(from)];
                uint64_t found = 0;
                for (int64_t c = 0; c < maxClicks; ++c) {
                    const double t = src.timeOfInput(c * kClickPeriod + kClickLen / 2);
                    if (t >= warm + kWindowS && t < secs - 0.5) {
                        ++s.expected;
                        found += s.seen[size_t(c)] ? 1 : 0;
                    }
                }
                exp += s.expected;
                det += found;
                cor += s.corrupt;
                dup += s.dup;
                std::vector<double> tail(s.lat.size() > 40 ? s.lat.end() - 40 : s.lat.begin(), s.lat.end());
                latEnd = std::max(latEnd, pct(tail, 50));
                std::vector<double> aoo;
                for (size_t k = 0; k < s.lat.size() && k < s.inWait.size(); ++k)
                    aoo.push_back(s.lat[k] - s.inWait[k] - s.outWait[k] - simnet.delay * 1000 - simnet.jitter * 500);
                allLat.insert(allLat.end(), s.lat.begin(), s.lat.end());
                allAoo.insert(allAoo.end(), aoo.begin(), aoo.end());
                std::printf("pair %d->%d clicks=%llu/%llu corrupt=%llu dup=%llu lat_ms p50=%.3f p95=%.3f p99=%.3f max=%.3f "
                            "in_wait_ms=%.3f out_wait_ms=%.3f aoo_ms=%.3f gap_frames=%llu gap_events=%llu max_gap_ms=%.3f "
                            "zero_frames=%llu zero_events=%llu max_zero_ms=%.3f fill=%.3f[%.3f,%.3f] lost=%llu resent=%llu dropped=%llu stops=%llu underruns=%llu xrun=%llu\n",
                            from, to, (unsigned long long)found, (unsigned long long)s.expected, (unsigned long long)s.corrupt,
                            (unsigned long long)s.dup, pct(s.lat, 50), pct(s.lat, 95), pct(s.lat, 99), pct(s.lat, 100),
                            pct(s.inWait, 50), pct(s.outWait, 50), pct(aoo, 50), (unsigned long long)s.gapFrames,
                            (unsigned long long)s.gapEvents, double(s.maxGap) * 1000.0 / sr, (unsigned long long)s.zeroFrames,
                            (unsigned long long)s.zeroEvents, double(s.maxZero) * 1000.0 / sr, fill, s.fillN ? s.fillMin : -1,
                            s.fillN ? s.fillMax : -1, (unsigned long long)st.lost, (unsigned long long)st.resent,
                            (unsigned long long)st.dropped, (unsigned long long)st.stops, (unsigned long long)st.underruns,
                            (unsigned long long)st.xrun);
            } else {
                // Quality: per 5 ms window of output after warm-up, the
                // residual against the sender's input at the best
                // fractional lag (tracked; 32-tap Hann-windowed sinc
                // interpolation, golden-section refinement to 1e-4 sample).
                // The analyser's own floor: a lag that moves within one
                // window (100 ppm: 0.024 samples) is not followed.
                const int W = sr / 200;
                const int64_t start = int64_t(warm * sr);
                const int64_t total = int64_t(s.out.size());
                std::vector<float> x(size_t(total + 64));
                for (int64_t i = 0; i < total + 64; ++i) x[size_t(i)] = gen(i, from);
                auto xi = [&](int64_t i) { return i >= 0 && i < total + 64 ? double(x[size_t(i)]) : 0.0; };
                auto ref = [&](double t) {  // sender input at fractional index t
                    const int64_t i = int64_t(std::floor(t));
                    const double f = t - double(i);
                    if (f < 1e-12) return xi(i);
                    double v = 0;
                    for (int k = -15; k <= 16; ++k) {
                        const double d = double(k) - f, w = 0.5 * (1 + std::cos(kPi * d / 16.5));
                        v += xi(i + k) * std::sin(kPi * d) / (kPi * d) * w;
                    }
                    return v;
                };
                auto errInt = [&](int64_t j0, int64_t lag) {
                    double e = 0;
                    for (int k = 0; k < W; ++k) {
                        const double r = xi(j0 + k - lag), y = s.out[size_t(j0 + k)];
                        e += (y - r) * (y - r);
                    }
                    return e;
                };
                auto errFrac = [&](int64_t j0, double lag) {
                    double e = 0;
                    for (int k = 0; k < W; ++k) {
                        const double r = ref(double(j0 + k) - lag), y = s.out[size_t(j0 + k)];
                        e += (y - r) * (y - r);
                    }
                    return e;
                };
                auto energy = [&](int64_t j0) {
                    double e = 0;
                    for (int k = 0; k < W; ++k) e += double(s.out[size_t(j0 + k)]) * s.out[size_t(j0 + k)];
                    return e;
                };
                double lag = -1;
                std::vector<double> snr, lags, times;
                uint64_t silentWin = 0, badWin = 0;
                // Lock on the noise, then track. The input is noise before
                // warm - 0.2 s; the lock starts at output warm - 0.4 s, so
                // the first windows are noise for any latency under 0.2 s.
                // (4.5.5h locked at output warm - 0.1 s: already the test
                // signal for a 13 ms path, and on a tonal signal it could
                // lock on a wrong period - CP6 of 4.5.5i, docs/ASIO_FIRST_455I.md.)
                for (int64_t j0 = start - int64_t(0.4 * sr); j0 + W + 4 < total; j0 += W) {
                    const bool judged = j0 >= start;
                    const double en = energy(j0);
                    if (en < 1e-9) {
                        if (judged) ++silentWin;
                        continue;
                    }
                    auto searchInt = [&](int64_t lo, int64_t hi) {
                        int64_t best = lo;
                        double be = 1e300;
                        for (int64_t l = lo; l <= hi; ++l) {
                            const double e = errInt(j0, l);
                            if (e < be) {
                                be = e;
                                best = l;
                            }
                        }
                        return std::make_pair(best, be);
                    };
                    std::pair<int64_t, double> r;
                    const int64_t maxLag = int64_t(0.4 * sr);
                    if (lag < 0) r = searchInt(1, maxLag);
                    else r = searchInt(std::max<int64_t>(1, int64_t(lag) - 4), int64_t(lag) + 5);
                    if (lag >= 0 && 10 * std::log10(en / std::max(r.second, 1e-30)) < 6 && !judged) r = searchInt(1, maxLag);
                    double a = double(r.first) - 1, b = double(r.first) + 1;
                    const double g = 0.6180339887498949;
                    double c1 = b - g * (b - a), c2 = a + g * (b - a), e1 = errFrac(j0, c1), e2 = errFrac(j0, c2);
                    while (b - a > 1e-4) {
                        if (e1 < e2) {
                            b = c2;
                            c2 = c1;
                            e2 = e1;
                            c1 = b - g * (b - a);
                            e1 = errFrac(j0, c1);
                        } else {
                            a = c1;
                            c1 = c2;
                            e1 = e2;
                            c2 = a + g * (b - a);
                            e2 = errFrac(j0, c2);
                        }
                    }
                    lag = 0.5 * (a + b);
                    const double ef = std::min(errFrac(j0, lag), r.second);
                    const double db = 10 * std::log10(en / std::max(ef, 1e-30));
                    if (!judged) continue;
                    snr.push_back(db);
                    lags.push_back(lag);
                    times.push_back(double(j0) / sr);
                    if (db < 30) ++badWin;
                }
                // lag slope (ppm) against the clock ratio: pitch error
                double slope = 0;
                if (lags.size() > 10) {
                    double mx = 0, my = 0, sxx = 0, sxy = 0;
                    for (size_t k = 0; k < lags.size(); ++k) {
                        mx += times[k];
                        my += lags[k];
                    }
                    mx /= double(lags.size());
                    my /= double(lags.size());
                    for (size_t k = 0; k < lags.size(); ++k) {
                        sxx += (times[k] - mx) * (times[k] - mx);
                        sxy += (times[k] - mx) * (lags[k] - my);
                    }
                    slope = sxx > 0 ? sxy / sxx / sr * 1e6 : 0;
                }
                const double expectSlope = (ppm[size_t(to)] - ppm[size_t(from)]);  // ppm, index lag drift
                // 4.5.5i CP6: raw output and the tracked lag for offline checks
                // (dump=<prefix>: <prefix>.<from>to<to>.out.f32, .lag.csv).
                if (kv.count("dump")) {
                    const std::string pre = kv["dump"] + "." + std::to_string(from) + "to" + std::to_string(to);
                    if (std::FILE* f = std::fopen((pre + ".out.f32").c_str(), "wb")) {
                        std::fwrite(s.out.data(), sizeof(float), s.out.size(), f);
                        std::fclose(f);
                    }
                    if (std::FILE* f = std::fopen((pre + ".in.f32").c_str(), "wb")) {
                        std::fwrite(x.data(), sizeof(float), x.size(), f);
                        std::fclose(f);
                    }
                    if (std::FILE* f = std::fopen((pre + ".lag.csv").c_str(), "w")) {
                        std::fprintf(f, "t,lag,snr_db\n");
                        for (size_t k = 0; k < lags.size(); ++k) std::fprintf(f, "%.6f,%.6f,%.3f\n", times[k], lags[k], snr[k]);
                        std::fclose(f);
                    }
                }
                if (gen.sig == Sig::sine) {
                    // Sine: no lag needed. Per 20 ms window the phase at the
                    // nominal frequency (I/Q) gives the frequency deviation
                    // (pitch, ppm; expected: sender ppm - receiver ppm, the
                    // true-time tone in receiver frames); a sine fitted at
                    // the window's own frequency gives THD+N.
                    const int W2 = sr / 50;
                    std::vector<double> ph, fdev, thd;
                    for (int64_t j0 = start; j0 + W2 <= total; j0 += W2) {
                        double I = 0, Q = 0;
                        for (int k = 0; k < W2; ++k) {
                            const double w = 2 * kPi * gen.freq * double(j0 + k) / sr;
                            I += s.out[size_t(j0 + k)] * std::cos(w);
                            Q += s.out[size_t(j0 + k)] * std::sin(w);
                        }
                        ph.push_back(std::atan2(Q, I));
                    }
                    for (size_t k = 1; k < ph.size(); ++k) {
                        double d = ph[k] - ph[k - 1];
                        while (d > kPi) d -= 2 * kPi;
                        while (d < -kPi) d += 2 * kPi;
                        fdev.push_back(-d / (2 * kPi * gen.freq * W2 / sr) * 1e6);  // ppm
                    }
                    for (size_t k = 1; k + 1 < ph.size(); ++k) {
                        const int64_t j0 = start + int64_t(k) * W2;
                        const double f = gen.freq * (1 + fdev[k] * 1e-6);
                        double cc = 0, ss = 0, cs = 0, yc = 0, ys = 0, yy = 0;
                        for (int i = 0; i < W2; ++i) {
                            const double w = 2 * kPi * f * double(i) / sr, c = std::cos(w), sn = std::sin(w), y = s.out[size_t(j0 + i)];
                            cc += c * c;
                            ss += sn * sn;
                            cs += c * sn;
                            yc += y * c;
                            ys += y * sn;
                            yy += y * y;
                        }
                        const double dt = cc * ss - cs * cs;
                        const double a = (yc * ss - ys * cs) / dt, b = (ys * cc - yc * cs) / dt;
                        const double res = std::max(yy - a * yc - b * ys, 1e-30);
                        thd.push_back(10 * std::log10(yy / res));
                    }
                    double mean = 0, sd = 0, mx = 0;
                    for (double d : fdev) mean += d;
                    mean /= double(std::max<size_t>(1, fdev.size()));
                    for (double d : fdev) {
                        sd += (d - mean) * (d - mean);
                        mx = std::max(mx, std::fabs(d - (ppm[size_t(from)] - ppm[size_t(to)])));
                    }
                    sd = std::sqrt(sd / double(std::max<size_t>(1, fdev.size())));
                    std::printf("sine %d->%d freq=%g pitch_ppm mean=%.1f sd=%.1f max_err=%.1f expected=%.1f thdn_db p50=%.1f p5=%.1f "
                                "min=%.1f\n",
                                from, to, gen.freq, mean, sd, mx, ppm[size_t(from)] - ppm[size_t(to)], pct(thd, 50), pct(thd, 5),
                                pct(thd, 0));
                }
                worstSnr = std::min(worstSnr, pct(snr, 0));
                worstP5 = std::min(worstP5, pct(snr, 5));
                std::printf("pair %d->%d snr_db p50=%.1f p5=%.1f min=%.1f windows=%zu below30=%llu silent=%llu lag=%.2f "
                            "lag_slope_ppm=%.2f clock_ppm=%.2f gap_frames=%llu gap_events=%llu max_gap_ms=%.3f fill=%.3f "
                            "stops=%llu underruns=%llu dropped=%llu lost=%llu\n",
                            from, to, pct(snr, 50), pct(snr, 5), pct(snr, 0), snr.size(), (unsigned long long)badWin,
                            (unsigned long long)silentWin, lag, slope, expectSlope, (unsigned long long)s.gapFrames,
                            (unsigned long long)s.gapEvents, double(s.maxGap) * 1000.0 / sr, fill, (unsigned long long)st.stops,
                            (unsigned long long)st.underruns, (unsigned long long)st.dropped, (unsigned long long)st.lost);
            }
        }
    long rss = 0;
#ifndef _WIN32
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    rss = ru.ru_maxrss;
#endif
    const double cpuUs = callbacks ? cpu / CLOCKS_PER_SEC * 1e6 / double(callbacks) : 0;
    if (!quality) {
        fail = det < exp || cor > 0 || gapE > 0 || zE > 0;
        std::printf("result impl=%s n=%d dev=%d net=%d buf_ms=%g clicks=%llu/%llu corrupt=%llu dup=%llu lat_ms p50=%.3f "
                    "p95=%.3f p99=%.3f max=%.3f lat_end_ms=%.3f aoo_ms_p50=%.3f gap_frames=%llu gap_events=%llu max_gap_ms=%.3f zero_frames=%llu "
                    "zero_events=%llu max_zero_ms=%.3f lost=%llu "
                    "resent=%llu dropped=%llu stops=%llu underruns=%llu net_sent=%llu net_lost=%llu cpu_us_per_callback=%.2f "
                    "sim_s=%.2f peak_rss_kb=%ld verdict=%s\n",
                    implName(), n, dev, net, pc.bufferMs, (unsigned long long)det, (unsigned long long)exp,
                    (unsigned long long)cor, (unsigned long long)dup, pct(allLat, 50), pct(allLat, 95), pct(allLat, 99),
                    pct(allLat, 100), latEnd, pct(allAoo, 50), (unsigned long long)gapF, (unsigned long long)gapE,
                    double(maxGap) * 1000.0 / sr, (unsigned long long)zF, (unsigned long long)zE, double(maxZ) * 1000.0 / sr,
                    (unsigned long long)tot.lost, (unsigned long long)tot.resent,
                    (unsigned long long)tot.dropped, (unsigned long long)tot.stops, (unsigned long long)tot.underruns,
                    (unsigned long long)simnet.sent, (unsigned long long)simnet.lost, cpuUs, wall, rss, fail ? "fail" : "pass");
    } else {
        std::printf("result impl=%s n=%d dev=%d net=%d buf_ms=%g signal=%s snr_db_min=%.1f snr_db_p5_worst=%.1f gap_frames=%llu "
                    "gap_events=%llu max_gap_ms=%.3f cpu_us_per_callback=%.2f sim_s=%.2f peak_rss_kb=%ld\n",
                    implName(), n, dev, net, pc.bufferMs, sig.c_str(), worstSnr, worstP5, (unsigned long long)gapF,
                    (unsigned long long)gapE, double(maxGap) * 1000.0 / sr, cpuUs, wall, rss);
    }
    (void)verbose;
    return fail ? 1 : 0;
}
