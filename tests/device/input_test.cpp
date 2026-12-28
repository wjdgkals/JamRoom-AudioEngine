// SPDX-License-Identifier: GPL-3.0-or-later
// BL-053 (docs/INPUT_BL053.md): what the others hear when the own input's level
// is changed, muted or first sent, and what an app is told about that input.
// Device-free: capture() and pull() are called in turn, on a virtual clock.
#include "InputPath.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string_view>
#include <utility>
#include <vector>

using namespace jamroom::audio;
using namespace jamroom::audio::windows_lab;

namespace {
#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::abort(); } } while (false)

std::uint64_t us = 1000000;
std::uint64_t now(void*) { return us; }
constexpr double twoPi = 6.283185307179586;
double sine(std::size_t i, double level = 0.4) { return level * std::sin(twoPi * std::fmod(220.0 * double(i) / 48000, 1.0)); }

// The largest bend: how far a sample is from the line through its neighbours.
// A tick is one far beyond what the tone itself has.
double bend(const std::vector<float>& x, std::size_t from = 1, std::size_t to = ~std::size_t(0)) {
    double most = 0;
    for (std::size_t i = std::max<std::size_t>(from, 1); i + 1 < std::min(x.size(), to); ++i)
        most = std::max(most, std::fabs(double(x[i + 1]) - 2.0 * x[i] + x[i - 1]));
    return most;
}
// Of a tone of this level, and a gain that goes through its whole range in 10 ms.
double quiet(double level) { const double w = twoPi * 220 / 48000; return level * w * w + 2.5 * level / 480; }

struct Rig {
    InputPath in{now};
    std::size_t block, frame{};
    int channels;
    std::function<double(std::size_t)> play = [](std::size_t i) { return sine(i); };
    std::vector<float> sent, heard;  // to the others; the own output with nothing but the monitor
    bool output{true};               // the core delivered this callback
    bool input{true};                // the device had input for this callback
    bool ahead{false};               // one block waits in the ring at each pull

    explicit Rig(std::size_t b, int ch = 1) : block(b), channels(ch) {
        in.configure(ch);
        in.setInputOpen(true);
        in.renew(us);
        in.reset();
    }
    void run(std::size_t callbacks) {
        std::vector<float> x(block), y(block), l(block), r(block);
        for (; callbacks--; frame += block) {
            for (std::size_t i = 0; i < block; ++i) { x[i] = float(play(frame + i)); y[i] = -x[i]; }
            const float* ins[]{x.data(), y.data()};
            us += block * 1000000 / 48000;
            in.renew(us);
            if (input) in.capture(ins, channels, block);
            else in.capture(nullptr, 0, 0);
            std::fill(l.begin(), l.end(), 0.f);
            std::fill(r.begin(), r.end(), 0.f);
            if (output) in.addMonitor(l.data(), r.data(), block);
            heard.insert(heard.end(), l.begin(), l.end());
            float* out[]{l.data(), r.data()};
            if (std::exchange(ahead, false)) continue;
            in.pull(out, block);
            if (channels == 2) for (std::size_t i = 0; i < block; ++i) REQUIRE(r[i] == -l[i]);
            sent.insert(sent.end(), l.begin(), l.end());
        }
    }
};

const std::size_t blocks[]{64, 128, 256, 441, 1024};

void gain() {
    for (const auto b : blocks) for (const int ch : {1, 2}) {
        Rig q(b, ch);
        q.in.setGain(0.5f);
        REQUIRE(q.in.setMonitor(true, 1.f));
        q.play = [](std::size_t i) { return sine(i, 0.2); };
        REQUIRE(q.in.enable());
        q.run(9600 / b + 1);
        const auto from = q.sent.size();
        // Up, down, and a slider that sends a value every callback.
        q.in.setGain(2.f);
        q.run(4800 / b + 1);
        const auto up = q.sent.size();
        for (std::size_t i = up - b; i < up; ++i) REQUIRE(q.sent[i] == float(sine(i, 0.2)) * 2.f);  // exactly, once there
        q.in.setGain(0.f);
        q.run(4800 / b + 1);
        for (std::size_t i = q.sent.size() - b; i < q.sent.size(); ++i) REQUIRE(q.sent[i] == 0.f);
        for (int i = 0; i < 40; ++i) { q.in.setGain(float(i % 20) / 10.f); q.run(1); }
        const double s = bend(q.sent, from), h = bend(q.heard, from);
        std::printf("gain block=%zu channels=%d bend sent=%.4f monitor=%.4f (a clean change: at most %.4f)\n", b, ch, s, h, quiet(0.4));
        REQUIRE(s <= quiet(0.4) && h <= quiet(0.4));
    }
}

// Send on, and mute off, in the middle of a note.
void start() {
    for (const auto b : blocks) for (const int ch : {1, 2}) {
        Rig q(b, ch);
        q.play = [](std::size_t i) { return 0.4 * std::cos(twoPi * std::fmod(220.0 * double(i) / 48000, 1.0)); };
        q.run(4800 / b + 1);
        const auto off = q.sent.size();
        for (const float x : q.sent) REQUIRE(x == 0.f);
        REQUIRE(q.in.enable());
        q.run(4800 / b + 1);
        const auto on = q.sent.size();
        REQUIRE(q.sent[on - 1] == float(q.play(on - 1)));
        q.in.setMute(true);
        q.run(4800 / b + 1);
        const auto muted = q.sent.size();
        for (std::size_t i = on; i < muted; ++i) REQUIRE(q.sent[i] == 0.f);  // at once: nothing of before the mute
        q.in.setMute(false);
        q.run(4800 / b + 1);
        REQUIRE(q.sent.back() == float(q.play(q.sent.size() - 1)));
        const double a = bend(q.sent, off - 1, on - 1), c = bend(q.sent, muted - 1);
        std::printf("start block=%zu channels=%d bend send_on=%.4f mute_off=%.4f (a clean start: at most %.4f)\n", b, ch, a, c, quiet(0.4));
        REQUIRE(a <= quiet(0.4) && c <= quiet(0.4));
    }
}

void monitor() {
    for (const auto b : blocks) {
        Rig q(b);
        q.play = [](std::size_t i) { return 0.4 * std::cos(twoPi * std::fmod(220.0 * double(i) / 48000, 1.0)); };
        const auto some = 4800 / b + 1;
        q.run(some);
        REQUIRE(q.in.setMonitor(true, 0.5f));
        q.run(some);
        REQUIRE(q.heard.back() == float(q.play(q.heard.size() - 1)) * 0.5f);
        REQUIRE(q.in.setMonitor(true, 1.f));
        q.run(some);
        REQUIRE(q.in.setMonitor(false, 1.f));
        q.run(some);
        REQUIRE(q.heard.back() == 0.f);
        REQUIRE(q.in.setMonitor(true, 1.f));
        q.run(some);
        const double a = bend(q.heard);
        // The output was locked: silent at once. When it opens again the monitor comes up like the rest.
        q.output = false;
        q.run(some);
        const auto back = q.heard.size();
        q.output = true;
        q.run(some);
        const double c = bend(q.heard, back - 1);
        std::printf("monitor block=%zu bend=%.4f after_a_lock=%.4f (at most %.4f)\n", b, a, c, quiet(0.4));
        REQUIRE(a <= quiet(0.4) && c <= quiet(0.4));
        REQUIRE(q.sent == std::vector<float>(q.sent.size(), 0.f));  // the monitor sends nothing
    }
}

// The review's cases. A permission given again while it holds (enableSend()
// after every Recover, an app that repeats its mute state) dips nothing.
void again() {
    for (const auto b : blocks) {
        Rig q(b);
        q.play = [](std::size_t) { return 0.4; };
        REQUIRE(q.in.enable());
        q.run(9600 / b + 1);
        const auto at = q.sent.size();
        for (int i = 0; i < 3; ++i) {
            REQUIRE(q.in.enable());
            q.run(2);
            q.in.setMute(false);
            q.run(2);
        }
        for (std::size_t i = at; i < q.sent.size(); ++i) REQUIRE(q.sent[i] == 0.4f);
        // With a block waiting, that one is of before the permission: silent. Then up from there.
        q.ahead = true;
        q.run(1);
        REQUIRE(q.in.enable());
        const auto from = q.sent.size();
        q.run(4800 / b + 1);
        REQUIRE(q.sent[from] == 0.f && q.sent.back() == 0.4f && bend(q.sent, from + 1) <= 0.0009);
        // Send off and on again.
        q.in.disable(SendOff::operatorOff);
        q.run(2);
        const auto off = q.sent.size();
        REQUIRE(q.sent.back() == 0.f && q.in.enable());
        q.run(4800 / b + 1);
        REQUIRE(q.sent.back() == 0.4f && bend(q.sent, off - 1) <= 0.0009);
#ifndef JAE_INPUT_BEFORE
        // The engine sends the first blocks as zeros (too late): it comes up after them. Later ones change nothing.
        q.in.disable(SendOff::operatorOff);
        q.run(2);
        REQUIRE(q.in.enable());
        for (int i = 0; i < 6; ++i) { q.run(1); q.in.discarded(); }
        const auto late = q.sent.size();
        q.run(4800 / b + 1);
        REQUIRE(q.sent[late] < 0.001f && q.sent.back() == 0.4f && bend(q.sent, late + 1) <= 0.0009);
        q.in.discarded();
        q.run(1);
        REQUIRE(q.sent.back() == 0.4f && q.sent[q.sent.size() - b] == 0.4f);
#endif
    }
}

// Callbacks without input, with and without an output: the monitor plays
// nothing old, and comes up from silence.
void uncaptured() {
    for (const auto b : blocks) for (const bool output : {true, false}) {
        Rig q(b);
        q.play = [](std::size_t) { return 0.4; };
        REQUIRE(q.in.setMonitor(true, 1.f));
        const auto some = 4800 / b + 1;
        q.run(some);
        REQUIRE(q.heard.back() == 0.4f);
        q.input = false;
        q.output = output;
        const auto gone = q.heard.size();
        q.run(3);
        for (std::size_t i = gone; i < q.heard.size(); ++i) REQUIRE(q.heard[i] == 0.f);
        q.input = q.output = true;
        const auto back = q.heard.size();
        q.run(some);
        REQUIRE(q.heard.back() == 0.4f && bend(q.heard, back) <= 0.0009 && q.heard[back] < 0.001f);
        q.input = false;
        REQUIRE(q.in.setMonitor(false, 1.f));
        q.run(3);
        q.input = true;
        const auto off = q.heard.size();
        q.run(some);
        for (std::size_t i = off; i < q.heard.size(); ++i) REQUIRE(q.heard[i] == 0.f);  // switched off meanwhile
    }
}

// Nobody touches anything: every sample as it was captured, from 10 ms after the
// start (a new device drops what is there at the first pull).
void exact() {
    for (const auto b : blocks) for (const float g : {1.f, 0.37f, 3.f}) {
        Rig q(b);
        q.in.setGain(g);  // before the first callback: not a change
        REQUIRE(q.in.enable());
        q.run(48000 / b);
        for (std::size_t i = 0; i < q.sent.size(); ++i) {
            const float x = std::min(1.f, std::max(-1.f, float(sine(i)) * g));
            REQUIRE(i >= 480 + b ? q.sent[i] == x : std::fabs(q.sent[i]) <= std::fabs(x));
        }
        q.in.setGain(g);  // the same again: no change either
        REQUIRE(q.in.gain() == g);
        const auto at = q.sent.size();
        q.run(10);
        for (std::size_t i = at; i < q.sent.size(); ++i) REQUIRE(q.sent[i] == std::min(1.f, std::max(-1.f, float(sine(i)) * g)));
    }
}

#ifndef JAE_INPUT_BEFORE
void level() {
    Rig q(256);
    const auto second = std::size_t(48000 / 256) + 1;
    REQUIRE(q.in.recent().peak == 0.f && !q.in.recent().full);
    q.run(second);
    auto r = q.in.recent();
    REQUIRE(std::fabs(r.peak - 0.4f) < 0.001f && std::fabs(r.out - 0.4f) < 0.001f && !r.full);
    // The own gain takes it above full scale: cut off, though the converter is fine.
    q.in.setGain(4.f);
    q.run(second);
    r = q.in.recent();
    REQUIRE(std::fabs(r.peak - 0.4f) < 0.001f && std::fabs(r.out - 1.6f) < 0.002f && !r.full);
    q.in.setGain(1.f);
    q.run(3 * second);
    REQUIRE(std::fabs(q.in.recent().out - 0.4f) < 0.001f);
    // The converter at its end: seen from one sample, for a second or two.
    q.play = [at = q.frame + 100](std::size_t i) { return i == at ? -1.0 : 0.01; };
    q.run(1);
    REQUIRE(q.in.recent().full && q.in.recent().peak == 1.f);
    q.run(second / 2);
    REQUIRE(q.in.recent().full);
    q.run(3 * second);
    REQUIRE(!q.in.recent().full && q.in.recent().peak == 0.01f);
    // Muted: still what the instrument delivers, and what the gain would make of it.
    q.in.setMute(true);
    q.run(3 * second);
    REQUIRE(q.in.recent().peak == 0.01f && q.in.recent().out == 0.01f);
    // No input for seconds: nothing to say about it.
    q.input = false;
    q.run(3 * second);
    REQUIRE(q.in.recent().peak == 0.f && q.in.recent().out == 0.f);
    q.input = true;
    // Not a number: not a level. A new device: nothing of the old one.
    q.play = [](std::size_t) { return std::nan(""); };
    q.run(3 * second);
    REQUIRE(q.in.recent().peak == 0.f);
    q.play = [](std::size_t) { return 1.0; };
    q.run(1);
    REQUIRE(q.in.recent().full);
    q.in.reset();
    REQUIRE(q.in.recent().peak == 0.f && !q.in.recent().full);
    q.play = [](std::size_t) { return 0.25; };
    q.run(1);
    REQUIRE(q.in.recent().peak == 0.25f && !q.in.recent().full);
    // The second channel counts as well.
    Rig two(128, 2);
    two.play = [](std::size_t) { return -0.3; };
    two.run(1);
    REQUIRE(two.in.recent().peak == 0.3f);
}
#endif
}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string_view name(argv[1]);
    if (name == "gain") gain();
    else if (name == "start") start();
    else if (name == "monitor") monitor();
    else if (name == "exact") exact();
    else if (name == "again") again();
    else if (name == "uncaptured") uncaptured();
#ifndef JAE_INPUT_BEFORE
    else if (name == "level") level();
#endif
    else return 2;
    std::printf("input_%s PASS\n", argv[1]);
}
