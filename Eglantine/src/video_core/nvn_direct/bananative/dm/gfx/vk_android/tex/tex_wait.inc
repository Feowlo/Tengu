// tex_wait.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// Render targets the game registered in its texture pool and has not drawn to: they wait without an image (EglantinePS5).
// Owns: the list of the waiting IDs (g_tw) and the count of render targets made (g_tw_targets).
// Lock: g_tmu. vka_tex_lazy_pending reads g_ntw and g_tw_targets without it: an ID taken a draw later than it could be reads the null view until then.
// Threads: those of vka_tex_lazy_make.
// Entry points: tw_take (before a burst makes every pending ID), tw_wake (IDs whose target exists by now go back to the pending list), tw_due.
// Take care: an ID may be registered anew while it waits: its serial here is compared before anything is done with it.
//
// DM_VK_TEX_TARGET_WAIT_MIB (live, default 256; 0: off, as before). A shader that reads the pool by index has every pending ID's image made first. A game whose resolution
// moves registers its targets in every size and format it may ever use, thousands of them over the same storage: 29,036 IDs became 9,815 images in one frame of
// 6.8 s, 3.4 GiB of them such targets, and the pool ran dry (2026-12-30). A target nobody has drawn to holds nothing to read: with this many MiB or more of them
// in one burst they keep the null view and get their image when the game draws to them (its serial's, or one of the same storage and shape). Targets are told by the
// COMPRESSIBLE flag, as storage_mode does; those a game writes as shader images (IMAGE) are left alone.
static int shares_image(const tex_t *t);
typedef struct { int id; uint64_t serial; } tw_ent;
static tw_ent *g_tw; static int g_ntw, g_twcap; static unsigned g_tw_seen;
static int tw_target(int id) {   // (caller holds g_tmu) a pending ID of a render target without an image
    const treg_ent *e = &g_treg[id]; const tex_t *t = &e->t; vka_fmt f;
    return id < g_ntreg && t->serial && !e->img && !e->rel && t->mem && (t->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE) &&
           !(t->d.flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_SPARSE)) && vka_fmt_of(t->d.format, &f) && !compressed(&f) &&
           !map_get(t->serial) && !shares_image(t);
}
static int tw_due(void) { return g_ntw > 0 && atomic_load_explicit(&g_tw_targets, memory_order_relaxed) != g_tw_seen; }
static void tw_wake(void) {   // caller holds g_tmu
    if (!tw_due()) return;
    g_tw_seen = atomic_load_explicit(&g_tw_targets, memory_order_relaxed);
    int k = 0;
    for (int i = 0; i < g_ntw; i++) {
        const tw_ent w = g_tw[i];
        if (w.id >= g_ntreg || g_treg[w.id].t.serial != w.serial || g_tlflag[w.id]) continue;   // (registered anew, or pending again)
        if (tw_target(w.id)) { g_tw[k++] = w; continue; }
        dirty(&g_tlazy, &g_ntl, &g_tlcap, &g_tlflag, 1 << 20, w.id); g_tl_pending++;
    }
    g_ntw = k;
}
static void tw_take(void) {   // caller holds g_tmu
    const int64_t least = (int64_t)VKA_ENV("DM_VK_TEX_TARGET_WAIT_MIB", 256) << 20;
    if (least <= 0 || g_tl_pending < 500) return;
    uint64_t bytes = 0, plain = 0; int n = 0, np = 0;
    for (int i = 0; i < g_ntl; i++) {
        const int id = g_tlazy[i]; if (!g_tlflag[id] || id >= g_ntreg) continue;
        vka_fmt f;
        if (tw_target(id)) { n++; bytes += g_treg[id].t.L.size; }
        else if (vka_fmt_of(g_treg[id].t.d.format, &f) && !compressed(&f) && !f.astc_bw) { np++; plain += g_treg[id].t.L.size; }
    }
    const int take = bytes >= (uint64_t)least;
    static int nl; if (nl++ < 32)
        VLOG("texture burst: of %d waiting IDs %d are render targets nothing was drawn to (%.0f MiB of storage), %d other uncompressed ones (%.0f MiB): the targets %s (DM_VK_TEX_TARGET_WAIT_MIB)",
             g_tl_pending, n, bytes / 1048576.0, np, plain / 1048576.0, take ? "keep the null view until they are drawn to" : "get their images");
    if (!take) return;
    if (g_ntw + n > g_twcap) {
        tw_ent *p = realloc(g_tw, (size_t)(g_ntw + n) * sizeof *p); if (!p) return;
        g_tw = p; g_twcap = g_ntw + n;
    }
    for (int i = 0; i < g_ntl; i++) {
        const int id = g_tlazy[i]; if (!g_tlflag[id] || !tw_target(id) || g_ntw >= g_twcap) continue;
        g_tw[g_ntw++] = (tw_ent){id, g_treg[id].t.serial};
        g_tlflag[id] = 0; g_tl_pending--;
    }
}
