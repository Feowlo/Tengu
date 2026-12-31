// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstdlib>

#include "common/cpu_features.h"

namespace Common {

/// (EglantinePS5) A steady clock for the guest cores' hot paths (the idle poll, WaitForFlag's
/// hardware wait, the address arbiter's spin): the invariant TSC through Common::g_wall_clock, the
/// clock CoreTiming, the hardware timer and the guest's counters already read. On the console
/// std::chrono::steady_clock::now() is a system call, ~0.88 us each (EDEN_PERF_DIAGNOSTIC_CLOCK:
/// 1000 calls in 885 us against 26 us for the TSC), and a guest core read it three times or more
/// every time it went idle (~21,000 times a second over the six, bench-gt-1p's trace).
/// EDEN_HOST_TSC_CLOCK=0: steady_clock as before (also where the wall clock is not the native TSC).
/// Monotonic and in nanoseconds either way; its epoch is its own, so its time points only meet
/// its own (a distinct clock type keeps them apart from steady_clock's at compile time).
struct HostClock {
    using duration = std::chrono::nanoseconds;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::time_point<HostClock>;
    static constexpr bool is_steady = true;

    static bool UsesTsc() {
        static const bool on = [] {
            const char* value = std::getenv("EDEN_HOST_TSC_CLOCK");
            return !(value != nullptr && value[0] == '0') && g_wall_clock.IsNative();
        }();
        return on;
    }

    static time_point now() {
        return time_point{UsesTsc() ? g_wall_clock.GetTimeNS()
                                    : std::chrono::duration_cast<duration>(
                                          std::chrono::steady_clock::now().time_since_epoch())};
    }
};

} // namespace Common
