// tex_tables.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// The texture and sampler pools: the game's IDs and the descriptor set the shaders index with them.
// Owns: the descriptor set (g_set); the queue of registrations and its application to g_treg (treg, treg_drain, treg_apply); the
//   releases that wait for the submissions before them (g_rel); the sampler table; vk-texwarm, which touches storage ahead of its
//   use; the images made again for a view (img_storage_upgrade, img_block_rt, img_refmt, img_unscale); write_tex, an ID's slot.
// Lock: g_rqmu for the queue; g_tmu for the tables; g_wqmu for vk-texwarm's queue; g_pfmu for the prefetch list.
//   write_tex lets g_tmu go while it makes an image: whoever loops over a table must read it again after the call.
// Threads: mtl_reg_*, mtl_set_tex_pool_n on the game's threads: they only queue (DM_VK_TREG_QUEUE). The rest on the replay thread and the workers.
// Entry points: mtl_reg_tex, mtl_reg_image, mtl_reg_samp, vka_bindless_*, vka_tex_ahead_ids, vka_tex_refmt, vka_tex_unscale.

// ---------- Descriptor tables ----------
// One update-after-bind set: binding 0 the texture pool (sampled images, up to 2^20), 1 the sampler pool (up to 4096), 2 images (storage). A registration writes its slot at the next
// submission. Nothing draws yet, so no command buffer holds the set while it is written
static samp_par *g_sreg; static int g_nsreg;
static int *g_sdirty; static int g_nsd, g_sdcap;
static uint8_t *g_sdflag;
static VkDescriptorSetLayout g_dsl; static VkDescriptorPool g_dpool; static VkDescriptorSet g_set;
static uint32_t g_ntex_slots, g_nsamp_slots, g_nimg_slots;
typedef struct { samp_par p; VkSampler s; } samp_ent; static samp_ent *g_samp; static int g_nsamp;
static VkSampler *g_sres; static int g_nsres;   // the sampler of each registered ID, found once per registration (sampler_of searches every distinct sampler)
static VkImageView g_null_view;
// Lichii: a texture ID registered in the pool table gets its image at its first use by a draw (id_view), not at the next submission: a racing game
// registers ~33,000 textures before its title, 5.7 GiB of images, and on the Steam Deck (1 GiB VRAM + 8 GiB GTT) a command submission then ran out of memory. Until
// its first use the ID's slot holds the null view. A draw or dispatch with a shader that reads the texture pool itself (any index: vka_draw.c any_pool) makes every
// pending one first (vka_tex_lazy_make)
static int *g_tlazy, g_ntl, g_tlcap; static uint8_t *g_tlflag; static int g_tl_pending; static uint64_t g_tl_deferred, g_tl_first_use, g_tl_pool_made;

static void bindless_init(void) {
    static int done; if (done) return; done = 1;
    if (!V.uab) { VRED("no update-after-bind descriptor indexing: the texture and sampler pools have no tables"); return; }
    VkPhysicalDeviceVulkan12Properties p12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12}; vk.vkGetPhysicalDeviceProperties2(V.pd, &p2);
#define MIN(a, b) ((a) < (b) ? (a) : (b))
    // Every pipeline layout holds this set beside set 0, whose combined image samplers and storage images count against the same limits: RESERVE of each is left to set 0
    // (a stage's set-0 range is DMSH_VK_STAGE_BINDINGS bindings; 5 graphics stages)
    enum { RESERVE = 5 * DMSH_VK_STAGE_BINDINGS };
#define HEAD(lim) ((lim) > 2 * RESERVE ? (lim) - RESERVE : (lim) / 2)
    g_ntex_slots = MIN(1u << 20, HEAD(MIN(p12.maxDescriptorSetUpdateAfterBindSampledImages, p12.maxPerStageDescriptorUpdateAfterBindSampledImages)));
    g_nsamp_slots = MIN(4096u, HEAD(MIN(p12.maxDescriptorSetUpdateAfterBindSamplers, p12.maxPerStageDescriptorUpdateAfterBindSamplers)));
    g_nimg_slots = MIN(1u << 16, HEAD(MIN(p12.maxDescriptorSetUpdateAfterBindStorageImages, p12.maxPerStageDescriptorUpdateAfterBindStorageImages)));
#undef HEAD
#undef MIN
    VkDescriptorSetLayoutBinding b[3] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_ntex_slots, VK_SHADER_STAGE_ALL, NULL}, {1, VK_DESCRIPTOR_TYPE_SAMPLER, g_nsamp_slots, VK_SHADER_STAGE_ALL, NULL},
                                         {NVN_DIRECT_POOL_IMAGE_BINDING, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, g_nimg_slots, VK_SHADER_STAGE_ALL, NULL}};
    VkDescriptorBindingFlags bf = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT, bfs[3] = {bf, bf, bf};
    uint32_t nb = g_nimg_slots ? 3 : 2;
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = nb, .pBindingFlags = bfs};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &bfi, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, .bindingCount = nb, .pBindings = b};
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_ntex_slots}, {VK_DESCRIPTOR_TYPE_SAMPLER, g_nsamp_slots}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, g_nimg_slots}};
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = 1, .poolSizeCount = nb, .pPoolSizes = ps};
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 1, .pSetLayouts = &g_dsl};
    VkResult r;
    if ((r = vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &g_dsl)) || (r = vk.vkCreateDescriptorPool(V.dev, &pi, NULL, &g_dpool)) || ((ai.descriptorPool = g_dpool), (r = vk.vkAllocateDescriptorSets(V.dev, &ai, &g_set)))) {
        VRED("bindless set (%u textures, %u samplers, %u images): %d", g_ntex_slots, g_nsamp_slots, g_nimg_slots, r); g_set = VK_NULL_HANDLE; return; }
    VLOG("bindless tables: %u textures, %u samplers, %u images (update after bind)", g_ntex_slots, g_nsamp_slots, g_nimg_slots);
}
void vka_bindless_init(void) { bindless_init(); }   // (Lichii: before the pipelines made ahead, whose layouts hold the set: vka_pso_start)
VkDescriptorSet vka_bindless_set(void) { return g_set; }
VkDescriptorSetLayout vka_bindless_layout(void) { return g_dsl; }

static void dirty(int **list, int *n, int *cap, uint8_t **flag, int nslots, int id) {
    if (!*flag) *flag = calloc((size_t)nslots, 1);
    if ((*flag)[id]) return;
    (*flag)[id] = 1;
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 256; *list = realloc(*list, (size_t)*cap * sizeof **list); }
    (*list)[(*n)++] = id;
}
static void treg_apply(int id, const tex_t *t, const view_t *v, int img, uint64_t pgen, int info);
// EglantinePS5 (DM_VK_REL_DEFER, read once, default 0; 1 = on): the game's release of a texture (nvnTextureFinalize, mtl_tex_release) took effect at the next table lock of
// any thread, while the replay (DM_VK_WORKER: up to a frame behind the game) and the DM_VK_PAR workers (behind the replay) may still have commands submitted before the
// release to record that name its serial. When it was the last serial of its image, the image was let go, and those commands' lookup made a new image from the texture's
// storage (guest bytes, or zeros) without what the GPU drew into the old one (a pass of a frame drawing over another pass's lost content). With the switch a release takes
// effect once every submission reserved before it is recorded, worker segments included (vka_rec_done), or done on the GPU, or after 2 s; in order
typedef struct { uint64_t s, f, t; } rel_ent;
static rel_ent *g_rel; static int g_nrel, g_relcap; static uint64_t g_rel_deferred;   // (under g_tmu) the releases waiting, oldest first
static int rel_defer(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_REL_DEFER", 1) != 0; return v; }   // (default 1: DM_VK_IMG_CHECK found serials looked up after their release took effect, 2P menus; same speed)
static int rel_ready(const rel_ent *e) { return e->f <= atomic_load(&vka_rec_done) || e->f <= vka_done() || vka_hung() || now_ns() - e->t > 2000000000ull; }
// EglantinePS5 (DM_VK_REL_KEEP=<submissions>, live, default 0 = off): on the console a texture is its storage: one the game finalizes and makes again over the same storage in the
// same shape still holds what the GPU drew. Here the new one shares the old one's image (same_shape) only while that is there, and when a release takes effect depends on when
// vka_rec_done moves: at a submission's start only if no DM_VK_PAR worker is busy just then. So the same two calls of the game kept the content in one frame and lost it (zeros,
// or old bytes of the CPU's) in another. With the switch the last reference of an image the GPU wrote goes that many submissions later (an adventure game: 5 a frame), so a texture
// made over it meanwhile always takes it. Costs the memory of the targets the game let go of in that time. A stale target (DM_VK_RT_STALE) still goes by its own rule
static int rel_held(const rel_ent *e) {   // caller holds g_tmu
    const int keep = VKA_ENV("DM_VK_REL_KEEP", 0); if (keep <= 0) return 0;
    if (e->f + (uint64_t)keep <= atomic_load(&vka_rec_done) || e->f + (uint64_t)keep <= vka_done() || vka_hung() || now_ns() - e->t > 2000000000ull) return 0;
    const smap_ent *m = map_get(e->s); vka_img *im = m ? m->im : NULL;
    return im && im->gpu_owned && im->mem && (int)im->refs - (int)im->holds <= 1 && !im->rs && !img_pool_dead(im);
}
static void rel_flush(void) {   // caller holds g_tmu
    static uint64_t seen; static int left; const uint64_t rec = atomic_load(&vka_rec_done);
    if (left && left == g_nrel && rec == seen) return;   // (DM_VK_REL_KEEP: only kept ones, and nothing recorded since they were looked at)
    int k = 0, w = 0;
    for (; k < g_nrel && rel_ready(&g_rel[k]); k++) { if (rel_held(&g_rel[k])) g_rel[w++] = g_rel[k]; else tex_release_locked(g_rel[k].s); }
    left = k == g_nrel ? w : 0; seen = rec;
    if (k != w) { memmove(g_rel + w, g_rel + k, (size_t)(g_nrel - k) * sizeof *g_rel); g_nrel -= k - w; }
}
static void rel_take(uint64_t s, uint64_t f) {   // a release (caller holds g_tmu): now, or behind the ones waiting
    const rel_ent e = {s, f, now_ns()};
    if (rel_defer() && (g_nrel || !rel_ready(&e) || rel_held(&e))) {
        if (g_nrel == g_relcap) { int c = g_relcap ? 2 * g_relcap : 256; rel_ent *n2 = realloc(g_rel, (size_t)c * sizeof *n2); if (!n2) { tex_release_locked(s); return; } g_rel = n2; g_relcap = c; }
        g_rel[g_nrel++] = e;
        if (g_rel_deferred++ < 4) VLOG("texture serial %llu: its release waits until the submissions reserved before it (up to fence %llu) are recorded (DM_VK_REL_DEFER; recorded %llu, done %llu)",
                                       (unsigned long long)s, (unsigned long long)f, (unsigned long long)atomic_load(&vka_rec_done), (unsigned long long)vka_done());
        return;
    }
    tex_release_locked(s);
}
static void treg_drain(void);
static uint64_t g_rel_up;   // (the replay thread's) the next upload batch's value once the last submission was committed
void vka_tex_sub_last(void) { if (VKA_ENV("DM_VK_REL_EARLY", 0)) g_rel_up = vka_up_next(); }
void vka_tex_sub_first(void) {   // (the replay thread; "images of released textures go after the submissions that used them", above)
    const uint64_t lc = vka_rp_last_commit();
    if (!VKA_ENV("DM_VK_REL_EARLY", 0) || !vka_worker_on() || V.multi || !lc) return;
    // (Asked before g_tmu. A batch sent since that commit, recorded between submissions, runs after its fence: only once it is done too)
    const uint64_t up = vka_up_next();
    const int open = vka_up_open() || (up != g_rel_up && !vka_up_reached(up - 1, 0));
    tmu_lock(__LINE__);
    if (!open) t_rel_early = lc;
    treg_drain();
    t_rel_early = 0;
    uint64_t e[4]; memcpy(e, g_rel_e, sizeof e);
    pthread_mutex_unlock(&g_tmu);
    static uint64_t told, next; const uint64_t t = now_ns();
    if (e[1] - told >= (64ull << 20) && t >= next) { told = e[1]; next = t + 10000000000ull;
        VLOG("released textures' images (DM_VK_REL_EARLY): %llu went after the last submission committed, not the last reserved (%.0f MiB, %.0f of it back at once); %.0f MiB waited as before; now %llu committed, %llu reserved",
             (unsigned long long)e[0], e[1] / 1048576.0, e[2] / 1048576.0, e[3] / 1048576.0, (unsigned long long)lc, (unsigned long long)vka_fence_last()); }
}
static void treg_drain(void) {   // caller holds g_tmu
    if (g_nrel) rel_flush();   // (EglantinePS5, DM_VK_REL_DEFER)
    if (!atomic_load_explicit(&g_rq_pending, memory_order_acquire)) return;
    pthread_mutex_lock(&g_rqmu);
    treg_q *q = g_rq; int n = g_nrq; g_rq = NULL; g_nrq = g_rqcap = 0;
    atomic_fetch_add(&g_tinfo_seq, 1);   // (EglantinePS5, vka_tex_id_info: odd while the queue's registrations go into the lock-free words)
    // (claim-cost) The lock-free words take the queue's registrations here, in its order, before the queue reads empty: they were set as the loop below applied
    // each to the table, which a release taking effect there (an image destroyed) could make long, and g_tinfo_seq stayed odd meanwhile: every reader then
    // asked under g_tmu, behind this drain and the new-texture path (bench-a2-2p at 80.86 s: 33 lookups under the lock, 42.8 ms). The table is still
    // applied below, under g_tmu as before; only the words a reader loads without it come first
    for (int i = 0; i < n; i++) if (q[i].id >= 0) tinfo_set(q[i].id, tinfo_word(&q[i].t, q[i].has_v ? &q[i].v : NULL));
    atomic_store_explicit(&g_rq_pending, 0, memory_order_release);
    atomic_fetch_add(&g_tinfo_seq, 1);
    pthread_mutex_unlock(&g_rqmu);
    for (int i = 0; i < n; i++) {
        if (q[i].id < 0) rel_take(q[i].t.serial, q[i].rf);
        else treg_apply(q[i].id, &q[i].t, q[i].has_v ? &q[i].v : NULL, q[i].img, q[i].pgen, 0);
    }
    free(q);
}
// EglantinePS5: when each texture serial was first registered (game thread), to tell how long before its first use (vka_tex_get) it
// was known: a set of 256K serials with their time; counts of new textures by that age (0 < 50 ms, 1 < 0.5 s, 2 < 2 s, 3 < 10 s,
// 4 older, 5 never registered), cumulative
enum { RT_N = 1 << 18 };
static _Atomic uint64_t g_rt_serial[RT_N]; static uint64_t g_rt_ns[RT_N];
static uint64_t g_age[6];
void vka_tex_ages(uint64_t o[6]) { for (int i = 0; i < 6; i++) o[i] = g_age[i]; }
static int rt_note(uint64_t serial) {   // 1 = first registration of the serial
    if (!serial) return 0;
    for (uint32_t h = (uint32_t)((serial * 0x9E3779B97F4A7C15ull) >> 46), i = 0; i < 64; i++, h = (h + 1) & (RT_N - 1)) {
        uint64_t s = atomic_load_explicit(&g_rt_serial[h], memory_order_acquire);
        if (s == serial) return 0;
        if (!s) { g_rt_ns[h] = now_ns(); uint64_t z = 0; if (atomic_compare_exchange_strong(&g_rt_serial[h], &z, serial)) return 1; if (z == serial) return 0; }
    }
    return 0;
}
// EglantinePS5: texture prefetch. A racing game's race start used ~800 textures for the first time in one frame (a 340 ms freeze: their
// ASTC decodes on the GPU and the recording of their uploads on the replay thread), most of them registered more than 10 s before (the
// course load). Compressed textures are queued at their first registration (game thread); at the start of each frame the replay makes
// some of them, as their first use would (vka_tex_get: the same content mode and upload batches), within the GPU time a recent frame
// left (DM_VK_PREFETCH_GPU_MS minus its GPU time, at DM_VK_PREFETCH_MB_PER_MS of storage a millisecond) and DM_VK_PREFETCH_CPU_MS of
// the replay thread. Only textures registered DM_VK_PREFETCH_AGE_MS before, whose storage already holds data (so tracked: re-uploaded
// when the CPU writes it, as at a first use), in a live pool the CPU can access and not sparse. DM_VK_PREFETCH=0: off
typedef struct { tex_t t; uint64_t at; } pf_ent;
static pthread_mutex_t g_pfmu = PTHREAD_MUTEX_INITIALIZER;
static pf_ent *g_pf; static size_t g_pf_n, g_pf_head, g_pf_cap;
static uint64_t g_pf_made, g_pf_bytes, g_pf_skipped, g_pf_log;   // (g_pf_used: above vka_tex_get)
// Off by default: a racing game registers far more textures than it draws (20,725 made, 3.5 GiB, 14% of them drawn by 313 s: VRAM ran out
// and frames took 31-91 ms), so registration does not tell what the next frames will draw
static int pf_on(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_PREFETCH", 0) != 0; return on; }
static void pf_push(const tex_t *t) {   // game thread (treg)
    const nvn_texdesc *d = &t->d;
    if (!pf_on() || !t->mem || !t->pool || d->samples > 1 || d->target == NVN_TEXTURE_TARGET_BUFFER ||
        (d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_DISPLAY)))
        return;
    pthread_mutex_lock(&g_pfmu);
    if (g_pf_n - g_pf_head < 65536) {
        if (g_pf_n == g_pf_cap) {
            if (g_pf_head) { memmove(g_pf, g_pf + g_pf_head, (g_pf_n - g_pf_head) * sizeof *g_pf); g_pf_n -= g_pf_head; g_pf_head = 0; }
            if (g_pf_n == g_pf_cap) { size_t c = g_pf_cap ? g_pf_cap * 2 : 1024; pf_ent *n2 = realloc(g_pf, c * sizeof *g_pf); if (n2) { g_pf = n2; g_pf_cap = c; } }
        }
        if (g_pf_n < g_pf_cap) { g_pf[g_pf_n].t = *t; g_pf[g_pf_n].at = now_ns(); g_pf_n++; }
    }
    pthread_mutex_unlock(&g_pfmu);
}
static void rt_age(uint64_t serial) {
    for (uint32_t h = (uint32_t)((serial * 0x9E3779B97F4A7C15ull) >> 46), i = 0; i < 64; i++, h = (h + 1) & (RT_N - 1)) {
        uint64_t s = atomic_load_explicit(&g_rt_serial[h], memory_order_acquire);
        if (!s) break;
        if (s == serial) { uint64_t a = now_ns() - g_rt_ns[h]; g_age[a < 50000000ull ? 0 : a < 500000000ull ? 1 : a < 2000000000ull ? 2 : a < 10000000000ull ? 3 : 4]++; return; }
    }
    g_age[5]++;
}
// EglantinePS5 (DM_VK_TEX_WARM, read once, default 0: off): the storage of each texture registered for the first time, and not as a shader image, touched on a helper
// thread (vk-texwarm) soon after, one byte each 16 KiB through the backing (dm_guest_run): storage the memory service packed (src/guest_memory_service.inc: Idle, then
// Packed in 64 KiB units of zstd after EDEN_CRAM_IDLE_S, 10 s, untouched; a course's assets wait out its loading screen) is then unpacked there instead of at the first
// read on the replay thread's new-texture path (the sampled 2P race start: ~15 % of the replay thread in ZSTD under HandleGuestWriteFault, which the burst line's
// "memory-service faults in the path" now counts). Off by default: registration does not tell what will be drawn (a racing game registers far more textures than it
// draws, see the prefetch above), so it unpacks storage that may never be read and is packed again only after another idle time. At most WARM_Q textures wait (the
// rest are passed over); a page the guest has not mapped is skipped. Its counts: the burst line ("warmed")
enum { WARM_Q = 4096 };
static struct { const uint8_t *mem; uint64_t n; int scan; } g_wq[WARM_Q];   // (EglantinePS5, scan: DM_VK_TEX_WARM_SCAN, an ASTC texture's: ascan_run)
static uint32_t g_wq_head, g_wq_tail;   // (under g_wqmu) head: next to take; tail: next free (mod WARM_Q, tail - head waiting)
static pthread_mutex_t g_wqmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_wqcv = PTHREAD_COND_INITIALIZER;
static _Atomic int g_warm_up;   // the thread: 0 not started (or gone with the game: the next game's first push starts it again), 1 running, -1 could not be started
static int warm_on(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_TEX_WARM", 1) != 0; return on; }
static void warm_wake(void) { pthread_mutex_lock(&g_wqmu); pthread_cond_broadcast(&g_wqcv); pthread_mutex_unlock(&g_wqmu); }   // (the shutdown: vka_thread)
// EglantinePS5 (DM_VK_TEX_AHEAD, vka_tex_ahead_ids below): the storage of textures the rest of a walk binds, queued here by vk-texahead; taken before g_wq's
// (a burst's draws come within milliseconds, the registrations' warms any time). Touched only (no scan): the memory service's unpacks are what is wanted ahead;
// but see DM_VK_TEX_AHEAD_SCAN below (scan: an ASTC texture's format scan made here, ascan_run)
enum { WAQ = 4096 };
static struct { const uint8_t *mem; uint64_t n; int scan; } g_waq[WAQ];
// EglantinePS5 (DM_VK_TEX_AHEAD_SCAN, live, default 1; 0: touched only, as before): an ASTC texture the look-ahead queued (one astc_bc1 scans: as warm_push's filter)
// is scanned on vk-texwarm (ascan_run: the read unpacks its storage as the touch did) unless a scan's answer for its range is ready and not written since. The
// registration's scans come too early for a course's textures: in the cold 2P course load's bursts (bench-y1/y2/y3-2p, ~75 s) 97 of 299 answers were written
// since and 147 textures had none, and the replay thread scanned them in the burst frame ("ASTC format scans" 10-17 ms of 61-65 ms on the new-texture path; 12-33
// ms a 10 s window under 98 %). The draws take the answers as they take the registration's (ascan_get; a page written after the scan's stamp: scanned again
// there). Counted: the burst line's "of them ASTC format scans" (vka_ta_n[VKA_TA_SCANNED]); their time is in the touches'
static int ahead_scan_on(void) { return VKA_ENV("DM_VK_TEX_AHEAD_SCAN", 1) != 0; }
static int ascan_fresh(const uint8_t *mem, uint64_t n) {   // 1: a ready answer for [mem, mem + n) not written since (as ascan_get, not counted)
    pthread_mutex_lock(&g_ascmu); const ascan_ent o = g_ascan[ascan_slot((uintptr_t)mem, n)]; pthread_mutex_unlock(&g_ascmu);
    return o.ready && o.mem == (uintptr_t)mem && o.n == n && !nvn_dirty_since_span(o.span, mem, (size_t)n, o.stamp);
}
static uint32_t g_waq_head, g_waq_tail;   // (under g_wqmu)
_Atomic uint64_t vka_ta_n[VKA_TA_N];   // (vka.h) the look-aheads' counts, the touches', and the new textures they were ahead of: the burst line
static void *warm_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-texwarm");
    for (;;) {
        pthread_mutex_lock(&g_wqmu);
        while (g_wq_head == g_wq_tail && g_waq_head == g_waq_tail && !vka_leaving()) pthread_cond_wait(&g_wqcv, &g_wqmu);
        if (vka_leaving()) { g_wq_head = g_wq_tail; g_waq_head = g_waq_tail; atomic_store(&g_warm_up, 0); pthread_mutex_unlock(&g_wqmu); break; }   // (the game's textures go with it)
        const int ahead = g_waq_head != g_waq_tail;
        const uint8_t *mem; uint64_t n; int scan = 0;
        if (ahead) { mem = g_waq[g_waq_head % WAQ].mem; n = g_waq[g_waq_head % WAQ].n; scan = g_waq[g_waq_head % WAQ].scan; g_waq_head++; }
        else { mem = g_wq[g_wq_head % WARM_Q].mem; n = g_wq[g_wq_head % WARM_Q].n; scan = g_wq[g_wq_head % WARM_Q].scan; g_wq_head++; }
        pthread_mutex_unlock(&g_wqmu);
        unsigned long long f0[4] = {0}, f1[4] = {0}; if (eden_guest_thread_faults) eden_guest_thread_faults(f0);
        const uint64_t t0 = ahead ? now_ns() : 0;
        if (ahead && scan && ascan_fresh(mem, n)) scan = 0;   // (DM_VK_TEX_AHEAD_SCAN: its answer is ready: touched only)
        int scanned = scan && ascan_run(mem, n);
        if (!scanned) for (uint64_t o = 0; o < n; ) {   // (EglantinePS5: an ASTC texture's scan reads it all: no touch after it)
            size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)mem + o, (size_t)(n - o), &len);
            if (!len) break;   // (not the guest's memory)
            if (b) for (size_t k = 0; k < len; k += 16384) (void)*(const volatile uint8_t *)(b + k);
            o += len;
        }
        if (eden_guest_thread_faults) eden_guest_thread_faults(f1);
        if (ahead) { if (scanned) atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_SCANNED], 1, memory_order_relaxed);
                     atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_TOUCHED], 1, memory_order_relaxed); atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_TOUCH_NS], now_ns() - t0, memory_order_relaxed);
                     atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_FLT], f1[0] - f0[0], memory_order_relaxed); atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_FLT_NS], f1[1] - f0[1], memory_order_relaxed);
                     continue; }
        atomic_fetch_add_explicit(&g_warm[0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_warm[1], n, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_warm[3], f1[0] - f0[0], memory_order_relaxed); atomic_fetch_add_explicit(&g_warm[4], f1[1] - f0[1], memory_order_relaxed);
    }
    return NULL;
}
// EglantinePS5 (DM_VK_TEX_WARM_THREADS, read once, default 1, at most 4): that many vk-texwarm threads take the two queues. The look-ahead's touches in a burst are
// mostly the memory service's unpacks (cold 2P course load, bench-y3-2p 76.8 s: 211 touched in 24.9 ms, 40 faults 24.2 ms) while the replay thread still met 23
// of its own (11.8 ms): a second thread halves the queue's wait if the unpacks do not serialize behind one lock (to be measured: the burst line's touch time and
// the path's faults). Each thread is one more on the shared CPUs
static int warm_threads(void) { static int v = 0; if (!v) { int x = VKA_ENV("DM_VK_TEX_WARM_THREADS", 1); v = x < 1 ? 1 : x > 4 ? 4 : x; } return v; }
static int warm_start(void) {   // 1: vk-texwarm runs (started now if need be)
    static pthread_mutex_t smu = PTHREAD_MUTEX_INITIALIZER;
    if (!atomic_load(&g_warm_up)) {
        pthread_mutex_lock(&smu);
        if (!atomic_load(&g_warm_up)) {
            const int failed = vka_thread(warm_main, NULL, warm_wake) != 0;
            for (int i = 1; !failed && i < warm_threads(); i++) (void)vka_thread(warm_main, NULL, warm_wake);   // (DM_VK_TEX_WARM_THREADS: the others; one is enough to run)
            atomic_store(&g_warm_up, failed ? -1 : 1);
        }
        pthread_mutex_unlock(&smu);
    }
    return atomic_load(&g_warm_up) > 0;
}
static void warm_push(const tex_t *t) {   // game thread (treg)
    const nvn_texdesc *d = &t->d;
    if (!warm_on() || !t->mem || !t->pool || !t->L.size || d->samples > 1 || d->target == NVN_TEXTURE_TARGET_BUFFER ||
        (d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_DISPLAY)))
        return;   // (render targets, shader images and sparse textures: their content is the GPU's or read through a page table)
    if (!warm_start()) return;
    // (EglantinePS5, DM_VK_TEX_WARM_SCAN: an ASTC texture decoded on the GPU, which astc_bc1 scans: scanned there, ascan_run)
    int scan = 0; vka_fmt f;
    if (ascan_on() && vka_astc_gpu_on() && t->L.size <= 64u << 20 && !((uintptr_t)t->mem & 15) && vka_fmt_of(t->d.format, &f)) scan = f.astc_bw != 0;
    pthread_mutex_lock(&g_wqmu);
    if (g_wq_tail - g_wq_head < WARM_Q) { g_wq[g_wq_tail % WARM_Q].mem = t->mem; g_wq[g_wq_tail % WARM_Q].n = t->L.size; g_wq[g_wq_tail % WARM_Q].scan = scan; g_wq_tail++; pthread_cond_signal(&g_wqcv); }
    else atomic_fetch_add_explicit(&g_warm[2], 1, memory_order_relaxed);
    pthread_mutex_unlock(&g_wqmu);
}
// EglantinePS5 (DM_VK_TEX_AHEAD, vka_exec.c ta_walk on vk-texahead): texture IDs the rest of a walk binds. Those registered with no image yet whose storage an upload
// reads (warm_push's filter; not a sparse pool's, at most 64 MiB) go to vk-texwarm's ahead queue, so the memory service unpacks their storage there before their
// draws read it on the recording threads (the 2P race's bursts: "memory-service faults in the path" 548 ms of unpacks over 11 cold runs, besides the helpers' in
// "prestaged together"). A serial queued in the last 5 s is not queued again (g_tam, also the burst line's "were queued ahead"). Reads the table only
enum { TAM_N = 8192 };
static struct { uint64_t serial, ns; } g_tam[TAM_N];   // (under g_tmu) serials queued ahead and when; direct-mapped
static inline uint32_t tam_slot(uint64_t serial) { return (uint32_t)((serial * 0x9E3779B97F4A7C15ull) >> 51) & (TAM_N - 1); }
static int tam_hit(uint64_t serial) { const uint32_t k = tam_slot(serial); return g_tam[k].serial == serial && now_ns() - g_tam[k].ns < 10000000000ull; }   // caller holds g_tmu
int vka_tex_ahead_on(void) { return VKA_ENV("DM_VK_TEX_AHEAD", 1) != 0; }
// EglantinePS5 (DM_VK_TEX_AHEAD_FLAGGED, live, default 1; 0: as before): the storage a new image of a registered texture is read from, as storage_mode and astc_bc1 decide
// it at the image's creation, for the two lists of storage to be unpacked ahead of its reader (lazy_sort below, vka_tex_ahead_ids). Both left out every texture with
// the IMAGE, COMPRESSIBLE, SPARSE or DISPLAY flag as the GPU's content. But a block-compressed texture is never drawn into, and games
// set IMAGE on loaded ones (the "BC textures" line's "linear or image"): in a sports game 964 MiB of the 1,929 MiB uploaded in the first scene's frame
// and 631 MiB of the 1,267 MiB when the skateboard course loads (run 393), in an adventure game 129 of 915 MiB (run 395c). None of that storage was on the list, so
// the replay thread and the upload helpers met its packed slots one by one: 541 faults that lent a block, 860 of the 1,604 ms of the course's frame, 572 blocks
// lent by the reading threads against 224 by the unpack-ahead ones, which had been through their whole list. What storage_mode would find empty (mem_any) is
// not looked at here: reading it would unpack it.
// Returns 1: read (fl: only by this rule), 0: the GPU's or not known to be read. Caller holds g_tmu
static int cpuw_has(uint64_t s) {   // cpuw_take's lookup, the serial left in
    if (g_cpuwcap) for (size_t i = hslot(s, g_cpuwcap);; i = (i + 1) & (g_cpuwcap - 1)) { if (g_cpuw[i] == s) return 1; if (!g_cpuw[i]) return 0; }
    return 0;
}
// EglantinePS5 (DM_VK_IMG_BC_SAMPLED, live, default 1; 0: as before): a block-compressed texture registered as an image too is made like one that is only sampled. No BC format has
// storage use, so the image registration's IMAGE flag (write_tex, id_view: DM_VK_IMG_UPGRADE) gives such an image nothing; but it is then neither made one level
// smaller while the pool is short (bc_shrink_why: "linear or image") nor followed when the CPU writes its storage, and whether it got the flag depends on which of its
// two IDs came first: in four runs of a sports game 358, 543, 548 and 737 of the same ~1,320 textures had it by the end of the first scene's load, 810 to 1,272 MiB of
// storage at full size. With the switch all of them follow the one rule: less memory, and those that had the flag are one level smaller, so look at the picture
static int img_flag_wanted(int format) {
    vka_fmt f; return !VKA_ENV("DM_VK_IMG_BC_SAMPLED", 1) || !vka_fmt_of(format, &f) || f.astc_bw || !compressed(&f);
}
static int storage_read_ahead(const treg_ent *e, int *fl) {
    const tex_t *t = &e->t; const nvn_texdesc *d = &t->d; *fl = 0;
    if (!t->mem || !t->pool || !t->L.size || d->samples > 1 || d->target == NVN_TEXTURE_TARGET_BUFFER) return 0;
    if (!e->img && !(d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_DISPLAY))) return 1;
    if (!VKA_ENV("DM_VK_TEX_AHEAD_FLAGGED", 1)) return 0;
    *fl = 1;
    vka_fmt f; unsigned pf = 0; int sp = 0;
    if (!vka_fmt_of(d->format, &f) || f.kind >= 3 || !nvn_pool_live(t->pool, &pf, &sp) || sp) return 0;
    if (f.astc_bw && vka_astc_gpu_on()) return 1;   // (its format scan reads it, whatever the flags)
    if (cpuw_has(t->serial) || t->has_layout || (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) return 1;
    if ((pf & POOL_NATIVE) && !compressed(&f)) return 1;
    if (!((d->flags | (e->img && img_flag_wanted(d->format) ? NVN_TEXTURE_FLAGS_IMAGE : 0)) & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_SPARSE)) && (compressed(&f) || !gpu_image_over(t->mem))) return 1;   // (DISPLAY alone: nvn2_sampled_content)
    return !(d->flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE) && ((pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED)) || nvn_flushed(t->mem, t->L.size));
}
void vka_tex_ahead_ids(const int *ids, int n) {
    if (n <= 0 || !warm_start()) return;
    enum { M = 256 };
    struct { const uint8_t *mem; uint64_t n; int scan; } q[M]; int nq = 0; uint64_t bytes = 0;
    const uint64_t now = now_ns(), max = (uint64_t)VKA_ENV("DM_VK_TEX_AHEAD_TEX_MB", 64) << 20;
    const int scan_ok = ahead_scan_on() && ascan_on() && vka_astc_gpu_on();   // (DM_VK_TEX_AHEAD_SCAN: warm_push's filter for the scan)
    for (int k = 0; k < n && nq < M; k++) {
        if (!(k & 63)) { if (k) pthread_mutex_unlock(&g_tmu); TMU_LOCK(); }   // (64 IDs a hold: the recording threads wait for the table lock behind it)
        const int id = ids[k];
        if (id <= 0 || id >= g_ntreg || !g_treg[id].t.serial || g_treg[id].img) continue;
        const treg_ent *e = &g_treg[id]; const tex_t *t = &e->t; int fl;
        if (t->L.size > max) continue;
        if (map_get(t->serial)) continue;   // (its image made, or being made: its storage read there)
        const uint32_t s = tam_slot(t->serial);
        if (g_tam[s].serial == t->serial && now - g_tam[s].ns < 5000000000ull) continue;
        if (!storage_read_ahead(e, &fl)) continue;   // (EglantinePS5, DM_VK_TEX_AHEAD_FLAGGED)
        if (pool_sparse(t->pool) || (e->pgen && nvn_pool_live(t->pool, NULL, NULL) != e->pgen)) continue;   // (read through a page table; a pool finalized since: treg_dead)
        g_tam[s].serial = t->serial; g_tam[s].ns = now;
        vka_fmt f; q[nq].scan = scan_ok && t->L.size <= 64u << 20 && !((uintptr_t)t->mem & 15) && vka_fmt_of(t->d.format, &f) && f.astc_bw != 0;
        q[nq].mem = t->mem; q[nq].n = t->L.size; nq++;
    }
    pthread_mutex_unlock(&g_tmu);   // (n > 0: taken at k = 0)
    int put = 0;
    if (nq) {
        pthread_mutex_lock(&g_wqmu);
        for (; put < nq && g_waq_tail - g_waq_head < WAQ; put++) { g_waq[g_waq_tail % WAQ].mem = q[put].mem; g_waq[g_waq_tail % WAQ].n = q[put].n; g_waq[g_waq_tail % WAQ].scan = q[put].scan; g_waq_tail++; bytes += q[put].n; }
        if (put) pthread_cond_signal(&g_wqcv);
        pthread_mutex_unlock(&g_wqmu);
        // (EglantinePS5, DM_VK_GUEST_STAMP / DM_VK_GUEST_PREFETCH: their slots stamped, and their swap-ins begun on the memory service's
        // prefetch threads, several at once, where vk-texwarm's touches would bring them back one at a time)
        for (int k = 0; k < nq; k++) guest_note(q[k].mem, q[k].n, 1, 1);
    }
    atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_IDS], (uint64_t)n, memory_order_relaxed);
    atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_QUEUED], (uint64_t)put, memory_order_relaxed); atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_QBYTES], bytes, memory_order_relaxed);
}
static void treg(int id, const tex_t *t, const view_t *v, int img) {
    if (id < 0 || id >= (1 << 20)) return;
    if (__builtin_expect(!t, 0)) {   // (EglantinePS5: no texture: the ID as one never registered, which reads the null view. A sports game, run 384t, after reading fields of a null object of its own)
        static const tex_t none; t = &none; v = NULL;
        static _Atomic int told; if (!atomic_exchange(&told, 1)) VRED("texture ID %d registered with a null %s: the null view (said once)", id, img ? "image" : "texture"); }
    if (rt_note(t->serial) && !img) { pf_push(t); warm_push(t); }
    static int queue = -1; if (queue < 0) queue = VKA_ENV("DM_VK_TREG_QUEUE", 1) != 0;
    const uint64_t pgen = nvn_pool_live(t->pool, NULL, NULL);
    if (queue) {
        pthread_mutex_lock(&g_rqmu);
        if (g_nrq == g_rqcap) { int c = g_rqcap ? g_rqcap * 2 : 256; treg_q *n2 = realloc(g_rq, (size_t)c * sizeof *g_rq); if (!n2) { pthread_mutex_unlock(&g_rqmu); queue = 0; goto locked; } g_rq = n2; g_rqcap = c; }
        treg_q *e = &g_rq[g_nrq++]; e->id = id; e->img = img; e->has_v = v != NULL; e->pgen = pgen; e->t = *t; if (v) e->v = *v;
        if (g_tver) atomic_fetch_add_explicit(&g_tver[id], 1, memory_order_release);   // (EglantinePS5: the ID's memo entries miss from now: see vm_hit)
        atomic_store_explicit(&g_rq_pending, 1, memory_order_release);
        pthread_mutex_unlock(&g_rqmu);
        return;
    }
locked:
    TMU_LOCK();
    atomic_fetch_add(&g_tinfo_seq, 1);   // (EglantinePS5, vka_tex_id_info)
    treg_apply(id, t, v, img, pgen, 1);
    atomic_fetch_add(&g_tinfo_seq, 1);
    pthread_mutex_unlock(&g_tmu);
}
// info: the lock-free word set here too (0: treg_drain set it before, with the queue's other registrations)
static void treg_apply(int id, const tex_t *t, const view_t *v, int img, uint64_t pgen, int info) {   // caller holds g_tmu
    if (id >= g_ntreg) { int n = g_ntreg ? g_ntreg : 1024; while (n <= id) n *= 2; g_treg = realloc(g_treg, (size_t)n * sizeof *g_treg); memset(g_treg + g_ntreg, 0, (size_t)(n - g_ntreg) * sizeof *g_treg); g_ntreg = n; }
    treg_ent *e = &g_treg[id]; e->t = *t; e->has_v = v != NULL; if (v) e->v = *v; e->img = (uint8_t)img; e->pgen = pgen; e->rel = 0;
    if (info) tinfo_set(id, tinfo_word(t, v));   // (EglantinePS5: vka_tex_id_info's words)
    treg_link(id, t->serial);   // (EglantinePS5: DM_VK_TREG_INDEX)
    dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id);
    if (!g_tver) g_tver = calloc(1 << 20, sizeof *g_tver);
    if (g_tver) atomic_fetch_add_explicit(&g_tver[id], 1, memory_order_release);
}
void mtl_reg_tex(int id, const tex_t *t, const view_t *v) { treg(id, t, v, 0); }
void mtl_reg_image(int id, const tex_t *t, const view_t *v) { treg(id, t, v, 1); }
void mtl_reg_samp(int id, const samp_par *p) {
    if (id < 0 || id >= 4096 * 4) return;
    TMU_LOCK();
    if (id >= g_nsreg) { int n = g_nsreg ? g_nsreg : 256; while (n <= id) n *= 2; g_sreg = realloc(g_sreg, (size_t)n * sizeof *g_sreg); memset(g_sreg + g_nsreg, 0, (size_t)(n - g_nsreg) * sizeof *g_sreg); g_nsreg = n; }
    if (id < g_nsres) g_sres[id] = VK_NULL_HANDLE;
    g_sreg[id] = *p; dirty(&g_sdirty, &g_nsd, &g_sdcap, &g_sdflag, 4096 * 4, id);
    if (!g_sver) g_sver = calloc(4096 * 4, sizeof *g_sver);
    if (g_sver) atomic_fetch_add_explicit(&g_sver[id], 1, memory_order_release);
    pthread_mutex_unlock(&g_tmu);
}
void mtl_set_tex_pool_n(int n) { (void)n; }

static VkSamplerAddressMode wrap(int w) {
    switch (w) {
    case NVN_WRAP_MODE_REPEAT: return VK_SAMPLER_ADDRESS_MODE_REPEAT; case NVN_WRAP_MODE_MIRRORED_REPEAT: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case NVN_WRAP_MODE_CLAMP_TO_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case NVN_WRAP_MODE_MIRROR_CLAMP: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}
static VkSampler sampler_of(const samp_par *p) {
    for (int i = 0; i < g_nsamp; i++) if (!memcmp(&g_samp[i].p, p, sizeof *p)) return g_samp[i].s;
    if (g_nsamp >= (int)g_nsamp_slots) { VRED_ONCE("more than %u distinct samplers", g_nsamp_slots); return VK_NULL_HANDLE; }
    int mip = p->minf >= NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST;
    float aniso = p->aniso > 1 ? (p->aniso < V.props.limits.maxSamplerAnisotropy ? p->aniso : V.props.limits.maxSamplerAnisotropy) : 1;
    float bias = p->lod_bias, bl = V.props.limits.maxSamplerLodBias; if (bias > bl) bias = bl; if (bias < -bl) bias = -bl;
    float border[4]; samp_border(p, border);
    int white = border[0] > 0.5f && border[3] > 0.5f, opaque = border[3] > 0.5f;
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = p->magf == NVN_MAG_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = p->minf == NVN_MIN_FILTER_LINEAR || p->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_NEAREST || p->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = p->minf == NVN_MIN_FILTER_NEAREST_MIPMAP_LINEAR || p->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = wrap(p->ws), .addressModeV = wrap(p->wt), .addressModeW = wrap(p->wr), .mipLodBias = bias,
        .anisotropyEnable = aniso > 1, .maxAnisotropy = aniso, .compareEnable = p->cmp_mode == NVN_COMPARE_MODE_COMPARE_R_TO_TEXTURE,
        .compareOp = p->cmp_func >= 1 && p->cmp_func <= 8 ? (VkCompareOp)(p->cmp_func - 1) : VK_COMPARE_OP_NEVER,
        .minLod = p->lod_min, .maxLod = mip ? p->lod_max : (p->lod_min < 0.25f ? 0.25f : p->lod_min),
        .borderColor = white ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : opaque ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK};
    if (p->reduction) VRED_ONCE("sampler reduction mode %d not applied", p->reduction);
    VkSampler s = VK_NULL_HANDLE;
    { const vka_ostep os = vka_o_begin(VKA_A_SAMPLER); const VkResult r = vk.vkCreateSampler(V.dev, &ci, NULL, &s); vka_o_end(VKA_A_SAMPLER, os); if (r) return VK_NULL_HANDLE; }   // (EglantinePS5: "other" by part)
    g_samp = realloc(g_samp, (size_t)(g_nsamp + 1) * sizeof *g_samp); g_samp[g_nsamp++] = (samp_ent){*p, s};
    return s;
}
static VkComponentSwizzle swz1(int n) { return n >= 0 && n <= 5 ? (VkComponentSwizzle)(n + 1) : VK_COMPONENT_SWIZZLE_IDENTITY; }   // NVN ZERO ONE R G B A = Vulkan's minus 1

// The view a registered texture ID stands for: its view_t (levels, layers, format, target, swizzle, depth-stencil mode) over the texture's image. vt: the view type, or -1 for
// the registration's own target; storage: a storage image view (no sRGB decode, no swizzle)
// The attachments of the open render pass (vka_draw.c rp_begin): a sampled view of the same image whose levels start below an attached level and include it is cut to the
// levels below (nvn_mtl.m fb_prepare, "Mip-chain pass sampling the level it renders" in docs/reference/rendering.md). A digging game fills its environment cube's mip chain level by level,
// each drawn from the one above through a view of the whole chain; sampling the attached level is a feedback loop Vulkan leaves undefined (on Adreno: NaN texels, which bloom
// spread into white blotches and black speckles over the whole level)
// EglantinePS5: one set per draw instance (the main one here, the second instance's in its vka_tmemo), passed down to view_of / in_fb
typedef struct fbset { vka_img *im[9]; uint32_t lv[9]; int n; uint32_t ep; } fbset;   // (ep: counts the sets made, fb_set: a texture binding's memo lookup holds across a draw while it stays, vka_tex_id_view_rec_tm)
static fbset g_fb0, g_fb1, g_fb2, g_fb3, g_fb4;
// EglantinePS5 (DM_VK_MIP_CHAIN_LOOP, live, default 1; 0: cut as before): a colour texture's view with the attached level in its middle keeps all its levels, and the pass
// runs in the feedback loop layout (DM_VK_FB_LOOP, vka_draw.c), as for a view that begins at the attached level. The cut is right for a chain drawn downwards only: a party game's
// blur behind its glass (speech bubbles, menu panels) goes down a 5-level chain and up another, each level drawn from the smaller one. Drawing
// level 2 from level 3 read level 1, the last left by the cut: cleared, so zeros went up the rest of the chain, and the glass was plain grey (run jam444).
// Depth, 3D images and devices without the layout are cut as before
static int vka_mip_loop(const vka_img *im) {
    static int ext = -1; if (ext < 0) ext = vka_dev_ext(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
    return ext && im->aspect == VK_IMAGE_ASPECT_COLOR_BIT && im->depth <= 1 && VKA_ENV("DM_VK_MIP_CHAIN_LOOP", 1) && VKA_ENV("DM_VK_FB_LOOP", 1); }
static void fb_set(fbset *F, vka_img *const *ims, const uint32_t *levels, int n) { F->ep++; F->n = n > 9 ? 9 : n; for (int i = 0; i < F->n; i++) { F->im[i] = ims[i]; F->lv[i] = levels[i]; } }
void vka_tex_feedback(vka_img *const *ims, const uint32_t *levels, int n) { fb_set(&g_fb0, ims, levels, n); }
// (EglantinePS5: *shape (when not NULL) is set when the answer is null by the shape tests alone: the view type against the image's type, a cube's faces)
static VkImageView view_of(const fbset *F, const treg_ent *e, vka_img *im, int vt_want, int storage, int *shape) {
    vka_fmt f; const view_t *v = e->has_v ? &e->v : NULL;
    if (!vka_fmt_of(v && v->set_format ? v->format : e->t.d.format, &f)) f = im->f;
    if (f.astc_bw && im->f.astc_bw) { f.vk = im->f.vk; f.view = f.srgb ? srgb_twin(im->f.vk) : im->f.vk; f.bpb = im->f.bpb; }   // (BC1 or BC3, as the image was made: astc_bc1)
    if (storage && im->bfused) return VK_NULL_HANDLE;   // (EglantinePS5: its storage use is for its block views only, astc_block_view)
    if (storage && f.vk != im->f.vk && !(feats(f.vk) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {   // (its view leaves storage out: vka_view)
        VRED_ONCE("texture serial %llu (image VkFormat %d) bound as a shader image in VkFormat %d, which has no storage support: unbound", (unsigned long long)im->serial, im->f.vk, f.vk);
        return VK_NULL_HANDLE; }
    uint32_t tl = im->base + im->levels, l0 = v && v->set_levels ? v->base_level : 0, nl = v && v->set_levels && v->nlevels ? v->nlevels : tl > l0 ? tl - l0 : 1;
    if (im->vtrack && !storage && l0 < im->vmin) { uint32_t cut = im->vmin - l0; nl = nl > cut ? nl - cut : 1; l0 = im->vmin; }   // a sparse texture: from its wholly mapped levels
    // EglantinePS5 (DM_VK_ASTC_ASYNC): an ASTC texture whose finer levels are not decoded yet: from the first level that is (image level alv), also a view of finer levels only
    { const uint32_t al = im->alv; t_view_alv = al;
      if (al && !storage && l0 < im->base + al) { uint32_t cut = im->base + al - l0; nl = nl > cut ? nl - cut : 1; l0 = im->base + al; } }
    if (l0 < im->base) { uint32_t cut = im->base - l0; nl = nl > cut ? nl - cut : 1; l0 = 0; } else l0 -= im->base;   // texture levels → the image's (a sparse texture's left-out levels)
    uint32_t a0 = v && v->set_layers ? v->min_layer : 0, na = v && v->set_layers && v->nlayers ? v->nlayers : im->layers - a0;
    if (im->d.target == NVN_TEXTURE_TARGET_3D) { a0 = 0; na = 1; }   // a 3D texture's view range names slices (a render target view's), which a 3D view does not take
    if (l0 >= im->levels || a0 >= im->layers) return VK_NULL_HANDLE;
    if (l0 + nl > im->levels) nl = im->levels - l0;
    if (a0 + na > im->layers) na = im->layers - a0;
    if (vt_want >= 0 && !storage) for (int i = 0; i < F->n; i++) if (F->im[i] == im && F->lv[i] > l0 && F->lv[i] < l0 + nl && !vka_mip_loop(im)) {
        static _Atomic int n; if (!atomic_exchange(&n, 1)) VLOG("a pass samples the texture it renders (serial %llu level %u) through levels %u+%u: sampled through the levels below it", (unsigned long long)im->serial, F->lv[i], l0, nl);
        nl = F->lv[i] - l0; }
    int tgt = v && v->set_target ? v->target : e->t.d.target;
    VkComponentMapping m = {0};
    if (storage) nl = 1;
    else if (v && v->set_swizzle) m = (VkComponentMapping){swz1(v->swz[0]), swz1(v->swz[1]), swz1(v->swz[2]), swz1(v->swz[3])};
    else if (e->t.set_swz) m = (VkComponentMapping){swz1(e->t.swz & 7), swz1(e->t.swz >> 3 & 7), swz1(e->t.swz >> 6 & 7), swz1(e->t.swz >> 9 & 7)};
    else { int fmt = v && v->set_format ? v->format : e->t.d.format; if (fmt == 0x37 || fmt == 0x6D || fmt == 0x6E || fmt == 0x6F || fmt == 0x70 || (fmt >= 0x71 && fmt <= 0x78) || fmt == 0x99 || fmt == 0x9B) m.a = VK_COMPONENT_SWIZZLE_ONE; }
    if (!storage && im->f.astc_bw && (im->f.vk == VK_FORMAT_BC4_UNORM_BLOCK || im->f.vk == VK_FORMAT_BC5_UNORM_BLOCK)) ak_swizzle(&m, ak_of(im->f.vk));   // (EglantinePS5, DM_VK_ASTC_BC45)
    if (__builtin_expect(im->f.fx == FX_RGB32F, 0) && !storage) fx_swizzle(&m);   // (EglantinePS5: an RGB32F texture's RGBA32F image, fmt_of_slow: alpha reads 1, as the texture's own format does)
    VkImageViewType vt = vt_want >= 0 ? (VkImageViewType)vt_want : view_type(tgt, na);
    // What the image's type lets the view be (img_create: 3D for a 3D target, 1D for the 1D targets, cube-compatible for square 2D images of whole cubes)
    int img3d = im->d.target == NVN_TEXTURE_TARGET_3D;
    if ((vt == VK_IMAGE_VIEW_TYPE_3D) != img3d || vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY) { if (shape) *shape = 1; return VK_NULL_HANDLE; }   // no 1D images (img_create)
    if (vt == VK_IMAGE_VIEW_TYPE_CUBE && na < 6 && a0 + 6 <= im->layers) na = 6;   // a cube reads the 6 faces from its first layer, whatever layer count the view names (a face's)
    if (vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
        if (im->w != im->h || im->layers < 6 || im->layers % 6 || im->samples > 1 || na < 6) { if (shape) *shape = 1; return VK_NULL_HANDLE; }
        if (vt == VK_IMAGE_VIEW_TYPE_CUBE) na = 6; else na -= na % 6;
    } else if (vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_2D) na = 1;
    else if (vt == VK_IMAGE_VIEW_TYPE_3D) { a0 = 0; na = 1; }
    VkImageAspectFlags asp = im->aspect == VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT : e->t.stencil || (v && v->set_dsmode && v->dsmode) ? VK_IMAGE_ASPECT_STENCIL_BIT : im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
    return vka_view(im, e->img || storage ? f.vk : f.view, vt, asp, l0, nl, a0, na, storage ? NULL : &m);
}

// DM_VK_IMG_UPGRADE=0: no image intent from a binding: made and kept without storage use, the binding reads as unbound (as before); live
static int storage_able(const vka_img *im) { return !im->no_storage && !im->rs && VKA_ENV("DM_VK_IMG_UPGRADE", 1) && im->aspect == VK_IMAGE_ASPECT_COLOR_BIT && (feats(im->f.vk) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT); }
// A texture made without NVN's IMAGE flag and then bound to a shader image slot (nvn_mtl.m image_prepare: the binding is the image intent; some engines register a texture with
// RegisterTexture and use its handle in an image slot). Its image was made without storage use (img_create), so the shader's writes went nowhere and what read the texture
// afterwards saw what was there before: a digging game's opening area drew purple (a compute pass writing a 1536x864 R11G11B10 target). The image is remade with storage use, its content
// copied, and swapped in place, so every serial and view that shares it follows; the old image goes once the submissions that may use it complete. Not while a thread outside
// recording holds it (the present reads img unlocked): that binding stays unbound and the next one tries again. Caller holds g_tmu; no render pass open in cb
static int img_storage_upgrade(vka_img *im, VkCommandBuffer cb) {
    if (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) return 1;
    if (!cb || !storage_able(im) || im->holds || rmk_wait(im)) { VKA_FR(FR_NOMAKE, VKA_FR_SHAPE(im), !cb ? 1 : im->holds ? 2 : rmk_wait(im) ? 3 : 4); return 0; }
    sln_add(im);   // (EglantinePS5: DM_VK_STORAGE_LEARN)
    tex_t t = {0}; t.serial = im->serial; t.mem = im->mem; t.d = im->d; t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE; t.L = im->L;
    const int kb = im->brt && !im->f.astc_bw && VKA_ENV("DM_VK_REMAKE_KEEP", 0);   // (EglantinePS5, above img_block_rt)
    g_bwant = kb; vka_img *n = img_create(&t, &im->f, im->base); g_bwant = 0;
    if (n && kb && !(n->usage & VK_IMAGE_USAGE_STORAGE_BIT)) { g_img_bytes -= n->bytes; img_destroy(n); n = img_create(&t, &im->f, im->base); }   // (not both: storage use alone, as before)
    if (!n) { rmk_failed(im); VKA_FR(FR_NOMAKE, VKA_FR_SHAPE(im), 5); return 0; }
    VKA_FR(FR_REMAKE, VKA_FR_SHAPE(im), 1);
    if (!(n->usage & VK_IMAGE_USAGE_STORAGE_BIT)) {   // the format's image limits refuse storage at this shape
        VRED("texture serial %llu %ux%u VkFormat %d: bound as a shader image, but the driver has no storage use for it at this shape: its writes go nowhere", (unsigned long long)im->serial, im->w, im->h, im->f.vk);
        g_img_bytes -= n->bytes; img_destroy(n); im->no_storage = 1; return 0; }
    vka_img_barrier(cb, n->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c[16]; uint32_t nc = 0;
    for (uint32_t lv = 0; lv < im->levels && nc < 16; lv++) {
        VkImageSubresourceLayers sr = {im->aspect, lv, 0, im->layers};
        c[nc++] = (VkImageCopy){sr, {0, 0, 0}, sr, {0, 0, 0}, {im->w >> lv ? im->w >> lv : 1, im->h >> lv ? im->h >> lv : 1, im->depth >> lv ? im->depth >> lv : 1}};
    }
    vk.vkCmdCopyImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, n->img, VK_IMAGE_LAYOUT_GENERAL, nc, c);
    vka_barrier(cb);
    VkImage oi = im->img; vka_imem od = im->m; void *ov = im->views; uint64_t ob = im->bytes;
    im->img = n->img; im->m = n->m; im->views = NULL; bviews_drop(im); im->bfused = n->bfused; im->brt = n->brt; im->bmode = n->bmode; im->vepoch++; im->usage = n->usage; im->bytes = n->bytes; im->alt = n->alt; im->any_fmt = n->any_fmt; im->nx = n->nx; memcpy(im->xfmt, n->xfmt, sizeof im->xfmt);
    slots_move(im, n); n->img = oi; n->m = od; n->views = ov; n->bytes = ob; g_img_bytes -= ob; n->ufence = im->ufence; remake_note(im, "storage use");   // (EglantinePS5: DM_VK_IMG_CHECK)
    img_after(vka_fence_last() + !vka_worker_on(), n);   // (inline replay: after the submission being recorded, which copies from it)
    // Views made of the old image are gone with it: the recording memo (g_tgen) and the registered pool slots that name the image are made again
    tgen_bump(im->uid, 0);
    int named = 0;
    named = (int)ids_mark(im);   // (EglantinePS5: DM_VK_TREG_INDEX)
    static _Atomic int k; if (atomic_fetch_add(&k, 1) < 16)
        VLOG("texture serial %llu %ux%u format %#x (VkFormat %d) flags %#x: bound as a shader image without the image flag, remade with storage use (content copied, %d texture IDs rewritten)",
             (unsigned long long)im->serial, im->w, im->h, im->d.format, im->f.vk, im->d.flags, named);
    return 1;
}

// EglantinePS5 (DM_VK_BLOCK_RT, vka.h): a BC texture drawn into. NVN takes a render target view of a BC texture in an uncompressed format of its blocks' size (RGBA32UI over
// DXT5): the game's pixel shader encodes the blocks, a texel of the target a block. Vulkan's BC formats are no attachments, so such a target was left out of its pass
// ("cannot be a Vulkan colour attachment: not drawn into") and the texture kept what it held, zeros for one that only the GPU fills: textures a game puts together at run
// time read black. The image is remade with attachment use for one-texel-a-block views (VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT, as astc_direct's storage views),
// its content copied, and swapped in place as img_storage_upgrade does, at the first pass or clear over it: no other BC image is made differently. Caller holds g_tmu
// EglantinePS5 (DM_VK_REMAKE_KEEP, live, default 0: off, as before; headless/main.cpp sets 1 for an adventure game): an image that is both drawn into by its blocks and written as a shader
// image keeps both uses when it is made again. This remake left storage use out and img_storage_upgrade left the block attachment out, so each undid the other:
// run 376's 1920x1080 RGB9E5 target (serial 3002442) was made again for its pass every frame from 1,772 s on, content copied, the DM_VK_PAR workers waited for
static int img_block_rt(vka_img *im, VkCommandBuffer cb) {
    if (im->brt) return 1;
    if (rmk_wait(im)) return 0;
    if (!cb || im->no_brt || im->rs || im->holds || im->samples > 1 || im->d.target == NVN_TEXTURE_TARGET_3D || im->levels > 16) return 0;
    tex_t t = {0}; t.serial = im->serial; t.mem = im->mem; t.d = im->d; t.L = im->L;
    const int ks = (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) && VKA_ENV("DM_VK_REMAKE_KEEP", 0);
    if (ks) t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;
    g_bwant = 1; vka_img *n = img_create(&t, &im->f, im->base);
    if (n && ks && !n->brt) { g_img_bytes -= n->bytes; img_destroy(n); t.d.flags = im->d.flags; n = img_create(&t, &im->f, im->base); }   // (not both: as before)
    g_bwant = 0;
    if (!n) { rmk_failed(im); return 0; }
    if (!n->brt) { g_img_bytes -= n->bytes; img_destroy(n); im->no_brt = 1; return 0; }
    vka_barrier(cb);
    vka_img_barrier(cb, n->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c[16]; uint32_t nc = 0;
    for (uint32_t lv = 0; lv < im->levels; lv++) {
        VkImageSubresourceLayers sr = {im->aspect, lv, 0, im->layers};
        c[nc++] = (VkImageCopy){sr, {0, 0, 0}, sr, {0, 0, 0}, {im->w >> lv ? im->w >> lv : 1, im->h >> lv ? im->h >> lv : 1, 1}};
    }
    vk.vkCmdCopyImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, n->img, VK_IMAGE_LAYOUT_GENERAL, nc, c);
    vka_barrier(cb);
    VkImage oi = im->img; vka_imem od = im->m; void *ov = im->views; uint64_t ob = im->bytes;
    im->img = n->img; im->m = n->m; im->views = NULL; bviews_drop(im); im->bfused = n->bfused; im->brt = n->brt; im->bmode = n->bmode; im->vepoch++; im->usage = n->usage; im->bytes = n->bytes; im->alt = n->alt; im->any_fmt = n->any_fmt; im->nx = n->nx; memcpy(im->xfmt, n->xfmt, sizeof im->xfmt);
    slots_move(im, n); n->img = oi; n->m = od; n->views = ov; n->bytes = ob; g_img_bytes -= ob; n->ufence = im->ufence; remake_note(im, "block attachment use");
    img_after(vka_fence_last() + 1, n);   // (after the submission being recorded, which copies from it)
    tgen_bump(im->uid, 0);
    const int named = (int)ids_mark(im);
    static _Atomic int k; if (atomic_fetch_add(&k, 1) < 32)
        VLOG("DM_VK_BLOCK_RT: texture serial %llu %ux%u levels %u layers %u format %#x (VkFormat %d) drawn into by its blocks: remade for block attachment views (content copied, %d texture IDs rewritten)",
             (unsigned long long)im->serial, im->w, im->h, im->levels, im->layers, im->d.format, im->f.vk, named);
    return 1;
}
VkImageView vka_tex_block_att(vka_img *im, const vka_fmt *f, uint32_t lv, uint32_t ly, VkCommandBuffer cb) {
    if (!im || !vka_img_blk(im, f) || lv >= im->levels || ly >= im->layers || !VKA_ENV("DM_VK_BLOCK_RT", 1)) return VK_NULL_HANDLE;
    if (!im->brt) vka_par_quiesce("a BC render target");   // (DM_VK_IMG_PIN: before the image is swapped; g_tmu is not held here)
    TMU_LOCK();
    if (!img_block_rt(im, cb)) {
        pthread_mutex_unlock(&g_tmu);
        VRED_ONCE("DM_VK_BLOCK_RT: texture serial %llu %ux%u format %#x: no image for block attachment views (refused at this shape, sparse, 3D, held, or no memory): not drawn into", (unsigned long long)im->serial, im->w, im->h, im->d.format);
        return VK_NULL_HANDLE; }
    const VkComponentMapping id = {0};
    // Only a view made here is taken (view_ent.att). An RGB9E5 image made for this takes sampled views of the other 32-bit formats too (any_fmt), made without attachment use
    // (vka_view), and RADV gives a view a colour surface only with that use: such a view as the attachment, and the pass's draws went nowhere. An adventure game (run 382):
    // white noise in place of the world from 1,473 s, when a 1920x1080 RGB9E5 image was first made for this, to the end of the run (the line below says whether it was
    // this). The view is in the format of the pass's pipelines (f->view: an sRGB target's encodes)
    int other = 0; VkImageView have = VK_NULL_HANDLE;
    for (view_ent *v = VIEWS(im); v && !have; v = v->next)
        if (v->f == f->view && v->t == VK_IMAGE_VIEW_TYPE_2D && v->l0 == lv && v->nl == 1 && v->a0 == ly && v->na == 1) { if (v->att) have = v->v; else other = 1; }
    static uint64_t oser; static int on;   // (under g_tmu)
    if (other && im->serial != oser && on < 16) { oser = im->serial; on++;
        VLOG("DM_VK_BLOCK_RT: texture serial %llu %ux%u (VkFormat %d) drawn into as VkFormat %d: a view for sampling in that format came first in its list and was passed over (it was taken as the target before, and the draws were lost)",
             (unsigned long long)im->serial, im->w, im->h, im->f.vk, f->view); }
    if (have) { pthread_mutex_unlock(&g_tmu); return have; }
    // (in the image's list of views, so it goes with them)
    VkImageViewUsageCreateInfo vu = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
    VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &vu, .image = im->img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = f->view, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 1, ly, 1}};
    VkImageView view = VK_NULL_HANDLE; const VkResult r = vk.vkCreateImageView(V.dev, &ci, NULL, &view);
    view_ent *v = r ? NULL : malloc(sizeof *v);
    if (r) VRED_ONCE("DM_VK_BLOCK_RT: block attachment view of serial %llu, VkFormat %d as %d, level %u layer %u: %d", (unsigned long long)im->serial, im->f.vk, f->view, lv, ly, r);
    else if (!v) { vk.vkDestroyImageView(V.dev, view, NULL); view = VK_NULL_HANDLE; }
    else { *v = (view_ent){VIEWS(im), view, f->view, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, lv, 1, ly, 1, id, 1}; VIEWS(im) = v; }
    pthread_mutex_unlock(&g_tmu);
    return view;
}

// EglantinePS5 (DM_VK_VIEW_REMAKE, live, default 1; 0: as before): an image asked for a view in a format its list does not have (and of its texel size: vl_pair_ok) is made
// again with that format in its list, its content copied, and swapped in place as img_storage_upgrade does; its old views, the memo entries and the pool slots that hold
// them go with the old image. Before, such a view was made in the image's own format for the rest of the run ([RED] at its second time), right only from the next run on.
// Where it is asked: before a target's view at a pass's beginning, before a clear, before the draw or dispatch that binds the texture (vka_tex_id_pending ends the pass
// first), before a pool slot is written. Where it cannot be done (a pass is open, a DM_VK_PAR worker records, the present or a capture holds the image, no memory) the
// view is in its own format as before and the image is queued: vka_tex_prepare makes it again at the start of the next submission that can (refmt_pass). Never: a sparse
// image, a driver that refuses the list, or one made again 8 times ([RED]). The remade image has a format list, so it loses its compression, as the learned pair would
// have it in the next run
static int refmt_on(void) { return VKA_ENV("DM_VK_VIEW_REMAKE", 1) != 0; }
static int refmt_pair(const vka_img *im, VkFormat v) { return im->f.kind <= 2 && !compressed(&im->f) && !im->f.fx && vl_pair_ok(im->f.vk, v); }
static int refmt_want(vka_img *im, VkFormat v) {   // v among the formats im is to be made again with; 0: not to be
    if (img_lists(im, v)) return 1;
    if (im->no_refmt || !refmt_pair(im, v)) return 0;
    for (int k = 0; k < im->fwant; k++) if (im->fwf[k] == v) return 1;
    if (im->fwant == 4) { im->no_refmt = 1; g_rfn[3]++; return 0; }
    im->fwf[im->fwant++] = v; return 1;
}
static int refmt_missing(const vka_img *im) { for (int k = 0; k < im->fwant; k++) if (!img_lists(im, im->fwf[k])) return 1; return 0; }
static int refmt_queue(vka_img *im, VkFormat fmt) {   // caller holds g_tmu; 1 = im is queued for fmt
    if (!refmt_on() || !refmt_want(im, fmt)) return 0;
    g_rfn[2]++; g_rfq = 1; return 1;
}
// f, the format a view of im is to be in: its list lacks it (view: the view's own format; f->vk too when that one is asked for: id_view)
static int refmt_need(const vka_img *im, const vka_fmt *f, int img) { return !img_lists(im, f->view) || ((img || f->kind != im->f.kind) && !img_lists(im, f->vk)); }
static int refmt_can(const vka_img *im) { return !im->no_refmt && !im->holds && im->inited && !im->tas && !im->ast && !(im->fw_ns && now_ns() < im->fw_ns); }
static void refmt_never(vka_img *im, const char *why) {
    im->no_refmt = 1; g_rfn[3]++;
    static _Atomic int k; if (atomic_fetch_add(&k, 1) < 32)
        VRED("DM_VK_VIEW_REMAKE: texture serial %llu %ux%u VkFormat %d asked for a view as VkFormat %d: not made again with it (%s): viewed in its own format", (unsigned long long)im->serial, im->w, im->h, im->f.vk, im->fwf[0], why);
}
static int img_refmt(vka_img *im, VkCommandBuffer cb, int late) {   // caller holds g_tmu; no pass open in cb, no worker recording. 1 = its list has what was asked
    if (!refmt_missing(im)) return 1;
    if (!cb || !refmt_can(im)) return 0;
    if (im->rs || im->vpool) { refmt_never(im, "a sparse texture"); return 0; }
    if (im->levels > 16) { refmt_never(im, "levels"); return 0; }
    pthread_mutex_lock(&g_vlmu); int learned = 0; for (int k = 0; k < im->fwant; k++) if (!img_lists(im, im->fwf[k])) learned |= vl_learn(im->f.vk, im->fwf[k], im->w, im->h); pthread_mutex_unlock(&g_vlmu);
    if (im->m.z && !img_own(im, cb)) { im->fw_ns = now_ns() + 100000000ull; return 0; }   // (zero-shared: memory of its own first, whose image has the pair just learned)
    if (!refmt_missing(im)) goto done;
    if (im->rfn >= 8) { refmt_never(im, "made again 8 times, each time without it since"); return 0; }
    tex_t t = {0}; t.serial = im->serial; t.mem = im->mem; t.d = im->d; t.L = im->L;
    if (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;
    g_xwant = im; g_bwant = im->brt; g_swant = im->scaled;
    vka_img *n = img_create(&t, &im->f, im->base);
    g_xwant = NULL; g_bwant = 0; g_swant = 0;
    if (!n) { im->fw_ns = now_ns() + 100000000ull; return 0; }   // (no memory: again in 100 ms)
    const char *why = NULL;
    for (int k = 0; k < im->fwant; k++) if (!img_lists(n, im->fwf[k])) why = "its list has no room, or DM_VK_UBWC=0";
    if (im->usage & ~n->usage) why = "the driver leaves a use out with the list";
    if (n->w != im->w || n->h != im->h || n->levels != im->levels || n->layers != im->layers || n->depth != im->depth) why = "another shape";
    if (why) { g_img_bytes -= n->bytes; img_destroy(n); refmt_never(im, why); return 0; }
    vka_barrier(cb);
    vka_img_barrier(cb, n->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c[16]; uint32_t nc = 0;
    for (uint32_t lv = 0; lv < im->levels; lv++) {
        VkImageSubresourceLayers sr = {im->aspect, lv, 0, im->layers};
        c[nc++] = (VkImageCopy){sr, {0, 0, 0}, sr, {0, 0, 0}, {im->w >> lv ? im->w >> lv : 1, im->h >> lv ? im->h >> lv : 1, im->depth >> lv ? im->depth >> lv : 1}};
    }
    vk.vkCmdCopyImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, n->img, VK_IMAGE_LAYOUT_GENERAL, nc, c);
    vka_barrier(cb);
    VkImage oi = im->img; vka_imem od = im->m; void *ov = im->views; uint64_t ob = im->bytes;
    im->img = n->img; im->m = n->m; im->views = NULL; bviews_drop(im); im->bfused = n->bfused; im->brt = n->brt; im->bmode = n->bmode; im->vepoch++; im->usage = n->usage; im->bytes = n->bytes; im->alt = n->alt; im->any_fmt = n->any_fmt; im->nx = n->nx; memcpy(im->xfmt, n->xfmt, sizeof im->xfmt);
    slots_move(im, n); n->img = oi; n->m = od; n->views = ov; n->bytes = ob; g_img_bytes -= ob; n->ufence = im->ufence; remake_note(im, "a view format its list did not have");
    img_after(vka_fence_last() + 1, n);   // (after the submission being recorded, which copies from it)
    tgen_bump(im->uid, 0); (void)ids_mark(im); im->rfn++;
done:
    im->fw_ns = 0; g_rfn[0]++; g_rfn[1] += late;
    {   // (one line for each format, asked format and size)
        static struct { VkFormat a, b; uint32_t w, h; } seen[64]; static int ns;
        for (int q = 0; q < im->fwant; q++) { int k = 0;
            while (k < ns && !(seen[k].a == im->f.vk && seen[k].b == im->fwf[q] && seen[k].w == im->w && seen[k].h == im->h)) k++;
            if (k < ns || ns == 64) continue;
            seen[ns].a = im->f.vk; seen[ns].b = im->fwf[q]; seen[ns].w = im->w; seen[ns++].h = im->h;
            VLOG("DM_VK_VIEW_REMAKE: texture serial %llu %ux%u (NVN %#x, VkFormat %d) asked for a view as VkFormat %d, which its format list did not have: made again with it, content copied, %s%s (%llu images so far)",
                 (unsigned long long)im->serial, im->w, im->h, im->d.format, im->f.vk, im->fwf[q], late ? "at a submission's start (views until then were in its own format)" : "before the view was used",
                 learned ? "; the pair is learned" : "", (unsigned long long)g_rfn[0]); }
    }
    return 1;
}
void vka_tex_refmt(vka_img *im, const vka_fmt *f, VkCommandBuffer cb) {   // g_tmu is not held; cb NULL: only queued
    if (f->view == im->f.vk && f->vk == im->f.vk) return;   // (nearly every target)
    if (!refmt_on() || im->no_refmt) return;
    TMU_LOCK();
    const int need = refmt_need(im, f, 1) && refmt_want(im, f->vk) && refmt_want(im, f->view);
    const int now = need && cb && cb == vka_rp_cb() && !vka_t_par_worker && !vka_rp_is_open() && refmt_can(im);
    if (need && !now) g_rfq = 1;
    pthread_mutex_unlock(&g_tmu);
    if (!now) return;
    vka_par_quiesce("a view format its list did not have");   // (DM_VK_IMG_PIN: the workers' queued segments first)
    TMU_LOCK(); if (!img_refmt(im, cb, 0) && !im->no_refmt) g_rfq = 1; pthread_mutex_unlock(&g_tmu);
}
static void refmt_pass(VkCommandBuffer cb) {   // vka_tex_prepare: the images queued (no lock held; no pass is open at a submission's start)
    static uint64_t next;
    if (!g_rfq || !cb || vka_t_par_worker || vka_rp_is_open() || now_ns() < next) return;
    vka_par_quiesce("view formats their lists did not have");
    TMU_LOCK(); g_rfq = 0;
    for (int i = 0; i < g_nlive; i++) {
        vka_img *im = g_live[i]; if (!im->fwant || im->no_refmt || !refmt_missing(im)) continue;
        const int was = g_nlive; im->refs++;   // (the eviction may let go of images while the new one is made: not of this one)
        if (!img_refmt(im, cb, 1) && !im->no_refmt) g_rfq = 1;
        unref_locked(im); if (g_nlive != was) g_rfq = 1;   // (the list moved: looked through again)
    }
    next = g_rfq ? now_ns() + 5000000ull : 0;   // (held, or no memory: looked for again in 5 ms)
    pthread_mutex_unlock(&g_tmu);
}
// The image of texture ID e's texture would be made again for the view e asks for, now: its draw ends its pass first, as for an image not made yet (caller holds g_tmu)
static int refmt_id(const treg_ent *e, const vka_img *im) {
    const int vf = e->has_v && e->v.set_format ? e->v.format : e->t.d.format;
    if ((vf == im->d.format && !e->img) || im->no_refmt || vka_t_par_worker) return 0;
    vka_fmt f; if (!vka_fmt_of(vf, &f) || f.kind > 2 || !refmt_need(im, &f, e->img)) return 0;
    return refmt_on() && refmt_can(im) && refmt_pair(im, img_lists(im, f.view) ? f.vk : f.view);
}

// Lichii: a scaled image made at its texture's own size again, as Lichii's texture cache scales an image down, for what the render scale cannot follow:
// texels the CPU sees or gives (buffer copies, uploads), shader images (stores and loads address texels: recompiled shaders scale only texture fetches), and a pass whose
// other targets are not scaled. Its content is blitted into the new image (filtered for colour formats that filter), which is swapped in place as img_storage_upgrade does
// (every serial and view that shares it follows); it is not scaled again. Caller holds g_tmu; no render pass open in cb (the replay's: the blit is in replay order)
static uint64_t g_unscaled;
static int img_unscale(vka_img *im, VkCommandBuffer cb, const char *why) {
    if (!im->scaled) return 1;
    if (!cb || im->holds) return 0;
    tex_t t = {0}; t.serial = im->serial; t.mem = (uint8_t *)im->mem; t.d = im->d; t.L = im->L;
    if (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;
    vka_img *n = img_create(&t, &im->f, im->base);   // (g_swant is 0: the texture's own size)
    if (!n) return 0;
    vka_barrier(cb);
    vka_img_barrier(cb, n->img, n->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkFormatProperties fp; vk.vkGetPhysicalDeviceFormatProperties(V.pd, im->f.vk, &fp);
    VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    VkFilter fl = im->f.kind == 0 && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    for (uint32_t lv = 0; lv < im->levels && im->inited; lv++) {
        VkImageSubresourceLayers sr = {im->aspect, lv, 0, im->layers};
        int32_t sw = (int32_t)(im->w >> lv ? im->w >> lv : 1), sh = (int32_t)(im->h >> lv ? im->h >> lv : 1), dw = (int32_t)(n->w >> lv ? n->w >> lv : 1), dh = (int32_t)(n->h >> lv ? n->h >> lv : 1);
        if ((fp.optimalTilingFeatures & blit) == blit) {
            VkImageBlit b = {sr, {{0, 0, 0}, {sw, sh, 1}}, sr, {{0, 0, 0}, {dw, dh, 1}}};
            vk.vkCmdBlitImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, n->img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, fl);
        } else {   // no blits of this format: the texels the two sizes share, unscaled
            VRED_ONCE("render scale: VkFormat %d cannot be blitted: an image of it made at its own size again keeps only its top-left texels", im->f.vk);
            VkImageCopy c = {sr, {0, 0, 0}, sr, {0, 0, 0}, {(uint32_t)(sw < dw ? sw : dw), (uint32_t)(sh < dh ? sh : dh), 1}};
            vk.vkCmdCopyImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, n->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        }
    }
    vka_barrier(cb);
    VkImage oi = im->img; vka_imem om = im->m; void *ov = im->views; uint64_t ob = im->bytes; uint32_t ow = im->w, oh = im->h;
    im->img = n->img; im->m = n->m; im->views = NULL; bviews_drop(im); im->bfused = n->bfused; im->brt = n->brt; im->bmode = n->bmode; im->vepoch++; im->usage = n->usage; im->bytes = n->bytes; im->alt = n->alt; im->any_fmt = n->any_fmt; im->nx = n->nx; memcpy(im->xfmt, n->xfmt, sizeof im->xfmt);
    im->w = n->w; im->h = n->h; im->scaled = 0;
    slots_move(im, n); n->img = oi; n->m = om; n->views = ov; n->bytes = ob; g_img_bytes -= ob; n->ufence = im->ufence; remake_note(im, "unscaled");   // (EglantinePS5: DM_VK_IMG_CHECK)
    img_after(vka_fence_last() + 1, n);   // (after the submission being recorded, which may hold commands that read it)
    tgen_bump(im->uid, 0);
    unsigned nid = redirty_ids(im);
    if (g_unscaled++ < 16) VLOG("render scale: texture serial %llu %ux%u layers %u format %#x flags %#x made at its own size again (%ux%u before) for %s (frame %llu, %u texture IDs written again)",
                                (unsigned long long)im->serial, im->w, im->h, im->layers, im->d.format, im->d.flags, ow, oh, why, (unsigned long long)vka_frame(), nid);
    return 1;
}
int vka_tex_unscale(vka_img *im, VkCommandBuffer cb, const char *why) {
    if (!im || !im->scaled) return 1;   // (scaled changes on the recording thread only)
    vka_par_quiesce(why);   // (EglantinePS5, DM_VK_IMG_PIN: the workers' queued segments first, vka_exec.c)
    TMU_LOCK(); int r = img_unscale(im, cb, why); pthread_mutex_unlock(&g_tmu);
    return r;
}
// EglantinePS5 (DM_VK_PAR_RT, vka_exec.c par_run): a target whose pass a DM_VK_PAR worker's draw instance may begin by itself, beside the replay thread walking ahead.
// vka_draw.c rp_begin then only looks its image up (vka_tex_get: no image made, no first content), finds memory of its own (vka_tex_own: no img_own swap), the GPU's
// writes already noted (vka_img_written: no first write, no write-back of a linear target, no re-upload of a tracked image the replay could record after it). The
// replay thread, as it scans a run: 0 = not ready (no image made yet: the first pass over it stays the replay's), 1 = no image (none can be: rp_begin skips it),
// 2 = ready, 3 = ready and at the render scale (the caller wants all of a pass's scaled or none: no unscale, rp_scale_targets). A ready target stays so until
// vka_tex_map_gen moves (g_tgen: every mapping dropped, image remade or let go: an unscale, img_own, a storage upgrade)
uint32_t vka_tex_map_gen(void) { return atomic_load_explicit(&g_tgen, memory_order_acquire); }
int vka_tex_rt_state(const tex_t *t) {
    if (!t || !t->serial) return 1;   // (vka_tex_get: no image)
    if (!vka_ok()) return 0;
    TMU_LOCK();
    const smap_ent *e = map_get(t->serial); const vka_img *im = e ? e->im : NULL;
    const int r = !e ? 0 : !im ? 1 : im->m.z || !im->gpu_owned || ((im->f.bw > 1 || vka_img_e5(im)) && !im->brt) || (im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) ? 0 : im->scaled ? 3 : 2;
    pthread_mutex_unlock(&g_tmu);
    return r;
}

// A texture whose pool was finalized since it was registered (or is another pool now, initialized at the same address) is not made or read: the game may have unmapped its
// storage and the pool object (a racing game on the phone, m22 / m23). Its ID gets the null view: sampling a texture of a finalized pool is undefined in NVN, and an ID
// registered again is dirty again. pgen 0: its pool was not live at the registration (registered before the pool's Initialize, or after its Finalize): not dead by this
// test, but storage_mode makes it zero texels while the pool is not live. The caller holds nvn_pool_use from this check until the image is made and uploaded
static int treg_dead(int id, const treg_ent *e) {
    int dead = e->t.pool && e->pgen && nvn_pool_live(e->t.pool, NULL, NULL) != e->pgen;
    if (dead) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOG("texture ID %d (serial %llu, storage %p): its pool %p was finalized after the registration: null view", id, (unsigned long long)e->t.serial, (void *)e->t.mem, (const void *)e->t.pool); }
    return dead;
}
static void write_tex(int id, VkCommandBuffer cb, VkWriteDescriptorSet *w, VkDescriptorImageInfo *ii, int make) {   // caller holds g_tmu; it is let go while the image is made
    treg_ent ent = g_treg[id], *e = &ent;
    if ((e->rel == 2 || e->rel == 4) && !e->img && !map_get(e->t.serial)) {   // (EglantinePS5, DM_VK_REL_IDS: its texture was finalized and its image held zeros, or went for good: not made again)
        *ii = (VkDescriptorImageInfo){VK_NULL_HANDLE, g_null_view, VK_IMAGE_LAYOUT_GENERAL};
        *w = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = 0, .dstArrayElement = (uint32_t)id, .descriptorCount = 1,
                                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii};
        return;
    }
    if (!make && !map_get(e->t.serial)) {   // (no image yet: made at its first use)
        if (!g_tlflag || !g_tlflag[id]) { dirty(&g_tlazy, &g_ntl, &g_tlcap, &g_tlflag, 1 << 20, id); g_tl_pending++; g_tl_deferred++; }
        *ii = (VkDescriptorImageInfo){VK_NULL_HANDLE, g_null_view, VK_IMAGE_LAYOUT_GENERAL};
        *w = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = e->img ? NVN_DIRECT_POOL_IMAGE_BINDING : 0, .dstArrayElement = (uint32_t)id, .descriptorCount = 1,
                                    .descriptorType = e->img ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii};
        return;
    }
    if (e->img && VKA_ENV("DM_VK_IMG_UPGRADE", 1) && img_flag_wanted(e->t.d.format)) e->t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // an image registration is image intent (nvn_mtl.m image_prepare), with or without the texture's IMAGE flag
    pthread_mutex_unlock(&g_tmu);
    nvn_pool_use(1);
    g_first_sampled = !e->img;   // (a texture ID in the sampled table: a first use here is a sample, nvn2_sampled_content)
    t_adef_samp = !e->img;       // (EglantinePS5, DM_VK_ASTC_ASYNC: read through view_of's views only)
    t_rel_make = e->rel != 0 && e->rel != 4 && !e->img; t_rel_id = id;   // (EglantinePS5, DM_VK_REL_IDS: park_wake; DM_VK_REL_IDS_NOZERO)
    t_uj_ok = t_uj_own;          // (EglantinePS5, DM_VK_UPLOAD_DEFER)
    vka_img *im = treg_dead(id, e) ? NULL : vka_tex_get(&e->t, cb);
    t_uj_ok = 0;
    t_rel_make = 0;
    t_adef_samp = 0;
    g_first_sampled = 0;
    nvn_pool_use(0);
    // (img_storage_upgrade runs without nvn_pool_use: it copies image to image and never reads the storage)
    if (im && e->img && (im->m.z || !(im->usage & VK_IMAGE_USAGE_STORAGE_BIT))) vka_par_quiesce("a shader image");   // (EglantinePS5, DM_VK_IMG_PIN: g_tmu is not held here)
    if (im && e->img && im->scaled) vka_tex_unscale(im, cb, "a shader image");
    if (im && e->img && im->m.z) { TMU_LOCK(); img_own(im, cb); pthread_mutex_unlock(&g_tmu); }   // (shaders write it: memory of its own first)
    if (im && e->img && !(im->usage & VK_IMAGE_USAGE_STORAGE_BIT)) { TMU_LOCK(); img_storage_upgrade(im, cb); pthread_mutex_unlock(&g_tmu); }
    if (im && !vka_t_par_worker) {   // (EglantinePS5, DM_VK_VIEW_REMAKE: before the slot's view)
        TMU_LOCK(); const int rf = refmt_id(e, im); pthread_mutex_unlock(&g_tmu); vka_fmt rff;
        if (rf && vka_fmt_of(e->has_v && e->v.set_format ? e->v.format : e->t.d.format, &rff)) vka_tex_refmt(im, &rff, cb); }
    VkImageView view = im && (!e->img || (im->usage & VK_IMAGE_USAGE_STORAGE_BIT)) ? view_of(&g_fb0, e, im, -1, e->img, NULL) : VK_NULL_HANDLE;   // (a shader image without storage use: unbound)
    if (!view) view = g_null_view;
    TMU_LOCK();
    if (im && e->rel == 4 && id < g_ntreg && g_treg[id].t.serial == e->t.serial && g_treg[id].rel == 4) g_treg[id].rel = 0;   // (EglantinePS5, DM_VK_ZERO_PARK: its texture has an image again)
    if (im && e->rel && e->rel != 4 && !e->img) {   // (EglantinePS5, DM_VK_REL_IDS, above tex_release_locked: an image made for an ID whose texture the game finalized)
        smap_ent *me = map_get(e->t.serial);
        if (me && me->im == im) {
            const int alone = (int)im->refs - (int)im->holds <= 1;
            const int zeros = (im->m.z || (im->inited && im->mode == ST_ZERO)) && !im->from_mem && !im->gpu_owned && !im->tas && !im->ast && !im->wb_pending;
            if (!alone) {   // (another texture's image: the slot's view of it, no reference of this serial's; null again when that image goes, park_pass)
                map_del(e->t.serial); unref_locked(im); g_relid[2]++;
                if (id < g_ntreg && g_treg[id].t.serial == e->t.serial) park_id(id, 3);
            }
            else if (zeros && !im->holds) {
                map_del(e->t.serial); unref_locked(im); view = g_null_view; g_relid[1]++;
                if (id < g_ntreg && g_treg[id].t.serial == e->t.serial) park_id(id, 2);
            } else if (!im->orphan) { im->orphan = 1; g_relid[3]++; }
        }
    }
    if (view && im) slot_show(id, e->img, im);   // (EglantinePS5, DM_VK_SLOT_NULL)
    if (im && e->img) { pthread_mutex_unlock(&g_tmu); vka_img_written(im); TMU_LOCK(); }   // an image registration: shaders write it (vka_tex_id_view)
    *ii = (VkDescriptorImageInfo){VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    *w = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = e->img ? NVN_DIRECT_POOL_IMAGE_BINDING : 0, .dstArrayElement = (uint32_t)id, .descriptorCount = 1,
                                .descriptorType = e->img ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii};
}

