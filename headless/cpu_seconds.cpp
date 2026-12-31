// SPDX-License-Identifier: GPL-3.0-or-later
// (EglantinePS5, measurement) Where the console's CPUs go, by thread group, each second.
//
// A cold run sometimes has a 10-20 s stretch where most frames take 17-33 ms instead of 16.7 ms (game speed
// 82-85 % for a 600-present window, few frames over 33 ms): the game's threads wait for its serial game
// thread, whose speed is the guest core's (JIT code and HLE). Was the core starved of its CPU (another thread
// on its CPU or its SMT sibling, a thread it waits for starved on the shared CPUs), was the CPU's clock down,
// or was the GPU the limit? The console has no /proc (vka_perf.c's dm-lfthreads reads nothing here) and a
// thread's CPU-time clock reads only for the thread itself (headless/performance.cpp, CheckCpuClocks), but
// sysctl kern.proc.pid.<pid> with KERN_PROC_INC_THREAD answers for every thread of the process: its run time
// (ki_runtime, us), its state (ki_stat: SRUN runnable or running), the CPU it runs on now (ki_oncpu, -1 when not
// running), its last CPU and its kernel priority. A sampler thread ("cpu-seconds", started with the guest
// cores, on the shared CPUs at priority EDEN_CPU_SECONDS_PRIO) reads that every EDEN_CPU_SECONDS_MS (10) ms:
//   - CPU time: the run times' growth, exact (summed by thread group, per second and per 600-present window);
//   - run-queue wait: each reading, a thread that is runnable but on no CPU counts the reading's interval
//     (statistical: thread-seconds a thread could have run and did not; FreeBSD keeps no such sum itself);
//   - per CPU: the share of readings it ran a thread of ours, and how many runnable threads last ran there;
//   - the CPU clock: once a second the sampler times a chain of 64,000 dependent adds against the TSC (the
//     shortest of three; the clock of the CPU the sampler is on, the shared ones: the console's CPU clock
//     is one for all of them);
//   - the GPU: each frame's busy time from the replay's timestamp queries (vka_exec.c mtl_gpu_ms), when there, split by
//     pass group and by NVN queue (vka_gpu_detail, DM_VK_GPU_GROUPS); then the GPU probe (shader clock, bandwidth:
//     DM_VK_GPU_PROBE), draws bound to fast-linked pipelines and the optimizer's backlog, upload batches' GPU time,
//     device memory by type and use (DM_VK_MEM_TRACK) since the line before (vka_gpu_extra_line).
// Lines (Service log, eden_log.txt):
//   "cpu second: speed S% (F frames) ..." for each second whose game speed (Core::g_nx2_game_time_ns against
//     wall time) is under EDEN_CPU_SECONDS_BELOW % (98), every second with EDEN_CPU_SECONDS=1; at most
//     EDEN_CPU_SECONDS_MAX (400) a run; a second without a present has no line;
//   "cpu by group (last 600 presents, T s, speed S%) ..." at each 600-present report (core/nvn_hook.cpp,
//     eden_cpu_seconds_window), and with it the kernel priorities by group every 30th window.
// Each body: "<group> <cores used> (<run-queue wait, thread-seconds>)"; the busiest guest core; the busiest
// threads; "CPUs busy %": "<cpu> <percent of readings it ran one of our threads>" and "+<runnable threads
// whose last CPU it was>" when any waited; the clock; the GPU. EDEN_CPU_SECONDS=0: no sampler.
// EDEN_PS5_LOW_NAMES=<name,name,...> (default none) with EDEN_PS5_LOW_PRIO (767): threads of those names set
// themselves to that priority when they name themselves (an experiment switch, see CpuSecondsNote).
#include "performance.h"
#include "logs_switch.h"
#include "common/logging.h"
#include "common/thread.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>
#include <time.h>
#include <x86intrin.h>
#include <pthread.h>
#include <pthread_np.h>
#include <sched.h>
#include <sys/types.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>

namespace Core {
extern std::atomic<std::uint64_t> g_nx2_game_time_ns;  // core.cpp: the game time the presents stand for
}
// The direct renderer's frame counter and each frame's GPU busy time (vka_exec.c; -1 = not in yet)
extern "C" std::uint64_t vka_frame(void) __attribute__((weak));
extern "C" double mtl_gpu_ms(std::uint64_t f) __attribute__((weak));
// Its split (vka.h, "why a frame's GPU busy time doubles"): busy ms by pass group, passes by group, busy ms by NVN queue; and the probe, fast-linked pipelines, upload
// batches and device memory by type since the caller's last call (who 0: the seconds, 1: the windows)
extern "C" int vka_gpu_detail(std::uint64_t f, double out[16]) __attribute__((weak));
extern "C" std::uint64_t vka_gpu_queue_serial(int i) __attribute__((weak));
extern "C" void vka_gpu_extra_line(int who, char* out, std::size_t n) __attribute__((weak));

namespace Eden::Performance {
namespace {

using u64 = std::uint64_t;

u64 MonoNs() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<u64>(t.tv_sec) * 1'000'000'000ull + static_cast<u64>(t.tv_nsec);
}
u64 ThreadCpuNs() {
    timespec t{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) != 0) return 0;
    return static_cast<u64>(t.tv_sec) * 1'000'000'000ull + static_cast<u64>(t.tv_nsec);
}
u64 ProcessCpuNs() {
    timespec t{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t) != 0) return 0;
    return static_cast<u64>(t.tv_sec) * 1'000'000'000ull + static_cast<u64>(t.tv_nsec);
}
int EnvInt(const char* name, int fallback) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != 0 ? std::atoi(v) : fallback;
}

// ---- Thread groups ----
enum Group { G_GUEST, G_REPLAY, G_ENC, G_PAR, G_COMPILE, G_NVN, G_UPLOAD, G_TEXWARM, G_MEMORY, G_AUDIO, G_VIDEO,
             G_GPU, G_HLE, G_DIAG, G_OTHER, G_N };
constexpr const char* kGroupName[G_N] = {"guest", "replay", "encoder", "workers", "compile", "nvn-direct", "upload",
                                         "texwarm", "memory", "audio", "video", "gpu", "hle", "diag", "other"};
bool Starts(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }
Group Classify(std::string_view n) {
    if (Starts(n, "CPUCore_") || n == "CPUThread") return G_GUEST;
    // the replay thread, its submit and completion threads
    if (n == "vk-replay" || n == "vk-submit" || n == "vk-complete") return G_REPLAY;
    if (n == "vk-enc") return G_ENC;
    if (Starts(n, "vk-par")) return G_PAR;  // DM_VK_PAR recording workers
    // shader-ahead, libraries, pipelines (async, optimizer, prewarm, probe), the pipeline cache, the recompiler's disk
    // writer; Eglantine's own shader threads; the JIT's list precompiler
    if (Starts(n, "vk-sha") || Starts(n, "vk-lib") || Starts(n, "vk-pso") || n == "vk-specbig" || n == "vk-prewarm" || Starts(n, "vk-pc") ||
        n == "vk-rcwrite" || Starts(n, "VkShader") || Starts(n, "VkPipeline") || Starts(n, "Shader") ||
        n == "NVNPrecache" || n == "JitList")
        return G_COMPILE;
    if (n == "nvn-direct") return G_NVN;  // the library's threads before they name themselves (or never do: speculative translation)
    if (n == "vk-upload" || n == "vk-bview" || n == "vk-imem" || n == "vk-scratch" || Starts(n, "Texture"))
        return G_UPLOAD;
    if (n == "vk-texwarm") return G_TEXWARM;
    if (Starts(n, "cram-") || n == "ZeroTrim") return G_MEMORY;  // the guest memory service's scanner and keeper (labels)
    if (Starts(n, "Audio") || Starts(n, "audio") || Starts(n, "DSP_") || n == "NullSinkStream") return G_AUDIO;
    if (Starts(n, "nx2:vdec") || Starts(n, "nvdec") || Starts(n, "vdec")) return G_VIDEO;
    if (Starts(n, "GPU") || Starts(n, "Vulkan") || n == "VSyncThread" || n == "nvn-watch") return G_GPU;
    if (Starts(n, "dm-") || n == "dm signals" || n == "vk-stallwd" || n == "vk-hang" || n == "vk-shot" ||
        n == "vk-shutdown" || n == "LogFlush" || n == "cpu-seconds")
        return G_DIAG;
    if (n.find(':') != std::string_view::npos || n == "nvservices" || n == "FS" || n == "ldn" || n == "vi" ||
        Starts(n, "bsdsocket") || n == "TimeWorker" || n == "HostTiming" || Starts(n, "KWorker") ||
        n == "EmuControlThread")
        return G_HLE;
    return G_OTHER;
}

// ---- Names by thread ID, as the threads named themselves (RegisterWorker) or were labelled ----
std::mutex names_mutex;
std::unordered_map<int, std::string> names;
std::atomic<unsigned> names_version{0};

// ---- The window request (core/nvn_hook.cpp, at each 600-present report) ----
std::atomic<unsigned> window_asked{0};
std::atomic<u64> window_speed_bits{0};
std::atomic<bool> started{false};

// ---- Sums ----
constexpr int kCpus = 64;
struct Sums {
    u64 wall_ns = 0;
    u64 cpu_ns[G_N] = {}, wait_ns[G_N] = {}, lock_ns[G_N] = {};
    u64 busy_ns[kCpus] = {}, queued_ns[kCpus] = {};
    u64 game_ns = 0, frames = 0;
    double clock_min = 0, clock_sum = 0;
    unsigned clock_n = 0;
    double gpu_ms = 0, gpu_max = 0;
    unsigned gpu_n = 0;
    double det[16] = {};  // vka_gpu_detail summed over det_n frames
    unsigned det_n = 0;
    // (EglantinePS5) the frames whose GPU busy time was over 16.7 ms: how many, their time, and their split by pass group (det[0..5]) over heavy_det_n of them
    unsigned heavy_n = 0, heavy_det_n = 0;
    double heavy_ms = 0, heavy_det[6] = {};
    u64 sampler_cpu_ns = 0, read_ns = 0, reads = 0;
    void Clear() { *this = Sums{}; }
};
struct Thread {
    std::string name;
    Group group = G_OTHER;
    u64 last_us = 0;
    unsigned seen = 0, named_version = ~0u;
    u64 sec_cpu = 0, sec_wait = 0, win_cpu = 0, win_wait = 0;
    int pri_level = -1, pri_class = -1;
};

// The CPU's clock: 64,000 dependent adds (one a cycle) against the TSC, the shortest of three; GHz given the TSC's rate
u64 ChainTicks() {
    u64 best = ~0ull;
    for (int k = 0; k < 3; ++k) {
        u64 x = 0;
        unsigned n = 1000;
        _mm_lfence();
        const u64 t0 = __rdtsc();
        _mm_lfence();
        asm volatile("1:\n\t"
                     ".rept 64\n\t"
                     "addq $1, %0\n\t"
                     ".endr\n\t"
                     "decl %1\n\t"
                     "jnz 1b\n\t"
                     : "+r"(x), "+r"(n)
                     :
                     : "cc");
        _mm_lfence();
        const u64 t1 = __rdtsc();
        if (t1 - t0 < best) best = t1 - t0;
    }
    return best;
}

std::string Body(const Sums& s, const std::unordered_map<int, Thread>& threads, bool window, const char* extra = nullptr) {
    const double wall = s.wall_ns > 0 ? static_cast<double>(s.wall_ns) : 1.0;
    char b[256];
    std::string o;
    for (int g = 0; g < G_N; ++g) {
        if (s.cpu_ns[g] < 500'000 && s.wait_ns[g] < 500'000) continue;
        std::snprintf(b, sizeof b, "%s%s %.2f (%.2f", o.empty() ? "" : ", ", kGroupName[g], s.cpu_ns[g] / wall,
                      s.wait_ns[g] / 1e9);
        o += b;
        if (window && s.lock_ns[g] >= 1'000'000) {
            std::snprintf(b, sizeof b, "; kernel locks %.2f", s.lock_ns[g] / 1e9);
            o += b;
        }
        o += ")";
    }
    // the busiest guest core, the busiest threads
    const Thread* core = nullptr;
    std::vector<const Thread*> top;
    for (const auto& [tid, t] : threads) {
        const u64 c = window ? t.win_cpu : t.sec_cpu;
        if (t.group == G_GUEST && (core == nullptr || c > (window ? core->win_cpu : core->sec_cpu))) core = &t;
        if (c >= 1'000'000 || (window ? t.win_wait : t.sec_wait) >= 1'000'000) top.push_back(&t);
    }
    if (core != nullptr) {
        std::snprintf(b, sizeof b, "; busiest guest core %s %.2f (%.2f)", core->name.c_str(),
                      (window ? core->win_cpu : core->sec_cpu) / wall, (window ? core->win_wait : core->sec_wait) / 1e9);
        o += b;
    }
    std::sort(top.begin(), top.end(), [window](const Thread* a, const Thread* b2) {
        return (window ? a->win_cpu + a->win_wait : a->sec_cpu + a->sec_wait) >
               (window ? b2->win_cpu + b2->win_wait : b2->sec_cpu + b2->sec_wait);
    });
    if (!top.empty()) o += "; busiest threads:";
    for (size_t i = 0; i < top.size() && i < 8; ++i) {
        std::snprintf(b, sizeof b, "%s '%s' %.2f (%.2f)", i ? "," : "", top[i]->name.c_str(),
                      (window ? top[i]->win_cpu : top[i]->sec_cpu) / wall,
                      (window ? top[i]->win_wait : top[i]->sec_wait) / 1e9);
        o += b;
    }
    bool any = false;
    for (int c = 0; c < kCpus; ++c) {
        const double busy = 100.0 * s.busy_ns[c] / wall, queued = s.queued_ns[c] / wall;
        if (busy < 1.0 && queued < 0.01) continue;
        std::snprintf(b, sizeof b, "%s %d %.0f", any ? "," : "; CPUs busy % (+ runnable waiting, last ran there):", c, busy);
        o += b;
        if (queued >= 0.01) {
            std::snprintf(b, sizeof b, " +%.2f", queued);
            o += b;
        }
        any = true;
    }
    if (s.clock_n) {
        std::snprintf(b, sizeof b, "; clock %.2f GHz (lowest %.2f)", s.clock_sum / s.clock_n, s.clock_min);
        o += b;
    }
    if (s.gpu_n) {
        std::snprintf(b, sizeof b, "; GPU busy %.1f ms a frame (max %.1f, %u frames, %.0f%% of the time)",
                      s.gpu_ms / s.gpu_n, s.gpu_max, s.gpu_n, 100.0 * s.gpu_ms * 1e6 / wall);
        o += b;
    }
    static constexpr const char* kPass[6] = {"outside passes", ">=3000 wide", ">=1600", ">=800", ">=400", "smaller"};
    if (s.gpu_n) {  // (EglantinePS5) the frames over 16.7 ms of GPU time, and in them, ms a frame by pass group (what made them heavy)
        std::snprintf(b, sizeof b, "; GPU frames over 16.7 ms %u (%.1f ms each)", s.heavy_n, s.heavy_n ? s.heavy_ms / s.heavy_n : 0.0);
        o += b;
        if (s.heavy_det_n) {
            o += ", by pass group in them:";
            for (int g = 0; g < 6; ++g) {
                std::snprintf(b, sizeof b, "%s %s %.2f", g ? "," : "", kPass[g], s.heavy_det[g] / s.heavy_det_n);
                o += b;
            }
        }
    }
    if (s.det_n) {
        const double n = s.det_n;
        o += "; GPU by pass group, ms a frame (passes):";
        for (int g = 0; g < 6; ++g) {
            std::snprintf(b, sizeof b, g ? ", %s %.2f (%.0f)" : " %s %.2f", kPass[g], s.det[g] / n, s.det[6 + g] / n);
            o += b;
        }
        o += "; by NVN queue:";
        for (int q = 0; q < 4; ++q) {
            if (s.det[12 + q] <= 0) continue;
            const std::uint64_t serial = vka_gpu_queue_serial ? vka_gpu_queue_serial(q) : 0;
            if (q < 3) std::snprintf(b, sizeof b, " %llu %.2f", static_cast<unsigned long long>(serial), s.det[12 + q] / n);
            else std::snprintf(b, sizeof b, " others %.2f", s.det[12 + q] / n);
            o += b;
        }
    }
    if (extra != nullptr && *extra) {
        o += "; ";
        o += extra;
    }
    return o;
}

// The threads the last reading did not have, with the names they gave themselves (CpuSecondsNote): a name was kept for every thread
// ever started, and a later thread the system gives the same ID, with no name of its own, had it.
void ForgetGone(std::unordered_map<int, Thread>& threads, unsigned tick) {
    for (auto it = threads.begin(); it != threads.end();) {
        if (it->second.seen == tick) {
            ++it;
            continue;
        }
        {
            std::lock_guard lock{names_mutex};
            names.erase(it->first);
        }
        it = threads.erase(it);
    }
}

void SamplerMain() {
    Common::SetCurrentThreadName("cpu-seconds");  // (RegisterWorker: placed on the shared CPUs)
    {
        const int prio = EnvInt("EDEN_CPU_SECONDS_PRIO", 600);  // the console's scale: 256 highest, 767 lowest; 700 the default
        int policy = 0;
        sched_param param{};
        if (prio > 0 && pthread_getschedparam(pthread_self(), &policy, &param) == 0) {
            param.sched_priority = prio;
            const int r = pthread_setschedparam(pthread_self(), policy, &param);
            std::fprintf(stderr, "EDEN_CPU_SECONDS sampler priority %d policy %d (set: %d)\n", prio, policy, r);
        }
    }
    const int pid = getpid(), self = pthread_getthreadid_np();
    std::vector<char> buffer;
    std::unordered_map<int, Thread> threads;
    threads.reserve(1024);
    Sums sec, win;
    bool readable = true, checked = false, old_cpu_field = false, have_cpu_field = true;
    unsigned tick = 0, lines = 0, windows = 0, seen_window = window_asked.load();
    u64 prev = MonoNs(), sec_start = prev, win_start = prev;
    u64 sec_tsc = __rdtsc(), sec_game = Core::g_nx2_game_time_ns.load(std::memory_order_relaxed);
    u64 sec_frame = vka_frame ? vka_frame() : 0, gpu_next = sec_frame;
    u64 sampler_cpu = ThreadCpuNs(), process_cpu = ProcessCpuNs(), sec_process = process_cpu;
    double tsc_hz = 0;
    for (;;) {
        const int period_ms = std::clamp(EnvInt("EDEN_CPU_SECONDS_MS", 10), 1, 1000);
        timespec pause{0, static_cast<long>(period_ms) * 1'000'000l};
        nanosleep(&pause, nullptr);
        // (read each time: off now and then on again is allowed; Settings > Diagnostics > Logs off, logs_switch.h: off)
        if (EnvInt("EDEN_CPU_SECONDS", 2) == 0 || !Eden::Logs::On()) {
            prev = sec_start = win_start = MonoNs();
            threads.clear();
            sec.Clear();
            win.Clear();
            continue;
        }
        ++tick;
        const u64 now = MonoNs(), dt = now - prev;
        prev = now;
        // One reading of every thread of the process
        if (readable) {
            int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID | KERN_PROC_INC_THREAD, pid};
            size_t length = buffer.size();
            const u64 r0 = MonoNs();
            int r = buffer.empty() ? -1 : sysctl(mib, 4, buffer.data(), &length, nullptr, 0);
            int err = r != 0 ? errno : 0;
            if (r != 0 && (buffer.empty() || err == ENOMEM)) {
                length = 0;
                r = sysctl(mib, 4, nullptr, &length, nullptr, 0);
                err = r != 0 ? errno : 0;
                if (r == 0 && length > 0) {
                    buffer.resize(length + length / 2 + 64 * sizeof(kinfo_proc));
                    length = buffer.size();
                    r = sysctl(mib, 4, buffer.data(), &length, nullptr, 0);
                    err = r != 0 ? errno : 0;
                }
            }
            const u64 r1 = MonoNs();
            sec.read_ns += r1 - r0;
            win.read_ns += r1 - r0;
            ++sec.reads;
            ++win.reads;
            if (r != 0 || length < sizeof(int)) {
                LOG_INFO(Service, "cpu seconds: sysctl kern.proc.pid.{} (threads) refused: {} ({}); only the process's CPU time "
                         "is counted", pid, err, std::strerror(err));
                readable = false;
            } else {
                const unsigned version = names_version.load(std::memory_order_acquire);
                std::unique_lock names_lock{names_mutex, std::defer_lock};
                size_t at = 0;
                int count = 0, stride = 0;
                while (at + sizeof(int) <= length) {
                    const auto* kp = reinterpret_cast<const kinfo_proc*>(buffer.data() + at);
                    stride = kp->ki_structsize;
                    if (stride < static_cast<int>(sizeof(kinfo_proc)) || at + static_cast<size_t>(stride) > length) break;
                    at += static_cast<size_t>(stride);
                    ++count;
                    const int tid = kp->ki_tid;
                    const u64 runtime_us = kp->ki_runtime;
                    int cpu = old_cpu_field ? (kp->ki_oncpu_old == 255 ? -1 : kp->ki_oncpu_old) : kp->ki_oncpu;
                    int last = old_cpu_field ? kp->ki_lastcpu_old : kp->ki_lastcpu;
                    if (!checked && tid == self) {
                        // This thread is running as it reads itself: its CPU field says which layout holds the CPU
                        const u64 own = ThreadCpuNs();
                        if (kp->ki_oncpu >= 0 && kp->ki_oncpu < kCpus) {
                            old_cpu_field = false;
                        } else if (kp->ki_oncpu_old < kCpus) {
                            old_cpu_field = true;
                            cpu = kp->ki_oncpu_old;
                            last = kp->ki_lastcpu_old;
                        } else {
                            have_cpu_field = false;
                        }
                        LOG_INFO(Service, "cpu seconds: sysctl kern.proc.pid reads the threads (entry {} bytes, ours {}): this "
                                 "thread {} ran {:.1f} ms by it, {:.1f} ms by its own clock; on CPU {} ({} field), kernel "
                                 "priority {} class {}; sampling every {} ms (EDEN_CPU_SECONDS_MS), lines below {}% speed "
                                 "(EDEN_CPU_SECONDS_BELOW; EDEN_CPU_SECONDS=1 every second, 0 off)",
                                 stride, sizeof(kinfo_proc), tid, runtime_us / 1000.0, own / 1e6,
                                 have_cpu_field ? cpu : -1, !have_cpu_field ? "no usable" : old_cpu_field ? "legacy" : "int",
                                 static_cast<int>(kp->ki_pri.pri_level), static_cast<int>(kp->ki_pri.pri_class), period_ms,
                                 EnvInt("EDEN_CPU_SECONDS_BELOW", 98));
                        checked = true;
                    }
                    auto [it, fresh] = threads.try_emplace(tid);
                    Thread& t = it->second;
                    if (fresh || t.named_version != version) {
                        // The name the thread gave itself (the kernel keeps 19 characters of it, or none)
                        if (!names_lock.owns_lock()) names_lock.lock();
                        const auto n = names.find(tid);
                        if (n != names.end()) {
                            t.name = n->second;
                        } else {
                            char kname[TDNAMLEN + 1 + sizeof kp->ki_moretdname] = {};
                            std::snprintf(kname, sizeof kname, "%.*s%.*s", TDNAMLEN, kp->ki_tdname,
                                          static_cast<int>(sizeof kp->ki_moretdname), kp->ki_moretdname);
                            t.name = kname[0] ? std::string{kname} : "tid " + std::to_string(tid);
                        }
                        t.group = Classify(t.name);
                        t.named_version = version;
                    }
                    t.pri_level = kp->ki_pri.pri_level;
                    t.pri_class = kp->ki_pri.pri_class;
                    if (!fresh && runtime_us >= t.last_us) {
                        const u64 d = (runtime_us - t.last_us) * 1000;
                        t.sec_cpu += d;
                        t.win_cpu += d;
                        sec.cpu_ns[t.group] += d;
                        win.cpu_ns[t.group] += d;
                    }
                    t.last_us = runtime_us;
                    t.seen = tick;
                    if (have_cpu_field) {
                        if (kp->ki_stat == SRUN && cpu < 0) {  // runnable, on no CPU: waiting in a run queue
                            t.sec_wait += dt;
                            t.win_wait += dt;
                            sec.wait_ns[t.group] += dt;
                            win.wait_ns[t.group] += dt;
                            if (last >= 0 && last < kCpus) {
                                sec.queued_ns[last] += dt;
                                win.queued_ns[last] += dt;
                            }
                        } else if (cpu >= 0 && cpu < kCpus) {
                            sec.busy_ns[cpu] += dt;
                            win.busy_ns[cpu] += dt;
                        }
                    }
                    if (kp->ki_stat == SLOCK) {  // blocked on a kernel lock
                        sec.lock_ns[t.group] += dt;
                        win.lock_ns[t.group] += dt;
                    }
                }
                if (!checked && count > 0) {
                    LOG_INFO(Service, "cpu seconds: this thread ({}) is not among the {} entries sysctl kern.proc.pid gave: the CPU "
                             "fields are taken as the int ones, unchecked", self, count);
                    checked = true;
                }
                if (count == 0) {
                    LOG_INFO(Service, "cpu seconds: sysctl kern.proc.pid gave {} bytes and no thread entry (entry size {}, ours {}): "
                             "only the process's CPU time is counted", length, stride, sizeof(kinfo_proc));
                    readable = false;
                }
                if (names_lock.owns_lock()) names_lock.unlock();  // (ForgetGone takes it)
                ForgetGone(threads, tick);
            }
        }
        // The GPU's busy time of the frames whose timestamps are in (the ring holds 64 frames)
        if (vka_frame && mtl_gpu_ms && tick % 10 == 0) {
            const u64 f = vka_frame();
            if (f > gpu_next + 60) gpu_next = f - 60;
            while (gpu_next + 2 < f) {
                const double ms = mtl_gpu_ms(gpu_next);
                if (ms < 0 && f - gpu_next < 24) break;  // not in yet
                if (ms >= 0) {
                    double d[16];
                    const bool det = vka_gpu_detail != nullptr && vka_gpu_detail(gpu_next, d) != 0;
                    for (Sums* s : {&sec, &win}) {
                        s->gpu_ms += ms;
                        s->gpu_max = std::max(s->gpu_max, ms);
                        ++s->gpu_n;
                        if (det) {
                            for (int i = 0; i < 16; ++i) s->det[i] += d[i];
                            ++s->det_n;
                        }
                        if (ms > 16.67) {  // (EglantinePS5: a frame the GPU alone kept past a 60 Hz period)
                            ++s->heavy_n;
                            s->heavy_ms += ms;
                            if (det) {
                                for (int i = 0; i < 6; ++i) s->heavy_det[i] += d[i];
                                ++s->heavy_det_n;
                            }
                        }
                    }
                }
                ++gpu_next;
            }
        }
        // A 600-present window ended: its line
        const unsigned asked = window_asked.load(std::memory_order_acquire);
        if (asked != seen_window) {
            seen_window = asked;
            ++windows;
            win.wall_ns = now - win_start;
            const u64 sc = ThreadCpuNs();
            win.sampler_cpu_ns += sc - sampler_cpu;  // (the sampler's own cost so far in the window; the second's carries on)
            char wextra[2048] = {};
            if (vka_gpu_extra_line) vka_gpu_extra_line(1, wextra, sizeof wextra);
            u64 bits = window_speed_bits.load(std::memory_order_relaxed);
            double speed = 0;
            std::memcpy(&speed, &bits, sizeof speed);
            if (readable) {
                LOG_INFO(Service, "cpu by group, cores used (run-queue wait s) (last 600 presents, {:.1f} s, speed {:.1f}%): {}; "
                         "sampler {:.2f} ms a second ({} readings, {:.0f} us each)",
                         win.wall_ns / 1e9, speed, Body(win, threads, true, wextra), win.sampler_cpu_ns / 1e6 / (win.wall_ns / 1e9),
                         win.reads, win.reads ? win.read_ns / 1e3 / win.reads : 0.0);
            } else {
                const u64 pc = ProcessCpuNs();
                LOG_INFO(Service, "cpu by group (last 600 presents, {:.1f} s, speed {:.1f}%): the process {:.2f} cores{}",
                         win.wall_ns / 1e9, speed, (pc - process_cpu) / static_cast<double>(win.wall_ns),
                         Body(win, threads, true, wextra));
            }
            if (readable && (windows == 1 || windows % 30 == 0)) {
                // The kernel's priority levels by group (lower runs first; the console's 256-767 thread priorities map onto them)
                int lo[G_N], hi[G_N], cls[G_N];
                std::fill(lo, lo + G_N, 1000);
                std::fill(hi, hi + G_N, -1);
                std::fill(cls, cls + G_N, -1);
                for (const auto& [tid, t] : threads) {
                    lo[t.group] = std::min(lo[t.group], t.pri_level);
                    hi[t.group] = std::max(hi[t.group], t.pri_level);
                    cls[t.group] = t.pri_class;
                }
                std::string o;
                char b[96];
                for (int g = 0; g < G_N; ++g) {
                    if (hi[g] < 0) continue;
                    if (lo[g] == hi[g]) std::snprintf(b, sizeof b, "%s%s %d", o.empty() ? "" : ", ", kGroupName[g], lo[g]);
                    else std::snprintf(b, sizeof b, "%s%s %d-%d", o.empty() ? "" : ", ", kGroupName[g], lo[g], hi[g]);
                    o += b;
                    // (rtprio.h: 1 interrupt thread, 2 realtime, 3 timeshare, 4 idle)
                    static constexpr const char* kClass[] = {"?", "ithd", "realtime", "timeshare", "idle"};
                    std::snprintf(b, sizeof b, " %s", cls[g] >= 1 && cls[g] <= 4 ? kClass[cls[g]] : "?");
                    o += b;
                }
                LOG_INFO(Service, "cpu seconds: kernel priority levels by group now (lower runs first): {}", o);
            }
            for (auto& [tid, t] : threads) t.win_cpu = t.win_wait = 0;
            win.Clear();
            win_start = now;
            sampler_cpu = sc;
            process_cpu = ProcessCpuNs();
        }
        // A second ended
        if (now - sec_start >= 1'000'000'000ull) {
            const u64 tsc = __rdtsc();
            const double secs = (now - sec_start) / 1e9;
            const double hz = (tsc - sec_tsc) / secs;
            tsc_hz = tsc_hz == 0 ? hz : tsc_hz * 0.9 + hz * 0.1;
            sec_tsc = tsc;
            const double ghz = 64000.0 / (static_cast<double>(ChainTicks()) / tsc_hz) / 1e9;
            for (Sums* s : {&sec, &win}) {
                s->clock_min = s->clock_n ? std::min(s->clock_min, ghz) : ghz;
                s->clock_sum += ghz;
                ++s->clock_n;
            }
            const u64 game = Core::g_nx2_game_time_ns.load(std::memory_order_relaxed);
            const u64 frame = vka_frame ? vka_frame() : 0;
            sec.wall_ns = now - sec_start;
            const double speed = 100.0 * static_cast<double>(game - sec_game) / static_cast<double>(sec.wall_ns);
            char sextra[2048] = {};
            if (vka_gpu_extra_line) vka_gpu_extra_line(0, sextra, sizeof sextra);  // (every second: its counts are the second's)
            const int every = EnvInt("EDEN_CPU_SECONDS", 2);
            const bool slow = game != sec_game && speed < EnvInt("EDEN_CPU_SECONDS_BELOW", 98);
            if ((every == 1 || slow) && lines < static_cast<unsigned>(EnvInt("EDEN_CPU_SECONDS_MAX", 400))) {
                ++lines;
                if (readable) {
                    LOG_INFO(Service, "cpu second: speed {:.0f}% ({} frames), cores used (run-queue wait s): {}{}", speed,
                             frame - sec_frame, Body(sec, threads, false, sextra),
                             lines == static_cast<unsigned>(EnvInt("EDEN_CPU_SECONDS_MAX", 400))
                                 ? " (the last such line of this run: EDEN_CPU_SECONDS_MAX)" : "");
                } else {
                    const u64 pc = ProcessCpuNs();
                    LOG_INFO(Service, "cpu second: speed {:.0f}% ({} frames), the process {:.2f} cores{}", speed,
                             frame - sec_frame, (pc - sec_process) / static_cast<double>(sec.wall_ns),
                             Body(sec, threads, false, sextra));
                }
            }
            for (auto& [tid, t] : threads) t.sec_cpu = t.sec_wait = 0;
            sec.Clear();
            sec_process = ProcessCpuNs();
            sec_start = now;
            sec_game = game;
            sec_frame = frame;
        }
    }
}

} // namespace

void CpuSecondsNote(const char* name) {
    if (name == nullptr) return;
    const int tid = pthread_getthreadid_np();
    {
        std::lock_guard lock{names_mutex};
        names[tid] = name;
    }
    names_version.fetch_add(1, std::memory_order_release);
    // EDEN_PS5_LOW_NAMES=<name,...> (default none): those threads at EDEN_PS5_LOW_PRIO (767, the console's lowest; the default
    // threads run at 700, and threads of one priority are not time-sliced here). An experiment: a thread set low here is not
    // one the frame path's waits raise (nvn_direct_ps5_boost knows only the threads that asked for a nice value), so a
    // thread whose work the frame or a guest core waits for, or which holds a lock they take, must not be listed.
    if (const char* low = std::getenv("EDEN_PS5_LOW_NAMES"); low != nullptr && *low != 0) {
        std::string_view left{low};
        bool listed = false;
        while (!left.empty() && !listed) {
            const size_t comma = left.find(',');
            listed = left.substr(0, comma) == std::string_view{name};
            left = comma == std::string_view::npos ? std::string_view{} : left.substr(comma + 1);
        }
        if (listed) {
            const int prio = EnvInt("EDEN_PS5_LOW_PRIO", 767);
            int policy = 0;
            sched_param param{};
            int r = pthread_getschedparam(pthread_self(), &policy, &param);
            const int was = param.sched_priority;
            if (r == 0) {
                param.sched_priority = prio;
                r = pthread_setschedparam(pthread_self(), policy, &param);
            }
            std::fprintf(stderr, "EDEN_PS5_LOW name=%s tid=%d priority %d -> %d (policy %d, set: %d)\n", name, tid, was, prio,
                         policy, r);
        }
    }
    // The sampler starts with the first guest core (the game's env.txt is read by then)
    if (std::strcmp(name, "CPUCore_0") == 0 && EnvInt("EDEN_CPU_SECONDS", 2) != 0 && Eden::Logs::On() &&
        !started.exchange(true))
        std::thread(SamplerMain).detach();
}

} // namespace Eden::Performance

// A thread that does not name itself (the guest memory service's scanner and keeper: src/guest_memory_service.inc) is
// labelled for the sampler only (no placement), and EDEN_PS5_LOW_NAMES applies to the label
extern "C" void eden_cpu_seconds_label(const char* name) {
    Eden::Performance::CpuSecondsNote(name);
}
// The 600-present report (core/nvn_hook.cpp): the sampler prints the window's line at its next reading
extern "C" void eden_cpu_seconds_window(double speed_pct) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &speed_pct, sizeof bits);
    Eden::Performance::window_speed_bits.store(bits, std::memory_order_relaxed);
    Eden::Performance::window_asked.fetch_add(1, std::memory_order_release);
}
