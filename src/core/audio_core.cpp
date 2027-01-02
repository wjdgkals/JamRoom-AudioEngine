// SPDX-License-Identifier: GPL-3.0-or-later
#include "jamroom/audio_core.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace jamroom::audio {
namespace {
static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
              "The audio safety revision must be lock-free on this target");

bool sameContext(Context a, Context b) noexcept {
    return a.engine == b.engine && a.session == b.session && a.format == b.format;
}

bool inRange(float value, float minimum, float maximum) noexcept {
    return value >= minimum && value <= maximum;
}

struct AddressRange {
    std::uintptr_t begin{}, end{};
};

bool makeRange(const void* pointer, std::size_t count, std::size_t stride,
               AddressRange& result) noexcept {
    result = {};
    if (count == 0) return true;
    if (!pointer) return false;
    const auto begin = reinterpret_cast<std::uintptr_t>(pointer);
    if (count > (std::numeric_limits<std::uintptr_t>::max() - begin) / stride) return false;
    result = {begin, begin + static_cast<std::uintptr_t>(count) * stride};
    return true;
}

bool overlaps(AddressRange a, AddressRange b) noexcept {
    return a.begin < a.end && b.begin < b.end && a.begin < b.end && b.begin < a.end;
}

// Validate the entire view before any write, including spans from stale or incomplete sources.
bool safeOutput(StereoOutputView out, SourceBlockView sources,
                const AudioCore& core, const Workspace* workspace) noexcept {
    if (out.frames == 0 || out.frames > maxFrames || sources.count > maxSources) return false;
    AddressRange left, right, descriptors, state, scratch;
    if (!makeRange(out.left, out.frames, sizeof(float), left)
        || !makeRange(out.right, out.frames, sizeof(float), right)
        || !makeRange(sources.data, sources.count, sizeof(SourceBlock), descriptors)
        || !makeRange(&core, 1, sizeof(AudioCore), state)
        || !makeRange(workspace, workspace ? 1u : 0u, sizeof(Workspace), scratch)) return false;

    const auto touchesOutput = [&](AddressRange region) noexcept {
        return overlaps(left, region) || overlaps(right, region);
    };
    if (overlaps(left, right) || touchesOutput(descriptors)
        || touchesOutput(state) || touchesOutput(scratch)
        || overlaps(descriptors, scratch) || overlaps(descriptors, state)) return false;
    for (std::size_t i = 0; i < sources.count; ++i) {
        const auto& input = sources.data[i];
        if (!input.mono) continue; // An absent plane is a missing source.
        AddressRange samples;
        if (!makeRange(input.mono, input.frames, sizeof(float), samples)
            || touchesOutput(samples) || overlaps(samples, scratch) || overlaps(samples, state)) return false;
        if (!input.right) continue; // BL-015
        if (!makeRange(input.right, input.frames, sizeof(float), samples)
            || touchesOutput(samples) || overlaps(samples, scratch) || overlaps(samples, state)) return false;
    }
    return true;
}

} // namespace

void OutputLimiter::prepare(unsigned rate) noexcept {
    hold_ = static_cast<std::uint32_t>(holdSec * rate);
    step_ = 1.0 - std::exp(-1.0 / (releaseSec * rate));
    reset();
}

bool AudioCore::prepare(Format actual, Limits limits, Workspace& workspace, Context generation) noexcept {
    shutdown();
    if (actual.sampleRate < 8000 || actual.sampleRate > 192000
        || limits.sources == 0 || limits.sources > maxSources || limits.frames == 0 || limits.frames > maxFrames
        || generation.engine == 0 || generation.session == 0 || generation.format == 0
        || sameContext(context_, generation)) return false;
    context_ = generation;
    limits_ = limits;
    workspace_ = &workspace;
    limiter_.prepare(actual.sampleRate);
    return true;
}

void AudioCore::shutdown() noexcept {
    stopOutput();
    openRevision_ = 0;
    workspace_ = nullptr;
    slots_.fill({});
    hasBlock_ = false;
}

SourceHandle AudioCore::registerMono(float centerPanLaw) noexcept {
    if (!workspace_ || !inRange(centerPanLaw, 0.0f, 1.0f)
        || lastIncarnation_ == std::numeric_limits<std::uint64_t>::max()) return {};
    for (std::size_t i = 0; i < limits_.sources; ++i) {
        if (slots_[i].incarnation == 0) {
            slots_[i] = {++lastIncarnation_, {}, centerPanLaw, 0.0f, 0.0f};
            return {i, lastIncarnation_};
        }
    }
    return {};
}

AudioCore::Slot* AudioCore::slotFor(SourceHandle source) noexcept {
    if (!workspace_ || source.slot >= limits_.sources || source.incarnation == 0) return nullptr;
    auto& slot = slots_[source.slot];
    return slot.incarnation == source.incarnation ? &slot : nullptr;
}

bool AudioCore::removeSource(SourceHandle source) noexcept {
    if (auto* slot = slotFor(source)) {
        *slot = {};
        // A replacement sole source must wait for a fresh, explicit recovery.
        for (std::size_t i = 0; i < limits_.sources; ++i)
            if (slots_[i].incarnation) return true;
        stopOutput();
        openRevision_ = 0;
        return true;
    }
    return false;
}

bool AudioCore::setMix(SourceHandle source, Mix target) noexcept {
    auto* slot = slotFor(source);
    if (!slot || !inRange(target.gain, 0.0f, 1.0f) || !inRange(target.pan, -1.0f, 1.0f)) return false;
    slot->target = target;
    return true;
}

void AudioCore::stopOutput() noexcept {
    stopRevision_.fetch_add(1, std::memory_order_acq_rel);
}

std::uint64_t AudioCore::safetyRevision() const noexcept {
    return stopRevision_.load(std::memory_order_acquire);
}

void AudioCore::resetRamps() noexcept {
    for (auto& slot : slots_) slot.previousLeft = slot.previousRight = 0.0f;
}

BlockReport AudioCore::process(BlockStamp stamp, SourceBlockView sources,
                               StereoOutputView out, OutputControl control) noexcept {
    return processWithHooks(stamp, sources, out, control, {});
}

BlockReport AudioCore::processWithHooks(BlockStamp stamp, SourceBlockView sources,
                                        StereoOutputView out, OutputControl control,
                                        BlockHooks hooks) noexcept {
    BlockReport report;
    report.stamp = stamp;
    const auto initialRevision = safetyRevision();
    report.safetyRevision = initialRevision;

    const auto fail = [&](BlockStatus reason) noexcept {
        stopOutput();
        openRevision_ = 0;
        resetRamps();
        report.status = reason;
        report.safetyRevision = safetyRevision();
    };

    if (!safeOutput(out, sources, *this, workspace_)) {
        fail(BlockStatus::invalidView);
        return report;
    }

    // With a proven disjoint output we can commit silence for all subsequent failures.
    const auto silence = [&]() noexcept {
        std::fill_n(out.left, out.frames, 0.0f);
        std::fill_n(out.right, out.frames, 0.0f);
    };
    silence();
    report.outputWritten = true;

    if (!workspace_) {
        report.status = BlockStatus::unprepared;
        return report;
    }
    if (!sameContext(stamp.context, context_)) {
        fail(BlockStatus::staleContext);
        return report;
    }
    if (stamp.frames != out.frames || stamp.frames > limits_.frames || stamp.number == 0
        || stamp.firstFrame > std::numeric_limits<std::uint64_t>::max() - stamp.frames) {
        fail(BlockStatus::invalidBlock);
        return report;
    }
    if (hasBlock_ && (stamp.number <= lastBlock_ || stamp.firstFrame < nextFrame_)) {
        fail(BlockStatus::timelineDiscontinuity);
        return report;
    }
    const bool gap = hasBlock_ && (stamp.number - lastBlock_ != 1 || stamp.firstFrame != nextFrame_);
    lastBlock_ = stamp.number;
    nextFrame_ = stamp.firstFrame + stamp.frames;
    hasBlock_ = true;
    if (gap) {
        // Consume the forward jump as silence. Future contiguous blocks can explicitly recover.
        fail(BlockStatus::timelineDiscontinuity);
        return report;
    }

    std::array<const SourceBlock*, maxSources> bySlot{};
    for (std::size_t i = 0; i < sources.count; ++i) {
        const auto& source = sources.data[i];
        if (!slotFor(source.source)) {
            ++report.staleSources;
            continue;
        }
        if (bySlot[source.source.slot]) {
            fail(BlockStatus::duplicateSource);
            return report;
        }
        bySlot[source.source.slot] = &source;
    }

    if (hooks.begin) hooks.begin(hooks.data, control);

    auto& left = workspace_->left_;
    auto& right = workspace_->right_;
    std::fill_n(left.begin(), stamp.frames, 0.0);
    std::fill_n(right.begin(), stamp.frames, 0.0);
    std::size_t ready = 0, filled = 0;
    for (std::size_t i = 0; i < limits_.sources; ++i) {
        auto& slot = slots_[i];
        if (!slot.incarnation) continue;
        auto& meter = report.meters[i];
        meter.source = {i, slot.incarnation};
        const auto* source = bySlot[i];
        const bool fill = source && !source->streamReady && source->filled;
        if (!source || !(source->streamReady || fill) || !source->mono || source->frames != stamp.frames) {
            slot.previousLeft = slot.previousRight = 0.0f;
            ++report.missingSources;
            continue;
        }
        double energy = 0.0;
        const auto& mix = slot.target;
        const float gain = mix.muted ? 0.0f : mix.gain;
        const bool stereo = source->right != nullptr;
        const float law = stereo ? 1.0f : slot.centerPanLaw + std::abs(mix.pan) * (1.0f - slot.centerPanLaw);
        const float targetLeft = gain * law * (1.0f - std::max(0.0f, mix.pan));
        const float targetRight = gain * law * (1.0f + std::min(0.0f, mix.pan));
        const float frames = static_cast<float>(stamp.frames);
        auto& tapLeft = workspace_->tapLeft_;
        auto& tapRight = workspace_->tapRight_;
        if (hooks.tap.read) {
            std::fill_n(tapLeft.begin(), stamp.frames, 0.0f);
            std::fill_n(tapRight.begin(), stamp.frames, 0.0f);
        }
        for (std::size_t sample = 0; sample < stamp.frames; ++sample) {
            float inputLeft = source->mono[sample], inputRight = stereo ? source->right[sample] : inputLeft;
            const bool leftOk = std::isfinite(inputLeft), rightOk = stereo ? std::isfinite(inputRight) : leftOk;
            meter.nonFiniteSamples += std::size_t(!leftOk) + std::size_t(stereo && !rightOk);
            if (!leftOk && !rightOk) continue;
            if (!leftOk) inputLeft = 0.0f;
            if (!rightOk) inputRight = 0.0f;
            if (limit_) {
                inputLeft = std::clamp(inputLeft, -OutputLimiter::most, OutputLimiter::most);
                inputRight = std::clamp(inputRight, -OutputLimiter::most, OutputLimiter::most);
            }
            energy += double(inputLeft) * inputLeft;
            if (stereo) energy += double(inputRight) * inputRight;
            meter.peak = std::max({meter.peak, std::abs(inputLeft), std::abs(inputRight)});
            const float ratio = static_cast<float>(sample + 1) / frames;
            const float leftGain = std::clamp(slot.previousLeft + (targetLeft - slot.previousLeft) * ratio, 0.0f, 1.0f);
            const float rightGain = std::clamp(slot.previousRight + (targetRight - slot.previousRight) * ratio, 0.0f, 1.0f);
            const float l = inputLeft * leftGain;
            const float r = inputRight * rightGain;
            if (hooks.tap.read) {
                tapLeft[sample] = l;
                tapRight[sample] = r;
            }
            left[sample] += l;
            right[sample] += r;
            meter.postPeak = std::max({meter.postPeak, std::abs(l), std::abs(r)});
        }
        if (hooks.tap.read)
            hooks.tap.read(hooks.tap.data, meter.source, tapLeft.data(), tapRight.data(), stamp.frames);
        const std::size_t samples = stamp.frames * (stereo ? 2 : 1);
        meter.rms = static_cast<float>(std::sqrt(energy / double(samples)));
        if (meter.nonFiniteSamples == samples) {
            slot.previousLeft = slot.previousRight = 0.0f;
            ++report.missingSources;
            continue;
        }
        if (fill) {
            filled = std::max(filled, std::min(source->filled, stamp.frames));
            ++report.missingSources;
        } else {
            meter.ready = true;
            ++ready;
        }
        slot.previousLeft = targetLeft;
        slot.previousRight = targetRight;
    }

    const auto writeSample = [&](double value) noexcept {
        if (std::abs(value) > outputCeiling) ++report.clampedSamples;
        const auto result = static_cast<float>(std::clamp(value, -double(outputCeiling), double(outputCeiling)));
        report.outputPeak = std::max(report.outputPeak, std::abs(result));
        return result;
    };
    const auto writeFrame = [&](std::size_t sample, double l, double r, bool still) noexcept {
        const double peak = std::max(std::abs(l), std::abs(r));
        report.mixPeak = std::max(report.mixPeak, static_cast<float>(std::min(peak, double(std::numeric_limits<float>::max()))));
        report.overFrames += peak > outputCeiling;
        if (limit_) {
            const double gain = limiter_.next(peak, still);
            if (gain < 1.0) {
                l *= gain;
                r *= gain;
                ++report.reducedFrames;
            }
        }
        out.left[sample] = writeSample(l);
        out.right[sample] = writeSample(r);
    };
    const auto nothingPlayed = [&]() noexcept {
        report.outputPeak = report.mixPeak = 0.0f;
        report.clampedSamples = report.overFrames = report.reducedFrames = 0;
    };
    if (control.permitted && ready == 0 && control.supplyOut && hold_.maxFrames && hold_.refill && !control.recoverRevision) {
        // Only an output that was open at this very revision: any Stop, lock,
        // deadline or fault since moved the revision on and is never undone.
        const auto revision = safetyRevision();
        const std::uint64_t before = heldFor_ ? heldFor_ : control.outBefore;
        const auto used = holdUsed_ + std::uint64_t(stamp.frames) * hold_.refill;
        if (openRevision_ == revision && revision == initialRevision && revision != 0
            && used <= std::uint64_t(hold_.maxFrames) * hold_.refill
            && (!hooks.gate || hooks.gate(hooks.data, false)) && safetyRevision() == revision) {
            // APR-006: the outage's first fillFrames may carry concealment.
            const auto sounding = before < hold_.fillFrames ? std::min<std::uint64_t>(filled, hold_.fillFrames - before) : 0;
            // BL-049: not louder than the original was: the limiter does not come up meanwhile.
            for (std::size_t sample = 0; sample < sounding; ++sample) writeFrame(sample, left[sample], right[sample], true);
            if (sounding && ((hooks.gate && !hooks.gate(hooks.data, false)) || safetyRevision() != revision)) {
                // Stopped, locked or no longer permitted meanwhile: silent at once, and not a hold any more.
                silence();
                openRevision_ = 0;
                resetRamps();
                nothingPlayed();
                report.status = BlockStatus::locked;
                report.safetyRevision = safetyRevision();
                return report;
            }
            holdUsed_ = used;
            heldFor_ = before + stamp.frames;
            if (!sounding) resetRamps();  // sources return from silence
            report.filledFrames = std::size_t(sounding);
            report.status = BlockStatus::held;
            return report;
        }
    }
    if (!control.permitted || ready == 0) {
        fail(control.permitted ? BlockStatus::noReadySources : BlockStatus::notPermitted);
        return report;
    }

    const auto revision = safetyRevision();
    const bool alreadyOpen = openRevision_ == revision && revision != 0;
    const bool explicitRecovery = control.recoverRevision != 0;
    const bool recovery = !alreadyOpen && revision == initialRevision && revision != 0
                          && control.recoverRevision == revision;
    if (!alreadyOpen && !recovery) {
        openRevision_ = 0;
        report.status = BlockStatus::locked;
        report.safetyRevision = revision;
        return report;
    }

    if (hooks.gate && !hooks.gate(hooks.data, explicitRecovery)) {
        fail(BlockStatus::notPermitted);
        return report;
    }

    const auto applyRecovery = [](double value, float fade) noexcept {
        // The legacy monitor applies its recovery envelope to the float mix.
        // Narrow at this boundary while keeping the unbounded accumulation in double.
        constexpr auto floatLimit = double(std::numeric_limits<float>::max());
        const auto mixed = static_cast<float>(std::clamp(value, -floatLimit, floatLimit));
        return mixed * fade;
    };
    if (recovery) limiter_.reset();
    for (std::size_t sample = 0; sample < stamp.frames; ++sample) {
        if (recovery) {
            const auto fade = static_cast<float>(sample + 1) / static_cast<float>(stamp.frames);
            writeFrame(sample, applyRecovery(left[sample], fade), applyRecovery(right[sample], fade), false);
        } else {
            writeFrame(sample, left[sample], right[sample], filled > 0);  // nor beside others
        }
    }

    const bool permittedAtCommit = !hooks.gate || hooks.gate(hooks.data, explicitRecovery);
    report.safetyRevision = safetyRevision();
    if (!permittedAtCommit || report.safetyRevision != revision) {
        silence();
        openRevision_ = 0;
        resetRamps();
        nothingPlayed();
        report.status = BlockStatus::locked;
        return report;
    }
    openRevision_ = revision;
    heldFor_ = 0;
    const std::uint64_t out_ = std::min<std::uint64_t>(control.out, stamp.frames), played = stamp.frames - std::min<std::uint64_t>(stamp.frames, out_ + control.lost);
    holdUsed_ = recovery ? 0 : holdUsed_ - std::min(holdUsed_, played);
    holdUsed_ = std::min(holdUsed_ + out_ * hold_.refill, std::uint64_t(hold_.maxFrames) * hold_.refill);
    report.status = BlockStatus::rendered;
    return report;
}

} // namespace jamroom::audio
