// tex_astc.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// ASTC decoded on the GPU: each level goes into an upload batch as the game stored it, the host's programs make BC blocks of it.
// Owns: upload_astc_gpu and astc_gpu_level; the queue of decodes put off (DM_VK_ASTC_ASYNC, g_adq, g_ad_st; decoded later by
//   adef_pump, tex_ahead.inc); the uploads of sparse textures, ASTC or not (upload_sparse*), and an image made again from
//   another level (img_rebase, sparse_refresh); the index from a serial to the texture IDs that name it (g_treg, th_*, treg_link).
// Lock: g_tmu, and nvn_pool_use(1) taken before it, for all that reads storage.
// Threads: the replay thread, and a recording worker whose draw meets a new texture. t_adef_* and t_ast_nopoint are per thread.
// Entry points: upload_astc_gpu, upload_sparse, sparse_refresh, ids_mark, treg_link, park_id, vka_astc_steps (statistics).
// Take care: while the workers record (t_prep_hold) no image may be made again in place: such work is put off to prep_redo.

// Levels and layers of a sparse texture's image whose pages or mappings changed since (gen, stamp), or all of them, gathered from the page table and deswizzled by bands:
// a band is one row of GOB blocks (8 << block height block rows), which is one range of the storage. Bands with nothing mapped are zero texels from the zero buffer, bands that
// did not change (all = 0) are left alone, and runs of mapped bands go through scratch memory of at most 16 MiB a run, gathered from the page table (unmapped pages of a
// band as zero texels): the staging is about what is mapped, never a whole level (a racing game's (1.8.0) 6144x6144 RGBA8 array levels, 144 MiB each, have about half of
// their pages mapped at boot, and its 8192x8192 x68 arrays' levels a few MiB in all). 3D textures go by whole levels, as before. Each run is a point where the upload
// batch may go to the queue (vka_up_point)
// ASTC on a device without it, decoded on the GPU (the host's decoder, Lichii's astc_decoder.comp and bc_encoder.comp, vk_nvn_direct_astc.cpp): level lv of
// layer ly (image level i) from the block-linear bytes [o, o + n) of buffer b (staging), as the game stored them. Always recorded into an upload batch (*ub, which it may send and
// replace: vka_up_point), so every decode goes to one queue and the decoder's tile image and buffer need only barriers between uses. 0 = not recorded, or no batch left
int vka_astc_gpu(VkCommandBuffer cb, const nvn_direct_astc_level *l);   // vka_dev.c
// EglantinePS5: the upload helpers' kinds of work (up_part, below "Large block-linear uploads"): a run of block rows deswizzled, a byte range copied, a byte range of
// ASTC blocks scanned for alpha. up_bytes: a copy (1) or an opaque scan (1 = opaque, as vka_astc_opaque) of n bytes, on the helpers when n is large enough
enum { UP_DESWIZZLE, UP_COPY, UP_OPAQUE, UP_LUMA = 4, UP_COPYSCAN, UP_TOUCH };   // (EglantinePS5: UP_LUMA, astc_luma's scan, cut and answered as UP_OPAQUE's; UP_COPYSCAN: a copy with astc_bc1's scans, up_copy_scan_g; UP_TOUCH: a byte of each 16 KiB read, DM_VK_TEX_PREP)
static int up_bytes(int kind, uint8_t *dst, const uint8_t *src, size_t n);
static int up_copy_scan_g(uint8_t *dst, const uint8_t *src, size_t n, int luma, int *any, int *opaque, int *grey);   // (EglantinePS5, DM_VK_ASTC_SCAN_COPY: below up_bytes_g)
static int up_bytes_g(int kind, uint8_t *dst, const uint8_t *src, size_t n, int path);   // (EglantinePS5, DM_VK_GUEST_READ_DIRECT: below up_bytes)
// EglantinePS5: the GPU ASTC uploads' steps, cumulative ns (replay thread): 0 scratch, 1 copy from guest memory, 2 the decode's recording, 3 the batch point (send / begin)
static uint64_t g_ast_ns[4];
void vka_astc_steps(uint64_t o[4]) { for (int i = 0; i < 4; i++) o[i] = g_ast_ns[i]; }
// EglantinePS5: GPU ASTC uploads of storage (address, size) decoded before: count and bytes, cumulative (a set of 64K entries)
static uint64_t g_ast_seen[1 << 16], g_ast_rep, g_ast_rep_b;
void vka_astc_repeats(uint64_t *n, uint64_t *b) { *n = g_ast_rep; *b = g_ast_rep_b; }
static void astc_seen(uint64_t addr, uint64_t len) {
    uint64_t key = addr ^ (len << 40); if (!key) key = 1;
    for (uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 48), i = 0; i < 64; i++, h = (h + 1) & 0xFFFF) {
        if (g_ast_seen[h] == key) { g_ast_rep++; g_ast_rep_b += len; return; }
        if (!g_ast_seen[h]) { g_ast_seen[h] = key; return; }
    }
}
static __thread int t_ast_nopoint;   // (EglantinePS5, DM_VK_ASTC_ONE_COPY: upload_astc_gpu) no batch point after each level: its staging is one span, read by every level's decode
static int astc_gpu_level(VkCommandBuffer *ub, vka_img *im, uint32_t i, uint32_t lv, uint32_t ly, VkBuffer b, VkDeviceSize o, VkDeviceSize n) {
    unsigned th, td; nvn_tex_level_tiles(&im->d, lv, &th, &td);
    uint32_t w = im->w >> i ? im->w >> i : 1, h = im->h >> i ? im->h >> i : 1, gobs = nvn_tex_level_gobs(&im->d, lv), row = (w + im->f.astc_bw - 1) / im->f.astc_bw * 16;
    if (gobs * 64 < row) gobs = (row + 63) / 64;
    nvn_direct_astc_level l = {b, o, n, w, h, im->f.astc_bw, im->f.astc_bh, gobs, th, nvn_gob_switch2, im->img, i, ly, ak_of(im->f.vk)};   // (bc3: the target)
    // (EglantinePS5, DM_VK_ASTC_DIRECT_WRITE: the level's block view in tile_context, bit 10 of bc3 says so: vk_nvn_direct_astc.h; for a level the
    // host may take as a small one (SmallTile, 512 texels a side) and whose view is the level's size (astc_block_exact, or every level at =2))
    const int dw = im->bfused && (im->bmode & 2) && w <= 512 && h <= 512 && ((im->bmode & 4) || astc_block_exact(im, i));
    // (EglantinePS5, DM_VK_ASTC_VIEW_ASYNC: a view asked of vk-bview goes as its slot, bit 11: the host reads it at its flush)
    const void *slot = dw ? astc_view_slot(im, i, ly) : NULL;
    if (slot) { l.bc3 |= 0x400 | 0x800; l.tile_context = slot; }
    else if (dw) { VkImageView bv = astc_block_view(im, i, ly); if (bv) { l.bc3 |= 0x400; l.tile_context = (const void *)(uintptr_t)bv; } }
    if (astc_tc(im)) l.bc3 |= 0x200;   // (EglantinePS5, DM_VK_ASTC_TRANSCODE: bit 9 of bc3 asks for the transcoder)
    vka_up_decoded();   // (Lichii: a batch goes to the queue after 256 of them, vka_dev.c)
    vka_up_astc_bytes(n);   // (EglantinePS5, DM_VK_UPLOAD_GPU_TIME: the batches' GPU time a MiB of ASTC blocks)
    uint64_t t0 = now_ns();
    if (!vka_astc_gpu(*ub, &l)) { VRED_ONCE("texture serial %llu format %#x %ux%u level %u: ASTC not decoded on the GPU", (unsigned long long)im->serial, im->d.format, w, h, lv); return 0; }
    uint64_t t1 = now_ns(); g_ast_ns[2] += t1 - t0;
    if (!t_ast_nopoint) { *ub = vka_up_point(*ub); g_ast_ns[3] += now_ns() - t1; }
    return *ub != VK_NULL_HANDLE;
}
// The upload batch an ASTC decode goes into: cb when it is one, else the open batch (*own: begun here, vka_up_end after). NULL: none
static VkCommandBuffer astc_gpu_batch(VkCommandBuffer cb, int *own) {
    *own = !vka_up_is(cb);
    if (!*own) return cb;
    VkCommandBuffer ub = vka_up_begin();
    if (!ub || !vka_up_is(ub)) { if (ub) vka_up_end(); *own = 0; VRED_ONCE("no upload batch for an ASTC decode: the texture keeps what it held"); return VK_NULL_HANDLE; }
    return ub;
}
// ---------- Asynchronous ASTC decodes (EglantinePS5, DM_VK_ASTC_ASYNC; default 0, read live) ----------
// Content met for the first time (a track never played, a digging game's streaming) is decoded in the frame that first samples it: a racing game's race
// transitions bring in 190-850 ASTC textures (30-180 MiB of blocks) in one frame, and the frame takes 120-370 ms: the GPU's decode of them (astc_decoder.comp is ~97% of
// an upload batch's GPU time, bc_encoder.comp and the copies the rest; ~1.4 ms a MiB of ASTC blocks on the PS5) and the replay thread's copy and recording, with every
// draw of the frame behind them on the queue.
// With the switch on, a frame decodes at most DM_VK_ASTC_ASYNC_MS (live, default 4) ms of GPU work, taken as DM_VK_ASTC_ASYNC_MIB_MS (live, default 0.7) MiB of ASTC
// blocks a ms (DM_VK_UPLOAD_GPU_TIME=1 logs what it is). A new texture made for a sampled texture ID (id_view, write_tex) that does not fit what is left of the frame's
// budget, or that comes while others wait, has only its small levels decoded at its first use: the levels from the first one of at most DM_VK_ASTC_ASYNC_TAIL (live,
// default 64) texels a side, about 1/250 of a 1024x1024 texture's texels. im->alv is that level: view_of starts its sampled views there, so no draw samples a level that
// was not decoded (the image's other levels are in VK_IMAGE_LAYOUT_GENERAL like the rest, with undefined content nothing reads). The image waits in g_adq (ast 1).
//   - adef_pump (vka_tex_prepare, the first submission of each frame) decodes waiting images within the frame's budget, the ones a draw bound first (aprio), then the
//     oldest: from its storage, as the re-upload after a CPU write does (upload_tracked / upload_fill), the levels below alv only (t_adef_upto) when every level from
//     alv on was recorded at its first use (atail); else the whole texture again. ast 2, abatch: the upload batch the
//     decode ended in. (The replay thread's cost of a decode is mostly per level, not per byte: a racing game's race
//     start took ~0.27 ms a new texture of upload time with 13 MiB of ASTC blocks decoded as with 172 MiB. The whole texture again made each texture put off cost its
//     small levels twice, on the frames after the burst.)
//   - once the GPU is done with that batch (vka_up_reached) the next pump lets the views take every level: alv 0, the image's view epoch and the texture generation
//     move (the view memos miss), its texture IDs are written again. Not before: a DM_VK_PAR worker still recording an earlier submission could otherwise take the
//     whole view for commands that run before the decode's batch.
//   - any other whole upload of the image in between (a CPU write's re-upload, astc_reformat's new image) is that decode: upload_astc_gpu marks it recorded.
//   - every lookup that is not a sampled texture ID's (texture copies, buffer copies, shader images: vka_tex_get without t_adef_samp) decodes a waiting image at once
//     (adef_sync), in an upload batch, which the queue runs before the part being recorded: a copy never reads or writes a level that waits.
//   - an image let go meanwhile (released, evicted) leaves the queue in unref_locked; one whose pool was finalized or that the GPU wrote stays at its small levels (ast 3).
// Not put off: one without a level that small (no mip chain: decoded at once, counted), one
// whose finer levels are less than DM_VK_ASTC_ASYNC_MIN_KB (live, default 32) KiB, sparse pools' textures, re-uploads, and the first decode of a frame while none waits
// (whatever its size: putting it off would not make any frame's decode smaller, the pump would decode it whole in the next frame). A texture larger than a frame's budget
// is decoded whole in one frame once it is its turn. So a frame whose decodes fit the budget, with none waiting, is as with the switch off.
// Counted: every texture put off ends done (its views take every level), given up (left at its small levels), let go before (released, evicted) or still waits
// (ast 1) or is decoded with its upload batch not done (ast 2); the hitch report line also gives the counts of the frame it was last busy in
static __thread int t_adef_samp;       // this thread's vka_tex_get is a sampled texture ID's lookup (id_view, write_tex)
static __thread int t_adef_new;        // the upload under way on this thread is a new image's first content, of such a lookup (vka_tex_get_)
static __thread uint32_t t_view_alv;   // the alv view_of read for the last view it made on this thread (vka_tex_id_view_rec_m: the memo)
static __thread uint32_t t_adef_upto;  // adef_decode's upload: decode the image levels below this one only (0: all; upload_astc_gpu)
static __thread int t_adef_part;       // upload_astc_gpu did so: the levels from t_adef_upto on were not decoded again
// AD_GONE: let go (released, evicted) while it waited or its batch was on the GPU; AD_DEC: decodes recorded for images that waited (adef_pump, adef_sync), AD_PART of them of
// the finer levels only, AD_PART_LV the levels those left out (decoded at first use)
enum { AD_DEFER, AD_DEFER_B, AD_DONE, AD_FRAMES, AD_FRAMES_MAX, AD_PEAK, AD_PEAK_B, AD_SYNC, AD_GIVEN_UP, AD_OVER, AD_OVER_B, AD_GONE, AD_DEC, AD_PART, AD_PART_LV, AD_N };
static vka_img **g_adq; static int g_adn, g_adcap;   // the images put off, oldest first (under g_tmu; NULL: taken out, adef_pump closes the gaps)
static int g_ad_back; static uint64_t g_ad_back_b;   // of them, the ones whose decode waits (ast 1), and their storage's bytes
static int g_ad_rec;                                 // and the ones whose decode is recorded, its upload batch not known done (ast 2)
static uint64_t g_ad_frame = ~0ull, g_ad_used; static int g_ad_pumped;   // the frame the budget counts for, the bytes of ASTC blocks decoded in it, adef_pump ran in it
enum { ADF_DEFER, ADF_DEC, ADF_DEC_B, ADF_DONE, ADF_N };
static uint64_t g_adf[ADF_N];                         // in frame g_ad_frame: put off, decodes of images that waited and their bytes of ASTC blocks, done
static uint64_t g_ad_st[AD_N];                        // counts so far (AD_*)
static uint64_t g_ad_burst_n, g_ad_burst_b, g_ad_burst_f0, g_ad_burst_out; static int g_ad_burst_peak;   // since the queue was last empty: put off, their bytes, the first
                                                                                                           // one's frame, given up or let go of them, most waiting
static int adef_on(void) { return VKA_ENV("DM_VK_ASTC_ASYNC", 0) != 0; }
static uint64_t adef_budget(void) {   // bytes of ASTC blocks a frame
    const double ms = VKA_ENVF("DM_VK_ASTC_ASYNC_MS", 4.0);
    const double rate = VKA_ENVF("DM_VK_ASTC_ASYNC_MIB_MS", 0.7);
    const double b = ms * rate * 1048576.0;
    return b > 0 ? (uint64_t)b : 0;
}
static void adef_frame(void) {   // caller holds g_tmu
    const uint64_t fr = vka_frame();
    if (fr != g_ad_frame) { g_ad_frame = fr; g_ad_used = 0; g_ad_pumped = 0; memset(g_adf, 0, sizeof g_adf); }
}
static uint64_t adef_bytes(const vka_img *im, const tex_t *t, uint32_t i0, uint32_t i1) {   // the storage bytes of image levels [i0, i1), every layer
    uint64_t n = 0;
    for (uint32_t i = i0; i < i1 && i < im->levels; i++)
        for (uint32_t ly = 0; ly < im->layers; ly++) { uint64_t off, len; sub_range(&t->d, &t->L, i + im->base, ly, &off, &len); n += len; }
    return n;
}
// A new image's first content (caller holds g_tmu): the image level its decode starts at now, the finer ones put off; 0 = all of it now
static uint32_t adef_want(const vka_img *im, const tex_t *t) {
    if (!adef_on()) return 0;
    adef_frame();
    const uint64_t all = adef_bytes(im, t, 0, im->levels);
    // (nothing waits, and within the frame's budget or the frame's first decode: as with the switch off)
    if (!g_ad_back && (!g_ad_used || g_ad_used + all <= adef_budget())) return 0;
    const uint32_t side = (uint32_t)VKA_ENV("DM_VK_ASTC_ASYNC_TAIL", 64);
    uint32_t tail = 0;
    for (uint32_t i = 1; i < im->levels && !tail; i++) { const uint32_t w = im->w >> i ? im->w >> i : 1, h = im->h >> i ? im->h >> i : 1; if (w <= side && h <= side) tail = i; }
    if (!tail || adef_bytes(im, t, 0, tail) < (uint64_t)VKA_ENV("DM_VK_ASTC_ASYNC_MIN_KB", 32) * 1024u) { g_ad_st[AD_OVER]++; g_ad_st[AD_OVER_B] += all; return 0; }
    return tail;
}
// Its levels from tail on were decoded (or tried): the image waits for the rest (caller holds g_tmu, before the image is in the texture map)
static void adef_add(vka_img *im, uint32_t tail) {
    im->alv = tail; im->aprio = 0; im->aframe = vka_frame();
    g_ad_st[AD_DEFER_B] += im->L.size; g_adf[ADF_DEFER]++;
    if (g_adn == g_adcap) {
        const int c = g_adcap ? 2 * g_adcap : 256; vka_img **n2 = realloc(g_adq, (size_t)c * sizeof *n2);
        if (!n2) { im->ast = 3; g_ad_st[AD_DEFER]++; g_ad_st[AD_GIVEN_UP]++; return; }   // (no memory for the queue: it stays at its small levels)
        g_adq = n2; g_adcap = c;
    }
    g_adq[g_adn++] = im; im->ast = 1;
    g_ad_back++; g_ad_back_b += im->L.size;
    if (!g_ad_burst_n) g_ad_burst_f0 = im->aframe;
    g_ad_burst_n++; g_ad_burst_b += im->L.size; if (g_ad_back > g_ad_burst_peak) g_ad_burst_peak = g_ad_back;
    if ((uint64_t)g_ad_back > g_ad_st[AD_PEAK]) g_ad_st[AD_PEAK] = (uint64_t)g_ad_back;
    if (g_ad_back_b > g_ad_st[AD_PEAK_B]) g_ad_st[AD_PEAK_B] = g_ad_back_b;
    if (!g_ad_st[AD_DEFER]++)
        VLOG("ASTC async decode (DM_VK_ASTC_ASYNC=1) engaged at frame %llu: texture serial %llu %ux%u levels %u format %#x is sampled from its level %u until its whole decode is done "
             "(a frame decodes %.1f MiB of ASTC blocks: DM_VK_ASTC_ASYNC_MS x DM_VK_ASTC_ASYNC_MIB_MS)", (unsigned long long)im->aframe, (unsigned long long)im->serial, im->w, im->h, im->levels,
             im->d.format, tail, adef_budget() / 1048576.0);
}
// The image's decode was recorded (every level holds its content once the GPU ran it), ending in the upload batch of value batch (0: into the submission being recorded,
// no batch could be begun). Caller holds g_tmu
static void adef_recorded(vka_img *im, uint64_t batch) {
    if (im->ast == 1) { g_ad_back--; g_ad_back_b -= im->L.size; g_ad_rec++; }
    if (im->ast == 1 || im->ast == 2) { im->ast = 2; im->abatch = batch; }
}
static void adef_forget(vka_img *im) {   // the image goes (unref_locked; caller holds g_tmu)
    for (int i = 0; i < g_adn; i++) if (g_adq[i] == im) g_adq[i] = NULL;
    if (im->ast == 1) { g_ad_back--; g_ad_back_b -= im->L.size; }
    if (im->ast == 2) g_ad_rec--;
    if (im->ast == 1 || im->ast == 2) { g_ad_st[AD_GONE]++; g_ad_burst_out++; }
    im->ast = 0;
}
// EglantinePS5 (measurement, DM_VK_ASTC_STATS=1, read live): what the ASTC blocks of the textures decoded are, by block size, for a converter that would not go
// through texels: a block of one partition and one weight plane with LDR endpoints is a line between two colours with a weight a texel, which is what a BC7 mode 6
// block holds (its endpoints and the infilled weights requantized, no colour fit); with two planes it is BC7 mode 5's shape; luminance endpoint modes are BC4 / BC5's.
// Counted from the guest bytes of each level and layer as it is decoded (the padding of the block-linear layout included: its blocks are zero), logged at most every 5 s.
// AS_GRID: one partition, one plane, LDR, and a weight for every texel (no infill); AS_L / AS_LA: of the one-partition LDR blocks, luminance / luminance + alpha modes
enum { AS_BLOCKS, AS_ZERO, AS_VOID, AS_BAD, AS_1P, AS_1P_DUAL, AS_2P, AS_3P, AS_4P, AS_MULTI_DUAL, AS_HDR, AS_GRID, AS_L, AS_LA, AS_N };
static uint64_t g_as[14][AS_N], g_as_log;
static void astc_count(uint64_t *c, const uint8_t *p, uint64_t n, uint32_t bw, uint32_t bh) {
    for (uint64_t i = 0; i + 16 <= n; i += 16) {
        uint64_t lo, hi; memcpy(&lo, p + i, 8); memcpy(&hi, p + i + 8, 8);
        c[AS_BLOCKS]++;
        if (!(lo | hi)) { c[AS_ZERO]++; continue; }
        const uint32_t m = (uint32_t)lo & 0x7FF;
        if ((m & 0x1FF) == 0x1FC) { c[AS_VOID]++; continue; }
        uint32_t w = 0, h = 0, dual = m >> 10 & 1; const uint32_t a = m >> 5 & 3, b = m >> 7 & 3;
        if (m & 3) {   // (the weight range's low bits are not both 0)
            switch (m >> 2 & 3) {
            case 0: w = b + 4; h = a + 2; break;
            case 1: w = b + 8; h = a + 2; break;
            case 2: w = a + 2; h = b + 8; break;
            default: if (m >> 8 & 1) { w = (b & 1) + 2; h = a + 2; } else { w = a + 2; h = (b & 1) + 6; } break;
            }
        } else if (m >> 2 & 3) {
            switch (b) {
            case 0: w = 12; h = a + 2; break;
            case 1: w = a + 2; h = 12; break;
            case 2: w = a + 6; h = (m >> 9 & 3) + 6; dual = 0; break;
            default: if (a == 0) { w = 6; h = 10; } else if (a == 1) { w = 10; h = 6; } break;   // (else reserved)
            }
        }
        const uint32_t parts = (uint32_t)(lo >> 11 & 3) + 1;
        if (!w || w > bw || h > bh || (dual && parts == 4)) { c[AS_BAD]++; continue; }
        // The endpoint mode: one partition's 4 bits, or the partitions' shared one (bits 25-28 when bits 23-24 are 0; else the classes differ: taken as LDR)
        const uint32_t cem = parts == 1 ? (uint32_t)(lo >> 13 & 15) : (lo >> 23 & 3) ? 16u : (uint32_t)(lo >> 25 & 15);
        if (cem == 2 || cem == 3 || cem == 7 || cem == 11 || cem == 14 || cem == 15) { c[AS_HDR]++; continue; }
        if (parts > 1) { c[dual ? AS_MULTI_DUAL : parts == 2 ? AS_2P : parts == 3 ? AS_3P : AS_4P]++; continue; }
        c[dual ? AS_1P_DUAL : AS_1P]++;
        if (!dual && w == bw && h == bh) c[AS_GRID]++;
        if (cem == 0 || cem == 1) c[AS_L]++; else if (cem == 4 || cem == 5) c[AS_LA]++;
    }
}
static void astc_stats_scan(const uint8_t *p, uint64_t n, int nvn_format, uint32_t bw, uint32_t bh) {
    astc_count(g_as[(unsigned)(nvn_format - 0x79) % 14u], p, n, bw, bh);
    const uint64_t now = now_ns();
    if (now - g_as_log < 5000000000ull) return;
    g_as_log = now;
    static const char *const size[14] = {"4x4", "5x4", "5x5", "6x5", "6x6", "8x5", "8x6", "8x8", "10x5", "10x6", "10x8", "10x10", "12x10", "12x12"};
    for (int k = 0; k < 14; k++) {
        const uint64_t *q = g_as[k]; const uint64_t real = q[AS_BLOCKS] - q[AS_ZERO]; if (!real) continue;
        const double pc = 100.0 / (double)real;
        VLOG("ASTC blocks %s (DM_VK_ASTC_STATS): %llu decoded so far, %llu of them zero (padding, empty); of the rest: one partition one plane LDR %.1f%% (a weight a texel: %.1f%%), "
             "one partition two planes %.1f%%, 2 partitions %.1f%%, 3 %.1f%%, 4 %.1f%%, partitions with two planes %.1f%%, void extent %.1f%%, HDR %.1f%%, invalid %.1f%%; "
             "of the one-partition LDR blocks: luminance %.1f%%, luminance + alpha %.1f%%", size[k], (unsigned long long)q[AS_BLOCKS], (unsigned long long)q[AS_ZERO],
             q[AS_1P] * pc, q[AS_GRID] * pc, q[AS_1P_DUAL] * pc, q[AS_2P] * pc, q[AS_3P] * pc, q[AS_4P] * pc, q[AS_MULTI_DUAL] * pc, q[AS_VOID] * pc, q[AS_HDR] * pc, q[AS_BAD] * pc,
             (q[AS_1P] + q[AS_1P_DUAL]) ? q[AS_L] * 100.0 / (double)(q[AS_1P] + q[AS_1P_DUAL]) : 0.0, (q[AS_1P] + q[AS_1P_DUAL]) ? q[AS_LA] * 100.0 / (double)(q[AS_1P] + q[AS_1P_DUAL]) : 0.0);
    }
}
// (EglantinePS5, DM_VK_UPLOAD_DEFER: below, before upload)
enum { UJ_L_SCAN_ = 19, UJ_L_SCANB_ = 20 };
static __thread int t_uj_own, t_uj_ok; static inline void uj_add(int k, uint64_t n); static int uj_copy(const tex_t *t, VkCommandBuffer cb, uint8_t *dst);
static void upload_astc_gpu(vka_img *im, const tex_t *t, VkCommandBuffer cb, uint64_t *nbytes) {
    const nvn_texdesc *d = &t->d;
    // EglantinePS5 (DM_VK_ASTC_FLAT_3D, default 1; 0: not decoded, as before): a 3D texture of one slice has a 2D texture's bytes and copies: decoded as one. The 3D twin of a
    // 2D texture (vka_tex_id_view_3d) is one: a digging game binds a 1x1 ASTC texture in a 3D slot (cea5145d5dc52225 binding 275), and its twin was never filled: every
    // run with the twin had black ground at the island level, the runs before it (zeros read there) did not
    const int flat3d = d->target == NVN_TEXTURE_TARGET_3D && d->depth <= 1 && !t->L.tileD && !im->bfused && VKA_ENV("DM_VK_ASTC_FLAT_3D", 1);
    if ((d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) || (d->target == NVN_TEXTURE_TARGET_3D && !flat3d)) {
        VRED_ONCE("texture serial %llu format %#x target %d: a linear or 3D ASTC texture is not decoded on the GPU", (unsigned long long)t->serial, d->format, d->target); return; }
    int own; VkCommandBuffer ub = astc_gpu_batch(cb, &own);
    // EglantinePS5 (DM_VK_ASTC_ASYNC, above): a new image over the frame's budget: only its small levels now (tail: the first of them)
    uint32_t i0 = 0, tail = 0;
    if (t_adef_new && ub) tail = adef_want(im, t);
    if (tail) i0 = tail;
    // (DM_VK_ASTC_ASYNC: the decode of an image that waited, its levels from t_adef_upto on recorded at its first use: the finer ones only)
    uint32_t i1 = im->levels;
    if (t_adef_upto && t_adef_upto < i1 && !tail) { i1 = t_adef_upto; t_adef_part = 1; }
    // EglantinePS5 (DM_VK_ASTC_ONE_COPY, live, default 1; 0: a staging span and a copy for each level and layer, as before): a whole decode of a texture of at most 4 MiB of
    // storage (a span in a standard 16 MiB staging block), every level and layer of it at a multiple of 256 bytes there, takes one staging span for all of its storage and one copy from guest memory into it (on the
    // upload helpers from DM_VK_UPLOAD_MT_COPY_KB, as a large level's was), and each level's decode reads its part. A burst's textures paid the staging's lock, the walk of
    // the storage's pages in the backing (dm_guest_run) and a copy call for each of ~10 levels. The batch point is then not taken between the levels (a span is read only
    // in the batch it was taken for): the caller's (vka_tex_get after the first content), or the next flush. Not a part decode (DM_VK_ASTC_ASYNC), a
    // shrunk image (DM_VK_SHRINK: its level 0 not read) or one in several batches already
    vka_span all = {0}; int one = 0;
    if (ub && vka_up_is(ub) && !tail && i0 == 0 && i1 == im->levels && !im->base && t->L.size && t->L.size <= (4u << 20) && VKA_ENV("DM_VK_ASTC_ONE_COPY", 1)) {
        one = 1;
        for (uint32_t i = 0; i < i1 && one; i++) for (uint32_t ly = 0; ly < im->layers && one; ly++) {
            uint64_t off, len; sub_range(d, &t->L, i, ly, &off, &len);
            if (len && (off % 256 || off + len > t->L.size)) one = 0; }
        const int pre = one && astc_pre_take(t, ub, &all); if (pre && t_uj_ok) { uj_add(UJ_L_SCAN_, 1); uj_add(UJ_L_SCANB_, t->L.size); }   // (EglantinePS5, DM_VK_UPLOAD_DEFER)
        if (one && !pre) {   // (EglantinePS5, DM_VK_ASTC_SCAN_COPY: else copied with astc_bc1's scans already, astc_pre_make)
            const uint64_t t0 = now_ns(); one = vka_scratch(t->L.size, 256, &all); if (!one) vka_scr_none--;   // (EglantinePS5, DM_VK_UPLOAD_RETRY: its levels ask one by one)
            const uint64_t t1 = now_ns(); g_ast_ns[0] += t1 - t0;
            if (one) { if (!uj_copy(t, ub, all.ptr)) up_bytes_g(UP_COPY, all.ptr, t->mem, (size_t)t->L.size, GDP_ASTC); g_ast_ns[1] += now_ns() - t1; }
        }
    }
    t_ast_nopoint = one;
    if (ub && i0 < i1) astc_views_ahead(im, i0, i1);   // (EglantinePS5, DM_VK_ASTC_VIEW_ASYNC: the views its levels write through, made on vk-bview meanwhile)
    for (uint32_t i = i0; i < i1 && ub; i++) {
        // (EglantinePS5: image level i is the texture's level base + i; DM_VK_SHRINK's images start at level 1, whose image level 0 took the texture's level 0 here before)
        const uint32_t lv = i + im->base;
        for (uint32_t ly = 0; ly < im->layers && ub; ly++) {
            uint64_t off, len; sub_range(d, &t->L, lv, ly, &off, &len);
            if (!len) continue;
            // A copy of its bytes in the batch's staging, not the pool's imported memory: that may be given back once the fences before are done, and the batch's queue
            // is not one of the fences' (a decode read from the pool lost the device with the NVN queues as Vulkan queues)
            vka_span sp;
            if (one) sp = (vka_span){all.buf, all.ptr + off, all.off + off};   // (EglantinePS5, DM_VK_ASTC_ONE_COPY: above)
            else {
                uint64_t t0 = now_ns();
                if (!vka_scratch(len, 256, &sp)) { ub = VK_NULL_HANDLE; break; }
                uint64_t t1 = now_ns(); g_ast_ns[0] += t1 - t0;
                up_bytes_g(UP_COPY, sp.ptr, t->mem + off, (size_t)len, GDP_ASTC);   // (EglantinePS5: a large level on the upload helpers too; DM_VK_GUEST_READ_DIRECT: through the backing)
                g_ast_ns[1] += now_ns() - t1;
            }
            astc_seen((uint64_t)(uintptr_t)(t->mem + off), len);
            if (VKA_ENV("DM_VK_ASTC_STATS", 0) && d->format >= 0x79 && d->format <= 0x94) astc_stats_scan(sp.ptr, len, d->format, im->f.astc_bw, im->f.astc_bh);   // (EglantinePS5: the copy's bytes, not the arena's)
            if (!astc_gpu_level(&ub, im, i, lv, ly, sp.buf, sp.off, len)) ub = VK_NULL_HANDLE;
            else { *nbytes += len; g_ad_used += len; }   // (EglantinePS5, DM_VK_ASTC_ASYNC: the frame's budget)
        }
    }
    t_ast_nopoint = 0;
    // EglantinePS5 (DM_VK_ASTC_ASYNC): the levels below tail wait (also when a small level was not recorded: the whole decode is tried later). Else every level was
    // recorded: the decode of an image that waited (adef_pump, adef_sync), or another whole upload of it meanwhile, which stands for it
    if (tail) { adef_add(im, tail); im->atail = ub != VK_NULL_HANDLE; }
    else if (ub && (im->ast == 1 || im->ast == 2)) adef_recorded(im, vka_up_is(ub) ? vka_up_next() : 0);
    if (own) vka_up_end();
}
// A sparse ASTC texture on a device without ASTC (vka_astc_transcode): each changed level and layer gathered whole from the page table (unmapped pages as zero texels),
// deswizzled into ASTC blocks, transcoded and copied. Whole subresources, not bands: a band of ASTC block rows is not a band of BC3 block rows. A racing game's
// 8192x8192x68 ASTC arrays are dense images from level 2 here (no residency image: sparse_new), so a level is at most 2048x2048. Not for residency images
// Lichii (diagnostic): sparse ASTC textures' levels x layers with data uploaded, [0] opaque [1] with alpha; texture copies into them by source image: [0] BC1,
// [1] BC3 whose storage scans opaque now, [2] BC3 with alpha or unscanned (the VRAM line)
static uint64_t g_arr_sub[2], g_arr_src[3];
// EglantinePS5: a sparse residency image of an ASTC texture (a racing game's 8192x8192x68 terrain arrays with DM_VK_SPARSE_RES=1; they were never uploaded, the tracks
// drew pink). Its tiled levels: each NVN tile bound when a page of its 64 KB is mapped, unbound when none is (as upload_sparse_parts' bands), then runs of bands with a
// bound tile gathered (at most 16 MiB a run) and decoded on the GPU, only the bound tiles decoded and copied. The levels past the tiled ones are bound whole: decoded whole
typedef struct { vks_img *rs; uint32_t i, ly; } rs_astc_ctx;
static int rs_astc_bound(const void *c, uint32_t tx, uint32_t ty) { const rs_astc_ctx *x = c; return vks_tile_bound(x->rs, x->i, x->ly, tx, ty); }
static int astc_gpu_part(VkCommandBuffer *ub, vka_img *im, uint32_t i, uint32_t lv, uint32_t ly, VkBuffer b, VkDeviceSize o, VkDeviceSize n, const rs_astc_ctx *rc,
                         uint32_t row0, uint32_t row1, uint64_t skip) {
    unsigned th, td; nvn_tex_level_tiles(&im->d, lv, &th, &td);
    uint32_t w = im->w >> i ? im->w >> i : 1, h = im->h >> i ? im->h >> i : 1, gobs = nvn_tex_level_gobs(&im->d, lv), row = (w + im->f.astc_bw - 1) / im->f.astc_bw * 16;
    if (gobs * 64 < row) gobs = (row + 63) / 64;
    nvn_direct_astc_level l = {b, o, n, w, h, im->f.astc_bw, im->f.astc_bh, gobs, th, nvn_gob_switch2, im->img, i, ly, ak_of(im->f.vk),
                               rs_astc_bound, rc, im->rs_tw, im->rs_th, row0, row1, skip};
    if (astc_tc(im)) l.bc3 |= 0x200;   // (EglantinePS5, DM_VK_ASTC_TRANSCODE)
    vka_up_decoded();
    vka_up_astc_bytes(n);
    if (!vka_astc_gpu(*ub, &l)) { VRED_ONCE("sparse ASTC texture serial %llu format %#x %ux%u level %u layer %u rows %u..%u: not decoded on the GPU", (unsigned long long)im->serial,
                                            im->d.format, w, h, lv, ly, row0, row1); return 0; }
    *ub = vka_up_point(*ub);
    return *ub != VK_NULL_HANDLE;
}
static void upload_sparse_astc_rs(vka_img *im, VkCommandBuffer cb, uint64_t gen, uint64_t stamp, int all, int bind_only) {
    const nvn_texdesc *d = &im->d; uint64_t mem = (uint64_t)(uintptr_t)im->mem;
    int own = 0; VkCommandBuffer ub = VK_NULL_HANDLE;
    if (!bind_only) { ub = astc_gpu_batch(cb, &own); if (!ub) return; }
    uint64_t up = 0; unsigned runs = 0, whole = 0;
    for (uint32_t i = 0; i < im->levels && (bind_only || ub); i++) {
        uint32_t lv = i + im->base, h = im->h >> i ? im->h >> i : 1, ntx = rs_ntx(im, i), nty = (h + im->rs_th - 1) / im->rs_th;
        uint32_t by = (h + im->f.astc_bh - 1) / im->f.astc_bh, band_rows = by; uint64_t band_bytes = 0;
        int tiled = i < vks_tiled(im->rs);
        if (tiled && (nvn_deswizzle_block_rows(d, lv) != (int)by || nvn_deswizzle_bands(d, lv, &band_rows, &band_bytes) || band_bytes != (uint64_t)ntx * 0x10000 ||
                      band_rows * im->f.astc_bh != im->rs_th)) {
            VRED_ONCE("sparse ASTC texture serial %llu level %u: bands of %u block rows / %llu bytes are not rows of %ux%u tiles: the level is bound whole", (unsigned long long)im->serial, lv,
                      band_rows, (unsigned long long)band_bytes, im->rs_tw, im->rs_th);
            for (uint32_t ly = 0; ly < im->layers; ly++) for (uint32_t ty = 0; ty < nty; ty++) for (uint32_t tx = 0; tx < ntx; tx++) vks_tile(im->rs, i, ly, tx, ty, 1);
            tiled = 0; band_bytes = 0;
        }
        for (uint32_t ly = 0; ly < im->layers && (bind_only || ub); ly++) {
            uint64_t off, len; sub_range(d, &im->L, lv, ly, &off, &len);
            if (!len || (!all && !nvn_sparse_since(im->vpool, mem + off, len, gen, stamp))) continue;
            if (!tiled) {   // bound whole: decoded whole (a mip tail level is small)
                if (bind_only || !nvn_sparse_any(im->vpool, mem + off, len)) continue;
                vka_span sp; if (!vka_scratch(len, 256, &sp)) { ub = VK_NULL_HANDLE; break; }
                nvn_sparse_copy(im->vpool, sp.ptr, mem + off, len); astc_zero_blocks(sp.ptr, len);
                if (!astc_gpu_level(&ub, im, i, lv, ly, sp.buf, sp.off, len)) ub = VK_NULL_HANDLE;
                up += len; whole++;
                continue;
            }
            uint32_t nb = (by + band_rows - 1) / band_rows;
            // bands: bind each changed one's tiles; a band with a bound tile that changed is decoded (2), else left alone
            uint8_t st[512]; uint8_t *bst = nb <= sizeof st ? st : malloc(nb);
            if (!bst) { VRED("sparse ASTC texture serial %llu: band states not allocated", (unsigned long long)im->serial); continue; }
            for (uint32_t k = 0; k < nb; k++) {
                uint64_t bo = (uint64_t)k * band_bytes, bl = bo < len ? (len - bo < band_bytes ? len - bo : band_bytes) : 0;
                int b2 = 0;
                if (bl && (all || nvn_sparse_since(im->vpool, mem + off + bo, bl, gen, stamp)))
                    for (uint32_t tx = 0; tx < ntx; tx++) {
                        uint64_t po = off + bo + (uint64_t)tx * 0x10000;
                        b2 |= rs_tile_set(im, i, ly, tx, k, mem + po, po < off + len, bind_only);
                    }
                bst[k] = (uint8_t)(b2 ? 2 : 0);
            }
            if (!bind_only) {
                rs_astc_ctx rc = {im->rs, i, ly};
                for (uint32_t k = 0, k1; k < nb && ub; k = k1) {
                    k1 = k + 1;
                    if (bst[k] != 2) continue;
                    while (k1 < nb && bst[k1] == 2 && (uint64_t)(k1 + 1 - k) * band_bytes <= (16u << 20)) k1++;
                    uint64_t so = (uint64_t)k * band_bytes, sl = (uint64_t)(k1 - k) * band_bytes;
                    if (so + sl > len) sl = len - so;
                    vka_span sp; if (!vka_scratch(sl, 256, &sp)) { ub = VK_NULL_HANDLE; break; }
                    nvn_sparse_copy(im->vpool, sp.ptr, mem + off + so, sl); astc_zero_blocks(sp.ptr, sl);
                    if (!astc_gpu_part(&ub, im, i, lv, ly, sp.buf, sp.off, sl, &rc, k * band_rows * im->f.astc_bh, k1 * band_rows * im->f.astc_bh, so)) ub = VK_NULL_HANDLE;
                    up += sl; runs++;
                }
            }
            if (bst != st) free(bst);
        }
    }
    if (own) vka_up_end();
    static _Atomic int nl; if ((runs || whole) && atomic_fetch_add(&nl, 1) < 48)
        VLOG("sparse ASTC residency texture serial %llu %ux%u layers %u levels %u+%u format %#x: %u runs of bound bands and %u whole levels decoded, %.1f MiB gathered%s", (unsigned long long)im->serial,
             im->d.width, im->d.height, im->layers, im->base, im->levels, d->format, runs, whole, up / 1048576.0, all ? "" : " (changed since the last upload)");
}
static void upload_sparse_astc(vka_img *im, VkCommandBuffer cb, uint64_t gen, uint64_t stamp, int all, int bind_only) {
    const nvn_texdesc *d = &im->d; const vka_fmt *f = &im->f; uint64_t mem = (uint64_t)(uintptr_t)im->mem;
    if (im->rs && d->target != NVN_TEXTURE_TARGET_3D && vka_astc_gpu_on()) { upload_sparse_astc_rs(im, cb, gen, stamp, all, bind_only); return; }
    if (bind_only) return;
    if (im->rs || d->target == NVN_TEXTURE_TARGET_3D) { VRED_ONCE("sparse ASTC texture serial %llu format %#x: a residency image or 3D on a device without ASTC: not uploaded", (unsigned long long)im->serial, d->format); return; }
    if (vka_astc_gpu_on()) {   // decoded on the GPU (astc_gpu_level) from the gathered bytes
        int own; VkCommandBuffer ub = astc_gpu_batch(cb, &own);
        for (uint32_t i = 0; i < im->levels && ub; i++)
            for (uint32_t ly = 0; ly < im->layers && ub; ly++) {
                uint32_t lv = i + im->base; uint64_t off, len; sub_range(d, &im->L, lv, ly, &off, &len);
                if (!len || (!all && !nvn_sparse_since(im->vpool, mem + off, len, gen, stamp))) continue;
                vka_span sp; if (!vka_scratch(len, 256, &sp)) { ub = VK_NULL_HANDLE; break; }
                nvn_sparse_copy(im->vpool, sp.ptr, mem + off, len);
                if (mem_any(sp.ptr, len)) g_arr_sub[!vka_astc_opaque(sp.ptr, len)]++;   // (Lichii: the arrays' content, opaque or not; unmapped pages read as zero blocks, opaque)
                astc_zero_blocks(sp.ptr, len);   // (unmapped pages: zero texels, not ASTC's error colour)
                if (!astc_gpu_level(&ub, im, i, lv, ly, sp.buf, sp.off, len)) ub = VK_NULL_HANDLE;
            }
        if (own) vka_up_end();
        return;
    }
    for (uint32_t i = 0; i < im->levels && cb; i++) {
        uint32_t lv = i + im->base, w = im->w >> i ? im->w >> i : 1, h = im->h >> i ? im->h >> i : 1;
        uint32_t abx = (w + f->astc_bw - 1) / f->astc_bw, aby = (h + f->astc_bh - 1) / f->astc_bh; size_t ap = (size_t)abx * 16;
        size_t bcn = (size_t)((w + 3) / 4) * ((h + 3) / 4) * 16;
        for (uint32_t ly = 0; ly < im->layers && cb; ly++) {
            uint64_t off, len; sub_range(d, &im->L, lv, ly, &off, &len);
            if (!len || (!all && !nvn_sparse_since(im->vpool, mem + off, len, gen, stamp))) continue;
            uint8_t *part = malloc(len), *blk = malloc(ap * aby); vka_span sp;
            int bad = !part || !blk || !vka_scratch(bcn, 16, &sp);
            if (!bad) {
                nvn_sparse_copy(im->vpool, part, mem + off, len);
                astc_zero_blocks(part, len);   // (unmapped pages: zero texels, not ASTC's error colour)
                bad = nvn_deswizzle_rows(d, lv, ly, (const uint8_t *)((uintptr_t)part - (uintptr_t)off), blk, ap, 0, aby) || vka_astc_transcode(blk, w, h, 1, f->astc_bw, f->astc_bh, sp.ptr);
            }
            free(part); free(blk);
            if (bad) { VRED_ONCE("sparse ASTC texture serial %llu format %#x level %u layer %u: not gathered / deswizzled / transcoded", (unsigned long long)im->serial, d->format, lv, ly); continue; }
            VkBufferImageCopy c = {sp.off, (w + 3) / 4 * 4, (h + 3) / 4 * 4, {im->aspect, i, ly, 1}, {0, 0, 0}, {w, h, 1}};
            vk.vkCmdCopyBufferToImage(cb, sp.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            cb = vka_up_point(cb);
        }
    }
}
static void upload_sparse_parts(vka_img *im, VkCommandBuffer cb, uint64_t gen, uint64_t stamp, int all, int bind_only) {
    const nvn_texdesc *d = &im->d; const vka_fmt *f = &im->f; uint64_t mem = (uint64_t)(uintptr_t)im->mem;
    uint8_t *part = NULL, *bst = NULL; uint64_t cap = 0, up = 0, mapped = 0, zeroed = 0; unsigned nsub = 0, nzero = 0; uint32_t bst_cap = 0;
    int is3d = d->target == NVN_TEXTURE_TARGET_3D;
    if (f->astc_bw) { upload_sparse_astc(im, cb, gen, stamp, all, bind_only); return; }
    for (uint32_t i = 0; i < im->levels && cb; i++) {
        uint32_t lv = i + im->base, w = im->w >> i ? im->w >> i : 1, h = im->h >> i ? im->h >> i : 1;
        uint32_t bx = (w + f->bw - 1) / f->bw, by = (h + f->bh - 1) / f->bh;
        size_t pitch = (size_t)bx * f->bpb;
        // Bands: block rows and storage bytes of each (a 3D level: one band of all of it)
        uint32_t band_rows = by; uint64_t band_bytes = 0;
        if (is3d || nvn_deswizzle_block_rows(d, lv) != (int)by || nvn_deswizzle_bands(d, lv, &band_rows, &band_bytes)) band_rows = by, band_bytes = 0;
        for (uint32_t ly = 0; ly < im->layers && cb; ly++) {
            uint64_t off, len; sub_range(d, &im->L, lv, ly, &off, &len);
            if (!len || (!all && !nvn_sparse_since(im->vpool, mem + off, len, gen, stamp))) continue;
            uint32_t nb = band_bytes ? (by + band_rows - 1) / band_rows : 1;
            // Band k: 0 = left alone, 1 = zero texels, 2 = from the page table
            #define BAND_OFF(k) ((uint64_t)(k) * band_bytes)
            #define BAND_LEN(k) (band_bytes ? (BAND_OFF(k) < len ? (len - BAND_OFF(k) < band_bytes ? len - BAND_OFF(k) : band_bytes) : 0) : len)
            // (a band is redone only when it changed: unmapped since the last upload counts, so a run never mixes changed and unchanged bands)
            #define BAND_CHANGED(k) (all || nvn_sparse_since(im->vpool, mem + off + BAND_OFF(k), BAND_LEN(k), gen, stamp))
            #define BAND_STATE(k) (!BAND_LEN(k) ? all : !BAND_CHANGED(k) ? 0 : nvn_sparse_any(im->vpool, mem + off + BAND_OFF(k), BAND_LEN(k)) ? 2 : 1)
            int any = 0;
            // A sparse residency image's tiled level (vka_sparse.c): a band is one row of 64 KB tiles. Each changed tile is bound when a page of it is mapped and unbound when
            // none is; a band with a bound tile is gathered (2) and only its bound tiles copied, the rest is left alone (0: unbound tiles read 0, no zero texels)
            int rt = res_level(im, i, band_rows, band_bytes);
            if (bind_only && !rt) continue;   // (a GPU-written image's levels past the tiled ones are bound whole, vks_new; their content is the GPU's)
            if (bst_cap < nb) { free(bst); bst_cap = nb; if (!(bst = malloc(bst_cap))) { bst_cap = 0; VRED("sparse texture serial %llu: band states not allocated", (unsigned long long)im->serial); goto out; } }
            for (uint32_t k = 0; k < nb; k++) {
                if (!rt) { bst[k] = (uint8_t)BAND_STATE(k); continue; }
                int b2 = 0;
                if (BAND_CHANGED(k)) for (uint32_t tx = 0; tx < rs_ntx(im, i); tx++) {
                    uint64_t po = off + BAND_OFF(k) + (uint64_t)tx * 0x10000;
                    b2 |= rs_tile_set(im, i, ly, tx, k, mem + po, po < off + len, bind_only);
                }
                bst[k] = b2 ? 2 : 0;
            }
            if (bind_only) continue;
            for (uint32_t k = 0, k1; k < nb && cb; k = k1) {
                int st = bst[k]; k1 = k + 1;
                size_t maxrun = 16u << 20; if (maxrun < (size_t)band_rows * pitch) maxrun = (size_t)band_rows * pitch;
                while (k1 < nb && (size_t)(k1 + 1 - k) * band_rows * pitch <= maxrun && bst[k1] == st) k1++;
                if (!band_bytes) k1 = nb;
                uint32_t y0 = k * band_rows, y1 = k1 * band_rows < by ? k1 * band_rows : by;
                if (!st) continue;
                any = 1;
                size_t sz = (size_t)(y1 - y0) * pitch * (is3d ? (im->depth >> i ? im->depth >> i : 1) : 1);
                if (st == 1 && !is3d && zero_rows(im, cb, i, ly, w, h, bx, pitch, y0, y1)) { zeroed += sz; continue; }
                vka_span s; if (!vka_scratch(sz, 16, &s)) { VRED("sparse texture serial %llu: no scratch memory for level %u layer %u (%zu bytes)", (unsigned long long)im->serial, lv, ly, sz); goto out; }
                if (st == 1) { if (is_astc(f->vk)) for (size_t q = 0; q + 16 <= sz; q += 16) memcpy(s.ptr + q, k_astc_zero, 16); else memset(s.ptr, 0, sz); zeroed += sz; }
                else {
                    uint64_t so = off + BAND_OFF(k), sl = band_bytes ? BAND_OFF(k1) - BAND_OFF(k) : len;
                    if (so + sl > off + len) sl = off + len - so;
                    if (sl > cap) { free(part); cap = sl; if (!(part = malloc(cap))) { VRED("sparse texture serial %llu: copy of %llu bytes not allocated", (unsigned long long)im->serial, (unsigned long long)sl); goto out; } }
                    mapped += sl - nvn_sparse_copy(im->vpool, part, mem + so, sl);
                    if (is_astc(f->vk)) astc_zero_blocks(part, sl);
                    // the deswizzler reads level lv of layer ly at its offset in the whole storage, and writes row y at y * pitch: part holds just this run's bytes
                    if (nvn_deswizzle_rows(d, lv, ly, (const uint8_t *)((uintptr_t)part - (uintptr_t)so), s.ptr - (size_t)y0 * pitch, pitch, y0, y1)) {
                        VRED_ONCE("texture serial %llu format %#x target %d: no CPU deswizzle", (unsigned long long)im->serial, d->format, d->target); goto out; }
                    // (EglantinePS5: a texture stored in a wider format, fmt_of_slow (a digging game's RGB32F / A2B10G10R10 SNORM on RADV): the deswizzle left the
                    // texture's texels at the start of each image-pitch row; widened in place. Bands of zero texels stay zeros: views read alpha as 1, fx_swizzle)
                    if (__builtin_expect(f->fx, 0)) fx_rows(f->fx, s.ptr, pitch, s.ptr, pitch, bx, sz / pitch);
                    up += sz;
                }
                uint32_t py0 = y0 * f->bh, py1 = y1 * f->bh > h ? h : y1 * f->bh;
                uint32_t dz = is3d ? (im->depth >> i ? im->depth >> i : 1) : 1;
                VkBufferImageCopy c = {s.off, bx * f->bw, (y1 - y0) * f->bh, {im->aspect, i, ly, 1}, {0, (int32_t)py0, 0}, {w, py1 - py0, dz}};
                const int disc = sparse_discard_on() && im->rs && !im->gpu_owned && !is3d;
                tile_chg chg = {im->vpool, mem + off, band_bytes, gen, stamp, all && !im->vdiscarded};
                if (rt) copy_bound(im, cb, &s, i, ly, w, h, pitch, band_rows, k, k1, y0, disc && band_bytes ? &chg : NULL);   // only the bound tiles (an unbound one takes no write)
                else vk.vkCmdCopyBufferToImage(cb, s.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
                cb = vka_up_point(cb);
                if (disc && rt && band_bytes && st == 2) {   // (EglantinePS5) the run's pages are in the staging and the copy is recorded: released (tiled levels only)
                    uint64_t so2 = off + BAND_OFF(k), sl2 = band_bytes ? BAND_OFF(k1) - BAND_OFF(k) : len;
                    if (so2 + sl2 > off + len) sl2 = off + len - so2;
                    if (nvn_sparse_discard(im->vpool, mem + so2, sl2)) im->vdiscarded = 1;
                }
            }
            #undef BAND_STATE
            #undef BAND_CHANGED
            #undef BAND_LEN
            #undef BAND_OFF
            nsub += any; if (any && !nvn_sparse_any(im->vpool, mem + off, len)) nzero++;
        }
    }
out:
    free(part); free(bst);
    static _Atomic int nl; if (nsub && atomic_fetch_add(&nl, 1) < 64)
        VLOG("sparse texture serial %llu %ux%u layers %u levels %u+%u of %u format %#x: %u levels x layers uploaded (%u with nothing mapped), %.1f MiB through staging, %.1f MiB of zero texels, %.1f MiB of pages mapped behind them%s",
             (unsigned long long)im->serial, im->d.width, im->d.height, im->layers, im->base, im->levels, im->base + im->levels, d->format, nsub, nzero, up / 1048576.0, zeroed / 1048576.0, mapped / 1048576.0, all ? "" : " (changed since the last upload)");
}
static void upload_sparse(vka_img *im, VkCommandBuffer cb, int all) {   // generation and stamp, protect the physical pages behind it, then read (nvn_mtl.m pkg_upload)
    uint64_t gen = im->vgen, stamp = im->stamp; const uint32_t none = vka_scr_none;
    im->vgen = nvn_sparse_gen(); im->stamp = nvn_dirty_now(); nvn_sparse_protect(im->vpool, (uint64_t)(uintptr_t)im->mem, im->L.size);
    upload_sparse_parts(im, cb, gen, stamp, all, 0);
    // (EglantinePS5) Staging memory was refused in between: the image counts as not brought up to date, so its next use uploads what changed since
    // (a first upload: everything). Not once pages were released after an upload: they read as zeros now
    if (vka_scr_none != none && !im->vdiscarded) { im->vgen = all ? 0 : gen; im->stamp = all ? 0 : stamp; }
}
// A GPU-written sparse texture's residency image (sparse_gpu): its tiles bound where pages are mapped and unbound where none is, nothing read (all: every tile; else those whose
// mappings changed since). Open: a tile bound again starts with what its memory slot held (the original console keeps the physical page's content), not cleared
static void sparse_bind(vka_img *im, VkCommandBuffer cb, int all) {
    uint64_t gen = im->vgen, stamp = im->stamp;
    im->vgen = nvn_sparse_gen(); im->stamp = nvn_dirty_now();
    upload_sparse_parts(im, cb, gen, stamp, all, 1);
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 24)
        VLOG("sparse GPU-written texture serial %llu %ux%u layers %u levels %u format %#x: tiles bound %s, %.1f MiB bound of %.1f MiB of address space", (unsigned long long)im->serial, im->w, im->h, im->layers,
             im->levels, im->d.format, all ? "at its first use" : "again (its mappings changed)", vks_img_bytes(im->rs) / 1048576.0, im->va / 1048576.0);
}
static void dirty(int **list, int *n, int *cap, uint8_t **flag, int nslots, int id);
static int *g_tdirty, g_ntd, g_tdcap; static uint8_t *g_tdflag;
typedef struct { tex_t t; view_t v; uint8_t has_v, img, rel; uint64_t pgen; } treg_ent;   // rel (EglantinePS5, DM_VK_REL_IDS): 1 the game finalized the texture since; 2 and its ID reads the null view; 3 and its ID shows another texture's image without a reference; 4 (DM_VK_ZERO_PARK) a live texture whose never-written zero image was let go of: the null view until it gets an image again
//   // pgen: the texture's pool's Initialize serial at registration (nvn_pool_live)
static treg_ent *g_treg; static int g_ntreg;   // indexed by host texture ID
// EglantinePS5 (DM_VK_TREG_INDEX, default 1): the texture IDs registered with each texture serial, kept by treg_apply (the one place g_treg changes):
// a doubly linked list a serial (g_tnx / g_tpv, 0 = none; IDs start at 1) from a head table keyed by serial (open addressing, ~0 = deleted). An image is
// mapped only from its own serial (map_put at its creation), so the IDs that name an image are its serial's list: redirty_ids, the storage remake and the
// budget's eviction walked every registered ID with a map lookup each (hundreds of thousands, for each image made again in a burst of new textures).
// DM_VK_TREG_CHECK=1: each use also walks every ID and reports a difference.
typedef struct { uint64_t s; int h; } treg_head_t;
static int *g_tnx, *g_tpv; static uint64_t *g_tls; static int g_ntidx;   // next / previous ID with the same serial; the serial an ID is linked under
static treg_head_t *g_th; static size_t g_thcap, g_thused; static int g_tidx_bad;
static int treg_idx_on(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_TREG_INDEX", 1) != 0; return on && !g_tidx_bad; }
static int treg_idx_check(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_TREG_CHECK", 0) != 0; return on; }
static size_t hslot(uint64_t s, size_t cap);
static treg_head_t *th_find(uint64_t s) {
    if (!g_thcap) return NULL;
    for (size_t i = hslot(s, g_thcap);; i = (i + 1) & (g_thcap - 1)) { if (g_th[i].s == s) return &g_th[i]; if (!g_th[i].s) return NULL; }
}
static int th_rehash(void) {
    size_t live = 0; for (size_t i = 0; i < g_thcap; i++) live += g_th[i].s && g_th[i].s != ~0ull;
    size_t cap = 1024; while (cap < (live + 1) * 4) cap *= 2;
    treg_head_t *n = calloc(cap, sizeof *n); if (!n) return 0;
    for (size_t i = 0; i < g_thcap; i++) if (g_th[i].s && g_th[i].s != ~0ull) {
        size_t j = hslot(g_th[i].s, cap); while (n[j].s) j = (j + 1) & (cap - 1); n[j] = g_th[i]; }
    free(g_th); g_th = n; g_thcap = cap; g_thused = live; return 1;
}
static treg_head_t *th_ins(uint64_t s) {
    treg_head_t *e = th_find(s); if (e) return e;
    if ((g_thused + 1) * 2 > g_thcap && !th_rehash()) return NULL;
    size_t i = hslot(s, g_thcap); while (g_th[i].s && g_th[i].s != ~0ull) i = (i + 1) & (g_thcap - 1);
    if (!g_th[i].s) g_thused++;
    g_th[i].s = s; g_th[i].h = 0; return &g_th[i];
}
static int treg_head(uint64_t s) { const treg_head_t *e = s ? th_find(s) : NULL; return e ? e->h : 0; }
// EglantinePS5 (DM_VK_REL_IDS, above tex_release_locked): the IDs of finalized textures that read the null view (rel 2) or show another texture's image
// without a reference to it (rel 3) are listed here. A game may finalize a texture object, make another over the same storage in the same shape and go on
// sampling the first one's ID: its slot shows the image the new texture has (one image a storage and shape, vka_tex_get_). So:
//  - when an image is made for a live texture, the listed IDs registered with that storage and shape are written again (rel 1: write_tex finds the image to
//    share). Not for an image write_tex itself makes for such an ID (t_rel_make): two IDs of one shape would make and drop a zero image in turns;
//  - when an image goes, the IDs that showed it without a reference (rel 3, same storage and shape) are written the null view and wait (rel 2).
// An ID registered anew leaves the list at the next pass. Caller holds g_tmu
// EglantinePS5 (DM_VK_PARK_INDEX, live, default 1; 0: the whole list for each image, as before): the entries are chained by their storage's address, so an image that is
// made or goes looks at the IDs over its own storage only. Every new image walked the whole list, two passes over the registry's entries: a sports game
// has 2,500-3,000 IDs listed when it makes 10,450 images in one frame (runs 390m, run 391w: 326 and 441 ms of "the rest" in the hitch line; an adventure game,
// ~280 listed and 5,646 images: 21 ms). An entry that is out stays as a hole (ID 0) until the list has grown to twice what the last whole pass kept (park_tidy)
typedef struct { int id, next; const uint8_t *mem; } park_ent;   // next: the next entry of its chain, + 1 (0: the last); mem: the ID's storage when it was listed
enum { PARK_H = 4096 };
static park_ent *g_park; static int g_npark, g_parkcap, g_park_tidy = 1024, g_park_holes, g_parkh[PARK_H]; static uint64_t g_park_woken, g_park_nulled; static __thread int t_rel_make;
static __thread int t_rel_id; static uint64_t g_rel_nz[2];   // (DM_VK_REL_IDS_NOZERO, vka_tex_get_) the ID write_tex makes an image for; (under g_tmu) images not made, bytes of their storage
static uint32_t park_h(const uint8_t *mem) { return (uint32_t)(((uint64_t)(uintptr_t)mem >> 4) * 0x9E3779B97F4A7C15ull >> 52); }
static void park_link(int i) { const uint32_t h = park_h(g_park[i].mem); g_park[i].next = g_parkh[h]; g_parkh[h] = i + 1; }
static int park_listed(int id) { return id > 0 && id < g_ntreg && g_treg[id].rel >= 2 && g_treg[id].rel <= 4; }
static void park_tidy(void) {   // the holes, the IDs registered anew and second entries of an ID out, the chains made again
    int k = 0;
    memset(g_parkh, 0, sizeof g_parkh);
    for (int i = 0; i < g_npark; i++) { const int id = g_park[i].id;
        if (!park_listed(id) || g_treg[id].t.mem != g_park[i].mem) continue;   // (one listed again over other storage has an entry of its own)
        g_treg[id].rel |= 0x80; g_park[k++] = g_park[i]; }   // (0x80: kept in this pass, so a second entry of the ID goes)
    g_npark = k; g_park_holes = 0; g_park_tidy = k < 512 ? 1024 : 2 * k;
    for (int i = 0; i < k; i++) { g_treg[g_park[i].id].rel &= 0x7f; park_link(i); }
}
static void park_id(int id, int state) {   // state: 2, 3 or 4
    if (id <= 0 || id >= g_ntreg) return;
    if (g_treg[id].rel >= 2 && g_treg[id].rel <= 4) { g_treg[id].rel = (uint8_t)state; return; }   // (listed already)
    if (g_npark >= g_park_tidy) park_tidy();
    if (g_npark == g_parkcap) { const int c = g_parkcap ? 2 * g_parkcap : 256; park_ent *n2 = realloc(g_park, (size_t)c * sizeof *n2); if (!n2) return; g_park = n2; g_parkcap = c; }   // (not listed: written again as before)
    g_treg[id].rel = (uint8_t)state; g_park[g_npark] = (park_ent){id, 0, g_treg[id].t.mem}; park_link(g_npark++);
}
static void park_pass(const vka_img *im, int gone) {   // gone 0: im was made for a live texture; 1: im goes
    if (!g_npark || !im->mem || (!gone && t_rel_make)) return;
    const uint64_t t0 = nt_t0(); uint64_t looked = 0;
    const int whole = !VKA_ENV("DM_VK_PARK_INDEX", 1);
    if (whole) park_tidy();
    for (int i = whole ? g_npark : g_parkh[park_h(im->mem)]; i; ) {
        park_ent *p = &g_park[i - 1]; const int id = p->id;
        i = whole ? i - 1 : p->next; looked++;
        if (!id || p->mem != im->mem) continue;
        if (!park_listed(id) || g_treg[id].t.mem != p->mem) { p->id = 0; g_park_holes++; continue; }   // (registered anew, or taken below)
        const tex_t *t = &g_treg[id].t; vka_fmt f;
        if ((gone ? g_treg[id].rel != 3 : 0) || !vka_fmt_of(t->d.format, &f) || !same_shape(im, t, &f, 0)) continue;
        dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id);
        if (gone) { g_treg[id].rel = 2; g_park_nulled++; }   // (stays listed: the null view at the next write)
        else { g_treg[id].rel = g_treg[id].rel == 4 ? 0 : 1; g_park_woken++; p->id = 0; g_park_holes++; }   // (4: a live texture's ID, written as any other from now on)
    }
    if (t0) { nt_end(NT_PARK, t0); nt_add(NT_NPARK, looked); }
}
static void treg_link(int id, uint64_t s) {   // caller holds g_tmu; after g_treg[id] changed to serial s (0: none)
    if (g_tidx_bad) return;
    if (id >= g_ntidx) {
        int n = g_ntreg; int *nx = realloc(g_tnx, (size_t)n * sizeof *nx); if (nx) g_tnx = nx; int *pv = realloc(g_tpv, (size_t)n * sizeof *pv); if (pv) g_tpv = pv;
        uint64_t *ls = realloc(g_tls, (size_t)n * sizeof *ls); if (ls) g_tls = ls;
        if (!nx || !pv || !ls) { g_tidx_bad = 1; VRED("texture ID index: out of memory: IDs found by walking them all"); return; }
        memset(g_tnx + g_ntidx, 0, (size_t)(n - g_ntidx) * sizeof *g_tnx); memset(g_tpv + g_ntidx, 0, (size_t)(n - g_ntidx) * sizeof *g_tpv);
        memset(g_tls + g_ntidx, 0, (size_t)(n - g_ntidx) * sizeof *g_tls); g_ntidx = n;
    }
    const uint64_t o = g_tls[id]; if (o == s) return;
    if (o) {   // out of o's list
        const int p = g_tpv[id], n = g_tnx[id];
        if (p) g_tnx[p] = n; else { treg_head_t *h = th_find(o); if (h) { if (n) h->h = n; else { h->s = ~0ull; h->h = 0; } } }
        if (n) g_tpv[n] = p;
        g_tnx[id] = g_tpv[id] = 0; g_tls[id] = 0;
    }
    if (s) {
        treg_head_t *h = th_ins(s); if (!h) { g_tidx_bad = 1; VRED("texture ID index: out of memory: IDs found by walking them all"); return; }
        const int n = h->h; g_tnx[id] = n; g_tpv[id] = 0; if (n) g_tpv[n] = id; h->h = id; g_tls[id] = s;
    }
}
// The image made again from texture level base (caller holds g_tmu): the old image, its memory and views go when the GPU is done with them, and the texture IDs that name it
// are written again at this submission (vka_tex_prepare); then everything is uploaded
static uint64_t g_rebase;
static unsigned ids_walk(const vka_img *im, int mark) {   // every registered ID whose serial maps to im (the old way); mark: dirty them
    unsigned nid = 0;
    for (int id = 1; id < g_ntreg; id++) { if (!g_treg[id].t.serial) continue; smap_ent *e = map_get(g_treg[id].t.serial); if (e && e->im == im) { if (mark) dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id); nid++; } }
    return nid;
}
static unsigned ids_mark(const vka_img *im) {   // the IDs that name im, dirtied (caller holds g_tmu): from the index, or walked
    // (an image shared over its storage by textures of other serials, vka_tex_get_: its serials' references, refs less holds, above one: those serials'
    //  IDs are in their own lists: walked, as before. On the console that is about one image a race)
    if (!treg_idx_on() || !im || (int)im->refs - (int)im->holds > 1) return ids_walk(im, 1);
    unsigned nid = 0; const smap_ent *e = im ? map_get(im->serial) : NULL;
    if (e && e->im == im) for (int id = treg_head(im->serial); id; id = g_tnx[id]) { dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id); nid++; }
    if (treg_idx_check()) { const unsigned w = ids_walk(im, 0); static _Atomic int k;
        if (w != nid && atomic_fetch_add(&k, 1) < 16) VRED("texture ID index: serial %llu: %u IDs from the index, %u walking them all", (unsigned long long)(im ? im->serial : 0), nid, w); }
    return nid;
}
static unsigned redirty_ids(vka_img *im) { return ids_mark(im); }   // the texture IDs registered with im's texture, written again at this submission (caller holds g_tmu)
static int img_rebase(vka_img *im, uint32_t base, VkCommandBuffer cb) {
    tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem; t.pool = (pool_t *)im->vpool;   // (the pool: a sparse residency image again)
    vka_img *n = img_create(&t, &im->f, base);
    if (!n) return 0;
    // Going finer but the address space (which still counts this image's own) did not take it: the image stays as it is, rather than one at a coarser level or dense
    // (and a sparse image is not swapped for a dense one from a finer level: a large memory jump when only the residency image was refused)
    if ((base < im->base && (n->base >= im->base || (im->rs && !n->rs))) || (n->base == im->base && n->levels == im->levels && !!n->rs == !!im->rs)) {
        int floored = base < im->base;
        uint64_t need = n->bneed > im->va ? n->bneed : im->va + 1;   // (a start finer than im->base asks for more than im itself: n's ask may be of a coarser level)
        if (n->dcap) im->dcap = 1;   // (its dense images are capped: sparse_refresh does not make this one again)
        g_img_bytes -= n->bytes; img_destroy(n);
        if (floored) { im->bfloor = im->base; im->bneed = need; }   // (tried again once what the finer level asked for is free)
        return 0;
    }
    vka_img *old = calloc(1, sizeof *old);
    if (!old) { g_img_bytes -= n->bytes; img_destroy(n); return 0; }
    old->img = im->img; old->m = im->m; old->views = im->views; old->rs = im->rs; old->va = im->va; slots_move(im, old);
    old->serial = im->serial; old->w = im->w; old->h = im->h; old->d = im->d; old->ufence = im->ufence; remake_note(im, "a sparse texture's levels");   // (EglantinePS5: DM_VK_IMG_CHECK)
    uint32_t ob = im->base, ol = im->levels; uint64_t obytes = im->bytes;
    g_img_bytes -= im->bytes;
    im->img = n->img; im->m = n->m; im->views = NULL; bviews_drop(im); im->bfused = n->bfused; im->brt = n->brt; im->bmode = n->bmode; im->vepoch++; im->usage = n->usage; im->w = n->w; im->h = n->h; im->levels = n->levels; im->base = n->base; im->bytes = n->bytes;
    im->rs = n->rs; im->va = n->va; im->rs_tw = n->rs_tw; im->rs_th = n->rs_th; im->bfloor = n->bfloor; im->bneed = n->bneed; im->dcap = n->dcap;   // (old's address space, still counted, goes back
                                                                                                                           // at its img_destroy: a finer start is tried again once enough is free)
    tgen_bump(im->uid, 0);   // (EglantinePS5: its views were made again: the memo entries that hold them miss, as at the other image swaps)
    free(n);
    img_after(vka_fence_last() + !vka_worker_on(), old);   // (inline replay: after the submission being recorded, whose fence is not reserved yet)
    vka_img_barrier(cb, im->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    unsigned nid = redirty_ids(im);
    if (g_rebase++ < 32) VLOG("sparse texture serial %llu %ux%u format %#x: levels %u+%u → %u+%u (%.1f → %.1f MiB of image memory, %u texture IDs written again)", (unsigned long long)im->serial, im->d.width, im->d.height,
                              im->d.format, ob, ol, im->base, im->levels, obytes / 1048576.0, im->bytes / 1048576.0, nid);
    return 1;
}
// EglantinePS5 (DM_VK_IMG_PIN with DM_VK_PW_LAZY=1, vka_exec.c vka_rp_sub_begin): vka_tex_prepare no longer starts after the DM_VK_PAR workers recorded every segment
// queued. While they are busy (t_prep_hold, the replay thread's, for its first pass) a step of it that would remake an image in place is put off instead (g_prep_held
// counts them): a sparse rebase (sparse_refresh returns 0 before it changes anything), an upload that would first make a scaled image its own size or give a zero-shared
// one memory of its own (prep_remakes: upload's img_unscale / img_own). The image goes on the CPU-write list (g_redo, prep_defer; it stays there if it was on it), and
// vka_tex_prepare waits for the workers once (vka_par_quiesce, without the table lock or nvn_pool_use) and goes over that list again, then writes the pool slots
static __thread int t_prep_hold; static int g_prep_held;
static int prep_remakes(const vka_img *im) { return t_prep_hold && (im->scaled || im->m.z); }
// A sparse texture whose pages or mappings changed: its finest mapped level moved finer, or two or more levels coarser, → made again; else the changed parts uploaded.
// 0: nothing done, the rebase is put off (t_prep_hold, above)
static int sparse_refresh(vka_img *im, VkCommandBuffer cb) {
    uint32_t vmin, b = sparse_base(im->vpool, im->mem, &im->d, &im->L, &vmin);
    vmin = view_vmin(im, vmin);
    if (im->rs && !im->gpu_owned && b < astc_res_floor(&im->d, &im->f)) b = astc_res_floor(&im->d, &im->f);   // (EglantinePS5: an ASTC residency image's floor)
    if (b < im->bfloor && vks_va_free() < im->bneed) b = im->bfloor;   // (levels left out for the sparse address space; tried again once what the finer level asked for is free: a
                                                                          // rebase counts the old image's address space until it goes, vka_after, and a finer start must fit beside the current image)
    if (im->dcap && !im->rs) { uint32_t bd = dense_floor(&im->d, &im->L, b); if (bd > b) b = bd; }   // (a dense image under DM_VK_SPARSE_DENSE_MB: no rebase to a start the cap moves back)
    // (EglantinePS5: an image whose pages were released after upload is never made again: a new one would read their zeros. A residency image from level 0: tiles bound, never made again)
    const int rebase = im->d.target != NVN_TEXTURE_TARGET_3D && !(im->rs && !im->base) && !im->vdiscarded && (b < im->base || b >= im->base + 2);
    if (rebase && t_prep_hold) { g_prep_held++; return 0; }   // (EglantinePS5, DM_VK_IMG_PIN: after the workers, vka_tex_prepare)
    if (vmin != im->vmin) {   // the views start elsewhere: the texture IDs that name it are written again
        if (g_rebase < 32) VLOG("sparse texture serial %llu %ux%u format %#x: sampled from level %u (was %u)", (unsigned long long)im->serial, im->d.width, im->d.height, im->d.format, vmin, im->vmin);
        im->vmin = vmin; redirty_ids(im);
    }
    // A new image (rebase): its barrier and its whole upload in the upload batch when cb is the replay's (nothing recorded before reads the new image)
    if (rebase) {
        VkCommandBuffer ucb = cb && (cb == vka_rp_cb() || vka_par_cb(cb)) && vka_up_on() ? vka_up_begin() : VK_NULL_HANDLE;
        int made = img_rebase(im, b, ucb ? ucb : cb);
        if (made) upload_sparse(im, ucb ? ucb : cb, 1);
        if (ucb) vka_up_end();
        if (made) return 1;
    }
    upload_sparse(im, cb, 0);
    return 1;
}
