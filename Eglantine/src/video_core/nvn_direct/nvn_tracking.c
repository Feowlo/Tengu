// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// CPU write tracking of memory pools in direct mode: upstream's nvn_dirty.h
// interface (its nvn_dirty.c, MIT, is not built: its own fault handler and mprotect calls would
// fight Lichii's fastmem protections) over Lichii's page types. Protecting pages arms them
// (track_pages: rasterizer-cached pages by guest address, which stay readable in direct mode:
// the replay reads them in place); a CPU write to an armed page takes Core::Memory's rasterizer
// write path, which reports it here (nvn_direct_cpu_written): the pages get a new generation and
// are disarmed. The pools are not mapped in the SMMU: with them there a racing game stalled at ~127
// presents, one guest core busy (runs nd-bis-2..4). As upstream, a
// texture's upload takes nvn_dirty_now, protects its pages, then reads them; it is uploaded again
// once any page has a generation past that stamp.
//
// Host writes into pools: the completion thread's event values and counter reports go through
// the backing memory (nvn_direct_writable), which is never protected; the front end's command
// records, written in place into command memory, are on pages never armed
// (nvn_direct_host_written); host writes that change texture storage (readbacks of linear
// textures) disarm and stamp first (dm_guest_write_prepare).

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hle.h"
#include "nvn_direct.h"
#include "nvn_direct_front.h"
#include "nvn_dirty.h"

enum { PAGE_SHIFT = 12 };
#define PAGE_SIZE (1ull << PAGE_SHIFT)

// A registered pool. Its span outlives it (live 0): images hold its pointer (nvn_dirty_span) and
// look at it without a lock, so the record itself is never given back to the heap before the
// teardown. EglantinePS5: its tables are (reclaim_gone, below), and the record is used again for a
// later pool: a racing game finalizes about a pool a second in races, and every span kept until
// the teardown was ~20,000 heap blocks and 15 MiB more each hour (soakheap2).
typedef struct span_t {
    const void* pool;
    uintptr_t lo, hi, prefix_hi; // bytes in the arena, and the maximum hi through this span
    _Atomic uint64_t* gen; // per page: generation of the last CPU write seen (0: none)
    _Atomic uint64_t* cmax; // EglantinePS5: per chunk of CHUNK_PAGES pages: no page's generation above it (raised before a page's is stored): nvn_dirty_since_span
    uint8_t* armed;        // per page: Lichii tracks writes to it (under g_mu)
    uint8_t* host;         // per page: the front end writes it in place (nvn_direct_host_written): never armed
    _Atomic int live;
    _Atomic uint64_t last; // EglantinePS5: the highest generation any page was given (GEN_UNPROT stays): nvn_dirty_span_last
    // EglantinePS5 (reclaim_gone, under g_mu): the bytes of its four tables, when its pool went (seconds) and the count of pools
    // gone by then, and the next record free for a new pool
    size_t bytes;
    uint64_t gone_s, gone_n;
    struct span_t* idle_next;
} span_t;
static inline void span_bump(span_t* s, uint64_t g) {
    uint64_t c = atomic_load_explicit(&s->last, memory_order_relaxed);
    while (c < g && !atomic_compare_exchange_weak(&s->last, &c, g)) {}
}
// EglantinePS5: chunks of 64 pages (256 KiB) with the highest generation given to any of their pages, so nvn_dirty_since_span skips a chunk at or below the stamp page by page
// (the sparse textures' checks run it over every run of physical pages behind a texture: a racing game's terrain arrays). Raised before the page's generation is stored, and
// never lowered (a restamp of GEN_UNPROT keeps it: a chunk then only looks at its pages), so a chunk at or below a stamp has no page above it
enum { CHUNK_SHIFT = 6, CHUNK_PAGES = 1 << CHUNK_SHIFT };
static inline void chunk_bump(span_t* s, uintptr_t page, uint64_t g) {
    _Atomic uint64_t* m = &s->cmax[page >> CHUNK_SHIFT];
    uint64_t c = atomic_load_explicit(m, memory_order_relaxed);
    while (c < g && !atomic_compare_exchange_weak(m, &c, g)) {}
}

static span_t** g_spans; // live spans by lo (under g_mu for changes, g_rw for lookups)
static int g_nspans, g_capspans;
static span_t** g_gone; // spans of pools that went, oldest first from g_gone_head (under g_mu)
static int g_ngone, g_capgone, g_gone_head;
static span_t* g_idle; // records whose tables were freed, for the next pools (under g_mu)
static uint64_t g_gone_total, g_reclaimed, g_reused, g_table_bytes; // (under g_mu: nvn_tracking_stats)
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t g_rw = PTHREAD_RWLOCK_INITIALIZER;
static _Atomic uint64_t g_now = 1;
static _Atomic uint64_t g_faults, g_preps;
// The generation of a page whose arming failed: writes to it may go unseen, so every texture over
// it counts as written until a later arming of it succeeds (upstream's GEN_UNPROT).
#define GEN_UNPROT UINT64_MAX
static int g_unprot_seen; // an arming failed once: arming looks for GEN_UNPROT pages (under g_mu)

static uintptr_t page_lo(uintptr_t a) { return a & ~(uintptr_t)(PAGE_SIZE - 1); }
static uintptr_t page_hi(uintptr_t e) { return page_lo(e - 1) + PAGE_SIZE; }

static int first_after(uintptr_t a) {
    int lo = 0, hi = g_nspans;
    while (lo < hi) {
        const int m = lo + (hi - lo) / 2;
        if (g_spans[m]->prefix_hi <= a) lo = m + 1;
        else hi = m;
    }
    return lo;
}

static span_t* find_locked(uintptr_t a, size_t len) {
    const int i = first_after(a + len - 1);
    return i < g_nspans && g_spans[i]->lo <= a ? g_spans[i] : NULL;
}
static span_t* find(uintptr_t a, size_t len) {
    pthread_rwlock_rdlock(&g_rw);
    span_t* s = find_locked(a, len);
    pthread_rwlock_unlock(&g_rw);
    return s;
}

static void update_prefix(int i) {
    uintptr_t hi = i ? g_spans[i - 1]->prefix_hi : 0;
    for (; i < g_nspans; i++) {
        span_t* s = g_spans[i];
        if (s->hi > hi) hi = s->hi;
        if (s->prefix_hi == hi) break;
        s->prefix_hi = hi;
    }
}

// EglantinePS5: the tables of the spans whose pools went are freed, and their records kept for the next pools, once nothing can
// still be reading them. The readers (nvn_dirty_since_span and the others that take a kept span) take no lock: they look at
// live, then at the tables, in well under a microsecond. So a span's gen and cmax tables stay for EDEN_NVN_SPAN_GRACE_S
// seconds (30; 0 = kept until the teardown, as before) after its pool went and until GONE_KEEP more pools went (the seconds
// alone could pass with every thread stopped: a suspended console). A record used again is a live span like any other to an
// image that still holds its pointer: live again only once every field is written, and taken only if it covers the image's
// bytes, else the image looks its span up again (as for a span that is gone). Called under g_mu, at each pool's start and end:
// only the oldest are looked at.
enum { GONE_KEEP = 64 };
static uint64_t now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec;
}
static int grace_s(void) {
    static int v = -1;
    if (v < 0) {
        const char* e = getenv("EDEN_NVN_SPAN_GRACE_S");
        v = e && *e ? atoi(e) : 30;
        if (v < 0) v = 0;
    }
    return v;
}
static void reclaim_gone(int all) {
    const int grace = grace_s();
    if ((!grace && !all) || g_gone_head == g_ngone) return;
    const uint64_t now = all ? 0 : now_s();
    while (g_gone_head < g_ngone) {
        span_t* s = g_gone[g_gone_head];
        if (!all && (g_gone_total - s->gone_n < GONE_KEEP || now - s->gone_s < (uint64_t)grace)) break;
        free(s->gen);
        free(s->cmax);
        s->gen = NULL;
        s->cmax = NULL;
        g_table_bytes -= s->bytes;
        s->bytes = 0;
        s->idle_next = g_idle;
        g_idle = s;
        g_gone_head++;
        g_reclaimed++;
    }
    if (g_gone_head == g_ngone) {
        g_gone_head = g_ngone = 0;
    } else if (g_gone_head >= 256 && 2 * g_gone_head >= g_ngone) {
        memmove(g_gone, g_gone + g_gone_head, (size_t)(g_ngone - g_gone_head) * sizeof *g_gone);
        g_ngone -= g_gone_head;
        g_gone_head = 0;
    }
}
// The tests: every gone span's tables freed now, whatever its age (nothing reads them there).
void nvn_tracking_reclaim_all(void) {
    pthread_mutex_lock(&g_mu);
    reclaim_gone(1);
    pthread_mutex_unlock(&g_mu);
}
// The live spans, the gone ones whose tables wait, the bytes of both's tables, and the gone spans whose tables were freed so
// far (the EDEN_HOST_TABLES line, vka_exec.c).
void nvn_tracking_stats(uint64_t out[4]) {
    pthread_mutex_lock(&g_mu);
    out[0] = (uint64_t)g_nspans;
    out[1] = (uint64_t)(g_ngone - g_gone_head);
    out[2] = g_table_bytes;
    out[3] = g_reclaimed;
    pthread_mutex_unlock(&g_mu);
}

void nvn_dirty_add_range(const void* pool, const void* mem, size_t size) {
    const uintptr_t lo = (uintptr_t)mem, hi = lo + size;
    if (!size || nvn_direct_guest_of(lo) == lo) return; // not guest memory (a host segment)
    // EglantinePS5: the record of a pool that went, when one is free (reclaim_gone), else a new one
    pthread_mutex_lock(&g_mu);
    reclaim_gone(0);
    span_t* s = g_idle;
    if (s) { g_idle = s->idle_next; g_reused++; }
    pthread_mutex_unlock(&g_mu);
    if (!s) s = calloc(1, sizeof *s);
    const size_t pages = (size + PAGE_SIZE - 1 + (lo & (PAGE_SIZE - 1))) >> PAGE_SHIFT;
    const size_t chunks = (pages + CHUNK_PAGES - 1) >> CHUNK_SHIFT;
    if (s) { s->gen = calloc(pages, sizeof *s->gen); s->cmax = calloc(chunks, sizeof *s->cmax); s->armed = calloc(pages, 1); s->host = calloc(pages, 1); }
    if (!s || !s->gen || !s->cmax || !s->armed || !s->host) goto fail;
    s->pool = pool;
    s->lo = lo;
    s->hi = hi;
    s->prefix_hi = 0; // (a record used again: update_prefix takes 0 for "not placed yet")
    s->bytes = pages * (sizeof *s->gen + 2) + chunks * sizeof *s->cmax;
    atomic_store(&s->last, 0);
    pthread_mutex_lock(&g_mu);
    pthread_rwlock_wrlock(&g_rw);
    if (g_nspans == g_capspans) {
        const int cap = g_capspans ? 2 * g_capspans : 256;
        span_t** spans = realloc(g_spans, (size_t)cap * sizeof *g_spans);
        if (!spans) { pthread_rwlock_unlock(&g_rw); pthread_mutex_unlock(&g_mu); goto fail; }
        g_spans = spans;
        g_capspans = cap;
    }
    // A page has one generation and protection state even if it belongs to several pools.
    const uintptr_t base = page_lo(lo), end = page_hi(hi);
    uintptr_t copied = base;
    for (int k = first_after(base); k < g_nspans && g_spans[k]->lo < end && copied < end; k++) {
        const span_t* other = g_spans[k];
        if (other->hi <= copied) continue;
        const uintptr_t ob = page_lo(other->lo), oe = page_hi(other->hi);
        const uintptr_t b = ob > copied ? ob : copied, e = oe < end ? oe : end;
        const uintptr_t dst = (b - base) >> PAGE_SHIFT, src = (b - ob) >> PAGE_SHIFT;
        const size_t n = (e - b) >> PAGE_SHIFT;
        for (size_t j = 0; j < n; j++) { const uint64_t g = atomic_load(&other->gen[src + j]); chunk_bump(s, dst + j, g); atomic_store(&s->gen[dst + j], g); span_bump(s, g); }
        memcpy(s->armed + dst, other->armed + src, n);
        memcpy(s->host + dst, other->host + src, n);
        copied = e;
    }
    // (EglantinePS5: live once its pages have their generations: an image may still hold this record from an earlier pool)
    atomic_store(&s->live, 1);
    g_table_bytes += s->bytes;
    int i = g_nspans;
    while (i > 0 && g_spans[i - 1]->lo > s->lo) { g_spans[i] = g_spans[i - 1]; i--; }
    g_spans[i] = s;
    g_nspans++;
    update_prefix(i);
    pthread_rwlock_unlock(&g_rw);
    pthread_mutex_unlock(&g_mu);
    return;
fail:
    if (s) {
        // (the record stays, never live: an image may hold it from an earlier pool)
        free(s->gen); free(s->cmax); free(s->armed); free(s->host);
        s->gen = NULL; s->cmax = NULL; s->armed = NULL; s->host = NULL; s->bytes = 0;
        pthread_mutex_lock(&g_mu);
        s->idle_next = g_idle;
        g_idle = s;
        pthread_mutex_unlock(&g_mu);
    }
    LOG("[RED] pool %p+%#zx: out of memory for its write tracking: CPU writes to its textures after their first upload are not seen", mem, size);
}

static void wlog_add(uintptr_t lo, uintptr_t hi);

// Sets the arm bit of the pages [lo, hi) in every span over them (caller holds g_mu); unprot gives
// them GEN_UNPROT, restamp gives those that had it a new generation.
static void set_armed(uintptr_t lo, uintptr_t hi, int armed, int unprot, int restamp, uint64_t* g) {
    for (int i = first_after(lo); i < g_nspans && g_spans[i]->lo < hi; i++) {
        span_t* s = g_spans[i];
        if (s->hi <= lo) continue;
        const uintptr_t base = page_lo(s->lo), end = page_hi(s->hi);
        const uintptr_t b = base > lo ? base : lo, e = end < hi ? end : hi;
        for (uintptr_t j = (b - base) >> PAGE_SHIFT; j < (e - base) >> PAGE_SHIFT; j++) {
            s->armed[j] = (uint8_t)armed;
            if (unprot) {
                chunk_bump(s, j, GEN_UNPROT);
                atomic_store(&s->gen[j], GEN_UNPROT);
                span_bump(s, GEN_UNPROT);
            } else if (restamp && atomic_load(&s->gen[j]) == GEN_UNPROT) {
                if (!*g) *g = atomic_load(&g_now) + 1;
                chunk_bump(s, j, *g);
                atomic_store(&s->gen[j], *g);
                span_bump(s, *g);
            }
        }
    }
}

// Records whether arming (on) or disarming the pages [lo, hi) worked (caller holds g_mu). A page
// counts as armed while it may be protected, so the next write or host write
// (dm_guest_write_prepare) releases it. A failed arming is undone and a failed disarming tried
// again, page by page where the whole run cannot be released (Windows may have changed part of
// it, as upstream's nvn_dirty.c): pages left protected stay armed. The pages of a failed arming get
// GEN_UNPROT and are logged as written, so the textures over them are uploaded again at each
// check, whose upload tries to arm them again. Once that works, pages still GEN_UNPROT count as
// written now (one more upload) and are tracked from there.
static void track_result(uintptr_t lo, uintptr_t hi, int on, int done) {
    uint64_t g = 0;
    if (done) {
        set_armed(lo, hi, on, 0, on && g_unprot_seen, &g);
    } else {
        if (on) g_unprot_seen = 1;
        if (on && nvn_direct_track_pages(nvn_direct_guest_of(lo), hi - lo, 0)) {
            set_armed(lo, hi, 0, 1, 0, &g);
        } else {
            for (uintptr_t a = lo; a < hi; a += PAGE_SIZE) {
                const int released = nvn_direct_track_pages(nvn_direct_guest_of(a), PAGE_SIZE, 0);
                set_armed(a, a + PAGE_SIZE, !released, on, 0, &g);
            }
        }
        if (on) g = atomic_load(&g_now) + 1;
    }
    if (g) {
        wlog_add(lo, hi);
        atomic_store(&g_now, g);
    }
}

// EglantinePS5: one bit per page, by its low bits, set before the page is armed for the first time and never cleared: a clear bit says without a lock that no armed page
// is there (nvn_dirty_object_written). Two pages may share a bit (32 GiB apart): then the lock and the search decide, as for a set one. 1 MiB
#define EVER_BITS (UINT64_C(1) << 23)
static _Atomic uint64_t g_ever[EVER_BITS / 64];
static void ever_set(uintptr_t lo, uintptr_t hi) {
    for (uintptr_t a = lo; a < hi; a += PAGE_SIZE) {
        const uint64_t b = (a >> PAGE_SHIFT) & (EVER_BITS - 1), m = UINT64_C(1) << (b & 63);
        if (!(atomic_load_explicit(&g_ever[b / 64], memory_order_relaxed) & m)) atomic_fetch_or(&g_ever[b / 64], m);
    }
}
static int ever_armed(uintptr_t lo, uintptr_t hi) {
    for (uintptr_t a = lo; a < hi; a += PAGE_SIZE) {
        const uint64_t b = (a >> PAGE_SHIFT) & (EVER_BITS - 1);
        if (atomic_load(&g_ever[b / 64]) >> (b & 63) & 1) return 1;
    }
    return 0;
}

// Arms or disarms pages in [lo, hi) of s in runs, each run's result recorded in every span over it
// (caller holds g_mu).
static void arm_pages(span_t* s, uintptr_t lo, uintptr_t hi, int on) {
    const uintptr_t base = page_lo(s->lo);
    const uintptr_t p = (lo - base) >> PAGE_SHIFT, q = (hi - base) >> PAGE_SHIFT;
    uintptr_t run = 0;
    int open = 0;
    for (uintptr_t i = p; i <= q; i++) {
        const int change = i < q && s->armed[i] != on && !(on && s->host[i]);
        if (change) {
            if (!open) { run = i; open = 1; }
            continue;
        }
        if (open) {
            const uintptr_t run_lo = base + (run << PAGE_SHIFT), run_hi = base + (i << PAGE_SHIFT);
            if (on) ever_set(run_lo, run_hi);
            track_result(run_lo, run_hi, on, nvn_direct_track_pages(nvn_direct_guest_of(run_lo), run_hi - run_lo, on));
            open = 0;
        }
    }
}

// Change the protection only on the first span over a page; every span over it gets the result.
static void arm_shared(int first, uintptr_t lo, uintptr_t hi, int on) {
    uintptr_t done = lo;
    for (int i = first; i < g_nspans && g_spans[i]->lo < hi; i++) {
        span_t* s = g_spans[i];
        if (s->hi <= lo) continue;
        const uintptr_t base = page_lo(s->lo), end = page_hi(s->hi);
        uintptr_t b = base > lo ? base : lo;
        if (b < done) b = done;
        const uintptr_t e = end < hi ? end : hi;
        if (b < e) {
            arm_pages(s, b, e, on);
            done = e;
        }
    }
}

void nvn_dirty_remove_range(const void* pool) {
    pthread_mutex_lock(&g_mu);
    pthread_rwlock_wrlock(&g_rw);
    span_t* s = NULL;
    for (int i = 0; i < g_nspans; i++) {
        if (g_spans[i]->pool != pool) continue;
        s = g_spans[i];
        memmove(&g_spans[i], &g_spans[i + 1], (size_t)(g_nspans - i - 1) * sizeof *g_spans);
        g_nspans--;
        update_prefix(i);
        atomic_store(&s->live, 0);
        break;
    }
    pthread_rwlock_unlock(&g_rw);
    if (s) {
        const uintptr_t lo = page_lo(s->lo), hi = page_hi(s->hi);
        uintptr_t b = lo;
        for (int i = first_after(lo); i < g_nspans && g_spans[i]->lo < hi && b < hi; i++) {
            const span_t* other = g_spans[i];
            if (other->hi <= b) continue;
            const uintptr_t ob = page_lo(other->lo);
            if (b < ob) arm_pages(s, b, ob, 0);
            b = page_hi(other->hi);
        }
        if (b < hi) arm_pages(s, b, hi, 0);
        // EglantinePS5: armed and host are only read under g_mu, through g_spans: freed now. gen and cmax wait (reclaim_gone)
        const size_t pages = (hi - lo) >> PAGE_SHIFT;
        free(s->armed);
        free(s->host);
        s->armed = s->host = NULL;
        g_table_bytes -= 2 * pages;
        s->bytes -= 2 * pages;
        s->gone_s = now_s();
        s->gone_n = ++g_gone_total;
        if (g_ngone == g_capgone) {
            const int cap = g_capgone ? 2 * g_capgone : 256;
            span_t** gone = realloc(g_gone, (size_t)cap * sizeof *g_gone);
            if (gone) { g_gone = gone; g_capgone = cap; }
        }
        if (g_ngone < g_capgone) g_gone[g_ngone++] = s;
    }
    reclaim_gone(0);
    pthread_mutex_unlock(&g_mu);
}

// The teardown (nvn_direct_destroy, after the replay's images went): every span, live or gone.
void nvn_tracking_destroy(void) {
    pthread_mutex_lock(&g_mu);
    pthread_rwlock_wrlock(&g_rw);
    for (int k = 0; k < 2; k++) {
        span_t** const spans = k ? g_gone : g_spans;
        for (int i = k ? g_gone_head : 0, n = k ? g_ngone : g_nspans; i < n; i++) {
            free(spans[i]->gen);
            free(spans[i]->cmax);
            free(spans[i]->armed);
            free(spans[i]->host);
            free(spans[i]);
        }
        free(spans);
    }
    while (g_idle) { // (EglantinePS5: the records whose tables went before)
        span_t* const s = g_idle;
        g_idle = s->idle_next;
        free(s);
    }
    g_spans = g_gone = NULL;
    g_nspans = g_ngone = g_capspans = g_capgone = g_gone_head = 0;
    g_table_bytes = 0;
    pthread_rwlock_unlock(&g_rw);
    pthread_mutex_unlock(&g_mu);
}

void nvn_direct_host_written(const void* mem, size_t size) {
    if (!size) return;
    const uintptr_t lo = page_lo((uintptr_t)mem), hi = page_hi((uintptr_t)mem + size);
    pthread_mutex_lock(&g_mu);
    const int first = first_after(lo);
    for (int i = first; i < g_nspans && g_spans[i]->lo < hi; i++) {
        span_t* s = g_spans[i];
        if (s->hi <= lo) continue;
        const uintptr_t base = page_lo(s->lo), end = page_hi(s->hi);
        const uintptr_t b = base > lo ? base : lo, e = end < hi ? end : hi;
        memset(s->host + ((b - base) >> PAGE_SHIFT), 1, (e - b) >> PAGE_SHIFT);
    }
    arm_shared(first, lo, hi, 0);
    pthread_mutex_unlock(&g_mu);
}

int nvn_dirty_tracked(const void* addr, size_t len) { return len && find((uintptr_t)addr, len) != NULL; }
const void* nvn_dirty_span(const void* addr, size_t len) { return len ? find((uintptr_t)addr, len) : NULL; }
// EglantinePS5: no page of the span has a generation above this (UINT64_MAX: untracked or gone, or a page left unprotected)
uint64_t nvn_dirty_span_last(const void* span) {
    const span_t* s = span;
    return s && atomic_load(&s->live) ? atomic_load(&s->last) : UINT64_MAX;
}
uint64_t nvn_dirty_now(void) { return atomic_load(&g_now); }

void nvn_dirty_protect(const void* addr, size_t len) {
    if (!len) return;
    const uintptr_t a = (uintptr_t)addr, lo = page_lo(a), hi = page_hi(a + len);
    pthread_mutex_lock(&g_mu);
    if (find_locked(a, len)) arm_shared(first_after(lo), lo, hi, 1);
    pthread_mutex_unlock(&g_mu);
}

// The page ranges written since the replay last took them (nvn_dirty_take): it re-uploads the
// images over them instead of checking every live image. Past WLOG_N ranges the log is lost and
// the taker checks them all (under g_mu).
enum { WLOG_N = 4096 };
static nvn_dirty_range g_wlog[WLOG_N];
static int g_nwlog, g_wlog_lost;
static void wlog_add(uintptr_t lo, uintptr_t hi) {
    nvn_dirty_range* last = g_nwlog ? &g_wlog[g_nwlog - 1] : NULL;
    if (last && lo <= last->hi && hi >= last->lo) {
        if (lo < last->lo) last->lo = lo;
        if (hi > last->hi) last->hi = hi;
        return;
    }
    if (g_nwlog == WLOG_N) { g_wlog_lost = 1; return; }
    g_wlog[g_nwlog++] = (nvn_dirty_range){lo, hi};
}
int nvn_dirty_take(nvn_dirty_range* out, int max) {
    pthread_mutex_lock(&g_mu);
    const int n = g_wlog_lost || g_nwlog > max ? -1 : g_nwlog;
    if (n > 0) memcpy(out, g_wlog, (size_t)n * sizeof *out);
    g_nwlog = 0;
    g_wlog_lost = 0;
    pthread_mutex_unlock(&g_mu);
    return n;
}

// A CPU write gives every span covering a touched page the same generation, then disarms the page.
static void written(uintptr_t a, size_t len) {
    if (!len) return;
    const uintptr_t lo = page_lo(a), hi = page_hi(a + len);
    pthread_mutex_lock(&g_mu);
    const int first = first_after(lo);
    uint64_t g = 0;
    uintptr_t logged = lo;
    for (int i = first; i < g_nspans && g_spans[i]->lo < hi; i++) {
        span_t* s = g_spans[i];
        if (s->hi <= lo) continue;
        if (!g) g = atomic_load(&g_now) + 1;
        const uintptr_t base = page_lo(s->lo), end = page_hi(s->hi);
        const uintptr_t b = base > lo ? base : lo, e = end < hi ? end : hi;
        const uintptr_t p = (b - base) >> PAGE_SHIFT, q = (e - base) >> PAGE_SHIFT;
        if (q > p) for (uintptr_t c = p >> CHUNK_SHIFT; c <= (q - 1) >> CHUNK_SHIFT; c++) chunk_bump(s, c << CHUNK_SHIFT, g);
        for (uintptr_t j = p; j < q; j++) atomic_store(&s->gen[j], g);
        if (q > p) span_bump(s, g);
        if (e > logged) {
            wlog_add(b > logged ? b : logged, e);
            logged = e;
        }
    }
    if (g) {
        arm_shared(first, lo, hi, 0);
        atomic_store(&g_now, g);
    }
    pthread_mutex_unlock(&g_mu);
}
void mtl_pkg_stats(uint64_t* uploads, uint64_t* reuploads); // vka_tex.c
// EglantinePS5: the host is about to fill [address, address + size) (guest) and reports it with nvn_direct_cpu_written once all of it is there: write tracking off for the whole
// range in one step, not page by page as the bytes land. No page counts as written yet, so no texture is uploaded from a half-written picture
void nvn_direct_host_fill_begin(uint64_t address, uint64_t size) {
    if (!size) return;
    const uintptr_t a = (uintptr_t)nvn_direct_host_of(address), lo = page_lo(a), hi = page_hi(a + size);
    pthread_mutex_lock(&g_mu);
    arm_shared(first_after(lo), lo, hi, 0);
    pthread_mutex_unlock(&g_mu);
}
void nvn_direct_cpu_written(uint64_t address, uint64_t size) {
    const uint64_t n = atomic_fetch_add(&g_faults, 1) + 1;
    written((uintptr_t)nvn_direct_host_of(address), size);
    if (n <= 4 || !(n & (n - 1))) {
        uint64_t uploads = 0, reuploads = 0;
        mtl_pkg_stats(&uploads, &reuploads);
        LOG("[vk] tracked pool memory: %llu CPU writes seen (the last at %#llx+%#llx); textures uploaded from storage %llu, again after a write %llu",
            (unsigned long long)n, (unsigned long long)address, (unsigned long long)size, (unsigned long long)uploads, (unsigned long long)reuploads);
    }
}
// EglantinePS5: the host writes a game object at addr (nvnTextureFinalize's magic, a sync's fence): when an armed page holds it (a game heap that keeps its
// objects in or beside pool storage), as a game write to it: disarmed and stamped, so the write is not refused (a protected page); else nothing (no
// re-upload for an object's every write). See hle_nvn.c OBJ_WRITE
static _Atomic uint64_t g_obj_writes;
void nvn_dirty_object_written(void* addr, size_t len) {
    if (!len) return;
    const uintptr_t lo = page_lo((uintptr_t)addr), hi = page_hi((uintptr_t)addr + len);
    // (most objects are in pages no texture's storage ever shared. Under g_mu, with the search over the spans, the check of each object a game
    // makes and finalizes is the likely reason an adventure game lost 30 to 45 % of its speed after 230 s from build 364 to 366: guest cores busy, no object ever found armed)
    if (!ever_armed(lo, hi)) return;
    int armed = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = first_after(lo); !armed && i < g_nspans && g_spans[i]->lo < hi; i++) {
        const span_t* sp = g_spans[i];
        if (sp->hi <= lo || !sp->armed) continue;
        const uintptr_t base = page_lo(sp->lo), end = page_hi(sp->hi);
        const uintptr_t b = base > lo ? base : lo, e = end < hi ? end : hi;
        for (uintptr_t j = (b - base) >> PAGE_SHIFT; j < (e - base) >> PAGE_SHIFT; j++) if (sp->armed[j]) { armed = 1; break; }
    }
    pthread_mutex_unlock(&g_mu);
    if (!armed) return;
    const uint64_t n = atomic_fetch_add(&g_obj_writes, 1) + 1;
    if (n <= 4 || !(n & (n - 1)))
        LOG("[vk] tracked pool memory: the host wrote a game object in a tracked page (%llu so far, the last at %#llx): taken as written",
            (unsigned long long)n, (unsigned long long)nvn_direct_guest_of((uint64_t)(uintptr_t)addr));
    written((uintptr_t)addr, len);
}
void dm_guest_write_prepare(void* addr, size_t len) {
    atomic_fetch_add(&g_preps, 1);
    written((uintptr_t)addr, len);
}

int nvn_dirty_since_span(const void* span, const void* addr, size_t len, uint64_t stamp) {
    if (!len) return 0;
    const span_t* s = span;
    const uintptr_t a = (uintptr_t)addr;
    if (!s || !atomic_load(&s->live) || a < s->lo || a + len > s->hi) s = find(a, len);
    if (!s) return 1; // untracked: uploaded again rather than shown stale
    const uintptr_t base = page_lo(s->lo);
    const uintptr_t p = (a - base) >> PAGE_SHIFT, q = (a + len - 1 - base) >> PAGE_SHIFT;
    // EglantinePS5: chunk by chunk; a chunk's pages are looked at only if its maximum is above the stamp (was every page)
    for (uintptr_t i = p; i <= q;) {
        const uintptr_t ce = (i | ((uintptr_t)CHUNK_PAGES - 1)) < q ? (i | ((uintptr_t)CHUNK_PAGES - 1)) : q;   // the last page of i's chunk in the range
        if (atomic_load(&s->cmax[i >> CHUNK_SHIFT]) > stamp)
            for (uintptr_t j = i; j <= ce; j++) if (atomic_load(&s->gen[j]) > stamp) return 1;
        i = ce + 1;
    }
    return 0;
}
int nvn_dirty_since(const void* addr, size_t len, uint64_t stamp) { return nvn_dirty_since_span(NULL, addr, len, stamp); }

int nvn_dirty_bounds_since(const void* span, const void* addr, size_t len, uint64_t stamp, size_t* lo, size_t* hi) {
    *lo = 0;
    *hi = len;
    if (!len) return 0;
    const span_t* s = span;
    const uintptr_t a = (uintptr_t)addr;
    if (!s || !atomic_load(&s->live) || a < s->lo || a + len > s->hi) s = find(a, len);
    if (!s) return 1;
    uintptr_t f = UINTPTR_MAX, l = 0;
    const uintptr_t base = page_lo(s->lo);
    const uintptr_t p = (a - base) >> PAGE_SHIFT, q = (a + len - 1 - base) >> PAGE_SHIFT;
    for (uintptr_t i = p; i <= q; i++) {
        if (atomic_load(&s->gen[i]) > stamp) { if (f == UINTPTR_MAX) f = i; l = i; }
    }
    if (f == UINTPTR_MAX) return 0;
    const uintptr_t b0 = base + (f << PAGE_SHIFT), b1 = base + ((l + 1) << PAGE_SHIFT);
    *lo = b0 > a ? b0 - a : 0;
    *hi = b1 - a < len ? b1 - a : len;
    return 1;
}

// Upstream's placement swap held the tracker over a range it remapped; imports remap nothing.
void nvn_dirty_hold(const void* addr, size_t len) { (void)addr; (void)len; }
void nvn_dirty_unhold(void) {}
void nvn_dirty_stats(uint64_t* faults, uint64_t* preps) { *faults = atomic_load(&g_faults); *preps = atomic_load(&g_preps); }
void nvn_dirty_mp_stats(uint64_t* calls, uint64_t* pages, uint64_t* ns) { *calls = *pages = *ns = 0; }
void nvn_dirty_debug(const void* span, const void* addr, size_t len, uint64_t stamp, char* out, size_t n) {
    (void)span; (void)addr; (void)len; (void)stamp;
    if (n) out[0] = 0;
}
