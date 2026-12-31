// SPDX-License-Identifier: GPL-3.0-or-later
// The link wraps the clock functions (tools/link-headless-native.sh): clock_gettime, gettimeofday,
// time, and libc++'s std::chrono::steady_clock::now and system_clock::now. On the console
// clock_gettime enters the kernel, ~0.87 us a call ("clock: clock_gettime takes 873 ns a call" in
// the replay's log), against ~26 ns for the TSC clocks the app has (Common::g_wall_clock,
// Common::HostClock, the renderer's now_ns).
//
// EDEN_FAST_MONO (default 1; =0 in env.txt: every read enters the kernel, as before): the wrappers
// answer CLOCK_MONOTONIC (clock_gettime, and steady_clock::now, which is the same clock in libc++)
// from the TSC, for every caller in the process, the prebuilt driver included (Mesa's
// os_time_get_nano -> timespec_get -> clock_gettime: ~100k calls a second while a game loads). The
// values go to the kernel as absolute deadlines (timed waits on CLOCK_MONOTONIC condition
// variables, semaphores, nanosleep TIMER_ABSTIME), so the clock follows the kernel's closely:
//   - The clock is one function of the (invariant, synchronized) TSC, F(t) = ns + (t - base) * mul,
//     published with a sequence count. It never steps back: each re-anchor starts a new segment at
//     the TSC the writer reads after making the count odd, from the value the old segment has
//     there; every reader that used the old segment read its TSC before that (lfence on both
//     sides of rdtsc), so readers on any threads see one non-decreasing function of the TSC.
//   - Once a second of TSC (lazily: the first caller that finds the anchor older takes a trylock;
//     the others go on with the old segment) the writer reads clock_gettime between two TSC reads
//     (the narrowest of three), measures the rate against a sample up to 64 re-anchors back, and
//     slews: the new segment's rate takes the offset out over the next second, then the measured
//     rate continues (a caller away for an hour finds the clock still on the rate, not on a
//     stale slew). It aims the TSC read before the call at the kernel's value, so the clock runs
//     at most one call's width (< 1 us) ahead of the kernel's and practically never behind (a
//     deadline computed from it is reached by the kernel no later than it says). Behind by more
//     than 1 ms (never in practice) it steps forward; ahead, it slows by up to half.
//   - Until a thread started by main (eden_clock_sites_start, after env.txt) has measured the TSC
//     against clock_gettime over 250 ms, the wrappers call the kernel. The thread then reads the
//     clock once a second, so it re-anchors in an idle process too.
//   - EDEN_FAST_MONO_CHECK=1: a thread compares the clock with clock_gettime each second and
//     prints every EDEN_FAST_MONO_CHECK_S seconds (default 60) the largest difference and the slew.
// CLOCK_MONOTONIC is the only clock the app reads this much (EDEN_CLOCK_SITES: mono, steady; the
// FreeBSD _FAST/_PRECISE variants and Linux's _RAW/_COARSE are not used) and is the only one
// answered; the others (CLOCK_REALTIME, system_clock::now, the thread's CPU time) call the kernel.
//
// EDEN_CLOCK_SITES=1 (env.txt, measurement): who reads the clock, and how often. Each call is
// counted by its caller's return address in a lock-free table; every EDEN_CLOCK_SITES_S seconds
// (default 10) stderr.log gets the 40 busiest sites:
//   EDEN_CLOCK_SITES 10.0 s: 23456 calls/s (~20.4 ms/s at 870 ns; 100000/s more from the TSC), 812 sites, 0 lost
//   EDEN_CLOCK_SITE  1 +1a2b3c steady 45000/s
// "+offset" from the app's code start (__eden_text_start: add the symbols ELF's .text address and
// give it to llvm-symbolizer; the return address, so the call is just before it; or
// tools/symbolize-clock-sites.py STDERR_LOG ELF), "@address" outside the app's code. Kinds: steady,
// system (std::chrono), mono, real, cgt<N> (clock_gettime with that clock), gtod (gettimeofday),
// time; fmono and fsteady are mono and steady answered from the TSC (EDEN_FAST_MONO), not counted
// in the summary's kernel time.
// Off (the default): each wrapper costs one relaxed load and a branch.
#include <cpuid.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <time.h>

int __real_clock_gettime(clockid_t clock, struct timespec *out);
int __real_gettimeofday(struct timeval *out, void *zone);
time_t __real_time(time_t *out);
int64_t __real__ZNSt3__16chrono12steady_clock3nowEv(void);
int64_t __real__ZNSt3__16chrono12system_clock3nowEv(void);
extern const char __eden_text_start[] __attribute__((weak));
extern const char __eden_text_end[] __attribute__((weak));

enum { KIND_STEADY, KIND_SYSTEM, KIND_MONO, KIND_REAL, KIND_GTOD, KIND_TIME, KIND_FMONO, KIND_FSTEADY, KIND_CGT };
#define SITE_BITS 12
#define SITE_COUNT (1u << SITE_BITS)
#define SITE_PROBES 64
#define SITE_TOP 40

static atomic_int g_clock_sites_on;
static _Atomic(uintptr_t) g_site_key[SITE_COUNT];
static _Atomic(uint64_t) g_site_calls[SITE_COUNT];
static _Atomic(uint32_t) g_site_kind[SITE_COUNT];
static _Atomic(uint64_t) g_site_lost;
// Set while libc++'s steady_clock/system_clock::now runs for a counted call: its own clock_gettime
// is not counted again (it would be one site, libc++, holding every std::chrono call).
static _Thread_local int t_inside_chrono;

static void count_site(uintptr_t caller, uint32_t kind) {
    uint32_t slot = (uint32_t)(((uint64_t)caller * 0x9E3779B97F4A7C15ull) >> (64 - SITE_BITS));
    for (int probe = 0; probe < SITE_PROBES; ++probe, slot = (slot + 1) & (SITE_COUNT - 1)) {
        uintptr_t key = atomic_load_explicit(&g_site_key[slot], memory_order_relaxed);
        if (key == 0) {
            if (atomic_compare_exchange_strong_explicit(&g_site_key[slot], &key, caller, memory_order_relaxed,
                                                        memory_order_relaxed)) {
                atomic_store_explicit(&g_site_kind[slot], kind, memory_order_relaxed);
                key = caller;
            }
        }
        if (key == caller) {
            atomic_fetch_add_explicit(&g_site_calls[slot], 1, memory_order_relaxed);
            return;
        }
    }
    atomic_fetch_add_explicit(&g_site_lost, 1, memory_order_relaxed);
}

static inline int sites_on(void) { return atomic_load_explicit(&g_clock_sites_on, memory_order_relaxed); }

// ---- EDEN_FAST_MONO -------------------------------------------------------------------------

#define FM_SHIFT 40            // rates: ns per TSC tick, 24.40 fixed point
#define FM_RING 64             // re-anchor samples kept: the rate is measured over up to 64 s
#define FM_STEP_NS 1000000ull  // behind the kernel by more than this: step forward instead of slewing

// The anchor, published by g_fm.seq (odd while the writer changes it). F(t) = ns + (t - base) * mul
// for the span ticks after base (the slew), then end_ns + (t - base - span) * mul_base.
static struct {
    _Atomic uint32_t seq;
    atomic_int on;        // 1: the anchor is valid, clock_gettime(CLOCK_MONOTONIC) is answered from it
    atomic_int steady;    // 1: steady_clock::now too (checked to be the same clock)
    _Atomic uint64_t base, ns, mul, span, end_ns, mul_base;
    _Atomic uint64_t next;   // the TSC from which a caller re-anchors
} g_fm __attribute__((aligned(64)));

// The writer's own state (under lock), and the statistics EDEN_FAST_MONO_CHECK prints.
static struct {
    atomic_int lock;
    _Atomic(uintptr_t) writer;   // pthread_self of the thread holding lock
    uint64_t hz;                 // TSC ticks a second (calibration), the re-anchor period
    uint64_t min_window;         // the narrowest clock_gettime call seen, in ticks
    uint64_t ring_t[FM_RING], ring_n[FM_RING];
    unsigned ring_count, ring_head;
    _Atomic int64_t last_err;    // F - clock_gettime at the last re-anchor (ns, + ahead)
    _Atomic uint64_t max_err;    // the largest |last_err| since the checker's last report
    _Atomic uint64_t anchors, retried, steps;
} g_fw __attribute__((aligned(64)));

struct fm_anchor {
    uint64_t base, ns, mul, span, end_ns, mul_base;
};

// The TSC, ordered with the loads around it (the sequence count's): lfence before keeps it after
// earlier loads, lfence after keeps later loads after it.
static inline uint64_t fm_tsc(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("lfence\n\trdtsc\n\tlfence" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t fm_eval(const struct fm_anchor *a, uint64_t t) {
    uint64_t d = t - a->base;
    if ((int64_t)d < 0) d = 0;   // (a TSC read before the anchor: the anchor's own value)
    if (__builtin_expect(d <= a->span, 1)) return a->ns + (uint64_t)(((unsigned __int128)d * a->mul) >> FM_SHIFT);
    return a->end_ns + (uint64_t)(((unsigned __int128)(d - a->span) * a->mul_base) >> FM_SHIFT);
}

static inline void fm_load(struct fm_anchor *a) {
    a->base = atomic_load_explicit(&g_fm.base, memory_order_relaxed);
    a->ns = atomic_load_explicit(&g_fm.ns, memory_order_relaxed);
    a->mul = atomic_load_explicit(&g_fm.mul, memory_order_relaxed);
    a->span = atomic_load_explicit(&g_fm.span, memory_order_relaxed);
    a->end_ns = atomic_load_explicit(&g_fm.end_ns, memory_order_relaxed);
    a->mul_base = atomic_load_explicit(&g_fm.mul_base, memory_order_relaxed);
}

static inline void fm_store(const struct fm_anchor *a) {
    atomic_store_explicit(&g_fm.base, a->base, memory_order_relaxed);
    atomic_store_explicit(&g_fm.ns, a->ns, memory_order_relaxed);
    atomic_store_explicit(&g_fm.mul, a->mul, memory_order_relaxed);
    atomic_store_explicit(&g_fm.span, a->span, memory_order_relaxed);
    atomic_store_explicit(&g_fm.end_ns, a->end_ns, memory_order_relaxed);
    atomic_store_explicit(&g_fm.mul_base, a->mul_base, memory_order_relaxed);
}

static inline uint64_t ts_ns(const struct timespec *t) {
    return (uint64_t)t->tv_sec * 1000000000ull + (uint64_t)t->tv_nsec;
}

// clock_gettime between two TSC reads, the narrowest of tries: t is the TSC before the call.
struct fm_sample {
    uint64_t t, n, window;
};
static struct fm_sample fm_sample(int tries) {
    struct fm_sample best = {0, 0, UINT64_MAX};
    for (int i = 0; i < tries; ++i) {
        struct timespec ts;
        const uint64_t t0 = fm_tsc();
        __real_clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint64_t t1 = fm_tsc();
        if (t1 - t0 < best.window) best = (struct fm_sample){t0, ts_ns(&ts), t1 - t0};
    }
    return best;
}

// Waiting for the writer (in its few instructions between the two increments): spin, then sleep
// (it was preempted there, and on the PS5 gets no CPU back from a running thread of its own
// priority or above, which a yield leaves running: the author's measurements, "Wait loops that never sleep"). A signal handler that interrupted the writer on its own thread would
// wait forever: it takes the kernel's clock.
__attribute__((noinline, cold)) static int fm_wait(unsigned *spins) {
    if (++*spins < 256) {
        __asm__ __volatile__("pause");
        return 0;
    }
    if (atomic_load_explicit(&g_fw.writer, memory_order_relaxed) == (uintptr_t)pthread_self()) return 1;
    const struct timespec nap = {0, 50000};
    nanosleep(&nap, NULL);
    return 0;
}

static uint64_t fm_kernel_ns(void) {
    struct timespec ts;
    __real_clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts_ns(&ts);
}

static void fm_reanchor(void);

static uint64_t fm_now(void) {
    for (unsigned spins = 0;;) {
        const uint32_t q = atomic_load_explicit(&g_fm.seq, memory_order_acquire);
        struct fm_anchor a;
        fm_load(&a);
        const uint64_t t = fm_tsc();
        atomic_thread_fence(memory_order_acquire);
        if (__builtin_expect(!(q & 1) && atomic_load_explicit(&g_fm.seq, memory_order_relaxed) == q, 1)) {
            const uint64_t value = fm_eval(&a, t);
            if (__builtin_expect(t >= atomic_load_explicit(&g_fm.next, memory_order_relaxed) || t < a.base, 0))
                fm_reanchor();
            return value;
        }
        if (fm_wait(&spins)) return fm_kernel_ns();
    }
}

// The clock at a given TSC (the checker's: no re-anchor).
static uint64_t fm_at(uint64_t t) {
    for (unsigned spins = 0;;) {
        const uint32_t q = atomic_load_explicit(&g_fm.seq, memory_order_acquire);
        struct fm_anchor a;
        fm_load(&a);
        atomic_thread_fence(memory_order_acquire);
        if (!(q & 1) && atomic_load_explicit(&g_fm.seq, memory_order_relaxed) == q) return fm_eval(&a, t);
        fm_wait(&spins);
    }
}

static void fm_publish(const struct fm_anchor *a) {
    atomic_fetch_add_explicit(&g_fm.seq, 1, memory_order_seq_cst);
    fm_store(a);
    atomic_fetch_add_explicit(&g_fm.seq, 1, memory_order_release);
}

static void fm_ring_push(uint64_t t, uint64_t n) {
    g_fw.ring_t[g_fw.ring_head] = t;
    g_fw.ring_n[g_fw.ring_head] = n;
    g_fw.ring_head = (g_fw.ring_head + 1) % FM_RING;
    if (g_fw.ring_count < FM_RING) ++g_fw.ring_count;
}

static void fm_reanchor(void) {
    if (atomic_load_explicit(&g_fw.lock, memory_order_relaxed)) return;
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&g_fw.lock, &expected, 1, memory_order_acquire, memory_order_relaxed))
        return;
    atomic_store_explicit(&g_fw.writer, (uintptr_t)pthread_self(), memory_order_relaxed);
    struct fm_anchor cur;
    fm_load(&cur);   // (only the lock's holder changes it)
    const uint64_t hz = g_fw.hz;
    const uint64_t now = fm_tsc();
    const int tsc_back = now < cur.base;   // (the TSC went back: never on a running console)
    if (!tsc_back && now < atomic_load_explicit(&g_fm.next, memory_order_relaxed)) goto done;   // just done
    const struct fm_sample s = fm_sample(3);
    if (!tsc_back && s.window > 4 * g_fw.min_window + hz / 1000000 && now - cur.base < 4 * hz) {
        // interrupted or preempted in the call: try again in an eighth of a second (taken anyway
        // once the anchor is 4 s old)
        atomic_store_explicit(&g_fm.next, now + hz / 8, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_fw.retried, 1, memory_order_relaxed);
        goto done;
    }
    if (s.window < g_fw.min_window) g_fw.min_window = s.window;
    if (tsc_back) g_fw.ring_count = 0;
    // The rate, from the oldest sample kept (a quarter of a second at least)
    uint64_t rate = cur.mul_base;
    if (g_fw.ring_count) {
        const unsigned oldest = (g_fw.ring_head + FM_RING - g_fw.ring_count) % FM_RING;
        const uint64_t dt = s.t - g_fw.ring_t[oldest], dn = s.n - g_fw.ring_n[oldest];
        if (dt >= hz / 4 && s.n > g_fw.ring_n[oldest]) rate = (uint64_t)(((unsigned __int128)dn << FM_SHIFT) / dt);
    }
    fm_ring_push(s.t, s.n);
    const int64_t err = tsc_back ? 0 : (int64_t)(fm_eval(&cur, s.t) - s.n);
    const int step = tsc_back || err < -(int64_t)FM_STEP_NS;
    // The slew that takes the offset out over the next second: up to 0.1% faster (a millisecond
    // behind at most), up to half slower.
    __int128 corr = step ? 0 : ((__int128)err << FM_SHIFT) / (__int128)hz;
    const __int128 faster = -(__int128)(rate / 1000), slower = (__int128)(rate / 2);
    if (corr < faster) corr = faster;
    if (corr > slower) corr = slower;
    struct fm_anchor seg = {0, 0, (uint64_t)((__int128)rate - corr), hz, 0, rate};
    const uint64_t span_ns = (uint64_t)(((unsigned __int128)hz * seg.mul) >> FM_SHIFT);
    // Publish: the segment starts at a TSC read after the count is odd (a reader of the old one
    // read its TSC before), from the old segment's value there.
    atomic_fetch_add_explicit(&g_fm.seq, 1, memory_order_seq_cst);
    seg.base = fm_tsc();
    seg.ns = fm_eval(&cur, seg.base);
    if (step) {
        const uint64_t kernel = s.n + (uint64_t)(((unsigned __int128)(seg.base - s.t) * rate) >> FM_SHIFT);
        if (kernel > seg.ns) seg.ns = kernel;
    }
    seg.end_ns = seg.ns + span_ns;
    fm_store(&seg);
    atomic_fetch_add_explicit(&g_fm.seq, 1, memory_order_release);
    atomic_store_explicit(&g_fm.next, seg.base + hz, memory_order_relaxed);
    atomic_store_explicit(&g_fw.last_err, err, memory_order_relaxed);
    const uint64_t magnitude = (uint64_t)(err < 0 ? -err : err);
    uint64_t seen = atomic_load_explicit(&g_fw.max_err, memory_order_relaxed);
    while (magnitude > seen &&
           !atomic_compare_exchange_weak_explicit(&g_fw.max_err, &seen, magnitude, memory_order_relaxed, memory_order_relaxed)) {
    }
    atomic_fetch_add_explicit(&g_fw.anchors, 1, memory_order_relaxed);
    if (step) atomic_fetch_add_explicit(&g_fw.steps, 1, memory_order_relaxed);
done:
    atomic_store_explicit(&g_fw.writer, 0, memory_order_relaxed);
    atomic_store_explicit(&g_fw.lock, 0, memory_order_release);
}

static inline void fm_timespec(uint64_t ns, struct timespec *out) {
    out->tv_sec = (time_t)(ns / 1000000000ull);
    out->tv_nsec = (long)(ns % 1000000000ull);
}

static double fm_mhz(uint64_t mul) { return mul ? 1e3 * (double)(1ull << FM_SHIFT) / (double)mul : 0; }

// The calibration thread stays: once a second it reads the clock, which re-anchors it when no
// other caller has in the last second (an idle process: else the clock would coast on the
// measured rate for as long as nobody reads it, and the first read would carry the drift).
// EDEN_FAST_MONO_CHECK=1: it also compares the clock with clock_gettime (the narrowest of three
// calls: the kernel read its clock somewhere between the TSC reads before and after).
static void fm_keep(int check, double interval) {
    double worst = 0, sum = 0, width = 0, ahead = 0, behind = 0;
    unsigned count = 0;
    uint64_t last = fm_kernel_ns(), anchors = 0, retried = 0, steps = 0;
    for (;;) {
        const struct timespec pause = {1, 0};
        nanosleep(&pause, NULL);
        (void)fm_now();
        if (!check) continue;
        struct fm_sample s = {0, 0, UINT64_MAX};
        uint64_t end = 0;
        for (int i = 0; i < 3; ++i) {
            struct timespec ts;
            const uint64_t t0 = fm_tsc();
            __real_clock_gettime(CLOCK_MONOTONIC, &ts);
            const uint64_t t1 = fm_tsc();
            if (t1 - t0 < s.window) s = (struct fm_sample){t0, ts_ns(&ts), t1 - t0}, end = t1;
        }
        const double before = (double)(int64_t)(fm_at(s.t) - s.n), after = (double)(int64_t)(fm_at(end) - s.n);
        const double mid = (before + after) / 2;
        if (mid > worst || -mid > worst) worst = mid < 0 ? -mid : mid;
        if (before > ahead) ahead = before;     // ahead for sure: already at the call's start
        if (-after > behind) behind = -after;   // behind for sure: still at the call's end
        if (after - before > width) width = after - before;
        sum += mid;
        ++count;
        const uint64_t now = fm_kernel_ns();
        if ((double)(now - last) < interval * 1e9) continue;
        struct fm_anchor a;
        fm_load(&a);
        const uint64_t anchors_now = atomic_load_explicit(&g_fw.anchors, memory_order_relaxed);
        const uint64_t retried_now = atomic_load_explicit(&g_fw.retried, memory_order_relaxed);
        const uint64_t steps_now = atomic_load_explicit(&g_fw.steps, memory_order_relaxed);
        fprintf(stderr,
                "EDEN_FAST_MONO check %.0f s: fast - clock_gettime max |%.2f| us (mean %+.2f, calls %.2f us wide; "
                "surely ahead %.2f, behind %.2f us); re-anchors %llu (retried %llu, steps %llu), last %+.2f us, "
                "max |%.2f| us; slew %+.3f ppm (+ faster), TSC %.6f MHz\n",
                (double)(now - last) / 1e9, worst / 1e3, sum / count / 1e3, width / 1e3, ahead / 1e3, behind / 1e3,
                (unsigned long long)(anchors_now - anchors), (unsigned long long)(retried_now - retried),
                (unsigned long long)(steps_now - steps),
                (double)atomic_load_explicit(&g_fw.last_err, memory_order_relaxed) / 1e3,
                (double)atomic_exchange_explicit(&g_fw.max_err, 0, memory_order_relaxed) / 1e3,
                a.mul_base ? ((double)a.mul - (double)a.mul_base) / (double)a.mul_base * 1e6 : 0, fm_mhz(a.mul_base));
        fflush(stderr);
        anchors = anchors_now, retried = retried_now, steps = steps_now;
        worst = sum = width = ahead = behind = 0;
        count = 0;
        last = now;
    }
}

static void *fm_thread(void *arg) {
    (void)arg;
    unsigned eax, ebx, ecx, edx;
    if (!__get_cpuid(0x80000007, &eax, &ebx, &ecx, &edx) || !(edx & (1u << 8))) {
        fprintf(stderr, "EDEN_FAST_MONO: no invariant TSC, CLOCK_MONOTONIC from clock_gettime\n");
        return NULL;
    }
    const struct fm_sample s0 = fm_sample(16);
    const struct timespec pause = {0, 250000000};
    nanosleep(&pause, NULL);
    const struct fm_sample s1 = fm_sample(16);
    const uint64_t dn = s1.n - s0.n, dt = s1.t - s0.t;
    const uint64_t hz = dn ? (uint64_t)((unsigned __int128)dt * 1000000000ull / dn) : 0;
    if (dn < 200000000ull || s1.t <= s0.t || hz < 100000000ull || hz > 20000000000ull) {
        fprintf(stderr, "EDEN_FAST_MONO: the TSC is unusable (%llu ticks in %llu ns), CLOCK_MONOTONIC from clock_gettime\n",
                (unsigned long long)dt, (unsigned long long)dn);
        return NULL;
    }
    uint64_t rate = (uint64_t)(((unsigned __int128)dn << FM_SHIFT) / dt);
    // Test only (tools/check-fast-mono.py): start with the rate this many ppm off.
    const char *skew = getenv("EDEN_FAST_MONO_TEST_SKEW_PPM");
    if (skew != NULL) rate = (uint64_t)((double)rate * (1 + atof(skew) * 1e-6));
    g_fw.hz = hz;
    g_fw.min_window = s0.window < s1.window ? s0.window : s1.window;
    fm_ring_push(s0.t, s0.n);
    fm_ring_push(s1.t, s1.n);
    // steady_clock::now must be CLOCK_MONOTONIC in nanoseconds (libc++'s on a POSIX system).
    const uint64_t m0 = fm_kernel_ns();
    const int64_t steady = __real__ZNSt3__16chrono12steady_clock3nowEv();
    const uint64_t m1 = fm_kernel_ns();
    const int steady_same = steady >= (int64_t)m0 - 1000 && steady <= (int64_t)m1 + 1000;
    // The clock starts on the second sample: its TSC is the one before the call, so the clock is
    // ahead of the kernel's by less than the call's width, never behind.
    const struct fm_anchor first = {s1.t, s1.n, rate, hz, s1.n + (uint64_t)(((unsigned __int128)hz * rate) >> FM_SHIFT), rate};
    fm_publish(&first);
    atomic_store_explicit(&g_fm.next, s1.t + hz, memory_order_relaxed);
    atomic_store_explicit(&g_fm.on, 1, memory_order_release);
    atomic_store_explicit(&g_fm.steady, steady_same, memory_order_release);
    fprintf(stderr,
            "EDEN_FAST_MONO on: CLOCK_MONOTONIC%s from the TSC (%.6f MHz over %.0f ms; clock_gettime %.0f ns a call); "
            "EDEN_FAST_MONO=0 calls the kernel\n",
            steady_same ? " and steady_clock::now" : " (steady_clock::now is not the same clock: from the kernel)",
            (double)hz / 1e6, (double)dn / 1e6, (double)g_fw.min_window * 1e9 / (double)hz);
    fflush(stderr);
    const char *check = getenv("EDEN_FAST_MONO_CHECK");
    const char *seconds = getenv("EDEN_FAST_MONO_CHECK_S");
    fm_keep(check != NULL && check[0] != 0 && check[0] != '0', seconds != NULL && atof(seconds) >= 1 ? atof(seconds) : 60);
    return NULL;
}

static void fm_start(void) {
    static atomic_int started;
    if (atomic_exchange(&started, 1)) return;
    const char *value = getenv("EDEN_FAST_MONO");
    if (value != NULL && value[0] == '0') {
        fprintf(stderr, "EDEN_FAST_MONO=0: CLOCK_MONOTONIC from clock_gettime (the kernel)\n");
        return;
    }
    pthread_t thread;
    if (pthread_create(&thread, NULL, fm_thread, NULL) == 0) pthread_detach(thread);
}

// ---- the wrappers ---------------------------------------------------------------------------

int __wrap_clock_gettime(clockid_t clock, struct timespec *out) {
    if (clock == CLOCK_MONOTONIC && atomic_load_explicit(&g_fm.on, memory_order_acquire) && out != NULL) {
        if (__builtin_expect(sites_on(), 0) && !t_inside_chrono)
            count_site((uintptr_t)__builtin_return_address(0), KIND_FMONO);
        fm_timespec(fm_now(), out);
        return 0;
    }
    if (__builtin_expect(sites_on(), 0) && !t_inside_chrono) {
        const uint32_t kind = clock == CLOCK_MONOTONIC ? KIND_MONO
                              : clock == CLOCK_REALTIME ? KIND_REAL
                                                        : KIND_CGT + (uint32_t)clock;
        count_site((uintptr_t)__builtin_return_address(0), kind);
    }
    return __real_clock_gettime(clock, out);
}

int __wrap_gettimeofday(struct timeval *out, void *zone) {
    if (__builtin_expect(sites_on(), 0)) count_site((uintptr_t)__builtin_return_address(0), KIND_GTOD);
    return __real_gettimeofday(out, zone);
}

time_t __wrap_time(time_t *out) {
    if (__builtin_expect(sites_on(), 0)) count_site((uintptr_t)__builtin_return_address(0), KIND_TIME);
    return __real_time(out);
}

// std::chrono::steady_clock::now() and system_clock::now() (libc++, namespace std::__1): their
// time_point is one 64-bit count, returned in rax.
int64_t __wrap__ZNSt3__16chrono12steady_clock3nowEv(void) {
    if (atomic_load_explicit(&g_fm.steady, memory_order_acquire)) {
        if (__builtin_expect(sites_on(), 0)) count_site((uintptr_t)__builtin_return_address(0), KIND_FSTEADY);
        return (int64_t)fm_now();
    }
    if (__builtin_expect(!sites_on(), 1)) return __real__ZNSt3__16chrono12steady_clock3nowEv();
    count_site((uintptr_t)__builtin_return_address(0), KIND_STEADY);
    t_inside_chrono = 1;
    const int64_t now = __real__ZNSt3__16chrono12steady_clock3nowEv();
    t_inside_chrono = 0;
    return now;
}

int64_t __wrap__ZNSt3__16chrono12system_clock3nowEv(void) {
    if (__builtin_expect(!sites_on(), 1)) return __real__ZNSt3__16chrono12system_clock3nowEv();
    count_site((uintptr_t)__builtin_return_address(0), KIND_SYSTEM);
    t_inside_chrono = 1;
    const int64_t now = __real__ZNSt3__16chrono12system_clock3nowEv();
    t_inside_chrono = 0;
    return now;
}

// ---- EDEN_CLOCK_SITES' report ---------------------------------------------------------------

static const char *kind_name(uint32_t kind, char *buffer, size_t size) {
    static const char *const names[] = {"steady", "system", "mono", "real", "gtod", "time", "fmono", "fsteady"};
    if (kind < KIND_CGT) return names[kind];
    snprintf(buffer, size, "cgt%u", kind - KIND_CGT);
    return buffer;
}

static uint64_t g_seen[SITE_COUNT];   // the reporter's own: the counts at its last report

static void report(double seconds) {
    struct Row { uint32_t slot; uint64_t calls; } top[SITE_TOP];
    int used = 0;
    unsigned sites = 0;
    uint64_t total = 0, fast = 0;
    for (uint32_t i = 0; i < SITE_COUNT; ++i) {
        if (!atomic_load_explicit(&g_site_key[i], memory_order_relaxed)) continue;
        const uint64_t calls = atomic_load_explicit(&g_site_calls[i], memory_order_relaxed);
        const uint64_t delta = calls - g_seen[i];
        g_seen[i] = calls;
        if (!delta) continue;
        ++sites;
        total += delta;
        const uint32_t kind = atomic_load_explicit(&g_site_kind[i], memory_order_relaxed);
        if (kind == KIND_FMONO || kind == KIND_FSTEADY) fast += delta;
        // insertion into the top list (descending)
        int at = used < SITE_TOP ? used++ : SITE_TOP;
        if (at == SITE_TOP) {
            if (delta <= top[SITE_TOP - 1].calls) continue;
            at = SITE_TOP - 1;
        }
        while (at > 0 && top[at - 1].calls < delta) {
            top[at] = top[at - 1];
            --at;
        }
        top[at] = (struct Row){i, delta};
    }
    const uintptr_t begin = (uintptr_t)__eden_text_start, end = (uintptr_t)__eden_text_end;
    fprintf(stderr,
            "EDEN_CLOCK_SITES %.1f s: %.0f calls/s (~%.1f ms/s at 870 ns; %.0f/s more from the TSC), %u sites, %llu lost\n",
            seconds, (double)(total - fast) / seconds, (double)(total - fast) / seconds * 870e-6, (double)fast / seconds,
            sites, (unsigned long long)atomic_load_explicit(&g_site_lost, memory_order_relaxed));
    for (int k = 0; k < used; ++k) {
        const uintptr_t address = atomic_load_explicit(&g_site_key[top[k].slot], memory_order_relaxed);
        const int app = begin && address >= begin && address < end;
        char buffer[16];
        fprintf(stderr, "EDEN_CLOCK_SITE %2d %s%llx %s %.0f/s\n", k + 1, app ? "+" : "@",
                (unsigned long long)(app ? address - begin : address),
                kind_name(atomic_load_explicit(&g_site_kind[top[k].slot], memory_order_relaxed), buffer, sizeof(buffer)),
                (double)top[k].calls / seconds);
    }
    fflush(stderr);
}

static void *reporter(void *arg) {
    const double interval = *(const double *)arg;
    uint64_t last = fm_kernel_ns();
    for (;;) {
        const struct timespec pause = {(time_t)interval, (long)((interval - (double)(time_t)interval) * 1e9)};
        nanosleep(&pause, NULL);
        const uint64_t now = fm_kernel_ns();
        report((double)(now - last) / 1e9);
        last = now;
    }
    return NULL;
}

// Called by main once env.txt has been applied (headless/main.cpp): starts EDEN_FAST_MONO's
// calibration and, with EDEN_CLOCK_SITES=1, the sites' reporter.
void eden_clock_sites_start(void) {
    fm_start();
    static double interval = 10;
    const char *value = getenv("EDEN_CLOCK_SITES");
    if (value == NULL || value[0] == 0 || value[0] == '0' || sites_on()) return;
    const char *seconds = getenv("EDEN_CLOCK_SITES_S");
    if (seconds != NULL && atof(seconds) >= 0.5) interval = atof(seconds);
    pthread_t thread;
    if (pthread_create(&thread, NULL, reporter, &interval) != 0) return;
    pthread_detach(thread);
    atomic_store_explicit(&g_clock_sites_on, 1, memory_order_relaxed);
    fprintf(stderr, "EDEN_CLOCK_SITES on: the busiest of the clock's callers every %.1f s\n", interval);
}
