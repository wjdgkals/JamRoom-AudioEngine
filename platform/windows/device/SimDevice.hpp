// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The threaded virtual device used by the real-time tools (p2dev, p2win), and
// the fault/open-error name helpers. Extracted verbatim from the original
// research engine core (EngineCore.hpp, class SimDevice, faultName,
// openErrorName) so that the P2 engine does not carry the older engine's
// receive path. Only the two helpers it used from other headers
// (steadyUs, rampEncode) are reproduced below, unchanged.

#include "DeviceSession.hpp"
#include "Trace.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace jamroom::audio::windows_lab::engine {

namespace simdetail {
inline std::uint64_t steadyUs(void* = nullptr) noexcept {
    using namespace std::chrono;
    return std::uint64_t(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}
constexpr double rampStep = 1.0 / 262144;  // 2^-18
inline float rampEncode(std::uint64_t i) noexcept { return float(double(i % 65536 + 1) * rampStep); }
}  // namespace simdetail
namespace ilab = simdetail;
namespace drift = simdetail;

// ---------------------------------------------------------- virtual device

// The virtual device: callbacks of the configured sizes on
// a wall-clock schedule at 48 kHz, on its own thread. No audio device is
// opened and nothing is played; the output is only measured (peak, samples
// above the ceiling, non-zero samples) with relaxed atomics. pause() holds
// the callback (a stalled driver) for fault tests.
class SimDevice final : public DeviceBackend {
public:
    explicit SimDevice(std::vector<unsigned> sizes) : sizes_(std::move(sizes)) {}
    ~SimDevice() override { stop(); }
    std::vector<std::string> outputs() override { return {"virtual"}; }
    bool open(const DeviceRequest& r, Negotiated& actual) override {
        if (r.firstOutput != 0) return false;  // one stereo pair
        if (r.inputs < 0 || r.inputs > 2 || r.firstInput != 0) return false;  // inputs 0-1 only
        actual = {48000, int(capacity()), 2, true, r.inputs == 0};
        actual.inputs = r.inputs;
        actual.exactInputs = true;
        inputs_ = r.inputs;
        return true;
    }
    // 4.5.4b: the virtual input signal (any thread; relaxed). kind 0 silence,
    // 1 tone (hz, amplitude), 2 ramp: drift::rampEncode of the frame index.
    void setInput(int kind, double hz, double amp, std::uint64_t seed = 0) {
        inKind_ = kind;
        inHz_ = hz;
        inAmp_ = amp;
        inSeed_ = seed;
    }
    // 4.5.4c latency lab: capture and handoff records, output PCM (before start).
    void setTrace(trace::Trace* t) { trace_ = t; }
    // 4.5.4c lab: the device clock runs ppm fast (+) or slow (-) (before start).
    void setPpm(double ppm) { periodScale_ = 1.0 / (1.0 + ppm * 1e-6); }
    // 4.5.5f CP8: how the device thread waits for its next callback (before
    // start): yield-spin over the last `spinUs` (1500: the default hybrid,
    // 0: sleep only, at the OS timer's resolution).
    void setSpinUs(std::uint64_t spinUs) { spinUs_ = spinUs; }
    // 4.5.5f.2 research: one scheduling stall of `us` before callback number
    // `at` (as a stalled device thread; the device then re-anchors, no catch-up).
    void setStall(std::uint64_t at, std::uint64_t us) { stallAt_ = at; stallUs_ = us; }
    bool start(DeviceSink& sink) override {
        sink_ = &sink;
        sink.started(48000, int(capacity()));
        run_ = true;
        thread_ = std::thread([this] { loop(); });
        return true;
    }
    void stop() override {
        run_ = false;
        if (thread_.joinable()) thread_.join();
    }
    void close() override { sink_ = nullptr; }
    void pause() { pause_ = true; }
    void resume() { pause_ = false; }

    // Relaxed counters (device thread writes, owner reads).
    std::atomic<std::uint64_t> callbacks{}, overCeiling{}, nonZero{}, late{};
    // 4.5.5f CP8: callback entry after its due time (the device thread's own
    // wake, OS scheduling) apart from the time the engine spent in render.
    std::atomic<std::uint64_t> entryLateMaxUs{}, entryLate2ms{}, renderMaxUs{}, renderSumUs{};
    std::atomic<float> peak{0.f};
    void clearMeters() { peak = 0.f; nonZero = 0; }

private:
    std::size_t capacity() const {
        std::size_t c = 0;
        for (auto n : sizes_) c = std::max<std::size_t>(c, n);
        return c;
    }
    void loop() {
        auto next = ilab::steadyUs();
        auto origin = next;
        nextExact_ = 0;
        std::size_t k = 0;
        float left[maxFrames], right[maxFrames], inL[maxFrames], inR[maxFrames];
        while (run_) {
            if (pause_) {
                std::this_thread::sleep_for(std::chrono::microseconds(500));
                next = origin = ilab::steadyUs();
                nextExact_ = 0;
                continue;
            }
            const unsigned n = sizes_[k++ % sizes_.size()];
            if (stallUs_ && k == stallAt_) std::this_thread::sleep_for(std::chrono::microseconds(stallUs_));
            for (;;) {
                const auto now = ilab::steadyUs();
                if (now >= next) break;
                if (next - now > spinUs_) std::this_thread::sleep_for(std::chrono::microseconds(500));
                else std::this_thread::yield();
            }
            const auto entry = ilab::steadyUs();
            const std::uint64_t lateUs = entry > next ? entry - next : 0;
            if (lateUs > entryLateMaxUs.load(std::memory_order_relaxed)) entryLateMaxUs.store(lateUs, std::memory_order_relaxed);
            if (lateUs > 2000) entryLate2ms.fetch_add(1, std::memory_order_relaxed);
            if (trace_ && inputs_ > 0) trace_->log[trace::capture].add(trace::nowNs(), inFrame_, n);
            if (inputs_ > 0) {  // full duplex: the input of this callback first
                const int kind = inKind_.load(std::memory_order_relaxed);
                const std::uint64_t seed = inSeed_.load(std::memory_order_relaxed);
                const double hz = inHz_.load(std::memory_order_relaxed), amp = inAmp_.load(std::memory_order_relaxed);
                for (unsigned i = 0; i < n; ++i) {
                    const auto f = inFrame_ + i;
                    float v = 0.f;
                    if (kind == 1) v = float(amp * std::sin(2 * 3.14159265358979323846 * hz * double(f % 48000) / 48000.0));
                    else if (kind == 2) v = drift::rampEncode(f);
                    else if (kind == 3) v = trace::ident(seed, f, float(amp));
                    inL[i] = v;
                    inR[i] = kind == 1 ? -v : v;  // stereo: the right channel inverted (tells channels apart)
                }
                inFrame_ += n;
                const float* ins[]{inL, inR};
                sink_->capture(ins, inputs_, int(n));
            }
            float* outs[]{left, right};
            for (unsigned i = 0; i < n; ++i) left[i] = right[i] = 7.f;  // sentinel: an untouched sample is over the ceiling
            const auto r0 = ilab::steadyUs();
            sink_->render(outs, 2, int(n));
            const auto rUs = ilab::steadyUs() - r0;
            renderSumUs.fetch_add(rUs, std::memory_order_relaxed);
            if (rUs > renderMaxUs.load(std::memory_order_relaxed)) renderMaxUs.store(rUs, std::memory_order_relaxed);
            if (trace_) {  // the output as handed to the (virtual) driver, (L+R)/2
                const auto at = trace_->output.add(left, n, 0.5f, right);
                trace_->log[trace::handoff].add(trace::nowNs(), outFrame_, at);
            }
            outFrame_ += n;
            float p = 0.f;
            std::uint64_t over = 0, nz = 0;
            for (unsigned i = 0; i < n; ++i)
                for (const float v : {left[i], right[i]}) {
                    const float a = std::fabs(v);
                    p = std::max(p, a);
                    over += !(a <= 0.5f);
                    nz += v != 0.f;
                }
            if (p > peak.load(std::memory_order_relaxed)) peak.store(p, std::memory_order_relaxed);
            overCeiling.fetch_add(over, std::memory_order_relaxed);
            nonZero.fetch_add(nz, std::memory_order_relaxed);
            callbacks.fetch_add(1, std::memory_order_relaxed);
            nextExact_ += double(n) * 1e6 / 48000.0 * periodScale_;
            next = origin + std::uint64_t(nextExact_);
            const auto now = ilab::steadyUs();
            if (now > next + 20000) {  // re-anchor, no catch-up
                next = now;
                origin = now;
                nextExact_ = 0;
                late.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    std::vector<unsigned> sizes_;
    std::uint64_t stallAt_{}, stallUs_{};
    DeviceSink* sink_{};
    std::thread thread_;
    std::atomic<bool> run_{false}, pause_{false};
    int inputs_{0};
    std::uint64_t inFrame_{};  // device thread: input frame index (continues across opens)
    std::uint64_t outFrame_{};  // device thread: output frame index
    double nextExact_{0}, periodScale_{1.0};
    std::uint64_t spinUs_{1500};
    trace::Trace* trace_{};
    std::atomic<std::uint64_t> inSeed_{0};
    std::atomic<int> inKind_{0};
    std::atomic<double> inHz_{375}, inAmp_{0.2};
};

inline const char* faultName(DeviceFault f) {
    switch (f) {
    case DeviceFault::none: return "none";
    case DeviceFault::stopped: return "stopped";
    case DeviceFault::error: return "error";
    case DeviceFault::disconnected: return "disconnected";
    case DeviceFault::restarted: return "restarted";
    case DeviceFault::formatChanged: return "format_changed";
    case DeviceFault::view: return "view";
    case DeviceFault::stalled: return "stalled";
    }
    return "?";
}
inline const char* openErrorName(OpenError e) {
    switch (e) {
    case OpenError::none: return "none";
    case OpenError::busy: return "busy";
    case OpenError::notListed: return "not_listed";
    case OpenError::ambiguous: return "ambiguous";
    case OpenError::backend: return "backend";
    case OpenError::format: return "format";
    case OpenError::prepare: return "prepare";
    case OpenError::start: return "start";
    case OpenError::callback: return "callback_too_long";
    }
    return "?";
}

}  // namespace jamroom::audio::windows_lab::engine
