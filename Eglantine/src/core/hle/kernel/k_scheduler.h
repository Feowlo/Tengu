// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"
#include "core/hle/kernel/global_scheduler_context.h"
#include "core/hle/kernel/k_priority_queue.h"
#include "core/hle/kernel/k_scheduler_lock.h"
#include "core/hle/kernel/k_scoped_lock.h"
#include "core/hle/kernel/k_spin_lock.h"
#include "core/hle/kernel/k_thread.h"

namespace Common {
class Fiber;
}

namespace Core {
class System;
}

namespace Kernel {

class KernelCore;
class KInterruptTaskManager;
class KProcess;
class KThread;
class KScopedDisableDispatch;
class KScopedSchedulerLock;
class KScopedSchedulerLockAndSleep;

class KScheduler final {
public:
    LICHII_NON_COPYABLE(KScheduler);
    LICHII_NON_MOVEABLE(KScheduler);

    using LockType = KAbstractSchedulerLock<KScheduler>;

    explicit KScheduler(KernelCore& kernel);
    ~KScheduler();

    void Initialize(KernelCore& kernel, KThread* main_thread, KThread* idle_thread, s32 core_id);
    void Activate(KernelCore& kernel);
    void OnThreadStart(KernelCore& kernel);
    void Unload(KernelCore& kernel, KThread* thread);
    void Reload(KernelCore& kernel, KThread* thread);

    void SetInterruptTaskRunnable(KernelCore& kernel);
    void RequestScheduleOnInterrupt(KernelCore& kernel);
    void PreemptSingleCore(KernelCore& kernel);

    u64 GetIdleCount() {
        return m_state.idle_count;
    }

    KThread* GetIdleThread() const {
        return m_idle_thread;
    }

    bool IsIdle() const {
        return m_current_thread.load() == m_idle_thread;
    }

    KThread* GetPreviousThread() const {
        return m_state.prev_thread;
    }

    KThread* GetSchedulerCurrentThread() const {
        return m_current_thread.load();
    }

    s64 GetLastContextSwitchTime() const {
        return m_last_context_switch_time;
    }

    // Static public API.
    static bool CanSchedule(KernelCore& kernel) {
        return GetCurrentThread(kernel).GetDisableDispatchCount() == 0;
    }
    static bool IsSchedulerLockedByCurrentThread(KernelCore& kernel) {
        return kernel.GlobalSchedulerContext().m_scheduler_lock.IsLockedByCurrentThread();
    }

    static bool IsSchedulerUpdateNeeded(KernelCore& kernel) {
        return kernel.GlobalSchedulerContext().m_scheduler_update_needed;
    }
    static void SetSchedulerUpdateNeeded(KernelCore& kernel) {
        kernel.GlobalSchedulerContext().m_scheduler_update_needed = true;
    }
    static void ClearSchedulerUpdateNeeded(KernelCore& kernel) {
        kernel.GlobalSchedulerContext().m_scheduler_update_needed = false;
    }

    static void DisableScheduling(KernelCore& kernel);
    static void EnableScheduling(KernelCore& kernel, u64 cores_needing_scheduling);
    // (EglantinePS5) The same with the current thread already looked up (the scheduler lock's).
    static void DisableScheduling(KernelCore& kernel, KThread* cur_thread);
    static void EnableScheduling(KernelCore& kernel, u64 cores_needing_scheduling, KThread* cur_thread);

    static u64 UpdateHighestPriorityThreads(KernelCore& kernel);

    // (EglantinePS5) For a long SVC: is another thread to run on this core, and let it (this thread goes on when it is its turn
    // again). A thread of the emulator's own, or one that must not be switched now: no. The caller holds no host mutex and no lock
    // that a thread with a host mutex may wait for.
    static bool EdenSwitchPending(KernelCore& kernel);
    static bool EdenSwitchNow(KernelCore& kernel);

    static void ClearPreviousThread(KernelCore& kernel, KThread* thread);

    static void OnThreadStateChanged(KernelCore& kernel, KThread* thread, ThreadState old_state);
    static void NoteWakeRunnable(KernelCore& kernel, KThread* thread);
    static void OnThreadPriorityChanged(KernelCore& kernel, KThread* thread, s32 old_priority);
    static void OnThreadAffinityMaskChanged(KernelCore& kernel, KThread* thread,
                                            const KAffinityMask& old_affinity, s32 old_core);

    static void RotateScheduledQueue(KernelCore& kernel, s32 core_id, s32 priority);
    static void RescheduleCores(KernelCore& kernel, u64 cores_needing_scheduling);

    static void YieldWithoutCoreMigration(KernelCore& kernel);
    static void YieldWithCoreMigration(KernelCore& kernel);
    static void YieldToAnyThread(KernelCore& kernel);

    /// (EglantinePS5) EDEN_YIELD_FAST: a yield of `thread` (the current thread, of `process`,
    /// on physical core `core`) that would change nothing, completed without the scheduler lock.
    /// True when it was (the yield is over); false when the caller must take the normal path.
    /// `with_migration`: svcSleepThread(-1) (YieldWithCoreMigration), else (0) without.
    static bool TryYieldWithoutChange(KernelCore& kernel, KThread& thread, KProcess& process,
                                      s32 core, bool with_migration, bool note_misses = true);
    /// (EglantinePS5) EDEN_YIELD_INLINE: svcSleepThread(`ns`) from the JIT's SVC callback, the
    /// thread still in the JIT. True when it was a yield (0 or -1) that changes nothing, now done
    /// (the JIT carries on after the SVC); false when the SVC must leave the JIT as usual.
    static bool TryYieldInline(KernelCore& kernel, s64 ns);
    /// Whether EDEN_YIELD_FAST is on (default on), and EDEN_YIELD_INLINE (default on: no-op
    /// yields handled inside the JIT's SVC callback, without leaving the JIT).
    static bool YieldFastEnabled();
    static bool YieldInlineEnabled();
    /// Counted while logs are on: which way yields went, one line every ~10 s.
    enum class YieldOutcome : u8 {
        Inline,         // the no-op check in the JIT's SVC callback
        Fast,           // the no-op check in svcSleepThread
        Memo,           // HOS's own check: nothing scheduled in the process since a no-op yield
        FullNoChange,   // the lock taken, nothing changed
        FullRecheck,    // the lock taken, nothing changed, a migration blocked for now
        FullRotated,    // another thread of the same priority now first on the core
        FullMigrated,   // a thread pulled from another core
        FullNotRunnable,
        MissSequence,   // fast check: the scheduler lock taken meanwhile
        MissSamePriority, // fast check: another thread of the same priority on the core
        MissSuggestion,   // fast check: a thread that could migrate here
        MissOther,        // fast check: a reschedule pending, a state not runnable, ...
        Count,
    };
    static void NoteYield(YieldOutcome outcome, s32 core);

    /// (EglantinePS5) Whether `thread`, running on `core`, is all that wants that core: nothing
    /// else is scheduled there, and every thread that could migrate to it is running on its own
    /// core. Takes the scheduler lock. (svcSleepThread's in-place short sleep, svc_thread.cpp.)
    static bool OnlyThreadForCore(KernelCore& kernel, s32 core, const KThread* thread);

private:
    // Static private API.
    static KSchedulerPriorityQueue& GetPriorityQueue(KernelCore& kernel) {
        return kernel.GlobalSchedulerContext().m_priority_queue;
    }
    static u64 UpdateHighestPriorityThreadsImpl(KernelCore& kernel);

    static void RescheduleCurrentHLEThread(KernelCore& kernel);

    // Instanced private API.
    void ScheduleImpl(KernelCore& kernel);
    void ScheduleImplFiber(KernelCore& kernel);
    void SwitchThread(KernelCore& kernel, KThread* next_thread);

    void Schedule(KernelCore& kernel);
    void ScheduleOnInterrupt(KernelCore& kernel);

    void RescheduleOtherCores(KernelCore& kernel, u64 cores_needing_scheduling);
    void RescheduleCurrentCore(KernelCore& kernel);
    void RescheduleCurrentCore(KernelCore& kernel, KThread* cur_thread);
    void RescheduleCurrentCoreImpl(KernelCore& kernel);
    void RescheduleCurrentCoreImpl(KernelCore& kernel, KThread* cur_thread);

    u64 UpdateHighestPriorityThread(KernelCore& kernel, KThread* thread);

private:
    friend class KScopedDisableDispatch;

    struct SchedulingState {
        std::atomic<bool> needs_scheduling{false};
        bool interrupt_task_runnable{false};
        bool should_count_idle{false};
        u64 idle_count{0};
        KThread* highest_priority_thread{nullptr};
        void* idle_thread_stack{nullptr};
        std::atomic<KThread*> prev_thread{nullptr};
        KInterruptTaskManager* interrupt_task_manager{nullptr};
    };

    SchedulingState m_state;
    bool m_is_active{false};
    s32 m_core_id{0};
    s64 m_last_context_switch_time{0};
    KThread* m_idle_thread{nullptr};
    std::atomic<KThread*> m_current_thread{nullptr};
    std::shared_ptr<Common::Fiber> m_switch_fiber{};
    KThread* m_switch_cur_thread{};
    KThread* m_switch_highest_priority_thread{};
    bool m_switch_from_schedule{};
};

class KScopedSchedulerLock : public KScopedLock<KScheduler::LockType> {
public:
    explicit KScopedSchedulerLock(KernelCore& kernel)
        : KScopedLock(kernel.GlobalSchedulerContext().m_scheduler_lock) {}
    ~KScopedSchedulerLock() = default;
};

} // namespace Kernel
