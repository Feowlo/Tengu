// SPDX-License-Identifier: GPL-3.0-or-later
// When the app crashes: a report in the logs folder, then the app starts again and the launcher
// says where the report is.
//
// A fatal signal (a bad memory access, an illegal instruction, abort) reaches a handler that
// writes logs/crash-YYYYMMDD-HHMMSS.txt: what failed and where, the registers, the app's code
// addresses found on the stack (the calls that led there), the thread, what was running and the
// memory left. It uses system calls and its own buffers only: the heap and the C library's
// streams may be what broke. A thread that has waited since startup then starts the app again
// (src/lifecycle.c). When that does not happen within a few seconds the signal takes its usual
// course, and the system handles the crash as it did before this existed.
//
// The report holds addresses, never memory contents. tools/symbolize-crash.py turns them into
// function names with the build's llvm-pie.elf.
//
// The guest cores' threads (CPUCore_N) also take the handler on a signal stack of their own
// (UseSignalStack): their code runs on the guest threads' fiber stacks, and a fault that leaves
// such a stack unusable (overflowed, or given back under the thread) is still reported there, and
// while a game starts the next start says the game couldn't start (Last::guest_start).
//
// Not covered: a crash before Install, and a stack overflow on a thread without a signal stack
// of its own (the handler needs the thread's own stack). Those end as before.
#pragma once

#include "app_name.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <pthread.h>
#include <string>
#include <string_view>

namespace Eden::Crash {
// Threads that named themselves (the SetCurrentThreadName hook, performance.cpp), for the
// report's "thread" line. Lock-free: the handler reads it on a thread that may hold any lock.
struct NamedThread {
    std::atomic<std::uintptr_t> thread{0};
    char name[24]{};
};
inline constexpr unsigned kNamedThreads = 192;
inline NamedThread named_threads[kNamedThreads];
inline std::atomic<unsigned> named_thread_count{0};

inline void NameThread(const char* name) noexcept {
    const auto self = (std::uintptr_t)pthread_self();
    const unsigned count = named_thread_count.load(std::memory_order_relaxed);
    NamedThread* entry = nullptr;
    // A finished thread's handle is given to a later thread, which takes over its entry.
    for (unsigned i = 0; i < kNamedThreads && i < count && !entry; ++i)
        if (named_threads[i].thread.load(std::memory_order_relaxed) == self) entry = &named_threads[i];
    // A full table starts over with its oldest entries.
    if (!entry) entry = &named_threads[named_thread_count.fetch_add(1, std::memory_order_relaxed) % kNamedThreads];
    entry->thread.store(0, std::memory_order_relaxed);
    std::size_t length = 0;
    for (; name && name[length] && length + 1 < sizeof(entry->name); ++length) entry->name[length] = name[length];
    entry->name[length] = '\0';
    entry->thread.store(self, std::memory_order_release);
}

// How the launcher is told of a report: its launch error is this, followed by the report's path
// (eglantineps5/eden_services.cpp).
inline constexpr std::string_view kNotice = "crash-report:";
// The same for a run that had Settings > Diagnostics > Logs off (logs_switch.h): no logs went with
// the report, and the launcher says turning them on gives more detail.
inline constexpr std::string_view kNoticeWithoutLogs = "crash-report-without-logs:";

// What the previous run left behind.
struct Last {
    std::string report;      // the report's path; empty when that run did not crash
    bool restarted = false;  // the handler started this process
    bool logs = true;        // that run wrote its logs (Settings > Diagnostics > Logs)
    // The crash was on a guest core's thread (CPUCore_N) before the game's first picture: the game
    // couldn't start (the launcher says so, StartFailedNotice), and whether it had mods on.
    bool guest_start = false;
    bool guest_mods = false;
};
// The launcher's words for a start that ended so (a whole "The game couldn't start because ..."
// sentence, eden_services.cpp translates it).
inline constexpr const char* kGuestStartCrashed =
    "The game couldn't start because " EDEN_APP_NAME " crashed while running the game's code. A crash report was saved.";
inline constexpr const char* kGuestStartCrashedMods =
    "The game couldn't start because " EDEN_APP_NAME " crashed while running the game's code with its mods. Try it with "
    "its mods switched off. A crash report was saved.";
inline const char* StartFailedNotice(const Last& last) noexcept {
    return !last.guest_start ? nullptr : last.guest_mods ? kGuestStartCrashedMods : kGuestStartCrashed;
}
// At startup, once the previous run's logs are set aside (stderr.prev.log, heap.prev.log): when
// that run ended with a report the launcher has not announced, those logs and Eden's own log
// move beside it (not when that run had logs off: they are an earlier run's), and the oldest of
// more than five reports go.
Last TakeLast(const std::string& logs_folder, const std::string& eden_log);

// Whether this process writes its logs now (logs_switch.h): a report written with logs off says so,
// and its note tells the next start not to move older logs beside it ("<report> <restart> nologs").
void SetLogs(bool on) noexcept;

// Once, on the main thread, when stderr and stdout go to their log files.
void Install(const std::string& logs_folder, const char* version, bool restarted);

// What is running, one line for the report. A game the user started also ends the watch for a
// crash right after a restart (which closes the app instead of starting it over and over).
void SetSession(const std::string& text, bool game) noexcept;

// The app found an error it cannot continue from (an exception nothing caught): the report says
// why, then the same course as for a signal. Does not return.
[[noreturn]] void Fail(const char* reason) noexcept;

// This thread takes the crash and fastmem handlers on a signal stack of its own (once a thread;
// the guest cores' threads, performance.cpp's thread-name hook). The fastmem handler (dynarmic's
// fault handler, headless/fastmem_handler.cpp) and the crash handler are installed with
// SA_ONSTACK, which changes nothing for a thread without one.
void UseSignalStack() noexcept;
inline constexpr std::size_t kSignalStackBytes = 512 * 1024;  // the fastmem handler's work runs there too

// The game that starts has mods on (main.cpp): a guest core's crash before its first picture says
// to try it without them.
void SetGameMods(bool on) noexcept;

// For the checks (tools/check-crash-report.py).
bool Readable(const void* address, std::size_t bytes) noexcept;
} // namespace Eden::Crash
