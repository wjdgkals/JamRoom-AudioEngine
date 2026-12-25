// SPDX-License-Identifier: GPL-3.0-or-later
#include "VirtualDevice.hpp"
#include "signal.hpp"

#include <cstdio>
#include <cstdlib>
#include <string_view>

using namespace jamroom::audio;
using namespace jamroom::audio::windows_lab;

namespace {
#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::abort(); } } while (false)

struct Fixture {
    std::uint64_t us{100}, id{}, number{}, pos{};
    static std::uint64_t now(void* ptr) noexcept { return *static_cast<std::uint64_t*>(ptr); }
    VirtualDevice device{{&us, now}};
    Packet input;
    Output output;
    Fixture() { REQUIRE(device.open(48000, 256)); }

    Packet& next(std::size_t n = 128) {
        input.stamp = {device.authority().context, ++number, pos, n};
        input.deadlineUs = us + (n * 1000000) / 48000;
        input.planes[0].fill(.125f);
        input.planes[1].fill(.25f);
        input.ready[0] = input.ready[1] = true;
        pos += n;
        return input;
    }
    void request(CommandKind kind, SourceHandle source = {}, float value = 0) {
        Command cmd{device.authority(), ++id, kind, source, value};
        if (kind == CommandKind::recover) {
            cmd.explicitRecovery = true;
            cmd.safetyRevision = device.revision();
        }
        REQUIRE(device.submit(cmd).outcome == Outcome::accepted);
    }
    Result read(Outcome expected = Outcome::applied) {
        Result r;
        REQUIRE(device.poll(r) && r.outcome == expected);
        return r;
    }
    Receipt render(const Packet& p, Delivery expected, VirtualDevice::Boundary hook = nullptr) {
        output.left.fill(1);
        output.right.fill(-1);
        const auto receipt = device.callback(p, output, hook, this);
        REQUIRE(receipt.delivery == expected);
        const auto firstZero = expected == Delivery::submitted ? p.stamp.frames : 0;
        for (std::size_t i = firstZero; i < maxFrames; ++i)
            REQUIRE(output.left[i] == 0 && output.right[i] == 0);
        return receipt;
    }
    void recover() {
        request(CommandKind::recover);
        render(next(), Delivery::submitted);
        REQUIRE(read().block.number == number);
        REQUIRE(output.left[127] == .375f && output.right[127] == .375f);
    }
};

// Reuse the Windows probe's precomputed, bounded sources outside the callback.
void continuity(std::size_t fixed) {
    Fixture f;
    lab::Signal signal(48000);
    REQUIRE(signal.arm());
    f.request(CommandKind::pan, f.device.sourceA(), -1.f);
    f.request(CommandKind::pan, f.device.sourceB(), 1.f);
    f.request(CommandKind::recover);
    constexpr std::size_t variable[] = {128, 256, 1, 63, 192, 127, 17, 240};
    std::size_t checked = 0, nonzero = 0;
    for (std::size_t k = 0; k < 256; ++k) {
        const auto n = fixed ? fixed : variable[k % 8];
        auto& p = f.next(n);
        float* planes[]{p.planes[0].data(), p.planes[1].data()};
        signal.render(planes, 2, static_cast<int>(n));
        const auto original = p;
        REQUIRE(f.device.heartbeat(f.device.authority()));
        f.render(p, Delivery::submitted);
        if (!k) for (int j = 0; j < 3; ++j) REQUIRE(f.read().block.number == 1);
        REQUIRE(original.planes[0] == p.planes[0] && original.planes[1] == p.planes[1]);
        for (std::size_t i = 0; i < n; ++i, ++checked) {
            // The first block's ramp is inside the probe's silent pre-roll.
            REQUIRE(f.output.left[i] == lab::synthetic(997, checked, 48000));
            REQUIRE(f.output.right[i] == lab::synthetic(1601, checked, 48000));
            if (f.output.left[i] != 0 && f.output.right[i] != 0) ++nonzero;
        }
        f.us = 100 + checked * 1000000ULL / 48000;
    }
    REQUIRE(checked == signal.rendered() && nonzero > 12000);
    std::printf("frames=%zu nonzero_pairs=%zu\n", checked, nonzero);
}

void timeline() {
    Fixture f;
    f.recover();
    const auto original = f.input;
    REQUIRE(f.render(original, Delivery::silent).render == BlockStatus::timelineDiscontinuity);
    f.render(f.next(256), Delivery::silent);
    f.recover();
    f.next(256); // skip one callback
    REQUIRE(f.render(f.next(63), Delivery::silent).render == BlockStatus::timelineDiscontinuity);
    f.render(f.next(), Delivery::silent);
    f.recover();
    auto overlap = f.next();
    --overlap.stamp.firstFrame;
    REQUIRE(f.render(overlap, Delivery::silent).render == BlockStatus::timelineDiscontinuity);
    f.render(original, Delivery::silent);
}

void lifecycle() {
    Fixture f;
    const auto firstOwner = f.device.authority();
    const auto oldSource = f.device.sourceA();
    f.recover();
    auto old = f.input;
    f.request(CommandKind::recover); // still queued when the device goes away
    f.device.close();
    f.device.close();
    f.render(old, Delivery::closed);
    REQUIRE(!f.device.open(0, 128) && !f.device.open(48000, maxFrames + 1));
    REQUIRE(!f.device.open(48000, 128, 1));
    f.render(old, Delivery::closed);
    REQUIRE(f.device.open(44100, 128));
    REQUIRE(f.device.authority().context.format != firstOwner.context.format);
    REQUIRE(!f.device.stop(firstOwner));
    REQUIRE(f.render(old, Delivery::invalid).render == BlockStatus::staleContext);
    f.number = f.pos = 0;
    f.render(f.next(), Delivery::silent);
    REQUIRE(f.read(Outcome::rejected).reason == Reason::staleAuthority);
    f.request(CommandKind::gain, oldSource, .5f);
    f.render(f.next(), Delivery::silent);
    REQUIRE(f.read(Outcome::rejected).reason == Reason::staleSource);
    f.recover();
    f.render(f.next(256), Delivery::invalid);
    REQUIRE(f.device.open(48000, 256));
    f.number = f.pos = 0;
    f.render(f.next(256), Delivery::silent);
    f.recover();
    REQUIRE(!f.device.open(192001, 128));
    f.render(old, Delivery::closed);
}

void timing() {
    Fixture f;
    f.recover();
    auto& late = f.next();
    f.us = late.deadlineUs;
    f.render(late, Delivery::missedDeadline);
    late.deadlineUs += 5000;
    REQUIRE(f.render(late, Delivery::silent).render == BlockStatus::timelineDiscontinuity);
    f.render(f.next(), Delivery::silent);
    f.recover();
    auto receipt = f.render(f.next(), Delivery::missedDeadline, [](void* p) noexcept {
        auto& x = *static_cast<Fixture*>(p);
        x.us = x.input.deadlineUs + 1;
    });
    REQUIRE(receipt.render == BlockStatus::rendered);
    f.render(f.next(), Delivery::silent);
    f.recover();
    auto& almost = f.next();
    f.us = almost.deadlineUs - 1;
    f.render(almost, Delivery::submitted);
}

void safety() {
    Fixture f;
    f.render(f.next(), Delivery::silent);
    f.recover();
    auto receipt = f.render(f.next(), Delivery::revoked, [](void* p) noexcept {
        auto& device = static_cast<Fixture*>(p)->device;
        REQUIRE(device.stop(device.authority()));
    });
    REQUIRE(receipt.render == BlockStatus::rendered);
    f.request(CommandKind::recover);
    REQUIRE(f.device.stop(f.device.authority()));
    f.render(f.next(), Delivery::silent);
    REQUIRE(f.read(Outcome::rejected).reason == Reason::unsafeRevision);
    f.request(CommandKind::gain, f.device.sourceA(), 1.f);
    f.render(f.next(), Delivery::silent);
    f.read();
    f.recover();
    auto& loud = f.next();
    loud.planes[0].fill(1); loud.planes[1].fill(1);
    f.render(loud, Delivery::submitted);
    REQUIRE(f.output.left[0] == outputCeiling && outputCeiling == .5f);
    auto& missing = f.next();
    missing.ready[0] = missing.ready[1] = false;
    REQUIRE(f.render(missing, Delivery::silent).render == BlockStatus::noReadySources);
    f.render(f.next(), Delivery::silent);
    f.recover();
    auto& lease = f.next();
    lease.deadlineUs = f.us + ownerWatchdogUs + 1;
    f.render(lease, Delivery::revoked, [](void* p) noexcept {
        static_cast<Fixture*>(p)->us += ownerWatchdogUs;
    });
    REQUIRE(!f.device.heartbeat(f.device.authority()));
    f.render(f.next(), Delivery::silent);
}

// APR-002: every other reason to lock wins over a hold, and stays locked.
void hold() {
    Fixture f;
    f.device.setSupplyHold(1000, 10);  // clamped to 500 ms
    REQUIRE(f.device.open(48000, 256));
    f.number = f.pos = f.id = 0;
    const auto out = [&]() -> Packet& {
        auto& p = f.next();
        p.ready[0] = p.ready[1] = false;
        p.supplyOut = true;
        return p;
    };
    const auto held = [&] {
        REQUIRE(f.render(out(), Delivery::submitted).render == BlockStatus::held);
        for (std::size_t i = 0; i < 128; ++i) REQUIRE(f.output.left[i] == 0 && f.output.right[i] == 0);
    };
    const auto locked = [&] {  // the supply is back, the output is not
        f.input.supplyOut = false;
        REQUIRE(f.render(f.next(), Delivery::silent).render == BlockStatus::locked);
    };
    const auto again = [&] { f.input.supplyOut = false; REQUIRE(f.device.heartbeat(f.device.authority())); f.recover(); };
    again();
    held();
    f.input.supplyOut = false;
    REQUIRE(f.render(f.next(), Delivery::submitted).render == BlockStatus::rendered);
    // Late block, and a deadline that passes during the held block.
    held();
    auto& late = out();
    late.deadlineUs = f.us;
    f.render(late, Delivery::missedDeadline);
    locked();
    again();
    held();
    f.render(out(), Delivery::missedDeadline, [](void* p) noexcept { static_cast<Fixture*>(p)->us += 1000000 * 128 / 48000 + 1; });
    locked();
    // Stop during a held block, and between held blocks.
    again();
    held();
    f.render(out(), Delivery::revoked, [](void* p) noexcept {
        auto& x = *static_cast<Fixture*>(p);
        x.device.stop(x.device.authority());
    });
    locked();
    again();
    held();
    REQUIRE(f.device.stop(f.device.authority()));
    REQUIRE(f.render(out(), Delivery::silent).render == BlockStatus::noReadySources);
    locked();
    // 500 ms at 48 kHz: 187 blocks of 128 fit (23936 of 24000 frames), then it locks.
    again();
    for (int i = 0; i < 187; ++i) held();
    REQUIRE(f.render(out(), Delivery::silent).render == BlockStatus::noReadySources);
    locked();
    // Recover while held (no stream) is refused and the hold goes on; Recover
    // while playing does not give the budget back.
    again();
    for (int i = 0; i < 100; ++i) held();
    f.request(CommandKind::recover);
    held();
    REQUIRE(f.read(Outcome::rejected).reason == Reason::streamNotReady);
    f.input.supplyOut = false;
    f.request(CommandKind::recover);
    f.render(f.next(), Delivery::submitted);
    f.read();
    for (int i = 0; i < 86; ++i) held();
    REQUIRE(f.render(out(), Delivery::silent).render == BlockStatus::noReadySources);
    locked();
    // Owner lease runs out while held.
    again();
    held();
    f.us += ownerWatchdogUs;
    f.render(out(), Delivery::silent);
    REQUIRE(!f.device.heartbeat(f.device.authority()));
    f.input.supplyOut = false;
    f.render(f.next(), Delivery::silent);
}

// APR-006: concealment in the held output, 10 ms per outage, and what ends it.
void fill() {
    Fixture f;
    f.device.setSupplyHold(500, 10, 1000);  // clamped to 10 ms
    REQUIRE(f.device.open(48000, 256));
    f.number = f.pos = f.id = 0;
    const auto out = [&]() -> Packet& {
        auto& p = f.next();
        p.ready[0] = p.ready[1] = false;
        p.supplyOut = true;
        p.planes[0].fill(0.25f);
        p.fill[0] = 128;
        return p;
    };
    const auto held = [&](std::size_t sounding) {
        REQUIRE(f.render(out(), Delivery::submitted).render == BlockStatus::held);
        REQUIRE(f.device.filledFrames() == sounding);
        for (std::size_t i = 0; i < 128; ++i) REQUIRE((f.output.left[i] != 0) == (i < sounding) && std::fabs(f.output.left[i]) <= 0.5f);
    };
    const auto silent = [&] { for (std::size_t i = 0; i < 256; ++i) REQUIRE(f.output.left[i] == 0 && f.output.right[i] == 0); };
    const auto on = [&]() -> Packet& {
        f.input.supplyOut = false;
        f.input.fill = {};
        auto& p = f.next();
        return p;
    };
    const auto locked = [&] { REQUIRE(f.render(on(), Delivery::silent).render == BlockStatus::locked); silent(); };
    const auto again = [&] { f.input.supplyOut = false; f.input.fill = {}; REQUIRE(f.device.heartbeat(f.device.authority())); f.recover(); };
    // 480 frames = 3.75 blocks, then silence, and 187 blocks in all as without it.
    again();
    for (int i = 0; i < 187; ++i) held(i < 3 ? 128 : i == 3 ? 96 : 0);
    REQUIRE(f.render(out(), Delivery::silent).render == BlockStatus::noReadySources);
    silent();
    locked();
    // Every outage has its own 10 ms, out of the one budget.
    again();
    int blocks = 0;
    for (; blocks < 1000; ++blocks) {
        const auto r = f.device.callback(out(), f.output);
        if (r.render != BlockStatus::held) break;
        REQUIRE(f.device.filledFrames() == 128);
        REQUIRE(f.render(on(), Delivery::submitted).render == BlockStatus::rendered);
    }
    REQUIRE(blocks == 208);  // 24000 frames, 128 used and 12.8 given back each time
    silent();
    locked();
    // A deadline missed before and during such a block, Stop during it and between two.
    for (int how = 0; how < 5; ++how) {
        again();
        held(128);
        if (how == 0) {
            auto& late = out();
            late.deadlineUs = f.us;
            f.render(late, Delivery::missedDeadline);
        } else if (how == 1) {
            f.render(out(), Delivery::missedDeadline, [](void* p) noexcept { static_cast<Fixture*>(p)->us += 1000000 * 128 / 48000 + 1; });
        } else if (how == 2) {
            f.render(out(), Delivery::revoked, [](void* p) noexcept { auto& x = *static_cast<Fixture*>(p); x.device.stop(x.device.authority()); });
        } else if (how == 3) {
            REQUIRE(f.device.stop(f.device.authority()));
            REQUIRE(f.render(out(), Delivery::silent).render == BlockStatus::noReadySources);
        } else {
            f.device.lockOutput();
            REQUIRE(f.render(out(), Delivery::silent).render == BlockStatus::noReadySources);
        }
        silent();
        f.render(out(), Delivery::silent);  // and it stays so
        silent();
        locked();
    }
    // The owner's lease runs out.
    again();
    held(128);
    f.us += ownerWatchdogUs;
    f.render(out(), Delivery::silent);
    silent();
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string_view name(argv[1]);
    if (name == "128") continuity(128);
    else if (name == "256") continuity(256);
    else if (name == "variable") continuity(0);
    else if (name == "timeline") timeline();
    else if (name == "lifecycle") lifecycle();
    else if (name == "timing") timing();
    else if (name == "safety") safety();
    else if (name == "hold") hold();
    else if (name == "fill") fill();
    else return 2;
}
