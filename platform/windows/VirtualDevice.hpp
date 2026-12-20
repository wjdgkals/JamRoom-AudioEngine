// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "jamroom/engine_control.hpp"
#include <limits>

namespace jamroom::audio::windows_lab {

// The producer stamps the packet when it creates PCM, not on delivery.
// Two independent mono sources and one stereo destination, all caller-owned.
using Plane = std::array<float, maxFrames>;
struct Packet {
    BlockStamp stamp{};
    std::uint64_t deadlineUs{};
    Plane a{}, b{};
    bool readyA{true}, readyB{true};
    // Stage 4.5.4c: the participant whose PCM is in a/b (0: unknown, no change).
    std::uint64_t whoA{}, whoB{};
};

struct Output {
    Plane left{}, right{};
};

enum class Delivery { submitted, closed, invalid, missedDeadline, silent, revoked };
struct Receipt {
    Delivery delivery{};
    BlockStatus render{BlockStatus::unprepared};
};

// One serialized owner, one non-reentrant callback. Open/close only after
// joining the callback. The mock device consumes Output only on return.
class VirtualDevice {
public:
    explicit VirtualDevice(MonotonicClock clock) noexcept : clock_(clock), control_(core_, clock) {}

    bool open(unsigned rate, std::size_t capacity, unsigned channels = 2) noexcept {
        close();
        if (!clock_.now || channels != 2 || generation_ == std::numeric_limits<std::uint64_t>::max())
            return false;
        const Context context{1, 1, ++generation_};
        if (!core_.prepare({rate}, {2, capacity}, workspace_, context)) return false;
        a_ = core_.registerMono(1.0f);
        b_ = core_.registerMono(1.0f);
        publish();
        who_[0] = who_[1] = 0;
        const Authority next{context, generation_};
        if (!a_.incarnation || !b_.incarnation || !control_.bind(next)) {
            core_.shutdown();
            return false;
        }
        authority_ = next;
        capacity_ = capacity;
        first_ = true;
        return true;
    }

    void close() noexcept {
        if (authority_.owner) control_.revoke(authority_);
        core_.shutdown();
        authority_ = {};
        a_ = b_ = {};
        publish();
        capacity_ = 0;
        last_ = {};
    }

    Authority authority() const noexcept { return authority_; }
    // Owner thread. Stage 4.5.4c: the callback re-registers a source when its
    // participant changes, so the handles are published atomically.
    SourceHandle sourceA() const noexcept { return unpack(pubA_.load(std::memory_order_acquire)); }
    SourceHandle sourceB() const noexcept { return unpack(pubB_.load(std::memory_order_acquire)); }
    std::uint64_t renewals(int s) const noexcept { return renewals_[s & 1].load(std::memory_order_relaxed); }
    std::uint64_t revision() const noexcept { return core_.safetyRevision(); }
    Result submit(const Command& request) noexcept { return control_.submit(request); }
    Result submitAt(const Command& request, std::uint64_t received) noexcept { return control_.submitAt(request, received); }
    bool poll(Result& result) noexcept { return control_.popResult(result); }
    bool heartbeat(Authority caller) noexcept { return control_.heartbeat(caller); }
    bool stop(Authority caller) noexcept { return control_.stop(caller); }
    bool revoke(Authority caller) noexcept { return control_.revoke(caller); }

    // Stage 4.4.2: repeat the same last check later in this callback, for a
    // host adapter that copies into driver memory after callback() returns.
    [[nodiscard]] bool stillDeliverable() const noexcept { return control_.canDeliver(last_); }
    void lockOutput() noexcept { core_.stopOutput(); }
    // Callback thread: safety revision of the block the last checks were made
    // on (not the core's current revision, which a Stop may have moved since).
    std::uint64_t checkedRevision() const noexcept { return last_.audio.safetyRevision; }

    // Test seam: inject owner Stop or advance the clock after render. Never
    // expose a separately reusable submission token or device-side PCM cache.
    using Boundary = void (*)(void*) noexcept;
    [[nodiscard]] Receipt callback(const Packet& packet, Output& out,
                                   Boundary beforeSubmit = nullptr, void* data = nullptr) noexcept {
        out = {};
        last_ = {};
        if (!authority_.owner) return {Delivery::closed};
        const auto stamp = packet.stamp;
        const auto n = stamp.frames;
        if (!n || n > capacity_ || (first_ && (stamp.number != 1 || stamp.firstFrame != 0))) {
            core_.stopOutput();
            return {Delivery::invalid};
        }
        const auto ctx = authority_.context;
        if (stamp.context.engine != ctx.engine || stamp.context.session != ctx.session ||
            stamp.context.format != ctx.format) {
            core_.stopOutput();
            return {Delivery::invalid, BlockStatus::staleContext};
        }
        first_ = false;
        // Stage 4.5.4c: another participant's PCM in a slot gets a new core
        // source (default mix: gain 1, centre, unmuted; ramps from silence).
        // The previous participant's gain/pan/mute are not inherited, and a
        // command still aimed at the previous source is refused (staleSource)
        // instead of reaching the new participant. Before control_.process,
        // so no command of this callback can apply to the wrong source.
        renew(0, packet.whoA);
        renew(1, packet.whoB);
        const SourceBlock sources[]{{a_, packet.a.data(), n, packet.readyA},
                                    {b_, packet.b.data(), n, packet.readyB}};
        // A late packet must still consume its block number. Retrying with
        // a fresh deadline may never resubmit its PCM.
        const bool onTime = clock_.now(clock_.data) < packet.deadlineUs;
        const auto block = control_.process(stamp, {sources, 2},
            {out.left.data(), out.right.data(), n}, onTime, packet.readyA || packet.readyB);
        last_ = block;
        const auto status = block.audio.status;
        if (beforeSubmit) beforeSubmit(data);
        if (!onTime || clock_.now(clock_.data) >= packet.deadlineUs) {
            core_.stopOutput();
            out = {};
            return {Delivery::missedDeadline, status};
        }
        // No PCM copy, hook or queue between this check and mock handoff.
        if (!control_.canDeliver(block)) {
            out = {};
            return {status == BlockStatus::rendered ? Delivery::revoked : Delivery::silent, status};
        }
        return {Delivery::submitted, status};
    }

private:
    static std::uint64_t pack(SourceHandle h) noexcept { return h.incarnation << 6 | (h.slot & 63u); }
    static SourceHandle unpack(std::uint64_t v) noexcept { return v ? SourceHandle{v & 63u, v >> 6} : SourceHandle{}; }
    void publish() noexcept {
        pubA_.store(a_.incarnation ? pack(a_) : 0, std::memory_order_release);
        pubB_.store(b_.incarnation ? pack(b_) : 0, std::memory_order_release);
    }
    // Callback thread (between process calls: the core's consumer).
    void renew(int s, std::uint64_t who) noexcept {
        if (!who) return;
        auto& last = who_[s];
        if (last == who) return;
        const bool first = last == 0;
        last = who;
        if (first) return;  // the slot's first participant keeps the opening source
        SourceHandle& h = s ? b_ : a_;
        const auto other = s ? a_ : b_;
        // The other source stays registered, so removing this one never
        // closes the output; the new one takes the freed core slot.
        if (!other.incarnation || !core_.removeSource(h)) return;
        const auto fresh = core_.registerMono(1.0f);
        if (!fresh.incarnation) { core_.stopOutput(); h = {}; publish(); return; }
        h = fresh;
        publish();
        renewals_[s].fetch_add(1, std::memory_order_relaxed);
    }
    std::atomic<std::uint64_t> pubA_{0}, pubB_{0};
    std::atomic<std::uint64_t> renewals_[2]{};
    std::uint64_t who_[2]{};
    MonotonicClock clock_;
    Workspace workspace_;
    AudioCore core_;
    EngineControl control_;
    Authority authority_{};
    ControlledBlock last_{};
    SourceHandle a_{}, b_{};
    std::uint64_t generation_{};
    std::size_t capacity_{};
    bool first_{true};
};
} // namespace jamroom::audio::windows_lab
