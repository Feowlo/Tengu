// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see
// LICENSE in src/video_core/nvn_direct/bananative.
// vka_pso_cs.inc, a part of vka_pso.c: a compute pipeline by its program and layout, made at its first use. Lock: g_mu (pso_lock).
uint64_t vka_shader_cid(const vka_shader *s) { return mod_cid(s, DMSH_VK_MOD_BASE); }
static VkPipeline cs_obtain(vka_shader *cs, const vka_layout *lay, int prewarm, int *made, int skip_ok) {
    *made = 0;
    ckey k; memset(&k, 0, sizeof k); k.cs = cs; k.layout = lay->layout;
    uint64_t h = fnv(&k, sizeof k, 1469598103934665603ull);
    if (!prewarm && skip_ok && !cs_async_on()) skip_ok = 0;
    pso_lock();
    gval *g = km_get(&g_cs, &k, h);
    const int again = g && gval_again(g);
    if (g && !again) {
        if (g->busy && prewarm) { pthread_mutex_unlock(&g_mu); return VK_NULL_HANDLE; }
        if (g->busy && skip_ok) { pthread_mutex_unlock(&g_mu); atomic_fetch_add_explicit(&g_csa_skips, 1, memory_order_relaxed); return VK_NULL_HANDLE; }
        if (g->busy && async_threads() > 0) {   // (EglantinePS5: one queued for the asynchronous threads is taken back and made here, one in progress waited for)
            pthread_mutex_unlock(&g_mu); atomic_fetch_add_explicit(&g_csa_claimed, 1, memory_order_relaxed);
            async_claim(g);
            return __atomic_load_n(&g->p, __ATOMIC_ACQUIRE);
        }
        if (g->busy) busy_wait(g);
        VkPipeline p = g->p; pthread_mutex_unlock(&g_mu); return p;
    }
    if (!again) g = calloc(1, sizeof *g);
    g->busy = 1; g->pw = (uint8_t)(prewarm != 0); g->tid = gettid(); if (!again) km_put(&g_cs, &k, h, g);
    pthread_mutex_unlock(&g_mu);
    const uint32_t smax = V.props.limits.maxComputeSharedMemorySize;
    if (!prewarm && skip_ok && !(smax && cs->e->shared > smax)) {
        pc_open();
        VkPipeline p = VK_NULL_HANDLE;
        if (V.cache_ctl && g_pc) {   // the cache's pipeline at once (vk_pipelines.bin, or one made earlier in this run)
            const uint64_t t0 = now_ns();
            const VkResult r = cs_create(cs, lay, "compute pipeline (cache probe)", &p, VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, g_pc);
            const uint64_t dns = now_ns() - t0;
            if (r == VK_SUCCESS && p) vka_shader_cs_done(cs);
            atomic_fetch_add(&g_csa_try, 1); atomic_fetch_add(&g_csa_try_ns, dns);
            pso_lock();
            g_create_ns += dns; pso_frame_note(dns); g_create_ms += dns / 1e6;
            if (r == VK_SUCCESS && p) { g_ncs++; g_made++; g_frame_made++; __atomic_store_n(&g->p, p, __ATOMIC_RELEASE); g->busy = 0; pthread_cond_broadcast(&g_busy_cv); }
            pthread_mutex_unlock(&g_mu);
            if (p) { atomic_fetch_add(&g_csa_hit, 1); vka_shader *s5[5] = {cs, NULL, NULL, NULL, NULL}; pw_note(1, s5, "", 0); *made = 1; return p; }
        }
        cs_queue(g, cs, lay);   // (made here at once when there is no asynchronous thread)
        *made = 1;
        return __atomic_load_n(&g->p, __ATOMIC_ACQUIRE);
    }
    cs_make(g, cs, lay, prewarm ? MK_PREWARM : MK_FRAME, 0);
    *made = 1;
    return g->p;
}
#include "vka_interp.inc"   // (EglantinePS5, DM_VK_CS_INTERP)
