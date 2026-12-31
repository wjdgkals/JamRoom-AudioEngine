// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.5j: PCM bridge (plugin <-> body) and HostBackend tests. The
// plugin side and the body side map the same named shared memory region
// separately (as two processes do); `crash` uses two real processes.
//
//   bridge_test <case>     cases: see main()
//
// Most cases drive the body in manual mode (pump() between plugin calls),
// so they are deterministic. `realtime_*` runs a DAW-like callback thread
// against the body thread on the wall clock.
#include "bridge/HostBackend.hpp"
#include "device/DeviceSession.hpp"
#include "device/DeviceTimeline.hpp"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>
#include <string>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <process.h>
#endif

using namespace jamroom::bridge;
namespace wl = jamroom::audio::windows_lab;

static int failures = 0;
#define CHECK(c)                                                                     \
    do {                                                                             \
        if (!(c)) {                                                                  \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                  \
            ++failures;                                                              \
        }                                                                            \
    } while (0)

static std::string uniqueName(const char* tag) {
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = int(getpid());
#endif
    return std::string("jamroom-bridge-test-") + tag + "-" + std::to_string(pid) + "-" + std::to_string(nowUs() % 1000000);
}

// Two mappings of one region: plugin side and body side.
struct Pair {
    std::string name;
    SharedRegion plugin, body;
    explicit Pair(const char* tag) : name(uniqueName(tag)) {
        if (!plugin.open(name) || !body.open(name)) { std::printf("FAIL shared memory %s\n", name.c_str()); std::exit(1); }
    }
    ~Pair() { SharedRegion::unlink(name); }
};

// The deterministic cases run in virtual time: a test machine that stands still
// for a quarter of a second would otherwise end the session in the middle
// (hostAlive, recordStaleUs), as in Windows CI 52387257727.
static U vNow = 1000000000;
static const BridgeClock kVirtual{nullptr, [](void*) noexcept -> U { return vNow; }};
struct Client final : BridgeClient {
    Client(Region* r, U token) noexcept : BridgeClient(r, token) { setClock(kVirtual); }
};

// A device sink that echoes the captured stereo input to its output (no
// Audio Core): isolates the bridge for PCM integrity checks.
struct EchoSink final : wl::DeviceSink {
    float l[kMaxBlock]{}, r[kMaxBlock]{};
    std::atomic<int> captured{}, rendered{}, chans{};
    double rate{};
    int buffer{};
    wl::DeviceFault lastFault{wl::DeviceFault::none};
    void started(double rt, int b) noexcept override { rate = rt; buffer = b; }
    void capture(const float* const* ins, int channels, int frames) noexcept override {
        chans = channels;
        for (int i = 0; i < frames; ++i) { l[i] = ins[0][i]; r[i] = ins[channels > 1 ? 1 : 0][i]; }
        ++captured;
    }
    void render(float* const* outs, int channels, int frames) noexcept override {
        (void)channels;
        for (int i = 0; i < frames; ++i) { outs[0][i] = l[i]; outs[1][i] = r[i]; }
        ++rendered;
    }
    void fault(wl::DeviceFault reason) noexcept override { lastFault = reason; }
};

// Distinct deterministic signals per channel and frame (within the ceiling).
static float sigL(U f) { return 0.4f * float(std::sin(0.0137 * double(f))) ; }
static float sigR(U f) { return 0.3f * float(std::sin(0.0291 * double(f) + 1.0)); }

struct Daw {
    std::vector<float> inL, inR, outL, outR;
    U pos{};
    explicit Daw(int maxBlock) : inL(maxBlock), inR(maxBlock), outL(maxBlock), outR(maxBlock) {}
    // One process() call of n frames with signals at the plugin's frame axis.
    void call(BridgeClient& c, int n, bool stereoIn = true, bool silenceR = false) {
        for (int i = 0; i < n; ++i) {
            inL[i] = sigL(pos + U(i));
            inR[i] = silenceR ? 0.f : sigR(pos + U(i));
        }
        const float* ins[2]{inL.data(), inR.data()};
        float* outs[2]{outL.data(), outR.data()};
        c.process(ins, stereoIn ? 2 : 1, outs, 2, n);
        pos += U(n);
    }
};

static wl::DeviceRequest req(int inputs = 2, unsigned rate = 48000) { return {HostBackend::kName, rate, 0, 0, inputs, 0, ""}; }  // rate 0: the DAW's

// ------------------------------------------------------------------ cases

// Fixed blocks: output at position p+L is exactly the input of position p, both channels.
static void integrityFixed() {
    for (unsigned rate : {48000u, 44100u})  // BL-055
    for (int B : {64, 128, 256}) {
        Pair pr("fixed");
        Client c(pr.plugin.get(), 11);
        c.setMonitorInput(false);
        CHECK(c.activate(rate, B, 2, true));
        HostOptions o; o.manual = true; o.clock = kVirtual;
        HostBackend h(pr.body.get(), o);
        EchoSink sink;
        wl::Negotiated nego{};
        CHECK(h.open(req(2, rate == 48000 ? 48000 : 0), nego));
        CHECK(nego.rate == rate && nego.buffer == B && nego.inputs == 2);
        CHECK(h.start(sink));
        CHECK(sink.rate == rate && sink.buffer == B);
        Daw d(B);
        U checked = 0, bad = 0, nonzeroBefore = 0;
        const U first = d.pos;  // the first record's position (body prefill: L zeros)
        for (int k = 0; k < 400; ++k) {
            const U p = d.pos;
            d.call(c, B);
            for (int i = 0; i < B; ++i) {
                const U f = p + U(i);  // output frame f carries input frame f - L
                if (f >= first + U(B)) {
                    ++checked;
                    bad += d.outL[i] != sigL(f - U(B)) || d.outR[i] != sigR(f - U(B));
                } else {
                    nonzeroBefore += d.outL[i] != 0.f || d.outR[i] != 0.f;
                }
            }
            h.pump();
        }
        std::printf("integrity_fixed rate=%u B=%d latency_frames=%u checked=%llu bad=%llu underruns=%llu stale=%llu\n", rate, B, h.latencyFrames(),
                    (unsigned long long)checked, (unsigned long long)bad, (unsigned long long)pr.body.get()->downUnderrun.load(),
                    (unsigned long long)pr.body.get()->hostStale.load());
        CHECK(h.latencyFrames() == unsigned(B));
        CHECK(checked > 0 && bad == 0 && nonzeroBefore == 0);
        CHECK(pr.body.get()->downUnderrun.load() == 0);
        CHECK(!h.faulted());
        h.close();
    }
}

// Variable blocks 1..max with 0-frame calls in between: integrity at L = max.
static void integrityVariable() {
    const int maxB = 512;
    Pair pr("var");
    Client c(pr.plugin.get(), 12);
    c.setMonitorInput(false);
    CHECK(c.activate(48000, maxB, 2, true));
    HostOptions o; o.manual = true; o.clock = kVirtual;
    HostBackend h(pr.body.get(), o);
    EchoSink sink;
    wl::Negotiated nego{};
    CHECK(h.open(req(), nego) && h.start(sink));
    std::mt19937 rng(7);
    Daw d(maxB);
    U checked = 0, bad = 0, zeroCalls = 0;
    std::vector<int> sizes{1, 2, 3, 7, 31, 64, 100, 127, 128, 129, 255, 256, 333, 511, 512};
    const U first = 0;
    for (int k = 0; k < 3000; ++k) {
        if (k % 17 == 5) {  // a 0-frame (parameter-only) call
            const float* ins[2]{d.inL.data(), d.inR.data()};
            float* outs[2]{d.outL.data(), d.outR.data()};
            c.process(ins, 2, outs, 2, 0);
            ++zeroCalls;
            continue;
        }
        const int n = k < int(sizes.size()) ? sizes[std::size_t(k)] : int(1 + rng() % maxB);
        const U p = d.pos;
        d.call(c, n);
        for (int i = 0; i < n; ++i) {
            const U f = p + U(i);
            if (f >= first + U(maxB)) {
                ++checked;
                bad += d.outL[i] != sigL(f - U(maxB)) || d.outR[i] != sigR(f - U(maxB));
            }
        }
        h.pump();
    }
    std::printf("integrity_variable max=%d checked=%llu bad=%llu underruns=%llu zero_calls=%llu (counted %llu)\n", maxB,
                (unsigned long long)checked, (unsigned long long)bad, (unsigned long long)pr.body.get()->downUnderrun.load(),
                (unsigned long long)zeroCalls, (unsigned long long)pr.body.get()->zeroCalls.load());
    CHECK(checked > 0 && bad == 0);
    CHECK(pr.body.get()->downUnderrun.load() == 0);
    CHECK(pr.body.get()->zeroCalls.load() == zeroCalls);
    CHECK(!h.faulted());
}

// Stereo: L-only input -> R output exactly 0 (no crosstalk); mono buses.
static void stereo() {
    const int B = 128;
    {
        Pair pr("xtalk");
        Client c(pr.plugin.get(), 13);
        c.setMonitorInput(false);
        CHECK(c.activate(48000, B, 2, true));
        HostOptions o; o.manual = true; o.clock = kVirtual;
        HostBackend h(pr.body.get(), o);
        EchoSink sink;
        wl::Negotiated nego{};
        CHECK(h.open(req(), nego) && h.start(sink));
        Daw d(B);
        U leakR = 0, okL = 0;
        for (int k = 0; k < 100; ++k) {
            const U p = d.pos;
            d.call(c, B, true, true);  // R silent
            for (int i = 0; i < B; ++i) {
                leakR += d.outR[i] != 0.f;
                if (p + U(i) >= U(B)) okL += d.outL[i] == sigL(p + U(i) - U(B));
            }
            h.pump();
        }
        std::printf("stereo_crosstalk right_nonzero=%llu left_exact=%llu\n", (unsigned long long)leakR, (unsigned long long)okL);
        CHECK(leakR == 0 && okL == U(99 * B));
    }
    {
        // Mono DAW input: both planes carry it; the body sees L == R.
        Pair pr("monoin");
        Client c(pr.plugin.get(), 14);
        c.setMonitorInput(false);
        CHECK(c.activate(48000, B, 1, true));
        HostOptions o; o.manual = true; o.clock = kVirtual;
        HostBackend h(pr.body.get(), o);
        EchoSink sink;
        wl::Negotiated nego{};
        CHECK(h.open(req(2), nego) && h.start(sink));
        Daw d(B);
        U diff = 0;
        for (int k = 0; k < 20; ++k) {
            d.call(c, B, false);
            h.pump();
            for (int i = 0; i < B; ++i) diff += sink.l[i] != sink.r[i];
        }
        CHECK(diff == 0 && sink.chans == 2);
        // Mono output bus: (L+R)/2 of the remote.
        const float* ins[1]{d.inL.data()};
        float mono[B];
        float* outs[1]{mono};
        U badMono = 0;
        for (int k = 0; k < 10; ++k) {
            for (int i = 0; i < B; ++i) d.inL[i] = sigL(d.pos + U(i));
            const U p = d.pos;
            c.process(ins, 1, outs, 1, B);
            d.pos += B;
            for (int i = 0; i < B; ++i) {
                const float want = 0.5f * (sigL(p + U(i) - B) + sigL(p + U(i) - B));
                badMono += std::fabs(mono[i] - want) > 1e-7f;
            }
            h.pump();
        }
        std::printf("stereo_mono_buses mono_in_lr_diff=%llu mono_out_bad=%llu\n", (unsigned long long)diff, (unsigned long long)badMono);
        CHECK(badMono == 0);
    }
    {
        // A 1-channel capture request downmixes (L+R)/2 for the mono engine.
        Pair pr("downmix");
        Client c(pr.plugin.get(), 15);
        CHECK(c.activate(48000, B, 2, true));
        HostOptions o; o.manual = true; o.clock = kVirtual;
        HostBackend h(pr.body.get(), o);
        EchoSink sink;
        wl::Negotiated nego{};
        CHECK(h.open(req(1), nego) && h.start(sink));
        Daw d(B);
        const U p = d.pos;
        d.call(c, B);
        h.pump();
        U bad = 0;
        for (int i = 0; i < B; ++i) bad += std::fabs(sink.l[i] - 0.5f * (sigL(p + U(i)) + sigR(p + U(i)))) > 1e-7f;
        std::printf("stereo_downmix_for_mono_engine bad=%llu channels=%d\n", (unsigned long long)bad, sink.chans.load());
        CHECK(bad == 0 && sink.chans == 1);
    }
}

// Rates: 48 and 44.1 kHz (BL-055) are accepted, others refused. An owner that
// asks for one gets no other; one that asks for none (0) gets the DAW's.
// The plugin keeps passing the DAW input through, with no remote PCM.
static void rates() {
    for (unsigned rate : {44100u, 48000u, 96000u, 88200u, 32000u, 0u})
    for (unsigned asked : {0u, 48000u, 44100u}) {
        Pair pr("rate");
        Client c(pr.plugin.get(), 16);
        CHECK(c.activate(rate, 128, 2, true));
        HostOptions o; o.manual = true; o.clock = kVirtual;
        HostBackend h(pr.body.get(), o);
        wl::Negotiated nego{};
        const bool ok = h.open(req(2, asked), nego);
        std::printf("rate %u asked %u open=%d refusal=%s\n", rate, asked, int(ok), refusalName(h.refusal()));
        CHECK(ok == ((rate == 48000 || rate == 44100) && (!asked || asked == rate)));
        CHECK(!ok || (nego.rate == rate && pr.plugin.get()->hostRate.load() == rate));
        if (!ok) CHECK(h.refusal() == Refusal::rate && h.refusedRate() == rate);
        // Through DeviceSession too: a refused open is OpenError::backend, nothing runs.
        if (!ok) {
            HostBackend h2(pr.body.get(), o);
            wl::DeviceSession s(h2, jamroom::audio::MonotonicClock{nullptr, [](void*) noexcept { return vNow; }});
            CHECK(s.open(req(2, asked)) == wl::OpenError::backend);
            const auto st = c.status();
            CHECK(!st.hostAlive && st.hostRefusal == std::uint32_t(Refusal::rate) && st.hostRefusedRate == rate);
        }
        // Plugin output while no body serves: the dry input only.
        Daw d(128);
        d.call(c, 128);
        U bad = 0;
        for (int i = 0; i < 128; ++i) bad += d.outL[i] != d.inL[i] || d.outR[i] != d.inR[i];
        CHECK(bad == 0);
    }
}

// BL-022: the DAW activates the plugin again and again while the body opens. The
// block the body goes by is never older than the epoch it serves: an old one
// would stay (another return delay; or a rate the body refuses). A newer one is
// noticed at the next pump (`restarted`). More threads than cores: an opening
// is interrupted at any point (with two cores or more; on one it hardly is).
static void restartRace() {
    std::atomic<U> older{}, newer{}, opened{};
    std::vector<std::thread> threads;
    std::vector<std::unique_ptr<Region>> regions;
    std::vector<std::unique_ptr<std::atomic<U>>> before;  // the epoch before each opening
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    const unsigned pairs = std::max(4u, std::thread::hardware_concurrency());
    for (unsigned k = 0; k < pairs; ++k) {
        regions.push_back(std::make_unique<Region>());
        before.push_back(std::make_unique<std::atomic<U>>(0));
        Region* r = regions.back().get();
        auto* from = before.back().get();
        // The block tells the epoch, modulo 1000: at most 400 activations
        // during one opening, so that older and newer are not mistaken.
        threads.emplace_back([r, from, until] {
            BridgeClient c(r, 71);
            while (std::chrono::steady_clock::now() < until)
                for (int i = 0; i < 100; ++i) {
                    if (c.epoch() < from->load() + 400) c.activate(48000, 16 + int((c.epoch() + 1) % 1000), 1, true);
                    else std::this_thread::yield();
                }
        });
        threads.emplace_back([r, from, until, &older, &newer, &opened] {
            HostOptions o; o.manual = true;
            HostBackend h(r, o);
            wl::Negotiated nego{};
            while (std::chrono::steady_clock::now() < until)
                for (int i = 0; i < 100; ++i) {
                    from->store(r->pluginEpoch.load());
                    if (!h.open(req(), nego)) continue;
                    ++opened;
                    const unsigned ahead = (h.latencyFrames() - 16 + 1000 - unsigned(h.servedEpoch() % 1000)) % 1000;
                    if (ahead > 0) ++(ahead < 500 ? newer : older);
                }
        });
    }
    for (auto& t : threads) t.join();
    std::printf("restart_race opened=%llu with_an_older_block=%llu with_a_newer_block=%llu\n", (unsigned long long)opened.load(), (unsigned long long)older.load(), (unsigned long long)newer.load());
    CHECK(opened > 1000);
    CHECK(older == 0);
}

// BL-022: instance A is not called for a while, B takes the bridge over (another
// project). What A does after that is nothing to B: it is released, switched
// offline, called again, its Recover is pressed.
static void displaced() {
    static U now;
    now = 1000000000;
    const BridgeClock clock{nullptr, [](void*) noexcept { return now; }};
    for (const int what : {0, 1, 2, 3}) {
        Pair pr("displaced");
        BridgeClient a(pr.plugin.get(), 81), b(pr.plugin.get(), 82);
        for (auto* c : {&a, &b}) { c->setClock(clock); c->setMonitorInput(false); }
        HostOptions o; o.manual = true; o.clock = clock;
        HostBackend h(pr.body.get(), o);
        EchoSink sink;
        wl::Negotiated nego{};
        CHECK(a.activate(48000, 128, 2, true) && !b.activate(48000, 128, 2, true));
        CHECK(h.open(req(), nego) && h.start(sink));
        Daw da(128), db(128);
        for (int k = 0; k < 20; ++k) { da.call(a, 128); h.pump(); now += 2667; }
        now += 600000;
        CHECK(b.activate(48000, 128, 2, true));
        const U claim = pr.body.get()->pluginClaim.load();
        CHECK(b.activate(48000, 128, 2, true));  // prepared again: it keeps the bridge, by another claim
        CHECK(pr.body.get()->pluginClaim.load() != claim && pr.body.get()->pluginClaim.load() != 0);
        h.pump();
        CHECK(h.faulted() && h.lastFault() == wl::DeviceFault::restarted);
        h.close();
        CHECK(h.open(req(), nego) && h.start(sink));
        const U recovers = pr.body.get()->recoverRequests.load();
        U bad = 0, heard = 0;
        for (int k = 0; k < 400; ++k) {
            if (k == 100 && what == 0) a.deactivate();
            if (k == 100 && what == 1) a.setRealtime(false);
            if (k == 100 && what == 3) a.requestRecover();
            if (k >= 100 && what == 2) {
                da.call(a, 128);
                for (int i = 0; i < 128; ++i) bad += da.outL[i] != 0.f;  // nothing of B's
            }
            const U p = db.pos;
            db.call(b, 128);
            for (int i = 0; i < 128 && p >= 128; ++i) {
                bad += db.outL[i] != sigL(p + U(i) - 128);
                heard += db.outL[i] != 0.f;
            }
            h.pump();
            now += 2667;
        }
        std::printf("displaced case=%d faulted=%d bad=%llu heard=%llu\n", what, int(h.faulted()), (unsigned long long)bad, (unsigned long long)heard);
        CHECK(!h.faulted() && bad == 0 && heard > 40000);
        CHECK(!h.outputs().empty() && b.status().owner && !a.status().owner);
        CHECK(pr.body.get()->recoverRequests.load() == recovers);
    }
    // Two at once: one of them has it.
    auto r = std::make_unique<Region>();
    std::atomic<int> round{0}, done{0};
    U both = 0, none = 0;
    bool got[2]{};
    const int rounds = 2000;
    auto side = [&](int i) {
        BridgeClient c(r.get(), U(91 + i));
        for (int k = 1; k <= rounds; ++k) {
            while (round.load() < k) std::this_thread::yield();
            got[i] = c.activate(48000, 128, 1, true);
            ++done;
            while (round.load() < k + 1 && done.load() < 3) std::this_thread::yield();  // counted
            c.deactivate();
            ++done;
        }
    };
    std::thread t0(side, 0), t1(side, 1);
    for (int k = 1; k <= rounds; ++k) {
        done = 0;
        r->pluginBeatUs.store(0);  // as long ago
        round = k;
        while (done.load() < 2) std::this_thread::yield();
        both += got[0] && got[1];
        none += !got[0] && !got[1];
        ++done;
        while (done.load() < 5) std::this_thread::yield();
    }
    round = rounds + 1;
    t0.join();
    t1.join();
    std::printf("displaced at_once rounds=%d both=%llu none=%llu\n", rounds, (unsigned long long)both, (unsigned long long)none);
    CHECK(both == 0 && none == 0);
}

// Re-activation (block size change, rate change): a new epoch; the body faults
// `restarted`; nothing of the old epoch plays; a reopened body serves the new one.
static void restartEpoch() {
    Pair pr("epoch");
    Client c(pr.plugin.get(), 17);
    c.setMonitorInput(false);
    CHECK(c.activate(48000, 128, 2, true));
    HostOptions o; o.manual = true; o.clock = kVirtual;
    auto h = std::make_unique<HostBackend>(pr.body.get(), o);
    EchoSink sink;
    wl::Negotiated nego{};
    CHECK(h->open(req(), nego) && h->start(sink));
    Daw d(256);
    for (int k = 0; k < 10; ++k) { d.call(c, 128); h->pump(); }
    const U e1 = c.epoch();
    // Block size change: the DAW re-prepares the plugin.
    CHECK(c.activate(48000, 256, 2, true));
    CHECK(c.epoch() == e1 + 1);
    d.pos = 0;
    U remoteNonZero = 0;
    for (int k = 0; k < 5; ++k) {
        d.call(c, 256);
        for (int i = 0; i < 256; ++i) remoteNonZero += d.outL[i] != 0.f || d.outR[i] != 0.f;
        h->pump();
    }
    std::printf("restart_epoch fault=%d remote_nonzero_after_reactivation=%llu\n", int(h->lastFault()), (unsigned long long)remoteNonZero);
    CHECK(h->faulted() && h->lastFault() == wl::DeviceFault::restarted && sink.lastFault == wl::DeviceFault::restarted);
    CHECK(remoteNonZero == 0);
    h->close();
    // The owner reopens: new latency 256, integrity again.
    h = std::make_unique<HostBackend>(pr.body.get(), o);
    EchoSink sink2;
    CHECK(h->open(req(), nego) && h->start(sink2));
    CHECK(nego.buffer == 256 && h->latencyFrames() == 256);
    const U first = d.pos;
    U bad = 0, checked = 0;
    for (int k = 0; k < 50; ++k) {
        const U p = d.pos;
        d.call(c, 256);
        for (int i = 0; i < 256; ++i)
            if (p + U(i) >= first + 256 + 256) {  // the first record after reopen is the one written now
                ++checked;
                bad += d.outL[i] != sigL(p + U(i) - 256) || d.outR[i] != sigR(p + U(i) - 256);
            }
        h->pump();
    }
    CHECK(checked > 0 && bad == 0);
    // Rate change to 44.1 kHz: restarted.
    CHECK(c.activate(44100, 256, 2, true));
    h->pump();
    CHECK(h->lastFault() == wl::DeviceFault::restarted);
    h->close();
    HostBackend h3(pr.body.get(), o);
    CHECK(!h3.open(req(), nego) && h3.refusal() == Refusal::rate);  // the owner asked for 48 kHz
    // BL-055: one that takes the DAW's rate serves it, and the next change ends that too.
    CHECK(h3.open(req(2, 0), nego) && nego.rate == 44100 && c.status().hostRefusal == 0);
    EchoSink sink3;
    CHECK(h3.start(sink3) && sink3.rate == 44100);
    d.pos = 0;
    U bad3 = 0, checked3 = 0;
    for (int k = 0; k < 50; ++k) {
        const U p = d.pos;
        d.call(c, 256);
        for (int i = 0; i < 256; ++i)
            if (p + U(i) >= 256) {
                ++checked3;
                bad3 += d.outL[i] != sigL(p + U(i) - 256) || d.outR[i] != sigR(p + U(i) - 256);
            }
        h3.pump();
    }
    CHECK(checked3 > 0 && bad3 == 0);
    CHECK(c.activate(96000, 256, 2, true));
    h3.pump();
    CHECK(h3.lastFault() == wl::DeviceFault::restarted);
    h3.close();
    CHECK(!h3.open(req(2, 0), nego) && h3.refusal() == Refusal::rate && h3.refusedRate() == 96000);
    std::printf("restart_epoch reopen_checked=%llu bad=%llu rate_change_refused=%s\n", (unsigned long long)checked,
                (unsigned long long)bad, refusalName(h3.refusal()));
}

// Offline rendering: the body faults `stopped`, no record is sent, the plugin passes the input through.
static void offline() {
    Pair pr("offline");
    Client c(pr.plugin.get(), 18);
    CHECK(c.activate(48000, 128, 2, true));
    HostOptions o; o.manual = true; o.clock = kVirtual;
    HostBackend h(pr.body.get(), o);
    EchoSink sink;
    wl::Negotiated nego{};
    CHECK(h.open(req(), nego) && h.start(sink));
    Daw d(128);
    for (int k = 0; k < 5; ++k) { d.call(c, 128); h.pump(); }
    c.setRealtime(false);
    const U w0 = pr.body.get()->upWrite.load();
    U bad = 0;
    for (int k = 0; k < 20; ++k) {
        d.call(c, 128);
        for (int i = 0; i < 128; ++i) bad += d.outL[i] != d.inL[i] || d.outR[i] != d.inR[i];
    }
    h.pump();
    std::printf("offline fault=%d records_while_offline=%llu dry_bad=%llu\n", int(h.lastFault()),
                (unsigned long long)(pr.body.get()->upWrite.load() - w0), (unsigned long long)bad);
    CHECK(h.lastFault() == wl::DeviceFault::stopped);
    CHECK(pr.body.get()->upWrite.load() == w0 && bad == 0);
    // And a DAW opening the plugin offline from the start: the body has nothing to open.
    Pair pr2("offline2");
    Client c2(pr2.plugin.get(), 19);
    CHECK(c2.activate(48000, 128, 2, false));
    HostBackend h2(pr2.body.get(), o);
    CHECK(!h2.open(req(), nego) && h2.refusal() == Refusal::noPlugin);
}

// Stop and resume: the DAW stops calling (stalled), releases (disconnected).
static void stopResume() {
    Pair pr("stop");
    Client c(pr.plugin.get(), 20);
    c.setMonitorInput(false);
    CHECK(c.activate(48000, 128, 2, true));
    HostOptions o; o.manual = true; o.clock = kVirtual; o.recordStaleUs = 30000;
    auto h = std::make_unique<HostBackend>(pr.body.get(), o);
    EchoSink sink;
    wl::Negotiated nego{};
    CHECK(h->open(req(), nego) && h->start(sink));
    Daw d(128);
    for (int k = 0; k < 10; ++k) { d.call(c, 128); h->pump(); }
    vNow += 60000;  // the DAW stops calling (plugin still claimed)
    h->pump();
    const auto f1 = h->lastFault();
    h->close();
    // Resume: the owner reopens (same epoch), output starts with the L prefill.
    h = std::make_unique<HostBackend>(pr.body.get(), o);
    EchoSink sink2;
    CHECK(h->open(req(), nego) && h->start(sink2));
    const U first = d.pos;
    U bad = 0, checked = 0, staleBefore = 0;
    for (int k = 0; k < 30; ++k) {
        const U p = d.pos;
        d.call(c, 128);
        for (int i = 0; i < 128; ++i) {
            const U f = p + U(i);
            if (f >= first + 128) { ++checked; bad += d.outL[i] != sigL(f - 128); }
            else staleBefore += d.outL[i] != 0.f;
        }
        h->pump();
    }
    // Release (DAW closes the project / removes the plugin).
    c.deactivate();
    h->pump();
    const auto f2 = h->lastFault();
    std::printf("stop_resume stall_fault=%d resume_checked=%llu bad=%llu stale_before=%llu release_fault=%d\n", int(f1),
                (unsigned long long)checked, (unsigned long long)bad, (unsigned long long)staleBefore, int(f2));
    CHECK(f1 == wl::DeviceFault::stalled);
    CHECK(checked > 0 && bad == 0 && staleBefore == 0);
    CHECK(f2 == wl::DeviceFault::disconnected);
}

// The body goes away (crash: no clean close) and a new body attaches: the
// plugin plays nothing meanwhile and nothing of the old body afterwards.
static void bodyRestart() {
    Pair pr("body");
    Client c(pr.plugin.get(), 21);
    c.setMonitorInput(false);
    CHECK(c.activate(48000, 128, 2, true));
    HostOptions o; o.manual = true; o.clock = kVirtual;
    auto h = std::make_unique<HostBackend>(pr.body.get(), o);
    EchoSink sink;
    wl::Negotiated nego{};
    CHECK(h->open(req(), nego) && h->start(sink));
    Daw d(128);
    for (int k = 0; k < 10; ++k) { d.call(c, 128); h->pump(); }
    // Crash: the body stops beating, its state stays "running" in the region.
    vNow += 300000;
    const U w0 = pr.body.get()->upWrite.load();
    U remote = 0;
    for (int k = 0; k < 5; ++k) {
        d.call(c, 128);
        for (int i = 0; i < 128; ++i) remote += d.outL[i] != 0.f;
    }
    const bool aliveSeen = c.status().hostAlive;
    const U sentWhileDead = pr.body.get()->upWrite.load() - w0;
    // A new body (the old object is abandoned without close, as after a crash).
    HostBackend* leaked = h.release();
    (void)leaked;  // its thread never ran (manual); not closed on purpose
    HostBackend h2(pr.body.get(), o);
    EchoSink sink2;
    CHECK(h2.open(req(), nego) && h2.start(sink2));
    const U first = d.pos;
    U bad = 0, checked = 0, before = 0;
    for (int k = 0; k < 30; ++k) {
        const U p = d.pos;
        d.call(c, 128);
        for (int i = 0; i < 128; ++i) {
            const U f = p + U(i);
            if (f >= first + 128) { ++checked; bad += d.outL[i] != sigL(f - 128); }
            else before += d.outL[i] != 0.f;
        }
        h2.pump();
    }
    std::printf("body_restart host_alive_seen=%d remote_while_dead=%llu records_while_dead=%llu new_body_checked=%llu bad=%llu before=%llu\n",
                int(aliveSeen), (unsigned long long)remote, (unsigned long long)sentWhileDead, (unsigned long long)checked,
                (unsigned long long)bad, (unsigned long long)before);
    CHECK(!aliveSeen && remote == 0 && sentWhileDead == 0);
    CHECK(checked > 0 && bad == 0 && before == 0);
    h2.close();
    delete leaked;
}

// Two plugin instances: the second is a pass-through until the first releases;
// a stale claim (owner gone without release) is taken over with a new epoch.
static void multiInstance() {
    Pair pr("multi");
    Client a(pr.plugin.get(), 31), b(pr.plugin.get(), 32);
    CHECK(a.activate(48000, 128, 2, true));
    CHECK(!b.activate(48000, 128, 2, true));
    CHECK(pr.body.get()->busyInstances.load() == 1);
    Daw d(128);
    d.call(b, 128);
    U bad = 0;
    for (int i = 0; i < 128; ++i) bad += d.outL[i] != d.inL[i];
    CHECK(bad == 0);  // busy instance: dry input only
    a.deactivate();
    CHECK(b.activate(48000, 128, 2, true));
    const U eb = b.epoch();
    // b "crashes" (no release): its heartbeat goes stale; a takes over.
    Client* lost = new Client(pr.plugin.get(), 33);
    CHECK(!lost->activate(48000, 128, 2, true));
    delete lost;
    vNow += 600000;
    CHECK(a.activate(48000, 128, 2, true));
    std::printf("multi_instance busy=%llu takeover_epoch=%llu->%llu\n", (unsigned long long)pr.body.get()->busyInstances.load(),
                (unsigned long long)eb, (unsigned long long)a.epoch());
    CHECK(a.owner() && a.epoch() == eb + 1);
}

// Up ring overflow (body too slow) and plugin underrun: no stale PCM, faults as documented.
static void overflowUnderrun() {
    Pair pr("ovf");
    Client c(pr.plugin.get(), 40);
    c.setMonitorInput(false);
    CHECK(c.activate(48000, 64, 2, true));
    HostOptions o; o.manual = true; o.clock = kVirtual; o.underrunFault = 0;  // count only, for this case
    HostBackend h(pr.body.get(), o);
    EchoSink sink;
    wl::Negotiated nego{};
    CHECK(h.open(req(), nego) && h.start(sink));
    Daw d(64);
    for (int k = 0; k < 4; ++k) { d.call(c, 64); h.pump(); }
    // Underrun: two plugin calls between pumps. The second finds nothing new.
    const U u0 = pr.body.get()->downUnderrun.load();
    d.call(c, 64);
    U remoteSecond = 0;
    d.call(c, 64);
    for (int i = 0; i < 64; ++i) remoteSecond += d.outL[i] != 0.f;
    const U u1 = pr.body.get()->downUnderrun.load();
    h.pump();  // writes both late blocks (for positions already passed)
    // Next call: plays its own position (written), not the late older frames.
    const U p = d.pos;
    d.call(c, 64);
    U bad = 0;
    for (int i = 0; i < 64; ++i) bad += d.outL[i] != sigL(p + U(i) - 64);
    std::printf("underrun counted=%llu remote_in_underrun=%llu next_block_bad=%llu\n", (unsigned long long)(u1 - u0),
                (unsigned long long)remoteSecond, (unsigned long long)bad);
    CHECK(u1 - u0 == 1 && remoteSecond == 0);
    // After an underrun the next block is late-written data for an earlier position? It must be exact for its own position.
    CHECK(bad == 0);
    h.pump();
    // Overflow: 40 calls without the body: 32 slots, 8 dropped -> a gap -> stalled.
    for (int k = 0; k < 40; ++k) d.call(c, 64);
    const U ovf = pr.body.get()->upOverflow.load();
    for (int k = 0; k < 3; ++k) h.pump();
    std::printf("overflow dropped=%llu fault=%d gaps=%llu\n", (unsigned long long)ovf, int(h.lastFault()),
                (unsigned long long)pr.body.get()->hostGaps.load());
    CHECK(ovf >= 8 && h.lastFault() == wl::DeviceFault::stalled);
    // After the fault: nothing plays (down end reset).
    U after = 0;
    for (int k = 0; k < 5; ++k) { d.call(c, 64); for (int i = 0; i < 64; ++i) after += d.outL[i] != 0.f; h.pump(); }
    CHECK(after == 0);
    // Consecutive underruns fault the session (default 8).
    Pair pr2("urun");
    Client c2(pr2.plugin.get(), 41);
    CHECK(c2.activate(48000, 64, 2, true));
    HostOptions o2; o2.manual = true; o2.clock = kVirtual;
    HostBackend h2(pr2.body.get(), o2);
    EchoSink s2;
    CHECK(h2.open(req(), nego) && h2.start(s2));
    Daw d2(64);
    d2.call(c2, 64); h2.pump();
    for (int k = 0; k < 12; ++k) { d2.call(c2, 64); d2.call(c2, 64); h2.pump(); }  // the body keeps falling behind
    std::printf("underrun_run fault=%d\n", int(h2.lastFault()));
    CHECK(h2.lastFault() == wl::DeviceFault::stalled);
}

// What the body writes is untrusted: NaN -> 0, > ceiling -> 0.5.
static void ceiling() {
    Pair pr("ceil");
    Client c(pr.plugin.get(), 50);
    c.setMonitorInput(false);
    CHECK(c.activate(48000, 64, 2, true));
    HostOptions o; o.manual = true; o.clock = kVirtual;
    HostBackend h(pr.body.get(), o);
    struct Loud final : wl::DeviceSink {
        void started(double, int) noexcept override {}
        void render(float* const* outs, int, int frames) noexcept override {
            for (int i = 0; i < frames; ++i) { outs[0][i] = 0.9f; outs[1][i] = (i % 2) ? std::nanf("") : -3.f; }
        }
        void fault(wl::DeviceFault) noexcept override {}
    } loud;
    wl::Negotiated nego{};
    CHECK(h.open(req(0), nego) && h.start(loud));
    Daw d(64);
    float maxAbs = 0;
    bool finiteAll = true;
    for (int k = 0; k < 10; ++k) {
        d.call(c, 64);
        for (int i = 0; i < 64; ++i) {
            maxAbs = std::max({maxAbs, std::fabs(d.outL[i]), std::fabs(d.outR[i])});
            finiteAll &= std::isfinite(d.outL[i]) && std::isfinite(d.outR[i]);
        }
        h.pump();
    }
    std::printf("ceiling max_abs=%g finite=%d\n", double(maxAbs), int(finiteAll));
    CHECK(maxAbs <= 0.5f && maxAbs > 0.4f && finiteAll);
}

// Safety stop and Recover from the plugin: local mute at once, body requests counted.
static void safetyStop() {
    Pair pr("safety");
    Client c(pr.plugin.get(), 60);
    c.setMonitorInput(false);
    CHECK(c.activate(48000, 64, 2, true));
    HostOptions o; o.manual = true; o.clock = kVirtual;
    HostBackend h(pr.body.get(), o);
    EchoSink sink;
    wl::Negotiated nego{};
    CHECK(h.open(req(), nego) && h.start(sink));
    Daw d(64);
    for (int k = 0; k < 5; ++k) { d.call(c, 64); h.pump(); }
    c.requestStop();
    U remote = 0;
    for (int k = 0; k < 10; ++k) { d.call(c, 64); for (int i = 0; i < 64; ++i) remote += d.outL[i] != 0.f; h.pump(); }
    CHECK(remote == 0 && pr.body.get()->stopRequests.load() == 1);
    c.requestRecover();
    U back = 0;
    for (int k = 0; k < 5; ++k) { d.call(c, 64); for (int i = 0; i < 64; ++i) back += d.outL[i] != 0.f; h.pump(); }
    std::printf("safety_stop remote_after_stop=%llu stop_requests=%llu recover_requests=%llu remote_after_recover=%llu\n",
                (unsigned long long)remote, (unsigned long long)pr.body.get()->stopRequests.load(),
                (unsigned long long)pr.body.get()->recoverRequests.load(), (unsigned long long)back);
    CHECK(pr.body.get()->recoverRequests.load() == 1 && back > 0);
    // BL-057: what the body is told to do. Both pressed before it looks: the Stop alone.
    unsigned stops = 0, recovers = 0;
    h.takeRequests(stops, recovers);  // the first look: what was pressed before does nothing
    const auto told = [&](unsigned a, unsigned b) { h.takeRequests(stops, recovers); return stops == a && recovers == b; };
    CHECK(told(0, 0));
    c.requestRecover();
    CHECK(told(0, 1));
    c.requestRecover();
    c.requestStop();
    CHECK(told(1, 0));
    CHECK(told(0, 0));  // the Recover before the Stop does not come later either
    c.requestRecover();
    CHECK(told(0, 1));
}

// Bypass: output = input exactly, no remote; zero records keep the body's time running.
static void bypass() {
    Pair pr("bypass");
    Client c(pr.plugin.get(), 65);
    c.setMonitorInput(false);
    CHECK(c.activate(48000, 64, 2, true));
    HostOptions o; o.manual = true; o.clock = kVirtual;
    HostBackend h(pr.body.get(), o);
    EchoSink sink;
    wl::Negotiated nego{};
    CHECK(h.open(req(), nego) && h.start(sink));
    Daw d(64);
    for (int k = 0; k < 5; ++k) { d.call(c, 64); h.pump(); }
    c.setBypassed(true);
    const U r0 = pr.body.get()->hostRecords.load();
    U notDry = 0, sentNonZero = 0;
    for (int k = 0; k < 20; ++k) {
        d.call(c, 64);
        for (int i = 0; i < 64; ++i) notDry += d.outL[i] != d.inL[i] || d.outR[i] != d.inR[i];
        h.pump();
        for (int i = 0; i < 64; ++i) sentNonZero += sink.l[i] != 0.f || sink.r[i] != 0.f;
    }
    const U records = pr.body.get()->hostRecords.load() - r0;
    c.setBypassed(false);
    std::printf("bypass not_dry=%llu sent_nonzero=%llu records_while_bypassed=%llu fault=%d\n", (unsigned long long)notDry,
                (unsigned long long)sentNonZero, (unsigned long long)records, int(h.lastFault()));
    CHECK(notDry == 0 && sentNonZero == 0 && records == 20 && !h.faulted());
}

// ASIO Direct <-> VST mode: a Standalone body sees an active plugin (and nothing
// when none is active; the check creates no region).
static void modeSwitch() {
    const std::string name = uniqueName("mode");
    const bool before = bridgePluginActive(name.c_str());
    SharedRegion probe;
    const bool createdByCheck = probe.open(name, false);
    Pair pr("mode");  // another name: this test's own plugin region
    const bool idle = bridgePluginActive(pr.name.c_str());
    BridgeClient c(pr.plugin.get(), 66);
    CHECK(c.activate(48000, 128, 2, true));
    const bool active = bridgePluginActive(pr.name.c_str());
    c.setRealtime(false);
    const bool offline = bridgePluginActive(pr.name.c_str());
    c.setRealtime(true);
    c.deactivate();
    const bool released = bridgePluginActive(pr.name.c_str());
    std::printf("mode_switch no_region=%d check_created_region=%d idle=%d active=%d offline=%d released=%d\n", int(before),
                int(createdByCheck), int(idle), int(active), int(offline), int(released));
    CHECK(!before && !createdByCheck && !idle && active && !offline && !released);
}

// Through the real DeviceSession: output locked on open (zeros reach the
// plugin) until an explicit Recover; faults close the session.
static void session() {
    Pair pr("session");
    Client c(pr.plugin.get(), 70);
    c.setMonitorInput(false);
    CHECK(c.activate(48000, 128, 2, true));
    HostOptions o; o.manual = true; o.clock = kVirtual;
    HostBackend h(pr.body.get(), o);
    wl::DeviceSession s(h, jamroom::audio::MonotonicClock{nullptr, [](void*) noexcept { return vNow; }});
    CHECK(s.list().size() == 1);
    CHECK(s.open(req()) == wl::OpenError::none);
    Daw d(128);
    U nonzero = 0;
    for (int k = 0; k < 50; ++k) { d.call(c, 128); for (int i = 0; i < 128; ++i) nonzero += d.outL[i] != 0.f || d.outR[i] != 0.f; h.pump(); }
    const auto silenced = s.silenced();
    CHECK(nonzero == 0 && silenced > 0);
    // Re-activation -> restarted fault -> service() closes the session (faulted).
    CHECK(c.activate(48000, 128, 2, true));
    h.pump();
    CHECK(s.service() == wl::DeviceState::faulted && s.fault() == wl::DeviceFault::restarted);
    std::printf("session locked_nonzero=%llu silenced=%llu fault_after_reactivation=%d\n", (unsigned long long)nonzero,
                (unsigned long long)silenced, int(s.fault()));
    s.close();
    // With no plugin attached, the list is empty and open fails (no device opened).
    c.deactivate();
    CHECK(s.list().empty() && s.open(req()) == wl::OpenError::notListed);
}

// Oversized DAW blocks (> 1024): pass-through, the body refuses; in-place buffers.
static void oversizeInPlace() {
    Pair pr("big");
    Client c(pr.plugin.get(), 80);
    CHECK(c.activate(48000, 2048, 2, true));
    HostOptions o; o.manual = true; o.clock = kVirtual;
    HostBackend h(pr.body.get(), o);
    wl::Negotiated nego{};
    // The plugin claims and publishes its clamped block (1024) but stays a pass-through
    // for blocks above 1024; a 2048 DAW block is processed dry in chunks.
    std::vector<float> L(2048), R(2048);
    for (int i = 0; i < 2048; ++i) { L[i] = sigL(U(i)); R[i] = sigR(U(i)); }
    float* io[2]{L.data(), R.data()};  // in place: ins == outs
    c.process(io, 2, io, 2, 2048);
    U bad = 0;
    for (int i = 0; i < 2048; ++i) bad += L[i] != sigL(U(i)) || R[i] != sigR(U(i));
    std::printf("oversize_in_place dry_bad=%llu\n", (unsigned long long)bad);
    CHECK(bad == 0);
    (void)h;
    (void)nego;
    // In place with the bridge active (monitor on): dry + remote, input not corrupted by the output write.
    Pair pr2("inplace");
    Client c2(pr2.plugin.get(), 81);
    CHECK(c2.activate(48000, 64, 1, true));  // mono in place: one buffer
    HostOptions o2; o2.manual = true; o2.clock = kVirtual;
    HostBackend h2(pr2.body.get(), o2);
    EchoSink sink;
    CHECK(h2.open(req(), nego) && h2.start(sink));
    float buf[2][64];
    U pos = 0, bad2 = 0;
    for (int k = 0; k < 20; ++k) {
        for (int i = 0; i < 64; ++i) buf[0][i] = buf[1][i] = sigL(pos + U(i));
        float* io2[2]{buf[0], buf[1]};
        c2.process(io2, 2, io2, 2, 64);
        if (k >= 2)
            for (int i = 0; i < 64; ++i) bad2 += std::fabs(buf[0][i] - (sigL(pos + U(i)) + sigL(pos + U(i) - 64))) > 1e-6f;
        pos += 64;
        h2.pump();
    }
    std::printf("in_place_monitor bad=%llu\n", (unsigned long long)bad2);
    CHECK(bad2 == 0);
}

#ifndef _WIN32
// Two real processes: the plugin side in a child, killed with SIGKILL. The
// body sees `disconnected`; a new instance takes the stale claim over.
static void crash() {
    const std::string name = uniqueName("crash");
    SharedRegion body;
    CHECK(body.open(name));
    const pid_t child = fork();
    if (child == 0) {
        SharedRegion m;
        if (!m.open(name)) _exit(2);
        BridgeClient c(m.get(), 90);
        if (!c.activate(48000, 128, 2, true)) _exit(3);
        Daw d(128);
        for (;;) {  // a DAW calling every 2.667 ms
            d.call(c, 128);
            std::this_thread::sleep_for(std::chrono::microseconds(2667));
        }
    }
    // Body in this process, with its own thread.
    for (int i = 0; i < 200 && !pluginAlive(*body.get(), nowUs()); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    HostOptions o;
    o.recordStaleUs = 100000;
    HostBackend h(body.get(), o);
    EchoSink sink;
    wl::Negotiated nego{};
    CHECK(h.open(req(), nego) && h.start(sink));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const int captured = sink.captured.load();
    kill(child, SIGKILL);
    int st = 0;
    waitpid(child, &st, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    const auto f = h.lastFault();
    h.close();
    // A new plugin instance (another DAW process) takes the stale claim over.
    BridgeClient c2(body.get(), 91);
    const U before = body.get()->pluginEpoch.load();
    const bool took = c2.activate(48000, 128, 2, true);
    std::printf("crash records_before_kill=%d fault=%d (disconnected=%d) takeover=%d epoch=%llu->%llu\n", captured, int(f),
                int(wl::DeviceFault::disconnected), int(took), (unsigned long long)before, (unsigned long long)c2.epoch());
    CHECK(captured > 50);
    CHECK(f == wl::DeviceFault::disconnected || f == wl::DeviceFault::stalled);
    CHECK(took && c2.epoch() == before + 1);
    SharedRegion::unlink(name);
}
#endif

// Real time: a DAW-like thread calls the plugin every block period; the body
// runs its own thread (polling). Measures the up-path wake latency (plugin
// callback entry -> body processing), underruns, overflows and integrity.
static int realtime(int B, double seconds, unsigned margin, WakeMode wake) {
    Pair pr("rt");
    BridgeClient c(pr.plugin.get(), 100);
    c.setMonitorInput(false);
    c.setWakeHandle(pr.plugin.wakeHandle());
    CHECK(c.activate(48000, B, 2, true));
    HostOptions o;
    o.underrunFault = 0;  // count, do not fault: this measures the bridge alone
    o.marginFrames = margin;
    o.wake = wake;
    o.wakeHandle = pr.body.wakeHandle();
    const U L = U(B) + margin;
    HostBackend h(pr.body.get(), o);
    EchoSink sink;
    wl::Negotiated nego{};
    CHECK(h.open(req(), nego) && h.start(sink));
    std::atomic<bool> go{true};
    const U t0 = nowUs();
    U checked = 0, bad = 0, calls = 0;
    U lateCalls = 0;
    std::thread daw([&] {
        Daw d(B);
        const U period = U(double(B) * 1e6 / 48000.0);
        U next = nowUs() + 10000;
        const U first = d.pos;
        bool started = false;
        U startPos = 0;
        while (go.load()) {
            while (nowUs() + 300 < next) preciseSleepUs(200);
            while (nowUs() < next) {}
            if (nowUs() > next + period / 2) ++lateCalls;
            const U p = d.pos;
            d.call(c, B);
            ++calls;
            // Integrity once the body serves (after its first record and the L prefill).
            const U fp = pr.body.get()->hostFirstPos.load();
            if (!started && h.servedEpoch() == c.epoch() && pr.body.get()->hostRecords.load() > 0) { started = true; startPos = fp + L; }
            if (started)
                for (int i = 0; i < B; ++i) {
                    const U f = p + U(i);
                    if (f < startPos + U(B)) continue;
                    const bool gotL = d.outL[i] == sigL(f - L), zero = d.outL[i] == 0.f && d.outR[i] == 0.f;
                    ++checked;
                    bad += !(gotL && d.outR[i] == sigR(f - L)) && !zero;  // an underrun block is zeros, never wrong PCM
                }
            next += period;
            (void)first;
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(int(seconds * 1000)));
    go.store(false);
    daw.join();
    h.stop();
    const auto& w = h.wake();
    const auto* rg = pr.body.get();
    std::printf("realtime wake=%s p999=%.0f body_cpu_pct=%.2f body_waits=%llu daw_signals=%llu daw_signal_ns_mean=%.0f max=%llu late_records=%llu\n",
                wakeName(wake), w.q(0.999), double(h.cpuUs()) / 1e4 / seconds, (unsigned long long)h.waits(),
                (unsigned long long)rg->wakeSignals.load(), rg->wakeSignals.load() ? double(rg->wakeSignalNsSum.load()) / double(rg->wakeSignals.load()) : 0.0,
                (unsigned long long)rg->wakeSignalNsMax.load(), (unsigned long long)h.lateRecords());
    printUnderruns(h, t0);
    // Poll and hybrid make no system call on the DAW thread.
    if (wake != WakeMode::event) CHECK(rg->wakeSignals.load() == 0);
    std::printf("realtime margin=%u ", margin);
    std::printf("realtime B=%d seconds=%.0f calls=%llu records=%llu bridge_latency_frames=%u (%.3f ms) up_wake_us p50=%.0f p95=%.0f p99=%.0f max=%llu "
                "underruns=%llu overflows=%llu daw_late_calls=%llu checked=%llu wrong_pcm=%llu fault=%d stall=%s\n",
                B, seconds, (unsigned long long)calls, (unsigned long long)pr.body.get()->hostRecords.load(), h.latencyFrames(),
                double(h.latencyFrames()) * 1000.0 / 48000.0, w.q(0.5), w.q(0.95), w.q(0.99), (unsigned long long)w.maxUs,
                (unsigned long long)pr.body.get()->downUnderrun.load(), (unsigned long long)pr.body.get()->upOverflow.load(),
                (unsigned long long)lateCalls, (unsigned long long)checked, (unsigned long long)bad, int(h.lastFault()),
                stallName(h.stallCause()));
    CHECK(checked > 0 && bad == 0);
    // The bridge must keep up, not only stay correct: underruns (the body
    // woke later than L) and late mock-DAW calls (the measurement itself is
    // invalid) each at most 1 % of the calls.
    CHECK(pr.body.get()->downUnderrun.load() * 100 <= calls);
    CHECK(lateCalls * 100 <= calls);
    CHECK(!h.faulted());
    return 0;
}

// 4.5.5j.1 CP1: the DAW's callback entry time on the engine's device time
// axis. A supplied time is used on the axis only, and only if it is not in
// the future and not older than the previous point; the deadline of the
// callback stays the body's own processing time, and a record handled after
// its return-path deadline (DAW entry + L) counts as late, never on time.
static void timeAxis() {
    for (int daw = 0; daw < 2; ++daw) {
        Pair pr(daw ? "axisd" : "axisb");
        Client c(pr.plugin.get(), 80);
        CHECK(c.activate(48000, 128, 2, true));
        HostOptions o;
        o.manual = true; o.clock = kVirtual;
        o.dawTime = daw == 1;
        HostBackend h(pr.body.get(), o);
        wl::DeviceSession s(h, jamroom::audio::MonotonicClock{nullptr, [](void*) noexcept { return vNow; }});
        wl::DeviceTimeline tl;
        s.setTimeline(&tl);
        CHECK(s.open(req()) == wl::OpenError::none);
        Daw d(128);
        Region& r = *pr.body.get();
        const auto lastRecord = [&]() -> UpRecord& { return r.up[(r.upWrite.load() - 1) % kUpSlots]; };
        // 1. Normal records: the axis point is the DAW entry (daw) or the processing time (body).
        d.call(c, 128);
        const U t1 = lastRecord().tUs;
        vNow += 3000;
        const U before = vNow;
        h.pump();
        wl::DeviceTimeline::Point p{};
        CHECK(tl.read(p) && p.frames == 0);
        if (daw) CHECK(p.us == t1);
        else CHECK(p.us >= before);
        // 2. A record handled after the plugin already played past its
        // output position (the plugin's next call found nothing): late, and
        // never "on time"; the following record is on time.
        d.call(c, 128);
        const U lateBefore = h.lateRecords(), underBefore = r.downUnderrun.load();
        vNow += 3000;  // > L (2.667 ms) after the entry
        d.call(c, 128);  // reads position 256: record 128's output, not written yet
        CHECK(r.downUnderrun.load() == underBefore + 1);
        h.pump();
        CHECK(h.lateRecords() == lateBefore + 1);
        // 3. A supplied time in the future (untrusted value) is rejected: the axis keeps the processing time.
        d.call(c, 128);
        lastRecord().tUs = vNow + 1000000;
        const U before3 = vNow;
        h.pump();
        CHECK(tl.read(p) && p.frames == 384);
        CHECK(p.us >= before3 && p.us < before3 + 500000);
        // 4. A supplied time older than the previous point is rejected (the axis never runs backwards).
        d.call(c, 128);
        lastRecord().tUs = 1;
        h.pump();
        wl::DeviceTimeline::Point q{};
        CHECK(tl.read(q) && q.frames == 512 && q.us >= p.us);
        if (daw) CHECK(s.axisSupplied() == 3 && s.axisRejected() == 2);
        else CHECK(s.axisSupplied() == 0 && s.axisRejected() == 0);
        // The output stays locked (no Recover): the axis changes nothing of the gates.
        CHECK(s.handedOff() == 0);
        std::printf("time_axis axis=%s supplied=%llu rejected=%llu late_records=%llu\n", daw ? "daw" : "body",
                    (unsigned long long)s.axisSupplied(), (unsigned long long)s.axisRejected(), (unsigned long long)h.lateRecords());
        s.close();
    }
}

// BL-002: each cause of an underrun, produced on purpose, is named correctly.
// Virtual time: 1024-frame blocks (21.3 ms), 40 ms delays, 50 us of work.
static void underrunCause() {
    constexpr int B = 1024;
    const auto wait = [] { vNow += 40000; };
    const auto work = [] { vNow += 50; };
    struct SlowSink final : wl::DeviceSink {
        std::function<void()> during;  // run once, inside the next render
        void started(double, int) noexcept override {}
        void render(float* const* outs, int, int frames) noexcept override {
            for (int c = 0; c < 2; ++c) std::fill(outs[c], outs[c] + frames, 0.f);
            if (during) { const auto f = std::move(during); during = nullptr; f(); }
        }
        void fault(wl::DeviceFault) noexcept override {}
    };
    // Runs `act` after some normal calls and returns the causes seen.
    const auto run = [&](const char* tag, auto act) {
        Pair pr(tag);
        Client c(pr.plugin.get(), 90);
        CHECK(c.activate(48000, B, 2, true));
        HostOptions o; o.manual = true; o.clock = kVirtual;
        HostBackend h(pr.body.get(), o);
        SlowSink sink;
        wl::Negotiated nego{};
        CHECK(h.open(req(), nego) && h.start(sink));
        Daw d(B);
        for (int k = 0; k < 3; ++k) { d.call(c, B); h.pump(); wait(); }
        CHECK(pr.body.get()->downUnderrun.load() == 0);
        const U t0 = vNow;
        act(c, h, sink, d, *pr.body.get());
        for (int k = 0; k < 3; ++k) { wait(); d.call(c, B); h.pump(); }  // the next record reports the underrun
        std::printf("%s ", tag);
        printUnderruns(h, t0);
        U seen = 0;
        std::vector<UnderrunCause> v;
        for (unsigned k = 0; k < unsigned(UnderrunCause::count); ++k) seen += h.underrunCount(UnderrunCause(k));
        for (std::size_t i = 0; i < h.underrunLogged(); ++i) v.push_back(h.underrun(i).cause);
        CHECK(seen == pr.body.get()->downUnderrun.load() && seen == v.size());  // none missed
        h.close();
        return v;
    };
    using V = std::vector<UnderrunCause>;
    using C = UnderrunCause;
    // The DAW calls twice in a row; the body is quick.
    CHECK((run("interval", [&](auto& c, auto& h, auto&, auto& d, auto&) { d.call(c, B); d.call(c, B); work(); h.pump(); }) == V{C::dawInterval}));
    // The body sleeps past the next call.
    CHECK((run("wake", [&](auto& c, auto& h, auto&, auto& d, auto&) { d.call(c, B); wait(); d.call(c, B); work(); h.pump(); }) == V{C::wake}));
    // Rendering takes longer than a block: the call during it underruns
    // (process), and the record that waited for it is late in turn (backlog).
    CHECK((run("process", [&](auto& c, auto& h, auto& s, auto& d, auto&) {
        d.call(c, B);
        s.during = [&] { wait(); d.call(c, B); work(); };
        h.pump();
    }) == V{C::process}));
    CHECK((run("backlog", [&](auto& c, auto& h, auto& s, auto& d, auto&) {
        d.call(c, B);
        s.during = [&] { wait(); d.call(c, B); wait(); d.call(c, B); work(); };
        h.pump();
    }) == V{C::process, C::backlog}));
    // The DAW thread stopped after entering process(), before the record was
    // written: the body looked meanwhile and found nothing.
    CHECK((run("publish", [&](auto& c, auto& h, auto&, auto& d, auto& r) {
        const U entry = vNow;
        wait();
        h.pump();
        d.call(c, B);
        r.up[(r.upWrite.load() - 1) % kUpSlots].tUs = entry;
        d.call(c, B);
        work();
        h.pump();
    }) == V{C::publish}));
    // Variable calls: the supplier is several records back.
    CHECK((run("variable", [&](auto& c, auto& h, auto&, auto& d, auto&) {
        for (int k = 0; k < 4; ++k) { d.call(c, B / 4); h.pump(); }  // on time
        for (int k = 0; k < 5; ++k) d.call(c, B / 4);                // the fifth needs the first of these
        work();
        h.pump();
    }) == V{C::dawInterval}));

    // The report of an underrun is the next record. If the body stood still
    // past the plugin's patience (250 ms) that record is not written: the
    // session ends (no_records) and says so; the plugin's count keeps the
    // underrun, the causes do not have it (Windows CI 52387257727).
    for (const U still : {U(240000), U(260000)}) {
        Pair pr("still");
        Client c(pr.plugin.get(), 90);
        CHECK(c.activate(48000, B, 2, true));
        HostOptions o; o.manual = true; o.clock = kVirtual;
        HostBackend h(pr.body.get(), o);
        SlowSink sink;
        wl::Negotiated nego{};
        CHECK(h.open(req(), nego) && h.start(sink));
        Daw d(B);
        d.call(c, B); h.pump(); wait();
        d.call(c, B); wait(); d.call(c, B); work(); h.pump();  // `wake`
        CHECK(pr.body.get()->downUnderrun.load() == 1 && h.underrunLogged() == 0);
        vNow += still;
        d.call(c, B); h.pump();
        const bool ended = still > 250000;
        std::printf("still_ms=%llu ended=%d stall=%s plugin_underruns=%llu logged=%llu\n", (unsigned long long)(still / 1000), int(h.faulted()),
                    stallName(h.stallCause()), (unsigned long long)pr.body.get()->downUnderrun.load(), (unsigned long long)h.underrunLogged());
        CHECK(h.faulted() == ended && h.stallCause() == (ended ? StallCause::noRecords : StallCause::none));
        CHECK(pr.body.get()->downUnderrun.load() == 1 && h.underrunLogged() == (ended ? 0u : 1u));
        CHECK(ended || h.underrun(0).cause == C::wake);
        h.close();
    }
}

// BL-017: how the DAW called the plugin, in virtual time: every number is known.
static void dawCalls() {
    Pair pr("calls");
    static U now;
    now = 1000000;
    const BridgeClock clock{nullptr, [](void*) noexcept -> U { return now; }};
    BridgeClient c(pr.plugin.get(), 91);
    c.setClock(clock);
    CHECK(c.activate(48000, 480, 2, true));  // 10 ms
    HostOptions o; o.manual = true; o.clock = clock;
    HostBackend h(pr.body.get(), o);
    EchoSink sink;
    wl::Negotiated nego{};
    CHECK(h.open(req(), nego) && h.start(sink));
    Daw d(480);
    const auto& s = h.dawCalls();
    const auto call = [&](U afterUs, int n, bool stereo = true) { now += afterUs; d.call(c, n, stereo); h.pump(); };
    call(0, 480);                              // the first has no distance
    for (int k = 0; k < 10; ++k) call(10000, 480);
    CHECK(s.calls == 11 && s.otherSize == 0 && s.bunched == 0 && s.late == 0 && s.longestUs == 10000 && s.smallest == 480 && s.largest == 480);
    call(4999, 480);                           // bunched
    call(5000, 480);                           // exactly half is not
    CHECK(s.bunched == 1 && s.late == 0);
    call(15000, 480);                          // exactly one and a half is not
    call(15001, 480);
    CHECK(s.bunched == 1 && s.late == 1 && s.longestUs == 15001);
    call(10000, 96);                           // one device block in two calls
    call(20, 384);
    call(8000, 480);                           // on time for the 8 ms before it
    CHECK(s.calls == 18 && s.otherSize == 2 && s.bunched == 2 && s.late == 1 && s.smallest == 96 && s.largest == 480);
    CHECK(s.sendOffFrames == 0 && s.monoFrames == 0);
    call(10000, 480, false);                   // a one-channel track
    c.setSend(false);
    call(10000, 480);
    c.setSend(true);
    c.setBypassed(true);
    call(10000, 480);
    c.setBypassed(false);
    CHECK(s.monoFrames == 480 && s.sendOffFrames == 960 && s.calls == 21);
    CHECK(pr.body.get()->downUnderrun.load() == 0);
    h.close();
    CHECK(s.calls == 21);                      // still there after the end
    CHECK(h.open(req(), nego) && s.calls == 0 && s.longestUs == 0 && s.smallest == 0);  // a new session
    h.close();
}

int main(int argc, char** argv) {
    const std::string k = argc > 1 ? argv[1] : "";
    if (k == "integrity_fixed") integrityFixed();
    else if (k == "integrity_variable") integrityVariable();
    else if (k == "stereo") stereo();
    else if (k == "rates") rates();
    else if (k == "restart_epoch") restartEpoch();
    else if (k == "restart_race") restartRace();
    else if (k == "displaced") displaced();
    else if (k == "offline") offline();
    else if (k == "stop_resume") stopResume();
    else if (k == "body_restart") bodyRestart();
    else if (k == "multi_instance") multiInstance();
    else if (k == "overflow_underrun") overflowUnderrun();
    else if (k == "ceiling") ceiling();
    else if (k == "safety_stop") safetyStop();
    else if (k == "session") session();
    else if (k == "bypass") bypass();
    else if (k == "mode_switch") modeSwitch();
    else if (k == "oversize_in_place") oversizeInPlace();
#ifndef _WIN32
    else if (k == "crash") crash();
#endif
    else if (k == "time_axis") timeAxis();
    else if (k == "underrun_cause") underrunCause();
    else if (k == "daw_calls") dawCalls();
    else if (k.rfind("realtime_", 0) == 0) {
        const std::string w = argc > 4 ? argv[4] : "poll";
        realtime(std::atoi(k.c_str() + 9), argc > 2 ? std::atof(argv[2]) : 5, argc > 3 ? unsigned(std::atoi(argv[3])) : 0u,
                 w == "event" ? WakeMode::event : w == "hybrid" ? WakeMode::hybrid : WakeMode::poll);
    }
    else { std::fprintf(stderr, "unknown case %s\n", k.c_str()); return 2; }
    std::printf("%s %s\n", k.c_str(), failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
