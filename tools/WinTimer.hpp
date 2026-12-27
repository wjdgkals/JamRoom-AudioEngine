// SPDX-License-Identifier: GPL-3.0-or-later
// Windows waits for the real-time tools: the same as a program that uses the
// engine gets (platform/windows/EngineHost.hpp), and the CPU time.
#pragma once
#ifndef _WIN32
#error "Windows only"
#endif

#include "EngineHost.hpp"

namespace jamroom::audio::p2::wintimer {

// Process CPU time (user + kernel) in seconds; std::clock() is wall time on MSVC.
inline double processCpuSeconds() {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0.0;
    const auto v = [](const FILETIME& f) { return double((std::uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 1e-7; };
    return v(k) + v(u);
}

}  // namespace jamroom::audio::p2::wintimer
