// tex_budget.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// Letting images go: which, when and how many, so that the game fits into the console's memory.
// Owns: the step of the clock of image use (g_tick, one a submission); the searches for idle images (evict_cand, rt_stale, dead_cand,
//   relief_cand) and what protects one (pool_guarded: a shader that reads the pool by index may sample it); the block compaction.
// Only an image whose content can be read again from its texture's storage goes, or one nothing can name any more.
// Lock: takes g_tmu itself; functions named _locked, and the *_cand tests, expect it held. When recording workers may hold an
//   image they are waited for first, WITHOUT g_tmu (vka_par_quiesce).
// Threads: the replay thread, once a submission (vka_tex_budget) and between jobs (vka_tex_emergency). nvn_direct_mem_room: the
//   memory service's scanner.
// Entry points: vka_tex_budget, vka_tex_emergency, vka_tex_emergency_wanted, vka_tex_pool_read, evict_any_locked, pool_idle.

// VRAM budget: when the process's device-local use passes BUDGET_HIGH % of the host's budget, compressed images no draw or copy took for BUDGET_IDLE ticks
// (a tick a submission: ~2 s) go, oldest first, until the use is down to BUDGET_LOW %. Only compressed ones: their content is always their texture's storage (no render
// target, no GPU write), so the next use makes the image again and uploads it (vka_tex_get), as mtl_tex_release lets go of a texture. Lichii: also
// uncompressed ones the GPU never wrote (gpu_owned), whose content is their storage as well: on the Steam Deck the idle compressed ones were not enough to stay under the
// budget. Not one held outside the recording
// thread, waiting for a copy back, zero-shared, sparse or of a finalized pool, and only ones with an allocation of their own (4 MiB and up, vka_imgmem.c), whose memory
// goes back to the driver with them (an image in a shared block may leave the block allocated). Without a budget all images stay (a racing game's race peaked at 12.9 GB under a 10 GB cap)
enum { BUDGET_HIGH = 90, BUDGET_LOW = 80, BUDGET_IDLE = 240 };
static int budget_cmp(const void *a, const void *b) { uint64_t x = (*(vka_img *const *)a)->used, y = (*(vka_img *const *)b)->used; return x < y ? -1 : x > y; }
static void blocks_compact(void);
static int evict_any_locked(uint64_t idle, uint64_t bidle);   // (below: an image the budget's eviction would let go of, EglantinePS5)
// Lichii: the live images' memory by class, for the VRAM line (caller holds g_tmu): render targets (attachment use, GPU-written), other GPU-written
// images, ASTC decoded to BC3, other compressed, uncompressed copies of their storage, sparse textures' dense images; of these, dedicated allocations, and images over the
// same storage as an older live image (another shape or format of one texture's memory); residency images' bound tiles (vks_stats) and zero-shared allocations are counted apart
extern _Atomic uint64_t vka_img_detail[4];   // (EglantinePS5: vka_dev.c nvn_direct_mem_detail)
static void img_classes(char *o, size_t n) {
    enum { RT, GPU, ASTC, ASTC1, BCN, UNC, SPD, NCLS };
    static const char *const name[NCLS] = {"targets", "other GPU-written", "ASTC as BC3", "ASTC as BC1", "other compressed", "uncompressed", "sparse dense"};
    uint64_t b[NCLS] = {0}, ded = 0, dup = 0; int c[NCLS] = {0}, nded = 0, ndup = 0;
    for (int i = 0; i < g_nlive; i++) { const vka_img *im = g_live[i];
        if (!im->bytes) continue;
        int k = im->vpool ? SPD : (im->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) && im->gpu_owned ? RT : im->gpu_owned ? GPU
              : im->f.astc_bw ? (im->f.bpb == 8 ? ASTC1 : ASTC) : compressed(&im->f) ? BCN : UNC;
        b[k] += im->bytes; c[k]++;
        if (!im->m.blk) { ded += im->bytes; nded++; }
        int j = im->mem ? memidx_first((uintptr_t)im->mem) : g_nidx;   // (the first image of its storage address is the oldest: memidx keeps creation order)
        if (j < g_nidx && g_idx[j].lo == (uintptr_t)im->mem && g_idx[j].im != im) { dup += im->bytes; ndup++; } }
    atomic_store_explicit(&vka_img_detail[0], b[RT], memory_order_relaxed); atomic_store_explicit(&vka_img_detail[3], dup, memory_order_relaxed);   // (EglantinePS5: nvn_direct_mem_detail)
    size_t k = (size_t)snprintf(o, n, "images by class:");
    for (int i = 0; i < NCLS && k < n; i++) k += (size_t)snprintf(o + k, n - k, " %s %.0f MiB (%d),", name[i], b[i] / 1048576.0, c[i]);
    if (k < n) k += (size_t)snprintf(o + k, n - k, " dedicated %.0f MiB (%d), over another image's storage %.0f MiB (%d)", ded / 1048576.0, nded, dup / 1048576.0, ndup);
    if (k < n) snprintf(o + k, n - k, "; ASTC images made BC1 %llu, BC3 for alpha or unscanned %llu, by their copy group %llu, made again for a copy %llu, sparse made BC1 %llu, sources with alpha made BC1 %llu; sparse ASTC levels x layers opaque %llu, with alpha %llu; copies into them from BC1 %llu, BC3 opaque %llu, BC3 alpha %llu", (unsigned long long)g_bc1_n[0],
                        (unsigned long long)g_bc1_n[1], (unsigned long long)g_bc1_n[2], (unsigned long long)g_bc1_n[3], (unsigned long long)g_bc1_n[4], (unsigned long long)g_bc1_n[5], (unsigned long long)g_arr_sub[0], (unsigned long long)g_arr_sub[1],
                        (unsigned long long)g_arr_src[0], (unsigned long long)g_arr_src[1], (unsigned long long)g_arr_src[2]);
    { size_t k2 = strlen(o); if (k2 < n) snprintf(o + k2, n - k2, "; BC3 kept: size %llu (%.0f MiB), no pool %llu (%.0f), unmapped %llu (%.0f), no data yet %llu (%.0f), alpha %llu (%.0f)",
        (unsigned long long)g_bc3_why[0], g_bc3_why[5] / 1048576.0, (unsigned long long)g_bc3_why[1], g_bc3_why[6] / 1048576.0, (unsigned long long)g_bc3_why[2], g_bc3_why[7] / 1048576.0,
        (unsigned long long)g_bc3_why[3], g_bc3_why[8] / 1048576.0, (unsigned long long)g_bc3_why[4], g_bc3_why[9] / 1048576.0); }
    { size_t k2 = strlen(o); if (k2 < n && (g_ak_n[AK_BC7] | g_ak_n[AK_BC4] | g_ak_n[AK_BC5] | g_ak_burst))   // (EglantinePS5: DM_VK_ASTC_TARGET / DM_VK_ASTC_BC45)
        snprintf(o + k2, n - k2, "; ASTC targets chosen: BC1 %llu, BC3 %llu, BC7 %llu, BC4 %llu, BC5 %llu; BC7 left for BC3 / BC1 in a burst %llu", (unsigned long long)g_ak_n[AK_BC1], (unsigned long long)g_ak_n[AK_BC3],
                 (unsigned long long)g_ak_n[AK_BC7], (unsigned long long)g_ak_n[AK_BC4], (unsigned long long)g_ak_n[AK_BC5], (unsigned long long)g_ak_burst); }
}
static int pool_guarded(const vka_img *im);   // (EglantinePS5: below, for the idle count)
static int vm_hash_on(void); static uint64_t vm_sum_total(void); static uint32_t vs_max(void); static void vm_stats_take(uint64_t s[8]);   // (the texture view memo's counts since the last call: hits, re-checked, of them from the log, misses after a generation step, other misses; EglantinePS5: of the hits, null views and views of the open pass's targets)
// EglantinePS5 (EDEN_MEM_ROOM=1, measurement; src/guest_memory_service.inc MemRoomReport, its scanner's thread, once a minute): the storage of the live images, run by
// run of the guest's backing, with what the image is to it (RoomImage there): 1 the storage's own BC content, whole; 2 whole, transcoded from ASTC; 4 whole, uncompressed;
// 8 GPU-written; 16 levels left out or content still to come, so the storage is to be read again; 32 written by the CPU since it was filled. Images of a sparse pool or of
// a finalized one are left out. The list is copied under the table's lock (room for it taken before), the guest's page table is asked without it. Returns the images
int nvn_direct_mem_room(void (*note)(void *, const void *, size_t, int), void *ctx) {
    typedef struct { const uint8_t *mem; uint64_t n, stamp; const void *span; int k; } ent;
    const int cap = g_nlive + 256; ent *e = cap > 256 ? malloc((size_t)cap * sizeof *e) : NULL; int ne = 0;
    if (!e) return 0;
    tmu_lock(__LINE__);   // (not TMU_LOCK: the releases that wait are left to the renderer's threads)
    for (int i = 0; i < g_nlive && ne < cap; i++) { const vka_img *im = g_live[i];
        if (!im->mem || !im->L.size || im->vpool || im->pdead) continue;
        const int part = !im->from_mem || !im->inited || im->cpu_dirty || im->base || im->dcap || im->alv || im->tas == 1 || im->ast == 1 || im->ast == 2;
        const int k = im->gpu_owned ? 8 : part ? 16 : im->f.astc_bw ? 2 : compressed(&im->f) ? 1 : 4;
        e[ne++] = (ent){im->mem, im->L.size, im->stamp, im->track && k < 8 ? im->span : NULL, k}; }
    pthread_mutex_unlock(&g_tmu);
    for (int i = 0; i < ne; i++) {
        const int k = e[i].span && nvn_dirty_since_span(e[i].span, e[i].mem, (size_t)e[i].n, e[i].stamp) ? 32 : e[i].k;
        for (uint64_t o = 0; o < e[i].n; ) {
            size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)e[i].mem + o, (size_t)(e[i].n - o), &len);
            if (!len) break;   // (not the guest's memory)
            if (b) note(ctx, b, len, k);
            o += len;
        }
    }
    free(e);
    return ne;
}
// EglantinePS5: the guest memory service's pool reserve lacks blocks (src/guest_memory_service.inc KeepPoolReserve: 0 no, 1 yes, 2 down to its hard part; *want: bytes).
// Absent elsewhere
int eden_pool_pressure(unsigned long long *want) __attribute__((weak));
// EglantinePS5 (DM_VK_POOL_EVICT, default 1; 0: off): while the pool reserve lacks blocks, the budget's eviction runs whatever the budget says (on PS5 the budget is the
// pool less EDEN_NVN_BUDGET_SPARE_MIB, and its "use" what the pool lacks of it), for what the reserve lacks, at most DM_VK_BUDGET_TIGHT_MB (64) a look: images in shared
// blocks idle DM_VK_BUDGET_BLOCK_IDLE ticks (~1 minute), and once the reserve is down to its hard part those idle DM_VK_POOL_EVICT_IDLE ticks (default 7200, ~30-60 s at
// 120-240 ticks a second; at least BUDGET_IDLE), as the tight mark's DM_VK_BUDGET_TIGHT_IDLE would. Their space goes back to the pool by the driver's trim, without a
// write, where the reserve would otherwise be made up by packing or the swap store. Only images whose content is their storage (evict_cand), made again at their next use.
// 0, 1 or 2 as eden_pool_pressure
static int pool_pressure(uint64_t *want) {
    unsigned long long w = 0;
    if (!eden_pool_pressure || !VKA_ENV("DM_VK_POOL_EVICT", 1)) return 0;
    const int p = eden_pool_pressure(&w);
    *want = w;
    return w > 0 ? p : 0;
}
static uint64_t pool_idle(void) { int64_t v = VKA_ENV("DM_VK_POOL_EVICT_IDLE", 7200); return v < BUDGET_IDLE ? BUDGET_IDLE : (uint64_t)v; }
// EglantinePS5 (memory made ready early, src/guest_memory_service.inc ReclaimEarlyLook; EDEN_RECLAIM_EARLY): the steps above are two, and the second came when the reserve was
// already at its hard part: in a 4 h soak of a racing game the pool then ran dry up to 14 times a half hour, and each time the write emergency let go of every image idle
// 5-10 s (19 GiB over the run, 61,571 images, most drawn again), 10 s before the driver's trim could give any of it back. The memory service now says how hard it is
// working to keep memory ready, 0-1000 (eden_pool_evict_effort: it rises over ~30 s while too little is ready, and falls again), and the idle ticks after which an image in
// a shared block may go slide with it, from DM_VK_BUDGET_BLOCK_IDLE at 0 down to DM_VK_POOL_EVICT_EARLY_IDLE (default 3600, 15-30 s; 0: off; at least BUDGET_IDLE) at
// 1000: a little sooner, a while before memory runs out, at most DM_VK_BUDGET_TIGHT_MB a look as the steps above. 0: no effort (or none to ask)
int eden_pool_evict_effort(void) __attribute__((weak));
static uint64_t pool_early_idle(void) {
    if (!eden_pool_evict_effort) return 0;
    const int64_t lo0 = VKA_ENV("DM_VK_POOL_EVICT_EARLY_IDLE", 3600); if (lo0 <= 0) return 0;
    const int e = eden_pool_evict_effort(); if (e <= 0) return 0;
    const uint64_t lo = lo0 < BUDGET_IDLE ? BUDGET_IDLE : (uint64_t)lo0, hi = block_idle() ? block_idle() : pool_idle();
    return hi <= lo ? hi : hi - (hi - lo) * (uint64_t)(e > 1000 ? 1000 : e) / 1000;
}
// EglantinePS5 (the write emergency, src/guest_memory_service.inc WaitForBlock; eden_pool_pressure answers 3): a write of the guest's memory waits for a block, which ends
// the session when it is refused. Until it has one, and a few seconds after, every image the budget may take that was idle DM_VK_POOL_EVICT_URGENT_IDLE ticks (default
// 1200, 5-10 s of a race; at least BUDGET_IDLE) goes, up to DM_VK_POOL_EVICT_URGENT_MB (256) a look, and the look is made between submissions too (vka_tex_emergency, from
// the replay thread while it has no job: the game may be the thread that waits, and then nothing is submitted). Those looks count no tick: what the game drew until it
// stopped stays. DM_VK_POOL_URGENT line on stderr, once a second at most while it lasts.
static uint64_t pool_urgent_idle(void) { int64_t v = VKA_ENV("DM_VK_POOL_EVICT_URGENT_IDLE", 1200); return v < BUDGET_IDLE ? BUDGET_IDLE : (uint64_t)v; }
static _Atomic uint64_t g_urgent_n[5];   // looks at a submission, looks between submissions, images let go, their bytes, block compactions asked
static void tex_budget(int between);
static int g_be_most;   // (EglantinePS5: budget_evict_locked's limit for tex_budget's look; under g_tmu)
void vka_tex_budget(void) { tex_budget(0); }
int vka_tex_emergency_wanted(void) { uint64_t w = 0; return pool_pressure(&w) == 3; }
void vka_tex_emergency(void) { if (g_tick && vka_tex_emergency_wanted()) tex_budget(1); }   // (g_tick: not before the first submission's look, which follows vka_init)
static uint64_t drop_imgs_locked(vka_img **c, int nc);
static void tl_note(void);
static void pool_shrink(void) {   // EglantinePS5 (DM_VK_POOL_SHRINK_MIB, above psk_ent): one look
    static uint64_t next, line_at, line_n; static int was_crit; static struct { uint64_t at, bytes; } gave[16];   // (gave: by second, what the looks gave)
    const int64_t mark = (int64_t)VKA_ENV("DM_VK_POOL_SHRINK_MIB", 0) << 20; if (mark <= 0 || !pool_read_now()) return;
    const int64_t fr = pool_free_est(); if (fr < 0) return;
    const uint64_t t = now_ns(), sec = t / 1000000000ull; int64_t want = mark - fr;
    for (int i = 0; i < 16; i++) if (gave[i].at && sec - gave[i].at < 12) want -= (int64_t)gave[i].bytes;
    const int crit = vka_pool_critical();
    if (want > 0 && (g_tick >= next || (crit && !was_crit))) {
        was_crit = crit;
        uint64_t cap = (uint64_t)VKA_ENV("DM_VK_POOL_SHRINK_MB", 24) << 20;
        if (fr < (64ll << 20) && cap > (8u << 20)) cap = 8u << 20;   // (the smaller images are made before the old ones' memory is back: little at a time when nothing is free)
        const uint64_t min = (uint64_t)VKA_ENV("DM_VK_POOL_SHRINK_KB", 256) << 10; const int64_t iv = VKA_ENV("DM_VK_POOL_SHRINK_IDLE", 1200);
        const uint64_t idle = iv < 8 ? 8 : (uint64_t)iv; const int fill = VKA_ENV("DM_VK_POOL_SHRINK_FILL", 1);
        int pin = 1, nc = 0; vka_img **c = NULL;   // (always the wait: a pool-reading draw a DM_VK_PAR worker still records may name any of them)
        for (;;) {
            TMU_LOCK(); nc = 0; c = malloc((size_t)(g_nlive ? g_nlive : 1) * sizeof *c);
            memset(g_pk_n, 0, sizeof g_pk_n); memset(g_pk_b, 0, sizeof g_pk_b); g_pk_looks++;
            for (int i = 0; c && i < g_nlive; i++) if (psk_cand(g_live[i], min, idle, crit, fill)) c[nc++] = g_live[i];
            if (!nc || !pin) break;
            free(c); pthread_mutex_unlock(&g_tmu); vka_par_quiesce("textures made smaller for the pool"); pin = 0;
        }
        if (nc && !vka_par_busy()) {
            qsort(c, (size_t)nc, sizeof *c, psk_cmp);
            uint64_t took = 0; int n = 0;
            while (n < nc && (!n || took + c[n]->bytes <= cap) && (int64_t)(took / 4 * 3) < want) {
                if (!psk_set(c[n]->serial, c[n]->base + 1)) break;
                took += c[n]->bytes; if (c[n]->base) g_psk_n[2]++; n++; }
            (void)drop_imgs_locked(c, n);
            g_psk_n[0] += (uint64_t)n; g_psk_n[1] += took;
            const int k = (int)(sec % 16); if (gave[k].at != sec) { gave[k].at = sec; gave[k].bytes = 0; } gave[k].bytes += took / 4 * 3;
        } else if (!nc) next = g_tick + 1024;   // (none left: not looked for at every look)
        free(c); pthread_mutex_unlock(&g_tmu);
    }
    if (!crit) was_crit = 0;
    if (t - line_at >= 10000000000ull) {
        TMU_LOCK(); const uint64_t o[5] = {g_psk_n[0], g_psk_n[1], g_psk_n[2], g_psk_n[3], g_psk_n[4]}; pthread_mutex_unlock(&g_tmu);
        if (o[0] != line_n) { line_at = t; uint64_t all = 0; const uint64_t in = vka_imem_block_free(&all);
            VLOG("pool reserve: %.0f MiB free (estimate, %.0f wanted: DM_VK_POOL_SHRINK_MIB): %llu textures of a pool read by index made smaller in the last looks, %llu so far (%.0f MiB let go of, %llu of them to level 2); %llu made again (%.0f MiB); %.0f of %.0f MiB free in the image blocks%s",
                 fr / 1048576.0, mark / 1048576.0, (unsigned long long)(o[0] - line_n), (unsigned long long)o[0], o[1] / 1048576.0, (unsigned long long)o[2], (unsigned long long)o[3], o[4] / 1048576.0,
                 in / 1048576.0, all / 1048576.0, g_tick < next ? "; none left to make smaller now" : "");
            line_n = o[0]; } }
}
// EglantinePS5 (DM_VK_HEAP_RELIEF, live, default 1; 0: off, as before. PS5): a request of the app's own heap waits for memory (eden_memory_emergency_heap, the new handler of
// headless/main.cpp), and is the end of the session when it gets none. The urgent look finds next to nothing in a game whose shaders read the texture pool by index: no image
// a registered ID names may go (DM_VK_EVICT_POOL_GUARD), as each comes back at the next such draw. A sports game (run 384m) ended so at 118 s, for
// 7 MiB, with 4,480 MiB of images, 2,070 of them compressed ones idle 30 s: 388 looks let go of 8 MiB. pool_shrink does not help there: it goes by submissions, and
// none came. So here, by the clock, up to DM_VK_HEAP_RELIEF_MB (256) in 12 s (the driver keeps what goes RADV_PS5_TRIM_QUARANTINE_MS, 10 s, unless it was an allocation of its own):
//   - first images that come back a level smaller (psk_ent: coarser, never blank), those with an allocation of their own first, then in the order of their blocks;
//   - after 1 s of waiting also those that cannot (one level, or two left out already) of 2 MiB and more: they come back as they were at the next draw that
//     reads the pool, which may have to wait for their memory; the heap's request has had its own by then.
// Only images whose content is their storage, not used for DM_VK_POOL_EVICT_URGENT_IDLE ticks. Between submissions nothing would write the pool slots that show them, and
// they would keep their memory until the next one (img_after): ghosts_pass is run here, on the replay thread, which records nothing then. DM_VK_HEAP_RELIEF line, each second at most
unsigned eden_memory_emergency_heap(void) __attribute__((weak));   // (src/guest_memory_service.inc) ms since the heap's request began to wait; 0: none waits
static int relief_smaller(const vka_img *im) {
    return im->refs == 1 && im->levels >= 2 && im->base < 2 && compressed(&im->f) && !im->brt && (im->d.target == NVN_TEXTURE_TARGET_2D || im->d.target == NVN_TEXTURE_TARGET_2D_ARRAY) && im->w >= 64 && im->h >= 64
        && !(im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_IMAGE)) && psk_get(im->serial) <= im->base; }
static int relief_cand(const vka_img *im, uint64_t idle, int whole) {   // (caller holds g_tmu)
    if (im->bytes < (64u << 10) || im->used + idle >= g_tick || !im->inited || !im->from_mem || im->gpu_owned || im->holds || im->wb_pending || im->m.z || im->vpool || im->rs || im->pdead || im->tas || im->ast
        || im->scaled || im->vdiscarded || !im->mem || !im->L.size || !(im->mode == ST_TRACK || im->mode == ST_FILL) || acopy_get((uintptr_t)im->mem)) return 0;
    return relief_smaller(im) || (whole && im->bytes >= (2u << 20)); }
static int relief_cmp(const void *a, const void *b) {
    const vka_img *x = *(vka_img *const *)a, *y = *(vka_img *const *)b; const int sx = relief_smaller(x), sy = relief_smaller(y);
    if (sx != sy) return sy - sx;
    if (!x->m.blk != !y->m.blk) return !y->m.blk - !x->m.blk;
    return psk_cmp(a, b); }
static void heap_relief(int between) {
    static uint64_t from_ns, given, next_ns, line_ns, total, nsmall, nwhole;   // (the replay thread's)
    const unsigned ms = eden_memory_emergency_heap ? eden_memory_emergency_heap() : 0;
    if (!ms || !VKA_ENV("DM_VK_HEAP_RELIEF", 1)) return;
    const uint64_t t = now_ns(), want = (uint64_t)VKA_ENV("DM_VK_HEAP_RELIEF_MB", 256) << 20;
    // (between submissions an image that goes waits for the last one committed, as vka_tex_sub_first's; asked before g_tmu)
    const uint64_t lc = between && vka_worker_on() && !V.multi ? vka_rp_last_commit() : 0;
    const int early = lc && !vka_up_open() && vka_up_reached(vka_up_next() - 1, 0);
    if (t - from_ns >= 12000000000ull) { from_ns = t; given = 0; }
    uint64_t took = 0, own = 0; int n = 0, ns = 0, nc = 0;
    if (given < want && t >= next_ns) {
        next_ns = t + 100000000ull;
        const uint64_t idle = pool_urgent_idle(); vka_img **c = NULL;
        for (int pin = 1;; pin = 0) {   // (as pool_shrink: the DM_VK_PAR workers record what they have first)
            TMU_LOCK(); nc = 0; c = malloc((size_t)(g_nlive ? g_nlive : 1) * sizeof *c);
            for (int i = 0; c && i < g_nlive; i++) if (relief_cand(g_live[i], idle, ms >= 1000)) c[nc++] = g_live[i];
            if (!nc || !pin) break;
            free(c); pthread_mutex_unlock(&g_tmu); vka_par_quiesce("memory for the app's heap");
        }
        if (nc && !vka_par_busy()) {
            qsort(c, (size_t)nc, sizeof *c, relief_cmp);
            while (n < nc && given + took < want) { const vka_img *im = c[n];
                if (relief_smaller(im)) { if (!psk_set(im->serial, im->base + 1)) break; ns++; }
                if (!im->m.blk) own += im->bytes;
                took += im->bytes; n++; }
            if (early) t_rel_early = lc;
            (void)drop_imgs_locked(c, n);
            t_rel_early = 0;
            given += took; total += took; nsmall += (uint64_t)ns; nwhole += (uint64_t)(n - ns);
        }
        free(c); pthread_mutex_unlock(&g_tmu);
    }
    if (between && vka_worker_on()) { TMU_LOCK(); ghosts_pass(); pthread_mutex_unlock(&g_tmu); }
    if (n || t - line_ns >= 1000000000ull) { line_ns = t;
        vka_errf("DM_VK_HEAP_RELIEF waited_ms=%u between=%d candidates=%d let_go=%d (%lluMiB, %lluMiB in allocations of their own) smaller=%d | so far smaller=%llu whole=%llu %lluMiB\n", ms, between, nc, n,
                 (unsigned long long)(took >> 20), (unsigned long long)(own >> 20), ns, (unsigned long long)nsmall, (unsigned long long)nwhole, (unsigned long long)(total >> 20)); }
}
static void tex_budget(int between) {
    static uint64_t evicted, evicted_bytes;
    if (!between && ++g_tick % 4) return;   // (the use read about once a frame)
    uint64_t usage = 0, budget = 0;
    int have = vka_mem_budget(&usage, &budget);
    atomic_store_explicit(&g_tight_use, have && budget && usage * 100 >= budget * (uint64_t)VKA_ENV("DM_VK_BUDGET_TIGHT_PCT", 100), memory_order_relaxed);   // (vka_mem_tight)
    if (between) { static uint64_t nb; if (++nb % 64 == 0) { atomic_fetch_add_explicit(&g_urgent_n[4], 1, memory_order_relaxed); blocks_compact(); } }
    else if (g_tick % 64 == 0) { blocks_compact(); vka_test_ballast(0); }   // (EglantinePS5: DM_VK_TEST_BALLAST_MIB, one piece a look; nothing when it is 0 and none is held)
    if (!between && g_tick % 16 == 0) shrink_update();
    static uint64_t vram_at; uint64_t vnow = now_ns();
    if (!between && vnow - vram_at >= 10000000000ull) { vram_at = vnow;   // (Lichii: every 10 s, what the budget sees against the replay's own memory)
        char h[256], im[1200]; void vka_heap_line(char *, size_t); vka_heap_line(h, sizeof h); vka_imem_stats(im, sizeof im);
        char cl[1024], sp[448];
        int ni; uint32_t ns; TMU_LOCK(); uint64_t img = vka_tex_mem_nolock(&ni); img_classes(cl, sizeof cl); pthread_mutex_unlock(&g_tmu); uint64_t scr = vka_scratch_bytes(&ns);
        vks_stats(sp, sizeof sp);
        int vka_dpool_count(void);
        VLOG("VRAM: host use %.0f of budget %.0f MiB; driver %s; replay images %.0f MiB (%d), scratch %.0f MiB, mesh emulation buffers %.0f MiB, %d descriptor pools; %s; %s; %s", have ? usage / 1048576.0 : -1.0, have ? budget / 1048576.0 : -1.0, h,
             img / 1048576.0, ni, scr / 1048576.0, atomic_load_explicit(&vka_memu_bytes, memory_order_relaxed) / 1048576.0, vka_dpool_count(), im, cl, sp);
        {   // EglantinePS5: the residency images with the most bound tiles, and the largest other images
            enum { TOP = 8 }; const vka_img *top[TOP] = {0}; uint64_t tb[TOP] = {0}; const vka_img *big[TOP] = {0};
            TMU_LOCK();
            for (int i = 0; i < g_nlive; i++) { const vka_img *x = g_live[i];
                if (x->rs) { uint64_t b = vks_img_bytes(x->rs); for (int k = 0; k < TOP; k++) if (b > tb[k]) { for (int j = TOP - 1; j > k; j--) { tb[j] = tb[j - 1]; top[j] = top[j - 1]; } tb[k] = b; top[k] = x; break; } }
                else for (int k = 0; k < TOP; k++) if (!big[k] || x->bytes > big[k]->bytes) { for (int j = TOP - 1; j > k; j--) big[j] = big[j - 1]; big[k] = x; break; } }
            char o[1400]; size_t k = (size_t)snprintf(o, sizeof o, "bound tiles by image:");
            for (int i = 0; i < TOP && top[i] && k < sizeof o; i++) k += (size_t)snprintf(o + k, sizeof o - k, " serial %llu %ux%ux%u fmt %#x from %u: %.0f MiB;", (unsigned long long)top[i]->serial,
                                                                                     top[i]->d.width, top[i]->d.height, top[i]->layers, top[i]->d.format, top[i]->base, tb[i] / 1048576.0);
            if (k < sizeof o) k += (size_t)snprintf(o + k, sizeof o - k, " largest images:");
            for (int i = 0; i < TOP && big[i] && k < sizeof o; i++) k += (size_t)snprintf(o + k, sizeof o - k, " serial %llu %ux%ux%u fmt %#x%s%s: %.0f MiB;", (unsigned long long)big[i]->serial,
                                                                                     big[i]->w, big[i]->h, big[i]->layers, big[i]->d.format, big[i]->gpu_owned ? " gpu" : "", big[i]->vpool ? " sparse-dense" : "", big[i]->bytes / 1048576.0);
            pthread_mutex_unlock(&g_tmu);
            VLOG("%s", o);
            {   // EglantinePS5: what eviction could take: images idle (no draw, copy or view took them) for 30 s / 120 s, by kind, and of those in shared blocks
                uint64_t id30[3] = {0}, id120[3] = {0}, blk30 = 0, grd120 = 0, ticks30 = 0, ticks120 = 0, st30 = 0; int nst30 = 0;
                static uint64_t t_prev, tick_prev; uint64_t tn = now_ns();
                double tps = t_prev && tn > t_prev ? (double)(g_tick - tick_prev) / ((tn - t_prev) / 1e9) : 30.0; t_prev = tn; tick_prev = g_tick;
                ticks30 = (uint64_t)(tps * 30); ticks120 = (uint64_t)(tps * 120);
                TMU_LOCK();
                for (int i = 0; i < g_nlive; i++) { vka_img *x = g_live[i]; if (!x->bytes || x->rs) continue;
                    int k = x->gpu_owned ? 0 : compressed(&x->f) ? 1 : 2;
                    if (x->used + ticks30 < g_tick) { id30[k] += x->bytes; if (x->m.blk) blk30 += x->bytes;
                        if (k == 0 && rt_stale(x, ticks30 > BUDGET_IDLE ? ticks30 : BUDGET_IDLE)) { st30 += x->bytes; nst30++; } }   // (EglantinePS5: DM_VK_RT_STALE's candidates)
                    if (x->used + ticks120 < g_tick) { id120[k] += x->bytes; if (k && pool_guarded(x)) grd120 += x->bytes; } }
                atomic_store_explicit(&vka_img_detail[1], id120[0] + id120[1] + id120[2], memory_order_relaxed); atomic_store_explicit(&vka_img_detail[2], grd120, memory_order_relaxed);
                const int nrsk = g_nrsk; const uint64_t rsk0 = g_rsk_bytes[0], rsk1 = g_rsk_bytes[1];
                const uint64_t sh[6] = {g_shrunk, g_shrunk_bytes, g_pshrunk[1], g_pshrunk_bytes[1], g_pshrunk[2], g_pshrunk_bytes[2]}, gd[2] = {g_guarded, g_guarded_bytes};   // (EglantinePS5: the "pool" line)
                pthread_mutex_unlock(&g_tmu);
                VLOG("idle images: 30 s %.0f MiB (GPU-written %.0f, compressed %.0f, other %.0f; %.0f MiB of it in shared blocks), 120 s %.0f MiB (%.0f / %.0f / %.0f); %.1f ticks a second; "
                     "GPU-written idle 30 s under a target drawn after them %.0f MiB (%d); stale render targets let go of so far (DM_VK_RT_STALE) %llu (%.0f MiB; while memory was short %llu, %.0f MiB); "
                     "big ASTC images made again one level smaller (DM_VK_RESHRINK_MB) %d (%.0f MiB let go of, %.0f MiB made again so far)",
                     (id30[0] + id30[1] + id30[2]) / 1048576.0, id30[0] / 1048576.0, id30[1] / 1048576.0, id30[2] / 1048576.0, blk30 / 1048576.0,
                     (id120[0] + id120[1] + id120[2]) / 1048576.0, id120[0] / 1048576.0, id120[1] / 1048576.0, id120[2] / 1048576.0, tps,
                     st30 / 1048576.0, nst30, (unsigned long long)atomic_load(&g_stale_n[1]), atomic_load(&g_stale_n[2]) / 1048576.0, (unsigned long long)atomic_load(&g_stale_n[3]),
                     atomic_load(&g_stale_n[4]) / 1048576.0, nrsk, rsk0 / 1048576.0, rsk1 / 1048576.0);
                {   // EglantinePS5: the pool's marks and floor, and what they did so far
                    const int64_t pf = pool_free_est();
                    { TMU_LOCK(); const uint64_t ri[6] = {g_relid[0], g_relid[1], g_relid[2], g_relid[3], g_relid[4], g_relid[5]}, dd[4] = {g_dead_n[0], g_dead_n[1], g_dead_n[2], g_dead_n[3]}, nz[2] = {g_rel_nz[0], g_rel_nz[1]}; int no = 0; uint64_t ob = 0;
                      for (int i = 0; i < g_nlive; i++) if (g_live[i]->orphan) { no++; ob += g_live[i]->bytes; }
                      pthread_mutex_unlock(&g_tmu);
                      VLOG("released IDs (DM_VK_REL_IDS): %llu IDs named a texture when the game finalized it; written again since: %llu read the null view instead of a zero image (%llu of them without one made first, %.0f MiB of storage: DM_VK_REL_IDS_NOZERO), %llu the view of another texture's image, %llu got an image from their storage (orphans: %d live now, %.0f MiB; %llu let go of under the floor, %.0f MiB); images of finalized pools let go of %llu (%.0f MiB; DM_VK_DEAD_EVICT), never-written zero-shared images %llu (on allocations of %.0f MiB; DM_VK_ZERO_PARK); %d IDs listed (the null view, or another texture's image without a reference), %llu written again for a live texture's image of their storage and shape, %llu written the null view when the image they showed went",
                           (unsigned long long)ri[0], (unsigned long long)ri[1], (unsigned long long)nz[0], nz[1] / 1048576.0, (unsigned long long)ri[2], (unsigned long long)ri[3], no, ob / 1048576.0, (unsigned long long)ri[4], ri[5] / 1048576.0, (unsigned long long)dd[0], dd[1] / 1048576.0, (unsigned long long)dd[2], dd[3] / 1048576.0, g_npark - g_park_holes, (unsigned long long)g_park_woken, (unsigned long long)g_park_nulled); }
                    VLOG("pool: %.0f MiB free (estimate); ASTC textures made smaller so far %llu (%.0f MiB of storage; of them for the pool's mark, not the heap's: one level %llu, %.0f MiB, two levels %llu, %.0f MiB); "
                         "below the floor (DM_VK_POOL_CRITICAL_MIB) %llu times, %.1f s; below the target (DM_VK_POOL_TARGET_MIB) %llu times, %.1f s%s; evictions refused for images a pool-reading shader may sample (DM_VK_EVICT_POOL_GUARD) %llu (%.0f MiB), the pool read by index %s",
                         pf / 1048576.0, (unsigned long long)sh[0], sh[1] / 1048576.0, (unsigned long long)sh[2], sh[3] / 1048576.0, (unsigned long long)sh[4], sh[5] / 1048576.0,
                         (unsigned long long)atomic_load(&g_crit_n), mark_s(&g_crit_ns, &g_crit_at, &g_crit_was), (unsigned long long)atomic_load(&g_low_n), mark_s(&g_low_ns, &g_low_at, &g_low_was), atomic_load(&g_low_was) ? " (below it now)" : "", (unsigned long long)gd[0], gd[1] / 1048576.0, pool_read_now() ? "now" : "not lately");
                    { TMU_LOCK(); const uint64_t q[4] = {g_rfn[0], g_rfn[1], g_rfn[2], g_rfn[3]}; const uint64_t u = g_u32n; pthread_mutex_unlock(&g_tmu); static uint64_t was; const uint64_t s = q[0] + q[2] + q[3] + u;
                      if (s != was) { was = s;
                          VLOG("view formats: %llu images made again for a view their format list did not have (DM_VK_VIEW_REMAKE), %llu of them at a submission's start; %llu views made in the image's own format until then; %llu images refused; %llu images given R32_UINT at their creation (DM_VK_E5_LIST)",
                               (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)u); } }
                    shrink_why_line();
                }
            }
            if (sparse_discard_on()) VLOG("sparse textures' storage released after upload so far: %.0f MiB (DM_VK_SPARSE_DISCARD)", eden_guest_discarded() / 1048576.0);
            uint64_t vs[8]; vm_stats_take(vs);   // (EglantinePS5: every recording thread's memo)
            VLOG("texture view memo: %llu hits (%llu of them re-checked after a texture or image went, %llu of those from the generation log: DM_VK_TEX_MEMO_LOG), %llu misses after one went (generation %u), %llu other misses; of the hits, %llu null views (DM_VK_TEX_MEMO_NULL) and %llu views of the open pass's targets (DM_VK_TEX_MEMO_PASS); of the other misses, %llu found another binding's entry in their place (DM_VK_TEX_MEMO_HASH=%d)",
                 (unsigned long long)vs[0], (unsigned long long)vs[1], (unsigned long long)vs[2], (unsigned long long)vs[3], (unsigned)atomic_load(&g_tgen), (unsigned long long)vs[4], (unsigned long long)vs[5], (unsigned long long)vs[6], (unsigned long long)vs[7], vm_hash_on());
            { static uint64_t s0; const uint64_t st = vm_sum_total(); VLOG("texture view memo: %llu of the re-checks from the generation log answered by its summaries of %u steps (DM_VK_TEX_MEMO_SUM, _STEPS)", (unsigned long long)(st - s0), vs_max()); s0 = st; }
        }
    }
    // EglantinePS5 (DM_VK_RT_STALE, below rt_stale): render targets another target was drawn over since, about once a second whatever the budget says (their
    // bytes are gone on the original console too); the DM_VK_PAR workers first when one goes, as for the budget's eviction below
    if (!between && g_tick % (vka_pool_critical() ? 8 : vka_pool_low() ? 16 : 256) == 0 && VKA_ENV("DM_VK_RT_STALE", 1)) {   // (EglantinePS5: every third frame or so under the pool's target, every other one under its floor: a scan of the live images, ~0.1 ms)
        const uint64_t si = rt_stale_idle(0); int spin = vka_par_pin_wanted(), sn = 0, dn = 0, any = 0;
        const int low = vka_pool_low(), crit = vka_pool_critical();
        TMU_LOCK();
        for (int i = 0; i < g_nlive && !any; i++) any = rt_stale(g_live[i], si) || (low && dead_cand(g_live[i], si, crit));
        if (any && (spin || si < BUDGET_IDLE)) { pthread_mutex_unlock(&g_tmu); vka_par_quiesce("stale render targets"); TMU_LOCK(); }   // (EglantinePS5: always under BUDGET_IDLE, whose rule let the wait be left out)
        if (any) (void)rt_stale_evict_locked(si, 0, 0, &sn);
        if (any && low) (void)dead_evict_locked(si, crit, &dn);   // (EglantinePS5, DM_VK_DEAD_EVICT: images of finalized pools, and under the floor those of finalized textures)
        pthread_mutex_unlock(&g_tmu);
    }
    if (!between) pool_dump();   // (EglantinePS5, DM_VK_POOL_DUMP: what holds the image memory, when the pool first crosses its floor and every 10 s under it)
    // EglantinePS5 (DM_VK_RESHRINK_MB, above reshrink_cand): the largest ASTC image made at full size before textures were made one level smaller, let go of to be
    // made again from level 1. It may be in use: the DM_VK_PAR workers record what they have first, and nothing goes while they are still busy
    if (!between && g_tick % 256 == 128 && rsk_min() && shrink_now()) {   // (EglantinePS5: the pool's mark too, shrink_now)
        const uint64_t rmin = rsk_min(); int rpin = vka_par_pin_wanted(); vka_img *big = NULL;
        for (;;) {
            TMU_LOCK(); big = NULL;
            for (int i = 0; i < g_nlive; i++) if (reshrink_cand(g_live[i], rmin) && (!big || g_live[i]->bytes > big->bytes)) big = g_live[i];
            if (!big || !rpin) break;
            pthread_mutex_unlock(&g_tmu); vka_par_quiesce("a big ASTC image made again one level smaller"); rpin = 0;
        }
        if (big && !vka_par_busy()) {
            g_rsk_made[g_nrsk] = 0; g_rsk[g_nrsk++] = big->serial; g_rsk_bytes[0] += big->bytes;
            VLOG("big ASTC or BC texture serial %llu %ux%u layers %u levels %u format %#x (VkFormat %d): %.1f MiB made from level 0 before textures were made one level smaller (the device heap "
                 "at DM_VK_SHRINK_HEAP_PCT of its budget): let go of, made again from level 1 at its next use (DM_VK_RESHRINK_MB=%.0f; %d so far)", (unsigned long long)big->serial,
                 big->d.width, big->d.height, big->layers, big->levels, big->d.format, big->f.vk, big->bytes / 1048576.0, rmin / 1048576.0, g_nrsk);
            vka_img *one[1] = {big}; (void)drop_imgs_locked(one, 1);
        }
        pthread_mutex_unlock(&g_tmu);
    }
    if (!between) tl_note();   // (EglantinePS5: the burst line)
    if (!between && g_tick % 32 == 4 && g_noomr) oomr_pass();   // (EglantinePS5, DM_VK_OOM_RETRY_MIB)
    if (!between && g_tick % 32 == 20) pool_shrink();   // (EglantinePS5, DM_VK_POOL_SHRINK_MIB)
    heap_relief(between);   // (EglantinePS5, DM_VK_HEAP_RELIEF)
    uint64_t pwant = 0; const int pool = pool_pressure(&pwant);   // (EglantinePS5: the pool reserve lacks blocks, DM_VK_POOL_EVICT)
    const int over = have && usage * 100 > budget * BUDGET_HIGH;
    if (!over && !pool) return;
    uint64_t want = over ? usage - budget / 100 * BUDGET_LOW : 0;
    if (pool && pwant > want) want = pwant;
    // EglantinePS5 (DM_VK_BUDGET_TIGHT_IDLE): past the tight mark, images in shared blocks idle that many ticks may go as well, at most DM_VK_BUDGET_TIGHT_MB a look;
    // while the pool reserve lacks blocks, those idle DM_VK_POOL_EVICT_IDLE ticks (the shorter of the two)
    uint64_t ti = atomic_load_explicit(&g_tight_use, memory_order_relaxed) ? tight_idle() : 0;
    if (pool >= 2 && (!ti || pool_idle() < ti)) ti = pool_idle();
    if (pool) { const uint64_t ei = pool_early_idle(); if (ei && (!ti || ei < ti)) ti = ei; }   // (EglantinePS5: memory made ready early, by the service's effort)
    if (pool == 3 && pool_urgent_idle() < ti) ti = pool_urgent_idle();   // (EglantinePS5: the write emergency)
    const uint64_t bi = ti && (ti < block_idle() || !block_idle()) ? ti : block_idle();
    if (bi != block_idle() || pool) { const uint64_t cap = (uint64_t)(pool == 3 ? VKA_ENV("DM_VK_POOL_EVICT_URGENT_MB", 256) : VKA_ENV("DM_VK_BUDGET_TIGHT_MB", 64)) << 20; if (cap && want > cap) want = cap; }
    // EglantinePS5: a scan that could not free what it wanted is not repeated for ~100 ticks (half a second in a racing game's race) unless the use grew since:
    // above the high mark with nothing idle enough, every check scanned and sorted all live images again (1.7% of the replay thread in the race's first lap)
    static uint64_t retry_tick, retry_usage, urgent_retry_ns;
    if (pool == 3) { if (vnow < urgent_retry_ns) return; }   // (the write emergency: by the clock, 50 ms after a look that found too little; ticks stand still while the game waits)
    else if (g_tick < retry_tick && usage <= retry_usage) return;
    const uint64_t te0 = g_tight_bytes;
    const int pin = vka_par_pin_wanted();   // (EglantinePS5, DM_VK_IMG_PIN with DM_VK_PW_LAZY=1: asked before the table lock, which the workers take)
    TMU_LOCK();
    // (a queued or recording DM_VK_PAR segment may name an image going: the workers first, only when one goes. The lock is let go for the wait; the scan below is
    // made again under it: no segment was given meanwhile)
    // (EglantinePS5, DM_VK_RT_STALE: render targets another target was drawn over, idle DM_VK_RT_STALE_OOM_IDLE ticks, go first: in run 2 the write emergency let
    // go of 3,515 textures (1,061 MiB, "DM_VK_POOL_URGENT") that the next frames made again in bursts of 2,500-3,200 new textures, 1-10 s each, while 850-1,050 MiB of
    // GPU-written images sat idle 30 s)
    const uint64_t sti = rt_stale_idle(1); int stany = 0;
    if (pin && VKA_ENV("DM_VK_RT_STALE", 1)) for (int i = 0; i < g_nlive && !stany; i++) stany = rt_stale(g_live[i], sti);
    if (pin && (stany || evict_any_locked(BUDGET_IDLE, bi))) { pthread_mutex_unlock(&g_tmu); vka_par_quiesce("the VRAM budget's eviction"); TMU_LOCK(); }
    int sn = 0; uint64_t sfreed = want ? rt_stale_evict_locked(sti, want, 1, &sn) : 0;
    if (pool == 3 && sfreed < want) { int dn = 0; sfreed += dead_evict_locked(sti, 1, &dn); sn += dn; }   // (EglantinePS5, DM_VK_DEAD_EVICT: in the emergency, images of finalized pools and textures too; counted with the stale targets)
    // (EglantinePS5, DM_VK_BUDGET_LOOK_N, live, default 192; 0: no limit, as before: the most images one look lets go of, the rest at the next looks, about one a
    // frame. A sports game's use went over the mark with 7,689 idle images (1,605 MiB): all of them went in one look, 336 ms of the replay thread. No limit while the
    // pool is short of memory: there each look must give what it can)
    const int most = pool || vka_pool_critical() ? 0 : (int)VKA_ENV("DM_VK_BUDGET_LOOK_N", 192);
    g_be_most = most; int n = 0; uint64_t freed = sfreed < want ? budget_evict_locked(want - sfreed, BUDGET_IDLE, bi, &n) : 0; g_be_most = 0;
    freed += sfreed;
    const uint64_t te = g_tight_bytes - te0;
    pthread_mutex_unlock(&g_tmu);
    if (te) vka_hitch_leaf(VKA_H_TIGHTEV, 0, te);
    if (freed < want && !(most > 0 && n >= most)) { retry_tick = g_tick + 100; retry_usage = usage + (16ull << 20); } else retry_tick = 0;
    if (pool == 3) {
        urgent_retry_ns = freed < want ? vnow + 50000000ull : 0;
        atomic_fetch_add_explicit(&g_urgent_n[between ? 1 : 0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_urgent_n[2], (uint64_t)(n + sn), memory_order_relaxed); atomic_fetch_add_explicit(&g_urgent_n[3], freed, memory_order_relaxed);   // (EglantinePS5: stale targets too)
        static uint64_t line_ns; if (vnow - line_ns >= 1000000000ull) { line_ns = vnow;
            vka_errf("DM_VK_POOL_URGENT looks=%llu between_submissions=%llu images=%llu freed=%lluMiB compactions=%llu idle_ticks=%llu want=%lluMiB live_images=%d\n", (unsigned long long)atomic_load(&g_urgent_n[0]),
                    (unsigned long long)atomic_load(&g_urgent_n[1]), (unsigned long long)atomic_load(&g_urgent_n[2]), (unsigned long long)(atomic_load(&g_urgent_n[3]) >> 20), (unsigned long long)atomic_load(&g_urgent_n[4]),
                    (unsigned long long)bi, (unsigned long long)(want >> 20), g_nlive); } }
    evicted += (uint64_t)n; evicted_bytes += freed - sfreed;
    static _Atomic int nlog; if ((n || sn) && atomic_fetch_add(&nlog, 1) < 16)
        VLOG("VRAM budget: device-local use %.0f of %.0f MiB: %d idle images the GPU never wrote let go of (%.0f MiB; %llu so far, %.0f MiB), made again at their next use; %d stale render targets before them (%.0f MiB, DM_VK_RT_STALE)", usage / 1048576.0,
             budget / 1048576.0, n, (freed - sfreed) / 1048576.0, (unsigned long long)evicted, evicted_bytes / 1048576.0, sn, sfreed / 1048576.0);
}
// The budget's eviction: idle images with an allocation of their own (idle: no use for that many ticks), oldest first, until want bytes went. Caller holds g_tmu
static uint64_t block_idle(void) { static int64_t v = -1; if (v < 0) { v = VKA_ENV("DM_VK_BUDGET_BLOCK_IDLE", 13000); if (v < 0) v = 0; } return (uint64_t)v; }
// EglantinePS5 (DM_VK_BUDGET_TIGHT_IDLE, live; ticks, default 0 = off): the idle time after which an image in a shared block may go while memory is tight (the host's use
// at DM_VK_BUDGET_TIGHT_PCT, default 100, % of its budget or more: on PS5 the pool has under EDEN_NVN_BUDGET_SPARE_MIB, 1.5 GiB, free; a racing game's race sits there).
// The budget's eviction found nothing there: the images are nearly all in blocks (2 dedicated of ~3,600), taken only after DM_VK_BUDGET_BLOCK_IDLE (13000 ticks, 55-110 s
// at 120-240 ticks a second), while 140-200 MiB of never GPU-written images had been idle 30 s ("idle images" line). Their space goes back to the pool without a write:
// the driver gives back the 2 MiB granules no image is bound over (radv_ps5_eden_trim, the first step of every recovery; after RADV_PS5_TRIM_QUARANTINE_MS), and a block
// they empty is freed (blocks_compact), where the memory service would otherwise pack and swap guest memory for each allocation (100-950 ms on the replay thread).
// At least BUDGET_IDLE ticks (the DM_VK_PAR quiesce assumes no queued segment names an image idle that long). Images in blocks go oldest first, at most
// DM_VK_BUDGET_TIGHT_MB (64) a look, about once a frame: incremental, never at the allocation that fails
static uint64_t tight_idle(void) { int64_t v = VKA_ENV("DM_VK_BUDGET_TIGHT_IDLE", 0); return v <= 0 ? 0 : v < BUDGET_IDLE ? BUDGET_IDLE : (uint64_t)v; }
// EglantinePS5 (DM_VK_EVICT_POOL_GUARD, live, default 1; 0: as before): no image a registered texture ID names goes while the game's shaders read the texture pool by
// index (a draw or dispatch that did, vka_tex_pool_read, within POOL_READ_TICKS). Such a draw makes every pending ID's image first (vka_tex_lazy_make), so an image
// let go of comes back at the next one, read from its storage again: an adventure game reads its pool by index in every frame. In run C3 at 374.3 s the budget let
// go of 806 images (293 MiB) and the next frame made 1,630 again (425 MiB uploaded, 275 ms), the pool lower than before; run 5's corruption followed such
// evictions of in-use images. Their idle time says nothing there: a draw that reads by index takes no image through a lookup. Compaction takes none of them either
enum { POOL_READ_TICKS = 2400 };
static _Atomic uint64_t g_pool_read_tick;
void vka_tex_pool_read(void) { const uint64_t t = g_tick + 1; if (atomic_load_explicit(&g_pool_read_tick, memory_order_relaxed) != t) atomic_store_explicit(&g_pool_read_tick, t, memory_order_relaxed); }
static int pool_read_now(void) { const uint64_t r = atomic_load_explicit(&g_pool_read_tick, memory_order_relaxed); return r && g_tick < r + POOL_READ_TICKS && VKA_ENV("DM_VK_EVICT_POOL_GUARD", 1); }
static int img_pool_named(const vka_img *im) {   // (caller holds g_tmu) a registered texture ID names im (shared by other serials: taken as named)
    if (!treg_idx_on() || (int)im->refs - (int)im->holds > 1) return 1;
    const smap_ent *e = map_get(im->serial);
    return e && e->im == im && treg_head(im->serial) != 0;
}
// EglantinePS5 (DM_VK_EVICT_POOL_HOLD, live, default 0: as before; headless/main.cpp sets 1 for an adventure game): and none goes after that time either while the pool has room, once the game has read its
// pool by index: its next such draw makes them all again in one frame. An adventure game shows a loading screen of 40 draws a frame between two scenes of one place: 8 s into it the
// budget (its use counts the guest pools the GPU reads in place, 1.7 GiB) and the compaction let ~5,500 images go at 857.5 and 1060.5 s of run 401, with 1,010 and 932 MiB free and
// not one texture finalized meanwhile; the first draw after it made 5,334 and 5,535 of the same textures again (451 and 474 ms), their storage came back from packing for it
// (the guest's memory +783 and +987 MiB) and after the second the pool was empty: 159 images refused.
// Not for every game: a sports game (run 403s, on for all then, down to the 256 MiB floor) went into its skateboarding course's burst with 2,167 MiB of images instead of 1,291
// (run 401s) and 1,416 MiB free instead of 2,330. The burst's draw reads the pool by index, so nothing could go any more: 3,000 images refused, frames of 2.1 and 2.5 s, 1.0 and
// 2.1 s of them in the searches below. So room is DM_VK_EVICT_POOL_HOLD_MIB (live, default 256) free, below which they go as before; and a refused image ends it for 30 s
static _Atomic uint64_t g_hold_off;   // (g_tick) not held before it: an image got no memory
static int pool_room(void) { const int64_t f = pool_free_est(); return f >= (int64_t)VKA_ENV("DM_VK_EVICT_POOL_HOLD_MIB", 256) << 20; }
static int pool_hold(void) { return atomic_load_explicit(&g_pool_read_tick, memory_order_relaxed) && VKA_ENV("DM_VK_EVICT_POOL_GUARD", 1) && VKA_ENV("DM_VK_EVICT_POOL_HOLD", 0) > 0 && g_tick >= atomic_load_explicit(&g_hold_off, memory_order_relaxed); }
static int g_la_n;   // EglantinePS5 (DM_VK_TEX_POOL_AHEAD): textures made before the pool's first reader so far
static int la_hold(void) { return g_la_n && !atomic_load_explicit(&g_pool_read_tick, memory_order_relaxed) && VKA_ENV("DM_VK_EVICT_POOL_GUARD", 1); }   // (they stay until that reader comes, while the pool has room)
// EglantinePS5 (DM_VK_EVICT_TEST_S=N, live, a test switch, default 0: off): every N seconds the pool counts as not read by index for EVICT_TEST_TICKS (~0.4 s; the
// budget's look waits up to 100 after one that freed too little), as after 8 s of a loading screen. An adventure game reaches such a screen with the pool short only
// after ~6,380 s of play (run oot482long: ~5,400 images let go of in 139 ms and made again in 330 ms, 8 times in 700 s); with this a run of 8 minutes shows what
// DM_VK_EVICT_POOL_HOLD_MIB and DM_VK_DROP_BATCH change. The next draw makes again what went, so the picture stays right; the pauses are the test's
enum { EVICT_TEST_TICKS = 128 };
static int evict_test(void) {   // (caller holds g_tmu) 1: the pool counts as not read now
    const int64_t s = VKA_ENV("DM_VK_EVICT_TEST_S", 0);
    if (s <= 0 || !atomic_load_explicit(&g_pool_read_tick, memory_order_relaxed)) return 0;
    static uint64_t next_ns, until; static int lines; const uint64_t t = now_ns();
    if (!next_ns) next_ns = t + (uint64_t)s * 1000000000ull;
    if (t >= next_ns) { next_ns = t + (uint64_t)s * 1000000000ull; until = g_tick + EVICT_TEST_TICKS;
        if (lines++ < 200) VLOG("eviction test (DM_VK_EVICT_TEST_S) %d: the pool counts as not read by index for %d ticks; %.0f MiB free (estimate), %d live images, %s", lines, EVICT_TEST_TICKS,
                                (double)pool_free_est() / 1048576.0, g_nlive, pool_hold() && pool_room() ? "held (DM_VK_EVICT_POOL_HOLD)" : "not held"); }
    return g_tick < until;
}
static int pool_held(void) {   // (caller holds g_tmu; asked for each live image: looked at once a tick)
    static uint64_t at = ~0ull; static int v;
    if (at != g_tick) { at = g_tick; v = (pool_read_now() && !evict_test()) || ((pool_hold() || la_hold()) && pool_room()); }
    return v;
}
static int pool_guarded(const vka_img *im) { return pool_held() && img_pool_named(im); }
static int evict_cand(const vka_img *im, uint64_t idle, uint64_t bidle) {   // (caller holds g_tmu) im may go
    if (im->gpu_owned || im->holds || im->wb_pending || im->m.z || im->vpool || im->rs || im->pdead) return 0;
    if (pool_guarded(im)) { g_guarded++; g_guarded_bytes += im->bytes; return 0; }
    if (!im->m.blk) return im->m.dm && im->used + idle < g_tick;
    // EglantinePS5: images in shared blocks too once idle much longer (DM_VK_BUDGET_BLOCK_IDLE ticks, ~60 s; bidle: that, or DM_VK_BUDGET_TIGHT_IDLE's): their space is taken
    // by the next images before a new block is allocated, and a block they empty goes back (blocks_compact). Only images whose content is their storage (never GPU-written),
    // made again at their next use
    return bidle && im->used + bidle < g_tick;
}
static int evict_any_locked(uint64_t idle, uint64_t bidle) { for (int i = 0; i < g_nlive; i++) if (evict_cand(g_live[i], idle, bidle)) return 1; return 0; }   // (EglantinePS5: vka_tex_budget's wait)
// EglantinePS5 (DM_VK_DROP_BATCH, live, default 1; 0: the table walked once for each image, as before): the serials' references of n images let go of,
// their mappings dropped, the table walked once for all of them. Which mappings go, and which images with them, is the same either way. Why: ~5,300
// images let go of at once took 137-142 ms of the replay thread (an adventure game, 8 s into a loading screen), most of it one walk an image.
// Caller holds g_tmu, and has read the images' bytes and serials: one may be gone after it. Memory: 16 bytes a mapping dropped, until it returns
static void drop_refs_one(vka_img *im) {
    int refs = im->refs;   // (the serials' references: none held outside; the last unref may destroy it at once)
    for (size_t i = 0; i < g_mapcap && refs; i++) if (g_map[i].im == im && g_map[i].serial && g_map[i].serial != ~0ull) { map_del(g_map[i].serial); refs--; unref_locked(im); }
}
static void drop_refs_locked(vka_img *const *c, int n) {
    size_t all = 0, m = 0;
    for (int k = 0; k < n; k++) all += (size_t)(c[k]->refs > 0 ? c[k]->refs : 0);
    smap_ent *e = n >= 4 && all && VKA_ENV("DM_VK_DROP_BATCH", 1) > 0 ? malloc(all * sizeof *e) : NULL;
    if (!e) { for (int k = 0; k < n; k++) drop_refs_one(c[k]); return; }
    for (int k = 0; k < n; k++) c[k]->going = 1;
    for (size_t i = 0; i < g_mapcap && m < all; i++) if (g_map[i].im && g_map[i].im->going && g_map[i].serial && g_map[i].serial != ~0ull) e[m++] = g_map[i];
    for (int k = 0; k < n; k++) c[k]->going = 0;   // (one held outside as well stays)
    for (size_t i = 0; i < m; i++) { map_del(e[i].serial); unref_locked(e[i].im); }
    free(e);
}
static uint64_t budget_evict_locked(uint64_t want, uint64_t idle, uint64_t bidle, int *count) {   // (g_be_most: at most that many images, 0: no limit)
    uint64_t freed = 0;
    vka_img **c = malloc((size_t)(g_nlive ? g_nlive : 1) * sizeof *c); int nc = 0;
    for (int i = 0; c && i < g_nlive; i++) if (evict_cand(g_live[i], idle, bidle)) c[nc++] = g_live[i];
    qsort(c, (size_t)nc, sizeof *c, budget_cmp);
    if (g_be_most > 0 && nc > g_be_most) nc = g_be_most;
    int n = 0;
    { uint64_t f = 0; int m = 0; while (m < nc && f < want) f += c[m++]->bytes;   // Lichii: the pool slots that name the images going are written again (null until their next use)
      if (treg_idx_on()) for (int k = 0; k < m; k++) (void)ids_mark(c[k]);   // (EglantinePS5: DM_VK_TREG_INDEX)
      else for (int id = 1; m && id < g_ntreg; id++) { smap_ent *e = g_treg[id].t.serial ? map_get(g_treg[id].t.serial) : NULL;
          for (int k = 0; e && e->im && k < m; k++) if (e->im == c[k]) { dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id); break; } } }
    for (int k = 0; k < nc && freed < want; k++) { vka_img *im = c[k]; uint64_t bytes = im->bytes;
        if (im->m.blk && !(block_idle() && im->used + block_idle() < g_tick)) g_tight_bytes += bytes;   // (EglantinePS5: taken only by the tight mark's idle time)
        freed += bytes; n++; }
    drop_refs_locked(c, n);
    free(c);
    if (n && img_check() && vka_par_busy()) { static _Atomic uint64_t nb; if (chk_rate(&nb)) VRED("image check: %d images evicted (VRAM budget) while DM_VK_PAR worker segments are queued or recording", n); }
    *count = n;
    return freed;
}
// EglantinePS5: images let go of outside the budget's own choice (stale render targets, rt_stale; big ASTC images made again one level smaller, DM_VK_RESHRINK_MB):
// the texture IDs that name them written again (null until their next use makes them again) and their serials' mappings dropped, as budget_evict_locked does.
// Their memory goes back once the GPU is done with them (unref_locked: vka_after). Caller holds g_tmu; the bytes of the images
static void grave_put(const vka_img *im);   // (below: DM_VK_FRAME_REC)
static uint64_t drop_imgs_locked(vka_img **c, int nc) {
    uint64_t freed = 0;
    if (nc <= 0) return 0;
    if (treg_idx_on()) {
        // (the ones several textures share are not in the index: all of them in one walk of the IDs, not one each: 3,876 of them were 4.8 s)
        int ns = 0;
        for (int k = 0; k < nc; k++) if ((int)c[k]->refs - (int)c[k]->holds > 1) { c[k]->going = 1; ns++; }
        for (int k = 0; k < nc; k++) if (ns < 2 || !c[k]->going) (void)ids_mark(c[k]);
        for (int id = 1; ns > 1 && id < g_ntreg; id++) {
            const smap_ent *e = g_treg[id].t.serial ? map_get(g_treg[id].t.serial) : NULL;
            if (e && e->im && e->im->going) dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id);
        }
        for (int k = 0; ns && k < nc; k++) c[k]->going = 0;
    }
    else for (int id = 1; id < g_ntreg; id++) { smap_ent *e = g_treg[id].t.serial ? map_get(g_treg[id].t.serial) : NULL;
        for (int k = 0; e && e->im && k < nc; k++) if (e->im == c[k]) { dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id); break; } }
    for (int k = 0; k < nc; k++) { vka_img *im = c[k]; const uint64_t bytes = im->bytes;
        VKA_FR(FR_LETGO, VKA_FR_SHAPE(im), im->gpu_owned); if (im->gpu_owned) grave_put(im);
        freed += bytes; }
    drop_refs_locked(c, nc);
    if (img_check() && vka_par_busy()) { static _Atomic uint64_t nb; if (chk_rate(&nb)) VRED("image check: %d images let go of (stale targets / made smaller) while DM_VK_PAR worker segments are queued or recording", nc); }
    return freed;
}
// EglantinePS5 (DM_VK_RT_STALE, live, default 1; 0: off): render targets whose memory the game has drawn another target over since. An adventure game (run 2,
// the forest village) makes targets of other sizes over the same storage as the scene or its resolution changes (1593x896, 796x448 and 1920x1920 beside 1920x1080 from
// ~312 s): the images by class went from 753 MiB of targets (155) at 203 s to 1,824 MiB (458) at 375 s, 449 MiB of them over another image's storage (127), and
// 853-1,059 MiB of GPU-written images sat idle 30 s ("idle images" line) while every new texture waited seconds for memory ("out of image memory ... 0 idle images
// let go of"): the budget never lets a GPU-written image go, its content not being in its storage. On the original console such a target is its storage, which the other
// target's draws overwrote; here each kept an image of its own. One is let go of when it is a target the GPU wrote, drawn into at least once (drawn[0], the frame of
// its last pass), idle DM_VK_RT_STALE_IDLE ticks (default 7200, ~25-60 s at 120-300 ticks a second; at least BUDGET_IDLE, which the DM_VK_PAR quiesce assumes), and
// its storage meets that of another live GPU-written image drawn into after its own last pass and used since: about once a second (vka_tex_budget, every 256 ticks),
// and while memory is short with DM_VK_RT_STALE_OOM_IDLE (default 1200, ~4-10 s): at an image allocation that failed, and first in vka_tex_budget's eviction for
// the budget or the pool reserve (DM_VK_POOL_EVICT, the write emergency), before textures the game may draw again. Its texture IDs read nothing until their next use makes it again (from
// its storage as a first use would: zero-shared, memory of its own at its first draw), which is what the game would find there after the other target's draws. Not
// one held outside the recording thread, waiting for a copy back, zero-shared, sparse, a residency image, or waiting for a first content or a decode
static uint64_t rt_stale_idle(int oom) {   // (EglantinePS5: BUDGET_IDLE while the pool is under its floor, vka_pool_critical)
    if (oom && vka_pool_critical()) return BUDGET_IDLE;
    // (EglantinePS5: under the pool's target, DM_VK_POOL_TARGET_MIB, vka_tex_budget's own look (oom 0) takes DM_VK_RT_STALE_LOW_IDLE ticks (default 20: four
    //  frames of five submissions; at least 5), under BUDGET_IDLE: that look waits for the DM_VK_PAR workers first whenever the time is that short. Build 366's
    //  an adventure game scene at 405 s makes a 14 MiB target in a new size every frame (1915x1915, 1907, 1899 ... one serial each, drawn once) with a zero-shared
    //  one of the same size beside it: at 480 ticks, 96 frames of them were kept (the pool dump at 431.7 s: 483 MiB of drawn targets another target had been
    //  drawn over since, 47 MiB of them idle 240 ticks) and the pool ran out again. A target used in turns with the one over its storage is used again within
    //  a frame or two, so four frames without a use after the other was drawn tell the two apart. The other callers (a failed allocation, the budget's
    //  eviction: oom 1) keep BUDGET_IDLE at least, as they do not wait for the workers)
    if (!oom && vka_pool_low()) { const int64_t l = VKA_ENV("DM_VK_RT_STALE_LOW_IDLE", 20); return l < 5 ? 5 : (uint64_t)l; }
    const int64_t v = oom ? VKA_ENV("DM_VK_RT_STALE_OOM_IDLE", 1200) : VKA_ENV("DM_VK_RT_STALE_IDLE", 7200); return v < BUDGET_IDLE ? BUDGET_IDLE : (uint64_t)v; }
static int rt_over(const vka_img *im, vka_img *o) { return o != im && o->gpu_owned && o->drawn[0] > im->drawn[0] && o->used > im->used && !img_pool_dead(o); }
static int rt_stale(vka_img *im, uint64_t idle) {   // (caller holds g_tmu) 1: im is such a target
    if (!im->gpu_owned || !im->bytes || im->holds || im->wb_pending || im->m.z || im->vpool || im->rs || im->tas || im->ast || !im->mem || !im->L.size || !im->drawn[0]) return 0;
    if (!(im->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) || im->used + idle >= g_tick) return 0;
    // (the images whose storage meets im's, as memidx_meet finds them, but without its g_meet: the failed-allocation path may run inside a loop over g_meet, vka_tex_prepare)
    const uintptr_t lo = (uintptr_t)im->mem, hi = lo + im->L.size;
    for (int j = memidx_first(hi) - 1; j >= 0 && g_idx[j].lo + MEMIDX_SPAN > lo; j--)
        if (g_idx[j].size <= MEMIDX_SPAN && g_idx[j].lo + g_idx[j].size > lo && rt_over(im, g_idx[j].im)) return 1;
    for (int j = 0; j < g_nwide; j++) if (g_wide[j].lo < hi && g_wide[j].lo + g_wide[j].size > lo && rt_over(im, g_wide[j].im)) return 1;
    return 0;
}
// The stale targets idle that many ticks let go of, the longest idle first, until want bytes went (0: all of them). oom: memory is short (a failed image allocation, the
// budget's or the pool reserve's eviction in vka_tex_budget: counted apart).
// Caller holds g_tmu; *count: how many
static uint64_t rt_stale_evict_locked(uint64_t idle, uint64_t want, int oom, int *count) {
    *count = 0;
    if (!VKA_ENV("DM_VK_RT_STALE", 1) || !g_nlive) return 0;
    vka_img **c = malloc((size_t)g_nlive * sizeof *c); int nc = 0;
    if (!c) return 0;
    for (int i = 0; i < g_nlive; i++) if (rt_stale(g_live[i], idle)) c[nc++] = g_live[i];
    qsort(c, (size_t)nc, sizeof *c, budget_cmp);
    int m = 0; uint64_t f = 0;
    while (m < nc && (!want || f < want)) f += c[m++]->bytes;
    static _Atomic int nl;
    for (int k = 0; k < m; k++) { const vka_img *im = c[k]; if (atomic_fetch_add(&nl, 1) < 32)
        VLOG("stale render target: texture serial %llu %ux%u layers %u format %#x (%.1f MiB, %s): idle %llu ticks, another target drawn over its storage since its last pass (frame %llu)%s: let go of (DM_VK_RT_STALE)",
             (unsigned long long)im->serial, im->w, im->h, im->layers, im->d.format, im->bytes / 1048576.0, im->m.blk ? "in a shared block" : "dedicated", (unsigned long long)(g_tick - im->used),
             (unsigned long long)im->drawn[0], oom ? ", memory short (a failed image allocation, the budget or the pool reserve)" : ""); }
    const uint64_t freed = drop_imgs_locked(c, m);
    free(c);
    if (m) {
        atomic_fetch_add_explicit(&g_stale_n[0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_stale_n[1], (uint64_t)m, memory_order_relaxed); atomic_fetch_add_explicit(&g_stale_n[2], freed, memory_order_relaxed);
        if (oom) { atomic_fetch_add_explicit(&g_stale_n[3], (uint64_t)m, memory_order_relaxed); atomic_fetch_add_explicit(&g_stale_n[4], freed, memory_order_relaxed); }
    }
    *count = m;
    return freed;
}

// EglantinePS5 (DM_VK_DEAD_EVICT, live, default 1; 0: off): images nothing can use again, let go of while the pool is under its target (DM_VK_POOL_TARGET_MIB).
// The budget's eviction leaves both kinds (an image of a finalized pool cannot be made again from its storage; a GPU-written one never goes), and the stale-target
// rule needs another target drawn over the storage, so they stayed until the game finalized their textures, if it ever did:
//  - an image whose pool the game finalized (img_pool_dead: sampling it is undefined in NVN, and its IDs read the null view at their next write, treg_dead),
//    idle as long as a stale target (rt_stale_idle: no draw, copy or view took it);
//  - under the floor (orphans): an image made for an ID whose texture the game had finalized (DM_VK_REL_IDS's orphan), alone on its serial and idle that long.
// Not one held outside the recording thread, waiting for a copy back, a decode or a first content, or a residency image. Its IDs read the null view from then on
// (rel 2: no pending make). Counted in the "released IDs" line
// EglantinePS5 (DM_VK_ZERO_PARK, live, default 1; 0: off): under the pool's target, a zero-shared image nothing ever wrote (no draw, copy or upload: its content
// is the zeros of the allocation it shares) goes as well, and its texture's IDs read the null view, zeros too, until the texture gets an image again (a draw
// into it, a copy, a bind: park_pass writes its IDs then). Such an image exists only because a pool-reading shader makes every registered ID's image
// (vka_tex_lazy_make), and every shape has a zeroed allocation of its own: an adventure game's scene at 405 s of build 360's runs registered targets in a new
// size every few frames, and the zero-shared allocations went 283 -> 534 MiB in 10 s (19 -> 37 of them) beside the targets it drew
static int zero_parked(const vka_img *im) {
    return im->m.z && !im->gpu_owned && !im->from_mem && !im->orphan && treg_idx_on() && VKA_ENV("DM_VK_ZERO_PARK", 1);
}
static int dead_cand(vka_img *im, uint64_t idle, int orphans) {   // caller holds g_tmu
    if (im->holds || im->wb_pending || im->rs || im->vpool || im->tas || im->ast || im->used + idle >= g_tick || !VKA_ENV("DM_VK_DEAD_EVICT", 1)) return 0;
    if (zero_parked(im)) return 1;   // (at the caller's time, the stale targets' own: nothing is lost with zeros)
    if (idle < BUDGET_IDLE && im->used + BUDGET_IDLE >= g_tick) return 0;   // (the others BUDGET_IDLE at least)
    if (img_pool_dead(im)) return 1;
    return orphans && im->orphan && (int)im->refs - (int)im->holds <= 1;
}
static uint64_t dead_evict_locked(uint64_t idle, int orphans, int *count) {
    *count = 0;
    if (!g_nlive) return 0;
    vka_img **c = malloc((size_t)g_nlive * sizeof *c); int nc = 0;
    if (!c) return 0;
    for (int i = 0; i < g_nlive; i++) if (dead_cand(g_live[i], idle, orphans)) c[nc++] = g_live[i];
    uint64_t ob = 0; int no = 0, nz = 0, ns = 0;
    for (int k = 0; k < nc; k++) {
        vka_img *im = c[k];
        const int zl = !im->pdead && zero_parked(im);   // (a live texture's: its IDs come back with its next image)
        if (im->pdead) { g_dead_n[0]++; g_dead_n[1] += im->bytes; } else if (zl) { g_dead_n[2]++; g_dead_n[3] += im->m.size; nz++; } else { no++; ob += im->bytes; }
        // (every serial that maps to it: their IDs are not made again)
        if ((int)im->refs - (int)im->holds <= 1) rel_ids_null(im->serial, zl);
        else { im->going = 1; ns++; }
    }
    for (size_t i = 0; ns && i < g_mapcap; i++) {   // (one walk of the map for all of them)
        const vka_img *im = g_map[i].im;
        if (im && im->going && g_map[i].serial && g_map[i].serial != ~0ull) rel_ids_null(g_map[i].serial, !im->pdead && zero_parked(im));
    }
    for (int k = 0; ns && k < nc; k++) c[k]->going = 0;
    g_relid[4] += (uint64_t)no; g_relid[5] += ob;
    const uint64_t freed = drop_imgs_locked(c, nc);
    free(c);
    static _Atomic int nl; if (nc && atomic_fetch_add(&nl, 1) < 32)
        VLOG("dead images: %d let go of (%.1f MiB): %d of finalized pools, %d never-written zero-shared ones (DM_VK_ZERO_PARK: their IDs read the null view until their texture has an image again), %d made for IDs of finalized textures (under the pool's floor only), idle %llu ticks or more (DM_VK_DEAD_EVICT)",
             nc, freed / 1048576.0, nc - no - nz, nz, no, (unsigned long long)idle);
    *count = nc;
    return freed;
}
// EglantinePS5 (DM_VK_POOL_DUMP, live, default 1; 0: off): what holds the image memory when it runs out. The 10 s lines name classes, not images, and the lines of
// single images stop after their first 32: oot-soak60's last 10 s took 838 MiB in 259 images and the log does not say which. When the pool first crosses its floor,
// and every 10 s while it is under it (12 dumps a run at most): the totals by kind (drawn targets, never-drawn zero-shared, orphans of finalized textures, images
// of finalized pools, stale targets by the rule at BUDGET_IDLE), the images made in the last 10 s by shape, and the 24 largest images with their state
static void pool_dump(void) {
    static uint64_t at; static int n;
    if (n >= 12 || !vka_pool_critical() || !VKA_ENV("DM_VK_POOL_DUMP", 1)) return;
    const uint64_t t = now_ns(); if (at && t - at < 10000000000ull) return;
    at = t; n++;
    enum { TOP = 24, SH = 24 };
    vka_img *top[TOP] = {0}; struct { uint32_t w, h, l, f, n; uint64_t b; } sh[SH]; int nsh = 0; memset(sh, 0, sizeof sh);
    uint64_t b[9] = {0}; int c[9] = {0};   // ([7] drawn targets another target was drawn over since, whatever their idle time; [8] drawn targets idle BUDGET_IDLE ticks, drawn over or not)   // drawn targets, zero-shared, orphans, finalized pools, stale at BUDGET_IDLE, made in the last ~10 s, mapped by the serial of a finalized texture's ID
    TMU_LOCK();
    const uint64_t recent = g_tick > 3000 ? g_tick - 3000 : 0;
    for (int i = 0; i < g_nlive; i++) { vka_img *x = g_live[i]; const uint64_t by = x->m.z ? x->m.size : x->bytes;
        if (x->gpu_owned && x->drawn[0]) { b[0] += by; c[0]++; }
        if (x->m.z) { b[1] += by; c[1]++; }
        if (x->orphan) { b[2] += by; c[2]++; }
        if (x->pdead) { b[3] += by; c[3]++; }
        if (rt_stale(x, BUDGET_IDLE)) { b[4] += by; c[4]++; }
        if (rt_stale(x, 0)) { b[7] += by; c[7]++; }
        if (x->gpu_owned && x->drawn[0] && x->used + BUDGET_IDLE < g_tick) { b[8] += by; c[8]++; }
        if (treg_idx_on()) { const int h = treg_head(x->serial); if (h && h < g_ntreg && g_treg[h].rel && g_treg[h].t.serial == x->serial) { b[6] += by; c[6]++; } }
        if (x->born >= recent) { b[5] += by; c[5]++;
            int k = 0; for (; k < nsh; k++) if (sh[k].w == x->w && sh[k].h == x->h && sh[k].l == x->layers && sh[k].f == (uint32_t)x->d.format) break;
            if (k == nsh && nsh < SH) { sh[k].w = x->w; sh[k].h = x->h; sh[k].l = x->layers; sh[k].f = (uint32_t)x->d.format; nsh++; }
            if (k < nsh) { sh[k].n++; sh[k].b += by; } }
        for (int k = 0; k < TOP; k++) if (!top[k] || by > (top[k]->m.z ? top[k]->m.size : top[k]->bytes)) { for (int j = TOP - 1; j > k; j--) top[j] = top[j - 1]; top[k] = x; break; } }
    char o[4096]; size_t k = (size_t)snprintf(o, sizeof o, "pool dump %d at tick %llu: %d live images; drawn targets %.0f MiB (%d), zero-shared %.0f (%d; each allocation counted for every image on it), orphans of finalized textures %.0f (%d), "
        "of finalized pools %.0f (%d), stale targets by the rule at %d ticks %.0f (%d; drawn over by a later target at any idle time %.0f (%d); drawn targets idle that long, drawn over or not %.0f (%d)), made in the last 3000 ticks %.0f (%d), held by the serial of a finalized texture's ID (a draw named the ID after the finalize) %.0f (%d); released IDs marked %llu, null for a zero image %llu, shared views %llu, orphans made %llu, let go of %llu; made of late by shape:",
        n, (unsigned long long)g_tick, g_nlive, b[0] / 1048576.0, c[0], b[1] / 1048576.0, c[1], b[2] / 1048576.0, c[2], b[3] / 1048576.0, c[3], (int)BUDGET_IDLE, b[4] / 1048576.0, c[4], b[7] / 1048576.0, c[7], b[8] / 1048576.0, c[8], b[5] / 1048576.0, c[5], b[6] / 1048576.0, c[6],
        (unsigned long long)g_relid[0], (unsigned long long)g_relid[1], (unsigned long long)g_relid[2], (unsigned long long)g_relid[3], (unsigned long long)g_relid[4]);
    for (int i = 0; i < nsh && k < sizeof o; i++) k += (size_t)snprintf(o + k, sizeof o - k, " %ux%ux%u fmt %#x x%u %.0f MiB;", sh[i].w, sh[i].h, sh[i].l, sh[i].f, sh[i].n, sh[i].b / 1048576.0);
    VLOG("%s", o);
    k = (size_t)snprintf(o, sizeof o, "pool dump %d, largest images:", n);
    for (int i = 0; i < TOP && top[i] && k < sizeof o; i++) { const vka_img *x = top[i];
        k += (size_t)snprintf(o + k, sizeof o - k, " serial %llu %ux%ux%u fmt %#x %.0f MiB%s%s%s%s%s idle %llu born %llu ago drawn frame %llu refs %d;", (unsigned long long)x->serial, x->w, x->h, x->layers, x->d.format,
                              (x->m.z ? x->m.size : x->bytes) / 1048576.0, x->gpu_owned ? " gpu" : "", x->m.z ? " zero-shared" : "", x->orphan ? " orphan" : "", x->pdead ? " pool-finalized" : "",
                              compressed(&x->f) ? " compressed" : "", (unsigned long long)(g_tick - x->used), (unsigned long long)(g_tick - x->born), (unsigned long long)x->drawn[0], x->refs); }
    pthread_mutex_unlock(&g_tmu);
    VLOG("%s", o);
}

// Lichii: image blocks emptied by the textures the game let go of (a course load left 1.2 GiB free in 55 blocks of 64 MiB) stay allocated while
// any image remains in them. When their free space passes COMPACT_MB and a quarter of the blocks, idle compressed images (as the budget takes them) in the emptiest blocks
// are let go of, so those blocks empty and go back to the driver; their textures are made again in other blocks at their next use
enum { COMPACT_MB = 256 };
static int compact_cmp(const void *a, const void *b) { double x = vka_imem_block_use((*(vka_img *const *)a)->m.blk), y = vka_imem_block_use((*(vka_img *const *)b)->m.blk); return x < y ? -1 : x > y; }
static void blocks_compact(void) {
    uint64_t total, waste = vka_imem_block_free(&total);
    if (waste < (uint64_t)COMPACT_MB << 20 || waste * 4 < total) return;
    int pin = vka_par_pin_wanted();   // (EglantinePS5, DM_VK_IMG_PIN: as vka_tex_budget's eviction; asked before the table lock)
    vka_img **c; int nc;
    for (;;) {
        TMU_LOCK();
        c = malloc((size_t)(g_nlive ? g_nlive : 1) * sizeof *c); nc = 0;
        for (int i = 0; c && i < g_nlive; i++) { vka_img *im = g_live[i];
            if (compressed(&im->f) && im->m.blk && !im->gpu_owned && !im->holds && !im->wb_pending && !im->m.z && !im->vpool && !im->rs && !im->pdead && im->used + BUDGET_IDLE < g_tick && !pool_guarded(im)
                && vka_imem_block_use(im->m.blk) < 0.5) c[nc++] = im; }
        if (!pin || !nc) break;
        // (an image would go while a DM_VK_PAR segment may name it: the workers first, without the lock, then the scan again under it)
        free(c); pthread_mutex_unlock(&g_tmu); vka_par_quiesce("image blocks compacted"); pin = 0;
    }
    qsort(c, (size_t)nc, sizeof *c, compact_cmp);
    uint64_t freed = 0; int n = 0;
    for (int k = 0; k < nc && freed < waste / 2; k++) { freed += c[k]->bytes; n++; }
    drop_refs_locked(c, n);
    free(c);
    pthread_mutex_unlock(&g_tmu);
    static _Atomic int nlog; if (n && atomic_fetch_add(&nlog, 1) < 16)
        VLOG("image blocks: %.0f of %.0f MiB free: %d idle compressed images of the emptiest blocks let go of (%.0f MiB), made again at their next use", waste / 1048576.0, total / 1048576.0, n, freed / 1048576.0);
}

