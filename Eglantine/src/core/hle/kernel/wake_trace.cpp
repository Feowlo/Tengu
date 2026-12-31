// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/logging.h"
#include "core/arm/debug.h"
#include "core/core.h"
#include "core/hle/kernel/k_light_lock.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/wake_trace.h"

namespace Kernel::WakeTrace {

void Finish(Core::System& system, u32 svc, KThread& thread) {
    const ThreadWake w = std::exchange(thread.WakeTraceState(), ThreadWake{});
    if (w.due == 0 || w.fired == 0 || w.switched == 0 || w.switched - w.due < ThresholdNs()) {
        return;
    }
    const s64 end = Now();
    KProcess* const process = thread.GetOwnerProcess();
    if (process == nullptr) {
        return;
    }

    // The asked core's switches between runnable and the switch to the thread.
    struct Ran {
        s64 time;
        u64 thread;
        s32 priority;
    };
    std::vector<Ran> ran;
    u32 switches = 0;
    if (w.asked_core >= 0) {
        const CoreState& core = g_cores[static_cast<size_t>(w.asked_core)];
        switches = core.switches.load(std::memory_order_relaxed) - w.asked_switches;
        for (const Switch& s : core.ring) {
            const s64 time = s.time.load(std::memory_order_relaxed);
            if (time >= w.runnable && time <= w.switched) {
                ran.push_back({time, s.thread.load(std::memory_order_relaxed),
                               s.priority.load(std::memory_order_relaxed)});
            }
        }
        std::sort(ran.begin(), ran.end(), [](const Ran& a, const Ran& b) { return a.time < b.time; });
    }

    // The names (in guest memory), with the process's thread list held.
    std::vector<std::pair<u64, std::string>> names;
    const auto want = [&names](u64 id) {
        if (id != 0 && std::none_of(names.begin(), names.end(),
                                    [id](const auto& n) { return n.first == id; })) {
            names.emplace_back(id, std::string{});
        }
    };
    want(w.asked_running);
    want(w.front);
    want(w.pinned);
    want(w.prev);
    for (const Ran& r : ran) {
        want(r.thread);
    }
    {
        KScopedLightLock lk{process->GetListLock()};
        for (KThread& other : process->GetThreadList()) {
            for (auto& [id, name] : names) {
                if (id == other.GetThreadId()) {
                    name = Core::GetThreadName(&other).value_or("");
                }
            }
        }
    }
    const auto named = [&names](u64 id) {
        for (const auto& [other, name] : names) {
            if (other == id) {
                return fmt::format("t{} '{}'", id, name);
            }
        }
        return fmt::format("t{}", id);
    };
    const auto ms = [&w](s64 time) { return static_cast<double>(time - w.due) / 1e6; };

    const auto at = [&ms](s64 time) {
        return time != 0 ? fmt::format("{:+.2f}", ms(time)) : std::string{"never"};
    };

    std::string asked = "no core";
    if (w.asked_core >= 0) {
        asked = fmt::format("core {} ", w.asked_core);
        if (w.asked_idle) {
            asked += "(idle";
        } else {
            asked += fmt::format("(running {} prio {}, ", named(w.asked_running),
                                 w.asked_running_priority);
            asked += w.asked_svc != 0 ? fmt::format("in svc {:#x}", w.asked_svc - 1) : "in guest code";
            asked += fmt::format(" for {:.1f} ms", static_cast<double>(w.asked_since) / 1e6);
        }
        asked += w.front == thread.GetThreadId()
                     ? std::string{"; first in its queue"}
                     : fmt::format("; behind {} prio {}", named(w.front), w.front_priority);
        if (w.pinned != 0) {
            asked += fmt::format("; pinned there: {}", named(w.pinned));
        }
        asked += ")";
    }
    std::string between;
    for (const Ran& r : ran) {
        between += r.priority < 0 ? fmt::format(" +{:.1f} idle", ms(r.time))
                                  : fmt::format(" +{:.1f} {} p{}", ms(r.time), named(r.thread),
                                                r.priority);
    }
    LOG_INFO(Kernel,
             "late wake: svc {:#x} t{} '{}' prio {} cores {:#x}, ran {:.1f} ms after its timeout: "
             "timer event +{:.2f} ms, timed out +{:.2f}, runnable +{:.2f} (by {}) for {}; ran on "
             "core {} +{:.2f} after {} (that core's interrupt: raised {}, noticed {}), "
             "returned +{:.2f}; core {} switched {} times meanwhile:{}; {} threads pinned so far",
             svc, thread.GetThreadId(), Core::GetThreadName(&thread).value_or(""),
             thread.GetPriority(), thread.GetAffinityMask().GetAffinityMask(), ms(w.switched),
             ms(w.timer_task), ms(w.fired), ms(w.runnable), w.waker, asked, w.run_core,
             ms(w.switched), w.prev != 0 ? named(w.prev) : std::string{"idle"}, at(w.irq_raised),
             at(w.irq_noticed), ms(end), w.asked_core, switches,
             between.empty() ? std::string{" (none kept)"} : between,
             g_pins.load(std::memory_order_relaxed));
}

} // namespace Kernel::WakeTrace
