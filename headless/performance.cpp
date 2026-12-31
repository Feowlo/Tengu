// SPDX-License-Identifier: GPL-3.0-or-later
#include <atomic>
#include "performance.h"
#include "crash_report.h"
#include "endurance.h"
#include "fiber_stack.h"
#include "heap_slack_trim.h"
#include "hang_stacks.h"
#include "hud.h"
#include "logs_switch.h"
#include "memory_counters.h"
#include "stall_watchdog.h"
#include "storage_writes.h"
#include "../src/fastmem.h"
#include "common/cpu_features.h"
#include "common/sparse_large_vector.h"
#include <string_view>
#include <algorithm>
#include <string>
#include <set>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cpuid.h>
#include <cstring>
#include <map>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <vector>
#include <latch>
#include <time.h>
#ifdef EDEN_DEV_PROFILE
#include <signal.h>
#endif
#ifdef PS5_NATIVE
#include <sys/param.h>
#include "common/fs/file.h"
#include "common/thread.h"
#include "core/hle/kernel/svc/svc_memory_stats.h"
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/cpuset.h>
#endif

// dynarmic A64 dispatch-path counters (headless/dynarmic/jit_group_support.inc).
extern "C" void eden_jit_path_counters(unsigned core, unsigned long long* out) __attribute__((weak));
namespace Common {
void GuestMemoryUsage(std::size_t* span, std::size_t* held) noexcept;
// Address space Eden's sparse tables span and the memory they hold (src/memory_pages.cpp).
void SparseUsage(std::size_t* reserved, std::size_t* committed) noexcept;
} // namespace Common

#ifdef PS5_NATIVE
#include "mkw_native_sample.inc"
#endif

namespace Eden::Performance {
namespace {
constexpr std::array names{"CPUCore_0", "CPUCore_1", "CPUCore_2", "CPUCore_3",
                           "GPU", "HostTiming", "VSyncThread"};
struct Worker {
    pthread_t thread{};
    clockid_t clock{};
    int clock_error = ENOENT, affinity_error = ENOENT, allowed = 0;
    unsigned long long mask = 0;
    long long wall_ns = 0, mono_ns = 0;
    bool registered = false;
};
std::mutex workers_mutex;
std::array<Worker, names.size()> workers;
#ifdef EDEN_DEV_PROFILE
static_assert(std::atomic<uintptr_t>::is_always_lock_free);
std::array<uintptr_t, 8192> sampled_pcs{};
std::atomic<unsigned> pc_count{};
// Guest core 0 host PCs (JIT code, HLE, memory callbacks), sampled with the GPU thread.
std::array<uintptr_t, 65536> sampled_core_pcs{};
std::atomic<unsigned> core_pc_count{};
unsigned core_pc_reported{};
pthread_t core_sample_thread{};
std::atomic<bool> core_sample_ready{};
unsigned pc_reported{};
bool pc_sampling{};
#if defined(EDEN_DEV_WAIT_CALLERS) && defined(PS5_NATIVE)
// Same firmware6.02 register offsets qualified by the C46 caller sampler.
constexpr size_t runtime_rsp_offset = 248, runtime_rbp_offset = 136;
using CallerChain = std::array<uintptr_t, 8>;
std::array<CallerChain, 8192> sampled_callers{};
// Core0 keeps a chain only for PCs outside our own code: the eboot and the JIT caches name
// themselves by address, and the rest measured at a tenth of its samples, so a bounded array
// covers the run without a 4 MB one.
std::array<CallerChain, 4096> sampled_core_callers{};
std::array<uintptr_t, 4096> core_caller_pcs{};
std::atomic<unsigned> core_caller_count{};
unsigned core_caller_reported{};

CallerChain CaptureCallerChain(uintptr_t rsp, uintptr_t frame, uintptr_t handler_stack) {
    CallerChain callers{};
    // Read only aligned frames in the interrupted stack-top page. No allocation,
    // symbolization or logging in the signal handler. Reject unknown/alternate stacks.
    if (rsp <= 0x10000 || rsp < handler_stack || rsp - handler_stack >= 65536 ||
        (rsp & 4095) > 4096 - 8 * sizeof(uintptr_t)) return callers;
    for (unsigned i = 0; i < callers.size(); ++i) {
        if (frame < rsp || (frame >> 12) != (rsp >> 12) ||
            (frame & (alignof(uintptr_t) - 1)) ||
            (frame & 4095) > 4096 - 2 * sizeof(uintptr_t)) break;
        const auto* chain = reinterpret_cast<const uintptr_t*>(frame);
        callers[i] = chain[1];
        if (chain[0] <= frame || chain[0] - frame > 4096) break;
        frame = chain[0];
    }
    return callers;
}
#endif
// Core 0's A32 blocks in emission order (P0): dynarmic's code cache grows linearly until a full
// clear, so entries stay sorted and a sampled host PC finds its guest block by binary search.
struct JitBlock {
    uintptr_t entry;
    unsigned long long size, location;
};
constexpr std::size_t jit_block_capacity = std::size_t{1} << 20;
JitBlock* core0_blocks = nullptr;
std::atomic<std::size_t> core0_block_count{0};

void PcSignal(int, siginfo_t*, void* context) {
    if (core_sample_ready.load(std::memory_order_acquire) &&
        pthread_equal(pthread_self(), core_sample_thread)) {
        const unsigned core_index = core_pc_count.load(std::memory_order_relaxed);
        if (core_index < sampled_core_pcs.size()) {
            sampled_core_pcs[core_index] = static_cast<const uintptr_t*>(context)[224 / sizeof(uintptr_t)];
            core_pc_count.store(core_index + 1, std::memory_order_release);
#if defined(EDEN_DEV_WAIT_CALLERS) && defined(PS5_NATIVE)
            const uintptr_t pc = sampled_core_pcs[core_index];
            const unsigned caller_index = core_caller_count.load(std::memory_order_relaxed);
            // Library PCs only: eboot and the JIT caches identify themselves by address.
            if (caller_index < core_caller_pcs.size() &&
                (pc < 0x400000 || pc > 0x28c2b30) &&
                (pc < 0x1200000000 || pc >= 0x1300000000)) {
                const auto* words = static_cast<const uintptr_t*>(context);
                char handler_stack_marker;
                sampled_core_callers[caller_index] = CaptureCallerChain(
                    words[runtime_rsp_offset / sizeof(uintptr_t)],
                    words[runtime_rbp_offset / sizeof(uintptr_t)],
                    reinterpret_cast<uintptr_t>(&handler_stack_marker));
                core_caller_pcs[caller_index] = pc;
                core_caller_count.store(caller_index + 1, std::memory_order_release);
            }
#endif
        }
        return;
    }
    const unsigned index = pc_count.load(std::memory_order_relaxed);
    if (index >= sampled_pcs.size()) return;
    // Native firmware 6.02 ABI, qualified by the standalone PC-sampling oracle.
    // SDK FreeBSD ucontext.mc_rip points at the wrong field on this firmware.
    sampled_pcs[index] = static_cast<const uintptr_t*>(context)[224 / sizeof(uintptr_t)];
#if defined(EDEN_DEV_WAIT_CALLERS) && defined(PS5_NATIVE)
    const auto* words = static_cast<const uintptr_t*>(context);
    char handler_stack_marker;
    sampled_callers[index] = CaptureCallerChain(words[runtime_rsp_offset / sizeof(uintptr_t)],
        words[runtime_rbp_offset / sizeof(uintptr_t)], reinterpret_cast<uintptr_t>(&handler_stack_marker));
#endif
    pc_count.store(index + 1, std::memory_order_release);
}
#endif
#ifdef PS5_NATIVE
// Whether logical CPUs 0 and 1 are one physical core, by timing. Four multiply chains on each of
// two CPUs at once: siblings take the core's one multiplier in turns and need about twice as long
// as two CPUs of different cores. The shortest of three runs of each pair, for whatever else runs
// meanwhile. (CheckWorkerTopology asks this where CPUID does not tell the cores apart.)
// (Backported from ProsperoEden.)
long long PairLoopNs(unsigned cpu_a, unsigned cpu_b) {
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::array<long long, 2> elapsed{-1, -1};
    const auto body = [&](unsigned cpu, unsigned slot) {
        cpuset_t one{};
        CPU_SET(cpu, &one);
        const bool placed = cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &one) == 0;
        sched_yield();
        ready.fetch_add(1, std::memory_order_release);
        if (!placed) return;
        // Bounded: threads of one priority are not time-sliced here.
        for (unsigned spins = 0; !go.load(std::memory_order_acquire) && spins < 200'000'000; ++spins) {}
        const long long begin = NowNs();
        unsigned long long a = cpu + 1, b = 3, c = 5, d = 7;
        for (unsigned i = 0; i < 1'500'000; ++i) {
            a = a * 6364136223846793005ULL + 1;
            b = b * 2862933555777941757ULL + 3;
            c = c * 3202034522624059733ULL + 5;
            d = d * 1442695040888963407ULL + 7;
        }
        volatile unsigned long long sink = a ^ b ^ c ^ d;
        (void)sink;
        elapsed[slot] = NowNs() - begin;
    };
    std::thread first(body, cpu_a, 0u), second(body, cpu_b, 1u);
    while (ready.load(std::memory_order_acquire) < 2) std::this_thread::yield();
    go.store(true, std::memory_order_release);
    first.join();
    second.join();
    return elapsed[0] < 0 || elapsed[1] < 0 ? -1 : std::max(elapsed[0], elapsed[1]);
}
bool AdjacentCpusShareCore() {
    long long together = -1, apart = -1;
    for (int run = 0; run < 3; ++run) {
        const long long pair = PairLoopNs(0, 1), others = PairLoopNs(0, 2);
        if (pair > 0 && (together < 0 || pair < together)) together = pair;
        if (others > 0 && (apart < 0 || others < apart)) apart = others;
    }
    const bool share = together > 0 && apart > 0 && together * 4 >= apart * 5;
    std::fprintf(stderr, "EDEN_WORKER_SMT cpus_0_1_ns=%lld cpus_0_2_ns=%lld share=%d\n", together, apart, share);
    return share;
}
std::array<unsigned, 5> worker_cpus{};
bool worker_topology_ready = false;
// Physical core (x2APIC above the SMT shift) of each allowed CPU, -1 if unknown.
std::array<int, 64> cpu_core = [] { std::array<int, 64> c{}; c.fill(-1); return c; }();
// CPUs that are neither pinned nor the GPU thread's SMT sibling.
unsigned long long secondary_cpus = 0;
std::atomic<unsigned long long> guest45_alone{0};  // (EglantinePS5) the CPUs guest cores 4 and 5 have to themselves (eden_compile_borrow_cpus)
// The process CPU set seen by the topology probe (threads may inherit narrower sets).
cpuset_t topology_allowed{};
bool topology_allowed_valid = false;
std::atomic<bool> placement_secondary{false};
std::atomic<unsigned> secondary_reports{};
void CheckWorkerTopology() {
    // Probe once per process. Later games start from a launcher thread that the first game's
    // placement left on the secondary CPUs, where the probe finds too few cores.
    if (worker_topology_ready) {
        std::fprintf(stderr, "EDEN_WORKER_TOPOLOGY ready=1 cached=1 cpus=%u,%u,%u,%u,%u\n",
            worker_cpus[0], worker_cpus[1], worker_cpus[2], worker_cpus[3], worker_cpus[4]);
        return;
    }
    cpuset_t original{};
    if (__get_cpuid_max(0, nullptr) < 0xb ||
        cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &original)) return;
    std::array<unsigned, 5> cores{};
    unsigned count = 0;
    bool changed = false, refused = false, measured = false;
    for (unsigned cpu = 0; cpu < 64; ++cpu) {
        if (!CPU_ISSET(cpu, &original)) continue;
        cpuset_t one{};
        CPU_SET(cpu, &one);
        if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &one)) {
            refused = true;
            break;
        }
        changed = true;
        unsigned a, b, c, d;
        __cpuid_count(0xb, 0, a, b, c, d);
        // Architectural SMT level: x2APIC ID above the SMT shift identifies
        // the physical core. Do not assume OS CPU numbering matches APIC IDs.
        if (!b || ((c >> 8) & 0xff) != 1 || (a & 31) >= 16) break;
        const unsigned core = d >> (a & 31);
        cpu_core[cpu] = static_cast<int>(core);
        if (count == cores.size() ||
            std::find(cores.begin(), cores.begin() + count, core) != cores.begin() + count) continue;
        cores[count] = core;
        worker_cpus[count++] = cpu;
    }
    if (changed) {
        cpuset_t restored{};
        if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &original) ||
            cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &restored) ||
            std::memcmp(&original, &restored, 8))
            throw std::runtime_error("Cannot restore topology-probe thread affinity");
    }
    // CPUID did not tell five physical cores apart: newer system software gives one answer for
    // every CPU (a console with it ran every thread unpinned: a large open-world game at 20
    // frames a second where a console with pinned threads made 26 to 29). Where CPUID does
    // answer, logical CPUs 2n and 2n+1 are one core; a timing of two pairs says whether that
    // holds here (AdjacentCpusShareCore), and then the same five CPUs are used.
    if (!refused && count != cores.size()) {
        unsigned even = 0;
        for (unsigned cpu = 0; cpu < 64; cpu += 2) even += CPU_ISSET(cpu, &original) ? 1 : 0;
        if (even >= cores.size() && CPU_ISSET(1, &original) && AdjacentCpusShareCore()) {
            count = 0;
            cpu_core.fill(-1);
            for (unsigned cpu = 0; cpu < 64; ++cpu) {
                if (!CPU_ISSET(cpu, &original)) continue;
                cpu_core[cpu] = static_cast<int>(cpu / 2);
                if ((cpu & 1) == 0 && count < cores.size()) {
                    cores[count] = cpu / 2;
                    worker_cpus[count++] = cpu;
                }
            }
            measured = true;
        }
    }
    worker_topology_ready = count == cores.size();
    topology_allowed = original;
    topology_allowed_valid = true;
    if (worker_topology_ready) {
        // Secondary threads share every CPU but the pinned ones and the GPU thread's whole core:
        // its SMT sibling left idle made the GPU thread ~19% cheaper per draw in a race, +30% fps
        // (ProsperoEden runs/place-*, 2026-11-02; secondary mask 1caa against 1e80, which kept the
        // guest cores' siblings idle instead). The guest threads are ~45% busy, so sharing their
        // siblings costs nothing measurable.
        secondary_cpus = 0;
        for (unsigned cpu = 0; cpu < 64; ++cpu) {
            if (!CPU_ISSET(cpu, &original) || cpu_core[cpu] < 0) continue;
            const bool pinned = std::find(worker_cpus.begin(), worker_cpus.end(), cpu) != worker_cpus.end();
            if (!pinned && cpu_core[cpu] != static_cast<int>(cores[4])) secondary_cpus |= 1ULL << cpu;
        }
        std::fprintf(stderr, "EDEN_WORKER_SECONDARY mask=%llx\n", secondary_cpus);
    }
    std::fprintf(stderr, "EDEN_WORKER_TOPOLOGY ready=%d distinct_cores=%u cpus=%u,%u,%u,%u,%u measured=%d\n",
        worker_topology_ready, count, worker_cpus[0], worker_cpus[1], worker_cpus[2], worker_cpus[3], worker_cpus[4],
        static_cast<int>(measured));
}
// EDEN_PS5_PLACE="CPUCore_4=1/GPUBack=10/VulkanWorker=12,13" (layout experiments; ; or / between entries): the CPUs a
// thread of that name runs on, replacing its pin or the secondary mask. Read on each placement:
// the game's env.txt arrives after the launcher's own threads were placed.
unsigned long long PlacementOverride(const char* name) {
    const char* spec = std::getenv("EDEN_PS5_PLACE");
    if (spec == nullptr || name == nullptr) return 0;
    const std::string_view wanted{name};
    std::string_view rest{spec};
    while (!rest.empty()) {
        const size_t end = rest.find_first_of(";/");
        const std::string_view entry = rest.substr(0, end);
        rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
        const size_t eq = entry.find('=');
        if (eq == std::string_view::npos || entry.substr(0, eq) != wanted) continue;
        unsigned long long mask = 0;
        std::string_view cpus = entry.substr(eq + 1);
        while (!cpus.empty()) {
            const size_t comma = cpus.find(',');
            const std::string_view item = cpus.substr(0, comma);
            cpus = comma == std::string_view::npos ? std::string_view{} : cpus.substr(comma + 1);
            unsigned cpu = 0;
            for (const char ch : item) {
                if (ch < '0' || ch > '9') break;
                cpu = cpu * 10 + static_cast<unsigned>(ch - '0');
            }
            if (!item.empty() && cpu < 64) mask |= 1ULL << cpu;
        }
        return mask;
    }
    return 0;
}
// (EglantinePS5) EDEN_PS5_GUEST45_SPLIT=1 (read at each placement; an adventure game sets it with
// EDEN_PS5_ONE_CLUSTER in main.cpp, =0 in env.txt turns it off): on the one-cluster layout, guest
// cores 4 and 5 each get a physical core of their own on the second cluster, CPUs 8 and 10
// (EDEN_PS5_GUEST45_CPUS=<a,b>), instead of floating on 1, 3, 5, 7, the SMT siblings of guest
// cores 0-3. Under the direct renderer 8 holds only the idle GPU thread (1.7% of a CPU) and 10 the
// split GPU thread's back, which it never starts. The other secondary threads stay on 9, 11 and 12.
// Why: an adventure game roaming at 93% (run 4, every thread sampled every 2 ms for 30 s):
// 5 or 6 of the six guest threads ran game code or emulator code (not idle) at once in 56% of the
// samples, on four physical cores, so most of the frame's parallel phase ran two guest threads to
// a core (a Zen 2 core gives each of two busy threads roughly 0.6 of its speed). The price: guest
// cores 4 and 5 reach the others' data across the clusters (a slower L3 hand-off) and share an L3
// with the replay threads. HostTiming then gets 1, 3, 5, 7 (EDEN_PS5_HOSTTIMING_MASK, hex): it
// waits for its events in a hardware wait there and no longer takes CPU 10 from guest core 5 (it
// floated on 1caa). The direct renderer's parallel translation workers keep off 8 and 10 (shared CPUs).
static bool Guest45Split() {
    const char* const on = std::getenv("EDEN_PS5_GUEST45_SPLIT");
    const char* const one_cluster = std::getenv("EDEN_PS5_ONE_CLUSTER");
    return on != nullptr && on[0] == '1' && one_cluster != nullptr && one_cluster[0] == '1' &&
           secondary_cpus == 0x1caaULL;
}
static long Guest45SplitCpu(const char* name) {
    const int index = std::strcmp(name, "CPUCore_4") == 0 ? 0 : std::strcmp(name, "CPUCore_5") == 0 ? 1 : -1;
    if (index < 0 || !Guest45Split()) return -1;
    const char* list = std::getenv("EDEN_PS5_GUEST45_CPUS");
    if (list == nullptr || list[0] == 0) list = "8,10";
    int at = 0;
    for (const char* p = list; *p != 0; ++at) {
        char* end = nullptr;
        const unsigned long cpu = std::strtoul(p, &end, 10);
        if (end == p) break;
        if (at == index) return cpu < 64 && CPU_ISSET(cpu, &topology_allowed) ? long(cpu) : -1L;
        p = *end == ',' ? end + 1 : end;
    }
    return -1;
}
// HostTiming (a named worker that PinWorker does not pin): EDEN_PS5_HOSTTIMING_MASK=<hex> anywhere,
// else 1, 3, 5, 7 (aa) with EDEN_PS5_GUEST45_SPLIT; otherwise it keeps the set it inherited.
static void PlaceHostTiming() {
    const char* const forced = std::getenv("EDEN_PS5_HOSTTIMING_MASK");
    const unsigned long long cpus = forced != nullptr && forced[0] != 0 ? std::strtoull(forced, nullptr, 16)
                                    : Guest45Split()                    ? 0xaaULL
                                                                        : 0ULL;
    if (cpus == 0) return;
    cpuset_t mask{};
    for (unsigned cpu = 0; cpu < 64; ++cpu)
        if (cpus & (1ULL << cpu)) CPU_SET(cpu, &mask);
    const int result = cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &mask);
    std::fprintf(stderr, "EDEN_WORKER_PLACED name=HostTiming mask=%llx error=%d\n", cpus, result ? errno : 0);
}
// (EglantinePS5) EDEN_PS5_PAR_OWN=1 (default off; read at each placement: env.txt comes late): the direct
// renderer's parallel translation workers (vk-par, vk-par2, vk-par3, vk-par4: nvn_direct vka_exec.c pw_main) a CPU
// each, off the CPUs every secondary thread shares. On the usual layout (secondary CPUs 1caa) those are
// 5, 7 and 12, two of them SMT siblings of guest cores 2 and 3, and the replay thread, its encoder, the
// completion thread and the three workers all ran there: the workers' DM_VK_PAR_CPU0..2 (10, 11, 8) go
// through sched_setaffinity, which does nothing on the console (bananative/shim/ps5/posix.h), though the
// log said "worker N on CPU N". A digging game standing at the Cave-In start (runs deep0 / deep1): the
// replay thread 16.1 / 13.7 ms a frame, its encoder's queue submits 6.9 / 13.4 ms, the workers 22.3 / 39.0 ms
// of a 19.6 / 21 ms frame: 2.3 / 3.1 CPUs of work on three logical CPUs, and with more draws given to the
// workers (DM_VK_PAR_DEEP=1) each worker draw went from 3.1 to 3.9 us and each queue submit from 285 to 516 us.
// The CPUs: EDEN_PS5_PAR_CPUS=<a,b,c> (decimal), default 10,11,9,8: the core kept for the split GPU thread's
// back (10, 11: idle under the direct renderer but for the spare shader-ahead workers of a cold run) and the
// GPU thread's SMT sibling. The fourth worker (vk-par4, DM_VK_PAR_W4, up only in the heaviest scenes) gets 8, the GPU
// thread's own CPU (1.7% busy under the direct renderer), beside the third. Only on the usual layout unless EDEN_PS5_PAR_CPUS is given; EDEN_PS5_PLACE and
// EDEN_PIN_<name> come first.
static unsigned long long ParWorkerOwn(const char* name) {
    const int index = std::strcmp(name, "vk-par") == 0 ? 0 : std::strcmp(name, "vk-par2") == 0 ? 1 : std::strcmp(name, "vk-par3") == 0 ? 2 : std::strcmp(name, "vk-par4") == 0 ? 3 : -1;
    if (index < 0) return 0;
    const char* const on = std::getenv("EDEN_PS5_PAR_OWN");
    if (on != nullptr && on[0] == '0') return 0;   // (on by default since 2026-12-16: with DM_VK_PAR_DEPTH=8 a digging game standing 87 -> 100%, walking 100%; =0: off)
    if (Guest45Split() && std::getenv("EDEN_PS5_PAR_CPUS") == nullptr) return 0;  // 8 and 10 are guest cores now
    if (std::getenv((std::string("EDEN_PIN_") + name).c_str()) != nullptr) return 0;
    const char* list = std::getenv("EDEN_PS5_PAR_CPUS");
    if (list == nullptr || list[0] == 0) {
        if (secondary_cpus != 0x1caaULL) return 0;
        list = "10,11,9,8";
    }
    int at = 0;
    for (const char* p = list; *p != 0; ++at) {
        char* end = nullptr;
        const unsigned long cpu = std::strtoul(p, &end, 10);
        if (end == p) break;
        if (at == index) return cpu < 64 ? 1ULL << cpu : 0ULL;
        p = *end == ',' ? end + 1 : end;
    }
    return 0;
}
void PlaceSecondary(const char* name) {
    unsigned long long cpus = PlacementOverride(name);
    if (cpus == 0) cpus = ParWorkerOwn(name);
    if (cpus == 0) {
        if (!placement_secondary.load(std::memory_order_relaxed) || !secondary_cpus) return;
        // With the split GPU thread on, its back gets a core of its own (the last one both of whose
        // CPUs are secondary), the SMT sibling idle: races drew 83k draws/s against 73k with the
        // back among the secondary threads (ProsperoEden runs/rp-*, rc-*, 2026-11-02).
        // dev-settings back_cpu=<n> picks the CPU. (EDEN_NX2_SPLIT=0 leaves the core shared.)
        static const int back_core = [] {
            if (const char* split = std::getenv("EDEN_NX2_SPLIT"); split != nullptr && split[0] == '0') return -1;
            for (int cpu = 62; cpu >= 0; cpu -= 2)
                if (((secondary_cpus >> cpu) & 3) == 3) return cpu;
            return -1;
        }();
        // dev-settings secondary_mask=<hex> (EDEN_SECONDARY_MASK): the CPUs the secondary threads
        // share instead. Read at the first placement, after the dev settings.
        // The back's core is kept from the other secondary threads only once the back exists:
        // Eglantine starts the split only below High GPU accuracy, and threads placed before it
        // keep the whole set (they may share the core with it).
        static std::atomic<bool> back_started{false};
        if (std::strcmp(name, "GPUBack") == 0) back_started.store(true, std::memory_order_relaxed);
        static const unsigned long long forced_mask = [] {
            const char* value = std::getenv("EDEN_SECONDARY_MASK");
            return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ULL;
        }();
        // (EglantinePS5) EDEN_PS5_ONE_CLUSTER=1 (read at each placement: a title sets it once it is
        // known): on the console's usual layout (secondary CPUs 1caa: guest cores 0-3 on 0, 2, 4, 6,
        // the GPU thread on 8, its back on 10), guest cores 4 and 5 stay on the first cluster's other
        // CPUs (1, 3, 5, 7) and every other secondary thread goes to the second cluster's spare CPUs
        // (9, 11, 12), so the six guest cores share one L3. An adventure game standing in the forest village:
        // 40.7 to 41.3 FPS against 38.3 to 38.8, interleaved.
        const char* const one_cluster = std::getenv("EDEN_PS5_ONE_CLUSTER");
        if (one_cluster != nullptr && one_cluster[0] == '1' && secondary_cpus == 0x1caaULL &&
            PlacementOverride(name) == 0) {
            const bool guest = std::strcmp(name, "CPUCore_4") == 0 || std::strcmp(name, "CPUCore_5") == 0;
            const bool back = std::strcmp(name, "GPUBack") == 0;
            if (!back) {
                cpuset_t mask{};
                // EDEN_PS5_GUEST45_MASK and EDEN_SECONDARY_MASK (hex) replace the two sets for experiments.
                const char* const guest_mask = std::getenv("EDEN_PS5_GUEST45_MASK");
                // EDEN_PS5_GUEST45_SPLIT: a CPU of the second cluster each (Guest45SplitCpu).
                const long split_cpu = guest ? Guest45SplitCpu(name) : -1;
                const unsigned long long guest_cpus = split_cpu >= 0 ? 1ULL << split_cpu
                                                      : guest_mask   ? std::strtoull(guest_mask, nullptr, 16)
                                                                     : 0xaaULL;
                const unsigned long long cpus_here = guest ? guest_cpus : (forced_mask ? forced_mask : 0x1a00ULL);
                if (split_cpu >= 0) guest45_alone.fetch_or(guest_cpus, std::memory_order_relaxed);
                for (unsigned cpu = 0; cpu < 64; ++cpu)
                    if (cpus_here & (1ULL << cpu)) CPU_SET(cpu, &mask);
                const int result = cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &mask);
                if (secondary_reports.fetch_add(1, std::memory_order_relaxed) < 64)
                    std::fprintf(stderr, "EDEN_WORKER_PLACED name=%s mask=%llx error=%d one_cluster=1\n", name, cpus_here,
                                 result ? errno : 0);
                return;
            }
        }
        const unsigned long long forced_shared = forced_mask;
        // Guest cores 4 and 5 (second-generation titles: hardware_properties.h) a CPU each, kept from the
        // other secondary threads. Cores 0-3 are pinned alone (PinWorker); 4 and 5 were secondary
        // threads, sharing CPUs with the shader compilers, the Vulkan worker and audio. A second-generation
        // job system starts a worker per core and a frame waits for its slowest one, so a compile
        // burst that preempts two of six workers holds up the frame. Chosen once: first both CPUs
        // of a core whose CPUs are all secondary (not the back's), then the SMT siblings of guest
        // cores 0-3 (which, ~45% busy, share them at no measurable cost: see CheckWorkerTopology).
        // Only when at least two CPUs stay shared. EDEN_GUEST_CORES_OWN=0: secondary, as before.
        static const std::array<int, 2> guest_own = [] {
            std::array<int, 2> own{-1, -1};
            const char* value = std::getenv("EDEN_GUEST_CORES_OWN");
            if ((value != nullptr && value[0] == '0') || forced_mask != 0) return own;
            unsigned taken = 0;
            for (int cpu = 0; cpu + 1 < 64 && taken < 2; cpu += 2)
                if (cpu != back_core && ((secondary_cpus >> cpu) & 3) == 3) {
                    own[taken++] = cpu;
                    if (taken < 2) own[taken++] = cpu + 1;
                }
            for (unsigned i = 0; i < 4 && taken < 2; ++i) {
                const int sibling = static_cast<int>(worker_cpus[i] ^ 1u);
                if (sibling < 64 && ((secondary_cpus >> sibling) & 1) && sibling != own[0]) own[taken++] = sibling;
            }
            unsigned long long rest = secondary_cpus;
            if (back_core >= 0) rest &= ~(3ULL << back_core);
            for (const int cpu : own)
                if (cpu >= 0) rest &= ~(1ULL << cpu);
            if (taken < 2 || __builtin_popcountll(rest) < 2) return std::array<int, 2>{-1, -1};
            std::printf("EDEN_GUEST_CORES_OWN CPUCore_4=%d CPUCore_5=%d\n", own[0], own[1]);
            return own;
        }();
        unsigned long long guest_own_mask = 0;
        for (const int cpu : guest_own)
            if (cpu >= 0) guest_own_mask |= 1ULL << cpu;
        const unsigned long long shared =
            (forced_shared != 0 ? forced_shared
             // The back's whole core is kept from the start (upstream PR #137: every thread placed
             // before the back could otherwise run on its CPU and its sibling).
             : back_core >= 0 ? secondary_cpus & ~(3ULL << back_core)
                              : secondary_cpus) &
            ~guest_own_mask;
        static const long back_cpu = [] {
            const char* value = std::getenv("EDEN_BACK_CPU");
            return value != nullptr ? static_cast<long>(std::strtoul(value, nullptr, 10)) : long{back_core};
        }();
        // dev-settings pin=<thread name>:<cpu> (EDEN_PIN_<name>): that secondary thread on one CPU.
        const char* const pin = std::getenv((std::string("EDEN_PIN_") + name).c_str());
        const long own_cpu = pin != nullptr ? static_cast<long>(std::strtoul(pin, nullptr, 10))
                             : std::strcmp(name, "GPUBack") == 0 ? back_cpu
                             : std::strcmp(name, "CPUCore_4") == 0 ? long{guest_own[0]}
                             : std::strcmp(name, "CPUCore_5") == 0 ? long{guest_own[1]}
                                                                  : -1;
        cpus = own_cpu >= 0 && own_cpu < 64 ? 1ULL << own_cpu : shared;
        // (EglantinePS5) EDEN_PS5_SPARE_NAMES=<name,name> (default none): those threads also on the back's core
        // while no back exists, e.g. vk-shahead,vk-libahead (the direct renderer's shader-ahead workers,
        // nvn_recompile_ahead.inc, and library threads: both at the lowest priority). Every secondary thread shares CPUs 5, 7
        // and 12 on the usual layout (mask 10a0: two of them SMT siblings of guest cores), the replay, its
        // encoder and every compile thread among them, while the core kept for the split GPU thread's back
        // (10, 11) stays idle under the direct renderer, which starts no back: in a run without caches a stage
        // the frame path translated itself took 27-36 ms there against ~9 ms alone, and the workers left
        // jobs not started. EDEN_PS5_SPARE_CPUS=<hex>: the CPUs added instead of the back's core (f00: 8-11).
        // Read at each placement: env.txt comes late.
        // (EglantinePS5) The direct renderer's spare shader-ahead workers (vk-shaspare: nvn_recompile_ahead.inc,
        // DM_VK_SHADER_AHEAD_SPARE, default 2) get the back's core alone while no back exists (10 and 11 on the usual
        // layout), not the shared CPUs: they add CPU to a cold run's translations and stage libraries instead of taking it
        // from the replay. EDEN_PS5_SPARE_HELPER_CPUS=<hex>: those CPUs instead (0: the shared ones, as every other thread).
        // So do its asynchronous pipeline threads (vk-psoasync, vka_pso.c: a pipeline whose draws are skipped until it is made;
        // bench-n-2p's menu lost 880 ms while four of them compiled on the shared CPUs). EDEN_PS5_SPARE_HELPER_ASYNC=0: not them.
        const char* const helper_async = std::getenv("EDEN_PS5_SPARE_HELPER_ASYNC");
        // And vk-specbig (nvn_recompile.c: the few very large shaders of the code pools, one at a time at the lowest priority).
        if (own_cpu < 0 && (std::strcmp(name, "vk-shaspare") == 0 || std::strcmp(name, "vk-specbig") == 0 ||
                            (std::strcmp(name, "vk-psoasync") == 0 && !(helper_async != nullptr && helper_async[0] == '0')))) {
            const char* const helper = std::getenv("EDEN_PS5_SPARE_HELPER_CPUS");
            const unsigned long long own =
                helper != nullptr && helper[0] != 0 ? std::strtoull(helper, nullptr, 16)
                : forced_shared == 0 && back_core >= 0 && !back_started.load(std::memory_order_relaxed) ? 3ULL << back_core
                                                                                                         : 0ULL;
            if (own != 0) cpus = own;
        }
        if (own_cpu < 0) {
            const char* const listed_names = std::getenv("EDEN_PS5_SPARE_NAMES");
            std::string_view left{listed_names != nullptr ? listed_names : ""};
            bool listed = false;
            while (!left.empty() && !listed) {
                const size_t comma = left.find(',');
                listed = left.substr(0, comma) == std::string_view{name};
                left = comma == std::string_view::npos ? std::string_view{} : left.substr(comma + 1);
            }
            if (listed) {
                const char* const spare = std::getenv("EDEN_PS5_SPARE_CPUS");
                cpus |= spare != nullptr ? std::strtoull(spare, nullptr, 16)
                        : forced_shared == 0 && back_core >= 0 && !back_started.load(std::memory_order_relaxed)
                              ? 3ULL << back_core
                              : 0ULL;
            }
        }
    }
    if (std::strncmp(name, "CPUCore_", 8) == 0 && __builtin_popcountll(cpus) == 1)
        guest45_alone.fetch_or(cpus, std::memory_order_relaxed);
    cpuset_t mask{};
    for (unsigned cpu = 0; cpu < 64; ++cpu)
        if (cpus & (1ULL << cpu)) CPU_SET(cpu, &mask);
    const int result = cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &mask);
    // (the spare shader-ahead workers and the asynchronous pipeline threads start after the first 64 reports: always shown)
    // (and the direct renderer's parallel translation workers, which start with the first heavy scene)
    if (secondary_reports.fetch_add(1, std::memory_order_relaxed) < 64 || std::strcmp(name, "vk-shaspare") == 0 ||
        std::strcmp(name, "vk-psoasync") == 0 || std::strcmp(name, "vk-specbig") == 0 || std::strncmp(name, "vk-par", 6) == 0)
        std::fprintf(stderr, "EDEN_WORKER_PLACED name=%s mask=%llx error=%d\n", name, cpus, result ? errno : 0);
}
void PinWorker(unsigned index, cpuset_t& affinity) {
    if (worker_topology_ready && std::strcmp(names[index], "HostTiming") == 0) {
        PlaceHostTiming();
        return;
    }
    if (!worker_topology_ready || index >= worker_cpus.size()) return;
    unsigned cpu = worker_cpus[index];
    if (const unsigned long long over = PlacementOverride(names[index]); over != 0) {
        cpu = static_cast<unsigned>(__builtin_ctzll(over));
    }
    if (!CPU_ISSET(cpu, topology_allowed_valid ? &topology_allowed : &affinity)) return;
    cpuset_t one{}, verified{};
    CPU_SET(cpu, &one);
    if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &one)) {
        std::fprintf(stderr, "EDEN_WORKER_PIN name=%s error=%d\n", names[index], errno);
        return;
    }
    if (cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &verified) ||
        std::memcmp(&one, &verified, 8)) {
        if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &affinity))
            throw std::runtime_error("Cannot restore worker affinity");
        return;
    }
    affinity = verified;
    std::fprintf(stderr, "EDEN_WORKER_PIN name=%s cpu=%u verified=1\n", names[index], cpu);
}
#endif
bool cpu_clocks_valid = false;
bool owner_cpu_clock_valid = false;
std::atomic<unsigned> sample_epoch{};
struct CpuSample {
    unsigned epoch = ~0u;
    long long mono_ns = 0, cpu_ns = -ENOTSUP;
    unsigned long long thread = 0, pc = 0;
    unsigned svc = ~0u, fpcr = 0;
    unsigned long long compilations = 0, compile_ns = 0;
};
std::array<CpuSample, 6> cpu_samples;
// Read/written only by the worker owning this core; samples use workers_mutex.
std::array<unsigned, 6> sampled_epoch{~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
clockid_t process_clock{};
int CurrentCpuClock(clockid_t* clock, bool process = false) {
#ifdef PS5_NATIVE
    // Native titles must use the imported kernel APIs. Firmware rejects direct
    // syscalls from the title. Qualification below rejects unusable CPU clocks.
    if (process) { *clock = CLOCK_PROCESS_CPUTIME_ID; return 0; }
    return pthread_getcpuclockid(pthread_self(), clock);
#else
    return process ? clock_getcpuclockid(0, clock) : pthread_getcpuclockid(pthread_self(), clock);
#endif
}
long long ClockNs(clockid_t clock) {
    timespec time{};
    if (clock_gettime(clock, &time) != 0) return -errno;
    return static_cast<long long>(time.tv_sec) * 1'000'000'000 + time.tv_nsec;
}
void CheckCpuClocks() {
    clockid_t worker_clock{};
    int worker_error = ENOENT;
    const int process_error = CurrentCpuClock(&process_clock, true);
    long long owner_begin = -1, owner_busy = -1, owner_idle = -1;
    std::binary_semaphore ready{0}, proceed{0};
    std::jthread worker([&] {
        worker_error = CurrentCpuClock(&worker_clock);
        ready.release();
        proceed.acquire();
        owner_begin = ClockNs(CLOCK_THREAD_CPUTIME_ID);
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
        while (std::chrono::steady_clock::now() < end) std::atomic_signal_fence(std::memory_order_seq_cst);
        owner_busy = ClockNs(CLOCK_THREAD_CPUTIME_ID);
        ready.release();
        proceed.acquire();
        owner_idle = ClockNs(CLOCK_THREAD_CPUTIME_ID);
    });
    ready.acquire();
    const auto cpu_begin = worker_error ? -1 : ClockNs(worker_clock);
    proceed.release();
    ready.acquire();
    const auto cpu_busy = worker_error ? -1 : ClockNs(worker_clock);
    const auto process_idle = process_error ? -1 : ClockNs(process_clock);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto cpu_idle = worker_error ? -1 : ClockNs(worker_clock);
    const auto process_end = process_error ? -1 : ClockNs(process_clock);
    proceed.release();
    worker.join();
    const auto own_busy = owner_busy - owner_begin;
    const auto own_idle = owner_idle - owner_busy;
    owner_cpu_clock_valid = owner_begin >= 0 && own_busy >= 5'000'000 &&
        own_busy < 30'000'000 && own_idle >= 0 && own_idle < own_busy / 4 + 1'000'000;
    std::printf("EDEN_PERF_OWNER_CLOCK_CHECK valid=%d busy_ns=%lld idle_ns=%lld\n",
                owner_cpu_clock_valid, own_busy, own_idle);
    const auto busy = cpu_busy - cpu_begin;
    const auto idle = cpu_idle - cpu_busy;
    const auto process_sleep = process_end - process_idle;
    cpu_clocks_valid = !worker_error && !process_error && cpu_begin >= 0 && process_idle >= 0 &&
        busy >= 1'000'000 && idle >= 0 && idle < busy / 4 + 1'000'000 &&
        process_sleep >= 0 && process_sleep < 6'000'000;
    std::printf("EDEN_PERF_CPU_CLOCK_CHECK valid=%d worker_error=%d process_error=%d "
                "worker_clock=%d process_clock=%d busy_ns=%lld idle_ns=%lld process_sleep_ns=%lld\n",
                cpu_clocks_valid, worker_error, process_error, int(worker_clock), int(process_clock),
                busy, idle, process_sleep);
}
}

void SetSecondaryPlacement(bool enabled) {
#ifdef PS5_NATIVE
    placement_secondary.store(enabled, std::memory_order_relaxed);
    if (!secondary_cpus || !topology_allowed_valid) return;
    cpuset_t mask{};
    if (enabled) {
        for (unsigned cpu = 0; cpu < 64; ++cpu)
            if (secondary_cpus & (1ULL << cpu)) CPU_SET(cpu, &mask);
    } else {
        mask = topology_allowed;
    }
    const int result = cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &mask);
    std::fprintf(stderr, "EDEN_WORKER_INHERIT enabled=%d mask=%llx error=%d\n", enabled,
                enabled ? secondary_cpus : 0ULL, result ? errno : 0);
#else
    (void)enabled;
#endif
}

void SampleGpuFrame(unsigned frame) {
    std::printf("EDEN_PERF_GPU_FRAME frame=%u mono_ns=%lld cpu_ns=%lld\n", frame,
                ClockNs(CLOCK_MONOTONIC),
                owner_cpu_clock_valid ? ClockNs(CLOCK_THREAD_CPUTIME_ID) : -static_cast<long long>(ENOTSUP));
}

extern "C" void ps5_opengl_heap_snapshot(const char* phase, unsigned iteration);
extern "C" unsigned eden_heap_arenas_created(void) __attribute__((weak));
extern "C" std::size_t eden_heap_committed(void) __attribute__((weak));
extern "C" std::size_t eden_heap_trim(void) __attribute__((weak));
extern "C" void eden_heap_sites_report(void) __attribute__((weak));
extern "C" void eden_heap_arena_takeovers(unsigned*, unsigned*) __attribute__((weak));
extern "C" void eden_heap_lock_waits_stats(unsigned long long out[10], char who[2][64]) __attribute__((weak));
extern "C" void eden_heap_give_back(std::size_t out[12]) __attribute__((weak));
extern "C" unsigned eden_heap_scratch_arenas(std::size_t* live) __attribute__((weak));
extern "C" void eden_heap_scratch_detail(unsigned* pinned, unsigned* empty, std::size_t* cached) __attribute__((weak));
extern "C" void eden_heap_scratch_pin_report(const char* why) __attribute__((weak));
extern "C" std::size_t eden_heap_arena_live __attribute__((weak));
extern "C" unsigned eden_heap_arena_empty __attribute__((weak)), eden_heap_arena_quarter __attribute__((weak));
extern "C" unsigned eden_guest_memory_wanted(void) __attribute__((weak));
extern "C" void eden_guest_memory_reserve(std::size_t* held, std::size_t* target) __attribute__((weak));

#ifdef PS5_NATIVE
// Open file descriptors by type, against the process limit, and the IOFiles Eden holds by folder
// (Common::FS::ReportOpenFiles): a handle leak shows as one count growing every 20 s.
extern "C" void eden_fd_paths_report(FILE* out);
static void ReportFileHandles() {
    struct rlimit limit {};
    getrlimit(RLIMIT_NOFILE, &limit);
    const int top = static_cast<int>(std::min<rlim_t>(limit.rlim_cur > 0 ? limit.rlim_cur : 1024, 1024));
    int regular = 0, sockets = 0, pipes = 0, other = 0, highest = -1;
    for (int fd = 0; fd < top; ++fd) {
        struct stat info {};
        if (fstat(fd, &info) != 0) continue;
        highest = fd;
        if (S_ISREG(info.st_mode)) ++regular;
        else if (S_ISSOCK(info.st_mode)) ++sockets;
        else if (S_ISFIFO(info.st_mode)) ++pipes;
        else ++other;
    }
    std::fprintf(stderr, "EDEN_FD open=%d regular=%d sockets=%d pipes=%d other=%d highest=%d limit=%lld\n",
                 regular + sockets + pipes + other, regular, sockets, pipes, other, highest,
                 static_cast<long long>(limit.rlim_cur));
    ::Common::FS::ReportOpenFiles(stderr);
    eden_fd_paths_report(stderr);
}

// The largest free block of direct memory is what the next graphics allocation needs. Looked at
// again every 100 ms; called on the GPU thread by the texture collector (KeepDirtyTextures).
static std::atomic<unsigned long long> largest_free_block{0};
// RADV's per-priority report (tools/patch-radv-memory-report.py, RADV_PS5_MEMORY_REPORT=1). It ran
// only on memory budget queries, and the texture collector now reads the pool instead.
extern "C" void eden_radv_private_radv_ps5_memory_report(unsigned long long pool, unsigned long long available,
                                                        unsigned long long driver) __attribute__((weak));
// EDEN_MEMORY_TOP every 30 s: one compact line of the memory parts (MiB) and the ones that grew most since the first line and in the last 30 s, for the soak monitor
// (a leak shows as one part climbing course after course). EDEN_MEMORY_TOP=0: none.
static void ReportMemoryTop(long long now, unsigned long long driver, std::size_t guest_held) {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_MEMORY_TOP");
        return value == nullptr || value[0] != '0';
    }();
    static long long last_ns = 0;
    if (!on || (last_ns != 0 && now - last_ns < 30'000'000'000)) return;
    last_ns = now;
    enum { kDriver, kGuest, kHeapUse, kHeapHeld, kHeapArenas, kImages, kSparse, kSparseTiles, kPlaced, kScratch, kParts };
    static const char* const names[kParts] = {"driver", "guest", "heap_use", "heap_held", "heap_arenas", "images", "sparse_blocks", "sparse_tiles", "placed", "scratch"};
    long long v[kParts] = {};
    v[kDriver] = static_cast<long long>(driver >> 20);
    v[kGuest] = static_cast<long long>(guest_held >> 20);
    if (eden_heap_usage) {
        std::size_t held = 0, in_use = 0, returned = 0;
        eden_heap_usage(&held, &in_use, &returned);
        v[kHeapUse] = static_cast<long long>(in_use >> 20);
        v[kHeapHeld] = static_cast<long long>(held >> 20);
    }
    if (eden_heap_slack) {
        std::size_t tcache = 0, arenas = 0;
        unsigned holders = 0, count = 0;
        eden_heap_slack(&tcache, &arenas, &holders, &count);
        v[kHeapArenas] = static_cast<long long>(arenas >> 20);
    }
    unsigned long long parts[9] = {};
    std::size_t flex_free = 0;   // the flexible pool (thread stacks, fiber stacks, the system's own allocations): left (MiB)
    sceKernelAvailableFlexibleMemorySize(&flex_free);
    if (nvn_direct_mem_parts) nvn_direct_mem_parts(parts);
    v[kImages] = static_cast<long long>(parts[0] >> 20);
    v[kSparse] = static_cast<long long>(parts[2] >> 20);
    v[kSparseTiles] = static_cast<long long>(parts[4] >> 20);
    v[kPlaced] = static_cast<long long>(parts[6] >> 20);
    v[kScratch] = static_cast<long long>(parts[7] >> 20);
    static long long first[kParts], prev[kParts];
    static bool have_first = false;
    if (!have_first) {
        std::copy(v, v + kParts, first);
        std::copy(v, v + kParts, prev);
        have_first = true;
    }
    // The parts by growth since the first line (largest first), then by change in the last 30 s (largest either way)
    int order[kParts], recent[kParts];
    for (int i = 0; i < kParts; ++i) order[i] = recent[i] = i;
    // sparse_tiles counts a shared tile once per tile (memory the tiles would hold apart): not memory held, so it is
    // left out of the rankings (sparse_blocks is the tiles' memory; soakprobe3 read its climb as a leak while the blocks stayed flat)
    const auto grew = [&](int i) { return i == kSparseTiles ? LLONG_MIN : v[i] - first[i]; };
    const auto moved = [&](int i) { return i == kSparseTiles ? -1LL : std::llabs(v[i] - prev[i]); };
    std::sort(order, order + kParts, [&](int a, int b) { return grew(a) > grew(b); });
    std::sort(recent, recent + kParts, [&](int a, int b) { return moved(a) > moved(b); });
    char line[1024];
    int n = std::snprintf(line, sizeof line, "EDEN_MEMORY_TOP t=%lld", now / 1'000'000'000);
    for (int i = 0; i < kParts && n < static_cast<int>(sizeof line); ++i)
        n += std::snprintf(line + n, sizeof line - n, " %s=%lld", names[i], v[i]);
    if (n < static_cast<int>(sizeof line))
        n += std::snprintf(line + n, sizeof line - n, " images_n=%llu shared_saved=%llu dpools=%llu flex_free=%zu | grew:", parts[1], parts[5] >> 20, parts[8],
                           flex_free >> 20);
    for (int i = 0; i < 4 && n < static_cast<int>(sizeof line); ++i)
        n += std::snprintf(line + n, sizeof line - n, " %s%+lld", names[order[i]], v[order[i]] - first[order[i]]);
    if (n < static_cast<int>(sizeof line)) n += std::snprintf(line + n, sizeof line - n, " | 30s:");
    for (int i = 0; i < 3 && n < static_cast<int>(sizeof line); ++i)
        n += std::snprintf(line + n, sizeof line - n, " %s%+lld", names[recent[i]], v[recent[i]] - prev[recent[i]]);
    std::fprintf(stderr, "%s\n", line);
    std::copy(v, v + kParts, prev);
}
extern "C" void nvn_direct_mem_detail(unsigned long long o[8]) __attribute__((weak));
extern "C" std::size_t eden_pool_free_walk(void) __attribute__((weak));
extern "C" unsigned eden_direct_tracked(std::int64_t* start, std::size_t* size, unsigned char* kind, unsigned max) __attribute__((weak));
extern "C" int sceKernelDebugOutText(int, const char*);
extern "C" void eden_direct_owners(std::size_t bytes[256], std::uintptr_t place[256], std::int64_t out[3], std::int64_t* bare_start,
                                   std::size_t* bare_size, int* bare_type, unsigned most) __attribute__((weak));
// (EglantinePS5) EDEN_POOL_SITES, with EDEN_MEM_ROOM=1 only, once a minute: the pool's taken memory by the place in the code
// that asked for it (src/direct_memory.c), so that what EDEN_POOL_OWNERS calls "other" has a name. taken is from a walk of
// the pool, so free here is all that is free, in pieces too. Each place: its address as EDEN_HEAP_SITE's (llvm-symbolizer),
// MiB. reserve: the pool reserve. bare: taken past this app's code (the system's own libraries), and its largest stretches
// (MiB, memory type @ start in MiB). The driver's places hold what it has now: what its trim gave back is not in them.
static void ReportPoolSites(long long now, long long total) {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_MEM_ROOM");
        return value != nullptr && value[0] != 0 && value[0] != '0';
    }();
    static long long last_ns = 0;
    if (!on || !eden_direct_owners || total <= 0 || (last_ns != 0 && now - last_ns < 60'000'000'000)) return;
    last_ns = now;
    constexpr unsigned kBare = 8;
    static std::size_t bytes[256]; // (one thread reports)
    static std::uintptr_t place[256];
    std::int64_t out[3] = {}, bare_start[kBare] = {};
    std::size_t bare_size[kBare] = {};
    int bare_type[kBare] = {};
    eden_direct_owners(bytes, place, out, bare_start, bare_size, bare_type, kBare);
    char line[1500];
    int n = std::snprintf(line, sizeof line, "EDEN_POOL_SITES t=%lld taken=%lld free=%lld regions=%lld%s walk_ms=%lld | reserve=%zu bare=%zu (",
                          now / 1'000'000'000, static_cast<long long>(out[0] >> 20), (total - static_cast<long long>(out[0])) >> 20,
                          static_cast<long long>(out[1]), out[2] != 0 ? "" : " (not all)", (NowNs() - now) / 1'000'000, bytes[1] >> 20, bytes[0] >> 20);
    const auto room = [&] { return n > 0 && static_cast<std::size_t>(n) < sizeof line ? sizeof line - static_cast<std::size_t>(n) : 0; };
    for (unsigned i = 0; i < kBare && bare_size[i] != 0 && room() != 0; ++i)
        n += std::snprintf(line + n, room(), "%s%.1f t%d @%lld", i != 0 ? ", " : "", static_cast<double>(bare_size[i]) / 1048576.0, bare_type[i],
                           static_cast<long long>(bare_start[i] >> 20));
    if (room() != 0) n += std::snprintf(line + n, room(), ")%s", bytes[255] != 0 ? " + more places than kept;" : ";");
    for (unsigned shown = 0; shown < 40 && room() != 0; ++shown) { // the largest first
        unsigned most = 2;
        for (unsigned i = 3; i < 255; ++i)
            if (bytes[i] > bytes[most]) most = i;
        if (bytes[most] < (std::size_t{1} << 20)) break;
        n += std::snprintf(line + n, room(), " %lx=%zu", static_cast<unsigned long>(place[most] - 0x400000ul), bytes[most] >> 20);
        bytes[most] = 0;
    }
    std::fprintf(stderr, "%.*s\n", static_cast<int>(sizeof line), line);
}
// EDEN_POOL_OWNERS every 30 s, in stderr.log and the kernel log (which outlives a restart of the app): who holds the
// console's 12,224 MiB, from counters (no walk of the pool), MiB. taken is all but what is free; the parts after it,
// up to other, add up to it: guest (its own slots, the placed pools the GPU reads among them), driver (images_mib,
// image blocks' free space, mesh emulation, scratch and its own: see "of the driver"; what its trim gave back is still
// counted, so other can read low), heap held, packed store, the unit slabs' free units (those in use are the guest's or the
// store's), JIT code, tables,
// dense blocks (the heap's large ones left out), pool reserve. EDEN_POOL_OWNERS=0: none.
// small2m (once "stacks"): every 2 MiB block asked for anywhere, MiB/count. Those are the threads' stacks and also the
// driver's own 2 MiB pieces, hundreds of them, which driver has counted already: so it is told, not added up (it made
// other read 0.5 GiB below nothing in run 373); the stacks themselves are in other.
static void ReportPoolOwners(long long now, long long total, std::size_t largest, unsigned long long driver, std::size_t guest_held,
                             std::size_t reserve_held) {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_POOL_OWNERS");
        return value == nullptr || value[0] != '0';
    }();
    static long long last_ns = 0;
    if (!on || !eden_memory_parts || total <= 0 || (last_ns != 0 && now - last_ns < 30'000'000'000)) return;
    last_ns = now;
    unsigned long long own[6] = {}, detail[8] = {}, parts[9] = {};
    eden_memory_parts(own);
    if (nvn_direct_mem_detail) nvn_direct_mem_detail(detail);
    if (nvn_direct_mem_parts) nvn_direct_mem_parts(parts);
    std::size_t held = 0, in_use = 0, returned = 0;
    if (eden_heap_usage) eden_heap_usage(&held, &in_use, &returned);
    unsigned large_blocks = 0;
    const unsigned long long large = eden_heap_large_held ? eden_heap_large_held(&large_blocks) : 0;
    const unsigned long long dense = own[3] > large ? own[3] - large : 0;
    constexpr unsigned kMost = 1024;
    static std::int64_t starts[kMost];  // (one thread reports)
    static std::size_t sizes[kMost];
    static unsigned char kinds[kMost];
    unsigned long long stacks = 0, rings = 0;
    unsigned stack_count = 0;
    if (eden_direct_tracked) {
        const unsigned count = std::min(eden_direct_tracked(starts, sizes, kinds, kMost), kMost);
        for (unsigned i = 0; i < count; ++i) {
            if (kinds[i] == 2) rings += sizes[i];
            else stacks += sizes[i], ++stack_count;
        }
    }
    // (Counted here: with room in the pool eden_pool_free_pieces has no count, and the largest block alone hid what had gone back.)
    const std::size_t pieces = eden_pool_free_walk ? eden_pool_free_walk() : 0;
    const long long free = static_cast<long long>(std::max(pieces, largest));
    const long long taken = total - free;
    const long long known = static_cast<long long>(guest_held + driver + held + own[4] + own[5] + own[2] + own[1] + rings + dense + reserve_held);
    const auto mib = [](unsigned long long bytes) { return bytes >> 20; };
    char line[900];
    std::snprintf(line, sizeof line,
                  "EDEN_POOL_OWNERS t=%lld taken=%lld free=%lld | guest=%llu driver=%llu heap=%llu store=%llu slabs=%llu jit=%llu tables=%llu "
                  "rings=%llu dense=%llu reserve=%llu other=%lld (small2m=%llu/%u) | of the driver: images=%llu/%llu blocks=%llu blocks_free=%llu "
                  "dedicated=%llu mesh=%llu scratch=%llu; placed=%llu targets=%llu idle120=%llu guarded=%llu over_older=%llu | heap_use=%llu heap_large=%llu\n",
                  now / 1'000'000'000, taken >> 20, free >> 20, mib(guest_held), mib(driver), mib(held), mib(own[4]), mib(own[5]), mib(own[2]), mib(own[1]),
                  mib(rings), mib(dense), mib(reserve_held), (taken - known) / (1 << 20), mib(stacks), stack_count, mib(parts[0]), parts[1], mib(detail[1]), mib(detail[2]),
                  mib(detail[3]), mib(detail[0]), mib(parts[7]), mib(parts[6]), mib(detail[4]), mib(detail[5]), mib(detail[6]), mib(detail[7]), mib(in_use), mib(large));
    std::fprintf(stderr, "%.*s", static_cast<int>(sizeof line), line); // (by way of the log front: fputs is not)
    sceKernelDebugOutText(0, line);
}
static void RefreshFreeMemoryNow(long long now);
// (EglantinePS5) EDEN_MEMORY_REFRESH_ASYNC (on; =0: the look made by whichever thread asks, at most every
// 100 ms, as before): the pool is looked at by a thread of its own, ten times a second while anyone asks,
// and the askers (the caches' "memory in use" and "memory short": the GPU thread at every present, the
// direct renderer's replay thread at its texture budget) read what it last found. The look is two kernel
// calls and, every 10 s, the memory reports to stderr; with the console's storage or its kernel busy one
// look took the replay thread 955 and 965 ms and the GPU thread, inside a present, 5.8 s in two stalls of
// one race minute (runs/bench-v29cold), the game waiting each time. What an asker reads is at most ~0.2 s old
// instead of 0.1 s: the budgets it feeds move by tens of MiB a second at most. The very first look is
// made by its asker, so no asker reads "not known" for want of the thread.
static std::atomic<long long> memory_refresh_asked_ns{0};
static void RefreshFreeMemory() {
#if defined(PS5_NATIVE) || defined(__linux__)
    Eden::HangStacks::Beat();
#endif
    const long long now = NowNs();
    static const bool async = [] {
        const char* value = std::getenv("EDEN_MEMORY_REFRESH_ASYNC");
        return value == nullptr || value[0] != '0';
    }();
    if (async) {
        static std::atomic<int> started{0};
        memory_refresh_asked_ns.store(now, std::memory_order_relaxed);
        int none = 0;
        if (started.load(std::memory_order_relaxed) == 0 && started.compare_exchange_strong(none, 1)) {
            RefreshFreeMemoryNow(now);
            std::thread([] {
                RegisterWorker("MemoryWatch");
                for (;;) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    const long long at = NowNs();
                    // Nobody asked for a second (the launcher, a stopped game): nothing to look at.
                    if (at - memory_refresh_asked_ns.load(std::memory_order_relaxed) > 1'000'000'000) continue;
                    RefreshFreeMemoryNow(at);
                }
            }).detach();
        }
        return;
    }
    static std::atomic<long long> checked_ns{0};
    if (const long long last = checked_ns.load(std::memory_order_relaxed); last != 0 && now - last < 100'000'000)
        return;
    checked_ns.store(now, std::memory_order_relaxed);
    RefreshFreeMemoryNow(now);
}
static void RefreshFreeMemoryNow(const long long now) {
    std::int64_t start = 0;
    std::size_t largest = 0;
    const std::int64_t total = sceKernelGetDirectMemorySize();
    const bool known = total > 0 && sceKernelAvailableDirectMemorySize(0, total, 0x4000, &start, &largest) == 0;
    std::size_t held = 0, target = 0;
    if (eden_guest_memory_reserve) eden_guest_memory_reserve(&held, &target);
    // What the driver can be given is what the pool has free in 2 MiB pieces, not only its largest
    // free block (it builds a buffer from pieces when no run is that long). Late in a racing game
    // session the largest block was 4 to 10 MiB with 200 to 570 MiB free in pieces, and the
    // caches were told that nothing was free at all. EDEN_POOL_FREE_PIECES=0: the largest block, as before.
    static const bool pieces_wanted = [] {
        const char* value = std::getenv("EDEN_POOL_FREE_PIECES");
        return value == nullptr || value[0] != '0';
    }();
    std::size_t free_now = largest;
    if (pieces_wanted && eden_pool_free_pieces) free_now = std::max(free_now, eden_pool_free_pieces());
    const PoolView view = ViewOfPool(known, free_now, held, target);
    largest_free_block.store(known ? (view.free != 0 ? view.free : 1) : 0, std::memory_order_relaxed);
    graphics_memory_short.store(view.short_memory, std::memory_order_relaxed);
    // The pool, the guest's memory and the heap in stderr.log every 20 s, to see what holds it (not with
    // Settings > Diagnostics > Logs off: logs_switch.h).
    static std::atomic<long long> summary_ns{0};
    if (Eden::Logs::On() && now - summary_ns.load(std::memory_order_relaxed) >= 10'000'000'000) {
        summary_ns.store(now, std::memory_order_relaxed);
        std::size_t guest_span = 0, guest_held = 0;
        ::Common::GuestMemoryUsage(&guest_span, &guest_held);
        const auto kernel_memory = guest_kernel_memory.load(std::memory_order_relaxed);
        std::fprintf(stderr, "EDEN_MEMORY pool largest free block %zu MiB, short=%d; the guest's memory holds %zu MiB"
                     " (the kernel maps %llu MiB)\n",
                     largest >> 20, int(view.short_memory), guest_held >> 20,
                     kernel_memory ? kernel_memory() >> 20 : 0ULL);
        std::fprintf(stderr, "EDEN_MEMORY_PARTS t=%lld driver_mib=%llu guest_held_mib=%zu guest_span_mib=%zu\n",
                     now / 1'000'000'000,
                     &eden_radv_private_radv_ps5_allocated_bytes != nullptr
                         ? __atomic_load_n(&eden_radv_private_radv_ps5_allocated_bytes, __ATOMIC_RELAXED) >> 20 : 0ULL,
                     guest_held >> 20, guest_span >> 20);
        if (&eden_radv_private_radv_ps5_memory_report != nullptr && &eden_radv_private_radv_ps5_allocated_bytes != nullptr)
            eden_radv_private_radv_ps5_memory_report(
                static_cast<unsigned long long>(total > 0 ? total : 0), largest,
                __atomic_load_n(&eden_radv_private_radv_ps5_allocated_bytes, __ATOMIC_RELAXED));
        ReportHeap("every 20 s");
        ReportFileHandles();
        ::Kernel::Svc::MemoryStats::Report(stderr);
        if (const auto pools = guest_pool_report.load(std::memory_order_relaxed)) pools();
        ReportMemoryTop(now,
                        &eden_radv_private_radv_ps5_allocated_bytes != nullptr
                            ? __atomic_load_n(&eden_radv_private_radv_ps5_allocated_bytes, __ATOMIC_RELAXED) : 0ULL,
                        guest_held);
        ReportPoolSites(now, total);
        ReportPoolOwners(now, total, largest,
                         &eden_radv_private_radv_ps5_allocated_bytes != nullptr
                             ? __atomic_load_n(&eden_radv_private_radv_ps5_allocated_bytes, __ATOMIC_RELAXED) : 0ULL,
                         guest_held, held);
    }
    // The heap's empty spaces go back to the pool while it is short (every 2 s at most).
    static std::atomic<long long> trimmed_ns{0};
    if (view.short_memory && now - trimmed_ns.load(std::memory_order_relaxed) >= 2'000'000'000) {
        trimmed_ns.store(now, std::memory_order_relaxed);
        TrimHeap("the pool is short");
    } else if (known && HeapSlackDue(now, largest)) {
        TrimHeap("it holds much more than it uses");
    }
}
// A write to the guest's memory waiting for a block (src/guest_memory_service.inc, WaitForBlock): the game's own
// memory comes first, so while one waits the caches see memory short and none free, and the texture collector
// evicts at its hardest until the write has its block.
static bool GuestMemoryWanted() {
    return eden_guest_memory_wanted && eden_guest_memory_wanted() != 0;
}
static bool GraphicsMemoryShort() {
    if (GuestMemoryWanted()) return true;
    RefreshFreeMemory();
    return graphics_memory_short.load(std::memory_order_relaxed);
}
// What the caches' "memory in use" is measured against (performance.h, graphics_memory_free).
static unsigned long long GraphicsMemoryFree() {
    if (GuestMemoryWanted()) return 1; // not 0: the caches read 0 as "not known"
    RefreshFreeMemory();
    return largest_free_block.load(std::memory_order_relaxed);
}
[[maybe_unused]] static const bool graphics_memory_probe_installed =
    (graphics_memory_probe.store(&GraphicsMemoryShort, std::memory_order_relaxed),
     graphics_memory_free.store(&GraphicsMemoryFree, std::memory_order_relaxed), true);
#endif

namespace {
std::mutex hle_mutex;
// Keyed by the service's name pointer (one per service object) and command id.
std::map<std::pair<const char*, unsigned>, std::pair<unsigned long long, unsigned long long>> hle_calls;
} // namespace

void RecordHle(const char* service, unsigned command, long long ns) {
    std::lock_guard lock(hle_mutex);
    auto& entry = hle_calls[{service, command}];
    ++entry.first;
    entry.second += static_cast<unsigned long long>(ns > 0 ? ns : 0);
}

void ReportHeap(const char* why) {
    if (!eden_heap_usage || !Eden::Logs::On()) return;  // (Settings > Diagnostics > Logs off: logs_switch.h)
    std::size_t held = 0, in_use = 0, returned = 0;
    eden_heap_usage(&held, &in_use, &returned);
    unsigned large_blocks = 0;
    const std::size_t large = eden_heap_large_held ? eden_heap_large_held(&large_blocks) : 0;
    std::fprintf(stderr, "[Tengu] heap: holds %zu MiB (%zu MiB of pieces, %zu MiB in %u large blocks), "
                         "%zu MiB of it in use; %zu MiB given back so far (%s)\n",
                 held >> 20, (held - large) >> 20, large >> 20, large_blocks, in_use >> 20, returned >> 20, why);
    if (eden_heap_slack) {
        std::size_t tcache = 0, arenas = 0;
        unsigned holders = 0, arena_count = 0;
        eden_heap_slack(&tcache, &arenas, &holders, &arena_count);
        // Arenas under half full a thread went on in: one no thread used, one another thread used (both then wait for its lock)
        unsigned taken_free = 0, taken_shared = 0;
        if (eden_heap_arena_takeovers) eden_heap_arena_takeovers(&taken_free, &taken_shared);
        std::fprintf(stderr, "EDEN_HEAP_SLACK tcache=%zuMiB arenas=%u (%zuMiB, %u threads; live %zuMiB, %u empty, %u under a quarter) spaces_outside_arenas=%zuMiB taken_over=%u shared=%u\n",
                     tcache >> 20, arena_count, arenas >> 20, holders, eden_heap_arena_live >> 20,
                     eden_heap_arena_empty, eden_heap_arena_quarter,
                     ((held - large) > arenas ? (held - large) - arenas : 0) >> 20, taken_free, taken_shared);
    }
    if (eden_heap_lock_waits_stats) {
        unsigned long long waits[10]{};
        char who[2][64]{};
        eden_heap_lock_waits_stats(waits, who);
        std::fprintf(stderr, "EDEN_HEAP_LOCK_WAITS so far %llu, past the spin %llu (%.1f ms), 1 ms or more %llu, priorities lent %llu, the longest %.1f ms; %.1f ms of it all the waiter had no CPU; waiters of the default priority or above: 1 ms or more %llu (%.1f ms), the longest %.1f ms: %s waited for %s\n",
                     waits[0], waits[1], waits[4] / 1e6, waits[2], waits[3], waits[5] / 1e6, waits[6] / 1e6, waits[7], waits[8] / 1e6, waits[9] / 1e6, who[0][0] ? who[0] : "-", who[1][0] ? who[1] : "-");
    }
    if (eden_heap_give_back) {
        // What the heap holds over what it uses, and how what it gave back went (headless/heap_arenas.inc,
        // "Memory given back in whole 2 MiB blocks"): arenas with memory of their own and the free runs of
        // the spaces go back as whole 2 MiB blocks, which the pool's other takers can use, and so do whole
        // spaces; a released arena carved from a space leaves a hole of 2 MiB less 16 KiB (holes: with
        // EDEN_HEAP_ARENA_OWN=0, or when an arena found no slot of its own). runs_taken_again is what
        // requests took back of the runs given back: near runs_back, the runs are parked too eagerly
        // (EDEN_HEAP_PARK_S, EDEN_HEAP_PARK_HOLD). The trim times are those of eden_heap_trim itself.
        std::size_t back[12] = {};
        eden_heap_give_back(back);
        const std::size_t whole = back[1] + back[4];
        const std::size_t spaces = returned > whole + back[7] ? returned - whole - back[7] : 0;
        std::fprintf(stderr, "EDEN_HEAP_GIVEBACK over=%zuMiB (held less in use) own_arenas=%zuMiB arenas_back=%zuMiB "
                             "runs_out=%zuMiB runs=%zu runs_back=%zuMiB runs_taken_again=%zuMiB spaces_back=%zuMiB "
                             "whole_2MiB_back=%zuMiB holes=%zuMiB holes_back=%zuMiB "
                             "trim_last_us=%zu trim_longest_us=%zu trim_total_ms=%zu trims=%zu\n",
                     (held > in_use ? held - in_use : 0) >> 20, back[0] >> 20, back[1] >> 20, back[2] >> 20, back[3],
                     back[4] >> 20, back[5] >> 20, spaces >> 20, (whole + spaces) >> 20, back[6] >> 20, back[7] >> 20,
                     back[8] / 1000, back[9] / 1000, back[10] / 1000000, back[11]);
    }
    if (eden_heap_scratch_arenas) {
        // The driver's compiler memory (headless/heap_arenas.inc, "Scratch arenas"): arenas that go
        // back once the builds using them are done.
        std::size_t live = 0;
        const unsigned scratch = eden_heap_scratch_arenas(&live);
        // What keeps them: arenas holding something but under a quarter full, empty ones (the next
        // trim gives them back), and freed scratch blocks kept in the threads' caches.
        unsigned pinned = 0, empty = 0;
        std::size_t cached = 0;
        if (eden_heap_scratch_detail) eden_heap_scratch_detail(&pinned, &empty, &cached);
        std::fprintf(stderr, "EDEN_HEAP_SCRATCH arenas=%u (%u MiB) live=%zuMiB pinned=%u empty=%u cached=%zuKiB\n",
                     scratch, scratch * 2u, live >> 20, pinned, empty, cached >> 10);
    }
    // Which blocks keep the pinned scratch arenas (EDEN_HEAP_SCRATCH_PIN=1; nothing without it).
    if (eden_heap_scratch_pin_report) eden_heap_scratch_pin_report(nullptr);
    // The places that hold the heap, a measurement: it walks the table of followed blocks and
    // writes some thirty lines, 0.8 s on the GPU thread that asks (the texture collector's "is
    // memory short?"), and it came with every heap trim (each 2 s while the pool is short) and
    // every 10 s: an adventure game stopped drawing for 0.8 to 1.5 s each time. EDEN_HEAP_SITES=1
    // has the reports carry it again.
    static const bool sites = [] {
        const char* const value = std::getenv("EDEN_HEAP_SITES");
        return value != nullptr && value[0] == '1';
    }();
    if (eden_heap_sites_report && sites) eden_heap_sites_report();
}

std::size_t TrimHeap(const char* why) {
    if (!eden_heap_trim) return 0;
    const long long start = NowNs();
    const std::size_t returned = eden_heap_trim();
    // On the thread that asks "is memory short?" (the GPU thread): a slow trim is a frame held.
    if (const long long ms = (NowNs() - start) / 1'000'000; ms >= 50)
        std::fprintf(stderr, "EDEN_HEAP_TRIM took %lld ms for %zu MiB (%s)\n", ms, returned >> 20, why);
    if (returned != 0) {
        char text[160];
        std::snprintf(text, sizeof(text), "gave back %zu MiB: %s", returned >> 20, why);
        ReportHeap(text);
    }
    return returned;
}

// What the process holds of the console's memory, in one line of stderr.log (fresh_start.h): when the app
// starts, when a game starts and when one has ended. The first call's largest free block is the one the later
// lines are compared with ("at app start"). Returns the largest free block (0: not known).
// What the first MemorySummary saw ("at app start"), for the lines after a game (SessionCleanup).
extern "C" void eden_heap_census(std::size_t out[18]) __attribute__((weak));
namespace {
struct StartPicture {
    std::atomic<bool> set{false};
    std::size_t heap_held = 0, heap_in_use = 0, census[18] = {};
    unsigned blocks = 0;
    long long taken_mib = 0;
};
StartPicture start_picture;
} // namespace
std::size_t MemorySummary(const char* when) {
    if (!Eden::Logs::On()) return 0;  // (Settings > Diagnostics > Logs off: logs_switch.h)
#ifdef PS5_NATIVE
    static std::atomic<std::size_t> at_start{0};
    const std::int64_t total = sceKernelGetDirectMemorySize();
    std::int64_t start = 0;
    std::size_t largest = 0;
    const bool known = total > 0 && sceKernelAvailableDirectMemorySize(0, total, 0x4000, &start, &largest) == 0;
    // All that is free against the largest block: how much of the pool is holes between what is taken.
    std::int64_t taken = 0, offset = 0;
    unsigned regions = 0;
    DirectMemoryRegion region{};
    while (known && offset < total && regions < 8192 &&
           sceKernelDirectMemoryQuery(offset, 1, &region, sizeof(region)) == 0 && region.end > offset) {
        taken += region.end - region.start;
        offset = region.end;
        ++regions;
    }
    std::size_t held = 0, in_use = 0, returned = 0, guest_span = 0, guest_held = 0, flexible = 0;
    if (eden_heap_usage) eden_heap_usage(&held, &in_use, &returned);
    ::Common::GuestMemoryUsage(&guest_span, &guest_held);
    (void)sceKernelAvailableFlexibleMemorySize(&flexible);
    const unsigned long long driver = &eden_radv_private_radv_ps5_allocated_bytes != nullptr
        ? __atomic_load_n(&eden_radv_private_radv_ps5_allocated_bytes, __ATOMIC_RELAXED) : 0ULL;
    std::size_t first = at_start.load(std::memory_order_relaxed);
    if (known && first == 0) {
        at_start.store(largest != 0 ? largest : 1, std::memory_order_relaxed);
        first = largest;
    }
    if (!start_picture.set.exchange(true, std::memory_order_relaxed)) {
        start_picture.heap_held = held;
        start_picture.heap_in_use = in_use;
        start_picture.blocks = regions;
        start_picture.taken_mib = taken >> 20;
        if (eden_heap_census) eden_heap_census(start_picture.census);
    }
    std::fprintf(stderr, "[Tengu] memory %s: pool largest free block %zu MiB (%zu at app start), %lld MiB free "
                         "of %lld in all (%u blocks taken); held: heap %zu MiB (%zu in use), graphics driver %llu MiB, "
                         "game memory %zu MiB; flexible memory free %zu MiB%s\n",
                 when, largest >> 20, first >> 20, known && regions != 0 ? static_cast<long long>((total - taken) >> 20) : -1LL,
                 static_cast<long long>((total > 0 ? total : 0) >> 20), regions, held >> 20, in_use >> 20, driver >> 20,
                 guest_held >> 20, flexible >> 20, known ? "" : " (the pool could not be read)");
    return known ? largest : 0;
#else
    (void)when;
    return 0;
#endif
}

// ---- After a game, in the same process (headless/fresh_start_run.h Leave) ----
//
// What a game leaves is given back as far as it can be, and the log says what went back by kind and
// what is still held by kind, against the app's start:
//   - the heap (headless/heap_arenas.inc eden_heap_session_trim): the caches of freed blocks threads
//     keep (they kept arenas and spaces from going back), every empty arena but EDEN_HEAP_SESSION_ARENA_KEEP
//     (2), the empty spaces, and all the free 2 MiB runs of the spaces that stay;
//   - the pool (src/direct_memory.c eden_direct_rescan): the floor below which the blocks that stay are
//     placed goes up again, and the room a game left above it is used first by the next ones;
//   - the pool's blocks still taken are named by owner (EDEN_POOL_BLOCKS).
// Ten seconds later (SessionCleanupTick, from the log writer's thread) the heap is trimmed again, once the
// threads that live on have emptied their caches, unless a game has started. Switches (env.txt):
// EDEN_SESSION_CLEANUP=0 (the trim of before: none of this), EDEN_HEAP_SESSION_CACHES=0 (the other threads'
// caches stay), EDEN_HEAP_SESSION_ARENA_KEEP=N (empty arenas that stay, 0..64), EDEN_DIRECT_GAPS=0 (the
// floor and the room above it as before), EDEN_SESSION_CLEANUP_LATER_S=N (0: no second pass; default 10).
extern "C" std::size_t eden_heap_session_trim(std::size_t out[6], int other_threads, long keep) __attribute__((weak));
extern "C" int eden_heap_kind_of(std::uintptr_t address) __attribute__((weak));
extern "C" int eden_direct_rescan(std::int64_t out[6]) __attribute__((weak));
extern "C" unsigned eden_direct_tracked(std::int64_t* start, std::size_t* size, unsigned char* kind,
                                        unsigned max) __attribute__((weak));
extern "C" unsigned eden_pool_reserve_blocks(std::int64_t* out, unsigned max) __attribute__((weak));
} // namespace Eden::Performance
// (src/memory_pages.cpp: the blocks of direct memory it holds for the app.)
struct EdenDirectPiece {
    std::int64_t physical;
    std::size_t size;
    std::uintptr_t address;
    int kind;
};
extern "C" unsigned eden_direct_pieces(EdenDirectPiece* out, unsigned max) __attribute__((weak));
namespace Eden::Performance {
namespace {
bool SwitchOff(const char* name) {
    const char* const value = std::getenv(name);
    return value != nullptr && value[0] == '0';
}
long SwitchNumber(const char* name, long fallback, long low, long high) {
    const char* const value = std::getenv(name);
    if (value == nullptr || value[0] == '\0') return fallback;
    return std::clamp(std::strtol(value, nullptr, 10), low, high);
}
std::atomic<long long> cleanup_later_ns{0}; // when SessionCleanupTick runs the second pass (0: none)

#ifdef PS5_NATIVE
// The owners of the pool's blocks (PoolBlocks).
enum Owner {
    kHeapFirst, kHeapSpace, kHeapArena, kHeapSlot, kHeapLoose, kHeapLarge, kRange, kTable, kJit, kZero,
    kStack, kDriver, kReserve, kUnknown, kOwners
};
constexpr const char* kOwnerNames[kOwners] = {
    "heap-first-space", "heap-space", "heap-arena", "heap-slot", "heap-loose-piece", "heap-large", "range",
    "table", "jit", "zero-block", "2MiB-anywhere(stack?)", "driver-ring", "pool-reserve", "unknown"};
struct OwnedPiece {
    std::int64_t start, end;
    int owner;
};

// The pool's blocks taken now, each with what of it is whose, in stderr.log: one summary line and the
// blocks (EDEN_POOL_BLOCKS). After a game only: it reads every block the app knows of.
void PoolBlocks(const char* when) {
    if (!Eden::Logs::On()) return;  // (Settings > Diagnostics > Logs off: logs_switch.h)
    const std::int64_t total = sceKernelGetDirectMemorySize();
    if (total <= 0) return;
    std::vector<DirectMemoryRegion> regions;
    regions.reserve(256);
    for (std::int64_t offset = 0; offset < total && regions.size() < 8192;) {
        DirectMemoryRegion region{};
        if (sceKernelDirectMemoryQuery(offset, 1, &region, sizeof(region)) != 0 || region.end <= offset) break;
        regions.push_back(region);
        offset = region.end;
    }
    std::vector<OwnedPiece> pieces;
    if (eden_direct_pieces) {
        std::vector<EdenDirectPiece> known(eden_direct_pieces(nullptr, 0) + 256);
        const unsigned count = std::min<unsigned>(eden_direct_pieces(known.data(), static_cast<unsigned>(known.size())),
                                                  static_cast<unsigned>(known.size()));
        for (unsigned i = 0; i < count; ++i) {
            int owner = kRange;
            switch (known[i].kind) {
            case 1:
                switch (eden_heap_kind_of ? eden_heap_kind_of(known[i].address) : 0) {
                case 1: owner = kHeapFirst; break;
                case 2: owner = kHeapSpace; break;
                case 3: owner = kHeapArena; break;
                case 4: owner = kHeapSlot; break;
                case 5: owner = kHeapLoose; break;
                case 6: owner = kHeapLarge; break;
                default: owner = kRange; break;
                }
                break;
            case 2: owner = kTable; break;
            case 4: owner = kJit; break;
            case 5: owner = kZero; break;
            default: owner = kRange; break;
            }
            pieces.push_back({known[i].physical, known[i].physical + static_cast<std::int64_t>(known[i].size), owner});
        }
    }
    if (eden_direct_tracked) {
        constexpr unsigned kMost = 1024;
        std::vector<std::int64_t> starts(kMost);
        std::vector<std::size_t> sizes(kMost);
        std::vector<unsigned char> kinds(kMost);
        const unsigned count = std::min(eden_direct_tracked(starts.data(), sizes.data(), kinds.data(), kMost), kMost);
        for (unsigned i = 0; i < count; ++i)
            pieces.push_back({starts[i], starts[i] + static_cast<std::int64_t>(sizes[i]), kinds[i] == 2 ? kDriver : kStack});
    }
    if (eden_pool_reserve_blocks) {
        constexpr unsigned kMost = 512;
        std::vector<std::int64_t> blocks(kMost);
        const unsigned count = std::min(eden_pool_reserve_blocks(blocks.data(), kMost), kMost);
        for (unsigned i = 0; i < count; ++i) pieces.push_back({blocks[i], blocks[i] + (std::int64_t{2} << 20), kReserve});
    }
    std::sort(pieces.begin(), pieces.end(), [](const OwnedPiece& a, const OwnedPiece& b) { return a.start < b.start; });
    // The largest free stretch, as src/direct_memory.c eden_direct_rescan finds it.
    std::int64_t best_from = 0, best_to = regions.empty() ? total : regions[0].start;
    for (std::size_t i = 1; i <= regions.size() && !regions.empty(); ++i) {
        const std::int64_t from = regions[i - 1].end, to = i < regions.size() ? regions[i].start : total;
        if (to - from > best_to - best_from) {
            best_from = from;
            best_to = to;
        }
    }
    std::int64_t by_owner[kOwners] = {};
    unsigned blocks_of[kOwners] = {};
    std::int64_t taken = 0, above = 0, free_above = 0;
    unsigned above_blocks = 0;
    std::string list;
    std::size_t next_piece = 0;
    for (std::size_t r = 0; r < regions.size(); ++r) {
        const std::int64_t start = regions[r].start, end = regions[r].end;
        std::int64_t mine[kOwners] = {};
        while (next_piece < pieces.size() && pieces[next_piece].end <= start) ++next_piece;
        std::int64_t known = 0;
        for (std::size_t p = next_piece; p < pieces.size() && pieces[p].start < end; ++p) {
            const std::int64_t overlap = std::min(end, pieces[p].end) - std::max(start, pieces[p].start);
            if (overlap > 0) {
                mine[pieces[p].owner] += overlap;
                known += overlap;
            }
        }
        if (end - start > known) mine[kUnknown] += end - start - known;
        taken += end - start;
        if (start >= best_to) {
            above += end - start;
            ++above_blocks;
            if (r + 1 < regions.size()) free_above += regions[r + 1].start - end;
            else free_above += total - end;
        }
        char text[64];
        std::snprintf(text, sizeof(text), "%s%lld+%lld%s", list.empty() ? "" : "; ", static_cast<long long>(start >> 20),
                      static_cast<long long>((end - start) >= (std::int64_t{1} << 20) ? (end - start) >> 20 : (end - start) >> 10),
                      (end - start) >= (std::int64_t{1} << 20) ? "" : "KiB");
        if (r < 400) list += text;
        for (int owner = 0; owner < kOwners; ++owner) {
            if (mine[owner] == 0) continue;
            by_owner[owner] += mine[owner];
            ++blocks_of[owner];
            if (r < 400) {
                std::snprintf(text, sizeof(text), " %s:%lld%s", kOwnerNames[owner],
                              static_cast<long long>(mine[owner] >= (std::int64_t{1} << 20) ? mine[owner] >> 20 : mine[owner] >> 10),
                              mine[owner] >= (std::int64_t{1} << 20) ? "" : "KiB");
                list += text;
            }
        }
    }
    std::string owners;
    for (int owner = 0; owner < kOwners; ++owner) {
        if (by_owner[owner] == 0) continue;
        char text[96];
        std::snprintf(text, sizeof(text), "%s%s %lld MiB in %u", owners.empty() ? "" : ", ", kOwnerNames[owner],
                      static_cast<long long>(by_owner[owner] >> 20), blocks_of[owner]);
        owners += text;
    }
    std::fprintf(stderr,
                 "[Tengu] pool %s: %zu blocks taken (%u at app start), %lld MiB (%lld at app start); largest free "
                 "stretch %lld MiB at %lld..%lld MiB; above it %lld MiB taken in %u blocks with %lld MiB free between them; "
                 "by owner (MiB, blocks): %s\n",
                 when, regions.size(), start_picture.blocks, static_cast<long long>(taken >> 20), start_picture.taken_mib,
                 static_cast<long long>((best_to - best_from) >> 20), static_cast<long long>(best_from >> 20),
                 static_cast<long long>(best_to >> 20), static_cast<long long>(above >> 20), above_blocks,
                 static_cast<long long>(free_above >> 20), owners.empty() ? "none" : owners.c_str());
    // Each block: its start in MiB + its size, and whose it is (sizes in MiB unless KiB is said).
    std::fprintf(stderr, "EDEN_POOL_BLOCKS %s: %s%s\n", when, list.c_str(), regions.size() > 400 ? "; ..." : "");
}
#endif

// What the heap still holds by kind, against the app's start (eden_heap_census).
void HeapHeldLine(const char* when) {
    if (!eden_heap_census || !eden_heap_usage || !Eden::Logs::On()) return;  // (and logs off: logs_switch.h)
    std::size_t c[18] = {};
    eden_heap_census(c);
    std::size_t held = 0, in_use = 0, returned = 0;
    eden_heap_usage(&held, &in_use, &returned);
    const std::size_t* s = start_picture.census;
    std::fprintf(stderr,
                 "[Tengu] heap %s, still held (at app start in brackets): %zu MiB (%zu), %zu MiB in use (%zu) = "
                 "first space %zu MiB (%zu) + other spaces %zu MiB in %zu (%zu; %zu blocks in them) + arenas' own memory %zu MiB "
                 "(%zu) in %zu arenas (%zu): %zu empty, %zu holding under 64 KiB, %zu scratch, %zu MiB live in all arenas; "
                 "%zu arenas carved from spaces, %zu released ones waiting in their spaces; spaces' free runs given back %zu MiB; "
                 "large blocks %zu MiB in %zu; freed blocks kept in threads' caches %zu KiB in %zu threads\n",
                 when, held >> 20, start_picture.heap_held >> 20, in_use >> 20, start_picture.heap_in_use >> 20, c[0] >> 20,
                 s[0] >> 20, c[1] >> 20, c[2], s[2], c[3], c[4] >> 20, s[4] >> 20, c[5], s[5], c[6], c[7], c[8], c[10] >> 20,
                 c[9], c[11], c[12] >> 20, c[13] >> 20, c[14], c[15] >> 10, c[16]);
}
} // namespace

std::size_t SessionCleanup(const char* when, bool second_pass) {
    if (SwitchOff("EDEN_SESSION_CLEANUP")) return TrimHeap(when);
    const long long start = NowNs();
    std::size_t parts[6] = {};
    std::size_t returned = 0;
    if (eden_heap_session_trim)
        returned = eden_heap_session_trim(parts, SwitchOff("EDEN_HEAP_SESSION_CACHES") ? 0 : 1,
                                          SwitchNumber("EDEN_HEAP_SESSION_ARENA_KEEP", 2, 0, 64));
    else if (eden_heap_trim)
        returned = eden_heap_trim();
    std::int64_t direct[6] = {};
    int rescanned = -2;
    if (!SwitchOff("EDEN_DIRECT_GAPS") && eden_direct_rescan) rescanned = eden_direct_rescan(direct);
    const long long ms = (NowNs() - start) / 1'000'000;
    char pool[256];
    if (rescanned == 0)
        std::snprintf(pool, sizeof(pool),
                      "the floor of the blocks that stay at the pool's top moved from %lld to %lld MiB, %lld MiB of room above "
                      "it in %lld stretches is used first by the next ones (%lld MiB placed so since the app started)",
                      static_cast<long long>(direct[0] >> 20), static_cast<long long>(direct[1] >> 20),
                      static_cast<long long>(direct[3] >> 20), static_cast<long long>(direct[2]),
                      static_cast<long long>(direct[5] >> 20));
    else
        std::snprintf(pool, sizeof(pool), "the floor of the blocks that stay at the pool's top was left as it was (%s)",
                      rescanned == -2 ? "EDEN_DIRECT_GAPS=0" : "the pool could not be read");
    std::fprintf(stderr,
                 "[Tengu] memory %s, given back in the same process in %lld ms: %zu MiB = empty arenas %zu MiB (%zu), "
                 "empty spaces %zu MiB (%zu), free 2 MiB runs of the spaces that stay %zu MiB; this thread's cached freed "
                 "blocks %zu KiB went back to their arenas%s; %s\n",
                 when, ms, returned >> 20, parts[1] >> 20, parts[2], parts[3] >> 20, parts[4], parts[5] >> 20, parts[0] >> 10,
                 SwitchOff("EDEN_HEAP_SESSION_CACHES") ? "" : ", the other threads' go at their next 64 allocations or frees",
                 pool);
    char text[160];
    std::snprintf(text, sizeof(text), "gave back %zu MiB: %s", returned >> 20, when);
    ReportHeap(text);
    HeapHeldLine(when);
#ifdef PS5_NATIVE
    PoolBlocks(when);
#endif
    if (!second_pass) {
        const long later = SwitchNumber("EDEN_SESSION_CLEANUP_LATER_S", 10, 0, 600);
        cleanup_later_ns.store(later > 0 ? NowNs() + later * 1'000'000'000LL : 0, std::memory_order_relaxed);
    }
    return returned;
}

void SessionCleanupTick() {
    const long long due = cleanup_later_ns.load(std::memory_order_relaxed);
    if (due == 0 || NowNs() < due) return;
    long long expected = due;
    if (!cleanup_later_ns.compare_exchange_strong(expected, 0, std::memory_order_relaxed)) return;
    SessionCleanup("after the game, the second pass", true);
    MemorySummary("after the game, the second pass");
}

void CancelSessionCleanupLater() {
    cleanup_later_ns.store(0, std::memory_order_relaxed);
}

extern "C" void eden_vma_probe(unsigned) __attribute__((weak));
void ReportMemoryPressure(unsigned seconds) {
    if (seconds >= 90 && seconds <= 270 && seconds % 60 == 30 && eden_vma_probe)
        eden_vma_probe(seconds);
    std::size_t tables = 0, table_span = 0, guest = 0, guest_span = 0;
    ::Common::SparseUsage(&table_span, &tables);
    ::Common::GuestMemoryUsage(&guest_span, &guest);
    unsigned blocks = 0;
    const auto large = eden_heap_large_held ? eden_heap_large_held(&blocks) : 0;
    std::printf("MKW_MEMORY seconds=%u tables=%zu table_span=%zu guest=%zu guest_span=%zu heap=%zu large=%zu large_blocks=%u",
        seconds, tables, table_span, guest, guest_span,
        eden_heap_committed ? eden_heap_committed() : std::size_t{0}, large, blocks);
#ifdef PS5_NATIVE
    const auto total = sceKernelGetDirectMemorySize();
    std::int64_t start = 0;
    std::size_t largest = 0;
    const auto status = total > 0 ? sceKernelAvailableDirectMemorySize(0, total, 0x4000, &start, &largest) : -1;
    std::printf(" direct_total=%lld largest_free=%zu query_status=%d", static_cast<long long>(total), largest, int(status));
#endif
    std::printf("\n");
    std::fflush(stdout);
}

void ReportGpuThread(unsigned frame) {
    static unsigned heap_reports = 0;
    if (++heap_reports % 6 == 1) ReportHeap("report");
    // Heap growth and arena use over the run (allocation failures abort the title).
    ps5_opengl_heap_snapshot("vulkan_report", frame);
    {
        // What the heap and Eden's large tables hold of the memory the CPU shares with the GPU:
        // the heap's pieces (they only grow), its large blocks alive now, and the tables' own
        // slots out of the address range they span.
        unsigned large_blocks = 0;
        const std::size_t large = eden_heap_large_held ? eden_heap_large_held(&large_blocks) : 0;
        std::size_t table_span = 0, table_held = 0;
        ::Common::SparseUsage(&table_span, &table_held);
        std::printf("EDEN_PERF_HEAP arenas=%u pieces=%zu large=%zu large_blocks=%u tables=%zu table_span=%zu\n",
                    eden_heap_arenas_created ? eden_heap_arenas_created() : 1u,
                    eden_heap_committed ? eden_heap_committed() : std::size_t{0}, large, large_blocks, table_held,
                    table_span);
    }
    {
        // Cumulative HLE handling time of every service command that has cost at least 1 ms.
        std::lock_guard lock(hle_mutex);
        for (const auto& [key, value] : hle_calls)
            if (value.second >= 1'000'000)
                std::printf("EDEN_DEV_HLE service=%s cmd=%u calls=%llu ns=%llu\n", key.first ? key.first : "?",
                            key.second, value.first, value.second);
    }
#ifdef PS5_NATIVE
    // Direct memory headroom (guest RAM, JIT, RADV and the caches share the pool).
    if (const std::int64_t total = sceKernelGetDirectMemorySize(); total > 0) {
        std::int64_t start = 0;
        std::size_t largest = 0;
        if (sceKernelAvailableDirectMemorySize(0, total, 0x4000, &start, &largest) == 0) {
            // All that is free, against the largest block: how far apart they are tells how much
            // of the pool is holes between allocations. -1: the regions could not be read.
            std::int64_t taken = 0, offset = 0;
            unsigned regions = 0;
            DirectMemoryRegion region{};
            while (offset < total && regions < 8192 &&
                   sceKernelDirectMemoryQuery(offset, 1, &region, sizeof(region)) == 0 && region.end > offset) {
                taken += region.end - region.start;
                offset = region.end;
                ++regions;
            }
            std::printf("EDEN_PERF_DIRECT total=%lld largest_free=%zu free=%lld regions=%u short=%d\n",
                        static_cast<long long>(total), largest,
                        regions != 0 ? static_cast<long long>(total - taken) : -1LL, regions,
                        int(graphics_memory_short.load(std::memory_order_relaxed)));
        }
    }
#endif
    const auto load = [](const Totals& totals, bool calls) {
        return (calls ? totals.calls : totals.nanoseconds).load(std::memory_order_relaxed);
    };
    // Cumulative totals; the analyzer takes deltas between consecutive reports.
    std::printf("EDEN_DEV_GPU frame=%u mono_ns=%lld cpu_ns=%lld idle_ns=%llu dispatch_calls=%llu "
                "dispatch_ns=%llu drain_calls=%llu drain_ns=%llu present_calls=%llu present_ns=%llu "
                "full_calls=%llu full_ns=%llu draws=%llu dma_runs=%llu dma_run_words=%llu dma_words=%llu\n",
                frame, ClockNs(CLOCK_MONOTONIC),
                owner_cpu_clock_valid ? ClockNs(CLOCK_THREAD_CPUTIME_ID) : -static_cast<long long>(ENOTSUP),
                load(gpu_queue_wait, false), load(gpu_dispatch, true), load(gpu_dispatch, false),
                load(gpu_fence_drain, true), load(gpu_fence_drain, false),
                load(gpu_present_wait, true), load(gpu_present_wait, false),
                load(gpu_queue_full, true), load(gpu_queue_full, false), load(rasterizer_draw, true),
                dma_batch_runs.load(std::memory_order_relaxed), dma_batch_words.load(std::memory_order_relaxed),
                dma_single_words.load(std::memory_order_relaxed));
    // What the dispatch is made of: the draw path itself (RasterizerVulkan::PrepareDraw - both
    // cache locks, pipeline configure, dynamic state, the record) against the guest method
    // decoding that surrounds it, plus the dispatch's own three phases. A draw whose
    // EDEN_DEV_DRAW ns is close to EDEN_GPU dispatch_ns is being charged to the rasterizer; one
    // far below it is being charged to the dma pusher.
    std::printf("EDEN_DEV_DRAW calls=%llu ns=%llu\n", load(rasterizer_draw, true),
                load(rasterizer_draw, false));
    std::printf("EDEN_DEV_PUSH lock_ns=%llu push_ns=%llu dispatch_ns=%llu\n",
                load(gpu_sched_lock, false), load(gpu_dma_push, false),
                load(gpu_dma_dispatch, false));
    // Where that draw time went, in order. flush is FlushWork plus the memory flush; pipeline is
    // taking the current pipeline; lock_wait is the wait for both cache mutexes (the hold is what
    // the later phases measure); config is SetEngine plus Configure; state is UpdateDynamicStates
    // and the query, transform-feedback and counter calls; record is draw_func. unattributed is
    // the early-return tails the outer Timer charged but no phase marked, so it should be small,
    // and the _calls columns say how often each phase ran - record below flush is draws that bailed.
    std::printf("EDEN_DEV_RAST flush_ns=%llu pipeline_ns=%llu lock_wait_ns=%llu config_ns=%llu "
                "state_ns=%llu record_ns=%llu unattributed_ns=%llu flush_calls=%llu "
                "pipeline_calls=%llu lock_wait_calls=%llu config_calls=%llu state_calls=%llu "
                "record_calls=%llu\n",
                load(draw_flush, false), load(draw_pipeline, false),
                load(draw_lock_wait, false), load(draw_config, false), load(draw_state, false),
                load(draw_record, false),
                load(rasterizer_draw, false) - (load(draw_flush, false) + load(draw_pipeline, false) +
                                                load(draw_lock_wait, false) +
                                                load(draw_config, false) + load(draw_state, false) +
                                                load(draw_record, false)),
                load(draw_flush, true), load(draw_pipeline, true), load(draw_lock_wait, true),
                load(draw_config, true), load(draw_state, true), load(draw_record, true));
    // Where config's time went. sync is the sampler and image table sync plus the uniform-buffer
    // state; read is the guest-memory handle reads and the view fill; bind is the buffer binds;
    // desc is the descriptor queue, the pushes and the upload barrier; rt is render targets and
    // feedback; draw is ConfigureDraw's compare-and-record. These nest inside config, so
    // unattributed (config less their sum) is the entry clock, SetEngine, the configure_func
    // pointer call and any early return that left the tail unmarked - a negative value means the
    // marks themselves cost more than that.
    std::printf("EDEN_DEV_CFG sync_ns=%llu read_ns=%llu bind_ns=%llu desc_ns=%llu rt_ns=%llu "
                "draw_ns=%llu unattributed_ns=%llu sync_calls=%llu read_calls=%llu "
                "bind_calls=%llu desc_calls=%llu rt_calls=%llu draw_calls=%llu\n",
                load(cfg_sync, false), load(cfg_read, false), load(cfg_bind, false),
                load(cfg_desc, false), load(cfg_rt, false), load(cfg_draw, false),
                load(draw_config, false) - (load(cfg_sync, false) + load(cfg_read, false) +
                                            load(cfg_bind, false) + load(cfg_desc, false) +
                                            load(cfg_rt, false) + load(cfg_draw, false)),
                load(cfg_sync, true), load(cfg_read, true), load(cfg_bind, true),
                load(cfg_desc, true), load(cfg_rt, true), load(cfg_draw, true));
    // Where cfg_bind's time went: tbo is the texture-buffer loop over the enabled stages, update
    // is the index, vertex, transform-feedback and per-stage buffer updates, geometry is the host
    // binds after them. They nest inside cfg_bind, so unattributed (cfg_bind less their sum) is
    // the transform-feedback check, the two pointer-store statements and the clock itself.
    std::printf("EDEN_DEV_BIND tbo_ns=%llu update_ns=%llu geometry_ns=%llu "
                "unattributed_ns=%llu tbo_calls=%llu update_calls=%llu geometry_calls=%llu\n",
                load(bind_tbo, false), load(bind_update, false), load(bind_geometry, false),
                load(cfg_bind, false) - (load(bind_tbo, false) + load(bind_update, false) +
                                         load(bind_geometry, false)),
                load(bind_tbo, true), load(bind_update, true), load(bind_geometry, true));
    // The four calls inside cfg_bind's geometry phase: the index buffer (or the quad substitute),
    // the vertex buffers, transform feedback, and the indirect draw buffers when there is one.
    // They nest inside cfg_bind's geometry, so unattributed is the clock and the two pointer
    // stores around it - not the SynchronizeBuffer calls, which are inside the phases themselves.
    std::printf("EDEN_DEV_GEO index_ns=%llu vertex_ns=%llu xf_ns=%llu indirect_ns=%llu "
                "unattributed_ns=%llu index_calls=%llu vertex_calls=%llu xf_calls=%llu "
                "indirect_calls=%llu\n",
                load(geo_index, false), load(geo_vertex, false), load(geo_xf, false),
                load(geo_indirect, false),
                load(bind_geometry, false) - (load(geo_index, false) + load(geo_vertex, false) +
                                              load(geo_xf, false) + load(geo_indirect, false)),
                load(geo_index, true), load(geo_vertex, true), load(geo_xf, true),
                load(geo_indirect, true));
    // The three inside cfg_bind's update phase: index, vertex and transform-feedback updates; the
    // six-stage uniform, storage and texture loop; and the indirect update when there is one.
    std::printf("EDEN_DEV_UPD state_ns=%llu stage_ns=%llu indirect_ns=%llu unattributed_ns=%llu "
                "state_calls=%llu stage_calls=%llu indirect_calls=%llu\n",
                load(upd_state, false), load(upd_stage, false), load(upd_indirect, false),
                load(bind_update, false) - (load(upd_state, false) + load(upd_stage, false) +
                                            load(upd_indirect, false)),
                load(upd_state, true), load(upd_stage, true), load(upd_indirect, true));
    // Texture-cache GC GPU drains since the last report. The fix these counters watch is the
    // prefetch lookahead (vulkan_gc_downloads.inc): batched drains should cover many images and
    // unbatched ones should be rare, as each unbatched drain is a full pipeline wait on the GPU
    // thread for one eviction.
    std::printf("EDEN_DEV_GC_DRAIN batched_calls=%llu batched_ns=%llu batched_images=%llu "
                "unbatched_calls=%llu unbatched_ns=%llu\n",
                load(gc_batched_drain, true), load(gc_batched_drain, false),
                gc_batched_drain.requested_bytes.load(std::memory_order_relaxed),
                load(gc_unbatched_drain, true), load(gc_unbatched_drain, false));
    std::printf("EDEN_DEV_GUEST cpu_write_calls=%llu cpu_write_ns=%llu cpu_read_calls=%llu cpu_read_ns=%llu "
                "sync_calls=%llu sync_ns=%llu dequeue_calls=%llu dequeue_ns=%llu",
                load(guest_cpu_write, true), load(guest_cpu_write, false),
                load(guest_cpu_read, true), load(guest_cpu_read, false),
                load(guest_sync_wait, true), load(guest_sync_wait, false),
                load(guest_dequeue_wait, true), load(guest_dequeue_wait, false));
    std::printf(" ipc_calls=%llu ipc_ns=%llu", load(guest_ipc_wait, true), load(guest_ipc_wait, false));
    std::printf(" tex_partial=%llu tex_partial_bytes=%llu tex_partial_checks=%llu tex_partial_mismatches=%llu",
                tex_partial_uploads.load(std::memory_order_relaxed), tex_partial_bytes.load(std::memory_order_relaxed),
                tex_partial_checks.load(std::memory_order_relaxed),
                tex_partial_mismatches.load(std::memory_order_relaxed));
    std::printf(" cache_lock_contended=%llu cache_lock_blocked=%llu",
                cache_lock_contended.load(std::memory_order_relaxed), cache_lock_blocked.load(std::memory_order_relaxed));
    std::printf(" write_deferred=%llu dirty_replays=%llu read_skipped=%llu",
                cpu_write_deferred.load(std::memory_order_relaxed), gpu_dirty_replays.load(std::memory_order_relaxed),
                cpu_read_skipped.load(std::memory_order_relaxed));
    std::printf(" fs_file_calls=%llu fs_file_ns=%llu fs_file_bytes=%llu fs_storage_calls=%llu fs_storage_ns=%llu "
                "fs_storage_bytes=%llu",
                load(guest_fs_file, true), load(guest_fs_file, false),
                guest_fs_file_bytes.load(std::memory_order_relaxed),
                load(guest_fs_storage, true), load(guest_fs_storage, false),
                guest_fs_storage_bytes.load(std::memory_order_relaxed));
    for (unsigned core = 0; core < jit_callbacks.size(); ++core)
        std::printf(" r%u=%llu w%u=%llu x%u=%llu", core, jit_callbacks[core].reads.load(std::memory_order_relaxed),
                    core, jit_callbacks[core].writes.load(std::memory_order_relaxed),
                    core, jit_callbacks[core].exclusive_writes.load(std::memory_order_relaxed));
    for (unsigned core = 0; core < 3; ++core)
        std::printf(" idle%u=%llu/%llu/%llu", core, guest_idle[core].calls.load(std::memory_order_relaxed),
                    guest_idle[core].nanoseconds.load(std::memory_order_relaxed) / 1000000,
                    guest_idle[core].sleeps.load(std::memory_order_relaxed));
    std::printf(" cond=");
    for (unsigned slot = 0; slot < render_conditions.size(); ++slot)
        std::printf("%s%llu", slot ? "," : "", render_conditions[slot].load(std::memory_order_relaxed));
    std::printf("\n");
    for (unsigned slot = 0; slot < ipc_threads.size(); ++slot) {
        const auto calls = ipc_threads[slot].calls.load(std::memory_order_relaxed);
        if (calls == 0) continue;
        std::printf("EDEN_DEV_IPC_THREAD slot=%u tid=%llu name=%.23s calls=%llu ns=%llu\n", slot,
                    ipc_threads[slot].tid.load(std::memory_order_relaxed), ipc_threads[slot].name, calls,
                    ipc_threads[slot].ns.load(std::memory_order_relaxed));
    }
    for (unsigned slot = 0; slot < wait_threads.size(); ++slot) {
        const auto calls = wait_threads[slot].calls.load(std::memory_order_relaxed);
        if (calls == 0) continue;
        const auto tid = wait_threads[slot].tid.load(std::memory_order_relaxed);
        const char* name = "";
        for (unsigned islot = 0; islot < ipc_thread_slots; ++islot)
            if (ipc_threads[islot].tid.load(std::memory_order_relaxed) == tid) {
                name = ipc_threads[islot].name;
                break;
            }
        // rsn= is this slot's own wait_ns per ThreadWaitReasonForDebugging, same index order as
        // the histogram line, so a thread's split reads without joining anything by hand.
        std::printf("EDEN_DEV_WAIT_THREAD tid=%llu name=%.23s calls=%llu ns=%llu waker=%llu rsn=", tid,
                    name, calls, wait_threads[slot].ns.load(std::memory_order_relaxed),
                    wait_threads[slot].waker.load(std::memory_order_relaxed));
        for (unsigned reason = 0; reason < wait_reason_slots; ++reason)
            std::printf("%s%llu", reason ? "," : "",
                        wait_threads[slot].reason_ns[reason].load(std::memory_order_relaxed));
        std::printf("\n");
    }
    // tid is the slot index here (performance.h indexes the dispatch table directly by tid).
    for (unsigned tid = 0; tid < dispatch_slots; ++tid) {
        const auto dcalls = dispatch_calls[tid].load(std::memory_order_relaxed);
        if (dcalls == 0) continue;
        std::printf("EDEN_DEV_DISPATCH tid=%u calls=%llu ns=%llu\n", tid, dcalls,
                    dispatch_ns[tid].load(std::memory_order_relaxed));
    }
    std::printf("EDEN_DEV_DISPATCH overflow_calls=%llu\n",
                dispatch_overflow_calls.load(std::memory_order_relaxed));
    // Reason indices are ThreadWaitReasonForDebugging (k_thread.h); named here so a log reads
    // without the source.
    std::printf("EDEN_DEV_WAIT reasons=none,sleep,ipc,sync,condvar,arbitration,suspended,other "
                "overflow_calls=%llu calls=",
                wait_overflow_calls.load(std::memory_order_relaxed));
    for (unsigned reason = 0; reason < wait_reason_slots; ++reason)
        std::printf("%s%llu", reason ? "," : "", wait_reason_calls[reason].load(std::memory_order_relaxed));
    std::printf(" ns=");
    for (unsigned reason = 0; reason < wait_reason_slots; ++reason)
        std::printf("%s%llu", reason ? "," : "", wait_reason_ns[reason].load(std::memory_order_relaxed));
    std::printf("\n");
    std::printf("EDEN_DEV_IPCHIST lt50us=%llu lt500us=%llu lt5ms=%llu ge5ms=%llu overflow_calls=%llu "
                "overflow_ns=%llu\n",
                ipc_hist[0].load(std::memory_order_relaxed), ipc_hist[1].load(std::memory_order_relaxed),
                ipc_hist[2].load(std::memory_order_relaxed), ipc_hist[3].load(std::memory_order_relaxed),
                load(ipc_thread_overflow, true), load(ipc_thread_overflow, false));
    const auto window = Eden::Fastmem::WindowStats();
    std::printf("EDEN_FASTMEM window=%llx pages=%llu chunks=%llu direct_reads=%llu direct_writes=%llu "
                "faults=%llu maps=%llu unmaps=%llu protects=%llu kernel_calls=%llu kernel_ns=%llu failures=%llu\n",
                static_cast<unsigned long long>(window.window), static_cast<unsigned long long>(window.mapped_pages),
                static_cast<unsigned long long>(window.aliased_chunks),
                static_cast<unsigned long long>(window.direct_reads),
                static_cast<unsigned long long>(window.direct_writes),
                static_cast<unsigned long long>(Eden::Fastmem::Faults()),
                static_cast<unsigned long long>(window.map_calls), static_cast<unsigned long long>(window.unmap_calls),
                static_cast<unsigned long long>(window.protect_calls),
                static_cast<unsigned long long>(window.kernel_calls), static_cast<unsigned long long>(window.kernel_ns),
                static_cast<unsigned long long>(window.failures));
    // Guest cores record their owner CPU clocks at their next JIT exit.
    Snapshot();
}

void RegisterWorker(const char* name) {
    // (EglantinePS5) The window's mapping calls on guest cores are counted apart (fastmem.h, WindowCall).
    if (std::strncmp(name, "CPUCore_", 8) == 0) Eden::Fastmem::guest_core_thread = true;
#if defined(PS5_NATIVE) || defined(__linux__)
    Eden::HangStacks::Note(name);  // EDEN_HANG_STACKS=1 (hang_stacks.h)
#endif
#ifdef PS5_NATIVE
    MkwNativeSample::Register(name);
    CpuSecondsNote(name);  // (EglantinePS5: cpu_seconds.cpp)
#endif
    Eden::Crash::NameThread(name);  // a crash report names the thread
    // (EglantinePS5) A guest core's thread runs on the guest threads' fiber stacks: a fault that
    // leaves such a stack unusable (run out, or given back under it) still reaches the crash
    // handler on a stack of the thread's own, and the game's start ends with a report and the
    // launcher's "couldn't start" instead of the system's crash screen (crash_report.h).
    if (std::strncmp(name, "CPUCore_", 8) == 0 || std::strcmp(name, "CPUThread") == 0) Eden::Crash::UseSignalStack();
    for (unsigned i = 0; i < names.size(); ++i) {
        if (std::strcmp(name, names[i])) continue;
        Worker worker;
        worker.thread = pthread_self();
#ifdef EDEN_DEV_PROFILE
        if (pc_sampling && (i == 4 || i == pc_sample_core.load())) {
            sigset_t mask;
            sigemptyset(&mask);
            sigaddset(&mask, SIGUSR2);
            if (pthread_sigmask(SIG_UNBLOCK, &mask, nullptr))
                throw std::runtime_error("Cannot enable development PC sampler");
            if (i == pc_sample_core.load()) {
                core_sample_thread = pthread_self();
                core_sample_ready.store(true, std::memory_order_release);
                // dev-settings pc_fast=on: ~500 Hz from 45 s after registration instead of the
                // frontend's 20 Hz polls (from 90 s), for compilation bursts at load. Signals during
                // the boot's first seconds hung it (run radv-zb5-20260930-015220).
                if (pc_fast.load()) {
                    std::thread([] {
                        std::this_thread::sleep_for(std::chrono::seconds(45));
                        while (core_pc_count.load() < sampled_core_pcs.size() &&
                               pthread_kill(core_sample_thread, SIGUSR2) == 0)
                            std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }).detach();
                }
            }
        }
#endif
        worker.clock_error = CurrentCpuClock(&worker.clock);
        worker.wall_ns = Common::g_wall_clock.GetTimeNS().count();
        worker.mono_ns = ClockNs(CLOCK_MONOTONIC);
#ifdef PS5_NATIVE
        cpuset_t affinity{};
        const int result = cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1,
                                             sizeof(unsigned long long), &affinity);
#else
        cpu_set_t affinity{};
        const int result = sched_getaffinity(0, sizeof(affinity), &affinity);
#endif
#ifdef PS5_NATIVE
        if (result == 0) PinWorker(i, affinity);
#endif
        worker.affinity_error = result == 0 ? 0 : errno;
        if (!worker.affinity_error) {
            for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
                if (!CPU_ISSET(cpu, &affinity)) continue;
                ++worker.allowed;
                if (cpu < 64) worker.mask |= 1ULL << cpu;
            }
        }
        worker.registered = true;
        std::lock_guard lock(workers_mutex);
        workers[i] = worker;
        return;
    }
#ifdef PS5_NATIVE
    PlaceSecondary(name);
#endif
}

void SampleCpu(unsigned core, unsigned long long thread, unsigned long long pc, unsigned svc, unsigned fpcr) {
    const auto epoch = sample_epoch.load(std::memory_order_relaxed);
    if (sampled_epoch.at(core) == epoch) return;
    sampled_epoch[core] = epoch;
    const CpuSample sample{epoch, ClockNs(CLOCK_MONOTONIC),
        owner_cpu_clock_valid ? ClockNs(CLOCK_THREAD_CPUTIME_ID) : -ENOTSUP, thread, pc, svc, fpcr,
        compilation[core].calls.load(std::memory_order_relaxed),
        compilation[core].nanoseconds.load(std::memory_order_relaxed)};
    std::lock_guard lock(workers_mutex);
    cpu_samples[core] = sample;
}

unsigned BusiestGuestCore() {
    // A core's CPU time can only be read by its own thread on the console, so each call asks the
    // cores for a fresh reading (SampleCpu writes one when a core next leaves the guest's code) and
    // sets each core's newest reading against the one the previous call saw. A core that wrote
    // nothing since then is left out rather than counted as idle, as Snapshot leaves it.
    struct Reading { long long mono = 0, cpu = 0; };
    static std::array<Reading, kGuestCores> seen{};
    std::array<CpuSample, kGuestCores> samples;
    {
        std::lock_guard lock(workers_mutex);
        std::copy_n(cpu_samples.begin(), kGuestCores, samples.begin());
    }
    sample_epoch.fetch_add(1, std::memory_order_relaxed);  // the next readings, please
    unsigned busiest = ~0u;
    for (unsigned i = 0; i < kGuestCores; ++i) {
        const CpuSample& sample = samples[i];
        Reading& reading = seen[i];
        if (sample.epoch == ~0u || sample.cpu_ns < 0) {
            reading = {};
            continue;
        }
        if (reading.mono != 0 && sample.mono_ns > reading.mono) {
            const unsigned load = HudPercent(sample.cpu_ns - reading.cpu, sample.mono_ns - reading.mono);
            busiest = busiest == ~0u ? load : std::max(busiest, load);
        }
        reading = {sample.mono_ns, sample.cpu_ns};
    }
    return busiest;
}

void Snapshot() {
    // Request a fresh owner-written sample; report the last completed sample with
    // its own timestamp. An idle core may remain stale; never infer zero CPU use.
    sample_epoch.fetch_add(1, std::memory_order_relaxed);
    const auto mono = ClockNs(CLOCK_MONOTONIC);
    std::printf("EDEN_PERF_SAMPLE mono_ns=%lld process_cpu_ns=%lld wall_ns=%lld\n",
                mono, cpu_clocks_valid ? ClockNs(process_clock) : -static_cast<long long>(ENOTSUP),
                static_cast<long long>(Common::g_wall_clock.GetTimeNS().count()));
    std::lock_guard lock(workers_mutex);
#ifdef EDEN_DEV_PROFILE
    std::map<uintptr_t, unsigned> counts;
    const unsigned end = pc_count.load(std::memory_order_acquire);
#if defined(EDEN_DEV_WAIT_CALLERS) && defined(PS5_NATIVE)
    std::map<std::array<uintptr_t, 9>, unsigned> caller_counts;
#endif
    while (pc_reported < end) {
        const unsigned index = pc_reported++;
        ++counts[sampled_pcs[index]];
#if defined(EDEN_DEV_WAIT_CALLERS) && defined(PS5_NATIVE)
        std::array<uintptr_t, 9> key{sampled_pcs[index]};
        std::copy(sampled_callers[index].begin(), sampled_callers[index].end(), key.begin() + 1);
        ++caller_counts[key];
#endif
    }
#if defined(EDEN_DEV_WAIT_CALLERS) && defined(PS5_NATIVE)
    for (const auto& [chain, count] : caller_counts) {
        std::printf("EDEN_PERF_NATIVE_CALLERS mono_ns=%lld pc=%llx count=%u callers=", mono,
                    static_cast<unsigned long long>(chain[0]), count);
        for (unsigned i = 1; i < chain.size(); ++i)
            std::printf("%s%llx", i == 1 ? "" : ",", static_cast<unsigned long long>(chain[i]));
        std::printf("\n");
    }
#endif
    for (const auto& [pc, count] : counts)
        std::printf("EDEN_PERF_NATIVE_PC mono_ns=%lld pc=%llx count=%u\n", mono,
                    static_cast<unsigned long long>(pc), count);
    std::map<uintptr_t, unsigned> core_counts;
    const unsigned core_end = core_pc_count.load(std::memory_order_acquire);
    while (core_pc_reported < core_end) ++core_counts[sampled_core_pcs[core_pc_reported++]];
    for (const auto& [pc, count] : core_counts)
        std::printf("EDEN_PERF_CORE_PC mono_ns=%lld pc=%llx count=%u\n", mono,
                    static_cast<unsigned long long>(pc), count);
#if defined(EDEN_DEV_WAIT_CALLERS) && defined(PS5_NATIVE)
    std::map<std::array<unsigned long long, 9>, unsigned> core_caller_counts;
    const unsigned core_caller_end = core_caller_count.load(std::memory_order_acquire);
    while (core_caller_reported < core_caller_end) {
        const unsigned index = core_caller_reported++;
        std::array<unsigned long long, 9> key{static_cast<unsigned long long>(core_caller_pcs[index])};
        for (unsigned i = 0; i < 8; ++i)
            key[i + 1] = static_cast<unsigned long long>(sampled_core_callers[index][i]);
        ++core_caller_counts[key];
    }
    for (const auto& [chain, count] : core_caller_counts) {
        std::printf("EDEN_PERF_CORE_CALLERS mono_ns=%lld pc=%llx count=%u callers=", mono,
                    chain[0], count);
        for (unsigned i = 1; i < chain.size(); ++i)
            std::printf("%s%llx", i == 1 ? "" : ",", chain[i]);
        std::printf("\n");
    }
#endif
    // The same samples by guest block: location (A32 PC in the low word), block offset, count.
    if (const std::size_t blocks = core0_blocks ? core0_block_count.load(std::memory_order_acquire) : 0) {
        std::map<std::pair<unsigned long long, unsigned long long>, unsigned> guest_counts;
        for (const auto& [pc, count] : core_counts) {
            const JitBlock* begin = core0_blocks;
            const JitBlock* it = std::upper_bound(begin, begin + blocks, pc,
                                                  [](uintptr_t value, const JitBlock& block) { return value < block.entry; });
            if (it == begin) continue;
            --it;
            if (pc - it->entry < it->size) guest_counts[{it->location, pc - it->entry}] += count;
        }
        for (const auto& [key, count] : guest_counts)
            std::printf("EDEN_PERF_GUEST_PC mono_ns=%lld location=%llx host_offset=%llx count=%u\n", mono,
                        key.first, key.second, count);
        // P1: guest and host code of this window's six hottest blocks not dumped before.
        std::map<unsigned long long, unsigned> block_counts;
        for (const auto& [key, count] : guest_counts) block_counts[key.first] += count;
        std::vector<std::pair<unsigned, unsigned long long>> ranked;
        for (const auto& [location, count] : block_counts) ranked.emplace_back(count, location);
        std::sort(ranked.rbegin(), ranked.rend());
        static std::set<unsigned long long> dumped;
        unsigned printed = 0;
        for (const auto& [count, location] : ranked) {
            if (printed == 6) break;
            if (!dumped.insert(location).second) continue;
            ++printed;
            const JitBlock* block = nullptr;
            for (std::size_t i = blocks; i-- > 0;)
                if (core0_blocks[i].location == location) { block = &core0_blocks[i]; break; }
            std::string guest;
            const unsigned long long pc = location & 0xffffffffull;
            for (unsigned long long at = pc; at < pc + 256 && guest_read32; at += 4) {
                unsigned word = 0;
                if (!guest_read32(at, word)) break;
                char text[12];
                std::snprintf(text, sizeof(text), "%08x", word);
                guest += text;
            }
            std::printf("EDEN_PERF_BLOCK_GUEST location=%llx count=%u words=%s\n", location, count, guest.c_str());
            if (block) {
                std::string host;
                const auto* bytes = reinterpret_cast<const unsigned char*>(block->entry);
                for (unsigned long long i = 0; i < block->size && i < 4096; ++i) {
                    char text[4];
                    std::snprintf(text, sizeof(text), "%02x", bytes[i]);
                    host += text;
                }
                std::printf("EDEN_PERF_BLOCK_HOST location=%llx entry=%llx size=%llu bytes=%s\n", location,
                            static_cast<unsigned long long>(block->entry), block->size, host.c_str());
            }
        }
    }
#endif
    for (unsigned i = 0; i < workers.size(); ++i) {
        const auto& worker = workers[i];
        sched_param priority{};
        int policy = -1;
        const int priority_error = worker.registered ?
            pthread_getschedparam(worker.thread, &policy, &priority) : ENOENT;
        const auto cpu = !cpu_clocks_valid ? -static_cast<long long>(ENOTSUP) :
                        worker.clock_error ? -static_cast<long long>(worker.clock_error) :
                                             ClockNs(worker.clock);
        std::printf("EDEN_PERF_WORKER mono_ns=%lld name=%s cpu_ns=%lld clock_id=%d affinity_error=%d "
                    "allowed=%d mask_low64=%llx priority_error=%d policy=%d priority=%d "
                    "registered_wall_ns=%lld registered_mono_ns=%lld\n",
                    mono, names[i], cpu, int(worker.clock), worker.affinity_error, worker.allowed, worker.mask,
                    priority_error, policy, priority.sched_priority, worker.wall_ns, worker.mono_ns);
        if (i < compilation.size()) {
            const auto& sample = cpu_samples[i];
            std::printf("EDEN_PERF_CPU_POINT core=%u phase=%u epoch=%u mono_ns=%lld cpu_ns=%lld thread=%llu pc=%llx svc=%x fpcr=%u compilations=%llu compile_ns=%llu\n",
                        i, unsigned(cpu_state[i].phase.load(std::memory_order_relaxed)), sample.epoch,
                        sample.mono_ns, sample.cpu_ns, sample.thread, sample.pc, sample.svc, sample.fpcr,
                        sample.compilations, sample.compile_ns);
#ifdef EDEN_DEV_PROFILE
            const auto& dups = jit_duplicates[i];
            std::printf("EDEN_PERF_DUPLICATES mono_ns=%lld core=%u first=%llu again=%llu lead_1ms=%llu lead_10ms=%llu "
                        "lead_100ms=%llu lead_1s=%llu lead_10s=%llu lead_more=%llu\n", mono, i,
                        dups[0].load(std::memory_order_relaxed), dups[1].load(std::memory_order_relaxed),
                        dups[2].load(std::memory_order_relaxed), dups[3].load(std::memory_order_relaxed),
                        dups[4].load(std::memory_order_relaxed), dups[5].load(std::memory_order_relaxed),
                        dups[6].load(std::memory_order_relaxed), dups[7].load(std::memory_order_relaxed));
            if (eden_jit_path_counters) {
                unsigned long long path[8]{};
                eden_jit_path_counters(i, path);
                std::printf("EDEN_PERF_JITPATH mono_ns=%lld core=%u runs=%llu thunks=%llu lookups=%llu hits=%llu "
                            "contended=%llu flush_all=%llu flush_locations=%llu far_links=%llu\n", mono, i,
                            path[0], path[1], path[2], path[3], path[4], path[5], path[6], path[7]);
            }
            std::printf("EDEN_PERF_PROGRESS mono_ns=%lld core=%u compilations=%llu compile_ns=%llu evacuations=%llu "
                        "translate_ns=%llu optimize_ns=%llu emit_ns=%llu ranges_ns=%llu\n",
                        mono, i, compilation[i].calls.load(std::memory_order_relaxed),
                        compilation[i].nanoseconds.load(std::memory_order_relaxed),
                        evacuations[i].load(std::memory_order_relaxed),
                        jit_phase_ns[i][0].load(std::memory_order_relaxed), jit_phase_ns[i][1].load(std::memory_order_relaxed),
                        jit_phase_ns[i][2].load(std::memory_order_relaxed), jit_phase_ns[i][3].load(std::memory_order_relaxed));
#else
            std::printf("EDEN_PERF_PROGRESS mono_ns=%lld core=%u compilations=%llu compile_ns=%llu evacuations=%llu\n",
                        mono, i, compilation[i].calls.load(std::memory_order_relaxed),
                        compilation[i].nanoseconds.load(std::memory_order_relaxed),
                        evacuations[i].load(std::memory_order_relaxed));
#endif
        }
    }
    std::fflush(stdout);
}

#ifndef EDEN_DEV_PROFILE
// Release builds: the JIT's block hook (derived a32_interface.cpp) resolves here and does nothing,
// as does the shared JIT's compile-phase hook (headless/dynarmic/jit_impl.inc). Native packages
// cannot import an undefined weak symbol.
extern "C" void eden_jit_block(unsigned, unsigned long long, const void*, unsigned long long) {}
extern "C" void eden_jit_phases(unsigned, unsigned long long, unsigned long long, unsigned long long,
                                unsigned long long) {}
#endif

#ifdef EDEN_DEV_PROFILE
extern "C" void eden_jit_block(unsigned core, unsigned long long location, const void* entry,
                               unsigned long long size) {
    if (core != 0) return;
    if (!core0_blocks) core0_blocks = new JitBlock[jit_block_capacity];
    std::size_t count = core0_block_count.load(std::memory_order_relaxed);
    const auto address = reinterpret_cast<uintptr_t>(entry);
    if (count && address < core0_blocks[count - 1].entry) count = 0; // the cache was cleared
    if (count >= jit_block_capacity) return;
    core0_blocks[count] = JitBlock{address, size, location};
    core0_block_count.store(count + 1, std::memory_order_release);
}

void BeginPcSampling() {
    struct sigaction previous{}, action{};
    if (sigaction(SIGUSR2, nullptr, &previous) || previous.sa_handler != SIG_DFL)
        throw std::runtime_error("Development sampler signal already in use");
    action.sa_sigaction = PcSignal;
    action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR2, &action, nullptr))
        throw std::runtime_error("Cannot install development PC sampler");
    // Development process lifetime; polling stops before guest-worker shutdown.
    pc_sampling = true;
#if defined(EDEN_DEV_WAIT_CALLERS) && defined(PS5_NATIVE)
    std::printf("EDEN_PERF_CALLER_MODE enabled=1 firmware=6.02 depth=8 page=4096\n");
#endif
    std::printf("EDEN_PERF_PC_ANCHOR address=%llx capacity=%zu\n",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&PcSignal)), sampled_pcs.size());
    std::printf("EDEN_PERF_LIBC memcpy=%p memset=%p memmove=%p memcmp=%p\n",
                reinterpret_cast<void*>(&std::memcpy), reinterpret_cast<void*>(&std::memset),
                reinterpret_cast<void*>(&std::memmove), reinterpret_cast<void*>(&std::memcmp));
    // Anchors for a sampled PC that falls in a library we hold no symbols for: these bracket
    // the wait primitives the guest cores and the render thread block in.
    std::printf("EDEN_PERF_LIBC2 mutex_lock=%p mutex_unlock=%p cond_wait=%p cond_timedwait=%p "
                "cond_signal=%p cond_broadcast=%p nanosleep=%p clock_gettime=%p sched_yield=%p\n",
                reinterpret_cast<void*>(&pthread_mutex_lock), reinterpret_cast<void*>(&pthread_mutex_unlock),
                reinterpret_cast<void*>(&pthread_cond_wait), reinterpret_cast<void*>(&pthread_cond_timedwait),
                reinterpret_cast<void*>(&pthread_cond_signal), reinterpret_cast<void*>(&pthread_cond_broadcast),
                reinterpret_cast<void*>(&nanosleep), reinterpret_cast<void*>(&clock_gettime),
                reinterpret_cast<void*>(&sched_yield));
}

void PollGpuPc() {
    std::lock_guard lock(workers_mutex);
    if (pc_sampling && workers[4].registered && pc_count.load() < sampled_pcs.size()) {
        const int error = pthread_kill(workers[4].thread, SIGUSR2);
        if (error) throw std::runtime_error("Cannot sample development render thread");
    }
    if (pc_sampling && core_sample_ready.load(std::memory_order_acquire) &&
        core_pc_count.load() < sampled_core_pcs.size())
        pthread_kill(core_sample_thread, SIGUSR2);
}
#endif

extern "C" unsigned eden_heap_arenas_created(void) __attribute__((weak));

void AllocatorCheck() {
    std::printf("EDEN_PERF_HEAP arenas=%u\n", eden_heap_arenas_created ? eden_heap_arenas_created() : 1u);
    constexpr unsigned ops = 50000, live_slots = 1024;
    const auto run = [](unsigned seed) {
        std::vector<void*> live(live_slots, nullptr);
        unsigned x = seed;
        const auto begin = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < ops; ++i) {
            x = x * 1664525u + 1013904223u;
            void*& slot = live[x % live_slots];
            std::free(slot);
            slot = std::malloc(16 + ((x >> 16) & 511));
        }
        const auto end = std::chrono::steady_clock::now();
        for (void* pointer : live) std::free(pointer);
        return std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count();
    };
    std::printf("EDEN_PERF_ALLOC threads=1 pairs=%u ns_per_pair=%.1f\n", ops, run(1) / double(ops));
    for (unsigned threads : {2u, 4u, 8u}) {
        std::vector<long long> elapsed(threads);
        std::latch start{static_cast<std::ptrdiff_t>(threads)};
        std::vector<std::thread> pool;
        for (unsigned index = 0; index < threads; ++index)
            pool.emplace_back([&, index] { start.arrive_and_wait(); elapsed[index] = run(index + 7); });
        for (auto& thread : pool) thread.join();
        long long worst = 0, sum = 0;
        for (auto value : elapsed) { worst = std::max(worst, value); sum += value; }
        std::printf("EDEN_PERF_ALLOC threads=%u pairs=%u ns_per_pair_mean=%.1f ns_per_pair_worst=%.1f\n",
                    threads, ops, sum / double(threads) / ops, worst / double(ops));
    }
}

void PlatformChecks() {
#ifdef PS5_NATIVE
    CheckWorkerTopology();
#endif
    CheckCpuClocks();
#ifdef EDEN_DEV_PROFILE
    AllocatorCheck();
#endif
    using clock = std::chrono::steady_clock;
    const auto ns = [](auto start) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - start).count();
    };
    std::printf("EDEN_PERF_CLOCK leaf_max=%x invariant=%d tsc_hz=%llu native=%d\n",
                __get_cpuid_max(0, nullptr), Common::g_cpu_caps.invariant_tsc,
                static_cast<unsigned long long>(Common::g_cpu_caps.tsc_frequency),
                Common::g_wall_clock.IsNative());
    unsigned long long sum = 0;
    auto start = clock::now();
    for (unsigned i = 0; i < 100'000; ++i) sum += Common::g_wall_clock.GetCNTPCT();
    std::printf("EDEN_PERF_CLOCK_READ calls=100000 elapsed_ns=%lld checksum=%llu\n",
                static_cast<long long>(ns(start)), sum);
    // Bound the diagnostic overhead comparison; per-block timers use the
    // already-qualified fenced counter, with the upstream steady-clock fallback.
    start = clock::now();
    for (unsigned i = 0; i < 1000; ++i) sum += clock::now().time_since_epoch().count();
    const auto system_clock_ns = ns(start);
    start = clock::now();
    for (unsigned i = 0; i < 1000; ++i) sum += Common::g_wall_clock.GetTimeNS().count();
    std::printf("EDEN_PERF_DIAGNOSTIC_CLOCK calls=1000 system_ns=%lld counter_ns=%lld checksum=%llu\n",
                static_cast<long long>(system_clock_ns), static_cast<long long>(ns(start)), sum);
    for (const unsigned requested_us : {1000u, 16667u, 50000u}) {
        const auto wall = Common::g_wall_clock.GetTimeNS();
        start = clock::now();
        std::this_thread::sleep_for(std::chrono::microseconds(requested_us));
        const auto mono_delta = ns(start);
        const auto wall_delta = (Common::g_wall_clock.GetTimeNS() - wall).count();
        if (mono_delta <= 0 || wall_delta <= 0) throw std::runtime_error("Nonmonotonic clock");
        if (std::abs(wall_delta - mono_delta) > std::max<decltype(mono_delta)>(2'000'000, mono_delta / 20))
            throw std::runtime_error("Guest clock disagrees with monotonic time");
        std::printf("EDEN_PERF_SLEEP requested_us=%u mono_ns=%lld wall_ns=%lld\n",
                    requested_us, static_cast<long long>(mono_delta), static_cast<long long>(wall_delta));
    }
    constexpr std::size_t bytes = 16 * 1024 * 1024;
    auto* memory = static_cast<unsigned long long*>(Common::AllocateMemoryPages(bytes));
    if (!memory) throw std::bad_alloc{};
    struct Release {
        void* memory;
        ~Release() { Common::FreeMemoryPages(memory, bytes); }
    } release{memory};
    constexpr std::size_t words = bytes / sizeof(*memory);
    for (std::size_t i = 0; i < words; ++i) memory[i] = i;
    const volatile auto* reads = memory;
    sum = 0;
    start = clock::now();
    for (unsigned repeat = 0; repeat < 4; ++repeat)
        for (std::size_t i = 0; i < words; ++i) sum += reads[i];
    if (sum != 4ULL * words * (words - 1) / 2) throw std::runtime_error("Memory read checksum");
    std::printf("EDEN_PERF_MEMORY pattern=stream bytes=%zu elapsed_ns=%lld checksum=%llu\n",
                bytes * 4, static_cast<long long>(ns(start)), sum);
    // Full-cycle LCG, one node per cache line. Compare a small warm working set
    // with the same dependent-load loop across the larger owned mapping.
    for (const std::size_t nodes : {std::size_t{512}, bytes / 64}) {
        for (std::size_t i = 0; i < nodes; ++i) memory[i * 8] = (i * 5 + 1) & (nodes - 1);
        std::size_t index = 0;
        constexpr unsigned steps = 1'048'576;
        start = clock::now();
        for (unsigned i = 0; i < steps; ++i) index = reads[index * 8];
        if (index != 0) throw std::runtime_error("Memory chain checksum");
        std::printf("EDEN_PERF_MEMORY pattern=dependent working_bytes=%zu steps=%u elapsed_ns=%lld checksum=%zu\n",
                    nodes * 64, steps, static_cast<long long>(ns(start)), index);
    }
    std::fflush(stdout);
}
} // namespace Eden::Performance

// dynarmic A64 hooks (weak there): whole-cache evacuations and block compilation time.
extern "C" void eden_jit_evacuation(unsigned core) {
    if (core < Eden::Performance::evacuations.size())
        Eden::Performance::evacuations[core].fetch_add(1, std::memory_order_relaxed);
}
#ifdef EDEN_DEV_PROFILE
// Development builds only (the per-phase and duplicate counters exist there).
extern "C" void eden_jit_phases(unsigned core, unsigned long long translate, unsigned long long optimize,
                                unsigned long long emit, unsigned long long location) {
    if (core >= Eden::Performance::jit_phase_ns.size()) return;
    auto& phases = Eden::Performance::jit_phase_ns[core];
    phases[0].fetch_add(translate, std::memory_order_relaxed);
    phases[1].fetch_add(optimize, std::memory_order_relaxed);
    phases[2].fetch_add(emit, std::memory_order_relaxed);
    if (!Eden::Performance::jit_duplicate_tracking.load(std::memory_order_relaxed)) return;
    // Which cores compiled each location, and when the first one did.
    struct First { unsigned cores; long long ns; };
    static std::mutex mutex;
    static auto* compiled = [] {
        auto* map = new std::unordered_map<unsigned long long, First>;
        map->reserve(1u << 21);
        return map;
    }();
    const long long now = Common::g_wall_clock.GetTimeNS().count();
    unsigned index = 0;
    {
        std::lock_guard lock{mutex};
        auto [it, inserted] = compiled->try_emplace(location, First{1u << core, now});
        if (!inserted) {
            if (it->second.cores & (1u << core)) {
                index = 1;
            } else {
                it->second.cores |= 1u << core;
                const long long lead = now - it->second.ns;
                index = 2;
                for (long long bound = 1'000'000; index < 7 && lead >= bound; bound *= 10) ++index;
            }
        }
    }
    Eden::Performance::jit_duplicates[core][index].fetch_add(1, std::memory_order_relaxed);
}
extern "C" void eden_jit_ranges(unsigned core, unsigned long long ns) {
    if (core < Eden::Performance::jit_phase_ns.size())
        Eden::Performance::jit_phase_ns[core][3].fetch_add(ns, std::memory_order_relaxed);
}
#endif
// The shared JIT's compile timers (headless/dynarmic/jit_impl.inc): the qualified invariant-TSC
// clock, about 26 ns per read against about 0.9 µs for the steady clock's system call.
extern "C" unsigned long long eden_jit_clock_ns() {
    return static_cast<unsigned long long>(Common::g_wall_clock.GetTimeNS().count());
}
// (EglantinePS5) EDEN_NX2_FRAME_PATH_MS: a core's block compilations so far and their time
extern "C" void eden_jit_compile_times(unsigned core, unsigned long long out[2]) {
    out[0] = out[1] = 0;
    if (core >= Eden::Performance::compilation.size()) return;
    out[0] = Eden::Performance::compilation[core].nanoseconds.load(std::memory_order_relaxed);
    out[1] = Eden::Performance::compilation[core].calls.load(std::memory_order_relaxed);
}
extern "C" void eden_jit_compile(unsigned core, unsigned long long ns) {
    if (core >= Eden::Performance::compilation.size()) return;
    Eden::Performance::compilation[core].calls.fetch_add(1, std::memory_order_relaxed);
    Eden::Performance::compilation[core].nanoseconds.fetch_add(ns, std::memory_order_relaxed);
}

// ---------- The alive record (logs/alive.txt) ----------
// Soak probes ended with the app gone and nothing in any log: no crash report, no failed
// allocation, the logs cut off where their writer thread last got to (seconds before). Something
// outside the process ended it (the system's kill, a GPU fault the kernel answers by ending the
// process, a signal the handler could not run for), or an exit nobody logged. The record is a small
// file of fixed places, each rewritten in place with one pwrite and no stdio:
//   - bytes 0-63: the state. Every intended way out (src/lifecycle.c: exit, restart, a crash
//     report's restart) overwrites its first field, so "running" at the next start means the
//     process was ended from outside;
//   - 8 notes of 128 bytes (eden_alive_note): what a thread was in the middle of, written by that
//     thread as it begins and ends (a direct allocation that failed, a large heap block taken in
//     pieces, a wait for memory to be packed, a signal handler entered). A kill is instant, so the
//     note that has a begin and no end names the operation it fell into;
//   - the last 16 records of 1024 bytes, one every 500 ms (EDEN_ALIVE_MS) from a thread of its
//     own: the pool, the flexible memory, the parts that hold memory, the GPU's progress, the
//     title's CPU and GPU page tables (sceKernelGetPageTableStats: 16,384 CPU tables shared by
//     the game's memory, the window and the driver; the lowest free count since the record
//     before), the guest's MapPhysicalMemory/UnmapPhysicalMemory so far (a course load remaps 5-7
//     GB in a second or two: both soak deaths were inside one), the direct renderer's images,
//     placed pools and scratch, every 30 s the threads and the open descriptors, and every
//     EDEN_VM_WALK_S (300 s) the entries of the process's memory map.
// The same counts go to stderr.log every 30 s (EDEN_LIMITS), to see which of them moves over an
// hour. The next start prints the previous file (EDEN_LAST_RUN, EDEN_LAST_RUN_NOTE,
// EDEN_LAST_RUN_RECORD oldest first). It also lists the newest entries of the system's crash dump
// folders (EDEN_SYSTEM_DUMPS), which the system may write for a process it ended.
// EDEN_ALIVE_RECORD=0: none.
#ifdef PS5_NATIVE
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
// The mapping at or after an address (flag 1). The structure is the PS4's (72 bytes); a console
// that wants another size refuses the call, and the count is then reported as -1 with its code.
struct AliveVirtualQueryInfo {
    void* start; void* end; std::int64_t offset; std::int32_t protection; std::int32_t memory_type;
    std::uint32_t flags; // bit 0 flexible, 1 direct, 2 stack, 3 pooled, 4 committed
    char name[32];
};
extern "C" int sceKernelVirtualQuery(const void*, int, AliveVirtualQueryInfo*, std::size_t); // (libkernel exports it; weak undefined imports fail check_package.py)
extern "C" void nvn_direct_gpu_progress(unsigned long long* reserved, unsigned long long* done) __attribute__((weak));
extern "C" void eden_vm_areas(unsigned long long out[5]) __attribute__((weak));
// (tools/radv-videoout-lifecycle.inc: the display's framebuffer sets, each as address, bytes, direct memory, first buffer.)
extern "C" unsigned eden_radv_private_wsi_videoout_eden_sets(unsigned long long (*sets)[4], unsigned max) __attribute__((weak));
extern "C" void eden_alive_note(int place, const char* what, unsigned long long a, unsigned long long b);
extern "C" void eden_thread_counts(unsigned out[6]); // (src/thread_start.c)
extern "C" void eden_thread_flex_counts(unsigned out[2]);
extern "C" int eden_flex_room(std::size_t bytes);
extern "C" void ps5_thread_stacks(unsigned* live, unsigned* cached);
// A fault handler's question (fiber_stack.h): was it a guest thread's stack that had no memory there yet?
extern "C" int eden_fiber_stack_fault(const void* address) {
#if defined(__PROSPERO__) || defined(PS5_NATIVE)
    if (::Eden::StackArena::Fault(address)) return 1;
    if (::Eden::StackArena::refused.load(std::memory_order_relaxed) != 0)
        eden_alive_note(4, "fiber_stack_refused address", reinterpret_cast<std::uintptr_t>(address), 0);
#else
    (void)address;
#endif
    return 0;
}
extern "C" const char* eden_current_thread_name(void) { return Common::CurrentThreadName(); } // (the same file's log)
namespace {
std::uint64_t AliveMonoNs() noexcept;
// One pwrite to the record, counted (storage_writes.h).
void AlivePwrite(int fd, const void* from, std::size_t size, std::size_t at, const char* who = "alive") noexcept {
    const std::uint64_t began = AliveMonoNs();
    (void)!pwrite(fd, from, size, static_cast<off_t>(at));
    ::Eden::StorageWrites::Wrote(who, size, 1, AliveMonoNs() - began);
}
std::atomic<int> alive_fd{-1};
std::atomic<bool> alive_ended{false};
constexpr std::size_t kAliveHead = 64, kAliveNote = 128, kAliveNotes = 8, kAliveRecord = 1024, kAliveRecords = 16;
constexpr std::size_t kAliveNotesAt = kAliveHead, kAliveRecordsAt = kAliveNotesAt + kAliveNote * kAliveNotes;
constexpr std::size_t kAliveBytes = kAliveRecordsAt + kAliveRecord * kAliveRecords;
std::atomic<std::uint64_t> alive_note_counts[kAliveNotes];
// (EglantinePS5, EDEN_ALIVE_NOTE_ASYNC, default 1) A note's pwrite took 0.83-0.94 s on the replay thread while storage was busy
// (an adventure game gameplay, run 8 samples: vkFreeMemory -> radv_ps5_bo_release -> eden_alive_note -> pwrite, inside the
// driver's retire sweep, whose lock then held every other freeing thread): the note goes to memory here and the record thread
// writes it out each period. The crash handler's note (place 4) and a process with no record thread still write at once.
char alive_note_text[kAliveNotes][kAliveNote];
std::atomic<std::uint32_t> alive_note_seq[kAliveNotes];
std::atomic<std::uint32_t> alive_note_pending{0};
std::atomic<bool> alive_record_running{false};
// (EglantinePS5, Settings > Diagnostics > Logs) A record stopped before a game (StopAliveRecord) and started again: each
// writer thread writes while the generation is the one it started in.
std::atomic<unsigned> alive_generation{0};
bool AliveNoteAsync() {
    static const bool on = [] { const char* v = std::getenv("EDEN_ALIVE_NOTE_ASYNC"); return !(v != nullptr && v[0] == '0'); }();
    return on;
}
// (EglantinePS5, EDEN_QUIET_WRITES, default 1) The record made a write every half second, one more for each note, and one every
// 20 ms for the GPU memory log: with the storage behind (~0.96 s a write, whatever its size) a record came every 4.8 s and the last
// ones 25 to 146 s apart (run 379, run 379), and all other writers waited in the same row. Now the notes and the 16 records are kept
// here as they are in the file, a record is still made every EDEN_ALIVE_MS, and all of it goes in one write: every EDEN_ALIVE_WRITE_MS
// (3000), or with the next record when the free memory moved by 128 MiB since the last write, or within EDEN_ALIVE_NOTE_MS of a note
// that says something is wrong (at most twice a second). A mark (exit, restart, crash) writes what is not in the file yet.
char alive_image[kAliveBytes];
std::atomic<bool> alive_image_newer{false}; // it holds records the file does not
// The record thread's flush: the notes put in memory since the last one, each written whole (one being replaced meanwhile is
// read again). image: into it, not to the file.
void FlushAliveNotes(int fd, char* image = nullptr, std::uint32_t places = ~0u) {
    std::uint32_t pending = alive_note_pending.fetch_and(~places, std::memory_order_acq_rel) & places;
    while (pending != 0) {
        const int place = __builtin_ctz(pending);
        pending &= pending - 1;
        char copy[kAliveNote]{};
        for (int attempt = 0; attempt < 8; ++attempt) {
            const std::uint32_t before = alive_note_seq[place].load(std::memory_order_acquire);
            if (before & 1u) continue;
            std::memcpy(copy, alive_note_text[place], sizeof copy);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (alive_note_seq[place].load(std::memory_order_relaxed) == before) break;
        }
        const std::size_t at = kAliveNotesAt + static_cast<std::size_t>(place) * kAliveNote;
        if (image != nullptr) std::memcpy(image + at, copy, sizeof copy);
        else AlivePwrite(fd, copy, sizeof copy, at);
    }
}
// The image to the file: the notes when one is new, and the records.
void WriteAliveImage(int fd) {
    const bool notes = alive_note_pending.load(std::memory_order_acquire) != 0;
    if (notes) FlushAliveNotes(fd, alive_image);
    const std::size_t from = notes ? kAliveNotesAt : kAliveRecordsAt;
    alive_image_newer.store(false, std::memory_order_release);
    AlivePwrite(fd, alive_image + from, kAliveBytes - from, from);
    // (The crash handler's note goes to memory, then to the file: one that came during this write, which put the older one over
    // it, is written again. One that comes later writes itself after this.)
    if (notes && (alive_note_pending.load(std::memory_order_acquire) & (1u << 4)) != 0) {
        FlushAliveNotes(fd, alive_image, 1u << 4);
        AlivePwrite(fd, alive_image + kAliveNotesAt + 4 * kAliveNote, kAliveNote, kAliveNotesAt + 4 * kAliveNote);
    }
}
std::uint64_t AliveMonoNs() noexcept {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<std::uint64_t>(now.tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(now.tv_nsec);
}
std::atomic<std::uint64_t> alive_start_ns{0};
// ---------- The GPU memory log (EDEN_GPU_MEM_LOG, default 1; 0: none) ----------
// The last 8,192 memory events of the driver (tools/patch-radv-mem-log.py: allocations, frees, unmaps, binds, the trim) and of
// the direct renderer's images and texture pool slots (vka_tex.c), as lines of 96 bytes behind the alive record's records: a GPU
// page fault ends the process with only an address in the system's log, and a test tool of the author's finds here what had it. An
// event is a few stores in memory; the record thread writes the new ones within EDEN_GPU_MEM_LOG_MS: 1000 (20 with
// EDEN_QUIET_WRITES=0). To find a GPU page fault set it to 20: the events of its last second are the ones that tell most.
constexpr std::uint64_t kGpuMemEvents = 8192;
constexpr std::size_t kGpuMemLine = 96;
struct GpuMemEvent {
    std::atomic<std::uint64_t> sequence{0}; // 1 + the event's number once it is whole
    std::atomic<const char*> what{nullptr};
    std::atomic<std::uint64_t> ns{0}, address{0}, bytes{0}, a{0}, b{0};
};
GpuMemEvent gpu_mem_events[kGpuMemEvents];
std::atomic<std::uint64_t> gpu_mem_head{0};
bool GpuMemLogOn() {
    static const bool on = [] { const char* v = std::getenv("EDEN_GPU_MEM_LOG"); return !(v != nullptr && v[0] == '0'); }();
    return on;
}
// The events from `from` on to the file (the record thread); returns where the next call begins.
std::uint64_t FlushGpuMemEvents(int fd, std::uint64_t from) {
    const std::uint64_t head = gpu_mem_head.load(std::memory_order_acquire);
    if (head - from > kGpuMemEvents) from = head - kGpuMemEvents;
    constexpr std::uint64_t kLines = 1024;
    static char text[kLines * kGpuMemLine];
    const std::uint64_t lines = ::Eden::StorageWrites::Quiet() ? kLines : 64;
    const std::uint64_t start = alive_start_ns.load(std::memory_order_acquire);
    while (from < head) {
        // One write a run of places in a row.
        const std::uint64_t place = from % kGpuMemEvents;
        const std::uint64_t most = std::min<std::uint64_t>({lines, head - from, kGpuMemEvents - place});
        std::uint64_t count = 0;
        for (; count < most; ++count) {
            const GpuMemEvent& event = gpu_mem_events[place + count];
            const std::uint64_t number = from + count;
            const std::uint64_t whole = event.sequence.load(std::memory_order_acquire);
            if (whole < number + 1) break; // (still being written: at the next call)
            const char* const what = event.what.load(std::memory_order_relaxed);
            const std::uint64_t ns = event.ns.load(std::memory_order_relaxed);
            const int n = std::snprintf(text + count * kGpuMemLine, kGpuMemLine, "g %llu %llu %s 0x%llx 0x%llx %llu %llu",
                                        static_cast<unsigned long long>(number), static_cast<unsigned long long>(ns > start ? (ns - start) / 1'000'000ull : 0ull),
                                        what != nullptr ? what : "?", static_cast<unsigned long long>(event.address.load(std::memory_order_relaxed)),
                                        static_cast<unsigned long long>(event.bytes.load(std::memory_order_relaxed)),
                                        static_cast<unsigned long long>(event.a.load(std::memory_order_relaxed)),
                                        static_cast<unsigned long long>(event.b.load(std::memory_order_relaxed)));
            const std::size_t used = std::min<std::size_t>(n > 0 ? static_cast<std::size_t>(n) : 0, kGpuMemLine - 1);
            std::memset(text + count * kGpuMemLine + used, ' ', kGpuMemLine - 1 - used);
            text[count * kGpuMemLine + kGpuMemLine - 1] = '\n';
            // (its place taken by a newer event meanwhile: a line that says nothing)
            std::atomic_thread_fence(std::memory_order_acquire);
            if (event.sequence.load(std::memory_order_relaxed) != number + 1) std::memset(text + count * kGpuMemLine, ' ', kGpuMemLine - 1);
        }
        if (count == 0) break;
        AlivePwrite(fd, text, count * kGpuMemLine, kAliveBytes + place * kGpuMemLine, "gpu_mem_log");
        from += count;
    }
    return from;
}
// Some entries of a folder, newest first (what the system wrote for an ended process, if it did)
void ListDumps(const char* folder) {
    DIR* dir = opendir(folder);
    if (dir == nullptr) {
        std::fprintf(stderr, "EDEN_SYSTEM_DUMPS dir=%s not readable (errno %d)\n", folder, errno);
        return;
    }
    struct Entry { long long mtime; long long size; std::string name; };
    std::vector<Entry> entries;
    while (const dirent* e = readdir(dir)) {
        if (e->d_name[0] == '.') continue;
        struct stat info {};
        const std::string path = std::string{folder} + "/" + e->d_name;
        if (stat(path.c_str(), &info) != 0) continue;
        entries.push_back({static_cast<long long>(info.st_mtime), static_cast<long long>(info.st_size), e->d_name});
        if (entries.size() > 4096) break;
    }
    closedir(dir);
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.mtime > b.mtime; });
    std::fprintf(stderr, "EDEN_SYSTEM_DUMPS dir=%s entries=%zu\n", folder, entries.size());
    for (std::size_t i = 0; i < entries.size() && i < 6; ++i)
        std::fprintf(stderr, "EDEN_SYSTEM_DUMPS   %s size=%lld mtime=%lld (%lld s ago)\n", entries[i].name.c_str(),
                     entries[i].size, entries[i].mtime, static_cast<long long>(std::time(nullptr)) - entries[i].mtime);
}
// The counts that cost many system calls, every 30 s: threads (one sysctl), descriptors (1,024
// fstat); the memory map's entries (one call an entry) every EDEN_VM_WALK_S.
// (EglantinePS5) The map's entries by where they lie (the 64-bit window, the guest's slots, the view arena, the
// driver's device region [0x40_0000_0000, 0x80_0000_0000), the rest), each as all/reserved (neither direct nor
// flexible: address space only), and the entries the kernel kept apart from the one before although they could
// be one (the same kind and protection, side by side; for direct memory, the next bytes of it): reserved/direct.
enum AliveArea { AreaWindow64, AreaGuest, AreaViews, AreaDriver, AreaOther, AliveAreas };
struct AliveSlow {
    int threads = -1, fds = -1, vm_entries = -1, vm_direct = 0, vm_flexible = 0, vm_error = 0;
    unsigned long long vm_flexible_mib = 0;
    double walk_ms = 0;
    int area_entries[AliveAreas] = {}, area_reserved[AliveAreas] = {};
    int apart_reserved = 0, apart_direct = 0;
    unsigned long long hole_merges = 0;
};
// The memory map's walk, as the period asks: EDEN_VM_WALK_S=<s> (default 300; 30 = every EDEN_LIMITS line, as
// before; 0 = never). soakprobe6's walk took 74 ms at 55k entries and 137 ms at 100k: one system call an entry,
// each taking the map's lock, from this thread (placed with the other secondary threads once placement is on,
// AliveWriter), so it is kept rare.
long VmWalkSeconds() {
    static const long seconds = [] {
        const char* value = std::getenv("EDEN_VM_WALK_S");
        return value != nullptr ? std::clamp(std::atol(value), 0L, 86400L) : 300L;
    }();
    return seconds;
}
void ReadVm(AliveSlow& slow) {
    slow.vm_entries = -1;
    slow.vm_direct = slow.vm_flexible = slow.vm_error = 0;
    slow.vm_flexible_mib = 0;
    slow.apart_reserved = slow.apart_direct = 0;
    for (int i = 0; i < AliveAreas; ++i) slow.area_entries[i] = slow.area_reserved[i] = 0;
    unsigned long long areas[5] = {};
    if (eden_vm_areas) eden_vm_areas(areas);
    slow.hole_merges = areas[4];
    const std::uintptr_t window = static_cast<std::uintptr_t>(::Eden::Fastmem::Window64Base());
    const std::uintptr_t window_end = window != 0 ? window + (std::uintptr_t{1} << ::Eden::Fastmem::Window64Bits) : 0;
    const auto area_of = [&](std::uintptr_t at) {
        if (at >= window && at < window_end) return AreaWindow64;
        if (at >= areas[0] && at < areas[1]) return AreaGuest;
        if (at >= areas[2] && at < areas[3]) return AreaViews;
        if (at >= 0x4000000000ull && at < 0x8000000000ull) return AreaDriver;
        return AreaOther;
    };
    const std::uint64_t t0 = AliveMonoNs();
    const void* at = nullptr;
    int entries = 0;
    unsigned long long flexible = 0;
    AliveVirtualQueryInfo before{};
    for (; entries < 200000; ++entries) {
        AliveVirtualQueryInfo info{};
        const int rc = sceKernelVirtualQuery(at, 1, &info, sizeof info);
        if (rc != 0) {
            if (entries == 0) slow.vm_error = rc;
            break;
        }
        if (info.end <= at || info.end <= info.start) break;
        const bool direct = (info.flags & 2) != 0, flex = (info.flags & 1) != 0;
        if (direct) ++slow.vm_direct;
        if (flex) {
            ++slow.vm_flexible;
            flexible += static_cast<unsigned long long>(static_cast<const char*>(info.end) - static_cast<const char*>(info.start));
        }
        const AliveArea area = area_of(reinterpret_cast<std::uintptr_t>(info.start));
        ++slow.area_entries[area];
        if (!direct && !flex) ++slow.area_reserved[area];
        if (entries != 0 && before.end == info.start && before.flags == info.flags && before.protection == info.protection &&
            before.memory_type == info.memory_type) {
            if (!direct && !flex) ++slow.apart_reserved;
            else if (direct && before.offset + (static_cast<const char*>(before.end) - static_cast<const char*>(before.start)) == info.offset)
                ++slow.apart_direct;
        }
        before = info;
        at = info.end;
    }
    slow.vm_entries = entries == 0 && slow.vm_error != 0 ? -1 : entries;
    slow.vm_flexible_mib = flexible >> 20;
    slow.walk_ms = static_cast<double>(AliveMonoNs() - t0) / 1e6;
}
int LiveThreads();
void ReadSlow(AliveSlow& slow) {
    static char buffer[768 * 1024]; // the writer's thread only: no heap
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID | KERN_PROC_INC_THREAD, getpid()};
    std::size_t length = sizeof buffer;
    slow.threads = -1;
    if (sysctl(mib, 4, buffer, &length, nullptr, 0) == 0 && length >= sizeof(int)) {
        int count = 0;
        for (std::size_t at = 0; at + sizeof(int) <= length;) {
            int stride = 0;
            std::memcpy(&stride, buffer + at, sizeof stride); // kinfo_proc begins with its own size
            if (stride < 64 || at + static_cast<std::size_t>(stride) > length) break;
            at += static_cast<std::size_t>(stride);
            ++count;
        }
        slow.threads = count;
    }
    if (slow.threads < 0) slow.threads = LiveThreads(); // (this console refuses the sysctl)
    int fds = 0;
    for (int fd = 0; fd < 1024; ++fd) {
        struct stat info {};
        if (fstat(fd, &info) == 0) ++fds;
    }
    slow.fds = fds;
}
// EDEN_DISPLAY_BUFFERS: is what the display scans out still the memory that was registered with it?
// The display's framebuffers are direct memory the driver's display code takes once, maps, registers
// with VideoOut and keeps until the app ends (five 32 MiB buffers a size; Vulkan's swapchain images are
// those buffers, imported). VideoOut reads the memory, not the address: a mapping laid over that
// address (a fixed mapping or a reservation that took the wrong range, an unmap) would leave the
// renderer drawing into other memory while the screen shows whatever the registered memory then holds,
// with every present and every frame time as before. So every few seconds (EDEN_DISPLAY_CHECK_S,
// default 4; 0: never) the address range of each set is asked of the system (a call or two a set, on
// this thread): direct memory throughout, at the offsets registered, with the protection it had at the
// first look. A difference is written to stderr (16 lines at most) and to the alive record's note 6;
// a line every 5 minutes says how many looks found it unchanged.
struct DisplaySet {
    unsigned long long address = 0, bytes = 0, physical = 0, first = 0;
    std::int32_t protection = 0;
    int entries = 0;
    bool seen = false;
};
void CheckDisplayBuffers(double t) {
    static DisplaySet known[3];
    static unsigned long long looks = 0, bad = 0, told_bad = 0;
    static double told_at = -1e9;
    if (&eden_radv_private_wsi_videoout_eden_sets == nullptr) return;
    unsigned long long sets[3][4] = {};
    const unsigned count = std::min(eden_radv_private_wsi_videoout_eden_sets(sets, 3), 3u);
    if (count == 0) return;
    ++looks;
    bool changed = false;
    for (unsigned i = 0; i < count; ++i) {
        DisplaySet now;
        now.address = sets[i][0], now.bytes = sets[i][1], now.physical = sets[i][2], now.first = sets[i][3];
        DisplaySet& was = known[i];
        const char* what = nullptr;
        unsigned long long at = now.address, found_offset = 0;
        int rc = 0;
        if (was.seen && (was.address != now.address || was.bytes != now.bytes || was.physical != now.physical))
            what = "the driver names another range";
        while (what == nullptr && at < now.address + now.bytes) {
            AliveVirtualQueryInfo info{};
            rc = sceKernelVirtualQuery(reinterpret_cast<const void*>(at), 0, &info, sizeof info);
            const auto start = reinterpret_cast<std::uintptr_t>(info.start), end = reinterpret_cast<std::uintptr_t>(info.end);
            if (rc != 0 || start > at || end <= at) {
                what = "nothing is mapped there";
                break;
            }
            found_offset = static_cast<unsigned long long>(info.offset) + (at - start);
            if ((info.flags & 2) == 0) what = "not direct memory";
            else if (found_offset != now.physical + (at - now.address)) what = "other direct memory";
            else if (now.entries == 0) now.protection = info.protection;
            else if (info.protection != now.protection) what = "its parts differ in protection";
            ++now.entries;
            at = end;
        }
        if (what == nullptr && was.seen && was.protection != now.protection) what = "its protection changed";
        if (what != nullptr) {
            changed = true;
            if (told_bad++ < 16 && !alive_ended.load(std::memory_order_acquire))
                std::fprintf(stderr,
                             "EDEN_DISPLAY_BUFFERS CHANGED t=%.1f set=%u buffers=%llu-%llu address=0x%llx bytes=%llu registered_memory=0x%llx: "
                             "%s at 0x%llx (found memory 0x%llx, the query's result 0x%x, protection 0x%x, was 0x%x)\n",
                             t, i, now.first, now.first + 4, now.address, now.bytes, now.physical, what, at, found_offset,
                             static_cast<unsigned>(rc), static_cast<unsigned>(now.protection), static_cast<unsigned>(was.protection));
            eden_alive_note(6, "display_buffer_changed set at", i, at);
            continue;
        }
        if (!was.seen && !alive_ended.load(std::memory_order_acquire))
            std::fprintf(stderr,
                         "EDEN_DISPLAY_BUFFERS t=%.1f set=%u buffers=%llu-%llu address=0x%llx bytes=%llu memory=0x%llx protection=0x%x "
                         "map_entries=%d: as registered\n",
                         t, i, now.first, now.first + 4, now.address, now.bytes, now.physical, static_cast<unsigned>(now.protection),
                         now.entries);
        now.seen = true;
        was = now;
    }
    if (changed) ++bad;
    if (t - told_at >= 300.0 && !alive_ended.load(std::memory_order_acquire)) {
        told_at = t;
        std::fprintf(stderr, "EDEN_DISPLAY_BUFFERS t=%.0f sets=%u looks=%llu changed=%llu\n", t, count, looks, bad);
    }
}
// EDEN_THREADS, with EDEN_LIMITS: the live threads by group, what their stacks take and what is left for the next one.
//   live/peak/made: threads started through src/thread_start.c and not ended (not the main one, nor the system
//     libraries' own); named: those that gave a name, which the groups count.
//   stacks_pool: stacks of 2 MiB in direct memory (+ kept for the next threads); fibers: the guest threads' stacks.
//   flexible_room_mib: how much flexible memory can still be mapped at once (64: that or more). Below 2 MiB no thread
//     starts while the pool is empty. refused/late/failed: starts refused at first, started by a later try, given up.
int LiveThreads() {
    unsigned counts[6];
    eden_thread_counts(counts);
    return static_cast<int>(counts[0]) + 1;
}
void ReportThreads(double t) {
    enum Group { Guest, Gpu, Vulkan, Shader, Jit, Audio, Sockets, Services, Watch, Other, Groups };
    struct Rule { const char* prefix; Group group; };
    static constexpr Rule rules[] = {
        {"CPUCore_", Guest}, {"CPUThread", Guest}, {"HostTiming", Guest},
        {"VkShader", Shader}, {"VkFragment", Shader}, {"VkPipeline", Shader},
        {"vk-", Vulkan}, {"nvn-", Vulkan},
        {"GPU", Gpu}, {"Vulkan", Gpu}, {"VSync", Gpu}, {"TextureDecoder", Gpu},
        {"Jit", Jit}, {"DSP_", Audio}, {"Audio", Audio}, {"audio", Audio}, {"NullSink", Audio},
        {"bsdsocket", Sockets}, {"ldn", Sockets},
        {"FS", Services}, {"nvservices", Services}, {"vi", Services}, {"am:", Services}, {"nx2:", Services},
        {"TimeWorker", Services}, {"KWorker", Services},
        {"LogFlush", Watch}, {"MemoryWatch", Watch}, {"cpu-seconds", Watch}, {"CacheUse", Watch}, {"Achievement", Watch},
    };
    unsigned by[Groups] = {}, named = 0;
    const unsigned count = Eden::HangStacks::slot_count.load(std::memory_order_acquire);
    for (unsigned i = 0; i < count; ++i) {
        const auto& slot = Eden::HangStacks::slots[i];
        if (!slot.alive.load(std::memory_order_acquire)) continue;
        ++named;
        Group group = Other;
        for (const Rule& rule : rules) {
            if (std::strncmp(slot.name, rule.prefix, std::strlen(rule.prefix)) == 0) { group = rule.group; break; }
        }
        ++by[group];
    }
    unsigned counts[6], stacks = 0, kept = 0;
    eden_thread_counts(counts);
    unsigned flex_made[2]; // (EDEN_THREAD_FLEX_KEEP_MIB: started so far with a stack of flexible memory / refused one)
    eden_thread_flex_counts(flex_made);
    ps5_thread_stacks(&stacks, &kept);
    // (EDEN_FIBER_STACK_KIB, fiber_stack.h: stacks there / the memory they have, times one grew, the most one had)
    unsigned long long arena[5] = {};
    std::size_t deepest = 0;
#if defined(__PROSPERO__) || defined(PS5_NATIVE)
    using ::Eden::StackArena;
    arena[0] = StackArena::live.load(), arena[1] = StackArena::held.load(), arena[2] = StackArena::grown.load();
    arena[3] = StackArena::directs.load(), arena[4] = StackArena::refused.load();
    deepest = StackArena::deepest.load();
#endif
    unsigned room = 0;
    for (unsigned mib = 2; mib <= 64 && eden_flex_room(static_cast<std::size_t>(mib) << 20); mib *= 2) room = mib;
    std::fprintf(stderr,
                 "EDEN_THREADS t=%.0f live=%u peak=%u made=%u named=%u guest=%u gpu=%u vulkan=%u shader=%u jit=%u audio=%u "
                 "sockets=%u services=%u watch=%u other=%u stacks_pool=%u+%u fibers=%llu/%lluMiB flexible_room_mib=%u "
                 "refused=%u late=%u failed=%u fiber_arena=%llu/%lluKiB grown=%llu deepest=%zuKiB grown_direct=%llu grow_refused=%llu flex_threads_made=%u/%u\n",
                 t, counts[0], counts[1], counts[2], named, by[Guest], by[Gpu], by[Vulkan], by[Shader], by[Jit], by[Audio],
                 by[Sockets], by[Services], by[Watch], by[Other], stacks, kept,
                 ::Eden::FiberStack::flexible_bytes.load(std::memory_order_relaxed) >> 20,
                 ::Eden::FiberStack::fallback_bytes.load(std::memory_order_relaxed) >> 20, room, counts[3], counts[4], counts[5],
                 arena[0], arena[1] >> 10, arena[2], deepest >> 10, arena[3], arena[4], flex_made[0], flex_made[1]);
}
void AliveWriter() {
    const unsigned generation = alive_generation.load(std::memory_order_acquire);
    const std::uint64_t start = alive_start_ns.load(std::memory_order_acquire);
    long period_ms = 500;
    if (const char* value = std::getenv("EDEN_ALIVE_MS")) period_ms = std::clamp(std::atol(value), 100L, 10000L);
    static char line[kAliveRecord];
    AliveSlow slow;
    std::uint64_t slow_at = 0, sequence = 0, vm_at = 0;
    bool slow_read = false, vm_read = false, placed = false;
    long long data_free_mib = -1;
    const long vm_walk_s = VmWalkSeconds();
    int cpu_free_low = INT_MAX, gpu_free_low = INT_MAX;          // since the record before
    int cpu_free_low_30 = INT_MAX, gpu_free_low_30 = INT_MAX;    // since the EDEN_LIMITS line before
    long display_s = 4;
    if (const char* value = std::getenv("EDEN_DISPLAY_CHECK_S")) display_s = std::clamp(std::atol(value), 0L, 3600L);
    std::uint64_t display_at = 0;
    std::uint64_t gpu_mem_written = 0;
    const bool quiet = ::Eden::StorageWrites::Quiet();
    std::uint64_t written_at = 0, gpu_mem_at = 0, told_at = start;
    long long written_free_mib = 0;
    const std::uint64_t write_ns = [] {
        const char* value = std::getenv("EDEN_ALIVE_WRITE_MS");
        return static_cast<std::uint64_t>(value != nullptr ? std::clamp(std::atol(value), 100L, 60000L) : 3000L) * 1'000'000ull;
    }();
    for (;; ++sequence) {
        if (alive_ended.load(std::memory_order_acquire)) return;
        if (alive_generation.load(std::memory_order_acquire) != generation) return;
        const std::uint64_t now = AliveMonoNs();
        const double t = static_cast<double>(now - start) / 1e9;
        if (display_s > 0 && now - display_at >= static_cast<std::uint64_t>(display_s) * 1'000'000'000ull) {
            display_at = now;
            CheckDisplayBuffers(t);
        }
        std::int64_t at = 0;
        std::size_t largest = 0, flex_free = 0, flex_all = 0, guest_span = 0, guest_held = 0, held = 0, in_use = 0, returned = 0;
        const std::int64_t total = sceKernelGetDirectMemorySize();
        if (total > 0) sceKernelAvailableDirectMemorySize(0, total, 0x4000, &at, &largest);
        sceKernelAvailableFlexibleMemorySize(&flex_free);
        sceKernelConfiguredFlexibleMemorySize(&flex_all);
        ::Common::GuestMemoryUsage(&guest_span, &guest_held);
        if (eden_heap_usage) eden_heap_usage(&held, &in_use, &returned);
        unsigned long long reserved = 0, done = 0, swap[5] = {};
        if (nvn_direct_gpu_progress) nvn_direct_gpu_progress(&reserved, &done);
        if (eden_swap_numbers) eden_swap_numbers(swap);
        const unsigned long long driver = &eden_radv_private_radv_ps5_allocated_bytes != nullptr
            ? __atomic_load_n(&eden_radv_private_radv_ps5_allocated_bytes, __ATOMIC_RELAXED) : 0ULL;
        unsigned long long gpu_parts[9] = {}; // (reads without a lock: vka_dev.c)
        if (nvn_direct_mem_parts) nvn_direct_mem_parts(gpu_parts);
        int cpu_tables = -1, cpu_free = -1, gpu_tables = -1, gpu_free = -1;
        if (&sceKernelGetPageTableStats != nullptr && sceKernelGetPageTableStats(&cpu_tables, &cpu_free, &gpu_tables, &gpu_free) != 0)
            cpu_tables = cpu_free = gpu_tables = gpu_free = -1;
        if (cpu_free >= 0) cpu_free_low = std::min(cpu_free_low, cpu_free), cpu_free_low_30 = std::min(cpu_free_low_30, cpu_free);
        if (gpu_free >= 0) gpu_free_low = std::min(gpu_free_low, gpu_free), gpu_free_low_30 = std::min(gpu_free_low_30, gpu_free);
        namespace Stats = Kernel::Svc::MemoryStats;
        auto& svc = Stats::Counters();
        const unsigned long long map_calls = svc[Stats::MapPhysicalMemory].calls.load(std::memory_order_relaxed);
        const unsigned long long map_mib = svc[Stats::MapPhysicalMemory].bytes.load(std::memory_order_relaxed) >> 20;
        const unsigned long long unmap_calls = svc[Stats::UnmapPhysicalMemory].calls.load(std::memory_order_relaxed);
        const unsigned long long unmap_mib = svc[Stats::UnmapPhysicalMemory].bytes.load(std::memory_order_relaxed) >> 20;
        if (!slow_read || now - slow_at >= 30'000'000'000ull) {
            // (EglantinePS5) Started before the threads are placed, this thread could run its walk on a guest core's
            // CPU: once placement is on, it goes where the other secondary threads go.
            if (!placed && ::Eden::Performance::placement_secondary.load(std::memory_order_relaxed)) {
                ::Eden::Performance::PlaceSecondary("AliveRecord");
                placed = true;
            }
            ReadSlow(slow);
            slow_at = now;
            if (vm_walk_s > 0 && (!vm_read || now - vm_at >= static_cast<std::uint64_t>(vm_walk_s) * 1'000'000'000ull)) {
                ReadVm(slow);
                vm_at = now;
                vm_read = true;
            }
            // (Not while the process is leaving: stdio may be held by a thread that crashed.)
            if (!alive_ended.load(std::memory_order_acquire))
                std::fprintf(stderr,
                             "EDEN_LIMITS t=%.0f pt_cpu=%d pt_cpu_free=%d pt_cpu_free_low=%d pt_gpu=%d pt_gpu_free=%d pt_gpu_free_low=%d "
                             "threads=%d fds=%d vm_entries=%d vm_direct=%d vm_flex=%d vm_flex_mib=%llu vm_rc=%x walk_ms=%.1f "
                             "flex_free_mib=%zu largest_mib=%zu map=%llu/%lluMiB unmap=%llu/%lluMiB notes=%llu/%llu/%llu/%llu/%llu/%llu "
                             "vm_age_s=%.0f vm_areas=w64:%d/%d guest:%d/%d views:%d/%d driver:%d/%d other:%d/%d vm_apart=%d/%d "
                             "hole_merges=%llu\n",
                             t, cpu_tables, cpu_free, cpu_free_low_30 == INT_MAX ? -1 : cpu_free_low_30, gpu_tables, gpu_free,
                             gpu_free_low_30 == INT_MAX ? -1 : gpu_free_low_30, slow.threads, slow.fds, slow.vm_entries, slow.vm_direct,
                             slow.vm_flexible, slow.vm_flexible_mib, static_cast<unsigned>(slow.vm_error), slow.walk_ms, flex_free >> 20,
                             largest >> 20, map_calls, map_mib, unmap_calls, unmap_mib,
                             static_cast<unsigned long long>(alive_note_counts[0].load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(alive_note_counts[1].load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(alive_note_counts[2].load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(alive_note_counts[3].load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(alive_note_counts[4].load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(alive_note_counts[5].load(std::memory_order_relaxed)),
                             vm_read ? static_cast<double>(now - vm_at) / 1e9 : -1.0, slow.area_entries[AreaWindow64],
                             slow.area_reserved[AreaWindow64], slow.area_entries[AreaGuest], slow.area_reserved[AreaGuest],
                             slow.area_entries[AreaViews], slow.area_reserved[AreaViews], slow.area_entries[AreaDriver],
                             slow.area_reserved[AreaDriver], slow.area_entries[AreaOther], slow.area_reserved[AreaOther],
                             slow.apart_reserved, slow.apart_direct, slow.hole_merges);
            if (!alive_ended.load(std::memory_order_acquire)) ReportThreads(t);
            if (!alive_ended.load(std::memory_order_acquire)) Eden::Endurance::Tick(t, slow.threads, slow.fds, slow.vm_entries);
            cpu_free_low_30 = gpu_free_low_30 = INT_MAX;
            slow_read = true;
            // Free space on /data: when it runs out, log and picture writes fail quietly while the game runs on.
            struct statvfs data_fs{};
            if (statvfs("/data", &data_fs) == 0)
                data_free_mib = static_cast<long long>((static_cast<unsigned long long>(data_fs.f_bavail) * data_fs.f_frsize) >> 20);
        }
        int n = std::snprintf(line, sizeof line,
                              "t=%.1f seq=%llu wall=%lld pool_mib=%lld largest_mib=%zu pieces_mib=%zu flex_free_mib=%zu "
                              "flex_mib=%zu driver_mib=%llu guest_mib=%zu heap_held_mib=%zu heap_use_mib=%zu swap_mib=%llu "
                              "gpu_reserved=%llu gpu_done=%llu pt_cpu=%d pt_cpu_free=%d pt_cpu_free_low=%d pt_gpu=%d pt_gpu_free=%d "
                              "pt_gpu_free_low=%d map=%llu/%lluMiB unmap=%llu/%lluMiB threads=%d fds=%d vm_entries=%d vm_direct=%d "
                              "vm_flex=%d vm_flex_mib=%llu slow_age_s=%.0f images_mib=%llu images_n=%llu sparse_mib=%llu placed_mib=%llu "
                              "scratch_mib=%llu data_free_mib=%lld",
                              t, static_cast<unsigned long long>(sequence), static_cast<long long>(std::time(nullptr)),
                              static_cast<long long>(total >> 20), largest >> 20,
                              eden_pool_free_pieces ? eden_pool_free_pieces() >> 20 : 0, flex_free >> 20, flex_all >> 20, driver >> 20,
                              guest_held >> 20, held >> 20, in_use >> 20, swap[0], reserved, done, cpu_tables, cpu_free,
                              cpu_free_low == INT_MAX ? -1 : cpu_free_low, gpu_tables, gpu_free,
                              gpu_free_low == INT_MAX ? -1 : gpu_free_low, map_calls, map_mib, unmap_calls, unmap_mib, slow.threads,
                              slow.fds, slow.vm_entries, slow.vm_direct, slow.vm_flexible, slow.vm_flexible_mib,
                              static_cast<double>(now - slow_at) / 1e9, gpu_parts[0] >> 20, gpu_parts[1], gpu_parts[2] >> 20,
                              gpu_parts[6] >> 20, gpu_parts[7] >> 20, data_free_mib);
        cpu_free_low = gpu_free_low = INT_MAX;
        if (n < 0) n = 0;
        if (static_cast<std::size_t>(n) > sizeof line - 1) n = sizeof line - 1;
        std::memset(line + n, ' ', sizeof line - 1 - n);
        line[sizeof line - 1] = '\n';
        if (alive_generation.load(std::memory_order_acquire) != generation) return;
        const int fd = alive_fd.load(std::memory_order_acquire);
        if (fd < 0 || alive_ended.load(std::memory_order_acquire)) { alive_record_running.store(false, std::memory_order_release); return; }
        alive_record_running.store(true, std::memory_order_release);
        if (quiet) {
            std::memcpy(alive_image + kAliveRecordsAt + (sequence % kAliveRecords) * kAliveRecord, line, sizeof line);
            alive_image_newer.store(true, std::memory_order_release);
            const long long free_mib = static_cast<long long>((largest >> 20) + (flex_free >> 20));
            const long long moved = free_mib - written_free_mib;
            if (written_at == 0 || now - written_at >= write_ns || moved >= 128 || moved <= -128) {
                WriteAliveImage(fd);
                written_at = now;
                written_free_mib = free_mib;
            }
        } else {
            FlushAliveNotes(fd);
            gpu_mem_written = FlushGpuMemEvents(fd, gpu_mem_written);
            AlivePwrite(fd, line, sizeof line, kAliveRecordsAt + (sequence % kAliveRecords) * kAliveRecord);
        }
        if (now - told_at >= 10'000'000'000ull) { // (storage_writes.h: who wrote how much since the last line)
            static char told[1800];
            const std::size_t size = ::Eden::StorageWrites::Line(told, sizeof told, static_cast<double>(now - told_at) / 1e9);
            const double since = static_cast<double>(now - told_at) / 1e9;
            told_at = now;
            if (size != 0 && !alive_ended.load(std::memory_order_acquire)) std::fprintf(stderr, "%s", told);
            if (::Eden::StorageWrites::Line(told, sizeof told, since, ::Eden::StorageWrites::readers) != 0 &&
                !alive_ended.load(std::memory_order_acquire)) std::fprintf(stderr, "%s", told);
        }
        // (EglantinePS5, EDEN_ALIVE_NOTE_MS, default 50; 0: with the records only) The notes in between: a process ended from
        // outside took those of its last half second with it, a refused allocation's among them (run 371).
        static const long note_ms = [] {
            const char* value = std::getenv("EDEN_ALIVE_NOTE_MS");
            return value != nullptr ? std::clamp(std::atol(value), 0L, 10000L) : 50L;
        }();
        static const long gpu_mem_ms = [] {
            const char* value = std::getenv("EDEN_GPU_MEM_LOG_MS");
            return !GpuMemLogOn() ? 0L : value != nullptr ? std::clamp(std::atol(value), 1L, 10000L) : ::Eden::StorageWrites::Quiet() ? 1000L : 20L;
        }();
        // (In quiet times the log's turn comes by the clock, gpu_mem_at: this loop may wake more often.)
        long note_left = note_ms;
        for (long left = period_ms; left > 0;) {
            long part = note_ms > 0 ? std::min(left, note_left) : left;
            if (gpu_mem_ms > 0) part = std::min(part, gpu_mem_ms);
            const timespec pause{part / 1000, (part % 1000) * 1'000'000L};
            nanosleep(&pause, nullptr);
            left -= part;
            if (left <= 0 && !quiet) break;
            const std::uint64_t woke = AliveMonoNs();
            if (gpu_mem_ms > 0 && gpu_mem_head.load(std::memory_order_relaxed) != gpu_mem_written &&
                (!quiet || woke - gpu_mem_at >= static_cast<std::uint64_t>(gpu_mem_ms) * 1'000'000ull)) {
                gpu_mem_at = woke;
                if (alive_generation.load(std::memory_order_acquire) != generation) return;
                const int log_fd = alive_fd.load(std::memory_order_acquire);
                if (log_fd >= 0 && !alive_ended.load(std::memory_order_acquire)) gpu_mem_written = FlushGpuMemEvents(log_fd, gpu_mem_written);
            }
            if (note_ms <= 0 || (note_left -= part) > 0) continue;
            note_left = note_ms;
            // (Only the notes that say something is wrong: the driver's unmaps, place 6, come many times a second.)
            if ((alive_note_pending.load(std::memory_order_relaxed) & ~(1u << 6)) == 0) continue;
            if (alive_generation.load(std::memory_order_acquire) != generation) return;
            const int note_fd = alive_fd.load(std::memory_order_acquire);
            if (note_fd < 0 || alive_ended.load(std::memory_order_acquire)) continue;
            if (!quiet) {
                FlushAliveNotes(note_fd);
            } else if (woke - written_at >= 500'000'000ull) { // (a note after a quiet time at once, a row of them twice a second)
                WriteAliveImage(note_fd);
                written_at = woke;
            }
        }
    }
}
// Decimal or hexadecimal digits at `out`, no stdio; returns the end.
char* AlivePut(char* out, char* end, unsigned long long value, bool hex) noexcept {
    char digits[24];
    int count = 0;
    do {
        const unsigned digit = static_cast<unsigned>(hex ? value & 15 : value % 10);
        digits[count++] = static_cast<char>(digit < 10 ? '0' + digit : 'a' + digit - 10);
        value = hex ? value >> 4 : value / 10;
    } while (value != 0 && count < 24);
    while (count > 0 && out < end) *out++ = digits[--count];
    return out;
}
char* AlivePut(char* out, char* end, const char* text) noexcept {
    for (; text != nullptr && *text != '\0' && out < end; ++text) *out++ = *text;
    return out;
}
} // namespace
// The state field (bytes 0-15): "state=" and up to 9 letters.
static void AliveMarkFd(int fd, const char* state) noexcept {
    if (fd < 0 || state == nullptr) return;
    char field[16];
    std::memcpy(field, "state=", 6);
    std::size_t i = 0;
    for (; i < 9 && state[i] != '\0'; ++i) field[6 + i] = state[i];
    for (; i < 10; ++i) field[6 + i] = ' ';
    (void)!pwrite(fd, field, sizeof field, 0);
}
// Marks the record with how the process leaves ("exit", "restart"): async-signal-safe (a crash
// report's restart calls it). The writer stops, so the mark stays.
extern "C" void eden_alive_mark(const char* state) {
    alive_ended.store(true, std::memory_order_release);
    const int fd = alive_fd.load(std::memory_order_acquire);
    AliveMarkFd(fd, state);
    // (EDEN_QUIET_WRITES) What the record thread had not written yet: the notes (the crash's own is in the file) and the records.
    if (fd < 0 || !::Eden::StorageWrites::Quiet()) return;
    FlushAliveNotes(fd, nullptr, ~(1u << 4));
    if (alive_image_newer.exchange(false, std::memory_order_acq_rel))
        AlivePwrite(fd, alive_image + kAliveRecordsAt, kAliveBytes - kAliveRecordsAt, kAliveRecordsAt);
}
// A memory event of the driver or the direct renderer (above, "The GPU memory log"): `what` a string constant without spaces.
// Any thread; no lock, no file.
// (EglantinePS5) For the heap watch (hang_stacks.h): the last event and its age; no lock, no allocation.
extern "C" void eden_gpu_mem_last(char* out, std::size_t size) {
    const std::uint64_t head = gpu_mem_head.load(std::memory_order_acquire);
    if (head == 0) { std::snprintf(out, size, "none"); return; }
    const GpuMemEvent& event = gpu_mem_events[(head - 1) % kGpuMemEvents];
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const std::uint64_t ns = static_cast<std::uint64_t>(now.tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(now.tv_nsec);
    const char* const what = event.what.load(std::memory_order_relaxed);
    const std::uint64_t at = event.ns.load(std::memory_order_relaxed);
    std::snprintf(out, size, "%s, %llu KiB, %llu ms ago", what != nullptr ? what : "?",
                  static_cast<unsigned long long>(event.bytes.load(std::memory_order_relaxed) >> 10),
                  static_cast<unsigned long long>(ns > at ? (ns - at) / 1'000'000ull : 0));
}
// The CPUs the calling thread may run on (vka_perf.c DM_VK_CPU_GATE); 0: not known.
extern "C" unsigned long long eden_thread_cpu_mask() {
    cpuset_t set;
    CPU_ZERO(&set);
    if (cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &set) != 0) return 0;
    unsigned long long mask = 0;
    for (unsigned cpu = 0; cpu < 64; ++cpu)
        if (CPU_ISSET(cpu, &set)) mask |= 1ULL << cpu;
    return mask;
}
// (EglantinePS5, vka_perf.c DM_VK_STALL_WIDE) The CPUs a compile thread may borrow while a draw waits for its work: all the
// process has but those of the guest cores pinned alone. Guest cores 4 and 5 where they float (EDEN_PS5_ONE_CLUSTER) share
// theirs: they run at a higher priority, so a compile there gives way at once. 0: not known.
extern "C" unsigned long long eden_compile_borrow_cpus() {
    using namespace Eden::Performance;
    if (!worker_topology_ready || !topology_allowed_valid) return 0;
    unsigned long long mask = 0;
    for (unsigned cpu = 0; cpu < 64; ++cpu)
        if (CPU_ISSET(cpu, &topology_allowed)) mask |= 1ULL << cpu;
    for (unsigned i = 0; i < 4; ++i) mask &= ~(1ULL << worker_cpus[i]);
    return mask & ~guest45_alone.load(std::memory_order_relaxed);
}
// (EglantinePS5, vka_stall_guest.h DM_VK_STALL_GUEST) The CPUs left out there, but guest core 3's (the system's services).
extern "C" unsigned long long eden_compile_guest_cpus() {
    using namespace Eden::Performance;
    if (!worker_topology_ready || !topology_allowed_valid) return 0;
    unsigned long long mask = guest45_alone.load(std::memory_order_relaxed);
    for (unsigned i = 0; i < 3; ++i) mask |= 1ULL << worker_cpus[i];
    for (unsigned cpu = 0; cpu < 64; ++cpu)
        if (!CPU_ISSET(cpu, &topology_allowed)) mask &= ~(1ULL << cpu);
    return mask;
}
// (EglantinePS5, nvn_recompile_prepare.inc DM_VK_PREPARE) Every CPU the process has but guest core 3's, for a held game's compiles.
extern "C" unsigned long long eden_compile_prepare_cpus() { return eden_compile_borrow_cpus() | eden_compile_guest_cpus(); }
// (EglantinePS5, nvn_recompile.c DM_VK_SPEC_CS_THREADS) Of those the CPUs no guest core and no other secondary thread is placed on:
// the GPU thread's core, idle under the direct renderer. 0: none, or a layout where guest cores 4 and 5 are not alone on theirs.
extern "C" unsigned long long eden_compile_idle_cpus() {
    using namespace Eden::Performance;
    const char* const one_cluster = std::getenv("EDEN_PS5_ONE_CLUSTER");
    if ((one_cluster != nullptr && one_cluster[0] == '1') || !secondary_cpus ||
        __builtin_popcountll(guest45_alone.load(std::memory_order_relaxed)) != 2)
        return 0;
    return eden_compile_borrow_cpus() & ~secondary_cpus;
}
// The calling thread on these CPUs from now on: 0 = done.
extern "C" int eden_thread_cpu_set(unsigned long long cpus) {
    cpuset_t set;
    CPU_ZERO(&set);
    for (unsigned cpu = 0; cpu < 64; ++cpu)
        if (cpus & (1ULL << cpu)) CPU_SET(cpu, &set);
    return cpus != 0 && cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &set) == 0 ? 0 : -1;
}
// (EglantinePS5) A thread's name by its pthread_t, for eden_memory_waits (src/guest_memory_service.inc). 0: not listed.
extern "C" int eden_thread_label(unsigned long long thread, char* out, std::size_t size) {
    return Eden::HangStacks::NameOf(thread, out, size) ? 1 : 0;
}
// Every named thread's stack in stderr.log (EDEN_HANG_STACK), from the heap watch's thread (vka_perf.c DM_VK_STALL_STACKS).
extern "C" void eden_host_stacks() { Eden::HangStacks::stacks_asked.store(1, std::memory_order_relaxed); }
extern "C" void eden_gpu_mem_note(const char* what, unsigned long long address, unsigned long long bytes, unsigned long long a,
                                  unsigned long long b) {
    if (!GpuMemLogOn()) return;
    const std::uint64_t number = gpu_mem_head.fetch_add(1, std::memory_order_acq_rel);
    GpuMemEvent& event = gpu_mem_events[number % kGpuMemEvents];
    event.sequence.store(0, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    event.what.store(what, std::memory_order_relaxed);
    event.ns.store(AliveMonoNs(), std::memory_order_relaxed);
    event.address.store(address, std::memory_order_relaxed);
    event.bytes.store(bytes, std::memory_order_relaxed);
    event.a.store(a, std::memory_order_relaxed);
    event.b.store(b, std::memory_order_relaxed);
    event.sequence.store(number + 1, std::memory_order_release);
}
// What a thread is in the middle of, in the note's own place (0-7; a later note of the same place
// replaces it): its time on the records' clock in ms, how many notes the place has had, the text
// and two numbers (the second in hexadecimal). One pwrite, no stdio, no lock: callable from the
// allocator and from a signal handler. Places: 0 a direct allocation refused, 1 a heap block
// taken in pieces, 2 the driver's wait for memory, 3 the guest memory service out of memory, 4 a
// crash report's signal handler, 5 the pool reserve, 6 the display's framebuffers no longer the memory
// registered (CheckDisplayBuffers), 7 a screenshot's readback the CPU does not read (renderer_vulkan.cpp).
extern "C" void eden_alive_note(int place, const char* what, unsigned long long a, unsigned long long b) {
    if (place < 0 || static_cast<std::size_t>(place) >= kAliveNotes) return;
    const std::uint64_t count = alive_note_counts[place].fetch_add(1, std::memory_order_relaxed) + 1;
    const int fd = alive_fd.load(std::memory_order_acquire);
    if (fd < 0) return;
    char text[kAliveNote];
    char* out = text;
    char* const end = text + sizeof text - 1;
    const std::uint64_t start = alive_start_ns.load(std::memory_order_acquire);
    out = AlivePut(out, end, "note");
    out = AlivePut(out, end, static_cast<unsigned long long>(place), false);
    out = AlivePut(out, end, " t_ms=");
    out = AlivePut(out, end, start != 0 ? (AliveMonoNs() - start) / 1'000'000ull : 0ull, false);
    out = AlivePut(out, end, " n=");
    out = AlivePut(out, end, count, false);
    out = AlivePut(out, end, " ");
    out = AlivePut(out, end, what);
    out = AlivePut(out, end, " ");
    out = AlivePut(out, end, a, false);
    out = AlivePut(out, end, " 0x");
    out = AlivePut(out, end, b, true);
    while (out < end) *out++ = ' ';
    *out = '\n';
    const bool later = place != 4 && AliveNoteAsync() && alive_record_running.load(std::memory_order_acquire);
    // (EDEN_QUIET_WRITES: in memory in any case, or the image's older note would go over it)
    if (later || ::Eden::StorageWrites::Quiet()) {
        // (EglantinePS5) In memory; the record thread writes it (FlushAliveNotes). A seqlock per place: odd while written.
        alive_note_seq[place].fetch_add(1, std::memory_order_acq_rel);
        std::memcpy(alive_note_text[place], text, sizeof text);
        alive_note_seq[place].fetch_add(1, std::memory_order_release);
        alive_note_pending.fetch_or(1u << place, std::memory_order_release);
        if (later) return;
    }
    (void)!pwrite(fd, text, sizeof text, static_cast<off_t>(kAliveNotesAt + static_cast<std::size_t>(place) * kAliveNote));
}
#endif
// The writers outside this folder (nvn_direct's eden_storage.h, the swap store, Mesa's shader cache, the logs): storage_writes.h.
extern "C" void eden_storage_wrote(const char* who, unsigned long long bytes, unsigned writes, unsigned long long ns) {
    ::Eden::StorageWrites::Wrote(who, bytes, writes, ns);
}
extern "C" void eden_storage_read(const char* who, unsigned long long bytes, unsigned long long ns) { // (core/file_sys/read_times.h)
    ::Eden::StorageWrites::Wrote(who, bytes, 1, ns, ::Eden::StorageWrites::readers);
}

namespace Eden::Performance {
void StartAliveRecord(const std::string& logs_folder, bool report_last) {
#ifdef PS5_NATIVE
    const char* off = std::getenv("EDEN_ALIVE_RECORD");
    if (off != nullptr && off[0] == '0') return;
    // (Settings > Diagnostics > Logs turned on again before a game: StopAliveRecord came first.)
    if (alive_fd.load(std::memory_order_acquire) >= 0) return;
    const std::string path = logs_folder + "/alive.txt";
    if (!report_last) {
        std::rename(path.c_str(), (logs_folder + "/alive.prev.txt").c_str());
    } else if (std::FILE* previous = std::fopen(path.c_str(), "r")) {
        std::vector<char> text(kAliveBytes + 1, '\0');
        const std::size_t got = std::fread(text.data(), 1, kAliveBytes, previous);
        std::fclose(previous);
        text[got] = '\0';
        // Lines, their padding cut: the state first, then the notes, then the records by their time.
        std::vector<std::string> notes;
        std::vector<std::pair<double, std::string>> records;
        std::string state;
        for (std::size_t at = 0; at < got;) {
            std::size_t stop = at;
            while (stop < got && text[stop] != '\n') ++stop;
            std::size_t last = stop;
            while (last > at && (text[last - 1] == ' ' || text[last - 1] == '\0')) --last;
            while (at < last && text[at] == '\0') ++at; // (a place never written before this line: a hole of zeroes)
            const std::string one(text.data() + at, last - at);
            at = stop + 1;
            if (one.empty()) continue;
            if (one.compare(0, 6, "state=") == 0 && state.empty()) state = one;
            else if (one.compare(0, 4, "note") == 0) notes.push_back(one);
            else if (one.compare(0, 2, "t=") == 0) records.emplace_back(std::atof(one.c_str() + 2), one);
            else if (state.empty()) state = one; // (a file of the format before: one line)
        }
        std::sort(records.begin(), records.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        const bool running = state.compare(0, 13, "state=running") == 0;
        std::fprintf(stderr, "EDEN_LAST_RUN %s; %s; its last record: %s\n",
                     running ? "ended from outside (no exit, restart or crash mark: the system's kill, a GPU fault, or a signal "
                               "the handler could not take)"
                             : "ended by the app (exit, restart or crash report)",
                     state.c_str(), records.empty() ? "none" : records.back().second.c_str());
        if (running) {
            for (const std::string& note : notes) std::fprintf(stderr, "EDEN_LAST_RUN_NOTE %s\n", note.c_str());
            for (const auto& record : records) std::fprintf(stderr, "EDEN_LAST_RUN_RECORD %s\n", record.second.c_str());
        }
        std::rename(path.c_str(), (logs_folder + "/alive.prev.txt").c_str());
        if (running) {
            for (const char* folder : {"/user/data/sce_coredumps", "/data/sce_coredumps", "/system_data/sce_coredumps"})
                ListDumps(folder);
        }
    }
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        std::fprintf(stderr, "EDEN_ALIVE_RECORD not opened (errno %d)\n", errno);
        return;
    }
    char head[kAliveHead];
    std::memset(head, ' ', sizeof head);
    std::memcpy(head, "state=running", 13);
    head[sizeof head - 1] = '\n';
    (void)!pwrite(fd, head, sizeof head, 0);
    // (EDEN_QUIET_WRITES) An empty image: lines of spaces, which the next start leaves out; no note of a record before.
    std::memset(alive_image, ' ', sizeof alive_image);
    for (std::size_t at = kAliveNotesAt + kAliveNote; at <= kAliveRecordsAt; at += kAliveNote) alive_image[at - 1] = '\n';
    for (std::size_t at = kAliveRecordsAt + kAliveRecord; at <= kAliveBytes; at += kAliveRecord) alive_image[at - 1] = '\n';
    alive_image_newer.store(false, std::memory_order_relaxed);
    alive_note_pending.store(0, std::memory_order_relaxed);
    alive_start_ns.store(AliveMonoNs(), std::memory_order_release);
    alive_fd.store(fd, std::memory_order_release);
    try {
        std::thread(AliveWriter).detach();
    } catch (...) {
        std::fprintf(stderr, "EDEN_ALIVE_RECORD no thread\n");
    }
#else
    (void)logs_folder;
    (void)report_last;
#endif
}

void StopAliveRecord() {
#ifdef PS5_NATIVE
    // The writer stops before its next record (the generation); the descriptor stays open (a note may be writing to
    // it). Marked, so the next start does not take the end of this record for a kill.
    const int fd = alive_fd.exchange(-1, std::memory_order_acq_rel);
    if (fd < 0) return;
    alive_generation.fetch_add(1, std::memory_order_acq_rel);
    alive_record_running.store(false, std::memory_order_release);
    AliveMarkFd(fd, "logs_off");
#endif
}
} // namespace Eden::Performance

#include "ordered_read_trace.inc"
