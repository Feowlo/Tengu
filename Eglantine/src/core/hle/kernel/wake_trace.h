// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// (EglantinePS5) EDEN_NX2_WAKE_LATE_MS=<n> (env.txt): one "late wake" line for every timed wait
// (SleepThread, WaitSynchronization, WaitForAddress, ... with a timeout) whose thread ran again
// n ms or more after its timeout was due, with the wake's timeline: when the hardware timer's event
// ran on HostTiming, when the thread became runnable and for which core, what that core was running
// then (guest thread, in which SVC or how long in guest code, or idle; a pinned thread there), when
// the core was interrupted and when it noticed, when it switched to the thread, and the threads the
// core ran in between. Off (unset or 0), the hooks are one predictable branch each.
#include <array>
#include <atomic>
#include <cstdlib>

#include "common/common_types.h"
#include "common/cpu_features.h"
#include "core/hardware_properties.h"

namespace Core {
class System;
}

namespace Kernel {
class KThread;
}

namespace Kernel::WakeTrace {

inline s64 ThresholdNs() {
    static const s64 ns = [] {
        const char* text = std::getenv("EDEN_NX2_WAKE_LATE_MS");
        return text != nullptr ? std::strtoll(text, nullptr, 10) * 1'000'000 : s64{0};
    }();
    return ns;
}

inline bool Enabled() {
    return ThresholdNs() > 0;
}

/// The hardware timer's clock (CoreTiming's global time: the TSC), in ns.
inline s64 Now() {
    return Common::g_wall_clock.GetTimeNS().count();
}

/// A thread's timed wait, from its registration to the thread's return (all times Now()).
struct ThreadWake {
    s64 due{};        ///< the timeout (0: no timed wait under way)
    s64 timer_task{}; ///< the hardware timer's event began on HostTiming (before the scheduler lock)
    s64 fired{};      ///< the timer task timed the wait out (0: not timed out)
    s64 runnable{};   ///< the thread went into the priority queue
    s64 switched{};   ///< a core switched to it
    s64 irq_raised{}, irq_noticed{}; ///< the run core's last interrupt before the switch
    s64 asked_since{};  ///< how long the asked core's thread had been in its SVC / in guest code
    u64 asked_running{}, front{}, pinned{}, prev{}; ///< thread ids
    u32 asked_svc{};    ///< the SVC the asked core's thread was in, plus 1 (0: guest code)
    u32 asked_switches{}; ///< the asked core's switch count at runnable
    s32 asked_core{-1}, run_core{-1};
    s32 asked_running_priority{}, front_priority{};
    bool asked_idle{};
    char waker[16]{}; ///< the host thread that made it runnable
};

struct Switch {
    std::atomic<s64> time{};
    std::atomic<u64> thread{};
    std::atomic<s32> priority{}; ///< -1: the idle thread
};

/// What a guest core does, written by its host thread and by its interrupters.
struct CoreState {
    std::atomic<s64> irq_raised{};         ///< the interrupt flag went up
    std::atomic<s64> irq_noticed{};        ///< the core acknowledged it (HandleInterrupt)
    std::atomic<s64> irq_noticed_raised{}; ///< when the acknowledged interrupt went up
    std::atomic<u32> svc{};                ///< the SVC its thread is in, plus 1 (0: none)
    std::atomic<s64> since{};              ///< since when (SVC entry; else the last SVC exit or switch)
    std::atomic<u32> switches{};
    std::array<Switch, 16> ring{};

    void Push(s64 time, u64 thread, s32 priority) {
        Switch& s = ring[switches.fetch_add(1, std::memory_order_relaxed) % ring.size()];
        s.time.store(time, std::memory_order_relaxed);
        s.thread.store(thread, std::memory_order_relaxed);
        s.priority.store(priority, std::memory_order_relaxed);
    }
};

inline std::array<CoreState, Core::Hardware::NUM_CPU_CORES> g_cores;
/// Threads pinned to their core by an interrupt while their user disable count was set.
inline std::atomic<u64> g_pins{};
/// When the hardware timer's event last began (HostTiming only).
inline s64 g_timer_task{};

/// At the end of an SVC, on its thread: the line, if the thread's timed wait ended late.
void Finish(Core::System& system, u32 svc, KThread& thread);

} // namespace Kernel::WakeTrace
