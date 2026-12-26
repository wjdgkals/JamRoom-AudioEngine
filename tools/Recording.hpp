// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// BL-018 (docs/SYNCROOM_COMPARE_KO.md): the delay and the gaps of any program
// that carries sound, from outside: a separate recorder takes the sound that
// goes in (left) and what comes out (right). One recorder, one clock, nothing
// asked of the program, so two programs are measured with the same ruler.
// Report only. The files are not trusted: every length is checked.
#include "PathLatency.hpp"

#include <cstring>

namespace jamroom::audio::p2::recording {

struct Stereo {
    double rate{48000};
    std::vector<float> in, out;  // left: what went in, right: what came out
};

// RIFF WAVE, PCM 16/24/32 or float 32, two channels or more (the first two).
// Returns nullptr, or why not.
inline const char* read(std::FILE* f, Stereo& s) {
    constexpr U most = 60000000;  // frames: 20 min at 48 kHz
    const auto u = [](const unsigned char* p, int n) { U v = 0; for (int i = 0; i < n; ++i) v |= U(p[i]) << (8 * i); return v; };
    unsigned char h[40];
    if (std::fread(h, 1, 12, f) != 12 || std::memcmp(h, "RIFF", 4) || std::memcmp(h + 8, "WAVE", 4)) return "not a WAV file";
    unsigned format = 0, channels = 0, bits = 0;
    while (std::fread(h, 1, 8, f) == 8) {
        const U size = u(h + 4, 4);
        if (!std::memcmp(h, "data", 4)) {
            if (!channels) return "no format before the sound";
            const std::size_t bytes = bits / 8, frame = bytes * channels, some = 4096;
            const U frames = size / frame;  // of a recording cut short: read to its end
            std::vector<unsigned char> b(frame * some);
            s.in.clear();
            s.out.clear();
            const auto value = [&](const unsigned char* p) {
                const auto v = std::uint32_t(u(p, int(bytes)));
                if (format == 3) { float x; std::memcpy(&x, &v, 4); return std::isfinite(x) ? std::clamp(x, -8.f, 8.f) : 0.f; }
                return float(double(std::int32_t(v << (32 - bits))) / 2147483648.0);
            };
            for (U done = 0; done < frames;) {
                const std::size_t n = std::fread(b.data(), frame, std::size_t(std::min<U>(some, frames - done)), f);
                if (!n) break;
                if ((done += n) > most) return "longer than 60 million frames";
                for (std::size_t i = 0; i < n; ++i) { s.in.push_back(value(&b[i * frame])); s.out.push_back(value(&b[i * frame + bytes])); }
            }
            return s.in.empty() ? "no sound in it" : nullptr;
        }
        U skip = size + (size & 1);
        if (!std::memcmp(h, "fmt ", 4)) {
            if (size < 16) return "bad format";
            const std::size_t n = std::size_t(std::min<U>(size, sizeof h));
            if (std::fread(h, 1, n, f) != n) return "cut short";
            skip -= n;
            format = unsigned(u(h, 2)); channels = unsigned(u(h + 2, 2)); bits = unsigned(u(h + 14, 2));
            const U rate = u(h + 4, 4);
            if (format == 0xFFFE && n >= 26) format = unsigned(u(h + 24, 2));  // extensible
            if (!((format == 1 && (bits == 16 || bits == 24 || bits == 32)) || (format == 3 && bits == 32))) return "only PCM 16, 24, 32 and float 32";
            if (channels < 2 || channels > 64) return "needs two channels";
            if (u(h + 12, 2) != channels * bits / 8) return "bad format";
            if (rate < 44100 || rate > 192000) return "only 44.1 to 192 kHz";
            s.rate = double(rate);
        }
        for (char waste[4096]; skip > 0;) {
            const std::size_t n = std::fread(waste, 1, std::size_t(std::min<U>(skip, sizeof waste)), f);
            if (!n) return "cut short";
            skip -= n;
        }
    }
    return "no sound in it";
}

// The sound to play in: noise between about 200 Hz and 5 kHz, which a phone,
// a cable and any codec pass, and which never repeats. RMS `level`, the same on both
// channels, PCM 16. It begins with a second of silence and fades in and out.
inline bool write(std::FILE* f, unsigned rate, unsigned seconds, double level) {
    const std::uint32_t frames = rate * seconds, bytes = frames * 4;
    unsigned char h[44];
    const auto put = [&](int at, std::uint32_t v, int n) { for (int i = 0; i < n; ++i) h[at + i] = static_cast<unsigned char>(v >> (8 * i)); };
    std::memcpy(h, "RIFF", 4); put(4, 36 + bytes, 4); std::memcpy(h + 8, "WAVEfmt ", 8); put(16, 16, 4);
    put(20, 1, 2); put(22, 2, 2); put(24, rate, 4); put(28, rate * 4, 4); put(32, 4, 2); put(34, 16, 2);
    std::memcpy(h + 36, "data", 4); put(40, bytes, 4);
    if (std::fwrite(h, 1, 44, f) != 44) return false;
    const double pi = 3.14159265358979, up = 1 - std::exp(-2 * pi * 5000 / rate), down = 1 - std::exp(-2 * pi * 200 / rate);
    // Two one-pole low-passes and a high-pass; the gain is found on a first second.
    double a = 0, b = 0, c = 0, sum = 0;
    const auto next = [&](U i) {
        a += up * (double(trace::ident(18, i, 1.f)) - a);
        b += up * (a - b);
        c += down * (b - c);
        return b - c;
    };
    for (unsigned i = 0; i < rate; ++i) { const double v = next(i); sum += v * v; }
    const double gain = level / std::sqrt(sum / rate), fade = rate * 0.5;
    for (std::uint32_t i = 0; i < frames; ++i) {
        const double edge = std::min(double(i) - rate, double(frames - 1 - i)) / fade;
        const double v = i < rate ? 0 : gain * std::clamp(edge, 0.0, 1.0) * next(U(i));
        const auto q = std::uint16_t(std::int16_t(std::lround(std::clamp(v, -0.9, 0.9) * 32767)));
        const unsigned char o[4]{static_cast<unsigned char>(q), static_cast<unsigned char>(q >> 8), static_cast<unsigned char>(q), static_cast<unsigned char>(q >> 8)};
        if (std::fwrite(o, 1, 4, f) != 4) return false;
    }
    return true;
}

struct Result {
    unsigned tried{}, found{};     // four times a second while something goes in
    latency::Times delay;          // ms, of the found ones
    double firstMs{-1}, lastMs{-1};  // middle of the first and of the last quarter
    unsigned jumps{};              // changes of more than 1 ms from one to the next
    double heardMs{};              // sound went in, and its place in what came out is known
    unsigned silences{};           // there it was silent instead, 1 ms or more
    double silentMs{}, longestMs{}, otherMs{};  // otherMs: not silent, but not that sound either
    double alike{};                // middle likeness of the rest, 1: the same but for loudness
    double inPeak{}, outPeak{};
    bool swapped{};                // the channels are the wrong way round
};

inline Result measure(const Stereo& s, double farthestMs) {
    using latency::Snippet;
    Result r;
    const std::size_t n = std::min(s.in.size(), s.out.size()), step = std::size_t(s.rate / 4), reach = std::size_t(farthestMs * s.rate / 1000);
    for (std::size_t i = 0; i < n; ++i) { r.inPeak = std::max(r.inPeak, double(std::fabs(s.in[i]))); r.outPeak = std::max(r.outPeak, double(std::fabs(s.out[i]))); }
    struct At { std::size_t i; long d; };
    // Where what is in x at every step is in y, frames later.
    const auto places = [&](const std::vector<float>& x, const std::vector<float>& y, std::size_t every, unsigned& tried) {
        std::vector<At> v;
        std::vector<float> part;
        for (std::size_t i = 0; i + Snippet::frames + reach <= n; i += every) {
            Snippet q;
            std::copy_n(x.begin() + std::ptrdiff_t(i), Snippet::frames, q.x.begin());
            if (q.rms() < 1e-3) continue;  // -60 dBFS: nothing goes in
            ++tried;
            part.assign(y.begin() + std::ptrdiff_t(i), y.begin() + std::ptrdiff_t(i + reach + Snippet::frames));
            if (const auto m = latency::find(q, part); m.at >= 0) v.push_back({i, m.at});
        }
        return v;
    };
    const auto at = places(s.in, s.out, step, r.tried);
    r.found = unsigned(at.size());
    if (at.empty()) {
        unsigned tried = 0;
        const auto other = places(s.out, s.in, std::max(step, n / 20), tried);
        r.swapped = tried >= 4 && other.size() * 2 > tried;
        return r;
    }
    for (std::size_t k = 0; k < at.size(); ++k) {
        r.delay.ms.push_back(double(at[k].d) * 1000 / s.rate);
        r.jumps += k && std::fabs(r.delay.ms[k] - r.delay.ms[k - 1]) > 1;
    }
    const auto quarter = std::ptrdiff_t(std::max<std::size_t>(1, at.size() / 4));
    r.firstMs = latency::Times{{r.delay.ms.begin(), r.delay.ms.begin() + quarter}}.middle();
    r.lastMs = latency::Times{{r.delay.ms.end() - quarter, r.delay.ms.end()}}.middle();

    // Every 10 ms at the delay found just before or after, whichever is more like it.
    const std::size_t block = std::size_t(s.rate / 100), ms = std::size_t(s.rate / 1000);
    const long around = long(s.rate / 2000);
    struct Block { std::size_t i; long d; double like, gain; };
    std::vector<Block> blocks;
    std::vector<double> likes, gains;
    std::size_t k = 0;
    for (std::size_t i = at.front().i; i + block <= std::min(n, at.back().i + step); i += block) {
        double ee = 0;
        for (std::size_t j = 0; j < block; ++j) ee += double(s.in[i + j]) * s.in[i + j];
        if (ee < 1e-6 * double(block)) continue;
        while (k + 1 < at.size() && at[k + 1].i <= i) ++k;
        Block b{i, at[k].d, 0, 0};
        const auto look = [&](long middle) {
            for (long d = std::max(0L, middle - around); d <= middle + around; ++d) {
                const std::size_t o = i + std::size_t(d);
                if (o + block > n) break;
                double c = 0, e = 0;
                for (std::size_t j = 0; j < block; ++j) { c += double(s.in[i + j]) * s.out[o + j]; e += double(s.out[o + j]) * s.out[o + j]; }
                const double like = e > 0 ? std::fabs(c) / std::sqrt(ee * e) : 0;
                if (like > b.like) b = {i, d, like, std::sqrt(e / ee)};
            }
        };
        look(at[k].d);
        if (b.like < 0.9 && k + 1 < at.size() && std::labs(at[k + 1].d - at[k].d) > 1) look(at[k + 1].d);
        blocks.push_back(b);
        if (b.like >= 0.5) { likes.push_back(b.like); gains.push_back(b.gain); }
    }
    r.alike = latency::Times{likes}.middle();
    const double gain = latency::Times{gains}.middle();
    if (gain <= 0) return r;
    // Silence by the millisecond: 20 dB below what the sound that went in makes.
    std::size_t run = 0, last = 0;
    const auto end = [&] {
        if (run) { ++r.silences; r.longestMs = std::max(r.longestMs, double(run)); }
        run = 0;
    };
    for (const auto& b : blocks) {
        if (b.i != last) end();
        last = b.i + block;
        unsigned silent = 0, judged = 0;
        for (std::size_t j = 0; j + ms <= block; j += ms) {
            const std::size_t o = b.i + std::size_t(b.d) + j;
            if (o + ms > n) break;
            double x = 0, y = 0;
            for (std::size_t q = 0; q < ms; ++q) { x += double(s.in[b.i + j + q]) * s.in[b.i + j + q]; y += double(s.out[o + q]) * s.out[o + q]; }
            ++judged;
            if (y < 0.01 * gain * gain * x) { ++silent; ++run; } else end();
        }
        r.heardMs += judged;
        r.silentMs += silent;
        if (b.like < 0.5) r.otherMs += judged - silent;
    }
    end();
    return r;
}

}  // namespace jamroom::audio::p2::recording
