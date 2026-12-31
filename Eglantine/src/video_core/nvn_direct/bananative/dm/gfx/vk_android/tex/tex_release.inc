// tex_release.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// What the game does to a texture besides sampling it: finalizes it, writes it with the CPU, reads it back.
// Owns: the release of a serial and what its texture IDs show afterwards (rel_ids, tex_release_locked); the watch on one texture
//   size (DM_VK_TEX_WATCH, vka_tw_*); the read-backs of images (read_texels_gpu, vka_tex_writeback); the list of images the CPU
//   wrote (g_redo), uploaded again at the next submission (prep_redo, tex_ahead.inc).
// Lock: g_tmu. mtl_tex_release only queues the release under g_rqmu: the next holder of g_tmu applies it.
// Threads: the mtl_* functions are called from hle_nvn.c, on the game's threads too; the vka_* ones by the replay thread and the workers.
// Entry points: mtl_tex_release, mtl_tex_cpu_written, mtl_read_texels, mtl_deswizzle_guest, vka_img_written_at, vka_tex_writeback.
// Take care: a serial is never used again, but its texture IDs stay registered; they must not get an image of it back.

void mtl_tex_init(const tex_t *t) { (void)t; }
// EglantinePS5 (DM_VK_REL_IDS, read once, default 1; 0: as before): texture IDs whose texture the game finalized. A finalize lets the serial's image go, but the
// pool's registration of the ID stays (the game does not take IDs back: an adventure game leaves hundreds, "its pool was finalized after the registration"), and a
// registration makes its image whenever its slot is written again: at its first pool-reading draw when the texture was finalized before one came, and after
// every image let go of by the budget, the stale-target rule or a remake (ids_mark -> prep_tables -> vka_tex_lazy_make makes every pending ID). Such an image
// belongs to a serial no release will come for again (serials are never reused): it stayed until its ID was registered anew, a zero-shared allocation of its
// own for each shape of render target (oot-soak60: zero-shared allocations 64 MiB at 201 s, 298 at 321 s, 398 at 411 s, none of it ever given back) or an
// upload of whatever lies in the storage now. Now a release marks the IDs that name its serial (the ID index, DM_VK_TREG_INDEX), and write_tex, making an
// image for a marked ID:
//  - makes none that would hold nothing but zeros (DM_VK_REL_IDS_NOZERO, vka_tex_get_), or lets it go again at once when it holds nothing but zeros (a zero-shared image, or one whose first content was a clear: the GPU's content, which is
//    gone with the texture) and no other texture shares it: the ID reads the null view, zeros as well, and waits (rel 2, park_id) for an image of a live
//    texture over its storage in its shape, whose view it then takes (park_wake);
//  - keeps another live texture's image it came to share (same storage and shape) for the slot's view, without the serial's reference, so that image goes
//    with its own texture;
//  - keeps an image with content from the storage as before (a game that finalizes the texture object and goes on sampling its ID from pool memory it
//    kept finds its texels), marked orphan: counted in the "released IDs" line, and let go of only under the pool's floor (dead_evict_locked).
// A release does not write the slot: a submission recorded before it may still be on the GPU with the old view (as before)
static int rel_ids_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_REL_IDS", 1) != 0; return v; }
static void rel_ids(uint64_t serial) {   // caller holds g_tmu
    if (!serial || !rel_ids_on() || !treg_idx_on()) return;
    for (int id = treg_head(serial); id; id = g_tnx[id]) if (id < g_ntreg && g_treg[id].t.serial == serial && (!g_treg[id].rel || g_treg[id].rel == 4)) { g_treg[id].rel = g_treg[id].rel == 4 ? 2 : 1; g_relid[0]++; }   // (4: listed already, the null view stays)
}
static void rel_ids_null(uint64_t serial, int live) {   // caller holds g_tmu: the IDs that name the serial read the null view from now on; live: the texture may still be the game's (its IDs: 4)
    if (!serial || !treg_idx_on()) return;
    for (int id = treg_head(serial); id; id = g_tnx[id]) if (id < g_ntreg && g_treg[id].t.serial == serial) park_id(id, live && (!g_treg[id].rel || g_treg[id].rel == 4) ? 4 : 2);
}
// EglantinePS5 (DM_VK_FRAME_REC): the images the GPU wrote that went with their texture, by storage: one made with zeros in the same shape soon after has lost what the console keeps
static struct { const uint8_t *mem; uint64_t tick; int fmt; uint32_t w, h, layers; } g_grave[4096];
static unsigned grave_at(const vka_img *im) { return (unsigned)(((uint64_t)(uintptr_t)im->mem >> 8 ^ (uint64_t)im->w << 40 ^ (uint64_t)im->h << 52 ^ (uint64_t)im->f.vk << 30) * 0x9E3779B97F4A7C15ull >> 52); }
static void grave_put(const vka_img *im) { if (!vka_fr_live || !im->mem) return; g_grave[grave_at(im)] = (typeof(g_grave[0])){im->mem, g_tick, im->f.vk, im->w, im->h, im->layers}; }
static int grave_hit(const vka_img *im) {
    if (!im->mem) return 0; const typeof(g_grave[0]) *g = &g_grave[grave_at(im)];
    return g->mem == im->mem && g->fmt == (int)im->f.vk && g->w == im->w && g->h == im->h && g->layers == im->layers ? (int)(g_tick - g->tick < 65534 ? g_tick - g->tick + 1 : 65535) : 0; }
static void tex_release_locked(uint64_t serial) {   // caller holds g_tmu
    smap_ent *e = map_get(serial); vka_img *im = e ? e->im : NULL;
    if (img_check() && serial) {   // (EglantinePS5: DM_VK_IMG_CHECK)
        typeof(g_relx[0]) *x = &g_relx[relx_slot(serial)]; x->serial = serial; x->last = vka_fence_last(); x->at = vka_t_fence;
        if (im && im->refs == 1 && vka_par_busy()) { static _Atomic uint64_t n; if (chk_rate(&n))
            VRED("image check: texture serial %llu %ux%u format %#x released by the game: its image goes (its last reference; used for fence %llu, done %llu) while DM_VK_PAR worker segments are "
                 "queued or recording: one that names the serial makes it again from its storage (DM_VK_REL_DEFER=1)", (unsigned long long)serial, im->w, im->h, im->d.format,
                 (unsigned long long)im->ufence, (unsigned long long)vka_done()); }
    }
    if (im && im->refs == 1 && im->gpu_owned) { grave_put(im); VKA_FR(FR_FREE, VKA_FR_SHAPE(im), 0); }   // (EglantinePS5: DM_VK_FRAME_REC)
    if (e) map_del(serial);
    cpuw_take(serial, 0);
    if (im) unref_locked(im);
    rel_ids(serial);   // (EglantinePS5, DM_VK_REL_IDS)
    // (EglantinePS5: its 3D twin, vka_tex_id_view_3d, goes with it)
    if (!(serial & VKA_SERIAL_AS3D) && map_get(serial | VKA_SERIAL_AS3D)) tex_release_locked(serial | VKA_SERIAL_AS3D);
}
// EglantinePS5: from the game's thread (nvnTextureFinalize, ~21 a frame in a racing game's race, 14 us each behind the replay's uploads, on the main thread) the release
// waits in the registration queue, in order with the registrations, and the next holder of g_tmu applies it (DM_VK_TREG_QUEUE=0: at once). Serials are never reused.
void mtl_tex_release(tex_t *t) {
    static int queue = -1; if (queue < 0) queue = VKA_ENV("DM_VK_TREG_QUEUE", 1) != 0;
    if (queue && t->serial) {
        pthread_mutex_lock(&g_rqmu);
        if (g_nrq == g_rqcap) { int c = g_rqcap ? g_rqcap * 2 : 256; treg_q *n2 = realloc(g_rq, (size_t)c * sizeof *g_rq); if (!n2) { pthread_mutex_unlock(&g_rqmu); goto locked; } g_rq = n2; g_rqcap = c; }
        treg_q *e = &g_rq[g_nrq++]; memset(e, 0, sizeof *e); e->id = -1; e->t.serial = t->serial; e->rf = vka_fence_last();
        tgen_bump(0, t->serial);   // (EglantinePS5: every memo entry misses from now, see vm_hit; but its log step names the serial, so the entries of other serials' IDs hold: vm_recheck_log)
        atomic_store_explicit(&g_rq_pending, 1, memory_order_release);
        pthread_mutex_unlock(&g_rqmu);
        return;
    }
locked:
    TMU_LOCK();
    rel_take(t->serial, vka_fence_last());
    pthread_mutex_unlock(&g_tmu);
}
// Linear textures the GPU wrote in this submission. Metal makes a linear texture on the pool buffer, so what the GPU renders there is in guest memory for the CPU to read
// (agl reads small linear render targets back on the CPU, such as a 1x1 R16F one in a digging game's level); here the image is copied back into the storage
static vka_img **g_wb; static int g_nwb, g_wbcap;
// EglantinePS5 (diagnosis, DM_VK_TEX_WATCH=<width>x<height>, default unset = off): what happens to the textures of that size, each line starting with "tex watch": at most
// TW_LINES events (GPU writes with their source line, copies, clears, dispatches that bind one or a storage buffer over it, copies back, the CPU's page writes and what
// was decided), and every 300 frames, and in the first 20 frames that wrote one, how many bytes are set in the whole image as the GPU has it ("IMAGE") and in a linear
// one's storage ("STORAGE"), with the first and last row that has any
enum { TW_LINES = 600, TW_MAX = 4 };
static int g_tw_w, g_tw_h; static _Atomic int g_tw_n; static int g_tw_new; static vka_span g_tw_mem; static _Atomic int g_tw_wait;
static struct { uint64_t serial, off; uint32_t row, h; const uint8_t *mem; size_t st; } g_tws[TW_MAX]; static int g_ntws;
int vka_tw_on(void) {
    static int v = -1; if (v >= 0) return v;
    const char *e = getenv("DM_VK_TEX_WATCH"); v = e && sscanf(e, "%dx%d", &g_tw_w, &g_tw_h) == 2 && g_tw_w > 0 && g_tw_h > 0;
    if (v) VLOG("tex watch: on, textures of %dx%d", g_tw_w, g_tw_h);
    return v;
}
int vka_tw_is(const nvn_texdesc *d) { return vka_tw_on() && (int)d->width == g_tw_w && (int)d->height == g_tw_h; }
uint64_t vka_tw_at(uint64_t lo, uint64_t n) {   // the serial of a watched texture whose storage meets [lo, lo + n), 0 = none
    uint64_t s = 0; if (!lo) return 0;
    TMU_LOCK();
    for (int i = 0; i < g_nlive && !s; i++) { const vka_img *im = g_live[i]; const uint64_t a = (uint64_t)(uintptr_t)im->mem; if (a && a < lo + n && a + im->L.size > lo && vka_tw_is(&im->d)) s = im->serial; }
    pthread_mutex_unlock(&g_tmu);
    return s;
}
void vka_tw_say(uint64_t serial, const char *fmt, ...) {
    const int k = atomic_fetch_add(&g_tw_n, 1); if (k >= TW_LINES) { if (k == TW_LINES) VLOG("tex watch: %d events, no more are logged (the byte counts go on)", TW_LINES); return; }
    uint64_t vka_frame(void); char b[400]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    VLOG("tex watch: frame %llu serial %llu: %s", (unsigned long long)vka_frame(), (unsigned long long)serial, b);
}
void vka_tw_dispatch(uint64_t key, const vka_res *r, int n, int x, int y, int z) {
    for (int i = 0; i < n; i++) {
        const char *rw = r[i].flags & DMSH_VK_BF_RW ? "WRITTEN" : "only read"; uint64_t s = 0;
        if (r[i].what == VKA_R_BUF) { if (r[i].desc == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && (s = vka_tw_at(r[i].addr, r[i].size ? r[i].size : 1))) vka_tw_say(s, "dispatch %016llx (%d,%d,%d) binding %u: a storage buffer %#llx+%#llx over its storage, %s", (unsigned long long)key, x, y, z, r[i].binding, (unsigned long long)r[i].addr, (unsigned long long)r[i].size, rw); continue; }
        if ((r[i].what != VKA_R_TEX && r[i].what != VKA_R_IMG && r[i].what != VKA_R_TBUF) || r[i].tid <= 0) continue;
        TMU_LOCK(); if (r[i].tid < g_ntreg && g_treg[r[i].tid].t.serial && vka_tw_is(&g_treg[r[i].tid].t.d)) s = g_treg[r[i].tid].t.serial; pthread_mutex_unlock(&g_tmu);
        if (s) vka_tw_say(s, "dispatch %016llx (%d,%d,%d) binding %u: texture ID %d as %s", (unsigned long long)key, x, y, z, r[i].binding, r[i].tid, r[i].what == VKA_R_IMG ? (r[i].flags & DMSH_VK_BF_RW ? "a shader image, WRITTEN" : "a shader image, only read") : r[i].what == VKA_R_TBUF ? "a texel buffer" : "a sampled texture");
    }
}
static void tw_count(const char *what, uint64_t serial, const uint8_t *p, size_t st, uint32_t row, uint32_t h, uint64_t f) {
    uint64_t set = 0; uint32_t a = 0, b = 0; static uint8_t t[65536]; if (row > sizeof t) row = sizeof t;
    for (uint32_t y = 0; y < h; y++) { g_copy(t, p + (size_t)y * st, row); uint64_t k = 0; for (uint32_t x = 0; x < row; x++) k += t[x] != 0; if (k) { if (!set) a = y; b = y; set += k; } }
    if (set) VLOG("tex watch: %s of serial %llu, recorded at frame %llu: %llu bytes set, rows %u to %u", what, (unsigned long long)serial, (unsigned long long)f, (unsigned long long)set, a, b);
    else VLOG("tex watch: %s of serial %llu, recorded at frame %llu: ALL ZERO", what, (unsigned long long)serial, (unsigned long long)f);
}
static void tw_report(void *arg) {
    for (int i = 0; i < g_ntws; i++) {
        tw_count("IMAGE", g_tws[i].serial, (const uint8_t *)g_tw_mem.ptr + g_tws[i].off, g_tws[i].row, g_tws[i].row, g_tws[i].h, (uint64_t)(uintptr_t)arg);
        TMU_LOCK(); const smap_ent *e = map_get(g_tws[i].serial); const int live = e && e->im && e->im->mem == g_tws[i].mem; pthread_mutex_unlock(&g_tmu);
        if (live && g_tws[i].st) { nvn_pool_use(1); if (vka_addr((uint64_t)(uintptr_t)g_tws[i].mem, g_tws[i].st * (g_tws[i].h - 1) + g_tws[i].row, NULL, NULL, NULL)) tw_count("STORAGE", g_tws[i].serial, g_tws[i].mem, g_tws[i].st, g_tws[i].row, g_tws[i].h, (uint64_t)(uintptr_t)arg); nvn_pool_use(0); }
    }
    atomic_store(&g_tw_wait, 0);
}
void vka_tw_commit(VkCommandBuffer cb, uint64_t fence) {   // at a submission's end, before the copies back; no pass is open
    uint64_t vka_frame(void); static uint64_t next; static int early; const uint64_t f = vka_frame();
    if (atomic_load(&g_tw_wait) || !(f >= next || (g_tw_new && early < 20))) return;
    if (g_tw_new) early++;
    g_tw_new = 0; next = f + 300; g_ntws = 0; uint64_t off = 0;
    static VkBufferImageCopy c[TW_MAX]; static VkImage img[TW_MAX];
    TMU_LOCK();
    for (int i = 0; i < g_nlive && g_ntws < TW_MAX; i++) { const vka_img *im = g_live[i];
        if (!vka_tw_is(&im->d) || !im->inited || im->rs || im->samples > 1 || im->f.kind >= 3 || im->f.bw != 1) continue;
        const uint32_t row = im->w * im->f.bpb; const uint64_t n = (uint64_t)row * im->h; if (off + n > 64ull << 20) break;
        const int lin = (im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) && im->mem && !im->tall && !im->f.fx && !im->scaled;
        c[g_ntws] = (VkBufferImageCopy){.bufferOffset = off, .imageSubresource = {im->aspect, 0, 0, 1}, .imageExtent = {im->w, im->h, 1}}; img[g_ntws] = im->img;
        g_tws[g_ntws].serial = im->serial; g_tws[g_ntws].off = off; g_tws[g_ntws].row = row; g_tws[g_ntws].h = im->h; g_tws[g_ntws].mem = im->mem; g_tws[g_ntws].st = !lin ? 0 : im->d.stride ? im->d.stride : row;
        g_ntws++; off += (n + 255) & ~255ull; }
    pthread_mutex_unlock(&g_tmu);
    static int st; if (!g_ntws || st < 0) return;
    if (!st) { st = vka_static(64ull << 20, 256, &g_tw_mem) ? 1 : -1; if (st < 0) { VRED("tex watch: no memory for the images' bytes: the events alone"); return; } }
    vka_barrier(cb);
    for (int i = 0; i < g_ntws; i++) { c[i].bufferOffset += g_tw_mem.off; vk.vkCmdCopyImageToBuffer(cb, img[i], VK_IMAGE_LAYOUT_GENERAL, g_tw_mem.buf, 1, &c[i]); }
    atomic_store(&g_tw_wait, 1); vka_after(fence, tw_report, (void *)(uintptr_t)f);
}
void vka_img_written_at(vka_img *im, const char *file, int line) {
    if (!im) return;
    TMU_LOCK();
    // A zero-shared image must have memory of its own before any write (vka_tex_own at the write's site): this one did not, so every image sharing its memory sees the write
    if (im->m.z) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("zero-shared image serial %llu %ux%u format %#x written at %s:%d without memory of its own (a write path without vka_tex_own): the images that share its memory see the write",
                                                                            (unsigned long long)im->serial, im->w, im->h, im->d.format, file, line); }
    if (!im->gpu_owned && im->m.size >= big_min()) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64)   // large images: the first GPU write (DM_VK_BIGIMG_MB)
        VLOG("large image serial %llu %ux%u layers %u format %#x (%.1f MiB): first GPU write at frame %llu (%s:%d), sampled by %u draws before, %u other textures over its storage", (unsigned long long)im->serial,
             im->w, im->h, im->layers, im->d.format, im->m.size / 1048576.0, (unsigned long long)vka_frame(), file, line, im->nsamp, im->novl); }
    if (__builtin_expect(vka_tw_on(), 0) && vka_tw_is(&im->d)) { g_tw_new = 1; vka_tw_say(im->serial, "a GPU write of its image (%s:%d)%s%s", file, line, im->gpu_owned ? "" : ", the first", im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET) ? "; linear" : ""); }
    im->gpu_owned = 1; im->gw_other = 1; im->lin_back = 0;
    if ((im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) && im->mem && !im->wb_pending && im->samples == 1 && im->f.kind < 3 && im->f.bw == 1) {
        // (EglantinePS5: a texture stored in a wider format, fmt_of_slow: the image's texels are not the storage's, and the copy back is the GPU's, with no place
        // to narrow them; left out, where a raw copy would write past each row of the game's memory)
        if (__builtin_expect(im->f.fx, 0)) { VRED_ONCE("linear texture serial %llu (format %#x, stored as VkFormat %d) written by the GPU: its content is not copied back into its storage yet (no conversion on the GPU): the CPU reads what the storage held",
                                                       (unsigned long long)im->serial, im->d.format, im->f.vk); pthread_mutex_unlock(&g_tmu); return; }
        if (__builtin_expect(im->tall, 0)) { VRED_ONCE("tall texture serial %llu (made at half its height) written by the GPU: not copied back into its storage, and the CPU's later writes are not seen", (unsigned long long)im->serial); pthread_mutex_unlock(&g_tmu); return; }
        if (g_nwb == g_wbcap) { g_wbcap = g_wbcap ? 2 * g_wbcap : 32; g_wb = realloc(g_wb, (size_t)g_wbcap * sizeof *g_wb); }
        im->wb_pending = 1; im->refs++; g_wb[g_nwb++] = im;
    }
    pthread_mutex_unlock(&g_tmu);
}
void vka_tex_writeback(VkCommandBuffer cb) {
    TMU_LOCK();
    int any = 0;
    for (int i = 0; i < g_nwb; i++) {
        vka_img *im = g_wb[i]; im->wb_pending = 0;
        uint32_t bpb = im->f.bpb, h = im->h; size_t row = im->d.stride ? im->d.stride : (size_t)im->w * bpb;
        VkBuffer b; VkDeviceSize o;
        if (row % bpb || !vka_addr((uint64_t)(uintptr_t)im->mem, (uint64_t)row * (h - 1) + (uint64_t)im->w * bpb, &b, &o, NULL) || o % (bpb % 4 ? 4 * bpb : bpb)) {
            VRED_ONCE("linear texture serial %llu (format %#x, row %zu) cannot be copied back into its storage: the CPU reads what it held", (unsigned long long)im->serial, im->d.format, row); unref_locked(im); continue; }
        if (!any) { vka_barrier(cb); any = 1; }
        VkBufferImageCopy c = {o, (uint32_t)(row / bpb), h, {im->aspect, 0, 0, 1}, {0, 0, 0}, {im->w, h, 1}};
        vk.vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, b, 1, &c); im->lin_back = 1;
        if (__builtin_expect(vka_tw_on(), 0) && vka_tw_is(&im->d)) vka_tw_say(im->serial, "its image copied back over its storage (all of it)");
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOG("linear texture serial %llu %ux%u format %#x: the GPU's content copied back into its storage", (unsigned long long)im->serial, im->w, h, im->d.format);
        unref_locked(im);
    }
    g_nwb = 0;
    pthread_mutex_unlock(&g_tmu);
}
// EglantinePS5 (vka_exec.c copy_bt): a buffer → texture copy into an image stored in a wider format than its texture's (vka_fmt.fx, fmt_of_slow: a digging game's
// RGB32F and A2B10G10R10 SNORM textures on the PS5's RADV). The copy is the GPU's and moves raw bytes, which here are not the image's texels: the buffer's bytes as the
// GPU will see them (gw_content: the buffer copies, fills and updates recorded so far applied; what a shader or a texture → buffer copy writes in this submission is
// not known here and is read as memory holds it) are widened on the CPU into scratch memory (fx_rows) and copied from there. stride / img_stride: SetCopyRowStride /
// SetCopyImageStride (0: packed); sub, off, ext: the image's part, as the copy's region names it. 0 = nothing copied
int vka_tex_fx_b2t(vka_img *im, VkCommandBuffer cb, uint64_t src, size_t stride, size_t img_stride, const VkImageSubresourceLayers *sub, VkOffset3D off, VkExtent3D ext) {
    const vka_fmt *f = &im->f; const size_t g = fx_gbpb(f->fx), gw = (size_t)ext.width * g, rows = ext.height, nz = (size_t)sub->layerCount * ext.depth;
    const size_t row = stride ? stride : gw, img = img_stride ? img_stride : row * rows, pitch = (size_t)ext.width * f->bpb;
    if (!gw || !rows || !nz || row < gw || img < row * (rows - 1) + gw) { VRED_ONCE("buffer → texture copy into format %#x: row stride %zu / image stride %zu too small for %ux%u texels of %zu bytes: skipped", im->d.format, row, img, ext.width, ext.height, g); return 0; }
    const uint64_t span = (uint64_t)img * (nz - 1) + (uint64_t)row * (rows - 1) + gw;
    VkBuffer b; VkDeviceSize o;
    if (!vka_addr_np(src, span, &b, &o, VKA_NP_COPY)) { static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 8) VRED("buffer → texture copy source at %#llx (%llu bytes) is not in placed guest RAM", (unsigned long long)src, (unsigned long long)span); return 0; }
    vka_span s; if (!vka_scratch(pitch * rows * nz, 16, &s)) return 0;
    uint64_t seen; TMU_LOCK(); uint8_t *c = gw_content((const uint8_t *)(uintptr_t)src, span, &seen); pthread_mutex_unlock(&g_tmu);
    if (!c) { if (!(c = malloc(span))) return 0; g_read(c, (const uint8_t *)(uintptr_t)src, span); }   // (no pending write over it: memory as it is, through the backing)
    for (size_t z = 0; z < nz; z++) fx_rows(f->fx, s.ptr + z * rows * pitch, pitch, c + z * img, row, ext.width, rows);
    free(c);
    const VkBufferImageCopy rg = {s.off, 0, 0, *sub, off, ext};   // (rows and layers packed in the staging)
    vk.vkCmdCopyBufferToImage(cb, s.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOG("texture serial %llu format %#x (stored as VkFormat %d): a buffer → texture copy of %ux%u texels converted on the CPU", (unsigned long long)im->serial, im->d.format, f->vk, ext.width, ext.height);
    return 1;
}
// Lichii: CPU texture reads (nvnTextureReadTexels / ReadTexelsStrided, hle_nvn.c read_texels), region r of level / layer0 into dst with row / img byte strides. A texture
// the GPU wrote is read back from its image (the call waited for the GPU first: nvn_dispatch.c nvn_direct_call_blocks); any other has its content in its storage, read there
// undoing its layout, on the calling thread (after nxnative's mtl_read_texels, MIT)
static int read_texels_gpu(vka_img *im, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img, int bw, int bh, int bpb) {
    uint32_t lv = level;
    // EglantinePS5: a texture stored in a wider format (fmt_of_slow), asked for in its own texel size: the image's texels read back and narrowed (fx_pack_rows). Asked
    // for in the image's texel size (vka_tex_rt_dump), raw as any other
    const int pack = im->f.fx && im->f.bpb != bpb && (int)fx_gbpb(im->f.fx) == bpb;
    if (im->samples > 1 || im->scaled || im->tall || im->f.astc_bw || (im->f.bpb != bpb && !pack) || im->f.bw != bw || im->f.bh != bh || !vka_img_lv(im, &lv)) return 0;
    VkImageAspectFlags asp = im->f.kind < 3 ? VK_IMAGE_ASPECT_COLOR_BIT : im->f.vk == VK_FORMAT_D16_UNORM || im->f.vk == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT
                           : im->f.vk == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0;   // (a packed depth-stencil one: its buffer layout interleaves what Vulkan copies by aspect)
    const int is3d = im->d.target == NVN_TEXTURE_TARGET_3D, nz = r->depth > 0 ? r->depth : 1;
    if (!asp || (!is3d && layer0 + (uint32_t)r->zoffset + (uint32_t)nz > im->layers)) return 0;
    const size_t wi = (size_t)((r->width + bw - 1) / bw) * (size_t)im->f.bpb, hb = (size_t)((r->height + bh - 1) / bh);   // (wi: a row of the image's blocks; wb below, of the caller's: the same but for pack)
    const size_t wb = (size_t)((r->width + bw - 1) / bw) * (size_t)bpb;
    vcap_hbuf h; if (!vcap_hbuf_make(&h, wi * hb * (size_t)nz)) return 0;
    VkCommandBuffer cb = vcap_cb_begin(); int ok = 0;
    if (cb) {
        VkBufferImageCopy c = {0, 0, 0, {asp, lv, is3d ? 0 : layer0 + (uint32_t)r->zoffset, is3d ? 1 : (uint32_t)nz}, {r->xoffset, r->yoffset, is3d ? r->zoffset : 0},
                               {(uint32_t)r->width, (uint32_t)r->height, is3d ? (uint32_t)nz : 1}};
        vk.vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, h.b, 1, &c);
        if ((ok = vcap_cb_run(cb, &h, im)))   // (a 30 s timeout keeps h and im until the GPU is done: the free below then frees nothing)
            for (int z = 0; z < nz; z++) {
                if (__builtin_expect(pack, 0)) { fx_pack_rows(im->f.fx, dst + (size_t)z * img, row, h.p + (size_t)z * hb * wi, wi, (uint32_t)r->width, hb); continue; }
                for (size_t y = 0; y < hb; y++) memcpy(dst + (size_t)z * img + y * row, h.p + ((size_t)z * hb + y) * wb, wb);
            }
    }
    vcap_hbuf_free(&h);
    return ok;
}
static void read_texels_storage(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img, int bw, int bh, int bpb) {
    const int is3d = t->d.target == NVN_TEXTURE_TARGET_3D, nz = r->depth > 0 ? r->depth : 1;
    const size_t wb = (size_t)((r->width + bw - 1) / bw) * (size_t)bpb, hb = (size_t)((r->height + bh - 1) / bh), x0 = (size_t)(r->xoffset / bw) * (size_t)bpb, y0 = (size_t)(r->yoffset / bh);
    if (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) {   // one level of rows of its stride
        const size_t srow = t->d.stride ? t->d.stride : (size_t)((t->d.width + (uint32_t)bw - 1) / (uint32_t)bw) * (size_t)bpb;
        if (level || layer0 + (unsigned)r->zoffset || nz != 1 || x0 + wb > srow || (y0 + hb) * srow > t->L.size) {
            VRED_ONCE("ReadTexels of a linear texture outside its one level of rows (%ux%u format %#x, stride %zu): zeros", t->d.width, t->d.height, t->d.format, srow);
            for (int z = 0; z < nz; z++) for (size_t y = 0; y < hb; y++) memset(dst + (size_t)z * img + y * row, 0, wb);
            return;
        }
        for (size_t y = 0; y < hb; y++) g_copy(dst + y * row, t->mem + (y0 + y) * srow + x0, wb);   // (EglantinePS5, DM_VK_GUEST_READ_DIRECT=3: through the backing)
        return;
    }
    // A sparse pool's texture through a copy of its page table's memory, unmapped pages as 0 (its own address range is inaccessible where nothing is mapped)
    const uint8_t *mem = t->mem; uint8_t *part = NULL; nvn_src_pages gpb = {0}; const nvn_src_pages *gp = NULL;
    if (pool_sparse(t->pool)) {
        if (!(part = malloc(t->L.size ? t->L.size : 1))) return;
        nvn_sparse_copy(t->pool, part, (uint64_t)(uintptr_t)t->mem, t->L.size); mem = part;
    } else gp = gsrc_pages(t->mem, t->L.size, GDP_READ, &mem, &gpb);   // (EglantinePS5, DM_VK_GUEST_READ_DIRECT: through the backing, or its page table)
    const uint32_t lw = t->d.width >> level ? t->d.width >> level : 1, lh = t->d.height >> level ? t->d.height >> level : 1, lz = is3d ? (t->d.depth >> level ? t->d.depth >> level : 1) : 1;
    const size_t lp = (size_t)((lw + (uint32_t)bw - 1) / (uint32_t)bw) * (size_t)bpb, lr = (lh + (uint32_t)bh - 1) / (uint32_t)bh;
    // EglantinePS5 (DM_VK_READ_REGION, default 1): a small region (at most a quarter of its level) by its bytes' places in the storage,
    // as WriteTexels writes one (hle_nvn.c write_region_bl), without decoding the whole level for it
    if (VKA_ENV("DM_VK_READ_REGION", 1) && r->zoffset >= 0 && wb * hb * (size_t)nz <= lp * lr * (is3d ? lz : (size_t)nz) / 4) {
        int z = 0;
        if (is3d) { if (!nvn_deswizzle_region(&t->d, level, 0, mem, gp, (uint32_t)x0, (uint32_t)y0, (uint32_t)r->zoffset, wb, hb, (size_t)nz, dst, row, img)) z = nz; }
        else while (z < nz && !nvn_deswizzle_region(&t->d, level, layer0 + (unsigned)(r->zoffset + z), mem, gp, (uint32_t)x0, (uint32_t)y0, 0, wb, hb, 1, dst + (size_t)z * img, row, img)) z++;
        if (z == nz) { free(part); free((void *)gpb.pg); return; }   // (else outside the level: as before)
    }
    uint8_t *lin = malloc(lp * lr * lz);
    for (int z = 0; lin && z < nz; z++) {
        const unsigned layer = is3d ? 0 : layer0 + (unsigned)(r->zoffset + z);
        if ((!is3d || !z) && deswz(&t->d, level, layer, mem, gp, lin, lp)) { VRED_ONCE("ReadTexels: texture %ux%u format %#x target %d not decodable from its storage", t->d.width, t->d.height, t->d.format, t->d.target); break; }
        const uint8_t *src = lin + (is3d ? (size_t)(r->zoffset + z) * lp * lr : 0);
        for (size_t y = 0; y < hb; y++) memcpy(dst + (size_t)z * img + y * row, src + (y0 + y) * lp + x0, wb);
    }
    free(lin); free(part); free((void *)gpb.pg);
}
// EglantinePS5 (nvn_obj.h): nvn_deswizzle of a texture's storage through the backing (DM_VK_GUEST_READ_DIRECT: in one run, or through its page table): the NaN scan's dump.
// A virtual pool's storage and memory that is not the guest's: at t->mem, as before
int mtl_deswizzle_guest(const tex_t *t, unsigned level, unsigned layer, void *dst, size_t pitch) {
    const uint8_t *src; nvn_src_pages gpb; const nvn_src_pages *gp = gsrc_pages(t->mem, t->L.size, GDP_READ, &src, &gpb);
    const int r = deswz(&t->d, level, layer, src, gp, dst, pitch);
    if (gp) free((void *)gp->pg);
    return r;
}
// Lichii: DM_VK_RTDUMP=<present>:<dir> (diagnostic): at the first present's fill from that one on at which the GPU has done everything submitted before it (0: not yet), level 0 / layer 0 of every colour image the GPU has
// written is read back into <dir>/rt-<serial>-<w>x<h>-nvn<format>-vk<VkFormat>.raw (rows packed, as tools/nx2 can convert), for finding the first wrong render target of a frame
uint64_t vka_tex_rt_dump_budget;   // (EglantinePS5, nvn_present.c nvn_direct_rtdump_request) bytes one dump may write (0: all): images that no longer fit are left out and counted
int vka_tex_rt_dump(const char *dir) {
    // Every submission handed to the GPU so far done on every queue (completion in fence order, vka_done), or nothing is read. Not waited for here: on the replay
    // worker a submission handed earlier may wait for an event a later job signals, which this thread would hold back; the caller tries again at a later present
    const uint64_t last = vka_fence_queued();
    if (vka_hung() || vka_done() < last) return 0;
    TMU_LOCK();
    vka_img **l = malloc(sizeof *l * (size_t)(g_nlive ? g_nlive : 1)); int n = 0;
    for (int i = 0; l && i < g_nlive; i++) { vka_img *im = g_live[i];
        if (im->gpu_owned && im->f.kind < 3 && im->samples == 1 && !im->scaled && im->f.bw == 1 && (im->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT))) { im->refs++; l[n++] = im; } }
    pthread_mutex_unlock(&g_tmu);
    int ok = 0, left_out = 0; uint64_t wrote = 0;
    for (int i = 0; i < n; i++) { vka_img *im = l[i];
        const int nz = im->d.target == NVN_TEXTURE_TARGET_3D ? (int)im->depth : 1;   // (a 3D image whole: its slices one after the other)
        NVNcopyRegion r = {0, 0, 0, (int)im->w, (int)im->h, nz}; size_t row = (size_t)im->w * im->f.bpb, bytes = row * im->h;
        if (vka_tex_rt_dump_budget && wrote + (uint64_t)bytes * (uint64_t)nz > vka_tex_rt_dump_budget) { left_out++; vka_tex_drop(im); continue; }
        wrote += (uint64_t)bytes * (uint64_t)nz;
        uint8_t *buf = malloc(bytes * (size_t)nz);
        if (buf && read_texels_gpu(im, 0, 0, &r, buf, row, bytes, 1, 1, im->f.bpb)) {
            char fn[512]; snprintf(fn, sizeof fn, "%s/rt-%llu-%ux%u%s%.0d-nvn%x-vk%d.raw", dir, (unsigned long long)im->serial, im->w, im->h, nz > 1 ? "x" : "", nz > 1 ? nz : 0, im->d.format, im->f.vk);
            FILE *fo = fopen(fn, "wb"); if (fo) { fwrite(buf, 1, bytes * (size_t)nz, fo); fclose(fo); ok++; } }
        free(buf); vka_tex_drop(im); }
    free(l);
    VLOG("DM_VK_RTDUMP: %d of %d GPU-written colour images read back into %s (%d left out over the dump's %llu MiB)", ok, n, dir, left_out, (unsigned long long)(vka_tex_rt_dump_budget >> 20));
    return 1;
}
void mtl_read_texels(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img) {
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb || !t->mem || r->width <= 0 || r->height <= 0 || r->xoffset < 0 || r->yoffset < 0 || level >= t->d.levels) {
        VRED_ONCE("ReadTexels of texture %ux%u format %#x: unknown format, no storage or region out of range; nothing read", t->d.width, t->d.height, t->d.format); return; }
    vka_img *im = vka_tex_acquire(t->serial);
    const int gpu = im && im->gpu_owned, ok = gpu && read_texels_gpu(im, level, layer0, r, dst, row, img, bw, bh, bpb);
    vka_tex_drop(im);
    if (ok) return;
    if (gpu) VRED_ONCE("ReadTexels of GPU-written texture serial %llu (format %#x): its image cannot be copied as NVN lays it out (multisampled, at the render scale, ASTC as BC, packed depth-stencil "
                       "or another block size): read from its storage, which lacks the GPU's writes", (unsigned long long)t->serial, t->d.format);
    const uint64_t t0 = now_ns();
    read_texels_storage(t, level, layer0, r, dst, row, img, bw, bh, bpb);
    const uint64_t took = now_ns() - t0; static _Atomic int told;
    if (took > 2000000 && atomic_fetch_add_explicit(&told, 1, memory_order_relaxed) < 24)
        VLOG("the game's read of %dx%dx%d at %d,%d,%d of level %u of texture %ux%ux%u format %#x target %d (%.1f MiB of storage) took %.1f ms (ReadTexels; DM_VK_READ_REGION)",
             r->width, r->height, r->depth, r->xoffset, r->yoffset, r->zoffset, level, t->d.width, t->d.height, t->d.depth, t->d.format, t->d.target, (double)t->L.size / 1048576.0, took / 1e6);
}
int mtl_tex_gpu_owned(uint64_t serial) {   // hle_nvn.c nvn_ft_poll: the GPU has written the image (render target, copy or clear destination)
    TMU_LOCK(); smap_ent *e = map_get(serial); int r = e && e->im && e->im->gpu_owned; pthread_mutex_unlock(&g_tmu); return r;
}
void mtl_pkg_stats(uint64_t *uploads, uint64_t *reuploads) { if (uploads) *uploads = g_st_up[ST_TRACK] + g_st_up[ST_FILL] + g_st_up[ST_SPARSE]; if (reuploads) *reuploads = g_reup; }
// The CPU wrote the texture's storage: uploaded at its first use, or again at the next submission unless the GPU has written it since (then the GPU's content wins)
static uint64_t *g_redo; static int g_nredo, g_redocap;
// EglantinePS5: WriteTexels of the whole of a texture with one level and one layer replaces all the GPU wrote into it, so its storage is its content again. The
// write was dropped: a texture the game had once cleared or copied into on the GPU kept that for good. Only an image that stands for this storage alone
void mtl_tex_cpu_replaced(const tex_t *t, const NVNcopyRegion *r) {
    if (t->d.target != NVN_TEXTURE_TARGET_2D || t->d.levels > 1 || r->xoffset || r->yoffset || r->zoffset) return;
    if ((uint32_t)r->width != t->d.width || (uint32_t)r->height != t->d.height) return;
    TMU_LOCK();
    smap_ent *e = map_get(t->serial); vka_img *im = e ? e->im : NULL;
    if (im && im->gpu_owned && im->mem == t->mem && im->layers == 1 && im->levels == 1 && im->samples == 1 && im->f.kind < 3 && im->refs == 1 && !im->holds &&
        !im->wb_pending && !im->rs && !im->vpool && !im->scaled && !im->tall && !im->brt && !img_pool_dead(im)) {
        im->gpu_owned = 0; im->cpl = 0; im->gw_other = 0;
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8)
            VLOG("texture serial %llu %ux%u format %#x: written whole by the CPU after the GPU: its storage is its content again", (unsigned long long)im->serial, im->w, im->h, im->d.format);
    }
    pthread_mutex_unlock(&g_tmu);
}
void mtl_tex_cpu_written(const tex_t *t) {
    TMU_LOCK();
    smap_ent *e = map_get(t->serial);
    if (!e) cpuw_take(t->serial, 1);
    else if (e->im && (!e->im->gpu_owned || img_mixed(e->im)) && !e->im->cpu_dirty) {
        e->im->cpu_dirty = 1;
        if (g_nredo == g_redocap) { g_redocap = g_redocap ? g_redocap * 2 : 64; g_redo = realloc(g_redo, (size_t)g_redocap * sizeof *g_redo); }
        g_redo[g_nredo++] = t->serial;
    }
    pthread_mutex_unlock(&g_tmu);
}
// EglantinePS5 (DM_VK_IMG_PIN, t_prep_hold): a step of vka_tex_prepare's first pass on im put off: im on the CPU-write list under a serial that names it, which the
// second pass (prep_redo, after the workers) uploads, or refreshes when sparse. 1 = put off; 0 = no serial names it (no lookup can reach it: done now). Caller holds g_tmu
static int prep_defer(vka_img *im) {
    if (!t_prep_hold) return 0;
    uint64_t s = 0; smap_ent *e = map_get(im->serial);
    if (e && e->im == im) s = im->serial;
    else for (size_t i = 0; i < g_mapcap && !s; i++) if (g_map[i].im == im && g_map[i].serial && g_map[i].serial != ~0ull) s = g_map[i].serial;
    if (!s) return 0;
    g_prep_held++;
    if (im->cpu_dirty) return 1;   // (on the list already)
    im->cpu_dirty = 1;
    if (g_nredo == g_redocap) { g_redocap = g_redocap ? g_redocap * 2 : 64; g_redo = realloc(g_redo, (size_t)g_redocap * sizeof *g_redo); }
    g_redo[g_nredo++] = s;
    return 1;
}

