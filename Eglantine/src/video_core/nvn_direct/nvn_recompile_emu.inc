// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5: the mesh emulation's translations kept across runs (DM_RC_EMU_KEEP), included by nvn_recompile.c. Not part of NVN_RECOMPILE_STAMP
// (recompile_stamp.cmake), as nvn_recompile_disk.inc: a change here (how they are kept) does not throw away every user's kept translations.
// ---------- EglantinePS5 (DM_RC_EMU_KEEP, read once, default 1; 0: as before): the mesh emulation's translations kept across runs ----------
// The emulation's shaders were translated at their first draw in every run (an adventure game, runs 91/92: "mesh emulation of 3439aaa071d868ae ... made in 31 ms" at
// 277 s, 19 + 20 ms at 287.5 s, the same in both runs), and their compute pipelines compiled there too (5154df8d1cab039f 237-262 ms, f89eb3ed729f6aa2 250 ms,
// 2eeb2a3a8e7420ad 52-60 ms, 49ed1addbb43c29d 50-53 ms, cec3f998fca6e428 53-54 ms, every run): they are no translation of a key the prewarm list can name, so
// nothing made them ahead. Now each one made is kept in vk_recompiled.bin as ordinary records (no new record kind: older files read as before, and an older build
// reads these as translations no key of its asks for): the task and mesh programs' compute translations and the vertex shader that draws their output, by
// slots of their own derived from the emulation's slot (prim_inputs EMU_MARK, which also keeps them out of vka_rc_stage_keys' stage libraries made ahead). The
// emulation's numbers ride in the vertex shader record's fields such a shader does not use (local, shared, input and output masks; vin_types the per-primitive
// generics), set back to 0 before it is made. A later run makes the whole emulation from them (emu_kept) at boot (vka_rc_emu_ahead: the prewarm's thread in
// vka_pso.c makes its compute pipelines, from the driver's caches) or at the first draw, without translating; the pixel shaders drawn after it (vka_rc_mesh_emu_fs)
// are kept the same way. Each emulation's records count as used (the prune, DM_RC_KEEP_RUNS) when a draw takes it
#define EMU_MARK 0x80000000u
#define EMU_REC_TS 0x656d752d72747331ull
#define EMU_REC_MS 0x656d752d726d7331ull
#define EMU_REC_VS 0x656d752d72767331ull
#define EMU_REC_FS 0x656d752d72667331ull
#define EMU_VS_TAG 0x454d0000u   // (the vertex record's output_mask: tag | 1 PrimitiveId per primitive | 2 with a task program)
static int emu_keep_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_RC_EMU_KEEP", 1) > 0; return v; }
// (the stage is the record's control section's: 6 task, 7 mesh (the vertex shader's record too: the mesh program's control), 1 pixel)
static uint64_t emu_rec_slot(uint64_t slot, uint64_t kind, int st, int gl_depth) { return rc_translation_slot(slot ^ kind, EMU_MARK, st, gl_depth, 0); }
static _Atomic unsigned g_emu_n[6];   // emulations translated now, made from kept records at a draw, made ahead at boot, ahead ones taken by a draw; pixel shaders translated now, kept
void vka_rc_emu_counts(unsigned o[6]) { for (int i = 0; i < 6; i++) o[i] = atomic_load_explicit(&g_emu_n[i], memory_order_relaxed); }
// A kept record by slot, as disk_get, without its fallback to the shader-ahead jobs (sa_take)
static int emu_get(uint64_t slot, nvn_direct_shader* o, uint64_t* vin_types, const rc_control** control, const uint8_t** c1, uint32_t* c1_len) {
    ol_lock(&g_mu); disk_open(); rc_ent* e = rc_find(&g_disk, slot); const int have = e && e->val; ol_unlock(&g_mu);
    int gl_depth; uint32_t prim;
    return have && disk_get(slot, o, vin_types, &gl_depth, &prim, control, c1, c1_len);
}
static void emu_rec_use(uint64_t slot) {   // (as rc_use, for a record no rc_shader stands for)
    if (!g_run) return;
    ol_lock(&g_mu); rc_put(&g_use, slot, (void*)(uintptr_t)((uint64_t)g_run + 1)); g_use_new++; ol_unlock(&g_mu);
}
static int emu_use(vka_mesh_emu* f, uint64_t slot, int gl_depth) {   // a draw took a kept emulation: its records used in this run (once: 1 the first time)
    if (!f->kept || __atomic_exchange_n(&f->used, 1, __ATOMIC_RELAXED)) return 0;
    emu_rec_use(emu_rec_slot(slot, EMU_REC_MS, 7, gl_depth)); emu_rec_use(emu_rec_slot(slot, EMU_REC_VS, 7, gl_depth));
    if (f->ts) emu_rec_use(emu_rec_slot(slot, EMU_REC_TS, 6, gl_depth));
    if (f->kept == 2) atomic_fetch_add_explicit(&g_emu_n[3], 1, memory_order_relaxed);   // (one made ahead at boot)
    return 1;
}
// An emulation just made (f) kept: its records appended to the file (vk-rcwrite)
static void emu_put(uint64_t slot, int gl_depth, uint64_t tkey, uint64_t mkey, const nvn_direct_shader* to, const rc_control* tc, const uint8_t* tc1, uint32_t tc1n,
                    const nvn_direct_shader* mo, const rc_control* mc, const uint8_t* mc1, uint32_t mc1n, const vka_mesh_emu* f) {
    if (to) disk_put(emu_rec_slot(slot, EMU_REC_TS, 6, gl_depth), slot ^ EMU_REC_TS, EMU_MARK, to, tkey, gl_depth, tc, tc1, tc1n);
    disk_put(emu_rec_slot(slot, EMU_REC_MS, 7, gl_depth), slot ^ EMU_REC_MS, EMU_MARK, mo, mkey, gl_depth, mc, mc1, mc1n);
    nvn_direct_shader_desc d[2]; emu_vs_descs(d);
    nvn_direct_shader vo; memset(&vo, 0, sizeof vo);
    vo.spirv = mo->vs_spirv; vo.spirv_words = mo->vs_words; vo.descs = d; vo.desc_count = to ? 2 : 1; vo.ssbo_align = mo->ssbo_align;
    vo.local[0] = f->block_words; vo.local[1] = f->group_vertices; vo.local[2] = f->topology; vo.shared = f->payload_stride; vo.input_mask = f->written;
    vo.output_mask = EMU_VS_TAG | (f->pid ? 1u : 0u) | (to ? 2u : 0u);
    disk_put(emu_rec_slot(slot, EMU_REC_VS, 7, gl_depth), slot ^ EMU_REC_VS, EMU_MARK, &vo, f->prim, gl_depth, mc, NULL, 0);
}
// f made from the records an earlier run kept for emulation slot `slot` (no translation): 1 with its shaders; has_ts: whether the program has a task program
// (-1: not known, at boot). Caller holds g_make_mu
static int emu_kept(uint64_t slot, int gl_depth, int has_ts, vka_mesh_emu* f) {
    nvn_direct_shader vo, mo, to; uint64_t prim = 0, mkey = 0, tkey = 0; const rc_control *vc, *mc, *tc = NULL; const uint8_t *vc1, *mc1, *tc1 = NULL; uint32_t vc1n, mc1n, tc1n = 0;
    if (!emu_get(emu_rec_slot(slot, EMU_REC_VS, 7, gl_depth), &vo, &prim, &vc, &vc1, &vc1n) || (vo.output_mask & 0xffff0000u) != EMU_VS_TAG) return 0;
    const int ts_kept = (vo.output_mask & 2u) != 0;
    if (has_ts >= 0 && ts_kept != (has_ts != 0)) return 0;
    if (!emu_get(emu_rec_slot(slot, EMU_REC_MS, 7, gl_depth), &mo, &mkey, &mc, &mc1, &mc1n)) return 0;
    if (ts_kept && !emu_get(emu_rec_slot(slot, EMU_REC_TS, 6, gl_depth), &to, &tkey, &tc, &tc1, &tc1n)) return 0;
    const uint32_t block_words = vo.local[0], group_vertices = vo.local[1], topology = vo.local[2], payload_stride = vo.shared, written = vo.input_mask, pid = vo.output_mask & 1u;
    memset(vo.local, 0, sizeof vo.local); vo.shared = 0; vo.input_mask = 0; vo.output_mask = 0; vo.per_primitive_outputs = 0;   // (as the vertex shader was made)
    char why[300] = "";
    vka_shader *ts = NULL, *ms = NULL, *vs = NULL;
    if (ts_kept) ts = emu_shader(tkey ^ EMU_KEY_TS, DMSH_VK_STAGE_CS, 6, &to, tc, tc1, tc1n, why, sizeof why);
    if (!*why) ms = emu_shader(mkey ^ EMU_KEY_MS, DMSH_VK_STAGE_CS, 7, &mo, mc, mc1, mc1n, why, sizeof why);
    if (!*why) vs = emu_shader(mkey ^ EMU_KEY_VS ^ (gl_depth ? 0 : 1), DMSH_VK_STAGE_VS, 0, &vo, vc, NULL, 0, why, sizeof why);
    if (*why || !ms || !vs || (ts_kept && !ts)) {
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VRED("mesh emulation of %016llx: its kept records not made (%s): translated again", (unsigned long long)mkey, *why ? why : "refused");
        return 0;
    }
    if (ts) ts->mesh_emu = 2;
    ms->mesh_emu = 2; vs->mesh_emu = 2;   // (2: made from kept records, vka_pso.c DM_VK_MESH_CS_DISK)
    f->ts = ts; f->ms = ms; f->vs = vs; f->key = mkey;
    f->block_words = block_words; f->group_vertices = group_vertices; f->topology = topology; f->payload_stride = payload_stride; f->written = written; f->prim = (uint32_t)prim; f->pid = pid;
    f->kept = 1;
    return 1;
}
// (EglantinePS5, DM_RC_EMU_KEEP) Every emulation an earlier run kept, made now (vka_pso.c's boot thread, before the game draws): put in the table the draws look in,
// so a draw finds the same shaders, and the pipelines made ahead for them. Their compute shaders into *out (malloc'd): how many
unsigned vka_rc_emu_ahead(vka_shader*** out) {
    *out = NULL;
    if (!emu_keep_on()) return 0;
    uint64_t* es = NULL; int* gd = NULL; unsigned n = 0, cap = 0;
    ol_lock(&g_mu); disk_open();
    for (size_t i = 0; i < g_disk.cap; i++) {
        const rc_rec* r = g_disk.e[i].key ? g_disk.e[i].val : NULL;
        if (!r || r->prim_inputs != EMU_MARK || (r->output_mask & 0xffff0000u) != EMU_VS_TAG || rc_rec_control(r)->stage != 7) continue;
        const uint64_t s = r->key ^ EMU_REC_VS;
        if (emu_rec_slot(s, EMU_REC_VS, 7, r->gl_depth) != g_disk.e[i].key) continue;   // (not a vertex record of the emulation's)
        if (n == cap) { cap = cap ? 2 * cap : 64; uint64_t* a = realloc(es, cap * sizeof *a); int* b = realloc(gd, cap * sizeof *b); if (a) es = a; if (b) gd = b; if (!a || !b) break; }
        es[n] = s; gd[n] = r->gl_depth; n++;
    }
    ol_unlock(&g_mu);
    unsigned nc = 0; vka_shader** cs = n ? malloc(2 * (size_t)n * sizeof *cs) : NULL;
    for (unsigned i = 0; cs && i < n; i++) {
        pthread_mutex_lock(&g_make_mu);
        ol_lock(&g_mu); rc_ent* en = rc_find(&g_emu, es[i]); ol_unlock(&g_mu);
        vka_mesh_emu* f = en ? NULL : calloc(1, sizeof *f);
        if (f && emu_kept(es[i], gd[i], -1, f)) {
            f->kept = 2;   // (made ahead: emu_use counts its first draw)
            ol_lock(&g_mu); rc_put(&g_emu, es[i], f); ol_unlock(&g_mu);
            if (f->ts) cs[nc++] = f->ts;
            cs[nc++] = f->ms;
            atomic_fetch_add_explicit(&g_emu_n[2], 1, memory_order_relaxed);
        } else free(f);
        pthread_mutex_unlock(&g_make_mu);
    }
    free(es); free(gd);
    *out = cs;
    return nc;
}
// ---------- EglantinePS5 (DM_VK_SPEC_MESH, live, default 1; 0: at their first draw, as before): the emulation of the mesh programs the game sets, made ahead ----------
// Nothing was made of a task or mesh program before its first draw (spec_add takes vertex, pixel and compute shaders): the replay thread then translated it and compiled its
// compute pipeline, one program after the other. In a run of an adventure game without caches that was the largest part of its longest freeze, the forest's first frame
// (run 393c, frame 10932): 40 of these pipelines, 3107 ms of the 5339 ms its pipelines took (single ones 250-380 ms), the dispatches' 2132 ms. The program itself is
// complete once the game sets it (its task and mesh shaders, so the payload's stride too), so vk-specbig makes the same shaders without a draw's state (as
// gen_translate: storage rows taken as bound) and their pipelines for the pipeline cache's memory: the draw's own translation, when it is the same SPIR-V, finds
// them there. When nothing else waits on that thread, the largest code first (the longest compiles), each task program once; at most DM_VK_SPEC_MESH_MAX programs
// (live, default 512: a bound for the binaries of those never drawn) and DM_VK_SPEC_MESH_S seconds of CPU (live, default 60) a run
enum { EA_MAX = 4096, EA_TS = 64 };
// DM_VK_SPEC_MESH_KEEP_MIB (live, default 24; 0: none): the translations made ahead stay, up to that many MiB of SPIR-V in all, for the first draw of their program. The
// pipelines were ready in run 396c, but the replay thread still translated 38 mesh programs in that first frame, 6-53 ms each. A draw takes one when the code has the same hash
// at the same address, the control section, depth mode and payload stride are the same, and its state answers every question the translation asked as it was taken
// (gen_check, as for the vertex and pixel shaders handed over: DM_VK_SHADER_GENERIC_WORDS); the draw's own translation would then be the same. DM_VK_SHADER_AHEAD_CHECK=1:
// it is made as well and compared, and used
static struct { uint64_t tkey, mkey, tdata, mdata, t; const rc_control *tc, *mc; uint32_t size, stride; int done; sa_job* j; uint64_t bytes; } g_ea[EA_MAX];   // under g_sa_mu
static uint64_t g_ea_bytes; static int g_ea_held;   // under g_sa_mu
static _Atomic unsigned g_ea_c[3];   // translations taken by their draws; refused; compared and different
static _Atomic int g_nea; static int g_ea_left, g_ea_made;
static uint64_t g_ea_cpu;
static struct { uint64_t tkey; int gl_depth, ok; uint32_t stride; sa_job* j; } g_ea_ts[EA_TS]; static _Atomic int g_nea_ts;   // the task programs made (written by vk-specbig alone; j, the entry's and for good, under g_sa_mu)
static int emu_ahead_left(void) { return g_ea_left; }
static void emu_kept_text(char* out, size_t n) {
    snprintf(out, n, "; mesh translations kept for their first draw %d (%.1f MiB), taken %u, refused %u, different when compared %u (DM_VK_SPEC_MESH_KEEP_MIB)", g_ea_held, (double)g_ea_bytes / 1048576.0,
             atomic_load_explicit(&g_ea_c[0], memory_order_relaxed), atomic_load_explicit(&g_ea_c[1], memory_order_relaxed), atomic_load_explicit(&g_ea_c[2], memory_order_relaxed));
}
static int emu_job_keep_locked(sa_job* j, uint64_t* bytes) {   // (caller holds g_sa_mu) 1 = there is room: a reference is to be kept
    *bytes = ((uint64_t)j->o.spirv_words + j->o.vs_words) * 4 + (uint64_t)j->o.desc_count * sizeof *j->o.descs + j->log_cap + sizeof *j;
    if (vka_stopping() || g_ea_bytes + *bytes > (uint64_t)(VKA_ENV("DM_VK_SPEC_MESH_KEEP_MIB", 24) > 0 ? VKA_ENV("DM_VK_SPEC_MESH_KEEP_MIB", 24) : 0) << 20) return 0;
    g_ea_bytes += *bytes; g_ea_held++; j->refs++;
    return 1;
}
static int emu_same(const nvn_direct_shader* a, const nvn_direct_shader* b) {
    return a->spirv_words == b->spirv_words && !memcmp(a->spirv, b->spirv, a->spirv_words * 4) && a->vs_words == b->vs_words && (!a->vs_words || !memcmp(a->vs_spirv, b->vs_spirv, a->vs_words * 4)) &&
           a->desc_count == b->desc_count && (!a->desc_count || !memcmp(a->descs, b->descs, (size_t)a->desc_count * sizeof *a->descs));
}
// The replay thread (vka_rc_mesh_emu, t_draw the draw): the translation made ahead of a task program (task 1) or of a mesh program after task program tkey (0: none), when it is
// what the draw's own would be: the caller's reference, with *code (free) and the c1 bytes in it; NULL: translate
static sa_job* emu_job_take(int task, uint64_t tkey, uint64_t mkey, uint64_t data, const rc_control* control, int gl_depth, const rc_emu* e, uint8_t** code, const uint8_t** c1, uint32_t* c1_len) {
    sa_job* j = NULL; uint32_t stride = 0;
    if (!t_draw || !atomic_load_explicit(&g_nea, memory_order_acquire)) return NULL;
    sa_lock();
    if (task) {
        for (int i = 0, n = atomic_load(&g_nea_ts); i < n && !j; i++) if (g_ea_ts[i].tkey == tkey && g_ea_ts[i].gl_depth == gl_depth && g_ea_ts[i].j) { j = g_ea_ts[i].j; j->refs++; }
    } else for (int i = 0, n = atomic_load(&g_nea); i < n; i++) if (g_ea[i].mkey == mkey && g_ea[i].tkey == tkey) {   // (its one use: the entry's reference is the caller's)
        if ((j = g_ea[i].j)) { g_ea[i].j = NULL; stride = g_ea[i].stride; g_ea_bytes -= g_ea[i].bytes; g_ea_held--; }
        break;
    }
    sa_unlock();
    if (!j) return NULL;
    char why[300] = ""; uint32_t ncode = 0, a, c1e; uint8_t md[8];
    *code = rc_copy_code(data, control, &ncode); *c1 = NULL; *c1_len = 0;
    int ok = *code && j->ok && j->gl_depth == gl_depth && j->data == data && j->control == control && stride == e->payload_stride;
    if (ok) { nvn_shader_hash(control->bytes, *code, ncode, md); ok = rc_key(vka_shlib_key(md)) == rc_key(task ? tkey : mkey); }
    if (!ok) snprintf(why, sizeof why, "its code, place, depth mode or payload stride");
    else ok = gen_check(j, t_draw, *code, ncode, why, sizeof why);
    if (ok && VKA_ENV("DM_VK_SHADER_AHEAD_CHECK", 0) > 0) {
        nvn_direct_shader o; memset(&o, 0, sizeof o); uint64_t vin;
        if (rc_translate(data, *code, ncode, control, t_draw, 0, gl_depth, &o, &vin, why, sizeof why, e)) {
            if (!emu_same(&o, &j->o)) { ok = 0; atomic_fetch_add(&g_ea_c[2], 1); VRED("mesh emulation: the translation of %016llx made ahead is not its draw's (%zu words, the draw's %zu)", (unsigned long long)(task ? tkey : mkey), (size_t)j->o.spirv_words, (size_t)o.spirv_words); }
            vka_shader_translated_free(&o);
        }
    }
    if (ok) {
        atomic_fetch_add_explicit(&g_ea_c[0], 1, memory_order_relaxed);
        rc_c1_range(control, &a, &c1e);
        if (a < c1e && c1e <= ncode) { *c1 = *code + a; *c1_len = c1e - a; }
        return j;
    }
    atomic_fetch_add_explicit(&g_ea_c[1], 1, memory_order_relaxed);
    static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 32)
        VLOG("mesh emulation: the translation of %s program %016llx made ahead is not this draw's: %s", task ? "task" : "mesh", (unsigned long long)(task ? tkey : mkey), why);
    sa_unref(j); free(*code); *code = NULL;
    return NULL;
}
static void emu_ahead_note(const prog_t* p) {   // nvnProgramSetShaders (vka_rc_keep), a program's control sections kept
    int t = -1, m = -1;
    for (unsigned i = 0; i < p->nstage && i < 6; i++) {
        const uint8_t* c = p->sd[i].control;
        if (!nvn2_control(c)) continue;
        if (c[0x56] == 6) t = (int)i; else if (c[0x56] == 7) m = (int)i;
    }
    if (m < 0 || VKA_ENV("DM_VK_SPEC_MESH", 1) <= 0 || VKA_ENV("DM_VK_SPEC_PREDICT", 1) <= 0 || vka_stopping()) return;
    uint8_t md[8]; uint64_t mkey, tkey = 0;
    if (!prog_key(p, (unsigned)m, md)) return;
    mkey = vka_shlib_key(md);
    if (t >= 0) { if (!prog_key(p, (unsigned)t, md)) return; tkey = vka_shlib_key(md); }
    for (int i = 0, n = atomic_load_explicit(&g_nea, memory_order_acquire); i < n; i++) if (g_ea[i].mkey == mkey && g_ea[i].tkey == tkey) return;   // (an entry's keys never change)
    const rc_control* mc = rc_control_of(mkey); const rc_control* tc = t >= 0 ? rc_control_of(tkey) : NULL;
    if (!mc || (t >= 0 && !tc)) return;
    uint32_t nctl, ncode; nvn_ctl_lens(mc->bytes, &nctl, &ncode);
    sa_lock();
    const int n = atomic_load_explicit(&g_nea, memory_order_relaxed);
    int dup = n >= EA_MAX;
    for (int i = 0; i < n && !dup; i++) dup = g_ea[i].mkey == mkey && g_ea[i].tkey == tkey;
    if (!dup) {
        g_ea[n].tkey = tkey; g_ea[n].mkey = mkey; g_ea[n].tdata = t >= 0 ? p->sd[t].data : 0; g_ea[n].mdata = p->sd[m].data; g_ea[n].t = now_ns();
        g_ea[n].tc = tc; g_ea[n].mc = mc; g_ea[n].size = ncode; g_ea_left++;
        atomic_store_explicit(&g_nea, n + 1, memory_order_release);
        big_start_locked(); sl_cond_wake(&g_sbig_cv, 0);
    }
    sa_unlock();
}
static int emu_ahead_pick_locked(void) {
    if (!g_ea_left || g_ea_made >= VKA_ENV("DM_VK_SPEC_MESH_MAX", 512) || g_ea_cpu >= (uint64_t)VKA_ENV("DM_VK_SPEC_MESH_S", 60) * 1000000000ull || VKA_ENV("DM_VK_SPEC_MESH", 1) <= 0) return -1;
    int best = -1;
    for (int i = 0, n = atomic_load_explicit(&g_nea, memory_order_relaxed); i < n; i++) if (!g_ea[i].done && (best < 0 || g_ea[i].size > g_ea[best].size)) best = i;
    return best;
}
// A task or mesh program of the emulation translated without a draw; NULL: not (its code is not the one the game set any more, or refused). code: malloc'd
static sa_job* emu_ahead_translate(uint64_t key, uint64_t data, const rc_control* control, int gl_depth, const rc_emu* e, uint8_t** code, uint32_t* ncode) {
    *code = rc_copy_code(data, control, ncode);
    uint8_t md[8];
    if (*code) nvn_shader_hash(control->bytes, *code, *ncode, md);
    if (!*code || rc_key(vka_shlib_key(md)) != rc_key(key)) return NULL;
    sa_job* j = gen_new(key, data, control, gl_depth);
    if (!j) return NULL;
    gen_run(j, *code, *ncode, e);
    if (j->ok) return j;
    sa_unref(j);
    return NULL;
}
// One shader of the emulation (as emu_shader makes it) and its pipeline, or for the vertex shader its library, for the caches only
static int emu_ahead_make(uint64_t key, int vks, int st, const nvn_direct_shader* o, const rc_control* control, const uint8_t* c1, uint32_t c1_len) {
    char why[300] = "", err[200] = "";
    dmsh_vk_bind* b = rc_binds(o, st, control, why, sizeof why);
    vka_shlib* L = b && !*why ? rc_lib(key, vks, o->uses_render_area ? VKA_F_RENDER_AREA : 0, o, b, o->desc_count, c1_len ? c1 : NULL, c1_len, 0, err, sizeof err) : NULL;
    free(b);
    vka_shader* s = L ? vka_shader_scratch(L, key) : NULL;
    int made = s != NULL;
    if (s) { s->mesh_emu = 1; if (vks == DMSH_VK_STAGE_CS) made = vka_cs_ahead_shader(s); else vka_lib_ahead_shader(s, 1); }
    vka_shader_scratch_free(s);
    if (L) { free((void*)L->base); free(L); }
    return made;
}
static void emu_ahead_run(int at) {   // (vk-specbig, with g_sa_mu, let go meanwhile)
    const typeof(g_ea[0]) e = g_ea[at];
    g_ea[at].done = 1; g_ea_left--;
    sa_unlock();
    vka_prio_poll();
    const uint64_t t0 = now_ns(), c0 = vka_sa_cpu_ns();
    const int gl_depth = !vka_depth_zero();
    const uint64_t slot = rc_key(e.mkey ^ (e.tkey ? e.tkey * 0x9E3779B97F4A7C15ull : 0) ^ EMU_KEY_MS ^ (gl_depth ? 0 : 0xd3b7a1e5c4f20961ull));   // (vka_rc_mesh_emu's)
    sl_lock(&g_mu); disk_open(); const int known = rc_find(&g_emu, slot) || rc_find(&g_spec_done, slot); sl_unlock(&g_mu);
    int made = 0; size_t words = 0;
    if (!known && vka_mesh_emu_on()) {
        uint8_t* code = NULL; uint32_t ncode = 0, a, c1e; int ts = -1;
        for (int i = 0; e.tc && i < g_nea_ts && ts < 0; i++) if (g_ea_ts[i].tkey == e.tkey && g_ea_ts[i].gl_depth == gl_depth) ts = i;
        if (e.tc && ts < 0 && g_nea_ts < EA_TS) {   // the task program, once: its pipeline and its payload's stride
            const rc_emu te = {1, 0, 0, 0};
            sa_job* j = emu_ahead_translate(e.tkey, e.tdata, e.tc, gl_depth, &te, &code, &ncode);
            ts = atomic_load(&g_nea_ts); uint64_t held;
            sa_lock();
            g_ea_ts[ts].tkey = e.tkey; g_ea_ts[ts].gl_depth = gl_depth; g_ea_ts[ts].ok = j != NULL; g_ea_ts[ts].stride = j ? j->o.mesh_payload_stride : 0;
            g_ea_ts[ts].j = j && emu_job_keep_locked(j, &held) ? j : NULL;
            atomic_store(&g_nea_ts, ts + 1);
            sa_unlock();
            if (j) {
                const uint64_t k0 = vka_sa_cpu_ns(); const int ah = ah_begin(e.tkey ^ EMU_KEY_TS, AH_MESH);
                rc_c1_range(e.tc, &a, &c1e); const uint32_t n1 = a < c1e && c1e <= ncode ? c1e - a : 0;
                const int tmade = emu_ahead_make(e.tkey ^ EMU_KEY_TS, DMSH_VK_STAGE_CS, 6, &j->o, e.tc, n1 ? code + a : NULL, n1);
                ah_end(ah, AH_MESH, tmade ? j->o.spirv_words : 0, vka_sa_cpu_ns() - k0);
                sa_unref(j);
            }
            free(code); code = NULL;
        }
        if (!e.tc || (ts >= 0 && g_ea_ts[ts].ok)) {
            const rc_emu me = {1u | (e.tc ? NVN_DIRECT_MESH_EMU_AFTER_TASK : 0u), e.tc ? g_ea_ts[ts].stride : 0, 0, 0};
            sa_job* j = emu_ahead_translate(e.mkey, e.mdata, e.mc, gl_depth, &me, &code, &ncode);
            if (j && j->o.vs_spirv && j->o.mesh_block_words && j->o.mesh_group_vertices && j->o.spirv_words <= SPEC_MAX_WORDS) {
                const uint64_t k0 = vka_sa_cpu_ns(); const int ah = ah_begin(e.mkey ^ EMU_KEY_MS, AH_MESH);
                rc_c1_range(e.mc, &a, &c1e); const uint32_t n1 = a < c1e && c1e <= ncode ? c1e - a : 0;
                words = j->o.spirv_words;
                made = emu_ahead_make(e.mkey ^ EMU_KEY_MS, DMSH_VK_STAGE_CS, 7, &j->o, e.mc, n1 ? code + a : NULL, n1);
                ah_end(ah, AH_MESH, made ? words : 0, vka_sa_cpu_ns() - k0);
                nvn_direct_shader_desc d[2]; emu_vs_descs(d);   // (the vertex shader that draws the output)
                nvn_direct_shader vo; memset(&vo, 0, sizeof vo);
                vo.spirv = j->o.vs_spirv; vo.spirv_words = j->o.vs_words; vo.descs = d; vo.desc_count = e.tc ? 2 : 1; vo.ssbo_align = j->o.ssbo_align;
                (void)emu_ahead_make(e.mkey ^ EMU_KEY_VS ^ (gl_depth ? 0 : 1), DMSH_VK_STAGE_VS, 0, &vo, e.mc, NULL, 0);
                if (made) spec_made(slot);   // (a later run with the pipeline cache's file does not make it again)
                sl_lock(&g_mu); const int drawn = rc_find(&g_emu, slot) != NULL; sl_unlock(&g_mu);
                sa_lock();
                if (!drawn && emu_job_keep_locked(j, &g_ea[at].bytes)) { g_ea[at].stride = me.payload_stride; g_ea[at].j = j; }
                sa_unlock();
            }
            if (j) sa_unref(j);
            free(code);
        }
    }
    const uint64_t cpu = vka_sa_cpu_ns() - c0;
    static _Atomic int nl; if (!known && atomic_fetch_add(&nl, 1) < 64)
        VLOG("mesh emulation of %016llx (task %016llx) %s on vk-specbig, before its first draw (DM_VK_SPEC_MESH): %u KiB of code, %zu SPIR-V words, %.1f ms (%.1f of CPU), begun %.1f s after the game set it; %d programs wait",
             (unsigned long long)e.mkey, (unsigned long long)e.tkey, made ? "made" : "NOT made", e.size >> 10, words, (now_ns() - t0) / 1e6, cpu / 1e6, (t0 - e.t) / 1e9, g_ea_left);
    sa_lock();
    g_ea_cpu += cpu; g_ea_made += made;
}
