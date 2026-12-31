// SPDX-License-Identifier: GPL-3.0-or-later
// Development builds: crash-app.txt in the app folder asks for a crash, to test the crash report
// (crash_report.h) on a console. Its one word says how: segv (a bad write on the thread that
// reads the file), thread (the same on a new thread), abort, throw (an exception nothing
// catches), or overflow (a thread named as a guest core runs out of stack: reported on its own
// signal stack, crash_report.h UseSignalStack).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>

#include "crash_report.h"

namespace Eden::Crash {
inline void BadWrite() {
    static volatile std::uintptr_t address = 16;
    *reinterpret_cast<volatile int*>(address) = 1;
}

[[gnu::noinline]] inline int Bottomless(volatile char* above, int depth) {
    static volatile int never = -1;
    volatile char frame[4096];
    frame[0] = static_cast<char>(depth);
    frame[sizeof(frame) - 1] = above ? above[0] : 0;
    if (depth == never) return 0;
    return Bottomless(frame, depth + 1) + frame[0];
}

inline void DevelopmentRequest(const std::string& marker) {
    std::string how;
    {
        std::ifstream file(marker);
        if (!(file >> how)) return;
    }
    std::remove(marker.c_str());
    std::fprintf(stderr, "EDEN_DEV_CRASH how=%s\n", how.c_str());
    if (how == "abort") std::abort();
    if (how == "throw") std::thread([] { throw std::runtime_error("development crash request"); }).detach();
    else if (how == "thread") std::thread(BadWrite).detach();
    else if (how == "overflow")
        std::thread([] {
            NameThread("CPUCore_9");
            UseSignalStack();
            std::printf("%d\n", Bottomless(nullptr, 0));
        }).detach();
    else BadWrite();
}
} // namespace Eden::Crash
