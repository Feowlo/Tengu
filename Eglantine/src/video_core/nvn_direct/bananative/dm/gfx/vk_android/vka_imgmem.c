// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// Image memory: small images share 64 MiB blocks instead of a VkDeviceMemory each (android/PORTING.md, NVN → Vulkan replay, Textures).
// Every image had a dedicated allocation of its own. Beside the placed pool segments (vka_mem.c) that runs into the device's maxMemoryAllocationCount: a racing game's
// image allocations all failed from about 2,300 images on (beside 1,732 segments, "-2; 262 MiB in images", small images too), and a digging game keeps about 7,200.
// The count problem is thousands of small images, so only an image under VKA_IMEM_MAX (4 MiB) whose memory requirements neither require nor prefer a dedicated allocation
// (VkMemoryDedicatedRequirements) takes space in a block of its memory type: exactly the 256-byte units its size needs, at its alignment, first fit (vka_extents.h). Larger
// images, the ones the driver wants dedicated, every image with DM_VK_IMGMEM=0, and an image whose block could not be allocated keep a dedicated allocation as before.
// Linear images (tex_sparse.inc thin_linear) lie in the blocks too, but only where bufferImageGranularity, which keeps them
// apart from the optimal ones, is at most a unit.
// Memory overhead: block space no image uses is committed memory too (the "free in blocks" of the stats line), which matters to a game near the low-memory killer (a digging game:
// 8.07 GB RSS, killed at about 9.2 GB); an earlier version rounded every image up to a power of two (a third more for mipped textures, up to half for 8-16 MiB ones).
// Lifetime: as before, an image's memory is given back in img_destroy, which runs once the GPU is done with the image (vka_after), after vkDestroyImage. A block with no image
// left is freed, except one empty block a memory type keeps for the next images. The 64 MiB vkAllocateMemory runs outside the lock (other threads' allocations and frees go on).
// Large never-written GPU-content images instead alias one zeroed allocation per create info (vka_imem_bind_zero; vka_tex.c "Zero-shared images")
#if defined(__ANDROID__)
#include "vka.h"
#include "vka_extents.h"
#include "vka_zshare.h"
#include <stdlib.h>
#include <time.h>

#define UNIT 256ull
#define BLOCK (64ull << 20)
// Images of at least VKA_IMEM_MAX keep their own allocation. EglantinePS5: 48 MiB (DM_VK_IMEM_MAX_MB; was 4; at 16 the 20-43 MiB images of the race still waited 140-670 ms): on PS5 an allocation the kernel has no free memory for
// waits while the memory service packs guest memory (radv_ps5_memory_alloc -> eden_memory_recover), 40-950 ms on the replay thread; a racing game's race start
// made 4-8 MiB images dedicated at those costs (17 slow allocations, 2.5 s, in one lap). In a block they take space a spare block already has (below)
static uint64_t imem_max(void) { static uint64_t v; if (!v) { int mb = VKA_ENV("DM_VK_IMEM_MAX_MB", 48); v = (uint64_t)(mb < 1 ? 1 : mb > 63 ? 63 : mb) << 20; } return v; }
#define VKA_IMEM_MAX imem_max()
typedef struct iblock { struct iblock *next; VkDeviceMemory dm; uint32_t type; uint64_t bytes; vke_list free; uint32_t left[BLOCK >> 21]; } iblock;   // (bytes, EglantinePS5: BLOCK, or a small block's, DM_VK_IMEM_SMALL_MB; left: when each 2 MiB piece's last image went, ms, DM_VK_IMEM_WARM)
static iblock *g_blocks[VK_MAX_MEMORY_TYPES];
static pthread_mutex_t g_imu = PTHREAD_MUTEX_INITIALIZER;
// Stats (under g_imu): blocks, images in blocks (count, units' bytes, the images' own sizes), dedicated allocations (count, bytes), blocks freed, block allocations that failed
static struct { uint64_t blocks, block_bytes, small, small_bytes, runs, run_bytes, req_bytes, ded, ded_bytes, freed, fail, spares, cold, warm; } S;   // (small, EglantinePS5: of blocks, the small ones there now; small_bytes: theirs)
// EglantinePS5: vkAllocateMemory timed (blocks and dedicated): [0] calls, [1] ns, [2] failed calls, [3] ns of the failed ones (vka_exec.c's slow-submission lines)
static _Atomic uint64_t g_at[4];
void vka_imem_alloc_steps(uint64_t o[4]) { for (int i = 0; i < 4; i++) o[i] = g_at[i]; }
static VkResult alloc_t(const VkMemoryAllocateInfo *ai, VkDeviceMemory *dm) {
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
    VkResult r = vk.vkAllocateMemory(V.dev, ai, NULL, dm);
    clock_gettime(CLOCK_MONOTONIC, &b); uint64_t ns = (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec));
    g_at[0]++; g_at[1] += ns; if (r) { g_at[2]++; g_at[3] += ns; }
    vka_hitch_leaf(VKA_H_IMGMEM, ns, ai->allocationSize);   // (EglantinePS5: the hitch report, vka.h; eden_memory_recover's packing is inside it on PS5)
    if (r || ns > 50000000) { void vka_tex_mem_pressure(void); vka_tex_mem_pressure(); }   // (EglantinePS5: textures made smaller for a while, vka_tex.c)
    if (ns > 20000000) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64)
        VLOG("slow image memory allocation: %.1f MiB (%s), type %u: %.1f ms, result %d", ai->allocationSize / 1048576.0, ai->pNext ? "dedicated" : "block", ai->memoryTypeIndex, ns / 1e6, r); }
    return r;
}

// Shared memory for the image (it fits a block): 1, or 0 (a dedicated allocation)
static int sharable(VkImage img, uint32_t type, const VkMemoryRequirements *mr) {
    if (!VKA_ENV("DM_VK_IMGMEM", 1) || mr->size >= VKA_IMEM_MAX || mr->alignment > VKA_IMEM_MAX || type >= VK_MAX_MEMORY_TYPES || BLOCK > V.max_alloc
        || !vk.vkGetImageMemoryRequirements2) return 0;
    VkMemoryDedicatedRequirements dr = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 r2 = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dr};
    VkImageMemoryRequirementsInfo2 ri = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, NULL, img};
    vk.vkGetImageMemoryRequirements2(V.dev, &ri, &r2);
    return !dr.prefersDedicatedAllocation && !dr.requiresDedicatedAllocation;
}
static VkResult dedicated(VkImage img, uint32_t type, const VkMemoryRequirements *mr, vka_imem *m) {   // as before: one allocation for the image
    VkMemoryDedicatedAllocateInfo dai = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = img};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &dai, .allocationSize = mr->size, .memoryTypeIndex = type};
    VkResult r;
    if ((r = alloc_t(&ai, &m->dm))) { m->dm = VK_NULL_HANDLE; return r; }
    if ((r = vk.vkBindImageMemory(V.dev, img, m->dm, 0))) { vk.vkFreeMemory(V.dev, m->dm, NULL); m->dm = VK_NULL_HANDLE; return r; }
    m->size = mr->size;
    pthread_mutex_lock(&g_imu); S.ded++; S.ded_bytes += mr->size; pthread_mutex_unlock(&g_imu);
    return VK_SUCCESS;
}
// EglantinePS5: spare blocks. A memory type that has blocks keeps one empty block ready, allocated by a thread of its own (vk-imem) when an image took space in the
// last empty one, so the replay thread finds room without allocating (and without waiting for the memory service) unless the spare is not made yet (DM_VK_IMEM_SPARE=0: off)
static pthread_mutex_t g_spmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_spcv = PTHREAD_COND_INITIALIZER;
static uint32_t g_spare_want; static int g_sp_up;   // memory types to look at (under g_spmu); the thread started
static int spare_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_IMEM_SPARE", 1) != 0; return v; }
static VkResult alloc_t(const VkMemoryAllocateInfo *ai, VkDeviceMemory *dm);
static void sp_wake(void) { pthread_mutex_lock(&g_spmu); pthread_cond_broadcast(&g_spcv); pthread_mutex_unlock(&g_spmu); }
static void *sp_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-imem");
    for (;;) {
        pthread_mutex_lock(&g_spmu); while (!g_spare_want && !vka_leaving()) pthread_cond_wait(&g_spcv, &g_spmu);
        uint32_t want = g_spare_want; g_spare_want = 0; pthread_mutex_unlock(&g_spmu);
        if (vka_leaving()) break;
        for (uint32_t type = 0; type < VK_MAX_MEMORY_TYPES; type++) {
            if (!(want >> type & 1)) continue;
            pthread_mutex_lock(&g_imu); int empties = 0; for (iblock *x = g_blocks[type]; x; x = x->next) empties += vke_empty(&x->free); pthread_mutex_unlock(&g_imu);
            if (empties || vka_pool_rise() == 2) continue;   // (EglantinePS5, DM_VK_POOL_RISE: 64 MiB no image needs yet are not taken under the pool's floor)
            iblock *nb = calloc(1, sizeof *nb);
            VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = BLOCK, .memoryTypeIndex = type};
            if (!nb || !vke_init(&nb->free, (uint32_t)(BLOCK / UNIT)) || alloc_t(&ai, &nb->dm)) { if (nb) { vke_fini(&nb->free); free(nb); } pthread_mutex_lock(&g_imu); S.fail++; pthread_mutex_unlock(&g_imu); continue; }
            nb->type = type; nb->bytes = BLOCK;
            // At the list's end: first fit fills the older blocks first, and the spare is taken only when they are full (at the head every new image went to the
            // newest block, which made the next spare at once: 92 blocks, 4.2 GiB of them free)
            pthread_mutex_lock(&g_imu); iblock **pp = &g_blocks[type]; while (*pp) pp = &(*pp)->next; *pp = nb; S.blocks++; S.block_bytes += BLOCK; S.spares++; pthread_mutex_unlock(&g_imu);
        }
    }
    return NULL;
}
static void spare_ask(uint32_t type) {   // (caller holds g_imu: an image took space in an empty block of the type)
    if (!spare_on() || type >= VK_MAX_MEMORY_TYPES) return;
    pthread_mutex_lock(&g_spmu);
    if (!g_sp_up) { g_sp_up = vka_thread(sp_main, NULL, sp_wake) ? -1 : 1; if (g_sp_up < 0) VRED("image memory: no thread for spare blocks: allocated on the replay thread"); }
    if (g_sp_up > 0) { g_spare_want |= 1u << type; pthread_cond_broadcast(&g_spcv); }
    pthread_mutex_unlock(&g_spmu);
}
static int took(iblock *b, int was_empty, int64_t u, uint32_t n, const VkMemoryRequirements *mr, vka_imem *m) {
    if (was_empty && b->bytes == BLOCK) spare_ask(b->type);
    S.runs++; S.run_bytes += n * UNIT; S.req_bytes += mr->size;
    m->dm = b->dm; m->off = (uint64_t)u * UNIT; m->blk = b; m->units = n; m->size = mr->size;
    return 1;
}

static int take(iblock *b, uint32_t n, uint32_t al, const VkMemoryRequirements *mr, vka_imem *m) {   // n units of b (caller holds g_imu): 1, or 0 when they do not fit
    const int was_empty = vke_empty(&b->free);
    const int64_t u = vke_alloc(&b->free, n, al);
    return u < 0 ? 0 : took(b, was_empty, u, n, mr, m);
}
// EglantinePS5 (DM_VK_IMEM_FIT, live, default 1; 0: the first place with room, as before): the driver takes a block's memory in granules of 2 MiB and gives back those no image is
// on, so a block's free space costs memory only where it lies beside images. First fit put a small image at the start of a free run as readily as into a gap: a granule more taken
// from the pool (or asked back from it, a wait on the replay thread when it is empty) with gaps left elsewhere. With 1 an image goes where it takes the fewest new granules, the
// oldest block first among equals; one that takes none ends the search
enum { GRAN = (int)((2ull << 20) / UNIT) };
// EglantinePS5 (DM_VK_IMEM_WARM, live, default 0: all pieces without an image alike, as before): of those pieces the driver gives back only the ones left alone for
// RADV_PS5_TRIM_QUARANTINE_MS (10 s). One its last image left sooner is memory still held, which an image takes for nothing, but the search above gave it no preference: a new image
// took a piece already given back (new memory from the pool) while up to 412 MiB just left by others stood unused beside it (run 447: 3,114 MiB given back and 2,536
// taken again; run 444: 1,510 and 1,256). With 1 a piece still held counts half. Off: with made-up loads of images it
// saved 0 to 2% of the blocks' memory, not measured in a game yet. The space is an image's again as soon as before: the GPU is done with the one that left it (img_destroy)
static uint32_t warm_hold(void) { static uint32_t v; if (!v) { const char *e = getenv("RADV_PS5_TRIM_QUARANTINE_MS"); const long ms = e && *e ? strtol(e, NULL, 10) : 2000; v = ms > 0 ? (uint32_t)ms : 1; } return v; }
static uint32_t imem_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)((uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u); }
static void count_pieces(const iblock *b, uint32_t u, uint32_t n, uint32_t now) {   // (before u's units are taken) the pieces without an image they are on, for the stats line
    for (uint32_t i = 0; i < b->free.nf; i++) {
        const uint64_t a = b->free.f[i].a, e = a + b->free.f[i].n;
        if (a > u || e < (uint64_t)u + n) continue;
        for (uint64_t g = u / GRAN; g <= ((uint64_t)u + n - 1) / GRAN; g++) if (g * GRAN >= a && (g + 1) * GRAN <= e) { if (vke_warm(b->left, g, now, warm_hold())) S.warm++; else S.cold++; }
        return;
    }
}
// What the blocks hold in pieces left within that time: the driver gives them back within it, unless an image takes them first. For the memory service's keeper
// (src/guest_memory_service.inc, EDEN_SWAP_COUNT_HELD); the last answer while another thread is at the blocks (never waits)
unsigned long long vka_imem_held(void) {
    static _Atomic unsigned long long last;
    if (pthread_mutex_trylock(&g_imu)) return last;
    const uint32_t now = imem_ms(); unsigned long long c = 0;
    for (int t = 0; t < VK_MAX_MEMORY_TYPES; t++) for (const iblock *b = g_blocks[t]; b; b = b->next) c += vke_whole_warm(&b->free, GRAN, b->left, now, warm_hold());
    pthread_mutex_unlock(&g_imu);
    return last = c * (GRAN * UNIT);
}
static int take_any(uint32_t type, uint32_t n, uint32_t al, const VkMemoryRequirements *mr, vka_imem *m) {   // (caller holds g_imu)
    if (!VKA_ENV("DM_VK_IMEM_FIT", 1)) {
        for (iblock *b = g_blocks[type]; b; b = b->next) if (take(b, n, al, mr, m)) return 1;
        return 0;
    }
    iblock *at = NULL; int64_t u = -1; uint32_t cost = UINT32_MAX;
    const uint32_t least = n > 2 * (GRAN - 1) ? (n - 2 * (GRAN - 1) + GRAN - 1) / GRAN : 0;   // (no place can take fewer)
    const int by_warm = VKA_ENV("DM_VK_IMEM_WARM", 0) != 0; const uint32_t now = imem_ms();
    for (iblock *b = g_blocks[type]; b && cost > least; b = b->next) { const int64_t f = by_warm ? vke_fit_warm(&b->free, n, al, GRAN, b->left, now, warm_hold(), &cost) : vke_fit(&b->free, n, al, GRAN, &cost); if (f >= 0) at = b, u = f; }
    if (!at) return 0;
    const int was_empty = vke_empty(&at->free);
    count_pieces(at, (uint32_t)u, n, now);
    return vke_take_at(&at->free, (uint32_t)u, n) < 0 ? 0 : took(at, was_empty, u, n, mr, m);
}

// EglantinePS5: a bind into a block the driver refused (DM_VK_IMEM_BIND_RECOVER, live, default 1; 0: refused as before). The PS5 driver gives back the 2 MiB granules of an
// allocation no resource is bound over (tools/patch-radv-trim.py, radv_ps5_eden_trim, asked first by every recovery of the memory service), and a later bind over such a
// granule takes a new 2 MiB piece of the pool, or fails with VK_ERROR_OUT_OF_DEVICE_MEMORY "so the app recovers memory and binds again". The replay did not: a block's free
// space and the empty spare block (vk-imem, below) are given back once unused for RADV_PS5_TRIM_QUARANTINE_MS, so with the pool empty an image that fit in a block was
// refused without any allocation and its texture read as unbound (a racing game, bench-pa-1p: a 21 MiB image refused with 272 MiB free in the blocks, "memory alloc 0"
// in the frame; "out of image memory ... 0 idle images let go of"). The memory service is asked for the image's bytes and 16 MiB more (what the driver's own allocations ask,
// tools/patch-radv-pieces.py), and the bind is tried again once
size_t eden_memory_recover(size_t bytes) __attribute__((weak));   // (src/guest_memory_service.inc: the driver trim, then packing; waits for the packing lock)
static _Atomic uint64_t g_bref[3];   // binds refused, bound after the recovery, still refused
static VkResult bind_recover(VkImage img, const VkMemoryRequirements *mr, const vka_imem *m) {
    atomic_fetch_add_explicit(&g_bref[0], 1, memory_order_relaxed);
    if (!VKA_ENV("DM_VK_IMEM_BIND_RECOVER", 1) || !eden_memory_recover) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    const uint64_t h0 = vka_hitch_begin();
    const size_t got = eden_memory_recover((size_t)mr->size + ((size_t)16 << 20));
    VkResult r = got ? vk.vkBindImageMemory(V.dev, img, m->dm, m->off) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    vka_hitch_end(VKA_H_BINDREC, h0, r ? 0 : mr->size);
    atomic_fetch_add_explicit(&g_bref[r ? 2 : 1], 1, memory_order_relaxed);
    { void vka_tex_mem_pressure(void); vka_tex_mem_pressure(); }   // (textures made smaller for a while, vka_tex.c, as after a slow allocation)
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 24)
        VLOG("image memory: a bind of %.1f MiB into a block refused by the driver (its granules given back, the pool empty): %.0f MiB recovered, %s (%llu refused so far, %llu bound after a recovery)",
             mr->size / 1048576.0, got / 1048576.0, r ? "refused again" : "bound", (unsigned long long)atomic_load(&g_bref[0]), (unsigned long long)atomic_load(&g_bref[1]));
    return r;
}

// EglantinePS5 (DM_VK_POOL_WAIT_MS, live, default 30; 0: off): under the pool's floor (vka_pool_rise 2) no block has room for the image, and a new one is 64 MiB more.
// Images let go of keep their space until the GPU is done with them, and an adventure game's area change lets go of ~700 MiB of targets a second (run 371: 549 of them,
// 2,795 MiB, between the 401.9 and 411.9 s lines). So the thread waits, that long at most, for the submissions already on the queue, and takes the space they give
// back. No wait when what is on its way back is less than the image, or within 200 ms of the last one (1 s after one that brought nothing: what it waits for may need
// a lock the caller holds). The memory of the images is given back by threads that take none of the caller's locks (img_destroy)
static _Atomic uint64_t g_pw[3];   // waits, their ns, those that brought room
static int pool_wait_take(uint32_t type, uint32_t n, uint32_t al, const VkMemoryRequirements *mr, vka_imem *m) {
    static _Atomic uint64_t next_ns;
    const int ms = VKA_ENV("DM_VK_POOL_WAIT_MS", 30);
    if (ms <= 0 || vka_tex_dying() < mr->size || vka_pool_rise() != 2) return 0;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t t0 = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; uint64_t end = t0 + (uint64_t)ms * 1000000ull;
    if (t0 < atomic_load_explicit(&next_ns, memory_order_relaxed)) return 0;
    int got = 0; uint64_t t = t0;
    uint64_t vka_fence_posted(void);   // (vka_dev.c)
    // (Nothing on the queue: what is let go of waits for submissions not recorded yet, this thread's own first. Only the frees vk-after is at: run 381's 23 waits of 30 ms brought nothing)
    if (vka_fence_posted() <= vka_done()) { if (end > t0 + 3000000ull) end = t0 + 3000000ull; }
    else (void)vka_wait_done(vka_fence_posted(), (uint64_t)ms * 1000000ull);
    for (;;) {   // (the frees run on vk-after, a moment after their fence)
        pthread_mutex_lock(&g_imu);
        got = take_any(type, n, al, mr, m);
        pthread_mutex_unlock(&g_imu);
        clock_gettime(CLOCK_MONOTONIC, &ts); t = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        if (got || t >= end || vka_tex_dying() < mr->size) break;
        const struct timespec nap = {0, 500000}; nanosleep(&nap, NULL);
    }
    atomic_store_explicit(&next_ns, t + (got ? 200000000ull : 1000000000ull), memory_order_relaxed);
    atomic_fetch_add_explicit(&g_pw[0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_pw[1], t - t0, memory_order_relaxed); if (got) atomic_fetch_add_explicit(&g_pw[2], 1, memory_order_relaxed);
    static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 24)
        VLOG("image memory: under the pool's floor and no room in the blocks for %.1f MiB: waited %.1f ms for images the GPU still used (DM_VK_POOL_WAIT_MS): %s", mr->size / 1048576.0, (t - t0) / 1e6, got ? "room" : "none, a new block");
    return got;
}

// EglantinePS5 (DM_VK_IMEM_SMALL_MB, live, default 8; 0: 64 MiB blocks always, as before; only where DM_VK_POOL_RISE is on, an adventure game): under the pool's
// floor (vka_pool_rise 2: DM_VK_POOL_CRITICAL_MIB) a block of 64 MiB is a quarter of all that is left, taken for one image of some hundred KiB, or it is refused:
// run 375 had 6,521 refused, 22 of them after 2.3 s each on the replay thread, and every one of those images then took an allocation of its own. There a new block
// is this size, for images of at most half of it; a larger image has its own allocation at once, without asking for 64 MiB first. The blocks already there are
// looked through first, as always. A small block goes back as soon as it is empty
static uint64_t small_block(void) { const int mb = VKA_ENV("DM_VK_IMEM_SMALL_MB", 8); return mb <= 0 || vka_pool_rise() != 2 ? 0 : (uint64_t)(mb < 2 ? 2 : mb > 32 ? 32 : mb) << 20; }
// The image's memory (type: the memory type the caller picked from mr's memoryTypeBits): space in a block, or a dedicated allocation as before; bound to the image.
// VK_SUCCESS, or the Vulkan error with nothing allocated
VkResult vka_imem_bind(VkImage img, uint32_t type, const VkMemoryRequirements *mr, vka_imem *m) {
    memset(m, 0, sizeof *m);
    if (!sharable(img, type, mr)) return dedicated(img, type, mr, m);
    uint32_t n = (uint32_t)((mr->size + UNIT - 1) / UNIT), al = mr->alignment > UNIT ? (uint32_t)(mr->alignment / UNIT) : 1;
    if (al & (al - 1)) return dedicated(img, type, mr, m);   // (Vulkan alignments are powers of two)
    pthread_mutex_lock(&g_imu);
    int got = take_any(type, n, al, mr, m);
    pthread_mutex_unlock(&g_imu);
    if (!got) got = pool_wait_take(type, n, al, mr, m);   // (EglantinePS5)
    if (!got) {   // a new block, allocated without the lock; another thread may have added one meanwhile, which is tried first
        const uint64_t sb = small_block(), bb = sb ? sb : BLOCK;   // (EglantinePS5, DM_VK_IMEM_SMALL_MB)
        if (sb && (mr->size * 2 > sb || mr->alignment > sb)) return dedicated(img, type, mr, m);
        iblock *nb = calloc(1, sizeof *nb);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = bb, .memoryTypeIndex = type};
        int ok = nb && vke_init(&nb->free, (uint32_t)(bb / UNIT)) && !alloc_t(&ai, &nb->dm);
        if (nb && !ok) nb->dm = VK_NULL_HANDLE;
        pthread_mutex_lock(&g_imu);
        got = take_any(type, n, al, mr, m);
        if (!got && ok) { nb->type = type; nb->bytes = bb; iblock **pp = &g_blocks[type]; while (*pp) pp = &(*pp)->next; *pp = nb; S.blocks++; S.block_bytes += bb; if (sb) { S.small++; S.small_bytes += bb; } got = take(nb, n, al, mr, m); nb = NULL; }   // (at the end, as the spares)
        if (!ok) S.fail++;
        pthread_mutex_unlock(&g_imu);
        if (nb) { if (nb->dm) vk.vkFreeMemory(V.dev, nb->dm, NULL); vke_fini(&nb->free); free(nb); }   // not needed (another thread's block had room) or not allocated
        if (!got) return dedicated(img, type, mr, m);   // the block could not be allocated: this image as before
    }
    VkResult r;
    if ((r = vk.vkBindImageMemory(V.dev, img, m->dm, m->off)) == VK_ERROR_OUT_OF_DEVICE_MEMORY) r = bind_recover(img, mr, m);
    if (r) { vka_imem_free(m); return r; }
    return VK_SUCCESS;
}

// Zero-shared memory (vka_zshare.h; vka_tex.c "Zero-shared images"): the image is bound at offset 0 of the allocation its key names, made (size mr->size, type) at the key's
// first image. *fresh: 1 when this call made it (the caller counts its bytes once). VK_SUCCESS, or the Vulkan error with nothing bound (the caller binds the image as before).
// An image the driver requires a dedicated allocation for is refused (VK_ERROR_FEATURE_NOT_PRESENT): a dedicated allocation names one image
static vkz_tab Z;
VkResult vka_imem_bind_zero(VkImage img, uint32_t type, const VkMemoryRequirements *mr, const void *key, uint32_t klen, vka_imem *m, int *fresh) {
    memset(m, 0, sizeof *m); *fresh = 0;
    if (klen > VKZ_KEY) return VK_ERROR_FEATURE_NOT_PRESENT;
    if (vk.vkGetImageMemoryRequirements2) {
        VkMemoryDedicatedRequirements dr = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 r2 = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dr};
        VkImageMemoryRequirementsInfo2 ri = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, NULL, img};
        vk.vkGetImageMemoryRequirements2(V.dev, &ri, &r2);
        if (dr.requiresDedicatedAllocation) return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    pthread_mutex_lock(&g_imu);
    int i = vkz_ref(&Z, key, klen);
    VkDeviceMemory dm = i >= 0 ? (VkDeviceMemory)(uintptr_t)Z.e[i].h : VK_NULL_HANDLE;
    pthread_mutex_unlock(&g_imu);
    VkResult r;
    if (i < 0) {   // the key's first image: its allocation (callers hold vka_tex.c's table lock, so no other image of the key comes meanwhile)
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr->size, .memoryTypeIndex = type};
        const uint64_t h0 = vka_hitch_begin();   // (EglantinePS5: the hitch report's memory alloc, vka.h VKA_H_IMGMEM)
        r = vk.vkAllocateMemory(V.dev, &ai, NULL, &dm);
        vka_hitch_end(VKA_H_IMGMEM, h0, mr->size);
        if (r) return r;
        if ((r = vk.vkBindImageMemory(V.dev, img, dm, 0))) { vk.vkFreeMemory(V.dev, dm, NULL); return r; }
        pthread_mutex_lock(&g_imu); int k = vkz_add(&Z, key, klen, (uint64_t)(uintptr_t)dm, mr->size); pthread_mutex_unlock(&g_imu);
        if (k < 0) { m->dm = dm; return VK_SUCCESS; }   // no room in the table: the allocation is this image's own (size 0: freed outside the stats)
        *fresh = 1;
    } else if ((r = vk.vkBindImageMemory(V.dev, img, dm, 0))) {
        pthread_mutex_lock(&g_imu); vkz_unref(&Z, (uint64_t)(uintptr_t)dm); pthread_mutex_unlock(&g_imu);   // (not the last: the entry's other images hold it)
        return r;
    }
    m->dm = dm; m->size = mr->size; m->z = 1;
    return VK_SUCCESS;
}
uint64_t vka_imem_zbytes(void) { uint64_t b; pthread_mutex_lock(&g_imu); vkz_stats(&Z, NULL, NULL, &b, NULL); pthread_mutex_unlock(&g_imu); return b; }
uint64_t vka_imem_zbytes_nolock(void) { uint64_t b = 0; for (int i = 0; i < Z.n; i++) b += Z.e[i].size; return b; }   // (a log line's value, read without the lock)
void vka_imem_zowned(void) { pthread_mutex_lock(&g_imu); vkz_note_own(&Z); pthread_mutex_unlock(&g_imu); }

// EglantinePS5 (DM_VK_ZERO_KEEP, vka_tex.c img_own): whether m's image is the only one on its zero-shared allocation; and that allocation made its own (a dedicated one)
int vka_imem_zsole(const vka_imem *m) { pthread_mutex_lock(&g_imu); const int r = m->z && vkz_refs(&Z, (uint64_t)(uintptr_t)m->dm) == 1; pthread_mutex_unlock(&g_imu); return r; }
int vka_imem_ztake(vka_imem *m) {
    pthread_mutex_lock(&g_imu);
    const int r = m->z && vkz_take(&Z, (uint64_t)(uintptr_t)m->dm);
    if (r) { m->z = 0; S.ded++; S.ded_bytes += m->size; }
    pthread_mutex_unlock(&g_imu);
    return r;
}

// The memory back (after vkDestroyImage of the image bound to it, once the GPU is done with it)
void vka_imem_free(vka_imem *m) {
    if (!m->dm) return;
    if (m->z) {   // a zero-shared allocation: freed with its last image
        pthread_mutex_lock(&g_imu); int last = vkz_unref(&Z, (uint64_t)(uintptr_t)m->dm); pthread_mutex_unlock(&g_imu);
        if (last < 0) VRED_ONCE("zero-shared image memory given back twice or never taken (left as it is)");
        if (last == 1) vk.vkFreeMemory(V.dev, m->dm, NULL);
        memset(m, 0, sizeof *m); return;
    }
    if (!m->blk) {
        vk.vkFreeMemory(V.dev, m->dm, NULL);
        if (m->size) { pthread_mutex_lock(&g_imu); S.ded--; S.ded_bytes -= m->size; pthread_mutex_unlock(&g_imu); }   // (size 0: an allocation made elsewhere, vka_framegen.c)
        memset(m, 0, sizeof *m); return;
    }
    iblock *b = m->blk, *gone = NULL;
    pthread_mutex_lock(&g_imu);
    int fr = vke_free(&b->free, (uint32_t)(m->off / UNIT), m->units);
    if (fr == -2) VRED_ONCE("image memory block: units %llu+%u given back twice or never given (left as they are)", (unsigned long long)(m->off / UNIT), m->units);
    else if (fr) { VRED_ONCE("image memory block: free extent list not grown, %u units lost to reuse until the block empties", m->units); b->free.used -= m->units; }   // still counted free: the block can be released
    if (!fr) vke_left(&b->free, (uint32_t)(m->off / UNIT), m->units, GRAN, b->left, imem_ms());   // (EglantinePS5, DM_VK_IMEM_WARM)
    if (fr != -2) { S.runs--; S.run_bytes -= m->units * UNIT; S.req_bytes -= m->size; }   // a bad free was never a run
    if (vke_empty(&b->free)) {   // freed unless it is the memory type's only empty block
        int empties = 0; for (iblock *x = g_blocks[b->type]; x; x = x->next) empties += vke_empty(&x->free);
        if (empties > 1 || b->bytes < BLOCK) {   // (EglantinePS5: a small one always)
            for (iblock **p = &g_blocks[b->type]; *p; p = &(*p)->next) if (*p == b) { *p = b->next; break; }
            gone = b; S.blocks--; S.block_bytes -= b->bytes; if (b->bytes < BLOCK) { S.small--; S.small_bytes -= b->bytes; } S.freed++;
        }
    }
    pthread_mutex_unlock(&g_imu);
    if (gone) { vk.vkFreeMemory(V.dev, gone->dm, NULL); vke_fini(&gone->free); free(gone); }
    memset(m, 0, sizeof *m);
}

// Lichii: the blocks' free space (bytes) and the share of a block its images use (0-1; read without the lock: a heuristic's input)
uint64_t vka_imem_block_free(uint64_t *block_bytes) { pthread_mutex_lock(&g_imu); uint64_t all = S.block_bytes, f = all - S.run_bytes; pthread_mutex_unlock(&g_imu); if (block_bytes) *block_bytes = all; return f; }
double vka_imem_block_use(const void *blk) { const iblock *b = blk; return b ? (double)b->free.used / (double)(b->bytes / UNIT) : 1.0; }
// For the stats line: the blocks, the bytes the images in them take, what rounding to units and the blocks' free space leave unused, the dedicated allocations
void vka_imem_stats(char *o, size_t n) {
    pthread_mutex_lock(&g_imu);
    snprintf(o, n, "image memory: %llu blocks (%.0f MiB, %llu freed), used %.1f MiB by %llu images (wasted %.2f MiB rounding to units, %.1f MiB free in blocks), %llu dedicated (%.0f MiB)",
             (unsigned long long)S.blocks, S.block_bytes / 1048576.0, (unsigned long long)S.freed, S.req_bytes / 1048576.0, (unsigned long long)S.runs,
             (S.run_bytes - S.req_bytes) / 1048576.0, ((double)S.block_bytes - S.run_bytes) / 1048576.0, (unsigned long long)S.ded, S.ded_bytes / 1048576.0);
    {   // (EglantinePS5, DM_VK_IMEM_FIT: what of the free space is memory)
        uint64_t whole = 0; for (int t = 0; t < VK_MAX_MEMORY_TYPES; t++) for (const iblock *b = g_blocks[t]; b; b = b->next) whole += (uint64_t)vke_whole(&b->free, GRAN) * (GRAN * UNIT);
        size_t l = strlen(o); snprintf(o + l, n - l, "; of the free space %.0f MiB in 2 MiB pieces without an image (the driver gives them back), %.0f MiB beside images (held; DM_VK_IMEM_FIT)", whole / 1048576.0, ((double)S.block_bytes - S.run_bytes - (double)whole) / 1048576.0);
        const uint32_t now = imem_ms(); uint64_t held = 0; for (int t = 0; t < VK_MAX_MEMORY_TYPES; t++) for (const iblock *b = g_blocks[t]; b; b = b->next) held += (uint64_t)vke_whole_warm(&b->free, GRAN, b->left, now, warm_hold()) * (GRAN * UNIT);
        l = strlen(o); snprintf(o + l, n - l, "; of those pieces %.0f MiB left too lately to be given back; images so far went on %llu MiB of pieces just left, %llu MiB of others (DM_VK_IMEM_WARM)", held / 1048576.0,
                                (unsigned long long)S.warm * 2, (unsigned long long)S.cold * 2);
    }
    if (S.small) { size_t l = strlen(o); snprintf(o + l, n - l, "; %llu of the blocks small ones (%.0f MiB: DM_VK_IMEM_SMALL_MB)", (unsigned long long)S.small, S.small_bytes / 1048576.0); }   // (EglantinePS5)
    if (S.spares) { size_t l = strlen(o); snprintf(o + l, n - l, "; %llu spare blocks made ahead", (unsigned long long)S.spares); }
    if (g_pw[0]) { size_t l = strlen(o); snprintf(o + l, n - l, "; %llu waits for room under the pool's floor (%.0f ms, %llu brought it: DM_VK_POOL_WAIT_MS)", (unsigned long long)g_pw[0], g_pw[1] / 1e6, (unsigned long long)g_pw[2]); }
    if (S.fail) { size_t l = strlen(o); snprintf(o + l, n - l, "; %llu block allocations failed (those images dedicated)", (unsigned long long)S.fail); }
    if (g_bref[0]) { size_t l = strlen(o); snprintf(o + l, n - l, "; %llu binds into blocks refused by the driver (%llu bound after a recovery: DM_VK_IMEM_BIND_RECOVER)",
                                                    (unsigned long long)g_bref[0], (unsigned long long)g_bref[1]); }
    if (Z.made) { uint64_t zi, za, zb, zs; vkz_stats(&Z, &zi, &za, &zb, &zs); size_t l = strlen(o);
        snprintf(o + l, n - l, "; zero-shared: %llu images in %llu allocations (%.0f MiB, %.0f MiB saved), %llu made their own", (unsigned long long)zi, (unsigned long long)za, zb / 1048576.0, zs / 1048576.0, (unsigned long long)Z.owned); }
    pthread_mutex_unlock(&g_imu);
}
void vka_imem_sizes(unsigned long long o[3]) {   // EglantinePS5 (nvn_direct_mem_detail): bytes of the image blocks, free in them, of dedicated allocations
    pthread_mutex_lock(&g_imu);
    o[0] = (unsigned long long)S.block_bytes; o[1] = o[0] > S.run_bytes ? o[0] - S.run_bytes : 0; o[2] = S.ded_bytes;
    pthread_mutex_unlock(&g_imu);
}
uint64_t vka_imem_allocations(void) { pthread_mutex_lock(&g_imu); uint64_t c = S.blocks + S.ded + (uint64_t)Z.n; pthread_mutex_unlock(&g_imu); return c; }
// Lichii: the teardown (vka_dev.c vka_destroy, after every image went): the empty blocks the memory types kept, the zero-shared table
void vka_imem_destroy(void) {
    iblock *all[VK_MAX_MEMORY_TYPES]; pthread_mutex_lock(&g_imu); memcpy(all, g_blocks, sizeof all); memset(g_blocks, 0, sizeof g_blocks); pthread_mutex_unlock(&g_imu);   // (EglantinePS5: vka_imem_held, from the memory service's thread)
    for (int t = 0; t < VK_MAX_MEMORY_TYPES; t++)
        for (iblock *b = all[t], *n; b; b = n) { n = b->next; vk.vkFreeMemory(V.dev, b->dm, NULL); vke_fini(&b->free); free(b); }
    for (int i = 0; i < Z.n; i++) vk.vkFreeMemory(V.dev, (VkDeviceMemory)(uintptr_t)Z.e[i].h, NULL);   // (none: freed with their last image)
    free(Z.e);
}
#endif
