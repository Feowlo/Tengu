// SPDX-License-Identifier: GPL-3.0-or-later
// Settings > Diagnostics > Logs (settings_store.h, "diagnostics": { "logs": false }): whether the app
// writes its log files. Off by default: a write to the console's storage can take most of a second
// while it is busy, and a thread that logs then waits for it.
//
// Off: no log file is written or opened. stderr and stdout go to /dev/null (stderr.log and heap.log
// keep the last session that had logs), Eden's log (user/log/eden_log.txt) is not opened and its
// filter lets nothing below Critical be formatted, the alive record (alive.txt), the boot trace
// (boot-trace.txt) and result.tsv are not written, Eden::Report lines go nowhere (an error's line
// still reaches the kernel log), and the measurement threads that only feed the logs do not run
// (cpu seconds, the replay's hitch report and stall dumps, the hang watch, the periodic memory and
// frame lines). A crash still writes its report (crash_report.cpp), which then says logs were off.
//
// Written all the same, in builds for testing: logs/heat-log.txt (sensors.h, EDEN_HEAT_LOG; hud.h, kHeatByDefault).
//
// EDEN_LOGS=1 (/data/Tengu/env.txt, applied before main) turns logs on whatever the setting
// says, EDEN_LOGS=0 off: the test scripts set EDEN_LOGS=1.
//
// main.cpp decides at start (Decide) and again before each game (the setting may have changed in
// the launcher); On() is what this process does now.
#pragma once
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace Eden::Logs {
// True until main decides: what runs before that is as it always was.
inline std::atomic<bool> on_now{true};

inline bool On() noexcept { return on_now.load(std::memory_order_relaxed); }

// EDEN_LOGS (1 or 0) first, then the setting.
inline bool Decide(bool setting) noexcept {
    if (const char* value = std::getenv("EDEN_LOGS"); value != nullptr && (value[0] == '0' || value[0] == '1'))
        return value[0] == '1';
    return setting;
}

// With logs off, an Eden::Report line still reaches the kernel log when its stage names a failure
// ("boot failed", "terminate", "guest fault", "game error"...).
inline bool ErrorStage(const char* stage) noexcept {
    if (stage == nullptr) return false;
    for (const char* word : {"fail", "error", "fault", "fatal", "terminate", "crash"})
        if (std::strstr(stage, word) != nullptr) return true;
    return false;
}
} // namespace Eden::Logs
