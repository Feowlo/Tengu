// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_CS_REF_MB, live, default 32; 0: none, as before): a compute translation made ahead kept without its SPIR-V, for its dispatch.
// Included by nvn_recompile_ahead.inc (outside NVN_RECOMPILE_STAMP) before csk_find.
//
// A race's first 18 s translated 199 large compute programs again (10 s of threads' time) although all their pipelines lay made in the store: csk_keep has
// room for ~340 translations of 47 KiB, nearly all of it SPIR-V, and the preparation makes 5,000. With the pipeline made, the words serve only to find it. So
// here a reference to it stands for them (vka_cs_ref.h), and what is left (the descriptors, the workgroup, the questions with their answers) is a few KiB. A
// dispatch takes it as one of csk_keep's: the control section, the code area and every question as strictly (gen_check, then sa_valid), and only once its
// pipeline came out of the store (vka_cs_ref_ready); else it translates. They go into vk_compute.bin behind their pipelines for the next run.
// Not written to the translations' own file (disk_put): that one holds SPIR-V. DM_VK_SHADER_AHEAD_CHECK=1 compares the words by their hash
// With DM_VK_CS_INTERP a translation is all a dispatch needs: room for those of every program a game sets
// (DM_VK_CS_INTERP_KEEP_MB, live, default 160)
static int csk_mib(void) { return vka_ip_on() ? VKA_ENV("DM_VK_CS_INTERP_KEEP_MB", 160) : VKA_ENV("DM_VK_SPEC_CS_KEEP_MIB", 16); }
enum { REF_N = 16384, REF_VERSION = 1 };   // REF_N: a power of two, at most half full
typedef struct {
    uint32_t version, ent_size, desc_size, shader_size;   // what the bytes were written as
    uint64_t slot, key, data, chash[2], ctl[2], t_done;
    uint32_t ncode, ctl_stage, ctl_size, tq, log_n; int32_t st, gl_depth, predicted, assume, by_addr;   // by_addr: it read memory at addresses of its own
    nvn_direct_shader o; vka_cs_ref ref;
} ref_head;   // then o.desc_count descriptors and log_n bytes of questions; all of it one zstd block
typedef struct { uint64_t slot, hash; uint8_t* z; uint32_t n, raw; } ref_ent;
// Written under g_sa_mu; an entry stays until the teardown, so its bytes are read without it
static ref_ent g_ref[REF_N]; static _Atomic int g_nref; static _Atomic uint64_t g_ref_bytes;
// Taken; none of a program's was the dispatch's; found so but its pipeline not in the store; ns of the lookups that took one
static _Atomic uint64_t g_ref_c[4];
static uint64_t ref_cap(void) { const int mb = VKA_ENV("DM_VK_CS_REF_MB", 32); return mb > 0 ? (uint64_t)mb << 20 : 0; }
static unsigned ref_at(uint64_t slot) { return (unsigned)((slot * 0x9E3779B97F4A7C15ull) >> 40) & (REF_N - 1); }
static int ref_put(uint64_t slot, uint64_t hash, uint8_t* z, uint32_t n, uint32_t raw) {   // z is the table's now, or freed: 1 = kept
    const uint64_t cap = ref_cap(); int same = 0, ok = 0;
    sa_lock();
    unsigned i = ref_at(slot);
    for (; g_ref[i].z; i = (i + 1) & (REF_N - 1)) if (g_ref[i].slot == slot) { same++; if (g_ref[i].hash == hash) same = CSK_ALT; }
    if (same < CSK_ALT && atomic_load(&g_nref) < REF_N / 2 && g_ref_bytes + n <= cap) {
        g_ref[i] = (ref_ent){slot, hash, z, n, raw}; g_ref_bytes += n; atomic_fetch_add_explicit(&g_nref, 1, memory_order_release); ok = 1;
    }
    sa_unlock();
    if (!ok) free(z);
    return ok;
}
void vka_rc_ref_loaded(uint64_t slot, uint64_t hash, uint8_t* z, uint32_t n, uint32_t raw) { ref_put(slot, hash, z, n, raw); }   // (vk_compute.bin's)
void vka_rc_ref_clear(void) {   // (the teardown: every thread that used them has ended)
    sa_lock();
    for (int i = 0; i < REF_N; i++) free(g_ref[i].z);
    memset(g_ref, 0, sizeof g_ref); atomic_store(&g_nref, 0); g_ref_bytes = 0;
    sa_unlock();
}
static void csk_out_locked(int k);
// (spec_finish) j's pipeline was made ahead and is in the store (t_cs_ref, rc_ahead_make): kept by reference; csk_keep's copy of it, words and all, goes
static void ref_keep(const sa_job* j, const uint8_t* code, uint32_t size) {
    if (t_cs_ref.magic != VKA_REF_MAGIC || !ref_cap() || j->st != 5 || !j->ok || j->log_over || !j->data || !j->predicted || j->o.vs_spirv || !spec_texask() || !vka_sa_on()) return;
    sa_job* const c = gsm_copy(j);
    if (!c) return;
    gsm_slim(c);
    ref_head h; memset(&h, 0, sizeof h);
    h.version = REF_VERSION; h.ent_size = sizeof(sa_ent); h.desc_size = sizeof *j->o.descs; h.shader_size = sizeof j->o;
    h.slot = j->slot; h.key = j->key; h.data = j->data; h.t_done = j->t_done; spk_hash(code, size, h.chash); spk_hash(j->control->bytes, j->control->size, h.ctl);
    h.ncode = size; h.ctl_stage = j->control->stage; h.ctl_size = (uint32_t)j->control->size; h.tq = j->tq; h.log_n = (uint32_t)c->log_n;
    h.st = j->st; h.gl_depth = j->gl_depth; h.predicted = j->predicted; h.assume = j->assume;
    for (size_t at = 0; at + sizeof(sa_ent) <= c->log_n;) { sa_ent e; memcpy(&e, c->log + at, sizeof e); at += sizeof e + (e.kind == 1 && e.ok ? ((size_t)e.a + 7) & ~(size_t)7 : 0); h.by_addr |= e.kind == 1; }
    h.o = j->o; h.o.spirv = NULL; h.o.descs = NULL; h.o.vs_spirv = NULL; h.o.vs_words = 0; h.o.spirv_words = sizeof h.ref / 4;
    h.ref = t_cs_ref; h.ref.hash = big_hash(&j->o);
    const size_t nd = (size_t)j->o.desc_count * sizeof *j->o.descs, raw = sizeof h + nd + c->log_n, cap = ZSTD_compressBound(raw);
    uint8_t *const b = malloc(raw), *const z = malloc(cap);
    size_t n = 0;
    if (b && z) {
        memcpy(b, &h, sizeof h); if (nd) memcpy(b + sizeof h, j->o.descs, nd); if (c->log_n) memcpy(b + sizeof h + nd, c->log, c->log_n);
        n = ZSTD_compress(z, cap, b, raw, 3); if (ZSTD_isError(n)) n = 0;
    }
    uint8_t* const fit = n ? malloc(n) : NULL;
    if (fit) memcpy(fit, z, n);
    if (fit && ref_put(j->slot, h.ref.hash, fit, (uint32_t)n, (uint32_t)raw)) {
        vka_cs_ref_note(j->slot, h.ref.hash, z, (uint32_t)n, (uint32_t)raw);
        sa_lock();
        for (int k = atomic_load_explicit(&g_ncsk, memory_order_relaxed); k-- > 0;) if (g_csk[k].slot == j->slot && g_csk[k].hash == h.ref.hash) csk_out_locked(k);
        sa_unlock();
    }
    free(b); free(z); sa_free_now(c);
}
// Entry e as a job for the program whose code area lies at data (the caller's reference); NULL: not of this build, another program's, or no memory
static sa_job* ref_job(const ref_ent* e, uint64_t key, const rc_control* control, uint64_t data, int gl_depth, ref_head* h) {
    uint8_t* const b = e->raw >= sizeof *h ? malloc(e->raw) : NULL;
    sa_job* c = NULL;
    if (b && ZSTD_decompress(b, e->raw, e->z, e->n) == e->raw) {
        memcpy(h, b, sizeof *h);
        const size_t nd = (size_t)h->o.desc_count * sizeof(nvn_direct_shader_desc); uint64_t ctl[2];
        spk_hash(control->bytes, control->size, ctl);
        if (h->version == REF_VERSION && h->ent_size == sizeof(sa_ent) && h->desc_size == sizeof(nvn_direct_shader_desc) && h->shader_size == sizeof h->o && sizeof *h + nd + h->log_n == e->raw &&
            h->ref.magic == VKA_REF_MAGIC && h->slot == e->slot && h->key == key && h->gl_depth == gl_depth && h->ctl_stage == control->stage && h->ctl_size == control->size && h->ctl[0] == ctl[0] &&
            h->ctl[1] == ctl[1] && (h->data == data || !h->by_addr) && (c = calloc(1, offsetof(sa_job, d)))) {
            c->slot = h->slot; c->key = key; c->data = data; c->control = control; c->ncode = h->ncode; c->st = h->st; c->gl_depth = gl_depth; c->ok = 1; c->gen = 1; c->state = SA_DONE; c->refs = 1;
            c->predicted = h->predicted; c->tq = h->tq; c->assume = h->assume; c->t_done = h->t_done && h->t_done < now_ns() ? h->t_done : now_ns();
            c->o = h->o; c->o.descs = malloc(nd ? nd : 1); c->o.spirv = malloc(sizeof h->ref); c->log = malloc(h->log_n ? h->log_n : 1); c->log_n = c->log_cap = h->log_n;
            if (c->o.descs && c->o.spirv && c->log) { memcpy(c->o.descs, b + sizeof *h, nd); memcpy(c->o.spirv, &h->ref, sizeof h->ref); memcpy(c->log, b + sizeof *h + nd, h->log_n); }
            else { sa_free_now(c); c = NULL; }
        }
    }
    free(b);
    return c;
}
static int ref_ready(const sa_job* j) {   // its library as rc_make makes it, and its pipeline out of the store
    char why[300] = "", err[200] = ""; uint32_t c1, end; rc_c1_range(j->control, &c1, &end);
    const uint32_t n = c1 < end && end <= j->ncode ? end - c1 : 0;
    dmsh_vk_bind* const b = rc_binds(&j->o, 5, j->control, why, sizeof why);
    vka_shlib* const L = b && !*why ? rc_lib(j->key, rc_vks(5), 0, &j->o, b, j->o.desc_count, n ? j->code + c1 : NULL, n, 0, err, sizeof err) : NULL;
    free(b);
    const int ok = L && vka_cs_ref_ready(L, j->key);
    if (L) { free((void*)L->base); free(L); }
    return ok;
}
// (csk_find) as csk_find itself, among the ones kept by reference; with open 0 the job is not to be used (none is made: a mark that there is one)
static sa_job* ref_find(uint64_t slot, uint64_t key, const rc_control* control, uint64_t data, int gl_depth, const vka_dstate* d, int open, int* none) {
    static sa_job there;
    if (!atomic_load_explicit(&g_nref, memory_order_acquire) || !ref_cap()) return NULL;
    ref_ent alt[CSK_ALT]; int n = 0;
    sa_lock();
    for (unsigned i = ref_at(slot); g_ref[i].z && n < CSK_ALT; i = (i + 1) & (REF_N - 1)) if (g_ref[i].slot == slot) alt[n++] = g_ref[i];
    sa_unlock();
    if (!n) return NULL;
    const uint64_t t0 = now_ns(); char why[240] = "its code's address, depth mode or control section";
    sa_job* o = NULL; int lost = 0;
    for (int k = 0; k < n && !o; k++) {
        ref_head h; sa_job* c = ref_job(&alt[k], key, control, data, gl_depth, &h);
        if (!c) continue;
        int ok = gen_check(c, d, NULL, 0, why, sizeof why);
        if (ok && open) {
            uint32_t nc = 0; uint64_t s[2] = {0, 0};
            c->code = rc_copy_code(data, control, &nc);
            if (c->code && nc == h.ncode) spk_hash(c->code, nc, s);
            ok = c->code && nc == h.ncode && s[0] == h.chash[0] && s[1] == h.chash[1];
            if (!ok) snprintf(why, sizeof why, "its code area is not what was translated");
            else if (!ref_ready(c)) { ok = 0; lost++; snprintf(why, sizeof why, "its pipeline did not come out of the store"); }
        }
        if (ok && open) { o = c; continue; }
        sa_free_now(c);
        if (ok) return &there;
    }
    if (!open) return NULL;
    if (lost) atomic_fetch_add(&g_ref_c[2], 1);
    if (!o) {
        *none = 1; atomic_fetch_add(&g_ref_c[1], 1);
        static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 32)
            VLOG("shaders ahead: compute shader %016llx: none of the %d translations kept by reference is this dispatch's: %s (the last one's; DM_VK_CS_REF_MB)", (unsigned long long)key, n, why);
        return NULL;
    }
    const uint64_t ns = atomic_fetch_add(&g_ref_c[3], now_ns() - t0) + now_ns() - t0, k = atomic_fetch_add(&g_ref_c[0], 1) + 1;
    if (!(k & (k - 1)) || k % 256 == 0)
        VLOG("shaders ahead: %llu compute translations taken by reference, no translating, %.2f ms each; programs none was right for %llu, pipelines not in the store %llu; %d held, %.1f MiB (DM_VK_CS_REF_MB)",
             (unsigned long long)k, ns / 1e6 / k, (unsigned long long)atomic_load(&g_ref_c[1]), (unsigned long long)atomic_load(&g_ref_c[2]), atomic_load(&g_nref), g_ref_bytes / 1048576.0);
    return o;
}
