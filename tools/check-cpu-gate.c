// Host check of the compile threads' turns: vka_perf.c's gate (gate.inc) on the CPUs of an adventure game's layout. usage: tools/check-cpu-gate.sh
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#define VKA_ENV(name, def) (getenv(name) ? atoi(getenv(name)) : (def))
#define VLOG(...) ((void)0)
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static int vka_stopping(void) { return 0; }
static int vka_leaving(void) { return 0; }
static int vka_pool_low(void) { return 0; }   // (vka_stall_guest.h; no eden_compile_guest_cpus here: the guest cores are not lent)
#include "gate.inc"
enum { OWN = 0x1a00, ALL = 0x1faa };
static _Thread_local unsigned long long t_mask = OWN;
unsigned long long eden_thread_cpu_mask(void) { return t_mask; }
unsigned long long eden_compile_borrow_cpus(void) { return ALL; }
int eden_thread_cpu_set(unsigned long long m) { t_mask = m; return 0; }

static _Atomic int in[2][2], let_go[2], bad;   // running now: [later][on other CPUs]
typedef struct { int later; } job;
static void* one(void* a) {
    const int later = ((job*)a)->later;
    vka_cpu_gate_in(later);
    const int x = t_mask != OWN;
    if (x && (t_mask & OWN)) { bad++; printf("a borrowed CPU is the replay thread's: %#llx\n", t_mask); }
    in[later][x]++;
    while (!let_go[later]) usleep(500);
    in[later][x]--;
    vka_cpu_gate_out();
    if (t_mask != OWN) { bad++; printf("a thread did not go back to its CPUs\n"); }
    return NULL;
}
static void want(const char* what, int later, int own, int other) {
    if (in[later][0] == own && in[later][1] == other) return;
    bad++; printf("%s: %d on their CPUs and %d on others, expected %d and %d\n", what, in[later][0], in[later][1], own, other);
}
static void round_(int wide, int own, int other) {
    pthread_t t[10]; job later = {1}, now = {0}; int n = 0;
    let_go[0] = let_go[1] = 0;
    for (; n < 3; n++) pthread_create(&t[n], NULL, one, &later);
    usleep(30000); want("three later ones", 1, 2, 0);          // (one CPU is left free)
    for (; n < 8; n++) pthread_create(&t[n], NULL, one, &now);
    usleep(30000); want("five for the next draws beside them", 0, 1, 0);
    if (wide >= 0) vka_stall_note();                           // (the replay thread; its CPUs are asked for once)
    usleep(20000); want("the draw waits", 0, own, other); want("the draw waits, later ones", 1, 2, 0);
    let_go[0] = 1; for (int i = 3; i < 8; i++) pthread_join(t[i], NULL);
    let_go[1] = 1; for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    for (int i = 0; i < 4; i++) if (g_cg[i].run || g_cg[i].run_later || g_cg[i].xrun || g_cg[i].head) { bad++; printf("turns not given back: %d %d %d\n", g_cg[i].run, g_cg[i].run_later, g_cg[i].xrun); }
    if (g_cg_xrun) { bad++; printf("borrowed turns not given back: %d\n", g_cg_xrun); }
    usleep(60000);
}
static _Atomic int own_now, all_now, worst_own, worst_all;
static void top(_Atomic int* w, int v) { int o = *w; while (v > o && !atomic_compare_exchange_weak(w, &o, v)) {} }
static void* many(void* a) {
    unsigned s = (unsigned)(uintptr_t)a * 7919u + 1;
    for (int i = 0; i < 400; i++) {
        vka_cpu_gate_in(rand_r(&s) % 3 == 0);
        const int x = t_mask != OWN; if (!x) top(&worst_own, ++own_now); top(&worst_all, ++all_now);
        usleep(rand_r(&s) % 300);
        all_now--; if (!x) own_now--;
        vka_cpu_gate_out();
        if (rand_r(&s) % 8 == 0) usleep(rand_r(&s) % 2000);
    }
    return NULL;
}
int main(void) {
    round_(-1, 1, 0);                              // no draw waits: as before
    setenv("DM_VK_STALL_WIDE", "0", 1); round_(0, 1, 0);
    setenv("DM_VK_STALL_WIDE", "2", 1); round_(2, 1, 0);
    setenv("DM_VK_STALL_WIDE", "1", 1); round_(1, 1, 4);   // every one of the five runs, four on other CPUs (the one that had a turn keeps it)
    pthread_t t[14]; for (int i = 0; i < 14; i++) pthread_create(&t[i], NULL, many, (void*)(uintptr_t)i);
    for (int i = 0; i < 40; i++) { vka_stall_note(); usleep(rand() % 90000); }
    for (int i = 0; i < 14; i++) pthread_join(t[i], NULL);
    if (worst_own > 3 || worst_all > 3 + __builtin_popcount(ALL & ~OWN) || g_cg_xrun || g_cg[0].run || g_cg[0].head) { bad++; printf("many: %d on three CPUs, %d in all\n", worst_own, worst_all); }
    printf("many threads: at most %d at once on the three CPUs, %d in all; %d wrong\n", worst_own, worst_all, bad);
    return bad != 0;
}
