// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_SPEC_TEXINT, live, default 1; 0: off, as before): a translation made without a draw takes a texture
// as one of an integer format where draws showed one. Included by nvn_recompile_disk.inc, before nvn_recompile_ahead.inc.
// Without a draw a handle names no texture, so "is its format an integer one?" was answered no; a draw whose texture
// has one took no such translation and its library was compiled on the frame path (a pixel shader of 50,000-60,000
// SPIR-V words: 110-140 ms). Games put such a texture at the same place of a constant buffer in every shader of a
// kind, so the place tells: each look of a draw at a kept translation (gen_check) says what the texture at a place
// the translation asked about is, and a place is taken as an integer texture's while more draws showed it one than
// another. The guess is logged as the question's answer (kind 7, type NVN_DIRECT_TEXQ_AS_INTEGER), so a draw takes
// the translation only when its texture HAS an integer format (ti_answer): a wrong guess costs the work alone, as a
// wrong "no" did. Places no draw showed an integer texture at are answered as before.
enum { TI_N = 512, TI_C_GUESS = 0, TI_C_RIGHT, TI_C_WRONG, TI_C_PLACES, TI_C_FLOAT, TI_C_N };
static struct { _Atomic uint64_t key; _Atomic uint32_t yes, no; } g_ti[TI_N];   // a place: draws that showed an integer format there, and another
static _Atomic unsigned g_ti_c[TI_C_N];   // guesses made; draws they were right for, wrong for; places with an integer texture; draws that took a "no" with an integer one

// a: the handle's banks and shifts, b and c: its words' offsets (gen_note's)
static uint64_t ti_key(uint32_t a, uint32_t b, uint32_t c) {
    const uint64_t k = 0x9E3779B97F4A7C15ull;
    return (((uint64_t)a * k ^ b) * k ^ c) * k | 1;
}
static int ti_slot(uint64_t key, int add) {   // the place's entry or -1; any thread
    for (unsigned i = (unsigned)(key >> 40) & (TI_N - 1), n = 0; n < 16; n++, i = (i + 1) & (TI_N - 1)) {
        uint64_t have = atomic_load_explicit(&g_ti[i].key, memory_order_acquire);
        if (have == key) return (int)i;
        if (have) continue;
        if (!add) return -1;
        if (atomic_compare_exchange_strong(&g_ti[i].key, &have, key)) { atomic_fetch_add(&g_ti_c[TI_C_PLACES], 1); return (int)i; }
        if (have == key) return (int)i;
    }
    return -1;
}
static void ti_line(void) {
    VLOG("shaders ahead: textures taken as integer ones without a draw (DM_VK_SPEC_TEXINT): %u guesses in translations; at their draws right %u times, wrong %u times; %u places a draw showed one at; "
         "draws that took a translation with a float declaration for one %u (DM_VK_TEX_INT_FLOAT)",
         atomic_load(&g_ti_c[TI_C_GUESS]), atomic_load(&g_ti_c[TI_C_RIGHT]), atomic_load(&g_ti_c[TI_C_WRONG]), atomic_load(&g_ti_c[TI_C_PLACES]), atomic_load(&g_ti_c[TI_C_FLOAT]));
}
// (nvn_direct_shader_source::assume_integer) The texture of handle words w in a translation without a draw: 1 = an integer one
static int ti_assume(void* ctx, const uint32_t w[6]) {
    (void)ctx;
    if ((w[0] | w[3]) > 0xff || VKA_ENV("DM_VK_SPEC_TEXINT", 1) <= 0) return 0;
    const int i = ti_slot(ti_key(w[0] | w[3] << 8 | (w[2] & 31) << 16 | (w[5] & 31) << 24, w[1], w[4]), 0);
    if (i < 0 || atomic_load_explicit(&g_ti[i].yes, memory_order_relaxed) <= atomic_load_explicit(&g_ti[i].no, memory_order_relaxed)) return 0;
    const unsigned n = atomic_fetch_add(&g_ti_c[TI_C_GUESS], 1) + 1;
    if (!(n & (n - 1))) ti_line();
    return 1;
}
// (gen_check) A draw looks at a kept translation's question about the texture at a place: target t (-1: none bound) and NVN format f
static void ti_met(uint32_t a, uint32_t b, uint32_t c, uint32_t question, int t, int f) {
    vka_fmt vf;
    if ((question & 0xff) != NVN_DIRECT_TEXQ_INTEGER || t < 0 || f < 0 || VKA_ENV("DM_VK_SPEC_TEXINT", 1) <= 0 || !vka_fmt_of(f, &vf)) return;
    const int integer = vf.kind == 1 || vf.kind == 2, i = ti_slot(ti_key(a, b, c), integer);
    if (i < 0) return;   // (no draw showed an integer texture there, or the table is full: answered as before)
    const uint32_t yes = atomic_fetch_add(integer ? &g_ti[i].yes : &g_ti[i].no, 1) + (integer ? 1 : 0);
    if (integer && yes == 1)
        VLOG("shaders ahead: the texture at c%u + %#x has an integer format at a draw (NVN format %#x): translations without a draw take it as one while most draws show one there (DM_VK_SPEC_TEXINT)", a & 0xff, b, f);
}
// (gen_tex_answer) The integer question's answer as the translation took it (type NVN_DIRECT_TEXQ_AS_INTEGER: as an integer format) against the draw's texture
static int ti_answer(int t, int f, uint32_t type, char* why, size_t whyn) {
    vka_fmt vf; const int known = f >= 0 && vka_fmt_of(f, &vf), integer = known && (vf.kind == 1 || vf.kind == 2);
    if (type == NVN_DIRECT_TEXQ_AS_INTEGER) {
        const unsigned n = atomic_fetch_add(&g_ti_c[t >= 0 && integer ? TI_C_RIGHT : TI_C_WRONG], 1) + 1;
        if (!(n & (n - 1))) ti_line();
        if (t >= 0 && integer) return 1;
        snprintf(why, whyn, "no integer format for the draw (NVN format %#x; -1: none bound), taken as one (DM_VK_SPEC_TEXINT)", f); return 0;
    }
    if (t < 0 || (known && !integer)) return 1;
    snprintf(why, whyn, "an integer format for the draw (NVN format %#x), taken as not one", f); return 0;
}
// (gen_check, DM_VK_TEX_INT_FLOAT: vka_tex_int_float) The question at c[bank][off] was answered "no integer format" and the draw's texture has one:
// is the translation the draw's all the same? The two differ in the declared type and a bitcast behind each read, nothing else, and the driver
// gives a float declaration the integer's bits. For sampled textures only: a shader image's type also decides its atomics.
// Why: the guess above needs a draw to learn from. In a tactics game all nine large pixel shaders met so late (49,000-64,000 words, 0.56 s of the
// 0.77 s its frames waited for stage libraries in run fe481) had one such texture, and five of them were wanted within 0.2 s of the first
static int ti_float_ok(const nvn_direct_shader* o, uint32_t bank, uint32_t off, uint64_t question) {
    if ((question & 0xff) != NVN_DIRECT_TEXQ_INTEGER || (uint32_t)(question >> 8) == NVN_DIRECT_TEXQ_AS_INTEGER || !vka_tex_int_float()) return 0;
    int sampled = 0;
    for (uint32_t k = 0; k < o->desc_count; k++) {
        const nvn_direct_shader_desc* s = &o->descs[k];
        if (s->pool || s->cbuf_index != bank || s->cbuf_offset != off) continue;
        if (s->kind != NVN_DIRECT_DESC_TEXTURE || s->is_depth || s->is_integer) return 0;
        sampled = 1;
    }
    if (!sampled) return 0;
    const unsigned n = atomic_fetch_add(&g_ti_c[TI_C_FLOAT], 1) + 1;
    if (!(n & (n - 1))) ti_line();
    return 1;
}
