// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "jamroom/engine_control.hpp"
#include <limits>

namespace jamroom::audio::windows_lab {

// The producer stamps the packet when it creates PCM, not on delivery.
// Independent sources (mono; BL-015: or stereo) and one stereo destination, all caller-owned.
// Stage 4.5.5d: a fixed number of source slots (was two: a, b). The device
// layer capacity (8) is separate from the Audio Core capacity (maxSources,
// 32); neither is a claim about how many participants play in real time.
inline constexpr std::size_t packetSources = 8;
static_assert(packetSources + 1 <= maxSources);
using Plane = std::array<float, maxFrames>;
template <class T, T v> constexpr std::array<T, packetSources> filled() noexcept {
    std::array<T, packetSources> a{};
    for (auto& x : a) x = v;
    return a;
}
struct Packet {
    BlockStamp stamp{};
    std::uint64_t deadlineUs{};
    std::array<Plane, packetSources> planes{};
    std::array<bool, packetSources> ready = filled<bool, true>();
    // BL-015: slots whose sound in this callback is stereo: `planes` is the
    // left side, `right` the right one. Else `right` is not read.
    std::array<Plane, packetSources> right{};
    std::array<bool, packetSources> stereo{};
    // APR-002: no slot is ready, and one that has played is only briefly out
    // (its participant is still there). False: no ready slot locks at once.
    bool supplyOut{};
    // APR-006: the frames at the start of a slot that is not ready which carry
    // concealment (SourceBlock::filled), and OutputControl's outBefore, out, lost.
    std::array<std::size_t, packetSources> fill{};
    std::uint32_t outBefore{}, out{}, lost{};
    // Stage 4.5.4c: the participant whose PCM is in a slot (0: unknown, no change).
    std::array<std::uint64_t, packetSources> who{};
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

    // APR-002: owner, before open(). 0 = off (default); at most maxSupplyHoldMs.
    static constexpr unsigned maxSupplyHoldMs = 500;
    // fillMs (APR-006): concealment at the start of an outage; at most maxSupplyFillMs.
    static constexpr unsigned maxSupplyFillMs = 10;
    void setSupplyHold(unsigned ms, unsigned refill, unsigned fillMs = 0) noexcept {
        fillMs_ = fillMs < maxSupplyFillMs ? fillMs : maxSupplyFillMs;
        holdMs_ = ms < maxSupplyHoldMs ? ms : maxSupplyHoldMs;
        holdRefill_ = refill > 5 ? refill : 5;  // held at most about 1/6 of the time in the long run
    }
    // BL-049, before open: OutputLimiter. Default off.
    void setLimiter(bool on) noexcept { core_.setLimiter(on); }
    // Stage 4.5.5d: `sources` mono sources (1..packetSources; was always 2).
    // The core gets one spare slot, so a sole source can be replaced without
    // emptying the core (which would lock output).
    bool open(unsigned rate, std::size_t capacity, unsigned channels = 2, std::size_t sources = 2) noexcept {
        close();
        if (!clock_.now || channels != 2 || sources == 0 || sources > packetSources ||
            generation_ == std::numeric_limits<std::uint64_t>::max())
            return false;
        const Context context{1, 1, ++generation_};
        if (!core_.prepare({rate}, {sources + 1, capacity}, workspace_, context)) return false;
        core_.setSupplyHold({std::uint32_t(std::uint64_t(rate) * holdMs_ / 1000), holdRefill_,
                             std::uint32_t(std::uint64_t(rate) * fillMs_ / 1000)});
        bool ok = true;
        for (std::size_t i = 0; i < sources; ++i) {
            h_[i] = core_.registerMono(1.0f);
            ok &= h_[i].incarnation != 0;
            who_[i] = 0;
        }
        sources_ = sources;
        publish();
        const Authority next{context, generation_};
        if (!ok || !control_.bind(next)) {
            core_.shutdown();
            h_ = {};
            sources_ = 0;
            publish();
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
        h_ = {};
        sources_ = 0;
        publish();
        capacity_ = 0;
        last_ = {};
    }

    Authority authority() const noexcept { return authority_; }
    // Owner thread. Stage 4.5.4c: the callback re-registers a source when its
    // participant changes, so the handles are published atomically.
    SourceHandle source(std::size_t s) const noexcept {
        return s < packetSources ? unpack(pub_[s].load(std::memory_order_acquire)) : SourceHandle{};
    }
    SourceHandle sourceA() const noexcept { return source(0); }
    SourceHandle sourceB() const noexcept { return source(1); }
    // Stage 4.5.5d: the participant the published source belongs to (0: the
    // slot's opening source, no participant seen yet). Owner thread.
    std::uint64_t whoOf(std::size_t s) const noexcept {
        return s < packetSources ? pubWho_[s].load(std::memory_order_acquire) : 0;
    }
    std::size_t sources() const noexcept { return sources_; }
    std::uint64_t renewals(std::size_t s) const noexcept {
        return s < packetSources ? renewals_[s].load(std::memory_order_relaxed) : 0;
    }
    std::uint64_t revision() const noexcept { return core_.safetyRevision(); }
    Result submit(const Command& request) noexcept { return control_.submit(request); }
    Result submitAt(const Command& request, std::uint64_t received) noexcept { return control_.submitAt(request, received); }
    bool poll(Result& result) noexcept { return control_.popResult(result); }
    bool heartbeat(Authority caller) noexcept { return control_.heartbeat(caller); }
    bool stop(Authority caller) noexcept { return control_.stop(caller); }
    bool revoke(Authority caller) noexcept { return control_.revoke(caller); }
    bool owned() const noexcept { return control_.holds(authority_); }  // owner

    // Stage 4.4.2: repeat the same last check later in this callback, for a
    // host adapter that copies into driver memory after callback() returns.
    [[nodiscard]] bool stillDeliverable() const noexcept { return control_.canDeliver(last_); }
    void lockOutput() noexcept { core_.stopOutput(); }
    // Callback thread, between callbacks: AudioCore::supplyLeft().
    std::uint64_t supplyLeft() const noexcept { return core_.supplyLeft(); }
    // Callback thread: frames of the last block that were concealment in a held output.
    std::size_t filledFrames() const noexcept { return last_.audio.filledFrames; }
    const BlockReport& lastAudio() const noexcept { return last_.audio; }  // callback thread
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
        SourceBlock sources[packetSources];
        bool anyReady = false;
        for (std::size_t s = 0; s < sources_; ++s) {
            renew(s, packet.who[s]);
            sources[s] = {h_[s], packet.planes[s].data(), n, packet.ready[s], packet.fill[s], packet.stereo[s] ? packet.right[s].data() : nullptr};
            anyReady |= packet.ready[s];
        }
        // A late packet must still consume its block number. Retrying with
        // a fresh deadline may never resubmit its PCM.
        const bool onTime = clock_.now(clock_.data) < packet.deadlineUs;
        const auto block = control_.process(stamp, {sources, sources_},
            {out.left.data(), out.right.data(), n}, onTime, anyReady, {}, {}, {packet.supplyOut && !anyReady, packet.outBefore, packet.out, packet.lost});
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
            return {status == BlockStatus::rendered || status == BlockStatus::held ? Delivery::revoked : Delivery::silent, status};
        }
        return {Delivery::submitted, status};
    }

private:
    static std::uint64_t pack(SourceHandle h) noexcept { return h.incarnation << 6 | (h.slot & 63u); }
    static SourceHandle unpack(std::uint64_t v) noexcept { return v ? SourceHandle{v & 63u, v >> 6} : SourceHandle{}; }
    void publish() noexcept {
        for (std::size_t s = 0; s < packetSources; ++s) publish(s);
    }
    // Who first: an owner that reads whoOf, then source, then whoOf again
    // sees a matching pair (or retries).
    void publish(std::size_t s) noexcept {
        pubWho_[s].store(s < sources_ && h_[s].incarnation ? who_[s] : 0, std::memory_order_release);
        pub_[s].store(s < sources_ && h_[s].incarnation ? pack(h_[s]) : 0, std::memory_order_release);
    }
    // Callback thread (between process calls: the core's consumer).
    void renew(std::size_t s, std::uint64_t who) noexcept {
        if (!who) return;
        auto& last = who_[s];
        if (last == who) return;
        const bool first = last == 0;
        last = who;
        if (first) { publish(s); return; }  // the slot's first participant keeps the opening source
        SourceHandle& h = h_[s];
        bool other = false;
        for (std::size_t i = 0; i < sources_; ++i) other |= i != s && h_[i].incarnation;
        if (other) {
            // Another source stays registered, so removing this one never
            // closes the output; the new one takes the freed core slot.
            if (!core_.removeSource(h)) return;
            const auto fresh = core_.registerMono(1.0f);
            if (!fresh.incarnation) { core_.stopOutput(); h = {}; publish(s); return; }
            h = fresh;
        } else {
            // Sole source (Stage 4.5.5d, one-slot devices): register the
            // fresh source in the spare core slot first, then remove the old.
            const auto fresh = core_.registerMono(1.0f);
            if (!fresh.incarnation || !core_.removeSource(h)) { core_.stopOutput(); return; }
            h = fresh;
        }
        publish(s);
        renewals_[s].fetch_add(1, std::memory_order_relaxed);
    }
    std::array<std::atomic<std::uint64_t>, packetSources> pub_{}, pubWho_{}, renewals_{};
    std::array<std::uint64_t, packetSources> who_{};
    std::array<SourceHandle, packetSources> h_{};
    std::size_t sources_{};
    MonotonicClock clock_;
    Workspace workspace_;
    AudioCore core_;
    EngineControl control_;
    Authority authority_{};
    ControlledBlock last_{};
    std::uint64_t generation_{};
    std::size_t capacity_{};
    bool first_{true};
    unsigned holdMs_{0}, holdRefill_{10}, fillMs_{0};
};
} // namespace jamroom::audio::windows_lab
