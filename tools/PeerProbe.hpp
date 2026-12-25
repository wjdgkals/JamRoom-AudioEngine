// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// BL-017: round trip and clock difference between two computers, for the pair
// tests (tools/PairSession.hpp). A small question and answer on a UDP port of
// its own, 10 times a second, with the same clock the engine uses. The audio
// does not depend on it, nothing in the engine reads it.
#include "P2Engine.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace jamroom::audio::p2::probe {

// The peer's clock against ours, from questions sent at t1 and answered at t4
// (our clock), received at t2 and answered at t3 (its clock), all in us.
// offset = peer - ours, wrong by at most half the round trip. Only its slope
// is used: an asymmetric path shifts all offsets alike. Of every `windowUs`
// only the fastest round trip counts, the least delayed in a queue.
class ClockDiff {
public:
    static constexpr double windowUs = 5e6;
    struct Fit {
        bool valid{};
        double ppm{};       // > 0: the peer's clock runs faster than ours
        double spanS{};     // the windows it is taken from
        double residualUs{};// median distance of the windows from the line
    };
    void add(double t1, double t2, double t3, double t4) {
        const double rtt = (t4 - t1) - (t3 - t2), offset = ((t2 - t1) + (t3 - t4)) / 2;
        // Its clock jumped (the computer was restarted): start again.
        if (!w_.empty() && std::fabs(offset - w_.back().offset) > 1e6) w_.clear();
        if (w_.empty() || t4 - w_.back().from >= windowUs) {
            if (w_.size() >= most) w_.erase(w_.begin());
            w_.push_back({t4, t4, offset, rtt});
        } else if (rtt < w_.back().rtt) {
            w_.back() = {w_.back().from, t4, offset, rtt};
        }
    }
    // Median of the slopes between windows at least a third of the span apart:
    // single windows with a busy line do not move it.
    Fit fit() const {
        Fit f;
        if (w_.size() < 6) return f;
        f.spanS = (w_.back().at - w_.front().at) / 1e6;
        const std::size_t step = std::max<std::size_t>(1, w_.size() / 3);
        std::vector<double> v;
        v.reserve(w_.size() * w_.size() / 4 + 8);
        for (std::size_t i = 0; i + step < w_.size(); ++i)
            for (std::size_t j = i + step; j < w_.size(); ++j) v.push_back((w_[j].offset - w_[i].offset) / (w_[j].at - w_[i].at));
        const double slope = median(v);
        std::vector<double> r;
        for (const auto& w : w_) r.push_back(w.offset - w_.front().offset - slope * (w.at - w_.front().at));
        const double mid = median(r);
        for (auto& x : r) x = std::fabs(x - mid);
        f.residualUs = median(r);
        f.ppm = slope * 1e6;
        f.valid = true;
        return f;
    }

private:
    static constexpr std::size_t most = 720;  // one hour
    struct Window { double from, at, offset, rtt; };
    static double median(std::vector<double>& v) {
        if (v.empty()) return 0;
        const auto m = v.begin() + std::ptrdiff_t(v.size() / 2);
        std::nth_element(v.begin(), m, v.end());
        return *m;
    }
    std::vector<Window> w_;
};

// Round trips in 0.1 ms steps up to 1 s.
struct Rtts {
    std::vector<U> bins = std::vector<U>(10001);
    U n{};
    double minUs{1e18}, maxUs{};
    void add(double us) {
        ++bins[std::size_t(std::clamp(us / 100.0, 0.0, 10000.0))];
        ++n;
        minUs = std::min(minUs, us);
        maxUs = std::max(maxUs, us);
    }
    double ms(double q) const {
        U seen = 0;
        for (std::size_t i = 0; i < bins.size(); ++i)
            if ((seen += bins[i]) > U(q * double(n)) || (seen == n && n)) return std::min(double(i + 1) / 10, maxUs / 1000);
        return 0;
    }
    void clear() { *this = Rtts{}; }
};

// What one side tells the other with every question and answer.
struct About {
    std::int32_t milliPpm{INT32_MIN};  // its device against its own clock, INT32_MIN: not known
    std::uint16_t block{};
    std::uint8_t flags{};              // 1: its output is open, 2: it ends its session now
};
struct Message {
    static constexpr int size = 36;
    std::uint8_t kind{};  // 1 question, 2 answer
    std::uint32_t seq{};
    About about{};
    U t2{}, t3{};
    void write(char* p) const {
        std::fill_n(p, size, char(0));
        put(p, 0x3152504A, 4);  // "JPR1"
        put(p + 4, kind, 1);
        put(p + 5, about.flags, 1);
        put(p + 6, about.block, 2);
        put(p + 8, seq, 4);
        put(p + 12, std::uint32_t(about.milliPpm), 4);
        put(p + 16, t2, 8);
        put(p + 24, t3, 8);
    }
    bool read(const char* p, int n) {
        if (n != size || get(p, 4) != 0x3152504A) return false;
        kind = std::uint8_t(get(p + 4, 1));
        about.flags = std::uint8_t(get(p + 5, 1));
        about.block = std::uint16_t(get(p + 6, 2));
        seq = std::uint32_t(get(p + 8, 4));
        about.milliPpm = std::int32_t(std::uint32_t(get(p + 12, 4)));
        t2 = get(p + 16, 8);
        t3 = get(p + 24, 8);
        return kind == 1 || kind == 2;
    }

private:
    static void put(char* p, U v, int n) { for (int i = 0; i < n; ++i) p[i] = char((v >> (8 * i)) & 0xFF); }
    static U get(const char* p, int n) {
        U v = 0;
        for (int i = 0; i < n; ++i) v |= U(static_cast<unsigned char>(p[i])) << (8 * i);
        return v;
    }
};

// The state of one side, without a socket: the caller passes times and bytes.
class Peer {
public:
    // The next question at `now`.
    Message ask(U now) {
        Message m;
        m.kind = 1;
        m.seq = ++seq_;
        auto& s = sent_[m.seq % sent_.size()];
        if (s.open && contact) ++lost;
        s = {m.seq, now, true};
        return m;
    }
    // A datagram from the peer's address. True: `reply` is to be sent, with t3 set to the time then.
    bool take(const char* p, int n, U now, Message& reply) {
        Message m;
        if (!m.read(p, n)) { ++bad; return false; }
        lastUs = now;
        about = m.about;
        if (m.kind == 1) {
            reply = {};
            reply.kind = 2;
            reply.seq = m.seq;
            reply.t2 = now;
            return true;
        }
        auto& s = sent_[m.seq % sent_.size()];
        // Its values are not trusted: an answer to an open question only, and a possible one.
        const U held = m.t3 - m.t2;
        if (!s.open || s.seq != m.seq || m.t3 < m.t2 || m.t3 > (U(1) << 52) || now < s.at || held > now - s.at) { ++bad; return false; }
        s.open = false;
        contact = true;
        ++answers;
        const double rtt = double(now - s.at - held);
        all.add(rtt);
        recent.add(rtt);
        clock.add(double(s.at), double(m.t2), double(m.t3), double(now));
        return false;
    }
    ClockDiff clock;
    Rtts all, recent;
    About about{};   // the peer's
    bool contact{};  // it has answered
    U answers{}, lost{}, bad{}, lastUs{};  // lost: no answer within 64 questions, from the first answer on

private:
    struct Sent { std::uint32_t seq; U at; bool open; };
    std::array<Sent, 64> sent_{};
    std::uint32_t seq_{};
};

// The same on a socket and a thread of its own.
class Link {
public:
    ~Link() { stop(); }
    // Before start(): the port, bound as the engine's.
    bool open(bool anyInterface, std::uint16_t port) { return port_.open(anyInterface, port); }
    const sockaddr_in& address() const noexcept { return port_.address(); }
    void start(const sockaddr_in& peer, std::uint16_t block) {
        to_ = {&port_, peer};
        block_ = block;
        run_ = true;
        thread_ = std::thread([this] { loop(); });
    }
    void stop() {
        run_ = false;
        if (thread_.joinable()) thread_.join();
    }
    // Owner, before the engine is stopped: the peer learns that this end is meant.
    void goodbye() {
        flags_.store(2, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(350));  // three questions
    }
    bool peerLeft() const noexcept { return left_.load(std::memory_order_relaxed); }
    // Any thread: what the peer is told about this side.
    void tell(std::int64_t milliPpm, bool outputOpen) noexcept {
        ppm_.store(milliPpm > INT32_MIN && milliPpm <= INT32_MAX ? std::int32_t(milliPpm) : INT32_MIN, std::memory_order_relaxed);
        flags_.store(outputOpen ? 1 : 0, std::memory_order_relaxed);
    }
    Peer state() const { std::lock_guard<std::mutex> g(m_); return s_; }
    void clearRecent() { std::lock_guard<std::mutex> g(m_); s_.recent.clear(); }
    U strangers() const noexcept { return strangers_.load(std::memory_order_relaxed); }

private:
    void send(Message m) {
        m.about = {ppm_.load(std::memory_order_relaxed), block_, std::uint8_t(flags_.load(std::memory_order_relaxed))};
        if (m.kind == 2) m.t3 = steadyUs(nullptr);
        char b[Message::size];
        m.write(b);
        (void)Port::reply(&to_, b, Message::size);
    }
    void loop() {
        U next = steadyUs(nullptr);
        while (run_) {
            if (steadyUs(nullptr) >= next) {
                next = steadyUs(nullptr) + 100000;
                Message q;
                { std::lock_guard<std::mutex> g(m_); q = s_.ask(steadyUs(nullptr)); }
                send(q);
            }
            const U now = steadyUs(nullptr);
            port_.wait(next > now ? int((next - now + 999) / 1000) : 0);
            port_.drain([&](char* x, int n, const sockaddr_in& from) {
                if (!Port::same(from, to_.to)) { strangers_.fetch_add(1, std::memory_order_relaxed); return; }
                const U at = steadyUs(nullptr);
                Message a;
                bool answer;
                {
                    std::lock_guard<std::mutex> g(m_);
                    answer = s_.take(x, n, at, a);
                    left_.store((s_.about.flags & 2) != 0, std::memory_order_relaxed);
                }
                if (answer) send(a);
            });
        }
    }
    Port port_;
    Port::Endpoint to_{};
    std::uint16_t block_{};
    std::thread thread_;
    std::atomic<bool> run_{false}, left_{false};
    std::atomic<int> flags_{0};
    std::atomic<std::int32_t> ppm_{INT32_MIN};
    std::atomic<U> strangers_{};
    mutable std::mutex m_;
    Peer s_;
};

}  // namespace jamroom::audio::p2::probe
