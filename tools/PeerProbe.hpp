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
#include <deque>
#include <functional>
#include <mutex>
#include <random>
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
        last_[seen_++ % last_.size()] = {t4, t4, offset, rtt};
        // Its clock jumped (the computer was restarted): start again. A long
        // delay one way moves the offset, too, by up to half its round trip.
        if (!w_.empty() && std::fabs(offset - w_.back().offset) > 1e6 + (rtt + w_.back().rtt) / 2) {
            w_.clear();
            last_[0] = last_[(seen_ - 1) % last_.size()];
            seen_ = 1;
        }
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
        if (w_.size() < fewest) return f;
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

    // peer - ours at `now` (our clock) and by how much it can be wrong: half the
    // round trip of the answer it is from (an asymmetric path), and what the
    // clocks may have moved since. The answer of the last ones for which that
    // is least. False: nothing known.
    bool offset(double now, double& us, double& wrong) const {
        const auto f = fit();
        const double ppm = f.valid ? f.ppm : 0, unsure = f.valid ? 5e-6 : 100e-6;
        bool any = false;
        for (std::size_t i = 0; i < std::min(seen_, last_.size()); ++i) {
            const auto& w = last_[i];
            const double e = w.rtt / 2 + unsure * std::fabs(now - w.at);
            if (any && e >= wrong) continue;
            any = true;
            wrong = e;
            us = w.offset + ppm * 1e-6 * (now - w.at);
        }
        return any;
    }

private:
    static constexpr std::size_t most = 720;   // one hour
    static constexpr std::size_t fewest = 24;  // two minutes: with a few ms of jitter within ~2 ppm. After one it can be 8 ppm off
    struct Window { double from, at, offset, rtt; };
    static double median(std::vector<double>& v) {
        if (v.empty()) return 0;
        const auto m = v.begin() + std::ptrdiff_t(v.size() / 2);
        std::nth_element(v.begin(), m, v.end());
        return *m;
    }
    std::vector<Window> w_;
    std::array<Window, 128> last_{};  // about 13 s of answers
    std::size_t seen_{};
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
    static constexpr std::uint8_t outputOpen = 1, leaving = 2, sending = 4;  // leaving: it ends its session on purpose
    std::uint8_t flags{};              // sending: its input is sent, not zeros
};
struct Message {
    static constexpr int size = 36;
    std::uint8_t kind{};  // 1 question, 2 answer
    std::uint32_t seq{};
    About about{};
    U t2{}, t3{};
    std::uint32_t from{};  // a random number of the sender's process: finds out that peer= is our own address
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
        put(p + 32, from, 4);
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
        from = std::uint32_t(get(p + 32, 4));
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
    static constexpr U lateUs = 3000000;       // an answer that takes longer counts as lost
    static constexpr U awayUs = 3000000;       // no answer at all for so long: not loss, the peer or the line is away
    explicit Peer(std::uint32_t me = 1) : me_(me) {}
    // The next question at `now`.
    Message ask(U now) {
        expire(now, lateUs);
        Message m;
        m.kind = 1;
        m.seq = ++seq_;
        m.from = me_;
        sent_[m.seq % sent_.size()] = {m.seq, now, true};
        return m;
    }
    // A datagram from the peer's address. True: `reply` is to be sent, with t3 set to the time then.
    bool take(const char* p, int n, U now, Message& reply) {
        Message m;
        if (!m.read(p, n)) { ++bad; return false; }
        if (m.from == me_) { self = true; return false; }
        if (m.kind == 1) {
            about = m.about;
            reply = {};
            reply.kind = 2;
            reply.seq = m.seq;
            reply.from = me_;
            reply.t2 = now;
            return true;
        }
        auto& s = sent_[m.seq % sent_.size()];
        // Its values are not trusted: an answer to an open question only, and a possible one.
        const U held = m.t3 - m.t2;
        if (!s.open || s.seq != m.seq || m.t3 < m.t2 || m.t3 > (U(1) << 52) || now < s.at || held > now - s.at) { ++bad; return false; }
        about = m.about;
        s.open = false;
        if (!contact) {  // what was asked before the peer was there is no loss
            for (auto& x : sent_) x.open = false;
            contact = true;
        }
        const bool away = answers && now - lastUs > awayUs;
        if (away)  // what was asked meanwhile, too
            for (auto& x : sent_)
                if (x.open && x.seq < m.seq) { x.open = false; ++run_; }
        closeRun(away);
        ++answers;
        lastUs = now;
        const double rtt = double(now - s.at - held);
        all.add(rtt);
        recent.add(rtt);
        clock.add(double(s.at), double(m.t2), double(m.t3), double(now));
        return false;
    }
    // At the end: what is still open.
    void finish(U now) {
        expire(now, 1000000);
        closeRun(now - lastUs > awayUs || (about.flags & About::leaving));
    }
    ClockDiff clock;
    Rtts all, recent;
    About about{};   // the peer's
    bool contact{}, self{};  // it has answered; it is us
    // lost: from the first answer on. unansweredAway: while nothing at all came back (awayUs).
    U answers{}, lost{}, unansweredAway{}, bad{}, lastUs{};

private:
    void expire(U now, U after) {
        for (auto& s : sent_)
            if (s.open && now - std::min(now, s.at) > after) {
                s.open = false;
                run_ += contact;
            }
    }
    void closeRun(bool away) {
        (away ? unansweredAway : lost) += run_;
        run_ = 0;
    }
    struct Sent { std::uint32_t seq; U at; bool open; };
    std::array<Sent, 64> sent_{};
    std::uint32_t seq_{}, me_;
    U run_{};
};

// The same on a socket and a thread of its own.
class Link {
public:
    ~Link() { stop(); }
    explicit Link(MonotonicClock clock = {nullptr, steadyUs}) : clock_(clock) {}
    // Before start(): the port, bound as the engine's.
    bool open(bool anyInterface, std::uint16_t port) { return port_.open(anyInterface, port); }
    const sockaddr_in& address() const noexcept { return port_.address(); }
    // After open(): its questions as the engine's sound (BL-052), else they time another queue.
    void prioritize(NetPriority& p, const sockaddr_in& peer) const { p.add(port_.socket(), peer); }
    // Before start(): datagrams of another kind from the peer, on the link's
    // thread. Returns whether it was one.
    void other(std::function<bool(const char*, int)> f) { other_ = std::move(f); }
    // Any thread: sent after the next questions, one each, so that they do not queue up before one.
    void post(std::vector<char> datagram) {
        std::lock_guard<std::mutex> g(m_);
        if (posted_.size() < 16) posted_.push_back(std::move(datagram));
    }
    void start(const sockaddr_in& peer, std::uint16_t block) {
        to_ = {&port_, peer};
        block_ = block;
        s_ = Peer(std::random_device{}() | 1u);
        run_ = true;
        thread_ = std::thread([this] { loop(); });
    }
    void stop() {
        run_ = false;
        if (thread_.joinable()) thread_.join();
        s_.finish(time());
    }
    // Owner, before the engine is stopped: the peer learns that this end is meant.
    void goodbye() {
        leaving_.store(true, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(350));  // three questions
    }
    // Any thread, cheap: as of the newest message.
    bool peerLeft() const noexcept { return left_.load(std::memory_order_relaxed); }
    bool self() const noexcept { return self_.load(std::memory_order_relaxed); }
    U lastAnswerUs() const noexcept { return last_.load(std::memory_order_relaxed); }  // 0: none yet
    std::uint8_t peerFlags() const noexcept { return std::uint8_t(peerFlags_.load(std::memory_order_relaxed)); }
    // Any thread: what the peer is told about this side.
    void tell(std::int64_t milliPpm, bool outputOpen, bool sending) noexcept {
        ppm_.store(milliPpm > INT32_MIN && milliPpm <= INT32_MAX ? std::int32_t(milliPpm) : INT32_MIN, std::memory_order_relaxed);
        flags_.store((outputOpen ? About::outputOpen : 0) | (sending ? About::sending : 0), std::memory_order_relaxed);
    }
    Peer state() const { std::lock_guard<std::mutex> g(m_); return s_; }
    void clearRecent() { std::lock_guard<std::mutex> g(m_); s_.recent.clear(); }
    U strangers() const noexcept { return strangers_.load(std::memory_order_relaxed); }

private:
    void send(Message m) {
        m.about = {ppm_.load(std::memory_order_relaxed), block_, std::uint8_t(flags_.load(std::memory_order_relaxed) | (leaving_.load(std::memory_order_relaxed) ? About::leaving : 0))};
        if (m.kind == 2) m.t3 = time();
        char b[Message::size];
        m.write(b);
        (void)Port::reply(&to_, b, Message::size);
    }
    void loop() {
        U next = time();
        while (run_) {
            if (time() >= next) {
                next = time() + 100000;
                Message q;
                std::vector<char> more;
                {
                    std::lock_guard<std::mutex> g(m_);
                    q = s_.ask(time());
                    if (!posted_.empty()) { more = std::move(posted_.front()); posted_.pop_front(); }
                }
                send(q);
                if (!more.empty()) (void)Port::reply(&to_, more.data(), int32_t(more.size()));
            }
            const U now = time();
            port_.wait(next > now ? int((next - now + 999) / 1000) : 0);
            port_.drain([&](char* x, int n, const sockaddr_in& from) {
                if (!Port::same(from, to_.to)) { strangers_.fetch_add(1, std::memory_order_relaxed); return; }
                const U at = time();
                if (other_ && other_(x, n)) return;
                Message a;
                bool answer;
                {
                    std::lock_guard<std::mutex> g(m_);
                    answer = s_.take(x, n, at, a);
                    left_.store((s_.about.flags & About::leaving) != 0, std::memory_order_relaxed);
                    peerFlags_.store(s_.about.flags, std::memory_order_relaxed);
                    self_.store(s_.self, std::memory_order_relaxed);
                    last_.store(s_.lastUs, std::memory_order_relaxed);
                }
                if (answer) send(a);
            });
        }
    }
    U time() const { return clock_.now(clock_.data); }
    MonotonicClock clock_;  // the engine's
    Port port_;
    Port::Endpoint to_{};
    std::uint16_t block_{};
    std::thread thread_;
    std::atomic<bool> run_{false}, left_{false}, leaving_{false}, self_{false};
    std::atomic<int> flags_{0}, peerFlags_{0};
    std::atomic<U> last_{0};
    std::atomic<std::int32_t> ppm_{INT32_MIN};
    std::atomic<U> strangers_{};
    std::function<bool(const char*, int)> other_;
    mutable std::mutex m_;
    std::deque<std::vector<char>> posted_;
    Peer s_;
};

}  // namespace jamroom::audio::p2::probe
