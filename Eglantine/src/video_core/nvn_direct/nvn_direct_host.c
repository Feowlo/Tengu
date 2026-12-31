// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The host functions Banana Native's NVN front end and Vulkan replay call (upstream's host in
// dm/host implements them for a game it runs natively), as Lichii has them: there is no native
// module table, cheat engine, frame generation or custom driver; the guest's memory is Lichii's.

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nvn_count.h"
#include "nvn_direct_front.h"

static uint64_t mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
// EglantinePS5 (DM_NOW_TSC=1, the default): now_ns from the invariant TSC instead of clock_gettime, which on the PS5 enters the kernel; the
// replay calls now_ns several times for each texture level it uploads (thousands in a burst of new textures). The TSC reading is
// anchored to CLOCK_MONOTONIC: once a second of TSC time one caller takes the real clock and re-anchors, keeping the value
// continuous at that point and steering the rate so the next second ends on the real clock (no step back, drift under a
// microsecond). The anchor is published with a sequence count (readers retry while it changes).
static inline uint64_t tsc_now(void) { uint32_t lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
static _Atomic uint32_t g_tsc_seq;
static _Atomic int g_tsc_on, g_tsc_busy;
static uint64_t g_tsc_base, g_tsc_ns, g_tsc_next;   // anchor: TSC, ns at it, TSC of the next re-anchor
static uint64_t g_tsc_mul;                          // ns per tick, 32.32 fixed point
static uint64_t g_tsc_per_s;
static inline uint64_t tsc_ext(uint64_t t, uint64_t base, uint64_t ns, uint64_t mul) {
    return ns + (uint64_t)(((unsigned __int128)(t - base) * mul) >> 32);
}
static void tsc_anchor(uint64_t t) {
    int z = 0;
    if (!atomic_compare_exchange_strong(&g_tsc_busy, &z, 1)) return;
    const uint64_t real = mono_ns(), t2 = tsc_now();
    const uint64_t cur = tsc_ext(t2, g_tsc_base, g_tsc_ns, g_tsc_mul);   // continuous here
    // the rate that lands on the real clock one second of ticks from now
    const uint64_t target = real + 1000000000ull;
    uint64_t mul = target > cur ? (uint64_t)(((unsigned __int128)(target - cur) << 32) / g_tsc_per_s) : g_tsc_mul / 2;
    if (mul < g_tsc_mul / 2) mul = g_tsc_mul / 2; else if (mul > g_tsc_mul * 2) mul = g_tsc_mul * 2;
    atomic_fetch_add_explicit(&g_tsc_seq, 1, memory_order_acq_rel);
    g_tsc_base = t2; g_tsc_ns = cur; g_tsc_mul = mul; g_tsc_next = t2 + g_tsc_per_s;
    atomic_fetch_add_explicit(&g_tsc_seq, 1, memory_order_release);
    atomic_store(&g_tsc_busy, 0);
    (void)t;
}
// A reader met the anchor while it changes: a few instructions, unless its writer lost its CPU there. On the PS5 a running thread keeps its CPU from the waiting
// ones of its own priority and below until it sleeps (docs/MEMORY-POOL-STUDY.md, "Wait loops that never sleep"), so after a short spin the reader sleeps. 1 = the
// kernel's clock instead: some 20 ms without the anchor (a signal handler that interrupted the writer on its own thread)
static __attribute__((noinline, cold)) int now_wait(unsigned *turns) {
    if (++*turns < 256) { __builtin_ia32_pause(); return 0; }
    const struct timespec nap = {0, 50000}; nanosleep(&nap, NULL);
    return *turns >= 256 + 400;
}
uint64_t now_ns(void) {
    if (!atomic_load_explicit(&g_tsc_on, memory_order_relaxed)) return mono_ns();
    for (unsigned turns = 0;;) {
        const uint32_t q = atomic_load_explicit(&g_tsc_seq, memory_order_acquire);
        if (__builtin_expect(q & 1, 0)) { if (now_wait(&turns)) return mono_ns(); continue; }
        const uint64_t base = g_tsc_base, ns = g_tsc_ns, mul = g_tsc_mul, next = g_tsc_next;
        const uint64_t t = tsc_now();
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&g_tsc_seq, memory_order_relaxed) != q) continue;
        if (t >= next) tsc_anchor(t);
        return tsc_ext(t >= base ? t : base, base, ns, mul);
    }
}
// Called once at device setup: measures clock_gettime and, with on, calibrates the TSC against it over ~20 ms and switches
// now_ns to it. Out: clock_gettime's cost (ns a call, from 2000 calls), the TSC rate (ticks a second; 0: not switched).
void now_ns_tsc_setup(int on, uint64_t *call_ns, uint64_t *tsc_hz) {
    const uint64_t a = mono_ns(); for (int i = 0; i < 2000; i++) (void)mono_ns(); const uint64_t b = mono_ns();
    *call_ns = (b - a) / 2001; *tsc_hz = 0;
    if (!on || atomic_load(&g_tsc_on)) return;
    const uint64_t n0 = mono_ns(), t0 = tsc_now(); uint64_t n1, t1;
    do { n1 = mono_ns(); t1 = tsc_now(); } while (n1 - n0 < 20000000ull);
    const uint64_t hz = (uint64_t)((unsigned __int128)(t1 - t0) * 1000000000ull / (n1 - n0));
    if (hz < 100000000ull) return;   // (no usable TSC)
    g_tsc_per_s = hz; g_tsc_mul = (uint64_t)(((unsigned __int128)1000000000ull << 32) / hz);
    g_tsc_base = tsc_now(); g_tsc_ns = mono_ns(); g_tsc_next = g_tsc_base + hz;
    atomic_store(&g_tsc_on, 1);
    *tsc_hz = hz;
}
uint64_t g_t0_ns;
__attribute__((constructor)) static void start_time(void) { g_t0_ns = now_ns(); }
// EglantinePS5: the GPU's clock is the console's system counter, the one the game's CPU reads too: a game sets its GPU's times beside the
// display's and its own. Counted from the app's start they lay hours apart, a game saw hours of spare time in every frame and slowed itself down.
// The host says the counter's time (nvn_direct_guest_clock) as the game starts and at every present; g_guest_plus_ns is what is missing.
static int64_t g_guest_plus_ns;
uint64_t guest_ns_of(uint64_t mono) { return mono - g_t0_ns + (uint64_t)__atomic_load_n(&g_guest_plus_ns, __ATOMIC_RELAXED); }
uint64_t guest_ns(void) { return guest_ns_of(now_ns()); }
void nvn_direct_guest_clock(uint64_t ns) {
    const int64_t off = (int64_t)(ns - guest_ns());
    if (off > 50000 || off < -50000) __atomic_fetch_add(&g_guest_plus_ns, off, __ATOMIC_RELAXED);   // (the reading's own jitter is left alone)
}

// The front end's slot table names (upstream's names.txt, nvn_thunks.S): Lichii's hook calls the
// implementations itself, so the thunks and their entry stubs are never run.
const char* nvn_names[NVN_NFUNC] = {
#include "nvn_names.inc"
};
void* nvn_thunk[NVN_NFUNC];
// The slot table tells implementations from these by address (nvn_dispatch.c nvn_direct_init), so
// each has a body of its own: identical ones are folded into one address by the Windows linker
// (/OPT:ICF), and every implementation wrapped for the big stack then read as a profiled one with
// no implementation behind it.
void dm_host_shutdown(const char* why);
void nvn_unimpl_entry(void) { dm_host_shutdown("nvn_unimpl_entry ran"); }
void nvn_prof_entry(void) { dm_host_shutdown("nvn_prof_entry ran"); }
void nvn_big_entry(void) { dm_host_shutdown("nvn_big_entry ran"); }

typedef struct module_t module_t;
module_t* g_mod;
int g_nmod;
module_t* module_of(const void* p) { (void)p; return NULL; }
const char* dm_module_dir(void) { return "."; }
void dm_backtrace(uint64_t fp) { (void)fp; }
int dm_detclock_enabled(void) { return 0; }
void dm_guest_frame_tick(void) {}
void dm_cheats_present(void) {}
// The replay's dump of the pipelines being made (vka_pso.c vka_pso_wait_dump): kept for the stall
// watchdog (vka_perf.c stall_main), which names them while the replay is stuck in one
typedef void (*wait_dump_fn)(void);
static _Atomic(wait_dump_fn) g_wait_dump;
void crash_set_wait_dump(wait_dump_fn fn) { atomic_store(&g_wait_dump, fn); }
wait_dump_fn crash_wait_dump_fn(void) { return atomic_load(&g_wait_dump); }
void dm_log(const char* file, int line, const char* func, const char* fmt, ...); // dm.h
// (headless/crash_report.cpp: the report's "reason" line; absent in the libraries' own checks)
__attribute__((weak)) void eden_crash_reason(const char* what, const char* why);
void dm_host_shutdown(const char* why) {
    if (eden_crash_reason) eden_crash_reason("graphics stopped: ", why ? why : "");
    dm_log(__FILE__, __LINE__, __func__, "[dm] FATAL the replay stops the emulator: %s", why ? why : "");
    abort();
}
int front_screen_max_fps(void) { return 0; }
void dm_vi_layer_crop(int c[4]) { c[0] = c[1] = c[2] = c[3] = 0; }
void* vka_driver_open(void) { return NULL; }
const char* vka_driver_tag(void) { return NULL; }
void nxhost_framegen_set(int on, int multiplier, int target_rate, int flow_pct) {
    (void)on; (void)multiplier; (void)target_rate; (void)flow_pct;
}
struct vka_img;
int vka_fg_frame(uint64_t serial, const int* crop, double period, uint64_t fence, struct vka_img** gen,
                 double* hold, double* out_period) {
    (void)serial; (void)crop; (void)period; (void)fence; (void)gen; (void)hold;
    if (out_period) *out_period = 0;
    return 0;
}

// Guest memory. The front end and the replay reach it through host pointers into Lichii's
// fastmem arena (the dispatch adds the arena's base to the game's addresses). Pages the guest has
// not mapped are inaccessible there: the readers that check for them (texture uploads from pool
// storage) read through the backing memory (nvn_direct_readable), which a concurrent unmap leaves
// readable. Write tracking is Lichii's (nvn_tracking.c): the replay's own fault and pre-write
// hooks are not installed.
void dm_fault_hook_register(int (*fn)(void* addr, int is_write, void* uc)) { (void)fn; }
void dm_guest_write_prep_register(void (*fn)(void* addr, size_t len)) { (void)fn; }
uint64_t dm_guest_unmapped(uintptr_t a, size_t n) {
    uint64_t c = 0;
#if defined(__PROSPERO__)
    // PS5: a page of a virtual pool is read through the pool's page table, not at its own
    // address (nvn_direct_readable): for the callers, who read in place when this says 0 and copy
    // with dm_guest_read_mapped otherwise, it counts as not mapped here.
    for (uintptr_t p = a & ~(uintptr_t)0xFFF; n && p < a + n; p += 0x1000) {
        const void* const s = nvn_direct_readable(p);
        c += !s || (nvn_direct_guest_of(p) == p && s != (const void*)p);
    }
#else
    for (uintptr_t p = a & ~(uintptr_t)0xFFF; n && p < a + n; p += 0x1000) c += !nvn_direct_readable(p);
#endif
    return c;
}
uint64_t dm_guest_read_mapped(void* dst, uintptr_t a, size_t n) {
    uint64_t c = 0;
    uint8_t* d = dst;
    for (uintptr_t p = a; p < a + n;) {
        uintptr_t e = (p & ~(uintptr_t)0xFFF) + 0x1000;
        if (e > a + n) e = a + n;
        const void* s = nvn_direct_readable(p);
        if (s) memcpy(d + (p - a), s, e - p);
        else { memset(d + (p - a), 0, e - p); c++; }
        p = e;
    }
    return c;
}
// EglantinePS5 (DM_VK_GUEST_READ_DIRECT, vka_tex.c): the bulk readers' way around the 64-bit fastmem window. An arena pointer reads through
// the window, which shows the game's memory only at a fault: once for a 2 MiB region, or once for each 16 KiB piece of a region
// that cannot be shown whole (a signal, the window's lock and a mapping call each; a 21 MiB texture took ~1,365 of them). The
// backing memory is the same bytes, mapped once for the whole session, never protected by write tracking, and a guest unmap or
// remap leaves it mapped: a read through a translation the guest changed meanwhile reads other bytes of the backing, as
// dm_guest_read_mapped's copies may, and never an inaccessible page. Nothing is kept: each call asks the guest's page table
// again (one lookup a 4 KiB page).
const void* dm_guest_run(uintptr_t a, size_t n, size_t* len) {
    *len = 0;
    if (!n || nvn_direct_guest_of(a) == a) return NULL;
    size_t k = 0x1000 - (a & 0xFFF);
    if (k > n) k = n;
    const uint8_t* const s = nvn_direct_readable(a);
    if (s == (const uint8_t*)a) return NULL;   // (no page table to ask: left to the window)
    *len = k;
    if (!s) return NULL;
    while (k < n && (const uint8_t*)nvn_direct_readable(a + k) == s + k) k += n - k < 0x1000 ? n - k : 0x1000;
    *len = k;
    return s;
}
// The placement swap's guest block (vka_mem.c): pools are not placed in Lichii.
void svc_guest_range(uint8_t** base, size_t* size) { *base = NULL; *size = 0; }
