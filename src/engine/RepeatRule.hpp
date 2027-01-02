// SPDX-License-Identifier: GPL-3.0-or-later
// BL-051 (docs/REPEAT_BL050.md section 8): when to send one participant a second copy
// of every block (P2Config::repeatAuto). It judges by what that participant
// reports anyway, in its answers to AOO's pings: the blocks it could not play.
//
//   watch  no copies. Losses in several places within 10 s: a trial.
//   trial  copies for a few seconds. They stay if the losses fall by half and the
//          answers keep coming in time. Else the line has no room for them (a
//          queue grows, or more is lost): off at once, and the next trial waits
//          1 min, then 5, then 25, then 30.
//   keep   copies. After a while without them once, to see whether they are
//          still needed: 1 min, twice as long each time they were, at most 10.
//          Answers that come but stay late are a queue that grew slowly: as a failed trial.
//
// One thread (the TX worker). No allocation, no lock, no clock of its own.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace jamroom::audio::p2 {

class RepeatRule {
    using U = std::uint64_t;
    static constexpr U sec = 1000000;

public:
    enum class Phase { watch, trial, keep };
    static constexpr int pingMs = 200, trialPingMs = 50;  // how often to ask for a report
    static constexpr unsigned growing = 3;     // trial: so many answers in a row, each later than the last, is a queue that grows
    static constexpr U halfUs = sec / 2;       // trial: at first every other block only, so that a queue grows slowly
    static constexpr U silentUs = 3 * sec / 4; // trial: no answer in time for so long is a line that is full
    static constexpr U goneUs = 3 * sec / 2;   // keep: the same
    static constexpr unsigned queued = 5;      // keep: with so many late answers in that time a queue; with fewer the line
                                               // was away: it begins anew, nothing is held against the copies
    static constexpr U settleUs = sec;         // what is reported so soon after the start was lost before it
    static constexpr U trialUs = 3 * sec;      // after that
    static constexpr U pauseUs = 60 * sec, pauseMaxUs = 1800 * sec;
    static constexpr U holdUs = 60 * sec, holdMaxUs = 600 * sec;
    static constexpr U othersUs = 15 * sec;    // after a failed trial nobody else tries for so long
    static constexpr std::int64_t slackUs = 20000;  // an answer later than what was usual in the 10 s before by more than this is late

    bool on() const noexcept { return phase_ != Phase::watch; }
    // Whether block `s` is one to be sent again.
    bool takes(U s, U now) const noexcept { return on() && (phase_ == Phase::keep || now >= since_ + halfUs || s % 2 == 0); }
    Phase phase() const noexcept { return phase_; }

    // A participant that was not there before.
    void reset() noexcept { *this = {}; }

    // An answer: `lost` blocks since the one before it, `age` (us) since the
    // ping was sent, any constant offset included. Both come from another computer.
    void report(U now, std::int32_t lost, std::int64_t age) noexcept {
        auto& b = at(now);
        age = std::clamp(age, -farUs, farUs);
        const U n = U(std::clamp(lost, std::int32_t{0}, std::int32_t{10000}));
        if (phase_ == Phase::watch || now >= since_ + settleUs) b.lost += n;
        if (phase_ == Phase::watch) {
            b.age = b.heard ? std::max(b.age, age) : age;
            b.heard = true;
        } else if (age <= usual_ + slackUs) {
            inTime_ = now;
            grown_ = late_ = 0;
        } else {
            ++late_;
            // Answers that were only held up come at once, each less late than the
            // one before. A queue that grows makes each later than the one before.
            grown_ = !grown_ || age > last_ ? grown_ + 1 : 1;
        }
        last_ = age;
    }

    // Nothing was allowed out for a while (Stop, no approval): what is reported meanwhile says nothing.
    void idle() noexcept {
        phase_ = Phase::watch;
        clear();
    }

    // Another participant's trial failed: the losses it caused are not this one's.
    void disturbed(U now) noexcept {
        wait_ = std::max(wait_, now + othersUs);
        inTime_ = std::max(inTime_, now);
        grown_ = late_ = 0;
        clear();
    }

    // Once per block. `mayTry`: no other participant is in a trial.
    // heldUs: this thread not here for longer than that is held up (more than the
    // time between two callbacks). Returns whether the copies have just been given up.
    bool step(U now, bool mayTry, U heldUs = sec / 10) noexcept {
        // This worker was held up: answers that wait are not the line's silence.
        if (stepped_ && now > stepped_ + heldUs) inTime_ += now - stepped_;
        stepped_ = now;
        switch (phase_) {
        case Phase::watch: {
            if (!mayTry || now < wait_) return false;
            const Sum s = sum(now);
            if (s.bad < 3) return false;
            hold_ = offAt_ && now - offAt_ < holdUs ? std::min(hold_ * 2, holdMaxUs) : holdUs;
            before_ = s.rate;
            usual_ = s.age;
            begin(now, Phase::trial);
            return false;
        }
        case Phase::trial:
            if (grown_ >= growing || now > inTime_ + silentUs) return fail(now);
            if (now < since_ + settleUs + trialUs) return false;
            if (const Sum s = sum(now); s.bad > 1 && double(s.lost) * double(sec) / double(trialUs) > before_ / 2) return fail(now);
            phase_ = Phase::keep;
            return false;
        case Phase::keep: {
            if (now > inTime_ + goneUs) {
                if (late_ >= queued) return fail(now);
                idle();
                return false;
            }
            if (now >= since_ + holdUs) pause_ = pauseUs;  // they have been of use: a later failure is a new one
            if (now >= since_ + hold_) {
                offAt_ = now;
                idle();
                return false;
            }
            // Much is lost again: the line has changed. Without them, and from there anew.
            if (const Sum s = sum(now); s.bad >= 3 && double(s.lost) * double(sec) / double(spanUs) > before_ / 2 && now >= since_ + settleUs + spanUs) idle();
            return false;
        }
        }
        return false;
    }

private:
    static constexpr std::int64_t farUs = std::int64_t(1) << 50;
    static constexpr U quarter = sec / 4;
    static constexpr std::size_t quarters = 40;
    static constexpr U spanUs = quarter * quarters;
    struct Bucket { U when{}, lost{}; std::int64_t age{}; bool heard{}; };
    // lost: without the worst quarter second, so that one hold-up, which copies cannot
    // help, does not decide. rate: a second, since the first loss.
    struct Sum { unsigned bad{}; U lost{}; double rate{}; std::int64_t age{}; };

    Bucket& at(U now) noexcept {
        auto& b = b_[now / quarter % quarters];
        if (b.when != now / quarter) b = {now / quarter, 0, 0, false};
        return b;
    }
    Sum sum(U now) const noexcept {
        const U q = now / quarter;
        Sum s;
        U first = q, worst = 0;
        std::array<std::int64_t, quarters> ages;
        std::size_t n = 0;
        for (const auto& b : b_) {
            if (b.when + quarters <= q || (!b.lost && !b.heard)) continue;
            if (b.lost) { ++s.bad; s.lost += b.lost; worst = std::max(worst, b.lost); first = std::min(first, b.when); }
            if (b.heard) ages[n++] = b.age;
        }
        // The middle one: a line held up for a moment, which is when much is lost, must
        // not make a queue of that length look usual.
        if (n) {
            std::nth_element(ages.begin(), ages.begin() + std::ptrdiff_t(n / 2), ages.begin() + std::ptrdiff_t(n));
            s.age = ages[n / 2];
        }
        s.lost -= worst;
        // Without the worst one's time as well: of three quarters of even loss it is a third.
        s.rate = double(s.lost) * double(sec) / double(std::max(now - first * quarter, 2 * quarter) - quarter);
        return s;
    }
    void clear() noexcept { b_ = {}; }
    void begin(U now, Phase p) noexcept {
        phase_ = p;
        since_ = inTime_ = now;
        grown_ = late_ = 0;
        clear();
    }
    bool fail(U now) noexcept {
        idle();
        wait_ = now + pause_;
        pause_ = std::min(pause_ * 5, pauseMaxUs);
        return true;
    }

    Phase phase_{Phase::watch};
    U since_{}, inTime_{}, stepped_{}, wait_{}, offAt_{};
    U pause_{pauseUs}, hold_{holdUs};
    double before_{};
    std::int64_t usual_{}, last_{};
    unsigned grown_{}, late_{};  // answers late in a row: each later than the last; all
    std::array<Bucket, quarters> b_{};
};

}  // namespace jamroom::audio::p2
