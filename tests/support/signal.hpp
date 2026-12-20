// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <vector>

namespace lab {
constexpr double pi = 3.14159265358979323846;
constexpr float amplitude = 0.01f;
constexpr float ceiling = 0.02f;
constexpr int maxBlock = 4096;
enum class Output : unsigned { locked, armed, stopped, finished };
static_assert(std::atomic<Output>::is_always_lock_free);

inline float synthetic(int hz, std::size_t frame, int rate) {
    double seconds = double(frame) / rate;
    double envelope = std::clamp(std::min(seconds - .25, 6.25 - seconds) / .025, 0.0, 1.0);
    return float(amplitude * envelope * std::sin(2 * pi * hz * seconds));
}

class Signal {
public:
    explicit Signal(int rate) : channelA(std::size_t(rate)*7), channelB(channelA.size()) {
        for (std::size_t i = 0; i < channelA.size(); ++i) {
            channelA[i] = synthetic(997, i, rate);
            channelB[i] = synthetic(1601, i, rate);
        }
    }
    bool arm() {
        auto expected = Output::locked;
        return state.compare_exchange_strong(expected, Output::armed);
    }
    void stop() { state.store(Output::stopped); }
    Output status() const { return state.load(); }
    std::size_t rendered() const { return offset; } // caller owns the callback or has joined it
    std::size_t count() const { return channelA.size(); }

    void render(float* const* outs, int outputs, int frames) noexcept {
        if (frames <= 0) { stop(); return; }
        for (int ch = 0; ch < outputs; ++ch)
            if (outs[ch]) std::fill_n(outs[ch], frames, 0.f);
        if (outputs != 2 || !outs[0] || !outs[1] || frames > maxBlock) {
            stop();
            return;
        }
        if (status() != Output::armed) return;
        const auto amount = std::min<std::size_t>(frames, count() - offset);
        for (std::size_t i = 0; i < amount; ++i) {
            outs[0][i] = channelA[offset+i];
            outs[1][i] = channelB[offset+i];
        }
        if (status() != Output::armed) {
            std::fill_n(outs[0], frames, 0.f);
            std::fill_n(outs[1], frames, 0.f);
            return;
        }
        offset += amount;
        if (offset == count()) {
            auto expected = Output::armed;
            state.compare_exchange_strong(expected, Output::finished);
        }
    }
private:
    std::atomic<Output> state{Output::locked};
    std::vector<float> channelA, channelB;
    std::size_t offset = 0;
};
}
