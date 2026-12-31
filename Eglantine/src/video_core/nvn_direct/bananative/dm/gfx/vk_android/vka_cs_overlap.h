// SPDX-License-Identifier: GPL-3.0-or-later
// Included by vka_draw.c, before vka_dispatch.
//
// DM_VK_CS_OVERLAP (live, default 3; 0 = off): consecutive compute dispatches with no barrier between them, so the
// GPU may run them side by side. The replay ends every dispatch with a full barrier of its own (all commands to all
// commands), whatever the game asked for, which makes the GPU finish it before anything else starts: a frame that
// shades its surfaces with some 290 dispatches had 393 full barriers, of which the game had asked for about 60 at most.
// With the switch that barrier waits (vka_enc.c vka_enc_bar_defer): it is recorded before the next command of any
// kind (a draw, a copy, a clear, the game's own barrier), unless that is a dispatch which cs_conflict lets pass.
//
// 1: only dispatches that bind nothing but guest memory of known extent and share no written byte with those
//    waiting. They cannot see each other's results in either order.
// 2: textures, images, buffer textures, the texture pool read by index, addresses from memory and indirect
//    dispatches too. NVN orders two dispatches only by nvnCommandBufferBarrier, and the console's GPU runs them
//    side by side without one: a game that needs the order asks for it, and then a full barrier is recorded here.
//    Two dispatches that write the same image without a barrier therefore write different texels (a surface shaded
//    material by material). What the bindings show to need the order keeps the barrier even if the game did not ask:
//    a dispatch that reads what a waiting one writes or writes what it reads, and two that write the same buffer
//    (counters and lists that the second may read). A store to an address the program computes itself has no binding
//    and is not seen here: for it the game's own barriers alone count.
// 3: as 2, and two that write the same buffer may overlap: without a barrier of the game they overlap on the console too.
//
// Always with the barrier where it was: a dispatch whose shared memory lies in the replay's spill buffer or that has
// a write log of raw global memory (the replay's own memory, used again by the next dispatch), one that has an image
// to make, and one recorded outside the command encoder (DM_VK_ENC=0, a profiled frame, a worker's instance).
static int cs_level(void) { return VKA_ENV("DM_VK_CS_OVERLAP", 3); }
#ifndef VKA_NO_ENC
typedef struct { uint64_t a, e; } cs_range;   // bytes of guest memory, or an image: its address here with CS_IMG set
typedef struct { cs_range w[128], r[1024]; int nw, nr; } cs_set;
#define CS_IMG (1ull << 63)
enum { CS_UNKNOWN = 64 << 10 };   // a buffer whose size is not known counts as this many bytes (level 2 and up)
enum { CS_K_READ, CS_K_WRITE, CS_K_OWN, CS_K_N };
static uint64_t g_cs_kept[CS_K_N];   // barriers kept: a read of what was written or the other way, the same buffer written, not comparable
static cs_set g_cs_pend;   // what the dispatches whose barrier waits read and write
static int cs_add(cs_set *s, uint64_t a, uint64_t n, int w) {
    if (a + n < a || (w ? s->nw == 128 : s->nr == 1024)) return 0;
    if (w) s->w[s->nw++] = (cs_range){a, a + n}; else s->r[s->nr++] = (cs_range){a, a + n};
    return 1;
}
// The dispatch's ranges from the walk (g_wk stage 5): 1, or 0 when it binds something the comparison does not cover
static int cs_collect(cs_set *s, int level) {
    s->nw = s->nr = 0;
    if (g_wk.n[5] < 0 || (g_wk.pool[5] && (level < 2 || vka_tex_lazy_pending()))) return 0;
    const vka_res *r = g_wk.r[5];
    for (int i = 0; i < g_wk.n[5]; i++) {
        const int rw = (r[i].flags & DMSH_VK_BF_RW) != 0;
        switch (r[i].what) {
        case VKA_R_NULL: case VKA_R_C1: case VKA_R_SUPPORT: case VKA_R_DRV: case VKA_R_LOOP_GUARD: break;
        case VKA_R_BUF:
            if (!r[i].size && level < 2) return 0;
            if (!cs_add(s, r[i].addr, r[i].size ? r[i].size : CS_UNKNOWN, r[i].desc == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && rw)) return 0;
            break;
        case VKA_R_TEX: case VKA_R_IMG: {
            if (level < 2) return 0;
            if (r[i].tid <= 0) break;   // (a sampler alone)
            const int img = r[i].what == VKA_R_IMG; const void *im = NULL; vka_tref t = {0};
            int made = img ? vka_tex_id_made(r[i].tid, 1, &im) : vka_tex_id_pending_rec_t(r[i].tid, r[i].dim, &t) ? -1 : 1;
            if (!img && made > 0) { if (t.ok) im = t.im; else made = vka_tex_id_made(r[i].tid, 0, &im); }
            if (made < 0 || (made && !cs_add(s, (uint64_t)(uintptr_t)im | CS_IMG, 1, img && rw))) return 0;
            break; }
        case VKA_R_TBUF: {
            uint64_t a = 0, n = 0; uint32_t texel;
            if (level < 2) return 0;
            if (vka_tex_id_buffer(r[i].tid, r[i].desc == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, &a, &n, &texel) != VK_FORMAT_UNDEFINED && !cs_add(s, a, n, rw)) return 0;
            break; }
        case VKA_R_GMEM_MAP: if (level < 2) return 0; break;   // (its table is the replay's, filled on the CPU)
        default: return 0;
        }
    }
    return 1;
}
static int cs_meet(const cs_range *x, int nx, const cs_range *y, int ny, uint64_t skip) {   // skip: ranges of x with this bit are left out
    for (int i = 0; i < nx; i++) if (!(x[i].a & skip)) for (int k = 0; k < ny; k++) if (x[i].a < y[k].e && y[k].a < x[i].e) return 1;
    return 0;
}
static int cs_conflict(const cs_set *p, const cs_set *c, int level) {   // 1: the dispatch c needs the barrier after those waiting, p
    if (cs_meet(c->r, c->nr, p->w, p->nw, 0) || cs_meet(c->w, c->nw, p->r, p->nr, 0)) { g_cs_kept[CS_K_READ]++; return 1; }
    if (level < 3 && cs_meet(c->w, c->nw, p->w, p->nw, level == 2 ? CS_IMG : 0)) { g_cs_kept[CS_K_WRITE]++; return 1; }
    return 0;
}
// (EDEN_NX2_HMMA_SPLITK) the dispatch's own ranges: 1 when a written one overlaps any other (a copy of a workgroup could then read what another copy stores)
static int cs_self_conflict(const cs_set *c) {
    for (int i = 1; i < c->nw; i++) if (cs_meet(&c->w[i], 1, c->w, i, 0)) return 1;
    return cs_meet(c->w, c->nw, c->r, c->nr, 0);
}
static int cs_merge(cs_set *p, const cs_set *c) {   // (each written range once: a surface's image is written by every dispatch that shades it)
    int n = p->nw;
    for (int i = 0; i < c->nw; i++) {
        int k = 0; while (k < n && !(p->w[k].a <= c->w[i].a && c->w[i].e <= p->w[k].e)) k++;
        if (k == n) { if (n == 128) return 0; p->w[n++] = c->w[i]; }
    }
    if (p->nr + c->nr > 1024) return 0;
    memcpy(p->r + p->nr, c->r, (size_t)c->nr * sizeof c->r[0]); p->nr += c->nr; p->nw = n;
    return 1;
}
void vka_cs_stats(int say, uint64_t f, double n, uint64_t game_bars) {
    static uint64_t was[6];
    const uint64_t now[6] = {g_dispatches, vka_enc_overlaps(), g_cs_kept[CS_K_READ], g_cs_kept[CS_K_WRITE], g_cs_kept[CS_K_OWN], game_bars};
    double d[6]; for (int i = 0; i < 6; i++) { d[i] = (double)(now[i] - was[i]) / n; was[i] = now[i]; }
    if (say && d[0] > 0)
        VLOG("compute overlap up to frame %llu: per frame %.1f dispatches, %.1f with no barrier before them (DM_VK_CS_OVERLAP); barriers the replay kept: "
             "%.1f where one reads what the other writes, %.1f where both write a buffer, %.1f after a dispatch it cannot compare; the game's own barriers %.1f",
             (unsigned long long)f, d[0], d[1], d[2], d[3], d[4], d[5]);
}
#endif
