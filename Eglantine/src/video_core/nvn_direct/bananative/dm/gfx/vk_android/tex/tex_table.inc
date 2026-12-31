// tex_table.inc, a part of vka_tex.c (its origin and licence stand there): included once, there, at its place in the order.
// The table: which image belongs to which texture. Found by the texture's serial (g_map) or by its storage's address (g_idx, g_wide).
// Owns: g_tmu, the table lock of the whole unit, and TMU_LOCK, which also applies the registrations that wait (treg_drain);
//   g_map, g_live, g_idx; the generation log the per-draw memos check themselves against (tgen_bump); the learned view formats.
// Life of an image: made (tex_sparse.inc img_create), counted by refs, let go of in unref_locked, waits there for its fence and for
//   the texture pool slots that still show it (g_ghost), then img_destroy.
// Lock: g_tmu for everything here, except: g_rqmu, the queue of registrations and releases; g_vlmu, the learned formats, always
//   taken under g_tmu; g_tinfo, words read without a lock (g_tinfo_seq says when they are being written).
// Order: nvn_pool_use(1) before g_tmu, g_tmu before g_vlmu.
// Threads: the replay thread and the recording workers. The game's threads only touch the queue.
// Entry points: map_get, map_put, map_del, memidx_meet, unref_locked, same_shape, vka_tex_mem (statistics).

// ---------- Images by serial ----------
typedef struct view_ent { struct view_ent *next; VkImageView v; VkFormat f; VkImageViewType t; VkImageAspectFlags asp; uint32_t l0, nl, a0, na; VkComponentMapping swz; uint8_t att; } view_ent;   // (att, EglantinePS5: made by vka_tex_block_att, attachment use only)
typedef struct { uint64_t serial; vka_img *im; } smap_ent;   // serial 0 = empty, im NULL with a serial = a texture that has no image (format refused)
static smap_ent *g_map; static size_t g_mapcap, g_mapn;
static vka_img **g_live; static int g_nlive, g_livecap;
static uint64_t *g_cpuw; static size_t g_cpuwcap, g_cpuwn;   // serials the CPU wrote before their image existed (a set, open addressing)
static pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER;
// EglantinePS5: the game's texture registrations (nvnTexturePoolRegisterTexture / RegisterImage) wait in a queue of their own (g_rqmu, held for a copy) and are applied
// to the table by whoever takes g_tmu next (TMU_LOCK), so every reader under g_tmu sees each registration made before it, as before. The game's render thread used to
// wait for g_tmu behind the replay's uploads: a racing game's race spent 0.8-1.9 ms a frame in ~93 registrations, on the frame's critical path (DM_VK_TREG_QUEUE=0: off)
static void treg_drain(void);
static _Atomic int g_rq_pending;
// EglantinePS5 (guest-reads; DM_VK_TEX_INFO_LOCKFREE, live, default 1): each registered texture ID's target and format (what vka_tex_id_target and vka_tex_id_format
// answer) kept beside the table in words a reader loads without g_tmu (vka_tex_id_info). The recompiler asks both for every texture handle a translation reads:
// the shader-ahead workers (priority 767) and the draws' checks of their jobs took g_tmu twice a handle, behind the new-texture path, which holds it while it makes
// and uploads an image (bench-pc-3p at 130.27 s, the first frame with the DM_VK_PAR workers on, 934 new textures: the workers' 7725 reads took 953.8 ms and the
// draws' checks 268.9 ms; the frame before, one recording thread, checked 11664 reads in 9.0 ms), and a worker preempted with the lock held kept every recording
// thread from it. A word: bit 63 registered, the target above bit 32, the format below; in blocks of 4096 IDs made when the first of them is registered. Written
// only under g_tmu (treg_apply); g_tinfo_seq is odd while registrations are being applied (treg_drain clears g_rq_pending before it applies them), and a reader
// that finds it odd, changed, or a registration still queued asks under the lock as before
enum { TINFO_BLOCK = 4096, TINFO_BLOCKS = (1 << 20) / TINFO_BLOCK };
static _Atomic(_Atomic uint64_t *) g_tinfo[TINFO_BLOCKS];
static _Atomic uint32_t g_tinfo_seq; static _Atomic int g_tinfo_bad;   // bad: a block could not be made (every reader asks under the lock)
static _Atomic uint64_t g_tinfo_c[4];   // answered without the lock; under it; the ns of those; (claim-cost) of the first, answered from the registration queue
static void tinfo_set(int id, uint64_t w) {   // caller holds g_tmu
    if (id < 0 || id >= (1 << 20)) return;
    _Atomic uint64_t *b = atomic_load_explicit(&g_tinfo[id / TINFO_BLOCK], memory_order_acquire);
    if (!b) {
        if (!w) return;   // (no block: not registered)
        if (!(b = calloc(TINFO_BLOCK, sizeof *b))) { atomic_store(&g_tinfo_bad, 1); return; }
        atomic_store_explicit(&g_tinfo[id / TINFO_BLOCK], b, memory_order_release);
    }
    atomic_store_explicit(&b[id % TINFO_BLOCK], w, memory_order_release);
}
// A registration's word (what treg_apply leaves in the table: the view's target and format where it sets them, else the texture's); 0 = not registered
static uint64_t tinfo_word(const tex_t *t, const view_t *v) {
    if (!t->serial) return 0;
    return 1ull << 63 | (uint64_t)((uint32_t)(v && v->set_target ? v->target : t->d.target) & 0x7fffffffu) << 32 | (uint32_t)(v && v->set_format ? v->format : t->d.format);
}
// EglantinePS5: the table lock is taken for a few hundred nanoseconds thousands of times a frame by every recording thread (the memo re-check, vka_tex_id_pending, the
// views); a PS5 mutex that is held sleeps in the kernel (~15 us a wait). With the DM_VK_PAR workers three to four threads met there: 4P lost 30 ms a frame waiting
// (DM_VK_LOCKPROF). So it is first tried for a while (DM_VK_TMU_SPIN tries, default 400; 0 = no spinning), then waited for
static int tmu_spin(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_VK_TMU_SPIN"); v = e && *e ? atoi(e) : 400; if (v < 0) v = 0; } return v; }
static inline void tmu_lock(int line) {
    for (int i = tmu_spin(); i > 0; i--) { if (!pthread_mutex_trylock(&g_tmu)) return; __builtin_ia32_pause(); }
    if (vka_lockprof_on) vka_mlock_t(&g_tmu, __FILE__, line); else if (vka_hitch_rp) vka_mlock_rp(&g_tmu, __FILE__, line); else (pthread_mutex_lock)(&g_tmu);   // (DM_VK_LOCKPROF: timed at the caller's line; EglantinePS5: the replay thread's wait, a timed part)
}
#define TMU_LOCK() (tmu_lock(__LINE__), treg_drain())
typedef struct { int id, img, has_v; uint64_t pgen; tex_t t; view_t v; uint64_t rf; } treg_q;   // id -1: a texture's release (t.serial: mtl_tex_release; rf: the last fence reserved then)
static void tex_release_locked(uint64_t serial);
static void rel_take(uint64_t s, uint64_t f);   // (EglantinePS5, DM_VK_REL_DEFER: below, with the registrations)
static pthread_mutex_t g_rqmu = PTHREAD_MUTEX_INITIALIZER;
static treg_q *g_rq; static int g_nrq, g_rqcap;
static uint64_t g_img_bytes;
static uint64_t g_tick;   // the VRAM budget's clock (vka_tex_budget): one tick a submission
static int g_zwant;   // (under g_tmu) img_create_ may make a zero-shared image: vka_tex_get's new image whose content is ST_ZERO ("Zero-shared images" below)
static const vka_img *g_xwant;   // (EglantinePS5, under g_tmu) img_create_ gives its image the formats asked of this one too (img_refmt)
static int g_bwant;   // (EglantinePS5, under g_tmu) img_create_ makes a BC image for colour attachment views of its blocks (img_block_rt)
static int g_oomf;    // (EglantinePS5, under g_tmu, DM_VK_OOM_RETRY_MIB) img_create_ got no memory for its image
static int g_swant;   // (under g_tmu) img_create_ may make it at the render scale: the same, and an image made again in place of a scaled one (img_own)

// Lichii: the live images with storage by its address, so the lookups by storage (a new texture's image of the same storage and shape, vka_tex_get; a GPU
// image over it, gpu_image_over; the images under a done GPU write, vka_tex_prepare) find them without a pass over every live image (about 36,000 in a racing game's race:
// those passes and a sort per submission were ~250 ms/s of the replay thread). Images of the same storage keep their creation order. A range query scans the sorted array
// back MEMIDX_SPAN from the range's start; images larger than that are also in g_wide, checked whole. Caller holds g_tmu
typedef struct { uintptr_t lo; uint64_t size; vka_img *im; } memidx_ent;
enum { MEMIDX_SPAN = 4 << 20 };
static memidx_ent *g_idx, *g_wide; static int g_nidx, g_idxcap, g_nwide, g_widecap;
static vka_img **g_meet; static int g_meetcap;   // memidx_meet's result
static vka_img **g_vimg; static int g_nvimg, g_vimgcap;   // the indexed images of sparse pools (vka_tex_prepare checks them at every CPU write: their physical pages lie elsewhere)
static int memidx_first(uintptr_t a) { int lo = 0, hi = g_nidx; while (lo < hi) { int m = (lo + hi) / 2; if (g_idx[m].lo < a) lo = m + 1; else hi = m; } return lo; }   // the first entry at or after a
static _Atomic unsigned g_tw_targets;   // (EglantinePS5, tex_wait.inc) render targets made so far
static void memidx_add(vka_img *im) {
    if (im->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE) atomic_fetch_add_explicit(&g_tw_targets, 1, memory_order_relaxed);
    if (!im->mem) return;
    memidx_ent e = {(uintptr_t)im->mem, im->L.size, im};
    if (g_nidx == g_idxcap) { g_idxcap = g_idxcap ? 2 * g_idxcap : 1024; g_idx = realloc(g_idx, (size_t)g_idxcap * sizeof *g_idx); }
    int i = memidx_first(e.lo + 1);
    memmove(&g_idx[i + 1], &g_idx[i], (size_t)(g_nidx - i) * sizeof *g_idx); g_idx[i] = e; g_nidx++;
    if (im->vpool) { if (g_nvimg == g_vimgcap) { g_vimgcap = g_vimgcap ? 2 * g_vimgcap : 64; g_vimg = realloc(g_vimg, (size_t)g_vimgcap * sizeof *g_vimg); } g_vimg[g_nvimg++] = im; }
    if (e.size <= MEMIDX_SPAN) return;
    if (g_nwide == g_widecap) { g_widecap = g_widecap ? 2 * g_widecap : 64; g_wide = realloc(g_wide, (size_t)g_widecap * sizeof *g_wide); }
    g_wide[g_nwide++] = e;
}
static void memidx_del(vka_img *im) {
    if (!im->mem) return;
    for (int i = memidx_first((uintptr_t)im->mem); i < g_nidx && g_idx[i].lo == (uintptr_t)im->mem; i++)
        if (g_idx[i].im == im) { memmove(&g_idx[i], &g_idx[i + 1], (size_t)(g_nidx - i - 1) * sizeof *g_idx); g_nidx--; break; }
    if (im->vpool) for (int i = 0; i < g_nvimg; i++) if (g_vimg[i] == im) { g_vimg[i] = g_vimg[--g_nvimg]; break; }
    if (im->L.size > MEMIDX_SPAN) for (int i = 0; i < g_nwide; i++) if (g_wide[i].im == im) { g_wide[i] = g_wide[--g_nwide]; break; }
}
static void meet_add(int n, vka_img *im) { if (n == g_meetcap) { g_meetcap = g_meetcap ? 2 * g_meetcap : 256; g_meet = realloc(g_meet, (size_t)g_meetcap * sizeof *g_meet); } g_meet[n] = im; }
static int memidx_meet(uintptr_t lo, uintptr_t hi) {   // the live images whose storage meets [lo, hi), into g_meet: how many
    int n = 0;
    for (int j = memidx_first(hi) - 1; j >= 0 && g_idx[j].lo + MEMIDX_SPAN > lo; j--) if (g_idx[j].size <= MEMIDX_SPAN && g_idx[j].lo + g_idx[j].size > lo) meet_add(n++, g_idx[j].im);
    for (int j = 0; j < g_nwide; j++) if (g_wide[j].lo < hi && g_wide[j].lo + g_wide[j].size > lo) meet_add(n++, g_wide[j].im);
    return n;
}

// The images' memory for the stats line: all of it, and the part whose content the GPU wrote (render targets, copy and storage destinations); the rest was filled from the
// texture's storage in guest memory, which stays in its memory pool, so those bytes are held twice
uint64_t vka_tex_mem_nolock(int *n) { if (n) *n = g_nlive; return g_img_bytes + vka_imem_zbytes_nolock(); }   // (zero-shared allocations counted once each)
uint64_t vka_tex_mem(int *n, uint64_t *gpu_written) {
    TMU_LOCK(); uint64_t all = g_img_bytes + vka_imem_zbytes(), gw = 0;
    for (int i = 0; i < g_nlive; i++) if (g_live[i]->gpu_owned) gw += g_live[i]->bytes;
    if (n) *n = g_nlive; if (gpu_written) *gpu_written = gw;
    pthread_mutex_unlock(&g_tmu); return all;
}
// The images' bytes by where their content came from, and the part whose memory requirements would let it live on its texture's storage in the pool (the memory type the
// pools use, a size within the storage, the storage's offset aligned as the image needs): what binding images onto pool memory could give back. Only measured: an image over
// its storage would overwrite the guest's block-linear bytes with the driver's layout, so a texture the CPU rewrites in part (streamed mip levels) would re-upload garbage;
// only content no CPU write follows is a candidate (docs/reference/rendering.md "Images filled from pool storage hold texture bytes twice on the Vulkan replay")
void vka_tex_alias_stats(char *b, size_t n) {
    uint64_t by[3][2] = {{0}}, gw = 0; int cnt[3] = {0};
    TMU_LOCK();
    for (int i = 0; i < g_nlive; i++) { const vka_img *im = g_live[i]; if (im->gpu_owned) { gw += im->bytes; continue; }
        int m = im->mode < 3 ? im->mode : 0; by[m][0] += im->bytes; cnt[m]++; if (im->pool_fit) by[m][1] += im->bytes; }
    pthread_mutex_unlock(&g_tmu);
    snprintf(b, n, "images not GPU-written: cleared %.0f MB (%d, %.0f MB would fit their storage), filled once %.0f MB (%d, %.0f MB fit), tracked %.0f MB (%d, %.0f MB fit); GPU-written %.0f MB",
             by[0][0] / 1e6, cnt[0], by[0][1] / 1e6, by[1][0] / 1e6, cnt[1], by[1][1] / 1e6, by[2][0] / 1e6, cnt[2], by[2][1] / 1e6, gw / 1e6);
}
static size_t hslot(uint64_t s, size_t cap) { return (size_t)((s * 0x9E3779B97F4A7C15ull) >> 20) & (cap - 1); }
static smap_ent *map_get(uint64_t s) { if (!g_mapcap) return NULL; for (size_t i = hslot(s, g_mapcap);; i = (i + 1) & (g_mapcap - 1)) { if (g_map[i].serial == s) return &g_map[i]; if (!g_map[i].serial) return NULL; } }
static _Atomic uint32_t g_tgen, *g_tver, *g_sver;   // the recording thread's view memo: see unref_locked
// (EglantinePS5: the memo's hit and miss counts are each recording thread's own now, in its vka_tmemo: four threads adding to one line next to g_tgen and g_tver,
// which every hit reads, moved that line between their cores at each texture binding)
// EglantinePS5 (DM_VK_TEX_MEMO_LOG, default 1; 0: off): what each step of g_tgen was about, in a ring of the last GLOG_N steps: the image it concerned (its uid: a
// mapping to it dropped, a reference to it let go, its views made again) and / or the serial (a mapping dropped, a release queued). A memo entry
// whose generation is behind re-checks itself against the steps since (vm_recheck_log) instead of under the table lock: none about its image or its ID's serial, it holds.
// A slot is written as a sequence lock: gen ~g while it is being written (never a generation of the slot), then g; a reader that does not see g before and after
// reading it takes the locked re-check
enum { GLOG_N = 512 };
typedef struct { _Atomic uint32_t gen; _Atomic uint64_t uid, ser; } glog_ent;
static glog_ent g_glog[GLOG_N];
static void tgen_bump(uint64_t uid, uint64_t ser) {   // (uid / ser 0: not about an image / a serial)
    const uint32_t g = atomic_fetch_add_explicit(&g_tgen, 1, memory_order_acq_rel) + 1;
    glog_ent *e = &g_glog[g & (GLOG_N - 1)];
    atomic_store_explicit(&e->gen, ~g, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&e->uid, uid, memory_order_relaxed); atomic_store_explicit(&e->ser, ser, memory_order_relaxed);
    atomic_store_explicit(&e->gen, g, memory_order_release);
}
static void map_put(uint64_t s, vka_img *im);
// EglantinePS5: the table made again at the size its live entries need (at most a quarter full), its tombstones dropped. It doubled at every rebuild: g_mapn counts
// tombstones too, so a table of ~3,500 live images grew with every serial ever made (a racing game: 1.19 million in a 22-minute soak, 4 Mi entries, 64 MiB), and the
// budget's eviction and the image lookups by pointer walk all of it (DM_VK_MAP_SHRINK=0: doubled as before)
static void map_grow(void) {
    size_t oc = g_mapcap, live = 0; smap_ent *om = g_map;
    for (size_t i = 0; i < oc; i++) live += om[i].serial && om[i].serial != ~0ull;
    size_t cap = oc ? oc * 2 : 1024;
    if (VKA_ENV("DM_VK_MAP_SHRINK", 1)) { cap = 1024; while (cap < (live + 1) * 4) cap *= 2; }
    g_mapcap = cap; g_map = calloc(g_mapcap, sizeof *g_map); g_mapn = 0;
    for (size_t i = 0; i < oc; i++) if (om[i].serial && om[i].serial != ~0ull) map_put(om[i].serial, om[i].im);
    free(om);
}
static void map_put(uint64_t s, vka_img *im) {
    smap_ent *e = map_get(s);   // (EglantinePS5: a serial already there past a tombstone is updated, not added twice)
    if (e) { e->im = im; return; }
    if ((g_mapn + 1) * 2 > g_mapcap) map_grow();
    size_t i = hslot(s, g_mapcap);
    while (g_map[i].serial && g_map[i].serial != ~0ull) i = (i + 1) & (g_mapcap - 1);
    if (!g_map[i].serial) g_mapn++;   // (a tombstone reused was counted already)
    g_map[i] = (smap_ent){s, im};
}
static void map_del(uint64_t s) { smap_ent *e = map_get(s); if (e) { const vka_img *im = e->im; e->serial = ~0ull; e->im = NULL; tgen_bump(im ? im->uid : 0, s); } }   // a tombstone (never a valid serial)
static int cpuw_take(uint64_t s, int add) {   // add: insert; else: remove and say whether it was there
    if (add && (g_cpuwn + 1) * 2 > g_cpuwcap) {
        size_t oc = g_cpuwcap, live = 0; uint64_t *o = g_cpuw;
        for (size_t i = 0; i < oc; i++) live += o[i] && o[i] != ~0ull;
        size_t cap = oc ? oc * 2 : 256;
        if (VKA_ENV("DM_VK_MAP_SHRINK", 1)) { cap = 256; while (cap < (live + 1) * 4) cap *= 2; }   // (EglantinePS5: as map_grow, sized by its live entries)
        g_cpuwcap = cap; g_cpuw = calloc(g_cpuwcap, 8); g_cpuwn = 0;
        for (size_t i = 0; i < oc; i++) if (o[i] && o[i] != ~0ull) cpuw_take(o[i], 1);
        free(o);
    }
    if (!g_cpuwcap) return 0;
    for (size_t i = hslot(s, g_cpuwcap);; i = (i + 1) & (g_cpuwcap - 1)) {
        if (g_cpuw[i] == s) { if (!add) g_cpuw[i] = ~0ull; return 1; }
        if (!g_cpuw[i]) { if (add) { g_cpuw[i] = s; g_cpuwn++; } return 0; }
    }
}

// ---------- EglantinePS5: image lifetime checks (DM_VK_IMG_CHECK, read once, default 0; 1 = on) ----------
// Each lookup of an image (vka_tex_get, the view memo's hits) records the fence the looking thread records for (vka_t_fence: the replay thread's submission, or the
// submission of a DM_VK_PAR worker's segment) into the image (ufence; an image swapped in place gives it to the old image it leaves). Logged (VRED, the first 16 then at
// powers of two): an image destroyed, its memory given back to its block or the driver, while a submission that used it is not done (img_destroy); a texture serial looked up
// after the game's release of it took effect (vka_tex_get: it gets an image again, from its storage, and loses what the GPU drew); the last reference of an image let go,
// an image evicted or remade in place while DM_VK_PAR worker segments are queued or recording (a worker resolves its textures when it records, after the replay thread
// walked past); an image remade in place on a worker thread
extern __thread int vka_t_par_worker;
static int g_imgchk = -1;
static inline int img_check(void) { if (g_imgchk < 0) g_imgchk = VKA_ENV("DM_VK_IMG_CHECK", 0) != 0; return g_imgchk; }
static inline void use_stamp(vka_img *im) {   // (an atomic max: the replay thread and the workers stamp the same image)
    if (!img_check()) return;
    const uint64_t f = vka_t_fence; uint64_t o = __atomic_load_n(&im->ufence, __ATOMIC_RELAXED);
    while (f > o && !__atomic_compare_exchange_n(&im->ufence, &o, f, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
static int chk_rate(_Atomic uint64_t *n) { const uint64_t k = atomic_fetch_add(n, 1); return k < 16 || !(k & (k - 1)); }
enum { RELX_BITS = 12 };
static struct { uint64_t serial, last, at; } g_relx[1u << RELX_BITS];   // serials whose release took effect (under g_tmu): the last fence reserved then, the releasing thread's fence
static inline uint32_t relx_slot(uint64_t s) { return (uint32_t)((s * 0x9E3779B97F4A7C15ull) >> (64 - RELX_BITS)); }
static const char *thr_name(void) { return vka_t_par_worker ? "a DM_VK_PAR worker" : "the replay thread or another"; }
static void remake_note(const vka_img *im, const char *what) {   // an image swapped in place (caller holds g_tmu)
    if (!img_check()) return;
    static _Atomic uint64_t nw, nb;
    if (vka_t_par_worker) { if (chk_rate(&nw)) VRED("image check: texture serial %llu %ux%u format %#x remade in place (%s) on a DM_VK_PAR worker: what the replay thread recorded after this segment may use the old image",
                                                      (unsigned long long)im->serial, im->w, im->h, im->d.format, what); }
    else if (vka_par_busy() && chk_rate(&nb)) VRED("image check: texture serial %llu %ux%u format %#x remade in place (%s) while DM_VK_PAR worker segments are queued or recording: a worker recording an earlier segment "
                                                   "may use the new image before its content (recorded in this thread's part, after the worker's) is there", (unsigned long long)im->serial, im->w, im->h, im->d.format, what);
}
static _Atomic uint64_t g_dying;   // (EglantinePS5, DM_VK_POOL_WAIT_MS) bytes of the images let go of whose memory is not back yet: the GPU may still use them (unref_locked)
// (EglantinePS5: headless/performance.cpp, the memory events a GPU page fault's address is looked up in: tools/gpu-fault-who.py. The driver's unbind, with the image's
//  address, follows this one of the same size: the serial, the fence done)
extern void eden_gpu_mem_note(const char *what, unsigned long long address, unsigned long long bytes, unsigned long long a, unsigned long long b) __attribute__((weak));
static void img_destroy(void *arg) {
    vka_img *im = arg;
    if (eden_gpu_mem_note && im->img) eden_gpu_mem_note("image_gone", 0, im->m.size, im->serial, vka_done());
    const uint64_t dying = im->dying;
    if (im->zold) { img_destroy(im->zold); im->zold = NULL; }   // (the zero-shared image it left: no holder is left either)
    if (img_check() && im->ufence && !vka_hung() && im->ufence > vka_done()) { static _Atomic uint64_t n; if (chk_rate(&n))
        VRED("image check: image of texture serial %llu %ux%u format %#x (%.1f MiB, %s at %#llx) destroyed and its memory given back while a submission that used it is not done "
             "(fence %llu; done %llu, reserved %llu): that memory may be another image's under it", (unsigned long long)im->serial, im->w, im->h, im->d.format, im->m.size / 1048576.0,
             im->m.z ? "zero-shared" : im->m.blk ? "in a shared block" : "dedicated", (unsigned long long)im->m.off, (unsigned long long)im->ufence, (unsigned long long)vka_done(), (unsigned long long)vka_fence_last()); }
    for (view_ent *v = im->views, *n; v; v = n) { n = v->next; vk.vkDestroyImageView(V.dev, v->v, NULL); free(v); }
    if (im->bviews) bv_drain();   // (EglantinePS5, DM_VK_ASTC_VIEW_ASYNC: none of its views still being made)
    for (uint32_t i = 0; i < im->nbviews; i++) if (im->bviews[i]) vk.vkDestroyImageView(V.dev, im->bviews[i], NULL);   // (EglantinePS5: astc_block_view)
    free(im->bviews);
    if (im->rs) { vks_free(im->rs); vks_va_give(im->va); }   // (its binds dropped or run first)
    if (im->img) vk.vkDestroyImage(V.dev, im->img, NULL);
    vka_imem_free(&im->m);   // after the image: its run or allocation (vka_after: the GPU is done with it)
    if (dying) atomic_fetch_sub(&g_dying, dying);
    free(im->snap); free(im);
}
#define VIEWS(im) (*(view_ent **)&(im)->views)

// The recording thread's memo of texture ID -> view (vka_tex_id_view_rec) and sampler ID -> sampler (vka_samp_id_rec): an entry holds while the ID was not registered
// again (g_tver / g_sver, per ID) and no texture mapping was dropped or image let go since (g_tgen). It saves the table lock and the lookups 3-4 times a texture binding
static vka_img *g_big[64]; static int g_nbig;   // large images (DM_VK_BIGIMG_MB), for the storage overlap check (big_note)
static void adef_forget(vka_img *im);   // (EglantinePS5, DM_VK_ASTC_ASYNC: below, "Asynchronous ASTC decodes")
static void park_pass(const vka_img *im, int gone);   // (below, with the texture ID index: EglantinePS5 DM_VK_REL_IDS)
// ---------- EglantinePS5: no texture pool slot names memory that went back (DM_VK_SLOT_NULL, read once, default 1; 0: as before) ----------
// The texture pool's table (g_set) is read by the GPU at any index a shader computes. A slot was only ever written with a view: g_null_view is VK_NULL_HANDLE (nothing
// makes one) and prep_tables / vka_tex_lazy_make leave a write without a view out, so every "reads the null view" (an evicted image's IDs, DM_VK_REL_IDS's rel 2, a
// finalized pool's) left the old descriptor in place, and a texture's finalize never wrote its ID's slot at all. The descriptor is a copy of the image's address, so such a
// slot went on naming memory that vka_after had given back: another image's texels while the 64 MiB block lived, and an unmapped page once the block or the dedicated
// allocation was freed, which ends the title (GPU_FAULT_PAGE_FAULT_ASYNC, a shader read; an adventure game reads its pool by index in every frame and at an area change
// lets go of ~280 MiB of images a second, whose emptied blocks go back at once).
// Now each slot written is linked to the image it shows (vka_img.slots; an image swapped in place gives the list to the struct that takes its old VkImage). An image that
// goes with slots still showing it waits here (g_ghost) until the submissions that could use it (the fence it would have been destroyed after) are done: the next
// vka_tex_prepare then writes those slots null (robustness2's nullDescriptor: reads give 0) and the image goes after every submission begun before that write. Slots written
// again meanwhile (the ID registered anew, its image made again) have left the list. A submission that uses the texture rightly never sees the null: it is done by then.
// Cost: an image of the pool gives its memory back about one submission queue later. Caller of all of these holds g_tmu
static VkDescriptorSet g_set;
typedef struct { vka_img *im; int next, prev; } slot_ent;   // slot key: 2 * ID, + 1 for the storage image table; next / prev: 1 + key, 0 = none
static slot_ent *g_slot; static int g_slotcap;
typedef struct { vka_img *im; uint64_t fence; } ghost_ent;
static ghost_ent *g_ghost; static int g_nghost, g_ghostcap;
static int g_slot_batch;   // threads whose pool writes wait in a batch while g_tmu is let go (vka_tex_lazy_make)
static uint64_t g_slot_st[4];   // slots written null, images that waited, their bytes, the most waiting at once
static int slot_null_on(void) { static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_SLOT_NULL", 1) != 0 && V.null_desc;
    VLOG("texture pool slots of images that go are written null before their memory goes back (DM_VK_SLOT_NULL): %s", v ? "on" : V.null_desc ? "off" : "off (no null descriptors)"); } return v; }
static void slot_unlink(int k) {
    slot_ent *e = &g_slot[k]; if (!e->im) return;
    if (e->prev) g_slot[e->prev - 1].next = e->next; else e->im->slots = e->next;
    if (e->next) g_slot[e->next - 1].prev = e->prev;
    *e = (slot_ent){0};
}
static void slot_show(int id, int img, vka_img *im) {   // the slot's descriptor names im's image from the write being made
    if (!slot_null_on() || id < 0) return;
    const int k = 2 * id + (img != 0);
    if (k >= g_slotcap) {
        int c = g_slotcap ? g_slotcap : 8192; while (c <= k) c *= 2;
        slot_ent *n = realloc(g_slot, (size_t)c * sizeof *n); if (!n) { VRED_ONCE("texture pool slots: out of memory: a slot may name an image that goes"); return; }
        memset(n + g_slotcap, 0, (size_t)(c - g_slotcap) * sizeof *n); g_slot = n; g_slotcap = c;
    }
    if (g_slot[k].im == im) return;
    slot_unlink(k);
    g_slot[k] = (slot_ent){im, im->slots, 0};
    if (im->slots) g_slot[im->slots - 1].prev = k + 1;
    im->slots = k + 1;
}
static void slots_move(vka_img *from, vka_img *to) {   // to holds from's VkImage now (an image swapped in place)
    for (int k = from->slots; k; k = g_slot[k - 1].next) g_slot[k - 1].im = to;
    to->slots = from->slots; from->slots = 0;
}
static void img_dying(vka_img *im) { if (im->bytes && im->m.blk && !im->dying) { im->dying = im->bytes; atomic_fetch_add(&g_dying, im->bytes); } }
// img_destroy once fence is done, and no pool slot shows it
static void img_after(uint64_t fence, vka_img *im) {
    for (vka_img *z = im->zold; z; z = z->zold) while (z->slots) { const int k = z->slots - 1; slot_show(k >> 1, k & 1, im); }   // (the images it left while held go with it)
    if (im->slots) {
        if (g_nghost == g_ghostcap) { const int c = g_ghostcap ? 2 * g_ghostcap : 256; ghost_ent *n = realloc(g_ghost, (size_t)c * sizeof *n); if (n) { g_ghost = n; g_ghostcap = c; } }
        if (g_nghost < g_ghostcap) {
            g_ghost[g_nghost++] = (ghost_ent){im, fence}; g_slot_st[1]++; g_slot_st[2] += im->m.size;
            if ((uint64_t)g_nghost > g_slot_st[3]) g_slot_st[3] = (uint64_t)g_nghost;
            return;
        }
        VRED_ONCE("texture pool slots: out of memory: an image goes while a slot names it");
        while (im->slots) slot_unlink(im->slots - 1);
    }
    vka_after_n(fence, img_destroy, im, "img_destroy");
}
// vka_tex_prepare, its pool writes made (the recording thread, before the submission's first draw)
static void ghosts_pass(void) {
    if (!g_nghost || g_slot_batch) return;
    enum { BATCH = 64 }; VkWriteDescriptorSet w[BATCH]; static const VkDescriptorImageInfo null_ii = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL}; int nw = 0, keep = 0;
    const uint64_t done = vka_done(), before = vka_worker_on() ? vka_rp_last_commit() : vka_t_fence ? vka_t_fence - 1 : vka_fence_last();   // before: the submissions begun before this one
    // (vka_t_fence is set by vka_rp_exec, after this: here it still names the submission before, whose fence less 1 left that one out)
    static ghost_ent *go; static int gocap; int ngo = 0;
    if (gocap < g_nghost) { ghost_ent *n = realloc(go, (size_t)g_ghostcap * sizeof *n); if (!n) return; go = n; gocap = g_ghostcap; }
    for (int i = 0; i < g_nghost; i++) {
        ghost_ent e = g_ghost[i];
        if (e.im->slots && e.fence > done) { g_ghost[keep++] = e; continue; }
        while (e.im->slots) {
            const int k = e.im->slots - 1; slot_unlink(k); g_slot_st[0]++;
            if (eden_gpu_mem_note) eden_gpu_mem_note("slot_null", 0, 0, e.im->serial, (unsigned long long)k);   // (k: 2 * the ID, + 1 for a storage image)
            w[nw++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = k & 1 ? NVN_DIRECT_POOL_IMAGE_BINDING : 0, .dstArrayElement = (uint32_t)(k >> 1), .descriptorCount = 1,
                                             .descriptorType = k & 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &null_ii};
            if (nw == BATCH) { vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL); nw = 0; }
        }
        if (before > e.fence) e.fence = before;   // (a submission begun before the write may have read the slot as it was)
        go[ngo++] = e;
    }
    g_nghost = keep;
    if (nw) vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL);
    for (int i = 0; i < ngo; i++) { img_dying(go[i].im); vka_after_n(go[i].fence, img_destroy, go[i].im, "img_destroy"); }
    static uint64_t next; const uint64_t f = vka_done();
    if (f >= next) { next = f + 3000;
        VLOG("texture pool slots (DM_VK_SLOT_NULL): %llu written null as the image they showed went; %llu images waited for it (%llu MiB), %d wait now, %llu at most",
             (unsigned long long)g_slot_st[0], (unsigned long long)g_slot_st[1], (unsigned long long)(g_slot_st[2] >> 20), g_nghost, (unsigned long long)g_slot_st[3]); }
}
// ---------- EglantinePS5: images of released textures go after the submissions that used them (DM_VK_REL_EARLY, live, default 0; headless/main.cpp sets 1 for a sports game) ----------
// An image let go of waits for the last fence reserved, and the game reserves up to a frame ahead of the replay. In run 381 the tennis match's load was a frame
// whose first submission (70729) made 12,195 images in 27.7 s, with 70733 reserved: the menu's images, 1,036 MiB, let go of as it began, waited for a frame
// that waited for their memory, while the GPU had been done with 70728 all along. A release takes effect once the submissions reserved before it are recorded (DM_VK_REL_DEFER);
// its serial is then out of the map, so nothing recorded later finds the image. At a submission's start, before it looks anything up, the ones that can have used it end
// with the last one committed: that fence is waited for (often done: the memory is back at once). As it always was when the game had nothing further reserved.
// As before for: an image referenced from outside this thread once (the present, frame generation, capture: held), residency images, and
// all of them while an upload batch is open or on the GPU that was recorded between submissions (it goes to the queue after that fence). An image still shown by pool slots goes by ghosts_pass, which
// waits for the last one committed too
static __thread uint64_t t_rel_early;   // (vka_tex_sub_first) the fence the images of the releases taking effect wait for; 0: as before
static uint64_t g_rel_e[4];   // (under g_tmu) images let go of so, their bytes, of these the bytes whose fence was done, the bytes let go of at a submission's start that waited as before
static uint64_t rel_fence(const vka_img *im) {
    const uint64_t last = vka_fence_last() + !vka_worker_on();
    if (!t_rel_early || t_rel_early >= last) return last;
    if (im->held || im->holds || im->rs || im->zold) { g_rel_e[3] += im->bytes; return last; }
    g_rel_e[0]++; g_rel_e[1] += im->bytes; if (t_rel_early <= vka_done()) g_rel_e[2] += im->bytes;
    return t_rel_early;
}
static void unref_locked(vka_img *im) {
    tgen_bump(im->uid, 0);
    if (--im->refs) return;
    if (im->ast) adef_forget(im);   // (its decode waited: out of the queue before the image goes)
    if (im->tas) tas_out(im, TA_GONE);   // (EglantinePS5, DM_VK_TEX_ASYNC: its first content waited)
    park_pass(im, 1);   // (EglantinePS5, DM_VK_REL_IDS: the IDs of finalized textures that showed it read the null view)
    // (EglantinePS5: by its place; the list was searched for each image let go of, tens of thousands long in some games)
    if (im->live_i) { const int i = im->live_i - 1; g_live[i] = g_live[--g_nlive]; g_live[i]->live_i = i + 1; im->live_i = 0; memidx_del(im); }
    for (int i = 0; i < g_nbig; i++) if (g_big[i] == im) { g_big[i] = g_big[--g_nbig]; break; }
    g_img_bytes -= im->bytes;
    // (EglantinePS5, DM_VK_GUEST_STAMP: an image made from guest storage, let go of: that storage is read again when it is made anew)
    if (im->from_mem && !im->gpu_owned && !im->vpool && !im->pdead) guest_note(im->mem, im->L.size, 1, 0);
    // (inline replay: after the submission another thread may be recording, whose fence is not reserved yet; TextureFinalize and a present's drop come from other threads)
    if (!im->slots) img_dying(im);   // (else when its slots are written: nothing gives its memory back before the next submission is recorded, so no one waits for it)
    img_after(rel_fence(im), im);
}

// Textures of one memory and shape share an image (one storage, many texture objects: a clear through one and a present through another meet), and so do ones of another
// uncompressed colour format of the same texel size whose formats (storage and view) the image's format list takes: they see the image through views in their own format.
// A texture whose format the list lacks gets its own image of its format, and the pair is learned (Learned view formats, below), so the images made from then on, and in
// the next runs from their first use, take it and are shared. Shared without the format, its views fell back to the image's format (vka_view): a digging game's R11G11B10 HDR target
// over an RGBA8 texture's memory was drawn and sampled as RGBA8 UNORM, and a colour attachment view in another format than the pipeline's rendering format breaks a valid
// usage rule. The split loses a bit-for-bit reinterpretation between the two formats through the memory in that run, which the format list never allowed anyway; it stays
// for the run without DM_TEMP's file, once the table is full, or under DM_VK_VIEW_LEARN=0. Not compressed textures of another format: a view takes only a format of the image's own compatibility class (BC1 and BC4 blocks have one size, as BC3, BC5, BC7 and ASTC 4x4 blocks have, but no view
// reinterprets one as the other), and view learning takes uncompressed pairs only, so a BC4 texture over a BC1 image's memory was sampled through the BC1 view: garbage.
// Such a texture gets its own image, filled from its own storage; what it loses is GPU content passing between the two through the memory, which compressed textures
// (never render targets) do not have
static int img_lists(const vka_img *a, VkFormat v) {   // the image's format list takes views in v (img_create)
    if (v == a->f.vk || v == a->alt || a->any_fmt) return 1;
    for (int k = 0; k < a->nx; k++) if (a->xfmt[k] == v) return 1;
    return 0;
}
static int vl_learn(VkFormat a, VkFormat b, uint32_t w, uint32_t h);
static pthread_mutex_t g_vlmu;
static int same_shape(const vka_img *a, const tex_t *t, const vka_fmt *f, int learn) {   // learn = 0: a diagnostic's question (vka_cap_shared), nothing learned or logged
    if (a->mem != t->mem || a->d.target != t->d.target || a->d.width != t->d.width || a->d.height != t->d.height || a->d.depth != t->d.depth || a->d.levels != t->d.levels || a->d.samples != t->d.samples) return 0;
    if (a->f.vk == f->vk) return a->f.fx == f->fx;   // (EglantinePS5: not an RGB32F texture stored as RGBA32F with an RGBA32F one, fmt_of_slow: their storage is laid out by other texel sizes)
    if (!(a->f.kind == 0 && f->kind == 0 && a->f.bpb == f->bpb && !compressed(&a->f) && !compressed(f))) return 0;
    int lv = img_lists(a, f->vk), lw = img_lists(a, f->view);
    if (lv && lw) return 1;
    if (!learn) return 0;
    pthread_mutex_lock(&g_vlmu);   // (under g_tmu: the order vka_view takes them in)
    int learned = (!lv && vl_learn(a->f.vk, f->vk, a->w, a->h)) | (!lw && f->view != f->vk && vl_learn(a->f.vk, f->view, a->w, a->h));
    pthread_mutex_unlock(&g_vlmu);
    static struct { VkFormat a, b; } seen[16]; static int ns; int k = 0;   // (under g_tmu)
    while (k < ns && !(seen[k].a == a->f.vk && seen[k].b == f->vk)) k++;
    if (k == ns && ns < 16) { seen[ns].a = a->f.vk; seen[ns++].b = f->vk;
        VLOG("textures of VkFormat %d and %d over the same memory (%ux%u): separate images, the first's format list cannot take the second%s", a->f.vk, f->vk, a->w, a->h,
             learned ? " (learned: images of the first format and this size made from now on, and in the next runs, take it and are shared)" : ""); }
    return 0;
}

// ---------- Learned view formats ----------
// Textures of one memory and shape share one image (same_shape) when the image's format list takes their formats: content passes between them through it, whatever the
// operation (draws, copies, clears, presents, write-back). Images keep Adreno's compression with a short format list (own format, sRGB twin) instead of a bare
// MUTABLE_FORMAT, and an image cannot take a new format once made, so the formats are learned: a texture of another format over the memory (same_shape), or a view asked
// in a format outside the list (vka_view: a texture view's own format), records the pair (image format, other format, size), and every image made from then on with that
// format and size takes the other format in its list (MUTABLE_FORMAT; that image loses UBWC). The pairs are kept in $DM_TEMP/vk_view_formats.txt, so the next run makes
// the image right from its first use. Meanwhile the texture gets its own image (same_shape), and a view keeps the fallback to the image's own format ([RED]) for the life
// of an image made before the pair was learned (its views are in use; replacing it would mean rebinding every view and descriptor); so it stays in a run without DM_TEMP,
// once the table is full (64 pairs) or with 4 formats learned for that image format and size (VL_PER_IMAGE).
// A pair is taken (learned, or read from the file) only when both formats are uncompressed colour formats (kind 0-2) of one texel size: a format list may hold only formats
// compatible with the image's, and a bad pair in the file (an older build's, a hand edit) would break that rule on every image of its format in every run. The file is
// written whole (a temporary file renamed over it), so a run that ends while writing leaves the old one. DM_VK_VIEW_LEARN=0: nothing learned or read (views in the image's
// own format, as before)
typedef struct { VkFormat a, b; uint32_t w, h; } vlearn;
enum { NVL = 64 };
static vlearn g_vl[NVL]; static int g_nvl, g_vl_loaded; static char g_vl_path[1024]; static pthread_mutex_t g_vlmu = PTHREAD_MUTEX_INITIALIZER;
enum { VL_PER_IMAGE = 4 };   // learned formats of one image format and size at most   // under g_vlmu
enum { XF_MAX = 8 };   // (EglantinePS5) formats one image takes besides its own at most (vka_img.xfmt): the learned ones, R32_UINT (vl_u32), the ones asked of it (img_refmt)
static int vl_bytes(VkFormat v) {   // bytes per texel of an uncompressed colour (kind 0-2) format of the textures (an image's own format or its sRGB view format), else 0
    for (int nf = 1; nf < 0x100; nf++) {
        fmt_ent e = fmt_ent_of(nf); int bw = 0, bh = 0, bpb;
        if (e.vk == VK_FORMAT_UNDEFINED || !(e.vk == v || (e.srgb && srgb_twin(e.vk) == v))) continue;
        return e.kind <= 2 && (bpb = nvn_fmt_bpb(nf, &bw, &bh)) && bw == 1 && bh == 1 ? bpb : 0;   // (Lichii: integer views too, an adventure game's R32UI shader images of RGBA8 and R11G11B10F targets)
    }
    return 0;
}
static int vl_pair_ok(VkFormat a, VkFormat b) { int n = vl_bytes(a); return n && a != b && n == vl_bytes(b); }
static void vl_save(void) {   // caller holds g_vlmu
    if (!g_vl_path[0]) return;
    char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.%d.tmp", g_vl_path, (int)getpid());
    FILE *f = fopen(tmp, "we"); if (!f) { VRED("learned view formats: cannot write %s (errno %d): the pairs learned now are not kept", tmp, errno); return; }
    for (int i = 0; i < g_nvl; i++) fprintf(f, "%u %u %u %u\n", (unsigned)g_vl[i].a, (unsigned)g_vl[i].b, g_vl[i].w, g_vl[i].h);
    int bad = fflush(f) != 0 || ferror(f); bad |= fclose(f) != 0;
    if (bad || rename(tmp, g_vl_path)) { VRED("learned view formats: cannot write %s (errno %d): the pairs learned now are not kept", g_vl_path, errno); unlink(tmp); }
}
static void vl_load(void) {   // caller holds g_vlmu
    if (g_vl_loaded) return; g_vl_loaded = 1;
    const char *t = getenv("DM_TEMP"); if (!t || !*t) return;
    snprintf(g_vl_path, sizeof g_vl_path, "%s/vk_view_formats.txt", t);
    FILE *f = fopen(g_vl_path, "re"); if (!f) return;
    char ln[128]; int dropped = 0;
    while (g_nvl < NVL && fgets(ln, sizeof ln, f)) {
        unsigned a, b, w, h; char more;
        if (sscanf(ln, "%u %u %u %u %c", &a, &b, &w, &h, &more) != 4 || !w || !h || !vl_pair_ok((VkFormat)a, (VkFormat)b)) { dropped++; continue; }
        int dup = 0, same = 0;
        for (int i = 0; i < g_nvl; i++) { dup |= g_vl[i].a == (VkFormat)a && g_vl[i].b == (VkFormat)b && g_vl[i].w == w && g_vl[i].h == h; same += g_vl[i].a == (VkFormat)a && g_vl[i].w == w && g_vl[i].h == h; }
        if (dup || same >= VL_PER_IMAGE) { dropped++; continue; }
        g_vl[g_nvl++] = (vlearn){(VkFormat)a, (VkFormat)b, w, h};
    }
    fclose(f);
    if (g_nvl || dropped) VLOG("learned view formats %s: %d pairs (images of those formats and sizes take the second format in their format list)%s", g_vl_path, g_nvl,
                               dropped ? "; dropped lines that are not a pair of uncompressed colour formats of one texel size, duplicates and those past 4 for one format and size (the file is written again without them)" : "");
    if (dropped) vl_save();
}
// EglantinePS5 (DM_VK_E5_LIST, live, default 1; 0: as before): an image of 32 bits a texel whose format list ended its compression anyway takes R32_UINT too, what a game
// reads and writes any such texel as. RGB9E5 above all: no game can draw into it but as R32_UINT, and the pair with it is learned from the texture over the image's memory;
// in the next run the two share one image, and the pair with R32_UINT was not there. A sports game's skateboarding: right in run 384t, which learned
// (R11G11B10F, RGB9E5, 2134x1200), and in wrong colours from its first frame in run 385t, which read it. An image without a list, or whose list keeps the compression (its
// sRGB twin, signed or integer formats of the same channels), is left as it is: R32_UINT would end that (RADV: the channels' sizes must agree). g_vlmu is held
static int u32_class(VkFormat v) {   // formats of 32 bits a texel by their channels; 0: another format
    switch (v) {
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: return 1;
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return 2;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_UINT_PACK32: return 3;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return 4;
    case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: return 5;
    case VK_FORMAT_R16G16_SFLOAT: return 6;
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: return 7;
    case VK_FORMAT_R32_SFLOAT: return 8;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return 9;
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: return 10;
    default: return 0;
    }
}
static uint64_t g_u32n;   // images given R32_UINT so
static uint64_t g_rfn[4]; static int g_rfq;   // (DM_VK_VIEW_REMAKE, img_refmt, under g_tmu) images made again; of them at a submission's start; views in their own format meanwhile; refused. g_rfq: images queued
static int vl_u32(VkFormat a, uint32_t w, uint32_t h, VkFormat *out, int n, int max) {
    const int c = u32_class(a); if (!c || !n || a == VK_FORMAT_R32_UINT) return n;
    VkFormat other = VK_FORMAT_UNDEFINED;
    for (int k = 0; k < n; k++) { if (out[k] == VK_FORMAT_R32_UINT) return n; const int o = u32_class(out[k]); if (o && o != c) other = out[k]; }
    if (!other || n >= max || !VKA_ENV("DM_VK_E5_LIST", 1)) return n;
    out[n++] = VK_FORMAT_R32_UINT; g_u32n++;
    static struct { VkFormat a; uint32_t w, h; } seen[32]; static int ns; int k = 0;
    while (k < ns && !(seen[k].a == a && seen[k].w == w && seen[k].h == h)) k++;
    if (k == ns && ns < 32) { seen[ns].a = a; seen[ns].w = w; seen[ns++].h = h;
        VLOG("DM_VK_E5_LIST: images of VkFormat %d (%ux%u) take views in VkFormat %d: R32_UINT is in their format list too", a, w, h, other); }
    return n;
}
static int vl_formats(VkFormat a, uint32_t w, uint32_t h, VkFormat *out, int max) {   // caller holds g_vlmu
    if (!VKA_ENV("DM_VK_VIEW_LEARN", 1)) return 0;
    vl_load(); int n = 0;
    for (int i = 0; i < g_nvl && n < max; i++) if (g_vl[i].a == a && g_vl[i].w == w && g_vl[i].h == h) { int dup = 0; for (int k = 0; k < n; k++) dup |= out[k] == g_vl[i].b; if (!dup) out[n++] = g_vl[i].b; }   // (vl_learn and vl_load keep at most VL_PER_IMAGE a format and size)
    return vl_u32(a, w, h, out, n, max);
}
static int vl_learn(VkFormat a, VkFormat b, uint32_t w, uint32_t h) {   // caller holds g_vlmu; 1 = new
    if (!VKA_ENV("DM_VK_VIEW_LEARN", 1) || !vl_pair_ok(a, b)) return 0;
    vl_load();
    int same = 0;
    for (int i = 0; i < g_nvl; i++) { if (g_vl[i].a == a && g_vl[i].b == b && g_vl[i].w == w && g_vl[i].h == h) return 0; same += g_vl[i].a == a && g_vl[i].w == w && g_vl[i].h == h; }
    if (g_nvl == NVL || same >= VL_PER_IMAGE) {
        static int nr; if (nr++ < 4) VRED("learned view formats: VkFormat %d as a view of VkFormat %d (%ux%u) not learned: %s", b, a, w, h, same >= VL_PER_IMAGE ? "that image format and size has 4 already" : "the table is full (64 pairs)");
        return 0;
    }
    g_vl[g_nvl++] = (vlearn){a, b, w, h};
    vl_save();
    return 1;
}

static VkImageViewType view_type(int target, uint32_t layers) {
    switch (target) {
    case NVN_TEXTURE_TARGET_1D: return VK_IMAGE_VIEW_TYPE_2D; case NVN_TEXTURE_TARGET_1D_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;   // one-row 2D images (img_create)
    case NVN_TEXTURE_TARGET_3D: return VK_IMAGE_VIEW_TYPE_3D;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case NVN_TEXTURE_TARGET_CUBEMAP: return layers >= 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: return layers >= 12 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}

uint64_t nvn_pool_live(const void *pool, unsigned *flags, int *sparse); void nvn_pool_use(int on);   // hle_nvn.c: the replay reads a texture's pool only through it (the game may have finalized it)
uint64_t nvn_pool_fin(void);
static int pool_sparse(const void *pool) { int sp = 0; return pool && nvn_pool_live(pool, NULL, &sp) && sp; }
static unsigned pool_flags(const void *pool) { unsigned f = 0; nvn_pool_live(pool, &f, NULL); return f; }
uint64_t nvn_sparse_gen(void); uint64_t nvn_sparse_copy(const void *pool, void *dst, uint64_t a, uint64_t n);
uint64_t nvn_sparse_discard(const void *pool, uint64_t a, uint64_t n);   // (EglantinePS5) hle_nvn.c
uint64_t eden_guest_discarded(void);
// EglantinePS5: DM_VK_SPARSE_DISCARD (default 1 on the PS5): a sparse texture's pages, once uploaded into its residency image, are released (their content is
// the GPU's from then on: the game writes them when it streams and never reads them). A racing game's terrain arrays held as much game memory as their tiles
// held GPU memory (~1.3 GiB at full detail). A later upload then copies only the tiles whose pages changed, and the image is never made again from storage
static int sparse_discard_on(void) {
    static int v = -1;
#if defined(__PROSPERO__)
    if (v < 0) v = VKA_ENV("DM_VK_SPARSE_DISCARD", 0);   // (off until it releases: the first runs released ~0 MiB and were slower)
#else
    if (v < 0) v = VKA_ENV("DM_VK_SPARSE_DISCARD", 0);
#endif
    return v;
}   // hle_nvn.c: sparse virtual pools
int nvn_sparse_since(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp); void nvn_sparse_protect(const void *pool, uint64_t a, uint64_t n);
int nvn_sparse_since_img(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp);   // (EglantinePS5: the same answer, for a texture's whole range: its walk memoized)
int nvn_sparse_any(const void *pool, uint64_t a, uint64_t n); int nvn_sparse_mapped(const void *pool, uint64_t a, uint64_t n);
uint64_t nvn_sparse_tile_phys(const void *pool, uint64_t a);   // (EglantinePS5, hle_nvn.c) the physical memory behind a 64 KiB tile: 0 none, 1 not one run, else its first page
static void upload(vka_img *im, const tex_t *t, VkCommandBuffer cb);
static uint64_t g_rows_up;   // bytes of partial row re-uploads (upload_rows_tracked)

