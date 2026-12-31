// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// The command encoder thread (DM_VK_ENC, live, default 1): the replay thread's vkCmd* calls into the submission's command buffer are copied into a ring and made on a
// second thread, so the replay thread's own work (walking the game's commands, descriptors, pipeline lookups) and the driver's recording (about a quarter of the replay
// thread's time on the Adreno 840) run side by side.
//
// - Only calls into the command buffer the replay thread records (vka_enc_start ... vka_enc_stop) are deferred; every other thread, and that thread for any other
//   command buffer, calls the driver directly (the vk table's vkCmd* entries go through here: vka_enc_install).
// - Arguments are copied when the call is made (arrays and the structures they point to; a pNext chain the encoder does not copy makes the call wait for the ring and go
//   directly), so the caller may reuse its memory at once. Objects the calls name must stay alive until the submission's fence (as for any recorded command).
// - vka_enc_stop (before vkEndCommandBuffer, a part's submit or any other use of the command pool) waits until the encoder thread has made every call: the command
//   buffer is then complete and the pool is free. vka_enc_sync does that in the middle of recording, for a direct call that must land in order (the GPU profiler's
//   timestamps).
// Single producer (the replay thread), single consumer (the encoder thread); the consumer spins for a short while when the ring runs empty and then sleeps on a futex.
#if defined(__ANDROID__)
#include "vka.h"
#include <stdatomic.h>
#if !defined(_WIN32) && !defined(__PROSPERO__)   // (EglantinePS5: no futex there, plat_ps5.c's address wait instead)
#include <linux/futex.h>
#include <sys/syscall.h>
#endif
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

#define ENC_FNS(X) \
    X(vkCmdPipelineBarrier) X(vkCmdCopyBuffer) X(vkCmdUpdateBuffer) X(vkCmdFillBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) \
    X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkCmdResolveImage) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdClearAttachments) \
    X(vkCmdBeginRendering) X(vkCmdEndRendering) \
    X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers2) X(vkCmdBindIndexBuffer) \
    X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDrawIndirect) X(vkCmdDrawIndexedIndirect) X(vkCmdDispatch) X(vkCmdDispatchIndirect) X(vkCmdDispatchBase) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetPrimitiveTopology) \
    X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) X(vkCmdSetDepthBoundsTestEnable) X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) \
    X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetStencilReference) X(vkCmdSetDepthBias) X(vkCmdSetDepthBiasEnable) \
    X(vkCmdSetRasterizerDiscardEnable) X(vkCmdSetPrimitiveRestartEnable) X(vkCmdSetBlendConstants) X(vkCmdSetLineWidth) \
    X(vkCmdPushDescriptorSetKHR) X(vkCmdSetVertexInputEXT) X(vkCmdPushConstants) X(vkCmdDrawMeshTasksEXT) \
    X(vkCmdDrawMeshTasksIndirectEXT) X(vkCmdDrawMeshTasksIndirectCountEXT) X(vkCmdDrawIndirectCount) X(vkCmdDrawIndexedIndirectCount) X(vkCmdSetDepthBounds)
#define ENC_ID(f) E_##f,
enum { E_WRAP = 0, E_CALL, ENC_FNS(ENC_ID) E_N };
#define ENC_REAL(f) PFN_##f f;
static struct { ENC_FNS(ENC_REAL) } R;   // the driver's entry points

enum { RING = 8 << 20 };   // bytes; a frame's ~8,000 draws make ~2 MB of calls
enum { TAIL_STEP = 64 << 10 };   // bytes: the encoder stores its tail at most this far apart while it is behind (enc_main)
// The ring's state in groups by the thread that writes it, each group on 64-byte cache lines of its own (_Alignas(64) on a member: the group starts a line and its
// size is a multiple of 64). A line one thread writes at every call while the other reads it moves between the two cores at every call (false sharing: ~150 ns a
// call on the replay thread). The names below are the groups' members (#define)
#define ENC_LINE _Alignas(64)
static struct {   // the replay thread's own (producer), written at every call
    ENC_LINE uint64_t ph;   // the producer's head (published at each call's end)
    uint64_t pub;           // the head published last
    uint64_t tseen;         // the tail the producer read last (the tail only grows: a stale copy understates the room, never overstates it)
    uint32_t batch;
    void *open_call;        // (r_call *) vka_enc_call_begin's record
    uint64_t n_calls, n_direct, n_waits, wait_ns;   // statistics (vka_enc_stats)
} g_pr = { .batch = 4096 };
static struct { ENC_LINE _Atomic uint64_t head; } g_hd;   // bytes made (positions mod RING): the producer writes it at each publish, the encoder reads it
static struct { ENC_LINE _Atomic uint64_t tail; } g_tl;   // bytes taken: the encoder writes it, the producer reads it only when its copy (tseen) shows no room, and to wait
static struct {   // the encoder thread's own (consumer), written at every record
    ENC_LINE _Atomic int running;   // the record the encoder thread is in (-1: none), for the stall line
    _Atomic uint64_t busy_ns;       // statistics (vka_enc_stats)
    _Atomic(void *) call_fn;        // (EglantinePS5) the function of the last call record begun (E_CALL), for the block lines (vka_enc_where)
    _Atomic uint64_t step_ns;       // (EglantinePS5) of busy_ns, in the call records: the parts' ends, begins and submits, and the waits for the workers' parts
    _Atomic uint64_t kind[E_N];     // (EglantinePS5) records made, by kind
} g_en = { .running = -1 };
static struct {   // the sleeps and waits: read by both, written rarely
    ENC_LINE _Atomic int csleep, pwait;   // the consumer sleeps on cseq; the producer waits on pseq
    _Atomic uint32_t cseq, pseq;
    _Atomic uint64_t pwant;               // the tail the producer waits for
} g_sl;
static struct {   // read by both (and by every thread's vkCmd* calls: mine), written rarely
    ENC_LINE uint8_t *ring;
    _Atomic(VkCommandBuffer) ecb;   // the command buffer whose calls are deferred (NULL: none)
} g_rd;
#define g_ph g_pr.ph
#define g_pub g_pr.pub
#define g_tseen g_pr.tseen
#define g_batch g_pr.batch
#define g_open_call g_pr.open_call
#define g_n_calls g_pr.n_calls
#define g_n_direct g_pr.n_direct
#define g_n_waits g_pr.n_waits
#define g_wait_ns g_pr.wait_ns
#define g_head g_hd.head
#define g_tail g_tl.tail
#define g_running g_en.running
#define g_busy_ns g_en.busy_ns
#define g_csleep g_sl.csleep
#define g_pwait g_sl.pwait
#define g_cseq g_sl.cseq
#define g_pseq g_sl.pseq
#define g_pwant g_sl.pwant
#define g_ring g_rd.ring
#define g_ecb g_rd.ecb
static int g_up;                           // 1 thread running, -1 failed
static _Atomic uint64_t g_wait_all;   // cumulative: the replay thread's waits for the encoder (vka_enc_waits, the [longframe] line)
uint64_t vka_enc_waits(void) { return atomic_load(&g_wait_all); }

typedef struct { uint32_t id, size; } hdr;   // size: the whole record, 8-byte multiple
#define A8(n) (((size_t)(n) + 7) & ~(size_t)7)

#if defined(_WIN32) || defined(__PROSPERO__)   // Lichii: an address wait (plat_windows.c; EglantinePS5: plat_ps5.c), with the futex's results
static long fwait(_Atomic uint32_t *a, uint32_t v) { return plat_addr_wait(a, v, 1000); }
static void fwake(_Atomic uint32_t *a) { plat_addr_wake_one(a); }
#else
static long fwait(_Atomic uint32_t *a, uint32_t v) { struct timespec t = {1, 0}; return syscall(SYS_futex, (uint32_t *)a, FUTEX_WAIT_PRIVATE, v, &t, NULL, 0); }   // (bounded: the waits check again)   // (bounded: the waits check again)
static void fwake(_Atomic uint32_t *a) { syscall(SYS_futex, (uint32_t *)a, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); }
#endif
// Waits (low power) until *a may have changed from old: the exclusive monitor on its cache line wakes WFE when another core writes it (the event stream bounds the wait)
static inline uint64_t wait_change(_Atomic uint64_t *a, uint64_t old) {
#if defined(__x86_64__)   // x86-64: a pause instead of WFE
    uint64_t v = atomic_load_explicit(a, memory_order_acquire);
    if (v == old) __builtin_ia32_pause();
#else
    uint64_t v; __asm__ volatile("ldaxr %0, [%1]" : "=r"(v) : "r"(a) : "memory");
    if (v == old) __asm__ volatile("wfe" ::: "memory");
#endif
    return v;
}
// EglantinePS5 (DM_VK_ENC_TSC, read once, default 1; 0 = clock_gettime as before): the encoder's clock is the host's now_ns (the invariant TSC anchored to
// CLOCK_MONOTONIC, nvn_direct_host.c), not clock_gettime, which enters the kernel on the console (~0.9 us a call, the "clock:" line). The encoder thread read it at
// both ends of every run of records and after every 64 pauses of its spin on an empty ring, and 64 pauses take less than the call: the spin (up to 0.2 ms before
// each sleep) was mostly system calls, on a CPU whose sibling runs a guest core. 1970 of the thread's 14061 samples in bench-prof3-2p had their leaf in that call
// from enc_main, 2.3 ms a frame (some 2,600 calls), against 407 in the loop itself
uint64_t now_ns(void);
static uint64_t mono_ns(void) {
    static int tsc = -1; if (tsc < 0) tsc = VKA_ENV("DM_VK_ENC_TSC", 1) != 0;
    if (tsc) return now_ns();
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

// The producer waits until the consumer's tail reaches at least `want` (spinning a little, then on the futex)
static inline void flush_pub(void);
static void wait_tail(uint64_t want) {
    flush_pub();   // what it waits for must be handed over
    uint64_t t0_ = 0;
    for (int i = 0;; i++) {   // the encoder is usually close behind: wait on its tail for up to ~0.2 ms
        uint64_t t = atomic_load_explicit(&g_tail, memory_order_acquire); if (t >= want) return;
        wait_change(&g_tail, t);
        if (i % 64 == 63) { uint64_t n = mono_ns(); if (!t0_) t0_ = n; else if (n - t0_ > 200000) break; }
    }
    g_n_waits++; uint64_t t0 = mono_ns();
    // An event count: the sequence is read before the flag is set, so an encoder that sees the flag (and a tail at or past want) bumps it after that read and the futex
    // wait returns. Only this thread clears its flag (a clear by the encoder could hit the flag of the next wait)
    atomic_store(&g_pwant, want);
    for (;;) {
        uint32_t s = atomic_load(&g_pseq);
        atomic_store(&g_pwait, 1);
        atomic_thread_fence(memory_order_seq_cst);   // the flag before the tail is read again (the encoder stores the tail, then reads the flag)
        if (atomic_load(&g_tail) >= want) break;
        fwait(&g_pseq, s);
        uint64_t el = mono_ns() - t0;
        if (el > 500000000ull) { static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 8) VRED("command encoder: the replay thread has waited %.1f s for the encoder (tail %llu, want %llu, head %llu, encoder %s, in record %d)", el / 1e9,
            (unsigned long long)atomic_load(&g_tail), (unsigned long long)want, (unsigned long long)atomic_load(&g_head), atomic_load(&g_csleep) ? "asleep" : "awake", atomic_load(&g_running)); }
    }
    atomic_store(&g_pwait, 0);
    { uint64_t w = mono_ns() - t0; g_wait_ns += w; atomic_fetch_add_explicit(&g_wait_all, w, memory_order_relaxed); vka_hitch_leaf(VKA_H_ENC, w, 0); }   // (EglantinePS5: the hitch report, vka.h)
}
static inline void publish(void) {
    atomic_store(&g_head, g_ph);
    atomic_thread_fence(memory_order_seq_cst);   // the head before the encoder's sleep flag is read
    if (atomic_load(&g_csleep) && atomic_exchange(&g_csleep, 0)) { atomic_fetch_add(&g_cseq, 1); fwake(&g_cseq); }   // one wake a sleep (clearing a flag of the encoder's next sleep is safe: it read the sequence before setting it, and the bump follows)
}
// The ring has room up to the producer position end: checked against the tail the producer read last (tseen), and the encoder's tail read again (its cache line)
// only when that copy shows no room
static inline void room(uint64_t end) {
    if (end - g_tseen <= RING) return;
    g_tseen = atomic_load_explicit(&g_tail, memory_order_acquire);
    if (end - g_tseen > RING) { wait_tail(end - RING); g_tseen = atomic_load_explicit(&g_tail, memory_order_acquire); }
}
// EglantinePS5 (DM_VK_CS_OVERLAP, vka_draw.c vka_dispatch): the full barrier after a compute dispatch, not recorded yet. It is recorded before the next record of
// any kind (rec_alloc), so every later command finds it where it always was, except while the next dispatch, found to share no written memory with the dispatches
// waiting, records its own binds and its vkCmdDispatch (hold): those two then have no barrier between them and the GPU may run them side by side.
static int g_defer, g_defer_hold; static VkCommandBuffer g_defer_cb;
static void defer_flush(void);
// What the held-back barrier may be missing before: a dispatch and its binds. Any other record made while the next dispatch is bound (a copy into an image made
// again, a clear, a layout change) may touch what the waiting dispatches write, and brings the barrier first
static inline int hold_takes(uint32_t id) {
    switch (id) {
    case E_CALL:   // (the binding step's, vka_enc_call_begin; vka_enc_call flushes)
    case E_vkCmdBindPipeline: case E_vkCmdBindDescriptorSets: case E_vkCmdPushDescriptorSetKHR: case E_vkCmdPushConstants:
    case E_vkCmdDispatch: case E_vkCmdDispatchBase: case E_vkCmdDispatchIndirect: return 1;
    default: return 0;
    }
}
// Room for a record of n bytes (8-byte multiple), contiguous in the ring
static void *rec_alloc(uint32_t id, size_t n) {
    if (g_defer && !(g_defer_hold && hold_takes(id))) defer_flush();
    uint64_t pos = g_ph % RING;
    if (pos + n > RING) {   // a wrap record fills the rest of the ring
        uint64_t rest = RING - pos;
        room(g_ph + rest);
        ((hdr *)(g_ring + pos))->id = E_WRAP; ((hdr *)(g_ring + pos))->size = (uint32_t)rest;
        g_ph += rest; pos = 0;
    }
    room(g_ph + n);
    hdr *h = (hdr *)(g_ring + pos); h->id = id; h->size = (uint32_t)n;
    return h;
}
// Calls are handed over in batches of DM_VK_ENC_BATCH bytes (default 4096; 0 = each call), and at once at every wait, sync, part switch and stop: each store to the
// head wakes the encoder from WFE, and a frame makes ~45,000 calls. One wake a call kept the encoder thread busy on a prime core between calls (profile p2: 70 % of its
// cycles in its own loop: power and heat). Nothing reaches the GPU before a part's submit, which flushes, so the batch only delays when the encoder starts on a call
// (g_pub: the head published last; g_batch: 4096 by default; g_pr above)
static inline void rec_done(size_t n) { g_ph += n; g_n_calls++; if (g_ph - g_pub >= g_batch) { g_pub = g_ph; publish(); } }
static inline void flush_pub(void) { if (g_pub != g_ph) { g_pub = g_ph; publish(); } }

// ---------- The records: each holds the call's arguments, pointers aimed at copies inside the record ----------
#define CB_FIELD hdr h; VkCommandBuffer cb;
typedef struct { CB_FIELD VkPipelineStageFlags s, d; VkDependencyFlags f; uint32_t nm, nb, ni; const VkMemoryBarrier *m; const VkBufferMemoryBarrier *b; const VkImageMemoryBarrier *i; } r_bar;
typedef struct { CB_FIELD VkBuffer s, d; uint32_t n; const VkBufferCopy *r; } r_cpb;
typedef struct { CB_FIELD VkBuffer d; VkDeviceSize o, n; const void *p; } r_upd;
typedef struct { CB_FIELD VkBuffer d; VkDeviceSize o, n; uint32_t v; } r_fill;
typedef struct { CB_FIELD VkBuffer b; VkImage im; VkImageLayout l; uint32_t n; const VkBufferImageCopy *r; } r_b2i;
typedef struct { CB_FIELD VkImage s, d; VkImageLayout sl, dl; uint32_t n; const void *r; VkFilter f; } r_i2i;   // copy, blit, resolve
typedef struct { CB_FIELD VkImage im; VkImageLayout l; VkClearValue v; uint32_t n; const VkImageSubresourceRange *r; } r_clr;
typedef struct { CB_FIELD uint32_t na, nr; const VkClearAttachment *a; const VkClearRect *r; } r_clra;
typedef struct { CB_FIELD VkRenderingInfo ri; } r_rend;
typedef struct { CB_FIELD VkPipelineBindPoint bp; VkPipeline p; } r_pipe;
typedef struct { CB_FIELD VkPipelineBindPoint bp; VkPipelineLayout l; uint32_t first, n, nd; const VkDescriptorSet *s; const uint32_t *d; } r_sets;
typedef struct { CB_FIELD uint32_t first, n; const VkBuffer *b; const VkDeviceSize *o, *sz, *st; } r_vb;
typedef struct { CB_FIELD VkBuffer b; VkDeviceSize o; VkIndexType t; } r_ib;
typedef struct { CB_FIELD uint32_t a, b, c, d; int32_t e; uint32_t f; } r_draw;   // draw (a count, b instances, c first, d first instance), indexed (e vertex offset, f first instance), dispatch (vkCmdDispatchBase: base a b c, groups d f e)
typedef struct { CB_FIELD VkBuffer b; VkDeviceSize o; uint32_t n, st; } r_ind;
typedef struct { CB_FIELD uint32_t first, n; const void *p; } r_vps;   // viewports or scissors
typedef struct { CB_FIELD uint32_t v[5]; float f[4]; } r_val;               // the one-value states
typedef struct { CB_FIELD VkPipelineBindPoint bp; VkPipelineLayout l; uint32_t set, n; const VkWriteDescriptorSet *w; } r_push;
typedef struct { CB_FIELD uint32_t nb, na; const VkVertexInputBindingDescription2EXT *b; const VkVertexInputAttributeDescription2EXT *a; } r_vin;
typedef struct { CB_FIELD VkPipelineLayout l; VkShaderStageFlags st; uint32_t o, n; const void *p; } r_pc;
typedef struct { CB_FIELD void (*fn)(const void *); } r_call;   // a function of the replay's own, made in order with the calls (its argument bytes follow)

static inline int mine(VkCommandBuffer cb) { return cb && cb == atomic_load_explicit(&g_ecb, memory_order_relaxed); }
static inline uint8_t *cpy(uint8_t **at, const void *src, size_t n) { uint8_t *d = *at; if (n) memcpy(d, src, n); *at += A8(n); return d; }
#define BEGIN(T, id, extra) T *r = rec_alloc(id, A8(sizeof(T)) + (extra)); uint8_t *at = (uint8_t *)r + A8(sizeof(T)); (void)at; r->cb = cb;
#define END() rec_done(r->h.size)
#define DIRECT(f, ...) do { if (!mine(cb)) { R.f(__VA_ARGS__); return; } } while (0)
#define FALLBACK(f, ...) do { g_n_direct++; vka_enc_sync(); R.f(__VA_ARGS__); return; } while (0)

static void VKAPI_CALL e_vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *i) {
    DIRECT(vkCmdPipelineBarrier, cb, s, d, f, nm, m, nb, b, ni, i);
    for (uint32_t k = 0; k < nm; k++) if (m[k].pNext) FALLBACK(vkCmdPipelineBarrier, cb, s, d, f, nm, m, nb, b, ni, i);
    for (uint32_t k = 0; k < nb; k++) if (b[k].pNext) FALLBACK(vkCmdPipelineBarrier, cb, s, d, f, nm, m, nb, b, ni, i);
    for (uint32_t k = 0; k < ni; k++) if (i[k].pNext) FALLBACK(vkCmdPipelineBarrier, cb, s, d, f, nm, m, nb, b, ni, i);
    BEGIN(r_bar, E_vkCmdPipelineBarrier, A8(nm * sizeof *m) + A8(nb * sizeof *b) + A8(ni * sizeof *i));
    r->s = s; r->d = d; r->f = f; r->nm = nm; r->nb = nb; r->ni = ni;
    r->m = (void *)cpy(&at, m, nm * sizeof *m); r->b = (void *)cpy(&at, b, nb * sizeof *b); r->i = (void *)cpy(&at, i, ni * sizeof *i);
    END();
}
static void VKAPI_CALL e_vkCmdCopyBuffer(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *rg) {
    DIRECT(vkCmdCopyBuffer, cb, s, d, n, rg);
    BEGIN(r_cpb, E_vkCmdCopyBuffer, A8(n * sizeof *rg)); r->s = s; r->d = d; r->n = n; r->r = (void *)cpy(&at, rg, n * sizeof *rg); END();
}
static void VKAPI_CALL e_vkCmdUpdateBuffer(VkCommandBuffer cb, VkBuffer d, VkDeviceSize o, VkDeviceSize n, const void *p) {
    DIRECT(vkCmdUpdateBuffer, cb, d, o, n, p);
    if (n > 65536) FALLBACK(vkCmdUpdateBuffer, cb, d, o, n, p);
    BEGIN(r_upd, E_vkCmdUpdateBuffer, A8(n)); r->d = d; r->o = o; r->n = n; r->p = cpy(&at, p, (size_t)n); END();
}
static void VKAPI_CALL e_vkCmdFillBuffer(VkCommandBuffer cb, VkBuffer d, VkDeviceSize o, VkDeviceSize n, uint32_t v) {
    DIRECT(vkCmdFillBuffer, cb, d, o, n, v);
    BEGIN(r_fill, E_vkCmdFillBuffer, 0); r->d = d; r->o = o; r->n = n; r->v = v; END();
}
static void VKAPI_CALL e_vkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage im, VkImageLayout l, uint32_t n, const VkBufferImageCopy *rg) {
    DIRECT(vkCmdCopyBufferToImage, cb, b, im, l, n, rg);
    BEGIN(r_b2i, E_vkCmdCopyBufferToImage, A8(n * sizeof *rg)); r->b = b; r->im = im; r->l = l; r->n = n; r->r = (void *)cpy(&at, rg, n * sizeof *rg); END();
}
static void VKAPI_CALL e_vkCmdCopyImageToBuffer(VkCommandBuffer cb, VkImage im, VkImageLayout l, VkBuffer b, uint32_t n, const VkBufferImageCopy *rg) {
    DIRECT(vkCmdCopyImageToBuffer, cb, im, l, b, n, rg);
    BEGIN(r_b2i, E_vkCmdCopyImageToBuffer, A8(n * sizeof *rg)); r->b = b; r->im = im; r->l = l; r->n = n; r->r = (void *)cpy(&at, rg, n * sizeof *rg); END();
}
static void VKAPI_CALL e_vkCmdCopyImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy *rg) {
    DIRECT(vkCmdCopyImage, cb, s, sl, d, dl, n, rg);
    BEGIN(r_i2i, E_vkCmdCopyImage, A8(n * sizeof *rg)); r->s = s; r->sl = sl; r->d = d; r->dl = dl; r->n = n; r->r = cpy(&at, rg, n * sizeof *rg); END();
}
static void VKAPI_CALL e_vkCmdBlitImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit *rg, VkFilter f) {
    DIRECT(vkCmdBlitImage, cb, s, sl, d, dl, n, rg, f);
    BEGIN(r_i2i, E_vkCmdBlitImage, A8(n * sizeof *rg)); r->s = s; r->sl = sl; r->d = d; r->dl = dl; r->n = n; r->f = f; r->r = cpy(&at, rg, n * sizeof *rg); END();
}
static void VKAPI_CALL e_vkCmdResolveImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageResolve *rg) {
    DIRECT(vkCmdResolveImage, cb, s, sl, d, dl, n, rg);
    BEGIN(r_i2i, E_vkCmdResolveImage, A8(n * sizeof *rg)); r->s = s; r->sl = sl; r->d = d; r->dl = dl; r->n = n; r->r = cpy(&at, rg, n * sizeof *rg); END();
}
static void VKAPI_CALL e_vkCmdClearColorImage(VkCommandBuffer cb, VkImage im, VkImageLayout l, const VkClearColorValue *v, uint32_t n, const VkImageSubresourceRange *rg) {
    DIRECT(vkCmdClearColorImage, cb, im, l, v, n, rg);
    BEGIN(r_clr, E_vkCmdClearColorImage, A8(n * sizeof *rg)); r->im = im; r->l = l; r->v.color = *v; r->n = n; r->r = (void *)cpy(&at, rg, n * sizeof *rg); END();
}
static void VKAPI_CALL e_vkCmdClearDepthStencilImage(VkCommandBuffer cb, VkImage im, VkImageLayout l, const VkClearDepthStencilValue *v, uint32_t n, const VkImageSubresourceRange *rg) {
    DIRECT(vkCmdClearDepthStencilImage, cb, im, l, v, n, rg);
    BEGIN(r_clr, E_vkCmdClearDepthStencilImage, A8(n * sizeof *rg)); r->im = im; r->l = l; r->v.depthStencil = *v; r->n = n; r->r = (void *)cpy(&at, rg, n * sizeof *rg); END();
}
static void VKAPI_CALL e_vkCmdClearAttachments(VkCommandBuffer cb, uint32_t na, const VkClearAttachment *a, uint32_t nr, const VkClearRect *rc) {
    DIRECT(vkCmdClearAttachments, cb, na, a, nr, rc);
    BEGIN(r_clra, E_vkCmdClearAttachments, A8(na * sizeof *a) + A8(nr * sizeof *rc)); r->na = na; r->nr = nr; r->a = (void *)cpy(&at, a, na * sizeof *a); r->r = (void *)cpy(&at, rc, nr * sizeof *rc); END();
}
static void VKAPI_CALL e_vkCmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    DIRECT(vkCmdBeginRendering, cb, ri);
    int pn = ri->pNext != NULL;
    for (uint32_t k = 0; k < ri->colorAttachmentCount; k++) pn |= ri->pColorAttachments[k].pNext != NULL;
    if (ri->pDepthAttachment) pn |= ri->pDepthAttachment->pNext != NULL;
    if (ri->pStencilAttachment) pn |= ri->pStencilAttachment->pNext != NULL;
    if (pn) FALLBACK(vkCmdBeginRendering, cb, ri);
    size_t na = ri->colorAttachmentCount * sizeof(VkRenderingAttachmentInfo), one = sizeof(VkRenderingAttachmentInfo);
    BEGIN(r_rend, E_vkCmdBeginRendering, A8(na) + 2 * A8(one));
    r->ri = *ri;
    r->ri.pColorAttachments = (void *)cpy(&at, ri->pColorAttachments, na);
    r->ri.pDepthAttachment = ri->pDepthAttachment ? (void *)cpy(&at, ri->pDepthAttachment, one) : NULL;
    r->ri.pStencilAttachment = ri->pStencilAttachment ? (void *)cpy(&at, ri->pStencilAttachment, one) : NULL;
    END();
}
static void VKAPI_CALL e_vkCmdEndRendering(VkCommandBuffer cb) { DIRECT(vkCmdEndRendering, cb); BEGIN(r_val, E_vkCmdEndRendering, 0); END(); }
static void VKAPI_CALL e_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
    DIRECT(vkCmdBindPipeline, cb, bp, p); BEGIN(r_pipe, E_vkCmdBindPipeline, 0); r->bp = bp; r->p = p; END();
}
static void VKAPI_CALL e_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n, const VkDescriptorSet *s, uint32_t nd, const uint32_t *d) {
    DIRECT(vkCmdBindDescriptorSets, cb, bp, l, first, n, s, nd, d);
    BEGIN(r_sets, E_vkCmdBindDescriptorSets, A8(n * sizeof *s) + A8(nd * sizeof *d)); r->bp = bp; r->l = l; r->first = first; r->n = n; r->nd = nd;
    r->s = (void *)cpy(&at, s, n * sizeof *s); r->d = nd ? (void *)cpy(&at, d, nd * sizeof *d) : NULL; END();
}
static void VKAPI_CALL e_vkCmdBindVertexBuffers2(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o, const VkDeviceSize *sz, const VkDeviceSize *st) {
    DIRECT(vkCmdBindVertexBuffers2, cb, first, n, b, o, sz, st);
    size_t a = n * sizeof(VkDeviceSize);
    BEGIN(r_vb, E_vkCmdBindVertexBuffers2, A8(n * sizeof *b) + 3 * A8(a)); r->first = first; r->n = n;
    r->b = (void *)cpy(&at, b, n * sizeof *b); r->o = (void *)cpy(&at, o, a); r->sz = sz ? (void *)cpy(&at, sz, a) : NULL; r->st = st ? (void *)cpy(&at, st, a) : NULL; END();
}
static void VKAPI_CALL e_vkCmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t) {
    DIRECT(vkCmdBindIndexBuffer, cb, b, o, t); BEGIN(r_ib, E_vkCmdBindIndexBuffer, 0); r->b = b; r->o = o; r->t = t; END();
}
static void VKAPI_CALL e_vkCmdDraw(VkCommandBuffer cb, uint32_t n, uint32_t i, uint32_t f, uint32_t fi) {
    DIRECT(vkCmdDraw, cb, n, i, f, fi); BEGIN(r_draw, E_vkCmdDraw, 0); r->a = n; r->b = i; r->c = f; r->d = fi; END();
}
static void VKAPI_CALL e_vkCmdDrawIndexed(VkCommandBuffer cb, uint32_t n, uint32_t i, uint32_t f, int32_t vo, uint32_t fi) {
    DIRECT(vkCmdDrawIndexed, cb, n, i, f, vo, fi); BEGIN(r_draw, E_vkCmdDrawIndexed, 0); r->a = n; r->b = i; r->c = f; r->e = vo; r->f = fi; END();
}
static void VKAPI_CALL e_vkCmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st) {
    DIRECT(vkCmdDrawIndirect, cb, b, o, n, st); BEGIN(r_ind, E_vkCmdDrawIndirect, 0); r->b = b; r->o = o; r->n = n; r->st = st; END();
}
static void VKAPI_CALL e_vkCmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st) {
    DIRECT(vkCmdDrawIndexedIndirect, cb, b, o, n, st); BEGIN(r_ind, E_vkCmdDrawIndexedIndirect, 0); r->b = b; r->o = o; r->n = n; r->st = st; END();
}
typedef struct { CB_FIELD VkBuffer b, cb2; VkDeviceSize o, co; uint32_t n, st; } r_indc;   // indirect-count draws: arguments at b + o, the count at cb2 + co, at most n, stride st
static void VKAPI_CALL e_vkCmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t st) {
    DIRECT(vkCmdDrawIndirectCount, cb, b, o, cbuf, co, n, st); BEGIN(r_indc, E_vkCmdDrawIndirectCount, 0); r->b = b; r->o = o; r->cb2 = cbuf; r->co = co; r->n = n; r->st = st; END();
}
static void VKAPI_CALL e_vkCmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t st) {
    DIRECT(vkCmdDrawIndexedIndirectCount, cb, b, o, cbuf, co, n, st); BEGIN(r_indc, E_vkCmdDrawIndexedIndirectCount, 0); r->b = b; r->o = o; r->cb2 = cbuf; r->co = co; r->n = n; r->st = st; END();
}
static void VKAPI_CALL e_vkCmdSetDepthBounds(VkCommandBuffer cb, float lo, float hi) {
    DIRECT(vkCmdSetDepthBounds, cb, lo, hi); BEGIN(r_val, E_vkCmdSetDepthBounds, 0); r->f[0] = lo; r->f[1] = hi; END();
}
static void VKAPI_CALL e_vkCmdDrawMeshTasksEXT(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    DIRECT(vkCmdDrawMeshTasksEXT, cb, x, y, z); BEGIN(r_draw, E_vkCmdDrawMeshTasksEXT, 0); r->a = x; r->b = y; r->c = z; END();
}
static void VKAPI_CALL e_vkCmdDrawMeshTasksIndirectEXT(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st) {
    DIRECT(vkCmdDrawMeshTasksIndirectEXT, cb, b, o, n, st); BEGIN(r_ind, E_vkCmdDrawMeshTasksIndirectEXT, 0); r->b = b; r->o = o; r->n = n; r->st = st; END();
}
static void VKAPI_CALL e_vkCmdDrawMeshTasksIndirectCountEXT(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t st) {
    DIRECT(vkCmdDrawMeshTasksIndirectCountEXT, cb, b, o, cbuf, co, n, st); BEGIN(r_indc, E_vkCmdDrawMeshTasksIndirectCountEXT, 0); r->b = b; r->o = o; r->cb2 = cbuf; r->co = co; r->n = n; r->st = st; END();
}
static void VKAPI_CALL e_vkCmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    DIRECT(vkCmdDispatch, cb, x, y, z); BEGIN(r_draw, E_vkCmdDispatch, 0); r->a = x; r->b = y; r->c = z; END();
}
static void VKAPI_CALL e_vkCmdDispatchBase(VkCommandBuffer cb, uint32_t bx, uint32_t by, uint32_t bz, uint32_t x, uint32_t y, uint32_t z) {
    DIRECT(vkCmdDispatchBase, cb, bx, by, bz, x, y, z); BEGIN(r_draw, E_vkCmdDispatchBase, 0); r->a = bx; r->b = by; r->c = bz; r->d = x; r->f = y; r->e = (int32_t)z; END();
}
static void VKAPI_CALL e_vkCmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o) {
    DIRECT(vkCmdDispatchIndirect, cb, b, o); BEGIN(r_ind, E_vkCmdDispatchIndirect, 0); r->b = b; r->o = o; END();
}
static void VKAPI_CALL e_vkCmdSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport *v) {
    DIRECT(vkCmdSetViewport, cb, first, n, v); BEGIN(r_vps, E_vkCmdSetViewport, A8(n * sizeof *v)); r->first = first; r->n = n; r->p = cpy(&at, v, n * sizeof *v); END();
}
static void VKAPI_CALL e_vkCmdSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D *v) {
    DIRECT(vkCmdSetScissor, cb, first, n, v); BEGIN(r_vps, E_vkCmdSetScissor, A8(n * sizeof *v)); r->first = first; r->n = n; r->p = cpy(&at, v, n * sizeof *v); END();
}
#define ONE(f, T) static void VKAPI_CALL e_##f(VkCommandBuffer cb, T v) { DIRECT(f, cb, v); BEGIN(r_val, E_##f, 0); r->v[0] = (uint32_t)v; END(); }
ONE(vkCmdSetCullMode, VkCullModeFlags) ONE(vkCmdSetFrontFace, VkFrontFace) ONE(vkCmdSetPrimitiveTopology, VkPrimitiveTopology)
ONE(vkCmdSetDepthTestEnable, VkBool32) ONE(vkCmdSetDepthWriteEnable, VkBool32) ONE(vkCmdSetDepthCompareOp, VkCompareOp) ONE(vkCmdSetDepthBoundsTestEnable, VkBool32)
ONE(vkCmdSetStencilTestEnable, VkBool32) ONE(vkCmdSetDepthBiasEnable, VkBool32) ONE(vkCmdSetRasterizerDiscardEnable, VkBool32) ONE(vkCmdSetPrimitiveRestartEnable, VkBool32)
static void VKAPI_CALL e_vkCmdSetStencilOp(VkCommandBuffer cb, VkStencilFaceFlags fc, VkStencilOp a, VkStencilOp b, VkStencilOp c, VkCompareOp d) {
    DIRECT(vkCmdSetStencilOp, cb, fc, a, b, c, d); BEGIN(r_val, E_vkCmdSetStencilOp, 0); r->v[0] = fc; r->v[1] = a; r->v[2] = b; r->v[3] = c; r->v[4] = d; END();
}
#define TWO(f) static void VKAPI_CALL e_##f(VkCommandBuffer cb, VkStencilFaceFlags fc, uint32_t v) { DIRECT(f, cb, fc, v); BEGIN(r_val, E_##f, 0); r->v[0] = fc; r->v[1] = v; END(); }
TWO(vkCmdSetStencilCompareMask) TWO(vkCmdSetStencilWriteMask) TWO(vkCmdSetStencilReference)
static void VKAPI_CALL e_vkCmdSetDepthBias(VkCommandBuffer cb, float a, float b, float c) {
    DIRECT(vkCmdSetDepthBias, cb, a, b, c); BEGIN(r_val, E_vkCmdSetDepthBias, 0); r->f[0] = a; r->f[1] = b; r->f[2] = c; END();
}
static void VKAPI_CALL e_vkCmdSetBlendConstants(VkCommandBuffer cb, const float c[4]) {
    DIRECT(vkCmdSetBlendConstants, cb, c); BEGIN(r_val, E_vkCmdSetBlendConstants, 0); memcpy(r->f, c, 16); END();
}
static void VKAPI_CALL e_vkCmdSetLineWidth(VkCommandBuffer cb, float w) { DIRECT(vkCmdSetLineWidth, cb, w); BEGIN(r_val, E_vkCmdSetLineWidth, 0); r->f[0] = w; END(); }
static int is_img(VkDescriptorType t) { return t == VK_DESCRIPTOR_TYPE_SAMPLER || t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT; }
static int is_texel(VkDescriptorType t) { return t == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER; }
// A write's descriptor array (the one its type reads) and its size in bytes; inline uniform blocks and acceleration structures (pNext) are not copied
static const void *info_of(const VkWriteDescriptorSet *w, size_t *n) {
    if (is_img(w->descriptorType)) { *n = w->descriptorCount * sizeof(VkDescriptorImageInfo); return w->pImageInfo; }
    if (is_texel(w->descriptorType)) { *n = w->descriptorCount * sizeof(VkBufferView); return w->pTexelBufferView; }
    *n = w->descriptorCount * sizeof(VkDescriptorBufferInfo); return w->pBufferInfo;
}
// EglantinePS5: a call record the caller fills in place (no copy of its argument): vka_enc_call_begin gives the n bytes in the ring (NULL: the encoder is off for
// this command buffer, the caller makes the call itself), vka_enc_call_end hands it over. One at a time, on the recording thread (g_open_call: g_pr above)
void *vka_enc_call_begin(void (*fn)(const void *), size_t n) {
    VkCommandBuffer cb = atomic_load_explicit(&g_ecb, memory_order_relaxed); if (!cb) return NULL;
    r_call *r = rec_alloc(E_CALL, A8(sizeof(r_call)) + A8(n)); r->cb = cb; r->fn = fn; g_open_call = r;
    return (uint8_t *)r + A8(sizeof(r_call));
}
void vka_enc_call_end(void) { rec_done(((r_call *)g_open_call)->h.size); g_open_call = NULL; }
// The driver's own descriptor entry points (the ones vk.* reach are the ring's while the encoder records), for calls made on the encoder thread; NULL: not hooked
void vka_enc_real_desc(PFN_vkCmdPushDescriptorSetKHR *push, PFN_vkCmdBindDescriptorSets *bind) { *push = R.vkCmdPushDescriptorSetKHR; *bind = R.vkCmdBindDescriptorSets; }
static void VKAPI_CALL e_vkCmdPushDescriptorSetKHR(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n, const VkWriteDescriptorSet *w) {
    DIRECT(vkCmdPushDescriptorSetKHR, cb, bp, l, set, n, w);
    size_t extra = A8(n * sizeof *w);
    for (uint32_t k = 0; k < n; k++) { size_t sz; if (w[k].pNext || !info_of(&w[k], &sz)) FALLBACK(vkCmdPushDescriptorSetKHR, cb, bp, l, set, n, w); extra += A8(sz); }
    BEGIN(r_push, E_vkCmdPushDescriptorSetKHR, extra); r->bp = bp; r->l = l; r->set = set; r->n = n;
    VkWriteDescriptorSet *ww = (VkWriteDescriptorSet *)cpy(&at, w, n * sizeof *w); r->w = ww;
    for (uint32_t k = 0; k < n; k++) {
        size_t sz; const void *src = info_of(&w[k], &sz); void *p = cpy(&at, src, sz);
        ww[k].pImageInfo = NULL; ww[k].pBufferInfo = NULL; ww[k].pTexelBufferView = NULL;
        if (is_img(w[k].descriptorType)) ww[k].pImageInfo = p; else if (is_texel(w[k].descriptorType)) ww[k].pTexelBufferView = p; else ww[k].pBufferInfo = p;
    }
    END();
}
static void VKAPI_CALL e_vkCmdSetVertexInputEXT(VkCommandBuffer cb, uint32_t nb, const VkVertexInputBindingDescription2EXT *b, uint32_t na, const VkVertexInputAttributeDescription2EXT *a) {
    DIRECT(vkCmdSetVertexInputEXT, cb, nb, b, na, a);
    for (uint32_t k = 0; k < nb; k++) if (b[k].pNext) FALLBACK(vkCmdSetVertexInputEXT, cb, nb, b, na, a);
    for (uint32_t k = 0; k < na; k++) if (a[k].pNext) FALLBACK(vkCmdSetVertexInputEXT, cb, nb, b, na, a);
    BEGIN(r_vin, E_vkCmdSetVertexInputEXT, A8(nb * sizeof *b) + A8(na * sizeof *a)); r->nb = nb; r->na = na; r->b = (void *)cpy(&at, b, nb * sizeof *b); r->a = (void *)cpy(&at, a, na * sizeof *a); END();
}
static void VKAPI_CALL e_vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t o, uint32_t n, const void *p) {
    DIRECT(vkCmdPushConstants, cb, l, st, o, n, p);
    BEGIN(r_pc, E_vkCmdPushConstants, A8(n)); r->l = l; r->st = st; r->o = o; r->n = n; r->p = cpy(&at, p, n); END();
}

// ---------- The encoder thread ----------
// EglantinePS5: the graphics pipeline bound in each command buffer, as the encoder hands the calls to the driver. A draw with none bound crashed RADV in
// radv_get_vgt_shader_key (a null shader at 0x199: a racing game's race, several runs, with memory to spare once): such a draw is skipped and logged instead
enum { GB_N = 64 };
static _Atomic(VkCommandBuffer) g_gb_cb[GB_N]; static _Atomic(VkPipeline) g_gb_p[GB_N];
static int gb_slot(VkCommandBuffer cb, int make) {
    for (int i = 0; i < GB_N; i++) if (atomic_load(&g_gb_cb[i]) == cb) return i;
    if (!make) return -1;
    for (int i = 0; i < GB_N; i++) { VkCommandBuffer none = VK_NULL_HANDLE; if (atomic_compare_exchange_strong(&g_gb_cb[i], &none, cb)) return i; }
    return -1;
}
void vka_enc_cb_begun(VkCommandBuffer cb) { int i = gb_slot(cb, 0); if (i >= 0) atomic_store(&g_gb_p[i], VK_NULL_HANDLE); }   // (vka_exec.c: after its vkBeginCommandBuffer)
// EglantinePS5: gb_slot for the encoder thread's records (run): the command buffer it asked for last again without the scan (every draw and pipeline bind walked up
// to GB_N atomics: ~0.6 % of the encoder's working time, profile prof3-2p). A slot, once a command buffer's, stays its: the answer holds. The encoder thread only
static int gb_slot_enc(VkCommandBuffer cb, int make) {
    static VkCommandBuffer lc; static int li = -1;
    if (li >= 0 && cb == lc) return li;
    const int i = gb_slot(cb, make);
    if (i >= 0) { lc = cb; li = i; }
    return i;
}
static int gb_draw_ok(VkCommandBuffer cb, const char *what) {
    int i = gb_slot_enc(cb, 0);
    if (i >= 0 && atomic_load(&g_gb_p[i])) return 1;
    if (i < 0) return 1;   // (a command buffer never seen binding: not followed, left alone)
    static _Atomic unsigned n; unsigned k = atomic_fetch_add(&n, 1);
    if (k < 16 || !(k & (k - 1))) VRED("%s with no graphics pipeline bound in command buffer %p: skipped (%u so far)", what, (void *)cb, k + 1);
    return 0;
}
static void run(const hdr *h) {
    #define C(T) const T *r = (const T *)h; (void)r
    switch (h->id) {
    case E_vkCmdPipelineBarrier: { C(r_bar); R.vkCmdPipelineBarrier(r->cb, r->s, r->d, r->f, r->nm, r->nm ? r->m : NULL, r->nb, r->nb ? r->b : NULL, r->ni, r->ni ? r->i : NULL); break; }
    case E_vkCmdCopyBuffer: { C(r_cpb); R.vkCmdCopyBuffer(r->cb, r->s, r->d, r->n, r->r); break; }
    case E_vkCmdUpdateBuffer: { C(r_upd); R.vkCmdUpdateBuffer(r->cb, r->d, r->o, r->n, r->p); break; }
    case E_vkCmdFillBuffer: { C(r_fill); R.vkCmdFillBuffer(r->cb, r->d, r->o, r->n, r->v); break; }
    case E_vkCmdCopyBufferToImage: { C(r_b2i); R.vkCmdCopyBufferToImage(r->cb, r->b, r->im, r->l, r->n, r->r); break; }
    case E_vkCmdCopyImageToBuffer: { C(r_b2i); R.vkCmdCopyImageToBuffer(r->cb, r->im, r->l, r->b, r->n, r->r); break; }
    case E_vkCmdCopyImage: { C(r_i2i); R.vkCmdCopyImage(r->cb, r->s, r->sl, r->d, r->dl, r->n, r->r); break; }
    case E_vkCmdBlitImage: { C(r_i2i); R.vkCmdBlitImage(r->cb, r->s, r->sl, r->d, r->dl, r->n, r->r, r->f); break; }
    case E_vkCmdResolveImage: { C(r_i2i); R.vkCmdResolveImage(r->cb, r->s, r->sl, r->d, r->dl, r->n, r->r); break; }
    case E_vkCmdClearColorImage: { C(r_clr); R.vkCmdClearColorImage(r->cb, r->im, r->l, &r->v.color, r->n, r->r); break; }
    case E_vkCmdClearDepthStencilImage: { C(r_clr); R.vkCmdClearDepthStencilImage(r->cb, r->im, r->l, &r->v.depthStencil, r->n, r->r); break; }
    case E_vkCmdClearAttachments: { C(r_clra); R.vkCmdClearAttachments(r->cb, r->na, r->a, r->nr, r->r); break; }
    case E_vkCmdBeginRendering: { C(r_rend); R.vkCmdBeginRendering(r->cb, &r->ri); break; }
    case E_vkCmdEndRendering: { C(r_val); R.vkCmdEndRendering(r->cb); break; }
    case E_vkCmdBindPipeline: { C(r_pipe); R.vkCmdBindPipeline(r->cb, r->bp, r->p);
        if (r->bp == VK_PIPELINE_BIND_POINT_GRAPHICS) { int i = gb_slot_enc(r->cb, 1); if (i >= 0) atomic_store(&g_gb_p[i], r->p); } break; }
    case E_vkCmdBindDescriptorSets: { C(r_sets); R.vkCmdBindDescriptorSets(r->cb, r->bp, r->l, r->first, r->n, r->s, r->nd, r->d); break; }
    case E_vkCmdBindVertexBuffers2: { C(r_vb); R.vkCmdBindVertexBuffers2(r->cb, r->first, r->n, r->b, r->o, r->sz, r->st); break; }
    case E_vkCmdBindIndexBuffer: { C(r_ib); R.vkCmdBindIndexBuffer(r->cb, r->b, r->o, r->t); break; }
    case E_vkCmdDraw: { C(r_draw); if (gb_draw_ok(r->cb, "vkCmdDraw")) R.vkCmdDraw(r->cb, r->a, r->b, r->c, r->d); break; }
    case E_vkCmdDrawIndexed: { C(r_draw); if (gb_draw_ok(r->cb, "vkCmdDrawIndexed")) R.vkCmdDrawIndexed(r->cb, r->a, r->b, r->c, r->e, r->f); break; }
    case E_vkCmdDrawIndirect: { C(r_ind); if (gb_draw_ok(r->cb, "vkCmdDrawIndirect")) R.vkCmdDrawIndirect(r->cb, r->b, r->o, r->n, r->st); break; }
    case E_vkCmdDrawIndexedIndirect: { C(r_ind); if (gb_draw_ok(r->cb, "vkCmdDrawIndexedIndirect")) R.vkCmdDrawIndexedIndirect(r->cb, r->b, r->o, r->n, r->st); break; }
    case E_vkCmdDispatch: { C(r_draw); R.vkCmdDispatch(r->cb, r->a, r->b, r->c); break; }
    case E_vkCmdDrawMeshTasksEXT: { C(r_draw); R.vkCmdDrawMeshTasksEXT(r->cb, r->a, r->b, r->c); break; }
    case E_vkCmdDrawMeshTasksIndirectEXT: { C(r_ind); R.vkCmdDrawMeshTasksIndirectEXT(r->cb, r->b, r->o, r->n, r->st); break; }
    case E_vkCmdDrawMeshTasksIndirectCountEXT: { C(r_indc); R.vkCmdDrawMeshTasksIndirectCountEXT(r->cb, r->b, r->o, r->cb2, r->co, r->n, r->st); break; }
    case E_vkCmdDrawIndirectCount: { C(r_indc); R.vkCmdDrawIndirectCount(r->cb, r->b, r->o, r->cb2, r->co, r->n, r->st); break; }
    case E_vkCmdDrawIndexedIndirectCount: { C(r_indc); R.vkCmdDrawIndexedIndirectCount(r->cb, r->b, r->o, r->cb2, r->co, r->n, r->st); break; }
    case E_vkCmdSetDepthBounds: { C(r_val); R.vkCmdSetDepthBounds(r->cb, r->f[0], r->f[1]); break; }
    case E_vkCmdDispatchBase: { C(r_draw); R.vkCmdDispatchBase(r->cb, r->a, r->b, r->c, r->d, r->f, (uint32_t)r->e); break; }
    case E_vkCmdDispatchIndirect: { C(r_ind); R.vkCmdDispatchIndirect(r->cb, r->b, r->o); break; }
    case E_vkCmdSetViewport: { C(r_vps); R.vkCmdSetViewport(r->cb, r->first, r->n, r->p); break; }
    case E_vkCmdSetScissor: { C(r_vps); R.vkCmdSetScissor(r->cb, r->first, r->n, r->p); break; }
    case E_vkCmdSetCullMode: { C(r_val); R.vkCmdSetCullMode(r->cb, r->v[0]); break; }
    case E_vkCmdSetFrontFace: { C(r_val); R.vkCmdSetFrontFace(r->cb, (VkFrontFace)r->v[0]); break; }
    case E_vkCmdSetPrimitiveTopology: { C(r_val); R.vkCmdSetPrimitiveTopology(r->cb, (VkPrimitiveTopology)r->v[0]); break; }
    case E_vkCmdSetDepthTestEnable: { C(r_val); R.vkCmdSetDepthTestEnable(r->cb, r->v[0]); break; }
    case E_vkCmdSetDepthWriteEnable: { C(r_val); R.vkCmdSetDepthWriteEnable(r->cb, r->v[0]); break; }
    case E_vkCmdSetDepthCompareOp: { C(r_val); R.vkCmdSetDepthCompareOp(r->cb, (VkCompareOp)r->v[0]); break; }
    case E_vkCmdSetDepthBoundsTestEnable: { C(r_val); R.vkCmdSetDepthBoundsTestEnable(r->cb, r->v[0]); break; }
    case E_vkCmdSetStencilTestEnable: { C(r_val); R.vkCmdSetStencilTestEnable(r->cb, r->v[0]); break; }
    case E_vkCmdSetStencilOp: { C(r_val); R.vkCmdSetStencilOp(r->cb, r->v[0], (VkStencilOp)r->v[1], (VkStencilOp)r->v[2], (VkStencilOp)r->v[3], (VkCompareOp)r->v[4]); break; }
    case E_vkCmdSetStencilCompareMask: { C(r_val); R.vkCmdSetStencilCompareMask(r->cb, r->v[0], r->v[1]); break; }
    case E_vkCmdSetStencilWriteMask: { C(r_val); R.vkCmdSetStencilWriteMask(r->cb, r->v[0], r->v[1]); break; }
    case E_vkCmdSetStencilReference: { C(r_val); R.vkCmdSetStencilReference(r->cb, r->v[0], r->v[1]); break; }
    case E_vkCmdSetDepthBias: { C(r_val); R.vkCmdSetDepthBias(r->cb, r->f[0], r->f[1], r->f[2]); break; }
    case E_vkCmdSetDepthBiasEnable: { C(r_val); R.vkCmdSetDepthBiasEnable(r->cb, r->v[0]); break; }
    case E_vkCmdSetRasterizerDiscardEnable: { C(r_val); R.vkCmdSetRasterizerDiscardEnable(r->cb, r->v[0]); break; }
    case E_vkCmdSetPrimitiveRestartEnable: { C(r_val); R.vkCmdSetPrimitiveRestartEnable(r->cb, r->v[0]); break; }
    case E_vkCmdSetBlendConstants: { C(r_val); R.vkCmdSetBlendConstants(r->cb, r->f); break; }
    case E_vkCmdSetLineWidth: { C(r_val); R.vkCmdSetLineWidth(r->cb, r->f[0]); break; }
    case E_vkCmdPushDescriptorSetKHR: { C(r_push); R.vkCmdPushDescriptorSetKHR(r->cb, r->bp, r->l, r->set, r->n, r->w); break; }
    case E_vkCmdSetVertexInputEXT: { C(r_vin); R.vkCmdSetVertexInputEXT(r->cb, r->nb, r->b, r->na, r->a); break; }
    case E_vkCmdPushConstants: { C(r_pc); R.vkCmdPushConstants(r->cb, r->l, r->st, r->o, r->n, r->p); break; }
    case E_CALL: { C(r_call); atomic_store_explicit(&g_en.call_fn, (void *)r->fn, memory_order_relaxed); r->fn((const uint8_t *)r + A8(sizeof *r)); break; }
    default: break;
    }
    #undef C
}
void vka_perf_thread(int nice);
// EglantinePS5 (DM_VK_SUBMIT_LIST): steps in the ordered submit list (vka_exec.c) not taken yet; the list's head step can go now
// (DM_VK_SUBMIT_THREAD: vka_sl_own, the list is the submit thread's: the encoder thread takes none of its steps and never looks at it)
#define SL_PENDING() (!atomic_load_explicit(&vka_sl_own, memory_order_relaxed) && \
                      atomic_load_explicit(&vka_sl_tail, memory_order_acquire) != atomic_load_explicit(&vka_sl_head, memory_order_relaxed))
#define SL_READY() (SL_PENDING() && vka_sub_ready())
// EglantinePS5 (DM_VK_PW_DEFER, vka_exec.c): a part queued behind a worker's part may go now (the worker done); vka_pw_poll sends what is ready
int vka_pw_poll_ready(void); void vka_pw_poll(void);
extern __thread int vka_t_enc;
#define PW_READY() vka_pw_poll_ready()
static void *enc_main(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk-enc");
    vka_perf_thread(-8);   // the ADPF session and the replay thread's priority
    vka_t_enc = 1;   // (EglantinePS5, DM_VK_PW_DEFER: parts are deferred on this thread only)
    uint64_t t = 0, tp = 0;   // the records taken; the tail stored last
    for (;;) {
        uint64_t h = atomic_load_explicit(&g_head, memory_order_acquire);
        if (t == h) {
            if (SL_PENDING()) vka_sub_drain();   // (DM_VK_SUBMIT_LIST: the list's steps that are ready, before the spin and the sleep)
            if (PW_READY()) vka_pw_poll();   // (EglantinePS5, DM_VK_PW_DEFER: the parts that are ready)
            // Empty: spin while the replay thread is recording (its next call comes within microseconds), then sleep until a call comes
            uint64_t t0 = 0; int i = 0;
            for (;;) {
                h = atomic_load_explicit(&g_head, memory_order_acquire); if (h != t) break;
                wait_change(&g_head, t);
                if (++i % 64 == 0) { if (SL_READY() || PW_READY()) break; uint64_t n = mono_ns(); if (!t0) t0 = n; else if (n - t0 > 200000) break; }
            }
            if (h == t) {
                if (SL_READY() || PW_READY()) continue;   // (DM_VK_SUBMIT_LIST: a worker's part recorded meanwhile, or a step added: taken first; DM_VK_PW_DEFER: a part ready)
                if (vka_leaving()) break;   // Lichii: the shutdown
                uint32_t s = atomic_load(&g_cseq);   // (an event count, as wait_tail's)
                atomic_store(&g_csleep, 1);
                atomic_thread_fence(memory_order_seq_cst);
                // (DM_VK_SUBMIT_LIST: the list checked again after the flag; a worker that finishes, and the replay thread adding a step, store first and then read the
                // flag with a full fence between, vka_enc_kick: one of the two sees the other)
                if (atomic_load(&g_head) == t && !SL_READY() && !PW_READY() && fwait(&g_cseq, s) && errno == ETIMEDOUT && atomic_load(&g_head) != t) {
                    static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 8) VRED("command encoder: woke by its timeout with calls waiting (head %llu, tail %llu, sleep flag %d)", (unsigned long long)atomic_load(&g_head), (unsigned long long)t, atomic_load(&g_csleep)); }
                atomic_store(&g_csleep, 0);
                continue;
            }
        }
        uint64_t b0 = mono_ns();
        while (t != h) {
            const hdr *r = (const hdr *)(g_ring + t % RING);
            if (r->id != E_WRAP) {
                atomic_store_explicit(&g_running, (int)r->id, memory_order_relaxed);
                // (EglantinePS5: this thread alone writes the counts; the clock is read for the call records only, some 60 of a frame's 7,000)
                atomic_store_explicit(&g_en.kind[r->id], atomic_load_explicit(&g_en.kind[r->id], memory_order_relaxed) + 1, memory_order_relaxed);
                if (r->id == E_CALL) { const uint64_t c0 = mono_ns(); run(r); atomic_fetch_add_explicit(&g_en.step_ns, mono_ns() - c0, memory_order_relaxed); }
                else run(r);
                atomic_store_explicit(&g_running, -1, memory_order_relaxed);
            }
            t += r->size;
            // The tail is stored every TAIL_STEP bytes, and at once when the encoder has caught up with the head it read (so always before it sleeps, and the replay
            // thread's wait for everything made, vka_enc_sync, ends as before), when the ring is half full or more (the replay thread waits for room in it), and
            // while the replay thread waits (its flag)
            if (t == h || t - tp >= TAIL_STEP || h - t >= RING / 2 || atomic_load_explicit(&g_pwait, memory_order_relaxed)) {
                tp = t;
                atomic_store(&g_tail, t);
                atomic_thread_fence(memory_order_seq_cst);   // the tail before the replay thread's wait flag is read
                if (atomic_load(&g_pwait) && t >= atomic_load(&g_pwant)) { atomic_fetch_add(&g_pseq, 1); fwake(&g_pseq); }
            }
            if (SL_PENDING()) vka_sub_drain();   // (DM_VK_SUBMIT_LIST: a part the record ended, or a worker's part recorded: to the queue now)
            if (PW_READY()) vka_pw_poll();   // (EglantinePS5, DM_VK_PW_DEFER: a deferred part whose worker's part before it is recorded now)
            if (t == h) h = atomic_load_explicit(&g_head, memory_order_acquire);   // more came meanwhile
        }
        atomic_fetch_add_explicit(&g_busy_ns, mono_ns() - b0, memory_order_relaxed);
    }
    return NULL;
}

// ---------- Interface ----------
#define ENC_HOOK(f) R.f = vk.f; if (R.f) vk.f = e_##f;
void vka_enc_install(void) {   // vka_dev.c, once the device's entry points are loaded
    static int done; if (done) return; done = 1;
    ENC_FNS(ENC_HOOK)
}
static void enc_wake(void) { atomic_fetch_add(&g_cseq, 1); fwake(&g_cseq); }   // Lichii: the shutdown (vka_thread)
static int up(void) {
    if (g_up) return g_up > 0;
    g_ring = malloc(RING);
    if (!g_ring || vka_thread(enc_main, NULL, enc_wake)) { VRED("cannot start the command encoder thread: the replay thread records directly"); g_up = -1; return 0; }
    g_up = 1;
    VLOG("command encoder: the replay thread's Vulkan commands are recorded on a thread of their own (DM_VK_ENC=0: on the replay thread)");
    return 1;
}
void vka_enc_destroy(void) { free(g_ring); }   // Lichii: the teardown (vka_dev.c vka_destroy), after the thread left
// EglantinePS5 (DM_VK_BAR_DEDUP, default 1): a full barrier (vka_barrier_at) recorded right after another into the replay's command buffer, with no call between
// (the ring's head where the last one ended), is left out: it would order nothing the first did not. A racing game records ~1,200 a frame (a pass's end, a dispatch,
// the game's own barrier, ...), often back to back. Any sync (after which the replay may record directly), command-buffer change or stop forgets the last one
static uint64_t g_bar_at; static VkCommandBuffer g_bar_cb;
int vka_enc_bar_same(VkCommandBuffer cb) { return mine(cb) && cb == g_bar_cb && g_ph == g_bar_at; }
void vka_enc_bar_mark(VkCommandBuffer cb) { if (mine(cb)) { g_bar_cb = cb; g_bar_at = g_ph; } }
// The deferred barrier (above rec_alloc). g_n_overlap: dispatches recorded with none before them (vka_cs_overlap.h vka_cs_stats)
static uint64_t g_n_overlap; extern uint64_t vka_n_bar;
uint64_t vka_enc_overlaps(void) { return g_n_overlap; }
static void defer_flush(void) {
    if (!g_defer) return;
    VkCommandBuffer cb = g_defer_cb; g_defer = 0; g_defer_hold = 0; g_defer_cb = VK_NULL_HANDLE;
    if (!mine(cb)) return;   // (cannot be: every way out of recording cb comes through vka_enc_sync or vka_enc_detach, which flush first)
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    e_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    vka_n_bar++; g_bar_cb = cb; g_bar_at = g_ph;   // (a full barrier asked for right after it is the same one: DM_VK_BAR_DEDUP)
}
// The barrier after a dispatch into cb is left for the next record (1), or the caller records it (0: cb is not the encoder's)
int vka_enc_bar_defer(VkCommandBuffer cb) { if (!mine(cb)) return 0; g_defer = 1; g_defer_hold = 0; g_defer_cb = cb; return 1; }
int vka_enc_bar_deferred(VkCommandBuffer cb) { return g_defer && cb == g_defer_cb && mine(cb); }
// on: the records that follow (the next dispatch's) go in without the deferred barrier before them; off: the next record of any kind brings it again
void vka_enc_bar_hold(int on) { if (g_defer) { if (!on && g_defer_hold) g_n_overlap++; g_defer_hold = on; } }
void vka_enc_bar_flush(void) { defer_flush(); }
// A full barrier is about to be recorded by the caller: the deferred one is that one
void vka_enc_bar_drop(void) { g_defer = 0; g_defer_hold = 0; g_defer_cb = VK_NULL_HANDLE; }
void vka_enc_sync(void) {
    defer_flush();
    g_bar_cb = VK_NULL_HANDLE;
    flush_pub();
    if (g_ph != atomic_load_explicit(&g_tail, memory_order_acquire)) wait_tail(g_ph);
}
// The replay thread starts recording cb (after vkBeginCommandBuffer): its calls go through the ring when DM_VK_ENC is on
void vka_enc_start(VkCommandBuffer cb) {
    vka_enc_sync();
    extern int vka_gp_active;
    if (!VKA_ENV("DM_VK_ENC", 1) || vka_gp_active || vka_nan_on() || !up()) { atomic_store(&g_ecb, VK_NULL_HANDLE); return; }
    { int bt = VKA_ENV("DM_VK_ENC_BATCH", 4096); g_batch = bt < 0 ? 0 : bt > (1 << 20) ? (1 << 20) : (uint32_t)bt; }   // live: from this submission
    atomic_store(&g_ecb, cb);
}
// EglantinePS5 (DM_VK_ASYNC_COMMIT): the encoder can take this submission's calls (vka_enc_start's conditions)
int vka_enc_usable(void) { extern int vka_gp_active; return VKA_ENV("DM_VK_ENC", 1) && !vka_gp_active && !vka_nan_on() && up(); }
// vka_enc_start without the wait for the encoder: the calls before (an earlier submission's, its end) go on on the encoder thread, in order
void vka_enc_start_async(VkCommandBuffer cb) {
    defer_flush();
    g_bar_cb = VK_NULL_HANDLE;
    { int bt = VKA_ENV("DM_VK_ENC_BATCH", 4096); g_batch = bt < 0 ? 0 : bt > (1 << 20) ? (1 << 20) : (uint32_t)bt; }
    atomic_store(&g_ecb, cb);
}
// fn(arg copy) on the encoder thread in order, whether or not a command buffer is being recorded (1; 0: no encoder thread)
int vka_enc_post(void (*fn)(const void *), const void *arg, size_t n) {
    if (!up()) return 0;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    BEGIN(r_call, E_CALL, A8(n)); r->fn = fn; cpy(&at, arg, n); END();
    flush_pub();
    return 1;
}
// The replay thread stops deferring its calls without waiting (the submission's end was posted: vka_enc_post)
void vka_enc_detach(void) { defer_flush(); g_bar_cb = VK_NULL_HANDLE; atomic_store(&g_ecb, VK_NULL_HANDLE); flush_pub(); }
// EglantinePS5 (DM_VK_SUBMIT_LIST): the replay thread's calls handed over now (before it waits for the list)
void vka_enc_flush(void) { flush_pub(); }
// EglantinePS5 (DM_VK_SUBMIT_LIST, any thread): the encoder woken if it sleeps, after the caller stored what it may now find (a step added, a worker's part recorded):
// the store before the flag is read, as publish's
void vka_enc_kick(void) {
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load(&g_csleep) && atomic_exchange(&g_csleep, 0)) { atomic_fetch_add(&g_cseq, 1); fwake(&g_cseq); }
}
// Before vkEndCommandBuffer, a submit, or any other use of the command buffer or its pool: every call made
void vka_enc_stop(void) {
    if (!atomic_load_explicit(&g_ecb, memory_order_relaxed)) return;
    vka_enc_sync();
    atomic_store(&g_ecb, VK_NULL_HANDLE);
}
int vka_enc_on(void) { return atomic_load_explicit(&g_ecb, memory_order_relaxed) != VK_NULL_HANDLE; }
// EglantinePS5 (measurement, vka.h vka_block_line): where the encoder thread is, for the block lines: the record it runs (a call record by its function's name, vka_exec.c
// vka_exec_call_name), the bytes of calls behind it, and whether its tail stood still since the last look that saw it move (*stuck: those ms; 0 = it moved, or it is idle)
const char *vka_exec_call_name(const void *fn);
void vka_enc_where(char *o, size_t n, int *stuck) {
    static _Atomic uint64_t seen_tail, seen_t, look_t;   // (look_t: the last look; one 100 ms before it counts as a move)
    *stuck = 0;
    if (g_up <= 0) { snprintf(o, n, "off (the replay thread records itself)"); return; }
    const uint64_t t = mono_ns(), tl = atomic_load_explicit(&g_tail, memory_order_acquire), hd = atomic_load_explicit(&g_head, memory_order_acquire);
    const int r = atomic_load_explicit(&g_running, memory_order_relaxed);
    const uint64_t lk = atomic_exchange_explicit(&look_t, t, memory_order_relaxed);
    if (atomic_load_explicit(&seen_tail, memory_order_relaxed) != tl || !atomic_load_explicit(&seen_t, memory_order_relaxed) || !lk || t - lk > 100000000ull) {
        atomic_store_explicit(&seen_tail, tl, memory_order_relaxed); atomic_store_explicit(&seen_t, t, memory_order_relaxed); }
    const uint64_t since = atomic_load_explicit(&seen_t, memory_order_relaxed);
    if (r < 0 && hd <= tl) { snprintf(o, n, "idle (every call taken%s)", atomic_load_explicit(&g_csleep, memory_order_relaxed) ? ", asleep" : ""); return; }
    const int ms = t > since ? (int)((t - since) / 1000000ull) : 0;
    *stuck = ms;
    char rn[64];
    if (r == E_CALL) { const char *cn = vka_exec_call_name(atomic_load_explicit(&g_en.call_fn, memory_order_relaxed)); snprintf(rn, sizeof rn, "a call (%s)", cn ? cn : "another file's"); }
    else if (r < 0) snprintf(rn, sizeof rn, "between records");
    else {
        #define ENC_NAME(f) #f,
        static const char *const names[] = {"wrap", "call", ENC_FNS(ENC_NAME)};
        #undef ENC_NAME
        snprintf(rn, sizeof rn, "%s", r < (int)(sizeof names / sizeof names[0]) ? names[r] : "a record");
    }
    snprintf(o, n, "in %s, %llu bytes of calls behind it, its tail %s %d ms", rn, (unsigned long long)(hd > tl ? hd - tl : 0), ms ? "still for" : "moved within", ms);
}
int vka_enc_mine(VkCommandBuffer cb) { return mine(cb); }   // EglantinePS5: cb is the one the encoder records (the hooked vkCmd* calls into it go through the ring)
// EglantinePS5: the shutdown (nvn_shutdown.c, once the replay thread is idle): every record taken (an asynchronous commit's fence posted), within bound_ns; 1 = drained
int vka_enc_drained(uint64_t bound_ns) {
    if (g_up <= 0) return 1;
    const uint64_t t0 = mono_ns();
    while (atomic_load_explicit(&g_tail, memory_order_acquire) < atomic_load_explicit(&g_head, memory_order_acquire) || !vka_sub_empty()) {   // (DM_VK_SUBMIT_LIST: and the list's steps on the queue)
        if (mono_ns() - t0 > bound_ns) return 0;
        struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    return 1;
}
// fn(arg copy) on the encoder thread, in order with the deferred calls (1); 0 = the encoder is off: the caller makes the call itself
int vka_enc_call(void (*fn)(const void *), const void *arg, size_t n) {
    VkCommandBuffer cb = atomic_load_explicit(&g_ecb, memory_order_relaxed); if (!cb) return 0;
    if (g_defer) defer_flush();   // (what fn records is not known here: hold_takes)
    BEGIN(r_call, E_CALL, A8(n)); r->fn = fn; cpy(&at, arg, n); END();
    return 1;
}
// The replay thread goes on in another command buffer (a part of the submission, vka_exec.c chunk) whose reset and begin it queued with vka_enc_call
void vka_enc_switch(VkCommandBuffer cb) { g_bar_cb = VK_NULL_HANDLE; atomic_store(&g_ecb, cb); flush_pub(); }   // (the part's submit handed over at once)
void vka_enc_step_ns(uint64_t *drain, uint64_t *submit);   // (vka_exec.c)
void vka_enc_stats(char *b, size_t n, double frames) {   // per frame
    if (!g_n_calls || frames <= 0) { if (n) b[0] = 0; return; }
    const double busy = atomic_exchange(&g_busy_ns, 0) / 1e6 / frames;
    int k = snprintf(b, n, "command encoder per frame: %.0f calls (%.0f made directly to keep order), busy %.2f ms; the replay thread waited %.2f ms (%.1f times)", g_n_calls / frames, g_n_direct / frames,
             busy, g_wait_ns / 1e6 / frames, g_n_waits / frames);
    // EglantinePS5: what "busy" is made of (it counts the encoder's waits for the DM_VK_PAR workers: read as work it named the wrong thread, 16.6 ms of which 10.9 waited
    // and 3.8 were queue submits), and the calls by kind
    static uint64_t ld, ls, lk[E_N]; uint64_t dr, sb; vka_enc_step_ns(&dr, &sb);
    const double st = atomic_exchange(&g_en.step_ns, 0) / 1e6 / frames, wd = (dr - ld) / 1e6 / frames, ws = (sb - ls) / 1e6 / frames;
    ld = dr; ls = sb;
    if (k > 0 && (size_t)k < n) k += snprintf(b + k, n - (size_t)k, "; of the busy time: waiting for the workers' parts %.2f, queue submits %.2f, the parts' other steps %.2f, the replay thread's own calls %.2f; by kind:",
                                              wd, ws, st - wd - ws > 0 ? st - wd - ws : 0.0, busy - st > 0 ? busy - st : 0.0);
    #define ENC_NAME(f) #f,
    static const char *const names[] = {"wrap", "part steps", ENC_FNS(ENC_NAME)};
    #undef ENC_NAME
    uint64_t c[E_N]; for (int i = 0; i < E_N; i++) { const uint64_t v = atomic_load_explicit(&g_en.kind[i], memory_order_relaxed); c[i] = v - lk[i]; lk[i] = v; }
    for (int r = 0; r < 10 && k > 0 && (size_t)k < n; r++) {
        int m = 1; for (int i = 1; i < E_N; i++) if (c[i] > c[m]) m = i;
        if ((double)c[m] < frames) break;
        k += snprintf(b + k, n - (size_t)k, " %s %.0f", !strncmp(names[m], "vkCmd", 5) ? names[m] + 5 : names[m], c[m] / frames); c[m] = 0;
    }
    g_n_calls = g_n_direct = g_n_waits = g_wait_ns = 0;
}
#endif
