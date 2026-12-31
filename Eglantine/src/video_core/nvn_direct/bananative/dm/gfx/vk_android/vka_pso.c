// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// Pipelines of the Vulkan replay. The device has no extended dynamic state 3 and no shader objects (android/spike results), so a graphics pipeline is keyed on the state those
// would have made dynamic: attachment formats and sample count, blending and write masks per attachment, logic operation, polygon mode, depth clamp, alpha to coverage, the
// topology class and the depth convention (SpecId 0 on the last pre-raster stage), with vertex input in the key only on a device without VK_EXT_vertex_input_dynamic_state.
// Everything else is dynamic (EDS1 / EDS2): viewport and scissor (one of each), cull mode, front face, topology, depth and stencil tests, depth bias, rasterizer discard,
// primitive restart, blend constants. Pipelines and set layouts live as long as the process; the VkPipelineCache goes to the app's files (DM_TEMP, the game's own temp folder)
// so the next start builds from it. Layouts follow dmsh_abi_vk.h: set 0 the per-draw records of every stage (push descriptors when they fit), set 1 the pools (vka_tex.c)
#if defined(__ANDROID__)
#include "vka.h"
#include "nvn_direct.h"   // Lichii: NVN_DIRECT_SCALE_PUSH_SIZE (the render scale), NVN_DIRECT_RENDER_AREA_OFFSET
#include "../nvn/nvn_mtl.h"
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/resource.h>
#include <errno.h>
#include <limits.h>
#include "eden_storage.h"   // EglantinePS5: storage writes, gathered and counted

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
// EglantinePS5 (DM_VK_PSO_LOCK_RAISE, live, default 1; 0 = a plain wait, as before): g_mu and layout_slow's g_layout_mu are taken for microseconds at a time, by the
// frame path and the DM_VK_PAR workers (the game's priority) and by the prewarm, library-ahead, shader-ahead, optimizer and asynchronous threads (nice 10: 767 on the
// PS5, the lowest, under the game's 700). One of those preempted with the lock held while the game's threads keep its CPUs busy holds the frame path until it runs
// again (a priority inversion, as nvn_recompile.c's rc_olock): bench-sl2-2p's frame at 93.09 s waited 265.6 ms at layout_slow's lock in one wait (its run's lowest
// window, 93.1 %), bench-sl1-1p's at 30.5 s 225.7 ms; g_mu's waits reached 50-55 ms a frame at boot. Each lock keeps the thread that took it last (the holder while
// it is held; a condition wait's return takes it again: pso_owned); a waiter that still finds it held after its spin raises that thread to its own priority while it
// waits (vka_boost, as a wait for a job does; the holder's own priority back at the waiter's vka_unboost). The hitch report's "pipelines:" line counts the waits
static _Atomic int g_mu_owner;
static _Atomic uint64_t g_plk[3];   // waits past the spin (g_mu and g_layout_mu), their ns, the waits that raised the holder
static _Thread_local int t_pso_tid;
static inline int pso_tid(void) { return t_pso_tid ? t_pso_tid : (t_pso_tid = (int)gettid()); }
static __attribute__((noinline)) void pso_lock_raise(pthread_mutex_t *m, _Atomic int *owner, int line) {   // m still held after the spin: taken now (line: the caller's, for the lock timers)
    const uint64_t t0 = now_ns();
    const int me = pso_tid(), lift = VKA_ENV("DM_VK_PSO_LOCK_RAISE", 1) > 0;
    // EglantinePS5 (DM_VK_PSO_LOCK_POLL_US, default 50; 0 = the old way): a held PS5 mutex queues its sleepers in arrival order, so a waiter that raised the
    // holder once and then slept in pthread_mutex_lock could still sit behind starved low-priority threads queued before it (bench-sk1-2p, pgo-use199: the replay
    // waited 831 ms here with 68 ms of CPU in a 981 ms frame). As the shader-ahead tables' sl_wait (commit 8b229599): tried again after short sleeps, each new
    // holder raised to this thread's priority while it holds the lock, the one raised before put back.
    int poll = VKA_ENV("DM_VK_PSO_LOCK_POLL_US", 50);
    if (poll <= 0 || !lift) {
        const int o = atomic_load_explicit(owner, memory_order_relaxed);
        const int tok = o > 0 && o != me && lift ? vka_boost(o) : 0;
        if (vka_lockprof_on) vka_mlock_t(m, __FILE__, line); else if (vka_hitch_rp) vka_mlock_rp(m, __FILE__, line); else (pthread_mutex_lock)(m);   // (DM_VK_LOCKPROF, the hitch report's lock sites)
        vka_unboost(o, tok);
        atomic_fetch_add_explicit(&g_plk[0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_plk[1], now_ns() - t0, memory_order_relaxed);
        if (tok == 1 || tok == 2) atomic_fetch_add_explicit(&g_plk[2], 1, memory_order_relaxed);
        return;
    }
    if (poll > 1000) poll = 1000;
    const vka_ostep st = vka_o_begin(VKA_A_LOCK);   // (a timed part of the replay's 'other' only on the replay thread)
    unsigned us = (unsigned)poll;
    int cur = -1, tok = 0, raised = 0;
    for (;;) {
        const int o = atomic_load_explicit(owner, memory_order_relaxed);
        if (o != cur) {   // (a new holder, or none recorded: the one raised before put back, this one raised)
            if (tok) vka_unboost(cur, tok);
            cur = o;
            tok = o > 0 && o != me ? vka_boost(o) : 0;
            raised += tok == 1 || tok == 2;
        }
        int got = 0;
        if (!o) for (int i = 0; i < 64 && !got; i++) { __builtin_ia32_pause(); got = !pthread_mutex_trylock(m); }   // (let go, or its taker not recorded yet)
        if (!got) { struct timespec ts = {0, (long)us * 1000L}; nanosleep(&ts, NULL); got = !pthread_mutex_trylock(m); }
        if (got) break;
        if (us < (unsigned)poll * 8u) us *= 2;
    }
    if (tok) vka_unboost(cur, tok);
    vka_o_end_at(VKA_A_LOCK, st, __FILE__, line);
    atomic_fetch_add_explicit(&g_plk[0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_plk[1], now_ns() - t0, memory_order_relaxed);
    if (raised) atomic_fetch_add_explicit(&g_plk[2], 1, memory_order_relaxed);
}
// EglantinePS5: the pipeline and layout tables' lock is taken at pipeline changes by every recording thread (the DM_VK_PAR workers too); a held PS5 mutex sleeps in
// the kernel (~15 us a wait): tried for a while first (DM_VK_PSO_SPIN tries, default 400)
static inline void pso_lock(void) {
    static int spin = -1; if (spin < 0) { const char *e = getenv("DM_VK_PSO_SPIN"); spin = e && *e ? atoi(e) : 400; if (spin < 0) spin = 0; }
    for (int i = spin; i > 0; i--) { if (!pthread_mutex_trylock(&g_mu)) { atomic_store_explicit(&g_mu_owner, pso_tid(), memory_order_relaxed); return; } __builtin_ia32_pause(); }
    if (pthread_mutex_trylock(&g_mu)) pso_lock_raise(&g_mu, &g_mu_owner, __LINE__);
    atomic_store_explicit(&g_mu_owner, pso_tid(), memory_order_relaxed);
}
static inline void pso_owned(void) { atomic_store_explicit(&g_mu_owner, pso_tid(), memory_order_relaxed); }   // (after a condition wait on g_mu: this thread holds it again)
// Suspend (mtl_drain, the app going to the background): the prewarm and optimizer threads stop between pipelines until the game submits again (vka_pso_pause(0) at the next
// submission), so a backgrounded app does not keep compiling on the CPU for minutes
static _Atomic int g_pso_paused;
void vka_pso_pause(int on) { atomic_store(&g_pso_paused, on != 0); }
static int pause_point(void) { while (atomic_load_explicit(&g_pso_paused, memory_order_relaxed) && !vka_leaving()) usleep(100000); return vka_leaving(); }   // Lichii: 1 = the shutdown, the thread leaves
// The keys' hash, 8 bytes a step: the draw path hashes a pipeline key (about 1 KB) per draw, and FNV a byte at a time took 1 us of it on the Adreno 840 phone's cores
static uint64_t fnv(const void *p, size_t n, uint64_t h) {
    const uint8_t *b = p; size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, b + i, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h ^ (h >> 32);
}

// A small map from a byte key to a value (layouts, pipelines): open addressing on the key's hash, keys copied
typedef struct { uint64_t h; void *key; void *val; } ment;
typedef struct { ment *e; size_t cap, n, klen; } kmap;
static void *km_get(kmap *m, const void *key, uint64_t h) {
    if (!m->cap) return NULL;
    for (size_t i = h & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) { if (!m->e[i].key) return NULL; if (m->e[i].h == h && !memcmp(m->e[i].key, key, m->klen)) return m->e[i].val; }
}
static void km_put(kmap *m, const void *key, uint64_t h, void *val) {
    if (2 * (m->n + 1) > m->cap) {
        size_t nc = m->cap ? 2 * m->cap : 256; ment *n = calloc(nc, sizeof *n);
        for (size_t i = 0; i < m->cap; i++) if (m->e[i].key) { size_t j = m->e[i].h & (nc - 1); while (n[j].key) j = (j + 1) & (nc - 1); n[j] = m->e[i]; }
        free(m->e); m->e = n; m->cap = nc;
    }
    size_t j = h & (m->cap - 1); while (m->e[j].key) j = (j + 1) & (m->cap - 1);
    void *k = malloc(m->klen); memcpy(k, key, m->klen);
    m->e[j] = (ment){h, k, val}; m->n++;
}

static void km_set(kmap *m, const void *key, uint64_t h, void *val) {   // (Lichii) the value of a key that is there
    for (size_t i = h & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) if (m->e[i].key && m->e[i].h == h && !memcmp(m->e[i].key, key, m->klen)) { m->e[i].val = val; return; }
}

// ---------- Layouts ----------
static VkShaderStageFlags stage_bit(int vks) {
    static const VkShaderStageFlags b[8] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
                                            VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT};
    return vks >= 0 && vks < 8 ? b[vks] : 0;
}
enum { MAXB = 6 * DMSH_VK_STAGE_BINDINGS };   // (task and mesh shaders take the tess control and vertex ranges: dmsh_abi_vk.h)
typedef struct { uint32_t n; struct { uint16_t binding; uint8_t desc, pad; uint16_t count; uint16_t stages; } b[MAXB]; } lkey;
static uint64_t g_nlayouts;

// The layout of a set of shaders, remembered by the shaders themselves: building the bindings key (3 KB) and hashing it was a third of the replay's CPU time at 5,500 draws a frame
typedef struct { vka_shader *sh[VKA_NSTAGE]; uint64_t compute; } skey;
static kmap g_lshort = {.klen = sizeof(skey)};
static int layout_slow(vka_shader *const sh[VKA_NSTAGE], int compute, vka_layout *out);
int vka_layout_of(vka_shader *const sh[VKA_NSTAGE], int compute, vka_layout *out) {
    skey sk; memset(&sk, 0, sizeof sk);
    for (int st = 0; st < VKA_NSTAGE; st++) if ((st == 5) == (compute != 0)) sk.sh[st] = sh[st];
    sk.compute = compute != 0;
    uint64_t h = fnv(&sk, sizeof sk, 1469598103934665603ull);
    pso_lock();
    vka_layout *L = km_get(&g_lshort, &sk, h);
    if (L) { *out = *L; pthread_mutex_unlock(&g_mu); return out->layout != VK_NULL_HANDLE; }
    pthread_mutex_unlock(&g_mu);
    memset(out, 0, sizeof *out);
    (void)vka_no_memory_take();
    int ok = layout_slow(sh, compute, out);
    if (!ok && vka_no_memory_take()) return 0;   // (EglantinePS5: not kept: asked for again at the next use)
    L = malloc(sizeof *L); if (!L) return ok;
    *L = *out;
    pso_lock();
    if (!km_get(&g_lshort, &sk, h)) km_put(&g_lshort, &sk, h, L); else free(L);
    pthread_mutex_unlock(&g_mu);
    return ok;
}
// Lichii: a graphics pipeline's layout has three sets: 0 the per-draw resources of the stages before the rasterizer (pushed when they fit), 1 the pools,
// VKA_SET_FS the pixel shader's own (an allocated set, vka_draw.c bind_sets; its module remapped there, vka_shader.c fs_set). The layouts are made with independent sets
// (VK_EXT_graphics_pipeline_library), so the pre-rasterization library is made with {set 0, pools} and the fragment shader library with {pools, VKA_SET_FS}: each depends on
// its own shaders only, not on the pair's union of bindings, and can be made ahead from the shader library alone. Compute keeps {set 0, pools}
typedef struct { lkey k; int push; } slkey;
static kmap g_setls = {.klen = sizeof(slkey)};
typedef struct { VkDescriptorSetLayout s[3]; int graphics; } plkey;
static kmap g_playouts = {.klen = sizeof(plkey)};
static VkDescriptorSetLayout g_empty_set;   // (Lichii: at file scope for the teardown)
static VkDescriptorSetLayout empty_set_layout(void) {   // (caller holds g_mu) for a set a layout lacks on a device without graphics pipeline libraries
    if (!g_empty_set) { VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; if (vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &g_empty_set)) g_empty_set = VK_NULL_HANDLE; }
    return g_empty_set;
}
static VkDescriptorSetLayout set_layout(const lkey *k, int push) {   // (caller holds g_mu) VK_NULL_HANDLE on failure (logged)
    slkey sk; memset(&sk, 0, sizeof sk); memcpy(&sk.k, k, offsetof(lkey, b) + (size_t)k->n * sizeof k->b[0]); sk.push = push;
    uint64_t h = fnv(&sk, sizeof sk, 1469598103934665603ull);
    void *had = km_get(&g_setls, &sk, h);
    if (had) return (VkDescriptorSetLayout)had;
    VkDescriptorSetLayoutBinding *lb = calloc(k->n ? k->n : 1, sizeof *lb);
    for (uint32_t i = 0; i < k->n; i++) lb[i] = (VkDescriptorSetLayoutBinding){k->b[i].binding, (VkDescriptorType)k->b[i].desc, k->b[i].count, k->b[i].stages, NULL};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = push ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0, .bindingCount = k->n, .pBindings = lb};
    VkDescriptorSetLayout l = VK_NULL_HANDLE; VkResult r = vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &l);
    free(lb);
    if (r) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("descriptor set layout of %u bindings: %d", k->n, r); return VK_NULL_HANDLE; }
    km_put(&g_setls, &sk, h, (void *)l);
    return l;
}
// (caller holds g_mu) graphics: {s0, pools, s2} with independent sets (a missing set VK_NULL_HANDLE, or an empty one without GPL); compute: {s0, pools}
static VkPipelineLayout pipe_layout(VkDescriptorSetLayout s0, VkDescriptorSetLayout s2, int graphics) {
    plkey pk; memset(&pk, 0, sizeof pk); pk.s[0] = s0; pk.s[1] = vka_bindless_layout(); pk.s[2] = s2; pk.graphics = graphics;
    uint64_t h = fnv(&pk, sizeof pk, 1469598103934665603ull);
    void *had = km_get(&g_playouts, &pk, h);
    if (had) return (VkPipelineLayout)had;
    VkDescriptorSetLayout sets[3] = {s0, pk.s[1], s2}; uint32_t n = graphics ? 3 : pk.s[1] ? 2 : 1;
    if (!V.gpl) for (uint32_t i = 0; i < n; i++) if (!sets[i]) sets[i] = empty_set_layout();
    // Lichii: one push-constant range in every layout, so that all of them stay compatible for push constants: the render scale's while it scales,
    // then the render area
    VkPushConstantRange push = {VK_SHADER_STAGE_ALL, vka_scale_on() ? 0 : NVN_DIRECT_RENDER_AREA_OFFSET, (vka_scale_on() ? NVN_DIRECT_RENDER_AREA_OFFSET : 0) + NVN_DIRECT_RENDER_AREA_SIZE};
    VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .flags = graphics && V.gpl ? VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT : 0, .setLayoutCount = n, .pSetLayouts = sets,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    VkPipelineLayout l = VK_NULL_HANDLE; VkResult r = vk.vkCreatePipelineLayout(V.dev, &pi, NULL, &l);
    if (r) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VRED("pipeline layout: %d", r); return VK_NULL_HANDLE; }
    km_put(&g_playouts, &pk, h, (void *)l); g_nlayouts++;
    return l;
}
// EglantinePS5 (DM_VK_DESC_TMPL, vka_draw.c bind_sets): a set layout's descriptor update template (vka.h vka_dtmpl), made from the bindings the layout was made with:
// one entry per binding, its descriptors in a row of 24-byte slots (vka_dslot), the bindings in the key's order (sorted). push: a push descriptor template of set 0 of
// playout (the pipeline layout of set 0 alone at bind point bp: a draw's layout is compatible with it for set 0), else one that updates a set of layout l (whichever
// bind point). Kept by (layout, push bind point) as long as the process; NULL (not kept, a later layout tries again): no entry point, more than VKA_DTMPL_MAX
// descriptors, or the driver refused it (logged); the draws of such a layout write their descriptors one by one
typedef struct { VkDescriptorSetLayout l; uint64_t bp; } tkey;
static kmap g_tmpls = {.klen = sizeof(tkey)};
static vka_dtmpl *dtmpl_get(VkDescriptorSetLayout l, const lkey *k, int push, VkPipelineLayout playout, VkPipelineBindPoint bp) {   // (caller holds g_mu)
    if (!l || !vk.vkCreateDescriptorUpdateTemplate || !vk.vkUpdateDescriptorSetWithTemplate || (push && (!vk.vkCmdPushDescriptorSetWithTemplateKHR || !playout))) return NULL;
    tkey tk; memset(&tk, 0, sizeof tk); tk.l = l; tk.bp = push ? (uint64_t)bp + 1 : 0;
    const uint64_t h = fnv(&tk, sizeof tk, 1469598103934665603ull);
    void *had = km_get(&g_tmpls, &tk, h);
    if (had) return (vka_dtmpl *)had;
    uint32_t nb = 0, ns = 0;
    for (uint32_t i = 0; i < k->n; i++) { if (k->b[i].binding + 1u > nb) nb = k->b[i].binding + 1u; ns += k->b[i].count; }
    if (ns > VKA_DTMPL_MAX) { VRED_ONCE("a set layout of %u descriptors: more than an update template's %d, its draws write them one by one", ns, (int)VKA_DTMPL_MAX); return NULL; }
    vka_dtmpl *t = calloc(1, sizeof *t);
    VkDescriptorUpdateTemplateEntry *e = calloc(k->n ? k->n : 1, sizeof *e);
    if (t) t->map = calloc(nb ? nb : 1, sizeof *t->map);
    if (!t || !e || !t->map) { if (t) free(t->map); free(t); free(e); return NULL; }
    t->l = l; t->push = push != 0; t->nb = nb; t->nslot = ns; t->bytes = ns * (uint32_t)sizeof(vka_dslot);
    uint32_t base = 0;
    for (uint32_t i = 0; i < k->n; i++) {
        e[i] = (VkDescriptorUpdateTemplateEntry){.dstBinding = k->b[i].binding, .dstArrayElement = 0, .descriptorCount = k->b[i].count, .descriptorType = (VkDescriptorType)k->b[i].desc,
                                                 .offset = (size_t)base * sizeof(vka_dslot), .stride = sizeof(vka_dslot)};
        t->map[k->b[i].binding].base = (uint16_t)base; t->map[k->b[i].binding].count = k->b[i].count; t->map[k->b[i].binding].type = k->b[i].desc;
        base += k->b[i].count;
    }
    if (k->n) {
        VkDescriptorUpdateTemplateCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO, .descriptorUpdateEntryCount = k->n, .pDescriptorUpdateEntries = e,
                                                   .templateType = push ? VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR : VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
                                                   .descriptorSetLayout = l, .pipelineBindPoint = bp, .pipelineLayout = push ? playout : VK_NULL_HANDLE, .set = 0};
        const VkResult r = vk.vkCreateDescriptorUpdateTemplate(V.dev, &ci, NULL, &t->t);
        if (r) { static _Atomic int nf; if (atomic_fetch_add(&nf, 1) < 8) VRED("descriptor update template of %u bindings (%u descriptors, %s): %d", k->n, ns, push ? "push" : "set", r);
                 free(e); free(t->map); free(t); return NULL; }
    }
    free(e);
    km_put(&g_tmpls, &tk, h, t);
    return t;
}
static void lkey_sort(lkey *k) { for (uint32_t i = 1; i < k->n; i++) for (uint32_t j = i; j > 0 && k->b[j - 1].binding > k->b[j].binding; j--) { typeof(k->b[0]) t = k->b[j]; k->b[j] = k->b[j - 1]; k->b[j - 1] = t; } }
static int layout_slow(vka_shader *const sh[VKA_NSTAGE], int compute, vka_layout *out) {
    static lkey kp, kf;   // (3 KB each: under g_layout_mu, not on the stack of every caller)
    static pthread_mutex_t g_layout_mu = PTHREAD_MUTEX_INITIALIZER; static _Atomic int g_layout_owner;   // (EglantinePS5: its holder raised by a waiter, pso_lock_raise)
    if (pthread_mutex_trylock(&g_layout_mu)) pso_lock_raise(&g_layout_mu, &g_layout_owner, __LINE__);
    atomic_store_explicit(&g_layout_owner, pso_tid(), memory_order_relaxed);
    memset(&kp, 0, sizeof kp); memset(&kf, 0, sizeof kf);
    uint32_t np = 0, nf = 0;
    for (int st = 0; st < VKA_NSTAGE; st++) {
        const vka_shader *s = sh[st];
        if (!s || (st == 5) != (compute != 0)) continue;
        lkey *k = !compute && st == 1 ? &kf : &kp; uint32_t *nd = k == &kf ? &nf : &np;
        for (unsigned i = 0; i < s->e->bind_count; i++) {
            const dmsh_vk_bind *b = &s->b[i];
            if (b->set != DMSH_VK_SET_DRAW || b->kind == DMSH_VK_KIND_TEX_POOL || b->kind == DMSH_VK_KIND_SAMP_POOL) continue;
            if (k->n == MAXB) { pthread_mutex_unlock(&g_layout_mu); VRED_ONCE("more than %d set-0 bindings in one pipeline", MAXB); return 0; }
            k->b[k->n].binding = b->binding; k->b[k->n].desc = b->desc; k->b[k->n].count = b->count ? b->count : 1; k->b[k->n].stages = (uint16_t)stage_bit(s->e->stage);
            *nd += k->b[k->n].count; k->n++;
        }
        if (s->gs_fx > 0 && k->n < MAXB) {   // the claim words of a geometry shader that writes memory (vka_spv_gs_claim)
            k->b[k->n].binding = VKA_GS_CLAIM_BINDING; k->b[k->n].desc = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; k->b[k->n].count = 1; k->b[k->n].stages = (uint16_t)stage_bit(s->e->stage); (*nd)++; k->n++;
        }
    }
    // Sorted by binding, so the same set of records gives the same key whatever the order of stages
    lkey_sort(&kp); lkey_sort(&kf);
    const int has_pre = !compute && (sh[0] || sh[2] || sh[3] || sh[4] || sh[6] || sh[7]), has_fs = !compute && sh[1];
    memset(out, 0, sizeof *out);
    out->ndesc = np; out->push = V.push_desc && np <= V.max_push; out->ndesc_fs = nf;
    pso_lock();
    out->set0 = compute || has_pre ? set_layout(&kp, out->push) : VK_NULL_HANDLE;
    out->set_fs = has_fs ? set_layout(&kf, 0) : VK_NULL_HANDLE;
    int ok = (out->set0 || !(compute || has_pre)) && (out->set_fs || !has_fs);
    if (ok && compute) out->layout = pipe_layout(out->set0, VK_NULL_HANDLE, 0);
    else if (ok) {
        out->layout = pipe_layout(out->set0, out->set_fs, 1);
        out->pre_layout = has_pre ? pipe_layout(out->set0, VK_NULL_HANDLE, 1) : VK_NULL_HANDLE;
        out->fs_layout = has_fs ? pipe_layout(VK_NULL_HANDLE, out->set_fs, 1) : VK_NULL_HANDLE;
    }
    if (ok && out->layout) {   // EglantinePS5: the sets' update templates (DM_VK_DESC_TMPL); set 0's pushed with the layout of set 0 alone (the draw's is compatible with it for set 0)
        const VkPipelineBindPoint bp = compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
        if (out->set0) out->t0 = dtmpl_get(out->set0, &kp, out->push, compute ? out->layout : out->pre_layout, bp);
        if (out->set_fs) out->tfs = dtmpl_get(out->set_fs, &kf, 0, VK_NULL_HANDLE, VK_PIPELINE_BIND_POINT_GRAPHICS);
    }
    pthread_mutex_unlock(&g_mu);
    pthread_mutex_unlock(&g_layout_mu);
    if (!out->layout) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("pipeline layout of %u + %u bindings (%u + %u descriptors) not made", kp.n, kf.n, np, nf); }
    return out->layout != VK_NULL_HANDLE;
}


// ---------- The pipeline cache ----------
// DM_VK_PCACHE (restart): unset = $DM_TEMP/vk_pipelines[-<driver>].bin; a path = that file; 0 = no file (the run starts empty and keeps nothing: a cold run). Before 2026-11-03 "0"
// was taken as a file named 0 in the working folder, so a second "cold" run read the first one's pipelines back (stutter-agent cold2gpl: 10 MB read, warm)
static VkPipelineCache g_pc; static char g_pc_path[1024], g_pw_path[1100]; static uint64_t g_made, g_saved_at, g_save_ns; static double g_create_ms;
static int g_pc_restored;
// EglantinePS5 (DM_VK_PCACHE_SPLIT, restart only; default 1). Mesa's VkPipelineCache (vk_pipeline_cache.c, RADV's) holds its mutex only around its hash set's lookups
// and inserts, never across a compile or a shader upload, with two exceptions that hold it for as long as they take: vkGetPipelineCacheData (it serializes every
// object under the lock: 420-500 ms for 76-280 MB on the console) and vkMergePipelineCaches (the source's set walked under both locks, references only). So:
// - a save no longer copies g_pc itself: g_pc (and g_pc_bg) are merged into a new, empty cache (g_pc locked for the walk: references, a few ms), and that copy is the
//   one serialized, under its own lock, which no pipeline creation ever takes;
// - the whole pipelines of the optimizer (vk-psopt) and the asynchronous threads (vk-psoasync) go into g_pc_bg, a cache of their own, made empty at the start: both are
//   made only after the frame path's cache-only try in g_pc missed (V.cache_ctl), so g_pc could not have answered them, and their results take their map entries' place
//   (the frame path does not ask the driver for them again this run). They reach the file through the save's merge. The prewarm threads, the libraries made ahead and the
//   speculative pipelines stay on g_pc: they need the file's pipelines, or the frame path's later make must find theirs in g_pc.
// 0 = as before: one cache for everything, saved by copying g_pc
static VkPipelineCache g_pc_bg;
static PFN_vkMergePipelineCaches g_merge_fn;
static int g_pc_split;
static _Atomic uint64_t g_save_t0, g_save_t1;   // the last cache copy's start and end (now_ns; t1 < t0 while one runs): the frame path's slow-pipeline line names an overlap
static VkPipelineCache bg_cache(void) { return g_pc_bg && V.cache_ctl ? g_pc_bg : g_pc; }
static uint64_t g_ngfx, g_ncs, g_nfail, g_ncs_over, g_create_ns, g_frame_made;   // all pipelines made (frame path, background and prewarm); g_frame_made / g_create_ns: on the frame path only
// EglantinePS5: the frame path's pipeline creations (each time g_create_ns takes one: a cache-only try, a link, a whole pipeline) counted for the replay thread's
// line every 600 presents (vka_worker.c): how many, their time and the longest
static _Atomic uint64_t g_fp_n, g_fp_ns, g_fp_max;
static inline void pso_frame_note(uint64_t ns) {
    atomic_fetch_add_explicit(&g_fp_n, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_fp_ns, ns, memory_order_relaxed);
    if (ns > atomic_load_explicit(&g_fp_max, memory_order_relaxed)) atomic_store_explicit(&g_fp_max, ns, memory_order_relaxed);
}
void vka_pso_frame_take(uint64_t out[3]) {
    out[0] = atomic_exchange_explicit(&g_fp_n, 0, memory_order_relaxed); out[1] = atomic_exchange_explicit(&g_fp_ns, 0, memory_order_relaxed); out[2] = atomic_exchange_explicit(&g_fp_max, 0, memory_order_relaxed);
}
// EglantinePS5 (DM_VK_PSO_NODISK, read by each thread at its start, default 1; 0 = as before): the replay thread and its parallel translation workers ask the driver
// that their pipeline cache lookups never read Mesa's disk cache (tools/patch-radv-pcache-nodisk.py: radv_ps5_eden_pcache_thread_nodisk). A lookup that misses in the
// VkPipelineCache's memory read the disk cache on the calling thread (vk_pipeline_cache_lookup_object -> disk_cache_get -> mesa_cache_db_read_entry: the database
// part's lock and file locks, perhaps its index again, then the entry), and that lock is the one the disk cache's writer thread holds while it writes an entry or
// compacts a full part. A racing game, a race whose first minutes filled the caches (runs/bench-v32: 1,337 pipelines made, the console's storage ~0.9 s a write
// from ~310 to ~455 s): three frame-path cache-only tries took 810, 643 and 2,444 ms and answered "miss", the replay thread's longest jobs of the race, with no
// pipeline cache copy under way (the saver copies from a merge: DM_VK_PCACHE_SPLIT). The frame path leaves a miss to the background threads anyway (the draws are
// skipped meanwhile), and those still read the disk cache; what these threads add still goes to it (queued for its writer). What is given up: a pipeline or library
// that only the disk cache holds (not vk_pipelines.bin: a first run after that file was lost or capped) is a miss on the frame path, made by the background
// threads from the disk cache a few frames later, where it was a hit before. A driver without the call (not rebuilt, another platform): nothing changes
void eden_radv_private_radv_ps5_eden_pcache_thread_nodisk(int on) __attribute__((weak));
static __thread int t_nodisk;   // (EglantinePS5: this thread's lookups are off the disk cache: DM_VK_MESH_CS_DISK lets them read it for one pipeline, cs_make)
void vka_pso_thread_nodisk(void) {
    static _Atomic int told;
    if (VKA_ENV("DM_VK_PSO_NODISK", 1) <= 0) return;
    if (!eden_radv_private_radv_ps5_eden_pcache_thread_nodisk) {
#if defined(__PROSPERO__)
        if (!atomic_exchange(&told, 1)) { vka_errf("DM_VK_PSO_NODISK=1: not applied, the driver has no radv_ps5_eden_pcache_thread_nodisk (build it again: tools/patch-radv-pcache-nodisk.py)\n");
                                          VRED("DM_VK_PSO_NODISK=1 not applied: the driver has no radv_ps5_eden_pcache_thread_nodisk (tools/patch-radv-pcache-nodisk.py): the frame path's pipeline lookups still read Mesa's disk cache"); }
#endif
        return;
    }
    eden_radv_private_radv_ps5_eden_pcache_thread_nodisk(1); t_nodisk = 1;
    if (!atomic_exchange(&told, 1)) { vka_errf("DM_VK_PSO_NODISK=1: the replay thread's and its workers' pipeline cache lookups do not read Mesa's disk cache\n");
                                      VLOG("DM_VK_PSO_NODISK=1: the replay thread's and its workers' pipeline cache lookups do not read Mesa's disk cache (a miss in memory is a miss: left to the background threads)"); }
}
static uint64_t g_probe_hit, g_probe_miss, g_probe_miss_ns;          // GPL: the cache-only try before a link (VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT)
static _Atomic uint64_t g_save_ns_total, g_hy_draws, g_pw_wait_ns;
static void pw_load(void); static void pw_start(void); static int pw_save(void); static void lib_ahead_start(void); static void emu_ahead_start(void);
static void *saver_main(void *a); static void saver_wake(void);
static pthread_mutex_t g_save_mu = PTHREAD_MUTEX_INITIALIZER;   // one save at a time (the saver thread, a forced save)
static int g_pc_parked;   // Lichii: vka_pso_park made the last save (under g_save_mu): no more, the device goes away after it
static pthread_mutex_t g_sv_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_sv_cv = PTHREAD_COND_INITIALIZER; static int g_sv_want, g_sv_up;
// (EglantinePS5, boot time: DM_VK_PSO_ASYNC, vka_pso_start) the cache opened on a thread of its own; who wants to know when (nvn_direct_on_cache_open)
static int g_pc_async;
static void (*g_pc_opened_fn)(int restored, void *ctx); static void *g_pc_opened_ctx;
static int g_pc_opened; static _Atomic int g_pc_opened_called;
static void pc_opened_notify(void) {   // fn called once, by whichever of the opener and nvn_direct_on_cache_open comes second
    void (*fn)(int, void *) = __atomic_load_n(&g_pc_opened_fn, __ATOMIC_SEQ_CST);
    if (fn && !atomic_exchange(&g_pc_opened_called, 1)) fn(g_pc_restored, g_pc_opened_ctx);
}
// EglantinePS5 (DM_VK_PCACHE_PARK_ASYNC, save_park below)
int eden_nvn_save_background(const char *path, void *data, size_t size, const char *what) __attribute__((weak));   // 1: taken (it frees data)
void eden_nvn_saves_wait(void) __attribute__((weak));
static int64_t g_pc_disk_size = -1;   // the file's bytes as this run knows them (read whole and taken in by the driver, or written): -1 unknown
static inline VkPipelineCache pc_now(void) { return __atomic_load_n(&g_pc, __ATOMIC_ACQUIRE); }   // (g_pc as it is: VK_NULL_HANDLE before the cache is open)
static void *cst_open(void *pc_path_); static void pc_open_once(void) {
    // EglantinePS5 (DM_VK_PCACHE_PARK_ASYNC): the last game's save may still be on its way to the file this one reads
    if (eden_nvn_saves_wait) eden_nvn_saves_wait();
    const char *e = getenv("DM_VK_PCACHE"), *t = getenv("DM_TEMP"), *home = getenv("HOME");
    if (e && !strcmp(e, "0")) g_pc_path[0] = 0;
    else if (e && *e) snprintf(g_pc_path, sizeof g_pc_path, "%s", e);
    else if ((t && *t) || (home && *home)) {   // a custom driver (DM_VK_DRIVER) keeps its own file, so switching drivers leaves the system driver's cache alone
        const char *dt = vka_driver_tag();
        snprintf(g_pc_path, sizeof g_pc_path, "%s/vk_pipelines%s%s.bin", t && *t ? t : home, dt ? "-" : "", dt ? dt : "");
    }
    // The prewarm list (pw_*): the pipeline keys of earlier runs, whatever the driver (a key names shaders and state, not driver code). DM_VK_PREWARM_FILE overrides
    const char *pf = getenv("DM_VK_PREWARM_FILE");
    if (pf && *pf) snprintf(g_pw_path, sizeof g_pw_path, "%s", pf);
    else if (e && *e && strcmp(e, "0")) snprintf(g_pw_path, sizeof g_pw_path, "%s.keys", e);
    else if ((t && *t) || (home && *home)) snprintf(g_pw_path, sizeof g_pw_path, "%s/vk_pipelines.keys", t && *t ? t : home);
    void *data = NULL; size_t n = 0;
    const uint64_t t_read = now_ns();
    FILE *f = g_pc_path[0] ? fopen(g_pc_path, "rb") : NULL;
    if (f) {
        fseeko(f, 0, SEEK_END); int64_t sz = ftello(f); fseeko(f, 0, SEEK_SET);
        // EglantinePS5 (DM_VK_PCACHE_MAX_MB, default 128; 0 = no cap): the driver's pipeline cache keeps every pipeline it ever saw and its blob can't be trimmed
        // piecemeal; a file over the cap is not read, so this run starts an empty cache that the prewarm list (its newest DM_VK_PREWARM_KEEP keys) fills
        // again in the background, and the next save writes only what this run made: the file goes back to the pipelines in use
        const int64_t cap = (int64_t)VKA_ENV("DM_VK_PCACHE_MAX_MB", 128) << 20;
        if (cap > 0 && sz > cap) { VLOG("pipeline cache %s: %.0f MiB, over DM_VK_PCACHE_MAX_MB (%lld MiB): not read; this run starts it again from the prewarm list",
                                        g_pc_path, sz / 1048576.0, (long long)(cap >> 20)); sz = 0; }
        if (sz > 32 && (data = malloc((size_t)sz)) && fread(data, 1, (size_t)sz, f) == (size_t)sz) n = (size_t)sz;
        fclose(f);
        // The header names the device: a cache of another driver is dropped here (the driver would ignore it too)
        uint32_t hl, ver, vendor, devid; uint8_t uuid[VK_UUID_SIZE];
        if (n) { memcpy(&hl, data, 4); memcpy(&ver, (uint8_t *)data + 4, 4); memcpy(&vendor, (uint8_t *)data + 8, 4); memcpy(&devid, (uint8_t *)data + 12, 4); memcpy(uuid, (uint8_t *)data + 16, VK_UUID_SIZE);
                 if (hl < 32 || hl > n || ver != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || vendor != V.props.vendorID || devid != V.props.deviceID || memcmp(uuid, V.props.pipelineCacheUUID, VK_UUID_SIZE)) { VLOG("pipeline cache %s is incompatible: started empty", g_pc_path); n = 0; } }
    }
    // (EglantinePS5, boot time: made into a local and published once whole, as other threads may read g_pc meanwhile: DM_VK_PSO_ASYNC)
    VkPipelineCache pc = VK_NULL_HANDLE;
    const uint64_t t_create = now_ns();
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = n, .pInitialData = n ? data : NULL};
    VkResult r = vk.vkCreatePipelineCache(V.dev, &ci, NULL, &pc);
    g_pc_restored = r == VK_SUCCESS && n && pc;
    g_pc_disk_size = g_pc_restored ? (int64_t)n : -1;   // (DM_VK_PCACHE_PARK_ASYNC: what the park compares with)
    if (r && n) { n = 0; ci.initialDataSize = 0; ci.pInitialData = NULL; r = vk.vkCreatePipelineCache(V.dev, &ci, NULL, &pc); }
    if (r) { pc = VK_NULL_HANDLE; VRED("vkCreatePipelineCache %d: pipelines are built without a cache", r); }
    else VLOG("pipeline cache %s: %zu bytes read (%.0f ms to read, %.0f ms for the driver to take it in%s)", g_pc_path[0] ? g_pc_path : e && !strcmp(e, "0") ? "(none: DM_VK_PCACHE=0)" : "(not kept: no DM_TEMP or HOME)", n,
              (t_create - t_read) / 1e6, (now_ns() - t_create) / 1e6, g_pc_async ? "; off the boot's path, DM_VK_PSO_ASYNC" : "");
    free(data);
    {   // EglantinePS5 (DM_VK_PCACHE_SPLIT): the background builds' cache and the merge the saves take their copy through
        const char *se = getenv("DM_VK_PCACHE_SPLIT");
        g_pc_split = pc && !(se && *se && atoi(se) == 0);
        if (g_pc_split) g_merge_fn = (PFN_vkMergePipelineCaches)vk.vkGetDeviceProcAddr(V.dev, "vkMergePipelineCaches");
        if (g_pc_split && !g_merge_fn) g_pc_split = 0;
        if (g_pc_split) {
            VkPipelineCacheCreateInfo bi = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            if (vk.vkCreatePipelineCache(V.dev, &bi, NULL, &g_pc_bg)) g_pc_bg = VK_NULL_HANDLE;
        }
        VLOG("pipeline cache split (DM_VK_PCACHE_SPLIT): %s", !g_pc_split ? "off: one cache, saved by copying it" : g_pc_bg ? "on: background whole pipelines in a cache of their own, saves copy a merge"
                                                                : "saves copy a merge; the background builds' cache was not made (they share the frame path's)");
    }
    __atomic_store_n(&g_pc, pc, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_pc_opened, 1, __ATOMIC_SEQ_CST);
    pc_opened_notify();   // (the renderer's check of its precache markers, which needs g_pc_restored)
    if (g_pc_path[0]) {   // (EglantinePS5) not taken in, or its last background write failed (the note vk_nvn_direct_background_save.cpp leaves)
        char lost[1040]; snprintf(lost, sizeof lost, "%s.lost", g_pc_path);
        const int failed = !access(lost, F_OK); if (failed) unlink(lost);
        if (failed || !g_pc_restored) vka_rc_spec_void();
    }
    pw_load(); vka_thread(cst_open, g_pc_path, NULL);
    if (!vka_thread(saver_main, NULL, saver_wake)) g_sv_up = 1;
    pw_start();
    lib_ahead_start();
    emu_ahead_start();   // (EglantinePS5, DM_VK_EMU_PREWARM)
}
static void pc_open(void) { static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, pc_open_once); }
// EglantinePS5 (boot time, DM_VK_PSO_ASYNC, default 1; 0 = as before): the pipeline cache file (90 MB in a racing game: 1.3 s to read and for the
// driver to take in) and the recompiler's kept translations (vk_recompiled.bin: 0.8 s; 10 s in a run whose file was written again) were read on
// the thread that starts the game, before the game's code could run (bench-kw-1p: from 3.85 s to 6.0 s, the game's own start then at 6.8 s).
// Now one thread of the replay's reads both (the translations first: the game's first shader code pools look them up, ~1 s after it starts)
// while the game starts; the first pipeline, many seconds later, waits for the cache if it is not there yet (pc_open: pthread_once).
// Everything that makes a pipeline in g_pc calls pc_open first, except the stage libraries (lib_make), which read g_pc as it is: one made
// before the cache is there is made without it (the driver's own caches still answer it). The renderer's check of its precache markers
// (InvalidatePrecacheIfCacheLost, which needs to know whether the file was taken in) runs once the cache is open: nvn_direct_on_cache_open
static void *pc_open_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-pcopen");
    uint64_t *keys = NULL; (void)vka_rc_stage_keys(0, &keys, NULL); free(keys);   // (the recompiler's file opened: disk_open)
    pc_open();
    return NULL;
}
void vka_pso_start(void) {   // (Lichii, from vka_init: the layouts made ahead hold the bindless set, so it comes first)   // (the prewarm threads it starts call it too: they wait for it)
    vka_bindless_init();
    g_pc_async = VKA_ENV("DM_VK_PSO_ASYNC", 1) > 0;
    if (g_pc_async && !vka_thread(pc_open_main, NULL, NULL)) return;
    g_pc_async = 0;
    pc_open();
}
int vka_pso_cache_ready(void) { return vka_ok() && !vka_stopping() && pc_now(); }
// (a caller that needs the answer waits for the cache: LoadDiskResources' precache, which the game waits for anyway)
int nvn_direct_precache_cache_restored(void) { if (!vka_ok()) return 0; pc_open(); return g_pc_restored; }
// fn(restored, ctx) once the pipeline cache is open: at once on this thread when it is (or when the replay is not up), else on the thread that opens it
void nvn_direct_on_cache_open(void (*fn)(int restored, void *ctx), void *ctx) {
    if (!fn) return;
    if (!vka_ok() || !g_pc_async) { fn(nvn_direct_precache_cache_restored(), ctx); return; }
    g_pc_opened_ctx = ctx; __atomic_store_n(&g_pc_opened_fn, fn, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_pc_opened, __ATOMIC_SEQ_CST)) pc_opened_notify();   // (the cache opened before fn was set)
}
// EglantinePS5 (DM_VK_PCACHE_STREAM, default 1; 0 = one buffer, as before): the save asked vkGetPipelineCacheData for the whole cache in one buffer, a quarter over its size
// (116 MiB for a racing game's 93 MiB). The PS5's pool is nearly always full: the block could not be had in one piece ("Direct allocation failed ... bytes=121634816",
// from save_now), the heap took it in pieces from what the game and the driver need, and frames slowed down at each save (305, 606, 1535, 2016 s into a session).
// The driver now hands the same bytes out an object at a time from one small buffer of its own (tools/patch-radv-pcache-stream.py: the calls of vkGetPipelineCacheData,
// in its order) and they go to the file as they come; the object count, known last, is written at its offset at the end. A driver without it (another build, another
// platform: the weak symbol is null) is saved from one buffer as before.
VkResult eden_radv_private_radv_ps5_eden_pcache_stream(VkDevice dev, VkPipelineCache cache, int (*sink)(void *ctx, uint64_t offset, const void *data, size_t size),
                                                       void *ctx, uint64_t stats[3]) __attribute__((weak));
struct pc_sink { int f; uint64_t pos; int failed; uint8_t *buf; size_t cap, have; };
// EglantinePS5 (close time, DM_VK_PCACHE_PARK_ASYNC, default 1; 0 = as before): the last save, at the park, streamed 46-82 MB to the console's storage while
// the player looked at a frozen frame: 1.2-3.6 s of every close (runs/ip2-break: 2,754 ms for 82 MB; bench-nd-race30: 3,266 ms for 55 MB), most of it the
// file's writes (the copy itself is 0.4-0.5 s for that size). Now the park copies the cache into memory (the device is needed for that) and hands the
// copy to a writer thread of the renderer's (vk_nvn_direct_background_save.cpp, outside this library: it outlives nvn_direct_reset), which writes
// <file>.tmp and renames it over the file, so the file is the old one or the new one whole, never a part. The device goes away meanwhile. The next game's
// cache opening (pc_open_once) and the app's exit wait for the writer. A cache the same size as the file this run read in (or last wrote) is the same
// cache: Mesa's pipeline cache only ever adds objects, so nothing new was made in it (a start that met only pipelines the file had) and nothing is written.
// No writer (another build), or no memory for the copy: the save streams to the file here, as before.
// (the writer's functions and g_pc_disk_size: declared ahead of pc_open_once)
static int pc_sink_flush(struct pc_sink *k) {   // 0: what was gathered is in the file
    if (k->have && !eden_write_all(k->f, k->buf, k->have, "pipeline_cache")) k->failed = 1;
    k->have = 0;
    return k->failed ? -1 : 0;
}
static int pc_sink_write(void *ctx, uint64_t offset, const void *data, size_t size) {
    struct pc_sink *k = ctx;
    if (offset != k->pos) { if (pc_sink_flush(k) || lseek(k->f, (off_t)offset, SEEK_SET) < 0) { k->failed = 1; return -1; } k->pos = offset; }   // (the count, at the end)
    if (size > k->cap - k->have && pc_sink_flush(k)) return -1;
    if (size > k->cap) { if (!eden_write_all(k->f, data, size, "pipeline_cache")) { k->failed = 1; return -1; } }
    else if (size) { memcpy(k->buf + k->have, data, size); k->have += size; }
    k->pos += size;
    return 0;
}
static uint8_t g_pc_iobuf[256 << 10];   // the stream's buffer when a larger one is not to be had (under g_save_mu): most objects are a few KiB
// EglantinePS5 (EDEN_QUIET_WRITES; DM_VK_PCACHE_WRITE_KB, default 4096): the file was written 256 KiB at a time, ~360 writes for an adventure game's 93 MiB, and with
// the storage behind they took 72 to 134 s in four of six saves, 3 s in the first (runs/oot377), every other writer waiting in the same row; the storage's time is by write, not by size
static size_t pc_write_bytes(void) { const int kb = eden_quiet_writes() ? VKA_ENV("DM_VK_PCACHE_WRITE_KB", 4096) : 0; return kb > 256 ? (size_t)kb << 10 : sizeof g_pc_iobuf; }
static uint64_t g_pc_buf_max, g_pc_streamed, g_pc_buffered;   // (under g_save_mu) the largest host buffer a save used this run; saves streamed, saves from one buffer
// The cache and the prewarm list to their files. vkGetPipelineCacheData runs without g_mu (the cache is internally synchronized): holding it there kept the replay thread's
// pipeline lookups waiting for a 17 MB copy once a minute. Archive scratch pipelines don't increment g_made or write keys, so their save forces the driver cache only.
// EglantinePS5 (EDEN_QUIET_WRITES; DM_VK_PCACHE_SAVE_MIN_KB, default 1024): the save every DM_VK_PCACHE_SAVE_S wrote the whole cache for whatever was new: an adventure game's
// 93 MB six times in 29 min, for 5 KiB more, for 20 KiB more and three times for nothing (runs/oot377: pipelines made from objects the cache had). A cache the size of its file is the same
// cache (save_park, above); one with less than that much more waits for the next save, at most twice in a row (15 min), and the park writes it in any case
static unsigned g_pc_put_off;   // (under g_save_mu) saves put off in a row
static int save_put_off(VkPipelineCache src, uint64_t made, size_t spec) {   // 1: nothing to write now
    size_t q = 0;
    if (!eden_quiet_writes() || g_pc_disk_size < 0 || vk.vkGetPipelineCacheData(V.dev, src, &q, NULL) != VK_SUCCESS || !q || (int64_t)q < g_pc_disk_size) return 0;
    const uint64_t more = (uint64_t)q - (uint64_t)g_pc_disk_size;
    if (!more) { g_saved_at = made; if (spec) vka_rc_spec_commit(spec); }
    else if (more >= (uint64_t)VKA_ENV("DM_VK_PCACHE_SAVE_MIN_KB", 1024) << 10 || g_pc_put_off >= 2) return 0;
    else g_pc_put_off++;
    VLOG("pipeline cache: %zu bytes, %llu more than %s has: not written now (DM_VK_PCACHE_SAVE_MIN_KB)", q, (unsigned long long)more, g_pc_path);
    return 1;
}
static int save_now(int force_cache) {   // 1: the driver cache only, whatever was made; 2: the save that comes by time (save_put_off)
    const int by_time = force_cache == 2; if (by_time) force_cache = 0;
    uint64_t t = now_ns();
    uint64_t made = __atomic_load_n(&g_made, __ATOMIC_RELAXED);
    const size_t spec = vka_rc_spec_pending();   // (before the copy: their libraries are in it)
    size_t n = 0; void *d = NULL;
    int saved = 0; uint64_t merge_ns = 0; int merged = 0;
    size_t iobuf = 0;   // (the stream's file buffer)
    int streamed = 0; uint64_t st[3] = {0, 0, 0}; size_t buf = 0;   // st: the stream's bytes, objects and buffer; buf: the largest host buffer of this save
    if (g_pc && g_pc_path[0] && (force_cache || made != g_saved_at || spec)) {
        atomic_store(&g_save_t0, now_ns());
        // EglantinePS5 (DM_VK_PCACHE_SPLIT): the copy is serialized from snap, a merge of g_pc and g_pc_bg, so the pipelines made meanwhile (which lock g_pc or g_pc_bg)
        // do not wait for it; without it (or if the merge failed), from g_pc itself as before
        VkPipelineCache snap = VK_NULL_HANDLE;
        if (g_pc_split && g_merge_fn) {
            uint64_t tm = now_ns();
            VkPipelineCacheCreateInfo si = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            if (!vk.vkCreatePipelineCache(V.dev, &si, NULL, &snap) && snap) {
                VkPipelineCache from[2] = {g_pc, g_pc_bg};
                if (g_merge_fn(V.dev, snap, g_pc_bg ? 2u : 1u, from)) { vk.vkDestroyPipelineCache(V.dev, snap, NULL); snap = VK_NULL_HANDLE; }
                else merged = 1;
            } else snap = VK_NULL_HANDLE;
            merge_ns = now_ns() - tm;
        }
        const VkPipelineCache src = snap ? snap : g_pc;
        if (by_time && save_put_off(src, made, spec)) {
            if (snap) vk.vkDestroyPipelineCache(V.dev, snap, NULL);
            atomic_store(&g_save_t1, now_ns());
            const int put_keys = pw_save();
            if (put_keys > 0) VLOG("prewarm list %d keys", put_keys);
            atomic_fetch_add(&g_save_ns_total, now_ns() - t);
            return 0;
        }
        g_pc_put_off = 0;
        // The cache grows between the size query and the copy while prewarm and optimizer threads add pipelines: the copy then answers VK_INCOMPLETE with a partial
        // blob. Tried up to 3 times with a quarter more room; only a complete copy (VK_SUCCESS) is written (snap does not grow: nothing else adds to it)
        VkResult gr = VK_INCOMPLETE;
        char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.tmp", g_pc_path);
        int ok = 0;   // tmp holds a whole copy
        streamed = VKA_ENV("DM_VK_PCACHE_STREAM", 1) > 0 && eden_radv_private_radv_ps5_eden_pcache_stream;
        if (streamed) {
            // (DM_VK_PCACHE_STREAM) straight to the file, an object at a time: nothing overflows, so there is no VK_INCOMPLETE and no second try. The source (snap,
            // or g_pc itself without DM_VK_PCACHE_SPLIT or when the merge failed) is held for the file's writes too, not only for a copy
            struct pc_sink k = {open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666), 0, 0, NULL, pc_write_bytes(), 0};
            iobuf = k.cap;
            if (k.f < 0) { k.failed = 1; gr = VK_ERROR_UNKNOWN; }
            else {
                uint8_t *big = k.cap > sizeof g_pc_iobuf ? malloc(k.cap) : NULL;
                k.buf = big ? big : g_pc_iobuf; if (!big) iobuf = k.cap = sizeof g_pc_iobuf;
                gr = eden_radv_private_radv_ps5_eden_pcache_stream(V.dev, src, pc_sink_write, &k, st);
                pc_sink_flush(&k);
                if (close(k.f)) k.failed = 1;   // (closed once, whatever failed)
                free(big);
            }
            n = (size_t)st[0]; buf = (size_t)st[2] > iobuf ? (size_t)st[2] : iobuf;
            ok = gr == VK_SUCCESS && !k.failed && n;
            if (!ok && !k.failed) { static _Atomic int kk; if (atomic_fetch_add(&kk, 1) < 4) VRED("pipeline cache not saved: the driver's stream answered %d after %zu bytes; the next save tries again", (int)gr, n); }
            if (!ok && k.failed) { static _Atomic int kk; if (atomic_fetch_add(&kk, 1) < 2) VRED("pipeline cache not written to %s", g_pc_path); }
        } else {
            for (int tr = 0; tr < 3 && gr == VK_INCOMPLETE; tr++) {
                size_t q = 0; if (vk.vkGetPipelineCacheData(V.dev, src, &q, NULL) || !q) { gr = VK_ERROR_UNKNOWN; break; }
                n = q + q / 4; free(d); d = malloc(n); if (!d) { gr = VK_ERROR_OUT_OF_HOST_MEMORY; break; }
                if (n > buf) buf = n;
                gr = vk.vkGetPipelineCacheData(V.dev, src, &n, d);
            }
        }
        if (snap) vk.vkDestroyPipelineCache(V.dev, snap, NULL);   // (its references only: the objects stay with g_pc and g_pc_bg)
        atomic_store(&g_save_t1, now_ns());
        if (!streamed) {
            if (gr != VK_SUCCESS) { free(d); d = NULL; n = 0; static _Atomic int k; if (atomic_fetch_add(&k, 1) < 4) VRED("pipeline cache not saved: vkGetPipelineCacheData %d after 3 tries (pipelines being added meanwhile); the next save tries again", (int)gr); }
            if (d) {
                ok = eden_write_file(tmp, d, n, "pipeline_cache");
                if (!ok) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 2) VRED("pipeline cache not written to %s", g_pc_path); }
            }
        }
        if (buf > g_pc_buf_max) g_pc_buf_max = buf;
        if (ok && !rename(tmp, g_pc_path)) { saved = 1; g_saved_at = made; g_pc_disk_size = (int64_t)n; if (spec) vka_rc_spec_commit(spec); if (streamed) g_pc_streamed++; else g_pc_buffered++; }
        else {
            if (streamed || d) unlink(tmp);   // (a partial copy, or one that could not take the file's name)
            if (ok) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 2) VRED("pipeline cache not written to %s", g_pc_path); }
            free(d); d = NULL; n = 0;
        }
    }
    int keys = force_cache ? 0 : pw_save();
    uint64_t dt = now_ns() - t; atomic_fetch_add(&g_save_ns_total, dt);
    char mg[128] = "";
    if (merged) snprintf(mg, sizeof mg, " (copied from a merge: the caches were held %.1f ms for it, not for the copy)", merge_ns / 1e6);
    if (saved || keys > 0) VLOG("pipeline cache: %zu bytes written to %s (%llu pipelines made this run), prewarm list %d keys, %.0f ms%s", n, g_pc_path[0] ? g_pc_path : "(none)",
                                (unsigned long long)made, keys, dt / 1e6, mg);
    // (DM_VK_PCACHE_STREAM) what the copy cost in host memory, for a test to check: the largest buffer of this save and of the run
    if (saved && streamed) VLOG("pipeline cache save: streamed (DM_VK_PCACHE_STREAM), %zu bytes in %llu objects, largest buffer %zu bytes (the driver's %llu, the file's %zu); this run: %llu streamed, %llu from one buffer, largest buffer %llu bytes",
                                n, (unsigned long long)st[1], buf, (unsigned long long)st[2], iobuf, (unsigned long long)g_pc_streamed, (unsigned long long)g_pc_buffered, (unsigned long long)g_pc_buf_max);
    else if (saved) VLOG("pipeline cache save: from one buffer (%s), %zu bytes, largest buffer %zu bytes; this run: %llu streamed, %llu from one buffer, largest buffer %llu bytes",
                         VKA_ENV("DM_VK_PCACHE_STREAM", 1) > 0 ? "the driver has no stream" : "DM_VK_PCACHE_STREAM=0", n, buf, (unsigned long long)g_pc_streamed, (unsigned long long)g_pc_buffered, (unsigned long long)g_pc_buf_max);
    free(d);
    return saved;
}
// The park's last save (DM_VK_PCACHE_PARK_ASYNC, above): the cache copied into memory here, written by the renderer's writer thread. Under g_save_mu. 1: saved
// or handed over (or the same as the file)
static int save_park(void) {
    if (VKA_ENV("DM_VK_PCACHE_PARK_ASYNC", 1) <= 0 || !eden_nvn_save_background) return save_now(0);
    const uint64_t t = now_ns();
    const uint64_t made = __atomic_load_n(&g_made, __ATOMIC_RELAXED);
    const size_t spec = vka_rc_spec_pending();
    if (!g_pc || !g_pc_path[0] || (made == g_saved_at && !spec)) {
        const int keys = pw_save();
        if (keys > 0) VLOG("pipeline cache: nothing new since the last save; prewarm list %d keys, %.0f ms", keys, (now_ns() - t) / 1e6);
        return 0;
    }
    VkPipelineCache snap = VK_NULL_HANDLE;
    if (g_pc_split && g_merge_fn) {
        VkPipelineCacheCreateInfo si = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        if (!vk.vkCreatePipelineCache(V.dev, &si, NULL, &snap) && snap) {
            VkPipelineCache from[2] = {g_pc, g_pc_bg};
            if (g_merge_fn(V.dev, snap, g_pc_bg ? 2u : 1u, from)) { vk.vkDestroyPipelineCache(V.dev, snap, NULL); snap = VK_NULL_HANDLE; }
        } else snap = VK_NULL_HANDLE;
    }
    const VkPipelineCache src = snap ? snap : g_pc;
    size_t q = 0;
    if (vk.vkGetPipelineCacheData(V.dev, src, &q, NULL) != VK_SUCCESS || !q) {
        if (snap) vk.vkDestroyPipelineCache(V.dev, snap, NULL);
        return save_now(0);
    }
    if (g_pc_disk_size >= 0 && (int64_t)q == g_pc_disk_size) {
        if (snap) vk.vkDestroyPipelineCache(V.dev, snap, NULL);
        g_saved_at = made;
        if (spec) vka_rc_spec_commit(spec);
        const int keys = pw_save();
        VLOG("pipeline cache: %zu bytes, the size %s has: nothing new in it, not written again (DM_VK_PCACHE_PARK_ASYNC; %llu pipelines made this run, from the file), prewarm list %d keys, %.0f ms",
             q, g_pc_path, (unsigned long long)made, keys, (now_ns() - t) / 1e6);
        return 1;
    }
    size_t n = q;
    void *d = malloc(q);
    VkResult r = d ? vk.vkGetPipelineCacheData(V.dev, src, &n, d) : VK_ERROR_OUT_OF_HOST_MEMORY;
    if (snap) vk.vkDestroyPipelineCache(V.dev, snap, NULL);
    const uint64_t copied = now_ns();
    if (r != VK_SUCCESS || !n || !eden_nvn_save_background(g_pc_path, d, n, "pipeline cache")) {
        // (no room for the copy, a cache that grew meanwhile (g_pc without the split), or no writer: written here as before)
        free(d);
        VLOG("pipeline cache: the copy for the background write was not made (%d, %zu bytes): saved here instead", (int)r, q);
        return save_now(0);
    }
    g_saved_at = made; g_pc_disk_size = (int64_t)n;
    if (spec) vka_rc_spec_commit(spec);
    const int keys = pw_save();
    VLOG("pipeline cache: %zu bytes copied in %.0f ms (%llu pipelines made this run), written to %s in the background (DM_VK_PCACHE_PARK_ASYNC); prewarm list %d keys, %.0f ms",
         n, (copied - t) / 1e6, (unsigned long long)made, g_pc_path, keys, (now_ns() - t) / 1e6);
    return 1;
}
int nvn_direct_save_precache(void) {
    if (!vka_pso_cache_ready()) return 0;
    pthread_mutex_lock(&g_save_mu);
    const int saved = !g_pc_parked && save_now(1);
    pthread_mutex_unlock(&g_save_mu);
    return saved;
}
static void saver_wake(void) { pthread_mutex_lock(&g_sv_mu); pthread_cond_broadcast(&g_sv_cv); pthread_mutex_unlock(&g_sv_mu); }   // Lichii: the shutdown (vka_thread)
static void *saver_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-pcache");
    for (;;) {
        pthread_mutex_lock(&g_sv_mu); while (!g_sv_want && !vka_leaving()) pthread_cond_wait(&g_sv_cv, &g_sv_mu); const int w = g_sv_want; g_sv_want = 0; pthread_mutex_unlock(&g_sv_mu);
        if (vka_leaving()) break;   // Lichii: the shutdown (after vka_pso_park's last save)
        // (EglantinePS5: 1 = the whole save; 2 = the prewarm list alone, DM_VK_PW_SAVE_S)
        pthread_mutex_lock(&g_save_mu); if (!g_pc_parked) { if (w & 1) save_now(2); else if (w & 2) pw_save(); } pthread_mutex_unlock(&g_save_mu);
    }
    return NULL;
}
// From the replay thread at each submission: a save is due DM_VK_PCACHE_SAVE_S seconds (Lichii: default 300) after the last one when pipelines were made since; it runs on the saver
// thread. force (the end of the run, the shader library check): now, on the caller's thread.
// Lichii: a periodic save only when the frame path made pipelines since the last one. vkGetPipelineCacheData holds the cache while it copies it (~200 MB,
// ~130 ms on the NVIDIA driver), and a pipeline or library the replay thread makes meanwhile waits for it: the background optimizer's pipelines, which land all through a
// warm race, set off a save every 20 s and with it a hitch (the replay stalled 98.68-98.78 s, exactly the copy). Their pipelines and the libraries made ahead
// reach the file with the next save the frame path's pipelines set off, or at the end of the run (vka_pso_park).
// Lichii: every 300 s by default (DM_VK_PCACHE_SAVE_S, upstream 20). With new content all session long (Knockout Tour: 3,000 shaders in 30 min) the frame path makes
// pipelines between any two saves, so the 20 s saves ran all session: 76 of 280 MB, 420-500 ms each on the saver thread, and the replay's pipelines and libraries waited
// for the copy (two 345 ms frames at one at 1257.9 s in the user's session). A run that ends without parking loses at most 300 s of pipelines, which it makes again
static uint64_t g_saved_frame_at;
// EglantinePS5 (DM_VK_PW_SAVE_S, default 60 s, 15 with EDEN_QUIET_WRITES=0; 0 = off): the prewarm list (vk_pipelines.keys) alone, on the saver thread, that often when it
// changed. The whole save comes every DM_VK_PCACHE_SAVE_S (300 s) and at a parked end; a run that is ended otherwise (the console's app closed,
// the test runner's kill) kept only its first save's ~160 keys, at ~28 s: every later pipeline was met again cold next run. The list is a small
// file; writing it does not hold the driver's cache (pw_save writes it only when it changed)
static uint64_t g_pw_save_at;
void vka_pso_save(int force) {
    if (!pc_now() || vka_stopping()) return;
    uint64_t t = now_ns();
    if (!force && g_sv_up) {
        int ks = VKA_ENV("DM_VK_PW_SAVE_S", eden_quiet_writes() ? 60 : 15);
        if (ks > 0 && t - g_pw_save_at >= (uint64_t)ks * 1000000000ull) {
            g_pw_save_at = t; pthread_mutex_lock(&g_sv_mu); g_sv_want |= 2; pthread_cond_signal(&g_sv_cv); pthread_mutex_unlock(&g_sv_mu);
        }
    }
    if (!force) {
        if (__atomic_load_n(&g_made, __ATOMIC_RELAXED) == g_saved_at) return;
        uint64_t fm = __atomic_load_n(&g_frame_made, __ATOMIC_RELAXED); if (fm == g_saved_frame_at) return;
        int s = VKA_ENV("DM_VK_PCACHE_SAVE_S", 300); if (s < 1) s = 1;
        if (t - g_save_ns < (uint64_t)s * 1000000000ull) return;
        g_save_ns = t; g_saved_frame_at = fm;
        if (g_sv_up) { pthread_mutex_lock(&g_sv_mu); g_sv_want |= 1; pthread_cond_signal(&g_sv_cv); pthread_mutex_unlock(&g_sv_mu); return; }
    }
    g_save_ns = t;
    pthread_mutex_lock(&g_save_mu); save_now(0); pthread_mutex_unlock(&g_save_mu);
}
void vka_gpl_line(char *out, size_t n);
void mtl_pso_line(char *out, size_t n) {
    if (!n) return;
    int k = snprintf(out, n, "%llu graphics + %llu compute pipelines (%llu failed, %llu compute (program, layout) pairs not made for shared memory, %llu on the frame path), %llu set layouts, %.0f ms creating", (unsigned long long)g_ngfx, (unsigned long long)g_ncs,
                     (unsigned long long)g_nfail, (unsigned long long)g_ncs_over, (unsigned long long)g_frame_made, (unsigned long long)g_nlayouts, g_create_ms);
    if (V.gpl && k > 0 && (size_t)k + 3 < n) { memcpy(out + k, "; ", 3); vka_gpl_line(out + k + 2, n - (size_t)k - 2); }
}

// The long-frame log's counters (hle_nvn.c): pipelines made on the frame path and the time it took, cumulative (it takes each frame's difference). Background and prewarm
// pipelines are not the frame's. Shader modules are made with the shader (vka_shader_make), not counted here
void mtl_create_stats(uint64_t *lib, uint64_t *pso) { pso_lock(); if (lib) *lib = 0; if (pso) *pso = g_frame_made; pthread_mutex_unlock(&g_mu); }
void mtl_create_ns(uint64_t *lib_ns, uint64_t *pso_ns) { pso_lock(); if (lib_ns) *lib_ns = 0; if (pso_ns) *pso_ns = g_create_ns; pthread_mutex_unlock(&g_mu); }
// "draws with a hybrid pipeline" of the [longframe] line: on Android, draws recorded with a fast-linked GPL pipeline (before its optimized one took its place); made = pipelines
// linked. (The Mac's hybrid pipelines are its pulling stand-ins; this stub returned 0 on Android until 2026-11-03, whatever GPL did)
static uint64_t g_nlinked_pub;
void mtl_hybrid_stats(uint64_t *draws, uint64_t *made, uint64_t *none) { if (draws) *draws = atomic_load(&g_hy_draws); if (made) *made = __atomic_load_n(&g_nlinked_pub, __ATOMIC_RELAXED); if (none) *none = 0; }
// Pipeline-side attribution for the [longframe] line (vka_extra.c): the saver's time, the frame path's waits for a prewarm thread making the same pipeline
void vka_pso_waits(uint64_t *save_ns, uint64_t *pw_wait_ns) { if (save_ns) *save_ns = atomic_load(&g_save_ns_total); if (pw_wait_ns) *pw_wait_ns = atomic_load(&g_pw_wait_ns); }

// ---------- Graphics pipelines ----------
// The map's value: the pipeline (VK_NULL_HANDLE = failed, its draws skipped), whether it is a fast-linked one, and whether a thread is still making it (busy: the frame path
// waits for that thread instead of making it a second time). p and linked change in place when the optimized pipeline replaces the linked one

typedef struct gval { VkPipeline p; uint8_t linked, busy, pw, probing; pid_t tid; uint64_t again_ns; vka_interp *ip; } gval;   // (EglantinePS5) again_ns: not made for want of memory: made again at a use from this time on (0: final)
static int gval_again(const gval *g) { const uint64_t t = __atomic_load_n(&g->again_ns, __ATOMIC_RELAXED); return t && !g->busy && !g->p && now_ns() >= t; }   // pw, tid: a prewarm thread is making it (busy), that thread (busy_wait); probing: a probe thread has it (DM_VK_PSO_PROBE_BG)
typedef struct { vka_shader *sh[VKA_NSTAGE]; VkPipelineLayout layout; vka_gkey k; } gkey_full;   // (sh[5], compute, stays NULL)
static kmap g_gfx = {.klen = sizeof(gkey_full)};
static pthread_cond_t g_busy_cv = PTHREAD_COND_INITIALIZER;
// The create info of a graphics pipeline, built in place (its members point at one another): the whole pipeline and each stage library take their parts from it
typedef struct {
    VkPipelineShaderStageCreateInfo ss[5]; uint32_t ns;
    VkBool32 gl_true; uint32_t afunc; VkSpecializationMapEntry me, ae; VkSpecializationInfo spec, aspec;
    VkVertexInputBindingDescription vb[33]; VkVertexInputAttributeDescription va[32]; VkVertexInputBindingDivisorDescription vd[33];
    VkPipelineVertexInputDivisorStateCreateInfo vds; VkPipelineVertexInputStateCreateInfo vi; VkPipelineInputAssemblyStateCreateInfo ia; VkPipelineTessellationStateCreateInfo ts;
    VkPipelineViewportStateCreateInfo vp; VkPipelineRasterizationStateCreateInfo rs; VkPipelineMultisampleStateCreateInfo ms; VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState cb[8]; VkPipelineColorBlendStateCreateInfo bs; VkDynamicState dyn[24]; VkPipelineDynamicStateCreateInfo dy;
    VkFormat cf[8]; VkPipelineRenderingCreateInfo ri; VkGraphicsPipelineCreateInfo ci; int tess, mesh;   // mesh: a task / mesh pipeline (pstate_fill)
    // Lichii: the sample mask, conservative rasterization, the provoking vertex, viewport 0's swizzle, its exclusive scissor, the shading rate
    // attachment's combiner (vrs: such a pipeline is made whole, no libraries)
    VkSampleMask smask; VkPipelineRasterizationConservativeStateCreateInfoEXT cons; VkPipelineRasterizationProvokingVertexStateCreateInfoEXT prov;
    VkViewportSwizzleNV sw; VkPipelineViewportSwizzleStateCreateInfoNV vsw; VkPipelineViewportExclusiveScissorStateCreateInfoNV excl;
    VkPipelineFragmentShadingRateStateCreateInfoKHR fsr; int vrs;
    VkDescriptorSetLayout set0;   // the layout's set 0 (the library probe's independent-sets layout)
    VkPipelineLayout pre_layout, fs_layout;   // Lichii: what the pre-rasterization and fragment shader libraries are made with (vka_layout)
    uint64_t cid[5];   // EglantinePS5 (DM_VK_LIB_AHEAD_KEEP): each stage's module by content (mod_cid), 0 = by its handle
} pstate;
// EglantinePS5 (DM_VK_LIB_AHEAD_KEEP, live; default 512 since prio-inversion, 0 = off; N = at most N libraries made ahead kept that no link took yet). A truly cold run (no app caches, MESA_SHADER_CACHE_DISABLE:
// bench-cnone-1p) linked on the frame path for 85-750 ms, compiling the stage libraries it lacked (pre-rasterization ones 1.1-1.2 s on the asynchronous threads),
// while the speculative and look-ahead threads had compiled most of those stages already and destroyed them: their libraries could only warm a driver cache, and
// none is kept on such a run. They could not have been taken either: a library's key named its shader module by handle (a scratch shader's, given back after), and
// the ahead state differed from the draws' (sample mask 0 against the draws' 1, the GL depth constant always on). With the switch on, a stage's module is named by
// its content (the library module's stored bytes, its size, variant and stage: mod_cid; a module rewritten for a draw, vertex inputs or outputs retyped or a
// geometry claim, stays by handle), the ahead libraries go into the library map and stay (up to N), made in the draws' sample mask and depth convention, the
// look-ahead's in its draw's own state (vka_lib_ahead_shader_d). A frame path or asynchronous link then finds them, or waits for one being made
// On by default since bench-cp-1p (off, priority 767): its course-load frame at 168.0 s compiled 78 stage libraries on the frame path (264 ms), 74 of them hits
// of the pipeline cache the look-ahead's libraries had warmed (1-3 ms each, for draws that may not be skipped) and one a 167 ms compile; bench-lk1-1p (on) made
// the same frame's links from 52 kept libraries with 1 compile (0.3 ms). The cap counts the kept libraries no link has taken yet (a taken one costs nothing a
// frame-path make would not have cost: the map keeps every library for the run), so it bounds the memory of the ones never used, not the run's total
static int lib_keep_cap(void) { return VKA_ENV("DM_VK_LIB_AHEAD_KEEP", 512); }
// (bench-lk1-1p: the cap of 4096 was full within the first minutes, almost all of it the speculative threads' libraries, one in ten of which a link ever took; the
// look-ahead's libraries, made for the draws about to come, were not kept after that.) The look-ahead's (t_ahead_draw) and the others' now count against the cap
// apart; DM_VK_LIB_AHEAD_KEEP_SPEC=0 (live, default 0 since the switch is on by default; 1 = the speculative threads' too) keeps only the look-ahead's
static _Atomic int g_lib_kept, g_lib_kept_draw;
static _Thread_local int t_ahead_draw;   // the library made ahead is for a draw met by the look-ahead, in its state (vka_lib_ahead_shader_d)
static _Thread_local int t_ahead_keep;   // (generic-first) a speculative thread's library that is kept whatever DM_VK_LIB_AHEAD_KEEP_SPEC says (vka_lib_ahead_shader_keep)
static uint64_t fnv(const void *p, size_t n, uint64_t h);
static uint64_t mod_cid(const vka_shader *s, int variant) {
    if (!s || !s->lib || !s->e || variant < 0 || !s->lib->blob) return s && variant == DMSH_VK_MOD_BASE ? s->cid : 0;
    const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, variant);
    if (!m || vka_mod_ref(s->lib, m)) return m ? vka_mod_ref(s->lib, m)->cid : 0;
    uint64_t h = fnv(s->lib->blob + m->off, m->stored, 1469598103934665603ull);
    const uint32_t t[4] = {m->size, m->codec, (uint32_t)variant, s->e->stage};
    return fnv(t, sizeof t, h) | 1ull << 63;   // (the top bit: not a handle's value)
}
// EglantinePS5 (DM_VK_LIB_AHEAD_ATEST, live, default 1; 0: as before): stage libraries of pixel shaders with the alpha test written in (DM_VK_ALPHA_TEST) are made
// ahead too. Before, the look-ahead made the shader's library without the test, and one with it could not have been found (named by its module's handle): the first
// draw with the test compiled its own, or was skipped until the asynchronous threads had. The look-ahead knows the function (it follows the colour state), and the
// reference is a push constant, so there is one library for each shader and function. Such a module is named by the content it is written from and the function;
// one that could not be rewritten (the plain module instead: mod) stays by its handle
static int lib_ahead_atest(void) { return VKA_ENV("DM_VK_LIB_AHEAD_ATEST", 1) > 0; }
static uint64_t mod_cid_atest(vka_shader *s, int variant, uint32_t func, VkShaderModule mod) {
    const uint64_t h = lib_ahead_atest() && mod != vka_shader_module(s, variant) ? mod_cid(s, variant) : 0;
    const uint32_t t[2] = {0x54534554u /* "TEST" */, func};
    return h ? fnv(t, sizeof t, h) | 1ull << 63 : 0;
}
// EglantinePS5 (DM_VK_GEOM_AHEAD): a geometry shader's module with the claim is named by the content it is written from too (the rewrite, vka_spv_gs_claim, depends on nothing
// else but DM_VK_GS_ONE, fixed for the run), so a library made ahead from a scratch shader is the draw's; the plain module in its place (the rewrite refused) stays by its handle
static uint64_t mod_cid_claim(vka_shader *s, VkShaderModule mod) {
    const uint64_t h = mod == s->gs_claim ? mod_cid(s, DMSH_VK_MOD_BASE) : 0;
    const uint32_t t[2] = {0x4d494c43u /* "CLIM" */, (uint32_t)vka_gs_one()};
    return h ? fnv(t, sizeof t, h) | 1ull << 63 : 0;
}

// A VkFormat's class for colour outputs: 1 UINT, 2 SINT, 0 the rest (float, normalized, scaled)
static int vkf_int_class(uint32_t f) {
    static const uint16_t u[] = {13, 20, 27, 34, 41, 48, 55, 62, 68, 74, 81, 88, 95, 98, 101, 104, 107, 110, 113, 116, 119};
    for (size_t i = 0; i < sizeof u / sizeof *u; i++) { if (f == u[i]) return 1; if (f == u[i] + 1u) return 2; }
    return 0;
}
// VKA_FS_RETYPE: the pixel shader's float outputs (fout_types) that it writes (fout_mask) into UINT / SINT attachments of the key: retyped in its module (vka_shader_fout_module)
static void fout_masks(const vka_shader *fs, const vka_gkey *k, uint32_t *um, uint32_t *sm) {
    *um = *sm = 0;
    for (uint32_t i = 0; i < k->ncolor && i < 8; i++) {
        int c = vkf_int_class(k->cfmt[i]);
        if (c && (fs->e->fout_mask >> i & 1) && (fs->e->fout_types >> (2 * i) & 3) == DMSH_VK_TYPE_FLOAT) { if (c == 1) *um |= 1u << i; else *sm |= 1u << i; }
    }
}
// 0 = a stage's module is missing (logged by vka_shader_module)
static int pstate_fill(pstate *P, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k) {
    memset(P, 0, sizeof *P);
    // Stages: vertex, tess control, tess evaluation, geometry, fragment; the GL depth constant on the last of the first four. A mesh pipeline (NVN2 task and mesh programs,
    // nvnCommandBufferDrawMeshTasks): task (optional), mesh, fragment, the GL depth constant on the mesh stage; it has no vertex input or input assembly state
    static const int ovtx[5] = {0, 3, 4, 2, 1}, omesh[5] = {6, 7, 1, -1, -1};
    const int mesh = sh[7] != NULL, *order = mesh ? omesh : ovtx, nord = mesh ? 3 : 5;
    int last_pre = -1;
    for (int i = 0; i < nord - 1; i++) if (sh[order[i]]) last_pre = order[i];
    P->gl_true = VK_TRUE; P->me = (VkSpecializationMapEntry){DMSH_VK_SPEC_GL_DEPTH, 0, sizeof(VkBool32)}; P->spec = (VkSpecializationInfo){1, &P->me, sizeof P->gl_true, &P->gl_true};
    P->afunc = k->alpha_func; P->ae = (VkSpecializationMapEntry){DMSH_VK_SPEC_ALPHA_FUNC, 0, sizeof(uint32_t)};   // the alpha test's function on an F_ALPHA_TEST pixel shader
    P->aspec = (VkSpecializationInfo){1, &P->ae, sizeof P->afunc, &P->afunc};
    for (int i = 0; i < nord; i++) {
        vka_shader *s = sh[order[i]]; if (!s) continue;
        int fs = order[i] == 1, gl = k->gl_depth && order[i] == last_pre && (s->e->flags & DMSH_VK_F_GL_DEPTH);
        uint32_t fu = 0, fsm = 0; if (fs && k->fs_variant == VKA_FS_RETYPE) fout_masks(s, k, &fu, &fsm);
        const int atest = fs && k->alpha_func && k->alpha_func < 8 && !(s->e->flags & DMSH_VK_F_ALPHA_TEST) && (k->fs_variant == DMSH_VK_MOD_BASE || k->fs_variant == DMSH_VK_MOD_DUAL);   // EglantinePS5 (DM_VK_ALPHA_TEST)
        VkShaderModule mod = atest ? vka_shader_atest_module(s, k->fs_variant, k->alpha_func)
                           : order[i] == 0 && (k->vin_u | k->vin_s) ? vka_shader_vin_module(s, k->vin_u, k->vin_s) : order[i] == 2 && k->gs_fx ? vka_shader_gs_module(s)
                           : fs && k->fs_variant == VKA_FS_RETYPE ? (fu | fsm ? vka_shader_fout_module(s, fu, fsm) : vka_shader_module(s, DMSH_VK_MOD_BASE))
                           : vka_shader_module(s, fs ? k->fs_variant : DMSH_VK_MOD_BASE);
        if (!mod && order[i] == 2 && k->gs_fx) mod = vka_shader_module(s, DMSH_VK_MOD_BASE);   // no module with the claim (logged): the shader as it is
        if (!mod) return 0;
        uint32_t n = P->ns++;
        if (lib_keep_cap() > 0)   // (EglantinePS5: the variant the module came from unchanged, else 0)
            P->cid[n] = atest ? mod_cid_atest(s, k->fs_variant, k->alpha_func, mod) : mod_cid(s, order[i] == 0 ? ((k->vin_u | k->vin_s) ? -1 : DMSH_VK_MOD_BASE) : order[i] == 2 && k->gs_fx ? -1
                                 : fs ? (k->fs_variant == VKA_FS_RETYPE ? (fu | fsm ? -1 : DMSH_VK_MOD_BASE) : (int)k->fs_variant) : DMSH_VK_MOD_BASE);
        if (lib_keep_cap() > 0 && order[i] == 2 && k->gs_fx) P->cid[n] = mod_cid_claim(s, mod);   // (EglantinePS5, DM_VK_GEOM_AHEAD)
        P->ss[n] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = (VkShaderStageFlagBits)stage_bit(s->e->stage), .module = mod, .pName = "main",
                                                    .pSpecializationInfo = gl ? &P->spec : fs && P->afunc && (s->e->flags & DMSH_VK_F_ALPHA_TEST) ? &P->aspec : NULL};
    }
    uint32_t nvb = 0, nva = 0, nvd = 0;
    if (k->vin_static) {
        for (uint32_t i = 0; i < 32; i++) if (k->va[i].used) P->va[nva++] = (VkVertexInputAttributeDescription){i, k->va[i].binding, (VkFormat)k->va[i].fmt, k->va[i].offset};
        for (uint32_t i = 0; i < 33; i++) if (k->vb[i].used) {
            P->vb[nvb++] = (VkVertexInputBindingDescription){i, k->vb[i].stride, k->vb[i].divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
            if (k->vb[i].divisor > 1) P->vd[nvd++] = (VkVertexInputBindingDivisorDescription){i, k->vb[i].divisor};
        }
    }
    P->vds = (VkPipelineVertexInputDivisorStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO, .vertexBindingDivisorCount = nvd, .pVertexBindingDivisors = P->vd};
    P->vi = (VkPipelineVertexInputStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nvd ? &P->vds : NULL, .vertexBindingDescriptionCount = nvb, .pVertexBindingDescriptions = P->vb,
                                                   .vertexAttributeDescriptionCount = nva, .pVertexAttributeDescriptions = P->va};
    P->ia = (VkPipelineInputAssemblyStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = (VkPrimitiveTopology)k->topo};
    P->ts = (VkPipelineTessellationStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, .patchControlPoints = k->patch ? k->patch : 3};
    P->vp = (VkPipelineViewportStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};   // one viewport, as nvn_mtl.m draws
    P->rs = (VkPipelineRasterizationStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .depthClampEnable = k->depth_clamp && V.depth_clamp,
        .polygonMode = (VkPolygonMode)k->poly_mode, .lineWidth = 1.0f};
    P->ms = (VkPipelineMultisampleStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = (VkSampleCountFlagBits)(k->samples ? k->samples : 1), .alphaToCoverageEnable = k->a2c};
    P->ds = (VkPipelineDepthStencilStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .maxDepthBounds = 1.0f};
    // Lichii: each only when it differs from Vulkan's default, so the pipelines that do not use it stay as they were
    if (k->sample_mask != (1u << P->ms.rasterizationSamples) - 1) { P->smask = k->sample_mask; P->ms.pSampleMask = &P->smask; }
    const void *rs_next = NULL;
    if (k->cons) { float d = k->dilate / 4.0f; P->cons = (VkPipelineRasterizationConservativeStateCreateInfoEXT){VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT, rs_next, 0,
                   VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT, d < V.cons_max ? d : V.cons_max}; rs_next = &P->cons; }
    if (k->provoking_last) { P->prov = (VkPipelineRasterizationProvokingVertexStateCreateInfoEXT){VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT, rs_next,
                             VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT}; rs_next = &P->prov; }
    P->rs.pNext = rs_next;
    const void *vp_next = NULL;
    if (k->vp_sw[0] | k->vp_sw[1] | k->vp_sw[2] | k->vp_sw[3]) {   // (the key holds each component XOR the identity, as the record)
        P->sw = (VkViewportSwizzleNV){(VkViewportCoordinateSwizzleNV)(k->vp_sw[0] ^ 0), (VkViewportCoordinateSwizzleNV)(k->vp_sw[1] ^ 2), (VkViewportCoordinateSwizzleNV)(k->vp_sw[2] ^ 4), (VkViewportCoordinateSwizzleNV)(k->vp_sw[3] ^ 6)};
        P->vsw = (VkPipelineViewportSwizzleStateCreateInfoNV){VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_SWIZZLE_STATE_CREATE_INFO_NV, vp_next, 0, 1, &P->sw}; vp_next = &P->vsw;
    }
    if (k->excl) { P->excl = (VkPipelineViewportExclusiveScissorStateCreateInfoNV){VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_EXCLUSIVE_SCISSOR_STATE_CREATE_INFO_NV, vp_next, 1, NULL}; vp_next = &P->excl; }
    P->vp.pNext = vp_next;
    for (int i = 0; i < k->ncolor; i++)
        P->cb[i] = (VkPipelineColorBlendAttachmentState){k->att[i].en, (VkBlendFactor)k->att[i].src, (VkBlendFactor)k->att[i].dst, (VkBlendOp)k->att[i].op,
                                                          (VkBlendFactor)k->att[i].srca, (VkBlendFactor)k->att[i].dsta, (VkBlendOp)k->att[i].opa, k->att[i].mask};
    P->bs = (VkPipelineColorBlendStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .logicOpEnable = k->logic_en, .logicOp = (VkLogicOp)k->logic_op, .attachmentCount = k->ncolor, .pAttachments = P->cb};
    static const VkDynamicState base[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BOUNDS};
    uint32_t nd = 0;
    for (size_t i = 0; i < sizeof base / sizeof *base; i++)   // (a mesh pipeline may not name the primitive topology or restart: it has no input assembly)
        if (!mesh || (base[i] != VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY && base[i] != VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE)) P->dyn[nd++] = base[i];
    if (!k->vin_static && !mesh) P->dyn[nd++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
    if (k->excl) P->dyn[nd++] = VK_DYNAMIC_STATE_EXCLUSIVE_SCISSOR_NV;
    P->dy = (VkPipelineDynamicStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = nd, .pDynamicStates = P->dyn};
    for (int i = 0; i < k->ncolor; i++) P->cf[i] = (VkFormat)k->cfmt[i];
    P->ri = (VkPipelineRenderingCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor, .pColorAttachmentFormats = P->cf,
                                            .depthAttachmentFormat = (VkFormat)k->dfmt, .stencilAttachmentFormat = (VkFormat)k->sfmt};
    P->tess = !mesh && (sh[3] || sh[4]); P->mesh = mesh;
    P->vrs = k->vrs;   // (the pass's attachment rate replaces the pipeline's 1x1; the primitive's is not written by the translated shaders)
    if (k->vrs) { P->fsr = (VkPipelineFragmentShadingRateStateCreateInfoKHR){VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR, NULL, {1, 1},
                  {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR, VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR}}; P->ri.pNext = &P->fsr; }
    P->ci = (VkGraphicsPipelineCreateInfo){VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &P->ri, .stageCount = P->ns, .pStages = P->ss, .pVertexInputState = mesh ? NULL : &P->vi,
        .pInputAssemblyState = mesh ? NULL : &P->ia,
        .pTessellationState = P->tess ? &P->ts : NULL, .pViewportState = &P->vp, .pRasterizationState = &P->rs, .pMultisampleState = &P->ms, .pDepthStencilState = &P->ds, .pColorBlendState = &P->bs,
        .pDynamicState = &P->dy, .layout = lay->layout, .flags = k->vrs ? VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR : 0};
    P->set0 = lay->set0;
    P->pre_layout = lay->pre_layout ? lay->pre_layout : lay->layout; P->fs_layout = lay->fs_layout ? lay->fs_layout : lay->layout;   // (Lichii: the stage libraries' own, layout_slow)
    return 1;
}
static const char *stage_name(VkShaderStageFlagBits b) { return b == VK_SHADER_STAGE_VERTEX_BIT ? "vertex" : b == VK_SHADER_STAGE_FRAGMENT_BIT ? "fragment" : b == VK_SHADER_STAGE_GEOMETRY_BIT ? "geometry"
                                                              : b == VK_SHADER_STAGE_TASK_BIT_EXT ? "task" : b == VK_SHADER_STAGE_MESH_BIT_EXT ? "mesh" : "tessellation"; }
// Pipelines being made now (whole pipelines, any thread): the watchdog's dump names them (vka_pso_wait_dump), so a stop inside the driver's compiler says which shaders
// (a frame-pointer backtrace ends in the stripped driver). Slots are claimed with a compare-and-swap; a build that finds none full is simply not listed
enum { NBUILD = 64 };   // (Lichii: room for the threads that make pipelines ahead, so vka_pso_park sees every build)
static struct { _Atomic pid_t tid; _Atomic uint64_t t0, vs, fs; const char *_Atomic what; } g_build[NBUILD];
static void vka_pso_wait_dump(void) {
    uint64_t t = now_ns(); int n = 0;
    for (int i = 0; i < NBUILD; i++) { pid_t id = atomic_load(&g_build[i].tid); if (!id) continue; n++;
        VLOG("%s being made by thread %d for %.1f s: shaders %016llx %016llx", atomic_load(&g_build[i].what), (int)id, (t - atomic_load(&g_build[i].t0)) / 1e9,
                (unsigned long long)atomic_load(&g_build[i].vs), (unsigned long long)atomic_load(&g_build[i].fs)); }
    if (!n) VLOG("no pipeline being made");
}
void crash_set_wait_dump(void (*fn)(void));
static void build_reg(void) { crash_set_wait_dump(vka_pso_wait_dump); }
static int build_begin(const char *what, uint64_t vs, uint64_t fs) {
    static pthread_once_t o = PTHREAD_ONCE_INIT; pthread_once(&o, build_reg);
    for (int i = 0; i < NBUILD; i++) { pid_t z = 0; if (atomic_compare_exchange_strong(&g_build[i].tid, &z, -1)) {
        atomic_store(&g_build[i].what, what); atomic_store(&g_build[i].vs, vs); atomic_store(&g_build[i].fs, fs); atomic_store(&g_build[i].t0, now_ns()); atomic_store(&g_build[i].tid, gettid()); return i; } }
    return -1;
}
static void build_end(int i) { if (i >= 0) atomic_store(&g_build[i].tid, 0); }
// Lichii: the emulator shuts down and the device goes away after this. The prewarm and optimizer threads stop between pipelines (as for mtl_drain, but
// the game submits no more, so for good); the builds in progress are waited for (bounded), then the cache and the prewarm list are saved a last time, and the saver
// thread never saves again. 1: no build was in progress at the end
int vka_pso_park(uint64_t timeout_ns) {
    vka_pso_pause(1);
    uint64_t t0 = now_ns(); int busy;
    for (;;) {
        busy = 0; for (int i = 0; i < NBUILD; i++) busy += atomic_load(&g_build[i].tid) != 0;
        if (!busy || now_ns() - t0 >= timeout_ns) break;
        usleep(1000);
    }
    if (busy) vka_pso_wait_dump();
    pthread_mutex_lock(&g_save_mu); if (pc_now() && !g_pc_parked) save_park(); g_pc_parked = 1; pthread_mutex_unlock(&g_save_mu);
    return !busy;
}
// The whole pipeline (optimized), with creation feedback (core in 1.3) for the line of a slow one: whether the pipeline cache had it and each stage's share. how: NULL = on the
// frame path (counted as the frame's), else where it was made (" in the background", " (prewarm)"). pc: g_pc, or bg_cache() for the optimizer and asynchronous threads
static VkPipeline full_pipeline(pstate *P, vka_shader *const sh[VKA_NSTAGE], const char *how, VkPipelineCache pc) {
    VkPipelineCreationFeedback fb_all = {0}, fb_st[5]; memset(fb_st, 0, sizeof fb_st);
    VkPipelineCreationFeedbackCreateInfo fbi = {VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pNext = P->ci.pNext, .pPipelineCreationFeedback = &fb_all,
                                                .pipelineStageCreationFeedbackCount = P->ns, .pPipelineStageCreationFeedbacks = fb_st};
    P->ci.pNext = &fbi;
    uint64_t t0 = now_ns();
    VkPipeline p = VK_NULL_HANDLE;
    const vka_shader *pre0 = P->mesh ? sh[7] : sh[0];
    int bslot = build_begin("whole graphics pipeline", pre0 ? pre0->key : 0, sh[1] ? sh[1]->key : 0);
    VkResult r = vk.vkCreateGraphicsPipelines(V.dev, pc, 1, &P->ci, NULL, &p);
    build_end(bslot);
    P->ci.pNext = fbi.pNext;
    uint64_t dns = now_ns() - t0; double ms_ = dns / 1e6;
    pso_lock();
    if (r) { p = VK_NULL_HANDLE; g_nfail++; } else { g_ngfx++; g_made++; if (!how) g_frame_made++; }
    g_create_ms += ms_; if (!how) { g_create_ns += dns; pso_frame_note(dns); }   // made in the background or by prewarm: not the frame's time
    pthread_mutex_unlock(&g_mu);
    const vka_shader *pre = P->mesh ? sh[7] : sh[0];   // the vertex shader, or a mesh pipeline's mesh shader
    if (r) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VRED("graphics pipeline (%s %016llx fragment %016llx, %u colour targets, topology %u): %d; its draws are skipped", P->mesh ? "mesh" : "vertex",
                                                                         pre ? (unsigned long long)pre->key : 0ull, sh[1] ? (unsigned long long)sh[1]->key : 0ull, P->ri.colorAttachmentCount, P->mesh ? 0u : P->ia.topology, r); }
    else if (P->mesh) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32) VLOG("mesh pipeline: task %016llx mesh %016llx fragment %016llx, %.1f ms%s", sh[6] ? (unsigned long long)sh[6]->key : 0ull,
                                                                                      (unsigned long long)sh[7]->key, sh[1] ? (unsigned long long)sh[1]->key : 0ull, ms_, how ? how : ""); }
    else if (ms_ > 50) {
        static _Atomic int n;
        if (atomic_fetch_add(&n, 1) < 200) {
            char st[160]; size_t o = 0; st[0] = 0;
            for (uint32_t i = 0; i < P->ns && o < sizeof st; i++)
                o += (size_t)snprintf(st + o, sizeof st - o, "%s%s %.0f ms%s", i ? ", " : "", stage_name(P->ss[i].stage), (fb_st[i].flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) ? fb_st[i].duration / 1e6 : -1.0,
                                      (fb_st[i].flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) ? " (cached)" : "");
            VLOG("graphics pipeline (%s %016llx fragment %016llx) took %.0f ms%s (pipeline cache %s; %s)", P->mesh ? "mesh" : "vertex", pre ? (unsigned long long)pre->key : 0ull, sh[1] ? (unsigned long long)sh[1]->key : 0ull, ms_, how ? how : "",
                 !(fb_all.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) ? "?" : (fb_all.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) ? "hit" : "miss", st[0] ? st : "no stage times");
        }
    }
    return p;
}


// ---------- Graphics pipeline libraries (VK_EXT_graphics_pipeline_library, V.gpl) ----------
// Making a pipeline the cache lacks took 60-160 ms on the Adreno 840's own driver (500 ms at the phone's 1 GHz thermal cap), on the replay thread in the middle of a frame:
// the frame's GPU work waited for the rest of its recording, and the game's frame-rate controller, which times frame start to GPU end, dropped to 20 fps for a moment.
// With libraries the pipeline is linked without optimization from four parts, each kept by its own key: vertex input, the pre-rasterization shaders, the fragment shader
// and the fragment output. Parts recur far more than whole pipelines (a fragment shader with many vertex shaders, the same targets and blending), so a miss usually compiles
// one stage, or none. The optimized whole pipeline is then made on a background thread (into the pipeline cache) and takes the linked one's place in the map; draws recorded
// before that keep the linked one, which stays alive with the process like every pipeline here.
// Found 2026-11-03 (stutter-agent cold2gpl / cold3gpl / gpl-2335 logs): Qualcomm's Adreno 840 driver (build 718a07726a) refused EVERY pre-rasterization library with
// VK_ERROR_UNKNOWN (-13), 0 made in any run: no pipeline was ever linked, each miss paid a vertex-input library, a refused library and then the whole pipeline on the frame
// path (cold3gpl 70 ms a pipeline against 59 without GPL). The first refusal now runs a probe (pre_probe): the same library made with one thing changed at a time, each
// result logged; a change that makes it is adopted for the run (g_pre_adapt), and with none, GPL turns itself off after DM_VK_GPL_GIVEUP refusals (default 3) with no
// pre-rasterization library made, so a miss costs the whole pipeline only
enum { L_VI, L_PRE, L_FS, L_FO, L_PREFS, NLIB };
typedef struct { uint8_t topo; uint32_t vin_static; uint8_t va[sizeof(((vka_gkey *)0)->va)], vb[sizeof(((vka_gkey *)0)->vb)]; } vikey;
typedef struct { VkShaderModule mod[4]; VkShaderStageFlagBits stage[4]; uint32_t pin[4]; uint8_t gl[4]; VkPipelineLayout layout; uint8_t depth_clamp, poly_mode, tess, vin_static, patch, cons, dilate, provoking_last, vp_sw[4]; } prekey;
typedef struct { VkShaderModule mod; uint32_t pin, afunc; VkPipelineLayout layout; uint8_t samples, a2c, vin_static; uint16_t sample_mask; } fskey;
typedef struct { uint32_t cfmt[8], dfmt, sfmt; uint8_t ncolor, samples, a2c, logic_en, logic_op, vin_static, att[8][8]; uint16_t sample_mask; } fokey;
typedef struct { prekey pre; fskey fs; } prefskey;
static kmap g_lib[NLIB] = {{.klen = sizeof(vikey)}, {.klen = sizeof(prekey)}, {.klen = sizeof(fskey)}, {.klen = sizeof(fokey)}, {.klen = sizeof(prefskey)}};
static uint64_t g_nlib[NLIB], g_nlinked, g_nopt; static double g_lib_ms, g_link_ms;
static const char *const g_lib_name[NLIB] = {"vertex input", "pre-rasterization", "fragment shader", "fragment output", "pre-rasterization + fragment shader"};
enum { A_NOCACHE = 1, A_RETAIN = 2, A_NORI = 4, A_COMBINED = 8 };
static unsigned g_pre_adapt; static int g_pre_probed, g_pre_refused; static _Atomic int g_gpl_off;
static int gpl_on(void) { return V.gpl && !atomic_load(&g_gpl_off); }
// Lichii (gfx_make)
#define LIB_BUSY ((void *)(uintptr_t)2)   // a library's map entry while a thread makes it (lib_make)
static pthread_cond_t g_lib_cv = PTHREAD_COND_INITIALIZER;
static _Thread_local int t_ahead;   // gpl_link makes only these libraries (1 pre-rasterization, 2 fragment shader) and links nothing (lib_ahead_main)
static _Thread_local int t_lib_peek;            // lib_make answers from the map only: a library not made yet is not made here (the link fails)
static _Thread_local int t_lib_owned;           // EglantinePS5 (DM_VK_LIB_PAR): lib_make's key is in the map as LIB_BUSY already, put there for this thread: it makes it
static _Thread_local const char *t_how = "";    // appended to the build lines of this thread (" (asynchronous)")
static _Thread_local uint64_t t_lib_vs, t_lib_fs;   // Lichii: the shaders of the pipeline gpl_link makes parts of, for vka_pso_wait_dump
static _Atomic uint64_t g_async_made, g_async_ns, g_async_skips;   // made asynchronously, their time, the draws skipped meanwhile
static _Atomic uint64_t g_async_claimed;   // pipelines the frame path took back from the asynchronous threads or waited for (async_claim)
// Lichii: libraries the ahead threads made (and let go of), and the ones other threads compiled (over 20 ms: not a cache hit)
static _Atomic uint64_t g_lib_ahead_made, g_lib_slow;
void vka_lib_counts(uint64_t *compiled, uint64_t *ahead) { *compiled = atomic_load(&g_lib_slow); *ahead = atomic_load(&g_lib_ahead_made); }
// EglantinePS5 (the hitch report's "pipelines:" line, vka_pso_hitch_line), cumulative: the cache-only tries on the frame path (_F) and on the probe threads (_B), their
// count, time, and those over 20 ms; the frame path's handoffs to the probe threads (DM_VK_PSO_PROBE_BG), answered within the wait or left (draws skipped meanwhile), and
// its time waiting; the libraries made outside the ahead threads, their time, how many the pipeline cache had (creation feedback: one made ahead hits), and the frame
// path's share of them (t_frame)
enum { PC_PROBE_F, PC_PROBE_F_NS, PC_PROBE_F_SLOW, PC_PROBE_F_SLOW_NS, PC_PROBE_B, PC_PROBE_B_NS, PC_PROBE_B_SLOW, PC_PROBE_B_SLOW_NS,
       PC_HAND, PC_HAND_OK, PC_HAND_LATE, PC_HAND_NS, PC_LIB, PC_LIB_NS, PC_LIB_HIT, PC_LIB_F, PC_LIB_F_NS,
       PC_LAHEAD_KEPT, PC_LAHEAD_USED, PC_LAHEAD_USED_F, PC_LIB_WAIT, PC_LIB_WAIT_NS, PC_LIB_PAR, PC_LIB_PAR_NS,
       PC_LAHEAD_KEPT_D, PC_LAHEAD_USED_D, PC_LIB_F_HANDLE, PC_LIB_F_NOSH, PC_LIB_F_STATE, PC_LIB_F_OFF, PC_LIB_F_PART,
       PC_OPT_HELD, PC_OPT_HELD_NS, PC_N };   // (the last two: DM_VK_OPT_YIELD_MS)
// EglantinePS5 (DM_VK_GEOM_AHEAD, vka_lib_ahead_geom): t_geom 1 while such a job makes its library (2: made and kept), its SPIR-V words; what was kept and used so far, the words of
// the ones not used yet; and the pipelines linked ahead
static _Thread_local int t_link_ahead;   // 1: this thread's link is made ahead (link_take); 2: made and kept
static _Thread_local int t_geom; static _Thread_local uint32_t t_geom_words;
static _Atomic uint64_t g_geom_c[6];   // libraries kept, used; links kept, used; words of the kept unused ones; pipelines not optimized again
static kmap g_geom_w = {.klen = sizeof(VkPipeline)};   // a kept library's words (under g_mu)
static kmap g_lahead = {.klen = sizeof(VkPipeline)};   // (DM_VK_LIB_AHEAD_KEEP) the kept ahead libraries: 1, 2 once a link used it (under g_mu)
static _Atomic uint64_t g_pcc[PC_N];
static void pc_add(int k, uint64_t v) { atomic_fetch_add_explicit(&g_pcc[k], v, memory_order_relaxed); }
static _Thread_local int t_frame;   // gpl_link runs for the frame path (gfx_make MK_FRAME)
// EglantinePS5 (guest-reads): two switches for the one compile a cold course load still makes on the frame path, the pre-rasterization library of a very large
// vertex shader at the run's first draw of it, a draw that may not be skipped (bench-pc-3p at 128.66 s: 023f0b582b7902c3, ~215k SPIR-V words, 701.7 ms; its
// translation and library together take longer than the frame has before that draw, so no order of the workers' jobs makes it in time). Both off by default:
//   DM_VK_LIB_FAST_WORDS=N (live, default 0): the frame path makes the pre-rasterization library of a vertex shader of N SPIR-V words or more with
//     VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT (the driver's shorter compile; the optimized whole pipeline replaces the linked one as always, opt_main). The
//     library stays in the map for the run's later links of that shader in that state. Not measured on the console.
//   DM_VK_ASYNC_BIG_WORDS=N (live, default 0): a draw whose vertex shader has N words or more is skipped while its pipeline is made on the asynchronous threads even
//     when its targets were not drawn in the frames before (wait): what it draws is missing for the ~1 s of that compile, and for good if the game draws it once.
static _Thread_local int t_lib_fast;
static uint32_t sh_words(const vka_shader *s) {
    if (!s || !s->lib || !s->e) return 0;
    const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE);
    return m ? m->size / 4 : 0;
}
static int big_vs(int fast, vka_shader *const sh[VKA_NSTAGE]) {
    const int n = fast ? VKA_ENV("DM_VK_LIB_FAST_WORDS", 100000) : VKA_ENV("DM_VK_ASYNC_BIG_WORDS", 0);
    return n > 0 && sh[0] && sh_words(sh[0]) >= (uint32_t)n;
}
// EglantinePS5 (DM_VK_LIB_AHEAD_KEEP): a stage library the frame path is about to compile, against the map: counted as a module named by handle (one rewritten for the
// draw, or the switch turned on late), no library of its shader content at all (not made ahead yet, or made from another translation), or libraries of that content
// in another state; the first DM_VK_LIB_WHY (live, default 48) of them logged with the fields in which the nearest one differs
// The fields of the stage libraries' keys by name (lib_why, lh_line)
static const struct { const char *name; size_t lo, hi; } FP[] = {
    {"modules", offsetof(prekey, mod), offsetof(prekey, stage)}, {"stages", offsetof(prekey, stage), offsetof(prekey, pin)}, {"subgroup pins", offsetof(prekey, pin), offsetof(prekey, gl)},
    {"GL depth constant", offsetof(prekey, gl), offsetof(prekey, layout)}, {"layout", offsetof(prekey, layout), offsetof(prekey, depth_clamp)},
    {"depth clamp", offsetof(prekey, depth_clamp), offsetof(prekey, poly_mode)}, {"polygon mode", offsetof(prekey, poly_mode), offsetof(prekey, tess)},
    {"tessellation", offsetof(prekey, tess), offsetof(prekey, vin_static)}, {"static vertex input", offsetof(prekey, vin_static), offsetof(prekey, patch)},
    {"patch", offsetof(prekey, patch), offsetof(prekey, cons)}, {"conservative raster", offsetof(prekey, cons), offsetof(prekey, provoking_last)},
    {"provoking vertex", offsetof(prekey, provoking_last), offsetof(prekey, vp_sw)}, {"viewport swizzle", offsetof(prekey, vp_sw), sizeof(prekey)}};
static const struct { const char *name; size_t lo, hi; } FF[] = {
    {"module", offsetof(fskey, mod), offsetof(fskey, pin)}, {"subgroup pin", offsetof(fskey, pin), offsetof(fskey, afunc)}, {"alpha function", offsetof(fskey, afunc), offsetof(fskey, layout)},
    {"layout", offsetof(fskey, layout), offsetof(fskey, samples)}, {"samples", offsetof(fskey, samples), offsetof(fskey, a2c)}, {"alpha to coverage", offsetof(fskey, a2c), offsetof(fskey, vin_static)},
    {"static vertex input", offsetof(fskey, vin_static), offsetof(fskey, sample_mask)}, {"sample mask", offsetof(fskey, sample_mask), sizeof(fskey)}};
static _Thread_local char t_why[360];   // (EglantinePS5) lib_why's line for the compile that follows, written with its time (lib_why_log)
static void lib_why(int kind, const void *key) {
    t_why[0] = 0;
    const int pre = kind == L_PRE; const size_t nf = pre ? sizeof FP / sizeof *FP : sizeof FF / sizeof *FF;
    const uint64_t m0 = pre ? (uint64_t)(uintptr_t)((const prekey *)key)->mod[0] : (uint64_t)(uintptr_t)((const fskey *)key)->mod;
    if (!(m0 >> 63)) {   // (a rewritten module: no content name, never made ahead)
        pc_add(PC_LIB_F_HANDLE, 1);
        snprintf(t_why, sizeof t_why, "%s library compiled on the frame path: its module rewritten for the draw (vertex %016llx fragment %016llx)", g_lib_name[kind],
                 (unsigned long long)t_lib_vs, (unsigned long long)t_lib_fs);
        return;
    }
    int same = 0, best = -1; unsigned bestmask = 0, bestmods = 0;
    pso_lock();
    const kmap *m = &g_lib[kind];
    for (size_t i = 0; i < m->cap; i++) {
        const uint8_t *ek = m->e[i].key; if (!ek || !memcmp(ek, key, pre ? sizeof(prekey) : sizeof(fskey))) continue;   // (its own entry, put busy just now)
        const uint64_t e0 = pre ? (uint64_t)(uintptr_t)((const prekey *)ek)->mod[0] : (uint64_t)(uintptr_t)((const fskey *)ek)->mod;
        if (e0 != m0) continue;
        same++; int nd = 0; unsigned mask = 0;
        for (size_t f = 0; f < nf; f++) { const size_t lo = pre ? FP[f].lo : FF[f].lo, hi = pre ? FP[f].hi : FF[f].hi;
                                          if (memcmp(ek + lo, (const uint8_t *)key + lo, hi - lo)) { nd++; mask |= 1u << f; } }
        if (best < 0 || nd < best) { best = nd; bestmask = mask; bestmods = 0;   // (EglantinePS5: which stages' modules: 1 the vertex shader's, 2 the next one's, ..)
                                     if (pre) for (int s = 0; s < 4; s++) bestmods |= (unsigned)(((const prekey *)ek)->mod[s] != ((const prekey *)key)->mod[s]) << s; }
    }
    pthread_mutex_unlock(&g_mu);
    pc_add(same ? PC_LIB_F_STATE : PC_LIB_F_NOSH, 1);
    // (EglantinePS5, cold-pso2: the line is written by lib_make after the compile, with its time: the first DM_VK_LIB_WHY of a run, and every one over
    // DM_VK_LIB_WHY_MS (live, default 20). bench-n-1p's 48 were all spent in the boot's first 64 s, and its course-load frame's 7 (709.8 ms) said nothing)
    char d[300] = ""; size_t q = 0;
    for (size_t f = 0; f < nf && q < sizeof d; f++) if (bestmask >> f & 1) q += (size_t)snprintf(d + q, sizeof d - q, "%s%s", q ? ", " : "", pre ? FP[f].name : FF[f].name);
    if (bestmods && q < sizeof d) snprintf(d + q, sizeof d - q, " (modules of the stages %#x)", bestmods);
    if (!same) snprintf(t_why, sizeof t_why, "%s library compiled on the frame path: no library of this shader's content in the map (vertex %016llx fragment %016llx; not made ahead yet, or from another translation)",
                        g_lib_name[kind], (unsigned long long)t_lib_vs, (unsigned long long)t_lib_fs);
    else snprintf(t_why, sizeof t_why, "%s library compiled on the frame path: %d of this shader's content in the map, the nearest differs in %s (vertex %016llx fragment %016llx)", g_lib_name[kind], same,
                  d[0] ? d : "nothing (being replaced?)", (unsigned long long)t_lib_vs, (unsigned long long)t_lib_fs);
}
// EglantinePS5 (DM_VK_LIB_TRACE_MS, live; default 5, 0 = off): a stage library the frame path compiled or waited for that long gets a line of its own with what the
// background threads did for the same shader before: the look-ahead (when its library was queued and begun, how long it took and on how much CPU, or how many were
// before it when the draw came first) and the speculative thread (how long before, and in which fields of the key and by how many SPIR-V words its library differs:
// then neither the map nor the pipeline cache can serve the draw). They are noted in a ring, newest last. Superstars' board start (stars387, 310.9 s) waited 265 ms
// for 26 libraries and compiled one for 124 ms, and nothing said which of these it was
enum { LH_N = 8192, LH_SPEC = 1, LH_DRAW = 2, LH_LEFT = 3 };
typedef struct { uint64_t skey, tq, t0, t1, cpu, vin; union { prekey pre; fskey fs; } k; uint32_t words, ahead; uint8_t kind, what, hit; } lh_rec;   // tq: queued; ahead: LH_LEFT's libraries before it
static lh_rec g_lh[LH_N]; static uint32_t g_lh_n; static pthread_mutex_t g_lh_mu = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local uint32_t t_lib_words[2]; static _Thread_local uint64_t t_lib_vin; static _Thread_local uint64_t t_lib_tq;   // the link's vertex and pixel shaders' SPIR-V words (gpl_link); when the look-ahead queued the library being made
static int lh_ms(void) { return VKA_ENV("DM_VK_LIB_TRACE_MS", 5); }
static uint64_t cpu_ns(void) { struct timespec c; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c); return (uint64_t)c.tv_sec * 1000000000ull + (uint64_t)c.tv_nsec; }
static void lh_add(const lh_rec *r) { pthread_mutex_lock(&g_lh_mu); g_lh[g_lh_n++ % LH_N] = *r; pthread_mutex_unlock(&g_lh_mu); }
static void lh_made(int kind, const void *key, uint64_t t0, uint64_t cpu, int hit) {   // (a background thread made one)
    if ((kind != L_PRE && kind != L_FS) || lh_ms() <= 0) return;
    lh_rec r; memset(&r, 0, sizeof r);
    r.skey = kind == L_PRE ? t_lib_vs : t_lib_fs; r.kind = (uint8_t)kind; r.what = t_ahead_draw ? LH_DRAW : LH_SPEC; r.tq = t_ahead_draw ? t_lib_tq : 0; r.t0 = t0; r.t1 = now_ns(); r.cpu = cpu;
    r.vin = kind == L_PRE ? t_lib_vin : 0; r.hit = (uint8_t)hit; r.words = t_lib_words[kind == L_FS]; memcpy(&r.k, key, kind == L_PRE ? sizeof(prekey) : sizeof(fskey));
    lh_add(&r);
}
void vka_lib_queued(uint64_t t) { t_lib_tq = t; }
void vka_lib_left(uint64_t skey, int pixel, uint64_t tq, uint32_t ahead) {   // (nvn_recompile_ahead.inc sa_unlib: a library no worker had begun, out of the queue)
    if (lh_ms() <= 0) return;
    lh_rec r; memset(&r, 0, sizeof r); r.skey = skey; r.kind = pixel ? L_FS : L_PRE; r.what = LH_LEFT; r.tq = tq; r.t1 = now_ns(); r.ahead = ahead; lh_add(&r);
}
// The frame path compiled (cpu, hit) or waited for (waited) the library of key from t0 on, ns long
static void lh_line(int kind, const void *key, int waited, uint64_t t0, uint64_t ns, uint64_t cpu, int hit) {
    const int ms = lh_ms(); if ((kind != L_PRE && kind != L_FS) || ms <= 0 || ns < (uint64_t)ms * 1000000ull) return;
    static _Atomic uint64_t turn[2]; if (!vka_log_turn(turn, 128, 32)) return;
    const uint64_t skey = kind == L_PRE ? t_lib_vs : t_lib_fs; const uint32_t words = t_lib_words[kind == L_FS]; lh_rec sp, dr; int hs = 0, hd = 0;
    pthread_mutex_lock(&g_lh_mu);
    for (uint32_t i = 0; i < LH_N && i < g_lh_n && !(hs && hd); i++) {
        const lh_rec *r = &g_lh[(g_lh_n - 1 - i) % LH_N]; if (r->skey != skey || r->kind != kind) continue;
        if (r->what == LH_SPEC ? !hs : !hd) { if (r->what == LH_SPEC) { sp = *r; hs = 1; } else { dr = *r; hd = 1; } }
    }
    pthread_mutex_unlock(&g_lh_mu);
#define BEFORE(t) (((double)t0 - (double)(t)) / 1e6)
    char how[96], a[260] = "none", b[400] = "none";
    if (waited) snprintf(how, sizeof how, "waited for"); else snprintf(how, sizeof how, "compiled (%.1f ms of CPU, pipeline cache %s)", cpu / 1e6, hit ? "hit" : "miss");
    if (hd && dr.what == LH_LEFT) snprintf(a, sizeof a, "not begun when a draw took the shader %.1f ms before, queued %.1f ms before, %u libraries before it", BEFORE(dr.t1), BEFORE(dr.tq), dr.ahead);
    else if (hd) snprintf(a, sizeof a, "queued %.1f ms before, begun %.1f ms before, took %.1f ms (%.1f of CPU, pipeline cache %s)", dr.tq ? BEFORE(dr.tq) : 0.0, BEFORE(dr.t0), (dr.t1 - dr.t0) / 1e6, dr.cpu / 1e6,
                          dr.hit ? "hit" : "miss");
    if (hs) {
        char d[240] = ""; size_t q = 0; const int pre = kind == L_PRE; const size_t nf = pre ? sizeof FP / sizeof *FP : sizeof FF / sizeof *FF;
        for (size_t f = 0; f < nf && q < sizeof d; f++) { const size_t lo = pre ? FP[f].lo : FF[f].lo, hi = pre ? FP[f].hi : FF[f].hi;
            if (memcmp((const uint8_t *)&sp.k + lo, (const uint8_t *)key + lo, hi - lo)) q += (size_t)snprintf(d + q, sizeof d - q, "%s%s", q ? ", " : "", pre ? FP[f].name : FF[f].name); }
        snprintf(b, sizeof b, "done %.1f ms before in %.1f ms (%.1f of CPU, pipeline cache %s), %u SPIR-V words, differs in %s", BEFORE(sp.t1), (sp.t1 - sp.t0) / 1e6, sp.cpu / 1e6, sp.hit ? "hit" : "miss", sp.words,
                 d[0] ? d : "nothing");
        const size_t bl = strlen(b);
        if (kind == L_PRE && sp.vin != t_lib_vin && bl < sizeof b)   // (2 bits a location, DMSH_VK_TYPE_*: a translation of its own for each)
            snprintf(b + bl, sizeof b - bl, "; translated for other vertex input types (%#llx, the draw's %#llx)", (unsigned long long)sp.vin, (unsigned long long)t_lib_vin);
    }
#undef BEFORE
    VLOG("slow stage library on the frame path (DM_VK_LIB_TRACE_MS): %s of %016llx (%u SPIR-V words) %s for %.1f ms; the look-ahead's: %s; the speculative one: %s", g_lib_name[kind], (unsigned long long)skey, words, how,
         ns / 1e6, a, b);
}
static void lib_why_log(double ms) {
    if (!t_why[0]) return;
    static _Atomic int nlog; const int lim = VKA_ENV("DM_VK_LIB_WHY", 48), slow = VKA_ENV("DM_VK_LIB_WHY_MS", 20);
    const int n = atomic_fetch_add(&nlog, 1);
    if (n < lim || (slow > 0 && ms >= slow)) VLOG("%s, %.1f ms", t_why, ms);
    t_why[0] = 0;
}
// EglantinePS5 (DM_VK_BOOST): the thread making a library whose map entry is LIB_BUSY, so a thread that waits for it raises it meanwhile (vka_boost: the ahead
// threads run at the lowest priority). Under g_mu; a full table names no one (that wait is only not raised)
enum { NLOWN = 64 };
static struct { uint64_t h; int kind, tid; } g_lown[NLOWN];
static void lown_set(int kind, uint64_t h, int tid) {
    int f = -1;
    for (int i = 0; i < NLOWN; i++) { if (g_lown[i].tid && g_lown[i].kind == kind && g_lown[i].h == h) { g_lown[i].tid = tid; return; } if (!g_lown[i].tid && f < 0) f = i; }
    if (f >= 0) { g_lown[f].h = h; g_lown[f].kind = kind; g_lown[f].tid = tid; }
}
static int lown_get(int kind, uint64_t h) { for (int i = 0; i < NLOWN; i++) if (g_lown[i].tid && g_lown[i].kind == kind && g_lown[i].h == h) return g_lown[i].tid; return 0; }
static void lown_clear(int kind, uint64_t h) { for (int i = 0; i < NLOWN; i++) if (g_lown[i].tid && g_lown[i].kind == kind && g_lown[i].h == h) g_lown[i].tid = 0; }
#include "vka_lib_flight.h"   // (EglantinePS5, DM_VK_LIB_FLIGHT)
#define FB_HIT(f) (((f).flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) && ((f).flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT))
static _Atomic int g_lib_making;   // EglantinePS5 (DM_VK_OPT_YIELD_MS): libraries of the map being compiled now, by any thread
static VkPipeline lib_make(int kind, const void *key, size_t klen, VkGraphicsPipelineCreateInfo *ci, VkGraphicsPipelineLibraryFlagsEXT part, int *refused) {
    uint64_t h = fnv(key, klen, 1469598103934665603ull);
    // Lichii: a library being made by another thread (LIB_BUSY: the libraries made ahead, lib_ahead_main) is waited for, not made twice; one that is
    // not there yet is made by this thread, so a frame-path miss takes it before the ahead threads reach it
    pso_lock(); void *hit = km_get(&g_lib[kind], key, h);
    int keep = 0;   // EglantinePS5 (DM_VK_LIB_AHEAD_KEEP): made ahead into the map, kept
    if (t_ahead) {
        const int cap = lib_keep_cap();
        keep = !hit && cap > 0 && (t_ahead_draw ? atomic_load(&g_lib_kept_draw) < cap : (t_ahead_keep || VKA_ENV("DM_VK_LIB_AHEAD_KEEP_SPEC", 0) > 0) && atomic_load(&g_lib_kept) < cap);
        if (keep) { km_put(&g_lib[kind], key, h, LIB_BUSY); lown_set(kind, h, (int)gettid()); }
    }
    if (t_ahead && !keep) {   // (only for the driver's caches: made outside the map and destroyed, unless the map has it)
        if (!hit) lf_begin(kind, h);
        pthread_mutex_unlock(&g_mu); if (hit) return VK_NULL_HANDLE;
        int shp = kind == L_PRE || kind == L_PREFS;   // (the same create info as below: the frame path's later make must hit the caches)
        VkGraphicsPipelineLibraryCreateInfoEXT li = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .pNext = shp && (g_pre_adapt & A_NORI) ? NULL : ci->pNext, .flags = part};
        VkGraphicsPipelineCreateInfo c = *ci; c.pNext = &li;
        c.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | (g_pre_adapt & A_RETAIN ? VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT : 0);
        int bs = build_begin(g_lib_name[kind], t_lib_vs, t_lib_fs);
        VkPipelineCreationFeedback fb = {0};   // (EglantinePS5, lh_made: whether the pipeline cache had it)
        VkPipelineCreationFeedbackCreateInfo fbi = {VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pNext = li.pNext, .pPipelineCreationFeedback = &fb};
        li.pNext = &fbi;
        const uint64_t t0 = now_ns(), c0 = cpu_ns();
        VkPipeline p = VK_NULL_HANDLE; VkResult r = vk.vkCreateGraphicsPipelines(V.dev, shp && (g_pre_adapt & A_NOCACHE) ? VK_NULL_HANDLE : pc_now(), 1, &c, NULL, &p);
        build_end(bs); if (!r) lh_made(kind, key, t0, cpu_ns() - c0, FB_HIT(fb));
        lf_end(kind, h); if (!r && p) { vk.vkDestroyPipeline(V.dev, p, NULL); atomic_fetch_add(&g_lib_ahead_made, 1); }
        return VK_NULL_HANDLE;
    }
    if (!keep && !t_lib_owned) {
        uint64_t tw = 0; int otid = 0, tok = 0;
        while (hit == LIB_BUSY && !t_lib_peek && !t_ahead) {
            if (!tw) { if (t_frame) vka_stall_note(); tw = now_ns(); otid = lf_maker(kind, h); tok = vka_boost(otid); }   // (EglantinePS5: its maker raised meanwhile, DM_VK_BOOST)
            pthread_cond_wait(&g_lib_cv, &g_mu); pso_owned(); hit = km_get(&g_lib[kind], key, h); if (hit == LIB_BUSY) lf_follow(kind, h, &otid, &tok);
        }
        if (tok) vka_unboost(otid, tok);
        if (tw && t_frame) { pc_add(PC_LIB_WAIT, 1); pc_add(PC_LIB_WAIT_NS, now_ns() - tw); vka_wait_note(VKA_W_LIB, now_ns() - tw, tok); }   // (EglantinePS5: the frame path waited for another thread's make)
        if (!hit && !t_lib_peek) { km_put(&g_lib[kind], key, h, LIB_BUSY); lown_set(kind, h, (int)gettid()); }
        if (hit && hit != LIB_BUSY && hit != (void *)(uintptr_t)1 && g_lahead.n) {   // (EglantinePS5: a kept ahead library's first use)
            const VkPipeline hp = (VkPipeline)hit; const uint64_t hh = fnv(&hp, sizeof hp, 1469598103934665603ull);
            const uintptr_t lv = (uintptr_t)km_get(&g_lahead, &hp, hh);   // (1 kept, 3 kept from a draw's state; +1 once used)
            if (lv == 1 || lv == 3) { km_set(&g_lahead, &hp, hh, (void *)(lv + 1)); pc_add(t_frame ? PC_LAHEAD_USED_F : PC_LAHEAD_USED, 1); if (lv == 3) pc_add(PC_LAHEAD_USED_D, 1);
                                      atomic_fetch_sub(lv == 3 ? &g_lib_kept_draw : &g_lib_kept, 1);
                                      const uintptr_t gw = g_geom_w.n ? (uintptr_t)km_get(&g_geom_w, &hp, hh) : 0;
                                      if (gw) { atomic_fetch_sub(&g_geom_c[4], gw); if (!t_link_ahead) { atomic_fetch_add(&g_geom_c[1], 1); vka_rc_geom_wake(); } } }   // (the cap counts the kept ones no link took yet)
        }
        pthread_mutex_unlock(&g_mu);
        if (tw && t_frame) lh_line(kind, key, 1, tw, now_ns() - tw, 0, 0);
        if (hit == LIB_BUSY) return VK_NULL_HANDLE;   // (peeking, or made ahead by another thread already)
        if (hit) return hit == (void *)(uintptr_t)1 ? VK_NULL_HANDLE : (VkPipeline)hit;
        if (t_lib_peek) return VK_NULL_HANDLE;   // (Lichii: not made on the frame path, gfx_make)
        if (t_frame) vka_stall_note();   // (EglantinePS5, DM_VK_STALL_WIDE: the next draws' libraries on other CPUs meanwhile)
        if (t_frame && (kind == L_PRE || kind == L_FS)) vka_sa_lib_miss();   // (DM_VK_LIB_SCAN: and those libraries queued, if no look-ahead did)
        // (EglantinePS5: why no library made ahead served it. Every frame-path compile has one cause now: bench-cp-1p's 78 read "0, 0, 0" because the causes were
        // counted only with DM_VK_LIB_AHEAD_KEEP on, and never for the vertex input and fragment output parts)
        if (t_frame) { if (kind != L_PRE && kind != L_FS) pc_add(PC_LIB_F_PART, 1); else if (lib_keep_cap() > 0) lib_why(kind, key); else pc_add(PC_LIB_F_OFF, 1); }
    } else { if (t_lib_owned) lown_set(kind, h, (int)gettid()); pthread_mutex_unlock(&g_mu); }
    lf_wait(kind, h); vka_prio_poll();   // (EglantinePS5: an ahead thread a waiter raised, DM_VK_BOOST)
    int shp = kind == L_PRE || kind == L_PREFS;
    VkGraphicsPipelineLibraryCreateInfoEXT li = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .pNext = shp && (g_pre_adapt & A_NORI) ? NULL : ci->pNext, .flags = part};
    ci->pNext = &li; ci->flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | (g_pre_adapt & A_RETAIN ? VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT : 0);
    // (EglantinePS5, DM_VK_LIB_FAST_CACHED, live, default 1; 0 = off) The optimized library from the pipeline cache first, at once or not at all: the driver's key holds the
    // flag below, so a library a background thread had made of the same module never answered this make (mkw388: 517 and 523 ms for two whose identical ones were 12 s old)
    VkPipeline cached = VK_NULL_HANDLE; const VkPipelineCache fpc = g_pre_adapt & A_NOCACHE ? VK_NULL_HANDLE : pc_now();
    if (t_lib_fast && kind == L_PRE && V.cache_ctl && fpc && VKA_ENV("DM_VK_LIB_FAST_CACHED", 1) > 0) {
        const uint64_t tc = now_ns(); const VkPipelineCreateFlags fl = ci->flags;
        ci->flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        const VkResult rc = vk.vkCreateGraphicsPipelines(V.dev, fpc, 1, ci, NULL, &cached);
        ci->flags = fl;
        if (rc != VK_SUCCESS) { if (cached) vk.vkDestroyPipeline(V.dev, cached, NULL); cached = VK_NULL_HANDLE; }
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32) VLOG("pre-rasterization library of vertex %016llx: the optimized one %s the pipeline cache (%.1f ms; DM_VK_LIB_FAST_CACHED)", (unsigned long long)t_lib_vs, cached ? "taken from" : "is not in", (now_ns() - tc) / 1e6);
    }
    if (t_lib_fast && kind == L_PRE && !cached) {   // (EglantinePS5, DM_VK_LIB_FAST_WORDS)
        ci->flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VLOG("pre-rasterization library of vertex %016llx made without optimization on the frame path (DM_VK_LIB_FAST_WORDS)", (unsigned long long)t_lib_vs);
    }
    // (EglantinePS5: whether the pipeline cache had it, for vka_pso_hitch_line; feedback is not part of the driver's cache key)
    VkPipelineCreationFeedback fb = {0};
    VkPipelineCreationFeedbackCreateInfo fbi = {VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pNext = li.pNext, .pPipelineCreationFeedback = &fb};
    li.pNext = &fbi;
    uint64_t t0 = now_ns(), c0 = cpu_ns();
    int bs = build_begin(g_lib_name[kind], t_lib_vs, t_lib_fs);
    atomic_fetch_add(&g_lib_making, 1);
    VkPipeline p = cached; VkResult r = VK_SUCCESS;
    if (cached) fb.flags = VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT | VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT;
    else r = vk.vkCreateGraphicsPipelines(V.dev, shp && (g_pre_adapt & A_NOCACHE) ? VK_NULL_HANDLE : pc_now(), 1, ci, NULL, &p);
    atomic_fetch_sub(&g_lib_making, 1);
    build_end(bs);
    ci->pNext = fbi.pNext;
    const uint64_t dns = now_ns() - t0; double ms_ = dns / 1e6;
    c0 = cpu_ns() - c0;
    if (t_ahead && !r) lh_made(kind, key, t0, c0, FB_HIT(fb));   // (before the waiters wake: their line reads it)
    if (!t_ahead) { pc_add(PC_LIB, 1); pc_add(PC_LIB_NS, dns); if (t_frame) { pc_add(PC_LIB_F, 1); pc_add(PC_LIB_F_NS, dns); } }
    if (!t_ahead && !r && (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) && (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT)) pc_add(PC_LIB_HIT, 1);
    pso_lock();
    if (r) p = VK_NULL_HANDLE; else g_nlib[kind]++;
    g_lib_ms += ms_;
    if (keep && p) { km_put(&g_lahead, &p, fnv(&p, sizeof p, 1469598103934665603ull), (void *)(uintptr_t)(t_ahead_draw ? 3 : 1)); atomic_fetch_add(t_ahead_draw ? &g_lib_kept_draw : &g_lib_kept, 1);
                     pc_add(PC_LAHEAD_KEPT, 1); if (t_ahead_draw) pc_add(PC_LAHEAD_KEPT_D, 1);
                     if (t_geom) { t_geom = 2; km_put(&g_geom_w, &p, fnv(&p, sizeof p, 1469598103934665603ull), (void *)(uintptr_t)(t_geom_words ? t_geom_words : 1)); atomic_fetch_add(&g_geom_c[0], 1); atomic_fetch_add(&g_geom_c[4], t_geom_words ? t_geom_words : 1); } }
    km_set(&g_lib[kind], key, h, p ? (void *)p : (void *)(uintptr_t)1); lown_clear(kind, h);
    pthread_cond_broadcast(&g_lib_cv);
    pthread_mutex_unlock(&g_mu);
    if (r) { if (refused) *refused = r; static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("graphics pipeline library (%s): %d; the whole pipeline is made instead", g_lib_name[kind], r); }
    if (!r && ms_ > 20 && !t_ahead) atomic_fetch_add(&g_lib_slow, 1);
    if (!r && t_ahead) atomic_fetch_add(&g_lib_ahead_made, 1);
    if (!r && ms_ > 50 && !t_ahead) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 100) VLOG("graphics pipeline library (%s) took %.0f ms%s", g_lib_name[kind], ms_, t_how); }
    if (!t_ahead) lib_why_log(ms_);
    if (t_frame && !t_ahead) lh_line(kind, key, 0, t0, dns, c0, FB_HIT(fb));
    return p;
}
// Each library names only the dynamic states of its own part (the Adreno 840's driver refused a pre-rasterization library given the whole list, VK_ERROR_UNKNOWN);
// the link takes them from the libraries
static int dyn_part(VkDynamicState d) {
    switch (d) {
    case VK_DYNAMIC_STATE_VERTEX_INPUT_EXT: case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY: case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE: return L_VI;
    case VK_DYNAMIC_STATE_VIEWPORT: case VK_DYNAMIC_STATE_SCISSOR: case VK_DYNAMIC_STATE_LINE_WIDTH: case VK_DYNAMIC_STATE_DEPTH_BIAS: case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE:
    case VK_DYNAMIC_STATE_CULL_MODE: case VK_DYNAMIC_STATE_FRONT_FACE: case VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE: return L_PRE;
    case VK_DYNAMIC_STATE_BLEND_CONSTANTS: return L_FO;
    default: return L_FS;   // depth and stencil tests, depth bounds
    }
}
static void dyn_of(const pstate *P, int part, VkDynamicState *out, VkPipelineDynamicStateCreateInfo *dy) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < P->dy.dynamicStateCount; i++) { int d = dyn_part(P->dyn[i]); if (d == part || (part == L_PREFS && (d == L_PRE || d == L_FS))) out[n++] = P->dyn[i]; }
    *dy = (VkPipelineDynamicStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = n, .pDynamicStates = out};
}
// One try of the probe: the library made (and destroyed), its result
static VkResult try_lib(VkGraphicsPipelineCreateInfo ci, VkGraphicsPipelineLibraryFlagsEXT part, VkPipelineCache pc, VkPipelineCreateFlags extra) {
    VkGraphicsPipelineLibraryCreateInfoEXT li = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .pNext = ci.pNext, .flags = part};
    ci.pNext = &li; ci.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | extra;
    int bs = build_begin("linked graphics pipeline", 0, 0);
    VkPipeline p = VK_NULL_HANDLE; VkResult r = vk.vkCreateGraphicsPipelines(V.dev, pc, 1, &ci, NULL, &p);
    build_end(bs);
    if (!r && p) vk.vkDestroyPipeline(V.dev, p, NULL);
    return r;
}
// The probe at the first refused pre-rasterization library (once a run): the same library with one thing changed at a time, then all the simplifications together. Logged as one
// line; returns the adaptation to use from now on (0 = none of the adoptable ones made it)
static unsigned pre_probe(const VkGraphicsPipelineCreateInfo *ci0, const pstate *P, const VkPipelineShaderStageCreateInfo *pre, uint32_t npre, const VkPipelineShaderStageCreateInfo *fs, VkResult first) {
    char line[900]; size_t o = 0; line[0] = 0;
#define NOTE(name, r) do { if (o < sizeof line) o += (size_t)snprintf(line + o, sizeof line - o, "%s%s %s", o ? ", " : "", name, (r) ? "refused" : "made"); \
                           if ((r) && o < sizeof line) o += (size_t)snprintf(line + o, sizeof line - o, " (%d)", (int)(r)); } while (0)
    VkPipelineCreateFlags RET = VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
    VkResult r_same = try_lib(*ci0, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, pc_now(), 0); NOTE("again as made", r_same);
    VkResult r_nc = try_lib(*ci0, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, VK_NULL_HANDLE, 0); NOTE("no pipeline cache", r_nc);
    VkResult r_ret = try_lib(*ci0, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, pc_now(), RET); NOTE("RETAIN_LINK_TIME_OPTIMIZATION_INFO", r_ret);
    VkGraphicsPipelineCreateInfo c = *ci0; c.pNext = NULL;
    VkResult r_nori = try_lib(c, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, pc_now(), 0); NOTE("no VkPipelineRenderingCreateInfo", r_nori);
    VkViewport vp0 = {0, 0, 64, 64, 0, 1}; VkRect2D sc0 = {{0, 0}, {64, 64}};
    VkPipelineViewportStateCreateInfo vps = P->vp; vps.pViewports = &vp0; vps.pScissors = &sc0;
    c = *ci0; c.pViewportState = &vps; c.pDynamicState = NULL;
    VkResult r_nodyn = try_lib(c, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, pc_now(), 0); NOTE("no dynamic state", r_nodyn);
    VkPipelineShaderStageCreateInfo st[4]; int pinned = 0;
    for (uint32_t i = 0; i < npre; i++) { st[i] = pre[i]; st[i].pSpecializationInfo = NULL; }
    c = *ci0; c.pStages = st;
    VkResult r_nospec = try_lib(c, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, pc_now(), 0); NOTE("no specialization constants", r_nospec);
    for (uint32_t i = 0; i < npre; i++) { st[i] = pre[i]; if (st[i].pNext) pinned = 1; st[i].pNext = NULL; }
    if (pinned) { VkResult r = try_lib(c, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, pc_now(), 0); NOTE("no subgroup size pins", r); }
    if (npre > 1) { c = *ci0; c.stageCount = 1; c.pStages = pre; c.pTessellationState = NULL; VkResult r = try_lib(c, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, pc_now(), 0); NOTE("first stage only", r); }
    {   // The pipeline layout with independent sets (diagnostic: a pipeline of such a layout binds only with it, not adopted)
        VkDescriptorSetLayout sets[2] = {P->set0, vka_bindless_layout()}; VkPipelineLayout il = VK_NULL_HANDLE;
        VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT, .setLayoutCount = sets[1] ? 2 : 1, .pSetLayouts = sets};
        if (P->set0 && !vk.vkCreatePipelineLayout(V.dev, &pi, NULL, &il)) { c = *ci0; c.layout = il; VkResult r = try_lib(c, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, pc_now(), 0); NOTE("independent-sets layout", r); vk.vkDestroyPipelineLayout(V.dev, il, NULL); }
    }
    VkResult r_comb = VK_ERROR_UNKNOWN;
    {   // Pre-rasterization and the fragment shader in one library
        VkPipelineShaderStageCreateInfo both[5]; uint32_t nb = 0; for (uint32_t i = 0; i < npre; i++) both[nb++] = pre[i]; if (fs) both[nb++] = *fs;
        VkDynamicState dl[24]; VkPipelineDynamicStateCreateInfo dy; dyn_of(P, L_PREFS, dl, &dy);
        c = *ci0; c.stageCount = nb; c.pStages = both; c.pMultisampleState = &P->ms; c.pDepthStencilState = &P->ds; c.pDynamicState = &dy;
        r_comb = try_lib(c, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, pc_now(), 0); NOTE("with the fragment shader", r_comb);
        c.pDynamicState = NULL; c.pViewportState = &vps;
        VkResult r = try_lib(c, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, pc_now(), 0); NOTE("with the fragment shader, no dynamic state", r);
    }
    {   // Everything at once: no cache, no rendering info, no dynamic state, no specialization constants, no pins, the first stage only
        VkPipelineShaderStageCreateInfo s1 = pre[0]; s1.pSpecializationInfo = NULL; s1.pNext = NULL;
        c = *ci0; c.pNext = NULL; c.pViewportState = &vps; c.pDynamicState = NULL; c.stageCount = 1; c.pStages = &s1; c.pTessellationState = NULL;
        VkResult r = try_lib(c, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, VK_NULL_HANDLE, RET); NOTE("all simplified", r);
    }
#undef NOTE
    unsigned a = !r_same ? 0 : !r_nc ? A_NOCACHE : !r_ret ? A_RETAIN : !r_nori ? A_NORI : !r_comb ? A_COMBINED : 0;
    VLOG("graphics pipeline library probe (pre-rasterization refused with %d; vertex %s, %u stage%s): %s; %s", first, npre ? stage_name(pre[0].stage) : "-", npre, npre == 1 ? "" : "s", line,
         !r_same ? "the second try made it (a transient refusal)" : a == A_NOCACHE ? "adopted: libraries without the pipeline cache" : a == A_RETAIN ? "adopted: RETAIN_LINK_TIME_OPTIMIZATION_INFO"
         : a == A_NORI ? "adopted: no VkPipelineRenderingCreateInfo" : a == A_COMBINED ? "adopted: one library for pre-rasterization and the fragment shader" : "nothing adoptable");
    return a;
}
// EglantinePS5 (DM_VK_LIB_PAR, live; default 0 = off; 1-4 = that many helper threads, started at the first use). A link that lacks both its pre-rasterization and its
// fragment shader library (bench-cnone-1p: frame-path links of 85-750 ms, both compiled one after the other) has the fragment shader one made on a helper while its own
// thread makes the pre-rasterization one; it waits for the helper before it goes on (the create info points into its own frame), and takes the job back if no helper
// started it yet. The library map's LIB_BUSY entry is put by the asking thread, so no other thread makes it a second time meanwhile
typedef struct lib_par_job { struct lib_par_job *next; fskey fk; VkGraphicsPipelineCreateInfo cf; uint64_t vs, fs; int started, done, tid; } lib_par_job;
static lib_par_job *g_lp_head, **g_lp_tail = &g_lp_head; static pthread_mutex_t g_lp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_lp_cv = PTHREAD_COND_INITIALIZER, g_lp_done_cv = PTHREAD_COND_INITIALIZER; static int g_lp_threads;
static void lib_par_run(lib_par_job *j) {
    const int ow = t_lib_owned; const uint64_t vs = t_lib_vs, fsk = t_lib_fs;
    t_lib_owned = 1; t_lib_vs = j->vs; t_lib_fs = j->fs;
    const uint64_t t0 = now_ns();
    lib_make(L_FS, &j->fk, sizeof j->fk, &j->cf, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, NULL);
    pc_add(PC_LIB_PAR, 1); pc_add(PC_LIB_PAR_NS, now_ns() - t0);
    t_lib_owned = ow; t_lib_vs = vs; t_lib_fs = fsk;
}
static void lp_wake(void) { pthread_mutex_lock(&g_lp_mu); pthread_cond_broadcast(&g_lp_cv); pthread_mutex_unlock(&g_lp_mu); }
static void *lib_par_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-libpar");
    t_how = " (library helper)";
    for (;;) {   // (no pause point: a thread waits for each job; a job no helper started is taken back by it)
        pthread_mutex_lock(&g_lp_mu);
        while (!g_lp_head && !vka_leaving()) pthread_cond_wait(&g_lp_cv, &g_lp_mu);
        lib_par_job *j = g_lp_head;
        if (!j) { pthread_mutex_unlock(&g_lp_mu); break; }
        g_lp_head = j->next; if (!g_lp_head) g_lp_tail = &g_lp_head; j->started = 1; j->tid = (int)gettid();
        pthread_mutex_unlock(&g_lp_mu);
        lib_par_run(j);
        pthread_mutex_lock(&g_lp_mu); j->done = 1; pthread_cond_broadcast(&g_lp_done_cv); pthread_mutex_unlock(&g_lp_mu);
    }
    return NULL;
}
static void lib_par_once(void) {
    int n = VKA_ENV("DM_VK_LIB_PAR", 2); if (n > 4) n = 4;
    for (int i = 0; i < n; i++) if (!vka_thread(lib_par_main, NULL, lp_wake)) g_lp_threads++;
    VLOG("graphics pipeline libraries: a link lacking both stage libraries has its fragment shader one made on %d helper threads meanwhile (DM_VK_LIB_PAR)", g_lp_threads);
}
// The fragment shader library of a link on a helper, when the switch is on and the map has neither stage library; NULL: not handed (the caller makes it itself)
static lib_par_job *lib_par_start(const prekey *pk, const fskey *fk, const VkGraphicsPipelineCreateInfo *cf) {
    if (t_ahead || t_lib_peek || t_lib_owned || VKA_ENV("DM_VK_LIB_PAR", 2) <= 0) return NULL;
    static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, lib_par_once);
    if (g_lp_threads <= 0) return NULL;
    const uint64_t hp = fnv(pk, sizeof *pk, 1469598103934665603ull), hf = fnv(fk, sizeof *fk, 1469598103934665603ull);
    pso_lock();
    const int both = !km_get(&g_lib[L_PRE], pk, hp) && !km_get(&g_lib[L_FS], fk, hf);
    if (both) { km_put(&g_lib[L_FS], fk, hf, LIB_BUSY); lown_set(L_FS, hf, (int)gettid()); }
    pthread_mutex_unlock(&g_mu);
    if (!both) return NULL;
    lib_par_job *j = calloc(1, sizeof *j);
    if (!j) {   // (made here after all: the entry is this thread's)
        lib_par_job tmp; memset(&tmp, 0, sizeof tmp); tmp.fk = *fk; tmp.cf = *cf; tmp.vs = t_lib_vs; tmp.fs = t_lib_fs; lib_par_run(&tmp); return NULL;
    }
    j->fk = *fk; j->cf = *cf; j->vs = t_lib_vs; j->fs = t_lib_fs;
    pthread_mutex_lock(&g_lp_mu); *g_lp_tail = j; g_lp_tail = &j->next; pthread_cond_signal(&g_lp_cv); pthread_mutex_unlock(&g_lp_mu);
    return j;
}
static void lib_par_finish(lib_par_job *j) {   // the job done (taken back and made here if no helper started it); freed
    if (!j) return;
    const uint64_t t0 = now_ns();
    pthread_mutex_lock(&g_lp_mu);
    if (!j->started) {
        for (lib_par_job **pp = &g_lp_head; *pp; pp = &(*pp)->next) if (*pp == j) { *pp = j->next; if (!*pp) g_lp_tail = pp; break; }
        j->started = 1; pthread_mutex_unlock(&g_lp_mu);
        lib_par_run(j); free(j); return;
    }
    const int wtid = j->tid, tok = j->done ? 0 : vka_boost(wtid);
    while (!j->done) pthread_cond_wait(&g_lp_done_cv, &g_lp_mu);
    pthread_mutex_unlock(&g_lp_mu);
    vka_unboost(wtid, tok);
    if (t_frame) { pc_add(PC_LIB_WAIT, 1); pc_add(PC_LIB_WAIT_NS, now_ns() - t0); vka_wait_note(VKA_W_HELPER, now_ns() - t0, tok); }
    free(j);
}
// ---------- Pipelines that rasterize nothing (EglantinePS5; a role-playing game's skinning) ----------
// DM_VK_DISCARD_KEY (live; default 2 on RADV, 1 elsewhere; 0: as before). A role-playing game skins its characters with captures under rasterizer discard, and leaves whatever pixel shader
// and targets it drew with before bound. Each new one of those made another pipeline of the same capture (xc459: 0b8bcbe86791ef65 five times, 65 ms each, with its library in the map).
// The driver runs a capturing geometry shader as compute (radv_gs_compute.h: this GPU has no legacy one), and compiles that again at every link from what the library retained
// (gs_compute_link), then the vertex shader once more at each such pipeline's first draw, on the encoder thread (deferred_vs). So the fewer pipelines the better:
// 1: the pixel shader is left out (no fragments: nothing of it can run). 2: the attachments' formats, blending and alpha to coverage too: the pipeline then names no attachment where the
//    pass has some, which VK_EXT_dynamic_rendering_unused_attachments allows (RADV has it and does the same whether it is enabled or not), and there is one pipeline a program and pass sample count
// With 2 a pipeline of a capturing geometry shader is not made again by the optimizer (gfx_make): the link compiled it with the whole state already
int vka_discard_key(void) { return VKA_ENV("DM_VK_DISCARD_KEY", V.driver_id == VK_DRIVER_ID_MESA_RADV ? 2 : 1); }
// The pipelines linked before their draws (DM_VK_GEOM_AHEAD), by the libraries they are linked from and their layout: the very same objects as the draw's link would take, so
// the pipeline is the one it would make. Value: the pipeline until a link takes it, then (or once a draw linked its own) 1; LIB_BUSY while it is linked. Under g_mu, g_lib_cv
typedef struct { VkPipeline part[4]; VkPipelineLayout layout; } linkkey;
static kmap g_links = {.klen = sizeof(linkkey)};
enum { LINK_KIND = NLIB };   // (lown_set)
static VkPipeline link_take(const linkkey *lk, uint64_t h, int *owner) {   // the pipeline made ahead, or VK_NULL_HANDLE: the caller links (*owner: and tells link_done)
    pso_lock();
    void *v = km_get(&g_links, lk, h);
    if (t_link_ahead) { *owner = !v; if (!v) { km_put(&g_links, lk, h, LIB_BUSY); lown_set(LINK_KIND, h, (int)gettid()); } pthread_mutex_unlock(&g_mu); return VK_NULL_HANDLE; }
    uint64_t tw = 0; int otid = 0, tok = 0;
    while (v == LIB_BUSY) {
        if (!tw) { if (t_frame) vka_stall_note(); tw = now_ns(); otid = lown_get(LINK_KIND, h); tok = vka_boost(otid); }
        pthread_cond_wait(&g_lib_cv, &g_mu); pso_owned(); v = km_get(&g_links, lk, h);
    }
    if (v && v != (void *)(uintptr_t)1) { const VkPipeline hp = (VkPipeline)v; const uintptr_t gw = (uintptr_t)km_get(&g_geom_w, &hp, fnv(&hp, sizeof hp, 1469598103934665603ull)); atomic_fetch_sub(&g_geom_c[4], gw); }
    if (v) km_set(&g_links, lk, h, (void *)(uintptr_t)1); else km_put(&g_links, lk, h, (void *)(uintptr_t)1);   // (this draw's now, or its own link's: none is to be made ahead any more)
    pthread_mutex_unlock(&g_mu);
    if (tok) vka_unboost(otid, tok);
    if (tw && t_frame) { pc_add(PC_LIB_WAIT, 1); pc_add(PC_LIB_WAIT_NS, now_ns() - tw); vka_wait_note(VKA_W_LIB, now_ns() - tw, tok); }
    *owner = 0;
    if (v == NULL || v == (void *)(uintptr_t)1) return VK_NULL_HANDLE;
    atomic_fetch_add(&g_geom_c[3], 1); vka_rc_geom_wake();
    return (VkPipeline)v;
}
static void link_done(const linkkey *lk, uint64_t h, VkPipeline p) {
    const uint32_t w = t_geom_words ? t_geom_words : 1;
    pso_lock();
    if (p) { km_put(&g_geom_w, &p, fnv(&p, sizeof p, 1469598103934665603ull), (void *)(uintptr_t)w); atomic_fetch_add(&g_geom_c[4], w); }
    km_set(&g_links, lk, h, p ? (void *)p : (void *)(uintptr_t)1); lown_clear(LINK_KIND, h);
    pthread_cond_broadcast(&g_lib_cv);
    pthread_mutex_unlock(&g_mu);
    if (p) { t_link_ahead = 2; atomic_fetch_add(&g_geom_c[2], 1); }
}
// The parts of P, each made once; then the link. VK_NULL_HANDLE = a part failed (the caller makes the whole pipeline)
static VkPipeline gpl_link(pstate *P, vka_shader *const sh[VKA_NSTAGE], const vka_gkey *k) {
    t_lib_vs = sh[0] ? sh[0]->key : 0; t_lib_fs = sh[1] ? sh[1]->key : 0; t_lib_words[0] = sh_words(sh[0]); t_lib_words[1] = sh_words(sh[1]); t_lib_vin = sh[0] && sh[0]->e ? sh[0]->e->vin_types : 0;
    VkDynamicState dl[NLIB][24]; VkPipelineDynamicStateCreateInfo dy[NLIB];
    for (int i = 0; i < NLIB; i++) dyn_of(P, i, dl[i], &dy[i]);
    VkPipeline part[4]; uint32_t nparts = 0;
    if (!t_ahead) {   vikey key; memset(&key, 0, sizeof key); key.topo = k->topo; key.vin_static = k->vin_static;
        if (k->vin_static) { memcpy(key.va, k->va, sizeof key.va); memcpy(key.vb, k->vb, sizeof key.vb); }
        VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pVertexInputState = &P->vi, .pInputAssemblyState = &P->ia, .pDynamicState = &dy[L_VI]};
        if (!(part[nparts++] = lib_make(L_VI, &key, sizeof key, &ci, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, NULL))) return VK_NULL_HANDLE; }
    VkPipelineShaderStageCreateInfo pre[4], *fs = NULL; uint32_t npre = 0; uint64_t pcid[4] = {0}, fcid = 0;
    for (uint32_t i = 0; i < P->ns; i++) { if (P->ss[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT) { fs = &P->ss[i]; fcid = P->cid[i]; } else if (npre < 4) { pcid[npre] = P->cid[i]; pre[npre++] = P->ss[i]; } }
    VkPipelineRenderingCreateInfo ri0 = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};   // the shader parts take only the view mask (0); the formats are the output's
    prekey pk; memset(&pk, 0, sizeof pk);
    for (uint32_t i = 0; i < npre; i++) { pk.mod[i] = pcid[i] ? (VkShaderModule)(uintptr_t)pcid[i] : pre[i].module; pk.stage[i] = pre[i].stage; pk.gl[i] = pre[i].pSpecializationInfo != NULL;
                                          pk.pin[i] = pre[i].pNext ? ((const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *)pre[i].pNext)->requiredSubgroupSize : 0; }
    pk.layout = P->pre_layout; pk.depth_clamp = (uint8_t)P->rs.depthClampEnable; pk.poly_mode = (uint8_t)P->rs.polygonMode; pk.tess = (uint8_t)P->tess; pk.vin_static = (uint8_t)k->vin_static;
    pk.patch = k->patch; pk.cons = k->cons; pk.dilate = k->dilate; pk.provoking_last = k->provoking_last; memcpy(pk.vp_sw, k->vp_sw, 4);   // (Lichii)
    fskey fk; memset(&fk, 0, sizeof fk);
    if (fs) { fk.mod = fcid ? (VkShaderModule)(uintptr_t)fcid : fs->module; fk.afunc = fs->pSpecializationInfo ? P->afunc : 0; fk.pin = fs->pNext ? ((const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *)fs->pNext)->requiredSubgroupSize : 0; }
    fk.layout = P->fs_layout; fk.samples = (uint8_t)P->ms.rasterizationSamples; fk.a2c = (uint8_t)P->ms.alphaToCoverageEnable; fk.vin_static = (uint8_t)k->vin_static; fk.sample_mask = k->sample_mask;
    if (g_pre_adapt & A_COMBINED) {
        if (t_ahead) return VK_NULL_HANDLE;   // (the combined library depends on the pair)
        prefskey key; memset(&key, 0, sizeof key); key.pre = pk; key.fs = fk;
        VkPipelineShaderStageCreateInfo both[5]; uint32_t nb = 0; for (uint32_t i = 0; i < npre; i++) both[nb++] = pre[i]; if (fs) both[nb++] = *fs;
        VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri0, .stageCount = nb, .pStages = both, .pTessellationState = P->tess ? &P->ts : NULL,
                                           .pViewportState = &P->vp, .pRasterizationState = &P->rs, .pMultisampleState = &P->ms, .pDepthStencilState = &P->ds, .pDynamicState = &dy[L_PREFS], .layout = P->ci.layout};
        if (!(part[nparts++] = lib_make(L_PREFS, &key, sizeof key, &ci, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, NULL))) return VK_NULL_HANDLE;
    } else {
        VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri0, .stageCount = npre, .pStages = pre, .pTessellationState = P->tess ? &P->ts : NULL,
                                           .pViewportState = &P->vp, .pRasterizationState = &P->rs, .pDynamicState = &dy[L_PRE], .layout = P->pre_layout};
        int refused = 0;
        VkGraphicsPipelineCreateInfo ci_probe = ci;   // (lib_make chains its own structure onto ci and restores it)
        VkGraphicsPipelineCreateInfo cf = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri0, .stageCount = fs ? 1 : 0, .pStages = fs, .pMultisampleState = &P->ms,
                                           .pDepthStencilState = &P->ds, .pDynamicState = &dy[L_FS], .layout = P->fs_layout};
        lib_par_job *lpj = lib_par_start(&pk, &fk, &cf);   // (EglantinePS5, DM_VK_LIB_PAR: the fragment shader library meanwhile)
        t_lib_fast = t_frame && !t_ahead && big_vs(1, sh);   // (EglantinePS5, DM_VK_LIB_FAST_WORDS: lib_make)
        const VkPipeline pre_lib = !t_ahead || (t_ahead & 1) ? lib_make(L_PRE, &pk, sizeof pk, &ci, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, &refused) : VK_NULL_HANDLE;
        t_lib_fast = 0;
        if ((!t_ahead || (t_ahead & 1)) && !(part[nparts++] = pre_lib)) {
            lib_par_finish(lpj);
            if (refused && !__atomic_load_n(&g_nlib[L_PRE], __ATOMIC_RELAXED)) {
                int first = 0;
                pso_lock(); int nref = ++g_pre_refused; if (!g_pre_probed) { g_pre_probed = 1; first = 1; } pthread_mutex_unlock(&g_mu);
                // DM_VK_GPL_PROBE=1 (default 0 since 2026-11-03): the probe makes ~11-13 libraries synchronously on the replay thread, a 1-6 s hitch in the middle of a frame at
                // every run's first refusal; it is a one-off diagnostic run (android/STUTTER-TEST.md step 1), not something every run should pay for
                if (first && VKA_ENV("DM_VK_GPL_PROBE", 0)) {
                    unsigned a = pre_probe(&ci_probe, P, pre, npre, fs, (VkResult)refused);
                    if (a) { pso_lock(); g_pre_adapt = a; for (int i = L_PRE; i < NLIB; i += L_PREFS - L_PRE) { free(g_lib[i].e); g_lib[i].e = NULL; g_lib[i].cap = g_lib[i].n = 0; } pthread_mutex_unlock(&g_mu); }   // (the refused pre-rasterization entries: tried again with the adaptation)
                }
                int giveup = VKA_ENV("DM_VK_GPL_GIVEUP", 3);
                if (!g_pre_adapt && giveup > 0 && nref >= giveup && !atomic_exchange(&g_gpl_off, 1))
                    VLOG("graphics pipeline libraries: off for this run: %d pre-rasterization libraries refused and none made (the probe found nothing to adopt); a pipeline the cache lacks is made whole (DM_VK_GPL_GIVEUP=0 keeps trying)", nref);
            }
            return VK_NULL_HANDLE;
        }
        lib_par_finish(lpj);
        if ((!t_ahead || (t_ahead & 2)) && !(part[nparts++] = lib_make(L_FS, &fk, sizeof fk, &cf, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, NULL))) return VK_NULL_HANDLE;
    }
    if (t_ahead) return VK_NULL_HANDLE;   // (Lichii: made ahead, nothing linked)
    {   fokey key; memset(&key, 0, sizeof key);
        memcpy(key.cfmt, k->cfmt, sizeof key.cfmt); key.dfmt = k->dfmt; key.sfmt = k->sfmt; key.ncolor = k->ncolor; key.samples = (uint8_t)P->ms.rasterizationSamples; key.a2c = k->a2c;
        key.logic_en = k->logic_en; key.logic_op = k->logic_op; key.vin_static = (uint8_t)k->vin_static; memcpy(key.att, k->att, sizeof key.att); key.sample_mask = k->sample_mask;
        VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &P->ri, .pMultisampleState = &P->ms, .pColorBlendState = &P->bs, .pDynamicState = &dy[L_FO]};
        if (!(part[nparts++] = lib_make(L_FO, &key, sizeof key, &ci, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, NULL))) return VK_NULL_HANDLE; }
    linkkey lk; uint64_t lh = 0; int lown = 0; const int keyed = nparts == 4 && sh[2] && sh[2]->xfb && !sh[1];   // (EglantinePS5, DM_VK_GEOM_AHEAD: only those pipelines are ever linked ahead)
    if (keyed) {
        memset(&lk, 0, sizeof lk); memcpy(lk.part, part, sizeof lk.part); lk.layout = P->ci.layout; lh = fnv(&lk, sizeof lk, 1469598103934665603ull);
        const VkPipeline had = link_take(&lk, lh, &lown);
        if (had || (t_link_ahead && !lown)) return had;
    }
    VkPipelineLibraryCreateInfoKHR libs = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .libraryCount = nparts, .pLibraries = part};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &libs, .layout = P->ci.layout};   // no LINK_TIME_OPTIMIZATION: the fast link
    uint64_t t0 = now_ns();
    int bs = build_begin("graphics pipeline (no cache)", t_lib_vs, t_lib_fs);
    VkPipeline p = VK_NULL_HANDLE; VkResult r = vk.vkCreateGraphicsPipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &p);
    build_end(bs);
    if (lown) link_done(&lk, lh, r ? VK_NULL_HANDLE : p);
    pso_lock(); g_link_ms += (now_ns() - t0) / 1e6; if (!r) { g_nlinked++; __atomic_store_n(&g_nlinked_pub, g_nlinked, __ATOMIC_RELAXED); } pthread_mutex_unlock(&g_mu);
    if (r) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("graphics pipeline link: %d; the whole pipeline is made instead", r); return VK_NULL_HANDLE; }
    return p;
}

// The background thread that makes the optimized pipelines, one after another, oldest first; each takes its linked pipeline's place in its map entry
typedef struct opt_job { struct opt_job *next; gval *g; vka_shader *sh[VKA_NSTAGE]; vka_layout lay; vka_gkey k; uint64_t t; } opt_job;   // t (EglantinePS5): when it was queued (now_ns); sh[5]: a compute program (cs_good)
static opt_job *g_opt_head, **g_opt_tail = &g_opt_head; static pthread_mutex_t g_opt_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_opt_cv = PTHREAD_COND_INITIALIZER;
static uint64_t g_opt_waiting;
static uint64_t g_opt_failed, g_opt_lat_ns;   // EglantinePS5 (vka_gpl_counts): optimizations that failed (the linked pipeline stays for the run), queue-to-replace time of the done ones
// Lichii: the linked pipelines the optimized ones replaced (draws recorded with them may still run): destroyed at the teardown (vka_pso_destroy). Under g_mu
static VkPipeline *g_retired; static size_t g_nretired, g_cretired;
static void opt_wake(void) { pthread_mutex_lock(&g_opt_mu); pthread_cond_broadcast(&g_opt_cv); pthread_mutex_unlock(&g_opt_mu); }   // Lichii: the shutdown (vka_thread)
// EglantinePS5 (EDEN_HEAP_SCRATCH_IDLE): the PS5 heap's strong definition replaces this (vka.h)
__attribute__((weak)) void eden_heap_thread_idle(void) {}
// EglantinePS5 (DM_VK_OPT_YIELD_MS, live; default 1000, 0 = off): an optimized pipeline only replaces a linked one that draws the same already, but its compile takes the
// CPUs of the look-ahead's workers and the replay (the PS5's shared ones, 5, 7 and 12). Superstars' frame at 330 s waited 446 ms for libraries while this thread compiled
// for 338 ms or more. So a build is not begun while stage libraries are being made or shader jobs wait, until it is this old (from its queueing)
static void opt_yield(uint64_t queued) {
    const int ms = VKA_ENV("DM_VK_OPT_YIELD_MS", 1000); if (ms <= 0) return;
    const uint64_t t0 = now_ns(), end = queued + (uint64_t)ms * 1000000ull; uint64_t t = t0;
    while (t < end && !vka_leaving() && (atomic_load_explicit(&g_lib_making, memory_order_relaxed) > 0 || vka_sa_waiting())) { usleep(2000); t = now_ns(); }
    if (t != t0) { pc_add(PC_OPT_HELD, 1); pc_add(PC_OPT_HELD_NS, t - t0); }
}
static VkPipeline cs_good(vka_shader *cs, const vka_layout *lay);   // (EglantinePS5, DM_VK_CS_FAST_WORDS, vka_pso_csfast.inc)
static void opt_run(opt_job *j);   // (vka_interp.inc)
static void *opt_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-psopt");
    setpriority(PRIO_PROCESS, 0, 10);   // Lichii: under the game's threads and the asynchronous ones (the linked pipeline already draws)
    for (;;) {
        if (pause_point()) break;
        if (!__atomic_load_n(&g_opt_head, __ATOMIC_RELAXED)) eden_heap_thread_idle();   // (EglantinePS5: about to wait; a hint read, outside the lock)
        pthread_mutex_lock(&g_opt_mu);
        while (!g_opt_head && !vka_leaving()) pthread_cond_wait(&g_opt_cv, &g_opt_mu);
        if (!g_opt_head) { pthread_mutex_unlock(&g_opt_mu); break; }
        opt_job *j = g_opt_head; g_opt_head = j->next; if (!g_opt_head) g_opt_tail = &g_opt_head;
        pthread_mutex_unlock(&g_opt_mu);
        opt_yield(j->t);
        vka_cpu_gate_in(1);   // (EglantinePS5, DM_VK_CPU_GATE: nobody waits for this job, the linked pipeline draws)
        opt_run(j);
        vka_cpu_gate_out();
    }
    return NULL;
}
static void opt_queue(gval *g, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k) {
    static int ok;
    opt_job *j = malloc(sizeof *j); if (!j) return;
    j->next = NULL; j->g = g; memcpy(j->sh, sh, sizeof j->sh); j->lay = *lay; j->k = *k; j->t = now_ns();
    if (!ok) { static _Atomic int tried; if (!atomic_exchange(&tried, 1)) { ok = !vka_thread(opt_main, NULL, opt_wake); if (!ok) VRED("pipeline optimizer thread not started: linked pipelines stay"); } }
    if (!ok) { free(j); return; }
    pso_lock(); g_opt_waiting++; pthread_mutex_unlock(&g_mu);
    pthread_mutex_lock(&g_opt_mu); if (sh[5]) { j->next = g_opt_head; if (!g_opt_head) g_opt_tail = &j->next; g_opt_head = j; } else { *g_opt_tail = j; g_opt_tail = &j->next; } pthread_cond_signal(&g_opt_cv); pthread_mutex_unlock(&g_opt_mu);
}
// EglantinePS5 (vka.h; headless/cpu_seconds.cpp): out[0] draws recorded with a fast-linked pipeline, [1] pipelines linked, [2] optimized ones that replaced them,
// [3] optimizations that failed (linked for the rest of the run), [4] waiting, [5] the oldest waiting one's age (ns), [6] queue-to-replace time of [2] (ns); so far
void vka_gpl_counts(uint64_t out[7]) {
    out[0] = atomic_load(&g_hy_draws);
    pso_lock(); out[1] = g_nlinked; out[2] = g_nopt; out[3] = g_opt_failed; out[4] = g_opt_waiting; out[6] = g_opt_lat_ns; pthread_mutex_unlock(&g_mu);
    pthread_mutex_lock(&g_opt_mu); out[5] = g_opt_head ? now_ns() - g_opt_head->t : 0; pthread_mutex_unlock(&g_opt_mu);
}
void vka_gpl_line(char *out, size_t n) {
    pso_lock();
    if (n) snprintf(out, n, "libraries %llu vertex input / %llu pre-rasterization / %llu fragment shader / %llu fragment output / %llu combined, %.0f ms; %llu linked (%.1f ms), %llu optimized in the background, %llu waiting; "
                    "cache-only tries %llu hit / %llu missed (%.0f ms in the misses); asynchronous %llu made (%.0f ms), %llu draws skipped meanwhile, %llu taken back or waited for (targets not drawn in the frames before)%s",
                    (unsigned long long)g_nlib[L_VI], (unsigned long long)g_nlib[L_PRE], (unsigned long long)g_nlib[L_FS], (unsigned long long)g_nlib[L_FO], (unsigned long long)g_nlib[L_PREFS], g_lib_ms,
                    (unsigned long long)g_nlinked, g_link_ms, (unsigned long long)g_nopt, (unsigned long long)g_opt_waiting, (unsigned long long)g_probe_hit, (unsigned long long)g_probe_miss,
                    g_probe_miss_ns / 1e6, (unsigned long long)atomic_load(&g_async_made), atomic_load(&g_async_ns) / 1e6, (unsigned long long)atomic_load(&g_async_skips),
                    (unsigned long long)atomic_load(&g_async_claimed), atomic_load(&g_gpl_off) ? "; OFF for this run (pre-rasterization refused)" : "");
    pthread_mutex_unlock(&g_mu);
}
// EglantinePS5: the hitch report's "pipelines:" line (vka_perf.c), counts since the last one (called by the hitch report only); empty when nothing changed
void vka_pso_hitch_line(char *out, size_t n);
void vka_pso_hitch_line(char *out, size_t n) {
    static uint64_t prev[PC_N], prev_ahead, prev_lk[3];
    uint64_t d[PC_N], any = 0, dl[3];
    for (int i = 0; i < PC_N; i++) { const uint64_t c = atomic_load_explicit(&g_pcc[i], memory_order_relaxed); d[i] = c - prev[i]; prev[i] = c; any |= d[i]; }
    for (int i = 0; i < 3; i++) { const uint64_t c = atomic_load_explicit(&g_plk[i], memory_order_relaxed); dl[i] = c - prev_lk[i]; prev_lk[i] = c; any |= dl[i]; }   // (EglantinePS5, DM_VK_PSO_LOCK_RAISE)
    const uint64_t ahead = atomic_load(&g_lib_ahead_made), da = ahead - prev_ahead; prev_ahead = ahead;
    if (!n) return;
    out[0] = 0;
    if (!any && !da) return;
#define U(i) (unsigned long long)d[i]
#define MS(i) (d[i] / 1e6)
    snprintf(out, n, "pipelines: libraries built ahead %llu (kept %llu, %llu of them in a draw's state; first used by a link %llu, %llu of them on the frame path, %llu in a draw's state), "
             "made outside the ahead threads %llu (%llu of them the pipeline cache had, %.1f ms), "
             "frame-path library compiles %llu (%.1f ms; module rewritten for the draw %llu, no library of the shader %llu, one in another state %llu, ahead libraries not kept (DM_VK_LIB_AHEAD_KEEP=0) %llu, "
             "vertex input / fragment output / combined parts %llu), waits for another thread's %llu (%.1f ms), fragment shader libraries made on a helper meanwhile %llu (%.1f ms); "
             "cache-only tries on the frame path %llu (%.1f ms; %llu over 20 ms, %.1f ms), on the probe threads %llu (%.1f ms; %llu over 20 ms, %.1f ms); handed to the probe threads %llu "
             "(%llu answered within the wait, %llu left with their draws skipped; the frame path waited %.1f ms); the tables' locks waited for past the spin by every thread %llu (%.1f ms; "
             "the holder raised %llu, DM_VK_PSO_LOCK_RAISE); optimized pipelines held back for libraries %llu (%.1f ms, DM_VK_OPT_YIELD_MS)",
             (unsigned long long)da, U(PC_LAHEAD_KEPT), U(PC_LAHEAD_KEPT_D), U(PC_LAHEAD_USED) + U(PC_LAHEAD_USED_F), U(PC_LAHEAD_USED_F), U(PC_LAHEAD_USED_D),
             U(PC_LIB), U(PC_LIB_HIT), MS(PC_LIB_NS), U(PC_LIB_F), MS(PC_LIB_F_NS), U(PC_LIB_F_HANDLE), U(PC_LIB_F_NOSH), U(PC_LIB_F_STATE), U(PC_LIB_F_OFF), U(PC_LIB_F_PART),
             U(PC_LIB_WAIT), MS(PC_LIB_WAIT_NS), U(PC_LIB_PAR), MS(PC_LIB_PAR_NS),
             U(PC_PROBE_F), MS(PC_PROBE_F_NS), U(PC_PROBE_F_SLOW), MS(PC_PROBE_F_SLOW_NS), U(PC_PROBE_B), MS(PC_PROBE_B_NS), U(PC_PROBE_B_SLOW), MS(PC_PROBE_B_SLOW_NS),
             U(PC_HAND), U(PC_HAND_OK), U(PC_HAND_LATE), MS(PC_HAND_NS), (unsigned long long)dl[0], dl[1] / 1e6, (unsigned long long)dl[2],
             U(PC_OPT_HELD), MS(PC_OPT_HELD_NS));
#undef U
#undef MS
}

// ---------- The prewarm list (2026-11-03) ----------
// The pipeline keys a run made on its frame path, kept beside the pipeline cache (vk_pipelines.keys) and made again by DM_VK_PREWARM background threads (default 2, nice 10)
// as soon as the next run makes its first pipeline: by the time the game reaches a scene, the pipelines it needs are in the map, and the frame path neither compiles nor
// even reads the cache for them. With the driver's pipeline cache warm each costs 1-4 ms on a background core; with it cold (a new driver) each is a compile, still off the
// frame path. A key names shaders by their library key and the state bytes (vka_gkey), not driver code, so one list serves every driver and survives a shader library
// change (a shader that is no longer in the library drops its records). Records whose shaders are missing are dropped at the next save; the list keeps at most
// DM_VK_PREWARM_KEEP records (default 16384), and a run makes at most DM_VK_PREWARM_MAX of them (default 8192): about 1 KB of host memory each, plus the driver's pipeline
typedef struct { uint8_t kind, bad, gs_in, pad; uint32_t klen; uint64_t key[5]; } pwrec;   // then klen bytes of vka_gkey, padded to 8; kind 0 graphics, 1 compute (key[0]); Lichii: gs_in, the geometry shader's input primitive (vka_shader.gs_in)
typedef struct { char magic[8]; uint32_t gkey_size, n; } pwhdr;      // NXVKPW1 (read only)
typedef struct { char magic[8]; uint32_t gkey_size, n, layout, pad; } pwhdr2;   // NXVKPW2: layout = gkey_layout(), the key's field offsets (a size that stays the same hides a reordering)
static const char PW_MAGIC[8] = "NXVKPW1", PW_MAGIC2[8] = "NXVKPW2";
static uint32_t gkey_layout(void) {
    static const uint32_t o[] = {offsetof(vka_gkey, dfmt), offsetof(vka_gkey, ncolor), offsetof(vka_gkey, samples), offsetof(vka_gkey, topo), offsetof(vka_gkey, poly_mode),
        offsetof(vka_gkey, fs_variant), offsetof(vka_gkey, alpha_func), offsetof(vka_gkey, gs_fx), offsetof(vka_gkey, vin_u), offsetof(vka_gkey, att), offsetof(vka_gkey, sample_mask), offsetof(vka_gkey, vin_static),
        offsetof(vka_gkey, vin_types), offsetof(vka_gkey, va), offsetof(vka_gkey, vb), sizeof(vka_gkey), 4};
    return (uint32_t)fnv(o, sizeof o, 1469598103934665603ull);
}
// A record of the file before it is used: a file from another build, a truncated or damaged one must not reach pstate_fill (an ncolor of 200 indexes past cf[8]).
// 0 = skipped
static int pw_rec_ok(const pwrec *r, const uint8_t *kb) {
    if (r->kind > 1 || !r->key[0] || r->klen > sizeof(vka_gkey)) return 0;
    if (r->kind == 1) return r->klen == 0;
    if (r->klen < offsetof(vka_gkey, va)) return 0;
    if (r->key[2] ? !r->gs_in || r->gs_in > 6 : r->gs_in) return 0;   // (Lichii: a geometry shader's record names its input primitive; older ones did not)
    vka_gkey k; memset(&k, 0, sizeof k); memcpy(&k, kb, r->klen);
    if (k.zero) return 0;   // (an alpha test's reference, build 382: its pipeline is never asked for now)
    if (k.ncolor > 8 || k.fs_variant > VKA_FS_RETYPE || (k.samples != 1 && k.samples != 2 && k.samples != 4 && k.samples != 8)) return 0;
    if (k.topo > VK_PRIMITIVE_TOPOLOGY_PATCH_LIST || k.poly_mode > VK_POLYGON_MODE_POINT || k.alpha_func > 8 || k.logic_op > VK_LOGIC_OP_SET) return 0;
    if (k.depth_clamp > 1 || k.a2c > 1 || k.logic_en > 1 || k.gl_depth > 1 || k.gs_fx > 1 || k.vin_static > 1) return 0;
    if (k.patch > 32 || k.cons > 1 || k.dilate > 3 || k.provoking_last > 1 || k.excl > 1 || k.vrs > 1) return 0;
    for (int i = 0; i < 4; i++) if (k.vp_sw[i] > 7) return 0;
    if ((k.cons && !V.cons) || (k.provoking_last && !V.provoking_last) || (k.excl && !V.excl_scissor) || (k.vrs && !V.vrs) || ((k.vp_sw[0] | k.vp_sw[1] | k.vp_sw[2] | k.vp_sw[3]) && !V.vp_swizzle)) return 0;
    for (int i = 0; i < 8; i++) if (k.att[i].en > 1 || k.att[i].src > VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA || k.att[i].dst > VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA || k.att[i].srca > VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA
                                    || k.att[i].dsta > VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA || k.att[i].op > VK_BLEND_OP_MAX || k.att[i].opa > VK_BLEND_OP_MAX) return 0;
    if (k.vin_static) { for (int i = 0; i < 32; i++) if (k.va[i].used > 1 || (k.va[i].used && k.va[i].binding > 32)) return 0;
                        for (int i = 0; i < 33; i++) if (k.vb[i].used > 1) return 0; }
    return 1;
}
static pthread_mutex_t g_pw_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *g_pw_buf; static size_t g_pw_len, g_pw_cap; static uint32_t g_pw_n; static int g_pw_dirty;   // every record (loaded, then new), under g_pw_mu
static uint64_t *g_pw_set; static size_t g_pw_setcap, g_pw_setn;   // their hashes
static uint8_t *g_pw_load; static size_t g_pw_load_len; static uint32_t g_pw_load_n;   // the loaded records, read by the prewarm threads (not changed after pw_load)
static _Atomic uint32_t g_pw_next, g_pw_done, g_pw_workers_done, g_pw_made, g_pw_had, g_pw_bad;
static _Atomic uint64_t g_pw_rest_ns;   // (EglantinePS5, DM_VK_PREWARM_DUTY) the threads' rests, summed
static uint32_t g_pw_threads, g_pw_total; static uint64_t g_pw_t0;
void nvn_direct_prewarm_progress(uint32_t *done, uint32_t *total) {
    if (!vka_ok()) { *done = *total = 0; return; }
    *total = g_pw_total;
    // If the workers exited early (e.g. offset allocation failure), nothing remains to wait for.
    *done = atomic_load(&g_pw_workers_done) == g_pw_threads ? *total : atomic_load(&g_pw_done);
}
static size_t pw_size(const pwrec *r) { return sizeof *r + ((r->klen + 7) & ~(size_t)7); }
static int pw_set_add(uint64_t h) {   // 1 = new
    if (!h) h = 1;
    if (2 * (g_pw_setn + 1) > g_pw_setcap) {
        size_t nc = g_pw_setcap ? 2 * g_pw_setcap : 1024; uint64_t *n = calloc(nc, sizeof *n); if (!n) return 0;
        for (size_t i = 0; i < g_pw_setcap; i++) if (g_pw_set[i]) { size_t j = g_pw_set[i] & (nc - 1); while (n[j]) j = (j + 1) & (nc - 1); n[j] = g_pw_set[i]; }
        free(g_pw_set); g_pw_set = n; g_pw_setcap = nc;
    }
    size_t j = h & (g_pw_setcap - 1);
    for (; g_pw_set[j]; j = (j + 1) & (g_pw_setcap - 1)) if (g_pw_set[j] == h) return 0;
    g_pw_set[j] = h; g_pw_setn++; return 1;
}
// Every record is kept in memory for the run (the loaded ones first, then the new ones); DM_VK_PREWARM_KEEP applies when the list is written (pw_save keeps the newest).
// The cap was checked here against the count including the loaded records, so a list that had reached it took no new key ever again: it froze
static void pw_append(const pwrec *r, const void *kb) {   // caller holds g_pw_mu
    size_t sz = pw_size(r);
    if (g_pw_len + sz > g_pw_cap) { size_t nc = g_pw_cap ? 2 * g_pw_cap : 65536; while (nc < g_pw_len + sz) nc *= 2; uint8_t *n = realloc(g_pw_buf, nc); if (!n) return; g_pw_buf = n; g_pw_cap = nc; }
    memcpy(g_pw_buf + g_pw_len, r, sizeof *r); memset(g_pw_buf + g_pw_len + sizeof *r, 0, sz - sizeof *r); memcpy(g_pw_buf + g_pw_len + sizeof *r, kb, r->klen);
    g_pw_len += sz; g_pw_n++;
}
static void pw_note(int kind, vka_shader *const sh[5], const void *kb, uint32_t klen) {   // a pipeline the frame path made: into the list unless it is there
    if (!g_pw_path[0]) return;
    for (int i = 0; i < 5; i++) if (sh[i] && (sh[i]->mesh_emu || sh[i]->xfb)) return;   // (Lichii: the mesh emulation's shaders are made at their draw only, vka_rc_mesh_emu)
    pwrec r; memset(&r, 0, sizeof r); r.kind = (uint8_t)kind; r.klen = klen;
    for (int i = 0; i < 5; i++) r.key[i] = sh[i] ? sh[i]->key : 0;
    r.gs_in = sh[2] ? sh[2]->gs_in : 0;
    uint64_t h = fnv(kb, klen, fnv(&r, sizeof r, 1469598103934665603ull));
    pthread_mutex_lock(&g_pw_mu);
    if (pw_set_add(h)) { pw_append(&r, kb); g_pw_dirty = 1; }
    pthread_mutex_unlock(&g_pw_mu);
}
static void pw_load(void) {
    if (!g_pw_path[0]) return;
    FILE *f = fopen(g_pw_path, "rb"); if (!f) { VLOG("prewarm list %s: none yet (written as this run makes pipelines)", g_pw_path); return; }
    fseeko(f, 0, SEEK_END); int64_t sz = ftello(f); fseeko(f, 0, SEEK_SET);
    uint8_t *d = sz > (int64_t)sizeof(pwhdr) ? malloc((size_t)sz) : NULL;
    int ok = d && fread(d, 1, (size_t)sz, f) == (size_t)sz; fclose(f);
    pwhdr2 h; memset(&h, 0, sizeof h); if (ok) memcpy(&h, d, (size_t)sz < sizeof h ? sizeof(pwhdr) : sizeof h);
    int v2 = ok && !memcmp(h.magic, PW_MAGIC2, 8) && (size_t)sz >= sizeof(pwhdr2), v1 = ok && !memcmp(h.magic, PW_MAGIC, 8);
    if (!ok || (!v1 && !v2) || h.gkey_size != sizeof(vka_gkey) || (v2 && h.layout != gkey_layout())) {
        VLOG("prewarm list %s: %s, not used (rewritten as this run makes pipelines)", g_pw_path, ok ? "another format or key layout" : "unreadable"); free(d); g_pw_dirty = 1; return; }
    size_t o = v2 ? sizeof(pwhdr2) : sizeof(pwhdr); uint32_t n = 0, skipped = 0;
    pthread_mutex_lock(&g_pw_mu);
    while (n < h.n && o + sizeof(pwrec) <= (size_t)sz) {
        pwrec r; memcpy(&r, d + o, sizeof r);
        if (r.klen > sizeof(vka_gkey) || o + pw_size(&r) > (size_t)sz) break;   // (the record's size is not trustworthy: the rest of the file is not read)
        if (!pw_rec_ok(&r, d + o + sizeof r)) { skipped++; o += pw_size(&r); n++; g_pw_dirty = 1; continue; }
        r.bad = 0;
        uint64_t hh = fnv(d + o + sizeof r, r.klen, fnv(&r, sizeof r, 1469598103934665603ull));
        if (pw_set_add(hh)) pw_append(&r, d + o + sizeof r);
        o += pw_size(&r); n++;
    }
    if (skipped) VLOG("prewarm list %s: %u records with impossible values skipped (dropped at the next save)", g_pw_path, skipped);
    g_pw_load = malloc(g_pw_len ? g_pw_len : 1); if (g_pw_load) { memcpy(g_pw_load, g_pw_buf, g_pw_len); g_pw_load_len = g_pw_len; g_pw_load_n = g_pw_n; }
    pthread_mutex_unlock(&g_pw_mu);
    free(d);
    VLOG("prewarm list %s: %u pipeline keys of earlier runs", g_pw_path, g_pw_load_n);
}
static int pw_save(void) {   // the saver thread or a forced save: the list when it changed; -1 = not written
    if (!g_pw_path[0]) return 0;
    pthread_mutex_lock(&g_pw_mu);
    if (!g_pw_dirty) { pthread_mutex_unlock(&g_pw_mu); return 0; }
    // Records the prewarm threads found broken (a shader not in the library any more) are left out
    size_t len = 0; uint32_t n = 0; uint8_t *out = malloc(sizeof(pwhdr2) + g_pw_len);
    if (!out) { pthread_mutex_unlock(&g_pw_mu); return -1; }
    // At most DM_VK_PREWARM_KEEP records, the newest: the oldest loaded ones go first (a key no run has needed for a while)
    uint32_t good = 0; for (size_t o = 0; o < g_pw_len;) { pwrec r; memcpy(&r, g_pw_buf + o, sizeof r); if (!r.bad) good++; o += pw_size(&r); }
    int keep = VKA_ENV("DM_VK_PREWARM_KEEP", 16384); uint32_t drop = keep > 0 && good > (uint32_t)keep ? good - (uint32_t)keep : 0;
    for (size_t o = 0; o < g_pw_len;) { pwrec r; memcpy(&r, g_pw_buf + o, sizeof r); size_t sz = pw_size(&r);
        if (!r.bad) { if (drop) drop--; else { memcpy(out + sizeof(pwhdr2) + len, g_pw_buf + o, sz); len += sz; n++; } } o += sz; }
    g_pw_dirty = 0;
    pthread_mutex_unlock(&g_pw_mu);
    pwhdr2 h; memset(&h, 0, sizeof h); memcpy(h.magic, PW_MAGIC2, 8); h.gkey_size = sizeof(vka_gkey); h.n = n; h.layout = gkey_layout(); memcpy(out, &h, sizeof h);
    char tmp[1200]; snprintf(tmp, sizeof tmp, "%s.tmp", g_pw_path);
    int ok = eden_write_file(tmp, out, sizeof h + len, "prewarm_list");
    ok = ok && !rename(tmp, g_pw_path);
    if (!ok) { unlink(tmp); static _Atomic int k; if (atomic_fetch_add(&k, 1) < 2) VRED("prewarm list not written to %s", g_pw_path); pthread_mutex_lock(&g_pw_mu); g_pw_dirty = 1; pthread_mutex_unlock(&g_pw_mu); }
    free(out);
    return ok ? (int)n : -1;
}
static void pw_mark_bad(size_t off) {   // the record at off of the loaded list: dropped at the next save (the loaded records are the first ones of g_pw_buf, in the same order)
    pthread_mutex_lock(&g_pw_mu);
    if (off + sizeof(pwrec) <= g_pw_len) { g_pw_buf[off + offsetof(pwrec, bad)] = 1; g_pw_dirty = 1; }
    pthread_mutex_unlock(&g_pw_mu);
}
// Why a pipeline the frame path made was not made ahead (the first DM_VK_PREWARM_WHY of them, 64; 0 = none): the loaded list's records with the same shaders, and the
// fields in which the nearest of them differs from the key asked for. "no record with these shaders" = new to the list (an area or effect no earlier run reached: prewarm
// cannot help, only GPL or a faster compile); fields named = the list held a pipeline of the same shaders in another state (a state the key keeps that earlier runs did
// not meet, or a field the key should not keep because the pipeline does not depend on it)
static void pw_explain(vka_shader *const sh[5], const vka_gkey *k, uint32_t klen, double ms, int linked) {
    static _Atomic int nlog; int lim = VKA_ENV("DM_VK_PREWARM_WHY", 64);
    if (!g_pw_load || atomic_load(&nlog) >= lim || atomic_fetch_add(&nlog, 1) >= lim) return;
    static const struct { const char *name; size_t lo, hi; } F[] = {
        {"colour formats", offsetof(vka_gkey, cfmt), offsetof(vka_gkey, dfmt)}, {"depth format", offsetof(vka_gkey, dfmt), offsetof(vka_gkey, sfmt)},
        {"stencil format", offsetof(vka_gkey, sfmt), offsetof(vka_gkey, ncolor)}, {"colour count", offsetof(vka_gkey, ncolor), offsetof(vka_gkey, samples)},
        {"samples", offsetof(vka_gkey, samples), offsetof(vka_gkey, topo)}, {"topology", offsetof(vka_gkey, topo), offsetof(vka_gkey, poly_mode)},
        {"polygon mode", offsetof(vka_gkey, poly_mode), offsetof(vka_gkey, depth_clamp)}, {"depth clamp", offsetof(vka_gkey, depth_clamp), offsetof(vka_gkey, a2c)},
        {"alpha to coverage", offsetof(vka_gkey, a2c), offsetof(vka_gkey, logic_en)}, {"logic op", offsetof(vka_gkey, logic_en), offsetof(vka_gkey, gl_depth)},
        {"GL depth", offsetof(vka_gkey, gl_depth), offsetof(vka_gkey, fs_variant)}, {"fragment variant", offsetof(vka_gkey, fs_variant), offsetof(vka_gkey, alpha_func)},
        {"alpha func", offsetof(vka_gkey, alpha_func), offsetof(vka_gkey, gs_fx)}, {"geometry claim", offsetof(vka_gkey, gs_fx), offsetof(vka_gkey, vin_u)},
        {"vertex input retype", offsetof(vka_gkey, vin_u), offsetof(vka_gkey, att)}, {"blend", offsetof(vka_gkey, att), offsetof(vka_gkey, sample_mask)},
        {"sample mask, patch, raster, swizzle, VRS", offsetof(vka_gkey, sample_mask), offsetof(vka_gkey, vin_static)},
        {"static vertex input", offsetof(vka_gkey, vin_static), sizeof(vka_gkey)}};
    enum { NF = sizeof F / sizeof F[0] };
    uint64_t want[5]; for (int i = 0; i < 5; i++) want[i] = sh[i] ? sh[i]->key : 0;
    int same_sh = 0, best = -1; unsigned bestmask = 0;
    for (size_t o = 0; o + sizeof(pwrec) <= g_pw_load_len;) {
        pwrec r; memcpy(&r, g_pw_load + o, sizeof r); const uint8_t *kb = g_pw_load + o + sizeof r; o += pw_size(&r);
        if (r.kind || memcmp(r.key, want, sizeof want)) continue;
        same_sh++;
        vka_gkey rk; memset(&rk, 0, sizeof rk); memcpy(&rk, kb, r.klen < sizeof rk ? r.klen : sizeof rk);
        const uint8_t *a = (const uint8_t *)&rk, *b = (const uint8_t *)k; int nd = 0; unsigned mask = 0;
        for (int f = 0; f < NF; f++) { size_t hi = F[f].hi < klen ? F[f].hi : klen; if (F[f].lo < hi && memcmp(a + F[f].lo, b + F[f].lo, hi - F[f].lo)) { nd++; mask |= 1u << f; } }
        if (best < 0 || nd < best) { best = nd; bestmask = mask; }
    }
    char d[256] = ""; size_t q = 0;
    for (int f = 0; f < NF && q < sizeof d; f++) if (bestmask >> f & 1) q += (size_t)snprintf(d + q, sizeof d - q, "%s%s", q ? ", " : "", F[f].name);
    if (!same_sh) VLOG("pipeline made on the frame path (%.1f ms%s), not in the prewarm list: no record with these shaders (vs %016llx fs %016llx; first met in this run)",
                       ms, linked ? ", linked" : "", (unsigned long long)want[0], (unsigned long long)want[4]);
    else VLOG("pipeline made on the frame path (%.1f ms%s), not in the prewarm list: %d records with these shaders, the nearest differs in %s",
              ms, linked ? ", linked" : "", same_sh, d[0] ? d : "nothing: the same key (the prewarm threads had not reached it yet)");
}
static gval *gfx_obtain(const gkey_full *fk, uint64_t h, size_t len, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k, int prewarm, int wait, int *made);
static VkPipeline cs_obtain(vka_shader *cs, const vka_layout *lay, int prewarm, int *made, int skip_ok);
static void *pw_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-prewarm");
    setpriority(PRIO_PROCESS, 0, 10);   // this thread (Linux: per-thread nice), under the game's threads
    // Wait until pw_start knows how many threads actually started and has published the key limit.
    pthread_mutex_lock(&g_pw_mu);
    pthread_mutex_unlock(&g_pw_mu);
    size_t *offs = NULL;   // walked once by each thread to find the record of index i: built here (the list is small)
    uint32_t n = g_pw_load_n; offs = malloc((n ? n : 1) * sizeof *offs);
    if (offs) for (size_t o = 0, i = 0; i < n; i++) { offs[i] = o; pwrec r; memcpy(&r, g_pw_load + o, sizeof r); o += pw_size(&r); }
    for (;;) {
        if (pause_point()) break;
        uint32_t i = atomic_fetch_add(&g_pw_next, 1);
        if (!offs || i >= g_pw_total) break;
        vka_cpu_gate_in(1);   // (EglantinePS5, DM_VK_CPU_GATE)
        vka_pipeline_notify(0);   // (Lichii: each key counts in its "building shaders")
        vka_prio_poll();
        const uint64_t t_key = now_ns();
        pwrec r; memcpy(&r, g_pw_load + offs[i], sizeof r);
        const uint8_t *kb = g_pw_load + offs[i] + sizeof r;
        vka_shader *sh[VKA_NSTAGE]; memset(sh, 0, sizeof sh); int bad = !pw_rec_ok(&r, kb);
        vka_gkey k; memset(&k, 0, sizeof k); if (!bad && r.kind != 1) memcpy(&k, kb, r.klen < sizeof k ? r.klen : sizeof k);
        if (bad) {}
        else if (r.kind == 1) { if (!(sh[5] = vka_shader_by_key(r.key[0], 1, 0, 0))) bad = 1; }
        else for (int s = 0; s < 5; s++) if (r.key[s] && !(sh[s] = vka_shader_by_key(r.key[s], k.gl_depth, s == 2 ? r.gs_in : 0, s == 0 ? k.vin_types : 0))) bad = 1;   // (Lichii: recompiled in the record's depth mode)
        vka_layout lay;
        if (!bad && !vka_layout_of(sh, r.kind == 1, &lay)) bad = 1;
        int made = 0;
        if (bad) { atomic_fetch_add(&g_pw_bad, 1); pw_mark_bad(offs[i]); }
        else if (r.kind == 1) { cs_obtain(sh[5], &lay, 1, &made, 0); }
        else {
            if (k.vin_static != (uint32_t)!V.vin_dyn) { atomic_fetch_add(&g_pw_bad, 1); }   // a list from a device with the other vertex input (not this one's keys)
            else {
                gkey_full fk; memset(&fk, 0, sizeof fk); memcpy(fk.sh, sh, sizeof fk.sh); fk.layout = lay.layout; fk.k = k;
                size_t len = k.vin_static ? sizeof fk : offsetof(gkey_full, k.va);
                gfx_obtain(&fk, fnv(&fk, len, 1469598103934665603ull), len, sh, &lay, &k, 1, 0, &made);
            }
        }
        if (made) atomic_fetch_add(&g_pw_made, 1); else if (!bad) atomic_fetch_add(&g_pw_had, 1);
        vka_pipeline_notify(1);
        vka_cpu_gate_out();
        atomic_fetch_add(&g_pw_done, 1);
        setpriority(PRIO_PROCESS, 0, 10);   // back under the game's threads if a waiting frame path raised it (busy_wait)
        // EglantinePS5 (DM_VK_PREWARM_DUTY, live; default 50, 100 = as before): each thread rests after a key for as long as the key took, scaled so that it works that
        // share of the time. The first run after a warm-stamp change (bench-g-1p: 2859 keys, their shaders translated again too, on 2 threads) ran the whole race at
        // 39-66 % with the game's own frames of 700-940 ms (no translation, no pipeline, the replay idle): on the PS5 the threads share CPUs 5, 7 and 12 with every
        // other secondary thread (the affinity calls do nothing there), and the nice value is not a lower priority there either. A key the map had costs no rest
        // (EglantinePS5, boot time, DM_VK_PREWARM_BOOT_FRAMES, default 1; 0 = rest from the start as before): before the replay's first frames the
        // game draws nothing whose pace a rest would keep, so the keys are made without one (after a new driver or stamp: 2866 keys took 12.9 s)
        {
            uint64_t vka_frame(void);
            const int boot_frames = VKA_ENV("DM_VK_PREWARM_BOOT_FRAMES", 1);
            const int duty = boot_frames > 0 && vka_frame() < (uint64_t)boot_frames ? 100 : VKA_ENV("DM_VK_PREWARM_DUTY", 50);
            const uint64_t took = now_ns() - t_key;
            if (duty > 0 && duty < 100 && took > 1000000ull) {
                uint64_t rest = took * (uint64_t)(100 - duty) / (uint64_t)duty;
                if (rest > 500000000ull) rest = 500000000ull;
                atomic_fetch_add(&g_pw_rest_ns, rest);
                usleep((useconds_t)(rest / 1000ull));
            }
        }
    }
    free(offs);
    if (atomic_fetch_add(&g_pw_workers_done, 1) + 1 == g_pw_threads)
        VLOG("prewarm: %u of %u pipeline keys in %.1f s on %u threads (%.1f s of it resting, DM_VK_PREWARM_DUTY): %u made, %u already there, %u dropped (shaders no longer in the library, another device's keys); the frame path waited %.0f ms for them",
             (unsigned)(atomic_load(&g_pw_made) + atomic_load(&g_pw_had) + atomic_load(&g_pw_bad)), n, (now_ns() - g_pw_t0) / 1e9, g_pw_threads, atomic_load(&g_pw_rest_ns) / 1e9, (unsigned)atomic_load(&g_pw_made),
             (unsigned)atomic_load(&g_pw_had), (unsigned)atomic_load(&g_pw_bad), atomic_load(&g_pw_wait_ns) / 1e6);
    return NULL;
}
static void pw_start(void) {
    int nt = VKA_ENV("DM_VK_PREWARM", 2);
    const uint32_t max = (uint32_t)VKA_ENV("DM_VK_PREWARM_MAX", vka_prewarm_all_pipelines() ? INT_MAX : 8192);
    if (nt <= 0 || !g_pw_load_n || !max) { if (g_pw_load_n) VLOG("prewarm: off: %u keys not made ahead", g_pw_load_n); return; }
    if (nt > 4) nt = 4;
    g_pw_t0 = now_ns();
    pthread_mutex_lock(&g_pw_mu);
    for (int i = 0; i < nt; i++) if (!vka_thread(pw_main, NULL, NULL)) g_pw_threads++;
    g_pw_total = g_pw_threads ? (g_pw_load_n < max ? g_pw_load_n : max) : 0;
    pthread_mutex_unlock(&g_pw_mu);
    VLOG("prewarm: %u pipeline keys of earlier runs made ahead on %u background threads (DM_VK_PREWARM=0 off)", g_pw_total, g_pw_threads);
}

// ---------- Graphics pipelines: the lookup ----------
// The entry of a key, made by this thread when no one has it (made = 1). A key another thread is making (busy): the frame path waits for it (the time goes to the [longframe]
// line's prewarm wait), a prewarm thread goes on to its next key
// The frame path waits for another thread making the same key (caller holds g_mu). A prewarm thread runs at nice 10, under the game's threads, so the frame waited for a
// low-priority build (a priority inversion, worse than making it itself): that thread is raised to the waiter's priority for the rest of its build (pw_main puts itself back
// at nice 10 before its next key). EglantinePS5: any maker (g->tid: gfx_make), through vka_boost (the PS5's setpriority on another thread did nothing, DM_VK_BOOST),
// put back once the wait ends
static void busy_wait(gval *g) {
    uint64_t t0 = now_ns();
    const int wtid = g->tid, tok = vka_boost(wtid);
    while (g->busy) { pthread_cond_wait(&g_busy_cv, &g_mu); pso_owned(); }
    vka_unboost(wtid, tok);
    const uint64_t dt = now_ns() - t0;
    atomic_fetch_add(&g_pw_wait_ns, dt); vka_wait_note(VKA_W_PSO, dt, tok);
}
// Lichii, with Lichii's asynchronous shader building setting (4 threads): a pipeline the frame path would have to compile is made on asynchronous threads
// and its draws are skipped until it is there, so a frame never stops for a compile (a cold cache: 138 builds over 50 ms on the frame path in one boot and race, frames up
// to 8.7 s; with it none). A skipped draw that renders something once is lost for good (the Grand Prix mode list's
// blurred backdrop, taken once when the menu opens, stayed black). What stays on the frame path is what costs no compile: the pipeline cache's pipeline
// (VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT) and the link of graphics pipeline libraries all made before (t_lib_peek). A key another thread is making
// (asynchronous, prewarm) is skipped too, not waited for. Each asynchronous build counts in Lichii's "building shaders" (vka_pipeline_notify).
// A draw into targets that were not all drawn in the 3 frames before (vka_draw.c drawn_again: a pass the game may draw once) is never skipped: its pipeline is made on the
// frame path, a queued build of it taken back, one in progress waited for (vka_gfx_pipeline's wait; that backdrop)
enum { MK_FRAME, MK_PREWARM, MK_ASYNC };
static int async_threads(void) { return vka_async_pipelines() ? 4 : 0; }
// (EglantinePS5, DM_VK_MESH_CS_ASYNC: cs set = a compute pipeline's job, cs_make; fk unused)
typedef struct async_job { struct async_job *next; gval *g; gkey_full fk; size_t len; vka_layout lay; uint64_t queued; vka_shader *cs; } async_job;
static async_job *g_as_head, **g_as_tail = &g_as_head; static pthread_mutex_t g_as_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_as_cv = PTHREAD_COND_INITIALIZER;
static void async_queue(gval *g, const gkey_full *fk, size_t len, const vka_layout *lay);
static void cs_make(gval *g, vka_shader *cs, const vka_layout *lay, int mode, uint64_t queued);
// The cache's pipeline at once (a fraction of a millisecond), or VK_NULL_HANDLE: the driver would have to compile. frame: on the frame path (its time is the frame's), else
// on a probe thread (EglantinePS5, DM_VK_PSO_PROBE_BG)
static VkPipeline cache_probe(pstate *P, vka_shader *const sh[VKA_NSTAGE], int frame) {
    VkPipeline p = VK_NULL_HANDLE;
    P->ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    uint64_t t0 = now_ns();
    const vka_shader *pre0 = P->mesh ? sh[7] : sh[0];   // (EglantinePS5: named in the stall dump, vka_pso_wait_dump)
    int bs = build_begin(frame ? "graphics pipeline (cache probe)" : "graphics pipeline (cache probe, probe thread)", pre0 ? pre0->key : 0, sh[1] ? sh[1]->key : 0);
    VkResult r = vk.vkCreateGraphicsPipelines(V.dev, g_pc, 1, &P->ci, NULL, &p);
    build_end(bs);
    P->ci.flags &= ~VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    uint64_t dns = now_ns() - t0;
    pc_add(frame ? PC_PROBE_F : PC_PROBE_B, 1); pc_add(frame ? PC_PROBE_F_NS : PC_PROBE_B_NS, dns);
    if (dns > 20000000ull) { pc_add(frame ? PC_PROBE_F_SLOW : PC_PROBE_B_SLOW, 1); pc_add(frame ? PC_PROBE_F_SLOW_NS : PC_PROBE_B_SLOW_NS, dns); }
    if (!frame && dns > 50000000ull) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 50) VLOG("slow pipeline cache-only try on a probe thread (vertex %016llx fragment %016llx): %.1f ms (%s), off the frame path: its draws were skipped meanwhile",
                                                                                              pre0 ? (unsigned long long)pre0->key : 0ull, sh[1] ? (unsigned long long)sh[1]->key : 0ull, dns / 1e6, r == VK_SUCCESS && p ? "hit" : "miss"); }
    if (r == VK_SUCCESS && p) { pso_lock(); g_ngfx++; g_made++; if (frame) { g_frame_made++; { g_create_ns += dns; pso_frame_note(dns); } } g_probe_hit++; g_create_ms += dns / 1e6; pthread_mutex_unlock(&g_mu); return p; }
    // A miss that took long: the driver compiled before answering COMPILE_REQUIRED (the try then costs a compile and saves nothing)
    pso_lock(); g_probe_miss++; g_probe_miss_ns += dns; if (frame) { g_create_ns += dns; pso_frame_note(dns); } pthread_mutex_unlock(&g_mu);
    return VK_NULL_HANDLE;
}
// EglantinePS5 (DM_VK_PSO_PROBE_BG, default 0 = off; 1-4 = that many probe threads, started at the first handoff; DM_VK_PSO_PROBE_WAIT_US, live, default 3000).
// A racing game 1P with the app's caches gone (no vk_recompiled.bin, pipeline cache or prewarm list; RADV's own disk cache, /data/Tengu/cache/radv, still
// there): every frame-path pipeline over 50 ms in three runs (16, 14, 18 of them) and in all 65 such lines of every run logged was the cache-only try answering a HIT
// after 130-215 ms (184 ms most often, whatever the shaders), the link never tried; with 2-6 compute pipelines they were the hitch report's whole "pipelines" sum
// (cold0: 2817 + 290 ms of 3103). The ~550 other pipelines of each run cost a few ms together. A fixed time whatever the shaders is a wait inside the driver, not a
// compile, and the libraries made ahead (DM_VK_SHADER_AHEAD_LIB, the speculative threads) never enter it: with asynchronous pipelines on (the default setting) the frame
// path only tries the cache and links libraries already in the map (t_lib_peek), it compiles nothing. So the try itself goes to a probe thread: the frame path hands
// it the key (the whole gfx_make: the try, the peek link, else the asynchronous threads) and waits for its answer at most DM_VK_PSO_PROBE_WAIT_US; a try that takes
// longer goes on there while the frame goes on with the pipeline's draws skipped, as an asynchronous build's are. Only where a draw may be skipped (asynchronous
// pipelines, wait = 0); a draw that may not (async_claim) takes a queued probe back and makes the pipeline itself, or waits for the probe thread's answer.
// After a wait that ran out, the frame path does not wait again until a probe thread is done with a job (g_pb_stalled): a stall in the driver holds every try
// meanwhile, and a frame meeting 50 new pipelines in it would otherwise wait 50 times
enum { MK_PROBE = MK_ASYNC + 1 };
typedef struct probe_job { struct probe_job *next; gval *g; gkey_full fk; size_t len; vka_layout lay; } probe_job;
static probe_job *g_pb_head, **g_pb_tail = &g_pb_head; static pthread_mutex_t g_pb_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_pb_cv = PTHREAD_COND_INITIALIZER;
static int g_pb_threads; static _Atomic int g_pb_stalled;
static int gfx_make(gval *g, const gkey_full *fk, size_t len, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k, int mode, int wait);
static void probe_wake(void) { pthread_mutex_lock(&g_pb_mu); pthread_cond_broadcast(&g_pb_cv); pthread_mutex_unlock(&g_pb_mu); }
static void *probe_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-psoprobe");
    t_how = " (probe thread)";
    for (;;) {
        if (pause_point()) break;
        pthread_mutex_lock(&g_pb_mu);
        while (!g_pb_head && !vka_leaving()) pthread_cond_wait(&g_pb_cv, &g_pb_mu);
        if (!g_pb_head) { pthread_mutex_unlock(&g_pb_mu); break; }
        probe_job *j = g_pb_head; g_pb_head = j->next; if (!g_pb_head) g_pb_tail = &g_pb_head;
        pthread_mutex_unlock(&g_pb_mu);
        gfx_make(j->g, &j->fk, j->len, j->fk.sh, &j->lay, &j->fk.k, MK_PROBE, 0);   // (made, linked, or queued for the asynchronous threads)
        pso_lock(); j->g->probing = 0; pthread_cond_broadcast(&g_busy_cv); pthread_mutex_unlock(&g_mu);
        atomic_store_explicit(&g_pb_stalled, 0, memory_order_relaxed);
        vka_pipeline_notify(1);
        free(j);
    }
    return NULL;
}
static void probe_start_once(void) {
    int n = VKA_ENV("DM_VK_PSO_PROBE_BG", 0); if (n > 4) n = 4;
    for (int i = 0; i < n; i++) if (!vka_thread(probe_main, NULL, probe_wake)) g_pb_threads++;
    VLOG("pipeline cache-only tries: on %d probe threads, the frame path waits at most DM_VK_PSO_PROBE_WAIT_US for each (a longer one skips its draws meanwhile; DM_VK_PSO_PROBE_BG)", g_pb_threads);
}
// 1: g handed to a probe thread (the frame path is done with it: answered within the wait, or left with g busy, its draws skipped); 0: not handed (switch off, no thread)
static int probe_handoff(gval *g, const gkey_full *fk, size_t len, const vka_layout *lay) {
    if (VKA_ENV("DM_VK_PSO_PROBE_BG", 0) <= 0) return 0;
    static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, probe_start_once);
    if (g_pb_threads <= 0) return 0;
    probe_job *j = calloc(1, sizeof *j); if (!j) return 0;
    j->g = g; memcpy(&j->fk, fk, len); j->len = len; j->lay = *lay;
    const uint64_t t0 = now_ns();
    pso_lock(); g->probing = 1; pthread_mutex_unlock(&g_mu);
    vka_pipeline_notify(0);
    pthread_mutex_lock(&g_pb_mu); *g_pb_tail = j; g_pb_tail = &j->next; pthread_cond_signal(&g_pb_cv); pthread_mutex_unlock(&g_pb_mu);
    const int us = atomic_load_explicit(&g_pb_stalled, memory_order_relaxed) ? 0 : VKA_ENV("DM_VK_PSO_PROBE_WAIT_US", 3000);
    const uint64_t lim = us > 0 ? (uint64_t)us * 1000ull : 0;
    pso_lock();
    while (g->probing && g->busy && lim) {
        const uint64_t t = now_ns(); if (t - t0 >= lim) break;
        struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);
        const uint64_t ns = (uint64_t)dl.tv_nsec + (lim - (t - t0)); dl.tv_sec += (time_t)(ns / 1000000000ull); dl.tv_nsec = (long)(ns % 1000000000ull);
        pthread_cond_timedwait(&g_busy_cv, &g_mu, &dl); pso_owned();
    }
    const int answered = !g->probing || !g->busy;
    const uint64_t dns = now_ns() - t0;
    { g_create_ns += dns; pso_frame_note(dns); }   // (the frame's time: its wait)
    pthread_mutex_unlock(&g_mu);
    if (!answered) atomic_store_explicit(&g_pb_stalled, 1, memory_order_relaxed);
    pc_add(PC_HAND, 1); pc_add(answered ? PC_HAND_OK : PC_HAND_LATE, 1); pc_add(PC_HAND_NS, dns);
    return 1;
}
// EglantinePS5 (DM_VK_PSO_SLOW_MS, live; default 50, 0 = off): a pipeline the frame path took longer than that over gets one line (the first 200 of a run) with its time
// split: the cache-only try (a hit may upload the cached shaders: RADV's shader arena; a miss may read the driver's disk cache), the link of libraries (the libraries it
// had to make included), the whole pipeline; and what ran meanwhile: the other builds that began before it and still run (vka_pso_wait_dump's names, the oldest named),
// and whether a pipeline cache copy overlapped it (the copy holds its cache's lock: DM_VK_PCACHE_SPLIT). A racing game's 1.2-1.3 s frames gave only the frame's sum
// (the hitch report's "pipelines") and the stall dump's names. st_*: 0 not tried; probe 1 hit, 2 miss; link 1 linked, 2 not linked; whole 1 made, 2 failed
static void frame_slow_line(vka_shader *const sh[VKA_NSTAGE], uint64_t t_make, uint64_t probe_ns, int st_probe, uint64_t link_ns, int st_link, uint64_t whole_ns, int st_whole,
                            const char *end) {
    const int ms = VKA_ENV("DM_VK_PSO_SLOW_MS", 50);
    const uint64_t t = now_ns(), tot = t - t_make;
    if (ms <= 0 || tot < (uint64_t)ms * 1000000ull) return;
    static _Atomic int nl; if (atomic_fetch_add(&nl, 1) >= 200) return;
    const pid_t me = gettid(); int others = 0; uint64_t old_t0 = 0; const char *old_what = NULL; pid_t old_tid = 0;
    for (int i = 0; i < NBUILD; i++) {
        const pid_t id = atomic_load(&g_build[i].tid); if (id <= 0 || id == me) continue;
        const uint64_t b0 = atomic_load(&g_build[i].t0); if (b0 > t_make) continue;
        others++; if (!old_t0 || b0 < old_t0) { old_t0 = b0; old_what = atomic_load(&g_build[i].what); old_tid = id; }
    }
    const uint64_t s0 = atomic_load(&g_save_t0), s1 = atomic_load(&g_save_t1);
    const int save_now_ = s0 && s1 < s0, save_ovl = s0 && s0 <= t && (s1 < s0 || s1 >= t_make);
    char a[40], b[40], c[40], o[160] = "";
    if (st_probe) snprintf(a, sizeof a, "%.1f ms (%s)", probe_ns / 1e6, st_probe == 1 ? "hit" : "miss"); else snprintf(a, sizeof a, "not tried");
    if (st_link) snprintf(b, sizeof b, "%.1f ms (%s)", link_ns / 1e6, st_link == 1 ? "linked" : "not linked"); else snprintf(b, sizeof b, "not tried");
    if (st_whole) snprintf(c, sizeof c, "%.1f ms (%s)", whole_ns / 1e6, st_whole == 1 ? "made" : "failed"); else snprintf(c, sizeof c, "not made");
    if (others) snprintf(o, sizeof o, " (the oldest: %s by thread %d, for %.0f ms)", old_what ? old_what : "?", (int)old_tid, (t - old_t0) / 1e6);
    const vka_shader *pre = sh[7] ? sh[7] : sh[0];
    VLOG("slow pipeline on the frame path (%s %016llx fragment %016llx): %.1f ms: cache-only try %s, link %s, whole pipeline %s%s; meanwhile %d other build%s begun before it still running%s, "
         "pipeline cache copy %s", sh[7] ? "mesh" : "vertex", pre ? (unsigned long long)pre->key : 0ull, sh[1] ? (unsigned long long)sh[1]->key : 0ull, tot / 1e6, a, b, c, end,
         others, others == 1 ? "" : "s", o, save_now_ ? "running now" : save_ovl ? "overlapped it" : "none");
}
// Makes g's pipeline (g busy, in the map). 0: the frame path left it to the asynchronous threads (g stays busy until they are done)
static int gfx_make(gval *g, const gkey_full *fk, size_t len, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k, int mode, int wait) {
    uint64_t t_make = now_ns();
    pc_open();
    if (g->tid != (int)gettid()) { pso_lock(); g->tid = (int)gettid(); pthread_mutex_unlock(&g_mu); }   // (EglantinePS5: the thread a waiter raises, busy_wait)
    VkPipeline p = VK_NULL_HANDLE; int linked = 0;
    const int frame_like = mode == MK_FRAME || mode == MK_PROBE;   // (EglantinePS5: a probe thread makes it as the frame path would, DM_VK_PSO_PROBE_BG)
    const int async = frame_like && !wait && async_threads() > 0;
    if (mode == MK_FRAME && async && V.cache_ctl && probe_handoff(g, fk, len, lay)) return 0;
    uint64_t probe_ns = 0, link_ns = 0, whole_ns = 0; int st_probe = 0, st_link = 0, st_whole = 0;   // (EglantinePS5: frame_slow_line)
    pstate *P = malloc(sizeof *P);
    if (P && pstate_fill(P, sh, lay, k)) {   // (else logged by vka_shader_module)
        const int gpl = gpl_on() && !P->mesh && !P->vrs && !k->excl;   // (a mesh pipeline is made whole: the libraries here are cut for vertex input pipelines; Lichii: so are those with a shading rate attachment or an exclusive scissor)
        // The pipeline cache may already hold the optimized one (made in an earlier run): then it is made at once, else linked from parts
        if (frame_like && (gpl || async) && V.cache_ctl) {   // (the cache-only try needs pipelineCreationCacheControl; without it, as a miss)
            const uint64_t t0 = now_ns(); p = cache_probe(P, sh, mode == MK_FRAME); probe_ns = now_ns() - t0; st_probe = p ? 1 : 2;
        }
        if (!p && mode != MK_PREWARM && gpl) {
            uint64_t t1 = now_ns();
            t_lib_peek = async; t_frame = mode == MK_FRAME; p = gpl_link(P, sh, k); t_lib_peek = 0; t_frame = 0;
            uint64_t d2 = now_ns() - t1;
            link_ns = d2; st_link = p ? 1 : 2;
            pso_lock();
            if (p) { linked = 1; g_ngfx++; g_create_ms += d2 / 1e6; }
            if (mode == MK_FRAME) { if (p) g_frame_made++; { g_create_ns += d2; pso_frame_note(d2); } }   // (the refused parts' time is the frame's too)
            pthread_mutex_unlock(&g_mu);
        }
        if (!p && async) {
            free(P); async_queue(g, fk, len, lay);
            if (mode == MK_FRAME) frame_slow_line(sh, t_make, probe_ns, st_probe, link_ns, st_link, 0, 0, ", left to the asynchronous threads");
            return 0;
        }
        if (!p && !linked) {   // EglantinePS5 (DM_VK_PCACHE_SPLIT): an asynchronous thread's into the background builds' cache (bg_cache: the frame path's try in g_pc missed)
            const uint64_t t2 = now_ns();   // (a probe thread's never gets here: it leaves a miss to the asynchronous threads)
            p = full_pipeline(P, sh, mode == MK_PREWARM ? " (prewarm)" : mode == MK_ASYNC ? " (asynchronous)" : mode == MK_PROBE ? " (probe thread)" : NULL,
                              mode == MK_ASYNC || mode == MK_PROBE ? bg_cache() : g_pc);
            whole_ns = now_ns() - t2; st_whole = p ? 1 : 2;
        }
    }
    free(P);
    // (mesh pipelines stay out of the prewarm list: its records name the five vertex pipeline stages only; open)
    if (mode != MK_PREWARM && !sh[7]) {
        pw_note(0, sh, k, (uint32_t)(len - offsetof(gkey_full, k)));
        if (mode == MK_FRAME) pw_explain(sh, k, (uint32_t)(len - offsetof(gkey_full, k)), (now_ns() - t_make) / 1e6, linked);
    }
    const int once = linked && sh[2] && sh[2]->xfb && !sh[1] && !k->ncolor && vka_discard_key() >= 2;   // (EglantinePS5, DM_VK_DISCARD_KEY: compiled with its whole state at the link; again would be the same shaders)
    if (once) atomic_fetch_add(&g_geom_c[5], 1);
    const int no_memory = vka_no_memory_take();
    pso_lock();
    __atomic_store_n(&g->again_ns, !p && no_memory ? now_ns() + 1000000000ull : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g->p, p, __ATOMIC_RELEASE); g->linked = (uint8_t)(linked && !once); g->busy = 0;
    pthread_cond_broadcast(&g_busy_cv);
    pthread_mutex_unlock(&g_mu);
    if (mode != MK_PREWARM && sh[0] && sh[2]) vka_rc_geom_met(sh[0], sh[2]);
    if (linked && !once) opt_queue(g, sh, lay, k);
    if (mode == MK_FRAME) frame_slow_line(sh, t_make, probe_ns, st_probe, link_ns, st_link, whole_ns, st_whole,
                                          wait && async_threads() > 0 ? ", for a draw that may not be skipped (its targets were not drawn in the frames before)" : "");
    return 1;
}
static void async_wake(void) { pthread_mutex_lock(&g_as_mu); pthread_cond_broadcast(&g_as_cv); pthread_mutex_unlock(&g_as_mu); }   // Lichii: the shutdown (vka_thread)
static void *async_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-psoasync");
    t_how = " (asynchronous)";
    // EglantinePS5 (cold-pso2; DM_VK_ASYNC_NICE, read at the start, default 1; 0 = the default priority as before): under the game's threads, as the other compile
    // threads. At the default priority (700, the game's, FIFO) four of them compiling for hundreds of ms each held the three CPUs every secondary thread shares:
    // bench-n-2p's menu at 53.7 s, 4 compiles running (a 725 ms pre-rasterization library among them), the game presented nothing for 880 ms with the replay idle
    // (751 ms) and its window fell to 88.5 %. Their draws are skipped meanwhile; a draw that may not be skipped and waits for one raises it (busy_wait,
    // DM_VK_BOOST). The PS5 port also gives them the idle back core (headless/performance.cpp, with the spare shader-ahead workers)
    if (VKA_ENV("DM_VK_ASYNC_NICE", 1) > 0) setpriority(PRIO_PROCESS, 0, 10);
    for (;;) {
        if (pause_point()) break;
        if (!__atomic_load_n(&g_as_head, __ATOMIC_RELAXED)) eden_heap_thread_idle();   // (EglantinePS5: about to wait; a hint read, outside the lock)
        pthread_mutex_lock(&g_as_mu);
        while (!g_as_head && !vka_leaving()) pthread_cond_wait(&g_as_cv, &g_as_mu);
        if (!g_as_head) { pthread_mutex_unlock(&g_as_mu); break; }
        pthread_mutex_unlock(&g_as_mu);
        vka_cpu_gate_in(0);   // (EglantinePS5, DM_VK_CPU_GATE)
        pthread_mutex_lock(&g_as_mu);
        if (!g_as_head) { pthread_mutex_unlock(&g_as_mu); vka_cpu_gate_out(); continue; }
        async_job *j = g_as_head; g_as_head = j->next; if (!g_as_head) g_as_tail = &g_as_head;
        pthread_mutex_unlock(&g_as_mu);
        uint64_t t0 = now_ns();
        if (j->cs) cs_make(j->g, j->cs, &j->lay, MK_ASYNC, j->queued);   // (EglantinePS5, DM_VK_MESH_CS_ASYNC)
        else gfx_make(j->g, &j->fk, j->len, j->fk.sh, &j->lay, &j->fk.k, MK_ASYNC, 0);
        uint64_t t1 = now_ns(), d = t1 - t0; atomic_fetch_add(&g_async_made, 1); atomic_fetch_add(&g_async_ns, d);
        vka_pipeline_notify(1);
        if (t1 - j->queued > 1000000000ull) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 50) VLOG("pipeline made asynchronously %.1f s after its first draw (%.0f ms making it): its draws were skipped meanwhile", (t1 - j->queued) / 1e9, d / 1e6); }
        free(j);
        vka_cpu_gate_out();
    }
    return NULL;
}
static int g_as_threads;
static void async_start(void) {
    for (int i = 0; i < async_threads(); i++) if (!vka_thread(async_main, NULL, async_wake)) g_as_threads++;
    VLOG("pipelines the frame path would compile: made on %d asynchronous threads, their draws skipped until then", g_as_threads);
}
static pthread_once_t g_as_once = PTHREAD_ONCE_INIT;   // (EglantinePS5: shared with cs_queue)
static void async_queue(gval *g, const gkey_full *fk, size_t len, const vka_layout *lay) {
    pthread_once(&g_as_once, async_start);
    const int started = g_as_threads;
    async_job *j = calloc(1, sizeof *j);
    if (j) { j->g = g; memcpy(&j->fk, fk, len); j->len = len; j->lay = *lay; j->queued = now_ns(); }
    if (!j || !started) {   // no thread: made here, as before
        free(j); gfx_make(g, fk, len, fk->sh, lay, &fk->k, MK_ASYNC, 0); return;
    }
    vka_pipeline_notify(0);
    pthread_mutex_lock(&g_as_mu); *g_as_tail = j; g_as_tail = &j->next; pthread_cond_signal(&g_as_cv); pthread_mutex_unlock(&g_as_mu);
}
// The frame path needs g (busy) for a draw it does not skip: a build still queued is made here, one in progress (or a prewarm thread's) waited for
static void async_claim(gval *g) {
    atomic_fetch_add_explicit(&g_async_claimed, 1, memory_order_relaxed);
    for (;;) {
        probe_job *pj = NULL;   // EglantinePS5 (DM_VK_PSO_PROBE_BG): a probe still queued is made here, as a queued build is
        pthread_mutex_lock(&g_pb_mu);
        for (probe_job **pp = &g_pb_head; *pp; pp = &(*pp)->next) if ((*pp)->g == g) { pj = *pp; *pp = pj->next; if (!*pp) g_pb_tail = pp; break; }
        pthread_mutex_unlock(&g_pb_mu);
        if (pj) {
            pso_lock(); g->probing = 0; pthread_mutex_unlock(&g_mu);
            gfx_make(g, &pj->fk, pj->len, pj->fk.sh, &pj->lay, &pj->fk.k, MK_FRAME, 1); vka_pipeline_notify(1); free(pj); return;
        }
        pthread_mutex_lock(&g_as_mu);
        async_job *j = NULL;
        for (async_job **pp = &g_as_head; *pp; pp = &(*pp)->next) if ((*pp)->g == g) { j = *pp; *pp = j->next; if (!*pp) g_as_tail = pp; break; }
        pthread_mutex_unlock(&g_as_mu);
        if (j) { if (j->cs) cs_make(g, j->cs, &j->lay, MK_FRAME, j->queued); else gfx_make(g, &j->fk, j->len, j->fk.sh, &j->lay, &j->fk.k, MK_FRAME, 1);
                 vka_pipeline_notify(1); free(j); return; }
        pso_lock();
        if (g->busy && g->probing) {   // (a probe thread has it: its answer, then the queues again)
            const uint64_t t0 = now_ns(); const int wtid = g->tid, tok = vka_boost(wtid);
            pthread_cond_wait(&g_busy_cv, &g_mu); pthread_mutex_unlock(&g_mu);
            vka_unboost(wtid, tok); vka_wait_note(VKA_W_PSO, now_ns() - t0, tok);
            continue;
        }
        if (g->busy) busy_wait(g);
        pthread_mutex_unlock(&g_mu);
        return;
    }
}
static gval *gfx_obtain(const gkey_full *fk, uint64_t h, size_t len, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k, int prewarm, int wait, int *made) {
    *made = 0;
    pso_lock();
    gval *g = km_get(&g_gfx, fk, h);
    const int again = g && gval_again(g);
    if (g && !again) {
        if (g->busy && (prewarm || async_threads() > 0)) {   // (the frame path skips its draws, gval_use, unless it waits)
            pthread_mutex_unlock(&g_mu);
            if (prewarm) return NULL;
            if (wait) async_claim(g);
            return g;
        }
        if (g->busy) busy_wait(g);
        pthread_mutex_unlock(&g_mu);
        return g;
    }
    if (!again) g = calloc(1, sizeof *g);
    g->busy = 1; g->pw = (uint8_t)(prewarm != 0); g->tid = gettid(); if (!again) km_put(&g_gfx, fk, h, g);
    pthread_mutex_unlock(&g_mu);
    gfx_make(g, fk, len, sh, lay, k, prewarm ? MK_PREWARM : MK_FRAME, wait);
    *made = 1;
    return g;
}
static inline VkPipeline gval_use(gval *g) {
    if (!g) return VK_NULL_HANDLE;
    if (__atomic_load_n(&g->linked, __ATOMIC_ACQUIRE)) atomic_fetch_add_explicit(&g_hy_draws, 1, memory_order_relaxed);
    VkPipeline p = __atomic_load_n(&g->p, __ATOMIC_ACQUIRE);
    if (!p && __atomic_load_n(&g->busy, __ATOMIC_ACQUIRE)) atomic_fetch_add_explicit(&g_async_skips, 1, memory_order_relaxed);   // (Lichii: being made off the frame path)
    return p;
}
// EglantinePS5: the last-key memo of one recording thread (vka_gfx_pipeline_m: a second draw instance on a worker thread passes its own)
typedef struct vka_pipe_memo { gkey_full fk, last; gval *last_g; int last_nowait; } vka_pipe_memo;   // last_nowait: the last key's draws are skipped, never waited for (DM_VK_ASYNC_BIG_WORDS)
VkPipeline vka_gfx_pipeline_m(struct vka_pipe_memo **pm, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k, int wait);
static struct vka_pipe_memo *g_pmemo_main;   // (vka_gfx_pipeline's: the main draw instance's, vka_draw.c)
VkPipeline vka_gfx_pipeline(vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k, int wait) {
    return vka_gfx_pipeline_m(&g_pmemo_main, sh, lay, k, wait);
}
VkPipeline vka_gfx_pipeline_m(struct vka_pipe_memo **pm, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k, int wait) {
    if (!*pm && !(*pm = calloc(1, sizeof **pm))) return VK_NULL_HANDLE;
    gkey_full *const fkp = &(*pm)->fk, *const lastp = &(*pm)->last; gval **const last_gp = &(*pm)->last_g;
    (*pm)->last_nowait = 0;
    if (wait == 1 && async_threads() > 0 && big_vs(0, sh)) {   // (2, DM_VK_KEEP_WRITES: made here whatever its size; EglantinePS5, DM_VK_ASYNC_BIG_WORDS: skipped while it is made, as a draw into targets drawn before)
        wait = 0; (*pm)->last_nowait = 1;
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VLOG("a draw that may not be skipped is left to the asynchronous threads: vertex %016llx has %u SPIR-V words (DM_VK_ASYNC_BIG_WORDS)", (unsigned long long)sh[0]->key, sh_words(sh[0]));
    }
#define fk (*fkp)
#define last (*lastp)
#define last_g (*last_gp)
    // With vertex input dynamic state the key's static vertex input (va, vb: two thirds of it) stays zero: only what comes before it is hashed and compared with the
    // previous draw's key (draws in a row often share their pipeline). The entry's pipeline is read at each draw: the optimized one replaces a linked one in place
    size_t len = k->vin_static ? sizeof fk : offsetof(gkey_full, k.va);
    memset(&fk, 0, len);   // (the rest stays zero: vin_static is the device's, the same for every key)
    memcpy(fk.sh, sh, sizeof fk.sh); fk.layout = lay->layout; memcpy(&fk.k, k, len - offsetof(gkey_full, k));
    if (last_g && !memcmp(&fk, &last, len) && !gval_again(last_g)) {
        if (wait && __atomic_load_n(&last_g->busy, __ATOMIC_ACQUIRE)) async_claim(last_g);
        return gval_use(last_g);
    }
    int made;
    gval *g = gfx_obtain(&fk, fnv(&fk, len, 1469598103934665603ull), len, sh, lay, k, 0, wait, &made);
    memcpy(&last, &fk, len); last_g = g;
    return gval_use(g);
#undef fk
#undef last
#undef last_g
}
// EglantinePS5 (vka_draw.c DM_VK_DIRTY): for a draw whose key, shaders and layout are known to be those of the memo's last call (nothing of them dirty since): that call's
// hit above without building and comparing the key (the entry's pipeline is still read now: an optimized one may have replaced the linked one). No last entry: none
VkPipeline vka_gfx_pipeline_last_m(struct vka_pipe_memo **pm, int wait);
VkPipeline vka_gfx_pipeline_last_m(struct vka_pipe_memo **pm, int wait) {
    gval *g = *pm ? (*pm)->last_g : NULL;
    if (!g) return VK_NULL_HANDLE;
    if (wait && !(*pm)->last_nowait && __atomic_load_n(&g->busy, __ATOMIC_ACQUIRE)) async_claim(g);
    return gval_use(g);
}
VkPipeline vka_gfx_pipeline_last(int wait) { return vka_gfx_pipeline_last_m(&g_pmemo_main, wait); }

// ---------- Compute pipelines ----------
// EDEN_NX2_CS_WARP32=0 (env.txt): no subgroup size pin (vk_nvn_direct_shaders.cpp then writes warp ops for any size, as before)
static int vka_cs_warp32(void) {
    static int on = -1;
    if (on < 0) { const char *v = getenv("EDEN_NX2_CS_WARP32"); on = !(v && *v == '0'); }
    return on;
}
// Compute program cs's pipeline in layout lay (cs_make, cs_obtain's cache-only try, vka_cs_ahead_shader). EglantinePS5: flags added (the cache-only try's
// FAIL_ON_PIPELINE_COMPILE_REQUIRED), in cache pc (an asynchronous thread's: bg_cache, as its graphics pipelines)
static _Thread_local int t_cs_hit;   // (EglantinePS5) whether the pipeline cache had cs_create's last one
static VkResult cs_create(vka_shader *cs, const vka_layout *lay, const char *what, VkPipeline *p, VkPipelineCreateFlags flags, VkPipelineCache pc) {
    const vka_cs_ref *const ref = cs->mods[DMSH_VK_MOD_BASE] ? NULL : vka_mod_ref(cs->lib, vka_shlib_module(cs->lib, cs->e, DMSH_VK_MOD_BASE)); if (!cs->mods[DMSH_VK_MOD_BASE] && !ref) { *p = VK_NULL_HANDLE; VRED_ONCE("compute program %016llx: asked for a second pipeline after its module went (DM_VK_CS_MOD_FREE)", (unsigned long long)cs->key); return VK_ERROR_UNKNOWN; }
    int spill = 0;   // shared memory in the spill buffer (vka_draw.c spill_dispatch): dispatched in parts with a base workgroup
    for (unsigned i = 0; i < cs->e->bind_count; i++) if (cs->b[i].kind == DMSH_VK_KIND_SHARED_SPILL) spill = 1;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .flags = (spill ? VK_PIPELINE_CREATE_DISPATCH_BASE_BIT : 0) | flags, .layout = lay->layout,
        .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cs->mods[DMSH_VK_MOD_BASE], .pName = "main"}};
    VkPipelineShaderStageModuleIdentifierCreateInfoEXT idi = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT, NULL, ref ? ref->idn : 0, ref ? ref->id : NULL}; if (ref) { ci.stage.pNext = &idi; ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT; }
    // EglantinePS5: a program with subgroup operations runs in subgroups of the lanes its library was built for (header subgroup_size; 32 for
    // the recompiler's, whose warp ops vk_nvn_direct_shaders.cpp then writes for 32 lanes) where the device lets compute pin it
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo pin = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, (void *)ci.stage.pNext,
                                                              cs->lib->h->subgroup_size ? cs->lib->h->subgroup_size : 32};
    if ((cs->e->flags & DMSH_VK_F_SUBGROUP) && (V.subgroup_req_stages & VK_SHADER_STAGE_COMPUTE_BIT) && V.subgroup_min <= pin.requiredSubgroupSize &&
        pin.requiredSubgroupSize <= V.subgroup_max && vka_cs_warp32())
        ci.stage.pNext = &pin;
    int bs = build_begin(what, cs->key, 0); VkPipelineCreationFeedback fb = {0};
    VkPipelineCreationFeedbackCreateInfo fbi = {VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pNext = ci.pNext, .pPipelineCreationFeedback = &fb};
    ci.pNext = &fbi;
    *p = VK_NULL_HANDLE;
    VkResult r = vk.vkCreateComputePipelines(V.dev, pc, 1, &ci, NULL, p);
    t_cs_hit = !r && FB_HIT(fb);
    build_end(bs);
    if (r != VK_SUCCESS && *p) { vk.vkDestroyPipeline(V.dev, *p, NULL); *p = VK_NULL_HANDLE; }   // (a cache-only miss answers VK_PIPELINE_COMPILE_REQUIRED with no pipeline)
    return r;
}
// EglantinePS5 (DM_VK_CS_AHEAD_WAIT, live, default 1; 0: as before): the compute pipelines being compiled now, by their module's content (mod_cid). A pipeline made ahead
// is another shader object than the dispatch's, so g_cs did not know of it: in an adventure game (oot389c) a program of 106,864 words was being compiled ahead as its dispatch compiled it again
// for 2.4 s, and two background threads each compiled the same two programs beside it. Now a dispatch waits for the one in progress, its thread raised (then the pipeline
// cache has it), and a background thread leaves out what another one is at. All under g_mu, g_busy_cv at each end
static struct { uint64_t cid; int tid; } g_csip[16];
static _Atomic uint64_t g_csip_n[3];   // waited for, ns; left out
// The slot this thread now holds for content cid, or -1 (none kept: compile anyway); -2 with wait 0: another thread is at it. waited: ns
static int csip_enter(uint64_t cid, int wait, uint64_t *waited) {
    if (!cid || VKA_ENV("DM_VK_CS_AHEAD_WAIT", 1) <= 0) return -1;
    int slot;
    pso_lock();
    for (;;) {
        int at = -1; slot = -1;
        for (int i = 0; i < 16; i++) { if (g_csip[i].cid == cid) at = i; else if (!g_csip[i].cid && slot < 0) slot = i; }
        if (at < 0) break;
        if (!wait) { pthread_mutex_unlock(&g_mu); atomic_fetch_add(&g_csip_n[2], 1); return -2; }
        const uint64_t t0 = now_ns();
        const int tid = g_csip[at].tid, tok = vka_boost(tid);
        while (g_csip[at].cid == cid && g_csip[at].tid == tid) { pthread_cond_wait(&g_busy_cv, &g_mu); pso_owned(); }
        vka_unboost(tid, tok);
        const uint64_t dt = now_ns() - t0; *waited += dt;
        atomic_fetch_add(&g_csip_n[0], 1); atomic_fetch_add(&g_csip_n[1], dt); vka_wait_note(VKA_W_PSO, dt, tok);
    }
    if (slot >= 0) { g_csip[slot].cid = cid; g_csip[slot].tid = (int)gettid(); }
    pthread_mutex_unlock(&g_mu);
    return slot;
}
static void csip_leave(int slot) {
    if (slot < 0) return;
    pso_lock(); g_csip[slot].cid = 0; g_csip[slot].tid = 0; pthread_cond_broadcast(&g_busy_cv); pthread_mutex_unlock(&g_mu);
}
#include "vka_pso_csfast.inc"   // (EglantinePS5, DM_VK_CS_FAST_WORDS)
typedef struct { vka_shader *cs; VkPipelineLayout layout; } ckey;
static kmap g_cs = {.klen = sizeof(ckey)};
// EglantinePS5 (DM_VK_MESH_CS_ASYNC, read once, default 1; 0 = as before): the mesh emulation's compute programs (vka_draw.c memu_stage) were compiled on the frame
// path. An adventure game (runs ootplay91/92, the same route twice): "mesh emulation: a program's compute pipeline took 261.6 ms" at 277 s, 60 ms at 287 s, 50 + 30 + 28 ms
// at 293 s, 53 ms at 294 s and 251 ms at 329 s, in BOTH runs at the same moments (frames of 295-352 ms, "pipelines 250-290 ms"): their keys stay out of the prewarm
// list (pw_note: a mesh emulation shader is made at its draw only), the whole cache file is written at the first save (~200 s) and then only every
// DM_VK_PCACHE_SAVE_S (300 s), so what a run met after its first save is never in vk_pipelines.bin when it is killed, and the frame path does not read Mesa's disk
// cache (DM_VK_PSO_NODISK), which has them: the graphics pipelines of the same draws, made on the asynchronous threads (which read it), were 14 misses in the first run
// and 1 in the second. Now, for a draw that may be skipped (its targets were drawn in the frames before, as a graphics pipeline's draws: vka_draw.c R.again), the frame path
// tries the cache's pipeline only (FAIL_ON_PIPELINE_COMPILE_REQUIRED: memory, a fraction of a millisecond) and leaves a miss to the asynchronous threads, which read the
// disk cache (a hit from the second run on) or compile there; the emulated draw is skipped meanwhile (it was skipped anyway until its graphics pipeline was made
// asynchronously). A draw that may not be skipped takes a queued build back and makes it, or waits for one in progress (async_claim), as before
static _Atomic uint64_t g_ea_made;   // (EglantinePS5, DM_VK_EMU_PREWARM: the kept emulations' compute pipelines vk-emuahead made, below)
static _Atomic uint64_t g_csf[6];   // (EglantinePS5) compute pipelines made on the frame path, ns; of them the mesh emulation's, ns; of those, with a disk cache read (DM_VK_MESH_CS_DISK), ns
static int cs_async_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_MESH_CS_ASYNC", 0) > 0; return v && async_threads() > 0; }
static _Atomic uint64_t g_csa_try, g_csa_hit, g_csa_try_ns, g_csa_queued, g_csa_made, g_csa_made_ns, g_csa_skips, g_csa_claimed;
// Makes g's compute pipeline (g busy, in the map): mode MK_FRAME (the frame path, its time the frame's), MK_PREWARM, MK_ASYNC (an asynchronous thread, bg_cache);
// queued: when its job was queued (MK_ASYNC, or one the frame path took back), else 0
static void cs_make(gval *g, vka_shader *cs, const vka_layout *lay, int mode, uint64_t queued) {
    pc_open();
    if (g->tid != (int)gettid()) { pso_lock(); g->tid = (int)gettid(); pthread_mutex_unlock(&g_mu); }   // (the thread a waiter raises, busy_wait)
    const int prewarm = mode == MK_PREWARM, frame = mode == MK_FRAME;
    uint64_t t0 = now_ns();
    VkPipeline p = VK_NULL_HANDLE; VkResult r; int over = 0, fast = 0;   // fast: DM_VK_CS_FAST_WORDS
    // Shared memory past the device's limit is invalid usage (the driver may refuse, crash or run it with less). The translator keeps a program's shared memory past
    // DMSH_VK_SHARED_MAX in a storage buffer (DMSH_VK_KIND_SHARED_SPILL), and e->shared is then what stays in workgroup memory; a program still over this device's
    // limit (a library built before the spill, or a device under DMSH_VK_SHARED_MAX) is not made and its dispatches are skipped. docs/reference/shaders.md "Compute
    // programs over the device's shared memory". DM_VK_CS_SHARED_OVER=1 makes them anyway (an A/B: what the driver does with them)
    uint32_t smax = V.props.limits.maxComputeSharedMemorySize;
    if (smax && cs->e->shared > smax && !VKA_ENV("DM_VK_CS_SHARED_OVER", 0)) {
        r = VK_ERROR_FEATURE_NOT_PRESENT; over = 1;
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VRED("compute program %016llx takes %u bytes of shared memory, the device at most %u: not made, its dispatches are skipped (the first 16 are logged; the count is in the pipeline line)", (unsigned long long)cs->key, cs->e->shared, smax);
    } else {
        // (EglantinePS5, DM_VK_MESH_CS_DISK, live, default 1; 0: off) the frame path's pipeline of a mesh emulation program made from an earlier run's records
        // (nvn_recompile.c DM_RC_EMU_KEEP: mesh_emu 2) reads Mesa's disk cache for this one lookup (DM_VK_PSO_NODISK keeps the replay thread off it): the run
        // that kept the records compiled this same SPIR-V and its pipeline went into the disk cache, so this is a read of a few ms where the compile was
        // 50-260 ms (an adventure game). Normally the boot's vk-emuahead made it already (DM_VK_EMU_PREWARM) and this is not reached; a first run's programs
        // (mesh_emu 1) stay off the disk cache, compiled here as before
        const int disk = frame && cs->mesh_emu == 2 && t_nodisk && eden_radv_private_radv_ps5_eden_pcache_thread_nodisk && VKA_ENV("DM_VK_MESH_CS_DISK", 1) > 0;
        if (disk) eden_radv_private_radv_ps5_eden_pcache_thread_nodisk(0);
        uint64_t waited = 0; const int ip = csip_enter(mod_cid(cs, DMSH_VK_MOD_BASE), 1, &waited);   // (EglantinePS5, DM_VK_CS_AHEAD_WAIT)
        r = frame && !disk ? cs_create_soon(cs, lay, "compute pipeline", &p, &fast) : cst_take(cs, lay, &p) ? VK_SUCCESS : cs_create(cs, lay, mode == MK_ASYNC ? "compute pipeline (asynchronous)" : disk ? "compute pipeline (disk cache read)" : "compute pipeline", &p, 0, mode == MK_ASYNC ? bg_cache() : g_pc);
        csip_leave(ip); if (!r && p && !fast) vka_shader_cs_done(cs);
        if (frame && !r) { void vka_rc_ahead_met(uint64_t key, int hit); vka_rc_ahead_met(cs->key, (t_cs_hit != 0) | (sh_words(cs) >= 16000 ? 2 : 0)); }
        if (waited) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64)
            VLOG("compute pipeline %016llx: its dispatch waited %.1f ms for the one being made ahead (DM_VK_CS_AHEAD_WAIT), then %.1f ms, pipeline cache %s", (unsigned long long)cs->key,
                 waited / 1e6, (now_ns() - t0 - waited) / 1e6, t_cs_hit ? "hit" : "miss"); }
        if (disk) eden_radv_private_radv_ps5_eden_pcache_thread_nodisk(1);
        if (disk) { atomic_fetch_add(&g_csf[4], 1); atomic_fetch_add(&g_csf[5], now_ns() - t0); }
    }
    const uint64_t dns = now_ns() - t0;
    if (frame) { atomic_fetch_add(&g_csf[0], 1); atomic_fetch_add(&g_csf[1], dns); if (cs->mesh_emu) { atomic_fetch_add(&g_csf[2], 1); atomic_fetch_add(&g_csf[3], dns); } }
    if (frame && cs->mesh_emu && !over) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64)   // (EglantinePS5: each one, so a second run can show none)
        VLOG("mesh emulation compute pipeline %016llx made on the frame path in %.1f ms (%s)", (unsigned long long)cs->key, dns / 1e6,
             cs->mesh_emu == 2 ? (t_nodisk && VKA_ENV("DM_VK_MESH_CS_DISK", 1) > 0 ? "its emulation kept from an earlier run, not made ahead: Mesa's disk cache read for it, DM_VK_MESH_CS_DISK" : "its emulation kept from an earlier run, not made ahead")
                                : "an emulation translated in this run: compiled, or from the pipeline cache's memory"); }
    pso_lock();
    if (over) { p = VK_NULL_HANDLE; g_ncs_over++; } else if (r) { p = VK_NULL_HANDLE; g_nfail++; } else { g_ncs++; g_made++; if (frame) g_frame_made++; }
    g_create_ms += dns / 1e6; if (frame) { g_create_ns += dns; pso_frame_note(dns); }
    __atomic_store_n(&g->again_ns, !p && !over && vka_no_memory_take() ? now_ns() + 1000000000ull : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g->p, p, __ATOMIC_RELEASE); g->busy = 0; pthread_cond_broadcast(&g_busy_cv);
    pthread_mutex_unlock(&g_mu);
    if (fast) cs_good_queue(g, cs, lay);
    if (mode == MK_ASYNC) { atomic_fetch_add(&g_csa_made, 1); atomic_fetch_add(&g_csa_made_ns, dns); }
    if (r && !over) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VRED("compute pipeline %016llx: %d; its dispatches are skipped", (unsigned long long)cs->key, r); }
    // (EglantinePS5, DM_VK_LIB_TRACE_MS: as a slow stage library's line, lh_line; frame 336 of mkw388 was one program for 1275 ms, and its hitch line named none)
    if (frame && !r && lh_ms() > 0 && dns >= (uint64_t)lh_ms() * 1000000ull) { static _Atomic uint64_t turn[2]; if (vka_log_turn(turn, 64, 32))
        VLOG("slow compute pipeline on the frame path (DM_VK_LIB_TRACE_MS): %016llx (%u SPIR-V words) made in %.1f ms, pipeline cache %s%s", (unsigned long long)cs->key, sh_words(cs), dns / 1e6, t_cs_hit ? "hit" : "miss", fast ? ", without optimization (DM_VK_CS_FAST_WORDS)" : ""); }
    { double ms_ = dns / 1e6; static _Atomic int n;
      if (!r && (ms_ > 50 || (queued && mode == MK_ASYNC && ms_ > 5)) && atomic_fetch_add(&n, 1) < 200)
          VLOG("compute pipeline %016llx took %.0f ms%s", (unsigned long long)cs->key, ms_, prewarm ? " (prewarm)" : mode == MK_ASYNC ? " (asynchronous: off the frame path, its emulated draws skipped meanwhile, DM_VK_MESH_CS_ASYNC)"
                                                                                       : queued ? " (taken back from the asynchronous threads by a draw that may not be skipped)" : ""); }
    if (queued && mode == MK_ASYNC) { static _Atomic int n; const uint64_t w = now_ns() - queued; if (w > 100000000ull && atomic_fetch_add(&n, 1) < 50)
        VLOG("mesh emulation: compute pipeline %016llx made asynchronously %.0f ms after its first draw (%.0f ms making it): its draws were skipped meanwhile (DM_VK_MESH_CS_ASYNC)", (unsigned long long)cs->key, w / 1e6, dns / 1e6); }
    if (!prewarm && !over) { vka_shader *s5[5] = {cs, NULL, NULL, NULL, NULL}; pw_note(1, s5, "", 0); }   // (one not made stays out of the prewarm list)
}
// (EglantinePS5, DM_VK_MESH_CS_ASYNC) g's build to the asynchronous threads (made here when there is none)
static void cs_queue(gval *g, vka_shader *cs, const vka_layout *lay) {
    pthread_once(&g_as_once, async_start);
    async_job *j = g_as_threads ? calloc(1, sizeof *j) : NULL;
    if (!j) { cs_make(g, cs, lay, MK_FRAME, 0); return; }
    j->g = g; j->cs = cs; j->lay = *lay; j->queued = now_ns();
    atomic_fetch_add(&g_csa_queued, 1);
    vka_pipeline_notify(0);
    pthread_mutex_lock(&g_as_mu); *g_as_tail = j; g_as_tail = &j->next; pthread_cond_signal(&g_as_cv); pthread_mutex_unlock(&g_as_mu);
}
// skip_ok (DM_VK_MESH_CS_ASYNC): the caller's dispatch may be skipped while the pipeline is made off the frame path (VK_NULL_HANDLE then, *made 0)
#include "vka_pso_cs.inc"
VkPipeline vka_cs_pipeline(vka_shader *cs, const vka_layout *lay) { int made; return cs_obtain(cs, lay, 0, &made, 0); }
// EglantinePS5 (DM_VK_MESH_CS_ASYNC): a dispatch that may be skipped while its pipeline is made off the frame path; *pending = 1 when it is (VK_NULL_HANDLE then)
VkPipeline vka_cs_pipeline_skip(vka_shader *cs, const vka_layout *lay, int skip_ok, int *pending) {
    int made; VkPipeline p = cs_obtain(cs, lay, 0, &made, skip_ok);
    *pending = 0;
    if (!p && skip_ok) {   // (a failed one is not busy: not pending, its draw skipped as before)
        ckey k; memset(&k, 0, sizeof k); k.cs = cs; k.layout = lay->layout;
        pso_lock(); gval *g = km_get(&g_cs, &k, fnv(&k, sizeof k, 1469598103934665603ull)); *pending = g && g->busy; pthread_mutex_unlock(&g_mu);
    }
    return p;
}
// (EglantinePS5, DM_VK_MESH_CS_ASYNC) for the 600-present line: cache-only tries (hits, time), builds queued, made (time), dispatches skipped, taken back
void vka_cs_async_line(char *out, size_t n) {
    snprintf(out, n, "mesh emulation compute pipelines (DM_VK_MESH_CS_ASYNC=%d): cache-only tries on the frame path %llu (%llu hits, %.1f ms), left to the asynchronous threads %llu (%llu made there, %.0f ms), draws skipped meanwhile %llu, taken back by draws that may not be skipped %llu",
             cs_async_on(), (unsigned long long)atomic_load(&g_csa_try), (unsigned long long)atomic_load(&g_csa_hit), atomic_load(&g_csa_try_ns) / 1e6, (unsigned long long)atomic_load(&g_csa_queued),
             (unsigned long long)atomic_load(&g_csa_made), atomic_load(&g_csa_made_ns) / 1e6, (unsigned long long)atomic_load(&g_csa_skips), (unsigned long long)atomic_load(&g_csa_claimed));
    // (EglantinePS5, DM_RC_EMU_KEEP / DM_VK_EMU_PREWARM / DM_VK_MESH_CS_DISK: what a second run should show as 0 are the mesh emulation's frame-path compiles and translations)
    unsigned e[6]; vka_rc_emu_counts(e);
    const size_t k = strlen(out);
    if (k < n) snprintf(out + k, n - k, "; compute pipelines made on the frame path so far %llu (%.1f ms), of them the mesh emulation's %llu (%.1f ms; from kept records with a disk cache read, "
                                        "DM_VK_MESH_CS_DISK: %llu, %.1f ms); mesh emulations translated now %u, made from kept records at a draw %u, made ahead at boot %u (%u of them drawn, "
                                        "their compute pipelines %llu made ahead), their pixel shaders translated now %u, kept %u (DM_RC_EMU_KEEP)",
                        (unsigned long long)atomic_load(&g_csf[0]), atomic_load(&g_csf[1]) / 1e6, (unsigned long long)atomic_load(&g_csf[2]), atomic_load(&g_csf[3]) / 1e6,
                        (unsigned long long)atomic_load(&g_csf[4]), atomic_load(&g_csf[5]) / 1e6, e[0], e[1], e[2], e[3], (unsigned long long)atomic_load(&g_ea_made), e[4], e[5]);
}
// ---------- EglantinePS5 (DM_VK_EMU_PREWARM, read once, default 1; 0: off; with DM_RC_EMU_KEEP): the kept mesh emulations' compute pipelines made at boot ----------
// One thread (vk-emuahead, nice 10, started with the prewarm) makes every mesh emulation an earlier run kept (nvn_recompile.c vka_rc_emu_ahead: no translation, the
// shaders the draws will find) and their compute pipelines as the prewarm makes its keys (cs_obtain, the pipeline map the draws look in; this thread reads Mesa's disk
// cache, which the run that kept them filled): long before the game draws with them (an adventure game: the first mesh draws ~197 s), the frame path then finds them made
static void *emu_ahead_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-emuahead");
    setpriority(PRIO_PROCESS, 0, 10);
    const uint64_t t0 = now_ns();
    vka_shader **cs = NULL; const unsigned n = vka_rc_emu_ahead(&cs);
    const uint64_t t1 = now_ns();
    unsigned made = 0, had = 0, none = 0;
    for (unsigned i = 0; i < n; i++) {
        if (pause_point()) break;
        vka_pipeline_notify(0);
        vka_prio_poll();
        vka_shader *sh[VKA_NSTAGE] = {0}; sh[5] = cs[i];
        vka_layout lay; int m = 0;
        if (vka_layout_of(sh, 1, &lay) && cs_obtain(cs[i], &lay, 1, &m, 0)) { if (m) { made++; atomic_fetch_add(&g_ea_made, 1); } else had++; } else none++;
        vka_pipeline_notify(1);
        setpriority(PRIO_PROCESS, 0, 10);   // (back under the game's threads if a waiting frame path raised it, busy_wait)
    }
    free(cs);
    if (n) VLOG("mesh emulations kept from earlier runs (DM_RC_EMU_KEEP, DM_VK_EMU_PREWARM): made in %.0f ms with %u compute programs; their pipelines on vk-emuahead in %.0f ms: %u made, %u there already, %u not made",
                (t1 - t0) / 1e6, n, (now_ns() - t1) / 1e6, made, had, none);
    return NULL;
}
static void emu_ahead_start(void) {
    if (VKA_ENV("DM_VK_EMU_PREWARM", 1) <= 0) return;
    if (vka_thread(emu_ahead_main, NULL, NULL)) VRED("DM_VK_EMU_PREWARM: no thread: the kept mesh emulations are made at their first draws");
}

// Lichii: graphics pipeline libraries of the kept translations (nvn_recompile.c, the shaders this title showed in earlier runs) made ahead from the device's start on
// two background threads (nice 10), each only to fill the pipeline and driver caches and destroyed: a vertex / pixel shader pair the frame path has not met then
// compiles neither stage, the libraries it makes hit the pipeline cache and only the fast link is new. With the pixel shader's resources in a set of their own
// (layout_slow) a stage library depends on its shader and a few state bits only:
// - pre-rasterization (the vertex shader; tessellation and geometry pipelines and mesh pipelines are made whole): the GL depth constant (gl_depth), depth clamp, polygon
//   mode, the vertex inputs retyped for integer formats (vin_u / vin_s), the device's vertex input dynamic state;
// - fragment shader: the module variant (DMSH_VK_MOD_*, outputs retyped for integer targets), the alpha test function, samples, alpha to coverage.
// Each is made in its most common state (GL depth on, no clamp, fill, 1 sample, no alpha to coverage, no alpha test, the base module). The prewarm list's pipelines
// are made whole by prewarm. A library a draw needs first is made by its frame path
typedef struct { uint64_t key, vin; uint8_t part; } ahead_item;   // part 1 pre-rasterization (key: a vertex shader; vin: its input types), 2 fragment shader, 5 a compute program's pipeline (EglantinePS5)
static ahead_item *g_la; static uint32_t g_la_n; static _Atomic uint32_t g_la_next, g_la_done; static int g_la_threads; static uint64_t g_la_t0; static _Atomic uint64_t g_la_cpu_ns;
static void lib_default_key(vka_gkey *k) {
    k->samples = 1; k->gl_depth = 1; k->topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; k->vin_static = !V.vin_dyn;
    if (lib_keep_cap() > 0) { k->gl_depth = !vka_depth_zero(); k->sample_mask = 1; }   // (EglantinePS5, DM_VK_LIB_AHEAD_KEEP: as a draw's key has them, vka_draw.c)
}
// Made outside the library map and destroyed: only the caches keep it. scratch: s is given back after (vka_shader_scratch), so its layout is not kept by its address
static void lib_ahead_make(vka_shader *s, int part, const vka_gkey *k, int scratch) {
    if (!s) return;
    if (part == 2 && (s->e->flags & DMSH_VK_F_MESH_PRIM)) return;   // (valid only in a mesh pipeline, which is made whole)
    vka_shader *sh[VKA_NSTAGE] = {0}; sh[part == 1 ? 0 : 1] = s;
    vka_layout lay; memset(&lay, 0, sizeof lay);
    if (!(scratch ? layout_slow(sh, 0, &lay) && lay.layout : vka_layout_of(sh, 0, &lay))) return;
    pstate *P = malloc(sizeof *P);
    if (P && pstate_fill(P, sh, &lay, k)) { t_ahead = part; gpl_link(P, sh, k); t_ahead = 0; }
    free(P);
}
static void lib_ahead_one(const ahead_item *it) {
    // EglantinePS5 (DM_VK_CS_AHEAD_KEPT): a compute program goes into the map its dispatch looks in, as the prewarm's do: one that comes meanwhile waits for it
    if (it->part == 5) {
        vka_shader *sh[VKA_NSTAGE] = {0}, *s = sh[5] = vka_shader_by_key(it->key, 1, 0, 0);
        const uint32_t smax = V.props.limits.maxComputeSharedMemorySize;
        vka_layout lay; memset(&lay, 0, sizeof lay); int m;
        if (s && !(smax && s->e->shared > smax) && vka_layout_of(sh, 1, &lay)) (void)cs_obtain(s, &lay, 1, &m, 0);
        return;
    }
    vka_gkey k; memset(&k, 0, sizeof k); lib_default_key(&k);
    lib_ahead_make(vka_shader_by_key(it->key, k.gl_depth, 0, it->part == 1 ? it->vin : 0), it->part, &k, 0);
}
// Lichii: a speculative translation's compute pipeline, for the caches only (nvn_recompile.c spec_one): made and destroyed, so the first dispatch of the program makes
// its own from the pipeline and driver caches instead of compiling on the frame path when the two translations are the same. s is a vka_shader_scratch one
int vka_cs_ahead_shader(vka_shader *s) {
    if (!s) return 0;
    const uint32_t smax = V.props.limits.maxComputeSharedMemorySize;
    if (smax && s->e->shared > smax) return 0;   // (not made at its dispatch either: cs_obtain)
    vka_shader *sh[VKA_NSTAGE] = {0}; sh[5] = s;
    vka_layout lay; memset(&lay, 0, sizeof lay);
    if (!layout_slow(sh, 1, &lay) || !lay.layout) return 0;
    uint64_t waited = 0; const uint64_t cid = mod_cid(s, DMSH_VK_MOD_BASE); const int ip = !t_cs_soon && cst_has(cid) ? -2 : csip_enter(cid, 0, &waited);
    if (ip == -2) return cst_has(cid);   // (EglantinePS5: another thread is making it; or it is there, DM_VK_CS_STORE_MB)
    vka_pipeline_notify(0);
    pc_open();
    if (cst_ahead(s, &lay, cid)) { csip_leave(ip); vka_pipeline_notify(1); return 1; }
    VkPipeline p = VK_NULL_HANDLE;
    int fast; const VkResult r = t_cs_soon ? cs_create_soon(s, &lay, "compute pipeline (speculative)", &p, &fast) : cs_create(s, &lay, "compute pipeline (speculative)", &p, 0, g_pc);
    csip_leave(ip);
    const int warmed = r == VK_SUCCESS && p && g_pc;
    if (p) vk.vkDestroyPipeline(V.dev, p, NULL);
    vka_pipeline_notify(1);
    return warmed;
}
// A speculative translation's stage library in the most common state, for the caches only (nvn_recompile.c spec_main): part 1 a vertex shader, 2 a pixel shader;
// s is a vka_shader_scratch one
static _Thread_local int t_ahead_clamp;   // EglantinePS5 (DM_VK_SPEC_AGAIN)
void vka_lib_ahead_clamp(int on) { t_ahead_clamp = on; }
void vka_lib_ahead_shader(vka_shader *s, int part) {
    if (!gpl_on()) return;
    vka_gkey k; memset(&k, 0, sizeof k); lib_default_key(&k);
    if (t_ahead_clamp) k.depth_clamp = V.depth_clamp != 0;
    vka_pipeline_notify(0);
    lib_ahead_make(s, part, &k, 1);
    vka_pipeline_notify(1);
}
// EglantinePS5 (generic-first, DM_VK_SHADER_GENERIC_WORDS): vka_lib_ahead_shader for a large shader's speculative translation that is kept for its draw
// (nvn_recompile_ahead.inc gen_keep): the library goes into the library map and stays (DM_VK_LIB_AHEAD_KEEP's cap of the speculative ones), so the draw's link
// takes it, or waits for it while it is made, instead of compiling it again from the driver's caches or from nothing
void vka_lib_ahead_shader_keep(vka_shader *s, int part) {
    if (!gpl_on()) return;
    vka_gkey k; memset(&k, 0, sizeof k); lib_default_key(&k);
    vka_pipeline_notify(0);
    t_ahead_keep = 1;
    lib_ahead_make(s, part, &k, 1);
    t_ahead_keep = 0;
    vka_pipeline_notify(1);
}
// EglantinePS5 (DM_VK_GEOM_AHEAD, nvn_recompile_geom.inc): vka.h says what for. The state is the most common one (lib_default_key), as a role-playing game's draws had it (xc459: the
// libraries differed "in modules, stages, layout" only). A capturing geometry shader's pipeline (link) is linked as an asynchronous thread's: its four libraries go into the
// map as any link's do, and stay
int vka_lib_ahead_geom(vka_shader *vs, vka_shader *gs, uint32_t gs_in, int claim, int link) {
    if (!gpl_on() || !gs || lib_keep_cap() <= 0 || (g_pre_adapt & A_COMBINED)) return 0;
    if (atomic_load(&g_lib_kept) >= lib_keep_cap()) return -1;
    vka_gkey k; memset(&k, 0, sizeof k); lib_default_key(&k);
    if (gs_in) k.topo = (uint8_t)(gs_in == 1 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : gs_in <= 3 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);   // (vka_draw.c topo_class)
    vka_shader *sh[VKA_NSTAGE] = {0};
    if (vs) { sh[0] = vs; sh[2] = gs; k.gs_fx = claim != 0; } else sh[0] = gs;
    vka_layout lay; memset(&lay, 0, sizeof lay);
    if (!layout_slow(sh, 0, &lay) || !lay.layout) return 0;
    int made = 0;
    pstate *P = malloc(sizeof *P);
    vka_pipeline_notify(0);
    if (P && pstate_fill(P, sh, &lay, &k)) {
        // (the library first, counted and named as one made ahead; the link then finds it in the map)
        t_geom = 1; t_geom_words = sh_words(vs) + sh_words(gs);
        t_ahead = 1; t_ahead_keep = 1; gpl_link(P, sh, &k); t_ahead_keep = 0; t_ahead = 0;
        made = t_geom == 2 ? 1 : 2; t_geom = 0;
        if (link && vs && !k.vin_static && vka_discard_key() >= 2) { t_link_ahead = 1; (void)gpl_link(P, sh, &k); if (t_link_ahead == 2) made = 1; t_link_ahead = 0; }
    }
    free(P);
    vka_pipeline_notify(1);
    return made;
}
void vka_lib_geom_counts(uint64_t c[6]) { for (int i = 0; i < 6; i++) c[i] = atomic_load(&g_geom_c[i]); }
// EglantinePS5 (DM_VK_LIB_AHEAD_KEEP): the look-ahead's stage library (nvn_recompile_ahead.inc sa_lib) in the state of the draw it was met at, as vka_draw.c builds
// a draw's key (what a stage library depends on); without the switch as vka_lib_ahead_shader
// EglantinePS5 (cold-pso2): vka_lib_ahead_draw adds what the look-ahead knows of the draw's targets (rt: nvn_recompile_ahead.inc follows SET_RT records): their sample
// count (d->b.samples is the last real draw's, set at vka_draw.c's pass: a walk's later passes had the first one's), and for a pixel shader the module variant
// vka_draw.c picks for UINT targets (MOD_UINT, MOD_UINT_MIXED; not MOD_DUAL or VKA_FS_RETYPE, a module rewritten for the draw); and viewport 0's swizzle, which a
// pre-rasterization library keys on. scratch: s is a vka_shader_scratch one (its layout not kept by address); 0: a shader of the run (a stage translated already)
void vka_lib_ahead_shader_d(vka_shader *s, int part, const vka_dstate *d) { vka_lib_ahead_draw(s, part, d, NULL, 1); }
void vka_lib_ahead_draw(vka_shader *s, int part, const vka_dstate *d, const vka_ahead_rt *rt, int scratch) {
    if (!gpl_on()) return;
    vka_gkey k; memset(&k, 0, sizeof k); lib_default_key(&k);
    if (d && s && lib_keep_cap() > 0) {
        k.samples = (uint8_t)(rt && rt->set ? (rt->samples ? rt->samples : 1) : d->b.samples ? d->b.samples : 1);
        k.poly_mode = (uint8_t)(d->poly.mode == NVN_POLYGON_MODE_LINE && V.fill_lines ? VK_POLYGON_MODE_LINE : d->poly.mode == NVN_POLYGON_MODE_POINT && V.fill_lines ? VK_POLYGON_MODE_POINT : VK_POLYGON_MODE_FILL);
        k.depth_clamp = d->depth_clamp && V.depth_clamp; k.a2c = d->ms.a2c != 0;
        k.sample_mask = (uint16_t)(d->sample_mask & ((1u << k.samples) - 1));
        if (part == 2 && (s->e->flags & DMSH_VK_F_ALPHA_TEST) && d->color.alpha_func != NVN_ALPHA_FUNC_ALWAYS) k.alpha_func = (uint8_t)d->color.alpha_func;
        if (d->cons && V.cons) { k.cons = 1; k.dilate = (uint8_t)(d->dilate * 4.0f + 0.5f); }
        if (d->provoking == 1 && V.provoking_last) k.provoking_last = 1;
        uint32_t vsw; memcpy(&vsw, d->vp_sw[0], 4);
        if (part == 1 && vsw && vsw != 0x100 && V.vp_swizzle) memcpy(k.vp_sw, d->vp_sw[0], 4);
        if (part == 2 && rt && rt->set) {   // (as vka_draw.c picks the variant for the pass's targets)
            const uint32_t fm = s->e->fout_mask, um = rt->umask & fm;
            if (um && um == (rt->amask & fm) && vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_UINT)) k.fs_variant = DMSH_VK_MOD_UINT;
            else if (um && s->e->uint_mask == um && vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_UINT_MIXED)) k.fs_variant = DMSH_VK_MOD_UINT_MIXED;
        }
        // (EglantinePS5, DM_VK_LIB_AHEAD_ATEST: the alpha test as vka_draw.c writes it into a recompiled shader, DM_VK_ALPHA_TEST. Not with a UINT target the shader
        // writes: that draw's module is another variant or retyped, and has no test)
        if (part == 2 && !(s->e->flags & DMSH_VK_F_ALPHA_TEST) && d->color.alpha_func > 0 && d->color.alpha_func < NVN_ALPHA_FUNC_ALWAYS && (s->e->fout_mask & 1) &&
            k.fs_variant == DMSH_VK_MOD_BASE && !(rt && rt->set && (rt->umask & s->e->fout_mask)) && VKA_ENV("DM_VK_ALPHA_TEST", 1) && lib_ahead_atest()) {
            k.alpha_func = (uint8_t)d->color.alpha_func;
            static _Atomic int n; const int c = atomic_fetch_add(&n, 1) + 1;
            if (c <= 16 || !(c & (c - 1))) VLOG("alpha test: pixel shader %016llx, function %u: its library made ahead of its draw (%d of the run, DM_VK_LIB_AHEAD_ATEST)", (unsigned long long)s->key, (unsigned)k.alpha_func, c);
        }
    }
    vka_pipeline_notify(0);
    t_ahead_draw = d != NULL;
    lib_ahead_make(s, part, &k, scratch);
    t_ahead_draw = 0;
    vka_pipeline_notify(1);
}
// EglantinePS5 (DM_VK_LIB_AHEAD_GFX, read once, default 1; 0: both threads take the compute programs first, as before): one of the two threads
// begins with the stage libraries: hundreds of compute programs, up to seconds each, kept both from them for the whole of a run's first minutes.
// What one thread has finished it helps the other with
static _Atomic uint32_t g_la_gfx, g_la_gfx_done; static uint32_t g_la_ncs;   // g_la: g_la_ncs compute programs, then the vertex and pixel shaders
static int lib_ahead_next(int gfx_first, uint32_t *i) {
    for (int k = 0; k < 2; k++) {
        if (k != gfx_first) { if ((*i = atomic_fetch_add(&g_la_gfx, 1)) < g_la_n - g_la_ncs) { *i += g_la_ncs; return 1; } }
        else if ((*i = atomic_fetch_add(&g_la_next, 1)) < g_la_ncs) return 1;
    }
    return 0;
}
static void *lib_ahead_main(void *a) {
    pthread_setname_np(pthread_self(), "vk-libahead");
    setpriority(PRIO_PROCESS, 0, 10);
    // A turn is given back after a compute program, or after this long of stage libraries: with one library a turn they would get a tenth of a compile's time
    static const uint64_t TURN_NS = 200000000ull;
    uint64_t turn = 0;   // when the turn held now began (0: none)
    for (;;) {
        if (turn && (atomic_load(&g_pso_paused) || now_ns() - turn >= TURN_NS)) { vka_cpu_gate_out(); turn = 0; }
        if (pause_point()) break;
        uint32_t i;
        if (!gpl_on() || !lib_ahead_next(a != NULL, &i)) break;
        if (!turn) { vka_cpu_gate_in(1); turn = now_ns(); }   // (EglantinePS5, DM_VK_CPU_GATE)
        vka_pipeline_notify(0);
        vka_prio_poll();
        lib_ahead_one(&g_la[i]);
        vka_pipeline_notify(1);
        if (i < g_la_ncs || !a || vka_stalled()) { vka_cpu_gate_out(); turn = 0; }   // (vka_stalled: a draw waits for a compile, its work goes first)
        if (i >= g_la_ncs && atomic_fetch_add(&g_la_gfx_done, 1) + 1 == g_la_n - g_la_ncs)
            VLOG("graphics pipeline libraries made ahead: the %u vertex and pixel shaders are through after %.1f s, %u of %u compute programs begun (DM_VK_LIB_AHEAD_GFX)",
                 g_la_n - g_la_ncs, (now_ns() - g_la_t0) / 1e9, atomic_load(&g_la_next) < g_la_ncs ? atomic_load(&g_la_next) : g_la_ncs, g_la_ncs);
    }
    if (turn) vka_cpu_gate_out();
    { struct timespec c; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c); atomic_fetch_add(&g_la_cpu_ns, (uint64_t)c.tv_sec * 1000000000ull + (uint64_t)c.tv_nsec); }
    if (atomic_fetch_add(&g_la_done, 1) + 1 == (uint32_t)g_la_threads) {
        long rss = 0; FILE *f = fopen("/proc/self/status", "r"); char line[128];
        while (f && fgets(line, sizeof line, f)) if (!strncmp(line, "VmRSS:", 6)) rss = atol(line + 6);
        if (f) fclose(f);
        pso_lock(); uint64_t npre = g_nlib[L_PRE], nfs = g_nlib[L_FS]; pthread_mutex_unlock(&g_mu);
        VLOG("graphics pipeline libraries made ahead: %u items in %.1f s on %d threads, %.1f s of CPU, %llu libraries made; %llu pre-rasterization and %llu fragment shader libraries in the process; resident memory %ld MiB",
             g_la_n, (now_ns() - g_la_t0) / 1e9, g_la_threads, atomic_load(&g_la_cpu_ns) / 1e9, (unsigned long long)atomic_load(&g_lib_ahead_made), (unsigned long long)npre, (unsigned long long)nfs, rss >> 10);
    }
    return NULL;
}
static void lib_ahead_start(void) {
    const int nt = 2;
    if (!gpl_on()) return;
    // EglantinePS5 (DM_VK_LIB_AHEAD_VIN, default 1; 0 = off): a kept vertex shader is looked for with the input types it was made for. A translation for integer inputs
    // has a slot of its own (rc_translation_slot): asked for with none, nothing was made, and its draw compiled the library (mkw388: 22 of its 26 slow ones)
    // DM_VK_CS_AHEAD_KEPT (default 1; 0 = off): the kept compute programs' pipelines too, and first: a dispatch is not skipped. Such a program is known, so nothing
    // translates it speculatively, and only the prewarm list had made its pipeline ahead (mkw388, frame 336: 1275 ms)
    uint64_t *vs = NULL, *fs = NULL, *cs = NULL, *vin = NULL;
    unsigned nvs = vka_rc_stage_keys(0, &vs, &vin), nfs = vka_rc_stage_keys(1, &fs, NULL), ncs = VKA_ENV("DM_VK_CS_AHEAD_KEPT", 1) > 0 ? vka_rc_stage_keys(5, &cs, NULL) : 0;
    const int by_vin = vin && VKA_ENV("DM_VK_LIB_AHEAD_VIN", 1) > 0; unsigned typed = 0;
    g_la = malloc(((size_t)nvs + nfs + ncs + 1) * sizeof *g_la);
    if (!g_la) { free(vs); free(fs); free(cs); free(vin); return; }
    for (unsigned i = 0; i < ncs; i++) g_la[g_la_n++] = (ahead_item){cs[i], 0, 5};
    g_la_ncs = g_la_n;
    for (unsigned i = 0; i < nvs || i < nfs; i++) {
        if (i < nvs) { g_la[g_la_n++] = (ahead_item){vs[i], by_vin ? vin[i] : 0, 1}; typed += vin && vin[i]; }
        if (i < nfs) g_la[g_la_n++] = (ahead_item){fs[i], 0, 2};
    }
    free(vs); free(fs); free(cs); free(vin);
    g_la_t0 = now_ns();
    const int gfx = VKA_ENV("DM_VK_LIB_AHEAD_GFX", 1) > 0;
    for (int i = 0; i < nt; i++) if (!vka_thread(lib_ahead_main, gfx && i == 0 ? (void *)1 : NULL, NULL)) g_la_threads++;
    VLOG("graphics pipeline libraries: made ahead on %d background threads: %u vertex (%u of them for integer inputs%s) and %u pixel shaders of the kept translations (destroyed once made: the driver's caches keep them), and %u compute pipelines",
         g_la_threads, nvs, typed, by_vin ? "" : ", not made: DM_VK_LIB_AHEAD_VIN=0", nfs, ncs);
}

// Lichii: the teardown (vka_dev.c vka_destroy, after every thread left): the pipelines, libraries, layouts and set layouts, the pipeline cache (saved by vka_pso_park),
// and the tables and queued jobs
static void km_destroy(kmap *m, void (*fn)(void *val)) {
    for (size_t i = 0; i < m->cap; i++) if (m->e[i].key) { if (fn) fn(m->e[i].val); free(m->e[i].key); }
    free(m->e);
}
static void gval_destroy(void *v) { gval *g = v; if (g->p) vk.vkDestroyPipeline(V.dev, g->p, NULL); free(g); }
static void lib_destroy(void *v) { if ((uintptr_t)v > (uintptr_t)LIB_BUSY) vk.vkDestroyPipeline(V.dev, (VkPipeline)v, NULL); }
static void playout_destroy(void *v) { vk.vkDestroyPipelineLayout(V.dev, (VkPipelineLayout)v, NULL); }
static void setl_destroy(void *v) { vk.vkDestroyDescriptorSetLayout(V.dev, (VkDescriptorSetLayout)v, NULL); }
static void tmpl_destroy(void *v) { vka_dtmpl *t = v; if (t->t) vk.vkDestroyDescriptorUpdateTemplate(V.dev, t->t, NULL); free(t->map); free(t->dflt); free(t); }   // (EglantinePS5)
void vka_pso_destroy(void) {
    km_destroy(&g_gfx, gval_destroy); km_destroy(&g_cs, gval_destroy);
    km_destroy(&g_links, lib_destroy);   // (EglantinePS5: those no draw took)
    for (int k = 0; k < NLIB; k++) km_destroy(&g_lib[k], lib_destroy);
    for (size_t i = 0; i < g_nretired; i++) vk.vkDestroyPipeline(V.dev, g_retired[i], NULL);
    km_destroy(&g_lshort, free); km_destroy(&g_tmpls, tmpl_destroy); km_destroy(&g_playouts, playout_destroy); km_destroy(&g_setls, setl_destroy);
    if (g_empty_set) vk.vkDestroyDescriptorSetLayout(V.dev, g_empty_set, NULL);
    if (g_pc) vk.vkDestroyPipelineCache(V.dev, g_pc, NULL);
    if (g_pc_bg) vk.vkDestroyPipelineCache(V.dev, g_pc_bg, NULL);   // (EglantinePS5: saved by vka_pso_park through the merge)
    for (opt_job *j = g_opt_head, *n; j; j = n) { n = j->next; free(j); }
    for (async_job *j = g_as_head, *n; j; j = n) { n = j->next; free(j); }
    for (probe_job *j = g_pb_head, *n; j; j = n) { n = j->next; free(j); }
    ip_destroy(); cst_destroy(); free(g_retired); free(g_pw_load); free(g_pw_buf); free(g_la);
}
#endif
