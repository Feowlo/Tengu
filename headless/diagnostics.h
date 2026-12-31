// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>
#include "closing.h"
#include "logs_switch.h"
#if defined(__PROSPERO__)
extern "C" int sceKernelDebugOutText(int, const char*);
#endif
namespace Eden {
// Only concise lifecycle/error text belongs here, never key or ticket contents.
inline void Report(const char* stage, const char* message) {
    // Settings > Diagnostics > Logs off (logs_switch.h): nothing, but an error still reaches the
    // kernel log.
    const bool logs = Logs::On();
    if (!logs && !Logs::ErrorStage(stage)) return;
    char line[1024];
    std::snprintf(line, sizeof(line), "[Tengu] %s: %.900s\n", stage, message);
    if (logs) std::fputs(line, stderr);
#if defined(__PROSPERO__)
    // Written out within a second, or at once when so set (log_flusher.h); flushing here would
    // wait for the storage.
    (void)sceKernelDebugOutText(0, line);
#else
    if (logs) std::fflush(stderr);
#endif
}
// The logs name no game and no player (a log is posted with a report of a fault): a game by its title ID, and a file
// that has none yet by its kind.
inline std::string NamelessFile(const std::string& path) {
    const std::size_t dot = path.rfind('.');
    const bool kind = dot != std::string::npos && path.find('/', dot) == std::string::npos && path.size() - dot <= 5;
    return kind ? "a " + path.substr(dot) + " file" : "a file or folder";
}
// A shutdown step with the milliseconds since the previous one (some games take 14-16 s).
inline void ReportStep(const char* stage, const char* message) {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point previous = Clock::now();
    const auto now = Clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - previous).count();
    previous = now;
    // The core's shutdown steps in the close's line (closing.h), without the word "Completed".
    if (std::string_view{stage} == "shutdown") {
        std::string_view step{message};
        if (step.starts_with("Completed ")) step.remove_prefix(10);
        Closing::Step(std::string{step}.c_str());
    }
    if (!Logs::On()) return;
    Report(stage, (std::string(message) + " (+" + std::to_string(ms) + " ms)").c_str());
}
}
