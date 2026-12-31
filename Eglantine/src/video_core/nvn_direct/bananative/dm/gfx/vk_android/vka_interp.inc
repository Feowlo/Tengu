// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// A part of vka_pso.c (EglantinePS5).
// ---------- A compute program's first dispatches without its pipeline (DM_VK_CS_INTERP, live, default 1; 0: they wait for it, as before; 2: always
// so, for tests) ----------
// A dispatch is never skipped, so the first one of a program waited for its compile: 60-300 ms each for the large ones. A racing game sets 7,500 of
// those (one a
// particle effect), dispatches about 250 in a race, and nothing tells which. Every one runs a single workgroup of 64 lanes: next to nothing for the
// GPU. So such
// a dispatch runs at once in one program made beforehand (vulkan_nvn_direct_interp.comp), which reads the program as a list of operations
// (nvn_direct_interp_build: ~3 ms) at the same place in the frame, on the same buffers, with the same results. vk-psopt makes the pipeline meanwhile, and the
// dispatches recorded from then on take it.
// Not for: a program below DM_VK_CS_INTERP_WORDS SPIR-V words (live, default 5000: compiled in a few ms), one with images or workgroups of another size
// (BuildInterp's why), indirect and large dispatches (vka_draw.c ip_can).
// 32 MiB of operations
enum { IP_UNIFORMS = 8, IP_STORAGES = 20, IP_SHARED = 4096, IP_REGISTERS = 768, IP_LOCAL = 1024, IP_VARIANTS = 2, IP_PAGE = 16384, IP_PAGES = 2048 };
#include "video_core/host_shaders/vulkan_nvn_direct_interp_comp_spv.h"
static struct {
    pthread_once_t once; _Atomic int up;    // 1 the pipelines are there, -1 there are none
    vka_layout lay; VkPipeline p[IP_VARIANTS];   // 0: without, 1: with a lane's own array
    vka_span mem; uint8_t page[IP_PAGES];   // (page: under g_mu)
} g_ip = {.once = PTHREAD_ONCE_INIT};
// dispatches; programs; their pipelines there since; refused; no room; ns of the making
enum { IP_C_RUN, IP_C_MADE, IP_C_OVER, IP_C_NOT, IP_C_ROOM, IP_C_NS, IP_C_N };
static _Atomic uint64_t g_ip_c[IP_C_N];
static int ip_mode(void) { return VKA_ENV("DM_VK_CS_INTERP", 1); }
static void *ip_make(void *a) {   // (a thread of its own: tens of ms)
    (void)a; pthread_setname_np(pthread_self(), "vk-interp");
    const uint64_t t0 = now_ns();
    lkey k; memset(&k, 0, sizeof k); k.n = 3;
    k.b[0].desc = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; k.b[0].count = IP_UNIFORMS; k.b[1].binding = 1; k.b[1].desc = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; k.b[1].count = IP_STORAGES;
    k.b[2].binding = 2; k.b[2].desc = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; k.b[2].count = 1;
    for (int i = 0; i < 3; i++) k.b[i].stages = VK_SHADER_STAGE_COMPUTE_BIT;
    vka_layout l; memset(&l, 0, sizeof l); l.ndesc = IP_UNIFORMS + IP_STORAGES + 1; l.push = V.push_desc && l.ndesc <= V.max_push;
    pso_lock();
    l.set0 = set_layout(&k, l.push); if (l.set0) l.layout = pipe_layout(l.set0, VK_NULL_HANDLE, 0);
    if (l.layout) l.t0 = dtmpl_get(l.set0, &k, l.push, l.layout, VK_PIPELINE_BIND_POINT_COMPUTE);
    pthread_mutex_unlock(&g_mu);
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof VULKAN_NVN_DIRECT_INTERP_COMP_SPV, .pCode = VULKAN_NVN_DIRECT_INTERP_COMP_SPV};
    VkShaderModule m = VK_NULL_HANDLE; int ok = l.layout && !vk.vkCreateShaderModule(V.dev, &mi, NULL, &m);
    for (int v = 0; ok && v < IP_VARIANTS; v++) {
        const uint32_t c[3] = {IP_REGISTERS, v ? IP_LOCAL : 1, IP_SHARED}; const VkSpecializationMapEntry e[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
        const VkSpecializationInfo si = {3, e, sizeof c, c};
        const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo pin = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, NULL, 32};
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = l.layout,
            .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, &pin, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main", .pSpecializationInfo = &si}};
        const VkResult r = vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &g_ip.p[v]);
        if (r) { ok = 0; g_ip.p[v] = VK_NULL_HANDLE; VRED("the compute programs' interpreter: %d: their first dispatches wait for their pipelines", r); }
    }
    if (m) vk.vkDestroyShaderModule(V.dev, m, NULL);
    ok = ok && vka_static((VkDeviceSize)IP_PAGE * IP_PAGES, 256, &g_ip.mem);
    g_ip.lay = l;
    VLOG("the compute programs' interpreter: %s after %.0f ms (DM_VK_CS_INTERP)", ok ? "there" : "none", (now_ns() - t0) / 1e6);
    atomic_store_explicit(&g_ip.up, ok ? 1 : -1, memory_order_release);
    return NULL;
}
static void ip_start(void) { if (vka_thread(ip_make, NULL, NULL)) atomic_store(&g_ip.up, -1); }
static int ip_device(void) {   // warps of 32 lanes, as the translations are written for
    return (V.subgroup_req_stages & VK_SHADER_STAGE_COMPUTE_BIT) && V.subgroup_min <= 32 && V.subgroup_max >= 32 && vka_cs_warp32();
}
// Whether cs may be run so: large, only buffers, shared memory within the interpreter's
static int ip_takes(const vka_shader *cs) {
    if (ip_mode() <= 0 || !cs || cs->mesh_emu || (cs->e->flags & VKA_F_PASS_SPLIT) || cs->e->local[0] * cs->e->local[1] * cs->e->local[2] != 64) return 0;
    if (sh_words(cs) < (uint32_t)VKA_ENV("DM_VK_CS_INTERP_WORDS", 5000) || cs->e->shared > IP_SHARED * 4 || cs->e->bind_count >= 64 || !ip_device()) return 0;
    for (unsigned i = 0; i < cs->e->bind_count; i++) {
        const dmsh_vk_bind *const b = &cs->b[i];
        if (b->set != DMSH_VK_SET_DRAW || b->kind == DMSH_VK_KIND_SHARED_SPILL || b->count > 1 || (b->desc != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->desc != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)) return 0;
    }
    pthread_once(&g_ip.once, ip_start);
    return atomic_load_explicit(&g_ip.up, memory_order_acquire) >= 0;
}
void vka_ip_words(vka_shader *s) {
    if (s->e->stage != DMSH_VK_STAGE_CS || !s->mods[DMSH_VK_MOD_BASE] || !ip_takes(s)) return;
    const dmsh_vk_module *const m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE); char err[200]; size_t nb = 0;
    if (m && !vka_mod_ref(s->lib, m)) s->ip_words = vka_shlib_spirv(s->lib, m, &nb, err, sizeof err);
    s->ip_n = s->ip_words ? (uint32_t)(nb / 4) : 0;
}
static int ip_room(uint32_t bytes, uint32_t *off) {   // (caller holds g_mu)
    const uint32_t n = (bytes + IP_PAGE - 1) / IP_PAGE;
    for (uint32_t at = 0, run = 0; at < IP_PAGES; at++) {
        run = g_ip.page[at] ? 0 : run + 1;
        if (run == n) { const uint32_t first = at + 1 - n; memset(g_ip.page + first, 1, n); *off = first * IP_PAGE; return 1; }
    }
    return 0;
}
static void ip_free(void *a) {   // (the last dispatch that read them is done: the submission being recorded, the last fence's or the next one's)
    vka_interp *const ip = a;
    pso_lock(); memset(g_ip.page + ip->off / IP_PAGE, 0, (ip->bytes + IP_PAGE - 1) / IP_PAGE); pthread_mutex_unlock(&g_mu);
    free(ip);
}
static vka_interp *ip_build(vka_shader *cs, const uint32_t *w) {
    const uint64_t t0 = now_ns(); nvn_direct_interp b; vka_interp *ip = NULL;
    const int made = nvn_direct_interp_build(w, cs->ip_n, &b), fits = made && b.registers <= IP_REGISTERS && b.shared_words <= IP_SHARED && b.local_words <= IP_LOCAL;
    if (fits && (ip = calloc(1, sizeof *ip))) {
        ip->bytes = (uint32_t)b.bytes; ip->variant = b.local_words != 0; ip->nu = (uint8_t)b.uniform_count; ip->ns = (uint8_t)b.storage_count;
        for (int i = 0; i < ip->nu; i++) ip->u[i] = (uint8_t)b.uniforms[i];
        for (int i = 0; i < ip->ns; i++) ip->s[i] = (uint8_t)b.storages[i];
        pso_lock(); const int ok = ip_room(ip->bytes, &ip->off); pthread_mutex_unlock(&g_mu);
        if (ok) memcpy(g_ip.mem.ptr + ip->off, b.words, b.bytes); else { free(ip); ip = NULL; atomic_fetch_add(&g_ip_c[IP_C_ROOM], 1); }
    }
    const uint64_t dt = now_ns() - t0; atomic_fetch_add(&g_ip_c[IP_C_NS], dt);
    if (ip) atomic_fetch_add(&g_ip_c[IP_C_MADE], 1);
    else { static _Atomic int n; atomic_fetch_add(&g_ip_c[IP_C_NOT], 1); if (atomic_fetch_add(&n, 1) < 32)
        VLOG("compute program %016llx (%u SPIR-V words) is not run by the interpreter: %s %u (registers %u, shared %u, own %u words)", (unsigned long long)cs->key, cs->ip_n,
             made ? "it needs more than there is" : b.why ? b.why : "?", b.why_detail, b.registers, b.shared_words, b.local_words); }
    if (made) free(b.words);
    return ip;
}
// ---- made by the look-ahead's workers for the dispatches they met, by the program's content (mod_cid) ----
enum { IP_AHEAD = 512 };
static struct { uint64_t cid; vka_interp *ip; } g_ip_ahead[IP_AHEAD]; static int g_ip_nahead;   // (under g_mu; ip NULL: being made)
static int ip_ahead_at(uint64_t cid) { for (int i = 0; i < g_ip_nahead; i++) if (g_ip_ahead[i].cid == cid) return i; return -1; }
static vka_interp *ip_ahead_take(uint64_t cid) {
    pso_lock();
    const int i = cid ? ip_ahead_at(cid) : -1; vka_interp *const ip = i >= 0 ? g_ip_ahead[i].ip : NULL;
    if (ip) g_ip_ahead[i] = g_ip_ahead[--g_ip_nahead];
    pthread_mutex_unlock(&g_mu);
    return ip;
}
static void ip_ahead(vka_shader *s) {   // (vka_cs_ahead_soon) s: the worker's own, with its library's SPIR-V
    const uint64_t cid = mod_cid(s, DMSH_VK_MOD_BASE);
    if (!cid || cst_has(cid) || atomic_load_explicit(&g_ip.up, memory_order_acquire) != 1) return;
    pso_lock();
    const int mine = ip_ahead_at(cid) < 0 && g_ip_nahead < IP_AHEAD;
    if (mine) { g_ip_ahead[g_ip_nahead].ip = NULL; g_ip_ahead[g_ip_nahead++].cid = cid; }
    pthread_mutex_unlock(&g_mu);
    if (!mine) return;
    const dmsh_vk_module *const m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE); char err[200]; size_t nb = 0;
    uint32_t *const w = m && !vka_mod_ref(s->lib, m) ? vka_shlib_spirv(s->lib, m, &nb, err, sizeof err) : NULL;
    s->ip_n = (uint32_t)(nb / 4);
    vka_interp *const ip = w ? ip_build(s, w) : NULL;
    free(w);
    pso_lock();
    const int i = ip_ahead_at(cid);
    if (ip) g_ip_ahead[i].ip = ip; else g_ip_ahead[i] = g_ip_ahead[--g_ip_nahead];
    pthread_mutex_unlock(&g_mu);
}
// (nvn_recompile.c spec_finish) a program the game set, not met by a dispatch: its translation alone is kept, a dispatch needs no more
int vka_ip_ahead_enough(vka_shader *s) { return ip_takes(s) && atomic_load_explicit(&g_ip.up, memory_order_acquire) == 1; }
int vka_ip_on(void) { return ip_mode() > 0 && atomic_load_explicit(&g_ip.up, memory_order_acquire) == 1; }
static void opt_run(opt_job *j) {   // (vk-psopt; vka_interp.inc vka_opt_cs_one)
    pstate *P = malloc(sizeof *P);
    VkPipeline p = j->sh[5] ? cs_good(j->sh[5], &j->lay) : P && pstate_fill(P, j->sh, &j->lay, &j->k) ? full_pipeline(P, j->sh, " in the background", bg_cache()) : VK_NULL_HANDLE;
    pso_lock();
    if (p && g_nretired == g_cretired) { size_t c = g_cretired ? 2 * g_cretired : 256; VkPipeline *n = realloc(g_retired, c * sizeof *n); if (n) { g_retired = n; g_cretired = c; } }
    if (p && g_nretired < g_cretired) g_retired[g_nretired++] = j->g->p;
    if (p) { __atomic_store_n(&j->g->p, p, __ATOMIC_RELEASE); __atomic_store_n(&j->g->linked, 0, __ATOMIC_RELEASE); g_nopt++; g_opt_lat_ns += now_ns() - j->t; }   // a failure keeps the linked pipeline (logged)
    else g_opt_failed++;
    g_opt_waiting--;
    pthread_mutex_unlock(&g_mu);
    free(P); free(j);
}
// (nvn_recompile_big2.inc) The pipeline of a program that runs without one, made by the caller: before anything a dispatch has not met. 1 = one made
int vka_opt_cs_one(void) {
    if (!__atomic_load_n(&g_opt_head, __ATOMIC_RELAXED) || vka_leaving()) return 0;
    pthread_mutex_lock(&g_opt_mu);
    opt_job *const j = g_opt_head && g_opt_head->sh[5] ? g_opt_head : NULL;
    if (j) { g_opt_head = j->next; if (!g_opt_head) g_opt_tail = &g_opt_head; }
    pthread_mutex_unlock(&g_opt_mu);
    if (!j) return 0;
    opt_run(j);
    return 1;
}
VkBuffer vka_ip_buf(void) { return g_ip.mem.buf; }
VkPipeline vka_ip_pipe(const vka_interp *ip, vka_layout *lay) { *lay = g_ip.lay; return g_ip.p[ip->variant]; }
VkPipeline vka_cs_pipeline_ip(vka_shader *cs, const vka_layout *lay, const vka_interp **out) {
    *out = NULL;
    if (ip_mode() <= 0) return vka_cs_pipeline(cs, lay);
    ckey k; memset(&k, 0, sizeof k); k.cs = cs; k.layout = lay->layout;
    const uint64_t h = fnv(&k, sizeof k, 1469598103934665603ull);
    pso_lock();
    gval *g = km_get(&g_cs, &k, h);
    if (g && g->ip) {
        const VkPipeline p = ip_mode() == 2 ? VK_NULL_HANDLE : g->p; vka_interp *const ip = g->ip;
        if (p) { g->ip = NULL; atomic_fetch_add(&g_ip_c[IP_C_OVER], 1); }   // the operations go back
        pthread_mutex_unlock(&g_mu);
        if (p) { vka_after(vka_fence_last() + 1, ip_free, ip); return p; }
        atomic_fetch_add_explicit(&g_ip_c[IP_C_RUN], 1, memory_order_relaxed);
        *out = ip; return VK_NULL_HANDLE;
    }
    pthread_mutex_unlock(&g_mu);
    if (g || !__atomic_load_n(&cs->ip_words, __ATOMIC_ACQUIRE) || !ip_takes(cs) || atomic_load_explicit(&g_ip.up, memory_order_acquire) != 1) return vka_cs_pipeline(cs, lay);
    // The first one: a pipeline made ahead or in an earlier run is taken as before; none: the operations
    pc_open();
    const uint64_t t0 = now_ns(); VkPipeline p = VK_NULL_HANDLE; int there = ip_mode() != 2 && cst_take(cs, lay, &p);
    if (!there && ip_mode() != 2 && g_pc && V.cache_ctl)
        there = cs_create(cs, lay, "compute pipeline (cache probe)", &p, VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, g_pc) == VK_SUCCESS && p;
    vka_interp *const made = ip_ahead_take(mod_cid(cs, DMSH_VK_MOD_BASE));
    uint32_t *const w = __atomic_exchange_n(&cs->ip_words, NULL, __ATOMIC_ACQ_REL);   // (one thread's)
    vka_interp *const ip = there || !w ? NULL : made ? made : ip_build(cs, w);
    if (made && ip != made) ip_free(made);
    free(w);
    if (!there && !ip) return vka_cs_pipeline(cs, lay);
    g = calloc(1, sizeof *g); g->p = p; g->ip = ip; g->tid = gettid();
    pso_lock();
    gval *const other = km_get(&g_cs, &k, h);   // (another of the replay's threads was faster)
    if (!other) km_put(&g_cs, &k, h, g);
    const uint64_t dns = now_ns() - t0; g_create_ns += dns; pso_frame_note(dns); g_create_ms += dns / 1e6;
    pthread_mutex_unlock(&g_mu);
    if (other) { free(g); if (p) vk.vkDestroyPipeline(V.dev, p, NULL); if (ip) ip_free(ip); return vka_cs_pipeline(cs, lay); }
    if (there) { vka_shader_cs_done(cs); return p; }
    { void vka_rc_ahead_met(uint64_t key, int hit); vka_rc_ahead_met(cs->key, 2); }   // (nvn_recompile_prepare.inc: a large program dispatched)
    cs_good_queue(g, cs, lay);
    const uint64_t n = atomic_load(&g_ip_c[IP_C_MADE]);
    if (n <= 8 || !(n & (n - 1))) VLOG("compute programs run before their pipelines are made: %llu (%.1f ms each to turn into operations), %llu dispatches, %llu pipelines there since, %llu refused, "
                                       "%llu without room; the last %016llx: %u SPIR-V words, %u operations (DM_VK_CS_INTERP)", (unsigned long long)n, atomic_load(&g_ip_c[IP_C_NS]) / 1e6 / (double)n,
                                       (unsigned long long)atomic_load(&g_ip_c[IP_C_RUN]), (unsigned long long)atomic_load(&g_ip_c[IP_C_OVER]), (unsigned long long)atomic_load(&g_ip_c[IP_C_NOT]),
                                       (unsigned long long)atomic_load(&g_ip_c[IP_C_ROOM]), (unsigned long long)cs->key, cs->ip_n, ip->bytes / 16);
    atomic_fetch_add_explicit(&g_ip_c[IP_C_RUN], 1, memory_order_relaxed);
    *out = ip;
    return VK_NULL_HANDLE;
}
static void ip_destroy(void) { for (int v = 0; v < IP_VARIANTS; v++) if (g_ip.p[v]) vk.vkDestroyPipeline(V.dev, g_ip.p[v], NULL); }
