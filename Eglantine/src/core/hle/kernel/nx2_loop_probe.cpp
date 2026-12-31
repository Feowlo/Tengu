// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include "common/cpu_features.h"
#include "common/logging.h"
#include "core/arm/arm_interface.h"
#include "core/arm/debug.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/k_light_lock.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/nx2_loop_probe.h"
#include "core/hle/kernel/physical_core.h"
#include "core/memory.h"
#include "headless/storage_paths.h"

namespace Kernel::Nx2LoopProbe {

namespace {

constexpr u32 MaxSamples = 64;
constexpr u32 FirstRounds = 16; ///< After these a thread that only waits in SVCs is known
constexpr auto RoundTime = std::chrono::milliseconds{15};
constexpr size_t MaxProbes = 4;     ///< Threads sampled in one Run
constexpr size_t MaxCodePages = 64; ///< 4 KiB pages of code written by one process
constexpr u64 CodePage = 0x1000;
constexpr size_t Registers = 32; ///< x0..x28, fp, lr, sp: ThreadContext's first 32 words

struct Shot {
    Svc::ThreadContext context;
    s64 ns;
    u32 core;
};

std::array<Shot, MaxSamples> g_shots;
std::atomic<u32> g_count{};
std::atomic<u32> g_busy{};

struct Module {
    u64 base, end;
    std::string name;
};

/// A thread as one look found it.
struct Seen {
    u64 id;
    ThreadState state;
    u64 key;
    std::vector<u64> callers; ///< The return addresses of its frame records, innermost first
};

// What one Run has at hand.
struct Probe {
    KernelCore& kernel;
    KProcess* process;
    Core::Memory::Memory& memory;
    std::vector<Module> modules;
    std::FILE* file;
};

std::map<u64, Seen> g_last_look;
u32 g_looks{};
std::set<u64> g_code_written;

s64 SteadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// The bytes at `address` that are mapped, up to `size`: all of them, those to the end of the first page, or none.
/// (No GPU download is waited for: a page the renderer caches is read as the guest's memory holds it.)
size_t Read(Core::Memory::Memory& memory, u64 address, void* out, size_t size) {
    for (const size_t part : {size, std::min<size_t>(size, CodePage - (address & (CodePage - 1)))}) {
        if (address + part >= address && memory.IsValidVirtualAddressRange(address, part) &&
            memory.ReadBlockUnsafe(address, out, part)) {
            return part;
        }
    }
    return 0;
}

template <typename T>
bool ReadValue(Core::Memory::Memory& memory, u64 address, T& out) {
    return Read(memory, address, &out, sizeof(T)) == sizeof(T);
}

std::string Hex(const u8* bytes, size_t size) {
    std::string out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        fmt::format_to(std::back_inserter(out), "{:02x}", bytes[i]);
    }
    return out;
}

/// (Not fmt::print: it writes into the FILE's own fields, which the console's libc has elsewhere; it crashed there.)
template <typename... Args>
void Print(std::FILE* file, fmt::format_string<Args...> format, Args&&... args) {
    const std::string line = fmt::format(format, std::forward<Args>(args)...);
    std::fwrite(line.data(), 1, line.size(), file);
}

/// x0..x28, fp, lr, sp as 32 words.
static_assert(offsetof(Svc::ThreadContext, r) == 0 && offsetof(Svc::ThreadContext, sp) == 31 * sizeof(u64));
const u64* Words(const Svc::ThreadContext& context) {
    return reinterpret_cast<const u64*>(&context);
}

std::vector<Module> FindModules(KProcess* process) {
    std::vector<Module> modules;
    for (const auto& [base, name] : Core::FindModules(process)) {
        modules.push_back({base, GetInteger(Core::GetModuleEnd(process, base)), name});
    }
    return modules;
}

const Module* ModuleOf(const Probe& probe, u64 address) {
    for (const Module& module : probe.modules) {
        if (address >= module.base && address <= module.end) {
            return &module;
        }
    }
    return nullptr;
}

std::string Where(const Probe& probe, u64 address) {
    const Module* const module = ModuleOf(probe, address);
    return module != nullptr ? fmt::format("{}+{:#x}", module->name, address - module->base)
                             : fmt::format("{:#x}", address);
}

std::vector<u64> Callers(Core::Memory::Memory& memory, u64 fp) {
    std::vector<u64> callers;
    for (size_t i = 0; i < 32 && fp != 0 && fp % 8 == 0; ++i) {
        std::array<u64, 2> record;
        if (!ReadValue(memory, fp, record)) {
            break;
        }
        callers.push_back(record[1]);
        fp = record[0];
    }
    return callers;
}

/// Whether the outermost three callers (or all, if fewer) are the same.
bool SameCallers(const std::vector<u64>& a, const std::vector<u64>& b) {
    const size_t depth = std::min<size_t>({a.size(), b.size(), 3});
    return depth != 0 && std::equal(a.end() - depth, a.end(), b.end() - depth);
}

/// Whether the thread stands right behind an SVC instruction (or on one).
bool AtSvc(Core::Memory::Memory& memory, u64 pc) {
    const auto is_svc = [&](u64 address) {
        u32 instruction{};
        return ReadValue(memory, address, instruction) && (instruction & 0xFFE0001F) == 0xD4000001;
    };
    return is_svc(pc - 4) || is_svc(pc);
}

void WriteWaiter(const Probe& probe, const KThread& thread, const Seen& seen) {
    std::array<u8, 256> bytes;
    const u64 from = seen.key - 128;
    const size_t got = Read(probe.memory, from, bytes.data(), bytes.size());
    std::string saved;
    for (size_t r = 19; r < 29; ++r) {
        fmt::format_to(std::back_inserter(saved), "{}{:x}", r == 19 ? "" : ",", thread.GetContext().r[r]);
    }
    Print(probe.file, "wait look={} t{} key={:x} x19-x28={} from={:x} {}\n", g_looks, seen.id, seen.key, saved,
               from, Hex(bytes.data(), got));
}

/// The application's threads, each opened: Close them. Those that wait on an address go to the file.
std::vector<KThread*> Look(const Probe& probe, std::map<u64, Seen>& seen) {
    std::vector<KThread*> threads;
    {
        KScopedLightLock lk{probe.process->GetListLock()};
        for (KThread& thread : probe.process->GetThreadList()) {
            if (thread.Open(probe.kernel)) {
                threads.push_back(&thread);
            }
        }
    }
    ++g_looks;
    for (const KThread* const thread : threads) {
        Seen& entry = seen[thread->GetThreadId()];
        entry = Seen{thread->GetThreadId(), thread->GetState(), GetInteger(thread->GetAddressKey()),
                     Callers(probe.memory, thread->GetContext().fp)};
        if (entry.state == ThreadState::Waiting && entry.key != 0 && probe.file != nullptr) {
            WriteWaiter(probe, *thread, entry);
        }
    }
    return threads;
}

/// What the looks at the thread's core found: how many there were, in how many the thread was the core's, and whose
/// the core was (by thread id; 0: its idle thread).
struct Looks {
    u32 count{}, had{};
    std::map<u64, u32> by;
};

/// Interrupts the thread's core up to `rounds` times, 15 ms apart, while its JIT exits are kept.
void Collect(KernelCore& kernel, const KThread* thread, u32 rounds, Looks& looks) {
    g_target.store(thread);
    for (u32 round = 0; round < rounds && g_count.load() < MaxSamples; ++round) {
        std::this_thread::sleep_for(RoundTime);
        const s32 core = thread->GetCurrentCore();
        if (core < 0 || core >= static_cast<s32>(Core::Hardware::NUM_CPU_CORES)) {
            continue;
        }
        const KThread* const current = kernel.Scheduler(core).GetSchedulerCurrentThread();
        ++looks.count;
        looks.had += current == thread ? 1 : 0;
        ++looks.by[current != nullptr && current != kernel.Scheduler(core).GetIdleThread() ? current->GetThreadId() : 0];
        // (As another core's request to schedule does: the core leaves the JIT and picks its thread again.)
        kernel.PhysicalCore(core).Interrupt();
    }
    g_target.store(nullptr);
    for (int tries = 0; tries < 200 && g_busy.load() != 0; ++tries) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
}

/// The log's lines: where the samples stood, and which registers changed between them.
void LogSamples(const Probe& probe, u64 id, u32 samples) {
    std::map<u64, u32> pcs;
    std::array<std::set<u64>, Registers> values;
    std::set<u32> flags, fpcr, fpsr;
    for (u32 i = 0; i < samples; ++i) {
        const Svc::ThreadContext& context = g_shots[i].context;
        ++pcs[context.pc];
        for (size_t r = 0; r < Registers; ++r) {
            values[r].insert(Words(context)[r]);
        }
        flags.insert(context.pstate >> 28);
        fpcr.insert(context.fpcr);
        fpsr.insert(context.fpsr);
    }
    std::vector<std::pair<u32, u64>> order;
    for (const auto& [pc, count] : pcs) {
        order.emplace_back(count, pc);
    }
    std::sort(order.begin(), order.end(), std::greater<>{});
    std::string line;
    for (size_t i = 0; i < order.size() && i < 16; ++i) {
        fmt::format_to(std::back_inserter(line), " {} x{}", Where(probe, order[i].second), order[i].first);
    }
    LOG_WARNING(Kernel, "Guest loop probe t{}: {} PCs in {} samples:{}", id, pcs.size(), samples, line);
    std::string changing, constant;
    for (size_t r = 0; r < Registers; ++r) {
        const std::string name = r < 29 ? fmt::format("x{}", r) : r == 29 ? "fp" : r == 30 ? "lr" : "sp";
        if (values[r].size() == 1) {
            fmt::format_to(std::back_inserter(constant), " {}={:#x}", name, *values[r].begin());
        } else {
            fmt::format_to(std::back_inserter(changing), " {} {} values {:#x}..{:#x} (last {:#x})", name,
                           values[r].size(), *values[r].begin(), *values[r].rbegin(),
                           Words(g_shots[samples - 1].context)[r]);
        }
    }
    LOG_WARNING(Kernel, "Guest loop probe t{}: changing:{}", id, changing);
    LOG_WARNING(Kernel, "Guest loop probe t{}: constant:{}", id, constant);
    LOG_WARNING(Kernel, "Guest loop probe t{}: NZCV {:x}, FPCR {:x}, FPSR {:x} (each value seen)", id,
                fmt::join(flags, " "), fmt::join(fpcr, " "), fmt::join(fpsr, " "));
}

void WriteSamples(const Probe& probe, u32 samples) {
    for (u32 i = 0; i < samples; ++i) {
        const Shot& shot = g_shots[i];
        std::string words;
        for (size_t r = 0; r < Registers; ++r) {
            fmt::format_to(std::back_inserter(words), "{}{:x}", r == 0 ? "" : ",", Words(shot.context)[r]);
        }
        Print(probe.file, "sample {} ns={} core={} pc={:x} pstate={:x} fpcr={:x} fpsr={:x} x={}\n", i, shot.ns,
                   shot.core, shot.context.pc, shot.context.pstate, shot.context.fpcr, shot.context.fpsr, words);
    }
    const Svc::ThreadContext& last = g_shots[samples - 1].context;
    for (size_t v = 0; v < last.v.size(); ++v) {
        Print(probe.file, "vreg {} {:016x}{:016x}\n", v, last.v[v][1], last.v[v][0]);
    }
}

/// The 4 KiB pages `reach` bytes either side of a code address, once a process.
void WriteCode(const Probe& probe, u64 address, u64 reach) {
    if (ModuleOf(probe, address) == nullptr) {
        return;
    }
    for (u64 page = (address - reach) & ~(CodePage - 1); page <= address + reach; page += CodePage) {
        std::array<u8, CodePage> bytes;
        if (g_code_written.size() >= MaxCodePages || g_code_written.contains(page) || ModuleOf(probe, page) == nullptr ||
            Read(probe.memory, page, bytes.data(), bytes.size()) != bytes.size()) {
            continue;
        }
        g_code_written.insert(page);
        Print(probe.file, "code {:x} {}\n", page, Hex(bytes.data(), bytes.size()));
    }
}

/// The code round every sampled PC and every caller, and the memory the last sample's registers point to.
void WriteMemory(const Probe& probe, u32 samples) {
    const Svc::ThreadContext& last = g_shots[samples - 1].context;
    for (u32 i = 0; i < samples; ++i) {
        WriteCode(probe, g_shots[i].context.pc, 0x1000);
        WriteCode(probe, g_shots[i].context.lr, 0x400);
    }
    for (const u64 caller : Callers(probe.memory, last.fp)) {
        Print(probe.file, "caller {:x}\n", caller);
        WriteCode(probe, caller, 0x400);
    }
    std::array<u8, 1024> bytes;
    for (size_t r = 0; r < Registers - 1; ++r) {
        if (const size_t got = Read(probe.memory, Words(last)[r], bytes.data(), 256); got != 0) {
            Print(probe.file, "mem x{} {:x} {}\n", r, Words(last)[r], Hex(bytes.data(), got));
        }
    }
    if (const size_t got = Read(probe.memory, last.sp, bytes.data(), bytes.size()); got != 0) {
        Print(probe.file, "stack {:x} {}\n", last.sp, Hex(bytes.data(), got));
    }
}

/// Samples one thread for a second. False for a thread that only waits in SVCs.
bool ProbeThread(const Probe& probe, const KThread* thread) {
    const u64 id = thread->GetThreadId();
    const double ms_per_tick = 1000.0 / static_cast<double>(Common::g_wall_clock.GetGuestCNTFRQ());
    const s32 core = std::clamp<s32>(thread->GetCurrentCore(), 0, static_cast<s32>(Core::Hardware::NUM_CPU_CORES) - 1);
    const KScheduler& scheduler = probe.kernel.Scheduler(core);
    const KThread* const on_core = scheduler.GetSchedulerCurrentThread();
    const double unswitched = static_cast<double>(static_cast<s64>(probe.kernel.System().CoreTiming().GetClockTicks()) -
                                                  scheduler.GetLastContextSwitchTime()) * ms_per_tick;
    const s64 cpu_before = thread->GetCpuTime();
    g_count.store(0);
    Looks looks;
    Collect(probe.kernel, thread, FirstRounds, looks);
    u32 samples = std::min(g_count.load(), MaxSamples);
    const auto at_svc = [&](const Shot& shot) { return AtSvc(probe.memory, shot.context.pc); };
    if (samples != 0 && std::all_of(g_shots.begin(), g_shots.begin() + samples, at_svc)) {
        LOG_INFO(Kernel, "Guest loop probe t{}: runnable twice, but all {} samples stand behind an SVC (the last at {}, called "
                         "from {}): it waits", id, samples, Where(probe, g_shots[samples - 1].context.pc),
                 Where(probe, g_shots[samples - 1].context.lr));
        return false;
    }
    Collect(probe.kernel, thread, MaxSamples - FirstRounds, looks);
    std::string whose;
    for (const auto& [owner, count] : looks.by) {
        fmt::format_to(std::back_inserter(whose), " {} x{}", owner != 0 ? fmt::format("t{}", owner) : "idle", count);
    }
    samples = std::min(g_count.load(), MaxSamples);
    LOG_WARNING(Kernel,
                "Guest loop probe t{} '{}' prio {}: on core {} in {} of {} looks 15 ms apart (the core's thread at "
                "them:{}), {} samples; before them the "
                "core ran t{} and had not switched threads for {:.0f} ms; the thread's time on a core as counted at "
                "switches grew by {:.0f} ms",
                id, Core::GetThreadName(thread).value_or(""), thread->GetPriority(), core, looks.had, looks.count, whose, samples,
                on_core != nullptr ? on_core->GetThreadId() : 0, unswitched,
                static_cast<double>(thread->GetCpuTime() - cpu_before) * ms_per_tick);
    if (samples == 0) {
        // It had no core for the whole second: what the scheduler saved when it took the core away.
        g_shots[0] = Shot{thread->GetContext(), SteadyNs(), static_cast<u32>(core)};
        samples = 1;
        LOG_WARNING(Kernel, "Guest loop probe t{}: no sample, the registers below are those saved at its last switch", id);
    }
    LogSamples(probe, id, samples);
    if (probe.file != nullptr) {
        Print(probe.file, "probe t{} '{}' prio {} core {} had_core {}/{} samples {} unswitched_ms {:.0f}\n", id,
                   Core::GetThreadName(thread).value_or(""), thread->GetPriority(), core, looks.had, looks.count, samples,
                   unswitched);
        WriteSamples(probe, samples);
        WriteMemory(probe, samples);
    }
    return true;
}

} // Anonymous namespace

void Sample(const Core::ArmInterface& jit, size_t core) {
    g_busy.fetch_add(1);
    if (g_target.load() != nullptr) {
        if (const u32 slot = g_count.fetch_add(1); slot < MaxSamples) {
            jit.GetContext(g_shots[slot].context);
            g_shots[slot].ns = SteadyNs();
            g_shots[slot].core = static_cast<u32>(core);
        }
    }
    g_busy.fetch_sub(1);
}

void Run(KernelCore& kernel, KProcess* process) {
    if (process == nullptr || !process->IsApplication() || !process->Is64Bit()) {
        return;
    }
    const std::string path = ::Eden::LogFile("guest-loop.bin");
    Probe probe{kernel, process, process->GetMemory(), FindModules(process), std::fopen(path.c_str(), g_looks == 0 ? "w" : "a")};
    if (probe.file != nullptr) {
        for (const Module& module : probe.modules) {
            Print(probe.file, "module {:x} {:x} {}\n", module.base, module.end, module.name);
        }
    }
    if (g_last_look.empty()) {
        for (KThread* const thread : Look(probe, g_last_look)) {
            thread->Close(kernel);
        }
        std::this_thread::sleep_for(std::chrono::seconds{1});
    }
    std::map<u64, Seen> now;
    const std::vector<KThread*> threads = Look(probe, now);
    size_t probes = 0;
    for (const KThread* const thread : threads) {
        const Seen& seen = now[thread->GetThreadId()];
        const auto before = g_last_look.find(seen.id);
        if (probes < MaxProbes && seen.state == ThreadState::Runnable && before != g_last_look.end() &&
            before->second.state == ThreadState::Runnable && SameCallers(before->second.callers, seen.callers)) {
            probes += ProbeThread(probe, thread) ? 1 : 0;
        }
    }
    LOG_INFO(Kernel, "Guest loop probe: {} of {} threads compute below the same callers as a look ago; samples, code and "
                     "memory in {}", probes, threads.size(), probe.file != nullptr ? path : "no file (it could not be opened)");
    g_last_look = std::move(now);
    for (KThread* const thread : threads) {
        thread->Close(kernel);
    }
    if (probe.file != nullptr) {
        std::fclose(probe.file);
    }
}

} // namespace Kernel::Nx2LoopProbe
