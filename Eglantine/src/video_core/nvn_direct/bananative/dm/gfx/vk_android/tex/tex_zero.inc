// tex_zero.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// Images without content of their own yet: those that share one zeroed allocation, and what happens at an image's first use.
// Owns: memory given to a zero-shared image at its first write (img_own, zkeep_own); the first content (img_first_use: cleared,
//   uploaded once or followed, by storage_mode); the watch on storage that is filled after its upload unseen (g_lw, lw_pass);
//   the diagnostic of large images (DM_VK_BIGIMG_MB).
// Lock: g_tmu; img_first_use also needs nvn_pool_use(1), taken before it.
// Threads: the replay thread and the recording workers. lw_pass only on the replay thread, from vka_tex_prepare.
// Entry points: vka_tex_own (before a pass, clear or copy writes an image), vka_tex_rs_sync, img_first_use, big_note.
// Take care: img_own swaps the VkImage inside the vka_img; whoever kept the old handle has the wrong one.

// ---------- Large images (diagnostic, DM_VK_BIGIMG_MB) ----------
// For each image of at least DM_VK_BIGIMG_MB (default 64; memrun-style runs set 16): its first GPU write (vka_img_written_at: frame and site), the draws that bound it for sampling
// (id_view), and the other textures found over its storage (a texture of the same storage and shape shares the image, same_shape; one of another shape or format gets an image
// of its own, so content drawn through one is not in the other). The ctl stats add the largest ones the GPU has not written (vka_tex_big_stats). Caller holds g_tmu
static uint64_t big_min(void) { double mb = VKA_ENVF("DM_VK_BIGIMG_MB", 64.0); return mb > 0 ? (uint64_t)(mb * 1048576.0) : UINT64_MAX; }
static int ranges_meet(const uint8_t *a, uint64_t an, const uint8_t *b, uint64_t bn) { return a && b && a < b + bn && b < a + an; }
static void ovl_add(vka_img *big, uint64_t serial) { if (big->novl < 4) big->ovl[big->novl] = serial; big->novl++; }
static void big_note(vka_img *im, const tex_t *t) {   // a new image of texture t
    uint64_t mn = big_min(); static _Atomic int nl;
    if (!t->mem || mn == UINT64_MAX) return;
    for (int i = 0; i < g_nbig; i++) { vka_img *b = g_big[i];
        if (b == im || !ranges_meet(b->mem, b->L.size, t->mem, t->L.size)) continue;
        ovl_add(b, t->serial);
        if (atomic_fetch_add(&nl, 1) < 32) VLOG("large image serial %llu (%ux%u format %#x, storage %p+%#llx): texture serial %llu %ux%ux%u layers %u format %#x flags %#x target %d over its storage (%p+%#llx), an image of its own%s",
            (unsigned long long)b->serial, b->w, b->h, b->d.format, (const void *)b->mem, (unsigned long long)b->L.size, (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->L.layers,
            t->d.format, t->d.flags, t->d.target, (const void *)t->mem, (unsigned long long)t->L.size, im->m.z ? " (zero-shared)" : ""); }
    if (im->m.size < mn) return;
    for (int i = 0; i < g_nlive; i++) { vka_img *o = g_live[i];
        if (o == im || !ranges_meet(o->mem, o->L.size, t->mem, t->L.size)) continue;
        ovl_add(im, o->serial);
        if (atomic_fetch_add(&nl, 1) < 32) VLOG("large image serial %llu (%ux%u format %#x, storage %p+%#llx): made over the storage of texture serial %llu %ux%u format %#x flags %#x (%p+%#llx, %s)",
            (unsigned long long)im->serial, im->w, im->h, im->d.format, (const void *)t->mem, (unsigned long long)t->L.size, (unsigned long long)o->serial, o->w, o->h, o->d.format, o->d.flags,
            (const void *)o->mem, (unsigned long long)o->L.size, o->gpu_owned ? "GPU-written" : "not GPU-written"); }
    if (g_nbig < 64) g_big[g_nbig++] = im;
}
static void big_share(vka_img *im, const tex_t *t) {   // texture t shares im (same storage and shape)
    if (im->m.size < big_min() || t->serial == im->serial) return;
    ovl_add(im, t->serial);
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VLOG("large image serial %llu (%ux%u format %#x): texture serial %llu (format %#x) of the same storage and shape shares it", (unsigned long long)im->serial,
                                                                  im->w, im->h, im->d.format, (unsigned long long)t->serial, t->d.format);
}
void vka_tex_big_stats(char *b, size_t n) {
    uint64_t mn = big_min(); if (n) b[0] = 0;
    if (mn == UINT64_MAX || !n) return;
    TMU_LOCK();
    vka_img *top[8]; int nt = 0, all = 0;
    for (int i = 0; i < g_nlive; i++) { vka_img *im = g_live[i];
        if (im->gpu_owned || im->mode != ST_ZERO || im->from_mem || im->m.size < mn) continue;
        all++;
        int k = nt < 8 ? nt++ : 8; if (k == 8) { if (im->m.size <= top[7]->m.size) continue; k = 7; }
        while (k > 0 && top[k - 1]->m.size < im->m.size) { top[k] = top[k - 1]; k--; }
        top[k] = im; }
    size_t l = (size_t)snprintf(b, n, "large images the GPU has not written: %d", all);
    for (int i = 0; i < nt && l < n; i++) { vka_img *im = top[i];
        l += (size_t)snprintf(b + l, n - l, "; serial %llu %ux%u format %#x %.0f MiB%s, sampled by %u draws, %d refs, %u other textures over its storage", (unsigned long long)im->serial, im->w, im->h, im->d.format,
                              im->m.size / 1048576.0, im->m.z ? " zero-shared" : "", im->nsamp, im->refs, im->novl);
        for (uint32_t k = 0; k < im->novl && k < 4 && l < n; k++) { smap_ent *e = map_get(im->ovl[k]);
            l += (size_t)snprintf(b + l, n - l, "%s%llu%s", k ? " " : " (", (unsigned long long)im->ovl[k], !e || !e->im ? "?" : e->im == im ? "=" : e->im->gpu_owned ? "W" : "-"); }
        if (im->novl && l < n) l += (size_t)snprintf(b + l, n - l, ")"); }
    pthread_mutex_unlock(&g_tmu);
}

// ---------- Zero-shared images ----------
// A large image whose content is the GPU's (ST_ZERO: render targets, copy destinations, shader images) holds zeros until the GPU first writes it, and many engines make such
// targets long before they draw into them, or never: a racing game's version 1.8.0 keeps four 16384² R8 terrain targets (341 MiB each, flags SPARSE | COMPRESSIBLE, no sparse
// residency for 8-bit formats on the Adreno 840) and about 300 MB of other cleared images that its scene never writes. On the original console such a texture costs only its pool
// storage. So a new image of at least DM_VK_ZSHARE_MB (default 4; NVN storage bytes) that is dense, single-sampled, not 3D, not block-compressed, not linear and not a display
// texture, made with ST_ZERO content, is created with VK_IMAGE_CREATE_ALIAS_BIT and bound at offset 0 of one zeroed allocation per identical create info (vka_imgmem.c
// vka_imem_bind_zero; Vulkan's "Memory Aliasing": images of identical create info with ALIAS_BIT bound at the same offset read the memory alike). Each image's first use clears
// it to zero behind a full barrier as before (zeros onto zeros, which also sets that image's layout and the driver's compression metadata). Before its first write (vka_tex_own:
// an attachment at render-pass begin, a clear, a copy or blit destination, a buffer-to-image copy, a shader image, a CPU re-upload) it gets memory of its own (img_own): a new
// image of the same texture, cleared to zero in the upload batch (nothing recorded before reads it), swapped in place as img_storage_upgrade does (every serial and view that
// shares it follows; the recording memo and the texture IDs that name it are made again), the old one destroyed after the submission, or once its holders let it go.
// A write that comes without it is logged [RED] (vka_img_written_at). DM_VK_ZSHARE=0 (live: images made from then on): every image has memory of its own, as before
static uint64_t g_zown;
// EglantinePS5 (DM_VK_REMAKE_WAIT_MS, live, default 0: off, as before; headless/main.cpp sets 30 for an adventure game): an image to be made again (memory of its own, storage use,
// block attachment use) that got no memory was tried again at each draw and pass that names it, each try with the eviction's walks and a recovery: ~1.5 ms, and
// 18,600 of run 376's 27,503 refusals came within 60 ms of the same texture's last. It waits that long before the next try; until then the answer is the refusal's
static int rmk_wait(const vka_img *im) { return im->rmk_ns && VKA_ENV("DM_VK_REMAKE_WAIT_MS", 0) > 0 && now_ns() < im->rmk_ns; }
static void rmk_failed(vka_img *im) { const int ms = VKA_ENV("DM_VK_REMAKE_WAIT_MS", 0); im->rmk_ns = ms > 0 ? now_ns() + (uint64_t)ms * 1000000ull : 0; }
// EglantinePS5 (DM_VK_ZERO_KEEP, live, default 1; 0: as before): a zero-shared image that was refused memory of its own and is the only one on its zeroed allocation keeps
// that one: nobody else sees its writes, so it needs no other. Before, it was asked for again at each clear and pass. A sports game (run 380,
// 215.8-228.3 s) asked 2,022 times for a 2048x2048x3 shadow map (49 MiB), six to nine times a frame, each with the eviction's walks (~2 ms) and, while guest memory could
// still be packed, a recovery (~8 ms): ~100 of a frame's 105 ms, with that image alone on its 49 MiB. While the pool is under its floor the allocation stays in the table
// (a new image of the same create info finds memory there, as before; the image then asks for its own again); once it is not, it becomes the image's own, content kept.
// Nothing changes for an image that was never refused. One line every 10 s at most
static uint64_t g_zkeep[3];   // (under g_tmu) images kept so, tries left out, allocations made their image's own
static int zkeep_own(vka_img *im) {   // caller holds g_tmu; 1: im's allocation is its own now, 0: it stays shared for now, -1: im is not such an image (any more)
    static uint64_t at;
    if (!im->zkeep) return -1;
    if (!VKA_ENV("DM_VK_ZERO_KEEP", 1) || !vka_imem_zsole(&im->m)) { im->zkeep = 0; return -1; }
    const int own = !vka_pool_critical() && vka_imem_ztake(&im->m);
    if (own) { im->zkeep = 0; im->bytes = im->m.size; g_img_bytes += im->bytes; vka_imem_zowned(); g_zkeep[2]++; } else g_zkeep[1]++;
    const uint64_t t = now_ns();
    if (!at || t - at >= 10000000000ull) { at = t;
        VLOG("zero-shared images refused memory of their own, alone on their allocation: %llu stayed on it so far, %llu tries left out, %llu made their own since (now serial %llu %ux%u layers %u format %#x, %.1f MiB: DM_VK_ZERO_KEEP)",
             (unsigned long long)g_zkeep[0], (unsigned long long)g_zkeep[1], (unsigned long long)g_zkeep[2], (unsigned long long)im->serial, im->w, im->h, im->layers, im->d.format, im->m.size / 1048576.0); }
    return own;
}
static int img_own(vka_img *im, VkCommandBuffer cb) {   // caller holds g_tmu; 1 = im has memory of its own
    if (!im->m.z) return 1;
    { const int k = zkeep_own(im); if (k >= 0) return k; }   // (EglantinePS5, DM_VK_ZERO_KEEP)
    if (rmk_wait(im)) { VKA_FR(FR_NOMAKE, VKA_FR_SHAPE(im), 13); return 0; }
    tex_t t = {0}; t.serial = im->serial; t.mem = (uint8_t *)im->mem; t.d = im->d; t.L = im->L;
    if (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // (made with storage use, or upgraded to it)
    VkCommandBuffer ucb = !vka_scr_up && cb && (cb == vka_rp_cb() || vka_par_cb(cb)) && vka_up_on() ? vka_up_begin() : VK_NULL_HANDLE, rc = ucb ? ucb : cb;
    g_oomf = 0; g_swant = im->scaled;   // (the same size)
    vka_img *n = rc ? img_create(&t, &im->f, im->base) : NULL;   // (g_zwant is 0: memory of its own)
    g_swant = 0;
    if (!n) { if (ucb) vka_up_end();
        if (rc) rmk_failed(im);
        VKA_FR(FR_NOMAKE, VKA_FR_SHAPE(im), 15);
        if (rc && g_oomf && VKA_ENV("DM_VK_ZERO_KEEP", 1) && vka_imem_zsole(&im->m)) { im->zkeep = 1; g_zkeep[0]++; }   // (EglantinePS5: only for want of memory)
        static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VRED("zero-shared image serial %llu %ux%u format %#x: no memory of its own (%.0f MiB%s): its writes go to the memory it shares", (unsigned long long)im->serial,
                                                                      im->w, im->h, im->d.format, im->m.size / 1048576.0, rc ? "" : ", no command buffer");
        return 0; }
    vka_img_barrier(rc, n->img, n->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkImageSubresourceRange rg = {n->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (n->f.kind >= 3) { VkClearDepthStencilValue z = {0, 0}; vk.vkCmdClearDepthStencilImage(rc, n->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    else { VkClearColorValue z = {{0}}; vk.vkCmdClearColorImage(rc, n->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    vka_barrier(rc);
    if (ucb) vka_up_end();
    n->inited = 1;
    VkImage oi = im->img; vka_imem om = im->m; void *ov = im->views;
    im->img = n->img; im->m = n->m; im->views = NULL; bviews_drop(im); im->bfused = n->bfused; im->brt = n->brt; im->bmode = n->bmode; im->vepoch++; im->usage = n->usage; im->bytes = n->bytes; im->alt = n->alt; im->any_fmt = n->any_fmt; im->nx = n->nx; memcpy(im->xfmt, n->xfmt, sizeof im->xfmt);
    slots_move(im, n); n->img = oi; n->m = om; n->views = ov; n->bytes = 0; n->ufence = im->ufence; remake_note(im, "memory of its own");   // (EglantinePS5: DM_VK_IMG_CHECK)
    if (im->holds) { n->zold = im->zold; im->zold = n; }   // (a holder may read im->img unlocked: the old image stays until it lets go, vka_tex_drop)
    else img_after(vka_fence_last() + 1, n);   // (after the submission being recorded, which may hold commands that read it)
    tgen_bump(im->uid, 0);
    unsigned nid = redirty_ids(im);
    vka_imem_zowned();
    if (g_zown++ < 16) VLOG("zero-shared image serial %llu %ux%u layers %u format %#x: memory of its own at its first write (%.1f MiB, frame %llu, %u texture IDs written again)", (unsigned long long)im->serial,
                            im->w, im->h, im->layers, im->d.format, im->bytes / 1048576.0, (unsigned long long)vka_frame(), nid);
    return 1;
}
// EglantinePS5: before a copy into a sparse residency image, its tiles bound as the game's mappings are now (reup_written at once, not at its once-a-submission
// check): a copy into an unbound tile writes the driver's shared page behind every unbound tile (the PS5's driver has no strict non-resident reads), and a racing game's
// terrain then sampled that garbage (cyan noise over the screen)
static void reup_written(vka_img *im, VkCommandBuffer cb);   // (below)
void vka_tex_rs_sync(vka_img *im, VkCommandBuffer cb) {
    if (!im || !im->rs || !im->vpool || !im->mem) return;
    vka_par_quiesce("a sparse texture's levels");   // (EglantinePS5, DM_VK_IMG_PIN: reup_written may rebase the image in place, sparse_refresh; not under g_tmu / the pool)
    nvn_pool_use(1); TMU_LOCK();
    im->vcheck = 0; reup_written(im, cb);
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
}
void vka_tex_own(vka_img *im, VkCommandBuffer cb) {
    if (!im || !im->m.z) return;   // (m.z changes on the recording thread only)
    vka_par_quiesce("memory of its own");   // (EglantinePS5, DM_VK_IMG_PIN: the workers' queued segments first, vka_exec.c)
    if (!vka_up_on() && cb && cb == vka_rp_cb() && vka_rp_is_open()) vka_rp_end();   // (no upload batch: the clear goes into cb, outside a pass)
    TMU_LOCK(); img_own(im, cb); pthread_mutex_unlock(&g_tmu);
}
// EglantinePS5 (DM_VK_ZSHARE_GUARD, live, default 1; 0: written anyway, as before): the same before a clear or a copy, and whether im may be written.
// 0: it got no memory of its own and others read the zeros it shares. Written, its texels came up in all of them (coloured noise over the
// screen while a race loaded with the memory full). Left out, this one image stays zero
int vka_tex_own_w(vka_img *im, VkCommandBuffer cb) {
    vka_tex_own(im, cb);
    if (!im || !im->m.z || !VKA_ENV("DM_VK_ZSHARE_GUARD", 1) || vka_imem_zsole(&im->m)) return 1;
    static _Atomic unsigned n; const unsigned k = atomic_fetch_add(&n, 1) + 1;
    if (!(k & (k - 1))) VRED("zero-shared image serial %llu %ux%u format %#x: no memory of its own, a clear or copy into it left out (%u so far: DM_VK_ZSHARE_GUARD)", (unsigned long long)im->serial, im->w, im->h, im->d.format, k);
    return 0;
}

// The content a new image of t starts with (storage_mode), decided before the image is made (vka_tex_get: a zero-shared image is made only for ST_ZERO)
static _Thread_local int t_la;   // EglantinePS5 (DM_VK_TEX_POOL_AHEAD, pool_ahead below): this thread makes a texture before the pool's first reader
static const void *la_span(const tex_t *t);
static int first_mode(const tex_t *t, const vka_fmt *f, int cpu) {
    int samples = t->d.samples > 1 ? t->d.samples : 1, vpool = t->pool && pool_sparse(t->pool);
    uint64_t seen; uint8_t *c = samples == 1 && t->mem && !vpool ? gw_content(t->mem, t->L.size, &seen) : NULL;   // the content the mode's "holds data" checks look at
    int mode = samples == 1 ? storage_mode(t, c ? c : t->mem, f, cpu, g_first_sampled) : ST_ZERO;
    free(c);
    if (t_la && mode == ST_FILL && la_span(t)) mode = ST_TRACK;   // (EglantinePS5, DM_VK_TEX_POOL_AHEAD: made long before its first use, so it follows its storage until then and on)
    return mode;
}
// ---------- EglantinePS5: a texture whose storage was filled after its upload, unseen (DM_VK_LATE_WATCH, live, default 1; 0: off) ----------
// The map a racing game shows between races sometimes comes without its ground (run 403c, 281-285 s; right before race 1 in the same run): the page's own white backdrop
// shows, as with a ground texture that reads zeros. DM_VK_COMP_ZERO_TRACK (above, img_first_use) uploads a compressed texture again whose storage was still empty at its first
// use, but only where that use was a sample, no drawn image lies at the same address and a tracked pool holds it, and it said nothing where it did not; nor does anything notice
// a write the tracker missed (Core::Memory reports a host write before its bytes land). So whatever the reason: up to 16 places of the storage are kept with each upload, and
// where a quarter of them or more held zeros, or another texture's image over the same storage is taken over, they are looked at again 0.25, 1, 3, 8 and 20 s later. Other bytes
// than the image was made of, and no write seen by the tracker: said, and uploaded again. Still all empty at the third look though drawn with since: said too (then the game never
// filled it: its loader, not the replay). At most LW_STEP textures a submission, so a burst's cost is its uploads' few reads.
// DM_VK_LATE_TEST=<pixels> (default 0: off): makes the fault: compressed textures at least so wide get zeros at first and are not tracked, as if the storage had been empty
enum { LW_CAP = 8192, LW_STEP = 32 };
typedef struct { uint64_t serial, uid, at, born; uint8_t look, now; } lw_ent;
static lw_ent g_lw[LW_CAP]; static uint32_t g_lw0, g_lwn; static uint64_t g_lwc[5];   // (under g_tmu) a ring; looked at, uploaded again, left empty, not kept (full), by the test
static int g_lw_burst;   // (vka_tex_lazy_make) a burst of 500 textures or more: not looked at, its uploads' time is a freeze's
static int lw_on(void) { return !g_lw_burst && VKA_ENV("DM_VK_LATE_WATCH", 1) > 0; }
static uint64_t lw_sample(const uint8_t *mem, uint64_t n, int *spots, int *empty) {
    const int k = n >= (1u << 20) ? 16 : n >= 1024 ? 8 : 0; uint64_t h = 0xcbf29ce484222325ull; *spots = k; *empty = 0;
    for (int i = 0; i < k; i++) {
        uint64_t b[2]; g_read((uint8_t *)b, mem + (((n - 16) / (uint64_t)k * (uint64_t)i + n / (2 * (uint64_t)k)) & ~15ull), sizeof b);
        *empty += !(b[0] | b[1]); h = (h ^ b[0]) * 0x100000001b3ull; h = (h ^ b[1]) * 0x9E3779B97F4A7C15ull; h ^= h >> 29;
    }
    return h;
}
static void lw_note(vka_img *im, const tex_t *t) {   // before an upload reads the storage: a write in between is a difference later, never one missed
    im->lw_n = 0;
    if (__builtin_expect(im->la, 0) && t->mem && la_check()) im->la_sum = mem_hash_g(t->mem, t->L.size);   // (DM_VK_TEX_POOL_AHEAD_CHECK)
    if (!t->mem || im->vpool || im->rs || im->native || t->L.size < 1024 || !lw_on()) return;
    int n, e; im->lw_sum = lw_sample(t->mem, t->L.size, &n, &e); im->lw_n = (uint8_t)n; im->lw_empty = (uint8_t)e;
}
static void lw_add(const vka_img *im, uint64_t serial, int now) {
    if (!im->lw_n || im->gpu_owned || (!now && !im->la && im->lw_empty * 4 < im->lw_n)) return;   // (DM_VK_TEX_POOL_AHEAD: each one made ahead is looked at once more)
    if (g_lwn == LW_CAP) { g_lwc[3]++; return; }
    const uint64_t t = now_ns();
    g_lw[(g_lw0 + g_lwn++) % LW_CAP] = (lw_ent){serial, im->uid, now ? t : t + (im->la ? 2000000000ull : 250000000ull), t, 0, (uint8_t)now};
}
static int prep_defer(vka_img *im); static void upload_fill(vka_img *im, const tex_t *t, VkCommandBuffer cb);
static void lw_pass(VkCommandBuffer cb) {   // vka_tex_prepare, after the tracked images: caller holds g_tmu and nvn_pool_use
    if (!g_lwn) return;
    static const uint16_t gap[5] = {750, 2000, 5000, 12000, 0};   // ms to the next look
    const uint64_t now = now_ns(); const uint32_t n = g_lwn; int left = LW_STEP;
    for (uint32_t i = 0; i < n; i++) {   // (each entry taken out and, when it has looks left, put back behind: at most LW_CAP plain compares)
        lw_ent e = g_lw[g_lw0]; g_lw0 = (g_lw0 + 1) % LW_CAP; g_lwn--;
        if (e.at > now || !left) { g_lw[(g_lw0 + g_lwn++) % LW_CAP] = e; continue; }
        smap_ent *m = map_get(e.serial); vka_img *im = m ? m->im : NULL;
        if (!im || im->uid != e.uid || !im->lw_n || im->gpu_owned || !im->mem || img_pool_dead(im) || !lw_on()) continue;
        if (im->tas || im->ast) { e.at = now + 250000000ull; g_lw[(g_lw0 + g_lwn++) % LW_CAP] = e; continue; }   // (its content still to come)
        left--; g_lwc[0]++;
        int k, z; const uint64_t h = lw_sample(im->mem, im->L.size, &k, &z);
        if (h != im->lw_sum && !(im->track && nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp))) {   // (seen by the tracker: its own upload comes)
            if (prep_remakes(im) && prep_defer(im)) { g_lw[(g_lw0 + g_lwn++) % LW_CAP] = e; continue; }
            const uint64_t c = ++g_lwc[1];
            if (c <= 32 || !(c & (c - 1))) VRED("late texture: serial %llu %ux%u format %#x flags %#x: its storage holds other bytes than its image was made of, and no write to it was seen: uploaded again (%.2f s after; %s; %s; empty places %d of %d then, %d now; %llu so far: DM_VK_LATE_WATCH)",
                (unsigned long long)e.serial, im->d.width, im->d.height, im->d.format, im->d.flags, (double)(now - e.born) / 1e9, e.now ? "another texture's image over the same storage" : "its first content", im->track ? "tracked" : "not tracked", im->lw_empty, k, z, (unsigned long long)c);
            tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
            if (im->track) upload_tracked(im, &t, cb); else upload_fill(im, &t, cb);
        } else if (h == im->lw_sum && z == k && e.look == 2 && im->used + 240 > g_tick) {
            const uint64_t c = ++g_lwc[2];
            if (c <= 32 || !(c & (c - 1))) VLOG("late texture: serial %llu %ux%u format %#x flags %#x: drawn with, and its storage is still empty %.1f s after its first use: the game has not filled it (%s; %llu so far: DM_VK_LATE_WATCH)",
                (unsigned long long)e.serial, im->d.width, im->d.height, im->d.format, im->d.flags, (double)(now - e.born) / 1e9, im->track ? "tracked" : "not tracked", (unsigned long long)c);
        }
        if (e.look < 4 && im->lw_empty * 4 >= im->lw_n) { e.at = now + gap[e.look++] * 1000000ull; e.now = 0; g_lw[(g_lw0 + g_lwn++) % LW_CAP] = e; }
    }
}
static int lw_test(vka_img *im, const tex_t *t, VkCommandBuffer cb) {   // DM_VK_LATE_TEST: 1 = im was given zeros
    const int w = VKA_ENV("DM_VK_LATE_TEST", 0);
    if (w <= 0 || t->d.width < w || !compressed(&im->f) || !t->mem || im->vpool || im->rs) return 0;
    uint8_t *z = calloc(1, t->L.size); if (!z) return 0;
    astc_pre_drop(t);
    tex_t tz = *t; tz.mem = z; upload(im, &tz, cb); free(z);
    im->track = 0; im->mode = ST_FILL; im->from_mem = 1; im->lw_n = t->L.size >= (1u << 20) ? 16 : t->L.size >= 1024 ? 8 : 0; im->lw_sum = 0; im->lw_empty = im->lw_n;
    if (g_lwc[4]++ < 16) VLOG("late texture: serial %llu %ux%u format %#x given zeros at first (DM_VK_LATE_TEST)", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format);
    return 1;
}
// EglantinePS5 (DM_VK_UPLOAD_BAR_ONE, live, default 1; 0: as before): the full barrier after a new image's first content is left out when that content went into an
// upload batch (vka_dev.c "Upload batches"): the batch ends with a full barrier whose second scope covers every later submission, and nothing in the batch reads an
// image it gave its first content (each is new; a re-upload of a live image stays in the submission; the host's
// small ASTC levels are copied in at the batch's end anyway, after every such barrier). A burst of 776 new textures recorded
// 776 of them into its batches, each one a wait for the GPU to go idle and a cache flush there. Not for sparse images (tiles bound around their uploads), nor outside a batch
static void first_bar(const vka_img *im, VkCommandBuffer cb, int line) {
    if (!cb) return;
    if (VKA_ENV("DM_VK_UPLOAD_BAR_ONE", 1) && !im->rs && !im->vpool && vka_up_is(cb)) { nt_add(NT_BARLEFT, 1); return; }
    const uint64_t t0 = nt_t0();
    vka_barrier_at(cb, __FILE_NAME__, line);
    nt_end(NT_BAR, t0); nt_add(NT_NBAR, 1);
}
static void img_first_use(vka_img *im, const tex_t *t, VkCommandBuffer cb, int mode) {
    { const uint64_t t0 = nt_t0(); vka_img_barrier(cb, im->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL); nt_end(NT_BAR, t0); nt_add(NT_NBAR, 1); }
    im->inited = 1;
    if (mode != ST_ZERO) im->from_mem = 1;
    im->mode = (uint8_t)mode;
    if (lw_test(im, t, cb)) { first_bar(im, vka_up_cur(cb), __LINE__); return; }   // (EglantinePS5)
    if (im->rs && mode == ST_ZERO && sparse_gpu(t, &im->f)) { im->vbind = 1; sparse_bind(im, cb, 1); }   // (a GPU-written sparse texture: its tiles bound before the clear below)
    // (an upload into the upload batch may send it and go on in the next one: vka_up_cur is where it ended; NULL: none could be begun after a GPU hang)
    if (mode == ST_TRACK) { im->track = 1; im->span = nvn_dirty_span(t->mem, t->L.size); upload_tracked(im, t, cb); g_st_up[mode]++; if (im->native) native_say(im); first_bar(im, vka_up_cur(cb), __LINE__); return; }
    if (mode == ST_SPARSE) { im->vtrack = 1; upload_sparse(im, cb, 1); g_st_up[mode]++; if ((cb = vka_up_cur(cb))) vka_barrier(cb); return; }
    if (mode == ST_FILL) { upload_fill(im, t, cb); g_st_up[mode]++; if (im->native) native_say(im); first_bar(im, vka_up_cur(cb), __LINE__); return; }   // the copy before the draw or copy that reads it
    g_st_up[ST_ZERO]++;
    VkImageSubresourceRange rg = {im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (im->f.kind >= 3) { VkClearDepthStencilValue z = {0, 0}; vk.vkCmdClearDepthStencilImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    else if (!compressed(&im->f)) { VkClearColorValue z = {{0}}; vk.vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    else if (t->mem) {   // a compressed texture with no data yet: its storage (zeros) is a valid block pattern; Vulkan cannot clear it
        // EglantinePS5 (DM_VK_COMP_ZERO_TRACK, default 1; 0: as before, uploaded once): on NVN2 one first used by a sample follows its storage from then on, as an uncompressed one
        // whose storage is still empty does (nvn2_sampled_content, "tracked from zeros") and as a compressed one that already holds some data does (storage_mode). A racing game
        // draws textures while their data still streams in (tracked ones: "its storage changed, re-uploaded", twice within 30 ms for one texture); one whose first use
        // came before its first byte was uploaded as zeros once and never again, so it stayed empty for as long as its image lived: the course map shown between races
        // came out with parts missing, on the runs where the loader was behind the first draw. Not a pool the CPU cannot write or a virtual one, nor storage no tracked pool holds
        im->from_mem = 1;
        static int zt = -1; if (zt < 0) zt = VKA_ENV("DM_VK_COMP_ZERO_TRACK", 1) != 0 && vka_nvn2();
        unsigned pf = 0; int sp = 0; const void *span = NULL;
        if (zt && g_first_sampled && t->pool && VKA_ENV("DM_VK_TEX_TRACK", 1) && nvn_pool_live(t->pool, &pf, &sp) && !sp &&
            !(pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) &&
            !(t->d.flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_SPARSE)) && !gpu_image_over(t->mem))
            span = nvn_dirty_span(t->mem, t->L.size);
        if (span) {
            static uint64_t nzt; const uint64_t k = ++nzt;
            if (k <= 4 || !(k & (k - 1))) VLOG("texture serial %llu %ux%u format %#x pool flags %#x: compressed, its storage still empty at its first use, a sample (NVN2): re-uploaded when the CPU fills it (DM_VK_COMP_ZERO_TRACK; %llu so far)",
                                               (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, pf, (unsigned long long)k);
            im->track = 1; im->span = span; im->mode = ST_TRACK; upload_tracked(im, t, cb);
        } else upload_fill(im, t, cb);
        cb = vka_up_cur(cb);
    }
    first_bar(im, cb, __LINE__);
}

