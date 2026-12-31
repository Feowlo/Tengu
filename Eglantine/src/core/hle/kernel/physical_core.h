// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

#include "common/host_clock.h"
#include "core/arm/arm_interface.h"

namespace Kernel {
class KernelCore;
} // namespace Kernel

namespace Core {
class ExclusiveMonitor;
class System;
} // namespace Core

namespace Kernel {

class PhysicalCore {
public:
    PhysicalCore(KernelCore& kernel, std::size_t core_index);
    ~PhysicalCore();

    LICHII_NON_COPYABLE(PhysicalCore);
    LICHII_NON_MOVEABLE(PhysicalCore);

    // Execute guest code running on the given thread.
    void RunThread(KernelCore& kernel, KThread* thread);

    // Copy context from thread to current core.
    void LoadContext(const KThread* thread);
    void LoadSvcArguments(const KProcess& process, std::span<const uint64_t, 8> args);

    // Copy context from current core to thread.
    void SaveContext(KThread* thread) const;
    void SaveSvcArguments(KProcess& process, std::span<uint64_t, 8> args) const;

    // Copy floating point status registers to the target thread.
    void CloneFpuStatus(KThread* dst) const;

    // Log backtrace of current processor state.
    void LogBacktrace(KernelCore& kernel);

    // Wait for an interrupt.
    void Idle(KernelCore& kernel);

    // Interrupt this core.
    void Interrupt();

    // Clear this core's interrupt.
    void ClearInterrupt();

    // Check if this core is interrupted.
    bool IsInterrupted() const;

    // (EglantinePS5) The interrupt flag itself, for a hardware wait on it (Common::WaitForFlag):
    // svcSleepThread's in-place short sleep (svc_thread.cpp, EDEN_NX2_SLEEP_INPLACE_US) ends when
    // anything interrupts this core. Read only; Interrupt / ClearInterrupt still own it.
    const std::atomic<bool>& InterruptFlag() const {
        return m_is_interrupted;
    }

    // (EglantinePS5, gap_notes.h) `look` at the thread in game code on this core now, if there is one; it cannot leave
    // the core meanwhile. Not done when the core's lock is taken.
    template <typename F>
    void WithRunningThread(F&& look) {
        const std::unique_lock lock{m_guard, std::try_to_lock};
        if (lock.owns_lock() && m_current_thread != nullptr) {
            look(*m_current_thread);
        }
    }

    std::size_t CoreIndex() const {
        return m_core_index;
    }

private:
    const std::size_t m_core_index;
    // EDEN_NX2_IDLE_STATS=1: every 10 s, each core logs how often it went idle, how many of those
    // periods its poll caught, and how long blocked periods took to wake after the interrupt.
    const bool m_idle_stats;
    std::mutex m_guard;
    std::condition_variable m_on_interrupt;
    Core::ArmInterface* m_arm_interface{};
    KThread* m_current_thread{};
    std::atomic<bool> m_is_interrupted{};
    bool m_is_single_core{};

    std::chrono::nanoseconds m_idle_poll{};
    // EDEN_NX2_IDLE_STATS: when Interrupt last ran, and this core's idle periods since m_stats_start.
    // (EglantinePS5: on Common::HostClock, the TSC unless EDEN_HOST_TSC_CLOCK=0)
    std::atomic<Common::HostClock::rep> m_interrupt_time{};
    Common::HostClock::time_point m_stats_start{};
    u64 m_stats_idles{};
    u64 m_stats_polled{};
    std::chrono::nanoseconds m_stats_poll_sum{};
    std::vector<std::chrono::nanoseconds> m_stats_blocked_wakes;
    // (EglantinePS5) and of the polled ones: from Interrupt to the end of the poll.
    std::vector<std::chrono::nanoseconds> m_stats_polled_wakes;
};

} // namespace Kernel
