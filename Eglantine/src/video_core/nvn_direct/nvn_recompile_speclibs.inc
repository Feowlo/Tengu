// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_SPEC_LIBS_STALL, live, default 2; 0: as before): while a draw or dispatch waits, at most that many shader-ahead workers make the stage
// library of a shader the game has only set (an early job's, spec_finish), and the libraries and compute pipelines of the walk's own draws go before those in
// the queue. Included by nvn_recompile_ahead.inc (outside NVN_RECOMPILE_STAMP).
//
// Such a library takes 0.3-1.2 s and nothing waits for it, but the workers took them in the order they came. In a cold run (kb593, 19-26 s) six workers were
// inside those of pixel shaders no draw had met, while the replay thread compiled ten large compute programs of the frame one after another: 4.6 s
// in three frames. Outside a stall the CPU gate keeps their number down, and they are taken as before
static int sa_spec_most(void) { return VKA_ENV("DM_VK_SPEC_LIBS_STALL", 2); }
static int g_sa_spec_run;   // workers inside one (under g_sa_mu)
static int sa_spec_held(void) { const int n = sa_spec_most(); return n > 0 && g_sa_spec_run >= n && vka_stalled(); }   // (caller holds g_sa_mu)
// (caller holds g_sa_mu) The oldest library a worker may make now: NULL when there is none, or only held ones
static sa_job* sa_lib_next(void) {
    sa_job* j = g_sa_lhead;
    if (!j || !j->early || !sa_spec_held()) return j;
    while (j && j->early) j = j->next;
    return j;
}
static sa_job* sa_lib_take(void) {   // the same, out of the queue: its reference is the caller's
    sa_job* const j = sa_lib_next();
    if (!j) return NULL;
    sa_unqueue(&g_sa_lhead, &g_sa_ltail, j); j->inlib = 0;
    if (j->early) g_sa_spec_run++;
    return j;
}
// The workers (DM_VK_SHADER_AHEAD_THREADS, read once, at most 12; 6 before): on the PS5 as many as may have a CPU while a draw waits (DM_VK_STALL_GUEST)
#if defined(__PROSPERO__)
enum { SA_THREADS = 10 };
#else
enum { SA_THREADS = 6 };
#endif
static int sa_threads(void) {
    static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_SHADER_AHEAD_THREADS", SA_THREADS); if (v < 1) v = 1; if (v > 12) v = 12; }
    return v;
}
