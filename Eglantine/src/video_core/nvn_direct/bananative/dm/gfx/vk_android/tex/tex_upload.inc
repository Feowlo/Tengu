// tex_upload.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// vka_tex_get, the way from a texture to its image, and everything that puts texels into one.
// Owns: vka_tex_get and vka_tex_get_ (look up, share, or make and fill); vka_view; upload, the one entry for a whole image;
//   first contents put off (g_taq, DM_VK_TEX_ASYNC); images that got no memory and are tried again (g_oomr); uploads cut in bands
//   or left short (g_ups); the upload helpers: UP, one large upload cut in runs, and UJ / UJS, a burst's many small ones.
// Lock: nvn_pool_use(1), then g_tmu. The helpers never take g_tmu: a job holds all it needs. UP.mu with g_up_one, UJ.mu for the queues.
// Threads: the replay thread, the recording workers, whoever presents (vka_tex_acquire); the vk-upload threads, started here.
// Entry points: vka_tex_get, vka_tex_acquire / vka_tex_drop, vka_view, vka_tex_async_idle, vka_tex_jobs_finish (vka_dev.c calls it
//   before it sends a batch: every byte the helpers owe must be there), up_bytes_g.

// ---------- EglantinePS5 (DM_VK_TEX_ASYNC, live, default 0): asynchronous first contents ----------
// A frame that meets a burst of new textures waits for each one's first content (its storage read, deswizzled or copied for the ASTC decode, the decode recorded) before
// the draw that samples it: 0.12-0.14 ms a texture, 190-420 ms a cold 2P run in the windows under 98 %. With the switch on, once the frame (the replay's: vka_job_frame)
// made DM_VK_TEX_ASYNC_MIN (live, default 64) new textures, or spent DM_VK_TEX_ASYNC_MS (live, default 8; 0: no time trigger) ms on the new-texture path, a new texture
// that only a sampled texture ID's lookup asks for (id_view, write_tex: t_adef_samp) gets its image now, in its shape and format, with zeros for content (a clear, or
// zero blocks from the zero texel buffer for a block-compressed one), in the upload batch as any first content: that is its placeholder. Its ASTC format is the target that
// keeps every channel, its storage not scanned (DM_VK_TEX_ASYNC_SCAN=1: scanned as before). Its real first content is the whole upload from storage, as it would have
// been, recorded later into an upload batch (a full barrier first: after the placeholder's clear and every draw before that sampled it; the batch's own at its end, for
// every later submission):
//   - by the replay thread while it has nothing to replay (vka_worker.c: between jobs, oldest first, one texture at a time until a job comes; at most
//     DM_VK_TEX_ASYNC_IDLE_MS, live, default 2, a slice; the batch is sent at the slice's end);
//   - at a frame's first submission (vka_tex_prepare) for one that waited DM_VK_TEX_ASYNC_MAX_FRAMES (live, default 20) frames;
//   - at once (tas_sync, as adef_sync) before any use that is not a sample: a texture copy from or into it, a render target, a shader image, a buffer copy, the
//     shading-rate image, DLSS (vka_tex_get without t_adef_samp), so nothing but a sample ever reads or writes the placeholder;
//   - any other whole upload of it meanwhile (a CPU write's re-upload, prep_redo; a done GPU write's, vka_tex_prepare) is its content (upload: tas_done).
// What is never put off: a lookup that is not a sampled ID's; render targets, GPU-written and storage textures (NVN flags IMAGE, COMPRESSIBLE, LINEAR, LINEAR_RENDER_TARGET,
// DISPLAY, VIDEO_DECODE, SPARSE; zero-content ones, ST_ZERO: no storage content); depth / stencil; multisampled; texture buffers; sparse pools' textures; zero-shared and
// render-scale images; a texture whose storage a GPU write not yet done meets (gw_t: the upload must apply it in order); 3D block-compressed ones; with the upload hook,
// the NaN scan, no upload batch, or several Vulkan queues (V.multi: the upload batch's barrier orders only queue 0's earlier work; the PS5 has one). CPU writes keep their meaning: a tracked texture is stamped and write-protected only by its real upload (stamp, protect, then read),
// which reads its storage as it is then, so every write before is in it and every one after is seen by the tracking as before (reup_written leaves a waiting one alone).
// ReadTexels reads a texture the GPU did not write from its storage, so a read-back never sees a placeholder. The view does not change: the image is the texture's from
// the start, its content follows in GPU order (no garbage at any time: zeros, then the texture). One let go while it waits (released, evicted) leaves the queue; one
// whose pool was finalized or that the GPU wrote meanwhile keeps its zeros (given up).
// Visual: a texture put off samples as zeros (black, transparent for BC7 / BC3, black opaque for BC1) until its upload is on the GPU: a frame or a few in a burst, at
// most DM_VK_TEX_ASYNC_MAX_FRAMES frames. Counted: the hitch report's "new textures" line (put off this frame, got their content, frames waited, placeholder draws) and
// a line a second while any of it happens
static vka_img **g_taq; static int g_tan, g_tacap, g_tah;   // the images waiting, oldest first (under g_tmu; NULL: out of the queue; none waits before g_tah)
static _Atomic uint64_t g_ta_fr = UINT64_MAX, g_ta_fns; static _Atomic uint32_t g_ta_fn;   // the replay frame the trigger counts for, its new textures and their path's ns
static uint64_t g_ta_pumped = UINT64_MAX;   // the frame tas_pump last ran in
static int tas_on(void) { return VKA_ENV("DM_VK_TEX_ASYNC", 0) != 0; }
static uint64_t tas_fr(void) { return vka_job_frame(); }
static void tas_frame(void) {
    const uint64_t f = tas_fr(); uint64_t o = atomic_load_explicit(&g_ta_fr, memory_order_relaxed);
    if (o != f && atomic_compare_exchange_strong(&g_ta_fr, &o, f)) { atomic_store(&g_ta_fn, 0); atomic_store(&g_ta_fns, 0); }
}
static void tas_count(uint64_t ns, uint32_t n) {   // the new-texture path's (vka_tex_get) and the prestages' (vka_tex_prep_ids) time in the frame
    tas_frame();
    if (n) atomic_fetch_add_explicit(&g_ta_fn, n, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_ta_fns, ns, memory_order_relaxed);
}
static int tas_engaged(void) {   // the frame's new textures passed the trigger: the next ones are put off
    tas_frame();
    const int min = VKA_ENV("DM_VK_TEX_ASYNC_MIN", 64); const double ms = VKA_ENVF("DM_VK_TEX_ASYNC_MS", 8.0);
    return (min >= 0 && atomic_load_explicit(&g_ta_fn, memory_order_relaxed) >= (uint32_t)min) || (ms > 0 && (double)atomic_load_explicit(&g_ta_fns, memory_order_relaxed) >= ms * 1e6);
}
static int tas_tex_ok(const tex_t *t, const vka_fmt *f) {   // what the texture is lets its first content wait (caller holds g_tmu)
    const nvn_texdesc *d = &t->d;
    const unsigned never = NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_VIDEO_DECODE | NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_LINEAR |
                          NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET;
    return t->mem && t->L.size && d->samples <= 1 && f->kind < 3 && d->target != NVN_TEXTURE_TARGET_BUFFER && !((unsigned)d->flags & never) && vka_up_on() && !vka_upload_hook && !vka_upload_claim &&
           !vka_nan_on() && !V.multi && !(t->pool && pool_sparse(t->pool));   // (V.multi: an earlier part on another queue may still sample the placeholder when its upload runs)
}
static int gw_meets(const uint8_t *mem, uint64_t n) {   // a GPU write not yet done meets [mem, mem + n) (caller holds g_tmu; gw_content's test)
    const uint64_t a = (uint64_t)(uintptr_t)mem, b = a + n, done = vka_done();
    for (int i = 0; i < g_ngw; i++) { const gw_t *w = &g_gw[i]; if ((!w->fence || w->fence > done) && w->hi > a && w->lo < b) return 1; }
    return 0;
}
static int tas_room(void) {   // a free place in the queue (caller holds g_tmu)
    if (g_tah && g_tah == g_tan) g_tah = g_tan = 0;
    if (g_tan < g_tacap) return 1;
    int k = 0; for (int i = g_tah; i < g_tan; i++) if (g_taq[i]) g_taq[k++] = g_taq[i];
    g_tah = 0; g_tan = k;
    if (g_tan < g_tacap) return 1;
    const int c = g_tacap ? 2 * g_tacap : 1024; vka_img **n2 = realloc(g_taq, (size_t)c * sizeof *n2);
    if (!n2) return 0;
    g_taq = n2; g_tacap = c; return 1;
}
static int tas_img_ok(const vka_img *im, const tex_t *t, int mode) {   // the new image's content may wait (caller holds g_tmu)
    if ((mode != ST_TRACK && mode != ST_FILL) || im->rs || im->vpool || im->scaled || im->m.z || im->samples > 1 || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        !(im->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return 0;
    // (block-compressed: zero blocks from the zero texel buffer, whose half holds a level 0 row of blocks: every level's then, tas_clear; not 3D: its slices)
    if (compressed(&im->f) && (im->d.target == NVN_TEXTURE_TARGET_3D || (size_t)((im->w + im->f.bw - 1) / im->f.bw) * im->f.bpb > ZHALF || !zero_src())) return 0;
    return !gw_meets(t->mem, t->L.size) && tas_room();
}
// Zeros into every level and layer of im (in GENERAL): a clear, or for a block-compressed image zero blocks from the zero texel buffer, every level and layer in one copy
// call (RADV brackets each call with its meta state save and restore)
static void tas_clear(vka_img *im, VkCommandBuffer cb) {
    if (!compressed(&im->f)) {
        VkImageSubresourceRange rg = {im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}; VkClearColorValue z = {{0}};
        vk.vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
        return;
    }
    const vka_fmt *f = &im->f; enum { NRG = 128 }; VkBufferImageCopy rg[NRG]; uint32_t n = 0;
    for (uint32_t i = 0; i < im->levels; i++) {
        const uint32_t w = im->w >> i ? im->w >> i : 1, h = im->h >> i ? im->h >> i : 1, bx = (w + f->bw - 1) / f->bw, by = (h + f->bh - 1) / f->bh;
        const size_t pitch = (size_t)bx * f->bpb; const uint32_t per = pitch ? (uint32_t)(ZHALF / pitch) : 0;
        if (!per) continue;   // (a row wider than the buffer: not put off, tas_img_ok)
        for (uint32_t ly = 0; ly < im->layers; ly++)
            for (uint32_t y = 0; y < by; y += per) {
                const uint32_t ye = y + per < by ? y + per : by, py0 = y * f->bh, py1 = ye * f->bh > h ? h : ye * f->bh;
                rg[n++] = (VkBufferImageCopy){is_astc(f->vk) ? ZHALF : 0, bx * f->bw, 0, {im->aspect, i, ly, 1}, {0, (int32_t)py0, 0}, {w, py1 - py0, 1}};
                if (n == NRG) { vk.vkCmdCopyBufferToImage(cb, g_zbuf, im->img, VK_IMAGE_LAYOUT_GENERAL, n, rg); n = 0; }
            }
    }
    if (n) vk.vkCmdCopyBufferToImage(cb, g_zbuf, im->img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
}
static uint64_t g_ta_logged;
// A new image's first use with its content put off (vka_tex_get_, in place of img_first_use; cb an upload batch; caller holds g_tmu, and tas_img_ok said yes)
static void tas_first_use(vka_img *im, const tex_t *t, VkCommandBuffer cb, int mode) {
    { const uint64_t t0 = nt_t0(); vka_img_barrier(cb, im->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL); nt_end(NT_BAR, t0); nt_add(NT_NBAR, 1); }
    im->inited = 1; im->from_mem = 1; im->mode = (uint8_t)mode;
    if (mode == ST_TRACK) { im->track = 1; im->span = nvn_dirty_span(t->mem, t->L.size); }   // (stamped and protected by its real upload: upload_tracked)
    tas_clear(im, cb);
    first_bar(im, cb, __LINE__);
    g_taq[g_tan++] = im; im->tas = 1; im->tframe = tas_fr();
    atomic_fetch_add_explicit(&vka_tas_live, 1, memory_order_relaxed);
    if (!atomic_fetch_add_explicit(&g_ta[TA_DEFER], 1, memory_order_relaxed) && !g_ta_logged++)
        VLOG("texture async (DM_VK_TEX_ASYNC=1) engaged at frame %llu: texture serial %llu %ux%u levels %u format %#x is sampled as zeros until its upload from storage is on "
             "the GPU (put off once a frame made %d new textures or spent %.1f ms on them; at most %d frames)", (unsigned long long)im->tframe, (unsigned long long)im->serial,
             im->w, im->h, im->levels, im->d.format, VKA_ENV("DM_VK_TEX_ASYNC_MIN", 64), VKA_ENVF("DM_VK_TEX_ASYNC_MS", 8.0), VKA_ENV("DM_VK_TEX_ASYNC_MAX_FRAMES", 20));
}
static vka_img *tas_head(void) {   // the oldest image waiting (caller holds g_tmu)
    while (g_tah < g_tan && !g_taq[g_tah]) g_tah++;
    return g_tah < g_tan ? g_taq[g_tah] : NULL;
}
static void tas_out(vka_img *im, int why) {   // out of the queue (caller holds g_tmu), counted under why
    if (im->tas != 1) return;
    im->tas = 0;
    for (int i = g_tah; i < g_tan; i++) if (g_taq[i] == im) { g_taq[i] = NULL; break; }
    tas_head();
    atomic_fetch_sub_explicit(&vka_tas_live, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_ta[why], 1, memory_order_relaxed);
}
static void tas_done(vka_img *im) {   // its whole upload is recorded (upload; caller holds g_tmu): t_tas_how did it
    if (im->tas != 1) return;
    const uint64_t f = tas_fr(), nf = f > im->tframe ? f - im->tframe : 0;
    tas_out(im, t_tas_how);
    atomic_fetch_add_explicit(&g_ta[TA_FRAMES], nf, memory_order_relaxed);
    uint64_t m = atomic_load_explicit(&g_ta_maxw, memory_order_relaxed);
    while (nf > m && !atomic_compare_exchange_weak_explicit(&g_ta_maxw, &m, nf, memory_order_relaxed, memory_order_relaxed)) {}
}
// Its real first content: the whole upload from storage, as its first use would have recorded it, into cb (an upload batch, or the submission outside a render pass), after
// a full barrier (the placeholder's clear, and every draw before that sampled it, on the queue before). 1 = recorded. Caller holds nvn_pool_use and g_tmu, t_tas_how set
static int tas_fill(vka_img *im, VkCommandBuffer cb) {
    if (im->tas != 1) return 0;
    if (im->gpu_owned || !im->mem || img_pool_dead(im)) { tas_out(im, TA_GIVEN_UP); return 0; }   // (its storage is no longer its content, or may not be read: zeros stay)
    tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem; t.pool = (pool_t *)im->pool;
    vka_img_barrier(cb, im->img, im->aspect, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    if (im->track) upload_tracked(im, &t, cb); else upload_fill(im, &t, cb);   // (upload: tas_done)
    if (im->tas == 1) tas_done(im);   // (an upload that recorded nothing, no scratch: as its first use would have left it)
    first_bar(im, vka_up_cur(cb), __LINE__);
    return 1;
}
// Before a use of a waiting image that is not a sample (vka_tex_get; no lock held): its content now, in an upload batch, which the queue runs before the commands being
// recorded (as adef_sync). No batch (a GPU hang): the use reads the placeholder (counted)
static void tas_sync(vka_img *im, VkCommandBuffer cb) {
    nvn_pool_use(1); TMU_LOCK();
    if (im->tas == 1) {
        VkCommandBuffer ub = cb && (cb == vka_rp_cb() || vka_par_cb(cb)) && vka_up_on() ? vka_up_begin() : VK_NULL_HANDLE;
        if (ub && !vka_up_is(ub)) { vka_up_end(); ub = VK_NULL_HANDLE; }
        if (ub) { t_tas_how = TA_SYNC; tas_fill(im, ub); t_tas_how = TA_OTHER; vka_up_point(vka_up_cur(ub)); vka_up_end(); }
        else atomic_fetch_add_explicit(&g_ta[TA_SYNC_MISS], 1, memory_order_relaxed);
    }
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
}
// The ones that waited DM_VK_TEX_ASYNC_MAX_FRAMES frames, at a frame's first submission (vka_tex_prepare; caller holds nvn_pool_use and g_tmu, the replay thread)
static void tas_pump(void) {
    if (atomic_load_explicit(&vka_tas_live, memory_order_relaxed) <= 0) return;
    const uint64_t f = tas_fr(); if (f == g_ta_pumped) return;
    g_ta_pumped = f;
    const uint64_t maxf = (uint64_t)VKA_ENV("DM_VK_TEX_ASYNC_MAX_FRAMES", 20);
    for (int i = g_tah; i < g_tan; i++) {
        vka_img *im = g_taq[i]; if (!im) continue;
        if (f < im->tframe + maxf) break;   // (oldest first: the rest are younger)
        VkCommandBuffer ub = vka_up_begin(); if (ub && !vka_up_is(ub)) { vka_up_end(); ub = VK_NULL_HANDLE; }
        if (!ub) break;
        t_tas_how = TA_FORCED; tas_fill(im, ub); t_tas_how = TA_OTHER;
        vka_up_point(vka_up_cur(ub)); vka_up_end();
    }
}
// The replay worker between jobs (vka_worker.c): the oldest waiting first contents, one at a time, while job() says no job came, for at most DM_VK_TEX_ASYNC_IDLE_MS;
// their batch sent at the end. Not counted as the replay's busy time in the hitch report (its steps' time, "uploads", still is). 1 = something was done
int vka_tex_async_idle(int (*job)(void)) {
    if (atomic_load_explicit(&vka_tas_live, memory_order_relaxed) <= 0 || !vka_ok() || vka_hung()) return 0;
    const uint64_t t0 = now_ns(), cap = (uint64_t)(VKA_ENVF("DM_VK_TEX_ASYNC_IDLE_MS", 2.0) * 1e6);
    int any = 0;
    vka_up_nofall = 1; vka_hitch_depth++;
    while (!job()) {
        nvn_pool_use(1); TMU_LOCK();
        vka_img *im = tas_head();
        VkCommandBuffer ub = im ? vka_up_begin() : VK_NULL_HANDLE;
        if (ub && !vka_up_is(ub)) { vka_up_end(); ub = VK_NULL_HANDLE; }
        if (ub) { any = 1; t_tas_how = TA_IDLE; tas_fill(im, ub); t_tas_how = TA_OTHER; vka_up_point(vka_up_cur(ub)); vka_up_end(); }
        pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
        if (!ub || now_ns() - t0 >= cap) break;
    }
    vka_hitch_depth--;
    if (any) vka_up_flush();   // (to the GPU now, not with the next job's first part)
    vka_up_nofall = 0;
    if (any) { atomic_fetch_add_explicit(&g_ta[TA_IDLE_NS], now_ns() - t0, memory_order_relaxed); atomic_fetch_add_explicit(&g_ta[TA_IDLE_N], 1, memory_order_relaxed); }
    return any;
}
// A texture binding returned a waiting image's view: counted, and its draw (or dispatch) once (vka_t_draw_seq moves at each one recorded while any image waits)
static __thread uint64_t t_ph_seq;
static void tas_ph(void) {
    atomic_fetch_add_explicit(&g_ta[TA_PH_BINDS], 1, memory_order_relaxed);
    if (t_ph_seq != vka_t_draw_seq + 1) { t_ph_seq = vka_t_draw_seq + 1; atomic_fetch_add_explicit(&g_ta[TA_PH_DRAWS], 1, memory_order_relaxed); }
}
// A line a second while any of it happens (vka_tex_prepare, the replay thread)
static void tas_second(void) {
    static uint64_t last, p[TA_N];
    const uint64_t now = now_ns();
    if (last && now - last < 1000000000ull) return;
    uint64_t c[TA_N], d[TA_N];
    for (int k = 0; k < TA_N; k++) { c[k] = atomic_load_explicit(&g_ta[k], memory_order_relaxed); d[k] = c[k] - p[k]; p[k] = c[k]; }
    const double s = last ? (now - last) / 1e9 : 1.0; last = now;
    const uint64_t got = d[TA_IDLE] + d[TA_FORCED] + d[TA_SYNC] + d[TA_OTHER], gotall = c[TA_IDLE] + c[TA_FORCED] + c[TA_SYNC] + c[TA_OTHER];
    const int live = atomic_load_explicit(&vka_tas_live, memory_order_relaxed);
    if (!d[TA_DEFER] && !got && !d[TA_PH_DRAWS] && !d[TA_GIVEN_UP] && !d[TA_GONE] && !live) return;
    VLOG("texture async (DM_VK_TEX_ASYNC) in the last %.1f s: %llu first contents put off, %llu got theirs (%llu in the replay's idle time, %.1f ms there in %llu slices; "
         "%llu at a frame start after DM_VK_TEX_ASYNC_MAX_FRAMES; %llu before a copy or another use; %llu by a re-upload), %llu given up, %llu let go; placeholder draws "
         "%.0f a second (%llu draws and dispatches, %llu texture bindings); %d wait now; so far %llu put off, %llu got their content in %.1f frames on average, %llu ASTC "
         "format scans left out, %llu uses read a placeholder (no upload batch)",
         s, (unsigned long long)d[TA_DEFER], (unsigned long long)got, (unsigned long long)d[TA_IDLE], d[TA_IDLE_NS] / 1e6, (unsigned long long)d[TA_IDLE_N],
         (unsigned long long)d[TA_FORCED], (unsigned long long)d[TA_SYNC], (unsigned long long)d[TA_OTHER], (unsigned long long)d[TA_GIVEN_UP], (unsigned long long)d[TA_GONE],
         d[TA_PH_DRAWS] / s, (unsigned long long)d[TA_PH_DRAWS], (unsigned long long)d[TA_PH_BINDS], live, (unsigned long long)c[TA_DEFER], (unsigned long long)gotall,
         gotall ? (double)c[TA_FRAMES] / (double)gotall : 0.0, (unsigned long long)c[TA_NOSCAN], (unsigned long long)c[TA_SYNC_MISS]);
}
// The hitch report's "new textures" line's part (vka_tex_burst_line): since its last call, every present; "" when nothing was put off or done since
static void tas_burst_part(char *o, size_t n, int emit) {
    static uint64_t p[TA_N];
    uint64_t d[TA_N]; for (int k = 0; k < TA_N; k++) { const uint64_t x = atomic_load_explicit(&g_ta[k], memory_order_relaxed); d[k] = x - p[k]; p[k] = x; }
    const uint64_t mw = atomic_exchange_explicit(&g_ta_maxw, 0, memory_order_relaxed), got = d[TA_IDLE] + d[TA_FORCED] + d[TA_SYNC] + d[TA_OTHER];
    if (n) o[0] = 0;
    if (!emit || !n || (!d[TA_DEFER] && !got && !d[TA_PH_DRAWS] && !d[TA_GIVEN_UP] && !d[TA_GONE])) return;
    snprintf(o, n, "; first contents put off (DM_VK_TEX_ASYNC): %llu this frame (%llu ASTC format scans left out), %d wait; %llu got theirs (%llu in idle time, %.1f ms there; "
                   "%llu at a frame start; %llu before another use; %llu by a re-upload) after %.1f frames on average (most %llu); %llu given up, %llu let go; "
                   "%llu placeholder draws (%llu texture bindings)",
             (unsigned long long)d[TA_DEFER], (unsigned long long)d[TA_NOSCAN], atomic_load_explicit(&vka_tas_live, memory_order_relaxed), (unsigned long long)got,
             (unsigned long long)d[TA_IDLE], d[TA_IDLE_NS] / 1e6, (unsigned long long)d[TA_FORCED], (unsigned long long)d[TA_SYNC], (unsigned long long)d[TA_OTHER],
             got ? (double)d[TA_FRAMES] / (double)got : 0.0, (unsigned long long)mw, (unsigned long long)d[TA_GIVEN_UP], (unsigned long long)d[TA_GONE],
             (unsigned long long)d[TA_PH_DRAWS], (unsigned long long)d[TA_PH_BINDS]);
}
static vka_img *vka_tex_get_(const tex_t *t, VkCommandBuffer cb);
static int tam_hit(uint64_t serial);   // (EglantinePS5, DM_VK_TEX_AHEAD: below, with vk-texwarm)
static void adef_sync(vka_img *im, VkCommandBuffer cb);   // (EglantinePS5, DM_VK_ASTC_ASYNC: below, before vka_tex_prepare)
static void rt_age(uint64_t serial);   // (below, with the registrations)
static uint64_t g_pf_used;   // EglantinePS5: prefetched images drawn with since (the texture prefetch, below)
vka_img *vka_tex_get(const tex_t *t, VkCommandBuffer cb) {
    if (!t || !t->serial || !vka_ok()) return NULL;
    TMU_LOCK();
    smap_ent *e = map_get(t->serial);
    if (e) { vka_img *im = e->im; if (im) { im->used = g_tick; use_stamp(im); if (im->prefetched) { im->prefetched = 0; g_pf_used++; } } pthread_mutex_unlock(&g_tmu);
        // EglantinePS5 (DM_VK_ASTC_ASYNC): its finer levels wait for their decode and this is not a sampled texture ID's lookup (a copy, a shader image): decoded first
        if (im && im->ast == 1 && !t_adef_samp) adef_sync(im, cb);
        if (im && im->tas == 1 && !t_adef_samp) tas_sync(im, cb);   // (EglantinePS5, DM_VK_TEX_ASYNC: a use that is not a sample: its content first)
        return im; }
    pthread_mutex_unlock(&g_tmu);
    const uint64_t t0 = now_ns(), h0 = vka_hitch_begin();   // (EglantinePS5: the hitch report's new-texture path, vka.h VKA_H_TEXNEW)
    // (EglantinePS5: the burst line's memory-service faults on this thread inside the path, src/guest_memory_service.inc)
    unsigned long long f0[8] = {0}; const int fl = h0 && eden_guest_thread_faults; if (fl) flt_take(f0);
    vka_img *im = vka_tex_get_(t, cb);
    vka_hitch_end(VKA_H_TEXNEW, h0, 0);
    if (fl) flt_add(f0);
    const uint64_t dt = now_ns() - t0;
    g_tg[0]++; g_tg[1] += dt;
    if (h0) { nt_add(NT_N, 1); nt_add(NT_ALL, dt); }
    if (tas_on()) tas_count(dt, 1);   // (EglantinePS5, DM_VK_TEX_ASYNC: the frame's trigger)
    if (im && im->ast == 1 && !t_adef_samp) adef_sync(im, cb);   // (another thread made it meanwhile, put off)
    if (im && im->tas == 1 && !t_adef_samp) tas_sync(im, cb);   // (EglantinePS5, DM_VK_TEX_ASYNC: the same)
    return im;
}
// EglantinePS5 (DM_VK_OOM_RETRY_MIB, live, default 256; 0: off. PS5): a texture whose image got no
// memory is mapped to no image, and that answer held for as long as the texture lived: 1,817 of a sports game's (run 376, 35-38 s) read zeros for the rest of the run,
// though memory was free again later. With the switch those serials are listed, and once the pool has more than that many MiB free, a look every 32 ticks forgets the
// answer of up to 32 MiB of them (their storage's bytes): the next draw that wants one makes its image, smaller by the rules for a short pool. One that gets no
// memory again is listed again. One that waited 2 s is tried with 64 MiB free too, 8 MiB of them a look (DM_VK_OOM_RETRY_LATE, live, default 1; 0: not): the pool of a long
// session may stay under the mark for minutes, and a texture is not to be missing that long (run 401: 16 s)
typedef struct { uint64_t s, bytes; } oomr_ent;
static oomr_ent *g_oomr; static int g_noomr, g_oomrcap; static uint64_t g_oomr_since; static uint64_t g_oomr_n[2];   // (under g_tmu) waiting; refused so far, tried again
static void oomr_add(uint64_t s, uint64_t bytes) {
    if (VKA_ENV("DM_VK_OOM_RETRY_MIB", 256) <= 0) return;
    if (!g_noomr) g_oomr_since = now_ns();
    if (g_noomr == g_oomrcap) { const int c = g_oomrcap ? 2 * g_oomrcap : 256; if (c > 65536) return; oomr_ent *n = realloc(g_oomr, (size_t)c * sizeof *n); if (!n) return; g_oomr = n; g_oomrcap = c; }
    g_oomr[g_noomr++] = (oomr_ent){s, bytes}; g_oomr_n[0]++;
}
static void oomr_pass(void) {
    static uint64_t line_at;
    const int64_t m = (int64_t)VKA_ENV("DM_VK_OOM_RETRY_MIB", 256) << 20, fr0 = m > 0 ? pool_free_est() : -1; if (fr0 < 0) return;
    // (DM_VK_OOM_RETRY_BLOCKS, live, default 1: half of what is free inside the image blocks counts too, the images are made there. In run 441 605 MiB were, with 228 MiB free
    // outside: 2,255 textures of the tennis hall came back 8 MiB at a time, in 50 s)
    uint64_t all = 0; const int64_t fr = fr0 + (VKA_ENV("DM_VK_OOM_RETRY_BLOCKS", 1) ? (int64_t)(vka_imem_block_free(&all) / 2) : 0);
    static uint64_t late_at; const uint64_t tn = now_ns(); int late = 0;
    if (fr < m) {
        if (fr < (64ll << 20) || VKA_ENV("DM_VK_OOM_RETRY_LATE", 1) <= 0 || tn - g_oomr_since < 2000000000ull || tn - late_at < 500000000ull) return;
        late = 1; late_at = tn;
    }
    TMU_LOCK();
    if (treg_idx_on()) {
        uint64_t took = 0; int k = 0, n = 0;
        for (; k < g_noomr && k < 1024 && took < (late ? 8u << 20 : 32u << 20); k++) {   // (the oldest first)
            const smap_ent *e = map_get(g_oomr[k].s); if (!e || e->im) continue;   // (released, or it has an image)
            map_del(g_oomr[k].s);
            for (int id = treg_head(g_oomr[k].s); id; id = g_tnx[id]) dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id);
            took += g_oomr[k].bytes; n++; }
        memmove(g_oomr, g_oomr + k, (size_t)(g_noomr - k) * sizeof *g_oomr); g_noomr -= k; g_oomr_n[1] += (uint64_t)n;
        const uint64_t t = now_ns();
        if (n && (t - line_at >= 10000000000ull || !g_noomr)) { line_at = t;
            VLOG("textures that got no memory: %llu tried again so far of %llu refused, %d waiting (%.0f MiB free, estimate: DM_VK_OOM_RETRY_MIB)", (unsigned long long)g_oomr_n[1], (unsigned long long)g_oomr_n[0], g_noomr, fr / 1048576.0); }
    }
    pthread_mutex_unlock(&g_tmu);
}
static int grave_hit(const vka_img *im);   // (below, with the releases: DM_VK_FRAME_REC)
// EglantinePS5 (DM_VK_STORAGE_LEARN, live, default 0 = off): an adventure game's lighting writes 1920x1080 RGBA8 and 480x270 RG16UI targets as shader images without NVN's image flag,
// and makes them anew every few seconds. Each was made without storage use and made again at its first such binding (img_storage_upgrade); when that second image got no memory
// (run 424flick 470.5 s, run 424flA 463.6 s, run 428flick 437.3 s, run 428pipe0 450.8 s: shader d17eefaff4f0bc23 binding 4) the binding read as unbound: the lighting's writes went
// nowhere. With the switch the shape of an image made again so is remembered, and the next of it is made with storage use at once
static struct { VkFormat f; uint32_t w, h, layers, levels; } g_sln[64]; static int g_nsln;   // (under g_tmu)
static int sln_find(VkFormat f, uint32_t w, uint32_t h, uint32_t layers, uint32_t levels) {
    for (int i = 0; i < g_nsln; i++) if (g_sln[i].f == f && g_sln[i].w == w && g_sln[i].h == h && g_sln[i].layers == layers && g_sln[i].levels == levels) return 1;
    return 0; }
static void sln_add(const vka_img *im) {
    if (im->scaled || im->base || g_nsln == 64 || VKA_ENV("DM_VK_STORAGE_LEARN", 0) <= 0 || sln_find(im->f.vk, im->w, im->h, im->layers, im->levels)) return;
    g_sln[g_nsln++] = (typeof(g_sln[0])){im->f.vk, im->w, im->h, im->layers, im->levels};
    VLOG("DM_VK_STORAGE_LEARN: images of VkFormat %d %ux%u layers %u levels %u are made with storage use from now on", im->f.vk, im->w, im->h, im->layers, im->levels);
}
static int sln_want(const tex_t *t, const vka_fmt *f) {
    return g_nsln && VKA_ENV("DM_VK_STORAGE_LEARN", 0) > 0 && !(t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) && t->d.target != NVN_TEXTURE_TARGET_3D
        && sln_find(f->vk, (uint32_t)t->d.width, t->d.height ? (uint32_t)t->d.height : 1, t->L.layers ? (uint32_t)t->L.layers : 1, t->d.levels ? (uint32_t)t->d.levels : 1); }
static vka_img *vka_tex_get_(const tex_t *t, VkCommandBuffer cb) {
    smap_ent *e;
    uint64_t n0 = nt_t0();   // (EglantinePS5: the burst line's steps)
    nvn_pool_use(1); TMU_LOCK();   // (a new image reads its storage: taken before g_tmu, as write_tex does)
    nt_end(NT_LOCK, n0);
    if ((e = map_get(t->serial))) { vka_img *im = e->im; if (im) { im->used = g_tick; use_stamp(im); } pthread_mutex_unlock(&g_tmu); nvn_pool_use(0); return im; }
    if (img_check() && g_relx[relx_slot(t->serial)].serial == t->serial) { static _Atomic uint64_t n; if (chk_rate(&n)) {   // (EglantinePS5: DM_VK_IMG_CHECK)
        const typeof(g_relx[0]) *x = &g_relx[relx_slot(t->serial)];
        VRED("image check: texture serial %llu %ux%u format %#x flags %#x looked up on %s after its release took effect (fence %llu was the last reserved then, the releasing thread recorded for %llu; "
             "this lookup records for %llu, done %llu): it gets an image again (shared over its storage, or new from it), without what the GPU drew into the old one",
             (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, t->d.flags, thr_name(), (unsigned long long)x->last, (unsigned long long)x->at,
             (unsigned long long)vka_t_fence, (unsigned long long)vka_done()); } }
    vka_fmt f; vka_img *im = NULL; int throttle = 0;
    if (vka_fmt_of(t->d.format, &f)) {
        // (EglantinePS5, DM_VK_TEX_ASYNC: a sampled texture ID's new texture past the frame's trigger may have its first content put off, tas_first_use below; its ASTC
        // format then not scanned, DM_VK_TEX_ASYNC_SCAN=0)
        const int tas = t_adef_samp && tas_on() && tas_engaged() && tas_tex_ok(t, &f);
        // (EglantinePS5, DM_VK_GUEST_PREFETCH: a new texture's storage past its first 2 MiB comes back from the swap store on the memory
        // service's prefetch threads while this thread reads the first part; not a sparse pool's, read through its page table)
        if (t->mem && t->L.size > (2u << 20) && !pool_sparse(t->pool)) guest_note(t->mem + (2u << 20), t->L.size - (2u << 20), 0, 1);
        t_tas_noscan = tas && !VKA_ENV("DM_VK_TEX_ASYNC_SCAN", 0);
        n0 = nt_t0(); uint64_t fn = flt_ns(n0); g_apre_cb = cb; astc_bc1(t, &f); g_apre_cb = VK_NULL_HANDLE; nt_end(NT_SCAN, n0); if (n0) nt_add(NT_FSCAN, flt_ns(n0) - fn);   // (EglantinePS5, DM_VK_ASTC_SCAN_COPY: astc_pre_make)
        t_tas_noscan = 0;
        // (not an image whose pool was finalized: a new pool over the same memory has new content. Shared with a texture of another live pool, the image follows the newest one's)
        for (int i = t->mem ? memidx_first((uintptr_t)t->mem) : g_nidx; i < g_nidx && g_idx[i].lo == (uintptr_t)t->mem && !im; i++) { vka_img *o = g_idx[i].im;
            if (!same_shape(o, t, &f, 1) || img_pool_dead(o) || (o->base && sparse_gpu(t, &f))) continue;   // (drawn into at level 0)
            im = o; im->refs++;
            if (t->pool && im->pool != t->pool) { uint64_t fin = nvn_pool_fin(), g = nvn_pool_live(t->pool, NULL, NULL); if (g) { im->pool = t->pool; im->pfin = fin; im->pgen = g; } } }
        if (im) lw_add(im, t->serial, 1);   // (EglantinePS5, DM_VK_LATE_WATCH: the storage may be a new texture's, the image the old one's)
        if (im && im->gpu_owned) VKA_FR(FR_SHARE, VKA_FR_SHAPE(im), 0);   // (DM_VK_FRAME_REC)
        if (im) big_share(im, t);   // (another texture object of the same storage and shape: DM_VK_BIGIMG_MB diagnostic)
        uint32_t vmin = 0, base = sparse_sampled(t, &f) ? sparse_base(t->pool, t->mem, &t->d, &t->L, &vmin) : 0;
        if (!im && !base && !sparse_sampled(t, &f)) base = shrink_base(t, &f);   // (EglantinePS5: under memory pressure)
        int mode = 0;
        if (!im) { n0 = nt_t0(); mode = first_mode(t, &f, cpuw_take(t->serial, 0)); nt_end(NT_MODE, n0);
                   // EglantinePS5 (DM_VK_REL_IDS_NOZERO, live, default 1; 0: made and let go of at once, as before): write_tex's image for an ID whose texture the game finalized,
                   // and nothing but zeros to put in it (no image to share, no content in its storage). write_tex let go of such an image as soon as it had it, but its clear was
                   // recorded, so its memory came back only after the submission. The tennis match's load of a sports game makes every pending ID in one submission:
                   // run 441 made 15,081 images there, 5,364 of them such, and had 1,293 MiB let go of and not back half way, more than all images in blocks before it: 2,255
                   // textures of the hall got no memory and it was black for 50 s (run 442z: 14,082, 4,789, 1,160 MiB, 469 refused). So none is made, and the ID waits in
                   // the list of null views (rel 2) as it did after that, listed under this hold of g_tmu: an image made for a live texture over that storage finds it.
                   // Not a compressed one with storage: its zeros are an upload that follows the storage (img_first_use), and write_tex keeps it
                   if (mode == ST_ZERO && t_rel_make && t_rel_id > 0 && !(compressed(&f) && t->mem) && VKA_ENV("DM_VK_REL_IDS_NOZERO", 1)) {
                       g_relid[1]++; g_rel_nz[0]++; g_rel_nz[1] += t->L.size;
                       if (t_rel_id < g_ntreg && g_treg[t_rel_id].t.serial == t->serial) park_id(t_rel_id, 2);
                       astc_pre_end();
                       pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
                       return NULL;
                   }
                   if (!base && (mode == ST_FILL || mode == ST_TRACK) && !sparse_sampled(t, &f)) base = bc_shrink_base(t, &f);   // (EglantinePS5, DM_VK_SHRINK_BC_POOL_MIB)
                   else if (!base && !f.astc_bw && compressed(&f)) bs_count(t, BS_MODE);
                   if (g_pskn && (mode == ST_FILL || mode == ST_TRACK) && !sparse_sampled(t, &f)) base = psk_base(t, base);   // (EglantinePS5, DM_VK_POOL_SHRINK_MIB)
                   g_zwant = g_swant = mode == ST_ZERO; g_oomf = 0; const uint64_t c0 = now_ns();
                   if (__builtin_expect(mode == ST_ZERO && !base && sln_want(t, &f), 0)) { tex_t ts = *t; ts.d.flags |= NVN_TEXTURE_FLAGS_IMAGE; im = img_create(&ts, &f, base); if (im) im->d.flags = t->d.flags; }   // (EglantinePS5: DM_VK_STORAGE_LEARN)
                   else im = img_create(t, &f, base);
                   const uint64_t cd = now_ns() - c0; g_tg[2] += cd; g_zwant = g_swant = 0;
                   if (n0) nt_add(NT_CREATE, cd);
                   if (__builtin_expect(vka_fr_live, 0)) { if (!im) VKA_FR(FR_REFUSED, (uint64_t)t->d.format << 48 | (uint64_t)(t->d.width & 0xffff) << 32 | (uint64_t)(t->d.height & 0xffff) << 16 | 1, 0);
                       else { if (mode == ST_ZERO) VKA_FR(FR_NEW, VKA_FR_SHAPE(im), 0); { const int ga = grave_hit(im); if (ga) VKA_FR(FR_LOST, VKA_FR_SHAPE(im), (uint32_t)ga); } } }
                   if (!im && g_oomf) oomr_add(t->serial, t->L.size);   // (EglantinePS5, DM_VK_OOM_RETRY_MIB)
                   if (im && g_pskn && im->base && psk_get(im->serial) == im->base) { g_psk_n[3]++; g_psk_n[4] += im->bytes; }
                   if (im && g_nrsk) rsk_made(im); }   // (EglantinePS5, DM_VK_RESHRINK_MB: a big ASTC image let go of, made again)
        if (im && !im->inited) {
            im->vmin = view_vmin(im, vmin);
            if (g_nlive == g_livecap) { g_livecap = g_livecap ? g_livecap * 2 : 256; g_live = realloc(g_live, (size_t)g_livecap * sizeof *g_live); }
            im->born = g_tick;   // (EglantinePS5: DM_VK_POOL_DUMP)
            im->la = (uint8_t)t_la;   // (EglantinePS5, DM_VK_TEX_POOL_AHEAD)
            park_pass(im, 0);    // (EglantinePS5, DM_VK_REL_IDS: the IDs of finalized textures over this storage and shape show it)
            g_live[g_nlive++] = im; im->live_i = g_nlive; memidx_add(im);
            big_note(im, t);
            // Its first content through the upload batch when cb is the replay's (vka_dev.c "Upload batches"): staging that retires on the batch's own completion
            VkCommandBuffer ucb = cb && (cb == vka_rp_cb() || vka_par_cb(cb)) && vka_up_on() ? vka_up_begin() : VK_NULL_HANDLE;
            const uint64_t u0 = now_ns(); fn = flt_ns(n0);
            rt_age(t->serial);
            // (EglantinePS5, DM_VK_TEX_AHEAD: a new texture read from storage starts the next look-ahead, vka_exec.c; counted for the burst line, and whether it was queued ahead)
            if (mode == ST_FILL || mode == ST_TRACK) { atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_NEW], 1, memory_order_relaxed); if (tam_hit(t->serial)) atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_HIT], 1, memory_order_relaxed);
                                                       if (!pool_sparse(t->pool)) guest_note(t->mem, t->L.size, 1, 0); }   // (EglantinePS5, DM_VK_GUEST_STAMP)
            if (tas && ucb && vka_up_is(ucb) && tas_img_ok(im, t, mode)) tas_first_use(im, t, ucb, mode);   // (EglantinePS5, DM_VK_TEX_ASYNC: its placeholder)
            else {
                t_adef_new = t_adef_samp;   // (EglantinePS5, DM_VK_ASTC_ASYNC: a sampled texture ID's new image may have its finer levels put off, upload_astc_gpu)
                img_first_use(im, t, ucb ? ucb : cb, mode);
                t_adef_new = 0;
            }
            lw_add(im, t->serial, 0);   // (EglantinePS5, DM_VK_LATE_WATCH)
            const uint64_t ud = now_ns() - u0;
            g_tg[3] += ud;
            if (n0) { nt_add(NT_FIRST, ud); nt_add(NT_FFIRST, flt_ns(n0) - fn); }
            if (ucb) { vka_up_point(vka_up_cur(ucb)); vka_up_end(); }   // (an upload of many pieces, upload_mt, checks the batch budget only here)
            throttle = ucb != VK_NULL_HANDLE;
        }
    } else {   // Lichii: what the texture is (fmt_of_slow logs only its format, once)
        static uint64_t logged[4]; unsigned b = (unsigned)t->d.format & 255;
        if (!(__atomic_fetch_or(&logged[b >> 6], 1ull << (b & 63), __ATOMIC_RELAXED) >> (b & 63) & 1))
            VRED("texture serial %llu format %#x target %d %ux%ux%u levels %u: no image (no Vulkan format)", (unsigned long long)t->serial, t->d.format, t->d.target, t->d.width, t->d.height, t->d.depth, t->d.levels);
    }
    astc_pre_end();   // (EglantinePS5, DM_VK_ASTC_SCAN_COPY: the batch astc_pre_make held let go of)
    if (im) { im->used = g_tick; use_stamp(im); }
    map_put(t->serial, im);
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
    if (throttle) { const uint64_t h0 = now_ns(); vka_up_throttle(); const uint64_t hd = now_ns() - h0; g_tg[4] += hd; if (n0) nt_add(NT_THROT, hd); }
    return im;
}
vka_img *vka_tex_acquire(uint64_t serial) {
    TMU_LOCK(); smap_ent *e = map_get(serial); vka_img *im = e ? e->im : NULL; if (im) { im->refs++; im->holds++; im->held = 1; } pthread_mutex_unlock(&g_tmu); return im;
}
// (an image made by its holder, frame generation's outputs, starts with a reference and no hold: its last drop finds holds at 0)
void vka_tex_drop(vka_img *im) {
    if (!im) return;
    TMU_LOCK();
    if (im->holds > 0) im->holds--;
    if (!im->holds && im->zold) { img_after(vka_fence_last() + 1, im->zold); im->zold = NULL; }   // (the zero-shared image it left while held: img_own)
    unref_locked(im);
    pthread_mutex_unlock(&g_tmu);
}
vka_img *vka_tex_ref(vka_img *im) { if (im) { TMU_LOCK(); im->refs++; im->holds++; im->held = 1; pthread_mutex_unlock(&g_tmu); } return im; }
int vka_img_lists(vka_img *im, VkFormat v) { TMU_LOCK(); int r = img_lists(im, v); pthread_mutex_unlock(&g_tmu); return r; }

// A view of im in fmt, outside its format list (img_create), is not made: the pair is learned for the images made from now on (Learned view formats). Caller holds g_tmu
static int refmt_queue(vka_img *im, VkFormat fmt);   // (EglantinePS5, below)
static void view_unlisted(vka_img *im, VkFormat fmt) {
    if (refmt_queue(im, fmt)) return;   // (EglantinePS5, DM_VK_VIEW_REMAKE: made again with it at the next submission's start; logged there)
    int learned = 0;   // (only uncompressed colour formats of one texel size, float or integer: vl_learn checks the pair)
    if (im->f.kind <= 2 && !compressed(&im->f)) { pthread_mutex_lock(&g_vlmu); learned = vl_learn(im->f.vk, fmt, im->w, im->h); pthread_mutex_unlock(&g_vlmu); }
    if (learned)
        VLOG("image VkFormat %d (NVN %#x, %ux%u) asked for a view as VkFormat %d, which its format list does not have: viewed in its own format; learned (images of this format and size made from now on, and in the next runs, take it)", im->f.vk, im->d.format, im->w, im->h, fmt);
    else { static struct { VkFormat a, b; } seen[32]; static int ns; int k = 0;
        while (k < ns && !(seen[k].a == im->f.vk && seen[k].b == fmt)) k++;
        if (k == ns && ns < 32) { seen[ns].a = im->f.vk; seen[ns++].b = fmt;
            VRED("image VkFormat %d (NVN %#x, %ux%u) asked for a view as VkFormat %d, which its format list does not have: viewed in its own format%s", im->f.vk, im->d.format, im->w, im->h, fmt,
                 VKA_ENV("DM_VK_VIEW_LEARN", 1) ? " (an image made before the pair was learned, or the table is full)" : " (DM_VK_VIEW_LEARN=0)"); } }
}
VkImageView vka_view(vka_img *im, VkFormat fmt, VkImageViewType type, VkImageAspectFlags asp, uint32_t level, uint32_t nlevels, uint32_t layer, uint32_t nlayers, const VkComponentMapping *swz) {
    VkComponentMapping id = {0}; if (!swz) swz = &id;
    TMU_LOCK();
    if (!img_lists(im, fmt)) { view_unlisted(im, fmt); fmt = im->f.vk; }   // its own format instead
    // Moved to the front when found: an image shared by many textures (one storage, many views) has a long list, and the draws ask for the same few views again and again
    for (view_ent **pv = &VIEWS(im), *v; (v = *pv); pv = &v->next)
        if (v->f == fmt && v->t == type && v->asp == asp && v->l0 == level && v->nl == nlevels && v->a0 == layer && v->na == nlayers && !v->att && !memcmp(&v->swz, swz, sizeof *swz)) {
            if (pv != &VIEWS(im)) { *pv = v->next; v->next = VIEWS(im); VIEWS(im) = v; }
            pthread_mutex_unlock(&g_tmu); return v->v; }
    // A view of an image with storage use in a format without storage support (sRGB): the view leaves storage out
    VkImageViewUsageCreateInfo vu = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = im->usage & ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT};
    // (EglantinePS5, DM_VK_E5_RT: an RGB9E5 view of a colour target of another format leaves attachment use out too: the device has none for it)
    const int noatt = fmt == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 && im->f.vk != fmt && (im->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && !(feats(fmt) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && VKA_ENV("DM_VK_E5_RT", 1);
    if (noatt) vu.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (im->brt && (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) && (feats(fmt) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && VKA_ENV("DM_VK_REMAKE_KEEP", 0)) vu.usage |= VK_IMAGE_USAGE_STORAGE_BIT;   // (EglantinePS5: both uses, img_block_rt)
    VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = im->brt || noatt || ((im->usage & VK_IMAGE_USAGE_STORAGE_BIT) && !(feats(fmt) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) ? &vu : NULL, .image = im->img, .viewType = type, .format = fmt, .components = *swz, .subresourceRange = {asp, level, nlevels, layer, nlayers}};
    VkImageView view = VK_NULL_HANDLE; const vka_ostep os = vka_o_begin(VKA_A_VIEW); VkResult r = vk.vkCreateImageView(V.dev, &ci, NULL, &view); vka_o_end(VKA_A_VIEW, os);   // (EglantinePS5: "other" by part)
    if (r) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("image view of serial %llu format %d type %d levels %u+%u layers %u+%u: %d", (unsigned long long)im->serial, fmt, type, level, nlevels, layer, nlayers, r); }
    else { view_ent *v = malloc(sizeof *v); *v = (view_ent){VIEWS(im), view, fmt, type, asp, level, nlevels, layer, nlayers, *swz, 0}; VIEWS(im) = v; }
    pthread_mutex_unlock(&g_tmu);
    return view;
}

// Guest storage → image: every level and layer deswizzled (block-linear) or copied by rows (LINEAR, pitch d.stride) into scratch memory, then one copy per piece
static void upload_(vka_img *im, const tex_t *t, VkCommandBuffer cb, uint64_t *nbytes, const nvn_src_pages *gp);   // (EglantinePS5: gp, the storage through its page table: upload)
// Large block-linear uploads deswizzled on several threads (DM_VK_UPLOAD_MT, live: helper threads, default 3, 0 = on the calling thread only): a texture's pieces (each level
// and layer) are cut into runs of block rows (nvn_deswizzle_rows, at least ~64 KB each) that the helpers and the calling thread take in turn; the copies are recorded after
// all of them, in the same order as before. Only uploads of at least DM_VK_UPLOAD_MT_MIN bytes (default 256 KB): the first uploads of a level's textures came in loading
// frames, 1-93 textures a frame, all deswizzled on the replay thread one after another
// EglantinePS5: the helpers take the other per-byte work of a burst of new textures too (up_bytes): the copy of a GPU-decoded ASTC level into its staging
// (upload_astc_gpu: levels of at least DM_VK_UPLOAD_MT_COPY_KB, live, default 512; 0 = on the calling thread) and the opaque scan of a new ASTC texture's storage
// (astc_bc1, astc_storage_opaque: at least DM_VK_UPLOAD_MT_SCAN_KB, live, default 512; 0 = on the calling thread), in runs of UP_RUN bytes. A racing game's race
// brings in hundreds of ASTC textures in one frame (797 in one, 181 MiB), each copied and scanned on the replay thread at ~4 GB/s. The same bytes and the same answer:
// each run copies or scans its own range (runs of whole 16-byte blocks; the last one takes the tail, which the scan leaves out as on the whole range), the scan says
// opaque only when no run found alpha, and the calling thread waits for every run before it goes on (the copy is recorded after it, as before)
typedef struct { const nvn_texdesc *d; const uint8_t *src; uint8_t *dst; size_t pitch; uint32_t lv, ly, y0, y1; _Atomic int *bad; size_t n; int kind; const nvn_src_pages *pg;
                 _Atomic int *any, *notgrey; int luma; } up_part;   // (EglantinePS5, UP_COPYSCAN: any, data found; notgrey, astc_luma said no (scanned when luma); bad, alpha found)   // bad: its piece's flag (UP_OPAQUE: alpha found); n, kind: UP_COPY / UP_OPAQUE (kind 0: UP_DESWIZZLE); pg (EglantinePS5, DM_VK_GUEST_READ_DIRECT=3): the storage through this page table (UP_DESWIZZLE: src is then the guest's address, not read)
static int up_do(const up_part *q) {   // a part's work; 1 = its piece could not be deswizzled
    if (q->kind == UP_COPY) { memcpy(q->dst, q->src, q->n); return 0; }
    if (q->kind == UP_TOUCH) { for (size_t o = 0; o < q->n; o += 16384) (void)*(const volatile uint8_t *)(q->src + o); return 0; }   // (EglantinePS5, DM_VK_TEX_PREP: the memory service's unpacks here, as vk-texwarm's touch)
    if (q->kind == UP_COPYSCAN) {   // (EglantinePS5, DM_VK_ASTC_SCAN_COPY: each 4 KiB scanned while it is in the cache, then copied; whole 16-byte blocks but for the range's tail, as the scans' own)
        for (size_t o = 0; o < q->n; o += 4096) {
            const size_t c = q->n - o < 4096 ? q->n - o : 4096; const uint8_t *b = q->src + o;
            if (!atomic_load_explicit(q->any, memory_order_relaxed) && mem_any(b, c)) atomic_store_explicit(q->any, 1, memory_order_relaxed);
            if (!atomic_load_explicit(q->bad, memory_order_relaxed) && !vka_astc_opaque(b, c)) atomic_store_explicit(q->bad, 1, memory_order_relaxed);
            if (q->luma && !atomic_load_explicit(q->notgrey, memory_order_relaxed) && !astc_luma(b, c)) atomic_store_explicit(q->notgrey, 1, memory_order_relaxed);
            memcpy(q->dst + o, b, c);
        }
        return 0;
    }
    if (q->kind == UP_LUMA) { if (!atomic_load_explicit(q->bad, memory_order_relaxed) && !astc_luma(q->src, q->n)) atomic_store(q->bad, 1); return 0; }
    if (q->kind == UP_OPAQUE) { if (!atomic_load_explicit(q->bad, memory_order_relaxed) && !vka_astc_opaque(q->src, q->n)) atomic_store(q->bad, 1); return 0; }   // (alpha already found: nothing more to learn)
    if (q->pg ? nvn_deswizzle_rows_pages(q->d, q->lv, q->ly, q->pg, q->dst, q->pitch, q->y0, q->y1) : nvn_deswizzle_rows(q->d, q->lv, q->ly, q->src, q->dst, q->pitch, q->y0, q->y1)) { atomic_store(q->bad, 1); return 1; }
    return 0;
}
// A part is claimed by compare-and-swap on next while next < n: a helper that wakes late, or comes back from the last batch, can only claim a part of the batch being set up
// once it is complete (p, then next = 0, then n; n = 0 between batches)
static struct { pthread_mutex_t mu; pthread_cond_t cv, done_cv; _Atomic(up_part *) p; _Atomic uint32_t n, next, done; _Atomic int fail; uint64_t gen; int nth; } UP = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER};
static pthread_mutex_t g_up_one = PTHREAD_MUTEX_INITIALIZER;   // one parallel upload at a time (another thread's upload runs on its own thread)
static void up_run(void) {   // take parts until none is left
    for (;;) {
        uint32_t i = atomic_load(&UP.next), n = atomic_load(&UP.n);
        if (i >= n) return;
        if (!atomic_compare_exchange_weak(&UP.next, &i, i + 1)) continue;
        up_part *q = &atomic_load(&UP.p)[i];
        if (up_do(q)) atomic_store(&UP.fail, 1);
        if (atomic_fetch_add(&UP.done, 1) + 1 == n) { pthread_mutex_lock(&UP.mu); pthread_cond_broadcast(&UP.done_cv); pthread_mutex_unlock(&UP.mu); }
    }
}
static void up_wake(void) { pthread_mutex_lock(&UP.mu); pthread_cond_broadcast(&UP.cv); pthread_mutex_unlock(&UP.mu); }   // Lichii: the shutdown (vka_thread)
static void *up_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-upload");
    uint64_t seen = 0;
    for (;;) {
        pthread_mutex_lock(&UP.mu); while (UP.gen == seen && !vka_leaving()) pthread_cond_wait(&UP.cv, &UP.mu); seen = UP.gen; pthread_mutex_unlock(&UP.mu);
        if (vka_leaving()) break;   // Lichii: the shutdown
        up_run();
    }
    return NULL;
}
// 1 = done in parallel (fail: a piece could not be deswizzled); 0 = not here (the caller does it piece by piece)
static int up_parallel(up_part *p, uint32_t n, int *fail) {
    int want = VKA_ENV("DM_VK_UPLOAD_MT", 3); if (want <= 0 || n < 2) return 0;
    if (want > 6) want = 6;
    if (pthread_mutex_trylock(&g_up_one)) return 0;
    while (UP.nth < want) { if (vka_thread(up_main, NULL, up_wake)) break; UP.nth++; }
    if (!UP.nth) { pthread_mutex_unlock(&g_up_one); return 0; }
    pthread_mutex_lock(&UP.mu);
    atomic_store(&UP.fail, 0); atomic_store(&UP.done, 0); atomic_store(&UP.p, p); atomic_store(&UP.next, 0); atomic_store(&UP.n, n); UP.gen++;
    pthread_cond_broadcast(&UP.cv);
    pthread_mutex_unlock(&UP.mu);
    up_run();   // this thread takes parts too
    pthread_mutex_lock(&UP.mu); while (atomic_load(&UP.done) < n) pthread_cond_wait(&UP.done_cv, &UP.mu); atomic_store(&UP.n, 0); pthread_mutex_unlock(&UP.mu);
    *fail = atomic_load(&UP.fail);
    pthread_mutex_unlock(&g_up_one);
    return 1;
}
enum { UP_RUN = 128 << 10, UP_MAXRUNS = 64 };
static int up_bytes(int kind, uint8_t *dst, const uint8_t *src, size_t n) {
    const int kb = kind == UP_COPY ? VKA_ENV("DM_VK_UPLOAD_MT_COPY_KB", 512) : VKA_ENV("DM_VK_UPLOAD_MT_SCAN_KB", 512);
    if (kb > 0 && n >= (size_t)kb << 10 && n >= 2 * (size_t)UP_RUN) {
        size_t run = UP_RUN;
        if ((n + run - 1) / run > UP_MAXRUNS) run = ((n + UP_MAXRUNS - 1) / UP_MAXRUNS + 15) & ~(size_t)15;   // (a multiple of 16: runs of whole ASTC blocks)
        up_part p[UP_MAXRUNS]; _Atomic int alpha = 0; uint32_t np = 0;
        for (size_t o = 0; o < n && np < UP_MAXRUNS; o += run) p[np++] = (up_part){.src = src + o, .dst = dst ? dst + o : NULL, .bad = &alpha, .n = n - o < run ? n - o : run, .kind = kind};
        int fail = 0;
        if (up_parallel(p, np, &fail)) return kind == UP_OPAQUE || kind == UP_LUMA ? !atomic_load(&alpha) : 1;
    }
    if (kind == UP_COPY) { memcpy(dst, src, n); return 1; }
    if (kind == UP_LUMA) return astc_luma(src, n);
    return vka_astc_opaque(src, n);
}
// EglantinePS5 (DM_VK_GUEST_READ_DIRECT, gsrc above): up_bytes of guest storage through its backing memory, run by run where its pages do not follow each other there
// (a scan only when the runs hold whole 16-byte blocks: storage at a multiple of 16). The same bytes and the same answer: a copy is the runs' copies, a scan says 1
// when every run does. Every run is cut into parts of at most UP_RUN bytes for the helpers, however many runs there are: until pgo-use135 at most 32 runs were taken,
// and a racing game's large textures lie in more (the hitch frames' new textures, 427 MiB of reads in one of them, all went back to the window: the frame's
// faults did not change). Anything else (not the guest's memory, a page not mapped) is up_bytes as before; EglantinePS5, DM_VK_GUEST_READ_DIRECT=3: a page not mapped
// (the callers that scan check first: one the guest unmapped meanwhile) reads as zeros, and a scan of storage off 16 bytes takes a copy first (up_bytes_z)
static int up_bytes_z(int kind, uint8_t *dst, const uint8_t *src, size_t n, int path) {   // 0: not taken (the caller reads through the window), else 1 + up_bytes' answer
    if (gd_mode() < 3) { gd_left(path, n); return 0; }
    if (kind == UP_COPY) { g_read(dst, src, n); gd_count(6, n); return 2; }
    uint8_t *c = malloc(n); if (!c) { gd_left(path, n); return 0; }
    g_read(c, src, n); gd_count(6, n);
    const int r = up_bytes(kind, NULL, c, n); free(c); return 1 + r;
}
static int up_bytes_g(int kind, uint8_t *dst, const uint8_t *src, size_t n, int path) {
    if (!n || !gd_on()) return up_bytes(kind, dst, src, n);
    size_t len = 0, o = 0; const uint8_t *b = dm_guest_run((uintptr_t)src, n, &len);
    if (!len) return up_bytes(kind, dst, src, n);   // (not the guest's memory)
    if (b && len == n) { gd_count(0, n); return up_bytes(kind, dst, b, n); }
    if (!b || (kind != UP_COPY && ((uintptr_t)src & 15))) { const int z = up_bytes_z(kind, dst, src, n, path); return z ? z - 1 : up_bytes(kind, dst, src, n); }
    up_part *p = NULL; uint32_t np = 0, cap = 0; _Atomic int alpha = 0; int whole = 1;
    while (whole) {
        for (size_t q = 0; q < len && whole; q += UP_RUN) {
            if (np == cap) { cap = cap ? cap * 2 : 256; up_part *p2 = realloc(p, cap * sizeof *p); if (!p2) { whole = 0; break; } p = p2; }
            p[np++] = (up_part){.src = b + q, .dst = dst ? dst + o + q : NULL, .bad = &alpha, .n = len - q < UP_RUN ? len - q : UP_RUN, .kind = kind};
        }
        if ((o += len) >= n) break;
        if (!(b = dm_guest_run((uintptr_t)src + o, n - o, &len))) whole = 0;   // (a page the guest unmapped meanwhile)
    }
    if (!whole) { free(p); const int z = up_bytes_z(kind, dst, src, n, path); return z ? z - 1 : up_bytes(kind, dst, src, n); }
    gd_count(2, n);
    const int kb = kind == UP_COPY ? VKA_ENV("DM_VK_UPLOAD_MT_COPY_KB", 512) : VKA_ENV("DM_VK_UPLOAD_MT_SCAN_KB", 512); int fail = 0;
    if (!(kb > 0 && n >= (size_t)kb << 10 && np >= 2 && up_parallel(p, np, &fail))) for (uint32_t i = 0; i < np; i++) up_do(&p[i]);
    free(p);
    return kind == UP_COPY ? 1 : !atomic_load(&alpha);
}
// EglantinePS5 (DM_VK_ASTC_SCAN_COPY, astc_pre_make): n bytes of guest storage at a multiple of 16 copied into dst and scanned as astc_bc1 scans them, in one pass
// through the backing: *any, data (mem_any_g), *opaque, no alpha (UP_OPAQUE), *grey, every block a grey one (UP_LUMA; only when luma, else 1). The same answers as
// those scans: each 16-byte block is looked at on its own by each of them, and the runs (whole pages) and their parts hold whole blocks but for the storage's tail,
// which every scan leaves out. On the upload helpers from DM_VK_UPLOAD_MT_COPY_KB, as up_bytes_g's copies. 0: not taken (not the guest's memory, a page not mapped,
// no memory for the parts; nothing written into dst then counts)
// EglantinePS5 (DM_VK_TEX_PREP: a draw's textures together, vka_tex_prep_ids): the UP_COPYSCAN parts of n bytes of guest storage at src (a multiple of 16) into dst,
// page run by page run through the backing, each part at most `run` bytes (a multiple of 16), appended to (*p, *np, *cap); any, alpha, ng: its answers' flags. The
// runs it took (1 or more), or 0: not the guest's memory, a page not mapped, no memory (*np as it was)
static uint32_t copy_scan_parts(up_part **p, uint32_t *np, uint32_t *cap, uint8_t *dst, const uint8_t *src, size_t n, size_t run, int luma, _Atomic int *any, _Atomic int *alpha, _Atomic int *ng) {
    const uint32_t np0 = *np; uint32_t runs = 0;
    for (size_t o = 0; o < n; ) {
        size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)src + o, n - o, &len);
        if (!b || !len) { *np = np0; return 0; }
        runs++;
        for (size_t q = 0; q < len; q += run) {
            if (*np == *cap) { const uint32_t c = *cap ? *cap * 2 : 64; up_part *p2 = realloc(*p, c * sizeof *p2); if (!p2) { *np = np0; return 0; } *p = p2; *cap = c; }
            (*p)[(*np)++] = (up_part){.src = b + q, .dst = dst + o + q, .bad = alpha, .n = len - q < run ? len - q : run, .kind = UP_COPYSCAN, .any = any, .notgrey = ng, .luma = luma};
        }
        o += len;
    }
    return runs;
}
static int up_copy_scan_g(uint8_t *dst, const uint8_t *src, size_t n, int luma, int *any, int *opaque, int *grey) {
    if (!n || !gd_on() || ((uintptr_t)src & 15)) return 0;
    up_part *p = NULL; uint32_t np = 0, cap = 0; _Atomic int a_any = 0, a_alpha = 0, a_ng = 0;
    const uint32_t runs = copy_scan_parts(&p, &np, &cap, dst, src, n, UP_RUN, luma, &a_any, &a_alpha, &a_ng);
    if (!runs) { free(p); return 0; }
    gd_count(runs == 1 ? 0 : 2, n);
    const int kb = VKA_ENV("DM_VK_UPLOAD_MT_COPY_KB", 512); int fail = 0;
    if (!(kb > 0 && n >= (size_t)kb << 10 && np >= 2 && up_parallel(p, np, &fail))) for (uint32_t i = 0; i < np; i++) up_do(&p[i]);
    free(p);
    *any = atomic_load(&a_any); *opaque = !atomic_load(&a_alpha); *grey = luma && !atomic_load(&a_ng);
    return 1;
}
// EglantinePS5 (DM_VK_UPLOAD_RETRY, live, default 1; 0: as before): an upload that got no staging memory. It ended there without a word, its image counted as filled, and
// the draws sampled whatever the image's memory had held. A sports game's tennis court has two light maps of 8084x8148 (BC5 and BC6H): in run 380
// the one block of 63 MiB for level 0 of the first was refused at 213.1 s, and the court was covered in glowing blocks to the end of the run. Now
//   - a piece that gets no staging goes in bands of block rows of at most UP_BAND bytes, and so does every piece after it (up_bands); a band without memory
//     sends the upload batch and waits for the batches (vka_up_drain), whose blocks it then takes: 2 MiB are enough for any texture;
//   - an image that still got only part of its content or none (up_short) shows zeros if it never had any, and is uploaded again from its storage at a later
//     submission (ups_pass): after 100 ms, then after twice as long each time up to 1.6 s, one large texture a submission
// Nothing changes for an upload whose staging is there
enum { UP_BAND = 2 << 20, UPS_MAX = 1024 };
static int ups_on(void) { return VKA_ENV("DM_VK_UPLOAD_RETRY", 1) != 0; }
static struct { uint64_t serial, due, wait, bytes; } g_ups[UPS_MAX]; static int g_nups;   // (under g_tmu) images waiting for a whole upload
static uint64_t g_ups_n[4];   // (under g_tmu) textures in bands, their batches waited for, uploads left short, uploads made again whole
static uint64_t t_ups_wait;   // (under g_tmu) ups_pass uploads: how long its texture waited for this try
static void ups_line(const char *what, const vka_img *im) {
    static uint64_t at; static int n; const uint64_t t = now_ns();
    if (n >= 8 && t - at < 10000000000ull) return;
    n++; at = t;
    VLOG("no staging memory: texture serial %llu %ux%u format %#x %s (DM_VK_UPLOAD_RETRY; so far %llu uploads in bands, %llu waits for the batches, %llu left short, %llu made again whole, %d waiting)",
         (unsigned long long)im->serial, im->w, im->h, im->d.format, what, (unsigned long long)g_ups_n[0], (unsigned long long)g_ups_n[1], (unsigned long long)g_ups_n[2], (unsigned long long)g_ups_n[3], g_nups);
}
// Levels and layers of a block-linear texture (not 3D, not ASTC) from (lv0, ly0) on, in bands, each copied before the next takes its staging. 1 = all of them
static int up_bands(vka_img *im, const tex_t *t, VkCommandBuffer cb, uint64_t *nbytes, const nvn_src_pages *gp, uint32_t lv0, uint32_t ly0) {
    const nvn_texdesc *d = &t->d; const vka_fmt *f = &im->f; const uint32_t none = vka_scr_none; uint64_t bytes = 0;
    g_ups_n[0]++;
    for (uint32_t lv = lv0; lv < im->levels; lv++) {
        const uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, bx = (w + f->bw - 1) / f->bw, by = (h + f->bh - 1) / f->bh;
        const size_t pitch = (size_t)bx * f->bpb; uint32_t per = (uint32_t)(UP_BAND / pitch), sub = (uint32_t)((65536 + pitch - 1) / pitch);
        if (!per) per = 1;
        if (sub < (per + 63) / 64) sub = (per + 63) / 64;   // (at most 64 parts a band)
        for (uint32_t ly = lv == lv0 ? ly0 : 0; ly < im->layers; ly++) for (uint32_t y0 = 0; y0 < by; y0 += per) {
            const uint32_t y1 = y0 + per < by ? y0 + per : by; const size_t n = pitch * (y1 - y0); vka_span s;
            if (!vka_scratch(n, 16, &s)) { g_ups_n[1]++; if (!vka_up_drain(&cb) || !vka_scratch(n, 16, &s)) { *nbytes += bytes; return 0; } }
            up_part p[64]; uint32_t np = 0; _Atomic int bad = 0; int fail = 0;
            for (uint32_t y = y0; y < y1; y += sub)
                p[np++] = (up_part){d, t->mem, (uint8_t *)((uintptr_t)s.ptr - (uintptr_t)y0 * pitch), pitch, lv + im->base, ly, y, y + sub < y1 ? y + sub : y1, &bad, .pg = gp};
            if (!up_parallel(p, np, &fail)) for (uint32_t i = 0; i < np; i++) if (up_do(&p[i])) fail = 1;
            if (fail) { VRED_ONCE("texture serial %llu format %#x target %d: no CPU deswizzle", (unsigned long long)t->serial, d->format, d->target); vka_scr_none = none; *nbytes += bytes; return 1; }   // (as upload_mt: it ends there)
            const uint32_t py0 = y0 * f->bh, py1 = y1 * f->bh < h ? y1 * f->bh : h;
            const VkBufferImageCopy c = {s.off, bx * f->bw, (y1 - y0) * f->bh, {im->aspect, lv, ly, 1}, {0, (int32_t)py0, 0}, {w, py1 - py0, 1}};
            cp_record(cb, s.buf, im->img, 1, &c); bytes += n;
            if (!(cb = vka_up_point(cb))) { *nbytes += bytes; return 0; }   // (a GPU hang)
        }
    }
    vka_scr_none = none;   // (its refusals are made good)
    *nbytes += bytes;
    ups_line("uploaded in bands", im);
    return 1;
}
// Zero texels in every level and layer of an image nothing was ever uploaded into whole. cb: outside a pass
static void ups_zero(vka_img *im, VkCommandBuffer cb) {
    if (!cb || im->f.kind >= 3) return;
    vka_barrier(cb);   // (after the pieces of it that were copied)
    if (!compressed(&im->f)) {
        const VkImageSubresourceRange rg = {im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}; const VkClearColorValue z = {{0}};
        vk.vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
    } else if (im->d.target != NVN_TEXTURE_TARGET_3D) {
        const int st = g_zstate;
        for (uint32_t lv = 0; lv < im->levels; lv++) {
            const uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, bx = (w + im->f.bw - 1) / im->f.bw, by = (h + im->f.bh - 1) / im->f.bh;
            for (uint32_t ly = 0; ly < im->layers; ly++) if (!zero_rows(im, cb, lv, ly, w, h, bx, (size_t)bx * im->f.bpb, 0, by)) { if (!st) g_zstate = 0; return; }   // (its buffer not made now: tried again by the next one)
        }
    }
    vka_barrier(cb);
}
static void up_short(vka_img *im, VkCommandBuffer cb, uint64_t bytes) {   // (upload: a scratch request of it got no memory)
    g_ups_n[2]++;
    if (!im->upok) ups_zero(im, cb);
    if (g_nups < UPS_MAX) {
        const uint64_t w = t_ups_wait ? (t_ups_wait * 2 < 1600000000ull ? t_ups_wait * 2 : 1600000000ull) : 100000000ull;
        g_ups[g_nups].serial = im->serial; g_ups[g_nups].due = now_ns() + w; g_ups[g_nups].wait = w; g_ups[g_nups].bytes = bytes; g_nups++;
    }
    ups_line(im->upok ? "keeps its last content for now" : "shows zeros for now", im);
}
// The block-linear pieces of a texture of at least DM_VK_UPLOAD_MT_MIN bytes, deswizzled in parallel into their scratch spans and copied; 0 = not taken (the serial path does it)
static int upload_mt(vka_img *im, const tex_t *t, VkCommandBuffer cb, uint64_t *nbytes, const nvn_src_pages *gp) {
    const nvn_texdesc *d = &t->d; const vka_fmt *f = &im->f;
    int is3d = d->target == NVN_TEXTURE_TARGET_3D;
    if (vka_nan_on() || (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) || f->kind >= 3 || f->astc_bw) return 0;   // (ASTC decoded on the CPU: the serial path)
    uint64_t total = 0; uint32_t npieces = im->levels * im->layers;
    for (uint32_t lv = 0; lv < im->levels; lv++) {
        uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, z = is3d ? (im->depth >> lv ? im->depth >> lv : 1) : 1;
        total += (uint64_t)((w + f->bw - 1) / f->bw) * f->bpb * ((h + f->bh - 1) / f->bh) * z * im->layers;
    }
    int minb = VKA_ENV("DM_VK_UPLOAD_MT_MIN", 256 << 10);
    if (total < (uint64_t)(minb > 0 ? minb : 1) || npieces > 4096 || VKA_ENV("DM_VK_UPLOAD_MT", 3) <= 0) return 0;
    typedef struct { vka_span s; uint32_t lv, ly, w, h, z, bx, by; size_t pitch; _Atomic int bad; } piece_t;
    piece_t *pc = malloc(npieces * sizeof *pc); up_part *parts = NULL; uint32_t np = 0, cap = 0;
    if (!pc) return 0;
    uint32_t k = 0; int cut = 0;
    for (uint32_t lv = 0; lv < im->levels; lv++) {
        uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, z = is3d ? (im->depth >> lv ? im->depth >> lv : 1) : 1;
        uint32_t bx = (w + f->bw - 1) / f->bw, by = (h + f->bh - 1) / f->bh; size_t pitch = (size_t)bx * f->bpb, piece = pitch * by * z;
        int rows = nvn_deswizzle_block_rows(d, lv + im->base);   // (EglantinePS5: the texture's level; an image made one smaller starts at its level 1)
        if (rows < 0 || (uint32_t)rows != by) { free(pc); free(parts); return 0; }   // (a shape the serial path reports)
        for (uint32_t ly = 0; ly < im->layers; ly++, k++) {
            piece_t *q = &pc[k]; *q = (piece_t){{0}, lv, ly, w, h, z, bx, by, pitch, 0};
            if (!vka_scratch(piece, 16, &q->s)) { cut = 1; goto cut; }   // (no scratch: the pieces before it are uploaded; EglantinePS5: it and those after it by up_bands, below)
            // Runs of block rows of at least ~64 KB (all slices of a 3D level in each)
            uint32_t per = (uint32_t)((65536 + pitch * z - 1) / (pitch * z)); if (!per) per = 1;
            for (uint32_t y = 0; y < by; y += per) {
                if (np == cap) { cap = cap ? cap * 2 : 64; up_part *n2 = realloc(parts, cap * sizeof *parts); if (!n2) { free(pc); free(parts); return 0; } parts = n2; }
                parts[np++] = (up_part){d, t->mem, q->s.ptr, pitch, lv + im->base, ly, y, y + per < by ? y + per : by, &q->bad, .pg = gp};
            }
        }
    }
cut:;
    int fail = 0;
    { const uint64_t t0 = nt_t0();   // (EglantinePS5: the burst line's deswizzles)
      if (!up_parallel(parts, np, &fail)) { for (uint32_t i = 0; i < np; i++) if (up_do(&parts[i])) fail = 1; }
      nt_end(NT_DESW, t0); }
    free(parts);
    // A piece that could not be deswizzled ends the upload there, as on the serial path: the pieces before it are copied, it and those after it are not
    if (fail) VRED_ONCE("texture serial %llu format %#x target %d: no CPU deswizzle", (unsigned long long)t->serial, d->format, d->target);
    uint64_t bytes = 0;
    // (EglantinePS5, DM_VK_UPLOAD_COPY_BATCH: the pieces of one staging buffer in one call, in the same order)
    const int batch = copy_batch_on(); cp_pend pp = {.img = im->img};
    for (uint32_t i = 0; i < k; i++) {
        piece_t *q = &pc[i];
        if (atomic_load(&q->bad)) break;
        VkBufferImageCopy c = {q->s.off, q->bx * f->bw, q->by * f->bh, {im->aspect, q->lv, q->ly, 1}, {0, 0, 0}, {q->w, q->h, q->z}};
        if (!batch) cp_record(cb, q->s.buf, im->img, 1, &c);
        else { if (pp.n && (q->s.buf != pp.b || pp.n == CP_PEND)) cp_flush(cb, &pp); pp.b = q->s.buf; pp.rg[pp.n++] = c; }
        bytes += q->pitch * q->by * q->z;
    }
    cp_flush(cb, &pp);
    const uint32_t clv = cut ? pc[k].lv : 0, cly = cut ? pc[k].ly : 0;
    free(pc);
    *nbytes = bytes;
    if (cut && !fail && !is3d && ups_on()) { const uint32_t none = vka_scr_none - 1; if (up_bands(im, t, cb, nbytes, gp, clv, cly)) vka_scr_none = none; }   // (EglantinePS5; none: before the refusal that cut it)
    return 1;
}
// ---------- EglantinePS5 (DM_VK_UPLOAD_DEFER, read at each burst, default 1: two of six freezes left in a sports game; 0: off): a burst's bytes put into their staging by helpers ----------
// A shader that reads the texture pool by index makes every pending ID's image first (vka_tex_lazy_make): 5,646 images and 1,099 MiB in one frame of an adventure game,
// 10,450 and 1,423 MiB in one of a sports game (runs 392f, run 390m), each texture deswizzled into its staging on the replay thread before the
// next was looked at. With the switch on, that thread takes the staging, records the copy and goes on; the bytes (the deswizzle of a block-linear texture, the plain
// copy of an ASTC one that the format scan did not copy already) are a job here that DM_VK_UPLOAD_DEFER_THREADS (3, at most 6) vk-upload threads take.
//   - Jobs exist only while vka_tex_lazy_make runs (uj_begin to uj_end), of one thread at a time, and only for the open upload batch. up_flush_in (vka_dev.c), the one
//     place a batch is ended and submitted, calls vka_tex_jobs_finish first, whoever sends it and why.
//   - vka_tex_jobs_finish does itself what no helper has begun and waits only for parts already running (at most ~UJ_PART bytes each).
//   - No lock while a burst runs: a job is claimed by compare-and-swap, a helper with nothing to do sleeps 50 us at a time, and so does whoever waits for one. The
//     console's threads are FIFO: a helper that has begun a part keeps its CPU against threads of its priority, and if it does lose it nobody waits for a lock of its.
//     Outside a burst the helpers sleep on a condition variable. Without a CPU for them all is done where it was before, at the batch's end.
//   - What a job reads is what the upload would have read: the guest's storage through its backing, after the stamp and the write protection (upload_tracked), while the
//     thread that queued it keeps nvn_pool_use (UJ.hold), so no pool goes away and nothing is unmapped under it. A slot the memory service packed, lent or holds in
//     units comes back by the helper's own fault, in the handler every thread of the process has (as for the vk-upload threads of up_parallel, which read the same
//     storage in the same way); its name makes it a renderer's thread there. The unpack-ahead list's reader is where the oldest unfinished job is (uj_pos).
//   - Left to the replay thread, and counted: a copy of the storage (GPU writes not yet done, unmapped pages), storage that is not the guest's, linear, converted, depth,
//     tall and sparse textures, a shape the deswizzle refuses, no staging in one go, a full ring; an ASTC texture its format scan reads (the image's format needs it)
enum { UJ_N = 4096, UJ_PART = 128 << 10, UJ_MIN = 64 };
typedef struct { uint8_t *dst; const uint8_t *src; size_t n; uint32_t lv, ly, by, z; } uj_piece;   // src: a plain copy of n bytes; NULL: level lv, layer ly deswizzled, n its pitch
typedef struct uj_up { struct uj_up *next; nvn_texdesc d; const uint8_t *src; nvn_src_pages gp; _Atomic int mine; uint32_t n; uj_piece p[]; } uj_up;   // an upload (gp.pg: its page table, freed with it); mine: a part of it done by the replay thread
typedef struct { uj_up *u; uint32_t p0, p1, y0, y1; uint64_t bytes; unsigned pos; _Atomic uint64_t fin; } uj_ent;   // pieces [p0, p1), rows [y0, y1) of each; fin: its number + 1 once it is done
static uj_ent g_uj[UJ_N];
static struct { _Atomic uint64_t pub, next, done; _Atomic int active, busy, up; pthread_mutex_t mu; pthread_cond_t cv;
                uint64_t chk; uj_up *ups; int hold; unsigned pos; } UJ = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};   // (chk on: the thread with t_uj_own only)
// EglantinePS5 (DM_VK_UPLOAD_DEFER_SCAN, live, default 1; only with DM_VK_UPLOAD_DEFER): the ASTC format scans too. The replay thread read each new ASTC texture's storage for
// its format (astc_pre_make: 3,156-4,337 textures, 240-342 MiB a burst in run 393d, 100-150 ms of it without the unpacks), so the helpers were never given those copies. With the whole
// burst known before it starts, a helper scans the textures up to UJS_AHEAD places ahead of it (ascan_run, as vk-texwarm: the stamp, the write protection, then the read;
// nothing kept for storage the tracker does not cover), and the replay thread takes the answers (ascan_get: only while no page was written since) and leaves the copy to
// a job (uj_copy). A texture whose scan is not over when the replay thread comes to it is scanned there as before: nobody waits. The same scans, answers and images.
// The list is the burst's thread's: written before n is published, and no helper is in it once n is 0 and in is 0 (ujs_end)
enum { UJS_AHEAD = 128, UJS_NOW = 24, UJS_MAX = 4 << 20 };
typedef struct { const uint8_t *mem; uint64_t n; unsigned pos; } ujs_ent;
static ujs_ent *g_ujs; static uint32_t g_ujscap;
static struct { _Atomic uint32_t n, next, in, at; } UJS;   // n: listed (0: none), next: to be taken, in: helpers looking at the list, at: the replay thread's place
static _Atomic uint64_t g_ujs_n[5];   // listed, scanned, bytes, ns, left (passed by the replay thread, or an answer was there)
static int ascan_fresh(const uint8_t *mem, uint64_t n);   // (below, with vk-texwarm)
// A helper: the next texture within `ahead` places of the replay thread scanned. 0: none there
static int ujs_scan(unsigned ahead) {
    int did = 0;
    if (!atomic_load(&UJS.n)) return 0;
    atomic_fetch_add(&UJS.in, 1);
    for (;;) {
        uint32_t i = atomic_load(&UJS.next); const uint32_t n = atomic_load(&UJS.n);   // (0 from ujs_end on)
        if (i >= n) break;
        const unsigned at = atomic_load(&UJS.at), pos = g_ujs[i].pos;
        if (pos > at + ahead) break;
        if (!atomic_compare_exchange_strong(&UJS.next, &i, i + 1)) continue;
        const uint64_t t0 = now_ns();
        if (pos <= at || ascan_fresh(g_ujs[i].mem, g_ujs[i].n) || !ascan_run(g_ujs[i].mem, g_ujs[i].n)) { atomic_fetch_add_explicit(&g_ujs_n[4], 1, memory_order_relaxed); continue; }
        atomic_fetch_add_explicit(&g_ujs_n[1], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_ujs_n[2], g_ujs[i].n, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_ujs_n[3], now_ns() - t0, memory_order_relaxed);
        did = 1; break;
    }
    atomic_fetch_sub(&UJS.in, 1);
    return did;
}
static __thread int t_uj_own;   // this thread's burst
static __thread int t_uj_ok;    // in it, a pool ID's texture is being made inside nvn_pool_use (write_tex): its upload may be put off (UJ.hold then takes no lock)
static __thread int t_uj_src;   // upload: t->mem is the guest's storage in one run of its backing, or there is a page table of it
static __thread int t_uj_gp;    // the upload's page table went with its job
enum { UJ_TEX, UJ_TEXB, UJ_TH, UJ_TR, UJ_BH, UJ_BR, UJ_PH, UJ_PR, UJ_NSH, UJ_NSR, UJ_FLT, UJ_FLTNS, UJ_W, UJ_WNS, UJ_L_SRC, UJ_L_KIND, UJ_L_SHAPE, UJ_L_STAGING, UJ_L_FULL, UJ_L_SCAN, UJ_L_SCANB, UJ_C };
_Static_assert((int)UJ_L_SCAN == (int)UJ_L_SCAN_ && (int)UJ_L_SCANB == (int)UJ_L_SCANB_, "upload_astc_gpu's names of them");
static _Atomic uint64_t g_uj_n[UJ_C], g_uj_maxw;
static inline void uj_add(int k, uint64_t n) { atomic_fetch_add_explicit(&g_uj_n[k], n, memory_order_relaxed); }
static void uj_do(const uj_ent *e) {
    const uj_up *u = e->u;
    for (uint32_t i = e->p0; i < e->p1; i++) {
        const uj_piece *p = &u->p[i];
        if (p->src) { memcpy(p->dst, p->src, p->n); continue; }
        const uint32_t y1 = e->y1 < p->by ? e->y1 : p->by;
        if (u->gp.pg ? nvn_deswizzle_rows_pages(&u->d, p->lv, p->ly, &u->gp, p->dst, p->n, e->y0, y1) : nvn_deswizzle_rows(&u->d, p->lv, p->ly, u->src, p->dst, p->n, e->y0, y1)) {
            // (not reached: uj_defer asked for this level and layer before; its copy is recorded, so zeros, not what the staging held)
            VRED_ONCE("a texture put off for the upload helpers was not deswizzled (format %#x level %u layer %u): zeros", u->d.format, p->lv, p->ly);
            for (uint32_t z = 0; z < p->z; z++) memset(p->dst + ((size_t)z * p->by + e->y0) * p->n, 0, (size_t)(y1 - e->y0) * p->n);
        }
    }
}
static int uj_take(uint64_t *out) {
    uint64_t i = atomic_load(&UJ.next);
    while (i < atomic_load_explicit(&UJ.pub, memory_order_acquire)) if (atomic_compare_exchange_weak(&UJ.next, &i, i + 1)) { *out = i; return 1; }
    return 0;
}
static void uj_part(uint64_t i, int helper) {
    uj_ent *e = &g_uj[i % UJ_N]; const uint64_t t0 = now_ns(), bytes = e->bytes;
    unsigned long long f0[4] = {0}, f1[4] = {0}; const int fl = helper && eden_guest_thread_faults; if (fl) eden_guest_thread_faults(f0);
    if (!helper) atomic_store_explicit(&e->u->mine, 1, memory_order_relaxed);
    uj_do(e);
    if (fl) { eden_guest_thread_faults(f1); if (f1[0] != f0[0]) { uj_add(UJ_FLT, f1[0] - f0[0]); uj_add(UJ_FLTNS, f1[1] - f0[1]); } }
    uj_add(helper ? UJ_BH : UJ_BR, bytes); uj_add(helper ? UJ_PH : UJ_PR, 1); uj_add(helper ? UJ_NSH : UJ_NSR, now_ns() - t0);
    atomic_store_explicit(&e->fin, i + 1, memory_order_release);   // (e may be another job's from here on)
    atomic_fetch_add(&UJ.done, 1);                                 // (and its upload gone)
}
static void uj_nap(void) { const struct timespec ts = {0, 50000}; nanosleep(&ts, NULL); }
static void uj_wake(void) { pthread_mutex_lock(&UJ.mu); pthread_cond_broadcast(&UJ.cv); pthread_mutex_unlock(&UJ.mu); }   // (the shutdown, vka_thread; a burst's start)
static void *uj_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-upload");
    while (!vka_leaving()) {
        pthread_mutex_lock(&UJ.mu); while (!atomic_load(&UJ.active) && !vka_leaving()) pthread_cond_wait(&UJ.cv, &UJ.mu); pthread_mutex_unlock(&UJ.mu);
        for (uint64_t i; atomic_load(&UJ.active) && !vka_leaving(); ) { if (ujs_scan(UJS_NOW)) continue; if (uj_take(&i)) uj_part(i, 1); else if (!ujs_scan(UJS_AHEAD)) uj_nap(); }   // (the scans the replay thread comes to next, its bytes, the scans further on; a part begun is always ended: leaving is looked at between them)
    }
    atomic_fetch_sub(&UJ.up, 1);
    return NULL;
}
static void uj_let_go(void) {   // (the burst's thread) nothing is under way: the uploads' memory and the pools let go of
    while (UJ.ups) { uj_up *u = UJ.ups; UJ.ups = u->next; uj_add(atomic_load(&u->mine) ? UJ_TR : UJ_TH, 1); free((void *)u->gp.pg); free(u); }
    if (UJ.hold) { UJ.hold = 0; nvn_pool_use(0); }
}
static int uj_all_done(void) { return atomic_load(&UJ.done) == atomic_load(&UJ.pub); }
void vka_tex_jobs_finish(void) {
    // (another thread's call: the sender of the batch holds it (vka_up_begin's lock), so no job is added meanwhile)
    if (!uj_all_done()) {
        const uint64_t p = atomic_load(&UJ.pub);
        for (uint64_t i; uj_take(&i); ) uj_part(i, 0);
        if (atomic_load(&UJ.done) < p) {
            const uint64_t t0 = now_ns();
            for (int k = 0; k < 256 && atomic_load(&UJ.done) < p; k++) sched_yield();
            while (atomic_load(&UJ.done) < p) uj_nap();
            const uint64_t w = now_ns() - t0; uj_add(UJ_W, 1); uj_add(UJ_WNS, w);
            uint64_t m = atomic_load(&g_uj_maxw); while (w > m && !atomic_compare_exchange_weak(&g_uj_maxw, &m, w)) {}
        }
    }
    if (t_uj_own) uj_let_go();
}
static int uj_begin(VkCommandBuffer cb, int pending) {   // 1: this thread's burst (uj_end ends it). No lock held
    int want = VKA_ENV("DM_VK_UPLOAD_DEFER", 1) ? VKA_ENV("DM_VK_UPLOAD_DEFER_THREADS", 3) : 0; if (want > 6) want = 6;
    if (want <= 0 || pending < UJ_MIN || !cb || cb != vka_rp_cb() || vka_t_par_worker || !vka_up_on() || vka_upload_hook || vka_nan_on() || gd_mode() < 3 || vka_leaving()) return 0;
    if (atomic_exchange(&UJ.busy, 1)) return 0;
    while (atomic_load(&UJ.up) < want) { atomic_fetch_add(&UJ.up, 1); if (vka_thread(uj_main, NULL, uj_wake)) { atomic_fetch_sub(&UJ.up, 1); break; } }
    if (atomic_load(&UJ.up) <= 0) { atomic_store(&UJ.busy, 0); return 0; }
    t_uj_own = 1; atomic_store(&UJ.active, 1); uj_wake();
    return 1;
}
static void ujs_end(void) { if (atomic_exchange(&UJS.n, 0)) while (atomic_load(&UJS.in)) uj_nap(); }   // (the burst's thread) no helper reads the list after this (one may end the scan it is at: at most UJS_MAX bytes)
static void uj_end(void) {   // no lock held
    ujs_end();
    vka_tex_jobs_finish();
    t_uj_own = 0; atomic_store(&UJ.active, 0); atomic_store(&UJ.busy, 0);
}
static uint64_t uj_oldest(void) {   // the first job not done, or the next to be queued
    const uint64_t p = atomic_load(&UJ.pub);
    while (UJ.chk < p && atomic_load_explicit(&g_uj[UJ.chk % UJ_N].fin, memory_order_acquire) == UJ.chk + 1) UJ.chk++;
    return UJ.chk;
}
static unsigned uj_pos(unsigned k) {   // the burst comes to its place k: where the reading is; what is over is let go of
    UJ.pos = k;
    const uint64_t o = uj_oldest();
    if (o == atomic_load(&UJ.pub)) { if (uj_all_done()) uj_let_go(); return k; }
    return g_uj[o % UJ_N].pos;
}
static uj_up *uj_new(const tex_t *t, uint32_t n) { uj_up *u = calloc(1, sizeof *u + (size_t)n * sizeof *u->p); if (u) { u->d = t->d; u->src = t->mem; u->n = n; } return u; }
static int uj_room(uint64_t parts) { return atomic_load(&UJ.pub) + parts - uj_oldest() <= UJ_N; }
static uint32_t uj_per(const uj_piece *p) {   // rows a part of a large level holds, all its slices' (0: it is not cut)
    const size_t row = p->n * p->z; if (p->src || row * p->by <= 2 * (size_t)UJ_PART) return 0;
    return row < UJ_PART ? (uint32_t)(UJ_PART / row) : 1;
}
static uint64_t uj_bytes(const uj_piece *p) { return p->src ? p->n : (uint64_t)p->n * p->z * p->by; }
// The upload's jobs (make 0: how many): a large level in runs of rows, the small pieces together up to UJ_PART
static uint64_t uj_cut(uj_up *u, int make) {
    uint64_t n = 0, at = atomic_load(&UJ.pub);
    for (uint32_t i = 0; i < u->n; ) {
        const uint32_t per = uj_per(&u->p[i]);
        if (per) {
            for (uint32_t y = 0; y < u->p[i].by; y += per, n++) if (make) {
                const uint32_t y1 = u->p[i].by - y > per ? y + per : u->p[i].by;
                uj_ent *e = &g_uj[(at + n) % UJ_N]; e->u = u; e->p0 = i; e->p1 = i + 1; e->y0 = y; e->y1 = y1; e->bytes = (uint64_t)u->p[i].n * u->p[i].z * (y1 - y); e->pos = UJ.pos; }
            i++; continue;
        }
        uint32_t j = i; uint64_t b = 0;
        do b += uj_bytes(&u->p[j++]); while (j < u->n && !uj_per(&u->p[j]) && b + uj_bytes(&u->p[j]) <= UJ_PART);
        if (make) { uj_ent *e = &g_uj[(at + n) % UJ_N]; e->u = u; e->p0 = i; e->p1 = j; e->y0 = 0; e->y1 = UINT32_MAX; e->bytes = b; e->pos = UJ.pos; }
        n++; i = j;
    }
    return n;
}
static void uj_queue(uj_up *u, uint64_t bytes) {   // (this thread is in nvn_pool_use: one more hold of its own, until the jobs are done)
    if (!UJ.hold) { UJ.hold = 1; nvn_pool_use(1); }
    u->next = UJ.ups; UJ.ups = u;
    const uint64_t n = uj_cut(u, 1);
    atomic_fetch_add_explicit(&UJ.pub, n, memory_order_release);
    uj_add(UJ_TEX, 1); uj_add(UJ_TEXB, bytes);
}
// A block-linear texture's upload into the open batch: its staging taken and its copies recorded here, its bytes a job. 0: not taken, nothing done
static int uj_defer(vka_img *im, const tex_t *t, VkCommandBuffer cb, uint64_t *nbytes, const nvn_src_pages *gp) {
    const nvn_texdesc *d = &t->d; const vka_fmt *f = &im->f; const int is3d = d->target == NVN_TEXTURE_TARGET_3D;
    if (!cb || !vka_up_is(cb) || im->vpool || im->tall || f->fx || f->astc_bw || f->kind >= 3 || (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) { uj_add(UJ_L_KIND, 1); return 0; }
    if (!t_uj_src) { uj_add(UJ_L_SRC, 1); return 0; }
    const uint32_t np = im->levels * im->layers;
    if (!np || np > 4096) { uj_add(UJ_L_SHAPE, 1); return 0; }
    uj_up *u = uj_new(t, np); if (!u) { uj_add(UJ_L_STAGING, 1); return 0; }
    uint64_t total = 0; uint32_t k = 0;
    for (uint32_t lv = 0; lv < im->levels; lv++) {
        const uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, z = is3d ? (im->depth >> lv ? im->depth >> lv : 1) : 1;
        const uint32_t bx = (w + f->bw - 1) / f->bw, by = (h + f->bh - 1) / f->bh; const size_t pitch = (size_t)bx * f->bpb;
        for (uint32_t ly = 0; ly < im->layers; ly++, k++) {
            // (no rows asked for: whether the deswizzle takes this level and layer at this pitch. The shapes it refuses are the serial path's to report)
            const int no = gp ? nvn_deswizzle_rows_pages(d, lv + im->base, ly, gp, NULL, pitch, 0, 0) : nvn_deswizzle_rows(d, lv + im->base, ly, t->mem, NULL, pitch, 0, 0);
            if (no || nvn_deswizzle_block_rows(d, lv + im->base) != (int)by) { free(u); uj_add(UJ_L_SHAPE, 1); return 0; }
            u->p[k] = (uj_piece){.n = pitch, .lv = lv + im->base, .ly = ly, .by = by, .z = z};
            total += (pitch * by * z + 15) & ~(uint64_t)15;
        }
    }
    if (!uj_room(uj_cut(u, 0))) { free(u); uj_add(UJ_L_FULL, 1); return 0; }
    // The staging: one span up to 4 MiB, else one a piece. Refused: nothing is queued or recorded, and the paths below ask again their own way
    const uint32_t none = vka_scr_none; vka_span one = {0}, *sp = total <= (4u << 20) ? NULL : malloc(np * sizeof *sp); int ok = 1;
    if (total <= (4u << 20)) ok = vka_scratch(total, 16, &one);
    else for (k = 0, ok = sp != NULL; k < np && ok; k++) ok = vka_scratch((VkDeviceSize)uj_bytes(&u->p[k]), 16, &sp[k]);
    if (!ok) { vka_scr_none = none; free(sp); free(u); uj_add(UJ_L_STAGING, 1); return 0; }
    uint64_t at = 0, bytes = 0; cp_pend pp = {.img = im->img}; const int batch = copy_batch_on();
    for (k = 0; k < np; k++) {
        uj_piece *p = &u->p[k]; const uint32_t lv = p->lv - im->base; const uint64_t n = uj_bytes(p);
        const vka_span s = sp ? sp[k] : (vka_span){one.buf, one.ptr + at, one.off + at};
        p->dst = s.ptr; at += (n + 15) & ~(uint64_t)15; bytes += n;
        const uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1;
        const VkBufferImageCopy c = {s.off, (w + f->bw - 1) / f->bw * f->bw, p->by * f->bh, {im->aspect, lv, p->ly, 1}, {0, 0, 0}, {w, h, p->z}};
        if (!batch) { cp_record(cb, s.buf, im->img, 1, &c); continue; }
        if (pp.n && (s.buf != pp.b || pp.n == CP_PEND)) cp_flush(cb, &pp);
        pp.b = s.buf; pp.rg[pp.n++] = c;
    }
    cp_flush(cb, &pp);
    free(sp);
    if (gp) { u->gp = *gp; t_uj_gp = 1; }
    uj_queue(u, bytes);
    *nbytes = bytes;
    return 1;
}
// n bytes of guest storage into the staging of an ASTC decode recorded into the open batch (upload_astc_gpu's one copy): a job. 0: not taken
static int uj_copy(const tex_t *t, VkCommandBuffer cb, uint8_t *dst) {
    if (!t_uj_ok) return 0;
    if (!cb || !vka_up_is(cb) || VKA_ENV("DM_VK_ASTC_STATS", 0)) { uj_add(UJ_L_KIND, 1); return 0; }
    enum { RUNS = 1024 }; const uint64_t n = t->L.size; uint32_t np = 0; struct { const uint8_t *b; uint64_t o; size_t n; } *r = malloc(RUNS * sizeof *r);
    for (uint64_t o = 0; r && o < n; ) {
        size_t len = (size_t)(n - o); const uint8_t *b = t_uj_src ? t->mem + o : dm_guest_run((uintptr_t)t->mem + o, (size_t)(n - o), &len);
        if (!b || !len) { np = 0; break; }   // (a page not mapped, or not the guest's memory: a copy of the storage)
        for (size_t q = 0; q < len; q += UJ_PART) {
            if (np == RUNS) { np = 0; o = n; break; }
            r[np].b = b + q; r[np].o = o + q; r[np].n = len - q < UJ_PART ? len - q : UJ_PART; np++; }
        o += len;
    }
    uj_up *u = np ? uj_new(t, np) : NULL;
    for (uint32_t i = 0; u && i < np; i++) u->p[i] = (uj_piece){.dst = dst + r[i].o, .src = r[i].b, .n = r[i].n};
    free(r);
    if (!u) { uj_add(UJ_L_SRC, 1); return 0; }
    if (!uj_room(uj_cut(u, 0))) { free(u); uj_add(UJ_L_FULL, 1); return 0; }
    if (!t_uj_src) gd_count(2, n);   // (else counted by upload)
    uj_queue(u, n);
    return 1;
}
static void uj_burst_part(char *o, size_t n, int emit) {   // the hitch report's "new textures" line's part (vka_tex_burst_line), since its last call
    static uint64_t was[UJ_C]; uint64_t d[UJ_C];
    for (int k = 0; k < UJ_C; k++) { const uint64_t x = atomic_load_explicit(&g_uj_n[k], memory_order_relaxed); d[k] = x - was[k]; was[k] = x; }
    static uint64_t swas[5]; uint64_t s[5]; for (int k = 0; k < 5; k++) { const uint64_t x = atomic_load_explicit(&g_ujs_n[k], memory_order_relaxed); s[k] = x - swas[k]; swas[k] = x; }
    const uint64_t mw = atomic_exchange(&g_uj_maxw, 0); uint64_t any = s[0]; for (int k = 0; k < UJ_C; k++) any |= d[k];
    if (n) o[0] = 0;
    if (!emit || !n || !any) return;
    snprintf(o, n, "; staging filled by helpers (DM_VK_UPLOAD_DEFER): %llu textures put off (%.1f MiB), %llu all by helpers, %llu in part or all here at a batch's end; helpers %llu parts, %.1f MiB, %.1f ms "
                   "(faults %llu, %.1f ms), here %llu parts, %.1f MiB, %.1f ms; waits for a part a helper had begun %llu (%.2f ms, the longest %.2f); not put off: a copy or not the guest's storage %llu, "
                   "linear, converted, tall, sparse or outside a batch %llu, shape %llu, staging %llu, ring full %llu, read by their format scan %llu (%.1f MiB)",
             (unsigned long long)d[UJ_TEX], d[UJ_TEXB] / 1048576.0, (unsigned long long)d[UJ_TH], (unsigned long long)d[UJ_TR], (unsigned long long)d[UJ_PH], d[UJ_BH] / 1048576.0, d[UJ_NSH] / 1e6,
             (unsigned long long)d[UJ_FLT], d[UJ_FLTNS] / 1e6, (unsigned long long)d[UJ_PR], d[UJ_BR] / 1048576.0, d[UJ_NSR] / 1e6, (unsigned long long)d[UJ_W], d[UJ_WNS] / 1e6, mw / 1e6,
             (unsigned long long)d[UJ_L_SRC], (unsigned long long)d[UJ_L_KIND], (unsigned long long)d[UJ_L_SHAPE], (unsigned long long)d[UJ_L_STAGING], (unsigned long long)d[UJ_L_FULL],
             (unsigned long long)d[UJ_L_SCAN], d[UJ_L_SCANB] / 1048576.0);
    if (s[0]) { const size_t k = strlen(o); snprintf(o + k, n - k, "; ASTC format scans by the helpers (DM_VK_UPLOAD_DEFER_SCAN): %llu listed, %llu scanned (%.1f MiB, %.1f ms), %llu left (passed, untracked or an answer there)",
                                                     (unsigned long long)s[0], (unsigned long long)s[1], s[2] / 1048576.0, s[3] / 1e6, (unsigned long long)s[4]); }
}
static int img_own(vka_img *im, VkCommandBuffer cb);
static int img_unscale(vka_img *im, VkCommandBuffer cb, const char *why);
static void upload(vka_img *im, const tex_t *t, VkCommandBuffer cb) {   // (callers hold g_tmu)
    const uint64_t s0 = nt_t0();   // (EglantinePS5: the burst line's uploads and their storage lookup)
    if (t->mem) nvn_direct_video_trace('U', t->mem, t->L.size, t->serial);
    if (im->scaled) img_unscale(im, cb, "a CPU upload");   // (the storage's texels are the texture's size)
    if (im->m.z) img_own(im, cb);   // a CPU write into a zero-shared image's storage (vka_tex_prepare): memory of its own before the upload
    const int kind = im->vpool ? 1 : im->f.astc_bw ? (vka_astc_gpu_on() ? 0 : 2) : 3;
    // EglantinePS5 (DM_VK_GUEST_READ_DIRECT): storage that lies in the backing in one run is read there, as a copy of it is (upload_tracked); not a virtual pool's
    // (read through its page table), and not for the upload hook, which is given the texture. Storage in several runs: the GPU ASTC decode copies its levels run by
    // run (up_bytes_g); for the other paths (the deswizzle reads anywhere in a level) DM_VK_GUEST_READ_DIRECT=3 (the default) reads it through a table of its pages
    // (gp_make: 8 bytes a 4 KiB page, nothing copied; a page the guest unmapped since upload_tracked looked reads as zeros), =2 copies it first, run by run on the
    // helpers, up to DM_VK_GUEST_READ_COPY_MB (live, default 256 since pgo-use150; =3 when the table cannot be made), and =1 leaves it to the window
    tex_t tb; uint8_t *gcopy = NULL; nvn_src_pages gpb = {0}; const nvn_src_pages *gp = NULL;
    t_uj_src = t_uj_gp = 0;   // (EglantinePS5, DM_VK_UPLOAD_DEFER)
    if (!im->vpool && !vka_upload_hook && t->mem && t->L.size && gd_on()) {
        size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)t->mem, (size_t)t->L.size, &len);
        if (b && len == t->L.size) { gd_count(0, len); tb = *t; tb.mem = (uint8_t *)b; t = &tb; t_uj_src = 1; }
        else if (len && kind != 0) {   // (several runs, or a page not mapped: b NULL for the first)
            const int mode = gd_mode();
            if (mode >= 3 && gp_make(t->mem, t->L.size, &gpb)) { gp = &gpb; gd_count(6, t->L.size); t_uj_src = 1; }
            else if (mode >= 2 && b && t->L.size <= (uint64_t)VKA_ENV("DM_VK_GUEST_READ_COPY_MB", 256) << 20 && !dm_guest_unmapped((uintptr_t)t->mem, t->L.size)
                && (gcopy = malloc(t->L.size))) { up_bytes_g(UP_COPY, gcopy, t->mem, (size_t)t->L.size, GDP_UPLOAD); tb = *t; tb.mem = gcopy; t = &tb; }
            else gd_left(GDP_UPLOAD, t->L.size);
        }
    }
    uint64_t t0 = now_ns(), nb = 0;
    if (s0) nt_add(NT_UPSET, t0 - s0);
    const uint32_t none = vka_scr_none;   // (EglantinePS5, DM_VK_UPLOAD_RETRY)
    upload_(im, t, cb, &nb, gp);
    if (__builtin_expect(vka_scr_none != none, 0) && !im->vpool && ups_on()) up_short(im, vka_up_cur(cb), t->L.size);
    else im->upok = 1;
    free(gcopy); if (!t_uj_gp) free((void *)gpb.pg);
    t_uj_src = t_uj_gp = 0;
    const uint64_t dt = now_ns() - t0;
    if (s0) nt_add(NT_UPALL, now_ns() - s0);
    atomic_fetch_add_explicit(&g_up_ns, dt, memory_order_relaxed); atomic_fetch_add_explicit(&g_up_bytes, nb, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_upk_ns[kind], dt, memory_order_relaxed); atomic_fetch_add_explicit(&g_upk_b[kind], nb, memory_order_relaxed); atomic_fetch_add_explicit(&g_upk_n[kind], 1, memory_order_relaxed);
    vka_hitch_leaf(VKA_H_UPLOAD, dt, nb);   // (EglantinePS5: the hitch report, vka.h)
    if (__builtin_expect(im->tas == 1, 0)) tas_done(im);   // (EglantinePS5, DM_VK_TEX_ASYNC: a whole upload of a waiting image is its first content)
}
// EglantinePS5: upload_ for a texture stored in a wider format than its own (vka_fmt.fx, fmt_of_slow: a digging game's RGB32F and A2B10G10R10 SNORM textures on the
// PS5's RADV, dropped before: missing graphics). Each level and layer deswizzled (block-linear) or copied by rows (LINEAR, pitch d.stride) at the texture's own texel
// size into memory of its own, then widened into the image's texels in the staging (fx_rows; the staging is only written), one copy a piece. On the calling thread,
// a piece a copy: such textures are few and small, and the paths of every other format (upload_mt, the copy batch) stay as they are
static void upload_fx(vka_img *im, const tex_t *t, VkCommandBuffer cb, uint64_t *nbytes, const nvn_src_pages *gp) {
    const nvn_texdesc *d = &t->d; const vka_fmt *f = &im->f; const size_t g = fx_gbpb(f->fx);
    const int linear = d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET), is3d = d->target == NVN_TEXTURE_TARGET_3D;
    if (linear && (im->levels > 1 || im->layers > 1 || is3d)) { VRED_ONCE("linear texture with levels or layers (format %#x %ux%u): only level 0 uploaded", d->format, d->width, d->height); }
    if (im->vpool) { if (!im->vbind) upload_sparse_parts(im, cb, 0, 0, 1, 0); return; }   // (a sparse pool's: by bands, widened there)
    uint64_t bytes = 0; const uint8_t *src = t->mem;
    for (uint32_t lv = 0; lv < (linear ? 1 : im->levels) && cb; lv++) {
        const uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, z = is3d ? (im->depth >> lv ? im->depth >> lv : 1) : 1;
        const size_t gpitch = (size_t)w * g, pitch = (size_t)w * f->bpb, piece = pitch * h * z;
        uint8_t *lin = malloc(gpitch * h * z);
        if (!lin) { VRED_ONCE("texture serial %llu format %#x: no memory for a level's texels (%zu bytes): not uploaded", (unsigned long long)t->serial, d->format, gpitch * h * z); break; }
        for (uint32_t ly = 0; ly < (linear ? 1 : im->layers) && cb; ly++) {
            vka_span s; if (!vka_scratch(piece, 16, &s)) { cb = VK_NULL_HANDLE; break; }
            if (linear) { const size_t st = d->stride ? d->stride : gpitch; for (uint32_t y = 0; y < h; y++) { if (gp) nvn_src_read(gp, lin + y * gpitch, y * st, gpitch); else memcpy(lin + y * gpitch, src + y * st, gpitch); } }
            else { const uint64_t d0 = nt_t0(); const int bad = deswz(d, lv, ly, src, gp, lin, gpitch); nt_end(NT_DESW, d0);
                   if (bad) { VRED_ONCE("texture serial %llu format %#x target %d: no CPU deswizzle", (unsigned long long)t->serial, d->format, d->target); cb = VK_NULL_HANDLE; break; } }
            fx_rows(f->fx, s.ptr, pitch, lin, gpitch, w, (size_t)h * z);
            if (vka_upload_hook) vka_upload_hook(t, lv, ly, s.ptr, pitch, piece);
            const VkBufferImageCopy c = {s.off, w, h, {im->aspect, lv, ly, 1}, {0, 0, 0}, {w, h, z}};
            bytes += piece;
            cp_record(cb, s.buf, im->img, 1, &c);
            cb = vka_up_point(cb);
        }
        free(lin);
    }
    *nbytes = bytes;
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOG("texture serial %llu %ux%u format %#x: %llu bytes uploaded from guest memory as VkFormat %d (converted from the texture's %zu bytes a texel)", (unsigned long long)t->serial, im->w, im->h, d->format, (unsigned long long)bytes, f->vk, g);
}
static void upload_(vka_img *im, const tex_t *t, VkCommandBuffer cb, uint64_t *nbytes, const nvn_src_pages *gp) {
    if (__builtin_expect(t_uj_ok, 0) && !(im->f.astc_bw && !im->vpool && vka_astc_gpu_on()) && uj_defer(im, t, cb, nbytes, gp)) return;   // (EglantinePS5, DM_VK_UPLOAD_DEFER)
    if (im->f.astc_bw && !im->vpool && vka_astc_gpu_on()) { const uint64_t a0 = nt_t0(); upload_astc_gpu(im, t, cb, nbytes); nt_end(NT_ASTC, a0); return; }   // (gp: not made for it, upload; its levels are copied run by run)
    if (__builtin_expect(im->tall, 0)) { *nbytes = upload_tall_at(im, &t->d, cb, t->mem, gp, 0); return; }   // (EglantinePS5, DM_VK_TALL_TEX)
    if (__builtin_expect(im->f.fx, 0)) { upload_fx(im, t, cb, nbytes, gp); return; }   // (EglantinePS5: a texture stored in a wider format, fmt_of_slow: its texels converted, above)
    if (!im->vpool && !vka_upload_hook && upload_mt(im, t, cb, nbytes, gp)) return;   // (the hook is on the serial path)   // (a sparse pool's storage is read through its page table below, never at its address)
    const nvn_texdesc *d = &t->d; const vka_fmt *f = &im->f;
    int linear = d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET), is3d = d->target == NVN_TEXTURE_TARGET_3D;
    if (f->kind >= 3) { VRED_ONCE("depth / stencil textures are not uploaded from guest memory yet (format %#x)", d->format); return; }
    if (linear && (im->levels > 1 || im->layers > 1 || is3d)) { VRED_ONCE("linear texture with levels or layers (format %#x %ux%u): only level 0 uploaded", d->format, d->width, d->height); }
    uint64_t bytes = 0;
    // A sparse pool's texture: gathered from its page table by bands, unmapped ones as zero texels (until 2026-11-03 a copy of its whole range was made first)
    if (im->vpool) { if (!im->vbind) upload_sparse_parts(im, cb, 0, 0, 1, 0); return; }   // (a GPU-written one's content is the GPU's: sparse_bind)
    uint8_t *part = NULL; const uint8_t *src = t->mem;
    // (EglantinePS5, DM_VK_UPLOAD_COPY_BATCH: the pieces of one staging buffer go in one call; the batch point only once nothing waits to be recorded, so every piece is copied
    // in the batch its staging was taken for, and every 8 MiB of them. An early end records the pieces before it, as the calls per piece did)
    const int batch = copy_batch_on(); cp_pend pp = {.img = im->img};
    for (uint32_t lv = 0; lv < (linear ? 1 : im->levels); lv++) {
        uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, z = is3d ? (im->depth >> lv ? im->depth >> lv : 1) : 1;
        uint32_t bx = (w + f->bw - 1) / f->bw, by = (h + f->bh - 1) / f->bh;
        size_t pitch = (size_t)bx * f->bpb, piece = pitch * by * z;
        for (uint32_t ly = 0; ly < (linear ? 1 : im->layers); ly++) {
            vka_span s; if (!vka_scratch(piece, 16, &s)) { cp_flush(cb, &pp); free(part); return; }
            if (f->astc_bw) {   // ASTC on a device without it: the level's blocks deswizzled, then transcoded into the BC3 scratch (vka_astc_transcode)
                uint32_t abx = (w + f->astc_bw - 1) / f->astc_bw, aby = (h + f->astc_bh - 1) / f->astc_bh; size_t ap = (size_t)abx * 16;
                uint8_t *blk = malloc(ap * aby * z);
                int bad = !blk || (linear ? 1 : deswz(d, lv + im->base, ly, src, gp, blk, ap)) || vka_astc_transcode(blk, w, h, z, f->astc_bw, f->astc_bh, s.ptr);
                free(blk);
                if (bad) { VRED_ONCE("texture serial %llu format %#x target %d: ASTC not transcoded on the CPU", (unsigned long long)t->serial, d->format, d->target); cp_flush(cb, &pp); free(part); return; }
            }
            else if (linear) { size_t st = d->stride ? d->stride : pitch; for (uint32_t y = 0; y < by; y++) { if (gp) nvn_src_read(gp, s.ptr + y * pitch, y * st, pitch); else memcpy(s.ptr + y * pitch, src + y * st, pitch); } }
            else { const uint64_t d0 = nt_t0(); const int bad = deswz(d, lv + im->base, ly, src, gp, s.ptr, pitch); nt_end(NT_DESW, d0);   // (EglantinePS5: timed for the burst line)
                   if (bad) { VRED_ONCE("texture serial %llu format %#x target %d: no CPU deswizzle", (unsigned long long)t->serial, d->format, d->target); cp_flush(cb, &pp); free(part); return; } }
            if (d->format >= 0x79 && d->format <= 0x94 && vka_nan_on()) {   // DM_VK_NANSCAN: all-zero blocks of ASTC textures (an all-zero ASTC block is an error block)
                uint64_t zb = 0, nb = piece / 16; for (uint64_t k = 0; k < nb; k++) if (!mem_any(s.ptr + 16 * k, 16)) zb++;
                const char *dm = getenv("DM_VK_NANSCAN_DUMP"); static _Atomic int nd;   // <format>x<w>: level 0 of such textures written to DM_TEMP (diagnostic, at most 64)
                if (dm && lv == 0 && ly == 0 && (int)strtol(dm, NULL, 16) == d->format && (uint32_t)atoi(strchr(dm, 'x') ? strchr(dm, 'x') + 1 : "0") == im->w && atomic_fetch_add(&nd, 1) < 64) {
                    char fn[512]; snprintf(fn, sizeof fn, "%s/nan-%llu-%#x-%ux%u.blk", getenv("DM_TEMP") ? getenv("DM_TEMP") : "/data/local/tmp", (unsigned long long)t->serial, d->format, w, h);
                    FILE *fo = fopen(fn, "wb"); if (fo) { fwrite(s.ptr, 1, piece, fo); fclose(fo); VLOG("NaN scan: level 0 of serial %llu written to %s", (unsigned long long)t->serial, fn); }
                }
                static _Atomic int nz; if (zb && atomic_fetch_add(&nz, 1) < 64) VLOG("NaN scan: upload of serial %llu format %#x level %u layer %u: %llu of %llu blocks all zero (storage %p)", (unsigned long long)t->serial, d->format, lv, ly, (unsigned long long)zb, (unsigned long long)nb, (const void *)t->mem);
            }
            if (vka_upload_hook) vka_upload_hook(t, lv + im->base, ly, s.ptr, pitch, piece);
            VkBufferImageCopy c = {s.off, bx * f->bw, by * f->bh, {im->aspect, lv, ly, 1}, {0, 0, 0}, {w, h, z}};
            bytes += piece;
            if (!batch) { cp_record(cb, s.buf, im->img, 1, &c); if (!(cb = vka_up_point(cb))) { free(part); *nbytes = bytes; return; } continue; }
            if (pp.n && (pp.b != s.buf || pp.n == CP_PEND)) cp_flush(cb, &pp);
            pp.b = s.buf; pp.rg[pp.n++] = c; pp.bytes += piece;
            if (pp.bytes >= (8u << 20)) { cp_flush(cb, &pp); pp.bytes = 0; if (!(cb = vka_up_point(cb))) { free(part); *nbytes = bytes; return; } }
        }
    }
    cp_flush(cb, &pp);   // (the batch point: the caller's, vka_tex_get after the first content)
    free(part);
    *nbytes = bytes;
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOG("texture serial %llu %ux%u format %#x: %llu bytes uploaded from guest memory", (unsigned long long)t->serial, im->w, im->h, d->format, (unsigned long long)bytes);
}

