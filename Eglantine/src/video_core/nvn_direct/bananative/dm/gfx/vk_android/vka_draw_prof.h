// SPDX-License-Identifier: MIT
// EglantinePS5 (DM_VK_PROF): which draws are timed, and the line of what they took. Included by vka_draw.c alone, where
// vka_draw_prof stood: once in each instance of it (vka_draw_i1.c ..), after the counters it prints (g_pt, g_ps, g_pi,
// the push and fragment set counts).
// 1 = one draw in eight is timed, 2 = every draw (as 1 was). A timed draw reads the counter ~40 times (its nine phases,
// the walk, each image and driver segment of its sets), ~37 cycles each on the console's CPU: ~0.4 us of a 3 us draw.
// Which draws: a generator's top three bits, so no pattern of the frame's draws falls in step with it. The line's
// numbers are per timed draw, so they read as before. A dispatch is timed only with 2 (its walk and sets went into the
// draws' numbers).
static uint64_t g_pn_rng, g_pn_n;   // the generator; the draws timed since the last line
static inline void pn_begin(void) {
    if (!g_prof) { g_pn = 0; return; }
    g_pn_rng = g_pn_rng * 6364136223846793005ull + 1442695040888963407ull;
    g_pn = g_prof >= 2 || !(g_pn_rng >> 61);
    g_pn_n += (uint64_t)g_pn;
}
void vka_draw_prof(char *b, size_t n, double draws) {
    if (!g_prof || draws <= 0 || !g_pn_n) { if (n) b[0] = 0; return; }
    uint64_t f;
#if defined(__PROSPERO__)
    f = 1596300000ull;   // (the console's TSC: cntvct above)
#elif defined(__x86_64__)
    f = 1000000000ull;
#else
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
#endif
    const double timed = (double)g_pn_n, us = 1e6 / (double)f / timed, us_all = 1e6 / (double)f / draws; g_pn_n = 0;   // (us: per timed draw; us_all: per draw)
    static const char *nm[8] = {"resolve", "layout", "images+pass+key", "vertex input", "pipeline", "sets", "vertex buffers+dynamic", "draw"};
    const int every = g_prof >= 2;
    size_t o = 0; for (int i = 0; i < 8 && o < n; i++) o += snprintf(b + o, n - o, "%s%s %.2f", i ? ", " : "", nm[i], g_pt[i] * us);
    if (o < n) o += snprintf(b + o, n - o, "; pushes %.0f%% skipped as the last one", g_pd_skip + g_pd_push ? 100.0 * g_pd_skip / (double)(g_pd_skip + g_pd_push) : 0.0);
    g_pd_skip = g_pd_push = 0;
    if (o < n) o += snprintf(b + o, n - o, "; sets: walk %.2f, writes %.2f (driver segments %.2f, %.1f images %.2f), push %.2f", g_ps[0] * us, g_ps[1] * us, g_ps[3] * us, g_ps[5] / timed, g_ps[4] * us, g_ps[2] * us);
    if (o < n) o += snprintf(b + o, n - o, "; images+pass+key: walk %.2f, images %.2f, pass %.2f, key %.2f", g_pi[0] * us, g_pi[1] * us, g_pi[2] * us, g_pi[3] * us);
    memset(g_pi, 0, sizeof g_pi);
    { static uint64_t h0, m0; uint64_t h = g_fsc_hit - h0, m = g_fsc_miss - m0; h0 = g_fsc_hit; m0 = g_fsc_miss;
      if (o < n) o += snprintf(b + o, n - o, "; fragment sets: %.1f%% of draws, %.1f%% of those missed (a miss %.2f us)", 100.0 * (double)(h + m) / draws, h + m ? 100.0 * (double)m / (double)(h + m) : 0.0,
                               m ? (double)g_fsc_t * us_all * draws / (double)m : 0.0);
      static uint64_t d0; uint64_t dn = atomic_load(&g_n_destroyed);
      if (o < n) o += snprintf(b + o, n - o, ", %.0f%% of the misses seen in an earlier submission; %.2f views / buffers / samplers destroyed a draw",
                               g_fsx_hit + g_fsx_new ? 100.0 * (double)g_fsx_hit / (double)(g_fsx_hit + g_fsx_new) : 0.0, (double)(dn - d0) / draws);
      d0 = dn; g_fsx_hit = g_fsx_new = 0; }
    if (o < n) o += snprintf(b + o, n - o, "; %s", every ? "every draw timed (DM_VK_PROF=2)" : "one draw in 8 timed (DM_VK_PROF=1; 2: every draw)");
    g_fsc_t = 0;
    memset(g_ps, 0, sizeof g_ps);
    memset(g_pt, 0, sizeof g_pt);
}
