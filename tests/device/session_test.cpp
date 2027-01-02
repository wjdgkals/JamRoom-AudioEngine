// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 4.4.1 device-free session contract. A scripted backend stands in for
// the driver; no device, JUCE or sound is involved.
#include "DeviceSession.hpp"
// Test-only hook between a slot's tag check and its copy (consumer thread).
// Points: 0 copy (after the tag check), 1 consumer generation claim, 2 producer write.
void (*feedSeam)(int) = nullptr;
#define JAMROOM_FEED_TEST_SEAM(point) do { if (feedSeam) feedSeam(point); } while (false)
#include "PcmFeed.hpp"
#include "signal.hpp"

#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>
#include <vector>

using namespace jamroom::audio;
using namespace jamroom::audio::windows_lab;
using Boundary = DeviceSession::Boundary;

namespace {
#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::abort(); } } while (false)

struct Scripted final : DeviceBackend {
    std::vector<std::string> names{"Speakers", "Interface II", "Headphones"};
    Negotiated reply{48000, 128, 2, true, true};
    bool openOk{true}, startOk{true};
    double startRate{}; int startBuffer{};  // Zero: report the negotiated format.
    DeviceSink* sink{};
    DeviceRequest last{};
    int scans{}, opens{}, starts{}, stops{}, closes{};
    bool isOpen{}, playing{};

    std::vector<std::string> outputs() override { ++scans; return names; }
    std::vector<std::string> inputs() override { return {"Microphone"}; }
    bool open(const DeviceRequest& request, Negotiated& actual) override {
        ++opens; last = request;
        if (!openOk) return false;
        isOpen = true; actual = reply;
        return true;
    }
    bool start(DeviceSink& s) override {
        ++starts;
        if (!isOpen || !startOk) return false;
        sink = &s;
        s.started(startRate ? startRate : reply.rate, startBuffer ? startBuffer : reply.buffer);
        playing = true;
        return true;
    }
    void stop() override {
        // Like JUCE: a started device reports audioDeviceStopped on stop.
        if (playing && sink) { ++stops; sink->fault(DeviceFault::stopped); }
        playing = false;
    }
    void close() override { if (isOpen) ++closes; isOpen = playing = false; sink = nullptr; }
};

struct Fixture {
    std::uint64_t us{100}, id{};
    static std::uint64_t now(void* p) noexcept { return *static_cast<std::uint64_t*>(p); }
    static void constant(void* p, Packet& packet, std::size_t n) noexcept {
        auto& f = *static_cast<Fixture*>(p);
        if (f.tone) {
            float* planes[]{packet.planes[0].data(), packet.planes[1].data()};
            f.tone->render(planes, 2, static_cast<int>(n));
        } else {
            for (std::size_t i = 0; i < n; ++i) { packet.planes[0][i] = f.a; packet.planes[1][i] = f.b; }
        }
        packet.ready[0] = f.readyA;
        packet.ready[1] = true;
        packet.who[0] = f.who;
    }
    bool readyA{true};
    std::uint64_t who{};  // of A
    float a{.125f}, b{.25f};
    lab::Signal* tone{};
    Scripted backend;
    DeviceSession session{backend, {&us, now}, {this, constant}};
    std::array<float, 2 * maxFrames + 64> left{}, right{};

    // Driver buffers start with a sentinel so untouched samples are visible.
    void pump(int frames, int channels = 2) {
        left.fill(7); right.fill(-7);
        float* outs[]{left.data(), right.data()};
        REQUIRE(backend.sink);
        backend.sink->render(outs, channels, frames);
        for (int i = frames; i < int(left.size()); ++i) REQUIRE(left[i] == 7 && right[i] == -7);
    }
    bool silent(int frames) const {
        for (int i = 0; i < frames; ++i) if (left[i] != 0 || right[i] != 0) return false;
        return true;
    }
    Result command(CommandKind kind, SourceHandle source = {}, float value = 0) {
        Command c{session.authority(), ++id, kind, source, value};
        if (kind == CommandKind::recover) { c.explicitRecovery = true; c.safetyRevision = session.revision(); }
        return session.submit(c);
    }
    Result next() { Result r; REQUIRE(session.poll(r)); return r; }
    void recover(int frames = 128) {
        REQUIRE(command(CommandKind::recover).outcome == Outcome::accepted);
        pump(frames);
        REQUIRE(next().outcome == Outcome::applied);
        REQUIRE(!silent(frames));
    }
    void opened(const DeviceRequest& r = {"Interface II", 48000, 128}) {
        REQUIRE(session.open(r) == OpenError::none && session.state() == DeviceState::open);
    }
};

void selection() {
    Fixture f;
    REQUIRE((f.session.listInputs() == std::vector<std::string>{"Microphone"}) && f.backend.opens == 0);
    REQUIRE((f.session.list() == std::vector<std::string>{"Speakers", "Interface II", "Headphones"}));
    // No default or nearest-name fallback, and nothing is opened.
    REQUIRE(f.session.open({"", 48000, 128}) == OpenError::notListed);
    REQUIRE(f.session.open({"interface ii", 48000, 128}) == OpenError::notListed);
    REQUIRE(f.session.open({"Interface", 48000, 128}) == OpenError::notListed);
    f.backend.names.push_back("Interface II");
    REQUIRE(f.session.open({"Interface II", 48000, 128}) == OpenError::ambiguous);
    REQUIRE(f.backend.opens == 0 && f.session.state() == DeviceState::closed);
    f.backend.names.pop_back();
    f.opened();
    REQUIRE(f.backend.last.output == "Interface II" && f.backend.opens == 1);
    REQUIRE(f.session.open({"Speakers", 48000, 128}) == OpenError::busy);
    f.session.close();
    REQUIRE(f.backend.closes == 1 && f.session.state() == DeviceState::closed);
    REQUIRE(f.session.fault() == DeviceFault::none);  // Intentional stop is not a fault.
    std::printf("outputs=%zu selected=exact\n", f.backend.names.size());
}

void negotiation() {
    struct Case { Negotiated reply; DeviceRequest request; FormatCheck expected; };
    const Case cases[]{
        {{48000, 128, 2, true, false}, {"Interface II", 48000, 128}, FormatCheck::inputs},
        {{48000, 128, 1, false, true}, {"Interface II", 48000, 128}, FormatCheck::channels},
        {{48000, 128, 2, false, true}, {"Interface II", 48000, 128}, FormatCheck::channels},
        {{44100.5, 128, 2, true, true}, {"Interface II", 0, 128}, FormatCheck::rate},
        {{48000, 1025, 2, true, true}, {"Interface II", 48000, 0}, FormatCheck::buffer},
        {{48000, 0, 2, true, true}, {"Interface II", 48000, 0}, FormatCheck::buffer},
        {{44100, 128, 2, true, true}, {"Interface II", 48000, 128}, FormatCheck::rateMismatch},
        {{48000, 144, 2, true, true}, {"Interface II", 48000, 128}, FormatCheck::bufferMismatch},
        {{48000, 144, 2, true, true}, {"Interface II", 48000, 256}, FormatCheck::bufferMismatch},
    };
    for (const auto& c : cases) {
        Fixture f;
        f.backend.reply = c.reply;
        REQUIRE(f.session.open(c.request) == OpenError::format && f.session.formatCheck() == c.expected);
        REQUIRE(f.backend.closes == 1 && f.backend.starts == 0 && f.session.state() == DeviceState::closed);
    }
    {
        Fixture f;  // Driver default is reported, not assumed.
        f.backend.reply = {44100, 480, 2, true, true};
        f.opened({"Interface II", 0, 0});
        REQUIRE(f.session.negotiated().rate == 44100 && f.session.negotiated().buffer == 480);
        f.pump(480);
        REQUIRE(f.silent(480));
        f.recover(480);
    }
    {
        Fixture f;
        f.backend.openOk = false;
        REQUIRE(f.session.open({"Interface II", 48000, 128}) == OpenError::backend);
        f.backend.openOk = true;
        f.backend.startOk = false;
        REQUIRE(f.session.open({"Interface II", 48000, 128}) == OpenError::start);
        REQUIRE(f.backend.closes == 1 && f.session.state() == DeviceState::closed);
        f.backend.startOk = true;
        f.backend.startBuffer = 256;  // Driver starts with another size than it negotiated.
        REQUIRE(f.session.open({"Interface II", 48000, 128}) == OpenError::start);
        REQUIRE(f.session.fault() == DeviceFault::formatChanged);
    }
    std::printf("format_cases=%zu\n", std::size(cases));
}

void locked() {
    Fixture f;
    f.opened();
    for (int k = 0; k < 4; ++k) { f.pump(128); REQUIRE(f.silent(128)); }
    REQUIRE(f.session.handedOff() == 0);
    // Mix commands and heartbeats never unlock output.
    REQUIRE(f.command(CommandKind::gain, f.session.sourceA(), .5f).outcome == Outcome::accepted);
    REQUIRE(f.session.heartbeat(f.session.authority()));
    f.pump(128);
    REQUIRE(f.next().outcome == Outcome::applied && f.silent(128));
    f.recover();
    REQUIRE(f.left[127] == .0625f + .25f && f.right[127] == f.left[127]);
    f.a = f.b = 1.f;
    f.pump(128);
    REQUIRE(f.left[0] == outputCeiling && f.right[0] == outputCeiling);
    // BL-049: 0.5 + 1 is 1.5; counted, and told until it stops being so.
    REQUIRE(f.session.mixPeak() == 1.5f && f.session.overFrames() >= 128 && f.session.reducedFrames() == 0);
    REQUIRE(f.session.stop(f.session.authority()));
    f.pump(128);
    REQUIRE(f.silent(128));
    for (int k = 0; k < 3; ++k) { REQUIRE(f.session.heartbeat(f.session.authority())); f.pump(128); REQUIRE(f.silent(128)); }
    // Recover against the old revision is refused.
    Command stale{f.session.authority(), ++f.id, CommandKind::recover};
    stale.explicitRecovery = true;
    stale.safetyRevision = f.session.revision() - 2;
    if (f.session.submit(stale).outcome == Outcome::accepted) {
        f.pump(128);
        Result r; REQUIRE(f.session.poll(r) && r.outcome == Outcome::rejected);
    }
    f.pump(128);
    REQUIRE(f.silent(128));
    f.a = f.b = .125f;
    f.recover();
    REQUIRE(f.session.mixPeak() < outputCeiling);  // not of before the Stop
    std::printf("handed_off=%llu silenced=%llu\n",
                static_cast<unsigned long long>(f.session.handedOff()),
                static_cast<unsigned long long>(f.session.silenced()));
}

// BL-023: the level bars. The loudest sample of the last 0.1 to 0.2 s.
void levels() {
    constexpr int window = 4800 / 128 + 1;  // callbacks of a turn, at most
    for (const std::size_t sources : {std::size_t(2), std::size_t(1)}) {  // one: the core's slot changes with the participant
        Fixture f;
        auto& s = f.session;
        REQUIRE(s.setSources(sources));
        const float other = sources == 2 ? .25f : 0.f;
        f.who = 7;
        f.opened();
        REQUIRE(s.outputLevel() == 0 && s.sourceLevel(0) == 0);
        const auto pump = [&](int n) { while (n-- > 0) { REQUIRE(s.heartbeat(s.authority())); f.pump(128); } };
        pump(1);  // locked: nothing goes out, but it is there
        REQUIRE(s.outputLevel() == 0 && s.sourceLevel(0) == .125f && s.sourceLevel(1) == other && s.sourceLevel(packetSources) == 0);
        f.recover();
        REQUIRE(s.outputLevel() == .125f + other);
        // Its own mix does not change what arrives.
        REQUIRE(f.command(CommandKind::gain, s.sourceA(), .5f).outcome == Outcome::accepted);
        pump(2 * window);
        REQUIRE(f.next().outcome == Outcome::applied);
        REQUIRE(s.outputLevel() == .0625f + other && s.sourceLevel(0) == .125f);
        f.a = 1.5f;  // one callback only: held for 0.1 s at least, 0.2 s at most
        pump(1);
        f.a = .125f;
        REQUIRE(s.outputLevel() == outputCeiling && s.sourceLevel(0) == 1.5f);
        pump(window - 2);
        REQUIRE(s.outputLevel() == outputCeiling && s.sourceLevel(0) == 1.5f);
        pump(window + 2);
        REQUIRE(s.outputLevel() == .0625f + other && s.sourceLevel(0) == .125f);
        // Somebody else in the slot: nothing of who was there before.
        f.a = 1.f;
        pump(1);
        f.a = .03125f;
        f.who = 8;
        pump(1);
        REQUIRE(s.sourceLevel(0) == .03125f && s.sourceLevel(1) == other);
        // Stopped between the copy and the last gate, then between two callbacks: 0 at once.
        s.setCopySeams(nullptr, [](void* p) noexcept { auto& x = *static_cast<DeviceSession*>(p); (void)x.stop(x.authority()); }, &s);
        pump(1);
        REQUIRE(f.silent(128) && s.zeroedAfterCopy() == 1 && s.outputLevel() == 0);
        s.setCopySeams(nullptr, nullptr, nullptr);
        f.recover();
        REQUIRE(s.outputLevel() > 0 && s.stop(s.authority()));
        pump(1);
        REQUIRE(s.outputLevel() == 0 && s.sourceLevel(0) > 0);
        pump(2 * window);
        REQUIRE(s.outputLevel() == 0 && s.sourceLevel(0) == .03125f);
        // The driver was away: nothing from before.
        f.a = 1.f;
        pump(1);
        f.a = .03125f;
        f.us += statusFreshUs + 1;
        pump(1);
        REQUIRE(s.sourceLevel(0) == .03125f);
        f.readyA = false;
        pump(2 * window);
        REQUIRE(s.sourceLevel(0) == 0 && s.sourceLevel(1) == other);
        f.readyA = true;
        pump(1);
        const auto none = [&] { return s.outputLevel() == 0 && s.sourceLevel(0) == 0 && s.sourceLevel(1) == 0; };
        REQUIRE(!none());
        s.close();
        REQUIRE(none());
        // Another rate: 0.1 s is 150 of these callbacks.
        f.backend.reply.rate = 192000;
        f.opened({"Interface II", 192000, 128});
        REQUIRE(none());
        f.a = 1.f;
        pump(1);
        f.a = .125f;
        pump(140);
        REQUIRE(s.sourceLevel(0) == 1.f);
        pump(170);
        REQUIRE(s.sourceLevel(0) == .125f);
        f.recover();
        REQUIRE(!none());
        f.backend.sink->fault(DeviceFault::error);
        f.pump(128);
        REQUIRE(none() && s.service() == DeviceState::faulted && none());
        REQUIRE(s.restart() == OpenError::none);
        pump(1);
        REQUIRE(!none());
        f.backend.sink->fault(DeviceFault::error);  // no callback after it
        REQUIRE(s.service() == DeviceState::faulted && none());
    }
}

void faultCase(DeviceFault reason) {
    Fixture f;
    f.opened();
    f.recover();
    const auto old = f.session.authority();
    const auto oldSource = f.session.sourceA();
    if (reason == DeviceFault::view) {
        f.pump(128, 1);  // Unexpected channel count: only the given channel is written.
        for (int i = 0; i < 128; ++i) REQUIRE(f.left[i] == 0);
    } else if (reason == DeviceFault::restarted) f.backend.sink->started(48000, 128);
    else f.backend.sink->fault(reason);
    REQUIRE(f.session.fault() == reason);
    // After a fault the core is not run at all: a queued command stays unapplied.
    REQUIRE(f.command(CommandKind::gain, f.session.sourceB(), .5f).outcome == Outcome::accepted);
    f.pump(128);
    Result none; REQUIRE(!f.session.poll(none));
    REQUIRE(f.silent(128));
    // Until the owner services it the session stays open but silent.
    REQUIRE(f.session.state() == DeviceState::open);
    REQUIRE(f.session.service() == DeviceState::faulted && f.backend.closes == 1 && !f.backend.isOpen);
    REQUIRE(f.session.open({"Interface II", 48000, 128}) == OpenError::busy);
    REQUIRE(f.session.restart() == OpenError::none && f.backend.opens == 2);
    REQUIRE(f.session.fault() == DeviceFault::none);
    REQUIRE(f.session.authority().owner != old.owner && f.session.authority().context.format != old.context.format);
    REQUIRE(!f.session.stop(old));
    Command c{old, ++f.id, CommandKind::recover};
    c.explicitRecovery = true;
    c.safetyRevision = f.session.revision();
    const auto oldRecover = f.session.submit(c);
    REQUIRE(oldRecover.outcome == Outcome::rejected && oldRecover.reason == Reason::staleAuthority);
    REQUIRE(f.command(CommandKind::gain, oldSource, .5f).outcome == Outcome::accepted);
    f.pump(128);
    // The command queued during the fault belongs to the old owner.
    const auto queued = f.next();
    REQUIRE(queued.outcome == Outcome::rejected && queued.reason == Reason::staleAuthority);
    REQUIRE(f.next().reason == Reason::staleSource && f.silent(128));
    f.recover();
}

void faults() {
    for (auto r : {DeviceFault::stopped, DeviceFault::error, DeviceFault::disconnected,
                   DeviceFault::restarted, DeviceFault::view}) faultCase(r);
    // First recorded reason wins.
    Fixture f;
    f.opened();
    f.backend.sink->fault(DeviceFault::disconnected);
    f.backend.sink->fault(DeviceFault::error);
    REQUIRE(f.session.fault() == DeviceFault::disconnected);
    f.session.close();
    REQUIRE(f.session.state() == DeviceState::closed);
    REQUIRE(f.session.open({"Interface II", 48000, 128}) == OpenError::none && f.session.fault() == DeviceFault::none);
    f.pump(128);
    REQUIRE(f.silent(128));
    std::printf("faults=5 restart=explicit\n");
}

// The render seam is VirtualDevice's beforeSubmit point: after the mix,
// before its deadline and canDeliver checks. Copy-time seams are in finalGate.
void handoff() {
    Fixture f;
    f.opened();
    f.recover();
    f.session.setBoundary([](void* p) noexcept {
        auto& x = *static_cast<Fixture*>(p);
        REQUIRE(x.session.stop(x.session.authority()));
    }, &f);
    f.pump(128);
    REQUIRE(f.silent(128));
    f.session.setBoundary(nullptr, nullptr);
    f.recover();
    // A device fault after the core's last check still blocks the copy.
    f.session.setBoundary([](void* p) noexcept {
        static_cast<Fixture*>(p)->backend.sink->fault(DeviceFault::error);
    }, &f);
    f.pump(128);
    REQUIRE(f.silent(128));
    f.session.setBoundary(nullptr, nullptr);
    // Late block: the deadline passes between render and handoff.
    f.session.service();
    REQUIRE(f.session.restart() == OpenError::none);
    f.recover();
    const auto locks = f.session.deadlineLocks();
    f.session.setBoundary([](void* p) noexcept { static_cast<Fixture*>(p)->us += 1000000; }, &f);
    f.pump(128);
    REQUIRE(f.silent(128));
    // 4.5.5j.1: the core's deadline lock is counted, with how late it was found.
    REQUIRE(f.session.deadlineLocks() == locks + 1 && f.session.lockAfterUsMax() >= 1000000);
    REQUIRE(f.session.lastOutputEnd() == OutputEnd::deadline);  // BL-001
    f.session.setBoundary(nullptr, nullptr);
    f.pump(128);
    REQUIRE(f.silent(128));  // The miss locked output; no automatic resume.
    std::printf("boundary_stop=silent boundary_fault=silent late=silent\n");
}

// Stage 4.4.2: seams run in the same order as the checks they precede, and
// every Stop, revoke, device fault, deadline or lease expiry after the core's
// own last check is still caught before render() returns to the driver.
void finalGate() {
    {
        Fixture f;
        f.opened();
        f.recover();
        struct Trace { char text[8]{}; int n{}; } trace;
        f.session.setBoundary([](void* p) noexcept { auto& t = *static_cast<Trace*>(p); t.text[t.n++] = 'r'; }, &trace);
        f.session.setCopySeams([](void* p) noexcept { auto& t = *static_cast<Trace*>(p); t.text[t.n++] = 'b'; },
                               [](void* p) noexcept { auto& t = *static_cast<Trace*>(p); t.text[t.n++] = 'a'; }, &trace);
        const auto handed = f.session.handedOff();
        f.pump(128);
        REQUIRE(std::string_view(trace.text) == "rba" && !f.silent(128) && f.session.handedOff() == handed + 1);
        trace = {};
        REQUIRE(f.session.stop(f.session.authority()));
        f.pump(128);  // Locked: the core does not submit, so no copy seam runs.
        REQUIRE(std::string_view(trace.text) == "r" && f.silent(128));
    }
    enum What { stop, revoke, fault, deadline, lease, count };
    struct Ctx { Fixture* f; int what; };
    static constexpr const char* names[]{"stop", "revoke", "fault", "deadline", "lease"};
    for (int after = 0; after < 2; ++after) {
        for (int what = 0; what < count; ++what) {
            Fixture f;
            f.opened();
            f.recover();
            REQUIRE(f.session.heartbeat(f.session.authority()));
            if (what == lease) f.us += ownerWatchdogUs - 1000;  // 1 ms of lease left, block deadline later.
            Ctx ctx{&f, what};
            const Boundary inject = [](void* p) noexcept {
                auto& c = *static_cast<Ctx*>(p);
                auto& x = *c.f;
                switch (c.what) {
                case stop: REQUIRE(x.session.stop(x.session.authority())); break;
                case revoke: REQUIRE(x.session.revoke(x.session.authority())); break;
                case fault: x.backend.sink->fault(DeviceFault::error); break;
                case deadline: x.us += 128 * 1000000 / 48000; break;  // Exactly at the deadline.
                case lease: x.us += 1000; break;
                }
            };
            f.session.setCopySeams(after ? nullptr : inject, after ? inject : nullptr, &ctx);
            const auto handed = f.session.handedOff(), zeroed = f.session.zeroedAfterCopy();
            f.pump(128);
            REQUIRE(f.silent(128) && f.session.handedOff() == handed);
            REQUIRE(f.session.zeroedAfterCopy() == zeroed + (after ? 1 : 0));
            REQUIRE(f.session.deadlineLocks() == (what == deadline ? 1u : 0u));  // 4.5.5j.1: gate deadline locks counted
            // BL-001: the end of the output is counted once, with its reason.
            const auto why = what == deadline ? OutputEnd::deadline : what == fault ? OutputEnd::fault : OutputEnd::stopped;
            REQUIRE(f.session.lastOutputEnd() == why && f.session.outputEndCount(why) == 1);
            f.session.setCopySeams(nullptr, nullptr, nullptr);
            REQUIRE(f.session.state() == DeviceState::open);
            if (what != fault && what != revoke && what != lease) REQUIRE(f.session.heartbeat(f.session.authority()));
            f.pump(128);  // No automatic resume after any of them.
            REQUIRE(f.silent(128));
            std::printf("%s_%s=silent\n", after ? "after_copy" : "before_copy", names[what]);
        }
    }
}

// Same probe tones as Stage 4.1 through the session at the negotiated size,
// then an oversized callback which must lock.
void frames(int n) {
    Fixture f;
    lab::Signal signal(48000);
    REQUIRE(signal.arm());
    f.backend.reply.buffer = n;
    f.opened({"Interface II", 48000, n});
    REQUIRE(f.command(CommandKind::pan, f.session.sourceA(), -1.f).outcome == Outcome::accepted);
    REQUIRE(f.command(CommandKind::pan, f.session.sourceB(), 1.f).outcome == Outcome::accepted);
    f.pump(n);  // Constant feed, still locked.
    REQUIRE(f.silent(n) && f.next().outcome == Outcome::applied && f.next().outcome == Outcome::applied);
    REQUIRE(f.command(CommandKind::recover).outcome == Outcome::accepted);
    f.tone = &signal;
    std::size_t checked = 0, nonzero = 0;
    for (int k = 0; k < 256; ++k) {
        REQUIRE(f.session.heartbeat(f.session.authority()));
        f.pump(n);
        for (int i = 0; i < n; ++i, ++checked) {
            REQUIRE(f.left[i] == lab::synthetic(997, checked, 48000));
            REQUIRE(f.right[i] == lab::synthetic(1601, checked, 48000));
            if (f.left[i] != 0 && f.right[i] != 0) ++nonzero;
        }
        f.us = 100 + checked * 1000000ULL / 48000;
    }
    REQUIRE(f.next().outcome == Outcome::applied);
    REQUIRE(checked == signal.rendered() && nonzero > 12000 && f.session.handedOff() == 256);
    const auto before = f.session.revision();
    f.pump(n + 1);
    REQUIRE(f.silent(n + 1) && f.session.revision() != before);
    f.pump(n);
    REQUIRE(f.silent(n));  // Locked until explicit recover.
    std::printf("frames=%zu nonzero_pairs=%zu oversize=locked\n", checked, nonzero);
}

// ---------------------------------------------------------------------------
// Stage 4.5.1: PcmFeed between a decoded-PCM producer and the device callback.
// Producer blocks arrive on a virtual schedule; the scripted device callback
// is the clock. Values are a function of (source, generation, frame), so any
// reused, stale or reordered PCM is visible in the output.

float value(int src, std::uint64_t g, std::uint64_t frame) {
    return float((frame * 7919 + g * 104729 + src * 31) % 2003) / 2003.f * .2f - .1f;
}

struct FeedRig {
    std::uint64_t us{100}, id{};
    std::size_t P;
    Scripted backend;
    PcmFeed feed;
    DeviceSession session;
    std::uint64_t gen[2]{1, 1}, nextSeq[2]{};
    std::array<float, 2 * maxFrames + 64> left{}, right{};
    struct Step { Take a, b; std::uint64_t startA, startB; std::size_t n; bool handed; };
    Step last{};
    std::uint64_t endA{}, endB{};

    FeedRig(std::size_t blockFrames, int buffer, FeedConfig config)
        : P(blockFrames), feed(config), session(backend, {&us, Fixture::now}, feed.sourceFeed()) {
        backend.reply.buffer = buffer;
        REQUIRE(feed.begin(0, 1, P) && feed.begin(1, 1, P));
        REQUIRE(session.open({"Interface II", 48000, buffer}) == OpenError::none);
    }
    Push produce(int src, std::uint64_t seq, bool silent = false) {
        float block[maxFrames], copy[maxFrames];
        for (std::size_t i = 0; i < P; ++i) block[i] = silent ? 0.f : value(src, gen[src], seq * P + i);
        std::memcpy(copy, block, sizeof(block));
        const auto r = feed.source(src).push(gen[src], seq, block, P);
        REQUIRE(!std::memcmp(copy, block, sizeof(block)));  // Producer PCM is never written.
        if (seq + 1 > nextSeq[src]) nextSeq[src] = seq + 1;
        return r;
    }
    void produceNext(int src, bool silent = false) { REQUIRE(produce(src, nextSeq[src], silent) != Push::overflow); }
    Step pump(std::size_t n) {
        left.fill(7); right.fill(-7);
        float* outs[]{left.data(), right.data()};
        const auto before = session.handedOff();
        const auto takes = [&](int i) {
            const auto k = feed.source(i).counters();
            return k.ready + k.idle + k.priming + k.underrun + k.missing + k.rejected;
        };
        const auto t0 = takes(0), t1 = takes(1);
        backend.sink->render(outs, 2, int(n));
        us += n * 1000000 / 48000;
        last = {feed.last(0), feed.last(1), feed.source(0).lastStart(), feed.source(1).lastStart(), n,
                session.handedOff() == before + 1};
        if (takes(0) == t0) last.a = Take::idle;  // Callback refused before the feed was read.
        if (takes(1) == t1) last.b = Take::idle;
        // A source is read once: a ready take starts where the previous one ended
        // (or later, after a counted resync), never earlier.
        if (last.a == Take::ready) { REQUIRE(last.startA - 1 >= endA); endA = last.startA - 1 + n; }
        if (last.b == Take::ready) { REQUIRE(last.startB - 1 >= endB); endB = last.startB - 1 + n; }
        if (!last.handed) for (std::size_t i = 0; i < n; ++i) REQUIRE(left[i] == 0 && right[i] == 0);
        return last;
    }
    bool contiguous(const Step& s, std::uint64_t prevA, std::uint64_t prevB) const {
        return s.startA - 1 == prevA && s.startB - 1 == prevB;
    }
    // Center pan, unity gain: L = R = a + b for ready sources.
    bool exact(const Step& s) const {
        for (std::size_t j = 0; j < s.n; ++j) {
            float e = 0;
            if (s.a == Take::ready) e += value(0, gen[0], s.startA - 1 + j);
            if (s.b == Take::ready) e += value(1, gen[1], s.startB - 1 + j);
            if (std::abs(left[j] - e) > 1e-6f || std::abs(right[j] - e) > 1e-6f) return false;
        }
        return true;
    }
    Result recover() {
        Command c{session.authority(), ++id, CommandKind::recover};
        c.explicitRecovery = true;
        c.safetyRevision = session.revision();
        REQUIRE(session.submit(c).outcome == Outcome::accepted);
        return {};
    }
};

// Drive producer and device on one virtual frame clock. Block k of each source
// becomes available at device frame k*P + lag (bursts group `burst` blocks).
struct Schedule { std::size_t P; std::int64_t lag; std::size_t burst; };

void runFeed(Schedule sc, std::vector<std::size_t> sizes, int buffer, FeedConfig cfg, std::size_t callbacks) {
    FeedRig r(sc.P, buffer, cfg);
    std::uint64_t T = 0;
    auto arrive = [&](std::uint64_t k) {
        const auto group = (k / sc.burst + 1) * sc.burst;  // Whole burst lands with its last block.
        return std::int64_t(group * sc.P) - std::int64_t(sc.P) + sc.lag;
    };
    bool recovered = false, rampDone = false;
    std::size_t checked = 0, readyBoth = 0;
    std::uint64_t pa = 0, pb = 0;
    for (std::size_t c = 0; c < callbacks; ++c) {
        const auto n = sizes[c % sizes.size()];
        while (arrive(r.nextSeq[0]) <= std::int64_t(T)) { r.produceNext(0); r.produceNext(1); }
        if (!recovered && r.feed.last(0) == Take::ready && r.feed.last(1) == Take::ready) {
            r.recover();
            recovered = true;
        }
        if (recovered) REQUIRE(r.session.heartbeat(r.session.authority()));  // Owner thread.
        const auto s = r.pump(n);
        T += n;
        if (rampDone) REQUIRE(s.a == Take::ready && s.b == Take::ready && s.handed);  // Steady: no dropout.
        if (s.a == Take::ready && s.b == Take::ready) {
            ++readyBoth;
            if (readyBoth > 1) REQUIRE(r.contiguous(s, pa, pb));
            pa = s.startA - 1 + n;
            pb = s.startB - 1 + n;
            if (recovered && s.handed) {
                if (rampDone) { REQUIRE(r.exact(s)); ++checked; }
                rampDone = true;  // First open block carries the recovery ramp.
            }
        }
        if (recovered) { Result x; while (r.session.poll(x)) REQUIRE(x.outcome != Outcome::rejected); }
    }
    for (int i = 0; i < 2; ++i) {
        const auto k = r.feed.source(i).counters();
        REQUIRE(!k.underrun && !k.missing && !k.resync && !k.stale && !k.duplicate && !k.overflow && !k.gaps);
    }
    REQUIRE(checked + 16 >= callbacks);  // Priming and the ramp block only.
    std::printf("P=%zu lag=%lld burst=%zu sizes=%zu exact=%zu/%zu\n", sc.P, (long long)sc.lag, sc.burst,
                sizes.size(), checked, callbacks);
}

void feedFrames() {
    const FeedConfig c128{128 + 128, 128 + 128 + 4 * 128}, c256{256 + 256, 256 + 256 + 4 * 256};
    runFeed({128, 0, 1}, {128}, 128, c128, 256);
    runFeed({256, 0, 1}, {256}, 256, c256, 256);
    runFeed({128, 0, 1}, {256}, 256, {256 + 128, 256 + 128 + 4 * 128}, 256);
    runFeed({256, 0, 1}, {128}, 128, {128 + 256, 128 + 256 + 4 * 256}, 256);
    // Producer and device phase differ by part of a block, either direction.
    runFeed({128, 77, 1}, {128}, 128, c128, 256);
    runFeed({128, -50, 1}, {256}, 256, {256 + 128, 256 + 128 + 4 * 128}, 256);
}

void feedVariable() {
    const std::vector<std::size_t> v{128, 256, 1, 63, 192, 127, 17, 240};
    runFeed({128, 0, 1}, v, 256, {256 + 128, 256 + 128 + 4 * 128}, 512);
    runFeed({256, 33, 1}, v, 256, {256 + 256, 256 + 256 + 4 * 256}, 512);
    // Bursty producer: three blocks at once. Needs prefill for the burst span.
    runFeed({128, 0, 3}, v, 256, {256 + 3 * 128, 256 + 3 * 128 + 4 * 128}, 512);
}

// Recovered steady state helper: produce `ahead` frames, prime, recover, one ramp block.
void steady(FeedRig& r, std::size_t n, std::size_t ahead) {
    while (r.nextSeq[0] * r.P < ahead) { r.produceNext(0); r.produceNext(1); }
    r.pump(n);
    REQUIRE(r.last.a == Take::ready && r.last.b == Take::ready && !r.last.handed);
    r.recover();
    r.produceNext(0); r.produceNext(1);
    REQUIRE(r.pump(n).handed);
    Result x; REQUIRE(r.session.poll(x) && x.outcome == Outcome::applied);
}
void keep(FeedRig& r, std::size_t n) {
    while (r.nextSeq[0] * r.P < r.endA + 256 + n) { r.produceNext(0); r.produceNext(1); }
}

void feedUnderrun() {
    {   // Both sources starve: not ready, core locks, no automatic resume.
        FeedRig r(128, 128, {256, 768});
        steady(r, 128, 384);
        for (int k = 0; k < 4; ++k) { keep(r, 128); auto s = r.pump(128); REQUIRE(s.handed && r.exact(s)); }
        int starving = 0;
        for (int k = 0; k < 6; ++k) { auto s = r.pump(128); starving += s.a == Take::underrun && s.b == Take::underrun; }
        REQUIRE(starving >= 3 && r.feed.source(0).counters().underrun >= 3);
        for (int k = 0; k < 4; ++k) { keep(r, 128); auto s = r.pump(128); REQUIRE(s.a == Take::ready && !s.handed); }
        r.recover();
        keep(r, 128);
        REQUIRE(r.pump(128).handed);
        keep(r, 128);
        auto s = r.pump(128);
        REQUIRE(s.handed && r.exact(s));
    }
    {   // One source starves: the other keeps playing, unlocked; no repeat on return.
        FeedRig r(128, 128, {256, 768});
        steady(r, 128, 384);
        for (int k = 0; k < 3; ++k) { keep(r, 128); r.pump(128); }
        int alone = 0;
        for (int k = 0; k < 6; ++k) {
            while (r.nextSeq[1] * r.P < r.endB + 384) r.produceNext(1);
            auto s = r.pump(128);
            if (s.a == Take::underrun && s.b == Take::ready) { REQUIRE(s.handed && r.exact(s)); ++alone; }
        }
        REQUIRE(alone >= 3);
        while (r.nextSeq[0] < r.nextSeq[1]) r.produceNext(0);
        keep(r, 128);
        auto back = r.pump(128);  // A returns with its ramp.
        REQUIRE(back.a == Take::ready && back.handed);
        keep(r, 128);
        auto s = r.pump(128);
        REQUIRE(s.handed && r.exact(s));
    }
    std::printf("underrun=locked_until_recover partial=other_source_plays\n");
}

void feedStale() {
    FeedRig r(128, 128, {256, 768});
    steady(r, 128, 384);
    // Duplicate and out-of-order blocks are refused by the producer side.
    REQUIRE(r.produce(0, r.nextSeq[0] - 1) == Push::duplicate);
    REQUIRE(r.produce(0, r.nextSeq[0] - 3) == Push::duplicate);
    REQUIRE(r.feed.source(0).push(1, r.nextSeq[0], nullptr, 128) == Push::invalid);
    float wrong[64]{};
    REQUIRE(r.feed.source(0).push(1, r.nextSeq[0], wrong, 64) == Push::invalid);
    // Gap on A: the consumer never splices across it, skips forward, counts it.
    keep(r, 128);
    const auto hole = r.nextSeq[0];
    REQUIRE(r.produce(0, hole + 1) == Push::gap);
    r.produceNext(1); r.produceNext(1);
    for (int k = 0; k < 8; ++k) { keep(r, 128); r.pump(128); }
    REQUIRE(r.feed.source(0).counters().missing == 1 && r.feed.source(0).counters().skippedFrames > 0);
    REQUIRE(r.endA > (hole + 1) * 128);
    // New stream generation: old blocks and late old-generation pushes are not read.
    REQUIRE(r.feed.begin(0, 2, 128) && r.feed.begin(1, 2, 128));
    REQUIRE(!r.feed.begin(0, 2, 128));
    REQUIRE(r.produce(0, r.nextSeq[0]) == Push::stale);
    r.gen[0] = r.gen[1] = 2;
    r.nextSeq[0] = r.nextSeq[1] = 0;
    r.endA = r.endB = 0;
    r.pump(128);
    REQUIRE(r.last.a == Take::priming && r.last.b == Take::priming && !r.last.handed);
    steady(r, 128, 384);  // Locked by the gap in readiness: explicit Recover again.
    keep(r, 128);
    auto s = r.pump(128);
    REQUIRE(s.handed && r.exact(s));
    REQUIRE(r.feed.source(0).counters().stale == 1 && r.feed.source(0).counters().resync == 1);
    // Consumer stalls (no callbacks) while the producer runs on: overflow, then
    // a latency-capped resync, never a replay.
    for (int k = 0; k < 40; ++k) { r.produce(0, r.nextSeq[0]); r.produce(1, r.nextSeq[1]); }
    REQUIRE(r.feed.source(0).counters().overflow > 0);
    for (int k = 0; k < 6; ++k) r.pump(128);
    REQUIRE(r.feed.source(0).counters().resync >= 2 && r.feed.source(0).counters().skippedFrames > 0);
    std::printf("duplicate=%llu gap=1 stale=1 overflow=%llu\n",
                (unsigned long long)r.feed.source(0).counters().duplicate,
                (unsigned long long)r.feed.source(0).counters().overflow);
}

void feedRestart() {
    FeedRig r(128, 128, {256, 768});
    steady(r, 128, 384);
    for (int k = 0; k < 3; ++k) { keep(r, 128); r.pump(128); }
    const auto oldEnd = r.endA;
    keep(r, 128);
    REQUIRE(r.session.restart() == OpenError::none);  // Feed consumer reset before start.
    for (int k = 0; k < 2; ++k) { r.produceNext(0); r.produceNext(1); }  // Network ran on meanwhile.
    r.endA = r.endB = 0;
    auto s = r.pump(128);
    REQUIRE(s.a == Take::ready && !s.handed);         // Re-primed, locked until Recover.
    REQUIRE(s.startA - 1 == r.nextSeq[0] * 128 - 256);  // At newest - prefill: no old backlog.
    REQUIRE(s.startA - 1 >= oldEnd);                    // Never back to old frames.
    r.recover();
    keep(r, 128);
    REQUIRE(r.pump(128).handed);
    std::printf("restart=reprimed_locked\n");
}

void feedGates() {
    FeedRig r(128, 128, {256, 768});
    steady(r, 128, 384);
    keep(r, 128);
    const auto before = r.endA;
    r.session.setCopySeams(nullptr, [](void* p) noexcept {
        auto& x = *static_cast<FeedRig*>(p);
        REQUIRE(x.session.stop(x.session.authority()));
    }, &r);
    auto s = r.pump(128);
    REQUIRE(!s.handed && s.a == Take::ready && r.session.zeroedAfterCopy() == 1);
    r.session.setCopySeams(nullptr, nullptr, nullptr);
    keep(r, 128);
    s = r.pump(128);  // Withheld frames are dropped, not replayed.
    REQUIRE(s.startA - 1 == before + 128 && !s.handed);
    r.recover();
    keep(r, 128);
    REQUIRE(r.pump(128).handed);
    std::printf("gate_after_copy=silent withheld=dropped\n");
}

void feedSilence() {
    {   // Decoded silence is a ready stream: Recover applies, output is zero.
        FeedRig r(128, 128, {256, 768});
        for (int k = 0; k < 3; ++k) { r.produceNext(0, true); r.produceNext(1, true); }
        r.pump(128);
        REQUIRE(r.last.a == Take::ready);
        r.recover();
        r.produceNext(0, true); r.produceNext(1, true);
        auto s = r.pump(128);
        Result x; REQUIRE(r.session.poll(x) && x.outcome == Outcome::applied && s.handed);
    }
    {   // No stream yet: not ready, Recover refused, nothing handed off.
        FeedRig r(128, 128, {256, 768});
        r.pump(128);
        REQUIRE(r.last.a == Take::priming && r.last.b == Take::priming);
        r.recover();
        auto s = r.pump(128);
        Result x; REQUIRE(r.session.poll(x) && x.outcome == Outcome::rejected && x.reason == Reason::streamNotReady);
        REQUIRE(!s.handed);
    }
    std::printf("silent_stream=ready no_stream=not_ready\n");
}

void feedStall() {
    {
        FeedRig r(128, 128, {256, 768});
        r.session.setStallLimit(4 * 128ull * 1000000 / 48000);
        steady(r, 128, 384);
        keep(r, 128);
        REQUIRE(r.pump(128).handed);
        r.us += 5 * 128ull * 1000000 / 48000;  // Device resumes after a stall.
        keep(r, 128);
        REQUIRE(!r.pump(128).handed && r.session.fault() == DeviceFault::stalled);
        REQUIRE(r.session.service() == DeviceState::faulted);
    }
    {
        FeedRig r(128, 128, {256, 768});
        r.session.setStallLimit(4 * 128ull * 1000000 / 48000);
        steady(r, 128, 384);
        r.us += 5 * 128ull * 1000000 / 48000;  // Still stalled when the owner looks.
        REQUIRE(r.session.service() == DeviceState::faulted && r.session.fault() == DeviceFault::stalled);
    }
    {
        FeedRig r(128, 128, {256, 768});  // Default: watchdog off.
        steady(r, 128, 384);
        r.us += 50 * 128ull * 1000000 / 48000;
        REQUIRE(r.session.service() == DeviceState::open);
    }
    std::printf("stall=fault_on_resume_and_service default=off\n");
}

// Real threads on the ring only: one producer, one consumer, no locks.
void feedThreads() {
    PcmRing ring;
    const FeedConfig cfg{512, 512 + 8 * 128};
    REQUIRE(ring.begin(1, 128, cfg));
    constexpr std::uint64_t blocks = 20000;
    std::atomic<bool> done{false};
    std::thread producer([&] {
        float block[128];
        for (std::uint64_t k = 0; k < blocks; ++k) {
            while (ring.ahead() >= 1024) std::this_thread::yield();
            for (int i = 0; i < 128; ++i) block[i] = value(0, 1, k * 128 + i);
            REQUIRE(ring.push(1, k, block, 128) == Push::accepted);
        }
        done = true;
    });
    const std::size_t sizes[]{128, 256, 1, 63, 192, 127, 17, 240};
    std::uint64_t consumed = 0, end = 0, c = 0;
    float out[256];
    while (!done.load() || ring.ahead() > 256) {
        const auto n = sizes[c++ % 8];
        if (ring.take(out, n, cfg) == Take::ready) {
            const auto start = ring.lastStart() - 1;
            REQUIRE(start >= end);
            for (std::size_t i = 0; i < n; ++i) REQUIRE(out[i] == value(0, 1, start + i));
            end = start + n;
            consumed += n;
        } else std::this_thread::yield();
    }
    producer.join();
    const auto k = ring.counters();
    REQUIRE(!k.duplicate && !k.stale && !k.invalid && !k.missing && consumed > blocks * 128 / 2);
    std::printf("threads consumed=%llu underrun=%llu resync=%llu overflow=%llu\n",
                (unsigned long long)consumed, (unsigned long long)k.underrun,
                (unsigned long long)k.resync, (unsigned long long)k.overflow);
}

// Stage 4.5.1a: ring ownership, overflow recovery, no reuse, config limits.
float tagged(std::uint64_t g, std::uint64_t frame) { return float(g * 1024 + frame); }  // Exact below 2^24.
void fillBlock(float* b, std::uint64_t g, std::uint64_t seq, std::size_t P) {
    for (std::size_t i = 0; i < P; ++i) b[i] = tagged(g, seq * P + i);
}

std::atomic<int> seamPhase{0};
void feedGeneration() {
    constexpr std::size_t P = 128;
    const FeedConfig cfg{256, 512};
    {   // Deterministic: the consumer is held between the tag check and the copy
        // of slot 2 while the producer starts generation 2 and pushes seq 2.
        PcmRing ring;
        float b[maxFrames], out[maxFrames];
        REQUIRE(ring.begin(1, P, cfg));
        for (std::uint64_t q = 0; q < 4; ++q) { fillBlock(b, 1, q, P); REQUIRE(ring.push(1, q, b, P) == Push::accepted); }
        Push during{};
        std::thread producer([&] {
            while (seamPhase.load() != 1) std::this_thread::yield();
            REQUIRE(ring.begin(2, P, cfg));
            float c[maxFrames];
            fillBlock(c, 2, 2, P);
            during = ring.push(2, 2, c, P);  // Same slot as the block being read.
            seamPhase = 2;
        });
        feedSeam = [](int point) { if (point == 0 && seamPhase.load() == 0) { seamPhase = 1; while (seamPhase.load() != 2) std::this_thread::yield(); } };
        REQUIRE(ring.take(out, P, cfg) == Take::ready);
        feedSeam = nullptr;
        producer.join();
        REQUIRE(during == Push::pending);  // Before 4.5.1a: accepted, block torn.
        const auto start = ring.lastStart() - 1;
        for (std::size_t i = 0; i < P; ++i) REQUIRE(out[i] == tagged(1, start + i));
        // Next take releases generation 1; generation 2 then fills and plays.
        REQUIRE(ring.take(out, P, cfg) == Take::priming);
        for (std::uint64_t q = 3; q < 6; ++q) { fillBlock(b, 2, q, P); REQUIRE(ring.push(2, q, b, P) != Push::pending); }
        REQUIRE(ring.take(out, P, cfg) == Take::ready);
        for (std::size_t i = 0; i < P; ++i) REQUIRE(out[i] == tagged(2, ring.lastStart() - 1 + i));
        REQUIRE(ring.counters().pending == 1 && ring.counters().resync == 1);
    }
    {   // Free-running: many generation changes against a spinning consumer.
        PcmRing ring;
        std::atomic<bool> done{false};
        std::thread producer([&] {
            float b[maxFrames];  // MSVC: a captured constexpr is not a constant expression.
            for (std::uint64_t g = 1; g < 2000; ++g) {
                REQUIRE(ring.begin(g, P, cfg));
                for (std::uint64_t q = 0; q < 6; ++q) { fillBlock(b, g, q, P); ring.push(g, q, b, P); }
            }
            done = true;
        });
        float out[P];
        std::uint64_t ready = 0;
        while (!done.load()) {
            if (ring.take(out, P, cfg) != Take::ready) continue;
            const auto start = ring.lastStart() - 1;
            const auto g = std::uint64_t(out[0] - float(start)) / 1024;
            for (std::size_t i = 0; i < P; ++i) REQUIRE(out[i] == tagged(g, start + i));
            ++ready;
        }
        producer.join();
        const auto k = ring.counters();
        std::printf("generation_race pending=%llu ready_takes=%llu torn=0\n",
                    (unsigned long long)k.pending, (unsigned long long)ready);
    }
}

void feedOverflow() {
    constexpr std::size_t P = 128;
    const FeedConfig cfg{256, 1024};
    PcmRing ring;
    float b[maxFrames], out[maxFrames];
    REQUIRE(ring.begin(1, P, cfg));
    std::uint64_t seq = 0, end = 0;
    for (; seq < 4; ++seq) { fillBlock(b, 1, seq, P); ring.push(1, seq, b, P); }
    REQUIRE(ring.take(out, P, cfg) == Take::ready);
    end = ring.lastStart() - 1 + P;
    // Consumer stalls for 100 blocks (more than three ring capacities).
    for (int k = 0; k < 100; ++k, ++seq) { fillBlock(b, 1, seq, P); ring.push(1, seq, b, P); }
    const auto resumeAt = seq * P;
    REQUIRE(ring.counters().overflow >= 60);
    int ready = 0, accepted = 0, firstReady = -1;
    for (int k = 0; k < 200; ++k, ++seq) {
        fillBlock(b, 1, seq, P);
        accepted += ring.push(1, seq, b, P) == Push::accepted;
        if (ring.take(out, P, cfg) != Take::ready) continue;
        const auto start = ring.lastStart() - 1;
        REQUIRE(start >= end);                          // Nothing replayed.
        if (firstReady < 0) { firstReady = k; REQUIRE(start + cfg.maxLatencyFrames >= resumeAt); }  // No stale backlog.
        for (std::size_t i = 0; i < P; ++i) REQUIRE(out[i] == tagged(1, start + i));
        end = start + P;
        ++ready;
    }
    // Before 4.5.1a: accepted=0, every later push overflowed.
    REQUIRE(accepted >= 195 && ready >= 190 && firstReady >= 0 && firstReady < 4);
    REQUIRE(ring.counters().resync >= 1);
    std::printf("overflow recovered: accepted=%d/200 ready=%d first_ready=%d resync=%llu\n", accepted, ready,
                firstReady, (unsigned long long)ring.counters().resync);
}

void feedReuse() {
    constexpr std::size_t P = 128;
    const FeedConfig cfg{256, 512};
    float b[maxFrames], out[maxFrames];
    {   // Device restart (same stream) without new data: no replay, wait for prefill.
        PcmRing ring;
        REQUIRE(ring.begin(1, P, cfg));
        std::uint64_t seq = 0, end = 0;
        for (; seq < 4; ++seq) { fillBlock(b, 1, seq, P); ring.push(1, seq, b, P); }
        for (int k = 0; k < 2; ++k) { REQUIRE(ring.take(out, P, cfg) == Take::ready); end = ring.lastStart() - 1 + P; }
        ring.resetConsumer();
        REQUIRE(ring.take(out, P, cfg) == Take::priming);  // Before 4.5.1a: ready at 256, replay.
        fillBlock(b, 1, seq, P); ring.push(1, seq++, b, P);
        REQUIRE(ring.take(out, P, cfg) == Take::priming);  // 128 new frames < prefill.
        fillBlock(b, 1, seq, P); ring.push(1, seq++, b, P);
        REQUIRE(ring.take(out, P, cfg) == Take::ready && ring.lastStart() - 1 == end);
        for (std::size_t i = 0; i < P; ++i) REQUIRE(out[i] == tagged(1, end + i));
    }
    {   // Gap and latency resync only move forward.
        PcmRing ring;
        const FeedConfig wide{256, 1024};
        REQUIRE(ring.begin(1, P, wide));
        std::uint64_t end = 0;
        auto read = [&] {
            const auto t = ring.take(out, P, wide);
            if (t == Take::ready) { REQUIRE(ring.lastStart() - 1 >= end); end = ring.lastStart() - 1 + P; }
            return t;
        };
        for (std::uint64_t q = 0; q < 4; ++q) { fillBlock(b, 1, q, P); ring.push(1, q, b, P); }
        REQUIRE(read() == Take::ready);
        fillBlock(b, 1, 5, P);
        REQUIRE(ring.push(1, 5, b, P) == Push::gap);  // Block 4 never arrives.
        for (std::uint64_t q = 6; q < 9; ++q) { fillBlock(b, 1, q, P); ring.push(1, q, b, P); }
        while (read() == Take::ready) {}
        REQUIRE(ring.counters().missing == 1 && end <= 4 * P);
        for (int k = 0; k < 4; ++k) if (read() == Take::ready) REQUIRE(ring.lastStart() - 1 >= 5 * P);
        for (std::uint64_t q = 9; q < 20; ++q) { fillBlock(b, 1, q, P); ring.push(1, q, b, P); }  // Latency > 1024.
        REQUIRE(read() == Take::ready && ring.counters().resync == 1 && ring.lastStart() - 1 == 20 * P - 256);
    }
    {   // A new generation is a new timeline: reading from frame 0 again is correct.
        PcmRing ring;
        REQUIRE(ring.begin(1, P, cfg));
        for (std::uint64_t q = 0; q < 3; ++q) { fillBlock(b, 1, q, P); ring.push(1, q, b, P); }
        REQUIRE(ring.take(out, P, cfg) == Take::ready);
        REQUIRE(ring.begin(2, P, cfg));
        REQUIRE(ring.take(out, P, cfg) == Take::priming);
        for (std::uint64_t q = 0; q < 3; ++q) { fillBlock(b, 2, q, P); REQUIRE(ring.push(2, q, b, P) == Push::accepted); }
        REQUIRE(ring.take(out, P, cfg) == Take::ready && out[0] == tagged(2, ring.lastStart() - 1));
    }
    std::printf("reuse: restart_waits gap_forward resync_forward generation_new_timeline\n");
}

void feedConfig() {
    PcmRing ring;
    REQUIRE(!ring.begin(1, 128, {0, 512}));             // No prefill.
    REQUIRE(!ring.begin(1, 128, {512, 256}));           // prefill > maxLatency.
    REQUIRE(!ring.begin(1, 128, {256, feedCapacity(128) + 1}));
    REQUIRE(!ring.begin(1, 16, {256, 1024}));           // 1024 > 31 * 16.
    REQUIRE(!ring.begin(1, 0, {256, 512}) && !ring.begin(1, maxFrames + 1, {256, 512}));
    REQUIRE(ring.begin(1, 128, {256, feedCapacity(128)}));
    // RT side: a callback larger than maxLatency, or a config that does not fit
    // the stream, is refused without reading.
    float b[maxFrames]{}, out[maxFrames];
    const FeedConfig cfg{256, 512};
    for (std::uint64_t q = 0; q < 4; ++q) ring.push(1, q, b, 128);
    REQUIRE(ring.take(out, 513, cfg) == Take::invalid);
    REQUIRE(ring.take(out, 0, cfg) == Take::invalid);
    REQUIRE(ring.take(out, 128, {512, 256}) == Take::invalid);
    REQUIRE(ring.take(out, 128, cfg) == Take::ready);
    REQUIRE(ring.counters().rejected == 3);
    // Through the session: refused takes are not-ready sources, output stays locked.
    FeedRig r(128, 512, {256, 384});
    for (int k = 0; k < 6; ++k) { r.produceNext(0); r.produceNext(1); }
    REQUIRE(!r.pump(512).handed && r.last.a == Take::invalid && r.last.b == Take::invalid);
    std::printf("config: invalid_rejected_at_begin rt_take_bounded\n");
}

// Stage 4.5.2: the consumer's first read of a generation races a producer that
// has already passed its claim check. Producer held after the check, before
// its write; consumer held before publishing its claim.
std::atomic<int> claimPhase{0};
void feedClaim() {
    constexpr std::size_t P = 128;
    const FeedConfig cfg{256, 512};
    PcmRing ring;
    float b[maxFrames], out[maxFrames];
    REQUIRE(ring.begin(1, P, cfg));
    for (std::uint64_t q = 0; q < 4; ++q) { fillBlock(b, 1, q, P); REQUIRE(ring.push(1, q, b, P) == Push::accepted); }
    // Nothing has been read: no claim yet, the producer may write anywhere in its window.
    Push pushed{};
    std::thread producer([&] {
        while (claimPhase.load() != 1) std::this_thread::yield();   // Consumer loaded stream_ (generation 1).
        REQUIRE(ring.begin(2, P, cfg));
        float c[maxFrames];
        fillBlock(c, 2, 2, P);
        pushed = ring.push(2, 2, c, P);  // Holds at point 2 until the consumer has decided.
    });
    feedSeam = [](int point) {
        if (point == 1 && claimPhase.load() == 0) {
            claimPhase = 1;
            while (claimPhase.load() != 2) std::this_thread::yield();   // Producer is past its claim check.
        } else if (point == 2 && claimPhase.load() == 1) {
            claimPhase = 2;
            while (claimPhase.load() != 3) std::this_thread::yield();   // Consumer took its decision.
        } else if (point == 0 && claimPhase.load() == 2) {
            claimPhase = 3;   // Without the recheck: let the write land while this slot is read.
            for (int k = 0; k < 2000; ++k) std::this_thread::yield();
        }
    };
    const auto t = ring.take(out, P, cfg);
    if (claimPhase.load() == 2) claimPhase = 3;
    producer.join();
    feedSeam = nullptr;
    REQUIRE(pushed == Push::accepted);  // Claim was empty when the producer checked it.
    // With the recheck the consumer sees generation 2 and reads nothing.
    REQUIRE(t == Take::priming);
    if (t == Take::ready)
        for (std::size_t i = 0; i < P; ++i) REQUIRE(out[i] == tagged(1, ring.lastStart() - 1 + i));
    std::printf("claim_recheck take=priming pushed=accepted\n");
}

// Stage 4.5.2a: reported output state (status only; gates decide output).
void status() {
    Fixture f;
    f.opened();
    f.session.setStallLimit(0);
    REQUIRE(f.session.deliveredRevision() == 0);           // Locked at open.
    f.pump(128);
    REQUIRE(f.session.deliveredRevision() == 0);
    f.recover();
    f.pump(128);
    REQUIRE(f.session.deliveredRevision() == f.session.revision());
    // Stop lands after gate 2 has passed for this block: the block was handed
    // at the old revision, so the status must not read as open at the new one.
    f.session.setHandoffSeam([](void* p) noexcept {
        auto& x = *static_cast<Fixture*>(p);
        REQUIRE(x.session.stop(x.session.authority()));
    }, &f);
    const auto before = f.session.handedOff();
    f.pump(128);
    f.session.setHandoffSeam(nullptr, nullptr);
    REQUIRE(f.session.handedOff() == before + 1);           // Physically handed (driver already has it).
    REQUIRE(f.session.deliveredRevision() != f.session.revision());
    f.pump(128);
    REQUIRE(f.silent(128) && f.session.deliveredRevision() == 0);
    // Callbacks stop: the last delivery goes stale instead of reading as open.
    REQUIRE(f.command(CommandKind::recover).outcome == Outcome::accepted);
    f.pump(128);
    REQUIRE(f.next().outcome == Outcome::applied);
    f.pump(128);
    REQUIRE(f.session.deliveredRevision() == f.session.revision());
    f.us += statusFreshUs + 1;
    REQUIRE(f.session.heartbeat(f.session.authority()));
    REQUIRE(f.session.deliveredRevision() == 0);
    f.pump(128);
    REQUIRE(f.session.deliveredRevision() == f.session.revision());
    // Device fault reported without a further callback.
    f.backend.sink->fault(DeviceFault::disconnected);
    REQUIRE(f.session.deliveredRevision() == 0);
    REQUIRE(f.session.service() == DeviceState::faulted && f.session.deliveredRevision() == 0);
    // Revoke: the revision moves on, the old delivery no longer matches.
    Fixture g;
    g.opened();
    g.recover();
    g.pump(128);
    REQUIRE(g.session.deliveredRevision() == g.session.revision());
    REQUIRE(g.session.revoke(g.session.authority()));
    REQUIRE(g.session.deliveredRevision() != g.session.revision());
    // Owner lease expiry without callbacks: stale by age.
    Fixture h;
    h.opened();
    h.recover();
    h.pump(128);
    h.us += ownerWatchdogUs + 1;
    REQUIRE(h.session.deliveredRevision() == 0);
    std::printf("status: handoff_stop=blocked stale=blocked fault=blocked revoke=blocked lease=blocked\n");
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string_view name(argv[1]);
    if (name == "selection") selection();
    else if (name == "negotiation") negotiation();
    else if (name == "locked") locked();
    else if (name == "levels") levels();
    else if (name == "faults") faults();
    else if (name == "handoff") handoff();
    else if (name == "final_gate") finalGate();
    else if (name == "128") frames(128);
    else if (name == "256") frames(256);
    else if (name == "feed_frames") feedFrames();
    else if (name == "feed_variable") feedVariable();
    else if (name == "feed_underrun") feedUnderrun();
    else if (name == "feed_stale") feedStale();
    else if (name == "feed_restart") feedRestart();
    else if (name == "feed_gates") feedGates();
    else if (name == "feed_silence") feedSilence();
    else if (name == "feed_stall") feedStall();
    else if (name == "feed_threads") feedThreads();
    else if (name == "feed_generation") feedGeneration();
    else if (name == "feed_overflow") feedOverflow();
    else if (name == "feed_reuse") feedReuse();
    else if (name == "feed_config") feedConfig();
    else if (name == "feed_claim") feedClaim();
    else if (name == "status") status();
    else return 2;
}
