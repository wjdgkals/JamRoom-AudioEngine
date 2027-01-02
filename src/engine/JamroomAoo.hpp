// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// APR-005: what the patched AOO sink (cmake/AooPatch.cmake) asks the engine
// before it requests a missing block again. Both run on the thread that calls
// aoo_sink_handle_message().
#include <cstdint>

// BL-013 C2: until switched off, aoo_sink_process() on this thread that has too
// little for its block plays nothing and leaves the stream as it is. `again`:
// this call repeats the one before, with the same tag.
void jamroom_aoo_attempt(bool on, bool again) noexcept;
// BL-013 C2: room for so many more blocks in the queues of this thread's sinks:
// all that was held up can come at once. The same value before every call.
void jamroom_aoo_room(int blocks) noexcept;

// BL-016: the sources set up on this thread use the better resampler
// (JamroomResampler.hpp). The same value before every call.
void jamroom_aoo_sinc(bool on) noexcept;

// BL-013 C4: until switched off, an attempt does not give up a missing block that
// others wait behind, either (jamroom_aoo_deadline). Returns the sequence of the
// block the calls since the last one of this stopped at (-1: none).
std::int32_t jamroom_aoo_hold(bool on) noexcept;

struct JamroomResend {
    void* data{};
    bool (*may)(void* data, std::int32_t sequence) noexcept {};
    void (*asked)(void* data, std::int32_t sequence) noexcept {};
    int after{};  // BL-013 C4: asked for once so many frames wait behind it, 1 to 3 blocks (0: AOO's own rule, 3 blocks)
    // BL-040: AOO's queue is full (`fill`: aoo_opt_buffer_fill_ratio). How many blocks
    // are queued beyond what the stream needs, and one of them was dropped. Below 0:
    // not known, AOO's own rule (all are dropped).
    int (*surplus)(void* data, float fill) noexcept {};
    void (*cut)(void* data) noexcept {};
};
// The hooks for this thread (nullptr: none, AOO's own behaviour).
void jamroom_aoo_resend(const JamroomResend* hooks) noexcept;
// BL-032: how many more parts of blocks aoo_source_handle_message() on this
// thread lets a sink ask for again; counted down, the rest is dropped (below 0
// then). nullptr: any number.
void jamroom_aoo_requests(int* left) noexcept;
// BL-057: while on, the next aoo_source_send() on this thread first drops what
// that source keeps to send again when a sink asks. Returns whether that is
// still to be done (it had none to drop it from, or it does not play).
bool jamroom_aoo_forget(bool on) noexcept;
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
