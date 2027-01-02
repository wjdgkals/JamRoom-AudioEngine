// SPDX-License-Identifier: GPL-3.0-or-later
// BL-018: tools/Recording.hpp on recordings whose delay and gaps are known.
#include "Recording.hpp"

#include <functional>
#include <tuple>

using namespace jamroom::audio::p2;
using namespace jamroom::audio::p2::recording;

static int failures = 0;
static void expect(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}
struct File {  // not tmpfile(): that may need an administrator on Windows
    static constexpr const char* name = "recording_test.tmp";
    std::FILE* f = std::fopen(name, "wb+");
    ~File() { if (f) std::fclose(f); std::remove(name); }
};
static std::string bytes(const Stereo& s, unsigned format, unsigned bits, unsigned channels = 2, bool extensible = false) {
    std::string b;
    const auto put = [&](U v, int n) { for (int i = 0; i < n; ++i) b += char((v >> (8 * i)) & 0xFF); };
    const unsigned frame = channels * bits / 8;
    b += "RIFF"; put(0, 4); b += "WAVE"; b += "LIST"; put(3, 4); b += "abc"; put(0, 1);  // a chunk of odd length first
    b += "fmt "; put(extensible ? 40 : 16, 4);
    put(extensible ? 0xFFFE : format, 2); put(channels, 2); put(U(s.rate), 4); put(U(s.rate) * frame, 4); put(frame, 2); put(bits, 2);
    if (extensible) { put(22, 2); put(bits, 2); put(3, 4); put(format, 2); b += std::string(14, '\0'); }
    b += "data"; put(s.in.size() * frame, 4);
    for (std::size_t i = 0; i < s.in.size(); ++i)
        for (unsigned c = 0; c < channels; ++c) {
            const float x = c == 0 ? s.in[i] : c == 1 ? s.out[i] : 0.9f;
            if (format == 3) { std::uint32_t v; std::memcpy(&v, &x, 4); put(v, 4); }
            else put(U(std::llround(double(x) * double((U(1) << (bits - 1)) - 1))), int(bits / 8));
        }
    return b;
}
static const char* parse(const std::string& b, Stereo& s) {
    File t;
    if (!t.f || std::fwrite(b.data(), 1, b.size(), t.f) != b.size()) return "test file";
    std::rewind(t.f);
    return read(t.f, s);
}

static void files() {
    Stereo s, q;
    s.rate = 44100;
    for (int i = 0; i < 9000; ++i) { s.in.push_back(trace::ident(1, U(i), 0.5f)); s.out.push_back(trace::ident(2, U(i), 0.5f)); }
    bool same = true;
    for (const auto& [format, bits, channels, ext] : {std::tuple{1u, 16u, 2u, false}, {1u, 24u, 2u, false}, {1u, 32u, 2u, true}, {3u, 32u, 2u, false}, {1u, 24u, 4u, true}}) {
        const char* why = parse(bytes(s, format, bits, channels, ext), q);
        same &= !why && q.rate == 44100 && q.in.size() == 9000 && q.out.size() == 9000;
        for (std::size_t i = 0; same && i < 9000; ++i) same &= std::fabs(q.in[i] - s.in[i]) < 1e-4 && std::fabs(q.out[i] - s.out[i]) < 1e-4;
    }
    expect(same, "PCM 16, 24, 32, float and more channels are read as written");
    const auto good = bytes(s, 1, 16);
    bool cut = true;
    for (std::size_t n = 0; n < 60; ++n) cut &= parse(good.substr(0, n), q) != nullptr;
    expect(cut, "a file without any sound in it is refused, wherever it ends");
    expect(!parse(good.substr(0, good.size() - 4001), q) && q.in.size() == 7999, "a recording cut short is read to its end");
    auto bad = good;
    bad[34] = 1;  // channels
    expect(parse(bad, q) != nullptr, "one channel is refused");
    bool alive = true;
    for (std::size_t i = 0; i < 60; ++i)
        for (const int v : {0, 1, 127, 255}) {
            bad = good;
            bad[i] = char(v);
            const char* why = parse(bad, q);
            alive &= why || (q.in.size() == q.out.size() && q.in.size() <= 18000);
        }
    expect(alive, "no single wrong byte in the header does harm");
    float nan = NAN;
    s.out[5] = nan;
    expect(!parse(bytes(s, 3, 32), q) && q.out[5] == 0, "what is not a number is silence");
}

// The signal as a program under test would return it.
static Stereo take(unsigned rate, unsigned seconds, const std::function<double(double)>& delayMs, double gain) {
    Stereo s;
    File t;
    if (!t.f || !write(t.f, rate, seconds, 0.06)) return s;
    std::rewind(t.f);
    if (read(t.f, s)) return s;
    for (std::size_t i = 0; i < s.in.size(); ++i) {
        const double p = double(i) - delayMs(double(i) / rate) * rate / 1000;
        const auto k = long(std::floor(p));
        s.out[i] = k < 0 ? 0.f : float(gain * (s.in[std::size_t(k)] + (p - double(k)) * (double(s.in[std::min(s.in.size() - 1, std::size_t(k) + 1)]) - s.in[std::size_t(k)])));
    }
    return s;
}
static void show(const char* name, const Result& r) {
    std::printf("     %s: found %u/%u %s first %.2f last %.2f jumps %u silences %u %.0f ms longest %.0f other %.0f alike %.3f of %.0f ms\n", name, r.found, r.tried, r.delay.text().c_str(),
                r.firstMs, r.lastMs, r.jumps, r.silences, r.silentMs, r.longestMs, r.otherMs, r.alike, r.heardMs);
}

static void delays() {
    for (const auto& [rate, ms, gain] : {std::tuple{48000u, 34.5, 1.0}, {44100u, 61.27, -0.1}, {96000u, 12.0, 0.4}, {48000u, 420.0, 0.02}}) {
        const auto s = take(rate, 12, [ms = ms](double) { return ms; }, gain);
        const auto r = measure(s, 600);
        show("steady", r);
        expect(r.found > 35 && r.found + 1 >= r.tried && std::fabs(r.delay.middle() - ms) < 0.02 && r.jumps == 0, "a known delay is found every time (but perhaps while it fades in)");
        expect(r.silences == 0 && r.otherMs == 0 && r.alike > 0.95 && r.heardMs > 9000, "and nothing is missing from it");
    }
    // The recorder's own noise, sound leaking between its channels, a dull and rough codec.
    auto s = take(48000, 12, [](double) { return 45.0; }, 0.5);
    double low = 0;
    for (std::size_t i = 0; i < s.in.size(); ++i) {
        low += 0.35 * (s.out[i] - low);
        const float in = s.in[i];
        s.in[i] += trace::ident(4, i, 0.0005f) + 0.02f * s.out[i];
        s.out[i] = float(low) + trace::ident(5, i, 0.004f) + 0.02f * in;
    }
    auto r = measure(s, 600);
    show("rough", r);
    expect(r.found + 1 >= r.tried && std::fabs(r.delay.middle() - 45) < 0.1 && r.silences == 0 && r.otherMs == 0, "also through noise, leakage and a dull codec");
    // The program changes its buffer: 40 ms, from 6 s on 50 ms. And one that creeps.
    r = measure(take(48000, 12, [](double t) { return t < 6 ? 40.0 : 50.0; }, 1), 600);
    show("jump", r);
    expect(r.jumps == 1 && std::fabs(r.firstMs - 40) < 0.02 && std::fabs(r.lastMs - 50) < 0.02 && r.otherMs <= 10, "a changed buffer is one jump, not lost sound");
    r = measure(take(48000, 22, [](double t) { return 40 + t * 0.2; }, 1), 600);
    show("creep", r);
    expect(r.jumps == 0 && r.lastMs - r.firstMs > 2.5 && r.lastMs - r.firstMs < 4 && r.silences == 0 && r.otherMs == 0, "a growing delay is seen as growing");
}

static void gaps() {
    auto s = take(48000, 22, [](double) { return 40.0; }, 0.5);
    const auto fill = [&](double t, double ms, bool other) {
        for (std::size_t i = std::size_t(t * 48000), e = i + std::size_t(ms * 48); i < e; ++i) s.out[i] = other ? trace::ident(6, i, 0.03f) : trace::ident(6, i, 0.0003f);
    };
    fill(4, 2.67, false);
    fill(6.003, 5.33, false);
    fill(9, 58.7, false);
    fill(12, 700, false);  // over two of the searches
    fill(16, 100, true);
    const auto r = measure(s, 600);
    show("gaps", r);
    expect(r.silences == 4, "each gap is one, a lost block of 128 as well");
    expect(std::fabs(r.silentMs - 766.7) < 6 && std::fabs(r.longestMs - 700) < 2, "of the right length");
    expect(std::fabs(r.otherMs - 100) <= 20, "other sound in its place is not silence and not the original");
}

static void nothing() {
    auto s = take(48000, 8, [](double) { return 30.0; }, 1);
    std::swap(s.in, s.out);
    auto r = measure(s, 600);
    expect(r.found == 0 && r.swapped, "swapped channels are named");
    for (std::size_t i = 0; i < s.in.size(); ++i) { s.in[i] = trace::ident(1, i, 0.1f); s.out[i] = trace::ident(2, i, 0.1f); }
    r = measure(s, 600);
    expect(r.tried > 20 && r.found == 0 && !r.swapped && r.delay.middle() < 0, "another sound has no delay");
    std::fill(s.out.begin(), s.out.end(), 0.f);
    r = measure(s, 600);
    expect(r.tried > 20 && r.found == 0 && !r.swapped, "nor has silence (the check with the cable pulled out)");
    std::fill(s.in.begin(), s.in.end(), 0.f);
    expect(measure(s, 600).tried == 0 && measure(Stereo{}, 600).tried == 0, "nothing in, nothing tried");
}

int main() {
    files();
    delays();
    gaps();
    nothing();
    std::printf("SUMMARY failures=%d\n", failures);
    return failures ? 1 : 0;
}
