#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The textures of a pool-reading shader made ahead of it (vka_tex.c pool_ahead, DM_VK_TEX_POOL_AHEAD): which, when and under which locks.

  python3 -I tools/check-tex-pool-ahead.py [--cc cc]

Compiles la_kind to pool_ahead out of vka_tex.c with stand-ins for the tables, the memory and the clock. Checked: nothing before a pool reader is known, with a busy
replay thread, too little memory, or less waiting time than asked; only full, mapped, block-compressed textures the tracker follows or the CPU cannot write; empty ones
looked at again, not for ever; a slice keeps to its time; the locks in their order, none held at the end; a texture let go of is not made again, a new one under its ID is.
"""
import argparse, os, re, subprocess, sys, tempfile
from pathlib import Path
SOURCE = Path(__file__).resolve().parent.parent / 'Eglantine/src/video_core/nvn_direct/bananative/dm/gfx/vk_android/vka_tex.c'
MAIN = r'''
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define VLOG(...) ((void)0)
static int g_switch = 1; static int env(const char *k, int d) { return !strcmp(k, "DM_VK_TEX_POOL_AHEAD") ? g_switch : d; }
#define VKA_ENV(k, d) env(k, d)
enum { NVN_TEXTURE_TARGET_BUFFER = 5, NVN_TEXTURE_FLAGS_LINEAR = 1, NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET = 2, NVN_TEXTURE_FLAGS_SPARSE = 4 };
enum { NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS = 1, NVN_MEMORY_POOL_FLAGS_VIRTUAL = 2 };
enum { ST_ZERO, ST_FILL, ST_TRACK, ST_SPARSE };
typedef struct { int comp; } vka_fmt;
typedef struct { uint64_t serial; struct { int samples, target, flags, format; } d; struct { uint64_t size; } L; uint8_t *mem; const void *pool; } tex_t;
typedef struct { tex_t t; uint8_t img, rel; uint64_t pgen; } treg_ent;
typedef void *VkCommandBuffer; typedef struct { int x; } VkWriteDescriptorSet; typedef struct { void *imageView; } VkDescriptorImageInfo;
static struct { int dev; } V; static void upd(int a, int b, VkWriteDescriptorSet *w, int c, void *d) { (void)a; (void)b; (void)w; (void)c; (void)d; }
static struct { void (*vkUpdateDescriptorSets)(int, int, VkWriteDescriptorSet *, int, void *); } vk = {upd};
enum { N = 6000 };
static treg_ent g_treg[N]; static int g_ntreg = N, g_tlazy[N], g_ntl; static uint8_t g_tlflag[N]; static int g_tl_pending, g_lazy_all, g_slot_batch, g_la_n; static uint32_t g_ntex_slots = N; static void *g_set = &g_treg;
static _Thread_local int t_la;
static uint8_t full[N], unmapped[N], untracked[N], noaccess[N], has_img[N], gpuw[N]; static int made_n[N];
static uint64_t g_now = 1000000000ull, g_free = 4000ull << 20; static int g_tmu_held, g_use;
static uint64_t now_ns(void) { return g_now; }
typedef int pthread_mutex; static int g_tmu;
static void TMU_LOCK(void) { CHECK(!g_tmu_held); g_tmu_held = 1; }
static void unlock(int *m) { (void)m; CHECK(g_tmu_held); g_tmu_held = 0; }
#define pthread_mutex_unlock unlock
static void nvn_pool_use(int on) { if (on) CHECK(!g_tmu_held && !g_use); g_use += on ? 1 : -1; CHECK(g_use >= 0); }
static int idx(const uint8_t *m) { return (int)((uintptr_t)m >> 8); }
static uint64_t nvn_pool_live(const void *p, unsigned *f, int *sp) { CHECK(g_use); if (f) *f = noaccess[(uintptr_t)p] ? NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS : 0; if (sp) *sp = 0; return 7; }
static const void *nvn_dirty_span(const void *m, uint64_t n) { (void)n; return untracked[idx(m)] ? NULL : m; }
static int vka_fmt_of(int f, vka_fmt *o) { o->comp = f; return 1; }
static int compressed(const vka_fmt *f) { return f->comp; }
static const void *map_get(uint64_t s) { return has_img[s % N] ? &g_treg : NULL; }
static int shares_image(const tex_t *t) { (void)t; return 0; }
static int gw_meets(const uint8_t *m, uint64_t n) { (void)n; return gpuw[idx(m)]; }
static int dm_guest_unmapped(uintptr_t m, uint64_t n) { (void)n; return unmapped[m >> 8]; }
static int cpuw_has(uint64_t s) { (void)s; return 0; }
static int looks[N];
static int storage_mode(const tex_t *t, const uint8_t *c, const vka_fmt *f, int w, int s) { (void)f; (void)w; (void)s; CHECK(g_use && g_tmu_held); looks[idx(c)]++; g_now += 20000; return !full[idx(c)] ? ST_ZERO : noaccess[(uintptr_t)t->pool] ? ST_FILL : ST_TRACK; }
static int mem_any_g(const uint8_t *m, uint64_t n) { (void)n; return full[idx(m)]; }
static int64_t pool_free_est(void) { return (int64_t)g_free; }
static void write_tex(int id, VkCommandBuffer cb, VkWriteDescriptorSet *w, VkDescriptorImageInfo *ii, int make) {
    (void)cb; (void)w; CHECK(make && t_la && g_tmu_held && !g_use && g_lazy_all == 1 && g_slot_batch == 1 && !g_tlflag[id]);
    CHECK(full[id] && !unmapped[id] && !gpuw[id] && (noaccess[id] || !untracked[id]) && g_treg[id].t.d.format && !g_treg[id].img);
    made_n[id]++; has_img[g_treg[id].t.serial % N] = 1; g_free -= g_treg[id].t.L.size; g_now += 60000 + g_treg[id].t.L.size / 5; ii->imageView = &V;
}
@CODE@
static uint64_t serials = 1;
static void reg(int id, uint64_t size) { g_treg[id] = (treg_ent){.t = {.serial = ++serials * N + (uint64_t)id, .d = {1, 1, 0, 1}, .L = {size}, .mem = (uint8_t *)((uintptr_t)id << 8), .pool = (void *)(uintptr_t)id}, .pgen = 7};
    has_img[id] = 0; if (!g_tlflag[id]) { g_tlflag[id] = 1; g_tl_pending++; g_tlazy[g_ntl++] = id; } }
static uint64_t longest;
static void run(int frames) { for (int i = 0; i < frames; i++) { const uint64_t t = g_now; pool_ahead(&V); CHECK(!g_tmu_held && !g_use && !g_lazy_all && !g_slot_batch && !t_la); if (g_now - t > longest) longest = g_now - t; g_now += 16666667; } }
static int total(void) { int n = 0; for (int i = 0; i < N; i++) n += made_n[i]; return n; }
int main(void) {
    for (int id = 1; id <= 3700; id++) { full[id] = 1; reg(id, 240u << 10); }
    full[10] = 0; full[11] = 0; unmapped[12] = 1; untracked[13] = 1; untracked[14] = noaccess[14] = 1; gpuw[15] = 1; g_treg[16].t.d.format = 0; g_treg[17].img = 1; g_treg[18].rel = 1; g_treg[19].t.d.flags = NVN_TEXTURE_FLAGS_LINEAR;
    run(100); CHECK(!total());                        // no pool reader known
    vka_tex_pool_expect(); g_switch = 0; run(100); CHECK(!total()); g_switch = 1;
    vka_rp_other_ns = 9000000; run(100); CHECK(!total()); vka_rp_other_ns = 300000;
    g_free = 2000ull << 20; run(100); CHECK(!total()); g_free = 4000ull << 20;   // 867 MiB waiting + 1536 > 2000
    g_now += 1000000000ull; run(55); CHECK(!total());                     // seen first now: 1 s of waiting
    run(8); CHECK(total() > 0 && total() < 400);
    full[11] = 1; gpuw[15] = 0; run(400);
    CHECK(total() == 3700 - 7); CHECK(made_n[14] == 1 && made_n[11] == 1 && made_n[15] == 1 && !made_n[10] && !made_n[12] && !made_n[13] && !made_n[16] && !made_n[17] && !made_n[18] && !made_n[19]);
    for (int i = 0; i < N; i++) CHECK(made_n[i] <= 1);
    CHECK(g_tl_pending == 7 && longest < 4400000);
    run(12000); CHECK(looks[10] <= 8);                // an empty one is not read for ever
    has_img[20] = 0; g_tlflag[20] = 1; g_tl_pending++; g_tlazy[g_ntl++] = 20; run(300); CHECK(made_n[20] == 1);   // let go of by the budget: left to the reader
    has_img[21] = 0; reg(21, 1u << 20); run(300); CHECK(made_n[21] == 2);                                         // another texture under the ID
    g_free = 1540ull << 20; for (int id = 4000; id < 4100; id++) { full[id] = 1; reg(id, 4u << 20); } run(300); CHECK(!made_n[4000] && g_free >= 1536ull << 20);
    g_free = 1541ull << 20; for (int id = 4000; id < 4100; id++) g_treg[id].t.L.size = 1; g_treg[4000].t.L.size = 3u << 20; g_treg[4001].t.L.size = 0; run(200); CHECK(made_n[4000] == 1 && g_free >= 1536ull << 20);   // (fits)
    printf("%d textures made ahead, the longest slice %.2f ms; 0 wrong\n", total(), longest / 1e6);
    return 0;
}
'''
def main():
    ap = argparse.ArgumentParser(); ap.add_argument('--cc', default=os.environ.get('CC', 'cc')); a = ap.parse_args()
    # (vka_tex.c with its parts, tex/*.inc, put in where they are included)
    s = re.sub(r'#include "(tex/\w+\.inc)"[^\n]*', lambda m: (SOURCE.parent / m[1]).read_text(encoding='utf-8'), SOURCE.read_text(encoding='utf-8'))
    b, e = s.index('static _Atomic int g_la_expect;'), s.index("// The pool's reader is here: what was made ahead of it")
    with tempfile.TemporaryDirectory() as d:
        c, x = os.path.join(d, 'check.c'), os.path.join(d, 'check')
        Path(c).write_text(MAIN.replace('@CODE@', s[b:e]), encoding='utf-8')
        subprocess.run([a.cc, '-O1', '-g', '-Wall', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-int-to-pointer-cast', '-fsanitize=address,undefined', '-o', x, c], check=True)
        return subprocess.run([x]).returncode
if __name__ == '__main__': sys.exit(main())
