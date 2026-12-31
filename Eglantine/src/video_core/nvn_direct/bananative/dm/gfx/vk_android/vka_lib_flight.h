// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_LIB_FLIGHT, live, default 1; 0: off): a stage library a speculative thread is making right now is waited for by the
// thread that needs the same one, not compiled a second time beside it. Included by vka_pso.c after its library owners' table (g_lown), once.
// A speculative library is made outside the map, for the pipeline cache alone, so nobody saw it under way: in a tactics game c8ae357992a5993d's
// fragment library (160-195 ms) was begun again by the look-ahead 60-110 ms after the speculative thread had begun it, in each of runs fe477,
// fe479 and fe481, and the draw waited 23-44 ms for the second one, up to 70 ms after the first was done. Waited for, the second is a pipeline
// cache hit. The makers stand in g_lown under a kind of their own; a full table names no one, and that library is made twice, as before.
// Everything under g_mu but lf_wait and lf_end, which take it.
enum { LF_KIND = 0x40 };
static int lf_on(void) { return VKA_ENV("DM_VK_LIB_FLIGHT", 1) > 0; }
static void lf_begin(int kind, uint64_t h) { if (lf_on() && !lown_get(kind | LF_KIND, h)) lown_set(kind | LF_KIND, h, (int)gettid()); }
static void lf_end(int kind, uint64_t h) {   // (made, or refused: nothing is left to wait for)
    pso_lock();
    if (lown_get(kind | LF_KIND, h) == (int)gettid()) { lown_clear(kind | LF_KIND, h); pthread_cond_broadcast(&g_lib_cv); }
    pthread_mutex_unlock(&g_mu);
}
// Who a thread waiting for the map's library waits for in effect: the speculative maker while the map's own waits for it
static int lf_maker(int kind, uint64_t h) { const int spec = lown_get(kind | LF_KIND, h); return spec ? spec : lown_get(kind, h); }
static void lf_follow(int kind, uint64_t h, int *tid, int *tok) {   // (after a wake: the raise goes to the one it is waited on now)
    const int now = lf_maker(kind, h);
    if (now == *tid) return;
    if (*tok) vka_unboost(*tid, *tok);
    *tid = now; *tok = vka_boost(now);
}
// Before the calling thread makes the library: another thread's speculative one of the same key let finish first
static void lf_wait(int kind, uint64_t h) {
    static _Atomic unsigned n; static _Atomic uint64_t sum;
    if (t_lib_fast || !lf_on()) return;   // (a library made without optimization on the frame path is done sooner than the whole one)
    pso_lock();
    const int tid = lown_get(kind | LF_KIND, h);
    if (!tid || tid == (int)gettid()) { pthread_mutex_unlock(&g_mu); return; }
    const uint64_t t0 = now_ns(); const int tok = vka_boost(tid);
    while (lown_get(kind | LF_KIND, h) == tid) { pthread_cond_wait(&g_lib_cv, &g_mu); pso_owned(); }
    pthread_mutex_unlock(&g_mu);
    if (tok) vka_unboost(tid, tok);
    const uint64_t ns = now_ns() - t0, all = atomic_fetch_add(&sum, ns) + ns; const unsigned k = atomic_fetch_add(&n, 1) + 1;
    if (t_frame) vka_wait_note(VKA_W_LIB, ns, tok);
    if (k <= 32 || !(k & (k - 1))) VLOG("%s library (vertex %016llx, fragment %016llx): a speculative thread's of the same key waited for, %.1f ms%s (DM_VK_LIB_FLIGHT; %u so far, %.1f ms)",
                                        g_lib_name[kind], (unsigned long long)t_lib_vs, (unsigned long long)t_lib_fs, ns / 1e6, t_frame ? " on the frame path" : "", k, all / 1e6);
}
