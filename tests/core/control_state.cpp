// SPDX-License-Identifier: GPL-3.0-or-later
#include "jamroom/control_client.hpp"
#include "jamroom/engine_control.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>
#include <string_view>
#include <thread>

using namespace jamroom::audio;

namespace {
thread_local bool guarded = false;
thread_local bool useClockTrigger = true;
thread_local std::size_t allocations = 0, releases = 0;

void* allocate(std::size_t bytes) {
    if (guarded) ++allocations;
    if (auto* pointer = std::malloc(bytes ? bytes : 1)) return pointer;
    throw std::bad_alloc{};
}

void release(void* pointer) noexcept {
    if (pointer && guarded) ++releases;
    std::free(pointer);
}
} // namespace

void* operator new(std::size_t bytes) { return allocate(bytes); }
void* operator new[](std::size_t bytes) { return allocate(bytes); }
void operator delete(void* pointer) noexcept { release(pointer); }
void operator delete[](void* pointer) noexcept { release(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { release(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { release(pointer); }

namespace {

#define CHECK(expression) do { if (!(expression)) { \
    std::fprintf(stderr, "%d: %s\n", __LINE__, #expression); std::abort(); \
} } while (false)

struct Clock {
    std::atomic<std::uint64_t> time{100};
    unsigned calls{}, trigger{};
    void (*event)(Clock&) noexcept{};
    void* data{};
    static std::uint64_t read(void* pointer) noexcept {
        auto& clock = *static_cast<Clock*>(pointer);
        if (useClockTrigger && clock.event && ++clock.calls == clock.trigger) clock.event(clock);
        return clock.time.load();
    }
};

struct Fixture {
    Clock clock;
    Workspace workspace;
    AudioCore core;
    EngineControl control{core, {&clock, Clock::read}};
    Authority authority{{1, 1, 1}, 1};
    std::uint64_t id{}, blocks{}, frames{};
    std::array<float, 128> left{}, right{}, input{};
    SourceHandle source{};
    Fixture() {
        CHECK(core.prepare({48000}, {}, workspace, authority.context));
        source = core.registerMono(1.0f);
        CHECK(source.incarnation != 0);
        CHECK(control.bind(authority));
        input.fill(0.2f);
    }
    Command command(CommandKind kind) {
        return {authority, ++id, kind, source, 0.5f, false, true, core.safetyRevision()};
    }
    Result send(CommandKind kind) {
        auto sent = control.submit(command(kind));
        CHECK(sent.outcome == Outcome::accepted && sent.publishedUs >= sent.receivedUs);
        return sent;
    }
    ControlledBlock tick(bool stream = true, bool permission = true) {
        const SourceBlock data{source, input.data(), input.size(), stream};
        auto report = control.process({authority.context, ++blocks, frames, input.size()},
                                      {&data, 1}, {left.data(), right.data(), left.size()}, permission);
        frames += input.size();
        return report;
    }
    Result take() {
        Result result;
        CHECK(control.popResult(result));
        return result;
    }
    void recover() {
        send(CommandKind::recover);
        CHECK(control.canDeliver(tick()));
        CHECK(take().outcome == Outcome::applied);
    }
    void silent() const {
        for (std::size_t index = 0; index < left.size(); ++index) {
            CHECK(left[index] == 0.0f && right[index] == 0.0f);
        }
    }
};

// APR-006: Stop, and the owner's lease running out, at every look at the clock
// while a held block with concealment is made: never sound that may go out.
void fill() {
    for (const bool stop : {true, false}) {
        unsigned silenced = 0;
        for (unsigned trigger = 1; trigger <= 6; ++trigger) {
            Fixture f;
            f.core.setSupplyHold({24000, 10, 480});
            f.recover();
            const SourceBlock data{f.source, f.input.data(), f.input.size(), false, f.input.size()};
            const auto held = [&] {
                const BlockStamp stamp{f.authority.context, ++f.blocks, f.frames, f.input.size()};
                f.frames += f.input.size();
                return f.control.process(stamp, {&data, 1}, {f.left.data(), f.right.data(), f.left.size()}, true, false, {}, {}, {true});
            };
            auto block = held();
            CHECK(block.audio.status == BlockStatus::held && block.audio.filledFrames == 128 && f.left[0] != 0 && f.control.canDeliver(block));
            f.clock.calls = 0;
            f.clock.trigger = trigger;
            f.clock.data = &f.core;
            f.clock.event = stop ? +[](Clock& clock) noexcept { static_cast<AudioCore*>(clock.data)->stopOutput(); }
                                 : +[](Clock& clock) noexcept { clock.time += ownerWatchdogUs; };
            block = held();
            const bool met = f.clock.calls >= trigger;
            f.clock.event = nullptr;
            if (!met) continue;
            CHECK(!f.control.canDeliver(block));
            if (block.audio.status == BlockStatus::locked) {  // after the sound was written
                ++silenced;
                f.silent();
                CHECK(block.audio.filledFrames == 0 && block.audio.outputPeak == 0);
            }
            CHECK(!f.control.canDeliver(held()));
        }
        CHECK(silenced > 0);
    }
}

void timing() {
    for (int offset : {-1, 0, 1}) {
        Fixture f;
        f.recover();
        const auto sent = f.send(CommandKind::gain);
        f.clock.time = sent.deadlineUs + offset;
        CHECK(f.control.canDeliver(f.tick()));
        const auto result = f.take();
        if (offset < 0) {
            CHECK(result.outcome == Outcome::applied && result.appliedUs == sent.deadlineUs - 1);
            CHECK(result.block.number == 2 && result.block.firstFrame == 128 && f.left.back() == 0.1f);
        } else {
            CHECK(result.outcome == Outcome::rejected && result.reason == Reason::expired);
            CHECK(result.block.number == 0 && f.left.back() == 0.2f);
            f.tick();
            CHECK(f.left.back() == 0.2f);
        }
        CHECK(f.control.submit(sent.command).reason == Reason::duplicate);
    }
    Fixture f;
    f.recover();
    auto pan = f.command(CommandKind::pan);
    pan.value = -1.0f;
    auto bad = f.command(CommandKind::gain);
    bad.value = std::numeric_limits<float>::infinity();
    CHECK(f.control.submit(bad).reason == Reason::badValue);
    CHECK(f.control.submit(pan).outcome == Outcome::accepted);
    auto mute = f.command(CommandKind::mute);
    mute.muted = true;
    CHECK(f.control.submit(mute).outcome == Outcome::accepted);
    const auto query = f.send(CommandKind::peers);
    f.tick();
    CHECK(f.take().command.id == pan.id);
    CHECK(f.take().command.id == mute.id);
    const auto snapshot = f.take();
    CHECK(snapshot.command.id == query.command.id && snapshot.mixes[0].muted);
    CHECK(snapshot.mixes[0].pan == -1.0f && snapshot.meters[0].ready);
    CHECK(f.left.back() == 0.0f && f.right.back() == 0.0f);
    f.clock.time = 100 + ownerWatchdogUs - 1;
    CHECK(f.control.heartbeat(f.authority));
    CHECK(f.control.canDeliver(f.tick()));
    f.clock.time = 99 + 2 * ownerWatchdogUs;
    CHECK(!f.control.heartbeat(f.authority));
    CHECK(!f.control.canDeliver(f.tick()));
    f.silent();
}

void capacity() {
    Fixture f;
    f.recover();
    for (std::size_t i = 0; i < commandCapacity; ++i) f.send(CommandKind::gain);
    CHECK(f.control.submit(f.command(CommandKind::gain)).reason == Reason::queueFull);
    auto revision = f.core.safetyRevision();
    CHECK(f.control.stop(f.authority));
    CHECK(f.core.safetyRevision() == revision + 1);
    f.tick();
    f.silent();
    for (std::size_t i = 0; i < commandCapacity; ++i) f.send(CommandKind::pan);
    f.tick();
    CHECK(f.control.submit(f.command(CommandKind::state)).reason == Reason::resultsFull);
    revision = f.core.safetyRevision();
    CHECK(f.control.stop(f.authority) && f.control.stop(f.authority));
    CHECK(f.core.safetyRevision() == revision + 2);
    for (std::size_t i = 0; i < resultCapacity; ++i) CHECK(f.take().outcome == Outcome::applied);
    Result empty;
    CHECK(!f.control.popResult(empty));
    f.recover();
}

void generations() {
    Fixture f;
    const auto current = f.authority;
    auto bad = f.command(CommandKind::gain);
    for (auto authority : std::array<Authority, 4>{{{{2, 1, 1}, 1}, {{1, 2, 1}, 1},
                                                     {{1, 1, 2}, 1}, {{1, 1, 1}, 2}}}) {
        bad.authority = authority;
        CHECK(f.control.submit(bad).reason == Reason::staleAuthority);
        CHECK(!f.control.stop(authority) && !f.control.heartbeat(authority));
    }
    f.recover();
    f.send(CommandKind::gain);
    CHECK(f.control.canDeliver(f.tick()) && f.left.back() == 0.1f);
    CHECK(f.take().outcome == Outcome::applied);
    f.send(CommandKind::gain);
    ++f.authority.owner;
    CHECK(f.control.bind(f.authority));
    CHECK(!f.control.revoke(current));
    f.tick();
    CHECK(f.take().reason == Reason::staleAuthority);
    f.recover();
    CHECK(f.left.back() == 0.2f);
    const auto oldSource = f.source;
    f.send(CommandKind::mute);
    CHECK(f.core.removeSource(oldSource));
    f.source = f.core.registerMono(1.0f);
    CHECK(f.source.slot == oldSource.slot && f.source.incarnation != oldSource.incarnation);
    f.tick();
    CHECK(f.take().reason == Reason::staleSource);
    f.send(CommandKind::recover);
    f.tick(false);
    CHECK(f.take().reason == Reason::streamNotReady);
    f.silent();
    f.send(CommandKind::recover);
    f.tick(true, false);
    CHECK(f.take().reason == Reason::outputUnavailable);
    f.input.fill(0);
    f.recover(); // Valid stream with legitimate silence is ready.
    f.silent();
    CHECK(f.control.revoke(f.authority));
    CHECK(!f.control.bind(f.authority));
    CHECK(!f.control.canDeliver(f.tick()));
}

// Drive a deterministic ordering with two real threads. The clock callback is
// a test rendezvous, invoked after rendering in the final core permission check.
void races() {
    Fixture f;
    f.send(CommandKind::recover);
    CHECK(f.control.stop(f.authority));
    CHECK(!f.control.canDeliver(f.tick()));
    CHECK(f.take().reason == Reason::unsafeRevision);
    f.silent();

    const auto pending = f.send(CommandKind::recover);
    f.clock.time = pending.deadlineUs - 1;
    f.clock.calls = 0;
    f.clock.trigger = 4;
    f.clock.event = [](Clock& clock) noexcept { ++clock.time; };
    CHECK(!f.control.canDeliver(f.tick()));
    f.clock.event = nullptr;
    CHECK(f.take().reason == Reason::expired);
    f.silent();

    f.recover();
    std::atomic<unsigned> phase{0};
    f.clock.calls = 0;
    f.clock.trigger = 3; // No queued commands: before mix, after mix, after PCM write.
    f.clock.data = &phase;
    f.clock.event = [](Clock& clock) noexcept {
        auto& step = *static_cast<std::atomic<unsigned>*>(clock.data);
        step.store(1);
        while (step.load() != 2) std::this_thread::yield();
    };
    ControlledBlock rendered;
    std::thread renderer([&] { rendered = f.tick(); });
    while (phase.load() != 1) std::this_thread::yield();
    useClockTrigger = false;
    CHECK(f.control.stop(f.authority));
    useClockTrigger = true;
    phase.store(2);
    renderer.join();
    f.clock.event = nullptr;
    CHECK(!f.control.canDeliver(rendered));
    f.silent();

    ++f.authority.owner;
    CHECK(f.control.bind(f.authority));
    f.recover();
    const auto pcm = f.tick();
    CHECK(f.control.canDeliver(pcm) && f.left.back() > 0.0f);
    CHECK(f.control.stop(f.authority));
    std::array<float, 128> mockDevice{};
    if (f.control.canDeliver(pcm)) mockDevice = f.left;
    CHECK(std::all_of(mockDevice.begin(), mockDevice.end(), [](float sample) { return sample == 0; }));
}

void loss() {
    Fixture f;
    ControlClient client;
    const ControlClient::Generation generation{1, 1};
    CHECK(client.bind(generation, 0));
    const auto initial = client.begin_snapshot();
    CHECK(initial && client.accept_snapshot(generation, *initial, ControlClient::SnapshotPart::state));
    CHECK(client.accept_snapshot(generation, *initial, ControlClient::SnapshotPart::peers));
    const auto clientId = client.request(0, 0, 500, true);
    CHECK(clientId && client.mark_sent(*clientId, 0));
    const auto recovery = f.send(CommandKind::recover);
    CHECK(client.acknowledge(generation, 0, *clientId, ControlClient::Result::accepted, 1));
    const auto pending = f.tick();
    CHECK(f.take().command.id == recovery.command.id && f.control.canDeliver(pending));
    CHECK(client.expire(500));
    CHECK(client.result(*clientId) == ControlClient::Result::apply_unknown);
    CHECK(client.take_fail_closed_action() && f.control.revoke(f.authority));
    CHECK(!f.control.canDeliver(pending));
    f.tick();
    f.silent();
    CHECK(client.disconnect(501));
    CHECK(client.take_fail_closed_action());
    CHECK(client.bind({2, 1}, 502));
    const auto snapshot = client.begin_snapshot();
    CHECK(snapshot && client.accept_snapshot({2, 1}, *snapshot, ControlClient::SnapshotPart::state));
    CHECK(client.accept_snapshot({2, 1}, *snapshot, ControlClient::SnapshotPart::peers));
    CHECK(client.result(*clientId) == ControlClient::Result::reconciled);
    ++f.authority.owner;
    CHECK(f.control.bind(f.authority));
    f.send(CommandKind::gain);
    f.tick();
    f.silent();
    CHECK(f.take().outcome == Outcome::applied);

    const auto disconnectRecovery = client.request(0, 502, 500, true);
    CHECK(disconnectRecovery && client.mark_sent(*disconnectRecovery, 502));
    f.send(CommandKind::recover);
    CHECK(client.disconnect(503));
    CHECK(client.result(*disconnectRecovery) == ControlClient::Result::connection_lost);
    CHECK(client.take_fail_closed_action() && f.control.revoke(f.authority));
    f.tick();
    f.silent();
    CHECK(f.take().reason == Reason::staleAuthority);
}

void handoff() {
    Fixture f;
    constexpr std::uint64_t count = 512;
    std::atomic<bool> done{false};
    std::thread consumer([&] {
        while (!done.load(std::memory_order_acquire)) f.tick();
    });
    std::uint64_t sent = 0, received = 0;
    while (received < count) {
        if (sent < count) {
            auto command = f.command(CommandKind::pan);
            command.id = sent + 1;
            const auto result = f.control.submit(command);
            if (result.outcome == Outcome::accepted) ++sent;
            else CHECK(result.reason == Reason::queueFull || result.reason == Reason::resultsFull);
        }
        Result result;
        if (f.control.popResult(result)) {
            CHECK(result.command.id == ++received);
            CHECK(result.outcome == Outcome::applied && result.block.number != 0);
        }
        std::this_thread::yield();
    }
    done.store(true, std::memory_order_release);
    consumer.join();
}

void workload(bool benchmark) {
    Fixture f;
    std::array<SourceBlock, maxSources> sources{};
    std::array<float, maxFrames> input{}, left{}, right{};
    input.fill(0.01f);
    for (auto& source : sources) {
        source = {f.source, input.data(), input.size(), true};
        f.source = f.core.registerMono(0.707f);
    }
    f.send(CommandKind::recover);
    std::array<double, 2000> durations{};
    using Timer = std::chrono::steady_clock;
    for (std::size_t index = 0; index < durations.size(); ++index) {
        const std::size_t queries = index == 0 ? commandCapacity - 1 : commandCapacity;
        for (std::size_t query = 0; query < queries; ++query) f.send(CommandKind::peers);
        const BlockStamp stamp{f.authority.context, index + 1, index * maxFrames, maxFrames};
        const auto begin = Timer::now();
        guarded = true;
        const auto block = f.control.process(stamp, {sources.data(), sources.size()},
                                             {left.data(), right.data(), left.size()}, true);
        CHECK(f.control.canDeliver(block));
        guarded = false;
        durations[index] = std::chrono::duration<double, std::micro>(Timer::now() - begin).count();
        for (std::size_t query = 0; query < commandCapacity; ++query)
            CHECK(f.take().outcome == Outcome::applied);
    }
    CHECK(allocations == 0 && releases == 0);
    if (benchmark) {
        std::sort(durations.begin(), durations.end());
        std::printf("32 sources x 1024 frames, 8 commands/block, 2000 blocks, us: p50 %.2f p95 %.2f p99 %.2f max %.2f\n",
                    durations[999], durations[1899], durations[1979], durations.back());
    }
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 2);
    const std::string_view name = argv[1];
    if (name == "fill") fill();
    else if (name == "timing") timing();
    else if (name == "capacity") capacity();
    else if (name == "generations") generations();
    else if (name == "races") races();
    else if (name == "loss") loss();
    else if (name == "handoff") handoff();
    else if (name == "allocation" || name == "benchmark") workload(name == "benchmark");
    else CHECK(false);
}
