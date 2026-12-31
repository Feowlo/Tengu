// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The making of a compute shader's pipeline before its first dispatch, and further threads for it. Included by nvn_recompile.c before big_main (vk-specbig).

static int big_cs_known(uint64_t key); static void big_cost(uint64_t cpu_ns);
uint64_t vka_rc_stamp(void) { return NVN_RECOMPILE_STAMP; }   // (vka_pso_csstore.inc)
// (vk-specbig and its second thread) A compute shader's translation and pipeline; the code is given back
static void big_make_cs(const spec_item* it, int kind, uint64_t c0) {
    const int ah = ah_begin(it->key, kind);
    t_spec_pool = 1; t_spec_words = 0; spec_one(*it); t_spec_pool = 0; if (!it->learn) free(it->code);
    const uint64_t cpu = vka_sa_cpu_ns() - c0;
    if (t_spec_words) big_cost(cpu);
    ah_end(ah, kind, t_spec_words, cpu);
}
// ---------- More threads for the compute shaders the game set (EglantinePS5; DM_VK_SPEC_CS_THREADS, live, default 7; 2: one more; 1: none) ----------
// One pipeline takes 0.02-2.1 s, 0.41 s on average in a racing game: vk-specbig, never idle, makes 2.4 a second, and the game sets ~5,700 of them as it
// starts. Its CPU's other half is no second CPU, so the first two of these take the core no other thread is placed on (eden_compile_idle_cpus; none: these
// threads end), the others the guest cores' CPUs (eden_compile_guest_cpus: not core 3's), at the lowest priority, so a guest thread that wakes takes its
// CPU at once. The first begins one while more than BIG2_MIN wait, the memory pool is not at its floor (vka_pool_critical) and no draw waited for a
// compile in the last BIG2_QUIET_MS: in a stall the workers borrow those CPUs. The others only while the frames come easily on time as well
// (vka_calm_width: thread k from width k - 1 on) and the pool has its target free (vka_pool_low: a large compile takes up to ~100 MiB). They take no turn
// at the gate (DM_VK_CPU_GATE): their number is their bound, and one that ran would keep the next waiting for a second there. The last set first, as
// vk-specbig; the stage libraries, the pools' shaders and the mesh programs stay that thread's
enum { BIG2_MIN = 8, BIG2_QUIET_MS = 3000, BIG2_MOST = 6 };
unsigned long long eden_compile_idle_cpus(void) __attribute__((weak));     // headless/performance.cpp
unsigned long long eden_compile_guest_cpus(void) __attribute__((weak));
unsigned long long eden_compile_prepare_cpus(void) __attribute__((weak));
int eden_thread_cpu_set(unsigned long long cpus) __attribute__((weak));
static int g_sbig2_up; static sl_cond g_sbig2_cv = SL_COND_INIT;   // these threads (big2_main), under g_sa_mu
static void big2_wake(void) { sa_lock(); sl_cond_wake(&g_sbig2_cv, 1); sa_unlock(); }
static int big2_n(void) {   // how many of them
    if (!eden_compile_idle_cpus || !eden_thread_cpu_set) return 0;
    static _Atomic int free_core;   // (none where the guest cores share all of them: nothing is kept for these threads then)
    if (!free_core && !(free_core = eden_compile_idle_cpus() != 0)) return 0;
    const int n = VKA_ENV("DM_VK_SPEC_CS_THREADS", 7) - 1;
    return n < 0 ? 0 : n > BIG2_MOST ? BIG2_MOST : n;
}
// (DM_VK_SPEC_ROAM, live, default 1; 0: as before) In a menu that ran a minute at its full rate all seven threads together got 3 CPUs' time: four of them had
// only the guest cores' CPUs. While every frame came in time for so long that all of these run, and no draw waited for a compile for ten seconds, those four
// may take any of the preparation's CPUs, and the threads of the preparation work too while the pool has its target and DM_VK_PREPARE_JOB_MB free for each
// With DM_VK_CS_INTERP most of what these threads make is a translation: a few MiB and ~50 ms, not a compile's 100 MiB and 0.4 s. So the pool needs less
// free for them, and a draw that met a new shader keeps them waiting for less long (in a menu that ran at its full rate for 36 s, with the replay thread
// idle nine tenths of the time and 4,500 programs waiting, one thread worked)
static int big2_quiet_ms(int ms) { return vka_ip_on() ? ms / 10 : ms; }
static int big2_pool_low(void) { return vka_ip_on() ? vka_pool_free() >= 0 && vka_pool_free() < (int64_t)448 << 20 : vka_pool_low(); }
static int big2_roam(int k) {
    return k > 2 && VKA_ENV("DM_VK_SPEC_ROAM", 1) > 0 && eden_compile_prepare_cpus && vka_calm_width() >= BIG2_MOST - 1 && !vka_stalled_within(big2_quiet_ms(10000));
}
static int big2_more(int k) {
    const int64_t f = big2_n() == BIG2_MOST && big2_roam(k) && !vka_pool_low() && !vka_pool_critical() ? vka_pool_free() : 0;
    return f >= ((int64_t)VKA_ENV("DM_VK_POOL_TARGET_MIB", 768) + (int64_t)k * VKA_ENV("DM_VK_PREPARE_JOB_MB", 40)) << 20;
}
static int big2_may(int k) {   // (without g_sa_mu: the pool is asked)
    if (k > BIG2_MOST) return big2_more(k);
    if (k > big2_n() || vka_stalled_within(big2_quiet_ms(BIG2_QUIET_MS)) || vka_pool_critical()) return 0;
    return k == 1 || (vka_calm_width() >= k - 1 && !big2_pool_low());
}
// ---------- The compute shaders the queue has no room for, by reference (DM_VK_SPEC_CS_LATER, live, default 1; 0: not kept, as before) ----------
// The queue holds the shaders' code, 64 MiB at most, and 2,048 of them: 3,600 of 5,700 found no room. Of those the address and the control section are
// kept (40 bytes); at its turn the game's memory is read again, and what lies there must be the shader still (as lv_run). Only with these threads and room
// for what they make (vka_cs_store_full). The last set first, whichever of the two lists it is in. All under g_sa_mu
enum { LATER_N = 16384 };   // a power of two, at most half full
typedef struct { uint64_t key, data, set; const rc_control* control; int waits; } later_ent;
static later_ent g_later[LATER_N];   // by key
static struct { uint64_t set; int at; } g_later_st[LATER_N];   // those that wait, the last set on top (one with another time than its entry is stale)
static int g_nlater, g_nlater_st, g_later_waits; static unsigned g_later_gone;
static int big_later_n(void) { return g_later_waits; }
static int big_later_locked(const spec_item* it, uint64_t set) {   // 1 = kept
    if (big2_n() < 1 || VKA_ENV("DM_VK_SPEC_CS_LATER", 1) <= 0 || vka_cs_store_full() || !it->key) return 0;
    unsigned i = (unsigned)((it->key * 0x9E3779B97F4A7C15ull) >> 50) & (LATER_N - 1);
    while (g_later[i].key && g_later[i].key != it->key) i = (i + 1) & (LATER_N - 1);
    if (!g_later[i].key) { if (g_nlater >= LATER_N / 2) return 0; g_nlater++; }
    if (g_nlater_st == LATER_N) {   // (the stale ones out: at most half are not)
        int n = 0;
        for (int k = 0; k < g_nlater_st; k++) if (g_later[g_later_st[k].at].waits && g_later[g_later_st[k].at].set == g_later_st[k].set) g_later_st[n++] = g_later_st[k];
        g_nlater_st = n;
    }
    if (!g_later[i].waits) g_later_waits++;
    g_later[i] = (later_ent){it->key, it->data, set, it->control, 1};
    g_later_st[g_nlater_st].set = set; g_later_st[g_nlater_st++].at = (int)i;
    return 1;
}
static int later_top_locked(void) {   // the last set of them, or -1
    while (g_nlater_st) { const int at = g_later_st[g_nlater_st - 1].at; if (g_later[at].waits && g_later[at].set == g_later_st[g_nlater_st - 1].set) return at; g_nlater_st--; }
    return -1;
}
#include "nvn_recompile_prepare.inc"   // (DM_VK_PREPARE)
static void big_cost(uint64_t cpu_ns) { atomic_fetch_add(&g_big_ns, cpu_ns); atomic_fetch_add(&g_big_n, 1); }
static int big2_pick_locked(void) {   // (caller holds g_sa_mu) the queue's next one, or -1
    if (g_nsbig <= (prep_on() || load_on() ? 0 : BIG2_MIN)) return -1;
    int best = -1;
    for (int i = 0; i < g_nsbig; i++) if (!g_sbig[i].j && !g_sbig[i].it.learn && g_sbig[i].set && (best < 0 || g_sbig[i].set > g_sbig[best].set)) best = i;
    return best;
}
// The next one out of either list: 1 = *it (its code read, the caller's), counted in g_spec_busy; 0 = none; -1 = one that is no longer there
static int big2_take(spec_item* it) {
    // (DM_VK_CS_INTERP: room for the translation)
    const int left = !vka_ip_on() || (g_csk_bytes + (1u << 20) < (uint64_t)csk_mib() << 20 && atomic_load(&g_ncsk) < CSK_MAX);
    const int room = left && !vka_cs_store_full();
    sa_lock();
    const int at = big2_pick_locked(), l = room ? later_top_locked() : -1;
    if ((at < 0 && l < 0) || vka_stopping()) { sa_unlock(); return 0; }
    atomic_fetch_add(&g_spec_busy, 1);   // (vka_rc_park waits for it)
    if (at >= 0 && (l < 0 || g_sbig[at].set >= g_later[l].set)) {
        *it = g_sbig[at].it;
        memmove(&g_sbig[at], &g_sbig[at + 1], (size_t)(--g_nsbig - at) * sizeof g_sbig[0]);
        g_sbig_bytes -= it->size;
        sa_unlock();
        return 1;
    }
    const later_ent e = g_later[l]; g_later[l].waits = 0; g_later_waits--; g_nlater_st--;
    sa_unlock();
    uint32_t size = 0; uint8_t md[8], *const code = big_cs_known(e.key) ? NULL : rc_copy_code(e.data, e.control, &size);
    if (code) nvn_shader_hash(e.control->bytes, code, size, md);
    if (code && rc_key(vka_shlib_key(md)) == e.key) { *it = (spec_item){e.key, e.data, e.control, code, size, 1}; return 1; }
    free(code);
    sa_lock(); g_later_gone++; sa_unlock();
    atomic_fetch_sub(&g_spec_busy, 1);
    return -1;
}
static void big2_start_all(void) {   // (DM_VK_PREPARE) every one of them: those over big2_n() work only then
    sa_lock();
    for (; g_sbig2_up < PREP_THREADS; g_sbig2_up++) { t_sa_start[4]++; t_sa_starts = 1; }
    sl_cond_wake(&g_sbig2_cv, 1);
    sa_unlock();
}
static void big2_start_locked(void) {   // (caller holds g_sa_mu) one more waits
    atomic_store_explicit(&g_big_set_t, now_ns(), memory_order_relaxed); atomic_fetch_add_explicit(&g_big_sets, 1, memory_order_relaxed);
    if (g_nsbig <= BIG2_MIN && !g_later_waits) return;
    if (g_sbig2_up) sl_cond_wake(&g_sbig2_cv, 0);
    for (const int n = big2_n() && load_on() ? PREP_THREADS : big2_n(); g_sbig2_up < n; g_sbig2_up++) { t_sa_start[4]++; t_sa_starts = 1; }   // (at sa_unlock)
}
static void* big2_main(void* a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-specbig"); setpriority(PRIO_PROCESS, 0, 10);
    static _Atomic int nth; static _Atomic unsigned made; static _Atomic uint64_t cpu;
    const int k = atomic_fetch_add(&nth, 1) % PREP_THREADS + 1;
    const unsigned long long idle_cpus = eden_compile_idle_cpus(), cpus = !idle_cpus || k <= 2 || !eden_compile_guest_cpus ? idle_cpus : eden_compile_guest_cpus();
    const int placed = (cpus && !eden_thread_cpu_set(cpus)) || prep_on();
    VLOG("recompiler: thread %d more for the compute shaders' pipelines: %s (CPUs %#llx; DM_VK_SPEC_CS_THREADS)", k, placed ? "started" : "no CPU is free for it", cpus);
    if (!placed) return NULL;
    int idle = 0, wide = 0;   // wide: on the preparation's CPUs (its, or a loading's: DM_VK_LOAD_WIDE)
    while (!vka_stopping()) {
        const int prep = prep_on(), load = load_on(), all = prep || load, any = all || big2_roam(k);
        load_look(load);
        if (any != wide && !eden_thread_cpu_set(any ? eden_compile_prepare_cpus() : cpus ? cpus : eden_compile_prepare_cpus())) wide = any;
        if (k <= 5 && !vka_pool_critical() && vka_opt_cs_one()) continue;   // (DM_VK_CS_INTERP: what runs without its pipeline comes first)
        spec_item it; int got = all ? prep_enter() : big2_may(k); const int turn = all && got;   // turn: prep_leave gives it back
        const int gate = k == 1 && !(vka_ip_on() && vka_calm_width());
        if (got && !all && gate) { vka_cpu_gate_in(1); got = big2_may(k); }   // (DM_VK_CPU_GATE)
        if (got && (prep || VKA_ENV("DM_VK_LOAD_WIDE", 1) > 0) && prep_spec_one()) {   // (the vertex and pixel shaders first, then the last set)
            if (turn) prep_leave();
            if (k == 1) vka_cpu_gate_out();
            idle = 0;
            continue;
        }
        if (got) got = big2_take(&it);
        if (got <= 0) {
            if (turn) prep_leave();
            if (k == 1) vka_cpu_gate_out();
            if (got < 0) continue;
            if (!idle) { idle = 1; eden_heap_thread_idle(); }
            sa_lock(); if (!vka_stopping()) sa_cond_wait(&g_sbig2_cv, NULL); sa_unlock();   // (SL_COND_MAX_MS at most: a calmer moment wakes nobody)
            continue;
        }
        idle = 0;
        vka_prio_poll();
        const uint64_t c0 = vka_sa_cpu_ns();
        big_make_cs(&it, AH_SET, c0);
        const uint64_t sum = atomic_fetch_add(&cpu, vka_sa_cpu_ns() - c0); const unsigned n = atomic_fetch_add(&made, 1) + 1;
        if (!(n & (n - 1)) || n % 512 == 0) {
            sa_lock(); const int wait = g_nsbig, later = g_later_waits; const unsigned gone = g_later_gone; sa_unlock();
            VLOG("recompiler: the further threads made %u compute shaders' pipelines in %.1f s of CPU; %d wait, %d more by reference, %u of those no longer needed or there; "
                 "%d threads more now (DM_VK_SPEC_CS_THREADS)", n, sum / 1e9, wait, later, gone, vka_calm_width());
        }
        atomic_fetch_sub(&g_spec_busy, 1);
        if (turn) prep_leave();
        if (k == 1) vka_cpu_gate_out();
    }
    return NULL;
}
