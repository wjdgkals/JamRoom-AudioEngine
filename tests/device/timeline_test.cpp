// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.5.3b: device time axis for AOO time tags (DeviceTimeline,
// DeviceClock, BlockTags) and its DeviceSession hook. Device-free.
#include "DeviceSession.hpp"
#include "DeviceTimeline.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>
#include <vector>

using namespace jamroom::audio;
using namespace jamroom::audio::windows_lab;

namespace {
#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::abort(); } } while (false)

struct Lcg {
    std::uint64_t s;
    double next() { s = s * 6364136223846793005ULL + 1442695040888963407ULL; return double(s >> 11) * 0x1p-53; }
};

// Device callbacks at the real rate 48000 (1 + ppm) on the monotonic clock,
// each entry late by 0..jitter us (wake-up delay). Returns the worst rate
// error (ppm) after `settle` seconds.
double estimate(double ppm, double jitterUs, int n, double seconds, double settle) {
    DeviceTimeline timeline;
    DeviceClock clock;
    timeline.begin(1, 48000);
    Lcg rng{99};
    const double period = n / (48000 * (1 + ppm * 1e-6));
    double worst = 0;
    for (std::uint64_t k = 1; double(k) * period < seconds; ++k) {
        const double t = 5 + double(k - 1) * period;
        timeline.publish(k * std::uint64_t(n), std::uint64_t(t * 1e6 + rng.next() * jitterUs));
        DeviceTimeline::Point p;
        REQUIRE(timeline.read(p));
        clock.observe(p);
        if (t - 5 > settle) {
            REQUIRE(clock.valid());
            worst = std::max(worst, std::fabs(clock.rate() / (48000 * (1 + ppm * 1e-6)) - 1) * 1e6);
        }
    }
    return worst;
}

void rate() {
    for (int n : {128, 256})
        for (double ppm : {0.0, 100.0, -100.0, 200.0, -200.0, 1000.0}) {
            const double after10 = estimate(ppm, 1000, n, 120, 10), after30 = estimate(ppm, 1000, n, 120, 30);
            std::printf("timeline n=%d ppm=%+.0f jitter_us=0..1000 worst_rate_error_ppm after_10s=%.3f after_30s=%.3f\n",
                        n, ppm, after10, after30);
            std::fflush(stdout);
            REQUIRE(after10 < 5 && after30 < 1);  // Nominal 48000 would be off by |ppm|.
        }
}

void burst() {
    DeviceTimeline timeline;
    DeviceClock clock;
    timeline.begin(1, 48000);
    const double ppm = 150, period = 256 / (48000 * (1 + ppm * 1e-6));
    for (std::uint64_t k = 1; k <= 2000; ++k) {
        timeline.publish(k * 256, std::uint64_t((1 + double(k - 1) * period) * 1e6));
        DeviceTimeline::Point p;
        REQUIRE(timeline.read(p));
        clock.observe(p);
    }
    REQUIRE(clock.valid());
    BlockTags tags;
    double last = 0;
    for (int b = 0; b < 4; ++b) {  // Four blocks produced at one instant.
        const double us = tags.next(clock, 256, 1536);
        if (b) REQUIRE(std::fabs((us - last) - period * 1e6) < 0.01);  // One device block apart, not "now".
        last = us;
    }
    REQUIRE(tags.clamped() == 0);
    std::printf("burst: 4 tags spaced %.3f us (device block %.3f us, nominal %.3f us)\n",
                period * 1e6, period * 1e6, 256 / 48000.0 * 1e6);
}

void generation() {
    DeviceTimeline timeline;
    DeviceClock clock;
    timeline.begin(1, 48000);
    for (std::uint64_t k = 1; k <= 1000; ++k) {
        timeline.publish(k * 128, 1000000 + k * 2700);  // Clearly not 48 kHz.
        DeviceTimeline::Point p;
        REQUIRE(timeline.read(p));
        clock.observe(p);
    }
    REQUIRE(clock.valid() && std::fabs(clock.rate() - 128e6 / 2700) < 1e-6);
    DeviceTimeline::Point old;
    REQUIRE(timeline.read(old));
    // Restart with another format: nothing learned before is reused.
    timeline.begin(2, 44100);
    DeviceTimeline::Point p;
    REQUIRE(timeline.read(p) && p.generation == 2 && p.count == 0 && p.nominal == 44100);
    timeline.publish(256, 9000000);
    REQUIRE(timeline.read(p) && p.frames == 256);
    clock.observe(p);
    REQUIRE(clock.generation() == 2 && !clock.valid() && clock.rate() == 44100);
    clock.observe(old);  // A stale point from the earlier axis.
    REQUIRE(clock.generation() == 2 && clock.rate() == 44100);
    // Tags restart on the new axis (nominal until the fit is valid).
    BlockTags tags;
    const double t1 = tags.next(clock, 256, 0);
    const double t2 = tags.next(clock, 256, 0);
    REQUIRE(std::fabs((t2 - t1) - 256e6 / 44100) < 1e-6);
    std::printf("generation: restart discards the earlier axis and format\n");
}

// Stage 4.5.3c-1 review: a published point must pair a frame position and a
// time of the same boundary. The callback entry time is the start of the
// callback, so the frame position is the one before it. Pairing it with the
// end position (4.5.3b) shifts each point by that callback's size: harmless
// for a fixed size, an error that moves with the size otherwise. Variable
// sizes, then a size step (32 -> 512 frames). Returns the worst rate error
// (ppm) and the spread of the time error (us) after 10 s.
struct Variable { double rate, spread, tagStep; };
Variable variable(bool endOfCallback) {
    DeviceTimeline timeline;
    DeviceClock clock;
    timeline.begin(1, 48000);
    Lcg rng{7};
    const double real = 48000 * (1 + 100e-6);
    const unsigned mixed[]{256, 64, 192, 128, 32, 224};
    std::uint64_t start = 0;
    double worst = 0, lo = 1e18, hi = -1e18, before = 0, after = 0;
    for (std::uint64_t k = 0; double(start) / real < 120; ++k) {
        const double t = 5 + double(start) / real;
        const unsigned n = t < 45 ? mixed[k % 6] : t < 80 ? 32 : 512;
        const auto entry = std::uint64_t(t * 1e6 + rng.next() * 500);
        timeline.publish(endOfCallback ? start + n : start, entry);
        DeviceTimeline::Point p;
        REQUIRE(timeline.read(p));
        clock.observe(p);
        start += n;
        if (t - 5 > 10) {
            worst = std::max(worst, std::fabs(clock.rate() / real - 1) * 1e6);
            const double err = clock.timeUs(double(start)) - (5 + double(start) / real) * 1e6;
            lo = std::min(lo, err);
            hi = std::max(hi, err);
            if (t < 80) before = err;
            else after = err;
        }
    }
    return {worst, hi - lo, after - before};
}

void boundary() {
    const auto end = variable(true), fixed = variable(false);
    std::printf("boundary end_of_callback(4.5.3b): rate_error_ppm=%.1f time_error_spread_us=%.0f size_step_tag_shift_us=%.0f\n",
                end.rate, end.spread, end.tagStep);
    std::printf("boundary start_of_callback(fixed): rate_error_ppm=%.1f time_error_spread_us=%.0f size_step_tag_shift_us=%.0f\n",
                fixed.rate, fixed.spread, fixed.tagStep);
    REQUIRE(fixed.rate < 10 && fixed.spread < 1000 && std::fabs(fixed.tagStep) < 300);
    REQUIRE(end.spread > 5 * fixed.spread);  // The defect the fix removes.
}

// Stage 4.5.3c-1 review: the monotonic floor of BlockTags must not carry over
// a restart. The new axis may start before the last tag of the old one plus
// half a block (short gap, producer lead); AOO's DLL is reset with it.
void restartFloor() {
    DeviceTimeline timeline;
    DeviceClock clock;
    BlockTags tags;
    timeline.begin(1, 48000);
    for (std::uint64_t k = 0; k < 2000; ++k) {
        timeline.publish(k * 256, 1000000 + k * 5333);
        DeviceTimeline::Point p;
        REQUIRE(timeline.read(p));
        clock.observe(p);
        tags.next(clock, 256, 0);  // Producer runs with the device.
    }
    const double last = tags.next(clock, 256, 0);
    // Restart 2 ms later; the producer leads by 4 blocks on the new axis.
    timeline.begin(2, 48000);
    timeline.publish(0, std::uint64_t(last) + 2000);
    DeviceTimeline::Point p;
    REQUIRE(timeline.read(p));
    clock.observe(p);
    double prev = 0;
    for (int b = 0; b < 8; ++b) {
        const double t = tags.next(clock, 256, 1024);
        if (b) REQUIRE(std::fabs((t - prev) - 256e6 / 48000) < 1e-6);  // Evenly spaced, not floored.
        prev = t;
    }
    REQUIRE(tags.clamped() == 0);
    std::printf("restart_floor: new axis tags evenly spaced from %.0f us before the last old tag\n",
                last - (prev - 7 * 256e6 / 48000));
}

// Stage 4.5.3c-1 integration: callbacks the device never catches up (its
// schedule slipped 25 ms, then 20 ms more 1 s later, before the refit is
// valid) are axis steps. Found in the live lab, where the 20 s regression
// turned them into thousands of ppm in AOO tags. Single late callbacks
// (15 ms) are outliers and must not restart the fit.
void step() {
    DeviceTimeline timeline;
    DeviceClock clock;
    BlockTags tags;
    timeline.begin(1, 48000);
    Lcg rng{11};
    double prevTag = 0, worstSpacing = 0;
    const double real = 48000 * (1 + 100e-6);
    std::uint64_t start = 0;
    double worstRate = 0, worstTime = 0;
    for (std::uint64_t k = 0; double(start) / real < 90; ++k) {
        const double t = double(start) / real;
        double late = (t >= 30 ? 25000 : 0) + (t >= 31 ? 20000 : 0);  // two slips, the second before the refit is valid
        if (k == 4000 || k == 11000) late += 15000;           // single outliers (t ~21 s, ~59 s)
        timeline.publish(start, std::uint64_t(1e6 + t * 1e6 + late + rng.next() * 500));
        DeviceTimeline::Point p;
        REQUIRE(timeline.read(p));
        clock.observe(p);
        const double tag = tags.next(clock, 256, 0);  // producer with the device
        if (prevTag) worstSpacing = std::max(worstSpacing, std::fabs(tag - prevTag - 256e6 / real));
        prevTag = tag;
        start += 256;
        if (t > 42 && k != 11000) {  // 12 s after the slip
            worstRate = std::max(worstRate, std::fabs(clock.rate() / real - 1) * 1e6);
            worstTime = std::max(worstTime, std::fabs(clock.timeUs(double(start)) - (1e6 + double(start) / real * 1e6 + 45000)));
        }
    }
    std::printf("step: steps=%llu skipped=%llu rate_error_ppm=%.2f time_error_us=%.0f (after 11 s) "
                "tag_shift_us=%.0f worst_tag_spacing_error_us=%.1f\n",
                (unsigned long long)clock.steps(), (unsigned long long)clock.skipped(), worstRate, worstTime,
                tags.shiftUs(), worstSpacing);
    REQUIRE(clock.steps() == 2);
    REQUIRE(clock.skipped() == 2 * (DeviceClock::stepConfirm - 1) + 2);
    REQUIRE(worstRate < 10 && worstTime < 1000);
    REQUIRE(std::fabs(tags.shiftUs() - 45000) < 1500);  // both slips, absorbed
    // Re-anchoring when a fit becomes valid moves a tag by entry jitter (<= 0.5 ms
    // here, as at startup); the 25 ms jump itself never reaches AOO.
    REQUIRE(worstSpacing < 1000 && tags.clamped() == 0);
}

void threads() {
    // One RT writer, one reader: every read is a consistent point.
    DeviceTimeline timeline;
    timeline.begin(1, 48000);
    std::atomic<bool> done{false};
    std::uint64_t reads = 0, torn = 0;
    std::thread reader([&] {
        DeviceTimeline::Point p;
        auto once = [&] {
            if (!timeline.read(p)) return;
            ++reads;
            if (p.count && (p.frames != p.count * 128 || p.us != p.count * 2667)) ++torn;
        };
        while (!done.load()) once();
        once();  // Writer quiescent: at least one read even if it finished before the reader ran.
    });
    for (std::uint64_t k = 1; k <= 300000; ++k) timeline.publish(k * 128, k * 2667);
    done = true;
    reader.join();
    REQUIRE(torn == 0 && reads > 0);
    std::printf("threads: reads=%llu torn=0\n", (unsigned long long)reads);
}

struct Backend final : DeviceBackend {
    DeviceSink* sink{};
    int buffer = 128;
    std::vector<std::string> outputs() override { return {"lab"}; }
    bool open(const DeviceRequest&, Negotiated& a) override { a = {48000, buffer, 2, true, true}; return true; }
    bool start(DeviceSink& s) override { sink = &s; s.started(48000, buffer); return true; }
    void stop() override {}
    void close() override { sink = nullptr; }
};

void session() {
    std::uint64_t us = 1000;
    Backend backend;
    DeviceSession session(backend, {&us, [](void* p) noexcept { return *static_cast<std::uint64_t*>(p); }});
    DeviceTimeline timeline;
    session.setTimeline(&timeline);
    REQUIRE(session.open({"lab", 48000, 128}) == OpenError::none);
    DeviceTimeline::Point p;
    REQUIRE(timeline.read(p) && p.generation == 1 && p.count == 0);
    float l[256], r[256];
    float* outs[]{l, r};
    for (int k = 1; k <= 3; ++k) { us += 2667; backend.sink->render(outs, 2, 128); }
    REQUIRE(timeline.read(p) && p.generation == 1 && p.frames == 256 && p.us == 1000 + 3 * 2667 && p.count == 3);  // Start of the third callback.
    backend.buffer = 256;  // Format change through a restart: a new axis.
    session.close();
    REQUIRE(session.open({"lab", 48000, 256}) == OpenError::none);
    us += 5333;
    backend.sink->render(outs, 2, 256);
    REQUIRE(timeline.read(p) && p.generation == 2 && p.frames == 0 && p.count == 1);
    session.close();
    std::printf("session: open=1 restart=2, frames restart from the new device\n");
}

} // namespace

int main(int argc, char** argv) {
    const std::string_view name = argc > 1 ? argv[1] : "";
    if (name == "rate") rate();
    else if (name == "burst") burst();
    else if (name == "generation") generation();
    else if (name == "threads") threads();
    else if (name == "session") session();
    else if (name == "boundary") boundary();
    else if (name == "restart_floor") restartFloor();
    else if (name == "step") step();
    else return 2;
    return 0;
}
