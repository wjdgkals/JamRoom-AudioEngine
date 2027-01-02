// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "jamroom/audio_core.hpp"

namespace jamroom::audio {

inline constexpr std::uint64_t nativeCommandUs = 400000;
inline constexpr std::uint64_t ownerWatchdogUs = 1000000;
inline constexpr std::size_t commandCapacity = 8;
inline constexpr std::size_t resultCapacity = 16;

struct Authority {
    Context context{};
    // Nonzero, increasing across bindings for the lifetime of this EngineControl.
    std::uint64_t owner{};
};

struct MonotonicClock {
    void* data{};
    // Must be thread-safe, nonblocking and return monotonic microseconds.
    std::uint64_t (*now)(void*) noexcept{};
};

enum class CommandKind { gain, pan, mute, state, peers, recover };
enum class Outcome { accepted, applied, rejected };
enum class Reason {
    none, staleAuthority, duplicate, badValue, queueFull, resultsFull, expired,
    staleSource, unsafeRevision, outputUnavailable, streamNotReady
};

struct Command {
    Authority authority{};
    std::uint64_t id{};
    CommandKind kind{};
    SourceHandle source{};
    float value{};
    bool muted{}, explicitRecovery{};
    std::uint64_t safetyRevision{};
};

struct Result {
    Command command{};
    Outcome outcome{Outcome::rejected};
    Reason reason{Reason::none};
    std::uint64_t receivedUs{}, publishedUs{}, deadlineUs{}, appliedUs{};
    // Only applied results have a nonzero block. Query results describe this block.
    BlockStamp block{}, examined{};
    std::uint64_t examinedUs{};
    BlockStatus outputStatus{BlockStatus::unprepared};
    std::uint64_t safetyRevision{};
    std::array<Mix, maxSources> mixes{};
    std::array<SourceMeter, maxSources> meters{};
};

// Optional bounded callback before each completed result is published.
struct CompletionTap {
    void* data{};
    void (*read)(void*, const Result&) noexcept{};
};

struct ControlledBlock {
    BlockReport audio{};
    Authority authority{};
};

// APR-002, APR-006: OutputControl's fields of the same names.
struct SupplyState { bool supplyOut{}; std::uint32_t outBefore{}, out{}, lost{}; };

// One serialized non-RT owner and one RT consumer. Core preparation and source
// registration/removal require a quiescent consumer. Calling core.process
// separately while under this control bypasses the contract.
class EngineControl {
public:
    explicit EngineControl(AudioCore& core, MonotonicClock clock) noexcept;
    bool bind(Authority authority) noexcept;
    bool heartbeat(Authority authority) noexcept;
    bool revoke(Authority authority) noexcept;
    // Owner. False once revoked or without a heartbeat for ownerWatchdogUs: for
    // good, no command of this authority is taken any more.
    [[nodiscard]] bool holds(Authority authority) const noexcept { return owns(authority); }
    // Valid Stop changes the revision regardless of future completion capacity.
    bool stop(Authority authority) noexcept;
    Result submit(const Command& command) noexcept;
    // Transport that preserves a prior wire queue timestamp on this clock.
    Result submitAt(const Command& command, std::uint64_t receivedUs) noexcept;
    bool popResult(Result& result) noexcept;

    [[nodiscard]] ControlledBlock process(BlockStamp stamp, SourceBlockView sources,
                                          StereoOutputView out, bool outputPermission,
                                          bool recoveryReady = true, PostMixTap tap = {},
                                          CompletionTap completionTap = {}, SupplyState supply = {}) noexcept;
    // Last software check before mock/device submission. The caller must
    // substitute silence when false and handle post-handoff device latency.
    [[nodiscard]] bool canDeliver(const ControlledBlock& block) const noexcept;

private:
    struct Work;
    static void beginBlock(void*, OutputControl&) noexcept;
    static bool outputGate(void*, bool) noexcept;
    std::uint64_t now() const noexcept;
    bool owns(Authority authority) const noexcept;
    bool live(Authority authority, std::uint64_t when) const noexcept;
    Authority active() const noexcept;

    std::uint64_t mixOwner_{}; // Consumer only.
    AudioCore& core_;
    MonotonicClock clock_;
    Authority bound_{};
    std::uint64_t lastId_{}, reserved_{}, drained_{};
    std::atomic<std::uint64_t> owner_{}, engine_{}, session_{}, format_{}, lease_{};
    std::array<Result, commandCapacity> commands_{};
    std::array<Result, resultCapacity> results_{};
    std::atomic<std::uint64_t> published_{}, consumed_{}, completed_{};
};

} // namespace jamroom::audio
