#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A small buffer at the start of a memory pool, in the page the pool before it ends in (vka_mem.c, DM_VK_PLACE_EDGE and DM_VK_PLACE_DRAW): it stays placed when that
pool goes, and a draw that finds an address in no segment places its pool. The replay's own table code, with imports that only note their range.
`python3 check-pool-edge.py old` leaves both switches off: the draws of the buffer then find nothing, as in an adventure game's run 424flick."""
import pathlib, re, subprocess, sys, tempfile
base = pathlib.Path(__file__).parents[1] / 'Eglantine/src/video_core/nvn_direct/bananative/dm/gfx/vk_android'
text = (base / 'vka_mem.c').read_text(encoding='latin-1')
def line(start):  # one line of the file
    at = text.index('\n' + start) + 1
    return text[at:text.index('\n', at)] + '\n'
def func(start):  # a function: to the first line that closes it
    at = text.index('\n' + start) + 1
    first = text[at:text.index('\n', at)]
    code = first.split('   //')[0].rstrip()
    if code.endswith('}'): return first + '\n'
    return text[at:text.index('\n}', at) + 2] + '\n'
parts = [
    line('typedef struct { uintptr_t lo, hi; VkDeviceMemory mem;'), func('static inline uintptr_t key('), line('static seg_t *g_sg;'), line('static _Atomic uint64_t g_sg_gen'),
    line('static pthread_rwlock_t g_rw'), line('static pthread_mutex_t g_pl '), line('static uint64_t g_placed_bytes'), func('static uintptr_t pg_align('),
    func('static int sg_find('), func('static void sg_insert('), line('typedef struct { seg_t *s; int n, cap; } segvec;'),
    line('static struct { uintptr_t lo, hi; } *g_pend;'), line('static pthread_mutex_t g_pendmu'), func('static int pend_overlaps('),
    'static int pend_wait(uintptr_t lo, uintptr_t hi) { (void)lo; (void)hi; return 0; }\n', func('static void pend_done('), func('static void detach('), func('static void unplace_all('),
    line('typedef struct { uintptr_t *lo; int n, cap; } seglist;'), func('static void sl_add('), func('static int sl_has('), func('static int place_ref('), func('static int cover('), func('static void uncover('),
    line('typedef struct { uintptr_t mem; uint64_t size; seglist segs;'), line('static pool_ent *g_pool;'), line('static pthread_mutex_t g_pmu'), line('static _Atomic int g_nlazy;'), line('static _Atomic uint64_t g_lzgen'), line('static void lzr_rest(const pool_ent *p, int d);'),
    'static uint64_t part_gran(void) { return 2u << 20; } static uint64_t part_min(void) { return 16u << 20; }\n',
    '''static int place_pool(uintptr_t mem, uint64_t size, seglist *l, int *lg, uint64_t *tot, uint64_t *mine) { (void)lg; const uintptr_t al = pg_align(); const uint64_t b = g_placed_bytes;
       const int ok = cover(mem & ~(al - 1), (mem + size + al - 1) & ~(al - 1), l); *tot = g_placed_bytes; if (mine) *mine = g_placed_bytes - b; return ok; }\n''',
    'static void placed_line(uint64_t t) { (void)t; } static int span_merge(uintptr_t a, uintptr_t e) { (void)a; (void)e; return 0; }\n',
    func('void mtl_pool_add('), line('enum { NNEG = 64'), func('static int parts_placed('), line('enum { LZR_PAGES'), line('static _Atomic(_Atomic uint8_t *) g_lzr'), func('static void lzr_add('), func('static int lzr_any('), func('static void lzr_granule('), func('static void lzr_rest(const pool_ent *p, int d) {'), func('static void parts_mark('), line('typedef struct { uint64_t gen; uintptr_t a, e; } negent;'),
    line('static __thread negent t_neg'), line('static void pool_need_slow('), line('static _Atomic uint64_t g_edge_asks'), line('static __thread uint32_t t_asks'), func('static int edge_on('),
    func('void mtl_pool_need('), func('static void pool_need_slow(uintptr_t a, uintptr_t e, const char *why, negent *ng, uint64_t gen) {'), func('void mtl_pool_del('),
    line('_Atomic uint64_t vka_np_n'), line('static const char *const g_np_name'), func('int vka_addr_place('), func('int vka_pool_has('),
]
program = r"""
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
typedef void *VkDeviceMemory, *VkBuffer; typedef uint64_t VkDeviceSize, VkDeviceAddress; struct pack; typedef int vka_ostep;
enum { VKA_A_POOL, VKA_NP_IDX = 0, VKA_NP_N = 7 };
static struct { uint64_t placed_align, max_alloc, udmabuf_max; int udmabuf, placed, host_import; } V = {16384, 0, 0, 0, 0, 1};
static int said_red;
#define VLOG(...) ((void)0)
#define VRED(...) (said_red++, printf(__VA_ARGS__), putchar('\n'))
static int64_t VKA_ENV(const char *n, int64_t d) { const char *e = getenv(n); return e ? atoll(e) : d; }
static uint64_t mono_ns(void) { return 1; }
static uint64_t nvn_direct_guest_of(uint64_t a) { return a; } static uint64_t nvn_direct_host_of(uint64_t a) { return a; }
static int lock_whole(void) { return 0; } static int can_place(uint64_t n) { return n != 0; } static int lazy_on(void) { return 1; }
static int vka_init(void) { return 1; } static void swap_hooks(void) {}
static vka_ostep vka_o_begin(int a) { return a; } static void vka_o_end(int a, vka_ostep s) { (void)a; (void)s; }
static int vkp_by_parts(uint64_t size, uint64_t min, uint64_t gran) { return size >= min && size > gran; }
static uint64_t vkp_granule_base(uint64_t mem, uint64_t g) { return mem & ~(g - 1); }
static int vkp_part(uint64_t mem, uint64_t size, uint64_t a, uint64_t e, uint64_t g, uint64_t *lo, uint64_t *hi) {
    *lo = a & ~(g - 1); *hi = (e + g - 1) & ~(g - 1); if (*lo < mem) *lo = mem; if (*hi > mem + size) *hi = mem + size; return 1; }
static int vka_addr(uint64_t addr, uint64_t len, VkBuffer *b, VkDeviceSize *o, VkDeviceAddress *bda);
static int place(uintptr_t lo, uintptr_t hi, VkDeviceSize *grow);
static pthread_cond_t g_lzcv = PTHREAD_COND_INITIALIZER; static _Atomic uint64_t g_give_ns; static int live;
struct seg; static void unplace(const void *s) { (void)s; live--; }
""" + ''.join(re.sub(r'static pthread_cond_t g_lzcv = PTHREAD_COND_INITIALIZER;', '', p) for p in parts) + r"""
static int vka_addr(uint64_t addr, uint64_t len, VkBuffer *b, VkDeviceSize *o, VkDeviceAddress *bda) { (void)b; (void)o; (void)bda;
    pthread_rwlock_rdlock(&g_rw); const int k = sg_find(addr), ok = k >= 0 && addr + len <= g_sg[k].hi; pthread_rwlock_unlock(&g_rw); return ok; }
static int place(uintptr_t lo, uintptr_t hi, VkDeviceSize *grow) { (void)grow; seg_t s = {.lo = lo, .hi = hi, .refs = 1, .mem = &live, .import = 1};
    pthread_rwlock_wrlock(&g_rw); sg_insert(&s); g_placed_bytes += hi - lo; pthread_rwlock_unlock(&g_rw); live++; return 1; }
static int fails; static void want(int ok, const char *what) { printf("%s: %s\n", ok ? "ok" : "FAILED", what); fails += !ok; }
#define P(x) ((const void *)(uintptr_t)(x))
int main(void) {
    const uint64_t A = 0xc13c500000, B = 0xc13c59d000, C = B + 0x3000, end = B + 0x40000;   // A ends where B starts, 4 KiB into its last page
    mtl_pool_add(P(A), B - A); mtl_pool_need(P(A), 0x1000, "a buffer");
    mtl_pool_add(P(B), end - B); mtl_pool_need(P(B), 0x2400, "a buffer");
    want(vka_addr(B, 0x2400, NULL, NULL, NULL), "the buffer is in a segment");
    mtl_pool_del(P(A));
    want(vka_addr(B, 0x2400, NULL, NULL, NULL), "the pool before it finalized: the buffer is still in one");
    want(vka_addr(B, 0x2400, NULL, NULL, NULL) || (vka_addr_place(B, 0x2400, VKA_NP_IDX) && vka_addr(B, 0x2400, NULL, NULL, NULL)), "its draw finds it");
    mtl_pool_del(P(B)); want(!live && !g_nsg, "both gone: no segment left");
    // the same buffers with the edge's rule off: the draw places the pool
    mtl_pool_add(P(A), B - A); mtl_pool_need(P(A), 0x1000, "a buffer"); mtl_pool_add(P(B), end - B);   // (no address asked for)
    mtl_pool_del(P(A)); want(!vka_addr(B, 16, NULL, NULL, NULL), "a pool nothing was asked for in: in no segment");
    want(vka_addr_place(B, 0x2400, VKA_NP_IDX) && vka_addr(B, 0x2400, NULL, NULL, NULL) && vka_np_n[0][0] >= 1, "a draw of it: placed for the draw");
    want(vka_pool_has(B, end - B) && !vka_pool_has(B, end - B + 1) && !vka_pool_has(A, 1), "what live pools hold");
    want(!vka_addr_place(0x100000000, 16, VKA_NP_IDX), "an address in no pool stays unplaced");
    mtl_pool_del(P(B)); want(!live && !g_nsg, "gone: no segment left");
    // pools of random sizes on 4 KiB, the first of them placed by parts, coming and going: an address asked for stays placed while its pool lives, nothing is left at the end
    srand(7); enum { N = 24 }; uint64_t at[N + 1], ask[N], len[N]; int on[N] = {0}, bad = 0; at[0] = 0xc200001000;
    for (int i = 0; i < N; i++) at[i + 1] = at[i] + (i ? 1 + rand() % 12 : 6000) * 4096ull;
    for (int t = 0; t < 200000; t++) { const int i = rand() % N; const uint64_t size = at[i + 1] - at[i];
        if (on[i]) { mtl_pool_del(P(at[i])); on[i] = 0; }
        else { mtl_pool_add(P(at[i]), size); on[i] = 1; const int edge = rand() % 3; const uint64_t off = edge == 0 ? 0 : edge == 1 ? size - 0x400 : (uint64_t)rand() % (size / 256) * 256;
               ask[i] = at[i] + off; len[i] = 0x100 + (uint64_t)rand() % (size - off > 0x100 ? size - off - 0x100 + 1 : 1); if (len[i] > 0x8000) len[i] = 0x8000; mtl_pool_need(P(ask[i]), len[i], "a buffer"); }
        for (int k = 0; k < N; k++) if (on[k]) for (uint64_t a = ask[k]; a < ask[k] + len[k]; a += 0x100) bad += !vka_addr(a, 1, NULL, NULL, NULL); }
    want(!bad, "200000 random steps: what was asked for stays placed");
    for (int i = 0; i < N; i++) if (on[i]) mtl_pool_del(P(at[i]));
    int left = 0; for (int i = 0; i < LZR_PIECES; i++) for (int k = 0; g_lzr[i] && k < LZR_PAGES; k++) left += g_lzr[i][k] != 0;
    want(!left && !live && !g_nsg && !g_npool && !g_nlazy && !g_lazy_bytes && !said_red, "all gone: no segment, no count left");
    // The cost of asks in placed memory with an adventure game's table: 2,300 pools placed, 3.7 GiB of them not. No lock may be taken for them
    { enum { M = 2300 }; const uint64_t big = 0xc200000000, small = 0xc300000000; mtl_pool_add(P(big), 3700ull << 20);
      for (int i = 0; i < M; i++) { mtl_pool_add(P(small + i * 0x5000ull), 0x5000); mtl_pool_need(P(small + i * 0x5000ull), 0x5000, "a buffer"); }
      struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0); pthread_mutex_lock(&g_pmu);
      for (int r = 0; r < 20; r++) for (int i = 0; i < M; i++) mtl_pool_need(P(small + i * 0x5000ull + 0x100), 0x200, "a buffer");
      pthread_mutex_unlock(&g_pmu); clock_gettime(CLOCK_MONOTONIC, &t1);
      printf("ok: %d asks in placed memory, %.0f ns each, without the pools' lock\n", 20 * M, ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / (20.0 * M)); }
    return fails != 0;
}
"""
with tempfile.TemporaryDirectory() as folder:
    c, exe = pathlib.Path(folder, 'check.c'), pathlib.Path(folder, 'check')
    c.write_text(program, encoding='latin-1')
    subprocess.run(['clang-18', '-std=gnu17', '-O1', '-w', '-pthread', '-fsanitize=address,undefined', str(c), '-o', str(exe)], check=True)
    import os
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0')
    if 'old' in sys.argv[1:]: env.update(DM_VK_PLACE_EDGE='0', DM_VK_PLACE_DRAW='0')
    sys.exit(subprocess.run(['prlimit', '--core=1:1', str(exe)], env=env).returncode)
