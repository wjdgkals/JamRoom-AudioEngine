// SPDX-License-Identifier: GPL-3.0-or-later
#include "Measure.hpp"
#include "MultiMeasure.hpp"
#include <string>

using namespace jamroom::audio::p2;
namespace mm = multimeasure;
namespace tr = measure::tr;

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string test = argv[1];
    constexpr unsigned B = 256, start = 1024, blocks = 128, end = start + blocks * B;
    const unsigned count = test == "truncated" ? end - B - 7 : end;
    std::vector<float> src(end), absent(end), out(count);
    for (unsigned i = 0; i < end; ++i) {
        src[i] = tr::ident(101, i, .05f);
        absent[i] = tr::ident(202, i, .05f);
    }
    for (unsigned i = start; i < count; ++i) {
        const unsigned b = (i - start) / B;
        if (test == "silent" || (test == "late" && b < 48) ||
            (test == "gap" && b >= 64 && b < 67)) continue;
        out[i] = src[i - (test == "shift" && b >= 64 ? 70 : 40)];
    }
    if (test == "joint") {
        // The louder peer's initial delay is two frames off its window
        // lag. Its unmodelled energy must not hide the quieter peer.
        std::vector<float> loud(end);
        for (unsigned i = 0; i < end; ++i) loud[i] = tr::ident(303, i, .1f);
        for (unsigned i = start; i < end; ++i)
            out[i] += loud[i - (i < start + B ? 62 : 60)];
        mm::Options opt;
        opt.maxLag = 128;
        const auto fit = mm::analyse(out.data(), out.data(), out.data(), count,
            {{src.data(), end, 0}, {loud.data(), end, 0}, {absent.data(), end, 0}}, start, end, opt);
        return fit.src[0].failed || fit.src[1].failed || fit.src[2].failed != blocks;
    }
    tr::Log hand, ring;
    hand.reserve(1); ring.reserve(1);
    hand.add(10000000, 0, end); ring.add(0, 0, end);
    tr::Pcm pcm;
    pcm.reserve(count); pcm.add(out.data(), count);
    const auto one = measure::analyse(pcm, hand, ring, 101, .05f, start, end, 48000, 128);
    mm::Options opt;
    opt.maxLag = 128;
    unsigned observed[2]{}, failed[2]{};
    opt.onFail = [&](std::size_t q, mm::U, long) { ++failed[q]; };
    opt.onBlock = [&](std::size_t q, mm::U, long) { ++observed[q]; };
    auto multi = mm::analyse(out.data(), out.data(), out.data(), count,
                             {{src.data(), end, 0}, {absent.data(), end, 0}}, start, end, opt);
    measure::print(argv[1], one);
    const auto& a = multi.src[0];
    std::printf("multi identified=%u failed=%u missing=%llu reacquired=%llu\n", observed[0], failed[0],
                (unsigned long long)a.missingCapture, (unsigned long long)a.reacquired);
    if (one.blocks != blocks || one.identified != one.latencyN ||
        a.checked != blocks || a.failed != failed[0] || observed[0] + failed[0] != blocks ||
        observed[1] || failed[1] != blocks || multi.src[1].failed != blocks) return 1;
    if (test == "silent") return one.identified || observed[0] || !std::isnan(one.p50);
    if (test == "truncated" && (a.missingCapture != 2 || one.missingCapture != 2)) return 1;
    if (test == "shift" || test == "late") {
        if (!one.reacquired || !a.reacquired) return 1;
        if (test == "shift" && (one.lagMax != 70 || a.lagEnd != 70)) return 1;
    }
    const unsigned expected = test == "late" ? 80 : test == "shift" ? 120 :
                              test == "gap" ? 125 : test == "truncated" ? 126 : 128;
    return one.identified != expected || observed[0] != expected ||
           std::fabs(one.p50 - (10.0 + 40.0 / 48)) > 1e-6;
}
