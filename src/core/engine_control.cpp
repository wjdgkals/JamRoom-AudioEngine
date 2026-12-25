// SPDX-License-Identifier: GPL-3.0-or-later
#include "jamroom/engine_control.hpp"

#include <limits>

namespace jamroom::audio {
namespace {
static_assert(std::atomic<std::uint64_t>::is_always_lock_free, "Control positions must be lock-free");

bool same(Authority a, Authority b) noexcept {
    return a.owner == b.owner && a.context.engine == b.context.engine
        && a.context.session == b.context.session && a.context.format == b.context.format;
}

bool deadlineFits(std::uint64_t time, std::uint64_t duration) noexcept {
    return time <= std::numeric_limits<std::uint64_t>::max() - duration;
}

bool valid(const Command& command) noexcept {
    switch (command.kind) {
    case CommandKind::gain: return command.value >= 0.0f && command.value <= 1.0f;
    case CommandKind::pan: return command.value >= -1.0f && command.value <= 1.0f;
    case CommandKind::recover: return command.explicitRecovery && command.safetyRevision != 0;
    case CommandKind::mute:
    case CommandKind::state:
    case CommandKind::peers: return true;
    }
    return false;
}

void applied(Result& result, BlockStamp stamp, std::uint64_t time) noexcept {
    result.outcome = Outcome::applied;
    result.block = stamp;
    result.appliedUs = time;
}

} // namespace

struct EngineControl::Work {
    EngineControl& control;
    BlockStamp stamp;
    Authority authority;
    bool permission, recoveryReady;
    std::uint64_t first{}, end{};
    Result* recovery{};
    std::uint64_t recoveryCheckedUs{};
    bool began{};
};

EngineControl::EngineControl(AudioCore& core, MonotonicClock clock) noexcept
    : core_(core), clock_(clock) {}

std::uint64_t EngineControl::now() const noexcept {
    return clock_.now ? clock_.now(clock_.data) : std::numeric_limits<std::uint64_t>::max();
}

Authority EngineControl::active() const noexcept {
    // All authority fields are atomic. One bounded read rejects an interrupted
    // snapshot; a published owner token is never reused.
    const auto owner = owner_.load();
    Authority authority{{engine_.load(), session_.load(), format_.load()}, owner};
    return owner == owner_.load() ? authority : Authority{};
}

bool EngineControl::live(Authority authority, std::uint64_t when) const noexcept {
    const auto expires = lease_.load();
    return authority.owner != 0 && when < expires && same(authority, active());
}

bool EngineControl::owns(Authority authority) const noexcept {
    return same(authority, bound_) && live(authority, now());
}

bool EngineControl::bind(Authority authority) noexcept {
    const auto time = now();
    if (authority.owner == 0 || authority.owner <= bound_.owner
        || authority.context.engine == 0 || authority.context.session == 0
        || authority.context.format == 0 || !deadlineFits(time, ownerWatchdogUs)) return false;
    owner_.store(0);
    core_.stopOutput();
    engine_.store(authority.context.engine);
    session_.store(authority.context.session);
    format_.store(authority.context.format);
    lease_.store(time + ownerWatchdogUs);
    bound_ = authority;
    lastId_ = 0;
    owner_.store(authority.owner);
    return true;
}

bool EngineControl::heartbeat(Authority authority) noexcept {
    const auto time = now();
    if (!same(authority, bound_) || !live(authority, time) || !deadlineFits(time, ownerWatchdogUs))
        return false;
    lease_.store(time + ownerWatchdogUs);
    return true;
}

bool EngineControl::revoke(Authority authority) noexcept {
    // A known disconnect still invalidates a matching expired lease.
    if (!same(authority, bound_) || authority.owner == 0 || owner_.load() != authority.owner) return false;
    owner_.store(0);
    core_.stopOutput();
    return true;
}

bool EngineControl::stop(Authority authority) noexcept {
    if (!owns(authority)) return false;
    core_.stopOutput();
    return true;
}

Result EngineControl::submit(const Command& command) noexcept {
    return submitAt(command, now());
}

Result EngineControl::submitAt(const Command& command, std::uint64_t receivedUs) noexcept {
    Result result{};
    result.command = command;
    const auto time = now();
    result.receivedUs = receivedUs;
    if (!same(command.authority, bound_) || !live(command.authority, time))
        result.reason = Reason::staleAuthority;
    else if (command.id <= lastId_)
        result.reason = Reason::duplicate;
    else if (!valid(command) || receivedUs > time || !deadlineFits(receivedUs, nativeCommandUs))
        result.reason = Reason::badValue;
    else if (reserved_ - drained_ >= resultCapacity)
        result.reason = Reason::resultsFull;
    else {
        const auto position = published_.load(std::memory_order_relaxed);
        if (position - consumed_.load(std::memory_order_acquire) >= commandCapacity) {
            result.reason = Reason::queueFull;
            return result;
        }
        lastId_ = command.id;
        ++reserved_;
        result.outcome = Outcome::accepted;
        result.deadlineUs = result.receivedUs + nativeCommandUs;
        result.publishedUs = now();
        commands_[position % commandCapacity] = result;
        published_.store(position + 1, std::memory_order_release);
    }
    return result;
}

bool EngineControl::popResult(Result& result) noexcept {
    if (drained_ == completed_.load(std::memory_order_acquire)) return false;
    result = results_[drained_ % resultCapacity];
    ++drained_;
    return true;
}

void EngineControl::beginBlock(void* data, OutputControl& output) noexcept {
    auto& work = *static_cast<Work*>(data);
    auto& control = work.control;
    work.began = true;
    const bool current = control.live(work.authority, control.now());
    output.permitted = work.permission && current;
    if (current && control.mixOwner_ != work.authority.owner) {
        for (auto& slot : control.core_.slots_) slot.target = {};
        control.core_.resetRamps();
        control.mixOwner_ = work.authority.owner;
    }
    for (auto position = work.first; position != work.end; ++position) {
        auto& result = control.commands_[position % commandCapacity];
        const auto& command = result.command;
        const auto time = control.now();
        result.outcome = Outcome::rejected;
        result.examined = work.stamp;
        result.examinedUs = time;
        if (!same(command.authority, work.authority) || !control.live(command.authority, time)) {
            result.reason = Reason::staleAuthority;
        } else if (time >= result.deadlineUs) {
            result.reason = Reason::expired;
        } else if (command.kind == CommandKind::recover) {
            if (command.safetyRevision != control.core_.safetyRevision()) {
                result.reason = Reason::unsafeRevision;
            } else if (work.recovery || !output.permitted) {
                result.reason = Reason::outputUnavailable;
            } else if (!work.recoveryReady) {
                result.reason = Reason::streamNotReady;
            } else {
                work.recovery = &result;
                output.recoverRevision = command.safetyRevision;
            }
        } else if (command.kind == CommandKind::state || command.kind == CommandKind::peers) {
            applied(result, work.stamp, time);
        } else if (auto* slot = control.core_.slotFor(command.source)) {
            if (command.kind == CommandKind::gain) slot->target.gain = command.value;
            if (command.kind == CommandKind::pan) slot->target.pan = command.value;
            if (command.kind == CommandKind::mute) slot->target.muted = command.muted;
            applied(result, work.stamp, time);
        } else {
            result.reason = Reason::staleSource;
        }
    }
}

bool EngineControl::outputGate(void* data, bool recovering) noexcept {
    auto& work = *static_cast<Work*>(data);
    auto& control = work.control;
    const auto time = control.now();
    if (!work.permission || !control.live(work.authority, time)) {
        if (work.recovery) work.recovery->reason = Reason::staleAuthority;
        return false;
    }
    if (recovering && work.recovery) {
        if (time >= work.recovery->deadlineUs)
            work.recovery->reason = Reason::expired;
        else if (work.recovery->command.safetyRevision != control.core_.safetyRevision())
            work.recovery->reason = Reason::unsafeRevision;
        else
            work.recoveryCheckedUs = time;
        return work.recovery->reason == Reason::none;
    }
    return true;
}

ControlledBlock EngineControl::process(BlockStamp stamp, SourceBlockView sources,
                                       StereoOutputView out, bool outputPermission,
                                       bool recoveryReady, PostMixTap tap, CompletionTap completionTap,
                                       SupplyState supply) noexcept {
    const auto end = published_.load(std::memory_order_acquire);
    auto authority = active();
    // Keep a stale block from applying commands even if its views are valid.
    if (!same(authority, {stamp.context, authority.owner})) authority = {};
    Work work{*this, stamp, authority, outputPermission, recoveryReady, consumed_.load(std::memory_order_relaxed), end};
    auto report = core_.processWithHooks(stamp, sources, out, {false, 0, supply.supplyOut, supply.outBefore, supply.out, supply.lost},
                                        {&work, beginBlock, outputGate, tap});
    if (work.recovery) {
        if (report.status == BlockStatus::rendered)
            applied(*work.recovery, stamp, work.recoveryCheckedUs);
        else if (work.recovery->reason == Reason::none)
            work.recovery->reason = report.status == BlockStatus::noReadySources
                ? Reason::streamNotReady : Reason::unsafeRevision;
    }
    auto completion = completed_.load(std::memory_order_relaxed);
    for (auto position = work.first; position != work.end; ++position) {
        auto& result = commands_[position % commandCapacity];
        if (!work.began) {
            result.outcome = Outcome::rejected;
            result.reason = report.status == BlockStatus::staleContext
                ? Reason::staleAuthority : Reason::outputUnavailable;
        }
        if (result.outcome == Outcome::applied
            && (result.command.kind == CommandKind::state || result.command.kind == CommandKind::peers)) {
            for (std::size_t slot = 0; slot < maxSources; ++slot) result.mixes[slot] = core_.slots_[slot].target;
            result.meters = report.meters;
        }
        result.outputStatus = report.status;
        result.safetyRevision = report.safetyRevision;
        if (completionTap.read) completionTap.read(completionTap.data, result);
        results_[completion % resultCapacity] = result;
        ++completion;
    }
    consumed_.store(work.end, std::memory_order_release);
    completed_.store(completion, std::memory_order_release);
    return {report, authority};
}

bool EngineControl::canDeliver(const ControlledBlock& block) const noexcept {
    return block.audio.outputWritten && (block.audio.status == BlockStatus::rendered || block.audio.status == BlockStatus::held)
        && live(block.authority, now()) && block.audio.safetyRevision == core_.safetyRevision();
}

} // namespace jamroom::audio
