// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// BL-017: device names on the command line and in the console of Windows.
// JUCE has them in UTF-8 (DeviceRequest too). A console program is given its
// arguments, and its output is read, in the code page of the system: on a
// Korean Windows the usual Korean name of the speakers would be shown as other
// characters, and typed correctly it would not be found. Names only: a path for fopen() stays in the code page.
#ifndef _WIN32
#error "Windows only"
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>

#include <string>

namespace jamroom::audio::p2 {

// Argument `i` of this program in UTF-8. `given` (argv[i]) if Windows does not
// divide the command line as the C library did.
inline std::string utf8Argument(int i, int argc, const char* given) {
    std::string s = given;
    int n = 0;
    if (wchar_t** const w = CommandLineToArgvW(GetCommandLineW(), &n)) {
        if (n == argc && i < n) {
            const int size = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, nullptr, 0, nullptr, nullptr);
            if (size > 0) {
                s.resize(std::size_t(size));
                WideCharToMultiByte(CP_UTF8, 0, w[i], -1, s.data(), size, nullptr, nullptr);
                s.pop_back();  // the terminating zero
            }
        }
        LocalFree(w);
    }
    return s;
}

// The console reads our output as UTF-8 while this lives, then as before.
class Utf8Console {
public:
    Utf8Console() : before_(GetConsoleOutputCP()) { if (before_) SetConsoleOutputCP(CP_UTF8); }
    ~Utf8Console() { if (before_) SetConsoleOutputCP(before_); }
    Utf8Console(const Utf8Console&) = delete;
    Utf8Console& operator=(const Utf8Console&) = delete;
private:
    UINT before_;  // 0: no console
};

}  // namespace jamroom::audio::p2
