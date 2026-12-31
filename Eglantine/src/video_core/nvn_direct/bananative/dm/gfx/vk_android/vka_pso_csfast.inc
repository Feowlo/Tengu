// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see
// LICENSE in src/video_core/nvn_direct/bananative.
// vka_pso_csfast.inc, a part of vka_pso.c.
// ---------- EglantinePS5 (DM_VK_CS_FAST_WORDS, live, default 40000; 0: off, as before): a waiting dispatch's pipeline made the short way first ----------
// A dispatch is never skipped, so the first one of a program waits for its compile. In a cold race (kb589) 23 programs of 70,000-80,000 SPIR-V words were
// compiled on the replay thread, 240 ms each, and 20 more waited for a shader-ahead worker's compile. The driver's compile without optimization
// (VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT) takes 0.70 of the time for programs of 40,000-100,000 words (PC, 34: 0.60-0.87 each) and uses no scratch
// memory. Its code is about 1.9 times as slow by the driver's own estimate (68 of them). So such a program is dispatched with that one, and the optimized one
// is made on vk-psopt, which takes its place for the dispatches recorded from then on; the first stays until the teardown (g_retired), as a linked graphics
// pipeline does. An optimized one the cache has already is taken at once.
// DM_VK_CS_FAST_MOST (live, default 100000): not programs of that many words: there the driver's loops cost most, and a compile without optimization, which
// leaves the register allocator more to do, took between 0.76 and 1.13 of the time.
// DM_VK_CS_FAST_AHEAD (live, default 1; 0: only on the frame path): the shader-ahead workers' compiles too, those of dispatches a walk has met already
static _Thread_local int t_cs_soon; static int ip_takes(const vka_shader *cs); static void ip_ahead(vka_shader *s);
#include "vka_pso_csstore.inc"   // (DM_VK_CS_STORE_MB)
static int cs_fast_wanted(const vka_shader *cs) {
    const int least = VKA_ENV("DM_VK_CS_FAST_WORDS", 40000), most = VKA_ENV("DM_VK_CS_FAST_MOST", 100000);
    if (least <= 0 || !V.cache_ctl || !g_pc || cs->mesh_emu) return 0;
    const uint32_t w = sh_words(cs);
    return w >= (uint32_t)least && w < (uint32_t)(most > 0 ? most : 0);
}
// cs's pipeline for a dispatch that waits or is about to come: *fast 1 when it is the one without optimization (cs_good makes the other)
static VkResult cs_create_soon(vka_shader *cs, const vka_layout *lay, const char *what, VkPipeline *p, int *fast) {
    *fast = 0;
    if (cst_take(cs, lay, p)) { t_cs_hit = 1; return VK_SUCCESS; }
    if (cs_fast_wanted(cs)) {
        VkResult r = cs_create(cs, lay, "compute pipeline (cache probe)", p, VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, g_pc);
        if (r == VK_SUCCESS && *p) return r;
        r = cs_create(cs, lay, what, p, VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT, g_pc);
        if (r == VK_SUCCESS && *p) { *fast = 1; return r; }
    }
    return cs_create(cs, lay, what, p, 0, g_pc);
}
// (vk-psopt, opt_main) The optimized one, which takes the fast one's place; the module goes now (vka_shader_cs_done), not after the fast one
static VkPipeline cs_good(vka_shader *cs, const vka_layout *lay) {
    const uint64_t t0 = now_ns();
    VkPipeline p = VK_NULL_HANDLE;
    if (cs_create(cs, lay, "compute pipeline (optimized, in the background)", &p, 0, g_pc) != VK_SUCCESS || !p) return VK_NULL_HANDLE;
    vka_shader_cs_done(cs);
    static _Atomic unsigned n; const unsigned k = atomic_fetch_add(&n, 1) + 1;
    if (k <= 8 || !(k & (k - 1))) VLOG("compute pipelines: %u made without optimization for a waiting dispatch and replaced; the last %016llx (%u SPIR-V words) optimized in %.1f ms (DM_VK_CS_FAST_WORDS)",
                                       k, (unsigned long long)cs->key, sh_words(cs), (now_ns() - t0) / 1e6);
    return p;
}
// Before the linked graphics pipelines that wait: a cold race (kb593) had 380 of those in the queue, the oldest for 89 s
static void cs_good_queue(gval *g, vka_shader *cs, const vka_layout *lay) {   // (g made with the fast one)
    vka_shader *sh[VKA_NSTAGE] = {0}; sh[5] = cs;
    vka_gkey k; memset(&k, 0, sizeof k);
    opt_queue(g, sh, lay, &k);
}
// (nvn_recompile_ahead.inc sa_lib_in) vka_cs_ahead_shader for a dispatch the look-ahead met: it comes within the frame
int vka_cs_ahead_soon(vka_shader *s) {
    if (ip_takes(s)) { ip_ahead(s); return 1; }   // (DM_VK_CS_INTERP: its dispatch runs without it, and has it made)
    t_cs_soon = VKA_ENV("DM_VK_CS_FAST_AHEAD", 1) > 0;
    const int made = vka_cs_ahead_shader(s);
    t_cs_soon = 0;
    return made;
}
