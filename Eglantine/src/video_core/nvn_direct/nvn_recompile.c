// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The replay's shaders from Lichii's recompiler, in place of Banana Native's offline shader library
// (vka_shader.c).
//
// A program stage is translated at its first draw or dispatch, with that draw's state: the
// recompiler reads constant buffer words (bindless handles, storage buffer pointers), the types
// and formats of the textures handles name, the vertex attributes' types and the depth mode, as
// Lichii's Maxwell path reads them from the GPU's state. Its control section is only valid during
// nvnProgramSetShaders, so a copy is kept per shader key (vka_rc_keep, from there). NVN2 stages
// are Ampere code, NVN1 (Switch 1) stages Maxwell code (vk_nvn_direct_shaders.cpp reads both).
//
// NVN1 compute reads its driver constants c[0] in the fixed tables of the graphics stages' layout
// (dmsh_abi.h DMSH_C0_SSBO_CS, DMSH_C0_CS_UBO, DMSH_C0_DISPATCH), which vka_drv_fill fills.
//
// Its SPIR-V numbers its descriptors from the stage's first binding in the replay's set 0
// (dmsh_abi_vk.h: stage s at s * DMSH_VK_STAGE_BINDINGS; compute and mesh use the vertex range, task
// the tess control one), and each descriptor becomes a binding record of the library's ABI
// (rc_bind): what reads the bound NVN state is vka_bind.c's walker, as for library shaders. The
// shader is a one-entry library in memory (rc_lib), so pipelines and binding take it unchanged.
//
// NVN2 compute lays out its driver constants c[0] per shader (control +0xa9 push constant words,
// +0xb1 / +0xb2 uniform and storage entries, +0xb3 / +0xb4 / +0xb5 / +0xb6 combined textures, separate
// textures, separate samplers and images, in that order, +0xba the size; InstEmitAmpere.cs
// AMapC0 in Banana Native's translator). The library's translator remaps those reads to the fixed
// tables; Lichii's reads them where they are, so a recompiled compute shader's c[0] is filled in
// that layout (vka_rc_cs_c0, binding kind VKA_KIND_NVN2_CS_C0).

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/resource.h>
#include <unistd.h>

#include "bananative/dm/gfx/vk_android/vka.h"
#include "bananative/dm/host/plat/plat.h"
#include "nvn_direct.h"
#include "nvn_direct_front.h"
#include "nvn_recompile_stamp.h"
#include "nvn_spirv_pack.h"

int vka_shader_translate(const nvn_direct_shader_source* s, nvn_direct_shader* o); // vka_dev.c
void vka_shader_translated_free(nvn_direct_shader* o);
void nvn_pool_use(int on);

static uint32_t rd32(const uint8_t* p, size_t o) { uint32_t v; memcpy(&v, p + o, 4); return v; }
static int nvn2_control(const uint8_t* c) { return c && rd32(c, 0) == 0x98761234u && rd32(c, 4) == 0xc9; }

// A stage's control section as translation reads it (vka_rc_keep): its NVN stage (an NVN2 section's +0x56, an NVN1 stage's code area's) and the section's
// first size bytes (NVN2's whole section, NVN1's first NVN_DIRECT_NVN1_CONTROL_SIZE)
typedef struct { uint32_t stage, size; uint8_t bytes[]; } rc_control;
static size_t rc_control_bytes(const rc_control* c) { return sizeof *c + c->size; }
// Where the shader's own constants (c[1]) lie in its code area: NVN2 between control +0x40 and +0x44, NVN1 between +0x700 and +0x704 (the code area's end)
static void rc_c1_range(const rc_control* c, uint32_t* begin, uint32_t* end) {
    const int nvn2 = nvn2_control(c->bytes);
    *begin = rd32(c->bytes, nvn2 ? 0x40 : 0x700); *end = rd32(c->bytes, nvn2 ? 0x44 : 0x704);
}
// An NVN1 stage's NVN stage: graphics code starts with a 0x30-byte header (magic 0x12345678) and an SPH whose shader type (word 0 bits 10-13: 0 and 1 vertex,
// 2 tess control, 3 tess evaluation, 4 geometry, 5 pixel) names it; compute code has a header of its own (0x12345679) or none, and a workgroup at control +0x748
// (an adventure game's has none); -1 neither
static int nvn1_stage(const uint8_t* control, const uint8_t* code, uint32_t ncode) {
    static const int8_t of_type[6] = {0, 0, 3, 4, 2, 1};
    if (ncode >= 0x80 && rd32(code, 0) == 0x12345678u) {
        const uint32_t type = rd32(code, 0x30) >> 10 & 0xf;
        return type < 6 ? of_type[type] : -1;
    }
    return rd32(control, 0x748) ? 5 : -1;
}

// EglantinePS5 (guest-reads; DM_VK_RC_READ_DIRECT, nvn_recompile_ahead.inc): the translations' and the job checks' reads through the guest's backing memory
// instead of the pipe. gr_read: 1 = read, 0 = a page the guest has not mapped (as the pipe's failure), -1 = not taken (off, or not the guest's memory: the pipe)
static int gr_read(uint64_t host, void* out, size_t n);
static void gr_pipe_note(uint64_t ns);
static void big_set(uint64_t key, uint64_t data);
struct sa_job;
static void big_spec(uint64_t key, const nvn_direct_shader* o, const struct sa_job* gj);
static void big_draw(uint64_t key, int st, const nvn_direct_shader* o, int job, uint64_t ms);
static void cs_learn(uint64_t key, const nvn_direct_shader* o, uint64_t data);
static void lv_drawn(uint64_t key, int st, const nvn_direct_shader* o, uint64_t vin, const char* how);
static int ask_begin(uint64_t data, uint32_t ncode);
static int ask_note(void* ctx, uint32_t bank, uint32_t off, uint32_t ind);
static int rc_read_code(uint64_t data, uint32_t size, void* out, uint32_t read_size) {
    if (!data || !size || size >= (1u << 24)) return 0;
    nvn_pool_use(1);
    int read = vka_addr(data, size, NULL, NULL, NULL) != 0;
    if (read) {
        const int direct = gr_read(nvn_direct_host_of(data), out, read_size);
        if (direct >= 0) read = direct;
        else { const uint64_t t0 = now_ns(); read = !plat_mem_read(nvn_direct_host_of(data), out, read_size); gr_pipe_note(now_ns() - t0); }
    }
    nvn_pool_use(0);
#if defined(__PROSPERO__)
    // PS5 (EglantinePS5): plat_mem_read copies through a pipe, and the kernel's copy does not show a
    // window piece the emulator has not shown yet (only a fault in user code does): such code areas
    // (a racing game's race, in the alias region; also outside any placed pool) are read page by
    // page from the guest's backing, as the texture uploads read them. Every page must be mapped
    if (!read) {
        uint64_t dm_guest_read_mapped(void* dst, uintptr_t a, size_t n);
        read = dm_guest_read_mapped(out, (uintptr_t)nvn_direct_host_of(data), read_size) == 0;
        static _Atomic unsigned n_ok, n_bad;
        const unsigned k = atomic_fetch_add(read ? &n_ok : &n_bad, 1);
        if (k < 8) VLOG("shader code area %#llx (%u bytes): %s from the guest's backing", (unsigned long long)data, read_size, read ? "read" : "not mapped, not read");
    }
#endif
    return read;
}

static uint8_t* rc_copy_code(uint64_t data, const rc_control* control, uint32_t* size) {
    uint32_t nctl;
    nvn_ctl_lens(control->bytes, &nctl, size);
    if (!data || !*size || *size >= (1u << 24)) return NULL;
    uint8_t* code = malloc(*size);
    if (!code || !rc_read_code(data, *size, code, *size)) {
        free(code);
        return NULL;
    }
    return code;
}

// ---------- Tables by shader key (open addressing, 0 = empty) ----------
typedef struct { uint64_t key; void* val; } rc_ent;
typedef struct { rc_ent* e; size_t cap, n; } rc_map;
static size_t rc_slot(uint64_t k, size_t cap) { return (size_t)((k * 0x9E3779B97F4A7C15ull) >> 17) & (cap - 1); }
static rc_ent* rc_find(rc_map* m, uint64_t key) {
    if (!m->cap) return NULL;
    for (size_t i = rc_slot(key, m->cap);; i = (i + 1) & (m->cap - 1)) { if (!m->e[i].key) return NULL; if (m->e[i].key == key) return &m->e[i]; }
}
static void rc_put(rc_map* m, uint64_t key, void* val) {
    rc_ent* f = rc_find(m, key);
    if (f) { f->val = val; return; }
    if (2 * (m->n + 1) > m->cap) {
        size_t nc = m->cap ? 2 * m->cap : 1024; rc_ent* n = calloc(nc, sizeof *n);
        for (size_t i = 0; i < m->cap; i++) if (m->e[i].key) { size_t j = rc_slot(m->e[i].key, nc); while (n[j].key) j = (j + 1) & (nc - 1); n[j] = m->e[i]; }
        free(m->e); m->e = n; m->cap = nc;
    }
    size_t j = rc_slot(key, m->cap); while (m->e[j].key) j = (j + 1) & (m->cap - 1);
    m->e[j] = (rc_ent){key, val}; m->n++;
}
// ---------- Locks whose waiter raises their holder (EglantinePS5, claim-cost; DM_VK_LOCK_RAISE, live, default 1; DM_VK_LOCK_SPIN, live, default 200) ----------
// g_mu (the tables below) and nvn_recompile_ahead.inc's g_sa_mu (the shader-ahead jobs) are held for a few hundred nanoseconds at a time, by the frame path and by
// threads at the lowest priority (the shader-ahead workers, the speculative and library threads: 767 on the PS5, under the game's 700). One of those preempted with
// the lock held, its CPUs busy with the game's threads, keeps the frame path waiting until it runs again (a priority inversion): bench-a2-2p's frame at 80.86 s
// spent 170.7 ms in its claims (vka_sa_claim), 160 ms of it outside the waits for running jobs and the checks, the CPU-light rest of a claim being these locks
// (the hitch report's "claims' parts" line now says which part it was). Each such lock now keeps its holder's thread ID; a thread that finds it
// held tries it DM_VK_LOCK_SPIN times more, then raises the holder to its own priority while it waits (vka_boost, as a wait for a job does; 0 = no raise) and
// counts the wait (the hitch report's "resolve" line: in the claims and everywhere). The lock is taken as before otherwise: one try, one store
typedef struct { pthread_mutex_t m; _Atomic int owner; _Atomic uint64_t c[2][3]; } rc_olock;   // c[in a claim][waits, ns, holder raised]
#define RC_OLOCK_INIT {PTHREAD_MUTEX_INITIALIZER, 0, {{0}}}
static _Thread_local int t_ol_tid, t_ol_claim;   // this thread's ID (0 until asked); 1 while it claims a program's jobs (vka_sa_claim)
static int ol_tid(void) { return t_ol_tid ? t_ol_tid : (t_ol_tid = (int)gettid()); }
static void ol_pause(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
static void ol_note(rc_olock* l, uint64_t ns, int raised) {
    const int w = t_ol_claim != 0;
    atomic_fetch_add_explicit(&l->c[w][0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&l->c[w][1], ns, memory_order_relaxed);
    if (raised) atomic_fetch_add_explicit(&l->c[w][2], 1, memory_order_relaxed);
}
static __attribute__((noinline)) void ol_wait(rc_olock* l) {   // l was held at the first try: taken now
    const uint64_t t0 = now_ns();
    for (int i = VKA_ENV("DM_VK_LOCK_SPIN", 200); i > 0; i--) { ol_pause(); if (!pthread_mutex_trylock(&l->m)) { ol_note(l, now_ns() - t0, 0); return; } }
    const int o = atomic_load_explicit(&l->owner, memory_order_relaxed);
    const int tok = o > 0 && o != ol_tid() && VKA_ENV("DM_VK_LOCK_RAISE", 1) > 0 ? vka_boost(o) : 0;
    (pthread_mutex_lock)(&l->m);
    vka_unboost(o, tok);
    ol_note(l, now_ns() - t0, tok == 1 || tok == 2);
}
static inline void ol_lock(rc_olock* l) {
    if (pthread_mutex_trylock(&l->m)) ol_wait(l);
    atomic_store_explicit(&l->owner, ol_tid(), memory_order_relaxed);
}
static inline void ol_unlock(rc_olock* l) { atomic_store_explicit(&l->owner, 0, memory_order_relaxed); pthread_mutex_unlock(&l->m); }
// A condition wait on l (the holder's ID given up meanwhile)
static int ol_cond_wait(rc_olock* l, pthread_cond_t* cv, const struct timespec* until) {
    atomic_store_explicit(&l->owner, 0, memory_order_relaxed);
    const int r = until ? pthread_cond_timedwait(cv, &l->m, until) : pthread_cond_wait(cv, &l->m);
    atomic_store_explicit(&l->owner, ol_tid(), memory_order_relaxed);
    return r;
}
static void ol_counts(rc_olock* l, uint64_t out[2][3]) {
    for (int w = 0; w < 2; w++) for (int k = 0; k < 3; k++) out[w][k] = atomic_load_explicit(&l->c[w][k], memory_order_relaxed);
}

static rc_olock g_mu = RC_OLOCK_INIT;
static rc_map g_ctl;      // key -> rc_control
static rc_map g_sh;       // key -> rc_shader
static uint64_t rc_key(uint64_t k) { return k ? k : 1; }   // (0 marks an empty slot)

static void spec_add(uint64_t key, uint64_t data, const rc_control* control, const uint8_t* source_control);
static void ga_note(const prog_t* p);         // (EglantinePS5, DM_VK_GEOM_AHEAD: nvn_recompile_geom.inc)
static void emu_ahead_note(const prog_t* p);   // (EglantinePS5, DM_VK_SPEC_MESH: nvn_recompile_emu.inc)
static int cscan_set(uint64_t key, uint64_t data);   // (EglantinePS5, early-translate: nvn_recompile_ahead.inc)
// nvnProgramSetShaders (mtl_prog_prefetch): the control sections, while they are valid
void vka_rc_keep(const prog_t* p) {
    for (unsigned i = 0; i < p->nstage && i < 6; i++) {
        const uint8_t* c = p->sd[i].control; uint8_t md[8];
        if (!c || rd32(c, 0) != 0x98761234u || !prog_key(p, i, md)) continue;
        uint64_t key = rc_key(vka_shlib_key(md));
        int st; uint32_t size;
        if (nvn2_control(c)) { st = c[0x56]; size = NVN_DIRECT_NVN2_CONTROL_SIZE; }
        else {   // NVN1: the stage its code area names, which is in a memory pool by now
            uint32_t nctl, ncode; nvn_ctl_lens(c, &nctl, &ncode);
            const uint64_t data = p->sd[i].data;
            uint8_t header[0x80];
            const uint32_t head = ncode < sizeof header ? ncode : sizeof header;
            st = rc_read_code(data, ncode, header, head) ? nvn1_stage(c, header, head) : -1;
            size = NVN_DIRECT_NVN1_CONTROL_SIZE;
            if (st < 0) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VRED("shader %016llx: its code area (%u bytes at %#llx) is not in a memory pool or names no stage: not translated", (unsigned long long)key, ncode, (unsigned long long)data); continue; }
        }
        ol_lock(&g_mu);
        rc_control* copy = NULL; const rc_control* have = NULL;
        rc_ent* kept = rc_find(&g_ctl, key);
        if (!kept) {
            copy = malloc(sizeof *copy + size);
            uint32_t have_n, code_n; nvn_ctl_lens(c, &have_n, &code_n); if (nvn2_control(c) || have_n > size) have_n = size;   // (EglantinePS5: a shorter section, SDK 10's 0x850: the rest zero)
            if (copy) { copy->stage = (uint32_t)st; copy->size = size; memset(copy->bytes, 0, size); memcpy(copy->bytes, c, have_n); rc_put(&g_ctl, key, copy); }
        } else have = kept->val;
        ol_unlock(&g_mu);
        // (EglantinePS5, early-translate: a shader found in its shader code pool before this set, cscan_set; its control section may be the scan's copy)
        const int again = cscan_set(key, p->sd[i].data);
        if (copy) spec_add(key, p->sd[i].data, copy, c);
        else if (again && have) spec_add(key, p->sd[i].data, have, c);
    }
    emu_ahead_note(p);
    ga_note(p);
}
static const rc_control* rc_control_of(uint64_t key) {
    ol_lock(&g_mu); rc_ent* e = rc_find(&g_ctl, rc_key(key)); const rc_control* c = e ? e->val : NULL; ol_unlock(&g_mu);
    return c;
}

// Loops the recompiler's safety check ended (Lichii's 8192 iterations; RuntimeInfo::loop_guard_binding): each shader with loops has a word in static
// memory the check sets, looked at every 4096 draws and dispatches and logged once per shader: a loop that would not end has wrong inputs, which the
// check hides (the library's modules have no such check, and such a loop hangs the GPU)
typedef struct { uint64_t key; const volatile uint32_t* word; int noted; } rc_guard;
static rc_guard* g_guards; static size_t g_nguards, g_guards_cap;
static void guard_add(uint64_t key, const vka_span* s) {
    ol_lock(&g_mu);
    if (g_nguards == g_guards_cap) { size_t nc = g_guards_cap ? 2 * g_guards_cap : 256; rc_guard* n = realloc(g_guards, nc * sizeof *n); if (!n) { ol_unlock(&g_mu); return; } g_guards = n; g_guards_cap = nc; }
    g_guards[g_nguards++] = (rc_guard){key, (const volatile uint32_t*)s->ptr, 0};
    ol_unlock(&g_mu);
}
static void guard_poll(void) {
    static unsigned calls;
    if (++calls % 4096) return;
    ol_lock(&g_mu);
    for (size_t i = 0; i < g_nguards; i++) if (*g_guards[i].word) {   // (looked at again each time: 1, 2, 4, .. are logged)
        *(volatile uint32_t*)(uintptr_t)g_guards[i].word = 0; const int k = ++g_guards[i].noted;
        if (!(k & (k - 1))) VRED("recompiled shader %016llx: a loop ran 8192 iterations and the recompiler's safety check ended it (its inputs would not end it); seen %d times", (unsigned long long)g_guards[i].key, k);
    }
    ol_unlock(&g_mu);
}

// The draw or dispatch whose shaders are resolved now (vka_draw.c): the state translation reads
static _Thread_local const vka_dstate* t_draw;
static _Thread_local int t_prim = -1;   // Lichii: its NVN primitive (-1: a dispatch)
static _Thread_local uint64_t t_vin_types;
void vka_rc_draw(const vka_dstate* d, int prim) { t_draw = d; t_prim = prim; t_vin_types = d->vin_types; guard_poll(); }
uint64_t vka_rc_vin_types(void) { return t_vin_types; }
// Lichii: a geometry shader's input primitive for the draw now, 1 + Shader::InputTopology: the hardware hands a geometry shader the draw's primitives, which
// no part of the program names, so the shader is translated for the draw's class of primitive (as GPU emulation's pipeline cache does). Without it every
// geometry shader read points: Unreal's colour grading LUT (Orbitals: 32 slices drawn by a geometry shader from triangles) stayed black, and so did its scene
uint32_t vka_rc_gs_input(void) {
    switch (t_prim) {
    case NVN_DRAW_PRIMITIVE_POINTS: return 1 + 0;
    case NVN_DRAW_PRIMITIVE_LINES: case NVN_DRAW_PRIMITIVE_LINE_LOOP: case NVN_DRAW_PRIMITIVE_LINE_STRIP: return 1 + 1;
    case NVN_DRAW_PRIMITIVE_LINES_ADJACENCY: case NVN_DRAW_PRIMITIVE_LINE_STRIP_ADJACENCY: return 1 + 2;
    case NVN_DRAW_PRIMITIVE_TRIANGLES_ADJACENCY: case NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP_ADJACENCY: return 1 + 4;
    case NVN_DRAW_PRIMITIVE_PATCHES: return 1 + NVN_DIRECT_TOPOLOGY_TESSELLATED;
    default: return 1 + 3;   // triangles, strips, fans, quads, polygons
    }
}

#include "nvn_recompile_c0.inc"   // NVN2 compute's c[0]: cs_layout, vka_rc_cs_c0

// ---------- The draw's state as translation reads it ----------
typedef struct {
    const vka_dstate* d; int st; const rc_control* control; const uint8_t* code; uint32_t ncode;
    uint8_t drv[3][DMSH_DRV_SIZE], have[3], cs_c0[DMSH_DRV_SIZE], have_cs;
} rc_ctx;
// Guest memory only where a memory pool has it (the translator takes a constant buffer word for a
// storage buffer pointer when it reads here: one into other guest memory is not one)
static int rc_read(void* ctx, uint64_t addr, void* out, size_t n) {
    (void)ctx;
    // (EglantinePS5, guest-reads: through the backing, which a guest unmap leaves readable, so without nvn_pool_use; what it does not take goes on as before)
    const int direct = gr_read(vka_addr(addr, n, NULL, NULL, NULL) ? nvn_direct_host_of(addr) : addr, out, n);
    if (direct >= 0) return direct;
    const uint64_t t0 = now_ns();
    nvn_pool_use(1);
    const int read = vka_addr(addr, n, NULL, NULL, NULL) ? !plat_mem_read(nvn_direct_host_of(addr), out, n)
                                                         : !plat_mem_read(addr, out, n);
    nvn_pool_use(0);
    gr_pipe_note(now_ns() - t0);
    return read;
}
#include "nvn_recompile_ctx.inc"
// Archive translation has no guest address space or texture registry to query.
static int rc_archive_read(void* ctx, uint64_t addr, void* out, size_t n) { return 0; }
static int rc_archive_texture(void* ctx, uint32_t handle, uint32_t* target, int32_t* format) { return 0; }

// ---------- Descriptors as binding records ----------
static uint8_t dim_of(const nvn_direct_shader_desc* s) {
    static const uint8_t dim[9] = {0, 0 | DMSH_VK_DIM_ARRAY, 1, 1 | DMSH_VK_DIM_ARRAY, 2, 3, 3 | DMSH_VK_DIM_ARRAY, 5, 1};   // Shader::TextureType -> SPIR-V Dim
    uint8_t d = s->texture_type < 9 ? dim[s->texture_type] : 1;
    if (s->is_depth) d |= DMSH_VK_DIM_DEPTH;
    if (s->is_multisample) d |= DMSH_VK_DIM_MS;
    if (s->is_integer) d |= DMSH_VK_DIM_UINT;
    return d;
}
// A stage's storage buffer table in the fixed c[0] layout (NVN1 compute included)
static int c0_ssbo_table(int st) { return st == 0 ? DMSH_C0_SSBO_VS : st == 1 ? DMSH_C0_SSBO_PS : st == 2 ? DMSH_C0_SSBO_GS : st == 5 ? DMSH_C0_SSBO_CS : st == 6 ? DMSH_C0_SSBO_TS : st == 7 ? DMSH_C0_SSBO_MS : -1; }
// A handle word as an offset into the driver's c2 (NVN2 compute: its own handle table in c[0]); -1 none
static int c2_off(const cs_layout* l, uint32_t bank, uint32_t off) {
    if (bank == 2) return (int)off;
    if (l && bank == 0 && off >= l->hb && off < l->tb) return (int)(DMSH_C2_TEX + off - l->hb);
    if (l && bank == 0 && off >= l->tb && off < l->pb) return (int)(DMSH_C2_SEPTEX + off - l->tb);
    if (l && bank == 0 && off >= l->pb && off < l->ib) return (int)(DMSH_C2_SAMP + off - l->pb);
    if (l && bank == 0 && off >= l->ib && off < l->size) return (int)(DMSH_C2_IMG + off - l->ib);
    return -1;
}
_Static_assert(NVN_DIRECT_POOL_SET == DMSH_VK_SET_POOL && NVN_DIRECT_POOL_TEXTURE_BINDING == DMSH_VK_POOL_TEX_BINDING &&
               NVN_DIRECT_POOL_SAMPLER_BINDING == DMSH_VK_POOL_SAMP_BINDING, "the translator's pool set and bindings are the replay's");
_Static_assert(NVN_DIRECT_POOL_IMAGE_BINDING != DMSH_VK_POOL_TEX_BINDING && NVN_DIRECT_POOL_IMAGE_BINDING != DMSH_VK_POOL_SAMP_BINDING, "the image pool's own binding");
// One descriptor's record; 0 = the replay cannot fill it (why says what), the record UNKNOWN. l: an NVN2 compute shader's c[0] layout, else NULL
static int rc_bind(const nvn_direct_shader_desc* s, int st, const cs_layout* l, dmsh_vk_bind* b, char* why, size_t whyn) {
    memset(b, 0, sizeof *b);
    b->desc = s->vk_type; b->binding = s->binding; b->set = DMSH_VK_SET_DRAW; b->count = (uint16_t)(s->count ? s->count : 1); b->reg = -1; b->sreg = -1; b->soff = 0xFFFF;
    b->kind = DMSH_VK_KIND_UNKNOWN;
    if (s->is_written) b->flags |= DMSH_VK_BF_RW;
    if (s->is_atomic) b->flags |= DMSH_VK_BF_ATOMIC;
#define NO(...) do { snprintf(why, whyn, __VA_ARGS__); return 0; } while (0)
    static const char* const kind_name[] = {"constant buffer", "storage buffer", "texel buffer", "image buffer", "texture", "image", "loop guard"};
    const char* kn = s->kind < sizeof kind_name / sizeof *kind_name ? kind_name[s->kind] : "descriptor";
    switch (s->unsupported) {
    case NVN_DIRECT_UNSUPPORTED_HANDLE_PROGRAM: NO("binding %u: %s handle computed per draw, not a constant buffer word", s->binding, kn);
    case NVN_DIRECT_UNSUPPORTED_ARRAY: NO("binding %u: an array of %u %ss (c%u + %#x)", s->binding, s->count, kn, s->cbuf_index, s->cbuf_offset);
    case NVN_DIRECT_UNSUPPORTED_BYTE_ADDRESSED: NO("binding %u: %s addressed in bytes (c%u + %#x)", s->binding, kn, s->cbuf_index, s->cbuf_offset);
    }
    switch (s->kind) {
    case NVN_DIRECT_DESC_CBUF:
        if (s->cbuf_index == 0) { b->kind = l ? VKA_KIND_NVN2_CS_C0 : DMSH_VK_KIND_DRVCB; b->reg = 0; }
        else if (s->cbuf_index == 1) b->kind = DMSH_VK_KIND_C1;
        else if (s->cbuf_index == 2 || s->cbuf_index == DMSH_PUSH_BANK) { b->kind = DMSH_VK_KIND_DRVCB; b->reg = (int16_t)s->cbuf_index; }
        else if (s->cbuf_index >= 3 && s->cbuf_index < 19) { b->kind = DMSH_VK_KIND_CBUF; b->reg = (int16_t)(s->cbuf_index - 3); }
        else NO("binding %u: constant buffer c%u", s->binding, s->cbuf_index);
        return 1;
    case NVN_DIRECT_DESC_STORAGE:
        if (s->cbuf_index == 0 && l && s->cbuf_offset >= l->sb && s->cbuf_offset < l->hb && !((s->cbuf_offset - l->sb) % DMSH_C0_ROW)) {
            b->kind = DMSH_VK_KIND_SBUF; b->reg = (int16_t)((s->cbuf_offset - l->sb) / DMSH_C0_ROW);
        } else if (s->cbuf_index == 0 && l && s->cbuf_offset >= l->ub && s->cbuf_offset < l->sb && !((s->cbuf_offset - l->ub) % DMSH_C0_ROW)) {
            b->kind = DMSH_VK_KIND_UBO_PTR; b->reg = (int16_t)((s->cbuf_offset - l->ub) / DMSH_C0_ROW);
        } else if (s->cbuf_index == 0 && !l && st == 5 && s->cbuf_offset >= DMSH_C0_CS_UBO && s->cbuf_offset < DMSH_C0_CS_UBO + DMSH_C0_ROW * DMSH_C0_CS_UBO_SLOTS &&
                   !((s->cbuf_offset - DMSH_C0_CS_UBO) % DMSH_C0_ROW)) {
            b->kind = DMSH_VK_KIND_UBO_PTR; b->reg = (int16_t)((s->cbuf_offset - DMSH_C0_CS_UBO) / DMSH_C0_ROW);
        } else if (s->cbuf_index == 0 && !l && c0_ssbo_table(st) >= 0 && s->cbuf_offset >= (uint32_t)c0_ssbo_table(st) &&
                   s->cbuf_offset < (uint32_t)c0_ssbo_table(st) + DMSH_C0_ROW * DMSH_C0_SSBO_SLOTS && !((s->cbuf_offset - c0_ssbo_table(st)) % DMSH_C0_ROW)) {
            b->kind = DMSH_VK_KIND_SBUF; b->reg = (int16_t)((s->cbuf_offset - c0_ssbo_table(st)) / DMSH_C0_ROW);
        } else if (s->cbuf_index >= 3 && s->cbuf_index < 19 && s->cbuf_offset < 0x10000) {
            b->kind = DMSH_VK_KIND_SBUF_UBO; b->reg = (int16_t)(s->cbuf_index - 3); b->off = (uint16_t)s->cbuf_offset;
        } else NO("binding %u: storage buffer pointer at c%u + %#x", s->binding, s->cbuf_index, s->cbuf_offset);
        if (s->indirect_offset != ~0u) {   // the address is the word at the pointer + indirect_offset (vka_bind.c VKA_KIND_SBUF_IND)
            if (s->indirect_offset > 0xFFFF)
                NO("binding %u: a storage buffer address %#x past the pointer at c%u + %#x (an offset over 0xffff)", s->binding, s->indirect_offset, s->cbuf_index, s->cbuf_offset);
            b->kind = b->kind == DMSH_VK_KIND_SBUF ? VKA_KIND_SBUF_IND : b->kind == DMSH_VK_KIND_UBO_PTR ? VKA_KIND_UBO_PTR_IND : VKA_KIND_SBUF_UBO_IND; b->soff = (uint16_t)s->indirect_offset;
        }
        return 1;
    case NVN_DIRECT_DESC_TEXTURE: case NVN_DIRECT_DESC_TEXTURE_BUFFER: {
        b->dim = dim_of(s);
        if (s->pool) {   // the pools by the handle the shader computes: set 1, which the draw binds for it (vka_draw.c any_pool)
            vka_tex_pool_expect();   // (EglantinePS5, DM_VK_TEX_POOL_AHEAD)
            b->kind = DMSH_VK_KIND_TEX_POOL; b->set = DMSH_VK_SET_POOL; b->binding = DMSH_VK_POOL_TEX_BINDING; b->count = 0; return 1;
        }
        if (s->unsupported == NVN_DIRECT_UNSUPPORTED_POINTER_WORD) { b->kind = DMSH_VK_KIND_TEX; b->flags |= DMSH_VK_BF_NOSLOT; return 1; }   // bound as nothing
        if (s->shift_left || (s->has_secondary && s->secondary_shift_left)) NO("binding %u: a shifted handle", s->binding);
        if (b->count > 1) {   // (EglantinePS5: any power of two from 8 bytes up; handles lie 16 bytes apart in an array of structures or of uvec2 in std140)
            if (s->size_shift < 3 || s->size_shift > 15) NO("binding %u: an array of handles %u bytes apart", s->binding, 1u << (s->size_shift & 31));
            b->stride_shift = (uint16_t)s->size_shift;
        }
        int c2 = c2_off(l, s->cbuf_index, s->cbuf_offset);
        if (c2 >= 0) {
            if (s->kind == NVN_DIRECT_DESC_TEXTURE_BUFFER) {
                if (c2 >= DMSH_C2_SEPTEX && c2 < DMSH_C2_SAMP && !((c2 - DMSH_C2_SEPTEX) % DMSH_C2_ROW)) {   // (a separate one: its slot lies behind the combined ones)
                    b->kind = DMSH_VK_KIND_TBUF; b->reg = (int16_t)(DMSH_SEPTEX_SLOT0 + (c2 - DMSH_C2_SEPTEX) / DMSH_C2_ROW); return 1;
                }
                if (c2 < DMSH_C2_TEX || c2 >= DMSH_C2_SEPTEX || (c2 - DMSH_C2_TEX) % DMSH_C2_ROW) NO("binding %u: a texel buffer at c2 + %#x", s->binding, c2);
                b->kind = DMSH_VK_KIND_TBUF; b->reg = (int16_t)((c2 - DMSH_C2_TEX) / DMSH_C2_ROW); return 1;
            }
            b->kind = DMSH_VK_KIND_TEX_C2A; b->off = (uint16_t)c2; b->skind = DMSH_VK_KIND_SAMP_C2A;
            if (s->has_secondary) {
                int c2s = c2_off(l, s->secondary_index, s->secondary_offset);
                if (c2s >= 0) b->soff = (uint16_t)c2s;
                else if (s->secondary_index >= 3 && s->secondary_index < 19 && s->secondary_offset <= 0xFFFFu) {
                    b->skind = DMSH_VK_KIND_SAMP_UBO; b->sreg = (int16_t)(s->secondary_index - 3); b->soff = (uint16_t)s->secondary_offset;
                } else NO("binding %u: a sampler word at c%u + %#x", s->binding, s->secondary_index, s->secondary_offset);
            }
            return 1;
        }
        // (EglantinePS5: an array of handles too: element k's at off + (k << stride_shift), vka_bind.c elem_off. A party
        // game's board and title characters, "binding 271: a handle at c12 + 0xa0": their colour pass was skipped, its outline pass left them black)
        if (s->cbuf_index >= 3 && s->cbuf_index < 19 && b->count >= 1 && s->kind == NVN_DIRECT_DESC_TEXTURE &&
            s->cbuf_offset + ((uint64_t)(b->count - 1u) << (b->count > 1 ? s->size_shift : 3)) <= 0xFFFFu) {
            b->kind = DMSH_VK_KIND_TEX_UBO; b->reg = (int16_t)(s->cbuf_index - 3); b->off = (uint16_t)s->cbuf_offset;
            b->skind = DMSH_VK_KIND_SAMP_UBO; b->sreg = b->reg; b->soff = b->off;
            if (s->has_secondary) {
                const int c2s = c2_off(l, s->secondary_index, s->secondary_offset);
                if (c2s >= DMSH_C2_SAMP && c2s < DMSH_C2_SAMP + DMSH_C2_ROW * DMSH_C2_SEP_SLOTS && !((c2s - DMSH_C2_SAMP) % DMSH_C2_ROW)) {
                    b->skind = DMSH_VK_KIND_SAMP; b->sreg = (int16_t)((c2s - DMSH_C2_SAMP) / DMSH_C2_ROW); b->soff = 0xFFFF;
                } else if (s->secondary_index >= 3 && s->secondary_index < 19 && s->secondary_offset <= 0xFFFFu) {
                    b->sreg = (int16_t)(s->secondary_index - 3); b->soff = (uint16_t)s->secondary_offset;
                } else NO("binding %u: a sampler word at c%u + %#x", s->binding, s->secondary_index, s->secondary_offset);
            }
            return 1;
        }
        if (s->cbuf_index >= 3 && s->cbuf_index < 19 && b->count == 1 && s->kind == NVN_DIRECT_DESC_TEXTURE_BUFFER) {   // a texel buffer's handle in a uniform buffer (vka_bind.c VKA_KIND_TBUF_UBO)
            b->kind = VKA_KIND_TBUF_UBO; b->reg = (int16_t)(s->cbuf_index - 3); b->off = (uint16_t)s->cbuf_offset; return 1;
        }
        NO("binding %u: a handle at c%u + %#x", s->binding, s->cbuf_index, s->cbuf_offset);
    }
    case NVN_DIRECT_DESC_LOOP_GUARD: b->kind = VKA_KIND_LOOP_GUARD; b->flags |= DMSH_VK_BF_RW; return 1;
    case NVN_DIRECT_DESC_GMEM_MAP: b->kind = DMSH_VK_KIND_GMEM_MAP; return 1;   // (EglantinePS5; written: the draw writes memory, vka_draw.c draw_writes)
    case NVN_DIRECT_DESC_MESH_EMU: b->kind = VKA_KIND_MESH_EMU; b->reg = (int16_t)s->cbuf_index; return 1;   // (the draw's own buffers: vka_draw.c "Mesh emulation")
    case NVN_DIRECT_DESC_IMAGE: case NVN_DIRECT_DESC_IMAGE_BUFFER: {
        b->dim = dim_of(s);
        if (s->pool) {   // the image pool by the handle the shader computes: set 1, which the dispatch binds for it (vka_draw.c any_pool)
            b->kind = VKA_KIND_IMG_POOL; b->set = DMSH_VK_SET_POOL; b->binding = NVN_DIRECT_POOL_IMAGE_BINDING; b->count = 0; return 1;
        }
        if (s->cbuf_index >= 3 && s->cbuf_index < 19) {   // a handle in a uniform buffer (vka_bind.c VKA_KIND_IMG_UBO; an image buffer's binds a texel buffer)
            b->kind = VKA_KIND_IMG_UBO; b->reg = (int16_t)(s->cbuf_index - 3); b->off = (uint16_t)s->cbuf_offset; return 1;
        }
        int c2 = c2_off(l, s->cbuf_index, s->cbuf_offset);
        if (c2 < DMSH_C2_IMG || c2 >= DMSH_C2_IMG + DMSH_C2_ROW * 32 || (c2 - DMSH_C2_IMG) % DMSH_C2_ROW) NO("binding %u: an image handle at c%u + %#x", s->binding, s->cbuf_index, s->cbuf_offset);
        b->kind = DMSH_VK_KIND_IMG; b->reg = (int16_t)((c2 - DMSH_C2_IMG) / DMSH_C2_ROW);
        return 1;
    }
    }
    NO("binding %u: descriptor kind %u", s->binding, s->kind);
#undef NO
}

// ---------- A translated stage as a one-entry library ----------
// EglantinePS5: whether a module declares subgroup operations (OpCapability GroupNonUniform*, SubgroupBallotKHR,
// SubgroupVoteKHR): its entry gets DMSH_VK_F_SUBGROUP, and a compute pipeline of it is pinned to the library's
// subgroup_size (vka_pso.c cs_create), the lanes vk_nvn_direct_shaders.cpp wrote its warp ops for
static int rc_spirv_subgroups(const uint32_t* w, size_t n) {
    for (size_t i = 5; i + 1 < n && (w[i] & 0xffffu) == 17u; i += w[i] >> 16) {   // OpCapability, all before anything else
        const uint32_t c = w[i + 1];
        if ((c >= 61u && c <= 68u) || c == 4423u || c == 4431u) return 1;
        if ((w[i] >> 16) == 0) break;
    }
    return 0;
}
// EglantinePS5: whether a module is written for pass split (VKA_F_PASS_SPLIT, vka_bind.h): it names a variable "hmma_pass_skip" (OpName, in the debug section
// before the first function)
static int rc_spirv_pass_split(const uint32_t* w, size_t n) {
    static const char name[] = "hmma_pass_skip";
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffffu, len = w[i] >> 16;
        if (!len || i + len > n || op == 54u) break;   // (OpFunction: past the names)
        if (op == 5u && len >= 3 && (len - 2) * 4 >= sizeof name && !memcmp(&w[i + 2], name, sizeof name)) return 1;
        i += len;
    }
    return 0;
}
static _Thread_local vka_cs_ref t_cs_ref;   // (EglantinePS5, DM_VK_CS_REF_MB) the pipeline this thread last made ahead, in the store
static vka_shlib* rc_lib(uint64_t key, int vks, uint16_t flags, const nvn_direct_shader* o, const dmsh_vk_bind* b, unsigned nb, const uint8_t* c1, uint32_t c1_len, uint64_t vin_types, char* err, size_t errn) {
    size_t bind_off = DMSH_VK_HEADER_SIZE + DMSH_VK_ENTRY_SIZE, mod_off = (bind_off + (size_t)DMSH_VK_BIND_SIZE * nb + 7) & ~(size_t)7, blob_off = (mod_off + DMSH_VK_MOD_SIZE + 15) & ~(size_t)15;
    size_t spv = o->spirv_words * 4, c1_at = (spv + 15) & ~(size_t)15, size = blob_off + c1_at + c1_len;
    uint8_t* m = calloc(1, size); vka_shlib* L = calloc(1, sizeof *L);
    if (!m || !L) { free(m); free(L); snprintf(err, errn, "out of memory"); return NULL; }
    dmsh_vk_header* h = (dmsh_vk_header*)m;
    h->magic = DMSH_VK_LIB_MAGIC; h->version = DMSH_VK_LIB_VERSION;
    h->entry_count = 1; h->entry_off = DMSH_VK_HEADER_SIZE; h->bind_count = nb; h->bind_off = (uint32_t)bind_off; h->mod_count = 1; h->mod_off = (uint32_t)mod_off;
    h->blob_off = blob_off; h->blob_size = c1_at + c1_len; h->subgroup_size = 32; h->ssbo_align = (uint16_t)o->ssbo_align;
    dmsh_vk_entry* e = (dmsh_vk_entry*)(m + DMSH_VK_HEADER_SIZE);
    const vka_cs_ref* const ref = vka_words_ref(o->spirv, o->spirv_words); if (ref) flags |= (uint16_t)ref->flags;   // (EglantinePS5, DM_VK_CS_REF_MB)
    if (!ref && rc_spirv_subgroups(o->spirv, o->spirv_words)) flags |= DMSH_VK_F_SUBGROUP;
    if (!ref && vks == DMSH_VK_STAGE_CS && rc_spirv_pass_split(o->spirv, o->spirv_words)) flags |= VKA_F_PASS_SPLIT;
    e->key = key; e->vin_types = vin_types; e->stage = (uint8_t)vks; e->flags = flags; e->mod_count = 1; e->bind_count = (uint16_t)nb;
    for (int i = 0; i < 3; i++) e->local[i] = (uint16_t)o->local[i];
    e->fout_mask = (uint8_t)o->output_mask; e->shared = o->shared; e->vin_mask = o->input_mask;
    e->c1_off = (uint32_t)c1_at; e->c1_len = c1_len;
    memcpy(m + bind_off, b, (size_t)DMSH_VK_BIND_SIZE * nb);
    dmsh_vk_module* md = (dmsh_vk_module*)(m + mod_off);
    md->size = md->stored = (uint32_t)spv; md->variant = DMSH_VK_MOD_BASE; md->codec = DMSH_VK_CODEC_RAW; if (ref) { md->size = ref->words * 4; md->codec = VKA_CODEC_REF; }
    memcpy(m + blob_off, o->spirv, spv);
    if (c1_len) memcpy(m + blob_off + c1_at, c1, c1_len);
    if (!vka_shlib_check(L, m, size, NULL, NULL, NULL, NULL, err, errn)) { free(m); free(L); return NULL; }
    return L;
}

// ---------- Translation ----------
typedef struct { vka_shader* sh; int st; uint32_t prim; uint8_t used; } rc_shader;   // prim: a mesh shader's generic outputs written per primitive; used: the game drew with it (rc_use)
// Lichii: the stages that place depth (vertex, geometry, tessellation evaluation, mesh: convert_depth), translated for one depth mode
static int rc_depth_stage(int st) { return st == 0 || st == 2 || st == 4 || st == 7; }
// The slot of a translation: its shader key, with a vertex shader's input types, a pixel shader's per-primitive inputs and a depth stage's depth mode. GL's
// (NVN's default, a racing game's) keeps the key's own slot, which every translation had before the mode was part of it: those kept from earlier runs are
// placed by their record's gl_depth (disk_open)
// (Lichii: for a geometry shader, prim_inputs is its input primitive instead: vka_rc_gs_input)
static uint64_t rc_translation_slot(uint64_t key, uint32_t prim_inputs, int st, int gl_depth, uint64_t vin_types) {
    uint64_t slot = prim_inputs ? key ^ ((uint64_t)prim_inputs << 32 | 0x9e1u) : key;
    if (st == 0) slot ^= (uint64_t)vin_types * 0x9E3779B97F4A7C15ull;
    return rc_key(rc_depth_stage(st) && !gl_depth ? slot ^ 0xd3b7a1e5c4f20961ull : slot);
}
static _Atomic unsigned g_made, g_failed, g_unplaced, g_cached;
static int rc_vks(int st) { return vka_vk_stage(st); }
static unsigned rc_first_binding(int vks) { int r = vks == DMSH_VK_STAGE_CS || vks == DMSH_VK_STAGE_MS ? DMSH_VK_STAGE_VS : vks == DMSH_VK_STAGE_TS ? DMSH_VK_STAGE_TCS : vks; return (unsigned)r * DMSH_VK_STAGE_BINDINGS; }
// A stage translated with draw d's state: 1 with *o filled (given back with vka_shader_translated_free), *vin_types the vertex inputs' types
// it was made for (DMSH_VK_TYPE_* by location); gl_depth: the depth mode it is made for; else 0 and why
// emu: the mesh emulation's translation of a task, mesh or pixel stage (vka_rc_mesh_emu), NULL for the others
typedef struct { uint32_t emulation, payload_stride, written, primitive_id; } rc_emu;
static _Thread_local const nvn_direct_xfb* t_xfb;   // EglantinePS5 (DM_VK_XFB): the translation being made captures these outputs (nvn_recompile_xfb.inc)
static int rc_translate(uint64_t data, const uint8_t* code, uint32_t ncode, const rc_control* control, const vka_dstate* d, uint32_t prim_inputs, int gl_depth, nvn_direct_shader* o, uint64_t* vin_types, char* why, size_t whyn, const rc_emu* emu) {
    int st = (int)control->stage;
    *vin_types = 0;
    if (st > 7 || rc_vks(st) < 0) { snprintf(why, whyn, "NVN stage %d", st); return 0; }
    if (!code) { snprintf(why, whyn, "could not snapshot its code area (%u bytes at %#llx)", ncode, (unsigned long long)data); return 0; }
    rc_ctx* x = calloc(1, sizeof *x); if (!x) { snprintf(why, whyn, "out of memory"); return 0; }
    x->d = d; x->st = st; x->control = control; x->code = code; x->ncode = ncode;
    nvn_direct_shader_source src = {.nvn_stage = (uint32_t)st, .control = control->bytes, .code = x->code, .code_size = ncode, .code_address = data ? nvn_direct_guest_of(data) : 0,
                                    .first_binding = rc_first_binding(rc_vks(st)), .convert_depth = gl_depth, .per_primitive_inputs = st == 1 ? prim_inputs : 0,
                                    .input_topology = st == 2 && prim_inputs ? prim_inputs - 1 : 0, .context = x,
                                    .read_cbuf = rc_cbuf, .read_memory = data ? rc_read : rc_archive_read,
                                    .texture_info = data ? rc_texture : rc_archive_texture,
                                    .mesh_emulation = emu ? emu->emulation : 0, .mesh_payload_stride = emu ? emu->payload_stride : 0,
                                    .mesh_written = emu ? emu->written : 0, .mesh_primitive_id = emu ? emu->primitive_id : 0, .xfb = t_xfb};
    if (st == 0 && d) {   // vertex inputs typed as the draw's attributes (the integer formats' classes): vka_draw.c then binds them retyping none
        *vin_types = d->vin_types;
        for (int loc = 0; loc < 32; loc++) src.vertex_input_types[loc] = (d->vin_types >> (2 * loc)) & 3;
    }
    if (st == 5 && d && !emu && ask_begin(data, ncode)) src.assume_pointer = ask_note;   // (EglantinePS5, DM_VK_SPEC_LEARN: only noted, every answer is the draw's own)
    int ok = vka_shader_translate(&src, o);
    free(x);
    if (!ok) { snprintf(why, whyn, "%s", o->error); return 0; }
    return 1;
}
// A translated stage's binding records (malloc'd, o->desc_count of them); why names the first the replay cannot fill (the record then UNKNOWN)
static dmsh_vk_bind* rc_binds(const nvn_direct_shader* o, int st, const rc_control* control, char* why, size_t whyn) {
    dmsh_vk_bind* b = calloc(o->desc_count ? o->desc_count : 1, sizeof *b);
    if (!b) { snprintf(why, whyn, "out of memory"); return NULL; }
    const int cs2 = st == 5 && nvn2_control(control->bytes);
    cs_layout l = cs2 ? cs_layout_of(control->bytes) : (cs_layout){0}; char w2[200] = "";
    for (unsigned k = 0; k < o->desc_count; k++) if (!rc_bind(&o->descs[k], st, cs2 ? &l : NULL, &b[k], w2, sizeof w2) && !*why) snprintf(why, whyn, "%s", w2);
    return b;
}

#include "nvn_recompile_disk.inc"   // (EglantinePS5: the kept translations' file handling, outside NVN_RECOMPILE_STAMP)
int vka_rc_stage(uint64_t key) { const rc_control* c = rc_control_of(key); return c ? (int)c->stage : -1; }
uint32_t vka_rc_prim(uint64_t key) {
    ol_lock(&g_mu); rc_ent* e = rc_find(&g_sh, rc_key(key)); rc_shader* r = e ? e->val : NULL; ol_unlock(&g_mu);
    return r ? r->prim : 0;
}
// The one-entry libraries of the shaders made (their shaders read them until the teardown, vka_rc_destroy). Under g_mu
static vka_shlib** g_libs; static size_t g_nlibs, g_libs_cap;
// The shader of a translation, new or kept (o: its descriptors and SPIR-V; control and c1: what it was made from): r->sh, NULL when refused (why says what)
static _Atomic unsigned g_ahead;   // shaders made from kept translations before the game set them (vka_rc_by_key: the prewarm list)
static void rc_make(rc_shader* r, uint64_t key, const nvn_direct_shader* o, const rc_control* control, const uint8_t* c1, uint32_t c1_len, uint64_t vin_types, uint32_t prim_inputs, char* why, size_t whyn) {
    dmsh_vk_bind* b = rc_binds(o, r->st, control, why, whyn);
    if (*why) g_unplaced++;   // a record the replay cannot fill: the shader is refused (vka_shader.c refusal) after this line
    char err[200] = "";
    uint16_t flags = ((r->st == 1 && prim_inputs) || (r->st == 7 && r->prim) ? DMSH_VK_F_MESH_PRIM : 0) | (o->uses_render_area ? VKA_F_RENDER_AREA : 0);
    vka_shlib* L = b ? rc_lib(key, rc_vks(r->st), flags, o, b, o->desc_count, c1_len ? c1 : NULL, c1_len, vin_types, err, sizeof err) : NULL;
    free(b);
    if (!L) { if (!*why) snprintf(why, whyn, "%s", err); return; }
    ol_lock(&g_mu);
    if (g_nlibs == g_libs_cap) { size_t nc = g_libs_cap ? 2 * g_libs_cap : 1024; vka_shlib** n = realloc(g_libs, nc * sizeof *n); if (n) { g_libs = n; g_libs_cap = nc; } }
    if (g_nlibs < g_libs_cap) g_libs[g_nlibs++] = L;
    ol_unlock(&g_mu);
    r->sh = vka_shader_make(L, key);
    if (r->sh && r->st == 2) r->sh->gs_in = (uint8_t)prim_inputs;   // (Lichii: for the prewarm list, vka_pso.c pw_note)
    if (!r->sh) return;
    r->sh->nvn2_control = nvn2_control(control->bytes) ? control->bytes : NULL; g_made++;
    for (unsigned k = 0; k < o->desc_count; k++) if (o->descs[k].kind == NVN_DIRECT_DESC_TEXTURE) {   // (the descriptors' order is RescalingPass's texture order)
        r->sh->scale_tex_binding = o->descs[k].binding; r->sh->scale_tex_bit = (uint8_t)nvn_direct_scale_texture_bit((uint32_t)r->st);
        r->sh->scale_tex_bits = (uint8_t)nvn_direct_scale_texture_bits((uint32_t)r->st); break; }
    for (unsigned k = 0; k < r->sh->e->bind_count; k++) if (r->sh->b[k].kind == VKA_KIND_LOOP_GUARD && !r->sh->loop_guard.buf && vka_static(16, V.sb_align, &r->sh->loop_guard)) {
        memset(r->sh->loop_guard.ptr, 0, 16); guard_add(key, &r->sh->loop_guard); }
}
// A shader met for the first time in this run: kept from an earlier run, or translated now with the draw's state (caller holds g_make_mu)
static rc_shader* rc_new(const prog_t* p, unsigned i, uint64_t key, uint64_t slot, const rc_control* control, uint32_t prim_inputs, int gl_depth) {
    rc_shader* r = calloc(1, sizeof *r); r->st = (int)control->stage;
    nvn_direct_shader o; uint64_t vin_types = 0; char why[300] = "";
    uint64_t t0 = now_ns();
    const rc_control* kc; const uint8_t* c1 = NULL; uint32_t c1_len = 0; int kept_depth;
    uint8_t* code = NULL;
    int kept = disk_get(slot, &o, &vin_types, &kept_depth, &r->prim, &kc, &c1, &c1_len), ok = kept;
    if (!kept) {
        uint32_t ncode, a, c1e; rc_c1_range(control, &a, &c1e);
        const uint64_t data = p->sd[i].data;
        code = rc_copy_code(data, control, &ncode);
        t_rc_unread = 0;
        if ((ok = rc_translate(data, code, ncode, control, t_draw, prim_inputs, gl_depth, &o, &vin_types, why, sizeof why, NULL))) {
            if (a < c1e && c1e <= ncode) { c1 = code + a; c1_len = c1e - a; }
            r->prim = o.per_primitive_outputs;
            if (!t_rc_unread) disk_put(slot, key, prim_inputs, &o, vin_types, gl_depth, control, c1, c1_len);
            else { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VLOG("recompiler: %016llx: a constant it read was not readable: not kept for the next run", (unsigned long long)key); }
            lv_drawn(key, r->st, &o, vin_types, "by its draw");
            big_draw(key, r->st, &o, 0, (now_ns() - t0) / 1000000);   // (EglantinePS5, guest-reads; a job's: sa_take)
            if (r->st == 5) cs_learn(key, &o, data);
        }
    }
    if (ok) {
        if (kept) g_cached++;
        rc_make(r, key, &o, control, c1, c1_len, vin_types, prim_inputs, why, sizeof why);
        if (!kept) vka_shader_translated_free(&o);
        if (*why || !r->sh) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64) VRED("recompiled shader %016llx (NVN stage %d): %s", (unsigned long long)key, r->st, *why ? why : "refused"); }
    } else {
        g_failed++;
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64) VRED("shader %016llx (NVN stage %d) not translated: %s; its draws are skipped", (unsigned long long)key, r->st, why);
    }
    free(code);
    uint64_t ms = (now_ns() - t0) / 1000000;
    unsigned made = g_made, total = made + g_failed;
    if (ms >= 50 || total <= 3 || total % 256 == 0)
        VLOG("recompiler: %016llx (NVN stage %d) in %llu ms; %u made (%u kept from earlier runs, %u of them ahead), %u not translated, %u with bindings the replay cannot fill", (unsigned long long)key, r->st,
             (unsigned long long)ms, made, (unsigned)g_cached, (unsigned)g_ahead, (unsigned)g_failed, (unsigned)g_unplaced);
    ol_lock(&g_mu); rc_put(&g_sh, slot, r); ol_unlock(&g_mu);
    return r;
}
// Making a shader (the frame path translating it, a prewarm thread taking it from the file): one at a time, so a key gets one vka_shader, the one
// the pipelines made ahead were keyed with
static pthread_mutex_t g_make_mu = PTHREAD_MUTEX_INITIALIZER;
static rc_shader* rc_lookup(uint64_t slot) { ol_lock(&g_mu); rc_ent* e = rc_find(&g_sh, slot); rc_shader* r = e ? e->val : NULL; ol_unlock(&g_mu); return r; }
// The recompiled shader of program p's stage i (key), translated at its first use with the draw's state (or as an earlier run kept it); *st its
// NVN stage (-1: no control section kept for the key). prim_inputs: a pixel shader's generic inputs its program's mesh shader writes per primitive
// (PerPrimitiveEXT, flag DMSH_VK_F_MESH_PRIM: a shader of its own, valid only in a mesh pipeline). gl_depth: the depth mode a depth stage is translated
// for (each mode has a translation of its own). NULL: not translated or refused (logged once)
vka_shader* vka_rc_shader(const prog_t* p, unsigned i, uint64_t key, uint32_t prim_inputs, int gl_depth, int* st) {
    *st = -1;
    const rc_control* control = rc_control_of(key);
    if (!control) return NULL;
    if (control->stage == 2) prim_inputs = vka_rc_gs_input();   // (Lichii)
    uint64_t slot = rc_translation_slot(key, prim_inputs, (int)control->stage, gl_depth, vka_rc_vin_types());
    rc_shader* r = rc_lookup(slot);
    if (!r) {
        pthread_mutex_lock(&g_make_mu);
        if (!(r = rc_lookup(slot))) r = rc_new(p, i, key, slot, control, prim_inputs, gl_depth);
        pthread_mutex_unlock(&g_make_mu);
    }
    *st = r->st;
    rc_use(r, slot);   // (EglantinePS5: the translation's use, for the prune at a later boot)
    return r->sh;
}
// Only the key is known here (the prewarm), not its stage: in the near-zero depth mode a depth stage's slot is looked at first, then the key's own, which
// then counts only for a stage without depth (in GL's, the key's own slot holds both)
static rc_shader* rc_by_slot(uint64_t key, uint64_t slot, int depth_ok, uint32_t prim_inputs) {
    rc_shader* r = rc_lookup(slot);
    if (r) return depth_ok || !rc_depth_stage(r->st) ? r : NULL;
    // Lichii: not met in this run yet: made from the translation an earlier run kept (prewarm, pipelines made ahead), and kept for the frame path
    nvn_direct_shader o; uint64_t vin_types; const rc_control* control; const uint8_t* c1; uint32_t c1_len; int gl_depth; uint32_t prim;
    if (!disk_get(slot, &o, &vin_types, &gl_depth, &prim, &control, &c1, &c1_len) || (!depth_ok && rc_depth_stage((int)control->stage))) return NULL;
    r = calloc(1, sizeof *r); r->st = (int)control->stage; r->prim = prim;
    char why[300] = "";
    rc_make(r, key, &o, control, c1, c1_len, vin_types, prim_inputs, why, sizeof why);
    g_cached++;
    unsigned n = ++g_ahead;
    if (*why || !r->sh) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 64) VRED("recompiled shader %016llx (NVN stage %d, kept): %s", (unsigned long long)key, r->st, *why ? why : "refused"); }
    if (n == 1 || !(n & (n - 1))) VLOG("recompiler: %u shaders made ahead from kept translations (prewarm)", n);
    ol_lock(&g_mu); rc_put(&g_sh, slot, r); ol_unlock(&g_mu);
    return r;
}
// Lichii: gs_in, a geometry shader's input primitive (vka_rc_gs_input; a prewarm record keeps it), 0 for the other stages; vin_types, a vertex shader's
// input types (the prewarm record's key)
vka_shader* vka_rc_by_key(uint64_t key, int gl_depth, uint32_t gs_in, uint64_t vin_types) {
    if (gs_in) {   // a geometry shader has a translation per input primitive only, in each depth mode
        const uint64_t slot = rc_translation_slot(key, gs_in, 2, gl_depth, 0);
        rc_shader* r = rc_lookup(slot);
        if (!r) { pthread_mutex_lock(&g_make_mu); r = rc_by_slot(key, slot, 1, gs_in); pthread_mutex_unlock(&g_make_mu); }
        return r ? r->sh : NULL;
    }
    const uint64_t own = rc_key(key), depth = rc_translation_slot(key, 0, 0, gl_depth, vin_types);
    rc_shader* r = rc_lookup(depth);
    if (!r) {
        pthread_mutex_lock(&g_make_mu);
        if (!(r = rc_by_slot(key, depth, 1, 0)) && !vin_types && depth != own) r = rc_by_slot(key, own, 0, 0);
        pthread_mutex_unlock(&g_make_mu);
    }
    return r ? r->sh : NULL;
}

// ---------- Speculative translations ----------
// Lichii: a vertex or pixel shader the game sets (nvnProgramSetShaders) that no earlier run kept is translated on a background thread without a draw's
// state (constant buffer words read as 0, no textures) and its stage library made in the most common state (vka_lib_ahead_shader), then let go of: only the pipeline cache
// keeps it. The draw still translates the shader with its own state and makes its own library, so what is drawn is always the draw's own translation; when the two SPIR-V
// modules are the same (2 in 3 of those made in time in mkw-race: about 2 in 3 vertex and 2 in 5 pixel shaders) that library is a cache hit instead of a compile on
// the frame path. Newest first: a racing game sets ~4,000 programs and draws ~900, those it set last soonest. First-met content (cold, the NVIDIA disk cache off):
// libraries compiled on the frame path 0.54 -> 0.41-0.43 per shader made (615 / 596 -> 448-515 a race), frame-path creation 54-56 -> 47-50 s; warm runs unchanged.
// Each shader done is marked in vk_recompiled.bin (disk_spec_done; one with a library once a pipeline cache save holds it: spec_made), so a warm run does not
// translate again the ones the game sets and never draws.
// A compute shader gets its pipeline made the same way (vka_cs_ahead_shader): a dispatch is never skipped, so the first one of a program compiled its pipeline on the
// frame path even with asynchronous pipelines on.
// Threads: an eighth of the host's, 1 to 4 (nice 10).
typedef struct { uint64_t key, data; const rc_control* control; uint8_t* code; uint32_t size; int pool, learn; uint64_t t; } spec_item;   // pool (EglantinePS5): from its shader code pool, before the game set it (spec_pool_add); learn: again, with what another program's dispatch answered (cs_learn; code is g_fam's)
static const size_t SPEC_MAX_BYTES = 64u << 20;
static size_t g_spec_bytes;
static spec_item* g_spec; static size_t g_spec_n, g_spec_cap; static int g_spec_up;
static pthread_mutex_t g_spec_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_spec_cv = PTHREAD_COND_INITIALIZER;
static _Atomic unsigned g_spec_made, g_spec_skipped, g_spec_failed, g_spec_huge;
// A translation over this many SPIR-V words is not made into a library ahead. Compile time grows about with the square of the size (NVIDIA 595, RTX 5080,
// A shooter 0400380020056000: 207k words 0.9 s, 770k 10.6 s, its eight ~2M-word uber-shaders more than 3 minutes), and a build still running
// when the emulator stops keeps it from stopping (nvn_direct_park waits 3 s). 256k stays above every other shader of the game (largest 207k, then 75k).
// A draw that meets the shader still makes its own
enum { SPEC_MAX_WORDS = 256 * 1024 };
// EglantinePS5 (DM_VK_SPEC_CS_MAX_WORDS, live, default 524288; 0: SPEC_MAX_WORDS): the bound for a compute shader found in its shader code pool, seconds before its first
// dispatch. A racing game's a92b80b99ab276b9 has 344511 words and takes 1.28 s to compile; the game sets it 0.2 s before that dispatch, which cannot be skipped
// (mkw388, frame 336: 1448 ms). Not for one met at its set: that build would only run beside the dispatch's own
static _Thread_local int t_spec_pool;
static _Thread_local size_t t_spec_words;   // (EglantinePS5) the SPIR-V words of this thread's last translation whose library or pipeline was made (spec_finish)
static size_t spec_max_words(int st) {
    const int n = st == 5 && t_spec_pool ? VKA_ENV("DM_VK_SPEC_CS_MAX_WORDS", 512 * 1024) : 0;
    return n > SPEC_MAX_WORDS ? (size_t)n : (size_t)SPEC_MAX_WORDS;
}
static _Atomic int g_spec_busy;

// keep (EglantinePS5, generic-first: nvn_recompile_ahead.inc gen_lib_keep, gen_keep): a large shader's stage library is made as rc_make's shader's would be
// and kept in the library map (vka_lib_ahead_shader_keep), not destroyed for the driver's caches alone
static _Thread_local int t_cs_left;   // (DM_VK_CS_INTERP) rc_ahead_make left the pipeline to the program's first dispatch
static int rc_ahead_make(uint64_t key, const uint8_t* code, uint32_t size, const rc_control* control,
                         const nvn_direct_shader* o, uint64_t vin_types, int require_warmed, int keep) {
    const int st = (int)control->stage;
    char why[300] = "", err[200];
    dmsh_vk_bind* b = rc_binds(o, st, control, why, sizeof why);
    uint32_t a, e;
    rc_c1_range(control, &a, &e);
    const uint32_t c1_len = a < e && e <= size ? e - a : 0;
    vka_shlib* L = b && !*why ? rc_lib(key, rc_vks(st), keep && o->uses_render_area ? VKA_F_RENDER_AREA : 0, o, b, o->desc_count,
                                       c1_len ? code + a : NULL, c1_len, vin_types, err, sizeof err) : NULL;
    free(b);
    vka_shader* s = L ? vka_shader_scratch(L, key) : NULL;
    int made = s != NULL;
    if (s && st == 5) {
        // (DM_VK_CS_INTERP: its dispatch needs no pipeline)
        if (!require_warmed && vka_ip_ahead_enough(s)) { t_cs_left = 1; vka_shader_scratch_free(s); free((void*)L->base); free(L); return 1; }
        const int warmed = vka_cs_ahead_shader(s); if (!warmed || !vka_cs_ref_of(s, &t_cs_ref)) t_cs_ref.magic = 0;
        if (require_warmed) made = warmed;
    } else if (s && keep) vka_lib_ahead_shader_keep(s, st == 0 ? 1 : 2);
    else if (s) vka_lib_ahead_shader(s, st == 0 ? 1 : 2);
    vka_shader_scratch_free(s);
    if (L) { free((void*)L->base); free(L); }
    return made;
}

int nvn_direct_precache_compute(const uint8_t* code, size_t code_size, const uint8_t* control,
                                size_t control_size) {
    // +0xba is the last two-byte field read by the compute binding layout.
    if (!code || !control || control_size < 0xbc || !nvn2_control(control) || control[0x56] != 5)
        return 0;
    const uint32_t ncode = rd32(control, 0x44), instructions = rd32(control, 0x38);
    const uint32_t c1 = rd32(control, 0x40);
    if (code_size != ncode || ncode >= (1u << 24) || !instructions || instructions % 16 ||
        c1 % 16 || instructions > c1 || c1 > ncode || !vka_pso_cache_ready()) return 0;
    const VkPhysicalDeviceLimits* limits = &V.props.limits;
    uint32_t invocations = limits->maxComputeWorkGroupInvocations;
    for (unsigned i = 0; i < 3; i++) {
        const uint32_t axis = rd32(control, 0x58 + i * 4);
        if (!axis || axis > limits->maxComputeWorkGroupSize[i] || axis > invocations) return 0;
        invocations /= axis;
    }
    if (rd32(control, 0x64) > limits->maxComputeSharedMemorySize) return 0;

    rc_control* copy = calloc(1, sizeof *copy + NVN_DIRECT_NVN2_CONTROL_SIZE);
    if (!copy) return 0;
    copy->stage = 5;
    copy->size = NVN_DIRECT_NVN2_CONTROL_SIZE;
    memcpy(copy->bytes, control, control_size < copy->size ? control_size : copy->size);
    uint8_t digest[8];
    nvn_shader_hash(copy->bytes, code, ncode, digest);
    const uint64_t key = rc_key(vka_shlib_key(digest));
    nvn_direct_shader o;
    uint64_t vin_types;
    char why[300];
    int warmed = 0;
    if (rc_translate(0, code, ncode, copy, NULL, 0, 0, &o, &vin_types, why, sizeof why, NULL)) {
        if (o.spirv_words <= SPEC_MAX_WORDS)
            warmed = rc_ahead_make(key, code, ncode, copy, &o, vin_types, 1, 0);
        vka_shader_translated_free(&o);
    }
    free(copy);
    return warmed;
}

// EglantinePS5 (DM_VK_SPEC_POINTERS, live, default 1; 0: gen_translate alone): a compute program that stores through an address it loads from a pointer table: without a
// draw no table entry reads as an address, so the store finds no buffer and the program is written for guest memory's table (NVN_DIRECT_DESC_GMEM_MAP), which no
// draw's translation of it was: an adventure game's a039399e6336de1b, 3a26262eee1427c9 and 5a2e37058f21c8a5, compiled ahead and then again at their dispatches for 685,
// 690 and 714 ms (oot395c). Such a program is translated again (~40 ms each) with more and more of its words taken as addresses (gen_assume: 1, 2, 3); the first of them
// whose stores all find buffers is the one compiled. None: the first translation, as before
static int gen_gmem(const sa_job* j) { for (uint32_t k = 0; k < j->o.desc_count; k++) if (j->o.descs[k].kind == NVN_DIRECT_DESC_GMEM_MAP) return 1; return 0; }
// oot397c: those three were still "left so" (nvn_recompile_ahead.inc gen_assume says why). Which entries of the game's table are empty is not in the program at all, so:
//  - DM_VK_SPEC_POINTERS_ALT (live, default 1; 0: none): where 1 and 2 give two programs without such a store, both are compiled (*alt), as either may be the draw's.
//  - DM_VK_SPEC_LEARN (live, default 1; 0: off): every program translated for guest memory's table is kept (g_fam, its code: at most FAM_MAX and 4 MiB). When one is dispatched
//    and none of its translations was the draw's, what the dispatch answered is noted (cs_learn) and the others that ask the same words are made again with
//    those answers on vk-specbig: 3a26262e and 5a2e3705 came 1.4 and 2.2 s after a039399e, and one takes ~0.6 s. Ones the game sets meanwhile go first.
//  - DM_VK_SPEC_LEARN_ALT (live, default 1; 0: gen_assume 4 alone): with answers known, up to three programs are made from them (gen_assume 5, 6, 4: they differ in the words
//    no answer is known for) and each that differs is compiled: ~0.9 s of vk-specbig each, long before the dispatch when the answers are a seed's (oot403c: 100 s before).
enum { FAM_MAX = 64, FAM_HASH = 8 };
static int big_push_locked(sa_job* j, const spec_item* it);
static struct { spec_item it; sa_job* asked; uint64_t hash[FAM_HASH]; int nhash, met, queued; } g_fam[FAM_MAX]; static size_t g_fam_bytes;   // under g_sa_mu
static int fam_find_locked(uint64_t key) { for (int i = 0, n = atomic_load(&g_nfam); i < n; i++) if (g_fam[i].it.key == key) return i; return -1; }
static void fam_keep(uint64_t key, uint64_t data, const rc_control* control, const uint8_t* code, uint32_t size, const sa_job* j) {
    if (VKA_ENV("DM_VK_SPEC_LEARN", 1) <= 0 || size < 16384) return;
    uint8_t* c = malloc(size); sa_job* a = c ? gen_asked(j) : NULL;
    if (!a) { free(c); return; }
    memcpy(c, code, size); a->refs = 1;
    sa_lock();
    const int n = atomic_load(&g_nfam), ok = n < FAM_MAX && g_fam_bytes + size <= 4u << 20 && fam_find_locked(key) < 0;
    if (ok) {
        memset(&g_fam[n], 0, sizeof g_fam[n]);
        g_fam[n].it = (spec_item){key, data, control, c, size, 1, 1}; g_fam[n].asked = a; g_fam_bytes += size;
        atomic_store(&g_nfam, n + 1);
    }
    sa_unlock();
    if (!ok) { free(c); sa_unref(a); }
}
static int fam_made(uint64_t key, const nvn_direct_shader* o) {   // 1 = the same SPIR-V was made for key already; else it is noted as made
    const uint64_t h = big_hash(o); int had = 0;
    sa_lock();
    const int i = fam_find_locked(key);
    if (i >= 0) {
        for (int k = 0; k < g_fam[i].nhash && !had; k++) had = g_fam[i].hash[k] == h;
        if (!had) { if (g_fam[i].nhash == FAM_HASH) g_fam[i].nhash--; g_fam[i].hash[g_fam[i].nhash++] = h; }
    }
    sa_unlock();
    return had;
}
// This thread's copy of what was learnt, when at least 4 words j asked for were addresses in it: 1
static int learn_take(const sa_job* j) {
    if (!atomic_load_explicit(&g_learn_gen, memory_order_acquire) || VKA_ENV("DM_VK_SPEC_LEARN", 1) <= 0) return 0;
    if (!t_learn && !(t_learn = malloc(LEARN_MAX * sizeof *t_learn))) return 0;
    sa_lock(); t_nlearn = g_nlearn; memcpy(t_learn, g_learn, (size_t)t_nlearn * sizeof *t_learn); sa_unlock();
    uint8_t seen[LEARN_MAX] = {0}; int same = 0;
    for (size_t at = 0; at + sizeof(sa_ent) <= j->log_n && same < 4;) {
        sa_ent e; memcpy(&e, j->log + at, sizeof e); at += sizeof e;
        if (e.kind == 1 && e.ok) at += ((size_t)e.a + 7) & ~(size_t)7;
        if (e.kind != 6) continue;
        const int i = learn_find(t_learn, t_nlearn, e.a, e.b, ~0u);
        if (i >= 0 && t_learn[i].yes && !seen[i]) { seen[i] = 1; same++; }
    }
    return same >= 4;
}
// A compute program's first dispatch in this run, its own translation o made (the frame path): was one of the translations made ahead it?
static void cs_learn(uint64_t key, const nvn_direct_shader* o, uint64_t data) {
    if (!atomic_load_explicit(&g_nfam, memory_order_acquire) || VKA_ENV("DM_VK_SPEC_LEARN", 1) <= 0 || !t_draw) return;
    sa_lock(); const int mine = fam_find_locked(key) >= 0; sa_unlock();
    if (!mine) return;
    const uint64_t h = big_hash(o);
    sa_lock();
    const int f = fam_find_locked(key); int hit = 0;   // (entries stay)
    const sa_job* asked = NULL; const rc_control* control = NULL;
    if (f >= 0) { hit = -g_fam[f].met; g_fam[f].met = 1; asked = g_fam[f].asked; control = g_fam[f].it.control; for (int k = 0; k < g_fam[f].nhash && !hit; k++) hit = g_fam[f].hash[k] == h; }
    sa_unlock();
    if (hit < 0) return;   // (not its first)
    static _Atomic int nl;
    if (hit) { if (atomic_fetch_add(&nl, 1) < 48) VLOG("recompiler: compute shader %016llx, which stored to no buffer without a draw: one of its translations made ahead IS its dispatch's (%zu SPIR-V words; DM_VK_SPEC_POINTERS, DM_VK_SPEC_LEARN)", (unsigned long long)key, (size_t)o->spirv_words); return; }
    rc_ctx* x = calloc(1, sizeof *x); learn_ent* l = malloc(LEARN_MAX * sizeof *l); int n = 0;
    if (!x || !l) { free(x); free(l); return; }
    x->d = t_draw; x->st = 5; x->control = control;
    // The words: those this dispatch's translation asked for, and those the one without a draw did (a look-ahead worker's translation notes none)
    if (t_ask && t_ask->data == data) for (int i = 0; i < t_ask->n && n < LEARN_MAX; i++) l[n++] = (learn_ent){t_ask->e[i].bank, t_ask->e[i].off, t_ask->e[i].ind, 0};
    for (size_t at = 0; at + sizeof(sa_ent) <= asked->log_n && n < LEARN_MAX;) {
        sa_ent e; memcpy(&e, asked->log + at, sizeof e); at += sizeof e;
        if (e.kind == 1 && e.ok) at += ((size_t)e.a + 7) & ~(size_t)7;
        if (e.kind == 6 && learn_find(l, n, e.a, e.b, ~0u) < 0) l[n++] = (learn_ent){e.a, e.b, ~0u, 0};
    }
    int yes = 0;
    for (int i = 0; i < n; i++) {
        uint8_t byte; uint64_t q = (uint64_t)rc_cbuf(x, l[i].bank, l[i].off) | (uint64_t)rc_cbuf(x, l[i].bank, l[i].off + 4) << 32;
        if (l[i].ind != ~0u && !(q && rc_read(NULL, q, &byte, 1) && rc_read(NULL, q + l[i].ind, &q, sizeof q))) q = 0;
        yes += l[i].yes = q && rc_read(NULL, q, &byte, 1);
    }
    free(x);
    if (atomic_fetch_add(&nl, 1) < 48) {   // (the empty ones too: the 16-byte steps asked for in a bank from its first address to 0x80 past its last)
        char ys[700] = "", ns[500] = ""; size_t yo = 0, no = 0;
        for (int i = 0; i < n; i++) {
            uint32_t lo = ~0u, hi = 0;
            if (!l[i].yes) for (int k = 0; k < n; k++) if (l[k].yes && l[k].bank == l[i].bank && l[k].ind == ~0u) { if (l[k].off < lo) lo = l[k].off; if (l[k].off > hi) hi = l[k].off; }
            char* const s = l[i].yes ? ys : ns; size_t* const so = l[i].yes ? &yo : &no; const size_t cap = l[i].yes ? sizeof ys : sizeof ns;
            if ((!l[i].yes && (l[i].ind != ~0u || lo == ~0u || l[i].off < lo || l[i].off > hi + 0x80 || (l[i].off - lo) % 16)) || *so + 40 > cap) continue;
            *so += (size_t)snprintf(s + *so, cap - *so, l[i].ind == ~0u ? " c%u+%x" : " *(c%u+%x)+%x", l[i].bank, l[i].off, l[i].ind);
        }
        VLOG("recompiler: compute shader %016llx, which stored to no buffer without a draw: none of its translations made ahead is its dispatch's (%zu SPIR-V words). Of %d words asked for %d are buffers' addresses:%s; none, in the same tables:%s (DM_VK_SPEC_LEARN)",
             (unsigned long long)key, (size_t)o->spirv_words, n, yes, ys, ns[0] ? ns : " no word");
    }
    int again = 0;
    sa_lock();
    for (int i = 0; i < n; i++) {
        int at = learn_find(g_learn, g_nlearn, l[i].bank, l[i].off, l[i].ind);
        if (at < 0 && g_nlearn < LEARN_MAX) at = g_nlearn++;
        if (at >= 0) g_learn[at] = l[i];
    }
    atomic_fetch_add_explicit(&g_learn_gen, 1, memory_order_release);
    for (int i = 0, nf = yes >= 4 ? atomic_load(&g_nfam) : 0; i < nf; i++)
        if (!g_fam[i].met && !g_fam[i].queued && big_push_locked(NULL, &g_fam[i].it)) { g_fam[i].queued = 1; again++; }
    sa_unlock();
    free(l);
    static _Atomic int na; if (again && atomic_fetch_add(&na, 1) < 16) VLOG("recompiler: %d compute shaders like %016llx, not dispatched yet, looked at again on vk-specbig with its answers", again, (unsigned long long)key);
}
static _Thread_local int t_spec_again;   // spec_translate for a spec_item::learn: only a translation with learnt answers, else NULL
static sa_job* spec_translate(uint64_t key, uint64_t data, const uint8_t* code, uint32_t size, const rc_control* control, int gl_depth, sa_job** alt) {
    t_npair = 0; *alt = NULL;
    sa_job* j = gen_translate(key, data, code, size, control, gl_depth);
    if (!j || !j->ok || control->stage != 5 || !j->asked_ptr || VKA_ENV("DM_VK_SPEC_POINTERS", 1) <= 0 || VKA_ENV("DM_VK_SPEC_PREDICT", 1) <= 0 || !gen_gmem(j)) {
        if (t_spec_again && j) { sa_unref(j); j = NULL; }
        return j;
    }
    sa_job* b = NULL; static _Atomic int nl;
    if (learn_take(j)) {
        static const int how[3] = {5, 6, 4};
        sa_job* last = NULL;   // (b: the first of them, the others behind it by next)
        for (int i = VKA_ENV("DM_VK_SPEC_LEARN_ALT", 1) > 0 ? 0 : 2; i < 3 && !(b && vka_stopping()); i++) {
            sa_job* const c = gen_new(key, data, control, gl_depth);
            if (!c) break;
            c->assume = how[i]; gen_run(c, code, size, NULL);
            const int fits = c->ok && !gen_gmem(c), had = fits && fam_made(key, &c->o);
            if (atomic_fetch_add(&nl, 1) < 160)
                VLOG("recompiler: compute shader %016llx translated without a draw with the addresses a dispatch of a program like it had (%d): %s%s (%zu SPIR-V words; DM_VK_SPEC_LEARN)", (unsigned long long)key, how[i],
                     !c->ok ? c->o.error : fits ? "its stores find buffers" : "still stores to no buffer", had ? ", made already" : "", c->ok ? (size_t)c->o.spirv_words : (size_t)0);
            if (!fits || had) { sa_unref(c); continue; }
            if (!b) { if (!t_spec_again) fam_keep(key, data, control, code, size, j), fam_made(key, &c->o); b = c; }
            else last->next = c;
            last = c;
        }
        if (b) { *alt = b->next; b->next = NULL; sa_unref(j); return b; }
    }
    if (t_spec_again) { sa_unref(j); return NULL; }
    t_big_any = 1; big_spec(key, &j->o, j); t_big_any = 0;   // (its questions, for its first dispatch's lines)
    fam_keep(key, data, control, code, size, j);
    int as = 1, got = 0; char tried[400] = ""; size_t tn = 0;
    for (; as <= 3 && !vka_stopping(); as++) {
        if (b && (as != 2 || !b->asked_2 || VKA_ENV("DM_VK_SPEC_POINTERS_ALT", 1) <= 0)) break;   // (assumption 2 differs from 1: tried too)
        sa_job* const c = gen_new(key, data, control, gl_depth);
        if (!c) break;
        c->assume = as; gen_run(c, code, size, NULL);
        const int fits = c->ok && !gen_gmem(c);
        if (tn < sizeof tried) tn += (size_t)snprintf(tried + tn, sizeof tried - tn, "; %d: %s, %zu words", as, !c->ok ? c->o.error : fits ? "its stores find buffers" : "still to no buffer", c->ok ? (size_t)c->o.spirv_words : (size_t)0);
        if (fits && !b) { b = c; got = as; }
        else if (fits && big_hash(&c->o) != big_hash(&b->o)) *alt = c;
        else sa_unref(c);
    }
    if (atomic_fetch_add(&nl, 1) < 96) {
        char ar[400] = ""; size_t ao = 0; int strong = 0, weak = 0, arrays = 0;
        for (int i = 0; i < t_npair; i++) {
            if (!t_pair[i].stride) { if (t_pair[i].weak) weak++; else strong++; }
            else if (++arrays && ao + 40 < sizeof ar) ao += (size_t)snprintf(ar + ao, sizeof ar - ao, " c%u+%x+n*%x", t_pair[i].bank, t_pair[i].off, t_pair[i].stride);
        }
        VLOG("recompiler: compute shader %016llx translated without a draw stores to addresses of no buffer (%zu SPIR-V words, %u pointer questions; it builds addresses of %d word pairs, %d more of two addresses' halves, %d arrays of pairs:%s): %s%s (DM_VK_SPEC_POINTERS)%s", (unsigned long long)key, (size_t)j->o.spirv_words, j->asked_ptr, strong, weak, arrays, arrays ? ar : " none",
             !b ? "left so" : got == 1 ? "translated with those pairs taken as addresses" : got == 2 ? "translated with those pairs, the arrays and pointer tables' entries taken as addresses" : "translated with table entries and every uniform word pair taken as addresses",
             *alt ? ", and 2 is compiled too" : "", tried);
    }
    fam_made(key, b ? &b->o : &j->o); if (*alt) fam_made(key, &(*alt)->o);
    if (!b) return j;
    sa_unref(j);
    return b;
}
// (EglantinePS5, spec-keep; DM_VK_SPEC_LIB_LATE, live, default 0; 1: an adventure game's) Translations of a burst before their libraries. The speculative thread made each shader's library (tens of ms)
// before it translated the next, so in a new area most of what the game had just set had no translation when its draw came. Now that a translation is kept for its draw
// (DM_VK_SHADER_GENERIC_SMALL), the thread translates what was set up to 2 s before a shader whose library waits, then makes the libraries, the newest first; at most SPEC_LIB_Q wait
enum { SPEC_LIB_Q = 64 };
static struct { spec_item it; sa_job* j; } g_spec_lib[SPEC_LIB_Q]; static int g_spec_nlib;   // (under g_spec_mu) j: the queue's reference; it.code is the queue's, counted in g_spec_bytes
static _Thread_local int t_spec_defer;   // this thread is spec_main
static int spec_lib_next_locked(void) { return g_spec_nlib && (!g_spec_n || g_spec[g_spec_n - 1].t + 2000000000ull <= g_spec_lib[g_spec_nlib - 1].it.t); }   // 1: a library is next, not a translation
static int spec_defer(const spec_item* it, sa_job* j) {   // 1: j's library waits (the item's code and the caller's reference are the queue's)
    if (!t_spec_defer || !it->t || it->pool || it->learn || it->control->stage > 1 || VKA_ENV("DM_VK_SPEC_LIB_LATE", 0) <= 0 || vka_stopping() || !gsm_keep(j, it->code, it->size)) return 0;
    pthread_mutex_lock(&g_spec_mu);
    const int ok = g_spec_nlib < SPEC_LIB_Q && g_spec_n && g_spec[g_spec_n - 1].t + 2000000000ull > it->t;
    if (ok) { g_spec_lib[g_spec_nlib].it = *it; g_spec_lib[g_spec_nlib++].j = j; }
    pthread_mutex_unlock(&g_spec_mu);
    return ok;
}
// One speculative translation (g_spec_busy counts it while it runs)
static void spec_one(spec_item it) {
    ol_lock(&g_mu); disk_open(); int known = rc_find(&g_disk, it.key) || rc_find(&g_sh, it.key) || rc_find(&g_spec_done, it.key) || vka_cs_store_known(it.key); ol_unlock(&g_mu);
    if (it.learn) { sa_lock(); const int i = fam_find_locked(it.key); if (i >= 0) g_fam[i].queued = 0; sa_unlock(); }   // (a later dispatch may have other answers)
    if (it.learn) { ol_lock(&g_mu); known = rc_find(&g_sh, it.key) != NULL; ol_unlock(&g_mu); }   // (EglantinePS5, DM_VK_SPEC_LEARN: done before, but not as its dispatch will need it)
    if (known) { g_spec_skipped++; return; }   // kept from an earlier run (made ahead), met by a draw already, or done speculatively in an earlier run
    int st = (int)it.control->stage;
    if (VKA_ENV("DM_VK_SPEC_PREDICT", 1) < 0) {   // (EglantinePS5: -1, the translation as it was before generic-first: every word read as 0, nothing logged, the library for the caches only)
        nvn_direct_shader po; uint64_t vin_types; char why[300]; why[0] = 0;
        if (!rc_translate(it.data, it.code, it.size, it.control, NULL, 0, !vka_depth_zero(), &po, &vin_types, why, sizeof why, NULL)) { g_spec_failed++; disk_spec_done(it.key); return; }
        big_spec(it.key, &po, NULL);
        if (po.spirv_words > SPEC_MAX_WORDS) {
            VLOG("recompiler: %016llx (NVN stage %d) not made ahead: %zu SPIR-V words (over %d)", (unsigned long long)it.key, st, (size_t)po.spirv_words, (int)SPEC_MAX_WORDS);
            g_spec_huge++; vka_shader_translated_free(&po); disk_spec_done(it.key); return;
        }
        const int pmade = rc_ahead_make(it.key, it.code, it.size, it.control, &po, vin_types, 0, 0);
        vka_shader_translated_free(&po);
        if (!pmade) { g_spec_failed++; disk_spec_done(it.key); return; }
        spec_made(it.key); ++g_spec_made;
        return;
    }
    // (EglantinePS5, generic-first: translated as rc_translate(it.data, it.code, it.size, it.control, NULL, 0, the depth mode) did, with the driver's storage rows
    // taken as bound (DM_VK_SPEC_PREDICT) and what it asked of the state logged; a large vertex or pixel shader's library is kept in the library map
    // (DM_VK_SPEC_KEEP_WORDS) and its translation for its draw (DM_VK_SHADER_GENERIC_WORDS))
    t_spec_again = it.learn;
    sa_job *alt = NULL, *const gj = spec_translate(it.key, it.data, it.code, it.size, it.control, !vka_depth_zero(), &alt);
    t_spec_again = 0;
    if (!gj && it.learn) return;   // (nothing like what was learnt, or made already)
    if (gj && gj->ok) spt_look(it.key, 1);
    if (gj && gj->ok && !alt && gj->o.spirv_words < (size_t)gen_words() && spec_defer(&it, gj)) { t_spec_defer = 2; return; }   // (2: told to spec_main, the code is not its any more)
    spec_finish(it.key, it.code, it.size, it.control, gj);
    while (alt) {   // (EglantinePS5, DM_VK_SPEC_POINTERS_ALT, DM_VK_SPEC_LEARN_ALT)
        sa_job* const next = alt->next; alt->next = NULL;
        if (vka_stopping()) sa_unref(alt); else spec_finish(it.key, it.code, it.size, it.control, alt);
        alt = next;
    }
}
// What follows a speculative translation gj (NULL: none; the caller's reference is given back here): its library or pipeline and its marks. Also the early
// jobs' (EglantinePS5, early-translate: nvn_recompile_ahead.inc gen_early, on a shader-ahead worker, with the job's own code)
static void spec_finish(uint64_t key, const uint8_t* code, uint32_t size, const rc_control* control, sa_job* gj) {
    const int st = (int)control->stage;
    if (!gj || !gj->ok) { if (gj) { if (gj->early) gen_remove(gj); sa_unref(gj); } g_spec_failed++; disk_spec_done(key); return; }
    const nvn_direct_shader* o = &gj->o;
    big_spec(key, o, gj);   // (EglantinePS5, guest-reads: a large shader's speculative translation noted for its first draw's line, big_draw)
    if (o->spirv_words > spec_max_words(st)) {
        VLOG("recompiler: %016llx (NVN stage %d) not made ahead: %zu SPIR-V words (over %d)", (unsigned long long)key, st, (size_t)o->spirv_words, (int)spec_max_words(st));
        if (gj->early) gen_remove(gj);
        g_spec_huge++; sa_unref(gj); disk_spec_done(key); return;
    }
    // (a draw met it while it was translated: that draw makes its own library or pipeline now, and this one would only compile the same beside it)
    ol_lock(&g_mu); const int known = rc_find(&g_sh, gj->slot) != NULL; ol_unlock(&g_mu);
    if (known) { if (gj->early) gen_remove(gj); g_spec_skipped++; sa_unref(gj); return; }
    if (st == 5) csk_keep(gj, code, size);   // (EglantinePS5, first-view: for its dispatch, before the pipeline, which takes longer)
    lv_note(gj); lp_note(gj);   // (EglantinePS5, zelda-ahead, resort-ahead)
    const int keep = gen_keep(gj, code, size);
    t_cs_left = 0;
    const int made = rc_ahead_make(key, code, size, control, o, 0, 0, keep || gen_lib_keep(gj));
    t_spec_words = made ? o->spirv_words : 0;
    // (its translation is kept, csk_keep; not marked as done: the next run makes it again)
    if (t_cs_left) { sa_unref(gj); ++g_spec_made; return; }
    if (!made && keep) gen_remove(gj);
    if (made && st == 5) ref_keep(gj, code, size);
    sa_unref(gj);
    if (!made) { g_spec_failed++; disk_spec_done(key); return; }
    spec_made(key);
    unsigned n = ++g_spec_made;
    if (n == 1 || !(n & (n - 1))) VLOG("recompiler: %u shaders translated speculatively and their libraries made (%u kept or drawn already, %u not translated without a draw, %u too large)", n, (unsigned)g_spec_skipped, (unsigned)g_spec_failed, (unsigned)g_spec_huge);
}
// (EglantinePS5, zelda-ahead; DM_VK_SPEC_AGAIN) One large vertex shader the game set and has not drawn, made again with the vertex input types and depth clamp the draws of shaders with
// the same inputs had (lv_pick): 1 = there was one. The game's memory is read again: what lies there now must be the shader still
static void lv_wake(void) { pthread_cond_signal(&g_spec_cv); }   // (from the replay thread, so without g_spec_mu: a wake missed waits for the next shader set or state met)
static int lv_run(void) {
    lv_job q;
    if (!lv_pick(&q)) return 0;
    const uint64_t t0 = now_ns();
    uint32_t size = 0; uint8_t md[8]; uint8_t* code = rc_copy_code(q.data, q.control, &size);
    if (code) nvn_shader_hash(q.control->bytes, code, size, md);
    if (!code || rc_key(vka_shlib_key(md)) != q.key) { free(code); return 1; }
    sa_job* const j = gen_new(q.key, q.data, q.control, !vka_depth_zero());
    if (j) {
        j->vin_types = q.vin; j->slot = rc_translation_slot(q.key, 0, 0, j->gl_depth, q.vin); j->tset = t0;
        gen_run(j, code, size, NULL);
        if (j->ok && !vka_stopping()) {
            lv_made(&q, big_hash(&j->o));
            gsm_keep(j, code, size);
            if (q.lib) { vka_lib_ahead_clamp(q.clamp); (void)rc_ahead_make(q.key, code, size, q.control, &j->o, q.vin, 0, 0); vka_lib_ahead_clamp(0); }
        }
        const unsigned n = atomic_load(&g_lv_made);
        if (n <= 4 || !(n & (n - 1)))
            VLOG("recompiler: %u large vertex shaders made ahead again as the draws of others with their inputs were met (of %d noted; drawn since: %u with the right input types, %u without); %016llx for input types %#llx, depth clamp %d%s in %.1f ms (DM_VK_SPEC_AGAIN)",
                 n, atomic_load(&g_nlv), atomic_load(&g_lv_right), atomic_load(&g_lv_wrong), (unsigned long long)q.key, (unsigned long long)q.vin, q.clamp, q.lib ? "" : ", its translation alone", (now_ns() - t0) / 1e6);
        sa_unref(j);
    }
    free(code);
    return 1;
}
// (EglantinePS5, resort-ahead; DM_VK_SPEC_AGAIN_PS) One pixel shader made again with the texture types met at draws since its first translation (lp_pick): 1 = there was one
static int lp_run(void) {
    lp_job q;
    if (!lp_pick(&q)) return 0;
    uint32_t size = 0; uint8_t md[8]; uint8_t* code = rc_copy_code(q.data, q.control, &size);
    if (code) nvn_shader_hash(q.control->bytes, code, size, md);
    sa_job* const j = code && rc_key(vka_shlib_key(md)) == q.key ? gen_new(q.key, q.data, q.control, !vka_depth_zero()) : NULL;
    if (j) {
        j->tset = now_ns();
        gen_run(j, code, size, NULL);
        if (j->ok && j->o.spirv_words <= SPEC_MAX_WORDS && !vka_stopping()) {
            if (gsm_max() > 0) { gsm_drop(j->slot); gsm_keep(j, code, size); }   // (in the first one's place, which is not the draw's as far as known)
            if (rc_ahead_make(q.key, code, size, q.control, &j->o, 0, 0, 0)) lp_made(&q, j);
        }
        const unsigned n = atomic_load(&g_lp_c[LP_C_MADE]);
        if (n <= 2 || !(n & (n - 1))) lp_line("made again");
        sa_unref(j);
    }
    free(code);
    return 1;
}
// The emulator shuts down (vka_stop): the threads drop what is queued and end, as what they use (the game's memory, Lichii's recompiler and device) goes away
static _Atomic int g_ga_go; static void ga_run(void);   // (EglantinePS5, DM_VK_GEOM_AHEAD, nvn_recompile_geom.inc) 1: there may be a pair to make, 2: one known to be drawn
enum { GA_EVERY = 16, GA_SOON = 3 };   // one of them after that many others while there are others (GA_SOON: g_ga_go 2)
static void* spec_main(void* a) {
    (void)a; setpriority(PRIO_PROCESS, 0, 10);
    int gothers = 0;   // (DM_VK_GEOM_AHEAD) the other jobs since the last geometry program
    int others = 0;   // (EglantinePS5, resort-ahead) the other jobs since the last pixel shader made again
    for (;;) {
        pthread_mutex_lock(&g_spec_mu);
        while (!g_spec_n && !g_spec_nlib && !atomic_load_explicit(&g_lv_go, memory_order_acquire) && !atomic_load_explicit(&g_lp_go, memory_order_acquire) && !atomic_load_explicit(&g_ga_go, memory_order_acquire) && !vka_stopping()) pthread_cond_wait(&g_spec_cv, &g_spec_mu);
        if (vka_stopping()) { pthread_mutex_unlock(&g_spec_mu); return NULL; }
        pthread_mutex_unlock(&g_spec_mu);
        vka_cpu_gate_in(1);   // (EglantinePS5, DM_VK_CPU_GATE: before the job is taken)
        pthread_mutex_lock(&g_spec_mu);
        if (!vka_stopping() && ((atomic_load_explicit(&g_lp_go, memory_order_acquire) && ((!g_spec_n && !g_spec_nlib) || others >= LP_EVERY)) ||
                                (others >= LP_EVERY && lp_most() > 0 && atomic_load_explicit(&g_lv_go, memory_order_acquire)))) {   // (EglantinePS5, resort-ahead: the large vertex shaders' too)
            atomic_fetch_add(&g_spec_busy, 1);
            pthread_mutex_unlock(&g_spec_mu);
            if (!lp_run() && atomic_load_explicit(&g_lv_go, memory_order_acquire)) lv_run();
            others = 0;
            atomic_fetch_sub(&g_spec_busy, 1);
            vka_cpu_gate_out();
            continue;
        }
        if (!vka_stopping() && atomic_load_explicit(&g_ga_go, memory_order_acquire) && ((!g_spec_n && !g_spec_nlib) || gothers >= (atomic_load(&g_ga_go) == 2 ? GA_SOON : GA_EVERY))) {   // (EglantinePS5, DM_VK_GEOM_AHEAD)
            atomic_fetch_add(&g_spec_busy, 1);
            pthread_mutex_unlock(&g_spec_mu);
            ga_run();
            gothers = 0;
            atomic_fetch_sub(&g_spec_busy, 1);
            vka_cpu_gate_out();
            continue;
        }
        if (gothers < GA_EVERY) gothers++;
        if (others < LP_EVERY) others++;
        if (!g_spec_n && !g_spec_nlib && !vka_stopping() && atomic_load_explicit(&g_lv_go, memory_order_acquire)) {   // (EglantinePS5, zelda-ahead: nothing the game set waits)
            atomic_fetch_add(&g_spec_busy, 1);
            pthread_mutex_unlock(&g_spec_mu);
            lv_run();
            atomic_fetch_sub(&g_spec_busy, 1);
            vka_cpu_gate_out();
            continue;
        }
        if ((!g_spec_n && !g_spec_nlib) || vka_stopping()) { pthread_mutex_unlock(&g_spec_mu); vka_cpu_gate_out(); continue; }
        if (spec_lib_next_locked()) {   // (spec-keep: a library that waited; spec_finish gives the reference back)
            const typeof(g_spec_lib[0]) L = g_spec_lib[--g_spec_nlib];
            atomic_fetch_add(&g_spec_busy, 1);
            pthread_mutex_unlock(&g_spec_mu);
            spec_finish(L.it.key, L.it.code, L.it.size, L.it.control, L.j);
            free(L.it.code);
            pthread_mutex_lock(&g_spec_mu);
            g_spec_bytes -= L.it.size;
            pthread_mutex_unlock(&g_spec_mu);
            atomic_fetch_sub(&g_spec_busy, 1);
            vka_cpu_gate_out();
            continue;
        }
        size_t at = g_spec_n - 1;   // the newest first: the game draws what it set last soonest
        // (EglantinePS5, resort-ahead; DM_VK_SPEC_BIG_FIRST_KB, live, default 0: off) Before the others the newest vertex or pixel shader the game set with that many KiB of code. A party
        // game sets ~2,000 in its first 90 s, this one thread is through them at 117 s: 57 of the 71 large pixel shaders the draws waited for (res453w) had no library yet, set 32-44 s before
        const int bk = VKA_ENV("DM_VK_SPEC_BIG_FIRST_KB", 0);
        if (bk > 0) for (size_t i = g_spec_n; i-- > 0;) if (!g_spec[i].pool && g_spec[i].control->stage <= 1 && g_spec[i].size >= (uint32_t)bk * 1024u) { at = i; break; }
        spec_item it = g_spec[at];
        if (at != --g_spec_n) memmove(&g_spec[at], &g_spec[at + 1], (g_spec_n - at) * sizeof *g_spec);
        atomic_fetch_add(&g_spec_busy, 1);
        pthread_mutex_unlock(&g_spec_mu);
        t_spec_pool = it.pool; t_spec_defer = 1;
        spec_one(it);
        t_spec_pool = 0;
        if (t_spec_defer == 2) { atomic_fetch_sub(&g_spec_busy, 1); vka_cpu_gate_out(); continue; }   // (its library waits, spec_defer: its code too)
        free(it.code);
        pthread_mutex_lock(&g_spec_mu);
        g_spec_bytes -= it.size;
        pthread_mutex_unlock(&g_spec_mu);
        atomic_fetch_sub(&g_spec_busy, 1);
        vka_cpu_gate_out();
    }
    return NULL;
}
// nvn_direct_park (after vka_stop): wakes the speculative threads and waits (bounded) until none translates. 1 = none does
static void spec_wake(void) { pthread_mutex_lock(&g_spec_mu); pthread_cond_broadcast(&g_spec_cv); pthread_mutex_unlock(&g_spec_mu); }
int vka_rc_park(uint64_t timeout_ns) {
    spec_wake();
    const uint64_t t0 = now_ns();
    while (atomic_load(&g_spec_busy) && now_ns() - t0 < timeout_ns) usleep(1000);
    return !atomic_load(&g_spec_busy);
}
// (caller holds g_spec_mu) The speculative threads started, and one woken
static void spec_start_locked(void) {
    static int on;
    if (!on) {
        const long hw = sysconf(_SC_NPROCESSORS_ONLN);
        on = hw >= 32 ? 4 : hw >= 16 ? (int)(hw / 8) : 1;
    }
    for (; g_spec_up < on; g_spec_up++) vka_thread(spec_main, NULL, spec_wake);
    pthread_cond_signal(&g_spec_cv);
}
// ---------- Few, very large shaders of the code pools, before the game sets them (EglantinePS5) ----------
// A thread of its own (vk-specbig, lowest priority, one; on the PS5 on the spare core with vk-shaspare: performance.cpp) for what a scan of a shader code pool found
// (nvn_recompile_ahead.inc cscan) and for the large compute shaders the game sets (DM_VK_SPEC_CODE_CS_KB and more). In order (big_pick_locked): what the game has set, the
// last set first (an adventure game sets some 70 at its start: in their order, those set just before their dispatch waited 41 s, oot391c); compute shaders of 40 KiB or more, the largest first (their dispatch cannot be skipped); stage libraries, oldest first; the other compute shaders; the mesh emulation of the
// programs the game set (DM_VK_SPEC_MESH, nvn_recompile_emu.inc). After
// DM_VK_SPEC_CODE_CS_S seconds of CPU (live, default 90) a run for compute shaders not set yet, the rest of those wait for their set. Their pipelines are destroyed at
// once: what stays is the binary in the pipeline cache's memory, about 100-600 KiB each:
//  - compute shaders (spec_pool_add; DM_VK_SPEC_POOL_THREAD, live, default 1; 0: at the far end of the speculative thread's newest-first queue). That queue never
//    emptied in mkw389: a92b80b99ab276b9, queued at 4.56 s, was still in it at its dispatch at 21.2 s (1.27 s of compile on the frame path);
//  - the stage libraries of the pools' vertex and pixel shaders (DM_VK_SPEC_POOL_LIBS: at most that many a run, live, default 8; 0: made from the set on, as before).
//    Two of 215k words, translated at 3.6 s, were set at 16.9 s and drawn 0.7-0.8 s later, their libraries take 0.8 s: the draws waited 165 and 91 ms. The library is
//    kept in the library map (DM_VK_LIB_AHEAD_KEEP): memory for one the game never draws, and ~0.8 s of the spare core each. No marks before the set (spec_finish).
// A draw that meets a library being made here waits for it and raises this thread, as for the workers'. All under g_sa_mu
// DM_VK_SPEC_CS_ROOM (live, default 2048, at most that; 512 or less: 512 with 384 waiting, as before): how many compute shaders a run lists here.
// A racing game sets more than 512 while it loads: the list was full 0.1 s after the first of them, 100 places taken by shaders an earlier run
// had made. 63 of the 64 large ones the race dispatched 100 s later found no place and waited behind everything else on the speculative thread:
// none was begun, and each stopped the replay. With more room a shader made already takes no place; the waiting code stays in SPEC_MAX_BYTES
enum { BIG_Q = 2048, BIG_CS = 2048 };
static int big_room(void) { const int n = VKA_ENV("DM_VK_SPEC_CS_ROOM", 2048); return n <= 512 ? 512 : n > BIG_CS ? BIG_CS : n; }
static int big_waiting_most(void) { const int n = big_room(); return n <= 512 ? 384 : n; }
static size_t g_sbig_bytes;     // the waiting compute shaders' code (not the learnt ones': g_fam's)
static unsigned g_sbig_away;    // compute shaders turned away for want of room
static struct { sa_job* j; spec_item it; uint64_t t, set; } g_sbig[BIG_Q]; static int g_nsbig;   // j: a stage library (the reference is the queue's); else a compute shader; set: when the game set it, 0: not yet
static uint64_t g_sbig_cpu;   // the CPU time spent on compute shaders the game had not set
static struct { uint64_t key; const rc_control* control; } g_sbig_cs[BIG_CS]; static _Atomic int g_nsbig_cs;   // the compute shaders ever queued here
static sa_job* g_sbig_run;   // the job whose library is being made now
static int g_sbig_up, g_sbig_libs;
static sl_cond g_sbig_cv = SL_COND_INIT;
// Pools to look at again (DM_VK_SPEC_CODE_AGAIN, live, default 1; 0: once only): a scan as the pool is made can come before the game's file is in memory. The same pool of
// A racing game (4604 KiB, with a92b80b99ab276b9) had its container in mkw389 and none in mkw390, whose first look read nothing. After 0.3, 1.5 and 6 s
enum { BIG_AGAIN = 256 };
static struct { uint64_t mem, size, t, due; int n; } g_sbag[BIG_AGAIN]; static int g_nsbag;
static void big_start_locked(void) { if (!g_sbig_up) { g_sbig_up = 1; t_sa_start[3]++; t_sa_starts = 1; } }   // (started at the caller's sa_unlock)
static void big_again_locked(uint64_t mem, uint64_t size, uint64_t t) {   // (caller holds g_sa_mu)
    if (g_nsbag >= BIG_AGAIN || VKA_ENV("DM_VK_SPEC_CODE_AGAIN", 1) <= 0 || vka_stopping()) return;
    memset(&g_sbag[g_nsbag], 0, sizeof g_sbag[0]);
    g_sbag[g_nsbag].mem = mem; g_sbag[g_nsbag].size = size; g_sbag[g_nsbag].t = t; g_sbag[g_nsbag++].due = now_ns() + 300000000ull;
    big_start_locked(); sl_cond_wake(&g_sbig_cv, 0);
}
// (caller holds g_sa_mu, released meanwhile) The pools due looked at; the next one's time (0: none waits)
static uint64_t big_again_run(void) {
    uint64_t next = 0;
    for (int i = 0; i < g_nsbag && !vka_stopping();) {
        const typeof(g_sbag[0]) e = g_sbag[i];
        if (e.due > now_ns()) { if (!next || e.due < next) next = e.due; i++; continue; }
        g_sbag[i] = g_sbag[--g_nsbag];
        sa_unlock(); const int all = cscan(e.mem, e.size, e.t, 1, NULL); sa_lock();
        if (all || e.n >= 2 || g_nsbag >= BIG_AGAIN) continue;
        g_sbag[g_nsbag] = e; g_sbag[g_nsbag].n++; g_sbag[g_nsbag++].due = now_ns() + (e.n ? 4500000000ull : 1200000000ull);
    }
    return next;
}
static void big_wake(void) { sa_lock(); sl_cond_wake(&g_sbig_cv, 1); sa_unlock(); }
// ---------- What vk-specbig made ahead, and what of it served (EglantinePS5) ----------
// Written by vk-specbig and its second thread (g_ah_mu; the key last); the frame path's compute pipelines look their shader up (vka_pso.c cs_make). words: SPIR-V; the binary that stays in the
// pipeline cache's memory is about 2 bytes a word (ISA and metadata; an estimate)
enum { AH_POOL, AH_SET, AH_MESH, AH_KINDS };   // compute shaders out of a code pool before their set, compute shaders the game had set, the mesh emulation's
enum { AH_N = 16384 };
static struct { _Atomic uint64_t key; _Atomic int met; int kind; _Atomic uint32_t words; } g_ah[AH_N]; static int g_nah;   // met: 1 used (the cache had it, or its build was waited for), 2 compiled again
static uint64_t g_ah_ns[AH_KINDS]; static pthread_mutex_t g_ah_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned ah_slot(uint64_t k) { return (unsigned)((k * 0x9E3779B97F4A7C15ull) >> 50) & (AH_N - 1); }
static int ah_begin_locked(uint64_t key, int kind) {   // before it is made: a dispatch may come meanwhile, and waits for it. Its entry, or -1
    if (g_nah >= AH_N / 2) return -1;
    const uint64_t k = rc_key(key);
    unsigned i = ah_slot(k);
    for (uint64_t e; (e = atomic_load_explicit(&g_ah[i].key, memory_order_relaxed)); i = (i + 1) & (AH_N - 1)) if (e == k) return (int)i;
    g_ah[i].kind = kind; g_nah++;
    atomic_store_explicit(&g_ah[i].key, k, memory_order_release);
    return (int)i;
}
static int ah_begin(uint64_t key, int kind) { pthread_mutex_lock(&g_ah_mu); const int at = ah_begin_locked(key, kind); pthread_mutex_unlock(&g_ah_mu); return at; }
static void ah_end(int at, int kind, size_t words, uint64_t cpu_ns) { pthread_mutex_lock(&g_ah_mu); g_ah_ns[kind] += cpu_ns; pthread_mutex_unlock(&g_ah_mu); if (at >= 0 && words) atomic_store_explicit(&g_ah[at].words, (uint32_t)words, memory_order_relaxed); }   // (words 0: not made, not counted)
static void prep_met(void);
void vka_rc_ahead_met(uint64_t key, int hit) {
    const uint64_t k = rc_key(key); if (hit & 2) prep_met();   // (EglantinePS5: 2, a large one, DM_VK_PREPARE)
    for (unsigned i = ah_slot(k);; i = (i + 1) & (AH_N - 1)) {   // (at most half full)
        const uint64_t e = atomic_load_explicit(&g_ah[i].key, memory_order_acquire);
        if (!e) return;
        if (e == k) { int none = 0; atomic_compare_exchange_strong(&g_ah[i].met, &none, hit & 1 ? 1 : 2); return; }
    }
}
static int emu_ahead_left(void); static int big_later_n(void);   // (the second: nvn_recompile_big2.inc)
static void emu_kept_text(char* out, size_t n);
// For the hitch report and the 1800-present lines; "" while nothing was made
void vka_rc_ahead_line(char* out, size_t n) {
    unsigned c[AH_KINDS][3] = {{0}}; uint64_t w[AH_KINDS][3] = {{0}};
    if (n) out[0] = 0;
    if (!n || !g_nah) return;
    for (int i = 0; i < AH_N; i++) if (atomic_load_explicit(&g_ah[i].key, memory_order_acquire)) {
        const int k = g_ah[i].kind, m = atomic_load_explicit(&g_ah[i].met, memory_order_relaxed);
        const uint32_t words = atomic_load_explicit(&g_ah[i].words, memory_order_relaxed);
        if (words) { c[k][m]++; w[k][m] += words; }
    }
    static const char* const name[AH_KINDS] = {"from shader code pools before their set", "compute shaders the game had set", "mesh emulations of programs it had set"};
    size_t o = (size_t)snprintf(out, n, "compute pipelines made ahead on vk-specbig, so far:");
    for (int k = 0; k < AH_KINDS && o < n; k++)
        o += (size_t)snprintf(out + o, n - o, "%s %s %u (%.1f s of CPU): used %u, compiled again at their first dispatch (another SPIR-V) %u, not dispatched yet %u (unused about %.1f MiB of binaries)", k ? ";" : "", name[k],
                              c[k][0] + c[k][1] + c[k][2], g_ah_ns[k] / 1e9, c[k][1], c[k][2], c[k][0], (double)(w[k][0] + w[k][2]) * 2 / 1048576.0);
    if (o < n) snprintf(out + o, n - o, "; waiting: %d compute shaders and libraries, %d more by reference (DM_VK_SPEC_CS_LATER), %d mesh programs; %u compute shaders found no room (DM_VK_SPEC_CS_ROOM)", g_nsbig, big_later_n(), emu_ahead_left(), g_sbig_away);
    o = strlen(out); if (o < n) emu_kept_text(out + o, n - o);
}
static int big_push_locked(sa_job* j, const spec_item* it) {   // (caller holds g_sa_mu) 1 = queued
    if (g_nsbig >= big_waiting_most() || vka_stopping()) return 0;
    memset(&g_sbig[g_nsbig], 0, sizeof g_sbig[0]);
    g_sbig[g_nsbig].j = j; if (it) g_sbig[g_nsbig].it = *it;
    g_sbig[g_nsbig++].t = now_ns();
    if (!j && !it->learn) g_sbig_bytes += it->size;
    big_start_locked();
    sl_cond_wake(&g_sbig_cv, 0);
    return 1;
}
// (caller holds g_sa_mu) A code pool's job, translated, its shader not set yet: 1 = its library waits here (the caller's reference is the queue's)
static int big_lib_locked(sa_job* j) {
    const int n = gen_words();
    if (!j->ok || !j->glisted || n <= 0 || j->o.spirv_words < (size_t)n || j->o.spirv_words > SPEC_MAX_WORDS || g_sbig_libs >= VKA_ENV("DM_VK_SPEC_POOL_LIBS", 8) || !big_push_locked(j, NULL)) return 0;
    g_sbig_libs++;
    return 1;
}
// (caller holds g_sa_mu) The game sets job j's shader: 1 = its library waited here and does no more (the queue's reference is the caller's); 2 = it is being made (the
// job goes to the workers' library queue at its end); 0 = neither
static int big_lib_set_locked(sa_job* j) {
    if (g_sbig_run == j) return 2;
    for (int i = 0; i < g_nsbig; i++) if (g_sbig[i].j == j) { memmove(&g_sbig[i], &g_sbig[i + 1], (size_t)(--g_nsbig - i) * sizeof g_sbig[0]); return 1; }
    return 0;
}
static int big_cs_listed(uint64_t key) { for (int i = 0, n = atomic_load_explicit(&g_nsbig_cs, memory_order_relaxed); i < n; i++) if (g_sbig_cs[i].key == key) return 1; return 0; }   // (caller holds g_sa_mu)
// The game sets compute shader key: 1 = this thread's (first now when it still waits), so the speculative thread is not to make it beside it
static int big_cs_set(uint64_t key, const rc_control* control) {
    if (!atomic_load_explicit(&g_nsbig_cs, memory_order_acquire)) return 0;
    int mine = 0;
    const uint64_t t = now_ns();
    sa_lock();
    for (int i = 0, n = atomic_load_explicit(&g_nsbig_cs, memory_order_relaxed); i < n && !mine; i++) mine = g_sbig_cs[i].key == key && ctl_same(g_sbig_cs[i].control, control);
    for (int i = 0; mine && i < g_nsbig; i++) if (!g_sbig[i].j && g_sbig[i].it.key == key) { if (!g_sbig[i].set) { g_sbig[i].set = t; sl_cond_wake(&g_sbig_cv, 0); } break; }
    sa_unlock();
    return mine;
}
// (caller holds g_sa_mu) The next one to make, or -1
static int big_pick_locked(void) {
    const int more = g_sbig_cpu < (uint64_t)VKA_ENV("DM_VK_SPEC_CODE_CS_S", 90) * 1000000000ull;
    // (EglantinePS5) DM_VK_SPEC_HUGE_KB (live, default 128; 0: none, the order before): a compute shader of that much code goes before all others, set or not. A racing game's
    // a92b80b99ab276b9 (250 KiB, 1.3 s) was found at 4.0 s and dispatched at 20.4 s, but the game set 60 others from 3.4 s on, 1 of them used by then: it began 0.0 s before
    // its dispatch, which waited 1.1 s (mkw396c). Not one of more code bytes than SPIR-V words are compiled (it has more than a word a byte: refused once translated)
    const int huge = VKA_ENV("DM_VK_SPEC_HUGE_KB", 128); t_spec_pool = 1; const size_t most = spec_max_words(5); t_spec_pool = 0;
    int best = -1, bc = 0;
    for (int i = 0; i < g_nsbig; i++) {
        const uint32_t size = g_sbig[i].it.size;
        const int c = !g_sbig[i].j && huge > 0 && size >= (uint32_t)huge * 1024u && size < most && (more || g_sbig[i].set) ? 6 :
                      g_sbig[i].set ? 5 : g_sbig[i].j ? 2 : !more ? 0 : g_sbig[i].it.learn ? 4 : size >= 40u << 10 ? 3 : 1;
        if (!c || c < bc) continue;
        if (c > bc || (c == 5 ? g_sbig[i].set > g_sbig[best].set : c != 2 && g_sbig[i].it.size > g_sbig[best].it.size)) { best = i; bc = c; }
    }
    return best;
}
static int emu_ahead_pick_locked(void);   // (EglantinePS5, DM_VK_SPEC_MESH: nvn_recompile_emu.inc) the next mesh program to make the emulation of, or -1
static void emu_ahead_run(int at);
// (EglantinePS5) Whether a mesh program goes before queue entry at: a compute shader of less than 96 KiB the game has not set. In oot396c the game's mesh programs, all set,
// were made for 7 s of CPU and 46 of 102 drawn; the pools' compute shaders took 41 s, 19 of 158 dispatched, and the first mesh program began 101 s after its set
static int big_mesh_first_locked(int at) { return !g_sbig[at].j && !g_sbig[at].set && !g_sbig[at].it.learn && g_sbig[at].it.size < 96u << 10; }
#include "nvn_recompile_big2.inc"   // (EglantinePS5: big_make_cs, vk-specbig's second thread; outside NVN_RECOMPILE_STAMP)
static void* big_main(void* a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-specbig"); setpriority(PRIO_PROCESS, 0, 10);
    sa_lock();
    for (;;) {
        int at = big_pick_locked(), ea = -1;
        // (EglantinePS5: the pools due a second look are looked at between two jobs too, not only once nothing waits: that was 57 s after them in oot393c)
        if (g_nsbag && at >= 0 && !vka_stopping()) { big_again_run(); at = big_pick_locked(); }
        if (at < 0 && emu_ahead_pick_locked() < 0 && !vka_stopping()) { sa_unlock(); eden_heap_thread_idle(); sa_lock(); }
        while ((at = big_pick_locked()) < 0 && !vka_stopping()) {
            const uint64_t next = big_again_run(), now = now_ns();
            if (big_pick_locked() >= 0 || vka_stopping()) continue;
            if (emu_ahead_pick_locked() >= 0) break;   // (nothing else waits: a mesh program)
            if (!next) { if (!g_nsbag) sa_cond_wait(&g_sbig_cv, NULL); continue; }
            const uint64_t left = next > now ? next - now : 1000000ull;
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += (time_t)(left / 1000000000ull); ts.tv_nsec += (long)(left % 1000000000ull);
            if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            sa_cond_wait(&g_sbig_cv, &ts);
        }
        if (vka_stopping()) break;
        sa_unlock(); vka_cpu_gate_in(1); sa_lock();   // (DM_VK_CPU_GATE; the queue may have changed meanwhile)
        at = big_pick_locked();
        if ((at < 0 || big_mesh_first_locked(at)) && (ea = emu_ahead_pick_locked()) >= 0) at = -1;
        if ((at < 0 && ea < 0) || vka_stopping()) { sa_unlock(); vka_cpu_gate_out(); sa_lock(); continue; }
        if (at < 0) {
            atomic_fetch_add(&g_spec_busy, 1);
            emu_ahead_run(ea);   // (called and back with g_sa_mu, let go meanwhile)
            atomic_fetch_sub(&g_spec_busy, 1);
            sa_unlock(); vka_cpu_gate_out(); sa_lock();
            continue;
        }
        const typeof(g_sbig[0]) e = g_sbig[at];
        memmove(&g_sbig[at], &g_sbig[at + 1], (size_t)(--g_nsbig - at) * sizeof g_sbig[0]);
        if (!e.j && !e.it.learn) g_sbig_bytes -= e.it.size;
        sa_job* const j = g_sbig_run = e.j;
        const rc_control* const control = j ? j->control : NULL;   // (the set gives the job the game's copy, the same bytes; the scan's stays allocated)
        atomic_fetch_add(&g_spec_busy, 1);   // (vka_rc_park waits for it)
        sa_unlock();
        vka_prio_poll();
        const uint64_t t0 = now_ns(), c0 = vka_sa_cpu_ns();
        const uint64_t key = j ? j->key : e.it.key; const int st = j ? j->st : (int)e.it.control->stage;
        int made = 1;
        if (j) {
            ol_lock(&g_mu); const int known = rc_find(&g_sh, j->slot) != NULL; ol_unlock(&g_mu);   // (a draw has it already)
            made = !known && rc_ahead_make(j->key, j->code, j->ncode, control, &j->o, 0, 0, 1);
        } else {
            big_make_cs(&e.it, e.set ? AH_SET : AH_POOL, c0);
        }
        static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 320)
            VLOG("recompiler: %016llx (NVN stage %d) on vk-specbig%s: its %s in %.1f ms (%.1f of CPU), begun %.1f ms after it was queued%s", (unsigned long long)key, st, e.set ? ", set by the game," : "",
                 j ? "stage library" : "translation and compute pipeline", (now_ns() - t0) / 1e6, (vka_sa_cpu_ns() - c0) / 1e6, (t0 - e.t) / 1e6, made ? "" : ": not made (drawn already, or refused)");
        sa_lock();
        if (!j && !e.set) g_sbig_cpu += vka_sa_cpu_ns() - c0;
        g_sbig_run = NULL;
        if (j) { if (j->libgo && !vka_stopping()) early_lib_locked(j); else sa_unref_locked(j); }   // (set meanwhile: its marks, spec_finish, which finds the library)
        atomic_fetch_sub(&g_spec_busy, 1);
        sa_unlock(); vka_cpu_gate_out(); sa_lock();
    }
    while (g_nsbig) { g_nsbig--; if (g_sbig[g_nsbig].j) sa_unref_locked(g_sbig[g_nsbig].j); else if (!g_sbig[g_nsbig].it.learn) free(g_sbig[g_nsbig].it.code); }
    sa_unlock();
    return NULL;
}
// EglantinePS5 (nvn_recompile_ahead.inc cs_compute): a compute shader found in its shader code pool: vk-specbig's, or (DM_VK_SPEC_POOL_THREAD=0) behind everything the game set (it may be set much later, or
// never). 1 = queued: code and control are the queue's (the control section stays for the run)
static int big_cs_add(uint64_t key, uint64_t data, const rc_control* control, uint8_t* code, uint32_t size, uint64_t set) {   // 1 = queued on vk-specbig; set: the game sets it now (its time)
    const spec_item it = {key, data, control, code, size, 1};
    sa_lock();
    const int n = atomic_load_explicit(&g_nsbig_cs, memory_order_relaxed), room = big_room(), listed = big_cs_listed(key);   // (listed: from an earlier look at the pool)
    const int queued = n < room && !listed && (room <= 512 || size <= SPEC_MAX_BYTES - g_sbig_bytes) && big_push_locked(NULL, &it);
    const int later = !queued && !listed && set && big_later_locked(&it, set); g_sbig_away += !queued && !listed && !later;   // (EglantinePS5: by reference; its code is read again at its turn)
    if (queued) { g_sbig[g_nsbig - 1].set = set; g_sbig_cs[n].key = key; g_sbig_cs[n].control = control; atomic_store_explicit(&g_nsbig_cs, n + 1, memory_order_release); }
    if ((queued && set) || later) big2_start_locked();
    sa_unlock(); if (later) free(code);
    return queued || later;
}
static int spec_pool_add(uint64_t key, uint64_t data, const rc_control* control, uint8_t* code, uint32_t size) {
    if (vka_stopping()) return 0;
    if (VKA_ENV("DM_VK_SPEC_POOL_THREAD", 1) > 0) return big_cs_add(key, data, control, code, size, 0);
    pthread_mutex_lock(&g_spec_mu);
    int ok = size <= SPEC_MAX_BYTES - g_spec_bytes;
    if (ok && g_spec_n == g_spec_cap) { size_t nc = g_spec_cap ? 2 * g_spec_cap : 1024; spec_item* n = realloc(g_spec, nc * sizeof *n); if (n) { g_spec = n; g_spec_cap = nc; } else ok = 0; }
    if (ok) {
        memmove(g_spec + 1, g_spec, g_spec_n * sizeof *g_spec); g_spec_n++;
        g_spec[0] = (spec_item){key, data, control, code, size, 1};
        g_spec_bytes += size;
        spec_start_locked();
    }
    pthread_mutex_unlock(&g_spec_mu);
    return ok;
}
// (DM_VK_SPEC_CS_ROOM) spec_one's own answer, before the shader takes a place: kept from an earlier run, met by a dispatch,
// or done speculatively. Not before the file is open: the game's thread does not read it here
static int big_cs_known(uint64_t key) {
    if (big_room() <= 512) return 0;
    ol_lock(&g_mu); const int known = g_disk_state && (rc_find(&g_disk, key) || rc_find(&g_sh, key) || rc_find(&g_spec_done, key) || vka_cs_store_known(key)); ol_unlock(&g_mu);
    if (known) g_spec_skipped++;
    return known;
}
static void spec_add(uint64_t key, uint64_t data, const rc_control* control, const uint8_t* source_control) {
    if ((control->stage > 1 && control->stage != 5) || vka_stopping()) return;
    uint32_t size;
    uint8_t* code = rc_copy_code(data, control, &size);
    if (!code) return;
    uint8_t snapshot_key[8];
    nvn_shader_hash(source_control, code, size, snapshot_key);
    if (rc_key(vka_shlib_key(snapshot_key)) != key) { free(code); return; }
    big_set(key, data);   // (EglantinePS5, guest-reads: when the game set it, for big_draw)
    if (control->stage == 5 && size >= 16384 && nvn2_control(source_control)) {   // (EglantinePS5: where a large compute shader's control section lies when the game sets it, for the scan of its pool)
        static _Atomic int nl; uint32_t b[12] = {0};
        if (cpool_t(data) && now_ns() - cpool_t(data) > 5000000000ull && atomic_fetch_add(&nl, 1) < 12) {
            const int r = gr_read((uint64_t)(uintptr_t)source_control - 32, b, sizeof b) > 0;
            VLOG("recompiler: compute shader %016llx set %.1f s after its code pool was made: code at %#llx, control section at %#llx, the 32 bytes before it%s: %08x %08x %08x %08x %08x %08x %08x %08x", (unsigned long long)key, (now_ns() - cpool_t(data)) / 1e9,
                 (unsigned long long)nvn_direct_guest_of(data), (unsigned long long)nvn_direct_guest_of((uint64_t)(uintptr_t)source_control), r ? "" : " (not readable)", b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
        }
    }
    if (gen_early(key, data, control, code, size, EARLY_SET)) return;   // (early-translate: a large shader's translation on the shader-ahead workers at once; code is the job's)
    if (control->stage == 5 && big_cs_set(key, control)) { free(code); return; }   // (EglantinePS5: made from its code pool on vk-specbig, or first there now)
    // (EglantinePS5, DM_VK_SPEC_CS_SET_BIG, live, default 1; 0: with the others) a large compute shader found in no pool before its set: at once on vk-specbig, not behind
    // everything the game sets after it. e6be82d835fbe4d3 (46 KiB, 7 s at its dispatch, oot389c) was set 1.0 s before
    { const int kb = VKA_ENV("DM_VK_SPEC_CODE_CS_KB", 16);
      if (control->stage == 5 && kb > 0 && size >= (uint32_t)kb * 1024u && VKA_ENV("DM_VK_SPEC_CS_SET_BIG", 1) > 0 && VKA_ENV("DM_VK_SPEC_POOL_THREAD", 1) > 0) {
          if (big_cs_known(key)) { free(code); return; }
          if (big_cs_add(key, data, control, code, size, now_ns())) return;
      } }
    pthread_mutex_lock(&g_spec_mu);
    if (size > SPEC_MAX_BYTES - g_spec_bytes) { pthread_mutex_unlock(&g_spec_mu); free(code); return; }
    if (g_spec_n == g_spec_cap) { size_t nc = g_spec_cap ? 2 * g_spec_cap : 1024; spec_item* n = realloc(g_spec, nc * sizeof *n); if (!n) { pthread_mutex_unlock(&g_spec_mu); free(code); return; } g_spec = n; g_spec_cap = nc; }
    g_spec[g_spec_n++] = (spec_item){key, data, control, code, size, 0, 0, now_ns()};
    g_spec_bytes += size;
    spec_start_locked();
    pthread_mutex_unlock(&g_spec_mu);
}

// ---------- Mesh emulation (vka_draw.c "Mesh emulation") ----------
// NVN2 task and mesh programs on a device without VK_EXT_mesh_shader (the PS5, whose GPU the native pipelines hang: DM_VK_MESH=0) are drawn as Lichii's GPU emulation
// draws them there (vk_pipeline_cache.cpp): the task and mesh programs translated as compute shaders that write each mesh workgroup's vertices and primitives to a
// buffer (Shader::Backend::SPIRV::MeshEmulationBlockWords), a vertex shader that draws them (EmitMeshEmulationVertex), and the pixel shader translated to read the
// mesh program's per-primitive outputs flat from the vertices. Translated with the first draw's state and kept for the run, not in vk_recompiled.bin (the native
// translations of those stages are not made: vka_shader.c vka_prog_shaders)
static rc_map g_emu;      // slot -> vka_mesh_emu (made or not: then its shaders are NULL)
static rc_map g_emu_fs;   // slot -> rc_shader (sh NULL: refused)
int vka_rc_prog_stage(const prog_t* p, int st, uint64_t* key) {
    for (unsigned i = 0; p && i < p->nstage && i < 6; i++) {
        uint8_t md[8];
        if (!prog_key(p, i, md)) continue;
        const uint64_t k = vka_shlib_key(md);
        if (vka_rc_stage(k) == st) { if (key) *key = k; return (int)i; }
    }
    return -1;
}
static void lib_keep(vka_shlib* L) {   // (its shaders read it until the teardown, vka_rc_destroy)
    ol_lock(&g_mu);
    if (g_nlibs == g_libs_cap) { size_t nc = g_libs_cap ? 2 * g_libs_cap : 1024; vka_shlib** n = realloc(g_libs, nc * sizeof *n); if (n) { g_libs = n; g_libs_cap = nc; } }
    if (g_nlibs < g_libs_cap) g_libs[g_nlibs++] = L;
    ol_unlock(&g_mu);
}
// One shader of the emulation from a translation (st: the NVN stage its records are walked at; vks: what it is in a pipeline)
static vka_shader* emu_shader(uint64_t key, int vks, int st, const nvn_direct_shader* o, const rc_control* control, const uint8_t* c1, uint32_t c1_len, char* why, size_t whyn) {
    dmsh_vk_bind* b = rc_binds(o, st, control, why, whyn);
    if (!b || *why) { free(b); if (!*why) snprintf(why, whyn, "out of memory"); return NULL; }
    char err[200] = "";
    vka_shlib* L = rc_lib(key, vks, o->uses_render_area ? VKA_F_RENDER_AREA : 0, o, b, o->desc_count, c1_len ? c1 : NULL, c1_len, 0, err, sizeof err);
    free(b);
    if (!L) { snprintf(why, whyn, "%s", err); return NULL; }
    lib_keep(L);
    vka_shader* sh = vka_shader_make(L, key);
    if (!sh) { snprintf(why, whyn, "its %s shader refused", vks == DMSH_VK_STAGE_VS ? "vertex" : vks == DMSH_VK_STAGE_FS ? "pixel" : "compute"); return NULL; }
    sh->mesh_emu = 1; sh->nvn2_control = nvn2_control(control->bytes) ? control->bytes : NULL;
    for (unsigned k = 0; k < o->desc_count; k++) if (o->descs[k].kind == NVN_DIRECT_DESC_TEXTURE) {   // (as rc_make: RescalingPass's bits of the stage)
        sh->scale_tex_binding = o->descs[k].binding; sh->scale_tex_bit = (uint8_t)nvn_direct_scale_texture_bit((uint32_t)st);
        sh->scale_tex_bits = (uint8_t)nvn_direct_scale_texture_bits((uint32_t)st); break; }
    return sh;
}
// Stage i of p (key) translated for the emulation with the draw's state: 1 with *o (given back with vka_shader_translated_free), *code (free) and the c1 bytes in it
static int emu_translate(const prog_t* p, int i, const rc_control* control, int gl_depth, uint32_t prim_inputs, const rc_emu* emu, nvn_direct_shader* o, uint8_t** code,
                         const uint8_t** c1, uint32_t* c1_len, char* why, size_t whyn) {
    uint32_t ncode = 0, a, e; rc_c1_range(control, &a, &e);
    const uint64_t data = p->sd[i].data; uint64_t vin;
    *code = rc_copy_code(data, control, &ncode); *c1 = NULL; *c1_len = 0;
    if (!rc_translate(data, *code, ncode, control, t_draw, prim_inputs, gl_depth, o, &vin, why, whyn, emu)) return 0;
    if (a < e && e <= ncode) { *c1 = *code + a; *c1_len = e - a; }
    return 1;
}
#define EMU_KEY_TS 0x656d752d74736b31ull
#define EMU_KEY_MS 0x656d752d6d736b31ull
#define EMU_KEY_VS 0x656d752d76736b31ull
#define EMU_KEY_FS 0x656d752d66736b31ull
static void emu_vs_descs(nvn_direct_shader_desc d[2]) {   // the vertex shader's descriptors: the output buffer, and with a task program the arguments (the draw's place in the output)
    memset(d, 0, 2 * sizeof *d);
    d[0] = (nvn_direct_shader_desc){.kind = NVN_DIRECT_DESC_MESH_EMU, .vk_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .binding = NVN_DIRECT_MESH_EMU_OUTPUT_SLOT, .count = 1, .cbuf_index = NVN_DIRECT_MESH_EMU_OUTPUT};
    d[1] = (nvn_direct_shader_desc){.kind = NVN_DIRECT_DESC_MESH_EMU, .vk_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .binding = NVN_DIRECT_MESH_EMU_ARGS_SLOT, .count = 1, .cbuf_index = NVN_DIRECT_MESH_EMU_ARGS};
}
#include "nvn_recompile_xfb.inc"   // (EglantinePS5, DM_VK_XFB: outside NVN_RECOMPILE_STAMP: its translations are not kept)
#include "nvn_recompile_geom.inc"  // (EglantinePS5, DM_VK_GEOM_AHEAD: outside NVN_RECOMPILE_STAMP: makes libraries, no translation of it is drawn)
#include "nvn_recompile_emu.inc"   // (EglantinePS5, DM_RC_EMU_KEEP: outside NVN_RECOMPILE_STAMP)
const vka_mesh_emu* vka_rc_mesh_emu(const prog_t* p, int gl_depth) {
    uint64_t tkey = 0, mkey = 0;
    const int ti = vka_rc_prog_stage(p, 6, &tkey), mi = vka_rc_prog_stage(p, 7, &mkey);
    if (mi < 0) return NULL;
    const uint64_t slot = rc_key(mkey ^ (ti >= 0 ? tkey * 0x9E3779B97F4A7C15ull : 0) ^ EMU_KEY_MS ^ (gl_depth ? 0 : 0xd3b7a1e5c4f20961ull));
    ol_lock(&g_mu); rc_ent* en = rc_find(&g_emu, slot); vka_mesh_emu* f = en ? en->val : NULL; ol_unlock(&g_mu);
    if (f) {
        if (f->kept && !f->used) emu_use(f, slot, gl_depth);
        return f->ms ? f : NULL;
    }
    pthread_mutex_lock(&g_make_mu);
    ol_lock(&g_mu); en = rc_find(&g_emu, slot); f = en ? en->val : NULL; ol_unlock(&g_mu);
    if (f || !(f = calloc(1, sizeof *f))) { pthread_mutex_unlock(&g_make_mu); if (f && f->kept) (void)emu_use(f, slot, gl_depth); return f && f->ms ? f : NULL; }
    const uint64_t t0 = now_ns();
    f->key = mkey;
    // (EglantinePS5, DM_RC_EMU_KEEP: made from what an earlier run kept, when it kept it; else translated, and kept)
    if (emu_keep_on() && emu_kept(slot, gl_depth, ti >= 0, f)) {
        atomic_fetch_add_explicit(&g_emu_n[1], 1, memory_order_relaxed);
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64)
            VLOG("mesh emulation of %016llx (task %016llx): made from the records an earlier run kept (DM_RC_EMU_KEEP) in %.1f ms, not translated", (unsigned long long)mkey, (unsigned long long)tkey,
                 (now_ns() - t0) / 1e6);
        ol_lock(&g_mu); rc_put(&g_emu, slot, f); ol_unlock(&g_mu);
        pthread_mutex_unlock(&g_make_mu);
        (void)emu_use(f, slot, gl_depth);
        return f;
    }
    memset(f, 0, sizeof *f); f->key = mkey;   // (a kept emulation that could not be made: nothing of it stays)
    char why[300] = "";
    const rc_control* tc = ti >= 0 ? rc_control_of(tkey) : NULL; const rc_control* mc = rc_control_of(mkey);
    nvn_direct_shader to, mo; memset(&to, 0, sizeof to); memset(&mo, 0, sizeof mo);
    uint8_t *tcode = NULL, *mcode = NULL; const uint8_t *tc1 = NULL, *mc1 = NULL; uint32_t tc1n = 0, mc1n = 0; int tok = 0, mok = 0;
    sa_job *tj = NULL, *mj = NULL;   // (EglantinePS5, DM_VK_SPEC_MESH_KEEP_MIB) the translations made ahead, when they are this draw's: to and mo are then theirs
    if (ti >= 0) {   // the task program first: its payload's words per workgroup are the mesh program's stride
        const rc_emu e = {1, 0, 0, 0};
        if (tc && (tj = emu_job_take(1, tkey, 0, p->sd[ti].data, tc, gl_depth, &e, &tcode, &tc1, &tc1n))) { to = tj->o; tok = 1; }
        else tok = tc && emu_translate(p, ti, tc, gl_depth, 0, &e, &to, &tcode, &tc1, &tc1n, why, sizeof why);
        if (!tc) snprintf(why, sizeof why, "no control section of its task program");
    }
    if (mc && (ti < 0 || tok)) {
        const rc_emu e = {1u | (ti >= 0 ? NVN_DIRECT_MESH_EMU_AFTER_TASK : 0u), tok ? to.mesh_payload_stride : 0, 0, 0};
        if ((mj = emu_job_take(0, tkey, mkey, p->sd[mi].data, mc, gl_depth, &e, &mcode, &mc1, &mc1n))) { mo = mj->o; mok = 1; }
        else mok = emu_translate(p, mi, mc, gl_depth, 0, &e, &mo, &mcode, &mc1, &mc1n, why, sizeof why);
    }
    if (mok && (!mo.vs_spirv || !mo.mesh_block_words || !mo.mesh_group_vertices)) snprintf(why, sizeof why, "no emulation output");
    vka_shader *ts = NULL, *ms = NULL, *vs = NULL;
    if (mok && !*why) {
        if (tok) ts = emu_shader(tkey ^ EMU_KEY_TS, DMSH_VK_STAGE_CS, 6, &to, tc, tc1, tc1n, why, sizeof why);
        if (!*why) ms = emu_shader(mkey ^ EMU_KEY_MS, DMSH_VK_STAGE_CS, 7, &mo, mc, mc1, mc1n, why, sizeof why);
        if (!*why) {   // the vertex shader: the output buffer, and with a task program the arguments (the draw's place in the output)
            nvn_direct_shader_desc d[2]; emu_vs_descs(d);
            nvn_direct_shader vo; memset(&vo, 0, sizeof vo);
            vo.spirv = mo.vs_spirv; vo.spirv_words = mo.vs_words; vo.descs = d; vo.desc_count = ti >= 0 ? 2 : 1; vo.ssbo_align = mo.ssbo_align;
            vs = emu_shader(mkey ^ EMU_KEY_VS ^ (gl_depth ? 0 : 1), DMSH_VK_STAGE_VS, 0, &vo, mc, NULL, 0, why, sizeof why);
        }
    }
    if (!*why && ms && vs && (ti < 0 || ts)) {
        f->ts = ts; f->ms = ms; f->vs = vs;
        f->block_words = mo.mesh_block_words; f->group_vertices = mo.mesh_group_vertices; f->topology = mo.mesh_topology; f->payload_stride = tok ? to.mesh_payload_stride : 0;
        f->written = mo.mesh_written; f->prim = mo.per_primitive_outputs; f->pid = mo.mesh_primitive_id;
        if (emu_keep_on()) emu_put(slot, gl_depth, tkey, mkey, tok ? &to : NULL, tc, tc1, tc1n, &mo, mc, mc1, mc1n, f);   // (EglantinePS5, DM_RC_EMU_KEEP)
        atomic_fetch_add_explicit(&g_emu_n[0], 1, memory_order_relaxed);
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64)
            VLOG("mesh emulation of %016llx (task %016llx): %u words and %u vertices a workgroup (topology %u), payload %u words, generics %#x (%#x per primitive)%s, made in %llu ms%s",
                 (unsigned long long)mkey, (unsigned long long)tkey, f->block_words, f->group_vertices, f->topology, f->payload_stride, f->written, f->prim,
                 f->pid ? ", PrimitiveId per primitive" : "", (unsigned long long)((now_ns() - t0) / 1000000), mj ? (tj || ti < 0 ? " (translated ahead)" : " (its mesh program translated ahead)") : tj ? " (its task program translated ahead)" : "");
    } else {
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64)
            VRED("mesh emulation of %016llx (task %016llx) not made: %s; its draws are skipped", (unsigned long long)mkey, (unsigned long long)tkey, *why ? why : "not translated");
    }
    if (tok && !tj) vka_shader_translated_free(&to);
    if (mok && !mj) vka_shader_translated_free(&mo);
    if (tj) sa_unref(tj);
    if (mj) sa_unref(mj);
    free(tcode); free(mcode);
    ol_lock(&g_mu); rc_put(&g_emu, slot, f); ol_unlock(&g_mu);
    pthread_mutex_unlock(&g_make_mu);
    return f->ms ? f : NULL;
}
int vka_rc_mesh_emu_fs(const prog_t* p, const vka_mesh_emu* m, vka_shader** out) {
    *out = NULL;
    uint64_t key = 0;
    const int fi = vka_rc_prog_stage(p, 1, &key);
    if (fi < 0) return 1;   // no pixel shader
    const uint64_t slot = rc_key(key ^ EMU_KEY_FS ^ (((uint64_t)m->prim << 32 | m->written) * 0x9E3779B97F4A7C15ull) ^ (m->pid ? 0x5049ull : 0));
    ol_lock(&g_mu); rc_ent* en = rc_find(&g_emu_fs, slot); rc_shader* r = en ? en->val : NULL; ol_unlock(&g_mu);
    if (!r) {
        pthread_mutex_lock(&g_make_mu);
        ol_lock(&g_mu); en = rc_find(&g_emu_fs, slot); r = en ? en->val : NULL; ol_unlock(&g_mu);
        if (!r && (r = calloc(1, sizeof *r))) {
            r->st = 1; r->prim = m->prim;
            char why[300] = "";
            // (EglantinePS5, DM_RC_EMU_KEEP: the translation an earlier run kept for this slot, else translated now and kept)
            const uint64_t rs = emu_rec_slot(slot, EMU_REC_FS, 1, 1);
            nvn_direct_shader ko; uint64_t kv; const rc_control* kc; const uint8_t* kc1; uint32_t kc1n;
            if (emu_keep_on() && emu_get(rs, &ko, &kv, &kc, &kc1, &kc1n)) {
                r->sh = emu_shader(key ^ slot ^ EMU_KEY_FS, DMSH_VK_STAGE_FS, 1, &ko, kc, kc1, kc1n, why, sizeof why);
                if (r->sh) { r->sh->mesh_emu = 2; atomic_fetch_add_explicit(&g_emu_n[5], 1, memory_order_relaxed); emu_rec_use(rs); }
                else *why = 0;   // (translated below)
            }
            if (!r->sh) {
                const rc_control* c = rc_control_of(key);
                nvn_direct_shader o; memset(&o, 0, sizeof o); uint8_t* code = NULL; const uint8_t* c1 = NULL; uint32_t c1n = 0;
                const rc_emu e = {1, 0, m->written, m->pid};
                const int ok = c && emu_translate(p, fi, c, 1, m->prim, &e, &o, &code, &c1, &c1n, why, sizeof why);
                if (ok) r->sh = emu_shader(key ^ slot ^ EMU_KEY_FS, DMSH_VK_STAGE_FS, 1, &o, c, c1, c1n, why, sizeof why);
                if (ok && r->sh) { atomic_fetch_add_explicit(&g_emu_n[4], 1, memory_order_relaxed); if (emu_keep_on()) disk_put(rs, slot ^ EMU_REC_FS, EMU_MARK, &o, 0, 1, c, c1, c1n); }
                if (!r->sh) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32) VRED("pixel shader %016llx after the mesh emulation of %016llx not made: %s; its draws are skipped", (unsigned long long)key,
                                                                                        (unsigned long long)m->key, *why ? why : "no control section"); }
                if (ok) vka_shader_translated_free(&o);
                free(code);
            }
            ol_lock(&g_mu); rc_put(&g_emu_fs, slot, r); ol_unlock(&g_mu);
        }
        pthread_mutex_unlock(&g_make_mu);
    }
    *out = r ? r->sh : NULL;
    return *out != NULL;
}

// The teardown (vka_dev.c vka_destroy, after every thread left): the tables, the kept translations, the libraries and the file
static void rc_map_free(rc_map* m, int values) {
    if (values) for (size_t i = 0; i < m->cap; i++) if (m->e[i].key) free(m->e[i].val);
    free(m->e);
}
void vka_rc_destroy(void) {
    for (size_t i = 0; i < g_nlibs; i++) { free((void*)g_libs[i]->base); free(g_libs[i]); }
    free(g_libs);
    rc_map_free(&g_sh, 1); rc_map_free(&g_ctl, 1); rc_map_free(&g_disk, 1); rc_map_free(&g_spec_done, 0);
    rc_map_free(&g_emu, 1); rc_map_free(&g_emu_fs, 1); rc_map_free(&g_xfb, 1);
    for (size_t i = 0; i < g_spec_n; i++) free(g_spec[i].code);
    while (g_spec_nlib) { g_spec_nlib--; free(g_spec_lib[g_spec_nlib].it.code); sa_unref(g_spec_lib[g_spec_nlib].j); }
    free(g_guards); free(g_spec); free(g_spec_pend);
    for (int i = 0, n = atomic_exchange(&g_nfam, 0); i < n; i++) { free(g_fam[i].it.code); sa_unref(g_fam[i].asked); }   // (EglantinePS5: their control sections are g_ctl's, or a scan's)
    atomic_store(&g_nlp, 0); atomic_store(&g_lp_go, 0); memset(g_lpr, 0, sizeof g_lpr); memset(g_lpm, 0, sizeof g_lpm); for (int i = 0; i < LP_C_N; i++) atomic_store(&g_lp_c[i], 0);   // (resort-ahead)
    atomic_store(&g_nlv, 0); g_nlvs = 0; atomic_store(&g_lv_go, 0); atomic_store(&g_lv_made, 0); atomic_store(&g_lv_right, 0); atomic_store(&g_lv_wrong, 0);   // (zelda-ahead)
    ga_reset();   // (DM_VK_GEOM_AHEAD)
    g_fam_bytes = 0; g_nlearn = 0; atomic_store(&g_learn_gen, 0);
    if (g_disk_f) fclose(g_disk_f);
}

// Shaders made in this run, and of them the ones an earlier run kept (the rest were translated now: new to this run's DM_TEMP)
void vka_rc_counts(unsigned* made, unsigned* kept) { *made = g_made; *kept = g_cached; }
