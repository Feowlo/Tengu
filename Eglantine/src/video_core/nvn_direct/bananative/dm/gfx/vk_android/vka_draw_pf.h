// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_DRAW_PF, live from a submission's start, default 15; 0: none, as before): the lines a draw's
// lookups read are asked for ahead, so that they come while the draw does other work and several at once, not each
// when its lookup stands on it. A prefetch changes nothing but the cache. Included by vka_draw.c alone, once in each
// instance of it. Bits:
//   1  after a stage's binding walk, unless its handles are those of its last walk (their lines were just read): each
//      texture binding's two memo entries (vka_tex.c vmemo, a 2 MiB table by ID and shape), its ID's version word,
//      its sampler's memo entry and version word. The draw's first pass over them (make_images) follows at once: its
//      lookups then find the lines on their way together.
//   2  when the draw's shaders are known: the two words of the kept-draw table (vka_drawn_tab, 256 KiB, by hash)
//      that the draw marks after its pipeline lookup.
//   4  at a texture bind that changes a slot (state_op): the bound ID's memo entries by the shape the ID was last
//      walked with (g_dpf_dim, 8 KiB, by the ID's low bits; none known: nothing asked), and its version word. That
//      is a few records before its draw: the whole draw path up to make_images lies between.
//   8  after make_images found no image to make, for the stages whose handles changed: the line of each bound image (vka_img.used, .scaled, .ufence) that the view lookups of
//      the sets write and read, with the pass, the key and the pipeline lookup between.
// Why: in an adventure game's village (run 480q, 3,080 draws of 5.5 textures) a binding's first lookup of the draw
// took 73 ns and its second, of the same entry, 24 ns with the two clock reads around it: ~50 ns is the entry's
// way into the cache, 0.3 us a draw of the 3 us.
#pragma once
#include "vka.h"

#ifndef vka_tex_pf   // (an instance names its own memo: vka_draw_i1.c ..)
void vka_tex_pf(int id, uint8_t dim, int sid);   // vka_tex.c: the memo lines of texture ID id with shape dim and of sampler ID sid (0: none)
#endif
void vka_tex_pf_im(const void *im);              // vka_tex.c: an image's lines a view lookup touches
static int g_dpf;                // the switch, read at each submission's start (vka_draw_sub_begin)
static uint32_t g_dpf_chg;       // (walk_all) the stages of this draw or dispatch whose handles are not those of their last walk
static uint16_t g_dpf_dim[4096]; // 0x100 | the shape texture ID (low 12 bits) was last walked with; 0: not walked yet
// (walk_all) a stage's walk results
static inline void dpf_walk(const vka_res *r, int n) {
    for (int i = 0; i < n; i++) {
        if ((r[i].what != VKA_R_TEX && r[i].what != VKA_R_IMG) || !(r[i].tid | r[i].sid)) continue;
        vka_tex_pf(r[i].tid, r[i].dim, r[i].sid);
        if (r[i].tid) g_dpf_dim[r[i].tid & 4095] = (uint16_t)(0x100 | r[i].dim);
    }
}
// (state_op) a texture slot takes handle h: texture ID | sampler ID << 20
static inline void dpf_bind(uint64_t h) {
    if (!(g_dpf & 4)) return;
    const int tid = (int)(h & 0xfffff); const uint16_t d = g_dpf_dim[tid & 4095];
    if (tid && d) vka_tex_pf(tid, (uint8_t)d, (int)(h >> 20));
}
// (vka_draw) the draw's two keys of the kept-draw table (kd_keys)
static inline void dpf_kd(const uint64_t k[2]) {
    if (!(g_dpf & 2)) return;
    for (int i = 0; i < 2; i++) if (k[i]) __builtin_prefetch(&vka_drawn_tab[k[i] & (VKA_DRAWN_N - 1)], 1);
}
// (make_images, its pass that makes nothing) a stage's memo lookups (g_wk.tk): the images they found
// (only the texture and image bindings' entries are this pass's: the others' are older draws')
static inline void dpf_ims(const vka_tref *tk, const vka_res *r, int n) {
    for (int i = 0; i < n; i++) if ((r[i].what == VKA_R_TEX || r[i].what == VKA_R_IMG) && r[i].tid && tk[i].ok && tk[i].im) vka_tex_pf_im(tk[i].im);
}
