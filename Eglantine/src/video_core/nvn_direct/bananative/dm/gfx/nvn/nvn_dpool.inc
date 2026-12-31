// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see
// LICENSE in src/video_core/nvn_direct/bananative.
// nvn_dpool.inc, a part of hle_nvn.c: the numbers of the descriptor pools in the replay's tables. Lock: g_dpool_mu; dpool_base reads without it.
// EglantinePS5: 16 pools of a kind were all a run could have, finalized ones included, and every later one shared the first pool's numbers.
// A finalized pool keeps its
// numbers (command buffers recorded with it may still be replayed) until the table has no fresh ones for a new pool; the one finalized
// longest ago gives its extent then.
enum { NDPOOL = 256, DPOOL_TEX_IDS = 1 << 20, DPOOL_SAMP_IDS = 4096 * 4 };   // (the replay's tables: tex_tables.inc)
static struct dpool_base { const void *pool; int base, cap; unsigned gone; } g_tpb[NDPOOL], g_spb[NDPOOL];   // cap: the entries its extent holds
static int g_ntpb, g_nspb, g_tnext, g_snext;
static pthread_mutex_t g_dpool_mu = PTHREAD_MUTEX_INITIALIZER;
// → the pool's base (assigned at its first Initialize, or a fresh one when it is initialized again larger)
static int dpool_add(struct dpool_base *t, int *nt, int *next, const void *pool, int n, const char *kind) {
    pthread_mutex_lock(&g_dpool_mu);
    int i = 0; while (i < *nt && t[i].pool != pool) i++;
    const int cap = (n + 255) & ~255;
    const int ids = t == g_tpb ? DPOOL_TEX_IDS : DPOOL_SAMP_IDS;
    if (i < *nt) t[i].gone = 0;
    if ((i == *nt || cap > t[i].cap) && (*next + cap > ids || (i == *nt && *nt == NDPOOL))) {
        int k = -1; for (int j = 0; j < *nt; j++) if (t[j].gone && t[j].cap >= cap && (k < 0 || t[j].gone < t[k].gone)) k = j;
        if (k >= 0) {
            if (i < *nt) t[i].pool = NULL;   // (its smaller extent is nobody's now: free to be taken)
            if (i < *nt) t[i].gone = 1;
            t[k].gone = 0; t[k].pool = pool; const int b = t[k].base; pthread_mutex_unlock(&g_dpool_mu);
            static int said; if (said++ < 16) LOG("[nvn] a new pool (%s, %d entries) takes the numbers of a finalized one, from %d", kind, n, b);
            return b;
        }
    }
    if (i == *nt) {
        if (*nt == NDPOOL) { pthread_mutex_unlock(&g_dpool_mu); LOG("[RED] %s pools exceed %d: later ones share the first pool's numbering", kind, NDPOOL); return 0; }
        t[i] = (struct dpool_base){pool, *next, cap}; (*nt)++; *next += cap;
        if (i) LOG("[nvn] pool #%d (%s, %d entries): numbered from %d in the host table, separate from the earlier pools", i + 1, kind, n, t[i].base);
    } else if (cap > t[i].cap) {   // its old extent would run into the next pool's
        t[i].base = *next; t[i].cap = cap; *next += cap;
        LOG("[nvn] pool #%d (%s) initialized again with %d entries: numbered from %d in the host table", i + 1, kind, n, t[i].base);
    }
    int b = t[i].base; pthread_mutex_unlock(&g_dpool_mu); return b;
}
static void dpool_gone(struct dpool_base *t, const int *nt, const void *pool) {   // finalized
    static unsigned order = 1;
    pthread_mutex_lock(&g_dpool_mu);
    for (int i = 0; i < *nt; i++) if (t[i].pool == pool) { t[i].gone = ++order; break; }
    pthread_mutex_unlock(&g_dpool_mu);
}
static int dpool_base(const struct dpool_base *t, int nt, const void *pool) { for (int i = 0; i < nt; i++) if (t[i].pool == pool) return t[i].base; return 0; }
// the replay's bound pools (nvn_mtl.m state_op)
int nvn_dpool_base(const void *pool, int tex) { return tex ? dpool_base(g_tpb, g_ntpb, pool) : dpool_base(g_spb, g_nspb, pool); }
// The Android frame replayer (dm/gfx/vk_android/vka_replay.c), which runs in the host library without the game: a captured descriptor
// pool's bases, as its Initialize gave them
void nvn_dpool_base_set(const void *pool, int tex_base, int samp_base) {
    pthread_mutex_lock(&g_dpool_mu);
    if (g_ntpb < NDPOOL) g_tpb[g_ntpb++] = (struct dpool_base){pool, tex_base};
    if (g_nspb < NDPOOL) g_spb[g_nspb++] = (struct dpool_base){pool, samp_base};
    pthread_mutex_unlock(&g_dpool_mu);
}
