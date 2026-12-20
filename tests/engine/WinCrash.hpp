// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Test executables on Windows: a crash prints its exception code and a
// symbolized stack to stderr (dbghelp, PDB next to the executable) before
// the process dies, so a CI log shows where. Nothing on other platforms.
// Output is unbuffered so the last line before a crash is in the log.

#include <cstdio>

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>

namespace jamroom::audio::testing {

inline LONG WINAPI crashReport(EXCEPTION_POINTERS* e) {
    const auto code = e->ExceptionRecord->ExceptionCode;
    // First-chance C++ exceptions and debugger notifications are not crashes.
    if (code == 0xE06D7363u || code == DBG_PRINTEXCEPTION_C || code == 0x4001000Au) return EXCEPTION_CONTINUE_SEARCH;
    if ((code & 0xF0000000u) != 0xC0000000u) return EXCEPTION_CONTINUE_SEARCH;  // errors only
    std::fprintf(stderr, "CRASH exception=0x%08lx address=%p\n", (unsigned long)code, e->ExceptionRecord->ExceptionAddress);
    const HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(proc, nullptr, TRUE);
    void* frames[48];
    const USHORT n = CaptureStackBackTrace(0, 48, frames, nullptr);
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
    for (USHORT i = 0; i < n; ++i) {
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD ldisp = 0;
        const auto a = reinterpret_cast<DWORD64>(frames[i]);
        const bool named = SymFromAddr(proc, a, &disp, sym) != FALSE;
        const bool lined = SymGetLineFromAddr64(proc, a, &ldisp, &line) != FALSE;
        // File names only, never a full path.
        const char* file = "";
        if (lined && line.FileName) {
            file = line.FileName;
            for (const char* p = line.FileName; *p; ++p)
                if (*p == '\\' || *p == '/') file = p + 1;
        }
        std::fprintf(stderr, "CRASH  #%u %s+0x%llx %s:%lu\n", unsigned(i), named ? sym->Name : "?", (unsigned long long)disp,
                     file, lined ? (unsigned long)line.LineNumber : 0ul);
    }
    std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

inline void installCrashReport() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    AddVectoredExceptionHandler(1, crashReport);
}

}  // namespace jamroom::audio::testing
#else
namespace jamroom::audio::testing {
inline void installCrashReport() {}
}  // namespace jamroom::audio::testing
#endif
