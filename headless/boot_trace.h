// SPDX-License-Identifier: GPL-3.0-or-later
// Diagnostic builds: a start-up trace for crashes reported by testers.
//
// Each line goes to the kernel log at once (prefix "[Tengu diag]") and is kept in memory.
// Before filesystem access exists, the lines are also written to /download0/boot-trace.txt with a
// plain synchronous write: no thread is started there, because the elevation helper accepts only a
// single-threaded process. Once the logs folder exists (Ready), the whole trace so far is written to
// <logs>/boot-trace.txt and every later line is appended and synced, so a crash leaves the last step
// on disk; the previous run's /download0 trace is kept beside it as boot-trace.sandbox-prev.txt.
// A fatal signal before the crash handler is installed is written to the trace too.
// The file stops at its cap (1 MiB, SetCap; log_caps.h): later lines reach the kernel log only.
//
// (EglantinePS5) Settings > Diagnostics > Logs off (logs_switch.h): from Ready on, no trace at all,
// in no file and not in the kernel log (a fatal signal before the crash handler still names itself
// there). The setting cannot be read before filesystem access, so Ready leaves a mark in the
// sandbox's folder (/download0/logs-off) that the next Begin reads: with it, Begin opens no
// /download0 trace and its lines wait in memory for Ready. EDEN_LOGS (env.txt, when readable that
// early) wins over the mark: 0 no trace from the start, 1 the /download0 trace as before.
#pragma once
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <string>
#include <unistd.h>

#include "diagnostics.h"

extern "C" int sysctlbyname(const char* name, void* old, size_t* old_length, const void* value, size_t length);

namespace Eden::BootTrace {
namespace detail {
inline std::string& Memory() {
    static std::string text;
    return text;
}
inline int& File() {
    static int fd = -1;
    return fd;
}
// (EglantinePS5) The trace's cap (SetCap; log_caps.h): past it, lines go to the kernel log only. Never
// rotated: the test scripts tell one run from the next by its first line.
inline size_t& Cap() {
    static size_t cap = size_t{1} << 20;
    return cap;
}
inline bool& Capped() {
    static bool capped = false;
    return capped;
}
// (EglantinePS5) Logs off: Line does nothing.
inline bool& Quiet() {
    static bool quiet = false;
    return quiet;
}
// The mark Ready leaves for the next Begin; with filesystem access the sandbox's folder is seen
// under /mnt/sandbox.
inline constexpr const char* kQuietMark = "/download0/logs-off";
inline constexpr const char* kQuietMarkOutside = "/mnt/sandbox/PPSA73648_000/download0/logs-off";
inline timespec& Start() {
    static timespec start = [] {
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        return now;
    }();
    return start;
}
inline long Milliseconds() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - Start().tv_sec) * 1000L + (now.tv_nsec - Start().tv_nsec) / 1000000L;
}
inline void WriteAll(int fd, const char* data, size_t length) {
    while (fd >= 0 && length > 0) {
        const ssize_t written = write(fd, data, length);
        if (written <= 0) {
            if (written < 0 && errno == EINTR) continue;
            return;
        }
        data += written;
        length -= static_cast<size_t>(written);
    }
}
inline void Emit(const char* line) {
#if defined(__PROSPERO__)
    (void)sceKernelDebugOutText(0, line);
#endif
}
// Before the crash handler: a fatal signal names itself in the trace and the kernel log, then the
// default action runs (the system's crash report). Only async-signal-safe calls.
inline void OnFatal(int signal, siginfo_t* info, void*) {
    char line[160];
    const int length = std::snprintf(line, sizeof(line), "[Tengu diag] +%ldms FATAL signal %d at %p (before the crash handler)\n",
                                     Milliseconds(), signal, info ? info->si_addr : nullptr);
    Emit(line);
    if (length > 0) WriteAll(File(), line, static_cast<size_t>(length));
    if (File() >= 0) (void)fsync(File());
    std::signal(signal, SIG_DFL);
    (void)raise(signal);
}
} // namespace detail

// One step: "+123ms text".
inline void Line(const char* format, ...) {
    if (detail::Quiet()) return;
    char body[700];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(body, sizeof(body), format, arguments);
    va_end(arguments);
    char line[800];
    const int length = std::snprintf(line, sizeof(line), "[Tengu diag] +%ldms %s\n", detail::Milliseconds(), body);
    if (length <= 0) return;
    detail::Emit(line);
    if (detail::Capped()) return;
    const size_t kept = static_cast<size_t>(length) < sizeof(line) ? static_cast<size_t>(length) : sizeof(line) - 1;
    const char* text = line;
    size_t size = kept;
    static const char kCapped[] = "[Tengu diag] the boot trace reached its cap: later lines are in the kernel log only\n";
    if (detail::Memory().size() + kept > detail::Cap()) {
        detail::Capped() = true;
        text = kCapped;
        size = sizeof(kCapped) - 1;
    }
    detail::Memory().append(text, size);
    if (detail::File() >= 0) {
        detail::WriteAll(detail::File(), text, size);
        (void)fsync(detail::File());
    }
}

// (EglantinePS5) The trace's cap in bytes (log_caps.h; EDEN_LOG_CAP_KB for a test).
inline void SetCap(size_t bytes) {
    if (bytes != 0) detail::Cap() = bytes;
}

// The first lines, before anything else runs: build, firmware, process.
inline void Begin(const char* version, const char* build) {
    (void)detail::Start();
    unsigned int sdk = 0;
    size_t size = sizeof(sdk);
    const bool known = sysctlbyname("kern.sdk_version", &sdk, &size, nullptr, 0) == 0;
    struct sigaction action{};
    action.sa_sigaction = detail::OnFatal;
    action.sa_flags = SA_SIGINFO;
    for (int signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) (void)sigaction(signal, &action, nullptr);
    // EDEN_LOGS=0: nothing. Logs off at the last start (Ready's mark): no file until Ready knows
    // the setting (the lines wait in memory).
    const char* const forced = std::getenv("EDEN_LOGS");
    if (forced != nullptr && forced[0] == '0') {
        detail::Quiet() = true;
        return;
    }
    if ((forced != nullptr && forced[0] == '1') || access(detail::kQuietMark, F_OK) != 0) {
        // The sandbox's own folder: written synchronously, no thread. The previous run's trace is kept.
        (void)std::rename("/download0/boot-trace.txt", "/download0/boot-trace.prev.txt");
        detail::File() = open("/download0/boot-trace.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    }
    Line("diagnostic build %s (%s), firmware sdk_version %s0x%08x, pid %d, uid %d/%d", version, build,
         known ? "" : "unknown ", sdk, static_cast<int>(getpid()), static_cast<int>(getuid()), static_cast<int>(geteuid()));
}

// The logs folder exists: the trace moves there and stays open, synced after every line. Logs off
// (logs: Settings > Diagnostics > Logs, logs_switch.h): no trace from here on, and the mark for the
// next Begin. Called again before a game when the setting changed.
inline void Ready(const std::string& logs_folder, bool filesystem_access, bool logs = true) {
    const char* const mark = filesystem_access ? detail::kQuietMarkOutside : detail::kQuietMark;
    if (!logs) {
        detail::Quiet() = true;
        if (detail::File() >= 0) close(detail::File());
        detail::File() = -1;
        detail::Memory().clear();
        detail::Memory().shrink_to_fit();
        if (access(mark, F_OK) != 0) {
            const int made = open(mark, O_WRONLY | O_CREAT, 0666);
            if (made >= 0) close(made);
        }
        return;
    }
    detail::Quiet() = false;
    (void)unlink(mark);
    if (!filesystem_access) {
        Line("no filesystem access: the trace stays in /download0 (only the kernel log can be collected)");
        return;
    }
    const std::string path = logs_folder + "/boot-trace.txt";
    (void)std::rename(path.c_str(), (logs_folder + "/boot-trace.prev.txt").c_str());
    // The last run's sandbox trace (that run may have died before it had filesystem access), copied
    // where it can be fetched; with filesystem access the sandbox is seen under /mnt/sandbox.
    if (int previous = open("/mnt/sandbox/PPSA73648_000/download0/boot-trace.prev.txt", O_RDONLY); previous >= 0) {
        const int copy = open((logs_folder + "/boot-trace.sandbox-prev.txt").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        char buffer[4096];
        for (ssize_t got; (got = read(previous, buffer, sizeof(buffer))) > 0;) detail::WriteAll(copy, buffer, static_cast<size_t>(got));
        if (copy >= 0) close(copy);
        close(previous);
    }
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        Line("could not open %s: %s", path.c_str(), std::strerror(errno));
        return;
    }
    if (detail::File() >= 0) close(detail::File());
    detail::File() = fd;
    detail::WriteAll(fd, detail::Memory().data(), detail::Memory().size());
    (void)fsync(fd);
    Line("trace file %s", path.c_str());
}
} // namespace Eden::BootTrace
