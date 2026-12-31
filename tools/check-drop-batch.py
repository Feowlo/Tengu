#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Many images let go of at once (vk_android/tex/tex_budget.inc drop_refs_locked, DM_VK_DROP_BATCH) against one after another.

  python3 -I tools/check-drop-batch.py [--cc cc]

Compiles the serial table (tex_table.inc) and drop_refs_one / drop_refs_locked with images that are freed at their last
reference (address sanitizer). Checked, for random tables with shared images and images held outside the table too: the
same mappings and images are left either way, no image is touched after it went, no mark stays on one that is left.
"""
import argparse, subprocess, sys, tempfile
from pathlib import Path
TEX = Path(__file__).resolve().parent.parent / 'Eglantine/src/video_core/nvn_direct/bananative/dm/gfx/vk_android/tex'
MAIN = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
typedef struct { int refs, going, uid; } vka_img; typedef struct { uint64_t serial; vka_img *im; } smap_ent;
static smap_ent *g_map; static size_t g_mapcap, g_mapn; static int g_batch, g_gone;
static int env(const char *k, int d) { return !strcmp(k, "DM_VK_DROP_BATCH") ? g_batch : d; }
#define VKA_ENV(k, d) env(k, d)
static void tgen_bump(uint64_t uid, uint64_t s) { (void)uid; (void)s; }
static size_t hslot(uint64_t s, size_t cap) { return (size_t)(s * 0x9E3779B97F4A7C15ull >> 20) & (cap - 1); }
static uint8_t left[60000];
static void unref_locked(vka_img *im) { CHECK(im->refs > 0); if (--im->refs) return; left[im->uid] = 0; g_gone++; free(im); }
CODE
static uint32_t rnd; static uint32_t r(void) { rnd = rnd * 1664525u + 1013904223u; return rnd >> 8; }
static double run(uint32_t seed, int batch, int n, uint8_t *imgs, uint8_t *maps) {
    g_batch = batch; g_gone = 0; rnd = seed; free(g_map); g_map = NULL; g_mapcap = g_mapn = 0; memset(left, 0, sizeof left);
    vka_img **all = calloc((size_t)n, sizeof *all), **c = calloc((size_t)n, sizeof *c); uint64_t s = 1; int nc = 0, *held = calloc((size_t)n, sizeof *held);
    for (int i = 0; i < n; i++) {
        all[i] = calloc(1, sizeof **all); all[i]->uid = i; left[i] = 1; held[i] = r() % 9 == 0; all[i]->refs = held[i];
        for (int k = 1 + (int)(r() % 3); k; k--) { map_put(s++, all[i]); all[i]->refs++; if (r() % 4 == 0) { map_put(s, all[i]); map_del(s++); } }
    }
    for (int i = 0; i < n; i++) if (r() % 8) c[nc++] = all[i];
    const clock_t t0 = clock(); drop_refs_locked(c, nc); const double ms = (double)(clock() - t0) * 1000 / CLOCKS_PER_SEC;
    for (uint64_t k = 1; k < s; k++) { const smap_ent *e = map_get(k); maps[k] = e != NULL; if (e) CHECK(e->im->refs > 0 && left[e->im->uid]); }
    for (int i = 0; i < n; i++) { imgs[i] = left[i]; if (left[i]) { CHECK(!all[i]->going && all[i]->refs > 0); free(all[i]); } }
    free(all); free(c); free(held); return ms;
}
int main(void) {
    static uint8_t im[2][60000], mp[2][400000];
    for (uint32_t seed = 1; seed < 60; seed++) {
        const int n = 1 + (int)(seed * 37 % 900);
        memset(mp, 0, sizeof mp); (void)run(seed, 0, n, im[0], mp[0]); const int gone = g_gone; (void)run(seed, 1, n, im[1], mp[1]);
        CHECK(gone == g_gone && !memcmp(im[0], im[1], (size_t)n) && !memcmp(mp[0], mp[1], sizeof mp[0]));
    }
    const double one = run(5, 0, 6000, im[0], mp[0]), many = run(5, 1, 6000, im[1], mp[1]);
    printf("drop batch PASS (6,000 images, address sanitizer: %.1f ms one after another, %.1f ms together)\n", one, many);
}
"""
def body(text, start):
    at = text.index(start); line = text.index('\n', at)
    return text[at:line + 1] if text[at:line].count('{') == text[at:line].count('}') else text[at:text.index('\n}\n', at) + 3]
def main():
    ap = argparse.ArgumentParser(); ap.add_argument('--cc', default='cc'); a = ap.parse_args()
    table, budget = (TEX / 'tex_table.inc').read_text(), (TEX / 'tex_budget.inc').read_text()
    code = ''.join([body(table, 'static smap_ent *map_get('), 'static void map_put(uint64_t s, vka_img *im);\n', body(table, 'static void map_grow(void) {'),
                    body(table, 'static void map_put(uint64_t s, vka_img *im) {'), body(table, 'static void map_del('),
                    body(budget, 'static void drop_refs_one('), body(budget, 'static void drop_refs_locked(')])
    with tempfile.TemporaryDirectory(prefix='drop-batch-') as d:
        (Path(d) / 'c.c').write_text(MAIN.replace('CODE', code))
        subprocess.run([a.cc, '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', str(Path(d) / 'c.c'), '-o', str(Path(d) / 'c')], check=True)
        return subprocess.run([str(Path(d) / 'c')]).returncode
if __name__ == '__main__': sys.exit(main())
