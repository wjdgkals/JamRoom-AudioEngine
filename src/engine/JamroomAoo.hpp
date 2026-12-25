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
// Blocks played as zeros because they never came, among those the last
// aoo_sink_process() calls on this thread took; since the last call of this.
int jamroom_aoo_zeroed() noexcept;
// BL-014: where those blocks begin, in samples from the start of that
// process() output, oldest first; returns how many since the last call of this.
int jamroom_aoo_holes(std::int32_t (&at)[4]) noexcept;
