// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// BL-032: included by the patched AOO sink only (cmake/AooPatch.cmake), under the
// lock of the source it belongs to or on the one thread that feeds and runs the sink.
// How often a source may begin a new stream: each one makes the sink's memory anew, on the
// thread that all participants share. One that is refused is not lost: the data of
// the new stream makes the sink ask for its format until it is taken.
class JamroomFormats {
public:
    // `now`: the sink's own time in seconds. It can begin at 0 again.
    bool may(double now) noexcept {
        if (now > last_) credit_ += (now - last_) * perSecond;
        if (credit_ > burst) credit_ = burst;
        last_ = now;
        if (credit_ < 1) return false;
        --credit_;
        return true;
    }
    // Data came and its format never did: ask again, but not at every block.
    // (For a stream with another number than the one before AOO asks at every tick.)
    bool ask(double now) noexcept {
        if (now >= asked_ && now < asked_ + again) return false;
        asked_ = now;
        return true;
    }

private:
    static constexpr double burst = 8, perSecond = 10, again = 0.02;
    double credit_ = burst, last_ = 0, asked_ = -1;
};
