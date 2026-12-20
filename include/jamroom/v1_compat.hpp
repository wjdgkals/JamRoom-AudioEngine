// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <variant>

namespace jamroom::v1 {
enum class Op { hello, state, peers, volume, pan, mute, stop, recover };
enum class Phase { accepted, rejected, applied, unknown };
using Value = std::variant<std::monostate, double, bool>;

struct Request {
    Op op;
    int id;
    std::string peer;
    Value value;
    std::uint64_t safety;
    std::int64_t received_us = 0;
};

struct Applied {
    std::uint64_t block = 0;
    std::uint64_t safety = 1;
    bool connected = false;
    std::int64_t started_us = 0;
    std::int64_t applied_us = 0;
    const char* error = nullptr;
    std::int64_t apply_us = 0;
};

struct Reply {
    int id;
    Phase phase;
    const char* error;
    std::string peer;
    Value value;
    Applied applied;
    std::int64_t queued_us = 0;
    std::int64_t sent_us = 0;
    std::int64_t received_us = 0;
    bool output_blocked() const noexcept { return (applied.safety & 1u) != 0; }
};

enum class Outcome { replied, close };

// All methods execute on one IPC worker. The underlying core owns the slot and audio clock.
struct Port {
    virtual ~Port() = default;
    virtual std::int64_t now() = 0;
    virtual bool connected() = 0;
    virtual bool idle() = 0;
    virtual std::uint64_t safety() = 0;
    virtual void stop() = 0;
    virtual bool publish(const Request&, std::int64_t queued_us) = 0;
    virtual bool take(Applied&) = 0;
    virtual void wait() = 0;
    virtual bool send(const Reply&) = 0;
};

// The worker validates wire syntax, authentication, owner and epochs before calling this.
Outcome dispatch(Port&, const Request&);
}
