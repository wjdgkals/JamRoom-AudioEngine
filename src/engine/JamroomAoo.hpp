// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// APR-005: what the patched AOO sink (cmake/AooPatch.cmake) asks the engine
// before it requests a missing block again. Both run on the thread that calls
// aoo_sink_handle_message().
#include <cstdint>

struct JamroomResend {
    void* data{};
    bool (*may)(void* data, std::int32_t sequence) noexcept {};
    void (*asked)(void* data, std::int32_t sequence) noexcept {};
};
// The hooks for this thread (nullptr: none, AOO's own behaviour).
void jamroom_aoo_resend(const JamroomResend* hooks) noexcept;
// BL-014: a block played as zeros because it never came, among those
// aoo_sink_process() took on this thread: where it begins, in frames from the
// start of that call's output, and how many frames it lasts there. The sender's
// blocks need not have the size of the receiver's.
struct JamroomHole {
    std::int32_t at, frames;
};
inline constexpr int jamroomHolesMax = 64;
// Those since the last call of this, oldest first (valid until the next
// aoo_sink_process()); returns how many.
int jamroom_aoo_holes(const JamroomHole** first) noexcept;
