// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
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
    // Not ready, but its first `filled` frames are concealment made from what
    // it played just before (the rest is silence). It is heard beside a ready
    // source, or while the output is held (APR-006); it never counts as ready,
    // opens the output or keeps it open.
    std::size_t filled{};
    // BL-015: a stereo source's right plane; `mono` is then its left one. The
    // mix pan is a balance: it takes from the far side only, and nothing of
    // one side is ever heard on the other. Null: a mono source.
    const float* right{};
};

struct SourceBlockView { const SourceBlock* data{}; std::size_t count{}; };
struct StereoOutputView { float* left{}; float* right{}; std::size_t frames{}; };

// Only a current, explicit caller-side recovery action may supply a revision.
// Authorization, heartbeat, asynchronous commands and driver commits belong to later stages.
// supplyOut (APR-002): the caller knows that no source is ready only because a
// participant's running stream is briefly out (not removed, not faulty).
// APR-006, all 0 unless the caller conceals: outBefore, how many frames at the
// end of the block before were without any source already (the outage began
// there); out, how many frames of this block are concealment and nothing else,
// although another part of it has a source: they are charged to the hold's
// budget; lost, how many have a source
// but nothing of its own to play: they do not refill it.
struct OutputControl { bool permitted{}; std::uint64_t recoverRevision{}; bool supplyOut{}; std::uint32_t outBefore{}, out{}, lost{}; };

// APR-002, off by default (maxFrames 0). An output that is already open and
// loses every source to a brief supply outage stays open and silent (`held`)
// instead of locking, for at most maxFrames. That budget is shared by all
// outages: it comes back only while PCM plays, one frame per `refill` played,
// so an unstable supply cannot extend it without end. Beyond it the output
// locks (noReadySources) until an explicit recovery, as without the option.
// fillFrames (APR-006, 0: none): that long from the start of one outage the
// held output carries the sources' concealment (SourceBlock::filled) instead of
// zeros. It is part of the budget, and a new outage begins only after a block
// with a ready source.
struct SupplyHold { std::uint32_t maxFrames{}, refill{10}, fillFrames{}; };

// BL-049 (docs/LOUDNESS_BL049.md, default off): what to do with a mix above
// outputCeiling. Off, each sample above it is cut there, which distorts. On, the
// whole mix (both sides alike) is turned down at once, without any delay, by as
// much as that peak needs, kept there for `hold` and brought back slowly. A mix
// that stays below the ceiling is left as it is, bit for bit. The cut stays
// behind it as the last word: turning down stops at `least`.
class OutputLimiter {
public:
    static constexpr double holdSec = 0.030;    // a period of 33 Hz: no wavering within a bass note
    static constexpr double releaseSec = 0.100;
    // What one participant may put in (full scale is 1; a resampler goes a little over).
    // Its samples are the peer's: without this, one that is no sound could keep everybody at `least`.
    static constexpr float most = 2.0f;
    static constexpr double least = 1.0 / 16;   // -24 dB: 8 participants at full scale
    void prepare(unsigned rate) noexcept;
    void reset() noexcept { gain_ = 1.0; left_ = 0; }
    // The gain for a frame whose larger side is `peak`. `still`: do not come back up.
    double next(double peak, bool still) noexcept {
        const double level = peak * gain_;
        if (level > outputCeiling) {
            gain_ = std::max(least, double(outputCeiling) / peak * (1.0 - 1e-9));
            left_ = hold_;
        } else if (peak > outputCeiling && level >= 0.9 * outputCeiling) {
            left_ = hold_;  // still too loud: coming up now would only have to be undone
        } else if (still || gain_ == 1.0) {
        } else if (left_) {
            --left_;
        } else {
            gain_ += (1.0 - gain_) * step_;
            if (gain_ > 1.0 - 1e-6) gain_ = 1.0;
        }
        return gain_;
    }

private:
    double gain_{1.0}, step_{};
    std::uint32_t hold_{}, left_{};
};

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
    held  // APR-002: open, waiting for the supply (outputWritten; zeros but for BlockReport::filledFrames)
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
    std::size_t filledFrames{};  // APR-006: held, and its first frames are concealment, not silence
    float outputPeak{};
    // BL-049: the loudest frame of the mix before the ceiling (as it is played: with the
    // recovery's fade), the frames above the ceiling, those the limiter turned down.
    float mixPeak{};
    std::size_t overFrames{}, reducedFrames{};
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
    void setSupplyHold(SupplyHold hold) noexcept { hold_ = hold; holdUsed_ = std::uint64_t(hold.maxFrames) * hold.refill; heldFor_ = 0; }

    // Consumer quiescent. BL-049: see OutputLimiter. Default off.
    void setLimiter(bool on) noexcept { limit_ = on; limiter_.reset(); }

    // Consumer, between process calls: frames the budget still allows.
    std::uint64_t supplyLeft() const noexcept {
        const auto all = std::uint64_t(hold_.maxFrames) * hold_.refill;
        return hold_.refill && all > holdUsed_ ? (all - holdUsed_) / hold_.refill : 0;
    }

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
    std::uint64_t heldFor_{};   // APR-006: frames of the outage going on
    bool hasBlock_{};
    bool limit_{};
    OutputLimiter limiter_{};
};

} // namespace jamroom::audio
