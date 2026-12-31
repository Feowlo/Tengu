// tex_guest.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// The game's memory as the source of texels: where a new image's content comes from, and how storage is read.
// Owns: the storage mode of a texture (ST_*, storage_mode); reads past the write-watched window (g_read, gsrc_pages, g_gd counts);
//   the list of buffer writes the GPU makes into texture storage (g_gw, gw_add) and their copies into images;
//   the simple uploads (upload_fill, upload_tracked, upload_rows_tracked) and the tiles of a residency image.
// Lock: g_tmu. A function that reads storage also needs nvn_pool_use(1), taken BEFORE g_tmu: no pool goes away under the read.
//   The filter for "no write meets this address" (gwf_may) is read without a lock, on purpose.
// Threads: the replay thread and the recording workers; the upload helpers (tex_upload.inc) read storage too, for a caller that waits.
// Entry points: storage_mode, gsrc_pages, mem_any_g, img_pool_dead, vka_tex_gw_* (vka_exec.c, vka_draw.c), vka_tex_gml_take.
// Take care: a page the game has not mapped reads as zeros here; touching it through the window ends the process.

// Where a new image's content comes from (nvn_mtl.m tex_mtl_, tex_from_storage, tex_cpu_content, tex_init_fill, tex_linear). On the original console a texture is its storage: the GPU reads
// what the pool holds, whoever wrote it. The replay keeps images in memory of their own, so content the CPU put into the storage is copied in:
//   ST_TRACK: uploaded now and again whenever the CPU writes its pages (write-protected after each upload, nvn_dirty.c; vka_tex_prepare re-uploads at the next submission):
//     a packaged layout (BNTX assets: the game loads the file into the pool and sets the layout; only compressed formats used to be uploaded, so every uncompressed asset
//     texture, font sheets among them, read zeros: a digging game's menus had their panels but no text), CPU-written ones (WriteTexels, packaged data), linear textures in a
//     pool the CPU can write (Metal makes those on the pool buffer itself: a 2D platform game's glyph cache, rasterized into an R8 linear texture by the CPU), and block-compressed textures
//     whose storage holds data at their first use (the GPU cannot render into them)
//   ST_FILL: uploaded once: what a CPU_NO_ACCESS or CPU_UNCACHED pool, or a range the CPU flushed before the first use, holds (the CPU cannot or did not say it would write it again)
//   ST_ZERO: GPU content (render targets, copy destinations): cleared
// The GPU writing an image (gpu_owned) ends its tracking, as on Metal: its content is the GPU's from then on. DM_VK_TEX_TRACK=0 uploads ST_TRACK textures once (no write protection)
enum { ST_ZERO, ST_FILL, ST_TRACK, ST_SPARSE };
int nvn_flushed(const void *p, uint64_t n);   // hle_nvn.c
static int mem_any(const uint8_t *p, uint64_t n) { uint64_t i = 0, v; for (; i + 8 <= n; i += 8) { memcpy(&v, p + i, 8); if (v) return 1; } for (; i < n; i++) if (p[i]) return 1; return 0; }
static uint64_t g_st_up[4], g_reup;
// EglantinePS5 (DM_VK_GUEST_READ_DIRECT, live; default 2 since pgo-use136, 3 after pgo-use150): the bulk reads of a texture's storage (the scans of a new ASTC texture, the copy of
// its levels into the decode's staging, the deswizzle, the row copies, ReadTexels, the CPU mirror of a texture copy, the NaN scan's hashes) through the
// guest's backing memory instead of the arena (dm_guest_run, nvn_direct_host.c). With the 64-bit fastmem window (EDEN_FASTMEM64=1) the arena shows memory only at a fault, 2 MiB
// or 16 KiB at a time, under the window's lock, which the guest's cores and the upload helpers take too: a racing game's 2P race start spent 65-100 ms of a frame on one or two
// new textures (21 MiB of storage: ~1,365 faults), ~4 ms a MiB where a burst of textures already shown runs at ~1 ms. gsrc_pages: the storage's backing when all of
// [mem, mem + n) is mapped and lies there in one run, else (=3) its page table or mem itself. Storage in several runs: =1 left to the window but for the runs' copies and scans (up_bytes_g, mem_any_g); =2 also copied
// for the deswizzle up to DM_VK_GUEST_READ_COPY_MB; =3 (the default) read through a table of its pages (gsrc_pages: nvn_src_pages; the deswizzle, row copies and hashes read
// there, nothing is copied first: with pgo-use150 a 8188x7292 texture of 81 MiB went to the window, 17,784 faults and 817 ms in the handler in one frame), and pages the guest
// has not mapped read as zeros (g_read; the window refuses them: a read there ends the process, or shows the backing beside a mapped page of the same 16 KiB) where the
// callers had not taken a copy of their content already (unmapped_content). Counted (vka_tex_gd_line: the hitch report): [0], [1] ranges and bytes read through the backing in one
// run, [2], [3] in several runs, [4], [5] left to the window (by reader: g_gd_left), [6], [7] through a page table, or run by run with zeros for unmapped pages (=3)
static _Atomic uint64_t g_gd[8];
enum { GDP_UPLOAD, GDP_ASTC, GDP_SCAN, GDP_ROWS, GDP_READ, GDP_N };   // the readers: upload's deswizzle and row copies, the GPU ASTC level copy, the ASTC scans, a tracked texture's rows, ReadTexels / the copy mirror / diagnostics
static _Atomic uint64_t g_gd_left[GDP_N], g_gd_zero;   // ranges left to the window by reader; pieces (at most 4 KiB) of unmapped pages read as zeros
static int gd_mode(void) { return VKA_ENV("DM_VK_GUEST_READ_DIRECT", 3); }   // (one call site: every reader sees the same value)
static int gd_on(void) { return gd_mode() != 0; }
static void gd_count(int k, uint64_t n) { atomic_fetch_add_explicit(&g_gd[k], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_gd[k + 1], n, memory_order_relaxed); }
static void gd_left(int path, uint64_t n) { gd_count(4, n); atomic_fetch_add_explicit(&g_gd_left[path], 1, memory_order_relaxed); }
// n bytes of guest memory at src into dst through the backing, run by run, a page the guest has not mapped as zeros (as dm_guest_read_mapped, without its lookup of every
// page: dm_guest_run's); anything not the guest's memory copied as it is. Returns the pieces read as zeros
static uint64_t g_read(uint8_t *dst, const uint8_t *src, size_t n) {
    uint64_t z = 0;
    for (size_t o = 0; o < n; ) {
        size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)src + o, n - o, &len);
        if (!len) { memcpy(dst + o, src + o, n - o); break; }
        if (b) memcpy(dst + o, b, len); else { memset(dst + o, 0, len); z++; }
        o += len;
    }
    if (z) atomic_fetch_add_explicit(&g_gd_zero, z, memory_order_relaxed);
    return z;
}
// A copy of guest bytes for a reader that took them in place: g_read with DM_VK_GUEST_READ_DIRECT=3, else as before (the arena)
static void g_copy(void *dst, const uint8_t *src, size_t n) { if (gd_mode() >= 3) g_read(dst, src, n); else memcpy(dst, src, n); }
// The page table of [mem, mem + n) (nvn_src_pages): each 4 KiB page's place in the backing, a page of zeros for one the guest has not mapped. 0: not made (not the guest's
// memory, no memory for the table: 8 bytes a page); free gp->pg after
static const uint8_t k_zero_pg[0x1000] __attribute__((aligned(4096)));
static int gp_make(const uint8_t *mem, uint64_t n, nvn_src_pages *gp) {
    const uint32_t phase = (uint32_t)((uintptr_t)mem & 0xFFF); const size_t np = (size_t)((phase + n + 0xFFF) >> 12);
    const uint8_t **pg = np ? malloc(np * sizeof *pg) : NULL; uint64_t z = 0;
    if (!pg) return 0;
    for (uint64_t o = 0; o < n; ) {
        size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)mem + o, (size_t)(n - o), &len);
        if (!len) { free(pg); return 0; }
        // (a run starts at mem or at a page's start and ends at a page's end or at mem + n; its pages follow each other in the backing; an unmapped one is one page)
        const size_t i0 = (size_t)((phase + o) >> 12), i1 = (size_t)((phase + o + len - 1) >> 12);
        const uint8_t *const at = b ? b - ((phase + o) & 0xFFF) : NULL;
        for (size_t i = i0; i <= i1; i++) pg[i] = at ? at + ((i - i0) << 12) : k_zero_pg;
        z += !b;
        o += len;
    }
    if (z) atomic_fetch_add_explicit(&g_gd_zero, z, memory_order_relaxed);
    *gp = (nvn_src_pages){pg, np, phase, mem};
    return 1;
}
// How a reader takes [mem, mem + n) of guest storage: *src is where it reads in place (the backing for one run, else mem); with DM_VK_GUEST_READ_DIRECT=3 storage in
// several runs or with pages not mapped comes back as gp's page table (free gp->pg after), else NULL (read at *src; counted under path when that is the window)
static const nvn_src_pages *gsrc_pages(const uint8_t *mem, uint64_t n, int path, const uint8_t **src, nvn_src_pages *gp) {
    *src = mem;
    if (!mem || !n || !gd_on()) return NULL;
    size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)mem, (size_t)n, &len);
    if (!len) return NULL;   // (not the guest's memory: a copy, a host segment, a virtual pool's range)
    if (b && len == n) { gd_count(0, n); *src = b; return NULL; }
    if (gd_mode() >= 3 && gp_make(mem, n, gp)) { gd_count(6, n); return gp; }
    gd_left(path, n);
    return NULL;
}
// nvn_deswizzle from storage at src, or through gp's page table
static int deswz(const nvn_texdesc *d, unsigned lv, unsigned ly, const uint8_t *src, const nvn_src_pages *gp, void *dst, size_t pitch) {
    return gp ? nvn_deswizzle_rows_pages(d, lv, ly, gp, dst, pitch, 0, UINT32_MAX) : nvn_deswizzle(d, lv, ly, src, dst, pitch);
}
static int mem_any_g(const uint8_t *mem, uint64_t n) {   // mem_any of guest storage, run by run through the backing (not counted: it stops at the first byte set)
    if (!mem || !gd_on()) return mem_any(mem, n);
    for (uint64_t o = 0; o < n; ) {
        size_t len = 0; const uint8_t *b = dm_guest_run((uintptr_t)mem + o, (size_t)(n - o), &len);
        if (!b && (!len || gd_mode() < 3)) return mem_any(mem + o, n - o);
        if (b && mem_any(b, len)) return 1;   // (=3: a page unmapped meanwhile reads as zeros, as mem_any_mapped takes it)
        o += len;
    }
    return 0;
}
void vka_tex_gd_line(char *o, size_t n) {   // (vka_perf.c: the hitch report; empty while nothing was counted)
    uint64_t c[8], l[GDP_N]; for (int i = 0; i < 8; i++) c[i] = atomic_load_explicit(&g_gd[i], memory_order_relaxed);
    for (int i = 0; i < GDP_N; i++) l[i] = atomic_load_explicit(&g_gd_left[i], memory_order_relaxed);
    o[0] = 0;
    if (c[0] | c[2] | c[4] | c[6]) snprintf(o, n, "guest reads past the window (DM_VK_GUEST_READ_DIRECT), so far: %llu in one run (%.1f MiB), %llu in several (%.1f MiB), %llu through a page table (%.1f MiB; "
                                     "%llu unmapped pieces read as zeros), %llu left to the window (%.1f MiB: upload %llu, ASTC copy %llu, scan %llu, rows %llu, read %llu)",
                                     (unsigned long long)c[0], c[1] / 1048576.0, (unsigned long long)c[2], c[3] / 1048576.0, (unsigned long long)c[6], c[7] / 1048576.0,
                                     (unsigned long long)atomic_load_explicit(&g_gd_zero, memory_order_relaxed), (unsigned long long)c[4], c[5] / 1048576.0,
                                     (unsigned long long)l[GDP_UPLOAD], (unsigned long long)l[GDP_ASTC], (unsigned long long)l[GDP_SCAN], (unsigned long long)l[GDP_ROWS],
                                     (unsigned long long)l[GDP_READ]);
}
// Time and bytes of uploads from guest memory (deswizzle / row copy into scratch and the copy commands), on the replay thread: the [longframe] line's "texture uploads ... MB / ms"
// (hle_nvn.c mtl_upload_ns_take, mtl_upload_bytes; stubs that said 0 until 2026-11-03)
static _Atomic uint64_t g_up_ns, g_up_bytes;
uint64_t mtl_upload_bytes(void) { return atomic_load(&g_up_bytes); }
// EglantinePS5: uploads by path, cumulative (0 ASTC on the GPU, 1 sparse pool, 2 ASTC on the CPU, 3 the others): time, bytes, count (the slow-submission log)
static _Atomic uint64_t g_upk_ns[4], g_upk_b[4], g_upk_n[4];
void vka_upload_kinds(uint64_t ns[4], uint64_t b[4], uint64_t n[4]) { for (int i = 0; i < 4; i++) { ns[i] = atomic_load(&g_upk_ns[i]); b[i] = atomic_load(&g_upk_b[i]); n[i] = atomic_load(&g_upk_n[i]); } }
// mem_any over guest storage: pages the guest has not mapped are skipped (inaccessible; they read as zeros: unmapped_content)
static int mem_any_mapped(const uint8_t *c, const tex_t *t) {
    if (c != t->mem || !dm_guest_unmapped((uintptr_t)c, t->L.size)) return c == t->mem ? mem_any_g(c, t->L.size) : mem_any(c, t->L.size);   // (EglantinePS5: mem_any_g)
    for (uintptr_t p = (uintptr_t)c, e = p + t->L.size; p < e; ) {
        uintptr_t q = (p & ~(uintptr_t)0xFFF) + 0x1000; if (q > e) q = e;
        uint8_t pg[0x1000];   // copied, not read in place: the guest may unmap the page after the check (dm_guest_read_mapped)
        if (!dm_guest_unmapped(p, 1) && (dm_guest_read_mapped(pg, p, q - p), mem_any(pg, q - p))) return 1;
        p = q;
    }
    return 0;
}
// Second-generation (NVN2) memory is coherent: the driver's FlushMappedRange / FlushTexels are bare returns, so the GPU reads what the CPU stored, flushed or not. A texture whose first
// use is a sample (a texture ID written into the sampled table: write_tex / id_view, g_first_sampled) that the GPU has not written holds what its storage holds, whatever its
// format. So on NVN2 an uncompressed texture in a pool the CPU can write is taken from its storage (tracked: re-uploaded when the CPU writes its pages, flushed or uncached pools
// too) when its first use is a sample, unless an image the GPU drew into already lies over the same storage (a render target sampled through another texture object keeps the GPU's
// content; one drawn only later is not seen here, and its draw ends the tracking: gpu_owned). Storage still all zero is tracked too: a later texture object of the same shape over a
// reused slot shares this image (same_shape) and never has a first use of its own, so the CPU's later fill must reach it through the tracking. The sampled table's descriptors are
// written for every dirty registered ID at each submission (vka_tex_prepare → write_tex), so a render target registered for sampling counts as sampled first when its draw comes later:
// its stale storage is uploaded (what the original console shows too) until its first draw makes it GPU content.
// A racing game stores its terrain tiles (260x260 R16 height, RG8 material, RGBA8 and R11G11B10F colour, 68x68 RGBA16; MINIMAL_LAYOUT, one CPU_CACHED | GPU_CACHED pool,
// flags 0x24) into reused slots before nvnTextureInitialize and never flushes them: as zero images its ground beside the roads came out flat and untextured. A texture first used
// as an attachment, a copy destination or a shader image stays GPU content. The rule and the finding follow kartnative (pahorema/kartnative, MIT: "[second generation]: uncompressed storage
// the CPU wrote before a texture's first sample", nvn_mtl.m tex_cpu_content). DM_VK_STORAGE_FIRST_USE=0 turns it off (to measure it)
static _Thread_local int g_first_sampled;
static int img_pool_dead(vka_img *im);
static int gpu_image_over(const uint8_t *mem) {   // caller holds g_tmu; images of finalized pools do not count (a new pool may lie at the same address)
    for (int i = memidx_first((uintptr_t)mem); i < g_nidx && g_idx[i].lo == (uintptr_t)mem; i++) if (g_idx[i].im->gpu_owned && !img_pool_dead(g_idx[i].im)) return 1;
    return 0;
}
static int nvn2_sampled_content(const tex_t *t, const vka_fmt *f, unsigned pf, int sampled) {
    static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_STORAGE_FIRST_USE", 1) != 0 && vka_nvn2();   // (vka_nvn2: captures too)
    const nvn_texdesc *d = &t->d;
    if (!on || !sampled || !t->pool || t->has_layout || compressed(f) || f->kind >= 3) return 0;
    if (pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) return 0;
    if (d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE)) return 0;
    return !gpu_image_over(t->mem);
}
static uint64_t g_nvn2_first[2];   // textures taken from their storage at a first sample (nvn2_sampled_content): [0] with data, [1] storage all zero (tracked from zeros)
static int storage_mode(const tex_t *t, const uint8_t *c, const vka_fmt *f, int cpuw, int sampled) {   // c: the storage's content as the GPU will see it (t->mem or gw_content's copy)
    const nvn_texdesc *d = &t->d;
    if (!t->mem || d->samples > 1 || f->kind >= 3 || d->target == NVN_TEXTURE_TARGET_BUFFER) return ST_ZERO;
    // A sparse virtual pool's texture (nvn_mtl.m tex_from_storage): a sampled one holds what the CPU wrote into the physical pages mapped behind it (streamed textures), read
    // through the page table and uploaded again when its mappings or those pages change (ST_SPARSE); render targets and images are GPU content. Its address is reserved, inaccessible
    // memory where nothing is mapped (no host alias on Android), so mem_any and the other checks below must not read it
    int sp = 0; unsigned pf = 0; if (t->pool && !nvn_pool_live(t->pool, &pf, &sp)) return ST_ZERO;   // a finalized pool: its memory may be unmapped (treg_dead)
    if (sp) return sparse_sampled(t, f) ? ST_SPARSE : ST_ZERO;
    int linear = (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) != 0, comp = compressed(f);
    int want = ST_ZERO;
    if (cpuw || t->has_layout) want = ST_TRACK;
    // EglantinePS5 (EDEN_NVN_NATIVE_TRACK, default 1; 0: by the rules below, as before): a texture over a second-generation native image (nvnMemoryPoolBuilderSetNativeHandleNVX) holds
    // what the system writes there, a new picture each time, whatever its first use and also when it is still empty then. A tactics game copies each picture of its
    // movies out of such a texture (nx2:gsv's four decoder images, 2560x1440 RGBA8): its first use is a copy, not a sample, in a CPU_UNCACHED pool, so it was uploaded once
    // (ST_FILL) and never again. The movies start black: its four textures stayed black to the end (run fe382: 60 MiB of new images, no write to them seen in 110 s)
    else if ((pf & POOL_NATIVE) && !comp && VKA_ENV("EDEN_NVN_NATIVE_TRACK", 1)) want = ST_TRACK;
    else if (linear && t->pool) want = ST_TRACK;
    else if (comp && !(d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_SPARSE)) && mem_any_mapped(c, t)) want = ST_TRACK;
    else if (nvn2_sampled_content(t, f, pf, sampled)) {
        int any = mem_any_mapped(c, t); uint64_t k = g_nvn2_first[!any]++; want = ST_TRACK;
        if (any && k < 4) VLOG("texture serial %llu %ux%ux%u format %#x pool flags %#x: written by the CPU before its first use, a sample (NVN2): uploaded from its storage, re-uploaded when it changes (%llu so far, %llu more with empty storage)",
                               (unsigned long long)t->serial, d->width, d->height, d->depth, d->format, pf, (unsigned long long)k + 1, (unsigned long long)g_nvn2_first[1]);
    }
    else if (!(d->flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE) && t->pool && ((pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED)) || nvn_flushed(t->mem, t->L.size))
             && mem_any_mapped(c, t)) want = ST_FILL;
    if (want == ST_ZERO && vka_upload_claim && vka_upload_claim(t)) want = ST_FILL;
    // No later CPU writes to follow: a pool the CPU cannot access, a virtual pool (its pages are not the storage's), storage outside every tracked pool, or tracking off
    int trk = VKA_ENV("DM_VK_TEX_TRACK", 1) != 0;   // live: textures made from now on
    // (EglantinePS5: the system's writes into a POOL_NATIVE pool are reported whether or not the game's CPU may write there: nvn_direct_cpu_written)
    if (want == ST_TRACK && (!trk || (pf & ((pf & POOL_NATIVE ? 0 : NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) || !nvn_dirty_span(t->mem, t->L.size))) want = ST_FILL;
    // Diagnostic DM_VK_ZEROLOG=<n>: the first n textures made as zero images whose storage holds data (virtual pools left out: their range may be reserved, inaccessible memory) (what they are, and whether their first use was a sample)
    { int zl = VKA_ENV("DM_VK_ZEROLOG", 0); static _Atomic int nz;
      if (zl > 0 && want == ST_ZERO && !(pf & NVN_MEMORY_POOL_FLAGS_VIRTUAL) && atomic_load(&nz) < zl && mem_any_mapped(c, t) && atomic_fetch_add(&nz, 1) < zl)
          VLOG("zero image over data: serial %llu %ux%ux%u levels %u format %#x target %d flags %#x pool flags %#x layout %d sampled %d cpuw %d gpu over %d",
               (unsigned long long)t->serial, d->width, d->height, d->depth, d->levels, d->format, d->target, d->flags, pf, t->has_layout, sampled, cpuw, gpu_image_over(t->mem)); }
    return want;
}
static uint64_t mem_hash_from(uint64_t h, const uint8_t *p, uint64_t n) { uint64_t v; uint64_t i = 0; for (; i + 8 <= n; i += 8) { memcpy(&v, p + i, 8); h = (h ^ v) * 1099511628211ull; } for (; i < n; i++) h = (h ^ p[i]) * 1099511628211ull; return h; }
static uint64_t mem_hash(const uint8_t *p, uint64_t n) { return mem_hash_from(1469598103934665603ull, p, n); }
// EglantinePS5 (DM_VK_GUEST_READ_DIRECT=3): mem_hash of guest storage through its backing, 4 KiB at a time (a multiple of 8: the same words in the same order, the same value)
static uint64_t mem_hash_g(const uint8_t *p, uint64_t n) {
    if (!p || gd_mode() < 3) return mem_hash(p, n);
    uint8_t b[4096]; uint64_t h = 1469598103934665603ull;
    for (uint64_t o = 0; o < n; o += sizeof b) { const size_t k = n - o < sizeof b ? (size_t)(n - o) : sizeof b; g_read(b, p + o, k); h = mem_hash_from(h, b, k); }
    return h;
}
// GPU writes into guest memory. On the original console a texture is its storage, so a copy, fill or inline update into that memory (or a shader's store into a storage buffer over it)
// changes what the texture reads from then on, in GPU order. Here a texture is an image of its own, which the CPU uploads from the storage when the replay records its first use
// (or again after a CPU write the dirty tracker saw). A GPU write is not a CPU write: it does not fault, and the CPU sees its bytes only when the submission holding it completes.
// A digging game streams textures that way (a buffer copy into the pool, then the first draw with the texture, in the same submission): the image got the bytes the storage held
// before the copy (an earlier texture's or zeros; ASTC blocks of another block size or all zero decode to NaN on the Adreno 840, so its lamps, rocks and signs rendered as black
// cores with white bloom), and kept them, since no fault ever came. So each GPU write is kept here, in recording order (seq), with its submission's fence:
//   - an upload reads the storage as the GPU will see it at that point: the copies, fills and inline updates not yet done are applied over a copy of the storage (gw_content);
//   - once a write's fence is done, the images over its range whose upload did not include it (gw_seen) are uploaded again (vka_tex_prepare): writes whose bytes the host cannot
//     know at recording (shader stores, texture → buffer copies), and images first used before the write
// Images whose content is the GPU's (gpu_owned: render targets, copy destinations) keep it, as for CPU writes
enum { GW_COPY, GW_FILL, GW_UPDATE, GW_OPAQUE };
typedef struct { uint64_t lo, hi, src, seq, fence; uint32_t kind, value; uint8_t *data; uint64_t hl, hh; } gw_t;   // hl, hh: (EglantinePS5) lo and hi as host pointers, of an update or a fill (gwf_mod)
static gw_t *g_gw; static int g_ngw, g_gwcap; static uint64_t g_gwseq = 1, g_gw_redo, g_gw_over, g_gw_late;
static _Atomic uint64_t g_gw_gen;   // (EglantinePS5: vka_tex_gw_gen)
static _Atomic int g_gw_data;       // (EglantinePS5: the inline updates and fills kept in g_gw, vka_tex_gw_data)
// EglantinePS5 (DM_VK_GW_FILTER, read once, default 1; 0: every read looks through the list, as before): where the updates and fills kept in g_gw lie, so that a read of
// a uniform buffer none of them touches (vka_tex_gw_patch) is answered without g_tmu and without the list. Each of a draw's texture handles is two reads (the texture, the
// sampler), and each looked at every write kept: a party game updates ~55-120 uniform buffers a frame and takes its materials' textures from uniform buffers, so a
// lit draw cost the replay thread ~15 us where the others cost 4, and the shots over the whole board took 29-45 ms a frame (build 378, 511-518 and 537-542 s: 57 and 35%).
// A count for each 256 bytes of host memory (by its low address bits: another place 4 MiB away may share it, and the list then answers); a write of more than GWF_MAX of
// them is only counted in g_gwf_big, and while one is kept every read looks. Counted under g_tmu with the list, before g_gw_data goes up, so whoever sees the write sees both
enum { GWF_SHIFT = 8, GWF_N = 1 << 14, GWF_MAX = 1024 };
static _Atomic uint32_t g_gwf[GWF_N]; static _Atomic int g_gwf_big;
static uint64_t g_gwl_reads, g_gwl_looked, g_gwl_hits;   // (under g_tmu) reads that went through the list, the writes they looked at, those a write met
static int gwf_on(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_GW_FILTER", 1) != 0; return on; }
static void gwf_mod(const gw_t *w, int add) {   // caller holds g_tmu; w: an update or a fill entering (1) or leaving (0) the list
    const uint64_t a = w->hl >> GWF_SHIFT, b = (w->hh - 1) >> GWF_SHIFT;
    if (b - a >= GWF_MAX) { atomic_fetch_add_explicit(&g_gwf_big, add ? 1 : -1, memory_order_release); return; }
    for (uint64_t g = a; g <= b; g++) atomic_fetch_add_explicit(&g_gwf[g & (GWF_N - 1)], add ? 1u : ~0u, memory_order_release);
}
static int gwf_may(uint64_t a, uint64_t b) {   // may a kept update or fill meet [a, b) (host pointers)? 0: none does
    if (atomic_load_explicit(&g_gwf_big, memory_order_acquire) || b - a > 4096) return 1;
    for (uint64_t g = a >> GWF_SHIFT; g <= (b - 1) >> GWF_SHIFT; g++) if (atomic_load_explicit(&g_gwf[g & (GWF_N - 1)], memory_order_acquire)) return 1;
    return 0;
}
static void gw_add(int kind, uint64_t dst, uint64_t n, uint64_t src, uint32_t value, const void *data) {
    if (!n) return;
    atomic_fetch_add_explicit(&g_gw_gen, 1, memory_order_release);
    TMU_LOCK();
    if (g_ngw == g_gwcap) { g_gwcap = g_gwcap ? 2 * g_gwcap : 256; g_gw = realloc(g_gw, (size_t)g_gwcap * sizeof *g_gw); }
    if (kind == GW_OPAQUE)   // the same range again in this submission (a storage buffer bound by draw after draw): one entry, at the newest place
        for (int i = g_ngw - 1; i >= 0 && i >= g_ngw - 16 && !g_gw[i].fence; i--) if (g_gw[i].kind == GW_OPAQUE && g_gw[i].lo == dst && g_gw[i].hi == dst + n) {
            gw_t w = g_gw[i]; memmove(&g_gw[i], &g_gw[i + 1], (size_t)(g_ngw - 1 - i) * sizeof *g_gw); w.seq = g_gwseq++; g_gw[g_ngw - 1] = w; pthread_mutex_unlock(&g_tmu); return; }
    uint8_t *cp = NULL; if (kind == GW_UPDATE && (cp = malloc(n))) memcpy(cp, data, n); else if (kind == GW_UPDATE) kind = GW_OPAQUE;
    const uint64_t hl = nvn_direct_host_of(dst);
    g_gw[g_ngw++] = (gw_t){dst, dst + n, src, g_gwseq++, 0, (uint32_t)kind, value, cp, hl, hl + n};
    if (kind == GW_UPDATE || kind == GW_FILL) gwf_mod(&g_gw[g_ngw - 1], 1), atomic_fetch_add_explicit(&g_gw_data, 1, memory_order_release);
    pthread_mutex_unlock(&g_tmu);
}
// EglantinePS5 (DM_VK_GW_UBO, read once, default 1; 0: as before): what a draw's descriptor walk reads from a uniform buffer (the address of a storage buffer, a texture
// handle) is read as the GPU will see it, with the inline updates and fills recorded before the draw and not yet done. nvnCommandBufferUpdateUniformBuffer's bytes
// reach guest memory only when the GPU runs the copy, and the walk read the memory as it was. An older sports game gives each of its culling draws (a geometry shader
// that appends the surviving triangles' indices to an indirect draw's record) the record's address that way: every draw of a frame read the address the frame before
// had left, all wrote into one record (612 indices into one made for 6), the indices ran over the next records' arguments, and an indexed indirect draw of 27 million
// indices by 27 million instances stopped the PS5's GPU (library run 2026-12-21; the hang's notes of run sp-gsdump). While only one such draw a frame was made, the
// address left over was the right one.
int vka_tex_gw_data(void) {
    static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_GW_UBO", 1) != 0;
    return on && atomic_load_explicit(&g_gw_data, memory_order_acquire) > 0;
}
int vka_tex_gw_patch(uint64_t addr, void *out, size_t n, uint64_t done) {
    const uint64_t a = nvn_direct_host_of(addr), b = a + n; int hit = 0; static uint64_t nhit;
    if (!n || (gwf_on() && !gwf_may(a, b))) return 0;   // (EglantinePS5, DM_VK_GW_FILTER)
    TMU_LOCK();
    g_gwl_reads++; g_gwl_looked += (uint64_t)g_ngw;
    for (int i = 0; i < g_ngw; i++) {
        const gw_t *w = &g_gw[i];
        if ((w->kind != GW_UPDATE && w->kind != GW_FILL) || (w->fence && w->fence <= done)) continue;
        const uint64_t wl = w->hl, wh = w->hh;   // (the write's address may be the game's own, as the read's: both as host pointers)
        if (wh <= a || wl >= b) continue;
        const uint64_t lo = wl > a ? wl : a, hi = wh < b ? wh : b;
        if (w->kind == GW_FILL) { for (uint64_t k = lo; k < hi; k++) { const uint32_t v = w->value; ((uint8_t *)out)[k - a] = ((const uint8_t *)&v)[(k - wl) & 3]; } }
        else memcpy((uint8_t *)out + (lo - a), w->data + (lo - wl), hi - lo);
        hit = 1;
    }
    g_gwl_hits += (uint64_t)hit;
    if (hit && (++nhit <= 4 || !(nhit & (nhit - 1))))
        VLOG("descriptor reads of uniform data that took an inline update or fill the GPU had not done yet (DM_VK_GW_UBO): %llu (the last %zu bytes at %#llx)", (unsigned long long)nhit, n, (unsigned long long)addr);
    pthread_mutex_unlock(&g_tmu);
    return hit;
}
void vka_tex_gw_copy(uint64_t src, uint64_t dst, uint64_t n) { gw_add(GW_COPY, dst, n, src, 0, NULL); }
void vka_tex_gw_fill(uint64_t dst, uint64_t n, uint32_t value) { gw_add(GW_FILL, dst, n, 0, value, NULL); }
void vka_tex_gw_update(uint64_t dst, uint64_t n, const void *data) { gw_add(GW_UPDATE, dst, n, 0, 0, data); }
void vka_tex_gw_opaque(uint64_t dst, uint64_t n) { gw_add(GW_OPAQUE, dst, n, 0, 0, NULL); }
uint64_t vka_tex_gw_gen(void) { return atomic_load_explicit(&g_gw_gen, memory_order_acquire); }
// Stores through raw global memory (an address the shader loaded: dmsh_abi.h DMSH_GMEM_LOG_*) land where only the GPU knows: each draw or dispatch with such stores gets a write
// log of its own, read once its submission is done; its pages become writes of unknown bytes, done (the images over them are uploaded again)
enum { GML_N = 256, GML_BYTES = (1 + (1 << DMSH_GMEM_LOG_LOG2)) * 4 };
static struct { vka_span s; uint64_t fence; int used; } g_gml[GML_N]; static int g_gml_init; static uint64_t g_gml_pages, g_gml_full, g_gml_none;
int vka_tex_gml_take(VkDescriptorBufferInfo *bi) {   // 0 = no log free (the caller binds an unread one)
    atomic_fetch_add_explicit(&g_gw_gen, 1, memory_order_release);   // (EglantinePS5: stores to pages not known until it is read: vka_tex_gw_pending)
    TMU_LOCK();
    if (!g_gml_init) { g_gml_init = 1; for (int i = 0; i < GML_N; i++) if (!vka_static(GML_BYTES, V.sb_align, &g_gml[i].s)) break; }
    for (int i = 0; i < GML_N; i++) if (!g_gml[i].used && g_gml[i].s.ptr) {
        g_gml[i].used = 1; g_gml[i].fence = 0; memset(g_gml[i].s.ptr, 0, GML_BYTES);
        *bi = (VkDescriptorBufferInfo){g_gml[i].s.buf, g_gml[i].s.off, GML_BYTES}; pthread_mutex_unlock(&g_tmu); return 1; }
    g_gml_none++; pthread_mutex_unlock(&g_tmu);
    VRED_ONCE("more than %d raw global memory write logs in flight: stores of later draws are not followed into textures", GML_N);
    return 0;
}
static void gml_poll(void) {   // caller holds g_tmu
    uint64_t done = vka_done();
    for (int i = 0; i < GML_N; i++) {
        if (!g_gml[i].used || !g_gml[i].fence || g_gml[i].fence > done) continue;
        const uint32_t *w = (const uint32_t *)g_gml[i].s.ptr; g_gml_full += w[0] != 0;
        if (w[0]) VRED_ONCE("a raw global memory write log ran out of slots: some stores are not followed into textures");
        for (int k = 1; k <= 1 << DMSH_GMEM_LOG_LOG2; k++) if (w[k]) {
            if (g_ngw == g_gwcap) { g_gwcap = g_gwcap ? 2 * g_gwcap : 256; g_gw = realloc(g_gw, (size_t)g_gwcap * sizeof *g_gw); }
            uint64_t a = nvn_direct_host_of((uint64_t)w[k] << 12); g_gw[g_ngw++] = (gw_t){a, a + 4096, 0, g_gwseq++, g_gml[i].fence, GW_OPAQUE, 0, NULL, a, a + 4096}; g_gml_pages++;
        }
        g_gml[i].used = 0;
    }
}
// EglantinePS5 (DM_VK_SSBO_DL, vka_draw.c): may the GPU's view of [lo, hi) differ from the CPU's when the GPU reads it next? 1 when a GPU write kept here overlaps it
// and is not done (recorded in the submission being recorded, or in one whose fence has not passed), or when a raw global memory write log is in flight (its pages are known
// only once it is read). 0: the CPU's bytes now are the ones the GPU would read, unless a write the replay does not keep here comes before (none known)
int vka_tex_gw_pending(uint64_t lo, uint64_t hi) {
    TMU_LOCK();
    const uint64_t done = vka_done(); int p = 0;
    for (int i = g_ngw - 1; i >= 0 && !p; i--) { const gw_t *w = &g_gw[i]; if ((!w->fence || w->fence > done) && w->lo < hi && w->hi > lo) p = 1; }
    for (int i = 0; i < GML_N && !p; i++) if (g_gml[i].used && (!g_gml[i].fence || g_gml[i].fence > done)) p = 1;
    pthread_mutex_unlock(&g_tmu);
    return p;
}
// DM_VK_NANSCAN storage watch: the first 64 bytes of every tracked texture's storage, checked at each submission; a change the dirty tracker did not see (no CPU fault) is logged
// with the compute shaders the submissions since its upload dispatched (a GPU writer)
enum { WD_N = 4096 }; static struct { uint64_t fence, key; } g_wd[WD_N]; static uint64_t g_nwd;
void vka_tex_watch_dispatch(uint64_t key) {
    uint64_t f = vka_fence_last() + 1;
    for (uint64_t i = g_nwd > 64 ? g_nwd - 64 : 0; i < g_nwd; i++) if (g_wd[i % WD_N].fence == f && g_wd[i % WD_N].key == key) return;
    g_wd[g_nwd % WD_N].fence = f; g_wd[g_nwd % WD_N].key = key; g_nwd++;
}
uint64_t vka_frame(void);
// The GPU's view of the same bytes: copied out of the pool's buffer in this submission, compared with what the CPU reads once it is done
typedef struct { vka_span s; const uint8_t *mem; uint64_t serial; } gv_t;
static void gview_report(void *arg) {
    if (vka_stopping()) return;
    gv_t *g = arg; char a[40], b[40]; for (int j = 0; j < 16; j++) { snprintf(a + 2 * j, 3, "%02x", g->s.ptr[j]); snprintf(b + 2 * j, 3, "%02x", g->mem[j]); }
    char sd[400]; void vka_mem_describe(uint64_t, char *, size_t); vka_mem_describe((uint64_t)(uintptr_t)g->mem, sd, sizeof sd);
    char mp_[200] = ""; { FILE *f = fopen("/proc/self/maps", "re"); char ln[512]; uintptr_t ad = (uintptr_t)g->mem;
        while (f && fgets(ln, sizeof ln, f)) { unsigned long lo, hi; if (sscanf(ln, "%lx-%lx", &lo, &hi) == 2 && ad >= lo && ad < hi) { ln[strcspn(ln, "\n")] = 0; snprintf(mp_, sizeof mp_, "%.120s", ln); break; } } if (f) fclose(f); }
    VLOG("NaN scan: watch: serial %llu at %p: the GPU reads %s, the CPU reads %s (%s); %s; maps %s", (unsigned long long)g->serial, (const void *)g->mem, a, b, memcmp(g->s.ptr, g->mem, 256) ? "DIFFERENT memory" : "the same", sd, mp_);
}
static void gview(VkCommandBuffer cb, const vka_img *im) {
    static gv_t g[16]; static int n; if (n >= 16 || !cb) return;
    VkBuffer b; VkDeviceSize o; if (!vka_addr((uint64_t)(uintptr_t)im->mem, 256, &b, &o, NULL)) return;
    gv_t *x = &g[n]; if (!vka_static(256, 16, &x->s)) return; n++;
    x->mem = im->mem; x->serial = im->serial;
    vka_barrier(cb); VkBufferCopy c = {o, x->s.off, 256}; vk.vkCmdCopyBuffer(cb, b, x->s.buf, 1, &c); vka_barrier(cb);
    vka_after(vka_fence_last() + 1, gview_report, x);
}
// DM_VK_NANSCAN: placed memory against mprotect, once. Six 4 KB pages of a placed pool: each written by the CPU, some protected read-only and back as the dirty tracker
// does, then copied by the GPU into a buffer; when the submission is done the GPU's bytes are compared with what the CPU reads
static uint8_t *g_pt; static vka_span g_pt_out;
static void ptest_report(void *arg) {
    (void)arg; static const char *what[6] = {"written, untouched", "written, then read-only, then read-write", "written, then read-only (still read-only)", "read-only then read-write, then written",
                                             "written, read-only, read-write, written again", "written, read-only and back 64 times"};
    for (int p = 0; p < 6; p++) { const uint8_t *c = g_pt + 4096 * p, *g = g_pt_out.ptr + 4096 * p; int d = 0; for (int i = 0; i < 4096; i++) d += c[i] != g[i];
        VLOG("NaN scan: placed memory test: page %d (%s): %d of 4096 bytes differ between the CPU (%02x%02x%02x%02x) and the GPU (%02x%02x%02x%02x)", p, what[p], d, c[0], c[1], c[2], c[3], g[0], g[1], g[2], g[3]); }
}
static void ptest(VkCommandBuffer cb) {
    static int done; if (done || !cb) return; done = 1;
    uint8_t *m = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (m == MAP_FAILED) return;
    memset(m, 0x11, 1 << 16);
    mtl_pool_add(m, 1 << 16);
    VkBuffer b; VkDeviceSize o; if (!vka_addr((uint64_t)(uintptr_t)m, 6 * 4096, &b, &o, NULL) || !vka_static(6 * 4096, 16, &g_pt_out)) { VLOG("NaN scan: placed memory test: not placed"); return; }
    g_pt = m; uint8_t *P[6]; for (int i = 0; i < 6; i++) P[i] = m + 4096 * i;
    memset(P[0], 0xa0, 4096);
    memset(P[1], 0xa1, 4096); mprotect(P[1], 4096, PROT_READ); mprotect(P[1], 4096, PROT_READ | PROT_WRITE);
    memset(P[2], 0xa2, 4096); mprotect(P[2], 4096, PROT_READ);
    mprotect(P[3], 4096, PROT_READ); mprotect(P[3], 4096, PROT_READ | PROT_WRITE); memset(P[3], 0xa3, 4096);
    memset(P[4], 0x44, 4096); mprotect(P[4], 4096, PROT_READ); mprotect(P[4], 4096, PROT_READ | PROT_WRITE); memset(P[4], 0xa4, 4096);
    memset(P[5], 0xa5, 4096); for (int k = 0; k < 64; k++) { mprotect(P[5], 4096, PROT_READ); mprotect(P[5], 4096, PROT_READ | PROT_WRITE); }
    vka_barrier(cb); VkBufferCopy c = {o, g_pt_out.off, 6 * 4096}; vk.vkCmdCopyBuffer(cb, b, g_pt_out.buf, 1, &c); vka_barrier(cb);
    vka_after(vka_fence_last() + 1, ptest_report, NULL);
}
// An image whose texture's pool was finalized since the image was made (or is another pool now): the game may have unmapped its storage, so it is not read again (re-uploads,
// scans); the image keeps its content. Caller holds g_tmu and nvn_pool_use from this check until it is done reading the storage. Cheap: the table is looked up only when a
// pool was finalized since the image's last check
static int img_pool_dead(vka_img *im) {
    if (im->pdead) return 1;
    if (!im->pool || !im->pgen) return 0;
    uint64_t f = nvn_pool_fin(); if (f == im->pfin) return 0;
    im->pfin = f;
    if (nvn_pool_live(im->pool, NULL, NULL) == im->pgen) return 0;
    im->pdead = 1; im->track = 0;   // (vtrack stays: view_of's level cut follows it; every loop that refreshes checks pdead first)
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOG("texture serial %llu (storage %p): its pool %p was finalized: its image keeps its content, its storage is not read again", (unsigned long long)im->serial, (void *)im->mem, im->pool);
    return 1;
}
static void watch_scan(VkCommandBuffer cb) {   // caller holds g_tmu and nvn_pool_use
    ptest(cb);
    static int nlog;
    if (nlog >= 24) return;
    for (int i = 0; i < g_nlive && nlog < 24; i++) {
        vka_img *im = g_live[i];
        if (!im->track || im->gpu_owned || !im->mem || !im->up_fence || img_pool_dead(im)) continue;
        uint64_t h = mem_hash_g(im->mem, im->L.size < 64 ? im->L.size : 64);
        if (h == im->head) continue;
        im->head = h;
        if (nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp)) continue;   // a CPU write the tracker saw
        char keys[300] = ""; size_t o = 0; int nk = 0;
        for (uint64_t j = g_nwd > WD_N ? g_nwd - WD_N : 0; j < g_nwd && nk < 12; j++) if (g_wd[j % WD_N].fence >= im->up_fence) { o += (size_t)snprintf(keys + o, sizeof keys - o, " %016llx@%llu", (unsigned long long)g_wd[j % WD_N].key, (unsigned long long)g_wd[j % WD_N].fence); nk++; }
        nlog++;
        char why[600], mp_[160] = ""; nvn_dirty_debug(im->span, im->mem, im->L.size, im->stamp, why, sizeof why);
        { FILE *f = fopen("/proc/self/maps", "re"); char ln[512]; uintptr_t a = (uintptr_t)im->mem; int nv = 0;
          while (f && fgets(ln, sizeof ln, f)) { nv++; unsigned long lo, hi; if (!mp_[0] && sscanf(ln, "%lx-%lx", &lo, &hi) == 2 && a >= lo && a < hi) { ln[strcspn(ln, "\n")] = 0; snprintf(mp_, sizeof mp_, "%.100s", ln); } }
          if (f) fclose(f); size_t k = strlen(mp_); snprintf(mp_ + k, sizeof mp_ - k, " (%d mappings)", nv); }
        char df[200] = ""; if (im->snap) { size_t n = im->L.size < 256 ? im->L.size : 256, k = 0; while (k < n && im->snap[k] == im->mem[k]) k++; k &= ~(size_t)15;
            size_t o = (size_t)snprintf(df, sizeof df, "first change at +%#zx: ", k); for (size_t j = k; j < k + 16 && j < n; j++) o += (size_t)snprintf(df + o, sizeof df - o, "%02x", im->snap[j]);
            o += (size_t)snprintf(df + o, sizeof df - o, " -> "); for (size_t j = k; j < k + 16 && j < n; j++) o += (size_t)snprintf(df + o, sizeof df - o, "%02x", im->mem[j]);
            memcpy(im->snap, im->mem, n); }
        VLOG("NaN scan: watch: %s; frame %llu", df, (unsigned long long)vka_frame());
        gview(cb, im);
        VLOG("NaN scan: watch: storage of texture serial %llu (%p+%#llx, format %#x %ux%u) changed with no CPU fault; uploaded in submission %llu, now %llu done / %llu recorded; compute since:%s; %s; maps: %s",
             (unsigned long long)im->serial, (const void *)im->mem, (unsigned long long)im->L.size, im->d.format, im->w, im->h, (unsigned long long)im->up_fence, (unsigned long long)vka_done(), (unsigned long long)vka_fence_last(), keys, why, mp_);
    }
}
void vka_tex_gw_commit(uint64_t fence) {   // the writes recorded since the last commit belong to this submission
    TMU_LOCK();
    for (int i = g_ngw - 1; i >= 0 && !g_gw[i].fence; i--) g_gw[i].fence = fence;
    for (int i = 0; i < GML_N; i++) if (g_gml[i].used && !g_gml[i].fence) g_gml[i].fence = fence;
    pthread_mutex_unlock(&g_tmu);
}
// The storage [mem, mem + n) as the GPU sees it after the writes recorded so far: NULL = memory as it is (no pending write over it), else a malloc'd copy with the pending writes
// applied in order. *seen = the newest write the content includes with every older one (the writes not done and not applied, opaque ones, cap it). Caller holds g_tmu
static uint8_t *gw_content(const uint8_t *mem, uint64_t n, uint64_t *seen) {
    uint64_t a = (uint64_t)(uintptr_t)mem, b = a + n, done = vka_done(), cap = g_gwseq - 1; uint8_t *c = NULL;
    for (int i = 0; i < g_ngw; i++) {
        gw_t *w = &g_gw[i];
        if (w->fence && w->fence <= done) continue;   // landed: memory has it
        if (w->hi <= a || w->lo >= b) continue;
        if (w->kind == GW_OPAQUE) { if (w->seq - 1 < cap) cap = w->seq - 1; continue; }
        if (!c) { if (!(c = malloc(n))) { cap = 0; break; } dm_guest_read_mapped(c, (uintptr_t)mem, n); }
        uint64_t lo = w->lo > a ? w->lo : a, hi = w->hi < b ? w->hi : b;
        if (w->kind == GW_FILL) { for (uint64_t k = lo; k < hi; k++) { uint32_t v = w->value; c[k - a] = ((const uint8_t *)&v)[(k - w->lo) & 3]; } }
        else if (w->kind == GW_UPDATE) memcpy(c + (lo - a), w->data + (lo - w->lo), hi - lo);
        else {   // a copy: its source as the GPU will read it, which an earlier pending write over the source would change (then the write lands later: re-uploaded)
            const uint8_t *s = (const uint8_t *)(uintptr_t)(w->src + (lo - w->lo));
            for (int j = 0; j < i; j++) { const gw_t *x = &g_gw[j]; if ((!x->fence || x->fence > done) && x->lo < w->src + (hi - w->lo) && x->hi > w->src + (lo - w->lo)) { if (w->seq - 1 < cap) cap = w->seq - 1; break; } }
            dm_guest_read_mapped(c + (lo - a), (uintptr_t)s, hi - lo);   // (Lichii: never in place: the source may be guest memory no pool holds, which the guest may unmap)
        }
    }
    *seen = cap;
    return c;
}
// Storage the guest has not mapped (all or part of it): its content as zeros, in a copy (NULL: all mapped). A memory pool is placed memory only once the GPU gets an address
// in it (vka_mem.c mtl_pool_need); before, placing mapped the whole pool read-write, and a racing game's version 1.8.0 uploads a texture of a CPU_NO_ACCESS pool whose pages its
// SDK has not mapped (SIGSEGV in the deswizzle at 0x4074003000, phone m22)
static uint8_t *unmapped_content(const tex_t *t) {
    uint64_t u = dm_guest_unmapped((uintptr_t)t->mem, t->L.size); if (!u) return NULL;
    uint8_t *c = malloc(t->L.size); if (!c) return NULL;
    dm_guest_read_mapped(c, (uintptr_t)t->mem, t->L.size);
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("texture serial %llu: %llu of its %llu storage pages at %p are not mapped by the guest: read as zeros", (unsigned long long)t->serial,
                                                              (unsigned long long)u, (unsigned long long)((t->L.size + 4095) >> 12), (const void *)t->mem);
    return c;
}
// (EglantinePS5, DM_VK_ASTC_SCAN_COPY: a new ASTC texture's storage read with its format scans, below astc_bc1)
static int astc_pre_stamp(const tex_t *t, uint64_t *stamp); static void astc_pre_drop(const tex_t *t); static int astc_pre_take(const tex_t *t, VkCommandBuffer ub, vka_span *out);
static void lw_note(vka_img *im, const tex_t *t);   // (EglantinePS5, DM_VK_LATE_WATCH: below, before img_first_use)
static int la_check(void) { return VKA_ENV("DM_VK_TEX_POOL_AHEAD_CHECK", 0) > 0; }
static void upload_tracked(vka_img *im, const tex_t *t, VkCommandBuffer cb) {   // stamp, protect, then read (nvn_mtl.m pkg_upload): a write during the copy is seen at the next check
    lw_note(im, t);
    uint64_t n0 = nt_t0();   // (EglantinePS5: the burst line's write protection and CPU-written content)
    // (EglantinePS5, DM_VK_ASTC_SCAN_COPY: storage read into the decode's staging by astc_pre_make takes the stamp taken before that read; untracked then: not taken)
    uint64_t pst; im->stamp = astc_pre_stamp(t, &pst) ? pst : nvn_dirty_now(); nvn_dirty_protect(t->mem, t->L.size);
    nt_end(NT_PROT, n0);
    if (vka_nan_on()) im->hash = mem_hash_g(t->mem, t->L.size);   // (EglantinePS5: mem_hash_g, g_copy: through the backing)
    n0 = nt_t0();
    uint8_t *c = im->vpool ? NULL : gw_content(t->mem, t->L.size, &im->gw_seen);   // (a sparse pool's storage is read through its page table: upload_)
    if (c) im->lw_n = 0;   // (EglantinePS5, DM_VK_LATE_WATCH: a GPU write not in the storage yet: gw_t looks after it)
    if (!c && !im->vpool) c = unmapped_content(t);
    nt_end(NT_GW, n0);
    if (c) astc_pre_drop(t);   // (EglantinePS5, DM_VK_ASTC_SCAN_COPY: not the storage as read before)
    if (c) { tex_t tc = *t; tc.mem = c; upload(im, &tc, cb); free(c); g_gw_over++; } else upload(im, t, cb);
    if (vka_nan_on()) { im->head = mem_hash_g(t->mem, t->L.size < 64 ? t->L.size : 64); im->up_fence = vka_fence_last() + 1;
        if (!im->snap) im->snap = malloc(256); if (im->snap) g_copy(im->snap, t->mem, t->L.size < 256 ? t->L.size : 256); }
}
// EglantinePS5: the uploads of textures over native images, the first four and then each power of two: what the texture is, how its content is followed, and the brightest value of
// each byte of a texel among 1,024 read from its storage, so a black movie tells whether the picture was black already in memory (caller holds g_tmu)
static void native_say(const vka_img *im) {
    static uint64_t n; const uint64_t k = ++n; if (k > 4 && (k & (k - 1))) return;
    uint8_t mx[4] = {0}, b[64];
    if (im->mem && im->L.size >= 64) for (uint64_t i = 0; i < 64; i++) {
        dm_guest_read_mapped(b, (uintptr_t)im->mem + ((im->L.size - 64) / 64 * i & ~63ull), sizeof b);
        for (int j = 0; j < 64; j++) if (b[j] > mx[j & 3]) mx[j & 3] = b[j]; }
    VLOG("native image texture serial %llu %ux%u format %#x flags %#x: upload %llu of such textures, %s; its storage's brightest bytes %u %u %u %u",
         (unsigned long long)im->serial, im->w, im->h, im->d.format, im->d.flags, (unsigned long long)k, im->track ? "followed (EDEN_NVN_NATIVE_TRACK)" : "once only", mx[0], mx[1], mx[2], mx[3]);
}
static void upload_fill(vka_img *im, const tex_t *t, VkCommandBuffer cb) {   // the same without tracking (ST_FILL)
    lw_note(im, t);
    const uint64_t n0 = nt_t0();
    uint8_t *c = im->vpool ? NULL : gw_content(t->mem, t->L.size, &im->gw_seen);
    if (c) im->lw_n = 0;   // (EglantinePS5, DM_VK_LATE_WATCH: a GPU write not in the storage yet: gw_t looks after it)
    if (!c && !im->vpool) c = unmapped_content(t);
    nt_end(NT_GW, n0);
    if (c) astc_pre_drop(t);   // (EglantinePS5, DM_VK_ASTC_SCAN_COPY: not the storage as read before)
    if (c) { tex_t tc = *t; tc.mem = c; upload(im, &tc, cb); free(c); g_gw_over++; } else upload(im, t, cb);
}
// EglantinePS5 (DM_VK_TALL_TEX, tall_ok): rows at to at + d->height (at even) of a texture into its image of half the height, each image row the mean of two of them, in pieces
// of up to 4 MiB of staging. src: row at of the storage, read through gp when given (upload). Returns the bytes staged
static uint64_t upload_tall_at(vka_img *im, const nvn_texdesc *d, VkCommandBuffer cb, const uint8_t *src, const nvn_src_pages *gp, uint32_t at) {
    const uint32_t H = (uint32_t)d->height; const size_t pitch = (size_t)im->w * im->f.bpb, st = d->stride ? (size_t)d->stride : pitch;
    const uint32_t ye = (H + 1) / 2, per = pitch < (4u << 20) ? (uint32_t)((4u << 20) / pitch) : 1;
    uint8_t *two = malloc(2 * pitch); uint64_t bytes = 0, set = 0; uint32_t s0 = UINT32_MAX, s1 = 0;
    if (!two) { VRED_ONCE("tall texture serial %llu: no memory for two of its rows: not uploaded", (unsigned long long)im->serial); return 0; }
    for (uint32_t y = 0; y < ye && cb; y += per) {
        const uint32_t n = ye - y < per ? ye - y : per;
        vka_span s; if (!vka_scratch(pitch * n, 16, &s)) break;
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t a = 2 * (y + i), b = a + 1 < H ? a + 1 : a; uint8_t *restrict o = s.ptr + i * pitch;
            if (gp) { nvn_src_read(gp, two, a * st, pitch); nvn_src_read(gp, two + pitch, b * st, pitch); }
            else { memcpy(two, src + a * st, pitch); memcpy(two + pitch, src + b * st, pitch); }
            uint8_t any = 0;
            for (size_t x = 0; x < pitch; x++) { any |= two[x] | two[pitch + x]; o[x] = (uint8_t)((two[x] + two[pitch + x] + 1) >> 1); }
            if (any) { set++; if (a < s0) s0 = a; if (b > s1) s1 = b; }
        }
        const VkBufferImageCopy c = {s.off, im->w, n, {im->aspect, 0, 0, 1}, {0, (int32_t)(at / 2 + y), 0}, {im->w, n, 1}};
        cp_record(cb, s.buf, im->img, 1, &c); bytes += pitch * n;
        cb = vka_up_point(cb);
    }
    free(two);
    static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 12)
        VLOG("tall texture serial %llu %ux%u: rows %u-%u uploaded at half the height, %llu pairs of them with any content (rows %u-%u)", (unsigned long long)im->serial, (unsigned)im->d.width, (unsigned)im->d.height, at, at + H,
             (unsigned long long)set, set ? at + s0 : 0, set ? at + s1 : 0);
    return bytes;
}
// A linear 2D texture of one level and layer whose pages the CPU wrote between byte lo and hi of its storage: only those rows again (a digging game's glyph cache,
// 1024x8192 R8: the whole 8 MB was deswizzled and copied each time a glyph was rasterized into it). 0 = not such a texture (the caller uploads all of it)
static int upload_rows_tracked(vka_img *im, const tex_t *t, VkCommandBuffer cb, size_t lo, size_t hi) {
    const nvn_texdesc *d = &t->d; const vka_fmt *f = &im->f;
    if (!(d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) || im->levels > 1 || im->layers > 1 || im->depth > 1 || f->kind >= 3) return 0;
    if (__builtin_expect(f->fx, 0)) return 0;   // (EglantinePS5: a texture stored in a wider format, fmt_of_slow: its rows are not the image's bytes; all of it again, converted: upload_fx)
    uint32_t bx = (im->w + f->bw - 1) / f->bw, by = im->tall ? (uint32_t)d->height : (im->h + f->bh - 1) / f->bh; size_t pitch = (size_t)bx * f->bpb, st = d->stride ? d->stride : pitch;
    if (st < pitch) return 0;
    uint32_t r0 = (uint32_t)(lo / st), r1 = (uint32_t)((hi + st - 1) / st); if (r1 > by) r1 = by;
    if (r0 >= r1) r0 = 0, r1 = by;
    if (im->tall) { r0 &= ~1u; if (r1 < by) r1 = (r1 + 1) & ~1u; }   // (EglantinePS5: whole pairs of rows, upload_tall_at)
    im->stamp = nvn_dirty_now(); nvn_dirty_protect(t->mem, t->L.size);   // stamp, protect, then read (upload_tracked)
    lw_note(im, t);   // (EglantinePS5, DM_VK_LATE_WATCH)
    vka_span s = {0}; if (!im->tall && !vka_scratch(pitch * (r1 - r0), 16, &s)) return 1;
    // (EglantinePS5, DM_VK_GUEST_READ_DIRECT: the rows through the backing; =3: rows in several runs, or over pages not mapped, through the page table)
    const uint8_t *rows; nvn_src_pages gpb; const nvn_src_pages *gp = gsrc_pages(t->mem + (size_t)r0 * st, (size_t)(r1 - r0 - 1) * st + pitch, GDP_ROWS, &rows, &gpb);
    if (__builtin_expect(im->tall, 0)) {
        nvn_texdesc dr = *d; dr.height = (int)(r1 - r0);   // (the rows as a texture of their own: rows is row r0, gp counts from it)
        g_rows_up += upload_tall_at(im, &dr, cb, rows, gp, r0); if (gp) free((void *)gp->pg);
        return 1; }
    for (uint32_t y = r0; y < r1; y++) {
        if (gp) nvn_src_read(gp, s.ptr + (size_t)(y - r0) * pitch, (size_t)(y - r0) * st, pitch);
        else memcpy(s.ptr + (size_t)(y - r0) * pitch, rows + (size_t)(y - r0) * st, pitch);
    }
    if (gp) free((void *)gp->pg);
    uint32_t y0 = r0 * f->bh, y1 = r1 * f->bh > im->h ? im->h : r1 * f->bh;
    VkBufferImageCopy c = {s.off, bx * f->bw, (r1 - r0) * f->bh, {im->aspect, 0, 0, 1}, {0, (int32_t)y0, 0}, {im->w, y1 - y0, 1}};
    vk.vkCmdCopyBufferToImage(cb, s.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    g_rows_up += pitch * (r1 - r0);
    return 1;
}
// A zero texel block: zeros, except ASTC, whose all-zero block is a reserved mode (the error colour): a void-extent block of colour (0, 0, 0, 0) there
static int is_astc(VkFormat v) { return v >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && v <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK; }
static const uint8_t k_astc_zero[16] = {0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static void astc_zero_blocks(uint8_t *p, size_t n) {   // the zeros of unmapped pages, as zero texels
    for (size_t i = 0; i + 16 <= n; i += 16) { uint64_t a, b; memcpy(&a, p + i, 8); memcpy(&b, p + i + 8, 8); if (!(a | b)) memcpy(p + i, k_astc_zero, 16); }
}
// Zero texels without staging: a buffer of zero blocks (first half) and of ASTC's zero blocks (second half), the source of every unmapped part of a sparse texture
enum { ZHALF = 2 << 20 };
static VkBuffer g_zbuf; static VkDeviceMemory g_zmem; static int g_zstate;   // 0 not tried, 1 made, -1 failed (Lichii: g_zmem kept for the teardown)
static int zero_src(void) {
    if (g_zstate) return g_zstate > 0;
    g_zstate = -1;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 2 * ZHALF, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    VkBuffer b; VkDeviceMemory m = VK_NULL_HANDLE; void *p = NULL;
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, &b)) return 0;
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, b, &mr);
    uint32_t t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &m) || vk.vkBindBufferMemory(V.dev, b, m, 0) || vk.vkMapMemory(V.dev, m, 0, VK_WHOLE_SIZE, 0, &p)) {
        VRED("zero texel buffer not made: unmapped parts of sparse textures go through scratch memory"); if (m) vk.vkFreeMemory(V.dev, m, NULL); vk.vkDestroyBuffer(V.dev, b, NULL); return 0; }
    memset(p, 0, ZHALF);
    for (size_t k = 0; k < ZHALF; k += 16) memcpy((uint8_t *)p + ZHALF + k, k_astc_zero, 16);
    vk.vkUnmapMemory(V.dev, m);
    g_zbuf = b; g_zmem = m; g_zstate = 1; return 1;
}
// Block rows [y0, y1) of image level i, layer ly (w x h texels, bx blocks a row, pitch bytes a row) as zero texels from the zero buffer: 0 = not done (no buffer, or a row wider
// than it), the caller zeroes them through scratch memory
static int zero_rows(vka_img *im, VkCommandBuffer cb, uint32_t i, uint32_t ly, uint32_t w, uint32_t h, uint32_t bx, size_t pitch, uint32_t y0, uint32_t y1) {
    const vka_fmt *f = &im->f; uint32_t per = (uint32_t)(ZHALF / pitch);
    if (!per || !zero_src()) return 0;
    VkBufferImageCopy rg[64]; uint32_t n = 0;
    for (uint32_t y = y0; y < y1; y += per) {
        uint32_t ye = y + per < y1 ? y + per : y1, py0 = y * f->bh, py1 = ye * f->bh > h ? h : ye * f->bh;
        rg[n++] = (VkBufferImageCopy){is_astc(f->vk) ? ZHALF : 0, bx * f->bw, 0, {im->aspect, i, ly, 1}, {0, (int32_t)py0, 0}, {w, py1 - py0, 1}};
        if (n == 64) { vk.vkCmdCopyBufferToImage(cb, g_zbuf, im->img, VK_IMAGE_LAYOUT_GENERAL, n, rg); n = 0; }
    }
    if (n) vk.vkCmdCopyBufferToImage(cb, g_zbuf, im->img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    return 1;
}
// (EglantinePS5) The NVN tile (tx, ty) of image level i, layer ly, at storage address a (in: inside the level), bound when a page of it is mapped and unbound when none is.
// Binds only (bind_only: the image's content is the GPU's, sparse_bind): by the physical memory behind it, so the tiles of one memory share theirs as on the original console
// (vka_sparse.c aliasing; a racing game's terrain arrays). An upload's binds: a slot of its own (its content is uploaded per tile)
static int rs_tile_set(vka_img *im, uint32_t i, uint32_t ly, uint32_t tx, uint32_t ty, uint64_t a, int in, int bind_only) {
    if (!in) return vks_tile(im->rs, i, ly, tx, ty, 0);
    if (!bind_only) return vks_tile(im->rs, i, ly, tx, ty, nvn_sparse_any(im->vpool, a, 0x10000));
    const uint64_t p = nvn_sparse_tile_phys(im->vpool, a);
    return vks_tile_key(im->rs, i, ly, tx, ty, p != 0, p);
}
// Tiles across image level i of a sparse residency image (its tile width in texels from the format's granularity)
static uint32_t rs_ntx(const vka_img *im, uint32_t i) { uint32_t w = im->w >> i ? im->w >> i : 1; return (w + im->rs_tw - 1) / im->rs_tw; }
// Image level i is bound tile by tile, and its bands are its rows of 64 KB tiles (one band = one tile high, tiles across x 64 KB): 1. A tiled level whose bands are not that
// shape (never seen) has all its tiles bound and is uploaded as a dense one
static int res_level(vka_img *im, uint32_t i, uint32_t band_rows, uint64_t band_bytes) {
    if (!im->rs || i >= vks_tiled(im->rs)) return 0;
    uint32_t ntx = rs_ntx(im, i), h = im->h >> i ? im->h >> i : 1, nty = (h + im->rs_th - 1) / im->rs_th;
    if (band_rows * im->f.bh == im->rs_th && band_bytes == (uint64_t)ntx * 0x10000) return 1;
    VRED_ONCE("sparse texture serial %llu level %u: bands of %u block rows / %llu bytes are not rows of %ux%u tiles: the level is bound whole", (unsigned long long)im->serial, i + im->base,
              band_rows, (unsigned long long)band_bytes, im->rs_tw, im->rs_th);
    for (uint32_t ly = 0; ly < im->layers; ly++) for (uint32_t ty = 0; ty < nty; ty++) for (uint32_t tx = 0; tx < ntx; tx++) vks_tile(im->rs, i, ly, tx, ty, 1);
    return 0;
}
// The bound tiles of bands [k, k1) of image level i, layer ly from staging s (rows from block row y0 at pitch): one copy region per run of bound tiles in a band
// (EglantinePS5) with chg (DM_VK_SPARSE_DISCARD): only tiles whose 64 KB of storage changed since (gen, stamp) (or all): the others' pages were released
typedef struct { const void *vpool; uint64_t base, band_bytes, gen, stamp; int all; } tile_chg;
static int tile_changed(const tile_chg *c, uint32_t kk, uint32_t tx) {
    return !c || c->all || nvn_sparse_since(c->vpool, c->base + (uint64_t)kk * c->band_bytes + (uint64_t)tx * 0x10000, 0x10000, c->gen, c->stamp);
}
static void copy_bound(vka_img *im, VkCommandBuffer cb, const vka_span *s, uint32_t i, uint32_t ly, uint32_t w, uint32_t h, size_t pitch, uint32_t band_rows, uint32_t k, uint32_t k1, uint32_t y0,
                       const tile_chg *chg) {
    const vka_fmt *f = &im->f; uint32_t ntx = rs_ntx(im, i), bx = (w + f->bw - 1) / f->bw;
    VkBufferImageCopy rg[32]; uint32_t n = 0;
    for (uint32_t kk = k; kk < k1; kk++) {
        uint32_t r0 = kk * band_rows, py0 = r0 * f->bh; if (py0 >= h) break;
        uint32_t py1 = (r0 + band_rows) * f->bh > h ? h : (r0 + band_rows) * f->bh;
        for (uint32_t tx = 0, t1; tx < ntx; tx = t1 + 1) {
            for (t1 = tx; t1 < ntx && vks_tile_bound(im->rs, i, ly, t1, kk) && tile_changed(chg, kk, t1); t1++) {}
            if (t1 == tx) continue;
            uint32_t px0 = tx * im->rs_tw, px1 = t1 * im->rs_tw > w ? w : t1 * im->rs_tw;
            rg[n++] = (VkBufferImageCopy){s->off + (VkDeviceSize)(r0 - y0) * pitch + (VkDeviceSize)(px0 / f->bw) * f->bpb, bx * f->bw, (py1 - py0 + f->bh - 1) / f->bh * f->bh,
                                          {im->aspect, i, ly, 1}, {(int32_t)px0, (int32_t)py0, 0}, {px1 - px0, py1 - py0, 1}};
            if (n == 32) { vk.vkCmdCopyBufferToImage(cb, s->buf, im->img, VK_IMAGE_LAYOUT_GENERAL, n, rg); n = 0; }
        }
    }
    if (n) vk.vkCmdCopyBufferToImage(cb, s->buf, im->img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
}
