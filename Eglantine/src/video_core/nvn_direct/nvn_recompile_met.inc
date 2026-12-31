// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The look-ahead for stage libraries alone. Included by nvn_recompile_ahead.inc before the library jobs' part.

// EglantinePS5 (DM_VK_LIB_SCAN, live, default 1; 0: as before). The look-ahead started only at a draw with a stage to translate. Where every
// translation was there already (kept by an earlier run, or made when the game set the shader) and only the pipeline cache was cold, it never
// started, and the draws compiled their stage libraries one after another on the replay thread, the workers idle. Now the frame path also starts
// it when it is about to compile a stage library: the walk's other new programs get their libraries on the workers meanwhile. A program an
// earlier draw of the run resolved gets none from such a look-ahead: its pipelines were there, and its libraries may never be needed
static int met_on(void) { return VKA_ENV("DM_VK_LIB_SCAN", 1) > 0; }
enum { MET_N = 16384, MET_PROBE = 32 };
static _Atomic uint64_t g_met[MET_N];   // the serials of the programs the draws resolved; it only grows (full around a serial: that one is not known as met)
static _Thread_local int t_met_scan;    // the look-ahead under way was started for a library
static int met_find(uint64_t serial, int add) {
    unsigned i = (unsigned)((serial * 0x9E3779B97F4A7C15ull) >> 50) & (MET_N - 1);
    for (int n = 0; n < MET_PROBE; n++, i = (i + 1) & (MET_N - 1)) {
        uint64_t e = atomic_load_explicit(&g_met[i], memory_order_relaxed);
        if (!e && (!add || atomic_compare_exchange_strong(&g_met[i], &e, serial))) return 0;
        if (e == serial) return 1;
    }
    return 0;
}
void vka_sa_met(uint64_t serial) { if (serial) (void)met_find(serial, 1); }
static int met_no_lib(const prog_t* p) { return t_met_scan && met_find(p->serial, 0); }
// The frame path is about to compile a stage library (vka_pso.c lib_make, no lock held). Once a walk, as every look-ahead
void vka_sa_lib_miss(void) {
    if (!vka_sa_on() || !met_on() || vka_stopping()) return;
    const uint64_t t0 = now_ns(), j0 = atomic_load_explicit(&g_sa_c[SA_C_LJOB], memory_order_relaxed);
    t_met_scan = 1;
    const int walked = vka_exec_lookahead(NULL, 0);
    t_met_scan = 0;
    if (!walked) return;
    static _Atomic unsigned n; static _Atomic uint64_t jobs;
    const uint64_t made = atomic_load_explicit(&g_sa_c[SA_C_LJOB], memory_order_relaxed) - j0, all = atomic_fetch_add(&jobs, made) + made;
    const unsigned k = atomic_fetch_add(&n, 1) + 1;
    if (k <= 32 || !(k & (k - 1)))
        VLOG("shaders ahead: look-ahead %u for stage libraries, as a draw is about to compile one: %llu queued in %.2f ms (%llu so far; DM_VK_LIB_SCAN)", k,
             (unsigned long long)made, (now_ns() - t0) / 1e6, (unsigned long long)all);
}
// The run's shader of library job j. A translation an earlier run kept has none before its first draw: made here then, as the prewarm does (it
// goes into the table the draw looks in)
static vka_shader* sa_run_shader(const sa_job* j) {
    sl_lock(&g_mu);
    rc_ent* e = rc_find(&g_sh, j->slot);
    rc_shader* const r = e ? e->val : NULL;
    e = r ? NULL : rc_find(&g_disk, j->slot);
    const int kept = e && e->val;
    sl_unlock(&g_mu);
    if (r) return r->sh;
    return kept && met_on() ? vka_rc_by_key(j->key, j->gl_depth, 0, j->vin_types) : NULL;
}
