// SPDX-License-Identifier: GPL-3.0-or-later
#include "jamroom/v1_compat.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace jamroom::v1 {
namespace {
constexpr std::int64_t wait_us = 400000;

bool mix(Op op) { return op == Op::volume || op == Op::pan || op == Op::mute; }

const char* validate(const Request& request, std::uint64_t safety) {
    if (request.op == Op::recover && ((safety & 1u) == 0 || request.safety != safety))
        return "safety_generation_changed";
    if (!mix(request.op)) return nullptr;
    if (request.peer.empty() || request.peer.size() > 18 ||
        request.peer.find_first_not_of("0123456789") != std::string::npos ||
        request.peer.find_first_not_of('0') == std::string::npos) return "invalid_peer";
    if (request.op == Op::mute)
        return std::holds_alternative<bool>(request.value) ? nullptr : "invalid_value";
    const auto* value = std::get_if<double>(&request.value);
    const double minimum = request.op == Op::pan ? -1.0 : 0.0;
    return value && std::isfinite(*value) && *value >= minimum && *value <= 1.0
        ? nullptr : "invalid_value";
}
}

Outcome dispatch(Port& port, const Request& request) {
    const bool hello = request.op == Op::hello;
    std::string peer = mix(request.op) ? request.peer : std::string{};
    Value wireValue = request.value;
    const auto reply = [&](Phase phase, const char* error, Applied applied = {}, std::int64_t queued = 0) {
        const auto value = mix(request.op) && applied.block != 0 ? wireValue : Value{};
        return port.send({request.id, phase, error, peer, value, applied, queued, port.now(),
                          request.received_us});
    };
    if (request.op == Op::stop) port.stop();
    if (const auto* error = validate(request, port.safety()))
        return reply(Phase::rejected, error) ? Outcome::replied : Outcome::close;
    if (mix(request.op)) {
        peer.erase(0, peer.find_first_not_of('0'));
        if (const auto* numeric = std::get_if<double>(&request.value))
            wireValue = static_cast<double>(static_cast<float>(*numeric));
    }
    if (!port.idle())
        return reply(Phase::rejected, "busy") && !hello ? Outcome::replied : Outcome::close;
    if (!hello && !reply(Phase::accepted, nullptr)) return Outcome::close;

    const auto queued = port.now();
    const auto deadline = (std::min)(queued, std::numeric_limits<std::int64_t>::max() - wait_us) + wait_us;
    if (!port.publish(request, queued)) return Outcome::close; // ACCEPTED cannot be retracted.
    while (port.now() < deadline) {
        if (!port.connected()) return Outcome::close;
        Applied applied;
        if (port.take(applied)) {
            const bool sent = reply(applied.error ? Phase::rejected : Phase::applied, applied.error, applied, queued);
            return sent && !(hello && applied.error) ? Outcome::replied : Outcome::close;
        }
        port.wait();
    }
    if (hello || request.op == Op::recover) port.stop();
    return reply(Phase::unknown, "apply_unknown") && !hello ? Outcome::replied : Outcome::close;
}
}
