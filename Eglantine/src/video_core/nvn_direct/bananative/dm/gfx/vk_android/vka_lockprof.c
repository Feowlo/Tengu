// SPDX-License-Identifier: MIT
// EglantinePS5: DM_VK_LOCKPROF=1 (measurement): mutex / rwlock waits of the vk_android files per call site (vka.h)
#define VKA_LOCKPROF_IMPL 1
#include "vka.h"
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
int vka_lockprof_on;
__attribute__((constructor)) static void lp_init(void) { const char *e = getenv("DM_VK_LOCKPROF"); vka_lockprof_on = e && atoi(e); }
enum { NS = 512 };
static struct { const char *file; _Atomic int line; _Atomic uint64_t ns, n, ns_w; } g_s[NS];
static uint64_t g_last[NS], g_last_w[NS], g_last_n[NS], g_last_f;
extern __thread int vka_t_par_worker;
static uint64_t mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void note(const char *file, int line, uint64_t ns) {
    unsigned h = ((unsigned)(uintptr_t)file * 31u + (unsigned)line * 2654435761u) % NS;
    for (int i = 0; i < 8; i++, h = (h + 1) % NS) {
        int l = atomic_load(&g_s[h].line);
        if (l == 0) { int z = 0; if (atomic_compare_exchange_strong(&g_s[h].line, &z, line)) { g_s[h].file = file; l = line; } else l = atomic_load(&g_s[h].line); }
        if (l == line && (g_s[h].file == file || !g_s[h].file)) {
            atomic_fetch_add(&g_s[h].ns, ns); atomic_fetch_add(&g_s[h].n, 1); if (vka_t_par_worker) atomic_fetch_add(&g_s[h].ns_w, ns); return; }
    }
}
int vka_mlock_t(pthread_mutex_t *m, const char *file, int line) {
    if (!pthread_mutex_trylock(m)) return 0;
    uint64_t t = mono(); int r = (pthread_mutex_lock)(m); note(file, line, mono() - t); return r;
}
int vka_rdlock_t(pthread_rwlock_t *l, const char *file, int line) {
    if (!pthread_rwlock_tryrdlock(l)) return 0;
    uint64_t t = mono(); int r = (pthread_rwlock_rdlock)(l); note(file, line, mono() - t); return r;
}
int vka_wrlock_t(pthread_rwlock_t *l, const char *file, int line) {
    if (!pthread_rwlock_trywrlock(l)) return 0;
    uint64_t t = mono(); int r = (pthread_rwlock_wrlock)(l); note(file, line, mono() - t); return r;
}
// EglantinePS5 (the hitch line's "other" by part, vka.h VKA_A_LOCK): the replay thread's lock waits (a lock not free at once), as timed parts with their call site
int vka_mlock_rp(pthread_mutex_t *m, const char *file, int line) {
    if (!pthread_mutex_trylock(m)) return 0;
    const vka_ostep s = vka_o_begin(VKA_A_LOCK); const int r = (pthread_mutex_lock)(m); vka_o_end_at(VKA_A_LOCK, s, file, line); return r;
}
int vka_rdlock_rp(pthread_rwlock_t *l, const char *file, int line) {
    if (!pthread_rwlock_tryrdlock(l)) return 0;
    const vka_ostep s = vka_o_begin(VKA_A_LOCK); const int r = (pthread_rwlock_rdlock)(l); vka_o_end_at(VKA_A_LOCK, s, file, line); return r;
}
int vka_wrlock_rp(pthread_rwlock_t *l, const char *file, int line) {
    if (!pthread_rwlock_trywrlock(l)) return 0;
    const vka_ostep s = vka_o_begin(VKA_A_LOCK); const int r = (pthread_rwlock_wrlock)(l); vka_o_end_at(VKA_A_LOCK, s, file, line); return r;
}
void vka_lockprof_line(uint64_t frame) {
    if (!vka_lockprof_on) return;
    uint64_t frames = frame - g_last_f; if (!g_last_f) frames = 0; g_last_f = frame;
    if (!frames) { for (int i = 0; i < NS; i++) { g_last[i] = atomic_load(&g_s[i].ns); g_last_w[i] = atomic_load(&g_s[i].ns_w); g_last_n[i] = atomic_load(&g_s[i].n); } return; }
    int top[8]; uint64_t tv[8]; int k = 0;
    for (int i = 0; i < NS; i++) {
        uint64_t d = atomic_load(&g_s[i].ns) - g_last[i]; if (!d) continue;
        int j;
        if (k < 8) j = k++;
        else if (d > tv[7]) j = 7;
        else continue;
        top[j] = i; tv[j] = d;
        while (j > 0 && tv[j] > tv[j - 1]) { int a = top[j]; top[j] = top[j - 1]; top[j - 1] = a; uint64_t b = tv[j]; tv[j] = tv[j - 1]; tv[j - 1] = b; j--; }
    }
    char b[900]; int n = 0;
    for (int i = 0; i < k; i++) { const char *f = g_s[top[i]].file; const char *s = f ? strrchr(f, '/') : NULL;
        n += snprintf(b + n, sizeof b - (size_t)n, " %s:%d %.2f (workers %.2f, %llu waits a frame)", s ? s + 1 : f ? f : "?", atomic_load(&g_s[top[i]].line), tv[i] / 1e6 / (double)frames,
                      (double)(atomic_load(&g_s[top[i]].ns_w) - g_last_w[top[i]]) / 1e6 / (double)frames, (unsigned long long)((atomic_load(&g_s[top[i]].n) - g_last_n[top[i]]) / frames));
        if (n >= (int)sizeof b - 120) break; }
    for (int i = 0; i < NS; i++) { g_last[i] = atomic_load(&g_s[i].ns); g_last_w[i] = atomic_load(&g_s[i].ns_w); g_last_n[i] = atomic_load(&g_s[i].n); }
    VLOG("lock waits, ms a frame by site:%s", k ? b : " none");
}
