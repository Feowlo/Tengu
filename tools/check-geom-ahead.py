#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Which programs with a geometry shader are made ahead (nvn_recompile_geom.inc ga_expand, DM_VK_GEOM_AHEAD_SUB).

  python3 -I tools/check-geom-ahead.py [--cc cc]

Compiles the tables and ga_expand / ga_expand_sub. Checked, for random shaders and draws, against the rules written out
plainly: every pair the switch adds reads only what its vertex shader writes, captures nothing, belongs to a vertex shader
drawn with two partners and is asked for once; none is missing below the limit; with the switch off the pairs are those of
equal maps alone. And a role-playing game's fight (its input maps, a cold run): what is made ahead with and without.
"""
import argparse, re, subprocess, sys, tempfile
from pathlib import Path
SOURCE = Path(__file__).resolve().parent.parent / 'Eglantine/src/video_core/nvn_direct/nvn_recompile_geom.inc'
MAIN = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
typedef struct rc_control rc_control;
static int g_part;
#define VKA_ENV(k, d) (!strcmp(k, "DM_VK_GEOM_AHEAD_SUB") ? g_part : (d))
CODE
static uint32_t rnd; static uint32_t r(void) { rnd = rnd * 1664525u + 1013904223u; return rnd >> 8; }
static void reset(void) {
    memset(g_gsh, 0, sizeof g_gsh); memset(g_gpix, 0, sizeof g_gpix); g_ngsh[0] = g_ngsh[1] = g_nga = g_ga_left = g_ngm = 0;
}
static int put(int k, uint64_t map, int cap) { g_gsh[k][g_ngsh[k]] = (ga_sh){.key = (uint64_t)g_ngsh[k] + 1, .map = {map, 0}, .cap = (uint8_t)cap, .looked = -1}; return g_ngsh[k]++; }
static int asked(int v, int g) { const unsigned h = ga_pair_at(v, g); return g_gpix[h] ? 1 + g_ga[g_gpix[h] - 1].cls : 0; }
static int met(int v, int g) {   // (as vka_rc_geom_met) whether it was asked for before its draw
    const int had = asked(v, g);
    for (int i = 0; i < g_ngm; i++) if (g_gm[i].v == v && g_gm[i].g == g) return had;
    g_gm[g_ngm++] = (ga_met){(int16_t)v, (int16_t)g, 0, 0};
    if (g_gsh[0][v].partners < 2) g_gsh[0][v].partners++;
    if (g_gsh[1][g].partners < 2) g_gsh[1][g].partners++;
    if (!had) ga_pair_add(v, g, 0);
    return had;
}
static void random_rounds(void) {
    static uint8_t drawn[64][200];
    for (uint32_t seed = 1; seed < 300; seed++) {
        rnd = seed; reset(); memset(drawn, 0, sizeof drawn); g_part = seed & 1;
        for (int step = 0; step < 60; step++) {
            for (int k = (int)(r() % 4); k && g_ngsh[1] < 200; k--) put(1, r() & r() & 0xff, r() % 5 == 0);
            if (g_ngsh[0] < 64 && r() % 3 == 0) put(0, (r() | r()) & 0xff, 0);
            if (g_ngsh[0] && g_ngsh[1] && r() % 2) { const int v = (int)(r() % (unsigned)g_ngsh[0]), g = (int)(r() % (unsigned)g_ngsh[1]); (void)met(v, g); drawn[v][g] = 1; }
            ga_expand();
        }
        int left = 0;
        for (int v = 0; v < g_ngsh[0]; v++) {
            int n2 = 0; for (int g = 0; g < g_ngsh[1]; g++) n2 += asked(v, g) == 3;
            CHECK(n2 <= GA_SUB && n2 <= g_gsh[0][v].sub_n);
            for (int g = 0; g < g_ngsh[1]; g++) {
                const ga_sh *a = &g_gsh[0][v], *b = &g_gsh[1][g]; const int c = asked(v, g);
                const int fits = !b->cap && b->map[0] && !(b->map[0] & ~a->map[0]) && a->partners >= 2;
                int equal = 0;   // (the older rules)
                for (int i = 0; i < g_ngm; i++) { const ga_sh *ma = &g_gsh[0][g_gm[i].v], *mb = &g_gsh[1][g_gm[i].g];
                    equal |= g_gm[i].g == g && (b->cap || b->partners >= 2) && a->map[0] && ma->map[0] == a->map[0];
                    equal |= g_gm[i].v == v && (mb->cap || a->partners >= 2) && mb->map[0] && mb->cap == b->cap && mb->map[0] == b->map[0]; }
                if (c == 3) CHECK(g_part && fits);
                if (g_part && fits && n2 < GA_SUB) CHECK(c);
                if (equal || drawn[v][g]) CHECK(c && c < 3); else if (!g_part) CHECK(!c);
            }
        }
        for (int i = 0; i < g_nga; i++) { left += !g_ga[i].state; for (int j = 0; j < i; j++) CHECK(g_ga[i].v != g_ga[j].v || g_ga[i].g != g_ga[j].g); }
        CHECK(left == g_ga_left);
    }
}
// The input maps of the geometry shaders one small vertex shader was drawn with, in the order of a fight's draws; all of them were set before the first
static int fight(int part, int *pairs) {
    static const uint64_t in[] = {0xffffffffffff, 0xffffffffffff, 0xffffff30fff7, 0xffffffffffff, 0xffffffffffff, 0xffffff30fff7, 0xffffff30ffff, 0xffffffffffff, 0xffffff30fff7,
                                  0xfffffffffff7, 0xffffffffffff, 0xffffff30ffff, 0xffffff30ffff, 0xffffff30fff7, 0xffffff30ffff, 0xffffff30fff0, 0xfffffffffff0};
    enum { N = sizeof in / sizeof *in };
    int g[N], n = 0; reset(); g_part = part; const int v = put(0, 0xffffffffffff, 0);
    for (int i = 0; i < N; i++) g[i] = put(1, in[i], 0);
    for (int i = 0; i < 20; i++) put(1, 0xffull << 48 | 0xf, 0);   // (inputs it does not write: never its partners)
    for (int i = 0; i < N; i++) { n += !met(v, g[i]); ga_expand(); }
    *pairs = g_nga; return n;
}
int main(void) {
    random_rounds();
    int p0, p1; const int a = fight(0, &p0), b = fight(1, &p1);
    CHECK(b == 2 && a > b && p1 == p0);
    printf("geometry ahead PASS (299 random rounds; a fight's %d programs: %d not made ahead by equal inputs, %d by a part of what is written)\n", p1, a, b);
}
"""
def body(text, start):
    at = text.index(start); line = text.index('\n', at)
    return text[at:line + 1] if text[at:line].count('{') == text[at:line].count('}') else text[at:text.index('\n}\n', at) + 3]
def main():
    ap = argparse.ArgumentParser(); ap.add_argument('--cc', default='cc'); a = ap.parse_args()
    text = SOURCE.read_text(encoding='utf-8')
    types = text[text.index('enum { GA_SH ='):text.index('static pthread_mutex_t g_ga_mu')]
    code = types + ''.join(body(text, s) for s in ('static unsigned ga_hash(', 'static unsigned ga_pair_at(', 'static int ga_pair_add(', 'static int ga_same(',
                                                  'static void ga_expand_sub(', 'static void ga_expand(void)'))
    with tempfile.TemporaryDirectory(prefix='geom-ahead-') as d:
        (Path(d) / 'c.c').write_text(MAIN.replace('CODE', code))
        subprocess.run([a.cc, '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Wno-unused', str(Path(d) / 'c.c'), '-o', str(Path(d) / 'c')], check=True)
        return subprocess.run([str(Path(d) / 'c')]).returncode
if __name__ == '__main__': sys.exit(main())
