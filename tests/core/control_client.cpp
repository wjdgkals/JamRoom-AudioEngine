// SPDX-License-Identifier: GPL-3.0-or-later
#include "jamroom/control_client.hpp"

#include <cstdlib>

using Client = jamroom::audio::ControlClient;
using R = Client::Result;
using P = Client::SnapshotPart;

static void require(bool condition) {
    if (!condition) std::abort();
}

int main() {
    constexpr Client::Generation first{1, 4}, second{2, 5};
    Client client;
    require(client.bind(first, 0));
    auto snapshot = client.begin_snapshot().value();
    require(!client.accept_snapshot(second, snapshot, P::state));
    require(client.accept_snapshot(first, snapshot, P::peers));
    require(!client.accept_snapshot(first, snapshot, P::peers));
    require(client.needs_reconciliation());
    require(client.accept_snapshot(first, snapshot, P::state));
    require(!client.needs_reconciliation());

    const auto unsent = client.request(1, 1, 9).value();
    const auto timeout = client.request(1, 1, 9).value();
    const auto uncertain = client.request(1, 1, 9, true).value();
    require(!client.acknowledge(first, 1, unsent, R::applied, 2));
    require(client.mark_sent(timeout, 2));
    require(client.mark_sent(uncertain, 2));
    require(!client.acknowledge(first, 2, uncertain, R::received, 3));
    require(client.acknowledge(first, 1, uncertain, R::received, 3));
    require(!client.acknowledge(first, 1, uncertain, R::accepted, 3));
    require(!client.expire(2));
    require(client.expire(10));
    require(client.result(unsent) == R::expired_unsent);
    require(client.result(timeout) == R::timeout);
    require(client.result(uncertain) == R::apply_unknown);
    require(!client.acknowledge(first, 1, uncertain, R::applied, 11));
    require(!client.request(1, 11, 10, true));
    require(client.take_fail_closed_action());
    require(!client.take_fail_closed_action());

    snapshot = client.begin_snapshot().value();
    require(client.accept_snapshot(first, snapshot, P::state));
    const auto replacement = client.begin_snapshot().value();
    require(!client.accept_snapshot(first, snapshot, P::peers));
    require(client.accept_snapshot(first, replacement, P::peers));
    require(client.accept_snapshot(first, replacement, P::state));
    require(client.result(uncertain) == R::reconciled);

    const auto recovery = client.request(1, 12, 10, true).value();
    const auto applied = client.request(1, 12, 10).value();
    require(client.mark_sent(recovery, 12));
    require(client.mark_sent(applied, 12));
    require(client.acknowledge(first, 1, applied, R::applied, 12));
    require(!client.acknowledge(first, 1, applied, R::rejected, 12));
    require(client.disconnect(13));
    require(client.result(recovery) == R::connection_lost);
    require(client.take_fail_closed_action());
    require(client.bind(second, 14));
    require(!client.acknowledge(first, 1, recovery, R::applied, 14));
    require(!client.acknowledge(second, 1, recovery, R::applied, 14));
    require(!client.acknowledge(second, 1, 9999, R::applied, 14));
    require(client.needs_reconciliation());
    snapshot = client.begin_snapshot().value();
    require(client.accept_snapshot(second, snapshot, P::state));
    require(client.accept_snapshot(second, snapshot, P::peers));
    require(client.result(recovery) == R::reconciled);
    require(client.result(applied) == R::applied);

    Client completed;
    require(completed.bind(first, 0));
    const auto view = completed.begin_snapshot().value();
    require(completed.accept_snapshot(first, view, P::state));
    require(completed.accept_snapshot(first, view, P::peers));
    const auto confirmed = completed.request(1, 0, 10, true).value();
    require(completed.mark_sent(confirmed, 1));
    require(completed.acknowledge(first, 1, confirmed, R::applied, 2));
    require(completed.disconnect(3));
    require(completed.result(confirmed) == R::applied);
    require(completed.take_fail_closed_action());

    const auto rejected = client.request(1, 14, 10).value();
    require(client.mark_sent(rejected, 14));
    require(client.acknowledge(second, 1, rejected, R::rejected, 14));
    require(client.result(rejected) == R::rejected);
    for (int i = 0; i < 128; ++i) require(client.request(1, 14, 100).has_value());
    require(!client.request(1, 14, 100));
}
