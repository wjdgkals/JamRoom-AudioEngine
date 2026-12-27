// SPDX-License-Identifier: GPL-3.0-or-later
// BL-017: the body for a real DAW (tools/BodySession.hpp) and the one log it
// leaves behind.
//
//   body_session_test steps          how time and counts go to the steps (no clock)
//   body_session_test refused DIR   a DAW whose block is too long for any lead
//   body_session_test session DIR    a scripted DAW (BridgeClient on a thread of
//                                    its own) against the body, in real time,
//                                    loopback only, nothing played
//
// `session` asks what must be in the log whatever the computer was busy with;
// it does not ask that nothing was late.
#include "BodySession.hpp"
#ifdef _WIN32
#include "WinTimer.hpp"
#include <process.h>
#else
#include <unistd.h>
#endif

#include <fstream>
#include <iterator>
#include <sstream>

using namespace jamroom::audio;
using namespace jamroom::audio::p2;
namespace br = jamroom::bridge;

static int failures = 0;
static void expect(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    failures += !ok;
}

static void steps() {
    using C = body::Counters;
    C was, now;
    was.v[C::underruns] = 7; now.v[C::underruns] = 9;
    was.v[C::calls] = 100; now.v[C::calls] = 3;  // began again
    const auto d = now.since(was);
    expect(d.v[C::underruns] == 2 && d.v[C::calls] == 3 && d.v[C::records] == 0, "a count that began again is counted from 0");
    body::Step s;
    for (int i = 0; i < 100; ++i) s.time(0.5, true, i >= 20, i != 60);  // output open after 10 s, something missing at 30 s
    expect(s.seconds == 50 && s.connectedS == 50 && s.openS == 40, "time of a step");
    expect(s.longestCleanS == 20, "the longest time with nothing missing: 10 to 30 s, not 30.5 to 50 s");
    s.time(5, false, false, true);
    expect(s.cleanS == 0 && s.connectedS == 50 && s.seconds == 55, "a closed output is no clean time");
}

struct Line {
    std::string text;
    // The value after " key=", or -1.
    double num(const std::string& key) const {
        const auto at = (" " + text).find(" " + key + "=");
        return at == std::string::npos ? -1 : std::atof(text.c_str() + at + key.size() + 1);
    }
};
struct Text {
    std::vector<Line> lines;
    std::vector<Line> with(const std::string& start) const {
        std::vector<Line> v;
        for (const auto& l : lines) if (l.text.rfind(start, 0) == 0) v.push_back(l);
        return v;
    }
};

static void session(const std::string& dir) {
#ifdef _WIN32
    const std::string id = std::to_string(_getpid());
    const wintimer::TimerResolution timerResolution;
#else
    const std::string id = std::to_string(getpid());
#endif
    const std::string file = dir + "/body_session_" + id + ".log";
    std::remove(file.c_str());
    body::Options o;
    o.shared = "jamroom-bridge-body-" + id;
    o.seconds = 60;
    std::atomic<char> key{0};
    std::atomic<bool> gaveUp{false}, pressed{false};  // pressed: Recover, since the plugin was activated
    std::atomic<float> loudest{0}, whileLocked{0};
    body::Host host;
#ifdef _WIN32
    host.sleeper = {nullptr, wintimer::winSleep};
#endif
    host.command = [&] { return key.exchange(0); };
    // The DAW: its audio thread calls the plugin; this thread clicks.
    std::thread daw([&] {
        br::SharedRegion map;
        if (!map.open(o.shared)) { gaveUp = true; key = 'q'; return; }
        br::Region& r = *map.get();
        br::BridgeClient plugin(&r, 0xDA17);
        plugin.setMonitorInput(false);
        const auto play = [&](const std::vector<int>& sizes, int maxBlock, auto act) {
            std::atomic<bool> on{true};
            pressed = false;
            if (!plugin.activate(48000, maxBlock, 2, true)) { gaveUp = true; return; }
            std::thread audio([&] {
                std::vector<float> l(1024), rr(1024);
                U next = br::nowUs(), f = 0;
                for (std::size_t k = 0; on; ++k) {
                    const int n = sizes[k % sizes.size()];
                    while (br::nowUs() < next) br::preciseSleepUs(200);
                    for (int i = 0; i < n; ++i, ++f) l[std::size_t(i)] = rr[std::size_t(i)] = 0.05f * std::sin(0.05f * float(f % 100000));
                    float* io[2]{l.data(), rr.data()};
                    plugin.process(io, 2, io, 2, n);
                    float peak = 0;
                    for (int i = 0; i < n; ++i) peak = std::max(peak, std::fabs(l[std::size_t(i)]));
                    auto& where = pressed ? loudest : whileLocked;
                    if (peak > where) where = peak;
                    next += U(n) * 1000000 / 48000;
                }
            });
            act();
            on = false;
            audio.join();
            plugin.deactivate();
        };
        const auto wait = [](double s) { std::this_thread::sleep_for(std::chrono::milliseconds(int(s * 1000))); };
        const auto until = [&](auto done, double s) { for (int i = 0; i < int(s * 50) && !done(); ++i) wait(0.02); return done(); };
        const auto say = [&](char k) { key = k; if (!until([&] { return key == 0; }, 5)) gaveUp = true; };
        const auto recover = [&] {  // as a user: again if nothing happened
            for (int i = 0; i < 10; ++i) {
                pressed = true;
                plugin.requestRecover();
                if (until([&] { return r.hostOutputOn.load() != 0; }, 1)) return;
            }
            gaveUp = true;
        };
        const auto served = [&] { if (!until([&] { return plugin.status().serving; }, 5)) gaveUp = true; };
        play({256}, 256, [&] {
            served();
            say('1');
            wait(1);
            say('2');
            recover();
            wait(3);
            say('x');
        });
        say('5');  // another buffer, and a DAW that splits it
        play({128, 40, 88}, 128, [&] {
            served();
            wait(0.5);
            recover();
            wait(2);
            say('6');
            plugin.setBypassed(true);
            wait(1);
            plugin.setBypassed(false);
            plugin.requestStop();
            if (!until([&] { return r.hostOutputOn.load() == 0; }, 5)) gaveUp = true;
            wait(0.3);
            say('?');
            say('q');
        });
        if (gaveUp) key = 'q';
    });
    int rc = -1;
    {
        pair::Log log, again;
        expect(log.open(file), "log opened");
        expect(!again.open(file), "a log that exists is not overwritten");
        log.quiet();
        rc = body::run(o, host, log);
    }
    daw.join();
    br::SharedRegion::unlink(o.shared);
    expect(rc == 0 && !gaveUp, "the script went through");

    Text t;
    std::string all;
    {
        std::ifstream in(file);
        for (std::string l; std::getline(in, l);) { t.lines.push_back({l}); all += l + "\n"; }
    }
    if (failures) std::printf("%s\n", all.c_str());
    const auto count = [&](const std::string& s) { return t.with(s).size(); };
    expect(count("BODY config ") == 1 && count("BODY summary ") == 1 && !t.lines.empty() && t.lines.back().text == "body done", "one summary, and the log is whole");
    expect(count("status ") >= 5, "status lines");
    const auto s = t.with("BODY session=");
    expect(s.size() >= 2 && s.size() == count("bridge_open "), "a line for every connection");
    if (s.size() >= 2) {
        const auto &first = s.front(), &last = s.back();
        expect(first.num("daw_max_block") == 256 && first.num("size_min") == 256 && first.num("size_max") == 256 && first.num("other_size") == 0, "the first buffer: one size");
        expect(last.num("daw_max_block") == 128 && last.num("size_min") == 40 && last.num("size_max") == 128 && last.num("other_size") > last.num("daw_calls") / 2, "the second: split");
        expect(first.text.find("ended=disconnected") != std::string::npos && last.text.find("ended=end_of_test") != std::string::npos, "why each ended");
    }
    // Every step once in the summary; the parts add up to the whole.
    const auto by = [&](int step, const std::string& has) {
        for (const auto& l : t.with("BODY step=" + std::to_string(step) + " ")) if (l.text.find(has) != std::string::npos) return l;
        return Line{};
    };
    double calls = 0, underruns = 0, inSessions = 0, underrunsInSessions = 0, seconds = 0;
    for (int i = 0; i < 8; ++i) {
        if (const auto l = by(i, " daw calls="); !l.text.empty()) calls += l.num("calls");
        if (const auto l = by(i, " underruns="); !l.text.empty()) { underruns += l.num("underruns"); seconds += l.num("seconds"); }
    }
    for (const auto& l : s) { inSessions += l.num("daw_calls"); underrunsInSessions += l.num("underruns"); }
    expect(calls > 1000 && calls == inSessions && underruns == underrunsInSessions, "steps and connections count the same calls and underruns");
    expect(std::fabs(seconds - t.with("BODY summary ")[0].num("seconds")) < 0.5, "steps cover the whole time");
    expect(by(3, "").text.empty() && by(4, "").text.empty(), "no line for a step that was not done");
    const auto two = by(2, " underruns="), five = by(5, " events "), six = by(6, " events ");
    expect(two.num("you_marked") == 1 && two.num("output_open_s") > 2 && two.num("output_open_s") < two.num("seconds"), "step 2: open after Recover, one mark");
    expect(by(1, " underruns=").num("output_open_s") == 0 && by(1, " events ").num("recover_pressed") == 0, "step 1: locked, nothing pressed");
    expect(five.num("disconnected") + by(2, " events ").num("disconnected") == 1 && five.num("opened") >= 1 && five.num("recover_applied") >= 1, "step 5: opened again, and Recover again");
    expect(six.num("stop_pressed") == 1 && by(6, " daw ").num("send_off_s") > 0.7, "step 6: bypass and Stop");
    const auto tone = t.with("quality step=2 peer->daw ");
    expect(tone.size() == 1 && tone[0].num("listened_s") > 2 && tone[0].num("original_pct") > 50, "step 2: how the peer sounded in the DAW");
    // The connection ended while the output was open: that is no lock. (A lock of its own would be in `locks`.)
    if (by(2, " locks ").num("no_ready") + by(2, " locks ").num("deadline") == 0) expect(tone[0].num("locked_ms") == 0, "step 2: the end of the connection is not counted as a lock");
    expect(by(2, " daw ").num("peak_at_peer") > 0.03 && by(2, " daw ").num("peak_at_peer") < 0.1, "the DAW's sound came to the peer");
    expect(loudest > 0.05f && loudest <= 0.5f && whileLocked == 0, "heard after Recover only");
    expect(all.find("unknown key") != std::string::npos, "an unknown key is said, not taken for a step");
    expect(all.find(dir) == std::string::npos && all.find(o.shared) == std::string::npos, "no path in the log");
    if (!failures) std::remove(file.c_str());
}

// APR-010: the DAW's block is too long for any lead. Tried once, told in the log
// and to the plugin; the next setting is served.
static void refused(const std::string& dir) {
#ifdef _WIN32
    const std::string id = std::to_string(_getpid());
#else
    const std::string id = std::to_string(::getpid());
#endif
    const std::string file = dir + "/body_refused_" + id + ".log";
    std::remove(file.c_str());
    body::Options o;
    o.shared = "jamroom-bridge-refused-" + id;
    o.seconds = 30;
    o.cfg.block = 64;
    o.cfg.lead = 4;
    o.cfg.aooBufferMs = 5;
    std::atomic<char> key{0};
    std::atomic<bool> told{false}, again{false}, silent{true}, served{false}, fitted{false};
    body::Host host;
    host.command = [&] { return key.exchange(0); };
    std::thread daw([&] {
        const auto wait = [] { std::this_thread::sleep_for(std::chrono::milliseconds(20)); };
        br::SharedRegion map;
        if (map.open(o.shared)) {
            br::BridgeClient plugin(map.get(), 0xDA18);
            const auto play = [&](int n, auto until, int most, int announced = 0) {
                if (!plugin.activate(48000, announced ? announced : n, 2, true)) return false;
                std::vector<float> l(1024), rr(1024);
                float* io[2]{l.data(), rr.data()};
                U next = br::nowUs();
                bool ok = false;
                for (int k = 0; k < most && !ok; ++k) {
                    while (br::nowUs() < next) br::preciseSleepUs(200);
                    plugin.process(io, 2, io, 2, n);
                    next += U(n) * 1000000 / 48000;
                    ok = until();
                }
                return ok;
            };
            told = play(1024, [&] { return plugin.status().hostRefusal == std::uint32_t(br::Refusal::block); }, 250);
            bool tried = false;
            again = play(1024, [&] {  // activated again, and Recover pressed all the time
                plugin.requestRecover();
                silent = silent && map.get()->hostOutputOn.load() == 0;
                const auto st = plugin.status();  // the refusal before stays until it is tried again
                tried |= st.serving;
                return tried && !st.serving && st.hostRefusal == std::uint32_t(br::Refusal::block);
            }, 250);
            plugin.deactivate();
            wait();
            served = play(256, [&] { return plugin.status().serving; }, 900);
            plugin.deactivate();
            wait();
            // Announces 1024 and sends 128, as some do: served, and with the lead for 128.
            int whole = 0;
            fitted = play(128, [&] { return plugin.status().serving && ++whole > 700; }, 3000, 1024);
            plugin.deactivate();
        }
        key = 'q';
    });
    {
        pair::Log log;
        expect(log.open(file), "log opened");
        log.quiet();
        expect(body::run(o, host, log) == 0, "the body went on");
    }
    daw.join();
    br::SharedRegion::unlink(o.shared);
    std::ifstream in(file);
    const std::string all{std::istreambuf_iterator<char>(in), {}};
    std::size_t times = 0;
    for (std::size_t at = all.find("NOT SERVED"); at != std::string::npos; at = all.find("NOT SERVED", at + 1)) ++times;
    expect(told && again, "a block of 1024 is refused, and the plugin is told");
    expect(silent, "a Recover does not open the output before that");
    expect(times == 2, "tried once for each setting, not again and again");
    expect(all.find("too many for block=64") != std::string::npos, "the log says what to change");
    expect(served && all.find("used=4 added_ms=0.00 reason=as_set device_buffer=256") != std::string::npos, "a smaller block is served");
    expect(fitted && all.rfind("NOT SERVED") < all.rfind("lead set=4 used=4 added_ms=0.00 reason=as_set device_buffer=1024"), "a block that is only announced is no reason to refuse");
    if (failures) std::printf("%s\n", all.c_str());
    else std::remove(file.c_str());
}

int main(int argc, char** argv) {
    const std::string k = argc > 1 ? argv[1] : "";
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 2;
#endif
    aoo_initialize();
    if (k == "steps") steps();
    else if (k == "session" && argc > 2) session(argv[2]);
    else if (k == "refused" && argc > 2) refused(argv[2]);
    else { std::fprintf(stderr, "usage: body_session_test steps | session DIR | refused DIR\n"); return 2; }
    std::printf("%s %s\n", k.c_str(), failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
