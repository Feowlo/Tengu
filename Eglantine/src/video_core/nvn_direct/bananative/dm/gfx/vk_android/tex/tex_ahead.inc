// tex_ahead.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// The work done before draws need it: at each submission's start, before a draw with several new textures, before a pool reader.
// Owns: vka_tex_prepare (uploads what the CPU wrote, refreshes sparse textures, writes the pool slots of new registrations);
//   vka_tex_prep_ids, a draw's new ASTC textures read together; the decodes put off (adef_pump, adef_sync); vka_tex_lazy_make, every
//   waiting texture ID at once for a shader that reads the pool by index; pool_ahead, those made a few at a time before that.
// Lock: takes nvn_pool_use(1) and then g_tmu itself. The first pass leaves out what would change an image in place (t_prep_hold); then
//   the recording workers are waited for without any lock (vka_par_quiesce), and prep_redo does the rest.
// Threads: vka_tex_prepare and pool_ahead on the replay thread; vka_tex_prep_ids and vka_tex_lazy_make on the thread whose draw needs them.
// Entry points: vka_tex_prepare, vka_tex_prep_ids / vka_tex_prep_end, vka_tex_lazy_pending, vka_tex_lazy_make, vka_tex_pool_expect.

// ---------- EglantinePS5 (DM_VK_TEX_PREP): a draw's new ASTC textures prestaged together (astc_pre_group above) ----------
// 1: t's first use would make an image whose astc_bc1 reads its storage for the format, or takes vk-texwarm's answers and has its decode copy it (astc_pre_make's
// checks and astc_bc1's before it, without their counts); caller holds g_tmu
static int prep_want(const tex_t *t, const vka_fmt *f) {
    const nvn_texdesc *d = &t->d; const uint64_t n = t->L.size;
    if (!f->astc_bw || !t->mem || !n || n > (4u << 20) || !t->pool || ((uintptr_t)t->mem & 15)) return 0;
    for (int i = memidx_first((uintptr_t)t->mem); i < g_nidx && g_idx[i].lo == (uintptr_t)t->mem; i++)   // (astc_bc1: an image over the storage gives the format)
        if (g_idx[i].im->f.astc_bw && !img_pool_dead(g_idx[i].im)) return 0;
    if (acopy_get((uintptr_t)t->mem) || pool_sparse(t->pool) || dm_guest_unmapped((uintptr_t)t->mem, n)) return 0;
    // (one vk-texwarm scanned too: astc_bc1 takes the group's read first, and its decode the copy, which it made on this thread before: "its copies from guest memory")
    // (astc_pre_make's own)
    if (d->target == NVN_TEXTURE_TARGET_3D || (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) || prep_shrink_skip(t, f, 1) || adef_on()) return 0;
    const uint32_t levels = d->levels ? d->levels : 1, layers = t->L.layers ? t->L.layers : 1;
    for (uint32_t i = 0; i < levels; i++) for (uint32_t ly = 0; ly < layers; ly++) {
        uint64_t off, len; sub_range(d, &t->L, i, ly, &off, &len);
        if (len && (off % 256 || off + len > n)) return 0; }
    return 1;
}
static void prep_drop_locked(void) {   // caller holds g_tmu and made the entries (t_apg): those no first use took
    for (int i = 0; i < g_napg; i++) if (g_apg[i].p.on) { g_apg[i].p.on = 0; atomic_fetch_add_explicit(&g_apg_n[3], 1, memory_order_relaxed); }
    g_napg = 0; t_apg = 0;
}
void vka_tex_prep_end(void) {
    if (!t_apg) return;
    TMU_LOCK(); if (t_apg) prep_drop_locked(); pthread_mutex_unlock(&g_tmu);
}
static void hitch_end_time(int k, uint64_t t0) {   // as vka_hitch_end, its time only (not one more of the step: the hitch line's new-texture path keeps its count)
    if (!t0) return;
    const uint64_t d = now_ns() - t0;
    atomic_fetch_add_explicit(&vka_hitch_c[k].ns, d, memory_order_relaxed);
    if (!--vka_hitch_depth && vka_hitch_rp) atomic_fetch_add_explicit(&vka_hitch_rp_attr, d, memory_order_relaxed);
}
void vka_tex_prep_ids(const int *ids, int n, VkCommandBuffer cb) {
    if (n < 2 || !vka_tex_prep_on() || !gd_on() || !(cb == vka_rp_cb() || vka_par_cb(cb))) return;
    // (EglantinePS5, DM_VK_TEX_ASYNC: past the frame's trigger the draw's new textures are put off, not read: nothing prestaged; before it, its time counts towards it)
    const int tas = tas_on(); if (tas && tas_engaged()) return;
    const uint64_t ta0 = tas ? now_ns() : 0;
    const int astc_ok = VKA_ENV("DM_VK_ASTC_SCAN_COPY", 1) && VKA_ENV("DM_VK_ASTC_ONE_COPY", 1) && vka_up_on() && vka_astc_gpu_on();   // (astc_pre_make's own switches)
    const uint64_t touch_max = (uint64_t)VKA_ENV("DM_VK_TEX_PREP_TOUCH_MB", 32) << 20;
    const uint64_t n0 = nt_t0(), h0 = vka_hitch_begin();   // (the burst line's "prestaged together", and the hitch line's new-texture path: its time, not its count)
    unsigned long long f0[8] = {0}; const int fl = h0 && eden_guest_thread_faults; if (fl) flt_take(f0);
    typedef struct { tex_t t; int luma, trk; uint64_t stamp; vka_span sp; _Atomic int any, alpha, ng; } cand_t;
    cand_t *c = calloc(APG_N, sizeof *c); up_part *parts = NULL; uint32_t np = 0, cap = 0; int nc = 0;
    struct { const uint8_t *mem; uint64_t n; } touch[APG_N]; int nt = 0; uint64_t touched = 0;   // (the draw's other new textures: their storage touched with the group's parts)
    nvn_pool_use(1); TMU_LOCK();
    if (t_apg) prep_drop_locked();
    if (!c || g_napg) goto out;   // (another thread's group waits for its images: this draw's textures go as before)
    // The draw's new textures: the bytes and decodes they bring to the open batch (all of them, as their uploads will), and those prestaged here
    uint64_t bytes = 0, cbytes = 0; unsigned decodes = 0, cdecodes = 0;
    for (int k = 0; k < n; k++) {
        const int id = ids[k];
        if (id <= 0 || id >= g_ntreg || !g_treg[id].t.serial) continue;
        treg_ent e = g_treg[id];
        if (treg_dead(id, &e) || map_get(e.t.serial)) continue;
        int dup = 0; for (int j = 0; j < nc && !dup; j++) dup = c[j].t.serial == e.t.serial;
        if (dup) continue;
        vka_fmt f; if (!vka_fmt_of(e.t.d.format, &f)) continue;
        bytes += e.t.L.size < (64u << 20) ? e.t.L.size : (64u << 20);
        if (f.astc_bw) decodes += (e.t.d.levels ? e.t.d.levels : 1) * (e.t.L.layers ? e.t.L.layers : 1);
        if (nc < APG_N && astc_ok && prep_want(&e.t, &f)) { c[nc].t = e.t; c[nc].luma = !f.srgb && astc_bc45(); nc++;
                                                 cbytes += e.t.L.size; cdecodes += (e.t.d.levels ? e.t.d.levels : 1) * (e.t.L.layers ? e.t.L.layers : 1); continue; }
        // (as vk-texwarm's filter, warm_push: storage an upload reads; not a render target's, a shader image's or a sparse one's)
        const nvn_texdesc *d = &e.t.d;
        if (nt < APG_N && touch_max && e.t.mem && e.t.pool && e.t.L.size && e.t.L.size <= (64u << 20) && d->samples <= 1 && d->target != NVN_TEXTURE_TARGET_BUFFER && !pool_sparse(e.t.pool)
            && !(d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_DISPLAY))) {
            touch[nt].mem = e.t.mem; touch[nt].n = e.t.L.size; nt++; }
    }
    if (nc + nt < 2) goto out;
    // (the prestaged ones alone when all of them would not fit in one batch; too much even then, or no batch: each texture read as before, the others still touched)
    VkCommandBuffer ub = nc ? vka_up_begin() : VK_NULL_HANDLE; int held = ub != VK_NULL_HANDLE;
    if (held && !(vka_up_is(ub) && (vka_up_room(bytes, decodes) || vka_up_room(cbytes, cdecodes)))) { vka_up_end(); held = 0; }
    if (!held) nc = 0;
    // Each one's stamp, its pages write-protected, its span (stamp, protect, then read: astc_pre_make's order); then its parts, page run by page run
    uint32_t run = (uint32_t)VKA_ENV("DM_VK_TEX_PREP_PART_KB", 64) << 10; if (!run || run > UP_RUN) run = UP_RUN;   // (parts of whole 16-byte blocks: a multiple of 1 KiB)
    int ok = 0; uint64_t total = 0;
    for (int k = 0; k < nc; k++) {
        cand_t *x = &c[k]; const uint64_t sz = x->t.L.size;
        x->trk = nvn_dirty_tracked(x->t.mem, (size_t)sz);
        if (x->trk) { x->stamp = nvn_dirty_now(); nvn_dirty_protect(x->t.mem, (size_t)sz); }
        if (!vka_scratch(sz, 256, &x->sp)) { x->sp.ptr = NULL; continue; }
        const uint32_t runs = copy_scan_parts(&parts, &np, &cap, x->sp.ptr, x->t.mem, (size_t)sz, run, x->luma, &x->any, &x->alpha, &x->ng);
        if (!runs) { x->sp.ptr = NULL; continue; }   // (not the guest's memory, a page not mapped: its first use reads it as before)
        gd_count(runs == 1 ? 0 : 2, sz); total += sz; ok++;
    }
    for (int k = 0; k < nt && touched < touch_max; k++)   // (page run by page run through the backing; a page not mapped ends it; at most DM_VK_TEX_PREP_TOUCH_MB, 32, a draw)
        for (uint64_t o = 0; o < touch[k].n && touched < touch_max; ) {
            size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)touch[k].mem + o, (size_t)(touch[k].n - o), &len);
            if (!b || !len) break;
            for (size_t q = 0; q < len; q += 1u << 20) {
                if (np == cap) { const uint32_t c2 = cap ? cap * 2 : 64; up_part *p2 = realloc(parts, c2 * sizeof *p2); if (!p2) break; parts = p2; cap = c2; }
                parts[np++] = (up_part){.src = b + q, .n = len - q < (1u << 20) ? len - q : (1u << 20), .kind = UP_TOUCH};
            }
            o += len; touched += len;
        }
    if (!nc && !touched) goto out;
    int fail = 0;
    if (np && !(np >= 2 && total + touched / 16 >= (uint64_t)VKA_ENV("DM_VK_TEX_PREP_MT_KB", 256) * 1024u && up_parallel(parts, np, &fail))) for (uint32_t i = 0; i < np; i++) up_do(&parts[i]);
    if (nt) { atomic_fetch_add_explicit(&g_apg_n[6], (uint64_t)nt, memory_order_relaxed); atomic_fetch_add_explicit(&g_apg_n[7], touched, memory_order_relaxed); }
    if (!held) goto out;
    const uint64_t batch = vka_up_batches();
    for (int k = 0; k < nc && g_napg < APG_N; k++) {
        cand_t *x = &c[k];
        if (!x->sp.ptr) continue;
        apg_ent *e = &g_apg[g_napg++];
        e->p = (astc_pre_t){x->t.serial, x->t.L.size, batch, x->stamp, x->sp, 1, 0, (uint8_t)x->trk};
        e->th = pthread_self(); e->any = (uint8_t)atomic_load(&x->any); e->opaque = (uint8_t)!atomic_load(&x->alpha);
        e->grey = (uint8_t)(x->luma && !atomic_load(&x->ng)); e->luma = (uint8_t)x->luma;
    }
    t_apg = g_napg > 0;
    vka_up_end();
    if (ok) { atomic_fetch_add_explicit(&g_apg_n[0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_apg_n[1], (uint64_t)ok, memory_order_relaxed);
              atomic_fetch_add_explicit(&g_apg_n[4], total, memory_order_relaxed); atomic_fetch_add_explicit(&g_apg_n[5], np, memory_order_relaxed); }
out:
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
    free(parts); free(c);
    if (fl) flt_add(f0);
    if (n0) { const uint64_t dt = now_ns() - n0; nt_add(NT_PREP, dt); nt_add(NT_ALL, dt); }
    if (ta0) tas_count(now_ns() - ta0, 0);
    hitch_end_time(VKA_H_TEXNEW, h0);
}
VkSampler vka_samp_id(int id) {
    TMU_LOCK();
    VkSampler s = VK_NULL_HANDLE;
    if (id > 0 && id < g_nsreg) {
        if (id >= g_nsres) { int n = g_nsreg; g_sres = realloc(g_sres, (size_t)n * sizeof *g_sres); memset(g_sres + g_nsres, 0, (size_t)(n - g_nsres) * sizeof *g_sres); g_nsres = n; }
        if (!(s = g_sres[id])) s = g_sres[id] = sampler_of(&g_sreg[id]);
    }
    pthread_mutex_unlock(&g_tmu);
    return s;
}
static VkSampler g_samp_default;   // (Lichii: at file scope for the teardown)
VkSampler vka_samp_default(void) {
    // (EglantinePS5: the DM_VK_PAR workers' draw instances ask for it too (stage_writes, vka_draw.c tm_dflt): made by whichever thread asks first, published with a
    // compare-and-swap; a thread that lost the race destroys its own)
    VkSampler s = __atomic_load_n(&g_samp_default, __ATOMIC_ACQUIRE);
    if (s) return s;
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f};
    { const vka_ostep os = vka_o_begin(VKA_A_SAMPLER); const VkResult r = vk.vkCreateSampler(V.dev, &ci, NULL, &s); vka_o_end(VKA_A_SAMPLER, os); if (r != VK_SUCCESS || !s) return VK_NULL_HANDLE; }   // (EglantinePS5: "other" by part)
    VkSampler none = VK_NULL_HANDLE;
    if (!__atomic_compare_exchange_n(&g_samp_default, &none, s, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { vk.vkDestroySampler(V.dev, s, NULL); s = none; }
    return s;
}

// Re-uploads im if the CPU wrote its storage since its last upload, or a sparse one if its mappings or pages changed (vka_tex_prepare; caller holds g_tmu and nvn_pool_use)
// EglantinePS5 (DM_VK_LINEAR_SYNC, live, default 1; 0: as before): a linear texture both the CPU and the GPU write. After the GPU's first write its image was taken for its
// content for good and the CPU's later writes never reached it, though each GPU write is copied back into the storage (vka_tex_writeback), so the storage holds both. A tennis game's
// CPU draws its letters into a linear 8192x2048 R8 texture the GPU wrote in the frames before (runs 375, run 375d: page writes inside its storage 15 ms
// before the replay's second GPU write of it). The rows of the pages written since are copied from the storage into the image at the submission's start. By the GPU, not the
// CPU: an earlier submission's copy back may still be on its way, and queue order puts this copy after it. 1 = looked after here (a linear texture the CPU's writes are tracked for)
static int lin_refresh(vka_img *im, VkCommandBuffer cb) {
    if (!cb || !im->track || !im->mem || im->wb_pending || im->tall || im->f.fx || im->f.kind >= 3 || im->f.bw != 1 || im->samples > 1 || im->levels > 1 || im->layers > 1 || im->depth > 1 || im->scaled
        || !(im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) || !VKA_ENV("DM_VK_LINEAR_SYNC", 1)) return 0;
    size_t lo, hi; if (!nvn_dirty_bounds_since(im->span, im->mem, im->L.size, im->stamp, &lo, &hi)) return 1;
    const uint32_t bpb = im->f.bpb; const size_t row = im->d.stride ? im->d.stride : (size_t)im->w * bpb;
    uint32_t r0 = (uint32_t)(lo / row), r1 = (uint32_t)((hi + row - 1) / row); if (r1 > im->h) r1 = im->h;
    if (r0 >= r1) return 1;   // (pages past its last row)
    VkBuffer b; VkDeviceSize o;
    if (row % bpb || !vka_addr((uint64_t)(uintptr_t)im->mem + (uint64_t)r0 * row, (uint64_t)row * (r1 - r0 - 1) + (uint64_t)im->w * bpb, &b, &o, NULL) || o % (bpb % 4 ? 4 * bpb : bpb)) return 0;
    im->stamp = nvn_dirty_now(); nvn_dirty_protect(im->mem, im->L.size);   // stamp, protect, then the copy (upload_tracked): a later write is seen at the next submission
    const VkBufferImageCopy c = {o, (uint32_t)(row / bpb), r1 - r0, {im->aspect, 0, 0, 1}, {0, (int32_t)r0, 0}, {im->w, r1 - r0, 1}};
    vka_barrier(cb);
    vk.vkCmdCopyBufferToImage(cb, b, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vka_barrier(cb);
    if (__builtin_expect(vka_tw_on(), 0) && vka_tw_is(&im->d)) { g_tw_new = 1; vka_tw_say(im->serial, "rows %u to %u copied from its storage into its image (DM_VK_LINEAR_SYNC)", r0, r1 - 1); }
    static uint64_t n; if (++n <= 8 || !(n & (n - 1))) VLOG("linear texture serial %llu %ux%u format %#x: the CPU wrote rows %u to %u after the GPU did: copied from its storage into its image (DM_VK_LINEAR_SYNC; %llu so far)",
        (unsigned long long)im->serial, im->w, im->h, im->d.format, r0, r1 - 1, (unsigned long long)n);
    return 1;
}
static void reup_written(vka_img *im, VkCommandBuffer cb) {
    if (img_pool_dead(im)) return;
    if (__builtin_expect(vka_tw_on(), 0) && vka_tw_is(&im->d)) { size_t a = 0, b = 0; const int any = im->track && im->mem && nvn_dirty_bounds_since(im->span, im->mem, im->L.size, im->stamp, &a, &b);
        vka_tw_say(im->serial, "the CPU wrote a page of its storage: bytes %#zx to %#zx since the last upload%s; tracked %d, GPU-written %d, copied back since %d", a, b, any ? "" : " (none)", im->track, im->gpu_owned, im->lin_back); }
    if (im->tas) return;   // (EglantinePS5, DM_VK_TEX_ASYNC: its first content waits: its upload reads the storage as it is then, stamped and protected there)
    // EglantinePS5: a sparse texture's walk of its page table (every mapped 4 KiB page of it, for its mappings and the CPU's writes) once a submission, not at every use: a racing game's
    // 8192x8192x68 terrain arrays are sampled by many draws a frame, and the walks took ~8% of the replay thread in its race (DM_VK_SPARSE_CHECK_EACH=1: every use)
    if (im->vpool && im->mem && (im->vbind || im->vtrack)) {
        static int each = -1; if (each < 0) each = VKA_ENV("DM_VK_SPARSE_CHECK_EACH", 0);
        if (!each) { if (im->vcheck == g_tick + 1) return; im->vcheck = g_tick + 1; }
    }
    // (GPU-written: binds only. Lichii: a sampled one's residency image too once the GPU wrote it (copies into a racing game's 68-layer arrays): its content is the
    // GPU's from then on, but the tiles the game maps later still need memory before the copies that fill them)
    // (EglantinePS5: an image made for aliasing has all its tiles looked at in its first such pass, vka_sparse.c vks_alias_first)
    if ((im->vbind || (im->rs && im->vtrack && im->gpu_owned)) && im->mem) {
        if (vks_alias_first(im->rs)) sparse_bind(im, cb, 1);
        else if (nvn_sparse_since_img(im->vpool, (uint64_t)(uintptr_t)im->mem, im->L.size, im->vgen, im->stamp)) sparse_bind(im, cb, 0);
        return; }
    if (im->vtrack && !im->gpu_owned && im->mem) {
        if (!nvn_sparse_since_img(im->vpool, (uint64_t)(uintptr_t)im->mem, im->L.size, im->vgen, im->stamp)) return;
        if (!sparse_refresh(im, cb)) {   // (EglantinePS5, DM_VK_IMG_PIN: its rebase put off, t_prep_hold: after the workers, prep_redo; named by no serial: now)
            if (prep_defer(im)) return;
            t_prep_hold = 0; sparse_refresh(im, cb); t_prep_hold = 1;
        }
        if (g_reup++ < 8) VLOG("sparse texture serial %llu %ux%u format %#x: its mappings or pages changed, re-uploaded", (unsigned long long)im->serial, im->w, im->h, im->d.format);
        return;
    }
    if (im->gpu_owned && im->lin_back && lin_refresh(im, cb)) return;   // (EglantinePS5, DM_VK_LINEAR_SYNC)
    if (!im->track || !im->mem || (im->gpu_owned && !img_mixed(im))) return;
    uint64_t size = im->L.size;
    size_t lo, hi;
    if (!nvn_dirty_bounds_since(im->span, im->mem, size, im->stamp, &lo, &hi)) return;
    if (im->gpu_owned) { reup_mixed(im, cb, lo, hi); return; }   // (EglantinePS5, DM_VK_MIXED_FILL)
    if (prep_remakes(im) && prep_defer(im)) return;   // (EglantinePS5, DM_VK_IMG_PIN: the upload would remake it in place first: after the workers, prep_redo)
    tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
    int rows = VKA_ENV("DM_VK_ROWS", 1);
    if (rows && upload_rows_tracked(im, &t, cb, lo, hi)) return;
    upload_tracked(im, &t, cb);
    if (im->native) native_say(im);
    if (g_reup++ < 8) VLOG("texture serial %llu %ux%u format %#x flags %#x target %d: its storage changed, re-uploaded", (unsigned long long)im->serial, im->w, im->h, im->d.format, im->d.flags, im->d.target);
}
// A BC1 image of an ASTC texture made again as BC3 and filled from its storage (vka_tex_astc_copy; caller holds g_tmu), as img_rebase swaps a sparse texture's image: the old
// image goes when the GPU is done with it, and the texture IDs that name it are written again. 0: it keeps BC1 (the GPU wrote it, a holder has it, or no image was made)
static int astc_reformat(vka_img *im, int k, VkCommandBuffer cb) {
    if (!im->f.astc_bw) return 0;
    if (ak_of(im->f.vk) == k) return 1;
    if (im->gpu_owned || im->holds || im->rs || im->vpool || img_pool_dead(im)) {
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("ASTC texture serial %llu %ux%u format %#x: its %s image is in a copy with a %s one and is not made again (%s): the copy is skipped",
                                                                (unsigned long long)im->serial, im->w, im->h, im->d.format, ak_name(ak_of(im->f.vk)), ak_name(k), im->gpu_owned ? "the GPU wrote it" : "held or sparse");
        return 0;
    }
    tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem; t.pool = (pool_t *)im->pool;
    vka_fmt f; if (!vka_fmt_of(im->d.format, &f)) return 0;
    ak_fmt(&f, k);
    vka_img *n = img_create(&t, &f, im->base);
    if (!n) return 0;
    vka_img *old = calloc(1, sizeof *old);
    if (!old) { g_img_bytes -= n->bytes; img_destroy(n); return 0; }
    old->img = im->img; old->m = im->m; old->views = im->views; slots_move(im, old);
    old->serial = im->serial; old->w = im->w; old->h = im->h; old->d = im->d; old->ufence = im->ufence; remake_note(im, "another ASTC block size");   // (EglantinePS5: DM_VK_IMG_CHECK)
    uint64_t ob = im->bytes;
    g_img_bytes -= im->bytes;
    im->img = n->img; im->m = n->m; im->views = NULL; bviews_drop(im); im->bfused = n->bfused; im->brt = n->brt; im->bmode = n->bmode; im->vepoch++; im->usage = n->usage; im->bytes = n->bytes; im->f = n->f; im->alt = n->alt; im->nx = n->nx; memcpy(im->xfmt, n->xfmt, sizeof im->xfmt);
    tgen_bump(im->uid, 0);   // (EglantinePS5: its views were made again: the memo entries that hold them miss, as at the other image swaps)
    free(n);
    img_after(vka_fence_last() + !vka_worker_on(), old);   // (inline replay: after the submission being recorded)
    VkCommandBuffer ucb = cb && (cb == vka_rp_cb() || vka_par_cb(cb)) && vka_up_on() ? vka_up_begin() : VK_NULL_HANDLE, ub = ucb ? ucb : cb;
    vka_img_barrier(ub, im->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    nvn_tex_layout(&t.d, &t.L);
    if (im->track) upload_tracked(im, &t, ub); else upload_fill(im, &t, ub);
    if ((ub = vka_up_cur(ub))) vka_barrier(ub);
    if (ucb) vka_up_end();
    unsigned nid = redirty_ids(im);
    if (g_bc1_n[3]++ < 16) VLOG("ASTC texture serial %llu %ux%u format %#x: made again as %s for a texture copy (%.1f -> %.1f MiB, %u texture IDs written again)",
                                (unsigned long long)im->serial, im->w, im->h, im->d.format, ak_name(k), ob / 1048576.0, im->bytes / 1048576.0, nid);
    return 1;
}
// EglantinePS5 (DM_VK_ASTC_ASYNC, "Asynchronous ASTC decodes" above upload_astc_gpu). The decode of an image whose finer levels wait (caller holds nvn_pool_use and
// g_tmu): a re-upload from its storage, as after a CPU write, of the levels below alv when its levels from alv on were all recorded at its first use (atail), else whole;
// upload_astc_gpu marks it recorded (ast 2). 1 = recorded
static int adef_decode(vka_img *im, VkCommandBuffer cb) {
    if (im->ast != 1) return im->ast == 2;
    if (im->gpu_owned || !im->mem || img_pool_dead(im)) {   // (its storage is no longer its content, or may not be read: its views stay at the levels decoded)
        for (int i = 0; i < g_adn; i++) if (g_adq[i] == im) g_adq[i] = NULL;
        g_ad_back--; g_ad_back_b -= im->L.size; im->ast = 3; g_ad_st[AD_GIVEN_UP]++; g_ad_burst_out++;
        return 0;
    }
    tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
    const uint64_t u0 = g_ad_used;
    t_adef_upto = im->atail && im->alv < im->levels ? im->alv : 0; t_adef_part = 0;
    if (im->track) upload_tracked(im, &t, cb); else upload_fill(im, &t, cb);
    const uint32_t upto = t_adef_upto; t_adef_upto = 0;
    if (im->ast != 2) return 0;
    g_ad_st[AD_DEC]++; g_adf[ADF_DEC]++; g_adf[ADF_DEC_B] += g_ad_used - u0;
    if (t_adef_part) { g_ad_st[AD_PART]++; g_ad_st[AD_PART_LV] += im->levels - upto; }
    return 1;
}
// Before a use of the image that is not a sampled view's (vka_tex_get; no lock held): its decode now, in an upload batch, which the queue runs before the commands
// being recorded
static void adef_sync(vka_img *im, VkCommandBuffer cb) {
    nvn_pool_use(1); TMU_LOCK();
    if (im->ast == 1 && adef_decode(im, cb)) g_ad_st[AD_SYNC]++;   // (counted once recorded)
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
}
// Once a frame (vka_tex_prepare at its first submission; caller holds nvn_pool_use and g_tmu, the replay thread)
static void adef_pump(VkCommandBuffer cb) {
    adef_frame();
    if (g_ad_pumped || !g_adn) return;
    g_ad_pumped = 1;
    // The recorded decodes the GPU is done with: their views take every level from now on (first the level, then the epoch, then the generation: vka_tex_id_view_rec_m)
    const uint64_t fr = vka_frame(); uint64_t okv = 0, nov = UINT64_MAX; int fin = 0;
    for (int i = 0; i < g_adn; i++) {
        vka_img *im = g_adq[i]; if (!im || im->ast != 2) continue;
        const uint64_t v = im->abatch;
        if (v > okv) { if (v >= nov) continue; if (!vka_up_reached(v, 0)) { nov = v; continue; } okv = v; }
        im->alv = 0; im->vepoch++; tgen_bump(im->uid, 0); im->ast = 4; fin++; g_ad_rec--; g_adf[ADF_DONE]++;
        const uint64_t nf = fr > im->aframe ? fr - im->aframe : 0;
        g_ad_st[AD_DONE]++; g_ad_st[AD_FRAMES] += nf; if (nf > g_ad_st[AD_FRAMES_MAX]) g_ad_st[AD_FRAMES_MAX] = nf;
    }
    if (fin) {   // the texture IDs that name them, written again at this submission (prep_tables): one pass over the registrations for all of them
        // (EglantinePS5: from the index of IDs by texture; all of them only for an image several textures share)
        int shared = 0;
        for (int i = 0; i < g_adn; i++) {
            const vka_img *im = g_adq[i]; if (!im || im->ast != 4) continue;
            if (!treg_idx_on() || (int)im->refs - (int)im->holds > 1) shared = 1; else (void)ids_mark(im);
        }
        for (int id = 1; shared && id < g_ntreg; id++) {
            if (!g_treg[id].t.serial) continue;
            smap_ent *e = map_get(g_treg[id].t.serial);
            if (e && e->im && e->im->ast == 4) dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id);
        }
        for (int i = 0; i < g_adn; i++) if (g_adq[i] && g_adq[i]->ast == 4) { g_adq[i]->ast = 0; g_adq[i] = NULL; }
    }
    // The decodes that wait, within the frame's budget: the ones a draw bound, then the oldest. One that is not recorded (no upload batch now) ends the frame's turn
    const uint64_t budget = adef_budget(); int stop = 0;
    for (int pass = 0; pass < 2 && !stop; pass++)
        for (int i = 0; i < g_adn && !stop; i++) {
            vka_img *im = g_adq[i]; if (!im || im->ast != 1 || (!pass && !im->aprio)) continue;
            if (g_ad_used >= (budget ? budget : 1)) { stop = 1; break; }   // (a budget of 0: one image a frame)
            if (!adef_decode(im, cb) && i < g_adn && g_adq[i] == im) stop = 1;
        }
    int k = 0;
    for (int i = 0; i < g_adn; i++) if (g_adq[i]) g_adq[k++] = g_adq[i];
    g_adn = k;
    if (!k && g_ad_burst_n) {   // every image put off since the queue was last empty is done, given up or gone
        static int lines; if (lines < 64) { lines++;
            const uint64_t bd = g_ad_burst_n > g_ad_burst_out ? g_ad_burst_n - g_ad_burst_out : 0;
            VLOG("ASTC async decode: of %llu textures (%.1f MiB of storage) put off from frame %llu on, %llu have every level at frame %llu (%llu frames; most waiting at once %d), %llu given "
                 "up or let go; so far %llu put off: %llu done in %.1f frames on average (most %llu), %llu left at their small levels, %llu let go before; %llu decodes of them (%llu "
                 "at once for a copy or a shader image, %llu of the finer levels only: %llu levels not decoded again), %llu over the budget decoded at once (no small level or small: "
                 "%.1f MiB)",
                 (unsigned long long)g_ad_burst_n, g_ad_burst_b / 1048576.0, (unsigned long long)g_ad_burst_f0, (unsigned long long)bd, (unsigned long long)fr,
                 (unsigned long long)(fr > g_ad_burst_f0 ? fr - g_ad_burst_f0 : 0), g_ad_burst_peak, (unsigned long long)g_ad_burst_out, (unsigned long long)g_ad_st[AD_DEFER],
                 (unsigned long long)g_ad_st[AD_DONE], g_ad_st[AD_DONE] ? (double)g_ad_st[AD_FRAMES] / (double)g_ad_st[AD_DONE] : 0.0, (unsigned long long)g_ad_st[AD_FRAMES_MAX],
                 (unsigned long long)g_ad_st[AD_GIVEN_UP], (unsigned long long)g_ad_st[AD_GONE], (unsigned long long)g_ad_st[AD_DEC], (unsigned long long)g_ad_st[AD_SYNC],
                 (unsigned long long)g_ad_st[AD_PART], (unsigned long long)g_ad_st[AD_PART_LV], (unsigned long long)g_ad_st[AD_OVER], g_ad_st[AD_OVER_B] / 1048576.0); }
        g_ad_burst_n = g_ad_burst_b = g_ad_burst_out = 0; g_ad_burst_peak = 0;
    }
}
// The counts for the hitch report (vka_perf.c; read without the lock: a line of a measurement). "" while nothing was put off. Put off = done + left at their small levels
// + let go before + waiting + decoded with their batch on the GPU. The frame part is of the last frame the decodes were busy in (adef_frame): a hitch report at a burst's
// frame says what that frame put off, before any pump ran for it
void vka_tex_adef_line(char *o, size_t n) {
    if (!n) return;
    o[0] = 0;
    if (!g_ad_st[AD_DEFER] && !g_ad_st[AD_OVER]) return;
    snprintf(o, n, "ASTC async decode: %d textures wait (%.1f MiB of storage; most %llu, %.1f MiB), %d decoded with their upload batch not done; so far %llu put off (%.1f MiB): "
             "%llu done in %.1f frames on average (most %llu), %llu left at their small levels, %llu let go before; %llu decodes of them (%llu at once for a copy or a shader image, "
             "%llu of the finer levels only), %llu over the budget decoded at once (%.1f MiB); frame %llu: %llu put off, %llu decoded (%.1f MiB), %llu done, "
             "%.1f of %.1f MiB of ASTC blocks decoded",
             g_ad_back, g_ad_back_b / 1048576.0, (unsigned long long)g_ad_st[AD_PEAK], g_ad_st[AD_PEAK_B] / 1048576.0, g_ad_rec, (unsigned long long)g_ad_st[AD_DEFER],
             g_ad_st[AD_DEFER_B] / 1048576.0, (unsigned long long)g_ad_st[AD_DONE], g_ad_st[AD_DONE] ? (double)g_ad_st[AD_FRAMES] / (double)g_ad_st[AD_DONE] : 0.0,
             (unsigned long long)g_ad_st[AD_FRAMES_MAX], (unsigned long long)g_ad_st[AD_GIVEN_UP], (unsigned long long)g_ad_st[AD_GONE], (unsigned long long)g_ad_st[AD_DEC],
             (unsigned long long)g_ad_st[AD_SYNC], (unsigned long long)g_ad_st[AD_PART], (unsigned long long)g_ad_st[AD_OVER], g_ad_st[AD_OVER_B] / 1048576.0,
             (unsigned long long)g_ad_frame, (unsigned long long)g_adf[ADF_DEFER], (unsigned long long)g_adf[ADF_DEC],
             g_adf[ADF_DEC_B] / 1048576.0, (unsigned long long)g_adf[ADF_DONE], g_ad_used / 1048576.0, adef_budget() / 1048576.0);
}
// CPU writes to textures that already have an image (WriteTexels): from now on they follow their storage (vka_tex_prepare; caller holds nvn_pool_use and g_tmu).
// EglantinePS5 (DM_VK_IMG_PIN, t_prep_hold): one whose refresh or upload would remake it in place stays on the list, dirty, for the second pass
static void ups_pass(VkCommandBuffer cb) {   // EglantinePS5 (DM_VK_UPLOAD_RETRY, up_short): the uploads that got no staging, made again as prep_redo makes a written texture's
    if (!g_nups) return;
    static __typeof__(g_ups[0]) l[UPS_MAX]; const int n = g_nups; const uint64_t now = now_ns(); int big = 0;
    memcpy(l, g_ups, (size_t)n * sizeof l[0]); g_nups = 0;
    for (int i = 0; i < n; i++) {
        if (l[i].due > now || (big && l[i].bytes > (4u << 20))) { g_ups[g_nups++] = l[i]; continue; }
        vka_img *im = NULL; for (int j = 0; j < g_nlive && !im; j++) if (g_live[j]->serial == l[i].serial) im = g_live[j];
        if (im && img_mixed(im)) { reup_mixed(im, cb, 0, im->L.size); continue; }   // (EglantinePS5, DM_VK_MIXED_FILL)
        if (!im || im->gpu_owned || !im->mem || im->vpool || img_pool_dead(im)) continue;   // (gone, or its content is not its storage's any more)
        if (prep_remakes(im)) { g_ups[g_nups++] = l[i]; g_prep_held++; continue; }
        tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
        nvn_tex_layout(&t.d, &t.L);
        const int was = g_nups; if (l[i].bytes > (4u << 20)) big = 1;
        t_ups_wait = l[i].wait;
        if (im->track) upload_tracked(im, &t, cb); else upload_fill(im, &t, cb);
        t_ups_wait = 0; g_reup++;
        if (g_nups == was) { g_ups_n[3]++; ups_line("has its whole content now", im); }
    }
}
static void prep_redo(VkCommandBuffer cb) {
    ups_pass(cb);
    int keep = 0;
    for (int i = 0; i < g_nredo; i++) {
        smap_ent *e = map_get(g_redo[i]); vka_img *im = e ? e->im : NULL;
        if (!im || !im->cpu_dirty) continue;
        im->cpu_dirty = 0;
        if (img_mixed(im)) { reup_mixed(im, cb, 0, im->L.size); continue; }   // (EglantinePS5, DM_VK_MIXED_FILL)
        if (im->gpu_owned || img_pool_dead(im)) continue;
        tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
        nvn_tex_layout(&t.d, &t.L);
        if (im->vtrack) { if (!sparse_refresh(im, cb)) { im->cpu_dirty = 1; g_redo[keep++] = g_redo[i]; continue; } g_reup++; continue; }
        if (prep_remakes(im)) { im->cpu_dirty = 1; g_redo[keep++] = g_redo[i]; g_prep_held++; continue; }
        if (!im->track && (im->span = nvn_dirty_span(t.mem, t.L.size))) im->track = 1;
        if (im->track) upload_tracked(im, &t, cb); else upload_fill(im, &t, cb);
        g_reup++;
    }
    g_nredo = keep;
}
static void prep_tables(VkCommandBuffer cb);
static void prepare(VkCommandBuffer cb) {
    bindless_init();
    refmt_pass(cb);   // (EglantinePS5, DM_VK_VIEW_REMAKE)
    t_prep_hold = vka_par_pin_wanted(); g_prep_held = 0;   // (EglantinePS5, DM_VK_IMG_PIN: the workers busy, see t_prep_hold; asked before the locks)
    nvn_pool_use(1);   // the re-uploads below read guest storage: no pool is finalized (and unmapped) under them. Taken before g_tmu, as write_tex does
    TMU_LOCK();
    prep_redo(cb);
    // GPU writes whose submission is done: the images over them that did not get their bytes are uploaded again (see gw_t above)
    gml_poll();
    if (vka_nan_on()) watch_scan(cb);
    static uint64_t nprep, kinds[4], ntake; nprep++;
    if (vka_nan_on()) { for (int i = 0; i < g_ngw; i++) if (g_gw[i].fence && g_gw[i].fence <= vka_done()) kinds[g_gw[i].kind]++;
        if (nprep % 600 == 0) VLOG("NaN scan: GPU writes into guest memory done so far: %llu copies, %llu fills, %llu inline updates, %llu stores / texture → buffer copies (%llu pages from raw global memory logs, %llu logs full, %llu without a log); textures re-uploaded after them %llu", (unsigned long long)kinds[0], (unsigned long long)kinds[1], (unsigned long long)kinds[2], (unsigned long long)kinds[3], (unsigned long long)g_gml_pages, (unsigned long long)g_gml_full, (unsigned long long)g_gml_none, (unsigned long long)g_gw_late); }
    (void)ntake;
    {   // EglantinePS5: every 1200 submissions, what the uniform reads' look at the writes kept cost (DM_VK_GW_UBO, DM_VK_GW_FILTER)
        static uint64_t n0, l[3];
        if (++n0 % 1200 == 0 && g_gwl_reads != l[0]) {
            VLOG("uniform reads of the descriptor walks, a submission (DM_VK_GW_FILTER=%d): %.1f looked through the kept GPU writes, %.0f writes each, %.1f met one", gwf_on(),
                 (double)(g_gwl_reads - l[0]) / 1200, (double)(g_gwl_looked - l[1]) / (double)(g_gwl_reads - l[0]), (double)(g_gwl_hits - l[2]) / 1200);
            l[0] = g_gwl_reads; l[1] = g_gwl_looked; l[2] = g_gwl_hits;
        }
    }
    if (g_ngw) {
        // The images whose content comes from their storage, found by address for each done write (hundreds a frame, thousands of images: memidx_meet)
        uint64_t done = vka_done(); int k = 0;
        for (int i = 0; i < g_ngw; i++) {
            gw_t *w = &g_gw[i];
            if (!w->fence || w->fence > done) { g_gw[k++] = *w; continue; }
            for (int j = 0, nm = memidx_meet((uintptr_t)w->lo, (uintptr_t)w->hi); j < nm; j++) {
                vka_img *im = g_meet[j];
                if (!im->from_mem || im->gpu_owned || im->vpool || img_pool_dead(im) || im->gw_seen >= w->seq) continue;
                if (prep_remakes(im) && prep_defer(im)) continue;   // (EglantinePS5, DM_VK_IMG_PIN: the upload would remake it in place first: after the workers, prep_redo)
                tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
                if (im->track) upload_tracked(im, &t, cb); else upload_fill(im, &t, cb);
                g_gw_late++; if (g_gw_late <= 8 || !(g_gw_late & (g_gw_late - 1))) VLOG("textures re-uploaded after a GPU write into their storage: %llu (uploads that applied pending GPU writes: %llu; pages raw global memory stores wrote: %llu)", (unsigned long long)g_gw_late, (unsigned long long)g_gw_over, (unsigned long long)g_gml_pages);
                if (g_gw_late <= 8) VLOG("texture serial %llu %ux%u format %#x: a GPU write into its storage (%s %#llx+%#llx) is done, re-uploaded", (unsigned long long)im->serial, im->w, im->h, im->d.format,
                                          w->kind == GW_COPY ? "copy" : w->kind == GW_FILL ? "fill" : w->kind == GW_UPDATE ? "inline update" : "store", (unsigned long long)w->lo, (unsigned long long)(w->hi - w->lo));
            }
            if (w->kind == GW_UPDATE || w->kind == GW_FILL) gwf_mod(w, 0), atomic_fetch_sub_explicit(&g_gw_data, 1, memory_order_release);
            free(w->data);
        }
        g_ngw = k;
    }
    // Tracked images whose pages the CPU wrote since their last upload (a write to a protected page moves the dirty clock, so nothing is scanned while it stands still)
    // Sparse pools' textures also when a mapping request came since (the page table's generation moved)
    static uint64_t seen, vseen; uint64_t now = nvn_dirty_now(), vnow = nvn_sparse_gen();
    if (now != seen || vnow != vseen) {
        seen = now; vseen = vnow;
        // Lichii: only the images over the pages written since the last check (nvn_dirty_take), and the sparse pools' ones, whose physical pages lie elsewhere;
        // every live image when the write log was lost
        static nvn_dirty_range wr[4096]; int nwr = nvn_dirty_take(wr, 4096);
        if (nwr < 0) for (int i = 0; i < g_nlive; i++) reup_written(g_live[i], cb);
        else {
            for (int i = 0; i < g_nvimg; i++) reup_written(g_vimg[i], cb);
            for (int r = 0; r < nwr; r++) for (int j = 0, nm = memidx_meet(wr[r].lo, wr[r].hi); j < nm; j++) if (!g_meet[j]->vpool) reup_written(g_meet[j], cb);
        }
    }
    lw_pass(cb);   // (EglantinePS5, DM_VK_LATE_WATCH)
    adef_pump(cb);   // (EglantinePS5, DM_VK_ASTC_ASYNC: the ASTC decodes put off, within the frame's budget; the texture IDs of the ones done are written below)
    tas_pump();   // (EglantinePS5, DM_VK_TEX_ASYNC: the first contents that waited DM_VK_TEX_ASYNC_MAX_FRAMES frames)
    if (atomic_load_explicit(&vka_tas_live, memory_order_relaxed) > 0 || tas_on()) tas_second();
    nvn_pool_use(0);   // (write_tex takes it again for each ID, after letting g_tmu go: never twice on one thread)
    t_prep_hold = 0;
    prep_tables(cb);
    pthread_mutex_unlock(&g_tmu);
    if (!g_prep_held) return;
    // EglantinePS5 (DM_VK_IMG_PIN): what the first pass put off, once the workers recorded every segment queued (nothing is given to them before this submission's
    // walk); the pool slots those remakes name written after it
    vka_par_quiesce("a sparse rebase, or an image remade for its upload, at a submission's start");
    g_prep_held = 0;
    nvn_pool_use(1); TMU_LOCK();
    prep_redo(cb);
    nvn_pool_use(0);
    prep_tables(cb);
    pthread_mutex_unlock(&g_tmu);
}
static void pool_ahead(VkCommandBuffer cb);
void vka_tex_prepare(VkCommandBuffer cb) { prepare(cb); pool_ahead(cb); }   // (EglantinePS5, DM_VK_TEX_POOL_AHEAD: after the pool's slots, no lock held)
// The pool slots registered or made again since, written (vka_tex_prepare; caller holds g_tmu, which write_tex lets go while an image is made, and not nvn_pool_use)
static void prep_tables(VkCommandBuffer cb) {
    if (!g_set) { g_ntd = g_nsd = 0; if (g_tdflag) memset(g_tdflag, 0, 1 << 20); if (g_sdflag) memset(g_sdflag, 0, 4096 * 4); return; }
    if (g_ntl > 2 * g_tl_pending + 1024) { int k = 0; for (int i = 0; i < g_ntl; i++) if (g_tlflag[g_tlazy[i]]) g_tlazy[k++] = g_tlazy[i]; g_ntl = k; }   // (IDs made since: out of the waiting list)
    enum { BATCH = 64 }; VkWriteDescriptorSet w[BATCH]; VkDescriptorImageInfo ii[BATCH]; int nw = 0;
    for (int k = 0; k < g_ntd; k++) {
        int id = g_tdirty[k]; g_tdflag[id] = 0;
        if (id >= (int)(g_treg[id].img ? g_nimg_slots : g_ntex_slots)) { VRED_ONCE("texture ID %d beyond the table", id); continue; }
        write_tex(id, cb, &w[nw], &ii[nw], 0);
        if (w[nw].pImageInfo->imageView) nw++;
        if (nw == BATCH) { vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL); nw = 0; }
    }
    g_ntd = 0;
    for (int k = 0; k < g_nsd; k++) {
        int id = g_sdirty[k]; g_sdflag[id] = 0;
        if (id >= (int)g_nsamp_slots) { VRED_ONCE("sampler ID %d beyond the table (%u)", id, g_nsamp_slots); continue; }
        VkSampler s = sampler_of(&g_sreg[id]); if (!s) continue;
        ii[nw] = (VkDescriptorImageInfo){s, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        w[nw] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = 1, .dstArrayElement = (uint32_t)id, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &ii[nw]};
        if (++nw == BATCH) { vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL); nw = 0; }
    }
    g_nsd = 0;
    if (nw) vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL);
    ghosts_pass();   // (EglantinePS5, DM_VK_SLOT_NULL)
}

int vka_tex_lazy_pending(void) { return g_tl_pending > 0 || tw_due(); }   // (EglantinePS5: tex_wait.inc)
// EglantinePS5 (DM_VK_TEX_POOL_AHEAD, live, default 1; 0: as before): the textures a pool-reading shader will make all at once (vka_tex_lazy_make), a few a submission before it runs.
// An adventure game's first scene made 3,786 images there in one frame, 302 ms of the replay thread with 891 MiB of uploads (run 423a, 197.04-197.34 s; 290-317 ms in run 421 and 422),
// and 3,650-3,657 of those texture IDs had waited 2 s and longer, behind a film and a loading screen in which the replay thread worked 0.3 ms a frame and the pool had 3.9 GiB free.
// The images are the burst's own, made by the same code (write_tex), so nothing is held that the scene does not hold; only sooner. Conditions:
//   - a shader that reads the pool by index was translated in this run (vka_tex_pool_expect: also without a draw), so a game without one makes textures at their use as before;
//   - all that waits fits: the storage of the block-compressed ones, and DM_VK_TEX_POOL_AHEAD_MIB (1536) free after it. If not, DM_VK_TEX_POOL_AHEAD_PART=1 (live, default 0) makes as many as
//     leave DM_VK_TEX_POOL_AHEAD_PART_MIB (640) free, the rest is the reader's: a sports game's matches had 2.5 GiB free for 2.2 GiB, all of it waiting for 2 s, then a 0.75 s make;
//   - the replay thread was busy under DM_VK_TEX_POOL_AHEAD_BUSY_MS (4) in the last present interval, this work not counted; then DM_VK_TEX_POOL_AHEAD_MS (4) of it every 8 ms.
// Which textures (la_ok): block-compressed ones alone, which no draw or shader writes; registered DM_VK_TEX_POOL_AHEAD_WAIT_MS (1000) ago; their storage mapped, not empty, met by no GPU write
// under way, and written nowhere unseen: what the CPU can write must be in a tracked pool, and the image follows it (first_mode: also one the burst would have uploaded once and for
// all), so what a loader still writes is uploaded again. A few places of each are looked at again 2 s later (DM_VK_LATE_WATCH) for a write whose bytes landed after its
// report. The rest wait for the reader as before. DM_VK_TEX_POOL_AHEAD_CHECK=1 (live): that reader first compares every byte of their storage with what each image was made of (slow)
static int shares_image(const tex_t *t);   // (below)
static _Atomic int g_la_expect;
void vka_tex_pool_expect(void) { if (!atomic_load_explicit(&g_la_expect, memory_order_relaxed)) atomic_store_explicit(&g_la_expect, 1, memory_order_relaxed); }
uint64_t vka_rp_other_ns, vka_tex_la_ns;
typedef struct { uint64_t serial; uint32_t due; uint8_t look, again; } la_ent;   // due: ms; ~0: not again; again: how often its image was made here
static la_ent *g_la; static int g_lacap; static uint64_t g_la_b, g_la_t, g_la_first, g_la_last;   // by texture ID (the replay thread's); bytes of storage, ns, when the first and the last were made
static const void *la_span(const tex_t *t) {   // the tracked pool that sees the CPU's writes to t's storage
    unsigned pf = 0; int sp = 0;
    if (!t->pool || !VKA_ENV("DM_VK_TEX_TRACK", 1) || !nvn_pool_live(t->pool, &pf, &sp) || sp || (pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL))) return NULL;
    return nvn_dirty_span(t->mem, t->L.size);
}
static int la_kind(int id) {   // (caller holds g_tmu) a registered texture this may be done for at all
    if (id <= 0 || id >= g_ntreg || id >= (int)g_ntex_slots) return 0;
    const treg_ent *e = &g_treg[id]; const tex_t *t = &e->t; vka_fmt f;
    return t->serial && !e->img && !e->rel && t->mem && t->pool && t->L.size && t->d.samples <= 1 && t->d.target != NVN_TEXTURE_TARGET_BUFFER &&
           !(t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE)) && vka_fmt_of(t->d.format, &f) && compressed(&f);
}
static int la_ok(int id) {   // (caller holds nvn_pool_use and g_tmu) its storage may be read now
    const treg_ent *e = &g_treg[id]; const tex_t *t = &e->t; vka_fmt f; unsigned pf = 0; int sp = 0;
    const uint64_t g = nvn_pool_live(t->pool, &pf, &sp);
    if (!g || sp || (pf & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || (e->pgen && g != e->pgen) || !vka_fmt_of(t->d.format, &f)) return 0;
    if (map_get(t->serial) || shares_image(t) || gw_meets(t->mem, t->L.size) || dm_guest_unmapped((uintptr_t)t->mem, t->L.size)) return 0;
    if (!(pf & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) && !la_span(t)) return 0;
    const int m = storage_mode(t, t->mem, &f, cpuw_has(t->serial), 1);
    return (m == ST_TRACK || m == ST_FILL) && mem_any_g(t->mem, t->L.size);
}
static void pool_ahead(VkCommandBuffer cb) {   // vka_tex_prepare, on the replay thread, outside a pass; no lock held
    static uint64_t next, fit_at; static int fit, at;
    if (!atomic_load_explicit(&g_la_expect, memory_order_relaxed) || g_tl_pending <= 0 || !g_set || !cb || VKA_ENV("DM_VK_TEX_POOL_AHEAD", 1) <= 0) return;
    const uint64_t t0 = now_ns();
    if (t0 < next || vka_rp_other_ns > (uint64_t)VKA_ENV("DM_VK_TEX_POOL_AHEAD_BUSY_MS", 4) * 1000000ull) return;
    const int part_on = VKA_ENV("DM_VK_TEX_POOL_AHEAD_PART", 0) > 0; const int64_t whole_b = (int64_t)VKA_ENV("DM_VK_TEX_POOL_AHEAD_MIB", 1536) << 20, part_b = (int64_t)VKA_ENV("DM_VK_TEX_POOL_AHEAD_PART_MIB", 640) << 20;
    const uint64_t slice = (uint64_t)VKA_ENV("DM_VK_TEX_POOL_AHEAD_MS", 4) * 1000000ull; const uint32_t ms = (uint32_t)(t0 / 1000000ull), wait = (uint32_t)VKA_ENV("DM_VK_TEX_POOL_AHEAD_WAIT_MS", 1000);
    const int64_t again_b = (int64_t)VKA_ENV("DM_VK_TEX_POOL_AHEAD_AGAIN_MIB", 1024) << 20;
    int made = 0;
    nvn_pool_use(1); TMU_LOCK();
    if (g_lacap < g_ntreg) { la_ent *p = realloc(g_la, (size_t)g_ntreg * sizeof *p); if (p) { memset(p + g_lacap, 0, (size_t)(g_ntreg - g_lacap) * sizeof *p); g_la = p; g_lacap = g_ntreg; } }
    if (t0 >= fit_at) {   // (once a second)
        uint64_t all = 0; for (int i = 0; i < g_ntl; i++) if (g_tlflag[g_tlazy[i]] && la_kind(g_tlazy[i])) all += g_treg[g_tlazy[i]].t.L.size;
        const int64_t fr = pool_free_est(); const int now = fr < 0 ? 0 : fr - whole_b >= (int64_t)all ? 1 : part_on && fr - part_b >= (64 << 20) ? 2 : 0;
        static int nl, was = -1; if (all && now != was && nl++ < 32) VLOG("texture pool ahead: %d texture IDs wait for a shader that reads the pool by index, %.0f MiB of block-compressed storage, %.0f MiB free: %s (DM_VK_TEX_POOL_AHEAD, DM_VK_TEX_POOL_AHEAD_MIB %.0f)",
                                                                  g_tl_pending, all / 1048576.0, fr / 1048576.0, now == 2 ? "as many as fit made ahead of it" : now ? "made ahead of it" : "left to it", (now == 2 ? part_b : whole_b) / 1048576.0);
        if (all) was = now;
        fit = now; fit_at = t0 + 1000000000ull;
    }
    const int64_t floor_b = fit == 2 ? part_b : whole_b;
    for (int seen = 0; fit && seen < 8192 && g_ntl > 0; seen++) {
        if (at >= g_ntl) { at = 0; if (seen) break; }   // (the list's end: from its start the next time)
        const int id = g_tlazy[at++];
        if (!g_tlflag[id] || id >= g_lacap || !la_kind(id)) continue;
        la_ent *a = &g_la[id]; const uint64_t serial = g_treg[id].t.serial, size = g_treg[id].t.L.size;
        if (a->serial != serial) { *a = (la_ent){serial, ms + wait, 0, 0}; continue; }
        if (a->due == ~0u || (int32_t)(ms - a->due) < 0) continue;
        if (made && (now_ns() - t0 >= slice || size > (8u << 20))) { at--; break; }   // (a big one begins a slice)
        const int64_t fr = pool_free_est(), keep = a->again && again_b > floor_b ? again_b : floor_b;
        if (fr < 0 || fr - (int64_t)size < keep) { if (keep > floor_b) continue; at--; break; }   // (one made before needs more room: the others may go on)
        if (!la_ok(id)) { a->due = a->look >= 6 ? ~0u : ms + (1000u << a->look); a->look++; made++; continue; }   // (its storage was read for it: counted in the slice)
        // Once a registration, with DM_VK_TEX_POOL_AHEAD_PART=1 up to three times more, 10 s apart and with DM_VK_TEX_POOL_AHEAD_AGAIN_MIB (1024) left free: an image the budget let go
        // of waited for its use (a sports game: most of the 14,735 of the match's burst, behind 25 s of menus with 2.3 GiB free and the replay thread idle; run 452a)
        a->due = part_on && a->again < 3 ? ms + 10000u : ~0u; a->again++;
        g_tlflag[id] = 0; g_tl_pending--;
        nvn_pool_use(0);
        VkWriteDescriptorSet w; VkDescriptorImageInfo ii;
        g_lazy_all++; g_slot_batch++; t_la = 1;   // (as vka_tex_lazy_make; g_tmu is let go while the image is made)
        write_tex(id, cb, &w, &ii, 1);
        t_la = 0;
        if (ii.imageView) vk.vkUpdateDescriptorSets(V.dev, 1, &w, 0, NULL);
        g_lazy_all--; g_slot_batch--;
        made++; g_la_b += size; g_la_last = now_ns(); if (!g_la_n++) g_la_first = g_la_last;
        pthread_mutex_unlock(&g_tmu);
        nvn_pool_use(1); TMU_LOCK();   // (in this order: a pool's use is taken before the table lock)
        if (g_lacap < g_ntreg) break;
    }
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
    const uint64_t t1 = now_ns(); next = t1 + 8000000ull;
    if (made) g_la_t += t1 - t0;
    vka_tex_la_ns += t1 - t0;
}
// The pool's reader is here: what was made ahead of it, said; with DM_VK_TEX_POOL_AHEAD_CHECK=1 each one's storage compared with what its image was made of, and uploaded again if it differs
static void la_reader(VkCommandBuffer cb) {
    static int said, nl; if (g_la_n == said) return;
    const int before = said; said = g_la_n;
    if (nl++ < 16) VLOG("texture pool ahead: %d textures (%.0f MiB of storage) made in %.0f ms of the replay thread before a shader reads the pool by index, %d of them since its last; the first %.1f s before, the last %.1f s; %d IDs left to it (DM_VK_TEX_POOL_AHEAD)",
                        g_la_n, g_la_b / 1048576.0, g_la_t / 1e6, g_la_n - before, (now_ns() - g_la_first) / 1e9, (now_ns() - g_la_last) / 1e9, g_tl_pending);
    if (!la_check()) return;
    int n = 0, moved = 0, bad = 0;
    nvn_pool_use(1); TMU_LOCK();
    for (int i = 0; i < g_nlive; i++) {
        vka_img *im = g_live[i];
        if (!im->la || im->gpu_owned || !im->mem || !im->la_sum || im->tas || im->ast || img_pool_dead(im)) continue;
        n++; if (mem_hash_g(im->mem, im->L.size) == im->la_sum) continue;
        if (im->track && nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp)) moved++;   // (the tracker saw it: the submission's next look uploads it)
        else if (bad++ < 32) VRED("texture pool ahead: serial %llu %ux%u format %#x: its storage is not what its image was made of and no write to it was seen (%s): uploaded again (DM_VK_TEX_POOL_AHEAD_CHECK)",
                                  (unsigned long long)im->serial, im->d.width, im->d.height, im->d.format, im->track ? "tracked" : "not tracked");
        tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem;
        if (im->track) upload_tracked(im, &t, cb); else upload_fill(im, &t, cb);
    }
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
    VLOG("texture pool ahead: checked %d images against their storage: %d written since and seen, %d differ unseen (DM_VK_TEX_POOL_AHEAD_CHECK)", n, moved, bad);
}
// Every texture ID whose image waits for its first use made now, its slot written at once (update after bind): a shader that reads the pool by any index is about to run.
// Outside a render pass (the uploads)
// (The pending IDs prestaged together in groups first, DM_VK_TEX_LAZY_PREP, was tried and is gone: the groups of 2,790 textures pushed an adventure game out of memory, 70216553.
// Its pool is read by index at every draw: an area change makes 1,456-3,224 new textures in one frame here, 130-420 ms on the new-texture path in runs runs 91/92: the ASTC
// format scans with the staging copy 34-100 ms, the memory service's unpacks of their storage 128-211 ms, all on the replay thread)
// EglantinePS5 (DM_VK_TEX_LAZY_SORT, live, default 1; 0: in the order of their IDs, as before; DM_VK_TEX_LAZY_SORT_MIN, 64: from that many pending IDs on): the
// pending IDs in the order their storage lies in the guest's memory, and that storage given to the memory service as a list (eden_guest_ahead_begin,
// EDEN_CRAM_AHEAD, src/guest_memory_service.inc): its threads unpack the slots just ahead of this one. A sports game (run 379, 208.3 s) made
// 10,250 textures here in one frame of 3,545 ms, 2,743 ms of it in 2,280 of the service's faults on this thread: packed slots of 2 MiB unpacked one at a time, and
// again for the next texture that lay in them. Those of the same storage keep their order. The look-ahead (DM_VK_TEX_AHEAD) sees bound textures only, 163 of these
size_t eden_guest_ahead_begin(const void *const *hosts, const size_t *bytes, const unsigned *pos, size_t n) __attribute__((weak));
void eden_guest_ahead_at(unsigned pos) __attribute__((weak));
void eden_guest_ahead_end(void) __attribute__((weak));
typedef struct { uintptr_t at; int id, k; } lsort_ent;
static int lsort_cmp(const void *a, const void *b) {
    const lsort_ent *x = a, *y = b;
    return x->at != y->at ? (x->at < y->at ? -1 : 1) : x->k < y->k ? -1 : x->k > y->k;
}
static int shares_image(const tex_t *t) {   // (caller holds g_tmu) a new image of t is not made: one over its storage serves it (vka_tex_get_'s search; an ASTC texture takes that image's format there)
    vka_fmt f; if (!vka_fmt_of(t->d.format, &f)) return 0;
    for (int i = memidx_first((uintptr_t)t->mem); i < g_nidx && g_idx[i].lo == (uintptr_t)t->mem; i++) {
        vka_img *o = g_idx[i].im; vka_fmt g = f; if (f.astc_bw && o->f.astc_bw) ak_fmt(&g, ak_of(o->f.vk));
        if (same_shape(o, t, &g, 0) && !img_pool_dead(o)) return 1; }
    return 0;
}
static int lazy_sort(void) {   // caller holds g_tmu; 1: a list was begun (eden_guest_ahead_at, eden_guest_ahead_end are this thread's)
    const int min = VKA_ENV("DM_VK_TEX_LAZY_SORT_MIN", 64);
    if (!VKA_ENV("DM_VK_TEX_LAZY_SORT", 1) || g_tl_pending < (min < 2 ? 2 : min)) return 0;
    const uint64_t t0 = now_ns();
    lsort_ent *e = malloc((size_t)g_ntl * sizeof *e); if (!e) return 0;
    int n = 0;
    for (int i = 0; i < g_ntl; i++) {
        const int id = g_tlazy[i]; if (!g_tlflag[id]) continue;   // (made since)
        const uint8_t *mem = id < g_ntreg && g_treg[id].t.serial ? g_treg[id].t.mem : NULL; size_t len = 0;
        const uint8_t *b = mem ? dm_guest_run((uintptr_t)mem, 1, &len) : NULL;
        e[n] = (lsort_ent){b ? (uintptr_t)b : (uintptr_t)mem, id, n}; n++;
    }
    qsort(e, (size_t)n, sizeof *e, lsort_cmp);
    for (int i = 0; i < n; i++) g_tlazy[i] = e[i].id;
    g_ntl = n; free(e);
    int listed = 0;
    if (eden_guest_ahead_begin && eden_guest_ahead_at && eden_guest_ahead_end) {
        const void **h = NULL; size_t *sz = NULL; unsigned *pos = NULL; size_t m = 0, cap = 0; int ok = 1; uint64_t last = 0;
        for (int i = 0; i < n && ok; i++) {
            if (g_tlazy[i] >= g_ntreg) continue;
            const treg_ent *r = &g_treg[g_tlazy[i]]; if (!r->t.serial) continue;
            const tex_t *t = &r->t; int fl;
            // (as the look-ahead's, vka_tex_ahead_ids: storage an upload reads, in the guest's memory where it says)
            if (map_get(t->serial) || (t->pool && (pool_sparse(t->pool) || (r->pgen && nvn_pool_live(t->pool, NULL, NULL) != r->pgen)))) continue;
            const int rd = storage_read_ahead(r, &fl);   // (EglantinePS5, DM_VK_TEX_AHEAD_FLAGGED)
            // (not twice for a texture with two IDs, nor for one that will share an image over its storage: a slot nobody reads is not woken, it may be packed for the images)
            if (rd && (t->serial == last || shares_image(t))) { atomic_fetch_add_explicit(&g_lso_n[6], 1, memory_order_relaxed); continue; }
            last = t->serial;
            if (fl) { atomic_fetch_add_explicit(&g_lso_n[rd ? 2 : 4], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_lso_n[rd ? 3 : 5], t->L.size, memory_order_relaxed); }
            if (!rd) continue;
            for (uint64_t o = 0; o < t->L.size && ok; ) {
                size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)t->mem + o, (size_t)(t->L.size - o), &len);
                if (!len) break;   // (not the guest's memory)
                if (b) {
                    if (m == cap) {
                        const size_t c2 = cap ? cap * 2 : 4096; void *a1 = realloc(h, c2 * sizeof *h), *a2 = a1 ? realloc(sz, c2 * sizeof *sz) : NULL, *a3 = a2 ? realloc(pos, c2 * sizeof *pos) : NULL;
                        if (a1) h = a1;
                        if (a2) sz = a2;
                        if (a3) pos = a3;
                        if (!a3) { ok = 0; break; }
                        cap = c2;
                    }
                    h[m] = b; sz[m] = len; pos[m] = (unsigned)i; m++;
                }
                o += len;
            }
        }
        listed = ok && m && eden_guest_ahead_begin(h, sz, pos, m) != 0;
        free(h); free(sz); free(pos);
    }
    atomic_fetch_add_explicit(&g_lso_n[0], (uint64_t)n, memory_order_relaxed); atomic_fetch_add_explicit(&g_lso_n[1], now_ns() - t0, memory_order_relaxed);
    return listed;
}
// (EglantinePS5, DM_VK_UPLOAD_DEFER_SCAN) The burst's ASTC textures whose storage astc_bc1 will scan, in its order, for the helpers (ujs_scan). Caller holds g_tmu, owns the burst
static void lazy_scans(void) {
    if (!VKA_ENV("DM_VK_UPLOAD_DEFER_SCAN", 1) || !ascan_on() || !vka_astc_gpu_on() || atomic_load(&UJS.n)) return;
    uint32_t m = 0;
    for (int i = 0; i < g_ntl; i++) {
        const int id = g_tlazy[i]; if (id >= g_ntreg || !g_tlflag[id] || !g_treg[id].t.serial || g_treg[id].img) continue;
        const treg_ent *e = &g_treg[id]; const tex_t *t = &e->t; vka_fmt f;
        if (!t->mem || !t->pool || !t->L.size || t->L.size > UJS_MAX || ((uintptr_t)t->mem & 15) || t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_BUFFER ||
            !vka_fmt_of(t->d.format, &f) || !f.astc_bw || map_get(t->serial) || acopy_get((uintptr_t)t->mem) || pool_sparse(t->pool) ||
            (e->pgen && nvn_pool_live(t->pool, NULL, NULL) != e->pgen)) continue;
        if (m && g_ujs[m - 1].mem == t->mem) continue;   // (the same storage: its first texture's image or answer)
        if (m == g_ujscap) { const uint32_t c = g_ujscap ? g_ujscap * 2 : 4096; ujs_ent *p = realloc(g_ujs, c * sizeof *p); if (!p) break; g_ujs = p; g_ujscap = c; }
        g_ujs[m++] = (ujs_ent){t->mem, t->L.size, (unsigned)i};
    }
    if (!m) return;
    atomic_fetch_add_explicit(&g_ujs_n[0], m, memory_order_relaxed);
    atomic_store(&UJS.at, 0); atomic_store(&UJS.next, 0); atomic_store(&UJS.n, m);
}
// EglantinePS5: a burst's textures, known or new (the line of vka_tex_lazy_make's makes of 500 or more): how many IDs waited 0.1, 0.5 and 2 s before it (the time there was to
// make them ahead), and how many of the textures were there at the last burst already (their images went meanwhile). The waiting IDs' count, every 50 ms (tex_budget)
static struct { uint64_t t; int n; } g_tlh[64]; static unsigned g_tlh_n;   // (the replay thread's)
static void tl_note(void) { const uint64_t t = now_ns(); if (g_tlh_n && t - g_tlh[(g_tlh_n - 1) & 63].t < 50000000ull) return; g_tlh[g_tlh_n & 63].t = t; g_tlh[g_tlh_n++ & 63].n = g_tl_pending; }
static int tl_before(uint64_t now, uint64_t ago) { for (unsigned i = g_tlh_n; i && g_tlh_n - i < 64; i--) if (now - g_tlh[(i - 1) & 63].t >= ago) return g_tlh[(i - 1) & 63].n; return -1; }
void vka_tex_lazy_make(VkCommandBuffer cb) {
    la_reader(cb);   // (EglantinePS5, DM_VK_TEX_POOL_AHEAD)
    static uint64_t burst_top; uint64_t top = 0; int known = 0; const uint64_t burst_t = now_ns();
    TMU_LOCK(); tw_wake(); tw_take(); pthread_mutex_unlock(&g_tmu);   // (EglantinePS5, DM_VK_TEX_TARGET_WAIT_MIB)
    enum { BATCH = 64 }; VkWriteDescriptorSet w[BATCH]; VkDescriptorImageInfo ii[BATCH]; int nw = 0, made = 0;
    g_lw_burst = g_tl_pending >= 500;   // (EglantinePS5, DM_VK_LATE_WATCH)
    const int defer = uj_begin(cb, g_tl_pending);   // (EglantinePS5, DM_VK_UPLOAD_DEFER)
    TMU_LOCK();
    const uint64_t nz0[2] = {g_rel_nz[0], g_rel_nz[1]}, rf0 = g_oomr_n[0], nl0 = g_relid[1];
    const int ahead = lazy_sort();   // (EglantinePS5, DM_VK_TEX_LAZY_SORT)
    if (defer) lazy_scans();   // (EglantinePS5, DM_VK_UPLOAD_DEFER_SCAN)
    g_lazy_all++; g_slot_batch++;   // (EglantinePS5, DM_VK_SLOT_NULL: w's writes wait while write_tex lets g_tmu go)
    for (int k = 0; k < g_ntl; k++) {
        const unsigned at = defer ? uj_pos((unsigned)k) : (unsigned)k;
        if (ahead) eden_guest_ahead_at(at);
        if (defer) atomic_store_explicit(&UJS.at, (uint32_t)k, memory_order_relaxed);   // (EglantinePS5, DM_VK_UPLOAD_DEFER_SCAN)
        int id = g_tlazy[k];
        if (!g_tlflag[id]) continue;
        g_tlflag[id] = 0; g_tl_pending--;
        if (!g_treg[id].t.serial || id >= (int)(g_treg[id].img ? g_nimg_slots : g_ntex_slots)) continue;
        { const uint64_t s = g_treg[id].t.serial; if (s > top) top = s; if (s <= burst_top) known++; }
        write_tex(id, cb, &w[nw], &ii[nw], 1); made++;
        if (w[nw].pImageInfo->imageView) nw++;
        if (nw == BATCH) { vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL); nw = 0; }
    }
    g_ntl = 0;
    if (nw) vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL);
    g_slot_batch--; g_lazy_all--;
    g_tl_pool_made += (uint64_t)made;
    uint64_t deferred = g_tl_deferred, first = g_tl_first_use, pool = g_tl_pool_made;
    const uint64_t nz[2] = {g_rel_nz[0] - nz0[0], g_rel_nz[1] - nz0[1]}, rf = g_oomr_n[0] - rf0, nl = g_relid[1] - nl0;
    pthread_mutex_unlock(&g_tmu);
    if (defer) uj_end();   // (EglantinePS5, DM_VK_UPLOAD_DEFER: nothing is under way after this)
    if (ahead) eden_guest_ahead_end();
    g_lw_burst = 0;
    if (made >= 500) {
        static _Atomic int nb; if (atomic_fetch_add(&nb, 1) < 64)
            VLOG("texture burst: %d IDs' images made at once in %.0f ms for a shader that reads the pool by index; %d of their textures were there at the last burst; IDs that waited 0.1 / 0.5 / 2 s "
                 "before: %d / %d / %d (-1: not known; DM_VK_EVICT_POOL_HOLD); %llu IDs of finalized textures read the null view, %llu of them without a zero image made first (%.0f MiB of storage: "
                 "DM_VK_REL_IDS_NOZERO); %llu refused memory; images let go of and not yet back now %.0f MiB", made, (now_ns() - burst_t) / 1e6, known, tl_before(burst_t, 100000000ull), tl_before(burst_t, 500000000ull), tl_before(burst_t, 2000000000ull),
                 (unsigned long long)nl, (unsigned long long)nz[0], nz[1] / 1048576.0, (unsigned long long)rf, atomic_load(&g_dying) / 1048576.0);
        if (top > burst_top) burst_top = top;
    }
    static _Atomic int nlog; if (made && atomic_fetch_add(&nlog, 1) < 8)
        VLOG("texture pool IDs: %d images made for a shader that reads the pool by index (so far: %llu IDs waited for their first use, %llu made at a draw's use, %llu for pool-reading shaders)",
             made, (unsigned long long)deferred, (unsigned long long)first, (unsigned long long)pool);
}

