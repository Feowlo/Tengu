// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/logging.h"
#include "core/arm/debug.h"
#include "core/core.h"
#include "core/hle/kernel/frame_path.h"
#include "core/hle/kernel/k_light_lock.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"

namespace Kernel::FramePath {

namespace {

std::atomic<s64> g_last_present{};

/// A stint of a thread on a core, with what its switch-out record said of it.
struct Run {
    s64 start, end;
    s64 svc, nvn, jit, compile; // ns
    u32 blocks, hints;
    u8 core, priority;
};

struct Woken {
    s64 time;
    u32 waker; ///< 0: a host thread
    std::string host;
};

struct Use {
    s64 on{}, svc{}, nvn{}, jit{}, compile{};
    u64 blocks{}, hints{};
    u32 cores{};
    u8 priority{};
};

double Ms(s64 ns) {
    return static_cast<double>(ns) / 1e6;
}

} // namespace

void OnPresent(Core::System& system, KThread& thread) {
    const s64 now = Now();
    Add({now, static_cast<u32>(thread.GetThreadId()), 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    const s64 prev = g_last_present.exchange(now, std::memory_order_relaxed);
    if (prev == 0 || now - prev < ThresholdNs()) {
        return;
    }
    KProcess* const process = thread.GetOwnerProcess();
    if (process == nullptr) {
        return;
    }

    // The ring's records of the frame, with some before it for what the cores ran at its start.
    // Writers go on meanwhile: a record caught half-written has a time outside the span and is dropped.
    const s64 first = prev - (std::max<s64>)(now - prev, 100'000'000);
    std::vector<Record> records;
    records.reserve(Capacity / 8);
    for (size_t i = 0; i < Capacity; ++i) {
        const Record record = g_ring[i];
        if (record.time >= first && record.time <= now && record.kind >= 1 && record.kind <= 3 &&
            record.core < Core::Hardware::NUM_CPU_CORES) {
            records.push_back(record);
        }
    }
    std::sort(records.begin(), records.end(),
              [](const Record& a, const Record& b) { return a.time < b.time; });
    const bool whole = !records.empty() && records.front().time < prev;

    std::map<u32, std::vector<Run>> runs;
    std::map<u32, std::vector<Woken>> wakes;
    std::array<std::pair<u32, s64>, Core::Hardware::NUM_CPU_CORES> running{};
    std::array<s64, Core::Hardware::NUM_CPU_CORES> busy{};
    for (const Record& r : records) {
        if (r.kind == 1) {
            auto& [id, since] = running[r.core];
            const s64 start = since != 0 ? since : first;
            if (r.a != 0) {
                runs[r.a].push_back({start, r.time, s64{r.svc} * 10'000, s64{r.nvn} * 10'000,
                                     s64{r.jit} * 10'000, s64{r.compile} * 10'000, r.blocks,
                                     u32{r.hints} * 16, r.core, r.priority});
                busy[r.core] += (std::max<s64>)(0, r.time - (std::max)(start, prev));
            }
            id = r.b;
            since = r.time;
        } else if (r.kind == 2) {
            const char* const text = reinterpret_cast<const char*>(&r.svc);
            const std::string_view host{text, strnlen(text, 12)};
            wakes[r.b].push_back({r.time, host.starts_with("CPUCore") ? r.a : 0, std::string{host}});
        }
    }
    // The threads still on their cores (no switch-out record yet: their split is not known).
    for (size_t core = 0; core < running.size(); ++core) {
        if (const auto [id, since] = running[core]; id != 0 && since != 0) {
            runs[id].push_back({since, now, 0, 0, 0, 0, 0, 0, static_cast<u8>(core), 0});
            busy[core] += now - (std::max)(since, prev);
        }
    }

    // A thread's use of the cores within [from, to]: a stint's SVC, NVN and block counts in the
    // share of the stint that lies inside.
    const auto use_of = [&runs](u32 id, s64 from, s64 to) {
        Use use;
        const auto it = runs.find(id);
        if (it == runs.end()) {
            return use;
        }
        for (const Run& run : it->second) {
            const s64 inside = (std::min)(run.end, to) - (std::max)(run.start, from);
            if (inside <= 0) {
                continue;
            }
            const s64 length = (std::max<s64>)(1, run.end - run.start);
            use.on += inside;
            use.svc += run.svc * inside / length;
            use.nvn += run.nvn * inside / length;
            use.jit += run.jit * inside / length;
            use.compile += run.compile * inside / length;
            use.blocks += u64{run.blocks} * static_cast<u64>(inside) / static_cast<u64>(length);
            use.hints += u64{run.hints} * static_cast<u64>(inside) / static_cast<u64>(length);
            use.cores |= 1U << run.core;
            if (run.priority != 0) {
                use.priority = run.priority;
            }
        }
        return use;
    };

    // The critical path, newest first.
    struct Hop {
        u32 thread;
        s64 from, to;
        Use use;
        std::string by; ///< a host waker ("" for a guest waker: the next hop)
        s64 wait{};     ///< the wait the host waker ended
    };
    std::vector<Hop> path;
    {
        u32 id = static_cast<u32>(thread.GetThreadId());
        s64 t = now;
        while (t > prev && path.size() < 2000) {
            const auto it = wakes.find(id);
            const Woken* wake = nullptr;
            if (it != wakes.end()) {
                for (const Woken& w : it->second) {
                    if (w.time < t) {
                        wake = &w;
                    } else {
                        break;
                    }
                }
            }
            if (wake == nullptr) {
                path.push_back({id, prev, t, use_of(id, prev, t), "no wake-up in the ring", 0});
                break;
            }
            const s64 from = (std::max)(wake->time, prev);
            Hop hop{id, from, t, use_of(id, from, t), {}, 0};
            if (wake->waker != 0) {
                path.push_back(std::move(hop));
                id = wake->waker;
                t = wake->time;
                continue;
            }
            // A host thread woke it (the timer, a service): the thread waited since it left its core.
            s64 left = 0;
            if (const auto mine = runs.find(id); mine != runs.end()) {
                for (const Run& run : mine->second) {
                    if (run.end <= wake->time) {
                        left = (std::max)(left, run.end);
                    }
                }
            }
            hop.by = wake->host == "HostTiming" ? std::string{"the timer"} : "host thread " + wake->host;
            hop.wait = (std::max<s64>)(0, (std::min)(wake->time, t) - (std::max)(left != 0 ? left : first, prev));
            path.push_back(std::move(hop));
            if (left == 0 || left >= t) {
                break;
            }
            t = left; // (the same thread, before its wait)
        }
    }

    // The threads longest on a core in the frame.
    std::vector<std::pair<u32, Use>> top;
    for (const auto& [id, list] : runs) {
        if (Use use = use_of(id, prev, now); use.on > 0) {
            top.emplace_back(id, use);
        }
    }
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second.on > b.second.on; });
    if (top.size() > 10) {
        top.resize(10);
    }

    // The names (in guest memory), with the process's thread list held.
    std::map<u32, std::string> names;
    for (const Hop& hop : path) {
        names[hop.thread];
    }
    for (const auto& entry : top) {
        names[entry.first];
    }
    {
        KScopedLightLock lk{process->GetListLock()};
        for (KThread& other : process->GetThreadList()) {
            if (const auto it = names.find(static_cast<u32>(other.GetThreadId())); it != names.end()) {
                it->second = Core::GetThreadName(&other).value_or("");
            }
        }
    }
    const auto named = [&names](u32 id) { return fmt::format("t{} '{}'", id, names[id]); };
    const auto split = [](const Use& use) {
        return fmt::format("{:.1f} on core: {:.1f} in SVCs, {:.1f} in NVN calls, {:.1f} in JIT lookups with {:.1f} "
                           "compiling {} blocks, {} hints",
                           Ms(use.on), Ms(use.svc), Ms(use.nvn), Ms(use.jit), Ms(use.compile), use.blocks,
                           use.hints);
    };

    std::string cores;
    s64 all = 0;
    for (size_t core = 0; core < busy.size(); ++core) {
        cores += fmt::format(" {}%", (std::min<s64>)(100, busy[core] * 100 / (now - prev)));
        all += busy[core];
    }
    LOG_INFO(Kernel,
             "frame path: the present by {} came {:.1f} ms after the one before; guest threads "
             "{:.1f} ms on the cores, busy{} ({} records{})",
             named(static_cast<u32>(thread.GetThreadId())), Ms(now - prev), Ms(all), cores,
             records.size(), whole ? "" : "; the ring does not reach the frame's start");
    // The path's line: a thread's consecutive hops as one entry (its waits for the timer or a host thread counted),
    // the 16 longest entries in the path's order; then the path's totals by kind.
    struct Entry {
        u32 thread;
        s64 held{}, to{}, wait{};
        Use use;
        u32 hops{}, host_wakes{};
        std::string by;
    };
    std::vector<Entry> entries;
    Use path_use;
    s64 path_held = 0, path_wait = 0, reached = now;
    std::map<std::string, std::pair<s64, u32>> waits;
    for (const Hop& hop : path) {
        if (entries.empty() || entries.back().thread != hop.thread) {
            entries.push_back({hop.thread, 0, hop.to, 0, {}, 0, 0, {}});
        }
        Entry& e = entries.back();
        e.held += hop.to - hop.from;
        e.use.on += hop.use.on;
        e.use.svc += hop.use.svc;
        e.use.nvn += hop.use.nvn;
        e.use.jit += hop.use.jit;
        e.use.compile += hop.use.compile;
        e.use.blocks += hop.use.blocks;
        e.use.hints += hop.use.hints;
        ++e.hops;
        path_held += hop.to - hop.from;
        path_use.on += hop.use.on;
        path_use.svc += hop.use.svc;
        path_use.nvn += hop.use.nvn;
        path_use.jit += hop.use.jit;
        path_use.compile += hop.use.compile;
        path_use.blocks += hop.use.blocks;
        path_use.hints += hop.use.hints;
        reached = (std::min)(reached, hop.from - hop.wait);
        if (!hop.by.empty()) {
            e.wait += hop.wait;
            ++e.host_wakes;
            e.by = hop.by;
            path_wait += hop.wait;
            auto& w = waits[hop.by];
            w.first += hop.wait;
            ++w.second;
        }
    }
    std::vector<size_t> order(entries.size());
    for (size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&entries](size_t a, size_t b) {
        return entries[a].held + entries[a].wait > entries[b].held + entries[b].wait;
    });
    if (order.size() > 16) {
        order.resize(16);
    }
    std::sort(order.begin(), order.end());
    std::string line;
    for (const size_t i : order) {
        const Entry& e = entries[i];
        line += fmt::format("{}{} {:.1f} ms to +{:.1f} ({})", line.empty() ? "" : " <- ", named(e.thread), Ms(e.held),
                            Ms(e.to - prev), split(e.use));
        if (e.host_wakes != 0) {
            line += fmt::format(" woken {} times by {}, {:.1f} ms of waits", e.host_wakes, e.by, Ms(e.wait));
        }
    }
    std::string waited;
    for (const auto& [by, w] : waits) {
        waited += fmt::format(", {:.1f} ms in {} waits for {}", Ms(w.first), w.second, by);
    }
    LOG_INFO(Kernel,
             "frame path:   critical path back to +{:.1f} ms in {} hand-offs: threads held it {:.1f} ms ({}){}; the "
             "{} longest of {} stretches, newest first: {}",
             Ms((std::max)(reached, prev) - prev), path.size(), Ms(path_held), split(path_use), waited, order.size(),
             entries.size(), line);
    line.clear();
    for (const auto& [id, use] : top) {
        line += fmt::format("{}{} p{} cores {:#x} {}", line.empty() ? "" : "; ", named(id), use.priority,
                            use.cores, split(use));
    }
    LOG_INFO(Kernel, "frame path:   longest on a core: {}", line);
}

} // namespace Kernel::FramePath
