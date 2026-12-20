// SPDX-License-Identifier: GPL-3.0-or-later
#include "jamroom/v1_compat.hpp"

#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

using namespace jamroom::v1;

void check(bool ok) { if (!ok) std::abort(); }

struct Harness : Port {
    std::int64_t clock = 0;
    std::int64_t queued = -1;
    std::int64_t finished = 10;
    std::uint64_t revision = 1;
    bool busy = false;
    bool link = true;
    bool fail_send = false;
    int stops = 0;
    std::vector<Reply> replies;
    std::int64_t now() override { return clock; }
    bool connected() override { return link; }
    bool idle() override { return !busy; }
    std::uint64_t safety() override { return revision; }
    void stop() override { ++stops; revision = (revision | 1u) + 2; }
    bool publish(const Request& request, std::int64_t timestamp) override {
        check(request.op == Op::hello ? replies.empty() : replies.back().phase == Phase::accepted);
        queued = timestamp;
        return true;
    }
    bool take(Applied& applied) override {
        if (clock < finished) return false;
        applied = {4, revision, true, queued, clock, nullptr, clock - queued};
        return true;
    }
    void wait() override { clock += 100; }
    bool send(const Reply& value) override {
        replies.push_back(value);
        clock += 500;
        return !fail_send;
    }
};

int main() {
    const Request volume{Op::volume, 20, "0021", 0.5, 0, 9};
    Harness gain;
    check(dispatch(gain, volume) == Outcome::replied);
    check(gain.replies.size() == 2 && gain.replies.back().phase == Phase::applied);
    check(gain.queued == 500 && gain.replies.back().queued_us == 500);
    check(gain.replies.back().peer == "21" && std::get<double>(gain.replies.back().value) == 0.5);

    check(gain.replies.back().received_us == 9 && gain.replies.back().applied.apply_us == 0);

    Harness hello;
    dispatch(hello, {Op::hello, 21, {}, {}, 0});
    check(hello.replies.size() == 1 && hello.replies[0].phase == Phase::applied && hello.queued == 0);

    Harness busy;
    busy.busy = true;
    dispatch(busy, {Op::stop, 22, {}, {}, 0});
    check(busy.stops == 1 && busy.revision == 3 && busy.queued == -1);
    check(std::strcmp(busy.replies[0].error, "busy") == 0);

    Harness delayed;
    delayed.finished = 400400; // Already later than 400ms from request; still before deadline from publish.
    dispatch(delayed, volume);
    check(delayed.replies.back().phase == Phase::applied && delayed.stops == 0);

    Harness ordinary_timeout;
    ordinary_timeout.finished = 400500;
    check(dispatch(ordinary_timeout, volume) == Outcome::replied);
    check(ordinary_timeout.replies.back().phase == Phase::unknown && ordinary_timeout.stops == 0);

    Harness uncertain;
    uncertain.finished = 900000;
    dispatch(uncertain, {Op::recover, 23, {}, {}, 1});
    check(uncertain.replies.size() == 2 && uncertain.replies.back().phase == Phase::unknown);
    check(std::strcmp(uncertain.replies.back().error, "apply_unknown") == 0 && uncertain.stops == 1);

    Harness expired_hello;
    expired_hello.finished = 900000;
    check(dispatch(expired_hello, {Op::hello, 24, {}, {}, 0}) == Outcome::close);
    check(expired_hello.replies.size() == 1 && expired_hello.stops == 1);

    Harness rejected_send;
    rejected_send.fail_send = true;
    check(dispatch(rejected_send, volume) == Outcome::close && rejected_send.queued == -1);

    Harness disconnected;
    disconnected.link = false;
    check(dispatch(disconnected, volume) == Outcome::close && disconnected.replies.size() == 1);

    Harness wrong_generation;
    wrong_generation.revision = 2;
    dispatch(wrong_generation, {Op::recover, 25, {}, {}, 2});
    check(wrong_generation.replies[0].phase == Phase::rejected && wrong_generation.queued == -1);

    Harness mute;
    dispatch(mute, {Op::mute, 26, "21", true, 0});
    check(std::get<bool>(mute.replies.back().value));
    Harness pan;
    dispatch(pan, {Op::pan, 27, "21", -1.0, 0});
    check(std::get<double>(pan.replies.back().value) == -1.0);
    for (const auto& invalid : {Request{Op::pan, 28, "21", std::numeric_limits<double>::infinity(), 0},
                                Request{Op::mute, 29, "21", 1.0, 0},
                                Request{Op::volume, 30, "0", 0.5, 0},
                                Request{Op::volume, 31, "21", 1.01, 0}}) {
        Harness test;
        dispatch(test, invalid);
        check(test.replies[0].phase == Phase::rejected && test.queued == -1);
    }
}
