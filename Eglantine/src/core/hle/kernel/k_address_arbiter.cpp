// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <chrono>
#include "common/host_clock.h"
#include "core/arm/exclusive_monitor.h"
#include "core/core.h"
#include "core/hle/kernel/k_address_arbiter.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_scoped_scheduler_lock_and_sleep.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_thread_queue.h"
#include "core/hle/kernel/k_typed_address.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc_results.h"
#include "core/memory.h"
#include "common/logging.h"
#include "headless/logs_switch.h"

namespace Kernel {

KAddressArbiter::KAddressArbiter(Core::System& system_)
    : system{system_}
{}
KAddressArbiter::~KAddressArbiter() = default;

namespace {

// EDEN_NX2_ARBITER_SPIN_US=<n> (experiment): before a wait commits to blocking, spin for up to n
// microseconds re-reading the guest word while it still asks for a wait. Job systems hand work
// between cores many times a frame and most waits end within tens of microseconds (a racing
// game: ~65% of WaitForAddress calls under 80 us, 28 us on average); a wait whose word changes
// during the spin then takes the usual path, which finds the word changed under the scheduler lock
// and returns without blocking, as when it changed just before the call. A spin that times out
// blocks as before.
long long ArbiterSpinUs() {
    static const long long spin_us = [] {
        const char* const value = std::getenv("EDEN_NX2_ARBITER_SPIN_US");
        return value != nullptr ? std::strtoll(value, nullptr, 10) : 0LL;
    }();
    return spin_us;
}

template <typename StillWaits>
void SpinBeforeWait(StillWaits&& still_waits) {
    const long long spin_us = ArbiterSpinUs();
    if (spin_us <= 0) {
        return;
    }
    const auto deadline = Common::HostClock::now() + std::chrono::microseconds{spin_us};
    for (u32 round = 0;; ++round) {
        if (!still_waits()) {
            return;
        }
        for (int i = 0; i < 16; ++i) {
#if defined(__x86_64__) || defined(_M_X64)
            __builtin_ia32_pause();
#endif
        }
        if ((round & 15) == 15 && Common::HostClock::now() >= deadline) {
            return;
        }
    }
}

// (EglantinePS5) EDEN_ARBITER_FAST=0|1 (default 1): svcWaitForAddress returns ResultInvalidState
// without the scheduler lock when the guest word already fails the wait's condition (WaitIfEqual:
// it differs; WaitIfLessThan, with or without the decrement: it is not less). HOS reads the word
// under the lock, but guest stores to it do not take the lock, and the kernel's own writes to it
// (SignalToAddress's increment / modify, under the lock) are single atomic stores: the value read
// here was the word's value at one instant, where the locked read could have taken place, and the
// outcome (ResultInvalidState, nothing written, nothing queued) is what it returns then. The
// decrement only happens when the word is less than the value, which this path never sees. The
// termination check comes first, as under the lock. Anything else takes the usual path.
bool ArbiterFastEnabled() {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_ARBITER_FAST");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}

// Counted while logs are on, one line every ~10 s: what the waits and signals did.
struct ArbiterStats {
    std::atomic<u64> wait_fast{}, wait_locked_invalid{}, wait_timed_out{}, wait_blocked{},
        signals{}, signals_woke_none{};
    std::atomic<s64> next{};
};
ArbiterStats g_arbiter_stats;

void NoteArbiter(std::atomic<u64>& counter) {
    if (!::Eden::Logs::On()) {
        return;
    }
    counter.fetch_add(1, std::memory_order_relaxed);
    const s64 now = Common::HostClock::now().time_since_epoch().count();
    s64 due = g_arbiter_stats.next.load(std::memory_order_relaxed);
    if (now < due || !g_arbiter_stats.next.compare_exchange_strong(due, now + 10'000'000'000LL)) {
        return;
    }
    ArbiterStats& a = g_arbiter_stats;
    const u64 fast = a.wait_fast.exchange(0), invalid = a.wait_locked_invalid.exchange(0),
              timed_out = a.wait_timed_out.exchange(0), blocked = a.wait_blocked.exchange(0),
              signals = a.signals.exchange(0), none = a.signals_woke_none.exchange(0);
    if (due == 0) {
        return; // the first call only starts the clock
    }
    LOG_INFO(Kernel, "Address arbiter over ~10 s (EDEN_ARBITER_FAST {}): waits {} word changed "
             "without the lock, {} word changed under the lock, {} timed out at once, {} blocked; "
             "signals {}, {} of them woke nobody",
             ArbiterFastEnabled() ? 1 : 0, fast, invalid, timed_out, blocked, signals, none);
}

bool ReadFromUser(KernelCore& kernel, s32* out, KProcessAddress address) {
    *out = GetCurrentMemory(kernel).Read32(GetInteger(address));
    return true;
}

bool ReadFromUser(KernelCore& kernel, s64* out, KProcessAddress address) {
    auto& memory = GetCurrentMemory(kernel);
    const u64 addr = GetInteger(address);

    // Reject ranges that wrap past the end of the address space; the range check accepts them.
    if (addr + sizeof(s64) < addr || !memory.IsValidVirtualAddressRange(addr, sizeof(s64))) {
        return false;
    }

    *out = static_cast<s64>(memory.Read64(addr));
    return true;
}

bool DecrementIfLessThan(KernelCore& kernel, s32* out, KProcessAddress address, s32 value) {
    auto& monitor = GetCurrentProcess(kernel).GetExclusiveMonitor();
    const auto current_core = kernel.CurrentPhysicalCoreIndex();

    // NOTE: If scheduler lock is not held here, interrupt disable is required.
    // KScopedInterruptDisable di;

    // TODO(bunnei): We should call CanAccessAtomic(..) here.

    s32 current_value{};

    while (true) {
        // Load the value from the address.
        current_value =
            static_cast<s32>(monitor.ExclusiveRead32(current_core, GetInteger(address)));

        // Compare it to the desired one.
        if (current_value < value) {
            // If less than, we want to try to decrement.
            const s32 decrement_value = current_value - 1;

            // Decrement and try to store.
            if (monitor.ExclusiveWrite32(current_core, GetInteger(address),
                                         static_cast<u32>(decrement_value))) {
                break;
            }

            // If we failed to store, try again.
        } else {
            // Otherwise, clear our exclusive hold and finish
            monitor.ClearExclusive(current_core);
            break;
        }
    }

    // We're done.
    *out = current_value;
    return true;
}

bool UpdateIfEqual(KernelCore& kernel, s32* out, KProcessAddress address, s32 value,
                   s32 new_value) {
    auto& monitor = GetCurrentProcess(kernel).GetExclusiveMonitor();
    const auto current_core = kernel.CurrentPhysicalCoreIndex();

    // NOTE: If scheduler lock is not held here, interrupt disable is required.
    // KScopedInterruptDisable di;

    // TODO(bunnei): We should call CanAccessAtomic(..) here.

    s32 current_value{};

    // Load the value from the address.
    while (true) {
        current_value =
            static_cast<s32>(monitor.ExclusiveRead32(current_core, GetInteger(address)));

        // Compare it to the desired one.
        if (current_value == value) {
            // If equal, we want to try to write the new value.

            // Try to store.
            if (monitor.ExclusiveWrite32(current_core, GetInteger(address),
                                         static_cast<u32>(new_value))) {
                break;
            }

            // If we failed to store, try again.
        } else {
            // Otherwise, clear our exclusive hold and finish.
            monitor.ClearExclusive(current_core);
            break;
        }
    }

    // We're done.
    *out = current_value;
    return true;
}

class ThreadQueueImplForKAddressArbiter final : public KThreadQueue {
public:
    explicit ThreadQueueImplForKAddressArbiter(KernelCore& kernel, KAddressArbiter::ThreadTree* t)
        : KThreadQueue(kernel), m_tree(t) {}

    void CancelWait(KernelCore& kernel, KThread* waiting_thread, Result wait_result, bool cancel_timer_task) override {
        // If the thread is waiting on an address arbiter, remove it from the tree.
        if (waiting_thread->IsWaitingForAddressArbiter()) {
            m_tree->erase(m_tree->iterator_to(*waiting_thread));
            waiting_thread->ClearAddressArbiter();
        }

        // Invoke the base cancel wait handler.
        KThreadQueue::CancelWait(kernel, waiting_thread, wait_result, cancel_timer_task);
    }

private:
    KAddressArbiter::ThreadTree* m_tree{};
};

} // namespace

Result KAddressArbiter::Signal(uint64_t addr, s32 count) {
    // Perform signaling.
    s32 num_waiters{};
    {
        KScopedSchedulerLock sl(system.Kernel());

        auto it = m_tree.nfind_key({addr, -1});
        while ((it != m_tree.end()) && (count <= 0 || num_waiters < count) &&
               (it->GetAddressArbiterKey() == addr)) {
            // End the thread's wait.
            KThread* target_thread = std::addressof(*it);
            target_thread->EndWait(system.Kernel(), ResultSuccess);

            ASSERT(target_thread->IsWaitingForAddressArbiter());
            target_thread->ClearAddressArbiter();

            it = m_tree.erase(it);
            ++num_waiters;
        }
    }
    NoteArbiter(g_arbiter_stats.signals);
    if (num_waiters == 0) {
        NoteArbiter(g_arbiter_stats.signals_woke_none);
    }
    R_SUCCEED();
}

Result KAddressArbiter::SignalAndIncrementIfEqual(uint64_t addr, s32 value, s32 count) {
    // Perform signaling.
    s32 num_waiters{};
    {
        KScopedSchedulerLock sl(system.Kernel());

        // Check the userspace value.
        s32 user_value{};
        R_UNLESS(UpdateIfEqual(system.Kernel(), std::addressof(user_value), addr, value, value + 1),
                 ResultInvalidCurrentMemory);
        R_UNLESS(user_value == value, ResultInvalidState);

        auto it = m_tree.nfind_key({addr, -1});
        while ((it != m_tree.end()) && (count <= 0 || num_waiters < count) &&
               (it->GetAddressArbiterKey() == addr)) {
            // End the thread's wait.
            KThread* target_thread = std::addressof(*it);
            target_thread->EndWait(system.Kernel(), ResultSuccess);

            ASSERT(target_thread->IsWaitingForAddressArbiter());
            target_thread->ClearAddressArbiter();

            it = m_tree.erase(it);
            ++num_waiters;
        }
    }
    NoteArbiter(g_arbiter_stats.signals);
    if (num_waiters == 0) {
        NoteArbiter(g_arbiter_stats.signals_woke_none);
    }
    R_SUCCEED();
}

Result KAddressArbiter::SignalAndModifyByWaitingCountIfEqual(uint64_t addr, s32 value, s32 count) {
    // Perform signaling.
    s32 num_waiters{};
    {
        KScopedSchedulerLock sl(system.Kernel());

        auto it = m_tree.nfind_key({addr, -1});
        // Determine the updated value.
        s32 new_value{};
        if (count <= 0) {
            if (it != m_tree.end() && it->GetAddressArbiterKey() == addr) {
                new_value = value - 2;
            } else {
                new_value = value + 1;
            }
        } else {
            if (it != m_tree.end() && it->GetAddressArbiterKey() == addr) {
                auto tmp_it = it;
                s32 tmp_num_waiters{};
                while (++tmp_it != m_tree.end() && tmp_it->GetAddressArbiterKey() == addr) {
                    if (tmp_num_waiters++ >= count) {
                        break;
                    }
                }

                if (tmp_num_waiters < count) {
                    new_value = value - 1;
                } else {
                    new_value = value;
                }
            } else {
                new_value = value + 1;
            }
        }

        // Check the userspace value.
        s32 user_value{};
        bool succeeded{};
        if (value != new_value) {
            succeeded = UpdateIfEqual(system.Kernel(), std::addressof(user_value), addr, value, new_value);
        } else {
            succeeded = ReadFromUser(system.Kernel(), std::addressof(user_value), addr);
        }

        R_UNLESS(succeeded, ResultInvalidCurrentMemory);
        R_UNLESS(user_value == value, ResultInvalidState);

        while ((it != m_tree.end()) && (count <= 0 || num_waiters < count) &&
               (it->GetAddressArbiterKey() == addr)) {
            // End the thread's wait.
            KThread* target_thread = std::addressof(*it);
            target_thread->EndWait(system.Kernel(), ResultSuccess);

            ASSERT(target_thread->IsWaitingForAddressArbiter());
            target_thread->ClearAddressArbiter();

            it = m_tree.erase(it);
            ++num_waiters;
        }
    }
    NoteArbiter(g_arbiter_stats.signals);
    if (num_waiters == 0) {
        NoteArbiter(g_arbiter_stats.signals_woke_none);
    }
    R_SUCCEED();
}

Result KAddressArbiter::WaitIfLessThan(uint64_t addr, s32 value, bool decrement, s64 timeout) {
    // (EglantinePS5) EDEN_ARBITER_FAST: the word is not less, the wait is over (see above).
    if (ArbiterFastEnabled() && !GetCurrentThread(system.Kernel()).IsTerminationRequested()) {
        s32 word{};
        if (ReadFromUser(system.Kernel(), std::addressof(word), addr) && word >= value) {
            NoteArbiter(g_arbiter_stats.wait_fast);
            R_THROW(ResultInvalidState);
        }
    }
    if (timeout != 0) {
        SpinBeforeWait([&] {
            s32 word{};
            return ReadFromUser(system.Kernel(), std::addressof(word), addr) && word < value;
        });
    }
    // Prepare to wait.
    KThread* cur_thread = GetCurrentThreadPointer(system.Kernel());
    KHardwareTimer* timer{};
    ThreadQueueImplForKAddressArbiter wait_queue(system.Kernel(), std::addressof(m_tree));

    {
        KScopedSchedulerLockAndSleep slp{system.Kernel(), std::addressof(timer), cur_thread, timeout};

        // Check that the thread isn't terminating.
        if (cur_thread->IsTerminationRequested()) {
            slp.CancelSleep();
            R_THROW(ResultTerminationRequested);
        }

        // Read the value from userspace.
        s32 user_value{};
        bool succeeded{};
        if (decrement) {
            succeeded = DecrementIfLessThan(system.Kernel(), std::addressof(user_value), addr, value);
        } else {
            succeeded = ReadFromUser(system.Kernel(), std::addressof(user_value), addr);
        }

        if (!succeeded) {
            slp.CancelSleep();
            R_THROW(ResultInvalidCurrentMemory);
        }

        // Check that the value is less than the specified one.
        if (user_value >= value) {
            slp.CancelSleep();
            NoteArbiter(g_arbiter_stats.wait_locked_invalid);
            R_THROW(ResultInvalidState);
        }

        // Check that the timeout is non-zero.
        if (timeout == 0) {
            slp.CancelSleep();
            NoteArbiter(g_arbiter_stats.wait_timed_out);
            R_THROW(ResultTimedOut);
        }

        // Set the arbiter.
        cur_thread->SetAddressArbiter(std::addressof(m_tree), addr);
        m_tree.insert(*cur_thread);

        // Wait for the thread to finish.
        wait_queue.SetHardwareTimer(timer);
        cur_thread->BeginWait(system.Kernel(), std::addressof(wait_queue));
        cur_thread->SetWaitReasonForDebugging(ThreadWaitReasonForDebugging::Arbitration);
    }
    NoteArbiter(g_arbiter_stats.wait_blocked);

    // Get the result.
    return cur_thread->GetWaitResult();
}

Result KAddressArbiter::WaitIfEqual(uint64_t addr, s64 value, s64 timeout, bool is_64_bit) {
    // (EglantinePS5) EDEN_ARBITER_FAST: the word differs, the wait is over (see above).
    if (ArbiterFastEnabled() && !GetCurrentThread(system.Kernel()).IsTerminationRequested()) {
        s64 word{};
        bool read{};
        if (is_64_bit) {
            read = ReadFromUser(system.Kernel(), std::addressof(word), addr);
        } else {
            s32 word32{};
            read = ReadFromUser(system.Kernel(), std::addressof(word32), addr);
            word = word32;
        }
        if (read && word != value) {
            NoteArbiter(g_arbiter_stats.wait_fast);
            R_THROW(ResultInvalidState);
        }
    }
    if (timeout != 0) {
        SpinBeforeWait([&] {
            if (is_64_bit) {
                s64 word{};
                return ReadFromUser(system.Kernel(), std::addressof(word), addr) && word == value;
            }
            s32 word{};
            return ReadFromUser(system.Kernel(), std::addressof(word), addr) &&
                   s64{word} == value;
        });
    }
    // Prepare to wait.
    KThread* cur_thread = GetCurrentThreadPointer(system.Kernel());
    KHardwareTimer* timer{};
    ThreadQueueImplForKAddressArbiter wait_queue(system.Kernel(), std::addressof(m_tree));

    {
        KScopedSchedulerLockAndSleep slp{system.Kernel(), std::addressof(timer), cur_thread, timeout};

        // Check that the thread isn't terminating.
        if (cur_thread->IsTerminationRequested()) {
            slp.CancelSleep();
            R_THROW(ResultTerminationRequested);
        }

        // Read the value from userspace.
        s64 user_value{};
        bool succeeded{};
        if (is_64_bit) {
            succeeded = ReadFromUser(system.Kernel(), std::addressof(user_value), addr);
        } else {
            s32 user_value32{};
            succeeded = ReadFromUser(system.Kernel(), std::addressof(user_value32), addr);
            user_value = user_value32;
        }
        if (!succeeded) {
            slp.CancelSleep();
            R_THROW(ResultInvalidCurrentMemory);
        }

        // Check that the value is equal.
        if (value != user_value) {
            slp.CancelSleep();
            NoteArbiter(g_arbiter_stats.wait_locked_invalid);
            R_THROW(ResultInvalidState);
        }

        // Check that the timeout is non-zero.
        if (timeout == 0) {
            slp.CancelSleep();
            NoteArbiter(g_arbiter_stats.wait_timed_out);
            R_THROW(ResultTimedOut);
        }

        // Set the arbiter.
        cur_thread->SetAddressArbiter(std::addressof(m_tree), addr);
        m_tree.insert(*cur_thread);

        // Wait for the thread to finish.
        wait_queue.SetHardwareTimer(timer);
        cur_thread->BeginWait(system.Kernel(), std::addressof(wait_queue));
        cur_thread->SetWaitReasonForDebugging(ThreadWaitReasonForDebugging::Arbitration);
    }
    NoteArbiter(g_arbiter_stats.wait_blocked);

    // Get the result.
    return cur_thread->GetWaitResult();
}

} // namespace Kernel
