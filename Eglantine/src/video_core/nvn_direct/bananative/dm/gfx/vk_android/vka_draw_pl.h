// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_PROG_LAST, live from a submission's start, default 1; 0: every draw resolves its stages and
// looks its layout up, as before; 2: check): the last draw's shaders again for a draw that binds the same programs.
// Included by vka_draw.c alone, at its top (its statistics line and vka_draw_sub_begin read the counts and the
// switch): once in each instance of it.
//
// A draw resolved each of its five stages (resolve: the tag, the program memo's set of four entries of ~100 bytes,
// vka_progsh_current with the state shaders' thread-local state, three copies of the program's shaders) and hashed
// its eight shader pointers for the layout memo's set of four 152-byte entries: 0.32 and 0.10 us a draw in an adventure game's
// village (run 480q), where 40 % of the draws keep even their whole pipeline key from the draw before.
// What resolve answers is decided by the programs bound to the five stages (a program that gets other shaders
// gets another serial, hle_nvn.c) and by what vka_progsh_current reads: the vertex inputs' types, the depth mode
// and, for a geometry shader's input, the draw's primitive. A draw with all of those as the last draw that
// resolved them here without a refused or missing shader takes that draw's five shaders (pl_take); one layout is
// kept the same way by its shaders (pl_layout). The draw's own changes of the shaders (a capture variant, the
// pixel shader of a draw that rasterizes nothing) come after, as before.
// 2: a draw that takes the last shaders resolves its stages as well and compares; a difference is counted, told
// (the first 8) and the resolved ones taken.
#pragma once
#include "vka.h"
#include "../nvn/nvn_mtl.h"
static int resolve(const prog_t *p, int st, vka_shader **out, unsigned *bad);   // vka_draw.c
static uint64_t pl_lmw_miss(void);   // vka_draw.c: the lookups the hashed layout memo did not hold (for the statistics line)
static struct { int valid, prim, dz; uint64_t vin; const prog_t *p[5]; uint64_t serial[5]; vka_shader *sh[5]; } g_pl;
static struct { int ok, compute; vka_shader *sh[VKA_NSTAGE]; vka_layout lay; } g_pll;
static int g_pl_on, g_pl_now;   // the switch, read at each submission's start (vka_draw_sub_begin); this draw took the last shaders
static uint64_t g_pl_hit, g_pl_miss, g_pl_bad, g_pll_hit, g_pll_miss;
static __attribute__((noinline)) int pl_check(const vka_dstate *d) {   // (DM_VK_PROG_LAST=2) 1: the stages resolve to the kept shaders
    vka_shader *sh[5] = {0}; unsigned bad = 0; int ok = 1;
    for (int st = 0; st < 5 && ok; st++) ok = resolve(d->bst[st], st, &sh[st], &bad);
    if (ok && !bad && !memcmp(sh, g_pl.sh, sizeof sh)) return 1;
    if (g_pl_bad++ < 8) VRED("program check (DM_VK_PROG_LAST=2): the last draw's shaders %016llx / %016llx are not what the stages resolve to now (%016llx / %016llx, resolved %d, refused %#x): resolved again",
                             g_pl.sh[0] ? (unsigned long long)g_pl.sh[0]->key : 0ull, g_pl.sh[1] ? (unsigned long long)g_pl.sh[1]->key : 0ull,
                             sh[0] ? (unsigned long long)sh[0]->key : 0ull, sh[1] ? (unsigned long long)sh[1]->key : 0ull, ok, bad);
    g_pl.valid = 0;
    return 0;
}
// (vka_draw, in place of the first stage to resolve) 5 with sh[0..4] the last draw's shaders, or 0: resolve them all
static inline int pl_take(const vka_dstate *d, int prim, vka_shader **sh) {
    g_pl_now = 0;
    if (!g_pl_on) return 0;
    int same = g_pl.valid && g_pl.vin == d->vin_types && g_pl.prim == prim && g_pl.dz == vka_depth_zero();
    for (int st = 0; st < 5 && same; st++) { const prog_t *const p = d->bst[st]; same = p == g_pl.p[st] && (!p || p->serial == g_pl.serial[st]); }
    if (!same || (__builtin_expect(g_pl_on >= 2, 0) && !pl_check(d))) { g_pl_miss++; return 0; }
    for (int st = 0; st < 5; st++) sh[st] = g_pl.sh[st];
    g_pl_hit++; g_pl_now = 1;
    return 5;
}
// (vka_draw, its five stages resolved with no shader refused or missing) kept for the next draw
static inline void pl_keep(const vka_dstate *d, int prim, vka_shader *const *sh) {
    if (!g_pl_on || g_pl_now) return;
    g_pl.valid = 1; g_pl.vin = d->vin_types; g_pl.prim = prim; g_pl.dz = vka_depth_zero();
    for (int st = 0; st < 5; st++) {
        const prog_t *const p = d->bst[st]; g_pl.p[st] = p; g_pl.serial[st] = p ? p->serial : 0; g_pl.sh[st] = sh[st];
        if (p && !p->serial) g_pl.valid = 0;   // (a program without a serial is kept by no memo: resolve_)
    }
}
// (layout_get) the last layout looked up, by its shaders: 1 with *out, or 0. pl_layout_keep: what the lookup found
static inline int pl_layout(vka_shader *const sh[VKA_NSTAGE], int compute, vka_layout *out) {
    if (!g_pl_on) return 0;
    if (!g_pll.ok || g_pll.compute != (compute != 0)) { g_pll_miss++; return 0; }
    for (int st = 0; st < VKA_NSTAGE; st++) if (g_pll.sh[st] != sh[st]) { g_pll_miss++; return 0; }
    *out = g_pll.lay; g_pll_hit++;
    return 1;
}
static inline void pl_layout_keep(vka_shader *const sh[VKA_NSTAGE], int compute, const vka_layout *lay) {
    if (!g_pl_on) return;
    for (int st = 0; st < VKA_NSTAGE; st++) g_pll.sh[st] = sh[st];
    g_pll.compute = compute != 0; g_pll.lay = *lay; g_pll.ok = 1;
}
