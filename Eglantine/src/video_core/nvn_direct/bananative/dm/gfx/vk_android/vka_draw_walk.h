// SPDX-License-Identifier: MIT
// The binding walk of a draw's or dispatch's stages (walk_all) and its memo. Included by vka_draw.c alone, after the
// walk's results (g_wk): once in each instance of it.
//
// EglantinePS5 (DM_VK_WALK_MEMO, live, default 1; 0: every stage walked every draw, as before): a stage's walk answers
// what its last walk in this instance answered when it is the same shader (shaders live as long as the process), the
// shader reads nothing from memory for its bindings (vka_walk_reads_mem), and what the walk reads of the state is the
// same: the storage buffers by their generation (bgen[st][0]), the texture, sampler and image handles by theirs
// (bgen[st][1]: a value never given twice, copies carry it, vka.h), the uniform buffers and the pools' bases by value.
// g_wk still holds that walk's results then (only walk_all writes them; a stage without a shader zeroes its count and
// pool flag, which the memo keeps): they are taken as they are. A sampled profile (a racing game 2P) put 5.9 % of
// the replay thread in vka_walk, every stage of every draw.
//
// EglantinePS5 (DM_VK_WALK_UBO, live, default 1; 0: such a stage is walked whole, as before; 2: check): the same
// stage with the same handles, storage buffers and pool bases and other uniform ranges, which is what a game's draws
// of one material after another leave (a new range of per-object constants each): only the results of the records
// that read a uniform slot's range are made again (vka_bind.c vka_walk_ubo), over the last walk's results; the
// others are the same by the memo's own conditions. An adventure game's village took 19 % of its walks from the memo
// (run 480q) and walked 81 % whole, 0.35 us a draw. 2: each such answer is compared with a whole walk's, field by
// field; a difference is counted, told (the first 8) and the whole walk's results taken. The statistics line says how
// many walks went each way, and how many of the whole walks had the last walk's handles: the draws whose textures
// are the last draw's (what a memo of the texture lookups could save).
static struct { const vka_shader *s; const dmsh_vk_entry *e; const dmsh_vk_bind *b; int pure, n, pool, tb, sb; uint64_t g0, g1; vka_range ubo[16]; } g_wm[VKA_NSTAGE];   // s NULL: none
static uint64_t g_wm_hit, g_wm_miss, g_wm_ubo, g_wm_tex, g_wm_bad;   // answered by the memo; walked whole; answered by their uniform ranges; of the whole walks, with the last walk's handles; the check's differences
static int walk_whole(const vka_dstate *d, int st, const vka_shader *s, vka_res *out, int *pool, char *why, size_t whyn) {
    return vka_walk(&d->b, st, s->e, s->b, s->lib->h->ssbo_align, V.sb_align, rd_cb, NULL, out, 512, pool, why, whyn);
}
// (DM_VK_WALK_UBO=2) the stage's results as vka_walk_ubo left them against a whole walk's
static __attribute__((noinline)) void walk_ubo_check(const vka_dstate *d, int st, const vka_shader *s) {
    static vka_res w[512]; char why[200]; int pool = 0;
    const int n = walk_whole(d, st, s, w, &pool, why, sizeof why); int bad = n != g_wk.n[st] || pool != g_wk.pool[st] ? 0 : -1;
    for (int i = 0; bad < 0 && i < n; i++) {
        const vka_res *a = &w[i], *b = &g_wk.r[st][i];
        if (a->what != b->what || a->desc != b->desc || a->flags != b->flags || a->dim != b->dim || a->binding != b->binding || a->elem != b->elem || a->bank != b->bank ||
            a->tid != b->tid || a->sid != b->sid || a->addr != b->addr || a->size != b->size) bad = i;
    }
    if (bad < 0) return;
    if (g_wm_bad++ < 8) VRED("binding walk check (DM_VK_WALK_UBO=2): shader %016llx stage %d: the uniform ranges' walk gave %d results (pool %d), the whole walk %d (pool %d); "
                             "first difference at result %d (binding %u: what %u / %u, address %#llx / %#llx, size %llu / %llu): the whole walk's are taken", (unsigned long long)s->key, st,
                             g_wk.n[st], g_wk.pool[st], n, pool, bad, n > 0 ? w[bad].binding : 0u, n > 0 ? g_wk.r[st][bad].what : 0u, n > 0 ? w[bad].what : 0u,
                             n > 0 ? (unsigned long long)g_wk.r[st][bad].addr : 0ull, n > 0 ? (unsigned long long)w[bad].addr : 0ull,
                             n > 0 ? (unsigned long long)g_wk.r[st][bad].size : 0ull, n > 0 ? (unsigned long long)w[bad].size : 0ull);
    if (n > 0) memcpy(g_wk.r[st], w, (size_t)n * sizeof *w);
    g_wk.n[st] = n; g_wk.pool[st] = pool; if (n < 0) memcpy(g_wk.why[st], why, sizeof why);
    g_wm[st].s = NULL;   // (the next walk of the stage is whole)
}
static void walk_all(const vka_dstate *d, vka_shader *const sh[VKA_NSTAGE]) {
    uint64_t t0_ = g_pn ? cntvct() : 0;
    const int memo = VKA_ENV("DM_VK_WALK_MEMO", 1), wu = memo ? VKA_ENV("DM_VK_WALK_UBO", 1) : 0;
    g_dpf_chg = 0;
    for (int st = 0; st < VKA_NSTAGE; st++) {
        vka_shader *s = sh[st]; g_wk.n[st] = 0; g_wk.pool[st] = 0; if (!s) continue;
        typeof(g_wm[0]) *const m = &g_wm[st];
        // tex: the stage's handles are those of its last walk (the same texture and sampler IDs come out); bufs: and its storage buffers
        const int tex = memo && m->s == s && m->e == s->e && m->b == s->b && m->pure && m->g1 == d->bgen[st][1] && m->tb == d->b.tex_base && m->sb == d->b.samp_base;
        const int bufs = tex && m->g0 == d->bgen[st][0];
        if (bufs && !memcmp(m->ubo, d->b.ubo[st], sizeof m->ubo)) { g_wk.n[st] = m->n; g_wk.pool[st] = m->pool; g_wm_hit++; continue; }
        if (bufs && wu && m->n > 0 && vka_walk_ubo(&d->b, st, s->e, s->b, s->lib->h->ssbo_align, V.sb_align, g_wk.r[st], m->n) == m->n) {
            g_wk.n[st] = m->n; g_wk.pool[st] = m->pool; memcpy(m->ubo, d->b.ubo[st], sizeof m->ubo); g_wm_ubo++;
            if (__builtin_expect(wu >= 2, 0)) walk_ubo_check(d, st, s);
            continue;
        }
        g_wk.n[st] = walk_whole(d, st, s, g_wk.r[st], &g_wk.pool[st], g_wk.why[st], sizeof g_wk.why[st]);
        if (!tex) g_dpf_chg |= 1u << st;   // (DM_VK_DRAW_PF: the lines of the same handles were just read)
        if ((g_dpf & 1) && !tex && g_wk.n[st] > 0) dpf_walk(g_wk.r[st], g_wk.n[st]);
        if (!memo) { m->s = NULL; continue; }
        if (m->s != s || m->e != s->e || m->b != s->b) { m->s = s; m->e = s->e; m->b = s->b; m->pure = !vka_walk_reads_mem(s->e, s->b); }
        m->n = g_wk.n[st]; m->pool = g_wk.pool[st]; m->tb = d->b.tex_base; m->sb = d->b.samp_base;
        m->g0 = d->bgen[st][0]; m->g1 = d->bgen[st][1]; memcpy(m->ubo, d->b.ubo[st], sizeof m->ubo); g_wm_miss++; g_wm_tex += (uint64_t)tex;
    }
    if (g_pn) g_ps[0] += cntvct() - t0_;
}
