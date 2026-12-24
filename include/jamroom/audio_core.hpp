// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace jamroom::audio {

inline constexpr std::size_t maxSources = 32;
inline constexpr std::size_t maxFrames = 1024;
inline constexpr float outputCeiling = 0.5f;

struct Context {
    std::uint64_t engine{}, session{}, format{};
};

struct Format { unsigned sampleRate{}; };
struct Limits { std::size_t sources{maxSources}, frames{maxFrames}; };

struct SourceHandle {
    std::size_t slot{maxSources};
    std::uint64_t incarnation{};
};

struct Mix {
    float gain{1.0f}, pan{};
    bool muted{};
};

struct BlockStamp {
    Context context{};
    std::uint64_t number{}, firstFrame{};
    std::size_t frames{};
};

struct SourceBlock {
    SourceHandle source{};
    const float* mono{};
    std::size_t frames{};
    bool streamReady{};
};

struct SourceBlockView { const SourceBlock* data{}; std::size_t count{}; };
struct StereoOutputView { float* left{}; float* right{}; std::size_t frames{}; };

// Only a current, explicit caller-side recovery action may supply a revision.
// Authorization, heartbeat, asynchronous commands and driver commits belong to later stages.
// supplyOut (APR-002): the caller knows that no source is ready only because a
// participant's running stream is briefly out (not removed, not faulty).
struct OutputControl { bool permitted{}; std::uint64_t recoverRevision{}; bool supplyOut{}; };

// APR-002, off by default (maxFrames 0). An output that is already open and
// loses every source to a brief supply outage stays open and silent (`held`)
// instead of locking, for at most maxFrames. That budget is shared by all
// outages: it comes back only while PCM plays, one frame per `refill` played,
// so an unstable supply cannot extend it without end. Beyond it the output
// locks (noReadySources) until an explicit recovery, as without the option.
struct SupplyHold { std::uint32_t maxFrames{}, refill{10}; };

enum class BlockStatus {
    rendered,
    locked,
    unprepared,
    invalidView,
    invalidBlock,
    staleContext,
    timelineDiscontinuity,
    duplicateSource,
    notPermitted,
    noReadySources,
    held  // APR-002: open, silent, waiting for the supply (outputWritten, all zeros)
};

struct SourceMeter {
    SourceHandle source{};
    float peak{}, rms{}, postPeak{};
    std::size_t nonFiniteSamples{};
    bool ready{};
};

struct BlockReport {
    BlockStamp stamp{};
    BlockStatus status{BlockStatus::unprepared};
    std::uint64_t safetyRevision{};
    std::array<SourceMeter, maxSources> meters{};
    std::size_t missingSources{}, staleSources{}, clampedSamples{};
    float outputPeak{};
    bool outputWritten{};
};

// Optional diagnostics. The sink may only read these scratch spans during the call.
struct PostMixTap {
    void* data{};
    void (*read)(void*, SourceHandle, const float*, const float*, std::size_t) noexcept{};
};

class AudioCore;
class EngineControl;

class Workspace {
public:
    Workspace() = default;
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;
private:
    friend class AudioCore;
    std::array<double, maxFrames> left_{}, right_{};
    std::array<float, maxFrames> tapLeft_{}, tapRight_{};
};

class AudioCore {
public:
    // Exclusive ownership of workspace until shutdown, with a quiescent consumer.
    // The caller assigns nonzero, nonrepeating contexts. Preparation always locks output.
    bool prepare(Format actual, Limits limits, Workspace& workspace, Context generation) noexcept;
    void shutdown() noexcept;

    // Call with the consumer quiescent. Handles stay unique for the life of an AudioCore.
    SourceHandle registerMono(float centerPanLaw) noexcept;
    bool removeSource(SourceHandle source) noexcept;

    // Single consumer, between process calls. Applies the target to the next valid source block.
    bool setMix(SourceHandle source, Mix target) noexcept;

    // Consumer quiescent. Applies from the next explicit recovery on.
    void setSupplyHold(SupplyHold hold) noexcept { hold_ = hold; holdUsed_ = std::uint64_t(hold.maxFrames) * hold.refill; }

    // The only operations allowed concurrently with the single consumer.
    void stopOutput() noexcept;
    std::uint64_t safetyRevision() const noexcept;

    // Caller owns the buffer lifetimes and declared extents through this call.
    // If outputWritten is false, the view could not be written safely. Discard it
    // and return silence from a separate known-good buffer at the adapter boundary.
    [[nodiscard]] BlockReport process(BlockStamp stamp, SourceBlockView sources,
                                      StereoOutputView out, OutputControl control = {}) noexcept;

private:
    friend class EngineControl;
    struct BlockHooks {
        void* data{};
        void (*begin)(void*, OutputControl&) noexcept{};
        bool (*gate)(void*, bool) noexcept{};
        PostMixTap tap{};
    };
    BlockReport processWithHooks(BlockStamp stamp, SourceBlockView sources, StereoOutputView out,
                                 OutputControl control, BlockHooks hooks) noexcept;

    struct Slot {
        std::uint64_t incarnation{};
        Mix target{};
        float centerPanLaw{}, previousLeft{}, previousRight{};
    };

    Slot* slotFor(SourceHandle source) noexcept;
    void resetRamps() noexcept;

    Workspace* workspace_{};
    Context context_{};
    Limits limits_{};
    std::array<Slot, maxSources> slots_{};
    std::uint64_t lastIncarnation_{}, lastBlock_{}, nextFrame_{};
    std::atomic<std::uint64_t> stopRevision_{1};
    std::uint64_t openRevision_{};
    SupplyHold hold_{};
    std::uint64_t holdUsed_{};  // budget used, frames x refill
    bool hasBlock_{};
};

} // namespace jamroom::audio
