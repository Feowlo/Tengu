// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_GEOM_AHEAD, live, default 1; 0: off, as before): the pre-rasterization libraries of programs with a geometry shader, and of those that capture (DM_VK_XFB), made
// before their first draw. Included by nvn_recompile.c.
// The speculative translations make a vertex shader's library alone. A program with a geometry shader needs another: both stages in one library, with both stages' bindings in its layout, so
// its first draw compiled it all: a role-playing game (xc459, cold) made 61 such libraries on the frame path, 6.4 s of pauses, up to 1.8 s in a frame; each had its vertex
// shader (55,000-80,000 SPIR-V words) translated and compiled alone 10-190 s before, for nothing. Its draws were, for each skinning program: the vertex shader with geometry shader c01e3ade8e15a842
// in its capture variant (b87858f2e570cd32 in that log is the same shader: the variant's key), once direct with the claim of its memory writes and once indirect without (DM_VK_GS_ONE: one
// module for both now), and later with 293ecebc0136519b, which writes no memory. Nothing else of the draws' state mattered.
// Which stages are drawn together is seldom in a program: the game sets most stages in programs of their own (xc460: 434 geometry
// stages without a vertex stage) and binds them stage by stage, so a pair is known for certain only at its first draw. It is told ahead:
//  - class 0: both stages in one program; a capturing shader, or one that a draw showed: once a draw paired a vertex shader with a
//    capturing geometry shader (vka_rc_geom_met), that geometry shader goes with every vertex shader of the same outputs, and that
//    vertex shader with every capturing geometry shader of the same inputs (the output and input maps of the shaders' headers);
//  - class 1: the same without a capture, once a draw showed the shader with two partners (one small vertex shader is drawn with
//    dozens of geometry shaders in turn: 6babc936d58fcd8f, 10-20 ms each, was not one library compiled again but another each time);
//  - class 2: before any draw, for the vertex shaders of GA_BIG bytes of code and more: the capturing geometry shaders whose inputs they
//    all write, one a draw showed first, then the one that leaves the fewest outputs unread; GA_PRE for each.
//  - class 2, DM_VK_GEOM_AHEAD_SUB (live, default 0: off; 1): a vertex shader draws showed with two partners goes with every geometry
//    shader without a capture whose inputs it writes, not only with those of the same inputs as one drawn. In a role-playing game's cold
//    run (xc484) 10 of 70 pairs drawn were not made ahead, 8-22 ms each on the frame path, up to four in a frame; the five of them that
//    came after the vertex shader's second partner had an input map no pair drawn before had, each a part of what the vertex shader
//    writes. At most GA_SUB for each vertex shader
// The speculative thread makes them (ga_run) when nothing the game set waits, or after GA_EVERY others (class 0: GA_SOON), the lowest class
// first, in it the newest: both stages translated without a draw (gen_run), the geometry shader for the input primitive a draw gave it or
// its code reads (ga_topology), in its capture variant when its control section names captured outputs (xfb_nvn1; as under discard).
// The driver compiles a CAPTURING geometry shader again when the libraries are linked (vka_pso.c vka_discard_key), 65 ms a time on the frame path: such a program's pipeline is linked ahead too.
// A wrong guess costs the work and the memory alone: a draw takes a library only under its own key, which names its modules by their content, and a linked pipeline only when it is linked
// from the very libraries the draw's link has in hand. Tessellated programs are left out (the patch size is the draw's)
// DM_VK_GEOM_AHEAD_MB (live, default 192: a role-playing game asks for more than 96): what may be kept unused, at GA_BYTES a SPIR-V word (an estimate: the library's code and the
// shaders the driver retains in it); class 1 stops at 80 %, class 2 at 60 % of it, so a guess never takes a known pair's room. At that
// much no more are made until a draw takes one. DM_VK_LIB_AHEAD_KEEP's cap holds too: classes 1 and 2 leave half of it
enum { GA_SH = 6144, GA_IX = 16384, GA_MAX = 4096, GA_MET = 512, GA_BYTES = 10, GA_BIG = 24576, GA_PRE = 2, GA_SUB = 96 };
// A vertex (table 0) or geometry shader (1) the game set. map: the generic outputs (vertex) or inputs (geometry) its header names, a bit
// a component. partners: how many different ones draws showed it with (counted to 2); prim: the input primitive a draw gave it; sub_at, sub_n
// (vertex shaders, DM_VK_GEOM_AHEAD_SUB): the geometry shaders looked at for it, and the pairs that gave
typedef struct { uint64_t key, data, t, map[2]; const rc_control* c; uint32_t size; int16_t looked, sub_at, sub_n; uint8_t cap, pre, partners, prim, lost; } ga_sh;
typedef struct { int16_t v, g; uint8_t cls, state; } ga_pair;   // g -1: a capturing vertex shader alone; state: 0 waits, 1 taken, 2 its code was gone, 3 there
typedef struct { int16_t v, g; int nv, ng; } ga_met;            // a pair a draw showed; the shaders of each table looked at for it so far
static ga_sh g_gsh[2][GA_SH]; static int g_ngsh[2]; static uint16_t g_gix[2][GA_IX];   // g_gix: by key, the entry + 1
static ga_pair g_ga[GA_MAX]; static int g_nga, g_ga_left; static uint16_t g_gpix[GA_IX];
static ga_met g_gm[GA_MET]; static int g_ngm;
static pthread_mutex_t g_ga_mu = PTHREAD_MUTEX_INITIALIZER;
enum { GC_MADE, GC_CAP, GC_HAD, GC_NOT, GC_ALONE, GC_TESS, GC_MET, GC_MET_HAD, GC_CLS, GC_N = GC_CLS + 3 };
static _Atomic unsigned g_ga_c[GC_N];   // made, of them captures; there already; not made; geometry stages alone; tessellated; pairs drawn, of them made ahead; made by class
static _Atomic uint64_t g_ga_cpu;
static unsigned ga_hash(uint64_t k) { return (unsigned)((k * 0x9E3779B97F4A7C15ull) >> 50) & (GA_IX - 1); }
static int ga_captures(const rc_control* c) {   // a hint (xfb_nvn1 decides): the counts of an NVN1 section that captures into one buffer
    return !nvn2_control(c->bytes) && c->size >= 0x6f0 && rd32(c->bytes, 0x6e8) - 1u < 32u && rd32(c->bytes, 0x6dc) - 1u < 512u;
}
static int ga_find(int k, uint64_t key) {   // (all below: under g_ga_mu)
    for (unsigned h = ga_hash(key); g_gix[k][h]; h = (h + 1) & (GA_IX - 1)) if (g_gsh[k][g_gix[k][h] - 1].key == key) return g_gix[k][h] - 1;
    return -1;
}
static unsigned ga_pair_at(int v, int g) {   // the pair's place in g_gpix, or the empty one it would take
    unsigned h = ga_hash((uint64_t)(uint32_t)v << 20 ^ (uint32_t)(g + 1));
    for (; g_gpix[h]; h = (h + 1) & (GA_IX - 1)) if (g_ga[g_gpix[h] - 1].v == v && g_ga[g_gpix[h] - 1].g == g) break;
    return h;
}
static int ga_pair_add(int v, int g, int cls) {   // 1: a new one; one that waits takes the lower class
    const unsigned h = ga_pair_at(v, g);
    if (g_gpix[h]) { ga_pair* const p = &g_ga[g_gpix[h] - 1]; if (p->cls > cls) p->cls = (uint8_t)cls; return 0; }
    if (g_nga >= (cls ? GA_MAX / 4 * 3 : GA_MAX)) return 0;
    g_ga[g_nga] = (ga_pair){(int16_t)v, (int16_t)g, (uint8_t)cls, 0}; g_gpix[h] = (uint16_t)++g_nga; g_ga_left++;
    return 1;
}
static int ga_put(int k, uint64_t key, uint64_t data, const rc_control* c, int* fresh) {   // shader key in table k (its header read outside the lock)
    pthread_mutex_lock(&g_ga_mu);
    int i = ga_find(k, key);
    if (i >= 0) {   // (set again: its code may lie elsewhere now; pairs that failed for that wait again)
        ga_sh* const s = &g_gsh[k][i];
        if (s->lost && s->data != data) for (int j = 0; j < g_nga; j++) if (g_ga[j].state == 2 && (k ? g_ga[j].g : g_ga[j].v) == i) { g_ga[j].state = 0; g_ga_left++; *fresh = 1; }
        if (s->data != data) s->lost = 0;
        s->data = data; s->t = now_ns();
    }
    pthread_mutex_unlock(&g_ga_mu);
    if (i >= 0) return i;
    uint32_t nctl, ncode; uint8_t h[0x80]; nvn_ctl_lens(c->bytes, &nctl, &ncode);
    const uint32_t head = nvn2_control(c->bytes) ? 0 : 0x30;   // (as vka_rc_xfb_shader)
    if (ncode < sizeof h || !rc_read_code(data, ncode, h, sizeof h)) return -1;
    ga_sh s = {.key = key, .data = data, .t = now_ns(), .c = c, .size = ncode, .cap = (uint8_t)ga_captures(c), .looked = -1};
    for (unsigned b = 0; b < 128; b++) {   // (the header's input map begins at bit 160, its output map at 400; word 32: generic 0's x)
        const unsigned at = (k ? 160u : 400u) + 32u + b;
        if (h[head + (at >> 3)] >> (at & 7) & 1) s.map[b >> 6] |= 1ull << (b & 63);
    }
    pthread_mutex_lock(&g_ga_mu);
    if ((i = ga_find(k, key)) < 0 && g_ngsh[k] < GA_SH) {
        unsigned x = ga_hash(key); while (g_gix[k][x]) x = (x + 1) & (GA_IX - 1);
        i = g_ngsh[k]; g_gsh[k][i] = s; g_gix[k][x] = (uint16_t)++g_ngsh[k]; *fresh = 1;
    }
    pthread_mutex_unlock(&g_ga_mu);
    return i;
}
static void ga_note(const prog_t* p) {   // (vka_rc_keep, on the game's thread) a program set
    if (VKA_ENV("DM_VK_GEOM_AHEAD", 1) <= 0 || vka_stopping()) return;
    int v = -1, g = -1, tess = 0, other = 0, geom = 0, fresh = 0, add = 0; uint64_t key[2] = {0}, data[2] = {0}; const rc_control* c[2] = {NULL};
    for (unsigned i = 0; i < p->nstage && i < 6; i++) {
        uint8_t md[8];
        if (!prog_key(p, i, md)) continue;
        const uint64_t k = vka_shlib_key(md); const rc_control* const x = rc_control_of(k);
        if (!x) continue;
        if (x->stage == 0 || x->stage == 2) { const int s = x->stage == 2; key[s] = k; data[s] = p->sd[i].data; c[s] = x; geom |= s; }
        else if (x->stage == 3 || x->stage == 4) tess = 1;
        else if (x->stage != 1) other = 1;
    }
    if (other || (!c[0] && !c[1])) return;
    if (tess) { if (geom) atomic_fetch_add(&g_ga_c[GC_TESS], 1); return; }
    if (c[0]) v = ga_put(0, key[0], data[0], c[0], &fresh);
    if (c[1]) g = ga_put(1, key[1], data[1], c[1], &fresh);
    if (geom && !c[0] && fresh) atomic_fetch_add(&g_ga_c[GC_ALONE], 1);
    if (v >= 0 && (geom ? g >= 0 : ga_captures(c[0]))) {
        pthread_mutex_lock(&g_ga_mu); add = ga_pair_add(v, geom ? g : -1, 0); pthread_mutex_unlock(&g_ga_mu);
    }
    if (!fresh && !add) return;
    atomic_store_explicit(&g_ga_go, 1, memory_order_release);
    pthread_mutex_lock(&g_spec_mu); spec_start_locked(); pthread_mutex_unlock(&g_spec_mu);
}
// (vka_pso.c gfx_make) A pipeline of vertex shader vs and geometry shader gs is made for a draw: a pair, and what it tells of others
void vka_rc_geom_met(const vka_shader* vs, const vka_shader* gs) {
    if (VKA_ENV("DM_VK_GEOM_AHEAD", 1) <= 0 || vs->mesh_emu || gs->mesh_emu) return;
    const uint64_t gkey = gs->src_key ? gs->src_key : gs->key; ga_sh vc = {0}, gc = {0}; int fresh = 0, had = 0;
    pthread_mutex_lock(&g_ga_mu);
    const int v = ga_find(0, vs->key), g = ga_find(1, gkey);
    if (v >= 0 && g >= 0) {
        ga_sh *const a = &g_gsh[0][v], *const b = &g_gsh[1][g];
        int i = 0; while (i < g_ngm && (g_gm[i].v != v || g_gm[i].g != g)) i++;
        if (i == g_ngm && i < GA_MET && b->cap == gs->xfb) {
            g_gm[g_ngm++] = (ga_met){(int16_t)v, (int16_t)g, 0, 0}; fresh = 1;
            if (a->partners < 2) a->partners++;
            if (b->partners < 2) b->partners++;
            b->prim = gs->gs_in;
            const unsigned h = ga_pair_at(v, g);
            if (g_gpix[h]) { ga_pair* const q = &g_ga[g_gpix[h] - 1]; had = q->state == 3; if (!q->state) { q->state = 1; g_ga_left--; } }
            else if (ga_pair_add(v, g, 0)) { g_ga[g_nga - 1].state = 1; g_ga_left--; }   // (the draw makes it: nothing to make ahead)
        }
        vc = *a; gc = *b;
    }
    pthread_mutex_unlock(&g_ga_mu);
    if (!fresh) return;
    const unsigned n = atomic_fetch_add(&g_ga_c[GC_MET], 1) + 1; if (had) atomic_fetch_add(&g_ga_c[GC_MET_HAD], 1);
    if (n <= 64 || !(n & (n - 1)))
        VLOG("geometry pair drawn (%u): vertex %016llx (outputs %016llx%016llx) geometry %016llx (inputs %016llx%016llx, input primitive %u%s): %s", n, (unsigned long long)vc.key,
             (unsigned long long)vc.map[1], (unsigned long long)vc.map[0], (unsigned long long)gkey, (unsigned long long)gc.map[1], (unsigned long long)gc.map[0], gc.prim, gc.cap ? ", capturing" : "",
             had ? "made ahead" : "not made ahead");
    atomic_store_explicit(&g_ga_go, 1, memory_order_release); pthread_cond_signal(&g_spec_cv);   // (without g_spec_mu, as lv_wake)
}
static int ga_same(const ga_sh* a, const ga_sh* b) { return a->map[0] == b->map[0] && a->map[1] == b->map[1]; }
static void ga_expand_sub(int v) {   // (under g_ga_mu, DM_VK_GEOM_AHEAD_SUB) the geometry shaders set since the last look that read a part of what vertex shader v writes
    ga_sh* const a = &g_gsh[0][v];
    if (a->partners < 2) return;
    for (; a->sub_at < g_ngsh[1] && a->sub_n < GA_SUB; a->sub_at++) {
        const ga_sh* const b = &g_gsh[1][a->sub_at];
        if (b->cap || !(b->map[0] | b->map[1]) || (b->map[0] & ~a->map[0]) || (b->map[1] & ~a->map[1])) continue;
        a->sub_n += (int16_t)ga_pair_add(v, a->sub_at, 2);
    }
}
static void ga_expand(void) {   // (under g_ga_mu) what the pairs drawn tell of the shaders set since the last look
    const int part = VKA_ENV("DM_VK_GEOM_AHEAD_SUB", 0) > 0;
    for (int i = 0; i < g_ngm; i++) {
        if (part) ga_expand_sub(g_gm[i].v);
        ga_met* const m = &g_gm[i]; const ga_sh *const a = &g_gsh[0][m->v], *const b = &g_gsh[1][m->g]; const int cls = b->cap ? 0 : 1;
        if ((b->cap || b->partners >= 2) && (a->map[0] | a->map[1])) for (; m->nv < g_ngsh[0]; m->nv++) if (ga_same(a, &g_gsh[0][m->nv])) ga_pair_add(m->nv, m->g, cls);
        if ((b->cap || a->partners >= 2) && (b->map[0] | b->map[1])) for (; m->ng < g_ngsh[1]; m->ng++) if (g_gsh[1][m->ng].cap == b->cap && ga_same(b, &g_gsh[1][m->ng])) ga_pair_add(m->v, m->ng, cls);
    }
}
static int ga_guess(void) {   // (under g_ga_mu) class 2: a pair no draw spoke of yet, added; its place or -1
    int cg = 0; for (int g = 0; g < g_ngsh[1]; g++) cg += g_gsh[1][g].cap;
    if (!cg) return -1;
    for (int v = g_ngsh[0]; v-- > 0;) {
        ga_sh* const a = &g_gsh[0][v];
        if (a->size < GA_BIG || a->cap || a->partners || a->pre >= GA_PRE || a->looked == cg) continue;
        int best = -1, bs = 0;
        for (int g = 0; g < g_ngsh[1]; g++) {
            const ga_sh* const b = &g_gsh[1][g];
            if (!b->cap || !(b->map[0] | b->map[1]) || (b->map[0] & ~a->map[0]) || (b->map[1] & ~a->map[1]) || g_gpix[ga_pair_at(v, g)]) continue;
            const int s = (b->partners ? 0 : 1000) + __builtin_popcountll(a->map[0] & ~b->map[0]) + __builtin_popcountll(a->map[1] & ~b->map[1]);
            if (best < 0 || s < bs) { best = g; bs = s; }
        }
        if (best < 0) { a->looked = (int16_t)cg; continue; }   // (until another capturing geometry shader is set)
        a->pre++;
        if (ga_pair_add(v, best, 2)) return g_nga - 1;
    }
    return -1;
}
void vka_rc_geom_wake(void) {   // (vka_pso.c: a draw took one, there is room again; without g_spec_mu, as lv_wake)
    atomic_store_explicit(&g_ga_go, 1, memory_order_release); pthread_cond_signal(&g_spec_cv);
}
static void ga_reset(void) {   // (vka_rc_destroy)
    g_ngsh[0] = g_ngsh[1] = g_nga = g_ga_left = g_ngm = 0; atomic_store(&g_ga_go, 0);
    memset(g_gix, 0, sizeof g_gix); memset(g_gpix, 0, sizeof g_gpix);
}
// The input primitive a geometry shader's code reads, 1 + Shader::InputTopology: the highest vertex it reads its inputs of by a constant (its input variables are arrays of the primitive's
// vertices). 0: it says nothing (none read, or by a computed number)
static uint32_t ga_topology(const uint32_t* w, size_t n) {
    if (n < 5 || w[3] > 1u << 22) return 0;
    uint32_t* const v = calloc(w[3], 4);   // by ID: 1 an input variable, 0x100 + a constant's value (small ones)
    if (!v) return 0;
    int most = -1, open = 0;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) break;
        if (op == 43 && len == 4 && w[i + 2] < w[3] && w[i + 3] < 64) v[w[i + 2]] = 0x100 + w[i + 3];   // OpConstant
        else if (op == 59 && len >= 4 && w[i + 3] == 1 && w[i + 2] < w[3]) v[w[i + 2]] = 1;             // OpVariable, Input
        else if ((op == 65 || op == 66) && len >= 5 && w[i + 3] < w[3] && v[w[i + 3]] == 1) {           // OpAccessChain, OpInBoundsAccessChain
            const uint32_t x = w[i + 4] < w[3] ? v[w[i + 4]] : 0;
            if (x >= 0x100) { if ((int)(x - 0x100) > most) most = (int)(x - 0x100); } else open = 1;
        }
        i += len;
    }
    free(v);
    static const uint8_t of[6] = {1, 2, 4, 3, 5, 5};   // points, lines, triangles, lines and triangles with their neighbours
    return open || most < 0 || most > 5 ? 0 : of[most];
}
static sa_job* ga_translate(uint64_t key, uint64_t data, const rc_control* c, const uint8_t* code, uint32_t size, uint32_t prim, const nvn_direct_xfb* x) {
    sa_job* const j = gen_new(key, data, c, !vka_depth_zero());
    if (!j) return NULL;
    j->prim_inputs = prim; t_xfb = x; gen_run(j, code, size, NULL); t_xfb = NULL;
    if (j->ok && j->o.spirv_words <= SPEC_MAX_WORDS) return j;
    sa_unref(j); return NULL;
}
static vka_shader* ga_shader(uint64_t key, const sa_job* j, const uint8_t* code, uint32_t size, vka_shlib** L) {   // (as rc_ahead_make's)
    char why[300] = "", err[200]; uint32_t a, e; rc_c1_range(j->control, &a, &e);
    const uint32_t n = a < e && e <= size ? e - a : 0;
    dmsh_vk_bind* const b = rc_binds(&j->o, j->st, j->control, why, sizeof why);
    *L = b && !*why ? rc_lib(key, rc_vks(j->st), j->o.uses_render_area ? VKA_F_RENDER_AREA : 0, &j->o, b, j->o.desc_count, n ? code + a : NULL, n, 0, err, sizeof err) : NULL;
    free(b);
    return *L ? vka_shader_scratch(*L, key) : NULL;
}
static uint8_t* ga_code(uint64_t key, uint64_t data, const rc_control* c, uint32_t* size) {   // the game's memory is read again: what lies there must be the shader still (as lv_run)
    uint8_t md[8]; uint8_t* const code = rc_copy_code(data, c, size);
    if (code) nvn_shader_hash(c->bytes, code, *size, md);
    if (code && rc_key(vka_shlib_key(md)) == rc_key(key)) return code;
    free(code); return NULL;
}
void vka_rc_geom_line(char* out, size_t n) {   // for the hitch report and the 1800-present lines; "" while there is nothing to say
    uint64_t c[6]; vka_lib_geom_counts(c);
    if (n) out[0] = 0;
    pthread_mutex_lock(&g_ga_mu); const int all = g_nga, left = g_ga_left; pthread_mutex_unlock(&g_ga_mu);
    if (!n || (!all && !c[5] && !atomic_load(&g_ga_c[GC_ALONE]))) return;
    #define GN(i) atomic_load(&g_ga_c[i])
    snprintf(out, n, "geometry and capture programs ahead (DM_VK_GEOM_AHEAD), so far: %d pairs, %d wait, %u made (%u captures; %u certain, %u by a shader's other partners, %u by outputs and inputs alone; %.1f s of CPU), "
             "%u there already, %u not made; pairs drawn %u, made ahead %u; libraries kept %llu, used by a draw %llu; pipelines linked %llu, used by a draw %llu; kept unused about %.1f MiB; "
             "geometry stages set without a vertex stage %u, tessellated programs left out %u; pipelines not optimized again (DM_VK_DISCARD_KEY) %llu",
             all, left, GN(GC_MADE), GN(GC_CAP), GN(GC_CLS), GN(GC_CLS + 1), GN(GC_CLS + 2), atomic_load(&g_ga_cpu) / 1e9, GN(GC_HAD), GN(GC_NOT), GN(GC_MET), GN(GC_MET_HAD),
             (unsigned long long)c[0], (unsigned long long)c[1], (unsigned long long)c[2], (unsigned long long)c[3], (double)c[4] * GA_BYTES / 1048576.0, GN(GC_ALONE), GN(GC_TESS), (unsigned long long)c[5]);
    #undef GN
}
typedef struct { uint64_t vkey, gkey, vdata, gdata, t; const rc_control *vc, *gc; uint8_t cap, cls, prim; } ga_ent;   // a pair, copied for its making
static int ga_pick(ga_ent* e) {   // the next pair (its place) or -1; g_ga_go: 0 nothing left that may be made now, 1 there is, 2 one of class 0
    uint64_t cnt[6]; vka_lib_geom_counts(cnt);
    const uint64_t room = (uint64_t)(VKA_ENV("DM_VK_GEOM_AHEAD_MB", 192) > 0 ? VKA_ENV("DM_VK_GEOM_AHEAD_MB", 192) : 0) << 20, used = cnt[4] * GA_BYTES;
    const int half = cnt[0] - cnt[1] < (uint64_t)(VKA_ENV("DM_VK_LIB_AHEAD_KEEP", 512) / 2);
    const int most = VKA_ENV("DM_VK_GEOM_AHEAD", 1) <= 0 || used >= room ? -1 : !half || used >= room / 10 * 8 ? 0 : used >= room / 10 * 6 ? 1 : 2;
    atomic_store_explicit(&g_ga_go, 0, memory_order_relaxed);   // (before the look: a program set meanwhile sets it again)
    if (most < 0) return -1;
    pthread_mutex_lock(&g_ga_mu);
    ga_expand();
    int at = -1, more = 0; uint64_t t = 0;
    for (int i = 0; i < g_nga; i++) {
        const ga_pair* const p = &g_ga[i];
        if (p->state || p->cls > most) continue;
        const uint64_t pt = p->g >= 0 && g_gsh[1][p->g].t > g_gsh[0][p->v].t ? g_gsh[1][p->g].t : g_gsh[0][p->v].t;
        if (at < 0 || p->cls < g_ga[at].cls || (p->cls == g_ga[at].cls && pt >= t)) { more |= at >= 0 && !g_ga[at].cls; at = i; t = pt; } else more |= !p->cls;
    }
    if (at < 0 && most >= 2) at = ga_guess();
    if (at >= 0) {
        ga_pair* const p = &g_ga[at]; const ga_sh *const v = &g_gsh[0][p->v], *const g = p->g >= 0 ? &g_gsh[1][p->g] : NULL;
        p->state = 1; g_ga_left--;
        *e = (ga_ent){.vkey = v->key, .vdata = v->data, .vc = v->c, .t = t ? t : v->t, .cap = g ? g->cap : v->cap, .cls = p->cls};
        if (g) { e->gkey = g->key; e->gdata = g->data; e->gc = g->c; e->prim = g->prim; }
        atomic_store_explicit(&g_ga_go, more ? 2 : 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_ga_mu);
    return at;
}
static void ga_state(int at, int state, int lost_v, int lost_g) {
    pthread_mutex_lock(&g_ga_mu);
    ga_pair* const p = &g_ga[at]; p->state = (uint8_t)state; if (!state) g_ga_left++;
    if (lost_v) g_gsh[0][p->v].lost = 1;
    if (lost_g && p->g >= 0) g_gsh[1][p->g].lost = 1;
    pthread_mutex_unlock(&g_ga_mu);
}
static void ga_run(void) {   // (spec_main) one pair
    ga_ent e; const int at = ga_pick(&e);
    if (at < 0) return;
    const int capable = V.xfb && VKA_ENV("DM_VK_XFB", 1) > 0;
    if (e.cap && !capable) return;   // (its captures are skipped)
    const int gl_depth = !vka_depth_zero(); const uint64_t t0 = now_ns(), c0 = vka_sa_cpu_ns();
    // A capturing geometry shader's compute passes are in no pipeline cache (the driver): made again in every run.
    // The others' libraries are, once saved with their marks (spec_made)
    const uint64_t slot = rc_key(e.vkey * 0x9E3779B97F4A7C15ull ^ e.gkey ^ (gl_depth ? 0x67656f6d61686431ull : 0x67656f6d61686430ull) ^ (uint64_t)(vka_gs_one() != 0) << 32);
    ol_lock(&g_mu); disk_open(); const int known = !(e.cap && e.gc) && rc_find(&g_spec_done, slot); ol_unlock(&g_mu);
    if (known) { atomic_fetch_add(&g_ga_c[GC_HAD], 1); return; }
    uint32_t vn = 0, gn = 0, prim = e.prim, words[2] = {0}; int r = 0; const char* why = "";
    uint8_t *const vcode = ga_code(e.vkey, e.vdata, e.vc, &vn), *const gcode = e.gc ? ga_code(e.gkey, e.gdata, e.gc, &gn) : NULL;
    nvn_direct_xfb x; memset(&x, 0, sizeof x);
    sa_job *vj = NULL, *gj = NULL;
    if (!vcode || (e.gc && !gcode)) why = "its code is not what the game set any more";
    else if (e.cap) {
        const rc_control* const c = e.gc ? e.gc : e.vc; char how[200];
        if ((e.gc ? gn : vn) < 0x30 + 0x50 || !xfb_nvn1(c->bytes, c->size, (e.gc ? gcode : vcode) + 0x30, &x, how, sizeof how)) why = "its captured outputs are not understood";
        x.keep_depth = 1;
    }
    const nvn_direct_xfb* const cap = e.cap ? &x : NULL;
    if (!*why && e.gc) {
        for (uint32_t t = 1; t <= 5 && !prim; t++) if (rc_lookup(rc_translation_slot(e.gkey, t, 2, gl_depth, 0))) prim = t;   // (a draw had it already: the primitive it had)
        const uint32_t guess = prim ? prim : e.cap ? 1 : 4;   // (where the code does not tell: skinning captures points, one a vertex; others triangles)
        gj = ga_translate(e.gkey, e.gdata, e.gc, gcode, gn, guess, cap);
        const uint32_t reads = gj && !prim ? ga_topology(gj->o.spirv, gj->o.spirv_words) : 0;
        prim = reads ? reads : guess;
        if (prim != guess) { sa_unref(gj); gj = ga_translate(e.gkey, e.gdata, e.gc, gcode, gn, prim, cap); }
        if (!gj) why = "its geometry shader is not translated without a draw";
    }
    if (!*why && !(vj = ga_translate(e.vkey, e.vdata, e.vc, vcode, vn, 0, e.gc ? NULL : cap))) why = "its vertex shader is not translated without a draw";
    if (!*why && !vka_stopping()) {
        vka_shlib *vl = NULL, *gl = NULL;
        vka_shader *const vs = ga_shader(e.vkey, vj, vcode, vn, &vl), *const gs = gj ? ga_shader(e.gkey, gj, gcode, gn, &gl) : NULL;
        words[0] = (uint32_t)vj->o.spirv_words; words[1] = gj ? (uint32_t)gj->o.spirv_words : 0;
        if (!vs || (gj && !gs)) why = "a shader is refused";
        else if (gs) {
            gs->xfb = e.cap;
            r = vka_lib_ahead_geom(vs, gs, prim, gs->gs_fx > 0, e.cap);
            if (gs->gs_fx > 0 && !vka_gs_one() && r >= 0 && !vka_stopping()) { const int r2 = vka_lib_ahead_geom(vs, gs, prim, 0, e.cap); if (r2 == 1) r = 1; }   // (DM_VK_GS_ONE=0: the draws without a claim have a library of their own)
        } else { vs->xfb = 1; r = vka_lib_ahead_geom(NULL, vs, 0, 0, 0); }
        if (!*why && r <= 0) why = r < 0 ? "no room (DM_VK_LIB_AHEAD_KEEP)" : "no library";
        vka_shader_scratch_free(gs); vka_shader_scratch_free(vs);
        if (gl) { free((void*)gl->base); free(gl); }
        if (vl) { free((void*)vl->base); free(vl); }
    }
    if (vj) sa_unref(vj);
    if (gj) sa_unref(gj);
    if (r > 0 && !(e.cap && e.gc)) spec_made(slot);
    const uint64_t cpu = vka_sa_cpu_ns() - c0; atomic_fetch_add(&g_ga_cpu, cpu);
    if (r < 0) {   // (it waits: a draw that takes one makes room, vka_rc_geom_wake)
        ga_state(at, 0, 0, 0); atomic_store_explicit(&g_ga_go, 0, memory_order_relaxed);
    } else {
        const int gone = !vcode || (e.gc && !gcode);
        ga_state(at, r > 0 ? 3 : gone ? 2 : 1, !vcode, e.gc && !gcode);
        atomic_fetch_add(&g_ga_c[r == 1 ? GC_MADE : r == 2 ? GC_HAD : GC_NOT], 1);
    }
    if (r == 1) { atomic_fetch_add(&g_ga_c[GC_CLS + e.cls], 1); if (e.cap) atomic_fetch_add(&g_ga_c[GC_CAP], 1); }
    free(vcode); free(gcode);
    static _Atomic unsigned nl; const unsigned k = atomic_fetch_add(&nl, 1) + 1;
    static const char* const topo[6] = {"-", "points", "lines", "lines with neighbours", "triangles", "triangles with neighbours"};
    if (k <= 96 || !(k & (k - 1)))
        VLOG("geometry program ahead (DM_VK_GEOM_AHEAD, class %u): vertex %016llx geometry %016llx (%u + %u SPIR-V words, for %s%s): %s%s%s, %.1f ms (%.1f of CPU), begun %.1f s after the game set it", e.cls, (unsigned long long)e.vkey,
             (unsigned long long)e.gkey, words[0], words[1], topo[prim <= 5 ? prim : 0], e.cap ? ", capturing" : "", r == 1 ? "made" : r == 2 ? "there already" : "NOT made", *why ? ": " : "", why, (now_ns() - t0) / 1e6, cpu / 1e6, (t0 - e.t) / 1e9);
}
