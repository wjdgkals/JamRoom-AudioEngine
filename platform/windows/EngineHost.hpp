// SPDX-License-Identifier: GPL-3.0-or-later
// What a program has to set up for P2Engine's workers (BL-045,
// docs/INTEGRATION.md). One EngineHost for as long as any engine lives:
//
//   EngineHost host;                       // before the first engine
//   if (!host.ok()) ...;                   // no network
//   P2Engine e(device, cfg, {nullptr, steadyUs}, EngineHost::sleeper());
//   e.setThreadInit(EngineHost::threadInit);  // before start()
//
// Windows: the default timer tick is ~15.6 ms, so std::this_thread sleeps and
// Sleep() may wake one tick late; P2 workers due every 5.3 ms (256 @ 48 kHz)
// then miss their deadlines. The sleeper waits on a high-resolution waitable
// timer per thread (Windows 10 1803+), as the Stage 4.5.3c-2a producer; Sleep()
// wakes 1-2 ms late even with timeBeginPeriod(1). Coarse wait to 0.5 ms before
// the time, then yield (hybrid) or one more short timer wait (sleep).
// Elsewhere the engine's own defaults are used and threadInit does nothing.
#pragma once
#include "P2Engine.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>
#include <avrt.h>
#endif

#include <algorithm>

namespace jamroom::audio::p2 {

#ifdef _WIN32
namespace wintimer {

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

// The process timer at 1 ms (what still uses Sleep(), such as SimDevice).
struct TimerResolution {
    TimerResolution() { timeBeginPeriod(1); }
    ~TimerResolution() { timeEndPeriod(1); }
    TimerResolution(const TimerResolution&) = delete;
    TimerResolution& operator=(const TimerResolution&) = delete;
};

}  // namespace wintimer
#endif

// Windows puts a computer to sleep after some minutes without keyboard or
// mouse, which is how it looks when someone plays. Hold one of these from
// joining a session to leaving it. The screen may still turn off, and the
// power button, a closed lid and an empty battery do what they always do.
// The request is the process's, not the calling thread's, and ends with it.
class KeepAwake {
public:
#ifdef _WIN32
    KeepAwake() {
        wchar_t why[] = L"Playing music with others";  // shown by `powercfg /requests`
        REASON_CONTEXT reason{};
        reason.Version = POWER_REQUEST_CONTEXT_VERSION;
        reason.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
        reason.Reason.SimpleReasonString = why;
        request_ = PowerCreateRequest(&reason);
        ok_ = request_ != INVALID_HANDLE_VALUE && PowerSetRequest(request_, PowerRequestSystemRequired);
    }
    ~KeepAwake() {
        if (ok_) PowerClearRequest(request_, PowerRequestSystemRequired);
        if (request_ != INVALID_HANDLE_VALUE) CloseHandle(request_);
    }
#else
    KeepAwake() {}
#endif
    KeepAwake(const KeepAwake&) = delete;
    KeepAwake& operator=(const KeepAwake&) = delete;
    bool ok() const noexcept { return ok_; }  // Windows took the request; elsewhere false, nothing is asked

private:
#ifdef _WIN32
    HANDLE request_{INVALID_HANDLE_VALUE};
#endif
    bool ok_{false};
};

class EngineHost {
public:
    EngineHost() {
#ifdef _WIN32
        WSADATA wsa{};
        ok_ = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
        unthrottled_ = unthrottle();
#endif
        if (ok_) aoo_initialize();
    }
    ~EngineHost() {
#ifdef _WIN32
        if (ok_) WSACleanup();
#endif
    }
    EngineHost(const EngineHost&) = delete;
    EngineHost& operator=(const EngineHost&) = delete;

    bool ok() const noexcept { return ok_; }
    // Windows took the request below. Informational: older versions do not know it.
    bool unthrottled() const noexcept { return unthrottled_; }

    static Sleeper sleeper() noexcept {
#ifdef _WIN32
        return {nullptr, wintimer::winSleep};
#else
        return {nullptr, steadySleep};
#endif
    }
    // For P2Engine::setThreadInit: the calling thread joins MMCSS "Pro Audio",
    // as a DAW's audio thread. 1 if it did; Windows takes it back when the
    // thread ends.
    static int threadInit() noexcept {
#ifdef _WIN32
        DWORD task = 0;
        return AvSetMmThreadCharacteristicsW(L"Pro Audio", &task) != nullptr ? 1 : 0;
#else
        return 0;
#endif
    }

private:
#ifdef _WIN32
    // While someone plays, the DAW is in front and this program's window is
    // covered. Windows 11 may then slow such a program down and ignore its timer
    // resolution. Asks for neither (SetProcessInformation, ProcessPowerThrottling).
    // Looked up by name: not in every SDK or Windows version.
    static bool unthrottle() noexcept {
        struct State { ULONG version, control, state; };
        constexpr int powerThrottling = 4;
        constexpr ULONG executionSpeed = 1, ignoreTimerResolution = 4;
        using Set = BOOL(WINAPI*)(HANDLE, int, void*, DWORD);
        const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        const auto set = kernel ? reinterpret_cast<Set>(reinterpret_cast<void*>(GetProcAddress(kernel, "SetProcessInformation"))) : nullptr;
        if (!set) return false;
        // Windows 10 knows only the first and refuses both together.
        for (const ULONG what : {executionSpeed | ignoreTimerResolution, executionSpeed}) {
            State s{1, what, 0};
            if (set(GetCurrentProcess(), powerThrottling, &s, sizeof s)) return true;
        }
        return false;
    }
    const wintimer::TimerResolution timer_;
#endif
    bool ok_{true}, unthrottled_{false};
};

}  // namespace jamroom::audio::p2
