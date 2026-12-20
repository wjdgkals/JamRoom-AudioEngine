// SPDX-License-Identifier: GPL-3.0-or-later
// Windows waits for the real-time tools (p2win, p2dev). Not used by the
// engine itself: hosts inject a Sleeper into P2Engine.
//
// The default Windows timer tick is ~15.6 ms, so std::this_thread sleeps and
// Sleep() wake one tick late; P2 workers due every 5.3 ms (256 @ 48 kHz) then
// miss every deadline. TimerResolution raises the process timer to 1 ms for
// its lifetime (the device simulator's 0.5 ms sleeps depend on it), and
// winSleep waits on a high-resolution waitable timer per thread (Windows 10
// 1803+), as the Stage 4.5.3c-2a producer; Sleep() wakes 1-2 ms late even
// with timeBeginPeriod(1). Coarse wait to 0.5 ms before the time, then yield
// (hybrid) or one more short timer wait (sleep).
#pragma once
#ifndef _WIN32
#error "Windows only"
#endif

#include "P2Engine.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>

#include <algorithm>

namespace jamroom::audio::p2::wintimer {

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

inline HANDLE waitTimer() {
    thread_local const HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    return t;
}
inline void timerSleepUs(std::uint64_t us) {
    const HANDLE t = waitTimer();
    LARGE_INTEGER due;
    due.QuadPart = -std::max<LONGLONG>(1, LONGLONG(us) * 10);  // relative, 100 ns units
    if (t && SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(t, INFINITE);
    else SwitchToThread();
}
inline void winSleep(void*, std::uint64_t until, Wake wake) {
    for (;;) {
        const std::uint64_t now = steadyUs(nullptr);
        if (now >= until) return;
        const std::uint64_t left = until - now;
        if (left > 700) timerSleepUs(left - 500);
        else if (wake == Wake::hybrid) SwitchToThread();
        else { timerSleepUs(left); return; }
    }
}

struct TimerResolution {
    TimerResolution() { timeBeginPeriod(1); }
    ~TimerResolution() { timeEndPeriod(1); }
    TimerResolution(const TimerResolution&) = delete;
    TimerResolution& operator=(const TimerResolution&) = delete;
};

// Process CPU time (user + kernel) in seconds; std::clock() is wall time on MSVC.
inline double processCpuSeconds() {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0.0;
    const auto v = [](const FILETIME& f) { return double((std::uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 1e-7; };
    return v(k) + v(u);
}

}  // namespace jamroom::audio::p2::wintimer
