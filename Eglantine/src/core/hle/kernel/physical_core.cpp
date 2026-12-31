#include "headless/boot_watch.h"
#include "headless/guest_fault.h"
#include "headless/performance.h"
#include "core/arm/debug.h"
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <x86intrin.h>
#include <array>
#include <atomic>
#include <functional>
#include <string>
#include <chrono>
#include <cstdlib>
#include <thread>
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hardware_properties.h"
#include "core/causal_delay.h"
#include "core/debugger/debugger.h"
#include "core/hle/kernel/gap_notes.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/nx2_loop_probe.h"
#include "core/hle/kernel/nx2_thread_stats.h"
#include "core/hle/kernel/physical_core.h"
#include "core/hle/kernel/svc.h"
#include "core/hle/kernel/wake_trace.h"

namespace Kernel {

namespace {
// (EglantinePS5) Stretches where every guest core idles at once (the game waits for something no guest thread does:
// a timer, a service, the GPU), for the renderer's hitch report (eden_guest_all_idle_take): how long, and which host
// thread's interrupt ended the longest (the thread that made a guest thread runnable again: HostTiming for a timer,
// a service's thread, the renderer's). A counter of idle cores, the start of the stretch, and the name of the thread
// that interrupted a core while all idled (Common::CurrentThreadName, read only then).
constexpr int GuestCores = static_cast<int>(Core::Hardware::NUM_CPU_CORES);
std::atomic<int> g_idle_cores{0};
std::atomic<s64> g_all_idle_since{0};
std::atomic<u64> g_all_idle_ns{0}, g_all_idle_max_ns{0}, g_all_idle_count{0};
std::atomic<const char*> g_all_idle_waker{nullptr}, g_all_idle_max_waker{nullptr};
} // namespace

PhysicalCore::PhysicalCore(KernelCore& kernel, std::size_t core_index)
    : m_core_index{core_index}, m_idle_stats{std::getenv("EDEN_NX2_IDLE_STATS") != nullptr}
{
    m_is_single_core = !kernel.IsMulticore();
    GapNotes::AddCore(this);
}
PhysicalCore::~PhysicalCore() {
    GapNotes::RemoveCore(this);
}

void PhysicalCore::RunThread(KernelCore& kernel, Kernel::KThread* thread) {
    auto* process = thread->GetOwnerProcess();
    auto& system = kernel.System();
    auto* interface = process->GetArmInterface(m_core_index);

    interface->Initialize();

    const auto EnterContext = [&]() {
        // Lock the core context.
        std::scoped_lock lk{m_guard};

        // Check if we are already interrupted. If we are, we can just stop immediately.
        if (m_is_interrupted) {
            return false;
        }

        // Mark that we are running.
        m_arm_interface = interface;
        m_current_thread = thread;

        // Acquire the lock on the thread parameters.
        // This allows us to force synchronization with Interrupt.
        interface->LockThread(thread);

        return true;
    };

    const auto ExitContext = [&]() {
        // Save the JIT context back to the thread so the debugger can
        // read the current register state. Debug halt paths (step,
        // breakpoint, watchpoint) return from RunThread without going
        // through the scheduler's Unload/SaveContext.
        if (system.DebuggerEnabled()) {
            interface->GetContext(thread->GetContext());
        }

        // Unlock the thread.
        interface->UnlockThread(thread);

        // Lock the core context.
        std::scoped_lock lk{m_guard};

        // On exit, we no longer are running.
        m_arm_interface = nullptr;
        m_current_thread = nullptr;
    };

    while (true) {
        // If the thread is scheduled for termination, exit.
        if (thread->HasDpc() && thread->IsTerminationRequested()) {
            thread->Exit(kernel);
        }

        // Notify the debugger and go to sleep if a step was performed
        // and this thread has been scheduled again.
        if (thread->GetStepState() == StepState::StepPerformed) {
            system.GetDebugger().NotifyThreadStopped(thread);
            thread->RequestSuspend(kernel, SuspendType::Debug);
            return;
        }

        // Otherwise, run the thread.
        Core::HaltReason hr{};
        {
            // If we were interrupted, exit immediately.
            if (!EnterContext()) {
                return;
            }

            if (thread->GetStepState() == StepState::StepPending) {
                hr = interface->StepThread(thread);

                if (True(hr & Core::HaltReason::StepThread)) {
                    thread->SetStepState(StepState::StepPerformed);
                }
            } else {
                const long causal_pct = Core::Causal::JitPercent();
                const auto causal_start = causal_pct ? std::chrono::steady_clock::now()
                                                     : std::chrono::steady_clock::time_point{};
                // (EglantinePS5) Until the game's first picture: how long its code runs, the boot
                // monitor's sign that a quiet start still works (headless/boot_watch.h). One relaxed
                // load once the game shows a picture.
                const bool booting = ::Eden::BootWatch::Booting();
                const auto run_start = booting ? Common::HostClock::now() : Common::HostClock::time_point{};
                hr = interface->RunThread(thread);
                if (Nx2LoopProbe::Wanted(thread)) {
                    Nx2LoopProbe::Sample(*interface, m_core_index);
                }
                if (booting) {
                    ::Eden::BootWatch::GuestRan(static_cast<u64>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(Common::HostClock::now() - run_start).count()));
                }
                if (causal_pct) {
                    Core::Causal::Spin(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now() - causal_start)
                                           .count() *
                                       causal_pct / 100);
                }
            }

            ExitContext();
        }

        // Determine why we stopped.
        // If a step completed successfully, skip other halt reason handlers
        // the step takes priority (e.g. step may also set InstructionBreakpoint
        // if the next instruction happens to be a breakpoint).
        const bool step_completed = True(hr & Core::HaltReason::StepThread)
                                    && thread->GetStepState() == StepState::StepPerformed;
        const bool supervisor_call = !step_completed && True(hr & Core::HaltReason::SupervisorCall);
        const bool prefetch_abort = !step_completed && True(hr & Core::HaltReason::PrefetchAbort);
        const bool breakpoint = !step_completed && True(hr & Core::HaltReason::InstructionBreakpoint);
        const bool data_abort = !step_completed && True(hr & Core::HaltReason::DataAbort);
        const bool interrupt = !step_completed && True(hr & Core::HaltReason::BreakLoop);

        // Since scheduling may occur here, we cannot use any cached
        // state after returning from calls we make.

        // Notify the debugger and go to sleep if a breakpoint was hit,
        // or if the thread is unable to continue for any reason.
        if (breakpoint || prefetch_abort) {
            if (breakpoint) {
                interface->RewindBreakpointInstruction();
                // RewindBreakpointInstruction sets the JIT state to the
                // saved breakpoint context. Update the thread context to
                // match, since ExitContext already saved the post-execution
                // state.
                interface->GetContext(thread->GetContext());
            }
            if (system.DebuggerEnabled()) {
                system.GetDebugger().NotifyThreadStopped(thread);
            } else {
                interface->LogBacktrace(process);
                if (prefetch_abort)
                    ::Eden::RecordGuestFault("guest thread " + Core::GetThreadName(thread).value_or("?") +
                                             " jumped to an unmapped address");
            }
            thread->RequestSuspend(kernel, SuspendType::Debug);
            return;
        }

        // Notify the debugger and go to sleep on data abort.
        if (data_abort) {
            if (system.DebuggerEnabled()) {
                if (const auto* watchpoint = interface->HaltedWatchpoint()) {
                    system.GetDebugger().NotifyThreadWatchpoint(thread, *watchpoint);
                } else {
                    system.GetDebugger().NotifyThreadStopped(thread);
                }
            } else if (::Eden::BootWatch::Booting()) {
                // (EglantinePS5) Parked for good with no debugger: before the game's first picture,
                // a start that failed (headless/boot_watch.h).
                ::Eden::BootWatch::Fail(::Eden::BootWatch::Kind::crashed, 0,
                                        "guest thread " + Core::GetThreadName(thread).value_or("?") +
                                            " stopped on a data abort");
            }
            thread->RequestSuspend(kernel, SuspendType::Debug);
            return;
        }

        // Handle system calls.
        if (supervisor_call) {
            if (Nx2ThreadStats::TakeStackDump()) {
                Nx2ThreadStats::DumpStacks(kernel, process);
            }
            // Perform call.
            Core::Causal::Spin(Core::Causal::SvcNs());
            // (EglantinePS5) EDEN_NX2_WAKE_LATE_MS: the SVC this core's thread is in. The call can
            // switch fibers: it may return on another core (this one's entry ends at its switch).
            // (EglantinePS5) EDEN_NX2_FRAME_PATH_MS: the thread's time in SVCs on a core
            const bool frame_path = FramePath::Enabled();
            if (frame_path) {
                thread->FramePathInSvc() = true;
                FramePath::SvcEnter(m_core_index);
            }
            const bool wake_trace = WakeTrace::Enabled();
            if (wake_trace) {
                WakeTrace::CoreState& state = WakeTrace::g_cores[m_core_index];
                state.since.store(WakeTrace::Now(), std::memory_order_relaxed);
                state.svc.store(interface->GetSvcNumber() + 1, std::memory_order_relaxed);
            }
            SCOPE_EXIT {
                if (frame_path) {
                    thread->FramePathInSvc() = false;
                    FramePath::SvcLeave(kernel.CurrentPhysicalCoreIndex());
                }
                if (wake_trace) {
                    WakeTrace::CoreState& state = WakeTrace::g_cores[kernel.CurrentPhysicalCoreIndex()];
                    state.svc.store(0, std::memory_order_relaxed);
                    state.since.store(WakeTrace::Now(), std::memory_order_relaxed);
                }
            };
            if (!Nx2ThreadStats::g_enabled) {
                Svc::Call(system, interface->GetSvcNumber());
            } else {
                // EDEN_NX2_GUEST_THREAD_STATS: per SVC, the calls and the TSC time of those that did
                // not block (under 80 us: 128k ticks), every ~10 s.
                static std::array<std::atomic<u64>, 256> calls{}, quick{}, ticks{};
                static std::atomic<u64> next{};
                // (The call takes the whole number: the NVN hook's is 0x10000, counted with 0.)
                const u32 number = interface->GetSvcNumber() & 0xff;
                const u64 start = __rdtsc();
                Svc::Call(system, interface->GetSvcNumber());
                const u64 end = __rdtsc();
                calls[number].fetch_add(1, std::memory_order_relaxed);
                if (end - start < 128'000) {
                    quick[number].fetch_add(1, std::memory_order_relaxed);
                    ticks[number].fetch_add(end - start, std::memory_order_relaxed);
                }
                if (u64 due = next.load(); end >= due && next.compare_exchange_strong(due, end + 16'000'000'000ULL) && due != 0) {
                    std::array<std::pair<u64, u32>, 256> order{};
                    std::array<u64, 256> count{}, fast{};
                    for (u32 k = 0; k < 256; ++k) {
                        count[k] = calls[k].exchange(0);
                        fast[k] = quick[k].exchange(0);
                        order[k] = {ticks[k].exchange(0), k};
                    }
                    std::sort(order.begin(), order.end(), std::greater<>{});
                    std::string line;
                    for (int k = 0; k < 12 && order[k].first; ++k) {
                        const auto [total, id] = order[k];
                        line += fmt::format(" {:#x}:{}/{}x{:.2f}us", id, fast[id], count[id],
                                            double(total) / 1596.3 / double(fast[id]));
                    }
                    LOG_INFO(Kernel_SVC, "SVC cost over ~10 s (id:unblocked/calls x mean us, unblocked only):{}", line);
                }
            }
            return;
        }

        // Handle external interrupt sources.
        if (interrupt || m_is_single_core) {
            return;
        }
    }
}

void PhysicalCore::LoadContext(const KThread* thread) {
    auto* const process = thread->GetOwnerProcess();
    if (!process) {
        // Kernel threads do not run on emulated CPU cores.
        return;
    }

    auto* interface = process->GetArmInterface(m_core_index);
    if (interface) {
        interface->SetContext(thread->GetContext());
        interface->SetTpidrroEl0(GetInteger(thread->GetTlsAddress()));
        interface->SetWatchpointArray(&process->GetWatchpoints());
    }
}

void PhysicalCore::LoadSvcArguments(const KProcess& process, std::span<const uint64_t, 8> args) {
    process.GetArmInterface(m_core_index)->SetSvcArguments(args);
}

void PhysicalCore::SaveContext(KThread* thread) const {
    auto* const process = thread->GetOwnerProcess();
    if (!process) {
        // Kernel threads do not run on emulated CPU cores.
        return;
    }

    auto* interface = process->GetArmInterface(m_core_index);
    if (interface) {
        interface->GetContext(thread->GetContext());
    }
}

void PhysicalCore::SaveSvcArguments(KProcess& process, std::span<uint64_t, 8> args) const {
    process.GetArmInterface(m_core_index)->GetSvcArguments(args);
}

void PhysicalCore::CloneFpuStatus(KThread* dst) const {
    auto* process = dst->GetOwnerProcess();

    Svc::ThreadContext ctx{};
    process->GetArmInterface(m_core_index)->GetContext(ctx);

    dst->GetContext().fpcr = ctx.fpcr;
    dst->GetContext().fpsr = ctx.fpsr;
}

void PhysicalCore::LogBacktrace(KernelCore& kernel) {
    auto* process = GetCurrentProcessPointer(kernel);
    if (!process) {
        return;
    }

    auto* interface = process->GetArmInterface(m_core_index);
    if (interface) {
        interface->LogBacktrace(process);
    }
}

void PhysicalCore::Idle(KernelCore& kernel) {
    // Guest job systems hand work between cores many times per frame; blocking at once adds the
    // host's thread wake-up latency to every handoff. EDEN_NX2_IDLE_SPIN_US=<n>: poll for up to
    // that many microseconds before blocking. Switch 2 titles poll 100 us by default outside Android
    // (title 1's frames: 42 ms without, 35 ms with 50 us, 34 ms with 100 us, 36 ms with 300 us).
    static const long long spin_setting = [] {
        const char* text = std::getenv("EDEN_NX2_IDLE_SPIN_US");
        return text ? std::strtoll(text, nullptr, 10) : -1LL;
    }();
    long long spin_us = spin_setting;
    if (spin_us < 0) {
#ifdef __ANDROID__
        spin_us = 0;
#else
        const KProcess* process = kernel.ApplicationProcess();
        spin_us = process != nullptr && process->IsSwitch2() ? 100 : 0;
#endif
    }
    // That poll is a hardware wait on the interrupt flag (Common::WaitForFlag) rather than a spin
    // of yields, and only as long as recent idle periods suggest it pays (Common::NextPollWindow):
    // a core that keeps idling past the limit polls less, and blocks sooner.
    const std::chrono::nanoseconds limit = std::chrono::microseconds{spin_us};
    // (EglantinePS5) On the TSC (Common::HostClock): steady_clock::now() is a system call on the console.
    const auto start = Common::HostClock::now();
    if (g_idle_cores.fetch_add(1, std::memory_order_acq_rel) + 1 == GuestCores) {
        g_all_idle_waker.store(nullptr, std::memory_order_relaxed);
        g_all_idle_since.store(start.time_since_epoch().count(), std::memory_order_release);
    }
    bool polled = false;
    Common::HostClock::rep interrupt_time{};
    if (limit.count() > 0) {
        if (m_idle_poll.count() <= 0 || m_idle_poll > limit) {
            m_idle_poll = limit;
        }
        polled = Common::WaitForFlag(m_is_interrupted, start + m_idle_poll);
    }
    if (!polled) {
        std::unique_lock lk{m_guard};
        m_on_interrupt.wait(lk, [this] { return m_is_interrupted.load(); });
        // Under m_guard, as Interrupt writes it: no later interrupt can replace it yet.
        interrupt_time = m_interrupt_time.load(std::memory_order_relaxed);
    }
    const auto end = Common::HostClock::now();
    if (g_idle_cores.fetch_sub(1, std::memory_order_acq_rel) == GuestCores) {
        if (const s64 since = g_all_idle_since.exchange(0, std::memory_order_acq_rel); since != 0) {
            const u64 took = static_cast<u64>((std::max<s64>)(0, end.time_since_epoch().count() - since));
            g_all_idle_ns.fetch_add(took, std::memory_order_relaxed);
            g_all_idle_count.fetch_add(1, std::memory_order_relaxed);
            u64 max = g_all_idle_max_ns.load(std::memory_order_relaxed);
            while (took > max && !g_all_idle_max_ns.compare_exchange_weak(max, took, std::memory_order_relaxed)) {
            }
            if (took > max) {
                g_all_idle_max_waker.store(g_all_idle_waker.load(std::memory_order_relaxed), std::memory_order_relaxed);
            }
        }
    }
    const auto poll = m_idle_poll;
    if (limit.count() > 0) {
        m_idle_poll = Common::NextPollWindow(m_idle_poll, end - start, limit);
    }

    if (!m_idle_stats) {
        return;
    }
    if (m_stats_start == Common::HostClock::time_point{}) {
        m_stats_start = end;
    }
    ++m_stats_idles;
    m_stats_poll_sum += std::min<std::chrono::nanoseconds>(poll, end - start);
    if (polled) {
        ++m_stats_polled;
        // Interrupt stored its time before raising the flag this poll saw (both under m_guard).
        const Common::HostClock::time_point interrupt{
            Common::HostClock::duration{m_interrupt_time.load(std::memory_order_relaxed)}};
        if (interrupt >= start) {
            m_stats_polled_wakes.push_back(end - interrupt);
        }
    } else {
        const Common::HostClock::time_point interrupt{Common::HostClock::duration{interrupt_time}};
        m_stats_blocked_wakes.push_back(end - std::max(interrupt, start));
    }
    if (end - m_stats_start < std::chrono::seconds{10}) {
        return;
    }
    const auto percentile_of = [](std::vector<std::chrono::nanoseconds>& wakes, size_t percent) {
        if (wakes.empty()) {
            return 0.0;
        }
        const auto it = wakes.begin() + (wakes.size() - 1) * percent / 100;
        std::nth_element(wakes.begin(), it, wakes.end());
        return std::chrono::duration<double, std::micro>{*it}.count();
    };
    const double polled_p50 = percentile_of(m_stats_polled_wakes, 50);
    const double polled_p99 = percentile_of(m_stats_polled_wakes, 99);
    m_stats_polled_wakes.clear();
    auto& wakes = m_stats_blocked_wakes;
    const auto percentile = [&wakes](size_t percent) {
        if (wakes.empty()) {
            return 0.0;
        }
        const auto it = wakes.begin() + (wakes.size() - 1) * percent / 100;
        std::nth_element(wakes.begin(), it, wakes.end());
        return std::chrono::duration<double, std::micro>{*it}.count();
    };
    const double p50 = percentile(50);
    const double p99 = percentile(99);
    LOG_INFO(Core_ARM,
             "Guest core {} idle over {:.1f} s: {} periods, {} woken while polling (polled woken "
             "{:.2f} us (p50) {:.2f} us (p99) after the interrupt), {:.1f} us "
             "polled on average; {} blocked, woken {:.1f} us (p50) {:.1f} us (p99) after the "
             "interrupt; poll now {:.1f} us",
             m_core_index, std::chrono::duration<double>{end - m_stats_start}.count(),
             m_stats_idles, m_stats_polled, polled_p50, polled_p99,
             std::chrono::duration<double, std::micro>{m_stats_poll_sum}.count() /
                 static_cast<double>(m_stats_idles),
             wakes.size(), p50, p99,
             std::chrono::duration<double, std::micro>{m_idle_poll}.count());
    m_stats_start = end;
    m_stats_idles = 0;
    m_stats_polled = 0;
    m_stats_poll_sum = {};
    wakes.clear();
}

bool PhysicalCore::IsInterrupted() const {
    return m_is_interrupted;
}

void PhysicalCore::Interrupt() {
    // Lock core context.
    std::scoped_lock lk{m_guard};

    // Load members.
    auto* arm_interface = m_arm_interface;
    auto* thread = m_current_thread;

    if (m_idle_stats) {
        m_interrupt_time.store(Common::HostClock::now().time_since_epoch().count(),
                               std::memory_order_relaxed);
    }

    // (EglantinePS5) Who ends a stretch where every guest core idles (see g_idle_cores)
    if (g_idle_cores.load(std::memory_order_relaxed) == GuestCores &&
        g_all_idle_waker.load(std::memory_order_relaxed) == nullptr) {
        g_all_idle_waker.store(Common::CurrentThreadName(), std::memory_order_relaxed);
    }

    if (WakeTrace::Enabled() && !m_is_interrupted.load(std::memory_order_relaxed)) {
        // (EglantinePS5) EDEN_NX2_WAKE_LATE_MS: when this core's interrupt flag went up
        WakeTrace::g_cores[m_core_index].irq_raised.store(WakeTrace::Now(), std::memory_order_relaxed);
    }

    // Add interrupt flag.
    m_is_interrupted = true;

    // Interrupt ourselves.
    m_on_interrupt.notify_one();

    // If there is no thread running, we are done.
    if (arm_interface == nullptr) {
        return;
    }

    // Interrupt the CPU.
    arm_interface->SignalInterrupt(thread);
}

void PhysicalCore::ClearInterrupt() {
    std::scoped_lock lk{m_guard};
    if (WakeTrace::Enabled()) {
        // (EglantinePS5) EDEN_NX2_WAKE_LATE_MS: this core notices its interrupt
        WakeTrace::CoreState& state = WakeTrace::g_cores[m_core_index];
        state.irq_noticed_raised.store(state.irq_raised.load(std::memory_order_relaxed),
                                       std::memory_order_relaxed);
        state.irq_noticed.store(WakeTrace::Now(), std::memory_order_relaxed);
    }
    m_is_interrupted = false;
}

} // namespace Kernel

// (EglantinePS5) The all-idle stretches since the last call (the renderer's hitch report, vka_perf.c): their time, count
// and the longest, with the name of the host thread whose interrupt ended it ("" when none was seen: a core woke by itself).
extern "C" void eden_guest_all_idle_take(unsigned long long* total_ns, unsigned long long* count, unsigned long long* max_ns,
                                         const char** waker) {
    *total_ns = Kernel::g_all_idle_ns.exchange(0, std::memory_order_relaxed);
    *count = Kernel::g_all_idle_count.exchange(0, std::memory_order_relaxed);
    *max_ns = Kernel::g_all_idle_max_ns.exchange(0, std::memory_order_relaxed);
    const char* name = Kernel::g_all_idle_max_waker.exchange(nullptr, std::memory_order_relaxed);
    *waker = name != nullptr ? name : "";
}
