// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <x86intrin.h>
#include "common/logging.h"
#include <cstdlib>
#include "common/assert.h"
#include "core/hle/kernel/k_interrupt_manager.h"
#include "core/hle/kernel/k_spin_lock.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/physical_core.h"

namespace Kernel {

// The scheduler lock's acquire wait, hold and release (reschedule) times.
namespace SchedulerLockStats {
inline std::atomic<u64> takes{}, wait_ns{}, hold_ns{}, update_ns{}, release_ns{}, next{};
// EDEN_SCHED_LOCK_STATS=1 (env.txt), on its own: the thread stats' hooks run under this lock.
inline bool Enabled() {
    static const bool enabled = std::getenv("EDEN_SCHED_LOCK_STATS") != nullptr;
    return enabled;
}
inline u64 Now() {
    return __rdtsc();
}
inline void MaybeLog(u64 now) {
    u64 due = next.load(std::memory_order_relaxed);
    if (now < due || !next.compare_exchange_strong(due, now + 10ULL * 1600'000'000ULL) || due == 0) {
        return;
    }
    const u64 n = takes.exchange(0);
    if (n == 0) return;
    LOG_INFO(Kernel, "Scheduler lock over ~10 s: {} takes, mean wait {} TSC ticks, hold {} (update {}), release {}",
             n, wait_ns.exchange(0) / n, hold_ns.exchange(0) / n, update_ns.exchange(0) / n, release_ns.exchange(0) / n);
}
} // namespace SchedulerLockStats

class KernelCore;
class GlobalSchedulerContext;

template <typename SchedulerType>
class KAbstractSchedulerLock {
public:
    explicit KAbstractSchedulerLock(KernelCore& kernel) : m_kernel{kernel} {}

    bool IsLockedByCurrentThread() const {
        return m_owner_thread == GetCurrentThreadPointer(m_kernel);
    }

    // (EglantinePS5) A sequence number for readers that do not take the lock (KScheduler's
    // lock-free yield check, EDEN_YIELD_FAST): odd while the lock is held, bumped on every take
    // and release. Everything the lock guards (the priority queue, each core's highest priority
    // thread, thread priorities, active cores, states, the process scheduled count) is written only
    // while it is odd, so a reader that sees the same even number before and after its reads saw
    // that state as it was at one instant: a consistent snapshot, as if read under the lock.
    u64 ReadSequenceBegin() const {
        return m_sequence.load(std::memory_order_acquire);
    }
    bool ReadSequenceValid(u64 begin) const {
        std::atomic_thread_fence(std::memory_order_acquire);
        return (begin & 1) == 0 && m_sequence.load(std::memory_order_relaxed) == begin;
    }

    void Lock() {
        // (EglantinePS5) The current thread once: each lookup is an emulated thread-local on the
        // PS5 (__emutls_get_address), and the lock is taken some 100,000 times a second.
        KThread* const cur_thread = GetCurrentThreadPointer(m_kernel);
        if (m_owner_thread.load(std::memory_order_relaxed) == cur_thread) {
            // If we already own the lock, the lock count should be > 0.
            // For debug, ensure this is true.
            ASSERT(m_lock_count > 0);
        } else {
            // Otherwise, we want to disable scheduling and acquire the spinlock.
            SchedulerType::DisableScheduling(m_kernel, cur_thread);
            if (SchedulerLockStats::Enabled()) {
                const u64 start = SchedulerLockStats::Now();
                m_spin_lock.Lock();
                m_acquired = SchedulerLockStats::Now();
                SchedulerLockStats::wait_ns.fetch_add(m_acquired - start, std::memory_order_relaxed);
            } else {
                m_spin_lock.Lock();
            }

            // Odd: the guarded state may change from here on.
            m_sequence.store(m_sequence.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);

            ASSERT(m_lock_count == 0);
            ASSERT(m_owner_thread == nullptr);

            // Take ownership of the lock.
            m_owner_thread = cur_thread;
        }

        // Increment the lock count.
        m_lock_count++;
    }

    void Unlock() {
        KThread* const cur_thread = GetCurrentThreadPointer(m_kernel);
        ASSERT(m_owner_thread.load(std::memory_order_relaxed) == cur_thread);
        ASSERT(m_lock_count > 0);

        // Release an instance of the lock.
        if ((--m_lock_count) == 0) {
            // Perform a memory barrier here.
            std::atomic_thread_fence(std::memory_order_seq_cst);

            // We're no longer going to hold the lock. Take note of what cores need scheduling.
            const u64 update_start = SchedulerLockStats::Enabled() ? SchedulerLockStats::Now() : 0;
            const u64 cores_needing_scheduling =
                SchedulerType::UpdateHighestPriorityThreads(m_kernel);
            if (update_start) {
                SchedulerLockStats::update_ns.fetch_add(SchedulerLockStats::Now() - update_start, std::memory_order_relaxed);
            }

            // Note that we no longer hold the lock, and unlock the spinlock.
            const u64 acquired = m_acquired;
            m_owner_thread = nullptr;
            // Even again: the state is settled (after the highest priority threads' update).
            m_sequence.store(m_sequence.load(std::memory_order_relaxed) + 1, std::memory_order_release);
            m_spin_lock.Unlock();

            // Enable scheduling, and perform a rescheduling operation.
            if (SchedulerLockStats::Enabled()) {
                const u64 released = SchedulerLockStats::Now();
                SchedulerType::EnableScheduling(m_kernel, cores_needing_scheduling, cur_thread);
                const u64 end = SchedulerLockStats::Now();
                SchedulerLockStats::takes.fetch_add(1, std::memory_order_relaxed);
                SchedulerLockStats::hold_ns.fetch_add(acquired ? released - acquired : 0, std::memory_order_relaxed);
                SchedulerLockStats::release_ns.fetch_add(end - released, std::memory_order_relaxed);
                SchedulerLockStats::MaybeLog(end);
            } else {
                SchedulerType::EnableScheduling(m_kernel, cores_needing_scheduling, cur_thread);
            }
        }
    }

private:
    friend class GlobalSchedulerContext;

    KernelCore& m_kernel;
    KAlignedSpinLock m_spin_lock{};
    s32 m_lock_count{};
    u64 m_acquired{};
    std::atomic<KThread*> m_owner_thread{};
    // On a cache line of its own: lock-free readers poll it while other cores take the lock.
    alignas(64) std::atomic<u64> m_sequence{};
};

} // namespace Kernel
