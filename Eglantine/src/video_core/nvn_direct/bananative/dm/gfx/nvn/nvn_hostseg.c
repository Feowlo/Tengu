// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// Lichii: out of hle_nvn.c (nvn_hostseg.h)
#include "nvn_hostseg.h"
#include "../../host/dm.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

uint64_t dm_nvn_frame_count(void);
// Host-supplied segment when the game's own command memory runs out: when the game's out-of-memory callback cannot allocate from its command memory pool, it calls AddCommandMemory with an empty pool (p = NULL, n = 0)
// (opening the advanced stats page on the level 88 sorceress save: many list items in one frame, and the original implementation segfaulted here reading NULL+8). Our records are larger than real-device NVN commands, so the budget the game reserved for real-device usage is not necessarily enough,
// so this is not an error state of the game but something we must catch: provide a segment of host memory to keep recording. The segment is replayed in place at submit and reclaimed after being kept for 8 frames (submit is in the same frame as recording or the next one).
// (Do not use the whole game chunk as the range: a 2D platform game sub-allocates many recordings out of one big chunk, and a later grant inside that chunk freed segments still in use.)
// Reclaim follows the game's command memory chunks, not a frame count: the game caches recorded command handles and CALLs them every frame until it re-records them itself (a 2D platform game's object setup handles);
// once a handle was recorded into a host segment, the old "reclaim 8 frames after lending" rewrote the segment while the game still CALLed it (with overflow forced on the Mac, the replay read garbage commands: RGBA16F used as a depth format for a pipeline).
// A segment hangs off one recording through the JUMP at the end of its guest part: that recording occupies [BEGIN, end of JUMP) in guest memory, and the game only gives those bytes out again once they are dead
// (when it re-records that material in place; packing the next recording right behind by used never touches them, since used includes the JUMP). So a segment remembers that guest range and is reclaimed when the game gives out memory
// overlapping it; segments overflowing from a host segment keep the same range.
// The segment pool grows on demand (the opening course of a 2D platform game: many small command buffers each overflow once per frame, and the old fixed 64 segments × 1 MB ran out within 8 frames); abort only beyond HOSTSEG_CAP in total.
// A segment is HOSTSEG_SZ, with two exceptions (nvn_hostseg_size): an empty pool with a length of at most HOSTSEG_SMALL outside a recording gets that much rounded up to HOSTSEG_SMALL
// (a 3D platform game hands out many such 512-byte grants before recording; at 256 KB each, and with no recording to reclaim them by, they reached the cap entering a large wooded level),
// and a record larger than HOSTSEG_SZ gets a segment that holds it. A free segment is taken again only for a request of its own size; the cap counts every segment's bytes.
// An empty-pool grant outside a recording means the game's own allocator for command memory came back empty. On hardware a null pool cannot be written to, so a game only gets here
// when the host's records outgrew what it measured for them (a 3D platform game's "DisplayList" heap: docs/reference/memory.md, "Model heaps sized by the host's command record sizes").
// Those segments have no guest range to be reclaimed by, so they are not reclaimed; the cap's abort names the state, and the fix belongs in the record sizes
#define HOSTSEG_SZ (256u << 10)
#define HOSTSEG_SMALL (4u << 10)
#define HOSTSEG_CAP (1u << 30)
#if defined(__PROSPERO__)
// PS5 (EglantinePS5): a host-lent segment's address goes into the game's records (its jumps, the handle of a recording that starts there) and comes back through the
// dispatch, which takes every address under the guest's size (2^39) for a guest one and adds the arena's base. Linux's and Windows' heaps lie far above that; the console's
// lies below it (a racing game's race: a call to a recording in a lent segment read the arena at 0x458b810). Segments come from one range reserved above the guest's
// size instead, in pieces of 16 KiB (a bump with a free list, under g_hostseg_mu).
#include <sys/mman.h>
#include <errno.h>
#include <string.h>
#define HS_RANGE ((size_t)HOSTSEG_CAP)
#define HS_GRAIN ((size_t)0x4000)
#define HS_DIRECT_CHUNK ((size_t)2 << 20)
int32_t sceKernelReserveVirtualRange(void **addr, size_t len, int flags, size_t alignment);   // (libkernel)
int32_t sceKernelAllocateDirectMemory(int64_t start, int64_t end, size_t len, size_t alignment, int type, int64_t *out);
int32_t sceKernelMapDirectMemory(void **addr, size_t len, int prot, int flags, int64_t start, size_t alignment);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t len);
int64_t sceKernelGetDirectMemorySize(void);
static uint8_t *g_hs_base; static size_t g_hs_top;
// Pieces mapped from direct memory (hs_map), given back with the range (nvn_hostseg_destroy)
typedef struct { int64_t phys; size_t n; } hs_direct_t;
static hs_direct_t g_hs_direct[512]; static int g_hs_ndirect;
static int64_t cur_phys = -1; static size_t cur_n, cur_used;   // the chunk pieces are mapped from now (hs_map)
// Maps n bytes at m (inside the reserved range): anonymous memory, else direct memory. A creature game's third lent segment, 66 s in, was refused
// (ENOMEM) with 206 MiB of flexible memory free, and the refusal ended the game (FATAL NVN command memory); direct memory from the pool is mapped
// there instead (zeroed, as an anonymous mapping is). Caller holds g_hostseg_mu.
static int hs_map(uint8_t *m, size_t n) {
    if (mmap(m, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == (void *)m) return 1;
    const int anon_errno = errno;
    void *at = m;
    // Direct memory is taken 2 MiB at a time and mapped piece by piece (HS_DIRECT_CHUNK): a piece of direct memory for each 16 KiB filled the table of 512 after
    // 2 MiB lent, and a sports game ended there (FATAL NVN command memory, 24 s in). The table now covers the whole range

    if (cur_phys < 0 || cur_used + n > cur_n) {
        const size_t want = n > HS_DIRECT_CHUNK ? n : HS_DIRECT_CHUNK; int64_t phys = -1;
        if (g_hs_ndirect < (int)(sizeof g_hs_direct / sizeof g_hs_direct[0]) &&
            sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), want, HS_GRAIN, 0, &phys) == 0) {
            g_hs_direct[g_hs_ndirect++] = (hs_direct_t){ phys, want };
            cur_phys = phys; cur_n = want; cur_used = 0;
        } else cur_phys = -1;
    }
    if (cur_phys >= 0) {
        if (sceKernelMapDirectMemory(&at, n, PROT_READ | PROT_WRITE, MAP_FIXED, cur_phys + (int64_t)cur_used, HS_GRAIN) == 0 && at == (void *)m) {
            cur_used += n;
            memset(m, 0, n);
            static int told; if (!told++) LOG("[nvn] host-lent segments: an anonymous mapping was refused (errno %d): direct memory mapped instead", anon_errno);
            return 1;
        }
    }
    LOG("[RED] host-lent segments: %zu bytes at %p not mapped (errno %d, and no direct memory)", n, (void *)m, anon_errno);
    return 0;
}
typedef struct { size_t at, n; } hs_free_t;
static hs_free_t g_hs_free[256]; static int g_hs_nfree;
static void *hs_alloc(size_t n) {   // caller holds g_hostseg_mu
    n = (n + HS_GRAIN - 1) & ~(HS_GRAIN - 1);
    if (!g_hs_base) {
        void *want = (void *)(uintptr_t)0xF000000000ull;   // above the guest's 2^39 and the 64-bit window (0xa0_0000_0000 + 2^38)
        // Address space only (an anonymous mapping of the whole range is refused: it counts against the app's flexible memory); pieces are mapped as they are taken
        void *p = want;
        if (sceKernelReserveVirtualRange(&p, HS_RANGE, 0, HS_GRAIN) != 0) { LOG("[RED] host-lent segments: no range at %p", want); return NULL; }
        LOG("[nvn] host-lent segments and handles: range at %p", p);
        if ((uintptr_t)p < (1ull << 39)) { munmap(p, HS_RANGE); LOG("[RED] host-lent segments: no address space above the guest's (%p)", p); return NULL; }
        g_hs_base = p;
    }
    for (int i = 0; i < g_hs_nfree; i++) if (g_hs_free[i].n >= n) {
        uint8_t *m = g_hs_base + g_hs_free[i].at;
        g_hs_free[i].at += n; g_hs_free[i].n -= n; if (!g_hs_free[i].n) g_hs_free[i] = g_hs_free[--g_hs_nfree];
        if (!hs_map(m, n)) return NULL;
        return m;
    }
    if (g_hs_top + n > HS_RANGE) return NULL;
    uint8_t *m = g_hs_base + g_hs_top; g_hs_top += n;
    if (!hs_map(m, n)) { g_hs_top -= n; return NULL; }
    return m;
}
// EglantinePS5 (DM_NVN_HOSTSEG_PACK, read once, default 1; 0: a mapping each, as before): the segments of HOSTSEG_SMALL come four to a page, out of runs of 512 KiB, and the
// next run is mapped when the last one is half used. Each took a 16 KiB page of its own, and a grant with a null pool outside a recording is never given back: a sports game
// asks for 512 bytes about 3,500 times in 76 s (16 KiB each, 55 MiB), and the first page refused, with the pool empty, ended the game. The run ahead leaves 64 or
// more to lend after a refusal, and the mapping is tried again at each of them. Caller holds g_hostseg_mu
#define HS_RUN ((size_t)512 << 10)
static void *hs_small(void) {
    static int on = -1; if (on < 0) { const char *e = getenv("DM_NVN_HOSTSEG_PACK"); on = !e || !*e || atoi(e) != 0; }
    static struct { uint8_t *m; size_t used; } run, next;
    if (!on) return hs_alloc(HOSTSEG_SMALL);
    if (!g_hs_base) { run.m = next.m = NULL; }   // (the range went with the teardown)
    if (run.m && run.used == HS_RUN) { run = next; next.m = NULL; }
    if (!run.m) { if (!(run.m = hs_alloc(HS_RUN))) return hs_alloc(HOSTSEG_SMALL); run.used = 0; }
    uint8_t *m = run.m + run.used; run.used += HOSTSEG_SMALL;
    if (!next.m && run.used >= HS_RUN / 2) { next.m = hs_alloc(HS_RUN); next.used = 0; }
    return m;
}
// A copy of n bytes at an address above the guest's (handles the host gives the game: see hs_alloc), NULL if none can be had. Kept for the process
void *nvn_ps5_high_copy(const void *src, size_t n);
#endif
typedef struct { uint8_t *mem; size_t n; uint64_t frame; int busy; uintptr_t org_lo, org_hi; } hostseg_t;   // org: the guest range of the recording it hangs off (0 = unknown, never reclaimed)
static hostseg_t *g_hostseg; static int g_nhostseg, g_caphostseg; static uint64_t g_hostseg_bytes;
static pthread_mutex_t g_hostseg_mu = PTHREAD_MUTEX_INITIALIZER;
// EglantinePS5 (DM_NVN_HOSTSEG_KIB, read once, default 16; 256 = as before, every segment HOSTSEG_SZ): the size of the first segment lent when a record does not fit in the
// game's memory. One that runs out in a lent segment gets the next four times as large, up to HOSTSEG_SZ. A segment serves one recording and stays lent while the game may
// call it: a tennis game's loading screen lent about 100 a frame and none came back, 2048 segments (512 MB) within 27 frames, and the cap (4096 of them) ends the game
static size_t hostseg_first(void) {
    static _Atomic size_t v; size_t n = atomic_load_explicit(&v, memory_order_relaxed);
    if (!n) {
        const char *e = getenv("DM_NVN_HOSTSEG_KIB"); const long k = e && *e ? strtol(e, NULL, 0) : 16;
        n = HOSTSEG_SMALL; while (n < HOSTSEG_SZ && (long)(n >> 10) < k) n *= 2;
        atomic_store_explicit(&v, n, memory_order_relaxed);
    }
    return n;
}
size_t nvn_hostseg_size(const cmd_t *o, int empty_pool, size_t want) {
    if (empty_pool) return want && want <= HOSTSEG_SMALL && !o->recording ? HOSTSEG_SMALL : HOSTSEG_SZ;
    size_t n = hostseg_first();
    if (n < HOSTSEG_SZ && want + 16 <= HOSTSEG_SZ) {
        if (o->seg && o->end > o->seg && nvn_hostseg_busy(o->seg) == 1) n = (size_t)(o->end - o->seg) * 4;   // (it runs out in a lent segment)
        while (n < want + 16) n *= 2;
        return n < HOSTSEG_SZ ? n : HOSTSEG_SZ;
    }
    return want + 16 > HOSTSEG_SZ ? (want + 16 + 0xfff) & ~(size_t)0xfff : HOSTSEG_SZ;   // 16: room for the next JUMP (want holds OP_RESERVE already, this is slack for the alignment)
}
// Take a segment of n bytes: origin = the current recording's guest bytes [BEGIN, end of JUMP); if the write pointer is already in a host segment (overflowing again), keep that segment's origin
uint8_t *nvn_hostseg_take(const cmd_t *o, size_t n) {
    static unsigned total; uint64_t f = dm_nvn_frame_count(); uint8_t *m = NULL;
    uintptr_t lo = 0, hi = 0, cur = o ? (uintptr_t)o->cur : 0;
    pthread_mutex_lock(&g_hostseg_mu);
    // Lichii: only a recording that has a record (state 1) has guest bytes or a lent segment to hang off: one begun with no command yet (state 2) writes no JUMP where
    // it was (cmd_new_segment), so its segment's range stays unknown until its callback's memory gives it one (nvn_hostseg_adopt). Built from the write pointer, it
    // took in the bytes after the last recording's END and the grant next to them, which the callback then gave out: the segment was reclaimed while its handle was live
    int in_seg = o && o->recording != 1;   // (state 2 or none: no range)
    for (int i = 0; i < g_nhostseg && cur && !in_seg; i++) if (cur >= (uintptr_t)g_hostseg[i].mem && o->end == g_hostseg[i].mem + g_hostseg[i].n) { lo = g_hostseg[i].org_lo; hi = g_hostseg[i].org_hi; in_seg = 1; break; }
    // (Lichii: the recording's bytes in this guest segment only: from its first record when that is in it, else from the segment's start, where it went on from a
    // segment before it. A recording that began in a lent segment had its begin there, a host address: the range from it to cur took in every guest address below,
    // and the next AddCommandMemory reclaimed the segment while its handle was live: Orbitals' replay then walked a reused segment and crashed)
    if (!in_seg && o && o->cur) {
        const uintptr_t seg = o->seg && (uintptr_t)o->seg <= cur ? (uintptr_t)o->seg : cur;
        lo = o->begin && (uintptr_t)o->begin >= seg && (uintptr_t)o->begin <= cur ? (uintptr_t)o->begin : seg; hi = cur + 16;
    }
    // EglantinePS5: a command buffer that asks again outside a recording, with nothing written into the segment it was lent last,
    // gets that one again. Such
    // grants have no guest range and were never given back: at 512 bytes about 46 times a second the cap ended the session after an hour and a half
    if (o && !o->recording && o->seg && o->cur == o->seg)
        for (int i = 0; i < g_nhostseg && !m; i++)
            if (g_hostseg[i].mem == o->seg && g_hostseg[i].busy && g_hostseg[i].n == n && !g_hostseg[i].org_hi) { g_hostseg[i].frame = f; m = g_hostseg[i].mem; }
    for (int i = 0; i < g_nhostseg && !m; i++)
        if (!g_hostseg[i].busy && g_hostseg[i].n == n) { g_hostseg[i] = (hostseg_t){ g_hostseg[i].mem, n, f, 1, lo, hi }; m = g_hostseg[i].mem; }
#if defined(__PROSPERO__)
    if (!m && g_hostseg_bytes + n <= HOSTSEG_CAP && (m = n == HOSTSEG_SMALL ? hs_small() : hs_alloc(n))) {
#else
    if (!m && g_hostseg_bytes + n <= HOSTSEG_CAP && (m = malloc(n))) {
#endif
        if (g_nhostseg == g_caphostseg) { g_caphostseg = g_caphostseg ? g_caphostseg * 2 : 64; g_hostseg = realloc(g_hostseg, sizeof *g_hostseg * (size_t)g_caphostseg); }
        g_hostseg[g_nhostseg++] = (hostseg_t){ m, n, f, 1, lo, hi }; g_hostseg_bytes += n;
    }
    // EglantinePS5: nothing left to lend: the oldest segment of this size without a guest range, lent a minute ago or more, serves again.
    // The game may still call what it
    // recorded there; without it the session ends here for certain
    if (!m) {
        int k = -1;
        for (int i = 0; i < g_nhostseg; i++)
            if (g_hostseg[i].busy && g_hostseg[i].n == n && !g_hostseg[i].org_hi && f - g_hostseg[i].frame >= 3600 && (k < 0 || g_hostseg[i].frame < g_hostseg[k].frame)) k = i;
        if (k >= 0) {
            g_hostseg[k].frame = f; g_hostseg[k].org_lo = lo; g_hostseg[k].org_hi = hi; m = g_hostseg[k].mem;
            static _Atomic int said; if (atomic_fetch_add(&said, 1) < 16) LOG("[RED] host-lent segments: none left of %zu KB, the oldest one serves again", n >> 10);
        }
    }
    unsigned t = ++total; int ns = g_nhostseg; uint64_t bytes = g_hostseg_bytes;
    pthread_mutex_unlock(&g_hostseg_mu);
    // (EglantinePS5: what was lent is said, not the cap: a sports game ended here with 2 MB lent in 512 pieces, when a piece was refused)
    if (!m) die("NVN command memory: the game's pool is empty and no host segment of %zu KB could be lent: %llu KB lent in %d segments, never reclaimed by the game's blocks (the cap is %u MB)", n >> 10, (unsigned long long)(bytes >> 10), ns, HOSTSEG_CAP >> 20);
    // Lichii: logged when the pool grows to twice the segments of the last line, not every 1024 lends: a game whose recordings each start in a lent segment (the callback adds
    // their memory after the call that needed it: Orbitals) lends hundreds a second from a pool that stays the same
    static _Atomic int logged_ns; int lns = atomic_load(&logged_ns);
    if (ns >= 2 * lns && atomic_compare_exchange_strong(&logged_ns, &lns, ns))   // (the first lend too: 0 logged)
        LOG("[nvn] the game's command memory ran short, the host lends a segment of %zu KB (%u times so far, frame %llu, segment pool %d segments, %llu KB)", n >> 10, t, (unsigned long long)f, ns, (unsigned long long)(bytes >> 10));
    return m;
}
// The game gives out [lo, hi): segments whose recording's guest bytes overlap it are dead, reclaim them
#if defined(__PROSPERO__)
void *nvn_ps5_high_copy(const void *src, size_t n) {
    pthread_mutex_lock(&g_hostseg_mu);
    uint8_t *m = hs_alloc(n);
    pthread_mutex_unlock(&g_hostseg_mu);
    if (m) memcpy(m, src, n);
    return m;
}
#endif
void nvn_hostseg_release(uintptr_t lo, uintptr_t hi) {
    pthread_mutex_lock(&g_hostseg_mu);
    for (int i = 0; i < g_nhostseg; i++) if (g_hostseg[i].busy && g_hostseg[i].org_hi > lo && g_hostseg[i].org_lo < hi) g_hostseg[i].busy = 0;
    pthread_mutex_unlock(&g_hostseg_mu);
}
// Lichii: the recording in progress goes on in [lo, hi) of the game's memory, which its out-of-memory callback just added (nvn_direct_guest_call_owe): a segment it was lent before
// any of its records were in the game's memory (the callback runs after the call that needed it) knew no guest range, so it is reclaimed with this one
void nvn_hostseg_adopt(const cmd_t *o, uintptr_t lo, uintptr_t hi) {
    pthread_mutex_lock(&g_hostseg_mu);
    for (int i = 0; i < g_nhostseg && o->cur; i++)
        if (o->cur >= g_hostseg[i].mem && o->end == g_hostseg[i].mem + g_hostseg[i].n) { if (!g_hostseg[i].org_lo && !g_hostseg[i].org_hi) { g_hostseg[i].org_lo = lo; g_hostseg[i].org_hi = hi; } break; }
    pthread_mutex_unlock(&g_hostseg_mu);
}
int nvn_hostseg_busy(const void *mem) {
    int r = -1; pthread_mutex_lock(&g_hostseg_mu);
    for (int i = 0; i < g_nhostseg; i++) if (g_hostseg[i].mem == mem) { r = g_hostseg[i].busy; break; }
    pthread_mutex_unlock(&g_hostseg_mu); return r;
}
void nvn_hostseg_destroy(void) {
#if defined(__PROSPERO__)
    if (g_hs_base) { munmap(g_hs_base, HS_RANGE); g_hs_base = NULL; g_hs_top = 0; g_hs_nfree = 0; }
    for (int i = 0; i < g_hs_ndirect; i++) sceKernelReleaseDirectMemory(g_hs_direct[i].phys, g_hs_direct[i].n);
    g_hs_ndirect = 0; cur_phys = -1; cur_n = cur_used = 0;
#else
    for (int i = 0; i < g_nhostseg; i++) free(g_hostseg[i].mem);
#endif
    free(g_hostseg); g_hostseg = NULL; g_nhostseg = g_caphostseg = 0; g_hostseg_bytes = 0;
}
