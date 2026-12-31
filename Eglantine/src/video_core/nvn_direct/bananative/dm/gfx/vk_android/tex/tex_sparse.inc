// tex_sparse.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// Making an image: which levels it has, its usage and flags, its memory.
// Owns: the choice of a sparse texture's first level (sparse_base: only what has pages mapped) and img_create, the one place
//   where a texture's VkImage is made, for sparse and ordinary textures alike.
// Lock: the caller holds g_tmu. What a caller wants besides the texture is passed in variables under that lock: g_zwant (a
//   zero-shared image will do), g_xwant (more view formats), g_bwant (its blocks drawn into), g_swant (render scale), g_oomf (answer).
// Threads: whoever makes an image: the replay thread, or a recording worker at a texture's first use.
// No memory: img_create_ lets idle images go once and tries again (evict_any_locked, tex_budget.inc), then answers NULL.
// Entry points: img_create, img_create_b, sparse_base, sparse_sampled, sub_range.
// Uploads of sparse textures are in tex_astc.inc (upload_sparse), the residency tiles in vka_sparse.c.

// ---------- Sparse textures: images of their mapped levels ----------
// A sampled texture of a sparse virtual pool holds what the physical pages mapped behind it hold (hle_nvn.c), and games map only part of it: a racing game's 8192x8192 x 68-layer
// ASTC 8x8 arrays (1.45 GB each, 12 levels) have 25 to 130 MB mapped at the title, its levels from 2048 or 1024 texels down; 45 such textures were 8.8 GB uploaded in one frame
// ("Sparse texture arrays made at their full size" in docs/reference/nvn-objects.md). Vulkan's answer, sparse residency, does not fit them on the Adreno 840: its 3 GiB of sparse
// address space is under the 6.8 GB these textures span. So the image holds only the levels where pages are mapped: image level 0 is the texture's finest level with a mapped
// page in any layer (base), the finer ones are left out. A view or a target of a left-out level starts at the image's level 0 (the finest data there is). Sampling with an
// implicit level of detail picks the same texels as with the whole chain (normalized coordinates on an image 2^base times smaller: the level of detail is base lower, which is
// the level the image numbers from 0), except that the levels finer than base read base; an explicit level of detail, a texel fetch with a level or a size query sees the image's
// numbering (open, nvn-objects.md). Each level and layer is uploaded from the page table only when its pages or mappings change, unmapped pages as zero texels; when a finer level
// is mapped the image is made again with it (rebase), and when the finest mapped level becomes two or more levels coarser it is made again without the finer ones, which frees them.
// DM_VK_SPARSE_LEVELS=0 makes every sparse texture at its full size (the earlier behaviour)
static int sparse_sampled(const tex_t *t, const vka_fmt *f) {   // a sparse pool's texture whose content is its storage (storage_mode ST_SPARSE)
    const nvn_texdesc *d = &t->d;
    return t->mem && t->pool && pool_sparse(t->pool) && d->samples <= 1 && f->kind < 3 && d->target != NVN_TEXTURE_TARGET_BUFFER
        && !(d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_IMAGE));
}
// A sparse pool's SPARSE texture whose content is the GPU's (a render target or shader image: COMPRESSIBLE or IMAGE, which sparse_sampled leaves out): on the original console only
// its mapped 64 KB pages have memory. A racing game's version 1.8.0 makes ten of them after its first frames (16384x16384 R8, 8192x8192 RG16 / R16 terrain render targets, kartnative's
// note: 8-26 MB mapped each), 3.4 GB as dense images. A residency image from level 0 (the game renders into it), its tiles bound behind the mapped pages and nothing uploaded (sparse_bind)
static int sparse_gpu(const tex_t *t, const vka_fmt *f) {
    const nvn_texdesc *d = &t->d;
    return t->mem && t->pool && (d->flags & NVN_TEXTURE_FLAGS_SPARSE) && (d->flags & (NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_IMAGE)) && pool_sparse(t->pool) && d->samples <= 1
        && f->kind < 3 && (d->target == NVN_TEXTURE_TARGET_2D || d->target == NVN_TEXTURE_TARGET_2D_ARRAY) && !(d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET));
}
static int sparse_levels_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_SPARSE_LEVELS"); on = !e || atoi(e) != 0; } return on; }
static void sub_range(const nvn_texdesc *d, const nvn_texlayout *L, uint32_t lv, uint32_t ly, uint64_t *off, uint64_t *len) {   // level lv of layer ly in the storage
    uint32_t n = d->levels ? d->levels : 1;
    uint64_t o = nvn_tex_level_offset(d, lv), e = lv + 1 < n ? nvn_tex_level_offset(d, lv + 1) : L->layer_size;
    *off = (uint64_t)ly * L->layer_size + o; *len = e > o ? e - o : 0;
}
// The finest level with a mapped page in any layer (the image's base); the coarsest level when nothing is mapped. 3D textures keep every level (their depth halves with the level too).
// *vmin: the finest level from which every level of every layer is wholly mapped (the coarsest when none is), where views start (nvn_mtl.m sparse_view: the translator drops
// TEX's level-of-detail clamp and residency predicate, so a game that clamps its samples to the mapped levels would read the unmapped tiles of a partly mapped level as zeros)
static uint32_t sparse_base(const void *pool, const uint8_t *mem, const nvn_texdesc *d, const nvn_texlayout *L, uint32_t *vmin) {
    uint32_t n = d->levels ? d->levels : 1, layers = L->layers ? L->layers : 1, b = n - 1, r = n;
    if (vmin) *vmin = 0;
    if (d->target == NVN_TEXTURE_TARGET_3D || !sparse_levels_on()) return 0;
    for (uint32_t lv = 0; lv + 1 < n && b == n - 1; lv++)
        for (uint32_t ly = 0; ly < layers; ly++) { uint64_t o, l; sub_range(d, L, lv, ly, &o, &l); if (l && nvn_sparse_any(pool, (uint64_t)(uintptr_t)mem + o, l)) { b = lv; break; } }
    for (int full = 1; r > b && full; ) {
        for (uint32_t ly = 0; ly < layers && full; ly++) { uint64_t o, l; sub_range(d, L, r - 1, ly, &o, &l); full = !l || nvn_sparse_mapped(pool, (uint64_t)(uintptr_t)mem + o, l); }
        if (full) r--;
    }
    if (vmin) *vmin = r < n ? r : n - 1;
    return b;
}
// Lichii: where the views of im start, from sparse_base's vmin. A residency image's unbound tiles are non-resident, so with Lichii's recompiler, which keeps TEX's
// level-of-detail clamp (SPIR-V MinLod) and residency predicate (OpImageSparse*), the views take every level, as NVN's do: the game's own clamp keeps its samples on
// the mapped tiles, and up close it samples its finest levels. Dense images keep views from the wholly mapped levels
static uint32_t view_vmin(const vka_img *im, uint32_t vmin) { return im->rs ? 0 : vmin; }
// A sparse residency image (vka_sparse.c) instead of a dense one: a sampled sparse pool texture, 2D or 2D array, single-sampled, with NVN tiled levels from base on, whose dense
// image from base would take DM_VK_SPARSE_RES_MB (default 32) or more; or a GPU-written one (sparse_gpu) from level 0. Smaller ones stay dense (the tiles' bookkeeping and binds cost more than they save)
static int res_candidate(const tex_t *t, const vka_fmt *f, uint32_t base) {
    const nvn_texdesc *d = &t->d; uint32_t tw, th, td;
    if (!vks_on() || !(sparse_sampled(t, f) || (base == 0 && sparse_gpu(t, f))) || (d->target != NVN_TEXTURE_TARGET_2D && d->target != NVN_TEXTURE_TARGET_2D_ARRAY) || d->samples > 1) return 0;
    if (nvn_tex_sparse_tiles(d, &tw, &th, &td) <= (int)base || td != 1) return 0;
    uint64_t lo = nvn_tex_level_offset(d, base), ly = t->L.layer_size > lo ? t->L.layer_size - lo : 0;
    return (double)ly * (t->L.layers ? t->L.layers : 1) >= VKA_ENVF("DM_VK_SPARSE_RES_MB", 32.0) * 1048576.0;
}
static vka_img *img_create_(const tex_t *t, const vka_fmt *f, uint32_t base, int res, int *why, uint64_t *need);
static uint64_t budget_evict_locked(uint64_t want, uint64_t idle, uint64_t bidle, int *count);   // (below: vka_tex_budget's eviction)
static uint64_t block_idle(void), tight_idle(void);   // (below: the idle ticks after which an image in a shared block may go; under the tight mark, EglantinePS5)
static _Atomic uint64_t g_hold_off; static int pool_read_now(void); static uint64_t g_guarded, g_guarded_bytes;   // (below: EglantinePS5 DM_VK_EVICT_POOL_GUARD; the counts under g_tmu: eviction candidates it refused, so far)
static uint64_t g_relid[6];   // (under g_tmu; EglantinePS5, DM_VK_REL_IDS, above tex_release_locked) IDs marked at a release; null instead of a zero image; views of a shared image without a reference; orphans made; orphans let go of; their bytes
static uint64_t g_dead_n[4];   // (under g_tmu; DM_VK_DEAD_EVICT) images of finalized pools let go of, their bytes; (DM_VK_ZERO_PARK) never-written zero-shared images let go of, the bytes of the allocations they were on
static void rel_ids_null(uint64_t serial, int live);
static int dead_cand(vka_img *im, uint64_t idle, int orphans); static uint64_t dead_evict_locked(uint64_t idle, int orphans, int *count); static void pool_dump(void);   // (below: EglantinePS5 DM_VK_DEAD_EVICT, DM_VK_POOL_DUMP)
static uint64_t rt_stale_idle(int oom); static uint64_t rt_stale_evict_locked(uint64_t idle, uint64_t want, int oom, int *count);   // (below: stale render targets, EglantinePS5 DM_VK_RT_STALE)
static int rt_stale(vka_img *im, uint64_t idle); static uint64_t drop_imgs_locked(vka_img **c, int nc);
static _Atomic uint64_t g_stale_n[5];   // (EglantinePS5, DM_VK_RT_STALE) looks that let one go, stale targets let go of, their bytes; of them while memory was short (oom): images, bytes
// A sparse texture with no residency image (its format has no sparse residency, or the residency image was refused) is a dense image from base: a racing game's 8192x8192 x68
// terrain arrays are 1.45 GB of ASTC 8x8 and 6.08 GB of BC6H each that way, of which the game maps 3-12%. The Adreno 840 gives sparse residency to no block-compressed format
// (probe 2026-11-03: vkGetPhysicalDeviceSparseImageFormatProperties returns no properties for any BC, ETC2 or ASTC format, with any usage, flags or format list; RGBA8 and
// RGBA16F have 128x128 / 128x64 tiles), and an uncompressed residency image would take 16x (ASTC 8x8 to RGBA8) or 8x (BC6H to RGBA16F) the bytes of each mapped tile and more
// sparse address space than the device has (4 GiB). So a dense image of a sparse texture starts at the finest level from base whose levels take at most DM_VK_SPARSE_DENSE_MB
// (default 128; NVN storage bytes, which the Vulkan image's size is close to; 0: no cap): its finer levels are left out and sampled from that level, as for the address space (bfloor). A platform limit, logged
static uint64_t dense_bytes(const nvn_texdesc *d, const nvn_texlayout *L, uint32_t b) {
    uint64_t lo = nvn_tex_level_offset(d, b); return (L->layer_size > lo ? L->layer_size - lo : 0) * (L->layers ? L->layers : 1);
}
static uint32_t dense_floor(const nvn_texdesc *d, const nvn_texlayout *L, uint32_t b) {
    double cap = VKA_ENVF("DM_VK_SPARSE_DENSE_MB", 128.0) * 1048576.0; uint32_t n = d->levels ? d->levels : 1;
    if (cap <= 0 || d->target == NVN_TEXTURE_TARGET_3D || !sparse_levels_on()) return b;
    while (b + 1 < n && (double)dense_bytes(d, L, b) > cap) b++;
    return b;
}
// The image of texture t from level base: a sparse residency image when it is one (res_candidate). One that does not fit the sparse address space starts at a coarser level
// (bfloor: its finer levels are left out, sampled from the coarser one; a platform limit, logged), down to where it is no candidate any more, then dense from there
// EglantinePS5: the first level of a sparse ASTC texture's residency image on a device without ASTC (DM_VK_SPARSE_ASTC_FLOOR, default 2 on the PS5, else 0). Its tiles are
// BC1/BC3, 2-4x the bytes of the game's ASTC 8x8: a racing game's terrain arrays took 1.25 GiB more of bound tiles from level 0 and the console ran out of memory (a
// thread could not be made: the emulator stopped at the race start). The finer levels are left out and sampled from the floor, as the dense path leaves them out
static uint32_t astc_res_floor(const nvn_texdesc *d, const vka_fmt *f) {
#if defined(__PROSPERO__)
    static int fl = -1; if (fl < 0) fl = VKA_ENV("DM_VK_SPARSE_ASTC_FLOOR", 1);   // (1 again since the memory fixes and the block-image eviction: mem-astc2 kept 180+ MiB free, swap off)
#else
    static int fl = -1; if (fl < 0) fl = VKA_ENV("DM_VK_SPARSE_ASTC_FLOOR", 0);
#endif
    uint32_t n = d->levels ? d->levels : 1;
    if (d->target == NVN_TEXTURE_TARGET_3D) return 0;
    if (!f->astc_bw) {
        // DM_VK_SPARSE_BIG_FLOOR (default 0): the first level of other sampled residency images of 8192 texels and more across. A racing game's two 8192x8192x68 BC6H
        // terrain arrays held 1.28 GiB of the race's bound tiles from level 0; from level 1 they take about a quarter
        #if defined(__PROSPERO__)
        static int bf = -1; if (bf < 0) bf = VKA_ENV("DM_VK_SPARSE_BIG_FLOOR", 1);   // (EglantinePS5: 1 on the PS5, nd-race31/34)
#else
        static int bf = -1; if (bf < 0) bf = VKA_ENV("DM_VK_SPARSE_BIG_FLOOR", 0);
#endif
        if (bf <= 0 || (d->width < 8192 && d->height < 8192)) return 0;
        return (uint32_t)bf < n ? (uint32_t)bf : n - 1;
    }
    if (fl <= 0) return 0;
    return (uint32_t)fl < n ? (uint32_t)fl : n - 1;
}
static vka_img *img_create_b(const tex_t *t, const vka_fmt *f, uint32_t base);
// EglantinePS5 (DM_VK_TALL_TEX, default 1; 0: made at its own height, as before): a linear texture taller than the device's images. An older sports game's glyph cache is
// 1024x32768 R8 and the PS5's GPU (GFX10) has 14 bits for an image's height, 16384 rows: vkCreateImage takes it all the same, but the rows from 16384 on are not there, and the
// font library puts its first glyphs in the last rows: no text at all. Such a texture gets an image of half the height, each row the mean of two of the texture's
// (upload_tall_at): normalized coordinates stay right, the glyphs lose half their vertical detail. Copies out of it read its storage (vka_exec.c copy_lin)
static int tall_ok(const vka_img *im, const vka_fmt *f) {
    const uint32_t mx = V.props.limits.maxImageDimension2D;
    if (!mx || im->h <= mx) return 0;
    const int able = (im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) && im->levels == 1 && im->layers == 1 && im->depth == 1 && im->samples == 1 && !im->base && !im->vpool && im->mem
        && !f->fx && !f->astc_bw && f->bw == 1 && f->bh == 1 && (f->vk == VK_FORMAT_R8_UNORM || f->vk == VK_FORMAT_R8G8_UNORM || f->vk == VK_FORMAT_R8G8B8A8_UNORM) && im->h <= 2 * (uint64_t)mx;
    const int on = able && VKA_ENV("DM_VK_TALL_TEX", 1) != 0;
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16)
        VLOG("tall texture serial %llu %ux%u format %#x flags %#x levels %u layers %u storage %p stride %u: the device's images have at most %u rows: %s (DM_VK_TALL_TEX)", (unsigned long long)im->serial, im->w, im->h,
             im->d.format, im->d.flags, im->levels, im->layers, (const void *)im->mem, (unsigned)im->d.stride, mx, on ? "made at half its height" : able ? "made as it is, rows beyond that are lost" : "not a shape made at half its height, rows beyond that are lost");
    return on;
}
// EglantinePS5 (DM_VK_ZSHARE_BURST_KB, live, default 64; 0: DM_VK_ZSHARE_MB there too, as before): the size from which an empty image shares
// its zeroed memory while every pending ID's image is made for a shader that reads the pool by index (500 or more, vka_tex_lazy_make) or ahead
// of it (pool_ahead). Most of those are never written: 23,400 empty targets and shader images of ~0.5 MiB, most over one another's storage, took
// 3.2 GiB and 6.9 s in one frame and the pool ran dry; shared, 0.1 GiB and 0.3 s (2026-12-30).
// Not outside a burst: an image made for a draw is written at once and would be made twice.
static int g_lw_burst; static _Thread_local int t_la;   // (tex_zero.inc)
static uint64_t zshare_min(void) {
    const uint64_t b = (uint64_t)(VKA_ENVF("DM_VK_ZSHARE_MB", 4.0) * 1048576.0); const int64_t kb = (g_lw_burst || t_la) ? (int64_t)VKA_ENV("DM_VK_ZSHARE_BURST_KB", 64) : 0;
    return kb > 0 && b > (uint64_t)kb << 10 ? (uint64_t)kb << 10 : b;
}
static vka_img *img_create(const tex_t *t, const vka_fmt *f, uint32_t base) {   // (EglantinePS5: timed for the hitch report, vka.h VKA_H_IMAGE)
    const uint64_t h0 = vka_hitch_begin(); vka_img *im = img_create_b(t, f, base); vka_hitch_end(VKA_H_IMAGE, h0, 0);
    return im;
}
static vka_img *img_create_b(const tex_t *t, const vka_fmt *f, uint32_t base) {
    uint32_t b = base; uint64_t need = 0; int wlast = 0;   // (the address space the last finer level asked for and did not get: once that much is free, a finer start is tried again, sparse_refresh)
    // Lichii: a sampled one's residency image starts at level 0 whatever is mapped now (only bound tiles take memory): a later mapping of a finer level binds
    // its tiles instead of making the image again (img_rebase), which loses what copies wrote into it
    if (base && sparse_sampled(t, f) && res_candidate(t, f, 0)) b = 0;
    if (sparse_sampled(t, f) && b < astc_res_floor(&t->d, f) && res_candidate(t, f, astc_res_floor(&t->d, f))) {
        b = astc_res_floor(&t->d, f);
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOG("sparse ASTC texture serial %llu %ux%u layers %u format %#x: residency image from level %u (DM_VK_SPARSE_ASTC_FLOOR)",
                                                                   (unsigned long long)t->serial, t->d.width, t->d.height, t->L.layers, t->d.format, b); }
    for (; res_candidate(t, f, b); b++) {
        int why = 0; vka_img *im = img_create_(t, f, b, 1, &why, &need); wlast = why;
        if (im) {
            im->bfloor = b > base ? b : 0; im->bneed = need;   // (0: nothing left out; a later rebase may go finer)
            if (b > base) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) { char st[256]; vks_stats(st, sizeof st);
                VRED("sparse texture serial %llu %ux%u layers %u format %#x: levels %u-%u left out, the sparse address space is full (%s)", (unsigned long long)t->serial, t->d.width, t->d.height,
                     im->layers, t->d.format, base, b - 1, st); } }
            return im;
        }
        if (why != 1 || !sparse_sampled(t, f)) { b = base; break; }   // refused for another reason (3: the format has no sparse residency at this shape), or a GPU-written one (drawn into at level 0: no coarser start): dense from base
    }
    uint32_t bd = sparse_sampled(t, f) ? dense_floor(&t->d, &t->L, b) : b;   // (at most DM_VK_SPARSE_DENSE_MB from there)
    if (bd > b) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16)
        VRED("sparse texture serial %llu %ux%u layers %u format %#x: no residency image; dense from level %u (levels %u-%u left out: %.0f MiB from level %u, %.0f MiB from level %u, DM_VK_SPARSE_DENSE_MB)",
             (unsigned long long)t->serial, t->d.width, t->d.height, t->L.layers, t->d.format, bd, b, bd - 1, dense_bytes(&t->d, &t->L, b) / 1048576.0, b, dense_bytes(&t->d, &t->L, bd) / 1048576.0, bd); }
    int capped = bd > b; b = bd;
    vka_img *im = img_create_(t, f, b, 0, NULL, NULL);
    // dcap only when residency is not to be tried again (a transient refusal, 2, retries it at the next finer start: sparse_refresh does not clamp it)
    if (im) { im->bfloor = b > base ? b : 0; im->bneed = need; im->dcap = (uint8_t)(capped && wlast != 2); }
    if (im && b > base && !capped) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16)
        VRED("sparse texture serial %llu %ux%u format %#x: dense from level %u (levels %u-%u left out: the sparse address space is full)", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, b, base, b - 1); }
    return im;
}
// EglantinePS5 (DM_VK_THIN_LINEAR, live, default 1; 0: off, as before): a wide image of a few rows laid out row by row (linear tiling). The PS5's
// GPU tiles an image in blocks of 4 KiB, 32x32 texels of 4 bytes, so one of 4096x2 takes 512 KiB for 32 KiB of texels. A racing game copies its
// track's lighting into ~1,100 such images of 2 to 16 rows, reads them by pool index and so keeps them all: 540 MiB for ~60 (2026-12-30).
// Made so when it saves half the memory and 64 KiB or more, and when the format can do the same in both layouts. One level and one layer only
enum { THIN_ROWS = 64 };
static uint64_t g_thin[2];   // (under g_tmu) images made so, the bytes saved
static void thin_linear(vka_img *im, const vka_fmt *f, const VkImageCreateInfo *ci, VkMemoryRequirements *mr) {   // im->img is made, without memory
    const uint64_t tight = (((uint64_t)im->w * f->bpb + 255) & ~255ull) * im->h;   // (rows of a linear image start 256 bytes apart at least)
    if (im->h > THIN_ROWS || im->levels != 1 || im->layers != 1 || im->depth != 1 || im->samples != 1 || f->kind > 2 || compressed(f) || f->astc_bw || im->vpool || im->brt || im->bfused
        || mr->size < 2 * tight || mr->size - tight < (64u << 10) || V.props.limits.bufferImageGranularity > 256 || !VKA_ENV("DM_VK_THIN_LINEAR", 1)) return;
    VkFormatProperties fp; vk.vkGetPhysicalDeviceFormatProperties(V.pd, f->vk, &fp);
    const VkFormatFeatureFlags same = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
        | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if (fp.optimalTilingFeatures & ~fp.linearTilingFeatures & same) return;
    VkImageFormatProperties ip = {0};
    if (vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, f->vk, ci->imageType, VK_IMAGE_TILING_LINEAR, ci->usage, ci->flags, &ip) || ip.maxExtent.width < im->w || ip.maxExtent.height < im->h) return;
    VkImageCreateInfo li = *ci; li.tiling = VK_IMAGE_TILING_LINEAR;
    VkImage n = VK_NULL_HANDLE; if (vk.vkCreateImage(V.dev, &li, NULL, &n)) return;
    VkMemoryRequirements lr; vk.vkGetImageMemoryRequirements(V.dev, n, &lr);
    if (lr.size * 2 > mr->size || mr->size - lr.size < (64u << 10) || !(lr.memoryTypeBits & mr->memoryTypeBits)) { vk.vkDestroyImage(V.dev, n, NULL); return; }
    const uint64_t k = ++g_thin[0]; g_thin[1] += mr->size - lr.size;
    if (k <= 4 || !(k & (k - 1)))
        VLOG("thin image: texture serial %llu %ux%u format %#x laid out row by row: %.0f KiB instead of %.0f (%llu images made so far, %.0f MiB saved: DM_VK_THIN_LINEAR)", (unsigned long long)im->serial, im->w, im->h,
             im->d.format, lr.size / 1024.0, mr->size / 1024.0, (unsigned long long)k, g_thin[1] / 1048576.0);
    vk.vkDestroyImage(V.dev, im->img, NULL); im->img = n; *mr = lr;
}
// res: a sparse residency image; *why (with res, on NULL): 1 = the sparse address space is full, 2 = refused otherwise (a dense one may be made), 3 = the format has no sparse
// residency at this shape (a dense one may be made)
static vka_img *img_create_(const tex_t *t, const vka_fmt *f, uint32_t base, int res, int *why, uint64_t *need) {
    const nvn_texdesc *d = &t->d;
    if (d->target == NVN_TEXTURE_TARGET_BUFFER) { VRED_ONCE("texture buffers are not images yet (first: serial %llu)", (unsigned long long)t->serial); return NULL; }
    vka_img *im = calloc(1, sizeof *im);
    { static _Atomic uint64_t uids; if (im) im->uid = atomic_fetch_add(&uids, 1) + 1; }
    im->serial = t->serial; im->mem = t->mem; im->d = *d; im->L = t->L; im->f = *f; im->refs = 1;
    if (t->pool && pool_sparse(t->pool)) im->vpool = t->pool;
    im->pool = t->pool; im->pfin = nvn_pool_fin(); { unsigned pf = 0; im->pgen = nvn_pool_live(t->pool, &pf, NULL); im->native = (pf & POOL_NATIVE) != 0; }   // (the count first: a pool event in between is seen at the next check)
    // 1D and 1D-array textures are one-row 2D / 2D-array images, as nvn_mtl.m makes them: the translator declares every such read as a 2D one (no Dim1D in any digging game module),
    // and Vulkan has no 2D view of a 1D image, so a 1D image read as unbound
    int is3d = d->target == NVN_TEXTURE_TARGET_3D, is1d = d->target == NVN_TEXTURE_TARGET_1D || d->target == NVN_TEXTURE_TARGET_1D_ARRAY;
    im->w = d->width ? d->width : 1; im->h = is1d ? 1 : d->height ? d->height : 1; im->depth = is3d ? (d->depth ? d->depth : 1) : 1;
    im->layers = is3d ? 1 : t->L.layers ? t->L.layers : 1; im->levels = d->levels ? d->levels : 1; im->samples = d->samples > 1 ? (uint32_t)d->samples : 1;
    if (base >= im->levels || is3d) base = 0;
    im->base = base; im->levels -= base; im->w = im->w >> base ? im->w >> base : 1; im->h = im->h >> base ? im->h >> base : 1;
    if (__builtin_expect(tall_ok(im, f), 0)) { im->tall = 1; im->h = (im->h + 1) / 2; }
    im->aspect = aspect_of(f->kind);
    VkFormatFeatureFlags ff = feats(f->vk);
    VkImageUsageFlags u = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) u |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if ((ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && !compressed(f)) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) u |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if ((ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && (d->flags & NVN_TEXTURE_FLAGS_IMAGE)) u |= VK_IMAGE_USAGE_STORAGE_BIT;   // (sRGB too: the image is UNORM, its sRGB views leave storage out: vka_view)
    // Lichii: a render target at the render scale, as Lichii's texture cache picks them: GPU content (g_swant), dense, single-sampled, 2D or 2D array, not
    // cube compatible, colour or depth attachable, uncompressed, not linear, taller than 288 texels (its rescale threshold: smaller ones hold lookup tables and the like), and
    // with room for its levels at the scaled size
    if (g_swant && vka_scale_on() && !res && !is3d && !is1d && !base && im->samples == 1 && !compressed(f) && (u & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
        && !(d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) && !im->vpool && im->h > 288 && !(im->w == im->h && im->layers >= 6 && im->layers % 6 == 0)) {
        uint32_t sw = vka_scaled_size(im->w), sh = vka_scaled_size(im->h);
        if ((sw > sh ? sw : sh) >> (im->levels - 1)) { im->w = sw; im->h = sh; im->scaled = 1; }
    }
    // Views in another format: only an 8-bit / BC / ASTC UNORM image as its sRGB twin (NVN sRGB formats are stored as UNORM, and UNORM textures have sRGB views; the
    // only reinterpretation a digging game's level makes). A two-entry format list instead of a bare MUTABLE_FORMAT keeps Adreno's UBWC compression on the image; every other image
    // takes views of its own format only, and the learned ones (float or integer images: an action game samples its RGBA8UI targets through RGBA8 sRGB views)
    // DM_VK_UBWC=0: every colour image MUTABLE_FORMAT without a list, as before (any view format; no UBWC on Adreno)
    int ubwc = VKA_ENV("DM_VK_UBWC", 1);   // live: images made from now on
    VkFormat alt = f->kind == 0 && srgb_twin(f->vk) != f->vk ? srgb_twin(f->vk) : VK_FORMAT_UNDEFINED;
    VkFormat fls[12] = {f->vk, alt}; int nfl = 2;
    if (ubwc && f->kind <= 2) { pthread_mutex_lock(&g_vlmu); im->nx = vl_formats(f->vk, im->w, im->h, im->xfmt, XF_MAX); pthread_mutex_unlock(&g_vlmu); for (int k = 0; k < im->nx; k++) fls[nfl++] = im->xfmt[k]; }   // learned view formats
    if (ubwc && f->kind <= 2 && g_xwant) for (int k = 0; k < g_xwant->fwant && im->nx < XF_MAX; k++) {   // (EglantinePS5, DM_VK_VIEW_REMAKE: img_refmt)
        const VkFormat x = g_xwant->fwf[k]; int dup = x == f->vk || x == alt; for (int q = 0; q < im->nx; q++) dup |= im->xfmt[q] == x;
        if (!dup) fls[nfl++] = im->xfmt[im->nx++] = x; }
    if (!alt && im->nx) fls[1] = fls[--nfl];   // (no sRGB twin: no UNDEFINED entry in the list)
    VkImageFormatListCreateInfo fli = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .viewFormatCount = (uint32_t)nfl, .pViewFormats = fls};
    VkImageCreateFlags fl = alt || im->nx || (!ubwc && f->kind == 0) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
    im->alt = ubwc ? alt : VK_FORMAT_UNDEFINED; im->any_fmt = !ubwc && f->kind == 0;
    if (!res && !is3d && !is1d && im->w == im->h && im->layers >= 6 && im->layers % 6 == 0 && im->samples == 1) fl |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    // EglantinePS5 (DM_VK_ASTC_DIRECT_WRITE, astc_direct above): block views of an ASTC texture's image, when the device makes such an image at this shape
    const int bdw = f->astc_bw ? astc_direct() : 0;
    if (f->astc_bw && !res && !is3d && im->samples == 1 && !im->vpool && bdw) {
        const VkImageCreateFlags bfl = fl | VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        VkImageFormatProperties bp = {0};
        VkResult br = vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, f->vk, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, u | VK_IMAGE_USAGE_STORAGE_BIT, bfl, &bp);
        if (!br && bp.maxMipLevels >= im->levels && bp.maxArrayLayers >= im->layers) { fl = bfl; u |= VK_IMAGE_USAGE_STORAGE_BIT; fls[nfl++] = f->bpb == 16 ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32_UINT; im->bfused = 1;
            im->bmode = (uint8_t)(2 | (bdw >= 2 ? 4 : 0)); }
        else VRED_ONCE("DM_VK_ASTC_DIRECT_WRITE: VkFormat %d %ux%u levels %u layers %u takes no block-texel views with storage use here (%d): two passes, copied", f->vk, im->w, im->h, im->levels, im->layers, br);
    }
    // EglantinePS5 (DM_VK_BLOCK_RT, img_block_rt): attachment use through views of its blocks (im->usage leaves it out: no other view of the image has it, vka_view)
    VkImageUsageFlags ua = 0;
    const int e5 = f->vk == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;   // (DM_VK_E5_RT, vka_img_blk: its texels are its blocks)
    if (g_bwant && (compressed(f) || e5) && !f->astc_bw && !res && !is3d && im->samples == 1) {
        const VkImageCreateFlags bfl = fl | VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | (e5 ? 0 : VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT) | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        VkImageFormatProperties bp = {0};
        if (!vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, f->vk, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, u | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, bfl, &bp)
            && bp.maxMipLevels >= im->levels && bp.maxArrayLayers >= im->layers && bp.maxExtent.width >= im->w && bp.maxExtent.height >= im->h) { fl = bfl; ua = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; im->brt = 1; im->any_fmt |= e5; }   // (no format list: textures of the other 32-bit formats over it share it)
    }
    uint32_t rtw = 0, rth = 0, rtd = 0; int ntl = res ? nvn_tex_sparse_tiles(d, &rtw, &rth, &rtd) : 0;
    if (res) {   // the format takes sparse residency at this shape, with the usage it would have (storage use dropped: sampled sparse textures have none)
        VkImageFormatProperties sp = {0}; uint32_t nsp = 0;
        VkImageCreateFlags sfl = fl | VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
        int gpu = !sparse_sampled(t, f);   // (sparse_gpu: drawn into, so its attachment and storage use stay, or no residency image)
        if (!gpu) u &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT;
        VkResult r1 = vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, f->vk, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, u, sfl, &sp), r2 = r1;
        if (r1 && !gpu) { u &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; r2 = vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, f->vk, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, u, sfl, &sp); }
        if (!r2 && sp.maxArrayLayers >= im->layers && sp.maxMipLevels >= im->levels)
            vk.vkGetPhysicalDeviceSparseImageFormatProperties(V.pd, f->vk, VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_1_BIT, u, VK_IMAGE_TILING_OPTIMAL, &nsp, NULL);
        if (!nsp || ntl <= (int)base) {   // logged once per VkFormat (up to 8 formats), with what refused it
            static _Atomic int seen[8]; int k = 0; for (; k < 8; k++) { int e = 0; if (atomic_compare_exchange_strong(&seen[k], &e, (int)f->vk) || e == (int)f->vk) break; }
            static _Atomic int logged[8]; if (k < 8 && !atomic_exchange(&logged[k], 1))
                VRED("VkFormat %d (serial %llu): no sparse residency at %ux%u x%u levels %u: format query %d/%d (layers %u levels %u), %u sparse format properties, usage %#x, flags %#x%s, NVN tiled levels %d from %u: dense images instead",
                     f->vk, (unsigned long long)t->serial, im->w, im->h, im->layers, im->levels, r1, r2, sp.maxArrayLayers, sp.maxMipLevels, nsp, u, sfl, alt || im->nx ? " (format list)" : "", ntl, base);
            *why = 3; free(im); return NULL; }
        // EglantinePS5: made for aliasing (vka_sparse.c): its tiles of one physical memory may share a slot once its content is the GPU's (DM_VK_SPARSE_ALIAS=0: never)
        if (vks_alias_on() && !vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, f->vk, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, u, sfl | VK_IMAGE_CREATE_SPARSE_ALIASED_BIT, &sp)
            && sp.maxArrayLayers >= im->layers && sp.maxMipLevels >= im->levels) sfl |= VK_IMAGE_CREATE_SPARSE_ALIASED_BIT;
        fl = sfl;
    }
    // A 3D texture is drawn into slice by slice (NVN render target views of its slices, or all of them layered): 2D / 2D-array views of slices need this (Vulkan 1.1 maintenance1)
    if (is3d && (u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) fl |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    // Zero-shared images (below): a large GPU-content image the caller makes (g_zwant: vka_tex_get, its content ST_ZERO) is made to alias the zeroed memory of its create info
    int zs = g_zwant && VKA_ENV("DM_VK_ZSHARE", 1) && vkz_candidate(t->L.size, zshare_min(), res, im->samples, is3d, compressed(f),
                                                                    (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_DISPLAY)) != 0);
    if (zs) fl |= VK_IMAGE_CREATE_ALIAS_BIT;
    VkImageType it = is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    VkImageFormatProperties ip;
    for (int k = 0; k < 3 && vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, f->vk, it, VK_IMAGE_TILING_OPTIMAL, u, fl, &ip); k++)
        u &= k == 0 ? ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT : ~(VkImageUsageFlags)(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    im->usage = u;
    // (EglantinePS5, DM_VK_FB_LOOP, vka_draw.c: a colour target may be sampled by the pass that draws into it)
    const VkImageUsageFlags fbu = ((u | ua) & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && vka_dev_ext(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME) ? VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT : 0;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = (alt || im->nx) && ubwc && !im->brt ? &fli : NULL, .flags = fl, .imageType = it, .format = f->vk, .extent = {im->w, im->h, im->depth}, .mipLevels = im->levels,
        .arrayLayers = im->layers, .samples = (VkSampleCountFlagBits)im->samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = u | ua | fbu, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    // EglantinePS5 (DM_VK_HTILE_MIN, live, default 512; 0: off): a depth image of at most that many texels squared is made without HTILE (the driver's coarse depth and depth compression;
    // RADV reads this structure whether or not the extension is on). An older sports game draws the player's portrait at 256x256: a depth prepass, a pass that samples that depth, then the colours with
    // LEQUAL; whole 8x8 tiles of the colours failed the test although the depth read back was right, holes in hair and face (run sp451p). None with RADV_DEBUG=nohiz (sp451z). Why the
    // tiles fail is not known; at these sizes HTILE saves next to nothing.
    VkImageCompressionControlEXT cctl = {VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT, .pNext = ci.pNext, .flags = VK_IMAGE_COMPRESSION_DISABLED_EXT};
    const uint64_t hmin = (uint64_t)VKA_ENV("DM_VK_HTILE_MIN", 512);
    if (f->kind >= 3 && (u & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && !res && !zs && (uint64_t)im->w * im->h <= hmin * hmin) ci.pNext = &cctl;
    VkResult r = vk.vkCreateImage(V.dev, &ci, NULL, &im->img);
    if (r && res) { VRED_ONCE("sparse residency image of serial %llu: vkCreateImage %d: dense images instead", (unsigned long long)t->serial, r); *why = 2; free(im); return NULL; }
    if (r) { VRED("texture serial %llu %ux%ux%u format %#x (VkFormat %d) levels %u layers %u samples %u: vkCreateImage %d", (unsigned long long)t->serial, im->w, im->h, im->depth, d->format, f->vk, im->levels, im->layers, im->samples, r); free(im); return NULL; }
    VkMemoryRequirements mr; vk.vkGetImageMemoryRequirements(V.dev, im->img, &mr);
    if (!res && !zs) thin_linear(im, f, &ci, &mr);   // (EglantinePS5, DM_VK_THIN_LINEAR)
    uint32_t mt = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0); if (mt == UINT32_MAX) mt = vka_mem_type(mr.memoryTypeBits, 0, 0);
    if (res) {   // no memory of its own: tiles bound as the page table maps them (vks_tile), the rest now (vks_new)
        int ok = mt != UINT32_MAX && mr.alignment && 0x10000 % mr.alignment == 0;
        if (ok && !vks_va_take(mr.size)) { vk.vkDestroyImage(V.dev, im->img, NULL); free(im); *why = 1; *need = mr.size; return NULL; }
        if (ok && !(im->rs = vks_new(im->img, mt, im->w, im->h, im->levels, im->layers, rtw, rth, (uint32_t)ntl - base))) { vks_va_give(mr.size); ok = 0; }
        else if (!ok) VRED_ONCE("sparse residency image of serial %llu: memory alignment %llu, type %u: dense images instead", (unsigned long long)t->serial, (unsigned long long)mr.alignment, mt);
        if (!ok) { vk.vkDestroyImage(V.dev, im->img, NULL); free(im); *why = 2; return NULL; }
        vks_set_alias(im->rs, (fl & VK_IMAGE_CREATE_SPARSE_ALIASED_BIT) != 0);   // (EglantinePS5: vka_sparse.c aliasing)
        im->va = mr.size; im->rs_tw = rtw; im->rs_th = rth; im->bytes = 0;
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32) { char st[256]; vks_stats(st, sizeof st);
            VLOG("sparse residency image: serial %llu %ux%u layers %u levels %u+%u format %#x, tiles %ux%u, %u levels by tile, %.0f MiB of address space (%s)", (unsigned long long)t->serial, im->w, im->h,
                 im->layers, base, im->levels, d->format, rtw, rth, vks_tiled(im->rs), mr.size / 1048576.0, st); }
        return im;
    }
    int fresh = 0;
    if (zs && mt != UINT32_MAX) {   // the key: the whole create info (ALIAS_BIT in its flags), the format list, the memory type and requirements (images that may alias consistently)
        struct { VkImageCreateFlags fl; VkFormat f; VkImageType it; uint32_t w, h, dp, lv, ly, sm; VkImageUsageFlags u; uint32_t mt, nfl; VkFormat fls[6]; VkDeviceSize size, al; } k;
        memset(&k, 0, sizeof k);
        k.fl = fl; k.f = f->vk; k.it = it; k.w = im->w; k.h = im->h; k.dp = im->depth; k.lv = im->levels; k.ly = im->layers; k.sm = im->samples; k.u = u; k.mt = mt; k.size = mr.size; k.al = mr.alignment;
        if (ci.pNext) { k.nfl = (uint32_t)nfl; memcpy(k.fls, fls, (size_t)nfl * sizeof *fls); }
        if ((r = vka_imem_bind_zero(im->img, mt, &mr, &k, (uint32_t)sizeof k, &im->m, &fresh))) zs = 0;   // (refused: the image's own memory, as before)
        else if (!im->m.z) zs = 0;   // (the table had no room: the allocation is its own)
    } else zs = 0;
    if (!im->m.dm && (r = vka_imem_bind(im->img, mt, &mr, &im->m)) == VK_ERROR_OUT_OF_DEVICE_MEMORY && VKA_ENV("DM_VK_OOM_EVICT", 1)) {
        // EglantinePS5: the driver is out of memory (a racing game's race: 1,665 textures with no memory, drawn blank). Idle images the GPU never wrote go now
        // (as the budget lets them go, with a shorter idle time), and the allocation is tried again once (caller holds g_tmu)
        const uint64_t h0 = vka_hitch_begin();   // (EglantinePS5: the hitch report's evict, vka.h VKA_H_EVICT)
        // (EglantinePS5, DM_VK_BUDGET_TIGHT_IDLE: images in shared blocks idle that long too; else only those idle DM_VK_BUDGET_BLOCK_IDLE ticks, ~1 minute, whatever the 60 here)
        const uint64_t ti = tight_idle(), bi = ti && (ti < block_idle() || !block_idle()) ? ti : block_idle();
        const uint64_t ewant = mr.size * 4 > (64ull << 20) ? mr.size * 4 : (64ull << 20);
        // (EglantinePS5: a search that found less than it wanted took all there was to take, and idle times are counted in submissions: not made again for this one. A sports game's
        // 3,000 refused images of two submissions each walked ~8,000 images for nothing, 3.1 s in all: run 403s)
        static uint64_t dry; const int look = dry != g_tick + 1;
        int n = 0; uint64_t freed = look ? budget_evict_locked(ewant, 60, bi, &n) : 0;
        // (EglantinePS5, DM_VK_RT_STALE: then render targets another target was drawn over since, idle DM_VK_RT_STALE_OOM_IDLE ticks: in run 2's bursts the
        // budget's eviction found nothing here, "0 idle images let go of", while 850-1,050 MiB of GPU-written images sat idle 30 s)
        if (look && freed < ewant) { int sn = 0; freed += rt_stale_evict_locked(rt_stale_idle(1), ewant - freed, 1, &sn); n += sn; }
        if (look && freed < ewant) { int dn = 0; freed += dead_evict_locked(rt_stale_idle(1), 1, &dn); n += dn; }   // (EglantinePS5, DM_VK_DEAD_EVICT: images of finalized pools and textures)
        if (look && freed < ewant) dry = g_tick + 1;
        vka_hitch_end(VKA_H_EVICT, h0, 0);
        static _Atomic uint64_t tries, saved; atomic_fetch_add(&tries, 1);
        if (freed) r = vka_imem_bind(im->img, mt, &mr, &im->m);
        if (!r) atomic_fetch_add(&saved, 1);
        static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 24)
            VLOG("out of image memory (texture serial %llu, %llu bytes): %d idle images let go of (%.0f MiB; stale render targets among them: DM_VK_RT_STALE), %s (%llu of %llu allocations saved so far)", (unsigned long long)t->serial,
                 (unsigned long long)mr.size, n, freed / 1048576.0, r ? "still not allocated" : "allocated", (unsigned long long)atomic_load(&saved), (unsigned long long)atomic_load(&tries));
    }
    if (!im->m.dm && r) {   // a run of a shared block, or a dedicated allocation (vka_imgmem.c)
        VRED("texture serial %llu: %llu bytes of image memory not allocated (%d; %.0f MiB in %d images, %llu image allocations, at most %u allocations)", (unsigned long long)t->serial,
             (unsigned long long)mr.size, r, g_img_bytes / 1048576.0, g_nlive, (unsigned long long)vka_imem_allocations(), V.props.limits.maxMemoryAllocationCount);
        vk.vkDestroyImage(V.dev, im->img, NULL); free(im); g_oomf = 1; atomic_store_explicit(&g_hold_off, g_tick + 7200, memory_order_relaxed); return NULL;   // (EglantinePS5: DM_VK_EVICT_POOL_HOLD)
    }
    if (zs) {   // its bytes are the shared allocation's, counted once (vka_tex_mem)
        im->bytes = 0; if (fresh) vka_mem_grew(mr.size);
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32)
            VLOG("zero-shared image: texture serial %llu %ux%u layers %u levels %u format %#x flags %#x: %.1f MiB of zeroed memory %s (memory of its own at its first write)", (unsigned long long)t->serial,
                 im->w, im->h, im->layers, im->levels, d->format, d->flags, mr.size / 1048576.0, fresh ? "made for its create info" : "shared with images of the same create info");
    } else { im->bytes = mr.size; g_img_bytes += mr.size; vka_mem_grew(mr.size); }
    if (mr.size >= (VkDeviceSize)(VKA_ENVF("DM_VK_BIGIMG_MB", 64.0) * 1048576.0)) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32)   // large images, for memory walls
        VLOG("large image: texture serial %llu %ux%ux%u layers %u levels %u (base %u) samples %u format %#x (VkFormat %d) target %d flags %#x: %.1f MiB of image memory (storage %.1f MiB at %p, pool flags %#x)",
             (unsigned long long)t->serial, im->w, im->h, im->depth, im->layers, im->levels, im->base, im->samples, t->d.format, f->vk, t->d.target, t->d.flags, mr.size / 1048576.0,
             t->L.size / 1048576.0, (void *)t->mem, pool_flags(t->pool)); }
    { VkBuffer sb; VkDeviceSize so;   // could the image be bound on its storage's own pool memory (HANDOFF "pool-aliased images")? Measured only (vka_tex_alias_stats)
      im->pool_fit = t->mem && V.guest_type < 32 && (mr.memoryTypeBits >> V.guest_type & 1) && mr.size <= t->L.size && vka_addr((uintptr_t)t->mem, t->L.size ? t->L.size : 1, &sb, &so, NULL)
                     && mr.alignment && so % mr.alignment == 0; }
    if ((u & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) && im->w >= 1024 && im->levels == 1 && im->layers == 1) { static int n; if (n++ < 6)   // UBWC shows as room for its metadata
        VLOG("target %ux%u VkFormat %d%s: %llu bytes (%.2f a texel)", im->w, im->h, f->vk, im->alt ? " (format list)" : fl ? " (mutable)" : "", (unsigned long long)mr.size, (double)mr.size / ((double)im->w * im->h)); }
    return im;
}

