// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// BL-017: Ctrl+C or the window's close button ends a console session like the
// key q: the summary is written, the peers are told. Construct it before the
// log and it is destroyed after it, when everything is written; only then may
// the window close. Windows itself waits about 5 s at most.
// One at a time. Without Windows only Ctrl+C, and not in the background.
#include "OperatorKeys.hpp"

#include <atomic>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#else
#include <csignal>
#endif

namespace jamroom::audio::p2 {

class ConsoleSession {
public:
    explicit ConsoleSession(OperatorKeys& key) {
        done() = false;
        to() = &key;
#ifdef _WIN32
        SetConsoleCtrlHandler(onConsole, TRUE);
#else
        if (std::signal(SIGINT, onInterrupt) == SIG_IGN) std::signal(SIGINT, SIG_IGN);  // started in the background
#endif
    }
    ~ConsoleSession() { done() = true; }
    ConsoleSession(const ConsoleSession&) = delete;
    ConsoleSession& operator=(const ConsoleSession&) = delete;

private:
    static std::atomic<OperatorKeys*>& to() { static std::atomic<OperatorKeys*> k{nullptr}; return k; }
    static std::atomic<bool>& done() { static std::atomic<bool> d{false}; return d; }
#ifdef _WIN32
    static BOOL WINAPI onConsole(DWORD what) {
        to().load()->put('q');
        if (what == CTRL_C_EVENT || what == CTRL_BREAK_EVENT) return TRUE;
        for (int i = 0; i < 400 && !done(); ++i) Sleep(10);  // the window closes when this returns
        return TRUE;
    }
#else
    static void onInterrupt(int) { to().load()->put('q'); }
#endif
};

}  // namespace jamroom::audio::p2
