// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// NVN textures as Vulkan images, and the texture / sampler pools as update-after-bind descriptor arrays.
// An image lives in its own device memory, not over the pool: Vulkan's optimal tiling is not the Tegra block-linear layout. A texture the CPU filled (packaged data, WriteTexels,
// a CPU write the dirty tracker saw: mtl_tex_cpu_written) is deswizzled from its pool storage (nvn_tex.c layout, tex/nvn_deswizzle.c) into scratch memory and copied in;
// every other texture starts cleared to zero and is GPU content from then on (render targets, copy destinations), as nvn_mtl.m's private textures are.
// Images are found by the texture's serial (the game copies texture objects by value). A texture over the same storage and shape as a live one shares its image, so a clear through
// one object and a present through another meet. Every image stays in VK_IMAGE_LAYOUT_GENERAL after its first use: no layout tracking until the draw path needs it
//
// Map. This file is one unit in 13 parts, tex/*.inc, included below in an order that matters: a part uses the static functions and variables of those
// before it. Each part says at its top what it owns, which lock guards it, which threads call it and where to enter. The way of a texture through them:
//   registered by the game (tex_tables) -> looked up by a draw (tex_lookup) -> vka_tex_get (tex_upload) -> its format and size chosen (tex_pick), its image
//   made (tex_sparse) and entered in the table (tex_table), its texels read (tex_guest) and uploaded (tex_upload, tex_astc) -> kept up to date at each
//   submission (tex_ahead) -> let go of when memory is short (tex_budget) or the game releases it (tex_release).
// Locks, in the order they are taken: nvn_pool_use(1), when the game's memory is read; g_tmu, the table (TMU_LOCK); then the small ones (g_rqmu, g_vlmu, g_ascmu).
// Here, at the end: what the frame capture reads, vka_tex_destroy, the prefetch.
// After a move or a clean-up: tools/prove-same-code.py vka_tex.c
#if defined(__ANDROID__)
#include "vka.h"
#include "vka_capture.h"   // Lichii: one-off readbacks (mtl_read_texels)
#include "nvn_direct_front.h"   // Lichii: raw global memory logs hold the game's addresses (gml_poll)
#include "nvn_direct.h"   // Lichii: nvn_direct_astc_level (ASTC decoded on the GPU by the host)
#include "../nvn/nvn_mtl.h"
#include "../tex/nvn_deswizzle.h"
#include "../nvn/dmsh_abi_vk.h"
#include "../nvn/nvn_dirty.h"
#include <errno.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "vka_zshare.h"

#include "tex/tex_format.inc"     // formats, block views, barriers, the burst counters
#include "tex/tex_table.inc"      // the table of images, their life and end, learned view formats
#include "tex/tex_sparse.inc"     // which levels a sparse texture's image has; making an image
#include "tex/tex_guest.inc"      // reading the game's memory; writes of the GPU to texture storage
#include "tex/tex_astc.inc"       // ASTC decoded on the GPU; uploads of sparse textures; which IDs name a texture
#include "tex/tex_zero.inc"       // images that share zeroed memory; the first use of an image; storage filled late
#include "tex/tex_pick.inc"       // which BC format and size a new image gets; memory pressure; the burst line
#include "tex/tex_upload.inc"     // vka_tex_get; views; uploads and their helper threads
#include "tex/tex_budget.inc"     // letting idle images go when memory is short
#include "tex/tex_mixed.inc"      // textures some levels of which the GPU copied and the CPU fills (EglantinePS5)
#include "tex/tex_release.inc"    // a texture released by the game; reading images back; CPU writes
#include "tex/tex_tables.inc"     // texture and sampler IDs: registrations and the descriptor set
#include "tex/tex_lookup.inc"     // the view of a texture ID for a draw, and the memo that remembers it
#include "tex/tex_wait.inc"       // render targets nothing was drawn to wait without an image (EglantinePS5)
#include "tex/tex_ahead.inc"      // the work at a submission's start; textures made before they are needed
// ---------- The frame capture (vka_capture.c, DM_NVN_CAPTURE) and its replayer (vka_replay.c) ----------
// Read under the texture lock: a registry entry (0 = none registered at id; *n = the table's size), a sampler entry, whether the CPU wrote a serial before its image existed,
// and an image a texture would share at its first use (same storage and shape: vka_tex_get), with a reference the caller drops (vka_tex_drop)
int vka_cap_treg(int id, tex_t *t, view_t *v, uint8_t *has_v, uint8_t *img, int *n) {
    TMU_LOCK();
    if (n) *n = g_ntreg;
    int ok = id >= 0 && id < g_ntreg && g_treg[id].t.serial;
    if (ok) { *t = g_treg[id].t; *v = g_treg[id].v; *has_v = g_treg[id].has_v; *img = g_treg[id].img; }
    pthread_mutex_unlock(&g_tmu);
    return ok;
}
int vka_cap_sreg(int id, samp_par *p, int *n) {
    static const samp_par zero;
    TMU_LOCK();
    if (n) *n = g_nsreg;
    int ok = id >= 0 && id < g_nsreg && memcmp(&g_sreg[id], &zero, sizeof zero);
    if (ok) *p = g_sreg[id];
    pthread_mutex_unlock(&g_tmu);
    return ok;
}
int vka_cap_cpuw(uint64_t serial) {
    TMU_LOCK();
    int r = 0; if (g_cpuwcap) for (size_t i = hslot(serial, g_cpuwcap);; i = (i + 1) & (g_cpuwcap - 1)) { if (g_cpuw[i] == serial) { r = 1; break; } if (!g_cpuw[i]) break; }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
vka_img *vka_cap_shared(const tex_t *t) {
    vka_fmt f; vka_img *im = NULL;
    if (!t || !t->mem || !vka_fmt_of(t->d.format, &f)) return NULL;
    TMU_LOCK();
    for (int i = 0; i < g_nlive && !im; i++) if (same_shape(g_live[i], t, &f, 0)) { im = g_live[i]; im->refs++; }
    pthread_mutex_unlock(&g_tmu);
    return im;
}

// Lichii: the teardown (vka_dev.c vka_destroy, after the work deferred to fences ran): every live image with its views and memory, the samplers, the bindless set, the
// zero texel buffer and the tables
void vka_tex_destroy(void) {
    for (int i = 0; i < g_nghost; i++) img_destroy(g_ghost[i].im);
    for (int i = 0; i < g_nlive; i++) img_destroy(g_live[i]);
    for (int i = 0; i < g_nsamp; i++) vk.vkDestroySampler(V.dev, g_samp[i].s, NULL);
    if (g_samp_default) vk.vkDestroySampler(V.dev, g_samp_default, NULL);
    if (g_dpool) vk.vkDestroyDescriptorPool(V.dev, g_dpool, NULL);
    if (g_dsl) vk.vkDestroyDescriptorSetLayout(V.dev, g_dsl, NULL);
    if (g_zbuf) { vk.vkDestroyBuffer(V.dev, g_zbuf, NULL); vk.vkFreeMemory(V.dev, g_zmem, NULL); }
    void *tabs[] = {g_map, g_live, g_cpuw, g_idx, g_wide, g_meet, g_vimg, (void *)g_tver, (void *)g_sver, g_gw, g_tdirty, g_tdflag, g_treg, g_acopy, g_wb, g_redo,
                    g_sreg, g_sdirty, g_sdflag, g_samp, g_sres, g_tlazy, g_tlflag, g_park, g_slot, g_ghost};
    for (size_t i = 0; i < sizeof tabs / sizeof tabs[0]; i++) free(tabs[i]);
}
#endif

// EglantinePS5: the texture prefetch's step (above, "texture prefetch"), at the start of a frame's first submission (vka_exec.c)
double mtl_gpu_ms(uint64_t f); uint64_t vka_frame(void);
void vka_tex_prefetch(VkCommandBuffer cb) {
    if (!pf_on() || !cb) return;
    const uint64_t t0 = now_ns();
    if (t0 - g_pf_log > 10000000000ull && (g_pf_made || g_pf_skipped)) {
        g_pf_log = t0;
        pthread_mutex_lock(&g_pfmu); size_t q = g_pf_n - g_pf_head; pthread_mutex_unlock(&g_pfmu);
        VLOG("texture prefetch: %llu made (%.0f MiB), %llu of them drawn with since, %llu passed over (no data yet, made already, not compressed); %zu queued",
             (unsigned long long)g_pf_made, g_pf_bytes / 1048576.0, (unsigned long long)g_pf_used, (unsigned long long)g_pf_skipped, q);
    }
    pthread_mutex_lock(&g_pfmu); const int any = g_pf_n > g_pf_head; pthread_mutex_unlock(&g_pfmu);
    if (!any) return;
    // The GPU time a recent frame left (frames are read some frames after they ran)
    const uint64_t f = vka_frame(); double gpu = -1;
    for (uint64_t k = 2; k < 16 && gpu < 0 && f > k; k++) gpu = mtl_gpu_ms(f - k);
    if (gpu < 0) gpu = 10.0;
    const double spare = VKA_ENVF("DM_VK_PREFETCH_GPU_MS", 11.0) - gpu;
    if (spare < 1.0) return;
    const uint64_t max_b = (uint64_t)(spare * VKA_ENVF("DM_VK_PREFETCH_MB_PER_MS", 0.5) * 1048576.0);
    const uint64_t cpu_cap = (uint64_t)(VKA_ENVF("DM_VK_PREFETCH_CPU_MS", 3.0) * 1e6), min_age = (uint64_t)(VKA_ENVF("DM_VK_PREFETCH_AGE_MS", 250.0) * 1e6);
    uint64_t b = 0;
    while (b < max_b && now_ns() - t0 < cpu_cap) {
        pf_ent e;
        pthread_mutex_lock(&g_pfmu);
        if (g_pf_head >= g_pf_n) { g_pf_head = g_pf_n = 0; pthread_mutex_unlock(&g_pfmu); break; }
        e = g_pf[g_pf_head];
        if ((int64_t)(t0 - e.at) < (int64_t)min_age) { pthread_mutex_unlock(&g_pfmu); break; }   // (in registration order: the rest are younger)
        g_pf_head++;
        pthread_mutex_unlock(&g_pfmu);
        const tex_t *t = &e.t; vka_fmt fm; int sp = 0; unsigned pf = 0;
        TMU_LOCK(); const int made = map_get(t->serial) != NULL; pthread_mutex_unlock(&g_tmu);
        if (made || !vka_fmt_of(t->d.format, &fm) || !compressed(&fm) || fm.kind >= 3 || !nvn_pool_live(t->pool, &pf, &sp) || sp ||
            (pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) || !mem_any_mapped(t->mem, t)) { g_pf_skipped++; continue; }
        vka_img *im = vka_tex_get(t, cb);
        if (!im) { g_pf_skipped++; continue; }
        TMU_LOCK(); if (!im->prefetched && im->refs) im->prefetched = 1; pthread_mutex_unlock(&g_tmu);
        g_pf_made++; g_pf_bytes += t->L.size; b += t->L.size;
    }
}
