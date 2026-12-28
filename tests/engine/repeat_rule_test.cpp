// SPDX-License-Identifier: GPL-3.0-or-later
// BL-051: the rule alone (src/engine/RepeatRule.hpp), over hours of made-up answers.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <utility>
#include <vector>
#include "RepeatRule.hpp"

using jamroom::audio::p2::RepeatRule;
using U = std::uint64_t;
using Phase = RepeatRule::Phase;

static int failures = 0;
static void expect(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    failures += !ok;
}

// One answer: whether it comes, blocks lost, its age (us).
struct Answer { bool comes{true}; int lost{}; std::int64_t age{20000}; };
struct Line {
    std::function<Answer(double t, bool copies)> says;
    RepeatRule rule{};
    std::vector<double> starts, fails;
    double onS{};
    U now{5000000}, asked{};
    static constexpr U block = 2667;
    double t() const { return double(now) / 1e6; }
    void run(double until) {
        while (t() < until) {
            now += block;
            const U every = U(rule.phase() == Phase::trial ? RepeatRule::trialPingMs : RepeatRule::pingMs) * 1000;
            if (now >= asked + every) {
                asked = now;
                if (const auto a = says(t(), rule.on()); a.comes) rule.report(now, a.lost, a.age);
            }
            const auto was = rule.phase();
            if (rule.step(now, true)) fails.push_back(t());
            if (was == Phase::watch && rule.phase() == Phase::trial) starts.push_back(t());
            onS += rule.on() ? double(block) / 1e6 : 0;
        }
    }
};
static std::string times(const std::vector<double>& v) {
    std::string s;
    for (const double x : v) { char b[24]; std::snprintf(b, sizeof b, " %.0f", x); s += b; }
    return s;
}
// `n` blocks lost every `every` * 0.2 s, however often it is asked.
static std::function<int(double)> sometimes(int every, int n) {
    return [every, n, last = -1L](double t) mutable {
        const long i = long(t / (0.2 * every));
        const int lost = last < 0 ? 0 : int(i - last) * n;
        last = i;
        return lost;
    };
}

int main(int argc, char** argv) {
    const std::string which = argc > 1 ? argv[1] : "";
    if (which == "helps") {
        // Lost without copies, nothing with them, for an hour.
        Line l;
        l.says = [lose = sometimes(5, 1)](double t, bool copies) mutable { const int n = lose(t); return Answer{true, copies ? 0 : n}; };
        l.run(3600);
        std::printf("INFO helps: begun at%s, on %.0f s\n", times(l.starts).c_str(), l.onS);
        expect(l.fails.empty() && l.onS > 3500, "helps: on nearly all the time");
        expect(l.starts.size() >= 7 && l.starts.size() <= 12, "helps: tried without after 1, 2, 4, 8 and then every 10 minutes");
        // From then on nothing is lost any more: off after the next look, and it stays off.
        Line m;
        m.says = [lose = sometimes(5, 1)](double t, bool copies) mutable { const int n = lose(t); return Answer{true, copies || t > 30 ? 0 : n}; };
        m.run(3600);
        expect(m.starts.size() == 1 && m.onS > 55 && m.onS < 65, "helps: a line that becomes good costs one more minute");
    } else if (which == "useless") {
        // The same losses with and without: 1, 5, 25 and then 30 minutes apart.
        Line l;
        l.says = [lose = sometimes(2, 1)](double t, bool) mutable { return Answer{true, lose(t)}; };
        l.run(4 * 3600);
        std::printf("INFO useless: begun at%s, given up at%s, on %.1f s of 4 h\n", times(l.starts).c_str(), times(l.fails).c_str(), l.onS);
        expect(l.starts.size() == l.fails.size() && l.starts.size() >= 8 && l.starts.size() <= 11, "useless: ever more rarely");
        bool apart = l.fails.size() > 3;
        const double gap[]{60, 300, 1500};
        for (std::size_t i = 0; apart && i + 1 < l.fails.size(); ++i) {
            const double d = l.starts[i + 1] - l.fails[i], want = i < 3 ? gap[i] : 1800;
            apart = d >= want - 0.1 && d < want + 12;
        }
        expect(apart, "useless: 1, 5, 25, 30 minutes");
        expect(l.onS < 60, "useless: and briefly");
    } else if (which == "full") {
        // A queue that grows while copies are sent; answers that stay away; a queue that drops.
        double since = -1;
        Line l;
        l.says = [&, lose = sometimes(5, 1)](double t, bool copies) mutable {
            if (!copies) since = -1; else if (since < 0) since = t;
            return Answer{true, lose(t), 20000 + (copies ? std::int64_t((t - since) * 3e5) : 0)};
        };
        l.run(40);
        expect(l.fails.size() == 1 && l.onS < 0.5, "full: a queue that grows ends the trial within half a second");
        Line m;
        m.says = [lose = sometimes(5, 1)](double t, bool copies) mutable { return Answer{!copies, lose(t)}; };
        m.run(40);
        expect(m.fails.size() == 1 && m.onS < 0.8, "full: so does silence");
        // A queue too slow for the trial to see, on a line that is held up now and then (its
        // losses come with that): found out later, and as a failure, not every few seconds anew.
        for (const double perS : {0.003, 0.02, 0.1})
            for (const bool spikes : {false, true}) {
                Line q;
                double queue = 0, worst = 0, last = 0;
                q.says = [&, lose = sometimes(2, 1)](double t, bool copies) mutable {
                    queue = std::max(0.0, queue + (t - std::exchange(last, t)) * (copies ? perS : -perS));
                    worst = std::max(worst, queue);
                    const int n = lose(t);
                    return Answer{true, copies ? 0 : n, 20000 + std::int64_t(queue * 1e6) + (spikes && std::fmod(t, 2.0) < 0.2 ? 300000 : 0)};
                };
                q.run(1800);
                char b[160];
                std::snprintf(b, sizeof b, "full: a queue growing %.0f ms a second%s: ", perS * 1000, spikes ? ", held up every 2 s" : "");
                std::printf("INFO %sbegun %zu, given up %zu, on %.0f s, worst %.0f ms\n", b, q.starts.size(), q.fails.size(), q.onS, worst * 1000);
                expect(q.starts.size() <= 6 && q.fails.size() + 1 >= q.starts.size() && worst < 0.25, std::string(b) + "given up, ever more rarely");
            }
    } else if (which == "rough") {
        // A rough line that copies do help: spikes of delay, answers lost, short stops after which
        // all that waited comes at once.
        for (int seed = 1; seed <= 40; ++seed) {
            U z = U(seed);
            const auto draw = [&z] { z = z * 6364136223846793005ull + 1442695040888963407ull; return double(z >> 40) / double(1 << 24); };
            Line l;
            l.says = [&, last = 0.0](double t, bool copies) mutable {
                const double part = (t - std::exchange(last, t)) / 0.2;  // of the loss in 0.2 s
                Answer a{draw() > 0.1, draw() < (copies ? 0.02 : 0.3) * part ? 1 : 0, 20000 + std::int64_t(draw() * 15000)};
                if (draw() < 0.05) a.age += 60000;
                if (std::fmod(t, 3.7) < 0.2) a.comes = false;                                              // a stop
                else if (const double after = std::fmod(t, 3.7) - 0.2; after < 0.15) a.age += std::int64_t(150000 - after * 1e6);  // and what waited
                return a;
            };
            l.run(300);
            if (!l.fails.empty() || l.onS < 270) expect(false, "rough: seed " + std::to_string(seed) + ", failed at" + times(l.fails) + ", on " + std::to_string(int(l.onS)) + " s of 295");
        }
        expect(true, "rough: 40 lines looked at");
    } else if (which == "changes") {
        // Off again when the line goes away, back once it returns; more loss than before while on.
        Line l;
        l.says = [lose = sometimes(3, 2)](double t, bool copies) mutable { const int n = lose(t); return Answer{t < 20 || t > 25, copies ? 0 : n}; };
        l.run(40);
        expect(l.starts.size() == 2 && l.fails.empty() && l.starts[1] < 30, "changes: after an outage it begins anew, with no minute to wait");
        Line m;
        m.says = [lose = sometimes(3, 1)](double t, bool copies) mutable { const int n = lose(t) * (t < 30 ? 1 : 10); return Answer{true, copies ? (t < 30 ? 0 : n / 5) : n}; };
        m.run(59);
        std::printf("INFO changes: begun at%s, on %.1f s\n", times(m.starts).c_str(), m.onS);
        expect(m.fails.empty() && m.onS > 45, "changes: ten times the loss, a fifth of it left: copies go on");
        // Stop: forgotten without a penalty. The worker held up for a second in a trial: not the line's silence.
        Line s;
        s.says = [lose = sometimes(3, 2)](double t, bool copies) mutable { const int n = lose(t); return Answer{true, copies ? 0 : n}; };
        while (s.rule.phase() != Phase::trial) s.run(s.t() + 0.01);
        s.rule.idle();
        expect(!s.rule.on(), "changes: idle ends it");
        while (s.rule.phase() != Phase::trial) s.run(s.t() + 0.01);
        s.now += 1000000;
        s.run(s.t() + 5);
        expect(s.fails.empty() && s.rule.phase() == Phase::keep, "changes: a worker held up is not a full line");
    } else if (which == "hostile") {
        // Whatever the answers say: nothing but copies to that participant.
        U z = 7;
        RepeatRule r;
        U now = 1000000;
        int trials = 0;
        for (int i = 0; i < 2000000; ++i) {
            z = z * 6364136223846793005ull + 1442695040888963407ull;
            now += (z >> 60) * 1000;
            const std::int64_t age = (z >> 58) & 1 ? std::int64_t(z) : (z >> 57) & 1 ? INT64_MIN : INT64_MAX;
            r.report(now, std::int32_t(z >> 13), age);
            const auto was = r.phase();
            (void)r.step(now, (z >> 50) & 1);
            trials += was == Phase::watch && r.phase() == Phase::trial;
        }
        std::printf("INFO hostile: %d trials in %.0f s\n", trials, double(now) / 1e6);
        expect(trials > 0 && double(trials) < double(now) / 1e6 / 3, "hostile: any numbers are taken, and trials stay seconds apart");
        r.idle();
        expect(!r.on(), "hostile: idle ends it");
    } else {
        std::printf("unknown scenario %s\n", which.c_str());
        return 2;
    }
    std::printf("SUMMARY failures=%d\n", failures);
    return failures != 0;
}
