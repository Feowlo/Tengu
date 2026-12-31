// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The front end's and the replay's log lines (dm.h LOG, VLOG, VRED, die) in Lichii's log, class
// Render.NvnDirect, with their text as upstream writes it ("[dm] ...").

#include <pthread.h>
#include <sched.h>
#include <atomic>
#include <string_view>
#include <cstdint>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "common/logging.h"
#if defined(__PROSPERO__)
#include <mutex>
#include "common/thread.h"
extern "C" int pthread_getthreadid_np(void);   // libkernel (<pthread_np.h>: bananative/shim/ps5/posix.h says why it is not included)
#endif

// EglantinePS5: the replay thread's time in its own log lines (dm_log), for its line every 600 presents
// (vka_worker.c): the thread names itself once (nvn_direct_log_replay_thread), and each of its lines is
// timed. With the asynchronous log (common/logging.cpp, EDEN_LOG_ASYNC) a line is formatted and queued;
// before, it was written to the console's storage by this thread.
namespace {
thread_local bool t_replay_thread = false;
std::atomic<std::uint64_t> g_replay_log_ns{0}, g_replay_log_lines{0}, g_replay_log_max_ns{0};
struct ReplayLogTimer {
    bool on = t_replay_thread;
    std::chrono::steady_clock::time_point begin = on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ~ReplayLogTimer() {
        if (!on) return;
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count());
        g_replay_log_ns.fetch_add(ns, std::memory_order_relaxed);
        g_replay_log_lines.fetch_add(1, std::memory_order_relaxed);
        if (ns > g_replay_log_max_ns.load(std::memory_order_relaxed)) g_replay_log_max_ns.store(ns, std::memory_order_relaxed);
    }
};
} // namespace
extern "C" void nvn_direct_log_replay_thread(void) { t_replay_thread = true; }
// out: the replay thread's log lines since the last call, their time (ns) and the slowest (ns); then the
// asynchronous log's counts: whether its writer runs, lines queued and dropped since the start, and the
// writer's slowest turn at the storage since the last call (us)
extern "C" void nvn_direct_log_replay_take(std::uint64_t out[7]) {
    out[0] = g_replay_log_lines.exchange(0, std::memory_order_relaxed);
    out[1] = g_replay_log_ns.exchange(0, std::memory_order_relaxed);
    out[2] = g_replay_log_max_ns.exchange(0, std::memory_order_relaxed);
    const Common::Log::AsyncStats stats = Common::Log::GetAsyncStats();
    out[3] = stats.running ? 1 : 0;
    out[4] = stats.queued_lines;
    out[5] = stats.dropped_lines;
    out[6] = stats.slowest_write_us;
}
// A counter line for stderr from the replay's threads (vka.h vka_errf, in place of fprintf(stderr, ...)):
// formatted here and handed to the log's writer thread, which prints it (Common::Log::StderrLine). stderr
// is a file on the console, written out by a background thread once a second (headless/log_flusher.h); a
// thread that prints while that write is under way waits for it.
extern "C" void nvn_direct_stderr_printf(const char* fmt, ...) {
    // (EglantinePS5) Settings > Diagnostics > Logs off (headless/logs_switch.h): not even formatted.
    if (!Common::Log::FileWrites())
        return;
    char buffer[2048];
    va_list args;
    va_start(args, fmt);
    va_list again;
    va_copy(again, args);
    const int length = std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    if (length >= static_cast<int>(sizeof(buffer))) {
        std::string text(static_cast<std::size_t>(length), ' ');
        std::vsnprintf(text.data(), text.size() + 1, fmt, again);
        Common::Log::StderrLine(text);
    } else if (length > 0) {
        Common::Log::StderrLine(std::string_view{buffer, static_cast<std::size_t>(length)});
    }
    va_end(again);
}

extern "C" void dm_log(const char* file, int line, const char* func, const char* fmt, ...) {
    const ReplayLogTimer replay_timer;
    // Upstream's prefixes: "[dm] [RED] ..." marks what does not work as the game expects,
    // "[dm] FATAL ..." precedes an abort.
    const char* tag = fmt + (std::strncmp(fmt, "[dm] ", 5) == 0 ? 5 : 0);
    const auto level = std::strncmp(tag, "FATAL", 5) == 0   ? Common::Log::Level::Critical
                       : std::strncmp(tag, "[RED]", 5) == 0 ? Common::Log::Level::Error
                                                            : Common::Log::Level::Info;
    if (!Common::Log::IsLevelEnabled(Common::Log::Class::Render_NvnDirect, level))
        return;
    char buffer[1024];
    va_list args;
    va_start(args, fmt);
    va_list again;
    va_copy(again, args);
    const int length = std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    std::string text;
    const char* message = buffer;
    if (length >= static_cast<int>(sizeof(buffer))) {
        text.resize(static_cast<std::size_t>(length));
        std::vsnprintf(text.data(), text.size() + 1, fmt, again);
        message = text.c_str();
    }
    va_end(again);
    Common::Log::FmtLogMessage(Common::Log::Class::Render_NvnDirect, level, file,
                               static_cast<unsigned>(line), func, "{}", message);
}

#if defined(__PROSPERO__)
// PS5 (EglantinePS5): the name a thread of the front end or the replay gives itself
// (pthread_setname_np in bananative/shim/ps5/posix.h, plat_thread_set_name in plat_ps5.c), as every
// thread of the emulator is named: the port's hook in Common::SetCurrentThreadName also places the
// thread on the CPUs its kind runs on (headless/performance.cpp RegisterWorker).
extern "C" void nvn_direct_ps5_thread_name(const char* name) {
    Common::SetCurrentThreadName(name);
}

// pthread_create for the library's C code (bananative/shim/ps5/posix.h). The new thread does not
// take its creator's scheduling: an NVN call runs on an emulated core, which has the cores'
// priority and one CPU. Threads made there compiled pipelines at that priority beside the
// emulator's ordinary threads (the Vulkan worker, which presents, among them), and presents
// stopped for as long as they had work: seconds at a first start, most of a minute once earlier
// runs had left caches to warm from. They start at the default priority, on the CPUs the port
// gives its worker threads (a first name here; the thread's own name follows), with a stack the
// shader recompiler fits in.
namespace {
struct Ps5ThreadStart {
    void* (*fn)(void*);
    void* arg;
};
// The scheduling a thread made by default attributes gets (read once, from a thread made outside
// the emulated cores: the attributes' defaults, not the creator's).
struct Ps5DefaultSched {
    int policy = -1;
    sched_param param{};
};
const Ps5DefaultSched& DefaultSched() {
    static const Ps5DefaultSched sched = [] {
        Ps5DefaultSched read;
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) == 0) {
            if (pthread_attr_getschedpolicy(&attr, &read.policy) != 0 ||
                pthread_attr_getschedparam(&attr, &read.param) != 0) {
                read.policy = -1;
            }
            pthread_attr_destroy(&attr);
        }
        return read;
    }();
    return sched;
}
// The threads that asked to be nice (nvn_direct_ps5_thread_nice), so a thread that waits for one can raise it
// (nvn_direct_ps5_boost): its pthread_t by its kernel ID (the replay's code names threads by gettid), the priority it asked
// for, the one it has now and the waiters raising it. This file is C++: its variables are not among those
// nvn_direct_reset returns to their initial values; a thread leaves the table when its function returns (Ps5ThreadEntry).
struct Ps5Nice {
    int tid = 0;                 // 0: a free entry
    pthread_t thread{};
    int policy = 0;
    int own = 0;                 // the priority the thread asked for itself (the one restored after the last waiter)
    int cur = 0;                 // the priority it has now (its own, or a waiter's)
    int count = 0;               // waiters raising it now
    std::atomic<int> want{0};    // a priority it is to set on itself at its next poll (pthread_setschedparam on it failed); 0: none
};
constexpr int kNiceMax = 128;
Ps5Nice g_nice[kNiceMax];
std::mutex g_nice_mu;
thread_local Ps5Nice* t_nice = nullptr;
Ps5Nice* Ps5NiceFind(int tid) {   // (g_nice_mu held)
    for (Ps5Nice& e : g_nice)
        if (e.tid == tid) return &e;
    return nullptr;
}
// e to priority prio (g_nice_mu held): 1 set on it, 2 left to its poll
int Ps5NiceSet(Ps5Nice& e, int prio, bool raise, int waiter) {
    sched_param param{};
    param.sched_priority = prio;
    const int result = pthread_setschedparam(e.thread, e.policy, &param);
    e.cur = prio;
    if (result == 0) {
        e.want.store(0, std::memory_order_relaxed);
    } else {
        e.want.store(prio, std::memory_order_relaxed);
    }
    static std::atomic<int> told{0};
    if (raise && told.fetch_add(1) < 4) {
        int policy = -1;
        sched_param now{};
        const int read = pthread_getschedparam(e.thread, &policy, &now);
        LOG_INFO(Render, "NVN direct: thread {} raised from priority {} to {} while a thread of priority {} waits for it "
                 "(pthread_setschedparam on it: {}; it reads {} (read: {}){})", e.tid, e.own, prio, waiter, result,
                 now.sched_priority, read, result != 0 ? "; left to the thread itself, at its next poll" : "");
    }
    return result == 0 ? 1 : 2;
}
// The calling thread leaves the table (its function returned)
void Ps5NiceLeave() {
    if (t_nice == nullptr) return;
    std::lock_guard lock{g_nice_mu};
    t_nice->tid = 0;
    t_nice->count = 0;
    t_nice->want.store(0, std::memory_order_relaxed);
    t_nice = nullptr;
}
void* Ps5ThreadEntry(void* raw) {
    const Ps5ThreadStart start = *static_cast<Ps5ThreadStart*>(raw);
    delete static_cast<Ps5ThreadStart*>(raw);
    // Not the creator's (an emulated core's) priority: the default one, set from inside the
    // thread (attributes with an explicit schedule refused the encoder thread).
    const Ps5DefaultSched& sched = DefaultSched();
    int result = -1;
    if (sched.policy >= 0) {
        result = pthread_setschedparam(pthread_self(), sched.policy, &sched.param);
    }
    static std::atomic<int> told{0};
    if (told.fetch_add(1) == 0) {
        LOG_INFO(Render, "NVN direct: the library's threads start at policy {} priority {} (set: {})",
                 sched.policy, sched.param.sched_priority, result);
    }
    // Named: placed on the CPUs the port gives its worker threads (the thread's own name follows).
    Common::SetCurrentThreadName("nvn-direct");
    void* const ret = start.fn(start.arg);
    Ps5NiceLeave();
    return ret;
}
} // namespace
extern "C" int nvn_direct_ps5_pthread_create(pthread_t* out, const pthread_attr_t* attr, void* (*fn)(void*),
                                             void* arg) {
    (void)DefaultSched();
    auto* const start = new Ps5ThreadStart{fn, arg};
    pthread_attr_t own;
    const bool made = attr == nullptr && pthread_attr_init(&own) == 0;
    if (made) {
        pthread_attr_setstacksize(&own, 2u << 20);
    }
    int result = pthread_create(out, made ? &own : attr, Ps5ThreadEntry, start);
    if (made) {
        pthread_attr_destroy(&own);
    }
    if (result != 0 && made) {
        static std::atomic<int> told_stack{0};
        if (told_stack.fetch_add(1) < 2) {
            LOG_WARNING(Render, "NVN direct: a thread with a 2 MiB stack could not start ({}): default attributes", result);
        }
        result = pthread_create(out, nullptr, Ps5ThreadEntry, start);
    }
    if (result != 0) {
        LOG_ERROR(Render, "NVN direct: a thread could not start ({})", result);
        delete start;
    }
    return result;
}

// setpriority's nice value for the calling thread (the library's compile threads ask for 10, its
// frame threads for -8): a nice thread runs at the lowest priority, the others stay as they are.
// EglantinePS5 (EDEN_PS5_NICE_PRIO=<priority>, read at each call; default 767; 0 = as before): this console's
// thread priorities run from 256 (highest) to 767 (lowest), its default threads at 700, while
// Common::SetCurrentThreadPriority(Low) asks for sched_get_priority_min(SCHED_OTHER), the numerically
// smallest, which on that scale may be the highest priority: the compile and prewarm threads would then
// run above the game's (a first run after a warm-stamp change ran its race at 39-66 % while the prewarm
// made 2859 pipelines). With the variable the nice threads take that priority in the default threads'
// policy (e.g. 767: below every default thread). The first call logs the priority the thread has.
extern "C" void nvn_direct_ps5_thread_nice(int value) {
    if (value <= 0) {
        return;
    }
    const char* const wanted = std::getenv("EDEN_PS5_NICE_PRIO");
    // (default 767 since pgo-use145: the console logged "a thread asking for nice 10 runs at policy 1 priority 700", the game's own
    //  priority; a cold 1P run went from 71-76 % to 90.3 % (boot and menus 96-97 %) with 767; EDEN_PS5_NICE_PRIO=0 for the old way)
    const int prio = wanted != nullptr && *wanted != 0 ? std::atoi(wanted) : 767;
    const Ps5DefaultSched& sched = DefaultSched();
    int result = 0;
    if (prio > 0) {
        const int policy = sched.policy >= 0 ? sched.policy : SCHED_FIFO;
        // Registered for the waiters' raises (nvn_direct_ps5_boost); while a waiter raises it, the priority it asks for is
        // only noted, and set when the last waiter is done (a prewarm thread asks again after each key)
        std::lock_guard lock{g_nice_mu};
        const int tid = pthread_getthreadid_np();
        if (t_nice == nullptr || t_nice->tid != tid) {
            t_nice = nullptr;
            for (Ps5Nice& e : g_nice) {
                if (e.tid == 0 || e.tid == tid) {
                    t_nice = &e;
                    break;
                }
            }
            if (t_nice != nullptr) {
                t_nice->tid = tid;
                t_nice->thread = pthread_self();
                t_nice->count = 0;
                t_nice->want.store(0, std::memory_order_relaxed);
            }
        }
        if (t_nice != nullptr) {
            t_nice->policy = policy;
            t_nice->own = prio;
        }
        if (t_nice != nullptr && t_nice->count > 0) {
            result = 0;
        } else {
            sched_param param{};
            param.sched_priority = prio;
            result = pthread_setschedparam(pthread_self(), policy, &param);
            if (t_nice != nullptr) t_nice->cur = prio;
        }
    } else {
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    }
    static std::atomic<int> told{0};
    if (told.fetch_add(1) == 0) {
        int policy = -1;
        sched_param now{};
        const int got = pthread_getschedparam(pthread_self(), &policy, &now);
        LOG_INFO(Render, "NVN direct: a thread asking for nice {} runs at policy {} priority {} (read: {}; "
                 "EDEN_PS5_NICE_PRIO {} (set: {}); default threads: policy {} priority {}; "
                 "SCHED_OTHER here spans {}-{})", value, policy, now.sched_priority, got, prio, result,
                 sched.policy, sched.param.sched_priority, sched_get_priority_min(SCHED_OTHER),
                 sched_get_priority_max(SCHED_OTHER));
    }
}

// The caller waits for nice thread tid's work (vka_perf.c vka_boost): tid runs at the caller's priority until the caller's
// nvn_direct_ps5_unboost, when it runs below it. This console's scale runs from 256 (highest) to 767 (lowest): a numerically
// larger priority is a lower one. Before this a waiter's setpriority on another thread did nothing (the shim above drops it),
// and pthread_setschedparam takes any thread of the process (libthr: _thr_setscheduler on the thread's kernel ID): the first
// raises are logged with what the thread reads afterwards, so a console log shows whether the kernel took it.
extern "C" int nvn_direct_ps5_boost(int tid) {
    if (tid <= 0 || tid == pthread_getthreadid_np()) return 0;
    int policy = -1;
    sched_param me{};
    if (pthread_getschedparam(pthread_self(), &policy, &me) != 0 || me.sched_priority <= 0) return 0;
    std::lock_guard lock{g_nice_mu};
    Ps5Nice* const e = Ps5NiceFind(tid);
    if (e == nullptr) return 0;
    e->count++;
    if (me.sched_priority >= e->cur) return 3;   // (already at the waiter's priority or above: counted for the unboost, nothing set)
    return Ps5NiceSet(*e, me.sched_priority, true, me.sched_priority);
}
extern "C" void nvn_direct_ps5_unboost(int tid) {
    if (tid <= 0) return;
    std::lock_guard lock{g_nice_mu};
    Ps5Nice* const e = Ps5NiceFind(tid);
    if (e == nullptr || e->count <= 0) return;
    if (--e->count == 0 && e->cur != e->own && e->own > 0) Ps5NiceSet(*e, e->own, false, 0);
}
// A nice thread between the steps of its work: a priority a waiter could not set on it (pthread_setschedparam refused), set
// by the thread itself. One relaxed load while there is none
extern "C" void nvn_direct_ps5_prio_poll(void) {
    Ps5Nice* const e = t_nice;
    if (e == nullptr || e->want.load(std::memory_order_relaxed) == 0) return;
    const int want = e->want.exchange(0, std::memory_order_relaxed);
    if (want <= 0) return;
    sched_param param{};
    param.sched_priority = want;
    pthread_setschedparam(pthread_self(), e->policy, &param);
}
#endif
