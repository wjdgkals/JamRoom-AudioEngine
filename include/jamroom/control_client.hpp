// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace jamroom::audio {

// Single-owner, non-real-time client bookkeeping. Transport confirms transmission
// separately from queue removal. Time inputs share the client's monotonic clock.
class ControlClient {
public:
    using Id = std::uint64_t;
    using Millis = std::uint64_t;
    struct Generation {
        Id session{};
        Id engine{};
        bool operator==(const Generation& other) const {
            return session == other.session && engine == other.engine;
        }
        bool operator!=(const Generation& other) const { return !(*this == other); }
    };
    enum class Result {
        requested, accepted, received = accepted, applied, rejected,
        expired_unsent, timeout, apply_unknown, connection_lost, reconciled,
    };

    bool bind(Generation generation, Millis now);
    std::optional<Id> request(Id participant, Millis now, Millis timeout, bool recovery = false);
    bool mark_sent(Id id, Millis now);
    bool acknowledge(Generation generation, Id participant, Id id, Result result, Millis now);
    bool expire(Millis now);
    bool disconnect(Millis now);

    // The transport requests both authoritative parts with this same query ID.
    // A complete answer refreshes view only, with no attribution to a command.
    std::optional<Id> begin_snapshot();
    enum class SnapshotPart { state, peers };
    bool accept_snapshot(Generation generation, Id query, SnapshotPart part);
    std::optional<Result> result(Id id) const;
    bool needs_reconciliation() const { return reconcile_; }
    // The transport must revoke the connection owner on loss, including
    // loss after a previously confirmed recovery.
    bool take_fail_closed_action();

private:
    struct Entry {
        Id id{};
        Id participant{};
        Millis deadline{};
        Result result{};
        bool sent{};
        bool recovery{};
    };
    static bool active(Result result);
    Entry* find(Id id);
    void invalidate_snapshot();
    void settle_uncertain(Entry& entry, Result result);
    std::array<Entry, 128> entries_{};
    Generation generation_{};
    Id issued_{};
    Id snapshot_issued_{};
    Id snapshot_pending_{};
    Millis now_{};
    unsigned snapshot_parts_{};
    bool connected_{};
    bool reconcile_{};
    bool fail_closed_{};
};

}  // namespace jamroom::audio
