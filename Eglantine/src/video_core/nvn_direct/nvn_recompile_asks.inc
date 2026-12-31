// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_SHADER_AHEAD_ASKS, live, default 1; 0: every word and byte read is compared, as before): what a look-ahead job's translation asked
// about buffers' addresses, noted as the question and its answer. Included by nvn_recompile_ahead.inc (outside NVN_RECOMPILE_STAMP).
//
// A job is its draw's when the draw answers everything the translation read the same (sa_valid_d). Most reads are one question: does c[bank][offset] hold a
// buffer's address, or the 8 bytes at + indirect behind it (vk_nvn_direct_shaders.cpp IsCbufStorageBufferPointer, IsCbufIndirectStorageBufferPointer). The
// translation takes a yes or a no from it, never the address, and to see that memory is there it reads one byte. The log held the address's words and that
// byte: a buffer the GPU or the game wrote between the look-ahead and the draw (a counter, a list's first element) made the job another draw's. A cold race
// (kb589) translated all 27 slow compute programs of 100,000 words and more again on the replay thread, 194 such translations of 50-124 ms, 18.1 s in all,
// and 25 of those 27 then found the pipeline made from the refused job: the same SPIR-V. Now the question is asked again at the draw and the answers compared.
// The words read for their value (branch tables, texture handles, trap guards) are compared as before
static int sa_asks_on(void) { return VKA_ENV("DM_VK_SHADER_AHEAD_ASKS", 1) > 0; }
// the last question answered no: what the environment reads next to see it itself
typedef struct { int cb, rd, qok; uint32_t bank, off, ind; uint64_t p, q; } sa_ask;
// The environment's own answer, read in its order. ind ~0: the word pair itself
static int sa_ask_answer(rc_ctx* x, uint32_t bank, uint32_t off, uint32_t ind, sa_ask* k) {
    uint8_t byte;
    k->bank = bank; k->off = off; k->ind = ind; k->q = 0; k->qok = 0; k->cb = k->rd = 0;
    k->p = (uint64_t)rc_cbuf(x, bank, off) | (uint64_t)rc_cbuf(x, bank, off + 4) << 32;
    if (ind == ~0u) return k->p && rc_read(NULL, k->p, &byte, 1);
    k->qok = rc_read(NULL, k->p + ind, &k->q, sizeof k->q) != 0;
    return k->qok && k->q && rc_read(NULL, k->q, &byte, 1);
}
// After a no the environment reads the same words again: it gets what the answer was made from, so that it comes to the same no, and nothing is logged
static void sa_ask_arm(sa_ask* k) { k->cb = 2; k->rd = k->ind != ~0u ? 2 : k->p != 0; }
static int sa_ask_cbuf(sa_ask* k, uint32_t bank, uint32_t off, uint32_t* v) {   // 1 = one of those two words
    if (!k->cb || bank != k->bank || (off != k->off && off != k->off + 4)) return 0;
    k->cb--; *v = (uint32_t)(off == k->off ? k->p : k->p >> 32);
    return 1;
}
static int sa_ask_read(sa_ask* k, uint64_t addr, void* out, size_t n, int* r) {   // 1 = one of those reads, *r its result
    if (k->rd == 2 && n == sizeof k->q && addr == k->p + k->ind) { *r = k->qok; if (k->qok) memcpy(out, &k->q, n); k->rd = k->qok && k->q; return 1; }
    if (k->rd == 1 && n == 1 && addr == (k->ind == ~0u ? k->p : k->q)) { *r = 0; k->rd = 0; return 1; }
    return 0;
}
typedef struct { rc_ctx* x; sa_job* j; uint64_t ns; uint32_t n; int skip; uint32_t skip_bank, skip_off; int notes; uint64_t noted[SA_SEEN_Q]; sa_ask ask; } sa_ctx;
// notes, noted (first-view): the questions about textures are logged one by one (gen_note)
// skip* (EglantinePS5): gen_assume, a pointer question's two reads
// ns, n: the time inside the reads and how many
// (sa_translate) The environment's assume_pointer: 1 yes; 0: it reads, and sees the no
static int sa_pointer(void* ctx, uint32_t bank, uint32_t off, uint32_t ind) {
    sa_ctx* c = ctx; const uint64_t t0 = now_ns(); const int yes = sa_ask_answer(c->x, bank, off, ind, &c->ask);
    c->ns += now_ns() - t0; c->n++;
    vka_prio_poll();   // (as sa_read)
    if (!yes) sa_ask_arm(&c->ask);
    const sa_ent e = {9, (uint8_t)yes, {0, 0}, bank, off, ind, 0}; sa_log(c->j, &e, NULL, 0);
    return yes;
}
// (sa_valid_d) Why the draw translates again what was translated ahead for it: the first answer that differs
static void sa_not_note(const sa_job* j, const sa_ent* e) {
    static _Atomic int nl; if (atomic_fetch_add(&nl, 1) >= 64) return;
    const char* const what = e->kind == 0 ? "a constant buffer word's value" : e->kind == 1 ? "memory" : e->kind == 2 ? "a texture" :
                             e->kind == 9 ? "whether a buffer's address is there" : "its code or an answer not kept";
    VLOG("shaders ahead: %016llx (NVN stage %d, %zu SPIR-V words), translated ahead, is not the draw's: %s (%#x, %#x, %#x, at %#llx; was %d)",
         (unsigned long long)j->key, j->st, (size_t)j->o.spirv_words, what, e->a, e->b, e->c, (unsigned long long)e->addr, e->ok);
}
