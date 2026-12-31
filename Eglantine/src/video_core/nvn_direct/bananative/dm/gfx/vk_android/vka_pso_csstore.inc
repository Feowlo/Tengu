// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// vka_pso_csstore.inc, a part of vka_pso.c (included by vka_pso_csfast.inc).
// ---------- EglantinePS5: the compute pipelines made ahead, packed (DM_VK_CS_STORE_MB, live, default 224; 0: off, as before) ----------
// A pipeline made ahead of its first dispatch left its binary in the driver's pipeline cache: the code in the heap, the code in the GPU's shader memory
// and the cache's entry, ~125 KiB a program, so the thousands a racing game sets had no room, and a cache file over DM_VK_PCACHE_MAX_MB is dropped whole.
// Now each is compiled into a cache of its own, whose data is packed (zstd: 65 -> 37 KiB, 60 programs of a cold race) and kept here; the driver keeps
// nothing. The first dispatch hands the data back to the driver and makes its pipeline from it without a compile (0.3 ms on the PC, 0.9 at most, against
// ~370 ms); the cache it came from is merged into g_pc by reference, so the saves hold what was dispatched as before. Found by the module's content
// (mod_cid): another translation, layout or driver misses and compiles as before (FAIL_ON_PIPELINE_COMPILE_REQUIRED: never a compile from here).
// DM_VK_CS_STORE_FILE (read once, default 1; 0: this run's memory alone): kept in vk_compute.bin beside the pipeline cache's file, records added as they
// are made, so the next start goes on where this one stopped. Nothing is written without a pipeline cache file (DM_VK_PCACHE=0). The file is for one
// driver and one translator (vka_rc_stamp), else it starts over; it holds no more than the memory's bound
size_t ZSTD_compress(void* dst, size_t dst_cap, const void* src, size_t src_size, int level);
size_t ZSTD_decompress(void* dst, size_t dst_cap, const void* src, size_t src_size);
size_t ZSTD_compressBound(size_t n);
unsigned ZSTD_isError(size_t code);
uint64_t vka_rc_stamp(void);   // nvn_recompile_big2.inc
enum { CST_N = 16384, CST_MAGIC = 0x31545343, CST_MAGIC_REF = 0x52545343, CST_RAW_MAX = 8 << 20 };   // CST_N: a power of two, at most half full
typedef struct { uint32_t magic, raw, n, pad; uint64_t cid, key, sum; } cst_rec;   // then n packed bytes, padded to 8. key: the game's shader's
typedef struct { uint64_t magic, stamp; uint32_t vendor, device; uint8_t uuid[VK_UUID_SIZE]; } cst_head;
typedef struct { uint64_t cid; uint8_t *z; uint32_t raw, n; } cst_ent;
static cst_ent g_cst[CST_N]; static uint64_t g_cst_key[CST_N];   // by content; the shaders' keys (a set). Both only grow (under g_cst_mu)
static pthread_mutex_t g_cst_mu = PTHREAD_MUTEX_INITIALIZER;
static size_t g_cst_bytes; static unsigned g_cst_n, g_cst_nkey;
static FILE *g_cst_f; static uint8_t *g_cst_out; static size_t g_cst_out_n, g_cst_out_cap; static pthread_mutex_t g_cst_fmu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t cst_cap(void) { const int mb = VKA_ENV("DM_VK_CS_STORE_MB", 224); return V.cache_ctl && mb > 0 ? (uint64_t)mb << 20 : 0; }
static unsigned cst_slot(uint64_t k) { return (unsigned)((k * 0x9E3779B97F4A7C15ull) >> 40) & (CST_N - 1); }
static cst_ent *cst_find(uint64_t cid) {   // its entry, or the empty one it would take
    unsigned i = cst_slot(cid); while (g_cst[i].cid && g_cst[i].cid != cid) i = (i + 1) & (CST_N - 1);
    return &g_cst[i];
}
static void cst_key_put(uint64_t key) {
    if (!key || g_cst_nkey >= CST_N / 2) return;
    unsigned i = cst_slot(key); while (g_cst_key[i] && g_cst_key[i] != key) i = (i + 1) & (CST_N - 1);
    if (!g_cst_key[i]) { g_cst_key[i] = key; g_cst_nkey++; }
}
int vka_cs_store_known(uint64_t key) {   // shader key's pipeline is here (made in this run or read from the file)
    if (!key || !cst_cap()) return 0;
    pthread_mutex_lock(&g_cst_mu);
    unsigned i = cst_slot(key); while (g_cst_key[i] && g_cst_key[i] != key) i = (i + 1) & (CST_N - 1);
    const int r = g_cst_key[i] != 0;
    pthread_mutex_unlock(&g_cst_mu);
    return r;
}
int vka_cs_store_full(void) {   // no more room, or off: what is made ahead from now on would be for nothing
    const uint64_t cap = cst_cap(); if (!cap) return 1;
    pthread_mutex_lock(&g_cst_mu); const int r = g_cst_bytes + (256u << 10) > cap || g_cst_n >= CST_N / 2; pthread_mutex_unlock(&g_cst_mu);
    return r;
}
static _Atomic int g_cst_ready;   // the file was read, or there is none
int vka_cs_store_ready(void) { return atomic_load(&g_cst_ready); }
static void cst_write(int all);
void vka_cs_store_flush(void) { cst_write(1); }
static int cst_has(uint64_t cid) {
    if (!cid || !cst_cap()) return 0;
    pthread_mutex_lock(&g_cst_mu); const int r = cst_find(cid)->cid != 0; pthread_mutex_unlock(&g_cst_mu);
    return r;
}
static int cst_put(uint64_t cid, uint64_t key, uint8_t *z, uint32_t n, uint32_t raw) {   // z is the store's now, or freed: 1 = kept, 2 = there already
    pthread_mutex_lock(&g_cst_mu);
    cst_ent *const e = cst_find(cid);
    const int there = e->cid != 0, ok = there || (g_cst_n < CST_N / 2 && g_cst_bytes + n <= cst_cap());
    if (ok) cst_key_put(key);
    if (ok && !there) { e->z = z; e->n = n; e->raw = raw; e->cid = cid; g_cst_n++; g_cst_bytes += n; z = NULL; }
    pthread_mutex_unlock(&g_cst_mu);
    free(z);
    return !ok ? 0 : there ? 2 : 1;
}
// ---- the file ----
static void cst_write(int all) {   // the records waiting, from a compile thread between two jobs; all 0: once there is 1 MiB of them
    pthread_mutex_lock(&g_cst_fmu);
    if (g_cst_f && g_cst_out_n && (all || g_cst_out_n >= 1u << 20)) {
        if (fwrite(g_cst_out, 1, g_cst_out_n, g_cst_f) != g_cst_out_n || fflush(g_cst_f)) { VRED("compute pipelines: vk_compute.bin not written (errno %d): kept in memory alone from now on", errno); fclose(g_cst_f); g_cst_f = NULL; }
        g_cst_out_n = 0;
    }
    pthread_mutex_unlock(&g_cst_fmu);
}
static void cst_note(uint32_t magic, uint64_t cid, uint64_t key, const uint8_t *z, uint32_t n, uint32_t raw) {
    const cst_rec r = {magic, raw, n, 0, cid, key, fnv(z, n, cid ^ key)}; const size_t pad = (8 - n % 8) % 8, need = sizeof r + n + pad;
    pthread_mutex_lock(&g_cst_fmu);
    if (g_cst_f && g_cst_out_n + need > g_cst_out_cap) {
        const size_t c = (g_cst_out_n + need) * 2; uint8_t *const b = realloc(g_cst_out, c); if (b) { g_cst_out = b; g_cst_out_cap = c; }
    }
    if (g_cst_f && g_cst_out_n + need <= g_cst_out_cap) {
        uint8_t *const o = g_cst_out + g_cst_out_n; memcpy(o, &r, sizeof r); memcpy(o + sizeof r, z, n); memset(o + sizeof r + n, 0, pad); g_cst_out_n += need;
    }
    pthread_mutex_unlock(&g_cst_fmu);
}
static void *cst_open(void *pc_path_) {   // (a thread of its own, pc_open_once) the file read, its good records taken, a torn end cut off
    const char *const pc_path = pc_path_; pthread_setname_np(pthread_self(), "vk-pcopen");
    if (!pc_path[0] || !cst_cap() || VKA_ENV("DM_VK_CS_STORE_FILE", 1) <= 0) { atomic_store(&g_cst_ready, 1); return NULL; }
    char path[1100]; const char *const s = strrchr(pc_path, '/'); snprintf(path, sizeof path, "%.*svk_compute.bin", s ? (int)(s - pc_path + 1) : 0, pc_path);
    cst_head want = {0x4e4547534356ull, vka_rc_stamp(), V.props.vendorID, V.props.deviceID, {0}}, h; memcpy(want.uuid, V.props.pipelineCacheUUID, VK_UUID_SIZE);
    const uint64_t t0 = now_ns();
    FILE *f = fopen(path, "r+b"); int64_t good = 0; unsigned n = 0;
    if (f && fread(&h, sizeof h, 1, f) == 1 && !memcmp(&h, &want, sizeof h)) {
        good = sizeof h;
        for (cst_rec r; fread(&r, sizeof r, 1, f) == 1 && (r.magic == CST_MAGIC || r.magic == CST_MAGIC_REF) && r.cid && r.n && r.n <= CST_RAW_MAX && r.raw && r.raw <= CST_RAW_MAX;) {
            uint8_t *const z = malloc(r.n); uint8_t pad[8]; const size_t p = (8 - r.n % 8) % 8;
            if (!z || fread(z, 1, r.n, f) != r.n || (p && fread(pad, 1, p, f) != p) || fnv(z, r.n, r.cid ^ r.key) != r.sum) { free(z); break; }
            good += (int64_t)(sizeof r + r.n + p);
            if (r.magic == CST_MAGIC_REF) vka_rc_ref_loaded(r.key, r.cid, z, r.n, r.raw);   // (z is its now)
            else if (cst_put(r.cid, r.key, z, r.n, r.raw)) n++;
        }
        if (fflush(f) || ftruncate(fileno(f), (off_t)good) || fseeko(f, (off_t)good, SEEK_SET)) { fclose(f); f = NULL; }
    } else {
        if (f) fclose(f);
        f = fopen(path, "wb"); if (f && (fwrite(&want, sizeof want, 1, f) != 1 || fflush(f))) { fclose(f); f = NULL; }
    }
    pthread_mutex_lock(&g_cst_fmu); g_cst_f = f; pthread_mutex_unlock(&g_cst_fmu);
    VLOG("compute pipelines made ahead: %u of earlier runs read from %s (%.1f MiB, %.0f ms)%s (DM_VK_CS_STORE_FILE)", n, path, good / 1048576.0, (now_ns() - t0) / 1e6, f ? "" : "; it cannot be written");
    atomic_store(&g_cst_ready, 1);
    return NULL;
}
// ---- made ahead, taken by a dispatch ----
static int cst_make(vka_shader *s, const vka_layout *lay, uint64_t cid);
// (vka_cs_ahead_shader) 1 = made here, or no use in making it. Not for a dispatch about to come, which wants its pipeline in g_pc, nor the mesh emulation's
// programs: the asynchronous threads' cache-only try and their marks (nvn_recompile_emu.inc) are for that cache
static int cst_ahead(vka_shader *s, const vka_layout *lay, uint64_t cid) {
    if (t_cs_soon || s->mesh_emu || !cid || !cst_cap()) return 0;
    if (cst_make(s, lay, cid) > 0) cst_write(0);
    return 1;
}
// s's pipeline compiled into a cache of its own and packed: 1 = it is here now
static int cst_make(vka_shader *s, const vka_layout *lay, uint64_t cid) {
    if (g_pc) {   // (the pipeline cache's file had it, or a dispatch made it: nothing to make)
        VkPipeline q = VK_NULL_HANDLE; const VkResult r = cs_create(s, lay, "compute pipeline (cache probe)", &q, VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, g_pc);
        if (q) vk.vkDestroyPipeline(V.dev, q, NULL);
        if (r == VK_SUCCESS) return 0;
    }
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO}; VkPipelineCache c = VK_NULL_HANDLE; VkPipeline p = VK_NULL_HANDLE;
    if (vk.vkCreatePipelineCache(V.dev, &ci, NULL, &c)) return -1;
    int kept = -1; size_t raw = 0; uint8_t *b = NULL, *z = NULL;
    if (cs_create(s, lay, "compute pipeline (speculative)", &p, 0, c) == VK_SUCCESS && p && !vk.vkGetPipelineCacheData(V.dev, c, &raw, NULL) && raw > 32 && raw <= CST_RAW_MAX &&
        (b = malloc(raw)) && !vk.vkGetPipelineCacheData(V.dev, c, &raw, b) && (z = malloc(ZSTD_compressBound(raw)))) {
        const size_t n = ZSTD_compress(z, ZSTD_compressBound(raw), b, raw, 3);
        uint8_t *const fit = ZSTD_isError(n) ? NULL : malloc(n);
        if (fit) {
            memcpy(fit, z, n);
            const int k = cst_put(cid, s->key, fit, (uint32_t)n, (uint32_t)raw);
            if (k == 1) cst_note(CST_MAGIC, cid, s->key, z, (uint32_t)n, (uint32_t)raw);
            kept = k ? 1 : -1;
        }
    }
    if (kept < 0 && p && g_pc && g_merge_fn) g_merge_fn(V.dev, g_pc, 1, &c);   // (no room here: as before)
    free(b); free(z);
    if (p) vk.vkDestroyPipeline(V.dev, p, NULL);
    vk.vkDestroyPipelineCache(V.dev, c, NULL);
    return kept < 0 ? -1 : 1;
}
// cs's pipeline from here: 1 = *p
static int cst_take(vka_shader *cs, const vka_layout *lay, VkPipeline *p) {
    const uint64_t cid = cst_cap() || !cs->mods[DMSH_VK_MOD_BASE] ? mod_cid(cs, DMSH_VK_MOD_BASE) : 0; if (!cid) return 0;
    pthread_mutex_lock(&g_cst_mu); const cst_ent e = *cst_find(cid); pthread_mutex_unlock(&g_cst_mu);   // (an entry's bytes stay until the teardown)
    if (!e.cid) return 0;
    // (a shader-ahead worker took it for this dispatch already: its shader is in g_pc, on the GPU)
    if (g_pc && cs_create(cs, lay, "compute pipeline (cache probe)", p, VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, g_pc) == VK_SUCCESS && *p) return 1;
    *p = VK_NULL_HANDLE;
    const uint64_t t0 = now_ns();
    uint8_t *const b = malloc(e.raw); if (!b) return 0;
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = e.raw, .pInitialData = b}; VkPipelineCache c = VK_NULL_HANDLE; int ok = 0;
    if (ZSTD_decompress(b, e.raw, e.z, e.n) == e.raw && !vk.vkCreatePipelineCache(V.dev, &ci, NULL, &c)) {
        ok = cs_create(cs, lay, "compute pipeline (made ahead)", p, VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, c) == VK_SUCCESS && *p;
        if (ok && g_pc && g_merge_fn) g_merge_fn(V.dev, g_pc, 1, &c);   // (references: what the save writes)
        vk.vkDestroyPipelineCache(V.dev, c, NULL);
    }
    free(b);
    static _Atomic uint64_t ns; static _Atomic unsigned nt[2]; const unsigned k = atomic_fetch_add(&nt[ok], 1) + 1; const uint64_t sum = atomic_fetch_add(&ns, now_ns() - t0) + now_ns() - t0;
    if (!(k & (k - 1))) VLOG("compute pipelines made ahead: %u taken by their dispatches, %u not the dispatch's, %.2f ms each; %u held, %.1f MiB (DM_VK_CS_STORE_MB)", atomic_load(&nt[1]), atomic_load(&nt[0]),
                             sum / 1e6 / (atomic_load(&nt[0]) + atomic_load(&nt[1])), g_cst_n, g_cst_bytes / 1048576.0);
    return ok;
}
static void cst_destroy(void) {   // (vka_pso_destroy: every thread that used it has ended)
    cst_write(1); vka_rc_ref_clear();
    if (g_cst_f) fclose(g_cst_f);
    g_cst_f = NULL; free(g_cst_out); g_cst_out = NULL; g_cst_out_n = g_cst_out_cap = 0;
    for (unsigned i = 0; i < CST_N; i++) free(g_cst[i].z);
    memset(g_cst, 0, sizeof g_cst); memset(g_cst_key, 0, sizeof g_cst_key); g_cst_bytes = 0; g_cst_n = g_cst_nkey = 0;
}
#include "vka_pso_csref.inc"
