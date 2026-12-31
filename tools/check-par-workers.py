#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The replay workers' shared queue (DM_VK_PW_SHARE) with the fourth worker (DM_VK_PAR_W4) on, off and changing.

  python3 -I tools/check-par-workers.py [--cc clang-18] [--no-tsan]

Takes the queue's own code out of vka_exec.c (its structures, pw_give_sh, pw_loop_sh, par_w4, pw_submit, pw_drain_batch, ...) and
runs it with real threads over command buffers that only note the draws recorded into them. Checked: the draws reach the
"queue" in the game's order, each once, the same sequence with the switch on, off and switched every few frames; a command
buffer is recorded only by the worker whose pool it comes from, and not again before the submission that used it is done;
the fourth worker records nothing and is not woken while off; the threshold holds its state between OFF and ON.
"""
import argparse, os, re, subprocess, sys, tempfile
from pathlib import Path

SOURCE = Path(__file__).resolve().parent.parent / 'Eglantine/src/video_core/nvn_direct/bananative/dm/gfx/vk_android/vka_exec.c'


def cut(text, start, end, last=False):
    """From start up to end (last: with it)."""
    i = text.find(start)
    j = text.find(end, i + len(start)) if i >= 0 else -1
    if i < 0 or j < 0:
        raise SystemExit(f'check-par-workers: not found in vka_exec.c: {start[:60]!r} .. {end[:60]!r}')
    return text[i:j + (len(end) if last else 0)]


PRELUDE = r'''
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d %s: ", __FILE__, __LINE__, #c); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } } while (0)
enum { NSLOT = 8, MAXD = 700, NCHUNK = 96 };
typedef struct cbuf { int owner, n; _Atomic int busy; uint32_t d[MAXD]; } *VkCommandBuffer;   // busy: recorded, its submission not done
typedef void *VkCommandPool; typedef int VkResult;
#define VK_NULL_HANDLE NULL
#define VK_SUCCESS 0
enum { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, VK_COMMAND_BUFFER_LEVEL_PRIMARY };
typedef struct { int sType; VkCommandPool commandPool; int level; unsigned commandBufferCount; } VkCommandBufferAllocateInfo;
// a worker's pool: its number + 1; the first command buffer asked for one at a time is refused twice
static _Atomic int g_refuse = 2;
static VkResult alloc_cbs(void *dev, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out) {
    (void)dev;
    if (ai->commandBufferCount == 1 && atomic_fetch_sub(&g_refuse, 1) > 0) return -1;
    for (unsigned i = 0; i < ai->commandBufferCount; i++) { out[i] = calloc(1, sizeof(struct cbuf)); out[i]->owner = (int)(intptr_t)ai->commandPool - 1; }
    return VK_SUCCESS;
}
static struct { VkResult (*vkAllocateCommandBuffers)(void *, const VkCommandBufferAllocateInfo *, VkCommandBuffer *); } vk = {alloc_cbs};
static struct { void *dev; } V; static _Atomic uint64_t g_cbi_made;
typedef struct { uint32_t first; char pad[256]; } qstate;
typedef struct { int nw, ns; } part_sync;
static qstate S; static uint64_t g_frame; static __thread uint64_t vka_t_fence;
static int cfg_w4 = 1, cfg_on = 8000, cfg_off = 6500;
#define VKA_ENV(k, d) env(k, d)
static int env(const char *k, int d) { return !strcmp(k, "DM_VK_PAR_W4") ? cfg_w4 : !strcmp(k, "DM_VK_PAR_W4_ON") ? cfg_on : !strcmp(k, "DM_VK_PAR_W4_OFF") ? cfg_off : d; }
#define VLOG(...) ((void)0)
#define VRED(...) (fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
static _Atomic int g_leave; static int vka_leaving(void) { return atomic_load(&g_leave); }
static int vka_stopping(void) { return 0; }
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static int par_on(void) { return 2; }
static uint64_t g_w4_frames, g_par_sub; static unsigned g_par_slot; static int g_sub_gave, g_qi;
static uint64_t g_pw_tail_n, g_pw_tail_d; static _Atomic uint64_t g_pwt_drain, g_pwt_idle, g_w4_wakes;
static int pw_bal(void) { return 1; }
static double pw_here_ns(void) { return 200.0; }
static double g_rest; static int par_rest(double *r) { *r = g_rest; return 1; }
static int vka_sub_list; enum { SL_WPART }; typedef struct { int w, queue; uint64_t gen; VkCommandBuffer cb; } sl_ent; static sl_ent *sl_new(int k) { (void)k; abort(); } static void sl_push(void) {}
#define atomic_wake() atomic_fetch_add(&g_w4_wakes, 1)
// the "queue": the draws in the order submitted
static uint32_t *g_out; static size_t g_nout;
static void take(VkCommandBuffer cb) { CHECK(atomic_load(&cb->busy) == 1, "a command buffer submitted that is not recorded"); memcpy(g_out + g_nout, cb->d, 4u * (size_t)cb->n); g_nout += (size_t)cb->n; }
static VkResult submit_raw(int q, VkCommandBuffer cb, uint64_t f, const part_sync *s) { (void)q; (void)f; (void)s; take(cb); return 0; }
static void pw_send(int q, int n, VkCommandBuffer *c) { (void)q; for (int i = 0; i < n; i++) take(c[i]); }
static void vka_rp_end(void) {} static void vka_dyn_invalidate(void) {}
static int chunk(void);
static int vka_enc_call(void (*fn)(const void *), const void *a, size_t n);
static int pw_ready1(int wi);
static void pw_idle(void) { abort(); }
'''

BODY = r'''
static _Atomic uint64_t g_by[PW_N];
static uint64_t pw_record(int wi, pw_t *W, const uint8_t *from, const uint8_t *to, qstate *c, VkCommandBuffer cb, uint64_t sub, unsigned slot, uint32_t jd, uint64_t tb, uint64_t *lz) {
    (void)W; (void)sub; (void)slot; *lz = 0;
    CHECK(cb->owner == wi, "worker %d records into worker %d's command buffer", wi, cb->owner);
    CHECK(!atomic_load(&cb->busy), "a command buffer recorded again before its submission is done");
    CHECK((size_t)(to - from) == jd && c->first == (uint32_t)(uintptr_t)from, "the segment's state is another's");
    cb->n = 0; for (const uint8_t *p = from; p < to; p++) { cb->d[cb->n++] = (uint32_t)(uintptr_t)p; for (volatile int i = 0; i < 60; i++) {} }
    atomic_store(&cb->busy, 1); atomic_fetch_add(&g_by[wi], jd);
    return now_ns() - tb;
}
static void pw_done_kicks(void) {}
@LOOP@
@GIVE@
static void *worker(void *a) { pw_loop_sh((int)(intptr_t)a); return NULL; }
static pthread_t g_th[PW_N];
static int pw_ready1(int wi) {
    pw_t *W = &g_pw[wi]; if (W->up) return 1;
    W->pool = (void *)(intptr_t)(wi + 1);
    for (int s = 0; s < NSLOT; s++) CHECK(pw_cbs_make(W->pool, W->cbs[s], pw_cbs_first(pw_share(), PW_NCB)), "command buffers");
    W->up = 1; pthread_create(&g_th[wi], NULL, worker, (void *)(intptr_t)wi); return 1;
}
// the encoder: steps in order (a part of the replay thread's, a worker's part, a submission's end)
typedef struct { void (*fn)(const void *); char a[64]; VkCommandBuffer part; uint64_t end; } step;
enum { NST = 1 << 12 }; static step g_st[NST]; static uint64_t g_sh, g_sd; static _Atomic uint64_t g_done;
static pthread_mutex_t g_smu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_scv = PTHREAD_COND_INITIALIZER;
static void put(step s) { pthread_mutex_lock(&g_smu); while (g_sh - g_sd >= NST) pthread_cond_wait(&g_scv, &g_smu); g_st[g_sh++ % NST] = s; pthread_cond_broadcast(&g_scv); pthread_mutex_unlock(&g_smu); }
static int vka_enc_call(void (*fn)(const void *), const void *a, size_t n) { step s = {fn}; CHECK(n <= sizeof s.a, "argument"); memcpy(s.a, a, n); put(s); return 1; }
static VkCommandBuffer g_part;   // the replay thread's part being recorded
static void part_new(void) { g_part = calloc(1, sizeof *g_part); g_part->owner = -1; atomic_store(&g_part->busy, 1); }
static int chunk(void) { step s = {0}; s.part = g_part; put(s); part_new(); return 1; }
static void *encoder(void *x) {
    (void)x;
    for (;;) {
        pthread_mutex_lock(&g_smu); while (g_sh == g_sd) pthread_cond_wait(&g_scv, &g_smu); step s = g_st[g_sd % NST]; pthread_mutex_unlock(&g_smu);
        if (s.fn) s.fn(s.a);
        else if (s.part) { VkCommandBuffer c[16]; const int n = pw_drain_batch(c, 15, 0); c[n] = s.part; pw_send(0, n + 1, c); free(s.part); }
        if (s.end) {   // (the submission done: its slot's command buffers may be recorded again)
            if (s.end == UINT64_MAX) return NULL;
            const unsigned sl = s.end % NSLOT; for (int w = 0; w < PW_N; w++) if (g_pw[w].up) for (int i = 0; i < PW_NCB; i++) if (g_pw[w].cbs[sl][i]) atomic_store(&g_pw[w].cbs[sl][i]->busy, 0);
            atomic_store(&g_done, s.end);
        }
        pthread_mutex_lock(&g_smu); g_sd++; pthread_cond_broadcast(&g_scv); pthread_mutex_unlock(&g_smu);
    }
}
static uint32_t rnd(uint32_t *s) { *s = *s * 1103515245u + 12345u; return *s >> 8; }
static uint64_t run(int mode, int frames) {   // mode 0: off, 1: on, 2: switched every third frame; the hash of the draws' order
    uint32_t seed = 7; uint32_t id = 1; g_nout = 0; for (int w = 0; w < PW_N; w++) atomic_store(&g_by[w], 0);
    part_new();
    for (int f = 0; f < frames; f++) {
        cfg_w4 = mode != 0; g_frame++;
        par_w4(mode == 2 ? (f / 3 % 2 ? 5000 : 9000) : 9000);
        const uint64_t sub = ++g_par_sub; g_par_slot = (unsigned)(sub % NSLOT);
        while (sub > NSLOT && atomic_load(&g_done) + NSLOT < sub + 0) { struct timespec t = {0, 20000}; nanosleep(&t, NULL); }
        const int runs = 10 + (int)(rnd(&seed) % 14);
        for (int r = 0; r < runs; r++) {
            const int own = (int)(rnd(&seed) % 40), n = 128 + (int)(rnd(&seed) % 300);
            if (g_part->n + own > MAXD) chunk();
            for (int i = 0; i < own; i++) g_part->d[g_part->n++] = id++;
            S.first = id; g_rest = (double)(runs - r) * 60000.0;
            const uint8_t *p = (const uint8_t *)(uintptr_t)id;
            if (!pw_give_sh(p, p + n, n)) { if (g_part->n + n > MAXD) chunk(); for (int i = 0; i < n; i++) g_part->d[g_part->n++] = id + (uint32_t)i; }
            id += (uint32_t)n;
        }
        step s = {0}; s.part = g_part; s.end = sub; put(s); part_new();
    }
    while (atomic_load(&g_done) < g_par_sub) { struct timespec t = {0, 100000}; nanosleep(&t, NULL); }
    free(g_part);
    CHECK(g_nout == id - 1, "%zu draws submitted of %u", g_nout, id - 1);
    uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < g_nout; i++) { CHECK(g_out[i] == i + 1, "draw %u where %zu belongs", g_out[i], i + 1); h = (h ^ g_out[i]) * 1099511628211ull; }
    printf("  mode %d: %zu draws in order; by the workers %llu + %llu + %llu + %llu\n", mode, g_nout, (unsigned long long)g_by[0], (unsigned long long)g_by[1], (unsigned long long)g_by[2], (unsigned long long)g_by[3]);
    return h;
}
int main(void) {
    g_out = malloc(64u << 20); pthread_t e; pthread_create(&e, NULL, encoder, NULL);
    // the threshold: on above ON, held between, off below OFF
    static const struct { int avg, want; } T[] = {{7000, 0}, {7900, 0}, {8100, 1}, {7900, 1}, {6600, 1}, {8200, 1}, {6400, 0}, {7999, 0}, {6600, 0}, {9000, 1}, {100, 0}};
    for (size_t i = 0; i < sizeof T / sizeof *T; i++) { par_w4(T[i].avg); CHECK(w4_on() == T[i].want, "%d draws a frame, step %zu: %d", T[i].avg, i, w4_on()); }
    const int F = 400;
    const uint64_t off = run(0, F); CHECK(!g_pw[3].up && !g_by[3], "the fourth worker made or used while off");
    const uint64_t on = run(1, F); CHECK(g_by[3] > 0, "the fourth worker never used");
    const uint64_t mix = run(2, F); CHECK(g_by[3] > 0, "the fourth worker never used");
    CHECK(on == off && mix == off, "the submitted order differs");
    cfg_w4 = 0; par_w4(9000); { struct timespec t = {0, 50000000}; nanosleep(&t, NULL); }
    run(0, 3); { struct timespec t = {0, 50000000}; nanosleep(&t, NULL); }   // (it may take the one segment it already slept on cv for, then goes to cv4; if the others took these, one of the next: under 428 draws)
    const uint64_t w0 = atomic_load(&g_w4_wakes); run(0, F); const uint64_t w1 = atomic_load(&g_w4_wakes) - w0;
    CHECK(g_by[3] < 428 && w1 <= 2, "the fourth worker woke %llu times while off, %llu draws", (unsigned long long)w1, (unsigned long long)g_by[3]);
    printf("  off again: the fourth worker woke %llu times in %d frames\n", (unsigned long long)w1, F);
    CHECK(atomic_load(&g_cbi_made) > 0 && atomic_load(&g_refuse) <= 0, "no command buffer made when needed");
    printf("  command buffers made when needed: %llu\n", (unsigned long long)atomic_load(&g_cbi_made));
    step s = {0}; s.end = UINT64_MAX; put(s); pthread_join(e, NULL);
    atomic_store(&g_leave, 1); pw_wake(); for (int w = 0; w < PW_N; w++) if (g_pw[w].up) pthread_join(g_th[w], NULL);
    puts("check-par-workers: the same draws in the same order with DM_VK_PAR_W4 on, off and changing");
    return 0;
}
'''


def main():
    ap = argparse.ArgumentParser(); ap.add_argument('--cc', default='clang-18'); ap.add_argument('--no-tsan', action='store_true')
    a = ap.parse_args()
    t = SOURCE.read_text(encoding='utf-8')
    code = PRELUDE
    code += SOURCE.with_name('vka_pw_cbs.h').read_text(encoding='utf-8').replace('#pragma once', '').replace('#include "vka.h"', '')
    code += cut(t, 'enum { PW_N = 4 };', '\n', True)
    code += cut(t, 'enum { PW_NCB = 32', '\n', True)
    code += cut(t, 'typedef struct { const uint8_t *from, *to; qstate snap; VkCommandBuffer cb; uint64_t gen;', '\n', True)
    code += cut(t, 'typedef struct {\n    pthread_mutex_t mu; pthread_cond_t cv, done_cv; int up, failed;', '} pw_t;\n', True)
    code += cut(t, 'static pw_t g_pw[PW_N] =', '#define PW g_pw[0]')
    code += cut(t, 'static int pw_base(void)', '\n', True)
    code += cut(t, 'static _Atomic int g_w4;', '// EglantinePS5 (DM_VK_CB_IDLE')
    code += cut(t, 'static int pw_share(void) {', '\n', True)
    code += cut(t, 'enum { SJ_N = 48', "// A worker's part (a queue step")
    code += cut(t, 'static inline int wp_ready(int w, uint64_t gen) {', 'static _Atomic int g_pq_rp; static _Atomic uint64_t g_pq_kicks;')
    code += 'static _Atomic int g_pq_rp;\n'
    code += cut(t, 'typedef struct { uint64_t gen; VkCommandBuffer cb; int queue, w, rp; } pw_sub_arg;', '\n', True)
    code += cut(t, 'enum { PWQ_N = 192 };', '// EglantinePS5 (DM_VK_PW_DEFER, live')
    code += cut(t, 'static _Atomic int g_pq_hw = -1;', '\n', True)
    code += cut(t, 'static void pwq_head(void) {', 'static inline int pwq_ready(')
    code += 'static void pw_drain(void);\n'
    code += cut(t, 'static void pw_submit(const void *a) {', 'static void pw_drain(void) {')
    code += cut(t, 'static void pw_drain(void) {', 'static void pw_send(int queue')
    code += cut(t, 'static int pw_drain_batch(VkCommandBuffer *cbs, int max, int queue) {', '// (the encoder thread, DM_VK_PW_DEFER)')
    loop = cut(t, 'static void pw_loop_sh(int wi) {', 'static void *pw_main(void *a) {')
    gate = 'pthread_cond_wait(&g_sj.cv4, &g_sj.mu);'
    if loop.count(gate) != 1:
        raise SystemExit('check-par-workers: the fourth worker\'s sleep not found')
    loop = loop.replace(gate, '{ ' + gate + ' atomic_wake(); }')   # its wakes while off are counted
    code += BODY.replace('@LOOP@', loop).replace('@GIVE@', cut(t, 'static int pw_give_sh(const uint8_t *p, const uint8_t *q, int draws) {', 'static int pw_give(const uint8_t *p, const uint8_t *q, int draws) {'))
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, 'par.c'); Path(src).write_text(code, encoding='utf-8')
        for name, flags in [('plain', [])] + ([] if a.no_tsan else [('thread sanitizer', ['-fsanitize=thread'])]):
            exe = os.path.join(d, 'par')
            subprocess.run([a.cc, '-O2', '-g', '-w', '-std=gnu11', *flags, src, '-o', exe, '-pthread'], check=True)
            print(name + ':', flush=True)
            r = subprocess.run(['prlimit', '--core=1:1', exe], timeout=300)
            if r.returncode:
                raise SystemExit(f'check-par-workers: failed ({name})')


if __name__ == '__main__':
    sys.exit(main())
