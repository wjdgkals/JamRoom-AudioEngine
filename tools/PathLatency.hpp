// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// BL-017 (docs/PAIR_TEST_GUIDE_KO.md 7a): how long a sound takes from one
// computer's input to the other's output. The sender picks 21 ms of what it
// sends every few seconds and tells the listener those samples and when they
// came in; the listener finds them in what its output really played. Works
// with any sound that does not repeat itself (noise, most playing), not with a
// steady tone. Report only: the audio does not depend on it.
//
// From the callback that brought the first sample in to the callback that took
// it out, both at their entry, plus its place in them. The converters and the
// driver are outside: what the drivers say of them is told apart, and echo=1
// measures the peer's with a cable.
#include "PeerProbe.hpp"

#include <cstdio>
#include <memory>
#include <optional>
#include <string>

namespace jamroom::audio::p2::latency {

struct Snippet {
    static constexpr std::size_t frames = 1024;
    U at{};  // when the first frame came in, us of the sender's clock
    std::array<float, frames> x{};
    double rms() const {
        double e = 0;
        for (const float v : x) e += double(v) * v;
        return std::sqrt(e / double(frames));
    }
};

// A quarter of a snippet on the probe's port. Only its loudness is lost (it is
// scaled to its own peak); every value read is checked.
struct Piece {
    static constexpr unsigned pieces = 4;
    static constexpr std::size_t part = Snippet::frames / pieces;
    static constexpr int size = 24 + int(part) * 2;
    static constexpr std::int32_t unknown = -1;
    std::uint32_t id{};
    std::uint8_t index{};
    U at{};
    std::int32_t inputFrames{unknown};  // what the sender's driver says of its input
    std::int32_t hearsUs{unknown};      // what the sender measures of our sound at its output
    std::array<std::int16_t, part> x{};
    void write(char* p) const {
        put(p, 0x314C504A, 4);  // "JPL1"
        put(p + 4, id & 0xFFFFFF, 3);
        put(p + 7, index, 1);
        put(p + 8, at, 8);
        put(p + 16, std::uint32_t(inputFrames), 4);
        put(p + 20, std::uint32_t(hearsUs), 4);
        for (std::size_t i = 0; i < part; ++i) put(p + 24 + 2 * i, std::uint16_t(x[i]), 2);
    }
    bool read(const char* p, int n) {
        if (n != size || get(p, 4) != 0x314C504A) return false;
        id = std::uint32_t(get(p + 4, 3));
        index = std::uint8_t(get(p + 7, 1));
        at = get(p + 8, 8);
        inputFrames = std::int32_t(std::uint32_t(get(p + 16, 4)));
        hearsUs = std::int32_t(std::uint32_t(get(p + 20, 4)));
        for (std::size_t i = 0; i < part; ++i) x[i] = std::int16_t(std::uint16_t(get(p + 24 + 2 * i, 2)));
        if (inputFrames < 0 || inputFrames > 96000) inputFrames = unknown;
        if (hearsUs < 0 || hearsUs > 10000000) hearsUs = unknown;
        return index < pieces && at < U(1) << 52;
    }

private:
    static void put(char* p, U v, int n) { for (int i = 0; i < n; ++i) p[i] = char((v >> (8 * i)) & 0xFF); }
    static U get(const char* p, int n) {
        U v = 0;
        for (int i = 0; i < n; ++i) v |= U(static_cast<unsigned char>(p[i])) << (8 * i);
        return v;
    }
};

// Where `ref` is in y. Found only if it is alike enough and no other place is
// nearly as much: a tone or a held note fits every period, any answer would be
// a guess. The notes of an instrument resemble themselves one period on (0.9):
// that is told apart only where the copy is as good as exact.
struct Match {
    long at{-1};        // index in y, -1: not found
    double like{}, next{};  // correlation there, and the best one outside its own peak
    // BL-056, others: how many more participants may sound in y at the same
    // time. Each as loud as this one takes its share of the likeness (noise:
    // 1 / sqrt(how many)); in turn the next best place must be far behind.
    bool clear(unsigned others = 0) const {
        if (others && like >= 0.6 / std::sqrt(1.0 + others) && next <= 0.5 * like) return true;
        if (like >= 0.6 && next <= 0.8 * like) return true;
        return like >= 0.99 && next <= 0.97 && 1 - next >= 10 * (1 - like);
    }
};
inline Match find(const Snippet& ref, const std::vector<float>& y, unsigned others = 0) {
    constexpr std::size_t n = Snippet::frames;
    Match m;
    if (y.size() < n) return m;
    double ee = 0;
    for (const float v : ref.x) ee += double(v) * v;
    if (!(ee > 0)) return m;
    const std::size_t places = y.size() - n + 1;
    std::vector<float> r(places);
    std::vector<double> sum(y.size() + 1);  // energy up to here
    for (std::size_t i = 0; i < y.size(); ++i) sum[i + 1] = sum[i] + double(y[i]) * y[i];
    std::size_t best = 0;
    for (std::size_t k = 0; k < places; ++k) {
        const double e = sum[k + n] - sum[k];
        if (e < 1e-9 * double(n)) continue;  // below -90 dBFS: silence
        float c[8]{};
        for (std::size_t i = 0; i < n; i += 8)
            for (std::size_t j = 0; j < 8; ++j) c[j] += ref.x[i + j] * y[k + i + j];
        double all = 0;
        for (const float v : c) all += v;
        r[k] = float(std::fabs(all) / std::sqrt(ee * e));  // a cable may turn it over
        if (r[k] > r[best]) best = k;
    }
    m.like = r[best];
    std::size_t lo = best, hi = best;  // its own peak
    while (lo > 0 && (best - lo < 8 || r[lo] > 0.5f * r[best])) --lo;
    while (hi + 1 < places && (hi - best < 8 || r[hi] > 0.5f * r[best])) ++hi;
    for (std::size_t k = 0; k < places; ++k)
        if (k < lo || k > hi) m.next = std::max(m.next, double(r[k]));
    if (m.clear(others)) m.at = long(best);
    return m;
}

// Between the session and the driver, on the driver thread: keeps the last
// seconds of the finished output with the time of every callback, and copies a
// snippet of the input when asked to. It changes nothing: no allocation, lock,
// wait or I/O.
class Tap final : public DeviceBackend, public DeviceSink {
public:
    static constexpr std::size_t kept = std::size_t(1) << 17, calls = std::size_t(1) << 13;  // 2.7 s; its callbacks down to 16 frames
    Tap(DeviceBackend& device, MonotonicClock clock) : device_(device), clock_(clock), out_(new std::atomic<float>[kept]()), call_(new Call[calls]()) {}
    // Before open(): the engine makes its own test noise, which no driver sees.
    void synthetic(const P2Engine* e) noexcept { engine_ = e; }

    // One other thread:
    void ask() noexcept { int none = idle; (void)state_.compare_exchange_strong(none, wanted, std::memory_order_acq_rel); }
    bool take(Snippet& s) {
        if (state_.load(std::memory_order_acquire) != full) return false;
        s = snippet_;
        state_.store(idle, std::memory_order_release);
        return true;
    }
    struct Heard {
        std::vector<float> x;
        std::vector<std::pair<std::size_t, U>> at;  // callbacks: index in x of the first frame, time
        double rate{48000};
        double timeUs(std::size_t i) const {  // of x[i]
            auto c = std::upper_bound(at.begin(), at.end(), i, [](std::size_t v, const auto& a) { return v < a.first; });
            --c;
            return double(c->second) + double(i - c->first) * 1e6 / rate;
        }
    };
    // The output of the callbacks from `from` to `to`. False: not (all) there any more.
    bool heard(U from, U to, Heard& h) const {
        h.x.clear();
        h.at.clear();
        h.rate = rate_.load(std::memory_order_relaxed);
        const U n = called_.load(std::memory_order_acquire), end = outN_.load(std::memory_order_acquire);
        if (!n) return false;
        U k = n;
        while (k > 0 && n - k < calls - 64) {
            --k;
            if (call_[k % calls].at.load(std::memory_order_relaxed) <= from) break;
        }
        const U first = call_[k % calls].frame.load(std::memory_order_relaxed);
        if (call_[k % calls].at.load(std::memory_order_relaxed) > from || end - first > kept - 16384) return false;
        U stop = end;
        for (; k < n; ++k) {
            const U f = call_[k % calls].frame.load(std::memory_order_relaxed), t = call_[k % calls].at.load(std::memory_order_relaxed);
            if (t > to) { stop = f; break; }
            h.at.emplace_back(std::size_t(f - first), t);
        }
        h.x.resize(std::size_t(stop - first));
        for (std::size_t i = 0; i < h.x.size(); ++i) h.x[i] = out_[(first + i) % kept].load(std::memory_order_acquire);  // before the check below
        return outN_.load(std::memory_order_relaxed) - first <= kept - 8192 && called_.load(std::memory_order_relaxed) - n < 32;  // not overwritten meanwhile
    }

    std::vector<std::string> outputs() override { return device_.outputs(); }
    std::vector<std::string> inputs() override { return device_.inputs(); }
    bool open(const DeviceRequest& r, Negotiated& a) override { return device_.open(r, a); }
    bool start(DeviceSink& s) override { sink_ = &s; return device_.start(*this); }
    void stop() override { device_.stop(); }
    void close() override { device_.close(); }
    void started(double rate, int buffer) noexcept override {
        rate_.store(rate > 0 ? rate : 48000, std::memory_order_relaxed);
        filled_ = 0;
        sink_->started(rate, buffer);
    }
    void fault(DeviceFault f) noexcept override { sink_->fault(f); }
    void entryTime(std::uint64_t us) noexcept override { sink_->entryTime(us); }
    void capture(const float* const* ins, int channels, int frames) noexcept override {
        const U t = clock_.now(clock_.data);
        sink_->capture(ins, channels, frames);
        if (!engine_ && ins && channels > 0 && ins[0]) fill(t, frames, [&](int i) { return ins[0][i]; });
    }
    void render(float* const* outs, int channels, int frames) noexcept override {
        const U t = clock_.now(clock_.data), made = engine_ ? engine_->synthFrames() : 0;
        sink_->render(outs, channels, frames);
        if (engine_ && frames > 0 && engine_->config().input == InputSource::ident && engine_->synthFrames() == made + U(frames)) {
            const auto& c = engine_->config();
            fill(t, frames, [&](int i) { return trace::ident(c.seed, made + U(i), c.amp); });
        }
        if (!outs || channels < 1 || !outs[0] || frames <= 0) return;
        const U f = outN_.load(std::memory_order_relaxed), k = called_.load(std::memory_order_relaxed);
        for (int i = 0; i < frames; ++i) out_[(f + U(i)) % kept].store(outs[0][i], std::memory_order_relaxed);
        call_[k % calls].frame.store(f, std::memory_order_relaxed);
        call_[k % calls].at.store(t, std::memory_order_relaxed);
        outN_.store(f + U(frames), std::memory_order_release);
        called_.store(k + 1, std::memory_order_release);
    }

private:
    enum { idle, wanted, full };
    template <class Fn> void fill(U t, int frames, Fn sample) noexcept {
        if (state_.load(std::memory_order_acquire) != wanted) { filled_ = 0; return; }
        if (!filled_) snippet_.at = t;
        for (int i = 0; i < frames && filled_ < Snippet::frames; ++i) {
            const float v = sample(i);
            snippet_.x[filled_++] = std::isfinite(v) ? v : 0.f;
        }
        if (filled_ == Snippet::frames) { filled_ = 0; state_.store(full, std::memory_order_release); }
    }
    struct Call { std::atomic<U> frame{}, at{}; };
    DeviceBackend& device_;
    MonotonicClock clock_;
    DeviceSink* sink_{};
    const P2Engine* engine_{};
    std::unique_ptr<std::atomic<float>[]> out_;
    std::unique_ptr<Call[]> call_;
    std::atomic<U> outN_{}, called_{};
    std::atomic<double> rate_{48000};
    std::atomic<int> state_{idle};
    Snippet snippet_{};
    std::size_t filled_{};
};

struct Times {
    std::vector<double> ms;
    double middle() const {
        if (ms.empty()) return -1;
        auto v = ms;
        std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(v.size() / 2), v.end());
        return v[v.size() / 2];
    }
    std::string text() const {
        if (ms.empty()) return "unknown";
        char b[96];
        std::snprintf(b, sizeof b, "p50=%.2f min=%.2f max=%.2f", middle(), *std::min_element(ms.begin(), ms.end()), *std::max_element(ms.begin(), ms.end()));
        return b;
    }
};

// Both directions between one side and each of its peers, on a thread of its
// own: the search takes some 10 ms, which neither the owner nor the probe's
// answers should wait for.
class Meter {
public:
    static constexpr U everyUs = 5000000, farthestUs = 600000, echoUs = 1200000, marginUs = 5000;
    static constexpr double quiet = 1e-4;  // RMS -80 dBFS: nothing to look for
    struct Report {
        Times heard, echo;            // the peer's sound at our output; our own, back through a cable at the peer
        unsigned heardTried{}, echoTried{};
        double unsureMs{};            // each `heard` may be wrong by so much: how well the clocks' offset is known
        double peerHearsMs{-1};       // the same of our sound, told by the peer
        std::int32_t peerInput{-1};   // frames, of the peer's driver
    };
    // echo: with one peer only, else nobody knows whose cable it came through.
    Meter(Tap& tap, probe::Link& link, MonotonicClock clock, bool echo, std::size_t peers = 1) : tap_(tap), link_(link), clock_(clock), echo_(echo && peers == 1), from_(peers) {}
    ~Meter() { stop(); }
    // Before link.start().
    void listen() { link_.other([this](std::size_t i, const char* p, int n) { return take(from_[i], p, n); }); }
    void start() { run_ = true; thread_ = std::thread([this] { loop(); }); }
    void stop() {
        run_ = false;
        if (thread_.joinable()) thread_.join();
    }
    // Any thread: whether what comes in is sent now.
    void state(bool sending, std::int32_t inputFrames) noexcept { sending_ = sending; inputFrames_ = inputFrames; }
    // Any thread: whether what comes from this peer is played.
    void open(std::size_t i, bool yes) noexcept { from_[i].open = yes; }
    // Any thread: whether this peer may be sent pieces of our input. Not before it has answered.
    void may(std::size_t i, bool yes) noexcept { from_[i].may = yes; }
    // The latency in ms of `s`, which came in at `at` of our clock; none: not found.
    static std::optional<double> search(const Tap& tap, const Snippet& s, double at, double before, double after, unsigned others = 0) {
        Tap::Heard h;
        if (at < before || !tap.heard(U(at - before), U(at + after), h) || h.at.empty()) return {};
        const auto m = find(s, h.x, others);
        if (m.at < 0) return {};
        return (h.timeUs(std::size_t(m.at)) - at) / 1000;
    }
    Report report(std::size_t i = 0) const { std::lock_guard<std::mutex> g(m_); return from_[i].r; }

private:
    struct Coming { std::uint32_t id{}; unsigned have{}; Snippet s; };
    struct From {  // one peer
        std::atomic<bool> open{false}, may{false};
        Coming coming{};
        Snippet theirs{};
        bool isTheirs{};
        Report r;
        // the meter's thread only:
        bool isDue{};
        Snippet due;
        double dueAt{}, unsure{};
    };
    bool take(From& f, const char* p, int n) {  // the link's thread
        Piece q;
        if (!q.read(p, n)) return false;
        std::lock_guard<std::mutex> g(m_);
        if (q.id != f.coming.id || q.at != f.coming.s.at) { f.coming = {}; f.coming.id = q.id; f.coming.s.at = q.at; }
        for (std::size_t i = 0; i < Piece::part; ++i) f.coming.s.x[q.index * Piece::part + i] = float(q.x[i]) / 32768.f;
        f.coming.have |= 1u << q.index;
        f.r.peerInput = q.inputFrames;
        if (q.hearsUs >= 0) f.r.peerHearsMs = double(q.hearsUs) / 1000;
        if (f.coming.have == (1u << Piece::pieces) - 1) {
            f.theirs = f.coming.s;
            f.isTheirs = true;
            f.coming = {};
        }
        return true;
    }
    void send(const Snippet& s) {
        float peak = 0;
        for (const float v : s.x) peak = std::max(peak, std::fabs(v));
        ++id_;
        for (std::size_t to = 0; to < from_.size(); ++to) {
            if (!from_[to].may) continue;
            double hears;
            { std::lock_guard<std::mutex> g(m_); hears = from_[to].r.heard.middle(); }
            for (unsigned k = 0; k < Piece::pieces; ++k) {
                Piece q;
                q.id = id_ & 0xFFFFFF;
                q.index = std::uint8_t(k);
                q.at = s.at;
                q.inputFrames = inputFrames_;
                q.hearsUs = hears >= 0 ? std::int32_t(hears * 1000) : Piece::unknown;
                for (std::size_t i = 0; i < Piece::part; ++i) q.x[i] = std::int16_t(std::lround(s.x[k * Piece::part + i] / peak * 32000));
                std::vector<char> b(static_cast<std::size_t>(Piece::size));  // not a function to MSVC
                q.write(b.data());
                link_.post(to, std::move(b));
            }
        }
    }
    void loop() {
        U next = 0;
        bool isOwn = false;
        Snippet own;
        while (run_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            const U now = clock_.now(clock_.data);
            if (!sending_) next = now + 1000000;  // what came in before is not all sent
            else if (now >= next) { next = now + everyUs; tap_.ask(); }
            if (Snippet s; tap_.take(s) && sending_ && s.rms() > quiet) {
                send(s);
                if (echo_ && !isOwn) { own = s; isOwn = true; }
            }
            constexpr double length = double(Snippet::frames) * 1e6 / 44100 + 50000;  // its end, and a callback more
            unsigned sounding = 0;
            for (const auto& f : from_) sounding += f.open;
            for (std::size_t i = 0; i < from_.size(); ++i) {
                auto& f = from_[i];
                if (!f.isDue) {
                    bool got = false;
                    { std::lock_guard<std::mutex> g(m_); if ((got = f.isTheirs)) { f.due = f.theirs; f.isTheirs = false; } }
                    double offset = 0, half = 0;
                    if (got && f.open && link_.state(i).clock.offset(double(now), offset, half)) {
                        f.dueAt = double(f.due.at) - offset;
                        // Not trusted: a time that cannot be is not waited for.
                        f.isDue = std::fabs(f.dueAt - double(now)) < 2e6 && half < 5e5;
                        f.unsure = half;
                    }
                }
                if (f.isDue && double(now) > f.dueAt + double(farthestUs) + length) {
                    f.isDue = false;
                    const bool open = f.open;
                    const auto ms = search(tap_, f.due, f.dueAt, f.unsure + double(marginUs), double(farthestUs) + length, sounding - std::min(sounding, open ? 1u : 0u));
                    std::lock_guard<std::mutex> g(m_);
                    f.r.heardTried += f.open;  // locked meanwhile: nothing was to be found
                    if (ms) { f.r.heard.ms.push_back(*ms); f.r.unsureMs = std::max(f.r.unsureMs, f.unsure / 1000); }
                }
            }
            if (isOwn && double(now) > double(own.at) + double(echoUs) + length) {
                isOwn = false;
                const auto ms = search(tap_, own, double(own.at), 0, double(echoUs) + length);
                std::lock_guard<std::mutex> g(m_);
                auto& f = from_[0];
                f.r.echoTried += f.open;
                if (ms) f.r.echo.ms.push_back(*ms);
            }
        }
    }
    Tap& tap_;
    probe::Link& link_;
    MonotonicClock clock_;
    const bool echo_;
    std::thread thread_;
    std::atomic<bool> run_{false}, sending_{false};
    std::atomic<std::int32_t> inputFrames_{-1};
    std::uint32_t id_{};
    mutable std::mutex m_;    // from_[]: coming, theirs, isTheirs, r
    std::vector<From> from_;  // never resized
};

}  // namespace jamroom::audio::p2::latency
