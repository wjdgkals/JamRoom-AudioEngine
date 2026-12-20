// SPDX-License-Identifier: GPL-3.0-or-later
#include "jamroom/control_client.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace jamroom::audio {

bool ControlClient::active(Result result) {
    return result == Result::requested || result == Result::accepted;
}

ControlClient::Entry* ControlClient::find(Id id) {
    if (!id) return nullptr;
    auto entry = std::find_if(entries_.begin(), entries_.end(),
                              [id](const auto& value) { return value.id == id; });
    return entry == entries_.end() ? nullptr : &*entry;
}

void ControlClient::invalidate_snapshot() {
    reconcile_ = true;
    snapshot_pending_ = 0;
    snapshot_parts_ = 0;
}

void ControlClient::settle_uncertain(Entry& entry, Result result) {
    entry.result = result;
    invalidate_snapshot();
    fail_closed_ |= entry.recovery;
}

bool ControlClient::bind(Generation generation, Millis now) {
    if (!generation.engine || generation.session <= generation_.session || !expire(now))
        return false;
    if (connected_) disconnect(now);
    generation_ = generation;
    connected_ = true;
    invalidate_snapshot();
    return true;
}

std::optional<ControlClient::Id> ControlClient::request(
    Id participant, Millis now, Millis timeout, bool recovery) {
    if (!expire(now) || !connected_ || !timeout ||
        timeout > std::numeric_limits<Millis>::max() - now ||
        issued_ == std::numeric_limits<Id>::max() || (recovery && (reconcile_ || fail_closed_)))
        return std::nullopt;
    auto entry = std::find_if(entries_.begin(), entries_.end(),
                              [](const Entry& value) { return !value.id; });
    if (entry == entries_.end()) {
        entry = std::find_if(entries_.begin(), entries_.end(), [](const Entry& value) {
            return !active(value.result) && value.result != Result::apply_unknown;
        });
    }
    if (entry == entries_.end()) return std::nullopt;
    *entry = Entry{++issued_, participant, now + timeout, Result::requested, false, recovery};
    return entry->id;
}

bool ControlClient::mark_sent(Id id, Millis now) {
    if (!expire(now) || !connected_) return false;
    auto* entry = find(id);
    if (!entry || entry->sent || entry->result != Result::requested) return false;
    entry->sent = true;
    return true;
}

bool ControlClient::acknowledge(Generation generation, Id participant, Id id, Result result,
                                Millis now) {
    if (!expire(now) || !connected_ || generation != generation_) return false;
    auto* entry = find(id);
    if (!entry || !entry->sent || entry->participant != participant ||
        !active(entry->result) || entry->result == result) return false;
    switch (result) {
    case Result::accepted:
    case Result::applied:
    case Result::rejected:
        entry->result = result;
        break;
    case Result::apply_unknown:
        settle_uncertain(*entry, result);
        break;
    default:
        return false;
    }
    return true;
}

bool ControlClient::expire(Millis now) {
    if (now < now_) return false;
    now_ = now;
    for (auto& entry : entries_) {
        if (!entry.id || !active(entry.result) || entry.deadline > now) continue;
        if (!entry.sent) entry.result = Result::expired_unsent;
        else settle_uncertain(entry, entry.result == Result::accepted
                                          ? Result::apply_unknown : Result::timeout);
    }
    return true;
}

bool ControlClient::disconnect(Millis now) {
    if (!expire(now) || !connected_) return false;
    connected_ = false;
    fail_closed_ = true;
    invalidate_snapshot();
    for (auto& entry : entries_) {
        if (entry.id && active(entry.result)) settle_uncertain(entry, Result::connection_lost);
    }
    return true;
}

std::optional<ControlClient::Id> ControlClient::begin_snapshot() {
    if (!connected_ || !reconcile_ || snapshot_issued_ == std::numeric_limits<Id>::max())
        return std::nullopt;
    snapshot_parts_ = 0;
    snapshot_pending_ = ++snapshot_issued_;
    return snapshot_pending_;
}

bool ControlClient::accept_snapshot(Generation generation, Id query, SnapshotPart part) {
    if (!connected_ || generation != generation_ || !query || query != snapshot_pending_)
        return false;
    const unsigned bit = part == SnapshotPart::state ? 1 : 2;
    if (snapshot_parts_ & bit) return false;
    snapshot_parts_ |= bit;
    if (snapshot_parts_ != 3) return true;
    for (auto& entry : entries_) {
        if (entry.result == Result::apply_unknown || entry.result == Result::timeout ||
            entry.result == Result::connection_lost)
            entry.result = Result::reconciled;
    }
    reconcile_ = false;
    snapshot_pending_ = 0;
    return true;
}

std::optional<ControlClient::Result> ControlClient::result(Id id) const {
    if (!id) return std::nullopt;
    for (const auto& entry : entries_) {
        if (entry.id == id) return entry.result;
    }
    return std::nullopt;
}

bool ControlClient::take_fail_closed_action() {
    return std::exchange(fail_closed_, false);
}

}  // namespace jamroom::audio
