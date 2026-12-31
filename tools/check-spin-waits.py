#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Waits for a thread that has lost its CPU (the author's measurements, "Wait loops that never sleep").

  python3 -I tools/check-spin-waits.py [source root]

The console's rule is modelled with one CPU for two threads: a running thread gives it up only when
it sleeps (nanosleep), never because another one waits, nor in sched_yield. In each case the holder
has lost the CPU inside the lock (or between the two counts of a sequence lock) and the waiter runs.
A waiter that only spins or yields keeps the CPU for good. The code is the sources' own, cut out of
their files. A case fails when the waiter is not through after two seconds. Writes only to a
temporary directory. CC and CXX name the compilers (cc and c++ by default).
"""
import os, subprocess, sys, tempfile
from pathlib import Path

root = Path(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).resolve().parents[1]).resolve()
video = 'Eglantine/src/video_core/'
dynarmic = 'Eglantine/src/dynarmic/src/dynarmic/'


def cut(path, first, end):
    text = (root / path).read_text(encoding='utf-8').replace('\r\n', '\n')
    start = text.index(first)
    return text[start:text.index(end, start)]


C_PART = r'''
#define _GNU_SOURCE
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/time.h>
#include <time.h>
// ---- src/clock_sites.c
int __real_clock_gettime(clockid_t c, struct timespec *t) { return clock_gettime(c, t); }
int __real_gettimeofday(struct timeval *t, void *z) { (void)t, (void)z; return 0; }
time_t __real_time(time_t *t) { return time(t); }
int64_t __real__ZNSt3__16chrono12steady_clock3nowEv(void) { return 0; }
int64_t __real__ZNSt3__16chrono12system_clock3nowEv(void) { return 0; }
#include "clock_sites.part"
void mono_hold(void) { atomic_store(&g_fm.next, UINT64_MAX); atomic_fetch_add(&g_fm.seq, 1); }
void mono_let_go(void) { atomic_fetch_add(&g_fm.seq, 1); }
void mono_wait(void) { (void)fm_now(); }
// ---- nvn_direct_host.c
#include "now_ns.part"
void now_hold(void) { g_tsc_next = UINT64_MAX; atomic_store(&g_tsc_on, 1); atomic_fetch_add(&g_tsc_seq, 1); }
void now_let_go(void) { atomic_fetch_add(&g_tsc_seq, 1); }
void now_wait_for_it(void) { (void)now_ns(); }
// ---- radv's memory trim
#define p_atomic_cmpxchg(p, o, n) __sync_val_compare_and_swap(p, o, n)
#define p_atomic_set(p, v) __atomic_store_n(p, v, __ATOMIC_SEQ_CST)
#define thrd_yield sched_yield
static void radv_ps5_sleep_us(unsigned us) { const struct timespec t = {0, us * 1000l}; nanosleep(&t, NULL); }
#include "trim.part"
void trim_hold(void) { radv_ps5_trim_acquire(); }
void trim_let_go(void) { radv_ps5_trim_release(); }
void trim_wait(void) { (void)radv_ps5_sleep_us; radv_ps5_trim_acquire(); radv_ps5_trim_release(); }
'''

CXX_PART = r'''
#include <atomic>
#include <chrono>
#include <cstdio>
#include <pthread.h>
#include <semaphore.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include "headless/guest_clock.h"
#include "headless/kernel_spin_lock.h"
#include "jit_lock.part"
#include "dynarmic/common/spin_lock.h"
#define __PROSPERO__ 1
namespace Dynarmic {
#include "spin_lock.part"
#undef __PROSPERO__

struct Cpu { sem_t free; std::atomic<int> through{0}; };
static thread_local Cpu* cpu;
extern "C" int nanosleep(const timespec* t, timespec*) noexcept(noexcept(::nanosleep(nullptr, nullptr))) {
    if (cpu) sem_post(&cpu->free);
    clock_nanosleep(CLOCK_MONOTONIC, 0, t, nullptr);
    if (cpu) while (sem_wait(&cpu->free)) {}
    return 0;
}
extern "C" int sched_yield() noexcept { return 0; } // (no other thread is let in)

extern "C" {
void mono_hold(); void mono_let_go(); void mono_wait();
void now_hold(); void now_let_go(); void now_wait_for_it();
void trim_hold(); void trim_let_go(); void trim_wait();
}
static Eden::KernelSpinLock kernel_lock;
static Dynarmic::Backend::X64::JitGroupLock jit_lock;
static Dynarmic::SpinLock monitor_lock;
struct Case { const char* name; void (*hold)(); void (*let_go)(); void (*wait)(); };
static const Case cases[] = {
    {"guest_clock.h Scale", [] { Eden::GuestClock::sequence.fetch_add(1); },
     [] { Eden::GuestClock::sequence.fetch_add(1); }, [] { (void)Eden::GuestClock::Scale(1); }},
    {"guest_clock.h SetRate", [] { (void)Eden::GuestClock::writing.test_and_set(); },
     [] { Eden::GuestClock::writing.clear(); }, [] { Eden::GuestClock::SetRate(Eden::GuestClock::kLowest); }},
    {"KernelSpinLock", [] { kernel_lock.lock(); }, [] { kernel_lock.unlock(); },
     [] { kernel_lock.lock(); kernel_lock.unlock(); }},
    {"JitGroupLock", [] { jit_lock.lock(); }, [] { jit_lock.unlock(); }, [] { jit_lock.lock(); jit_lock.unlock(); }},
    {"dynarmic SpinLock", [] { monitor_lock.Lock(); }, [] { monitor_lock.Unlock(); },
     [] { monitor_lock.Lock(); monitor_lock.Unlock(); }},
    {"clock_sites.c fm_now", mono_hold, mono_let_go, mono_wait},
    {"nvn_direct now_ns", now_hold, now_let_go, now_wait_for_it},
    {"radv memory trim", trim_hold, trim_let_go, trim_wait},
};
int main() {
    int failed = 0;
    for (const Case& c : cases) {
        auto* mine = new Cpu; // (a hung waiter keeps it)
        sem_init(&mine->free, 0, 1);
        c.hold(); // the holder has lost its CPU here
        sem_t running;
        sem_init(&running, 0, 0);
        std::thread([&, mine] {
            while (sem_wait(&mine->free)) {}
            cpu = mine;
            sem_post(&running);
            c.wait();
            cpu = nullptr;
            mine->through = 1;
            sem_post(&mine->free);
        }).detach();
        while (sem_wait(&running)) {}
        std::thread([&c, mine] { // the holder: goes on once it has the CPU
            while (sem_wait(&mine->free)) {}
            c.let_go();
            sem_post(&mine->free);
        }).detach();
        for (int i = 0; i < 2000 && !mine->through; ++i) usleep(1000);
        const bool ok = mine->through;
        failed += !ok;
        std::printf("%s: %s\n", ok ? "ok" : "FAIL (hung: the holder got no CPU)", c.name);
        std::fflush(stdout);
    }
    _exit(failed != 0);
}
'''

with tempfile.TemporaryDirectory(prefix='check-spin-waits-') as name:
    out = Path(name)
    (out / 'common').mkdir()
    (out / 'common/cpu_features.h').write_text('''#pragma once
#include <chrono>
namespace Common { struct Clock { long GetCNTPCT() const { return 1; } std::chrono::nanoseconds GetTimeNS() const { return {}; } };
inline Clock g_wall_clock; }
''')
    (out / 'clock_sites.part').write_text((root / 'src/clock_sites.c').read_text(encoding='utf-8'))
    host = video + 'nvn_direct/nvn_direct_host.c'
    # (clock_sites.c is in the same file: its own names are kept apart)
    (out / 'now_ns.part').write_text(
        'static uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); '
        'return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }\n' +
        cut(host, 'static inline uint64_t tsc_now(void)', '// Called once at device setup'))
    (out / 'trim.part').write_text(cut('tools/patch-radv-trim.py', 'static int radv_ps5_trim_lock;', '#define RADV_PS5_TRIM_TRACKED'))
    (out / 'jit_lock.part').write_text('namespace Dynarmic::Backend::X64 {\n' + cut(dynarmic + 'backend/x64/jit_group.h', 'class JitGroupLock {', 'class JitGroup {') + '}\n')
    lock = (root / dynarmic / 'common/spin_lock_x64.cpp').read_text(encoding='utf-8').replace('\r\n', '\n')
    (out / 'spin_lock.part').write_text(lock[lock.index('void SpinLock::Lock() noexcept'):])
    (out / 'c.c').write_text(C_PART)
    (out / 'main.cpp').write_text(CXX_PART)
    subprocess.run([os.environ.get('CC', 'cc'), '-O2', '-w', '-c', '-o', out / 'c.o', out / 'c.c'], check=True)
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-O2', '-w', f'-I{out}', f'-I{root}', f'-I{root}/Eglantine/src/dynarmic/src',
                    '-o', out / 'check', out / 'main.cpp', out / 'c.o', '-pthread'], check=True)
    raise SystemExit(subprocess.run([out / 'check']).returncode)
