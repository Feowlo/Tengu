// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// The free space of one image memory block (vka_imgmem.c) as a sorted list of free extents, in units (256 bytes there): an allocation takes exactly the units it needs at the
// first extent where an aligned start fits (first fit), and a free merges with its neighbours. No Vulkan, no locking (the caller's), so the host tests run it on the Mac
// (dm/host/tests/t_android_imgmem.c). An earlier version rounded every image up to a power-of-two run (a buddy allocator): about a third more memory for mipped textures
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t a, n; } vke_ext;                    // units [a, a + n)
typedef struct { vke_ext *f; uint32_t nf, cap, units, used; } vke_list;   // free extents by start; used: allocated units

static inline int vke_init(vke_list *l, uint32_t units) {
    memset(l, 0, sizeof *l);
    if (!(l->f = malloc(16 * sizeof *l->f))) return 0;
    l->cap = 16; l->units = units; l->f[0] = (vke_ext){0, units}; l->nf = 1; return 1;
}
static inline void vke_fini(vke_list *l) { free(l->f); memset(l, 0, sizeof *l); }
static inline int vke_empty(const vke_list *l) { return l->used == 0; }
static inline int vke_room(vke_list *l) {   // room for one more extent
    if (l->nf < l->cap) return 1;
    vke_ext *g = realloc(l->f, 2 * (size_t)l->cap * sizeof *g); if (!g) return 0;
    l->f = g; l->cap *= 2; return 1;
}
// n units at a multiple of align (a power of two): the first unit, or -1
static inline int64_t vke_alloc(vke_list *l, uint32_t n, uint32_t align) {
    if (!n || !align) return -1;
    for (uint32_t i = 0; i < l->nf; i++) {
        vke_ext e = l->f[i];
        uint64_t s = ((uint64_t)e.a + align - 1) & ~(uint64_t)(align - 1);
        if (s + n > (uint64_t)e.a + e.n) continue;
        uint32_t front = (uint32_t)(s - e.a), back = (uint32_t)((uint64_t)e.a + e.n - s - n);
        if (front && back) {   // split in two: one more extent
            if (!vke_room(l)) return -1;
            memmove(&l->f[i + 2], &l->f[i + 1], (l->nf - i - 1) * sizeof *l->f); l->nf++;
            l->f[i] = (vke_ext){e.a, front}; l->f[i + 1] = (vke_ext){(uint32_t)(s + n), back};
        } else if (front) l->f[i].n = front;
        else if (back) l->f[i] = (vke_ext){(uint32_t)(s + n), back};
        else { memmove(&l->f[i], &l->f[i + 1], (l->nf - i - 1) * sizeof *l->f); l->nf--; }
        l->used += n;
        return (int64_t)s;
    }
    return -1;
}
// EglantinePS5 (vka_imgmem.c, DM_VK_IMEM_FIT): where n units would go in l so that they take the fewest granules (g units each, a power of two) no allocation is on: the driver
// has given those back to the pool, or will. The first unit, or -1; *cost: that many granules. Only a place that costs less than *cost is taken (*cost untouched otherwise)
static inline int64_t vke_fit(const vke_list *l, uint32_t n, uint32_t align, uint32_t g, uint32_t *cost) {
    int64_t at = -1;
    if (!n || !align) return -1;
    for (uint32_t i = 0; i < l->nf && *cost; i++) {
        const uint64_t a = l->f[i].a, e = a + l->f[i].n;
        if (l->f[i].n < n) continue;
        const uint64_t lo = (a + g - 1) / g, hi = e / g;   // the granules wholly free in this extent: [lo, hi)
        const uint64_t s[2] = {(a + align - 1) & ~(uint64_t)(align - 1), (e - n) & ~(uint64_t)(align - 1)};   // at its start, at its end
        for (int k = 0; k < 2; k++) {
            if (s[k] < a || s[k] + n > e) continue;
            uint64_t p = s[k] / g, q = (s[k] + n - 1) / g + 1;
            if (p < lo) p = lo;
            if (q > hi) q = hi;
            const uint32_t c = q > p ? (uint32_t)(q - p) : 0;
            if (c < *cost) { *cost = c; at = (int64_t)s[k]; }
        }
    }
    return at;
}
// EglantinePS5 (vka_imgmem.c, DM_VK_IMEM_WARM): granules the last allocation left a moment ago. left[i]: when granule i's last one went (ms); warm: less than hold ms before now
// (left may be older than an allocation that is on the granule again: only granules wholly free are asked about, and those were noted as they became so)
static inline int vke_warm(const uint32_t *left, uint64_t i, uint32_t now, uint32_t hold) { return left[i] && now - left[i] < hold; }
// Units [a, a + n) were given back just now (vke_free): the granules of them that are wholly free since
static inline void vke_left(const vke_list *l, uint32_t a, uint32_t n, uint32_t g, uint32_t *left, uint32_t now) {
    uint32_t lo = 0, hi = l->nf;   // the extent a is in: the last one starting at or before it
    while (lo < hi) { const uint32_t m = (lo + hi) / 2; if (l->f[m].a <= a) lo = m + 1; else hi = m; }
    if (!lo || !n) return;
    const uint64_t x = l->f[lo - 1].a, e = x + l->f[lo - 1].n;
    for (uint64_t i = a / g; i <= ((uint64_t)a + n - 1) / g; i++) if (i * g >= x && (i + 1) * g <= e) left[i] = now ? now : 1;
}
static inline uint32_t vke_whole_warm(const vke_list *l, uint32_t g, const uint32_t *left, uint32_t now, uint32_t hold) {   // of vke_whole's granules, the warm ones
    uint32_t c = 0;
    for (uint32_t i = 0; i < l->nf; i++) for (uint64_t k = ((uint64_t)l->f[i].a + g - 1) / g, hi = ((uint64_t)l->f[i].a + l->f[i].n) / g; k < hi; k++) c += vke_warm(left, k, now, hold);
    return c;
}
// vke_fit, where a warm granule costs 1 (it is still memory the driver holds: nothing is taken from the pool, but it will not go back either) and any other one without an
// allocation 2. Beside an extent's two ends, the ends of its runs of warm granules are looked at: the place an image of the same size left is one
static inline int64_t vke_fit_warm(const vke_list *l, uint32_t n, uint32_t align, uint32_t g, const uint32_t *left, uint32_t now, uint32_t hold, uint32_t *cost) {
    int64_t at = -1;
    if (!n || !align) return -1;
    const uint64_t mask = ~(uint64_t)(align - 1);
    for (uint32_t i = 0; i < l->nf && *cost; i++) {
        const uint64_t a = l->f[i].a, e = a + l->f[i].n;
        if (l->f[i].n < n) continue;
        const uint64_t lo = (a + g - 1) / g, hi = e / g;   // the granules wholly free in this extent: [lo, hi)
        uint64_t s[2] = {(a + align - 1) & mask, (e - n) & mask};
        for (uint64_t r = lo;;) {
            for (int k = 0; k < 2; k++) {
                if (s[k] < a || s[k] + n > e) continue;
                uint64_t p = s[k] / g, q = (s[k] + n - 1) / g + 1; uint32_t c = 0;
                if (p < lo) p = lo;
                if (q > hi) q = hi;
                for (; p < q && c < *cost; p++) c += vke_warm(left, p, now, hold) ? 1 : 2;
                if (c < *cost) { *cost = c; at = (int64_t)s[k]; }
            }
            while (r < hi && !vke_warm(left, r, now, hold)) r++;
            if (r >= hi || !*cost) break;
            const uint64_t b = r; while (r < hi && vke_warm(left, r, now, hold)) r++;
            s[0] = (b * g + align - 1) & mask; s[1] = r * g >= n ? (r * g - n) & mask : e;   // (e: no place, passed over above)
        }
    }
    return at;
}
// The n units at a, which are free (vke_fit's answer): a, or -1 when the extent list could not grow
static inline int64_t vke_take_at(vke_list *l, uint32_t a, uint32_t n) {
    for (uint32_t i = 0; i < l->nf; i++) {
        const vke_ext e = l->f[i];
        if (e.a > a || (uint64_t)e.a + e.n < (uint64_t)a + n) continue;
        const uint32_t front = a - e.a, back = e.n - front - n;
        if (front && back) {
            if (!vke_room(l)) return -1;
            memmove(&l->f[i + 2], &l->f[i + 1], (l->nf - i - 1) * sizeof *l->f); l->nf++;
            l->f[i] = (vke_ext){e.a, front}; l->f[i + 1] = (vke_ext){a + n, back};
        } else if (front) l->f[i].n = front;
        else if (back) l->f[i] = (vke_ext){a + n, back};
        else { memmove(&l->f[i], &l->f[i + 1], (l->nf - i - 1) * sizeof *l->f); l->nf--; }
        l->used += n;
        return a;
    }
    return -1;
}
static inline uint32_t vke_whole(const vke_list *l, uint32_t g) {   // the granules no allocation is on
    uint32_t c = 0;
    for (uint32_t i = 0; i < l->nf; i++) { const uint32_t lo = (uint32_t)(((uint64_t)l->f[i].a + g - 1) / g), hi = (uint32_t)(((uint64_t)l->f[i].a + l->f[i].n) / g); if (hi > lo) c += hi - lo; }
    return c;
}
// The n units at a back (they must be one vke_alloc gave): 0; -2 when the range overlaps a free extent (a double free, or a range never given: nothing changes);
// -1 when the extent list could not grow (the units stay lost to reuse; vka_imgmem.c still counts them free, so the block can empty and be given back). used changes only on success
static inline int vke_free(vke_list *l, uint32_t a, uint32_t n) {
    uint32_t lo = 0, hi = l->nf;   // the first extent starting after a
    while (lo < hi) { uint32_t m = (lo + hi) / 2; if (l->f[m].a < a) lo = m + 1; else hi = m; }
    if ((lo > 0 && l->f[lo - 1].a + l->f[lo - 1].n > a) || (lo < l->nf && a + n > l->f[lo].a) || n > l->used) return -2;   // checked in release builds too (no assert)
    int left = lo > 0 && l->f[lo - 1].a + l->f[lo - 1].n == a, right = lo < l->nf && a + n == l->f[lo].a;
    if (left && right) { l->f[lo - 1].n += n + l->f[lo].n; memmove(&l->f[lo], &l->f[lo + 1], (l->nf - lo - 1) * sizeof *l->f); l->nf--; }
    else if (left) l->f[lo - 1].n += n;
    else if (right) { l->f[lo].a = a; l->f[lo].n += n; }
    else {
        if (!vke_room(l)) return -1;
        memmove(&l->f[lo + 1], &l->f[lo], (l->nf - lo) * sizeof *l->f); l->nf++; l->f[lo] = (vke_ext){a, n};
    }
    l->used -= n;
    return 0;
}
