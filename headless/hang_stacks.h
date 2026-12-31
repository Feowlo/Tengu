// SPDX-License-Identifier: GPL-3.0-or-later
// EDEN_HANG_STACKS (on; =0 turns it off): where are the threads when the game hangs? Every thread that
// names itself (the SetCurrentThreadName hook) is noted with its stack. A watchdog follows a
// heartbeat (Eden::Performance::RefreshFreeMemory, which the GPU thread's work calls several times
// a second); when it has not moved for 8 s, each noted thread is sent SIGUSR1, whose handler notes
// the thread's rip and rsp, and the stack from rsp up (64 KiB, or the top 64 KiB of the stack when
// the handler did not run) is scanned for values in the app's code. stderr.log gets one line per
// thread, EDEN_HANG_STACK <name> rip=<offset> <offsets>, offsets from the code's start as in a
// crash report, nearest call first; tools/symbolize-hang.py names them. Reported once, then again
// after 60 s if the hang lasts. The watch pauses once a game stopped (Pause: the launcher has no
// heartbeat) until the next beat, and skips threads that ended: their stacks are gone (reading
// one made a crash report after every game left from the touch pad menu).
#pragma once
#if defined(PS5_NATIVE) || defined(__linux__)
#include <pthread.h>
#if defined(PS5_NATIVE)
#include <pthread_np.h>
#include <unistd.h>
#include <sys/cpuset.h>
#include <sys/param.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>

// The app's code, from the console link (tools/unwind.ld); weak: host tests link without it.
extern const char __eden_text_start[] __attribute__((weak));
extern const char __eden_text_end[] __attribute__((weak));

// (EglantinePS5) The heap's two locks (headless/heap_arenas.inc): holder, ms held, waiters; the growth lock's holder, ms.
extern "C" void eden_heap_lock_state(unsigned long long out[6]) __attribute__((weak));
// (EglantinePS5) What the guest memory service, the store's writer and the pool's locks are at (src/guest_memory_service.inc). Takes no lock.
extern "C" void eden_memory_waits(char* out, std::size_t size) noexcept __attribute__((weak));
// A wait of 200 ms or more for an arena's or space's lock (the same file); the holder of that lock now.
extern "C" int eden_heap_stuck_take(unsigned long long out[5]) __attribute__((weak));
extern "C" unsigned long long eden_heap_stuck_holder(unsigned long long space, unsigned long long number) __attribute__((weak));
// The driver's last memory event and its age (headless/performance.cpp).
extern "C" void eden_gpu_mem_last(char* out, std::size_t size) __attribute__((weak));
// A line in the kernel's log, which waits for no file (as in vka_perf.c).
extern "C" void eden_kernel_note(const char* line) __attribute__((weak));

namespace Eden::HangStacks {
struct Slot {
    pthread_t thread{};
    char name[32]{};
    std::uintptr_t low{}, high{};
    std::atomic<std::uintptr_t> rip{0}, rsp{0};
    std::atomic<bool> taken{false};
    /// Set while the thread runs: cleared as it ends, before its stack is freed.
    std::atomic<bool> alive{false};
    // EDEN_PS5_SAMPLE: SampleWords words a sample (microseconds, rip, in-code stack values).
    std::atomic<std::uintptr_t*> samples{nullptr};
    std::atomic<unsigned> sample_count{0};
    // EDEN_PS5_BALANCER: the balancer asks (cpu_request) and the thread answers from its signal
    // handler with its own CPU time (only a thread can read its own clock on the console), and
    // moves itself to want_mask when that differs from what it applied last.
    std::atomic<bool> cpu_request{false};
    std::atomic<unsigned long long> cpu_us{0};
    std::atomic<unsigned> cpu_seq{0};
    std::atomic<unsigned long long> want_mask{0};
    unsigned long long applied_mask{0}; // the thread's own, in its handler
};
inline constexpr unsigned SampleWords = 14, SampleCap = 16000;
// The samples a thread keeps (EDEN_PS5_SAMPLE_CAP, default SampleCap: 32 s at one every 2 ms; set before the first is taken).
inline std::atomic<unsigned> sample_cap{SampleCap};
inline Slot slots[256];
inline int extra_slot = -1; // (EglantinePS5) the slot of a heap lock's unnamed holder, for one report (ReportHeapLocks)
inline std::atomic<unsigned> slot_count{0};
inline std::atomic<unsigned long long> heartbeat{0};
inline std::atomic<bool> paused{false};

inline bool Enabled() {
    static const bool enabled = [] {
        // On unless EDEN_HANG_STACKS=0: a freeze that ends with the system closing the app leaves
        // no crash report, and these lines are then all there is to say where it stopped.
        const char* value = std::getenv("EDEN_HANG_STACKS");
        return value == nullptr || value[0] != '0' || std::getenv("EDEN_PS5_SAMPLE") != nullptr;
    }();
    return enabled;
}

inline void Beat() {
    heartbeat.fetch_add(1, std::memory_order_relaxed);
    if (paused.load(std::memory_order_relaxed)) paused.store(false, std::memory_order_relaxed);
}

/// The game stopped: no heartbeat is due until the next one starts (its first beat resumes).
inline void Pause() { paused.store(true, std::memory_order_relaxed); }

inline void OnSignal(int, siginfo_t*, void* context) {
    const pthread_t self = pthread_self();
    const unsigned count = slot_count.load(std::memory_order_acquire);
    for (unsigned i = 0; i < count; ++i) {
        if (!slots[i].alive.load(std::memory_order_acquire) || !pthread_equal(slots[i].thread, self)) continue;
        if (slots[i].cpu_request.exchange(false, std::memory_order_acq_rel)) {
            timespec cpu{};
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
            slots[i].cpu_us.store(std::uint64_t(cpu.tv_sec) * 1000000u + std::uint64_t(cpu.tv_nsec) / 1000u,
                                  std::memory_order_release);
#if defined(PS5_NATIVE)
            const unsigned long long want = slots[i].want_mask.load(std::memory_order_acquire);
            if (want != 0 && want != slots[i].applied_mask) {
                cpuset_t mask;
                CPU_ZERO(&mask);
                for (unsigned cpu_index = 0; cpu_index < 64; ++cpu_index)
                    if (want & (1ULL << cpu_index)) CPU_SET(cpu_index, &mask);
                if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 8, &mask) == 0) slots[i].applied_mask = want;
            }
#endif
            slots[i].cpu_seq.fetch_add(1, std::memory_order_release);
            return;
        }
        const auto* bytes = static_cast<const unsigned char*>(context);
        std::uintptr_t rip = 0, rsp = 0;
#if defined(PS5_NATIVE)
        // The console's context: rip at 0xe0, rsp at 0xf8 (headless/crash_report.cpp).
        std::memcpy(&rip, bytes + 0xe0, sizeof(rip));
        std::memcpy(&rsp, bytes + 0xf8, sizeof(rsp));
#else
        (void)bytes;
        rsp = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
#endif
        if (std::uintptr_t* const samples = slots[i].samples.load(std::memory_order_acquire)) {
            const unsigned n = slots[i].sample_count.load(std::memory_order_relaxed);
            if (n < sample_cap.load(std::memory_order_relaxed)) {
                std::uintptr_t* const out = samples + std::size_t{n} * SampleWords;
                timespec now{};
                clock_gettime(CLOCK_MONOTONIC, &now);
                out[0] = std::uintptr_t(now.tv_sec) * 1000000u + std::uintptr_t(now.tv_nsec) / 1000u;
                out[1] = rip;
                const auto code = reinterpret_cast<std::uintptr_t>(__eden_text_start);
                const auto code_end = reinterpret_cast<std::uintptr_t>(__eden_text_end);
                unsigned found = 2;
                std::uintptr_t at = rsp & ~std::uintptr_t{7};
                const std::uintptr_t to = at + 8192 < slots[i].high ? at + 8192 : slots[i].high;
                // The last word: the thread's own CPU time in microseconds (only the thread itself
                // can read its clock on the console), for how busy it was between samples.
                for (; at >= slots[i].low && at + 8 <= to && found < SampleWords - 1; at += 8) {
                    const std::uintptr_t value = *reinterpret_cast<const std::uintptr_t*>(at);
                    if (value > code && value < code_end) out[found++] = value;
                }
                while (found < SampleWords - 1) out[found++] = 0;
                timespec cpu{};
                clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
                out[SampleWords - 1] = std::uintptr_t(cpu.tv_sec) * 1000000u + std::uintptr_t(cpu.tv_nsec) / 1000u;
                slots[i].sample_count.store(n + 1, std::memory_order_release);
            }
            return;
        }
        slots[i].rip.store(rip, std::memory_order_relaxed);
        slots[i].rsp.store(rsp, std::memory_order_relaxed);
        slots[i].taken.store(true, std::memory_order_release);
        return;
    }
}

// (EglantinePS5) Who holds the heap's locks, by name, and for how long. A holder that never named itself gets a slot for the
// report, so its stack is listed with the others (its stack's bounds are not known: read from its rsp, as a fiber's).
inline void ReportHeapLocks() {
    if (&eden_heap_lock_state == nullptr) return;
    unsigned long long locks[6]{};
    eden_heap_lock_state(locks);
    char names[2][40] = {"free", "free"};
    for (int k = 0; k < 2; ++k) {
        const unsigned long long holder = locks[k * 3];
        if (holder == 0) continue;
        std::snprintf(names[k], sizeof(names[k]), "unnamed:%llx", holder);
        const unsigned count = slot_count.load(std::memory_order_acquire);
        bool named = false;
        for (unsigned i = 0; i < count && !named; ++i) {
            if (!slots[i].alive.load(std::memory_order_acquire) || (unsigned long long)slots[i].thread != holder) continue;
            std::snprintf(names[k], sizeof(names[k]), "%s", slots[i].name);
            named = true;
        }
        // (Held for 2 s or more only: a holder of a moment may have ended by the time it is signalled.)
        if (named || locks[k * 3 + 1] < 2000 || count >= sizeof(slots) / sizeof(slots[0])) continue;
        Slot& slot = slots[count];
        slot.low = slot.high = 0;
        slot.rip.store(0, std::memory_order_relaxed);
        slot.rsp.store(0, std::memory_order_relaxed);
        slot.thread = (pthread_t)holder;
        std::snprintf(slot.name, sizeof(slot.name), "heap-lock-holder");
        slot.alive.store(true, std::memory_order_release);
        slot_count.store(count + 1, std::memory_order_release);
        extra_slot = static_cast<int>(count);
    }
    std::fprintf(stderr, "EDEN_HANG_HEAP_LOCKS arenas held_by=%s for_ms=%llu waiters=%llu; growth held_by=%s for_ms=%llu; trims without arenas=%llu\n",
                 names[0], locks[1], locks[2], names[1], locks[4], locks[5]);
}

// The name a thread gave itself, by its pthread_t. False: it is not listed.
inline bool NameOf(unsigned long long thread, char* out, std::size_t size) {
    const unsigned count = slot_count.load(std::memory_order_acquire);
    for (unsigned i = 0; i < count; ++i) {
        if (!slots[i].alive.load(std::memory_order_acquire) || (unsigned long long)slots[i].thread != thread) continue;
        std::snprintf(out, size, "%s", slots[i].name);
        return true;
    }
    return false;
}
// Who holds the packing lock and the pool's locks, who asks for memory and at what, and the swap store's writer.
inline void ReportMemory() {
    if (&eden_memory_waits == nullptr) return;
    static char text[1600];
    eden_memory_waits(text, sizeof(text));
    std::fprintf(stderr, "EDEN_HANG_MEMORY %s\n", text);
}

inline void Report(double seconds, const char* why = "no heartbeat") {
    ReportHeapLocks();
    ReportMemory();
    const auto code = reinterpret_cast<std::uintptr_t>(__eden_text_start);
    const auto code_end = __eden_text_end ? reinterpret_cast<std::uintptr_t>(__eden_text_end) : ~std::uintptr_t{0};
    const unsigned count = slot_count.load(std::memory_order_acquire);
    std::fprintf(stderr, "EDEN_HANG %s for %.1f s; stacks of %u named threads follow\n", why, seconds, count);
    for (unsigned i = 0; i < count; ++i) {
        Slot& slot = slots[i];
        if (!slot.alive.load(std::memory_order_acquire)) continue;
        slot.taken.store(false, std::memory_order_relaxed);
        const bool signalled = pthread_kill(slot.thread, SIGUSR1) == 0;
        for (int wait = 0; signalled && wait < 50 && !slot.taken.load(std::memory_order_acquire); ++wait)
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        const bool taken = slot.taken.load(std::memory_order_acquire);
        if (!slot.alive.load(std::memory_order_acquire)) continue;
        std::uintptr_t from = taken ? slot.rsp.load(std::memory_order_relaxed) : 0;
        // A thread on a stack that is not its own (a guest thread's fiber: the emulated cores
        // while they run the game, its SVCs and the NVN front end) is read from its rsp, through
        // the kernel (a pipe: memory that is not there ends the copy instead of the app). The top
        // of the thread's own stack, scanned before, only ever held the frames it started with.
        static std::uint8_t fiber_copy[128u << 10];
        std::size_t fiber_bytes = 0;
        const bool fiber = taken && from != 0 && (from < slot.low || from >= slot.high);
        if (fiber) {
            static int ends[2] = {-1, -1};
            if (ends[0] < 0 && pipe(ends) != 0) ends[0] = ends[1] = -1;
            from &= ~std::uintptr_t{7};
            while (ends[0] >= 0 && fiber_bytes < sizeof(fiber_copy)) {
                const ssize_t wrote = write(ends[1], reinterpret_cast<const void*>(from + fiber_bytes), 4096);
                if (wrote <= 0) break;
                ssize_t got = 0;
                while (got < wrote) {
                    const ssize_t part = read(ends[0], fiber_copy + fiber_bytes + got, static_cast<std::size_t>(wrote - got));
                    if (part <= 0) break;
                    got += part;
                }
                if (got != wrote) break;
                fiber_bytes += static_cast<std::size_t>(wrote);
                if (wrote != 4096) break;
            }
        } else if (from < slot.low || from >= slot.high) {
            from = slot.high > (64u << 10) ? slot.high - (64u << 10) : slot.low;
        }
        from &= ~std::uintptr_t{7};
        const std::uintptr_t to = from + (64u << 10) < slot.high ? from + (64u << 10) : slot.high;
        const std::uintptr_t rip = slot.rip.load(std::memory_order_relaxed);
        char line[1024];
        int used = std::snprintf(line, sizeof(line), "EDEN_HANG_STACK %s %s rip=%lx:", slot.name,
                                 fiber ? "fiber" : taken ? "regs" : "top",
                                 static_cast<unsigned long>(rip >= code && rip < code_end ? rip - code : rip));
        unsigned found = 0;
        if (fiber) {
            for (std::size_t at = 0; at + 8 <= fiber_bytes && found < 96 && used < int(sizeof(line)) - 20; at += 8) {
                std::uintptr_t value;
                std::memcpy(&value, fiber_copy + at, sizeof(value));
                if (value <= code || value >= code_end) continue;
                used += std::snprintf(line + used, sizeof(line) - used, " %lx", static_cast<unsigned long>(value - code));
                ++found;
            }
        }
        for (std::uintptr_t at = from; !fiber && at + 8 <= to && found < 96 && used < int(sizeof(line)) - 20; at += 8) {
            std::uintptr_t value;
            std::memcpy(&value, reinterpret_cast<const void*>(at), sizeof(value));
            if (value <= code || value >= code_end) continue;
            used += std::snprintf(line + used, sizeof(line) - used, " %lx", static_cast<unsigned long>(value - code));
            ++found;
        }
        std::fprintf(stderr, "%s\n", line);
        if (fiber) {
            // Where the fiber's stack is and how much of it could be read (none: not memory the
            // kernel reads for us), with the first words there as they are.
            std::uintptr_t words[6]{};
            std::memcpy(words, fiber_copy, fiber_bytes < sizeof(words) ? fiber_bytes : sizeof(words));
            std::fprintf(stderr, "EDEN_HANG_FIBER %s rsp=%lx read=%zu words=%lx %lx %lx %lx %lx %lx\n", slot.name,
                         static_cast<unsigned long>(from), fiber_bytes, static_cast<unsigned long>(words[0]),
                         static_cast<unsigned long>(words[1]), static_cast<unsigned long>(words[2]),
                         static_cast<unsigned long>(words[3]), static_cast<unsigned long>(words[4]),
                         static_cast<unsigned long>(words[5]));
        }
    }
    if (extra_slot >= 0) slots[extra_slot].alive.store(false, std::memory_order_release);
    extra_slot = -1;
    std::fflush(stderr);
}

// EDEN_PS5_SAMPLE=<name prefixes, comma separated> (GPUBack,GPU,CPUCore; * for every named
// thread, 96 at most): a sampling profiler.
// From EDEN_PS5_SAMPLE_START seconds after the first named thread (default 80) for
// EDEN_PS5_SAMPLE_SECONDS (default 30), the matching threads get SIGUSR1 every 2 ms; the samples
// go to /data/Tengu/logs/samples.bin (a header line per thread, then its words, code
// addresses as offsets from the code's start). tools/symbolize-samples.py names them.
// Threads that start (or take a matching name) while it samples are taken in too: the named
// threads are looked over again every 100 ms (the renderer's parallel-translation workers,
// vk-par*, start when a race's draws first call for them, after the sampling began). Each thread
// keeps at most EDEN_PS5_SAMPLE_CAP samples (default 16000).
inline void Sample(const char* names) {
    const auto env = [](const char* name, double fallback) {
        const char* value = std::getenv(name);
        return value != nullptr ? std::atof(value) : fallback;
    };
    std::this_thread::sleep_for(std::chrono::duration<double>(env("EDEN_PS5_SAMPLE_START", 80)));
    const double seconds = env("EDEN_PS5_SAMPLE_SECONDS", 30);
    {
        const double cap = env("EDEN_PS5_SAMPLE_CAP", SampleCap);
        sample_cap.store(cap >= 1000 && cap <= 200000 ? unsigned(cap) : SampleCap, std::memory_order_relaxed);
    }
    const unsigned cap = sample_cap.load(std::memory_order_relaxed);
    unsigned picked[96], picks = 0;
    bool taken[sizeof(slots) / sizeof(slots[0])] = {};
    const auto pick_new = [&] {
        const unsigned count = slot_count.load(std::memory_order_acquire);
        for (unsigned i = 0; i < count && picks < 96; ++i) {
            if (taken[i] || !slots[i].alive.load(std::memory_order_acquire)) continue;
            for (const char* at = names; *at != 0;) {
                const char* end = std::strchr(at, ',');
                const std::size_t length = end != nullptr ? std::size_t(end - at) : std::strlen(at);
                if (length != 0 && (at[0] == '*' || std::strncmp(slots[i].name, at, length) == 0)) {
                    taken[i] = true;
                    picked[picks++] = i;
                    slots[i].samples.store(new std::uintptr_t[std::size_t{cap} * SampleWords], std::memory_order_release);
                    break;
                }
                at += length + (end != nullptr ? 1 : 0);
            }
        }
    };
    pick_new();
    const auto stop = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    for (unsigned round = 1; std::chrono::steady_clock::now() < stop; ++round) {
        if (round % 50 == 0) pick_new();
        for (unsigned p = 0; p < picks; ++p) {
            if (slots[picked[p]].alive.load(std::memory_order_acquire)) pthread_kill(slots[picked[p]].thread, SIGUSR1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::FILE* const file = std::fopen("/data/Tengu/logs/samples.bin", "wb");
    const auto code = reinterpret_cast<std::uintptr_t>(__eden_text_start);
    const auto code_end = reinterpret_cast<std::uintptr_t>(__eden_text_end);
    for (unsigned p = 0; p < picks && file != nullptr; ++p) {
        Slot& slot = slots[picked[p]];
        std::uintptr_t* const samples = slot.samples.exchange(nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const unsigned n = slot.sample_count.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < std::size_t{n} * SampleWords; ++i) {
            // Word 1 (rip) outside the program is kept as it is: JIT code or the system's.
            if (i % SampleWords == 1) {
                if (samples[i] > code && samples[i] < code_end) samples[i] -= code;
            } else if (i % SampleWords != 0 && i % SampleWords != SampleWords - 1) {
                samples[i] = samples[i] > code && samples[i] < code_end ? samples[i] - code : 0;
            }
        }
        std::fprintf(file, "THREAD %s %u %u\n", slot.name, n, SampleWords);
        std::fwrite(samples, sizeof(std::uintptr_t), std::size_t{n} * SampleWords, file);
        std::fprintf(stderr, "EDEN_PS5_SAMPLE %s: %u samples\n", slot.name, n);
    }
    if (file != nullptr) std::fclose(file);
    std::fflush(stderr);
}

// ---------- The heap watch (EglantinePS5; EDEN_HEAP_WATCH, default 12: at most that many reports a run, 0: none) ----------
// A thread that waited 200 ms for an arena's or space's lock (headless/heap_arenas.inc) leaves a note; this thread, which takes
// no heap lock and allocates nothing (static buffers), says who holds it: EDEN_HEAP_STUCK, the holder's stack twice,
// 100 ms apart, with the CPU time it had between (none: it had no CPU, or it is in the kernel, when it does not answer), and
// what the named threads used meanwhile, so the one that had its CPU shows. tools/symbolize-hang.py names the offsets.
inline std::atomic<int> stacks_asked{0};
inline void HeapWatchWrite(const char* text, int used, int size) {
    (void)size;
    if (used <= 0) return;
    // (Not write(2): stderr.log need not be descriptor 2, the console refuses dup2 on its streams, log_flusher.h. fprintf here
    // copies into fixed memory, log_front.cpp.)
    if (&eden_kernel_note != nullptr) eden_kernel_note(text);
    std::fprintf(stderr, "%s", text);
}
// Asks a thread for its CPU time (us) in its signal handler; 0: no answer within `ms`.
inline unsigned long long AskCpu(Slot& slot, int ms) {
    const unsigned before = slot.cpu_seq.load(std::memory_order_acquire);
    slot.cpu_request.store(true, std::memory_order_release);
    if (pthread_kill(slot.thread, SIGUSR1) != 0) return 0;
    for (int i = 0; i < ms * 2 && slot.cpu_seq.load(std::memory_order_acquire) == before; ++i) usleep(500);
    return slot.cpu_seq.load(std::memory_order_acquire) == before ? 0 : slot.cpu_us.load(std::memory_order_acquire);
}
inline void HeapStuckReport(const unsigned long long stuck[5]) {
    static char line[2048];
    const unsigned count = slot_count.load(std::memory_order_acquire);
    Slot* holder = nullptr;
    const char* waiter = "unnamed";
    for (unsigned i = 0; i < count; ++i) {
        if (!slots[i].alive.load(std::memory_order_acquire)) continue;
        if (pthread_equal(slots[i].thread, (pthread_t)stuck[0])) holder = &slots[i];
        if (pthread_equal(slots[i].thread, (pthread_t)stuck[1])) waiter = slots[i].name;
    }
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const unsigned long long ns = static_cast<unsigned long long>(now.tv_sec) * 1000000000ull + static_cast<unsigned long long>(now.tv_nsec);
    static char mem[200];
    mem[0] = 0;
    if (&eden_gpu_mem_last != nullptr) eden_gpu_mem_last(mem, sizeof(mem));
    HeapWatchWrite(line, std::snprintf(line, sizeof(line), "EDEN_HEAP_STUCK %s waited %llu ms so far for the lock of %s %llu, held by %s; the driver's last memory event: %s\n",
                                       waiter, (ns - stuck[2]) / 1000000ull, stuck[3] ? "space" : "arena", stuck[4], holder != nullptr ? holder->name : "an unnamed thread", mem),
                   sizeof(line));
    const auto held = [&] { return &eden_heap_stuck_holder != nullptr && eden_heap_stuck_holder(stuck[3], stuck[4]) == stuck[0]; };
    if (holder == nullptr || !held()) return;
    // (The profiler's samples and the balancer use the same signal: not with them.)
    if (holder->samples.load(std::memory_order_acquire) != nullptr) return;
    // (Not the emulated cores: what they use is known, and they run the game's code.)
    const auto asked = [](const Slot& slot) { return slot.alive.load(std::memory_order_acquire) && std::strncmp(slot.name, "CPUCore", 7) != 0; };
    static unsigned long long cpu[sizeof(slots) / sizeof(slots[0])];
    for (unsigned i = 0; i < count; ++i) cpu[i] = asked(slots[i]) ? AskCpu(slots[i], 2) : 0;
    const auto code = reinterpret_cast<std::uintptr_t>(__eden_text_start), code_end = reinterpret_cast<std::uintptr_t>(__eden_text_end);
    for (int sample = 1; sample <= 2 && holder->alive.load(std::memory_order_acquire); ++sample) {
        holder->cpu_request.store(false, std::memory_order_release); // (one it did not answer yet: the signal is this sample's)
        holder->taken.store(false, std::memory_order_relaxed);
        const bool sent = pthread_kill(holder->thread, SIGUSR1) == 0;
        int waited = 0;
        while (sent && waited < 100 && !holder->taken.load(std::memory_order_acquire)) { usleep(1000); ++waited; }
        const bool taken = holder->taken.load(std::memory_order_acquire);
        const std::uintptr_t rip = holder->rip.load(std::memory_order_relaxed), rsp = holder->rsp.load(std::memory_order_relaxed);
        int used = std::snprintf(line, sizeof(line), "EDEN_HANG heap lock holder %s, sample %d: %s, %s the lock\nEDEN_HANG_STACK %s %s rip=%lx:", holder->name, sample,
                                 taken ? "answered" : "no answer in 100 ms (no CPU, or in the kernel)", held() ? "holds" : "gave", holder->name, taken ? "regs" : "none",
                                 static_cast<unsigned long>(!taken ? 0 : rip >= code && rip < code_end ? rip - code : rip));
        // (Its own stack only, while it holds the lock: a guest thread's fiber is not read.)
        if (taken && held() && rsp >= holder->low && rsp < holder->high) {
            const std::uintptr_t to = std::min<std::uintptr_t>(rsp + 16384, holder->high);
            unsigned found = 0;
            for (std::uintptr_t at = (rsp + 7) & ~std::uintptr_t{7}; at + 8 <= to && found < 48 && used < int(sizeof(line)) - 24; at += 8) {
                const std::uintptr_t value = *reinterpret_cast<const std::uintptr_t*>(at);
                if (value <= code || value >= code_end) continue;
                used += std::snprintf(line + used, sizeof(line) - used, " %lx", static_cast<unsigned long>(value - code));
                ++found;
            }
        }
        used += std::snprintf(line + used, sizeof(line) - used, "\n");
        HeapWatchWrite(line, used, sizeof(line));
        if (sample == 1) usleep(100000);
    }
    int used = std::snprintf(line, sizeof(line), "EDEN_HEAP_STUCK_CPU ms of CPU by thread meanwhile (over 5; ? no answer):");
    for (unsigned i = 0; i < count && used < int(sizeof(line)) - 64; ++i) {
        if (!asked(slots[i])) continue;
        const unsigned long long after = AskCpu(slots[i], 2);
        if (cpu[i] == 0 || after == 0) used += std::snprintf(line + used, sizeof(line) - used, " %s=?", slots[i].name);
        else if (after - cpu[i] > 5000 || &slots[i] == holder) used += std::snprintf(line + used, sizeof(line) - used, " %s=%llu", slots[i].name, (after - cpu[i]) / 1000);
    }
    used += std::snprintf(line + used, sizeof(line) - used, "\n");
    HeapWatchWrite(line, used, sizeof(line));
}
inline void HeapWatch() {
    const char* const value = std::getenv("EDEN_HEAP_WATCH");
    int left = value != nullptr && *value != 0 ? std::atoi(value) : 12;
#if defined(PS5_NATIVE)
    // Above the default 700: a thread of the same priority waits here for a running one until that one sleeps.
    int policy = 0;
    sched_param param{};
    if (pthread_getschedparam(pthread_self(), &policy, &param) == 0 && param.sched_priority > 690) {
        param.sched_priority = 690;
        pthread_setschedparam(pthread_self(), policy, &param);
    }
#endif
    static const char started[] = "EDEN_HEAP_WATCH started\n";
    HeapWatchWrite(started, sizeof(started) - 1, sizeof(started));
    for (;;) {
        usleep(50000);
        unsigned long long stuck[5];
        if (&eden_heap_stuck_take == nullptr || !eden_heap_stuck_take(stuck) || left <= 0) continue;
        --left;
        HeapStuckReport(stuck);
    }
}

// Told once when a hang has lasted kHangSeconds (true), and when it is over after all (false). On the watchdog's thread.
inline constexpr double kHangSeconds = 45;
inline std::atomic<void (*)(bool)>& OnHang() {
    static std::atomic<void (*)(bool)> told{nullptr};
    return told;
}

inline void Watch() {
    bool hung = false;
    const auto tell = [&hung](bool now_hung) {
        if (hung == now_hung) return;
        hung = now_hung;
        if (const auto told = OnHang().load(std::memory_order_acquire)) told(hung);
    };
    unsigned long long last = heartbeat.load(std::memory_order_relaxed);
    auto changed = std::chrono::steady_clock::now();
    double reported_at = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        // (Not by the heap watch: this writes through stdio, whose lock a stuck thread may hold.)
        if (stacks_asked.exchange(0, std::memory_order_relaxed) != 0) Report(0.0, "stacks asked by the renderer (a replay stall)");
        const unsigned long long now_beat = heartbeat.load(std::memory_order_relaxed);
        const auto now = std::chrono::steady_clock::now();
        if (now_beat != last || now_beat == 0 || paused.load(std::memory_order_relaxed)) {
            if (now_beat != last) tell(false); // (not for a pause: a game that hung and was left did hang)
            last = now_beat;
            changed = now;
            reported_at = 0;
            continue;
        }
        const double seconds = std::chrono::duration<double>(now - changed).count();
        if (seconds >= 8 && (reported_at == 0 || seconds - reported_at >= 60)) {
            Report(seconds);
            reported_at = seconds;
        }
        if (seconds >= kHangSeconds) tell(true);
    }
}

#if defined(PS5_NATIVE)
// EDEN_PS5_BALANCER=1 (experiment): live placement of the eight threads that keep cores busy (guest
// cores 0-5, the GPU thread and its back) on the console's six SMT cores (CPUs 2k and 2k+1) and
// CPU 12. Every 2 s each answers a signal with its own CPU time (no change to any hot path; eight
// signals a second); from the smoothed busy shares the four busiest get a core each and the other
// four share two cores, busiest with least busy. A new placement is applied only when its estimated
// SMT overlap (the sum of the smaller share of each shared core) is at least 5% below the current
// one, at most once every 10 s: each thread moves itself, in its signal handler.
inline void Balance() {
    cpuset_t process{};
    if (cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, 8, &process) != 0) return;
    unsigned long long cpus = 0;
    for (unsigned cpu = 0; cpu < 64; ++cpu)
        if (CPU_ISSET(cpu, &process)) cpus |= 1ULL << cpu;
    if (cpus != 0x1fffULL) {
        std::fprintf(stderr, "EDEN_BALANCER off: process CPUs %llx, not the 13-CPU layout\n", cpus);
        return;
    }
    static const char* const kNames[] = {"CPUCore_0", "CPUCore_1", "CPUCore_2", "CPUCore_3",
                                         "CPUCore_4", "CPUCore_5", "GPU", "GPUBack"};
    constexpr int kThreads = 8;
    int slot_of[kThreads];
    double busy[kThreads] = {}, last_cpu[kThreads] = {}, last_wall[kThreads] = {};
    bool seen[kThreads] = {};
    // Shared cores now: the static placement pairs guest cores 0/4 and 1/5 (performance.cpp).
    int pair_a[2] = {0, 1}, pair_b[2] = {4, 5};
    double last_change = 0;
    unsigned rounds = 0;
    const auto wall_now = [] {
        timespec t{};
        clock_gettime(CLOCK_MONOTONIC, &t);
        return double(t.tv_sec) + double(t.tv_nsec) / 1e9;
    };
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const unsigned count = slot_count.load(std::memory_order_acquire);
        int found = 0;
        unsigned seq_before[kThreads] = {};
        for (int k = 0; k < kThreads; ++k) {
            slot_of[k] = -1;
            for (unsigned i = 0; i < count; ++i)
                if (slots[i].alive.load(std::memory_order_acquire) && std::strcmp(slots[i].name, kNames[k]) == 0) slot_of[k] = int(i);
            if (slot_of[k] < 0) continue;
            ++found;
            Slot& slot = slots[slot_of[k]];
            seq_before[k] = slot.cpu_seq.load(std::memory_order_acquire);
            slot.cpu_request.store(true, std::memory_order_release);
            pthread_kill(slot.thread, SIGUSR1);
        }
        if (found < kThreads) continue; // a game is not running (or has not started its threads)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const double now = wall_now();
        bool all = true;
        for (int k = 0; k < kThreads; ++k) {
            Slot& slot = slots[slot_of[k]];
            if (slot.cpu_seq.load(std::memory_order_acquire) == seq_before[k]) { all = false; continue; }
            const double cpu = double(slot.cpu_us.load(std::memory_order_acquire)) / 1e6;
            if (seen[k] && now > last_wall[k] && cpu >= last_cpu[k]) {
                const double share = std::min(1.0, (cpu - last_cpu[k]) / (now - last_wall[k]));
                busy[k] = busy[k] == 0 ? share : 0.5 * busy[k] + 0.5 * share;
            }
            last_cpu[k] = cpu;
            last_wall[k] = now;
            seen[k] = true;
        }
        if (!all || ++rounds < 3) continue;
        int order[kThreads];
        for (int k = 0; k < kThreads; ++k) order[k] = k;
        std::sort(order, order + kThreads, [&](int a, int b) { return busy[a] > busy[b]; });
        const int new_a[2] = {order[4], order[7]}, new_b[2] = {order[5], order[6]};
        const auto overlap = [&](const int* a, const int* b) {
            return std::min(busy[a[0]], busy[a[1]]) + std::min(busy[b[0]], busy[b[1]]);
        };
        const double current = overlap(pair_a, pair_b), proposed = overlap(new_a, new_b);
        if (rounds % 15 == 0) {
            std::fprintf(stderr, "EDEN_BALANCER busy:");
            for (int k = 0; k < kThreads; ++k) std::fprintf(stderr, " %s=%.0f%%", kNames[k], busy[k] * 100);
            std::fprintf(stderr, "; shared %s+%s, %s+%s (overlap %.2f, best %.2f)\n", kNames[pair_a[0]],
                         kNames[pair_a[1]], kNames[pair_b[0]], kNames[pair_b[1]], current, proposed);
        }
        if (now - last_change < 10 || proposed > current * 0.95) continue;
        // Shared pairs on cores 0 and 1 (CPUs 0-3), the four alone on cores 2-5 (CPUs 4-11, the
        // even CPU of each; the odd one stays to the light secondary threads).
        unsigned long long want[kThreads] = {};
        want[new_a[0]] = 1ULL << 0; want[new_a[1]] = 1ULL << 1;
        want[new_b[0]] = 1ULL << 2; want[new_b[1]] = 1ULL << 3;
        for (int j = 0; j < 4; ++j) want[order[j]] = 1ULL << (4 + 2 * j);
        for (int k = 0; k < kThreads; ++k) slots[slot_of[k]].want_mask.store(want[k], std::memory_order_release);
        std::fprintf(stderr, "EDEN_BALANCER move: shared %s+%s, %s+%s (overlap %.2f -> %.2f); alone %s %s %s %s\n",
                     kNames[new_a[0]], kNames[new_a[1]], kNames[new_b[0]], kNames[new_b[1]], current, proposed,
                     kNames[order[0]], kNames[order[1]], kNames[order[2]], kNames[order[3]]);
        pair_a[0] = new_a[0]; pair_a[1] = new_a[1]; pair_b[0] = new_b[0]; pair_b[1] = new_b[1];
        last_change = now;
    }
}
#endif

// Every thread that names itself.
inline void Note(const char* name) {
    if (!Enabled()) return;
    static std::once_flag started;
    std::call_once(started, [] {
        struct sigaction action {};
        action.sa_sigaction = OnSignal;
        action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK; // (a guest core's fiber stack may have no memory below its pointer: fiber_stack.h)
        sigemptyset(&action.sa_mask);
        sigaction(SIGUSR1, &action, nullptr);
        if (const char* value = std::getenv("EDEN_HANG_STACKS"); value == nullptr || value[0] != '0') {
            std::thread(Watch).detach();
            std::thread(HeapWatch).detach();
        }
        if (const char* names = std::getenv("EDEN_PS5_SAMPLE")) std::thread(Sample, names).detach();
#if defined(PS5_NATIVE)
        if (const char* balance = std::getenv("EDEN_PS5_BALANCER");
            balance != nullptr && balance[0] == '1' && std::getenv("EDEN_PS5_SAMPLE") == nullptr) {
            std::thread(Balance).detach();
        }
#endif
    });
    // Clears the slot's alive flag as the thread ends (thread_local destructors run before its
    // stack is freed).
    struct Exit {
        Slot* slot = nullptr;
        ~Exit() {
            if (slot != nullptr) slot->alive.store(false, std::memory_order_release);
        }
    };
    thread_local Exit owner;
    if (owner.slot != nullptr) {
        // Named again: same thread, same stack.
        std::snprintf(owner.slot->name, sizeof(owner.slot->name), "%s", name);
        for (char& c : owner.slot->name) if (c == ' ') c = '_';
        return;
    }
    static std::mutex mutex;
    std::scoped_lock lock{mutex};
    unsigned at = slot_count.load(std::memory_order_relaxed);
    // A slot of a thread that ended is taken again (games start threads anew each launch); the
    // sampler keeps its own (samples set).
    for (unsigned i = 0; i < at; ++i) {
        if (slots[i].thread != pthread_t{} && !slots[i].alive.load(std::memory_order_acquire) &&
            slots[i].samples.load(std::memory_order_acquire) == nullptr) {
            at = i;
            break;
        }
    }
    if (at >= sizeof(slots) / sizeof(slots[0])) return;
    Slot& slot = slots[at];
    slot.rip.store(0, std::memory_order_relaxed);
    slot.rsp.store(0, std::memory_order_relaxed);
    slot.sample_count.store(0, std::memory_order_relaxed);
    slot.low = slot.high = 0;
    slot.thread = pthread_self();
    std::snprintf(slot.name, sizeof(slot.name), "%s", name);
    for (char& c : slot.name) if (c == ' ') c = '_';
    pthread_attr_t attr;
    void* stack = nullptr;
    size_t size = 0;
#if defined(PS5_NATIVE)
    if (pthread_attr_init(&attr) == 0) {
        if (pthread_attr_get_np(pthread_self(), &attr) == 0 && pthread_attr_getstack(&attr, &stack, &size) == 0) {
            slot.low = reinterpret_cast<std::uintptr_t>(stack);
            slot.high = slot.low + size;
        }
        pthread_attr_destroy(&attr);
    }
#else
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        if (pthread_attr_getstack(&attr, &stack, &size) == 0) {
            slot.low = reinterpret_cast<std::uintptr_t>(stack);
            slot.high = slot.low + size;
        }
        pthread_attr_destroy(&attr);
    }
#endif
    slot.alive.store(true, std::memory_order_release);
    owner.slot = &slot;
    if (at == slot_count.load(std::memory_order_relaxed)) slot_count.store(at + 1, std::memory_order_release);
}
}
#endif
