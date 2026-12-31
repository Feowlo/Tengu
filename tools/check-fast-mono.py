#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check EDEN_FAST_MONO (src/clock_sites.c: CLOCK_MONOTONIC from the TSC) on this machine.

  python3 -I tools/check-fast-mono.py [--seconds S] [--threads N] [--skew-seconds S]

The console build cannot be run here, but an x86-64 Linux has the same rdtsc and a CLOCK_MONOTONIC
to compare with. The source is built with the system compiler, linked with the console's wraps
(--wrap=clock_gettime ...), and hammered from many threads (by default twice the CPUs, so the
thread that re-anchors is preempted now and then) while the clock calibrates, switches from the
kernel's clock to the TSC and re-anchors once a second:

- every thread's reads (clock_gettime(CLOCK_MONOTONIC) and steady_clock::now, alternately) must
  never decrease, and each must be at least the largest value any thread published before it
  read (a shared maximum, loaded before the read): no step back within or across threads;
- every 64th read is bracketed by two reads of the real clock_gettime: the largest amount the
  fast clock was surely ahead (above the later real read) or behind (below the earlier) of it is
  the error, reported for the first 5 s (calibration) and after;
- now and then all threads stop for a while (no reads, so no re-anchor): the first read after
  is checked the same way (the clock coasts on the measured rate);
- a second run starts with the rate 200 ppm off (EDEN_FAST_MONO_TEST_SKEW_PPM): the slew must
  bring the error down within seconds.
Fails on any step back, or an error above 50 us (500 us in the skewed run's first 5 s).
Writes only to a temporary directory under /tmp. CC names the compiler (cc by default).
"""
import argparse, os, re, shutil, subprocess, sys, tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]
source = root / 'src/clock_sites.c'

PROGRAM = r'''
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

int __real_clock_gettime(clockid_t clock, struct timespec *out);
int64_t __wrap__ZNSt3__16chrono12steady_clock3nowEv(void);
void eden_clock_sites_start(void);
// libc++'s clocks (not in this program): what clock_sites.c calls as the real ones
int64_t __real__ZNSt3__16chrono12steady_clock3nowEv(void) {
    struct timespec t;
    __real_clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
int64_t __real__ZNSt3__16chrono12system_clock3nowEv(void) {
    struct timespec t;
    __real_clock_gettime(CLOCK_REALTIME, &t);
    return ((int64_t)t.tv_sec * 1000000000 + t.tv_nsec) / 1000;
}

static inline uint64_t fast(void) {   // through the wrapper (--wrap=clock_gettime)
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static inline uint64_t real(void) {
    struct timespec t;
    __real_clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static _Atomic uint64_t g_latest;
static atomic_int g_stop, g_paused, g_resumed;
static uint64_t g_start, g_warm;   // the test's start (real), the end of the first 5 s

struct stats {
    uint64_t reads, equal, back, max_back, cross, max_cross;
    int64_t ahead[2], behind[2];   // [0] the first 5 s, [1] after
    int64_t idle_ahead, idle_behind;
    uint64_t idle_checks;
};

static void bracket(struct stats *s, uint64_t *last, int idle) {
    const uint64_t r1 = real(), f = fast(), r2 = real();
    const int bucket = r1 >= g_warm;
    if (f > r2 && (int64_t)(f - r2) > s->ahead[bucket]) s->ahead[bucket] = (int64_t)(f - r2);
    if (f < r1 && (int64_t)(r1 - f) > s->behind[bucket]) s->behind[bucket] = (int64_t)(r1 - f);
    if (idle) {
        ++s->idle_checks;
        if (f > r2 && (int64_t)(f - r2) > s->idle_ahead) s->idle_ahead = (int64_t)(f - r2);
        if (f < r1 && (int64_t)(r1 - f) > s->idle_behind) s->idle_behind = (int64_t)(r1 - f);
    }
    if (f < *last) { ++s->back; if (*last - f > s->max_back) s->max_back = *last - f; }
    else if (f == *last) ++s->equal;
    *last = f;
}

static void *hammer(void *arg) {
    struct stats *s = arg;
    uint64_t last = 0;
    int seen_resume = 0;
    for (uint64_t i = 0; !atomic_load_explicit(&g_stop, memory_order_relaxed); ++i) {
        if (atomic_load_explicit(&g_paused, memory_order_relaxed)) {
            while (atomic_load_explicit(&g_paused, memory_order_relaxed)) usleep(1000);
        }
        const int resumed = atomic_load_explicit(&g_resumed, memory_order_relaxed);
        if (resumed != seen_resume) {   // the first read after an idle time
            seen_resume = resumed;
            bracket(s, &last, 1);
            continue;
        }
        const uint64_t published = atomic_load_explicit(&g_latest, memory_order_acquire);
        const uint64_t v = (i & 1) ? fast() : (uint64_t)__wrap__ZNSt3__16chrono12steady_clock3nowEv();
        ++s->reads;
        if (v < published) { ++s->cross; if (published - v > s->max_cross) s->max_cross = published - v; }
        if (v < last) { ++s->back; if (last - v > s->max_back) s->max_back = last - v; }
        else if (v == last) ++s->equal;
        last = v;
        if ((i & 15) == 0) {
            uint64_t seen = atomic_load_explicit(&g_latest, memory_order_relaxed);
            while (v > seen && !atomic_compare_exchange_weak_explicit(&g_latest, &seen, v, memory_order_release,
                                                                      memory_order_relaxed)) {
            }
        }
        if ((i & 63) == 0) bracket(s, &last, 0);
    }
    return NULL;
}

static double per_call(uint64_t (*clock)(void)) {
    const uint64_t a = real();
    uint64_t sink = 0;
    for (int i = 0; i < 2000000; ++i) sink += clock();
    const uint64_t b = real();
    if (sink == 1) puts("");
    return (double)(b - a) / 2000000;
}

int main(int argc, char **argv) {
    const double seconds = atof(argv[1]);
    const int threads = atoi(argv[2]);
    const double idle[] = {3, 10, 30};
    g_start = real();
    g_warm = g_start + 5000000000ull;
    pthread_t *ids = calloc((size_t)threads, sizeof *ids);
    struct stats *st = calloc((size_t)threads, sizeof *st);
    for (int k = 0; k < threads; ++k) pthread_create(&ids[k], NULL, hammer, &st[k]);
    usleep(20000);                 // the threads read the kernel's clock through the wrapper first
    eden_clock_sites_start();      // then the clock calibrates (250 ms) and switches to the TSC
    // Idle times: after a fifth, two fifths and three fifths of the run
    for (int phase = 0; phase < 5; ++phase) {
        usleep((useconds_t)(seconds / 5 * 1e6));
        if (phase < 3) {
            atomic_store(&g_paused, 1);
            usleep((useconds_t)(idle[phase] * 1e6));
            atomic_fetch_add(&g_resumed, 1);
            atomic_store(&g_paused, 0);
        }
    }
    atomic_store(&g_stop, 1);
    struct stats t = {0};
    for (int k = 0; k < threads; ++k) {
        pthread_join(ids[k], NULL);
        struct stats *s = &st[k];
        t.reads += s->reads, t.equal += s->equal, t.back += s->back, t.cross += s->cross;
        t.idle_checks += s->idle_checks;
        if (s->max_back > t.max_back) t.max_back = s->max_back;
        if (s->max_cross > t.max_cross) t.max_cross = s->max_cross;
        for (int b = 0; b < 2; ++b) {
            if (s->ahead[b] > t.ahead[b]) t.ahead[b] = s->ahead[b];
            if (s->behind[b] > t.behind[b]) t.behind[b] = s->behind[b];
        }
        if (s->idle_ahead > t.idle_ahead) t.idle_ahead = s->idle_ahead;
        if (s->idle_behind > t.idle_behind) t.idle_behind = s->idle_behind;
    }
    printf("RESULT reads=%llu equal=%llu back=%llu max_back=%llu cross=%llu max_cross=%llu "
           "ahead0=%lld behind0=%lld ahead=%lld behind=%lld idle_checks=%llu idle_ahead=%lld idle_behind=%lld "
           "fast_ns=%.1f real_ns=%.1f\n",
           (unsigned long long)t.reads, (unsigned long long)t.equal, (unsigned long long)t.back,
           (unsigned long long)t.max_back, (unsigned long long)t.cross, (unsigned long long)t.max_cross,
           (long long)t.ahead[0], (long long)t.behind[0], (long long)t.ahead[1], (long long)t.behind[1],
           (unsigned long long)t.idle_checks, (long long)t.idle_ahead, (long long)t.idle_behind, per_call(fast),
           per_call(real));
    return 0;
}
'''


def run(binary, seconds, threads, env_extra, label):
    env = dict(os.environ, EDEN_FAST_MONO='1', EDEN_FAST_MONO_CHECK='1', EDEN_FAST_MONO_CHECK_S='15', **env_extra)
    p = subprocess.run([binary, str(seconds), str(threads)], env=env, capture_output=True, text=True,
                       timeout=seconds + 120)
    for line in p.stderr.splitlines():
        print(f'  {label} | {line}')
    m = re.search(r'^RESULT (.*)$', p.stdout, re.M)
    if p.returncode or not m:
        print(p.stdout, p.stderr)
        raise SystemExit(f'{label}: the test program failed ({p.returncode})')
    r = {k: float(v) for k, v in (kv.split('=') for kv in m.group(1).split())}
    print(f'  {label}: {r["reads"]:.0f} reads by {threads} threads in {seconds} s, '
          f'{r["back"]:.0f} back (max {r["max_back"]:.0f} ns), {r["cross"]:.0f} below another thread\'s earlier '
          f'value (max {r["max_cross"]:.0f} ns), {r["equal"]:.0f} equal to the thread\'s previous;')
    print(f'    vs clock_gettime: surely ahead/behind {r["ahead0"]:.0f}/{r["behind0"]:.0f} ns in the first 5 s, '
          f'{r["ahead"]:.0f}/{r["behind"]:.0f} ns after; after idle times ({r["idle_checks"]:.0f} reads) '
          f'{r["idle_ahead"]:.0f}/{r["idle_behind"]:.0f} ns; a call {r["fast_ns"]:.1f} ns (kernel\'s {r["real_ns"]:.1f})')
    return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--seconds', type=float, default=150)
    ap.add_argument('--threads', type=int, default=2 * (os.cpu_count() or 4))
    ap.add_argument('--skew-seconds', type=float, default=40)
    a = ap.parse_args()
    cc = os.environ.get('CC', 'cc')
    work = Path(tempfile.mkdtemp(prefix='check-fast-mono.', dir='/tmp'))
    try:
        (work / 'test.c').write_text(PROGRAM)
        binary = work / 'test'
        wraps = ','.join(f'--wrap={s}' for s in ('clock_gettime', 'gettimeofday', 'time'))
        subprocess.run([cc, '-std=gnu17', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-pthread',
                        str(source), str(work / 'test.c'), f'-Wl,{wraps}', '-o', str(binary)], check=True)
        failures = []
        r = run(binary, a.seconds, a.threads, {}, 'run')
        s = run(binary, a.skew_seconds, a.threads, {'EDEN_FAST_MONO_TEST_SKEW_PPM': '200'}, 'skewed 200 ppm')
        for label, x, early in (('run', r, 50000), ('skewed', s, 500000)):
            if x['back'] or x['cross']:
                failures.append(f'{label}: the clock went back')
            if max(x['ahead0'], x['behind0']) > early:
                failures.append(f'{label}: error in the first 5 s above {early} ns')
            if max(x['ahead'], x['behind'], x['idle_ahead'], x['idle_behind']) > 50000:
                failures.append(f'{label}: error above 50 us')
        if failures:
            raise SystemExit('FAILED: ' + '; '.join(failures))
        print('fast-mono: OK')
    finally:
        shutil.rmtree(work, ignore_errors=True)


main()
