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
    if (test == "reanchor") {
        // 4.5.5f.2 CP3: a listener device that re-anchors after a stall does
        // not count the stalled frames. From block 64 its frame index falls
        // 100 frames behind both senders: frame-index lags 40/60 become
        // -60/-40. A search over 1..maxLag can never find them again (the
        // 4.5.5f.1 Windows 600 s failure: every sender at the listener lost
        // at once); a signed range (Ref::offset) does.
        std::vector<float> a(end + 256), b(end + 256), mix(end);
        for (unsigned i = 0; i < end + 256; ++i) { a[i] = tr::ident(101, i, .05f); b[i] = tr::ident(404, i, .05f); }
        for (unsigned i = start; i < end; ++i) {
            const unsigned k = (i - start) / B >= 64 ? i + 100 : i;
            mix[i] = a[k - 40] + b[k - 60];
        }
        auto run = [&](long long off) {
            mm::Options o;
            o.maxLag = off ? 384 : 256;  // signed: -128..255, the positive range kept (4.5.5h CP0)
            return mm::analyse(mix.data(), mix.data(), mix.data(), end,
                               {{a.data(), end + 256, off}, {b.data(), end + 256, off}, {absent.data(), end, off}}, start, end, o);
        };
        const auto pos = run(0), sig = run(-128);
        auto ident = [](const mm::Source& s) { return unsigned(s.checked - s.failed); };
        std::printf("reanchor positive=%u/%u,%u/%u signed=%u/%u,%u/%u lag_end=%ld,%ld\n", ident(pos.src[0]), unsigned(pos.src[0].checked),
                    ident(pos.src[1]), unsigned(pos.src[1].checked), ident(sig.src[0]), unsigned(sig.src[0].checked), ident(sig.src[1]),
                    unsigned(sig.src[1].checked), sig.src[0].lagEnd - 128, sig.src[1].lagEnd - 128);
        const bool posLost = ident(pos.src[0]) <= 64 && ident(pos.src[1]) <= 64;
        const bool sigFound = ident(sig.src[0]) >= 118 && ident(sig.src[1]) >= 118 && sig.src[0].lagEnd - 128 == -60 &&
                              sig.src[1].lagEnd - 128 == -40 && ident(sig.src[2]) == 0;
        // The signed range still reaches the largest positive lag of the
        // positive range (250 of 1..255), and an absent signal stays absent.
        std::vector<float> far(end);
        for (unsigned i = start; i < end; ++i) far[i] = a[i - 250];
        mm::Options o;
        o.maxLag = 384;
        const auto fr = mm::analyse(far.data(), far.data(), far.data(), end, {{a.data(), end + 256, -128}, {absent.data(), end, -128}},
                                    start, end, o);
        const bool farFound = ident(fr.src[0]) == 128 && fr.src[0].lagEnd - 128 == 250 && ident(fr.src[1]) == 0;
        std::printf("reanchor far=%u/128 lag=%ld absent=%u\n", ident(fr.src[0]), fr.src[0].lagEnd - 128, ident(fr.src[1]));
        return !(posLost && sigFound && farFound);
    }
    if (test == "locked") {
        // The output is locked for 30 s of 40 (p2win: s, t or b, then r a while
        // later). Every eighth silent block starts a search: it must not try
        // each lag, or the summary comes minutes after the q. What is found
        // afterwards is found all the same, at its new lag.
        constexpr unsigned total = 40 * 48000, from = 48000, off = 5 * 48000, on = 35 * 48000;
        std::vector<float> x(total);
        for (unsigned i = 1200; i < total; ++i)
            if (i < off || i >= on) x[i] = tr::ident(101, i - (i < off ? 1200 : 1500), .05f);
        tr::Log h, r;
        h.reserve(1); r.reserve(1);
        h.add(10000000, 0, total); r.add(0, 0, total);
        tr::Pcm p;
        p.reserve(total); p.add(x.data(), total);
        const auto m = measure::analyse(p, h, r, 101, .05f, from, total);
        measure::print("locked", m);
        std::printf("locked searches=%llu lags_tried=%llu\n", (unsigned long long)m.searches, (unsigned long long)m.compared);
        const measure::U heard = (off - from + total - on) / 256;
        return m.searches < 600 || m.compared > 3 * 19200 || m.lag0 != 1200 || m.lagMax != 1500 || m.reacquired != 1 ||
               m.identified + 12 < heard || m.identified > heard;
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
