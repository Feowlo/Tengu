// SPDX-License-Identifier: GPL-3.0-or-later
// The hitch lines' count of the JIT's block compilations (vka_perf.c vka_hitch_present): a frame in which the game's
// presents came late with every guest core busy is the game's own work or the JIT making its code for the first
// time; this tells the two apart.
#pragma once
#include "vka.h"

// headless/performance.cpp: a guest core's block compilations so far, {ns, blocks}; zeros for a core there is not
void eden_jit_compile_times(unsigned core, unsigned long long out[2]) __attribute__((weak));

// dynarmic a64_interface.cpp, so far: {publishing blocks, waits for the blocks' lock, growths of their maps, the time those held the lock}, ns
void eden_jit_publish_times(unsigned long long out[4]) __attribute__((weak));

typedef struct { unsigned long long ns, blocks, most_ns, pub[4]; } vka_hitch_jit;   // of a frame: all cores, and the core with the most

// Called at each present, by the presenting thread: what the cores compiled since the call before
static inline vka_hitch_jit vka_hitch_jit_take(void) {
    enum { CORES = 8 };
    static unsigned long long p[CORES][2];
    vka_hitch_jit j = {0};
    static unsigned long long pub[4];
    if (eden_jit_publish_times) {
        unsigned long long o[4]; eden_jit_publish_times(o);
        for (int i = 0; i < 4; i++) { j.pub[i] = o[i] - pub[i]; pub[i] = o[i]; }
    }
    if (!eden_jit_compile_times) return j;
    for (unsigned c = 0; c < CORES; c++) {
        unsigned long long o[2] = {0, 0}; eden_jit_compile_times(c, o);
        const unsigned long long d = o[0] - p[c][0];
        j.ns += d; j.blocks += o[1] - p[c][1]; if (d > j.most_ns) j.most_ns = d;
        p[c][0] = o[0]; p[c][1] = o[1];
    }
    return j;
}

// The frame's line, when the cores compiled for a millisecond or more
static inline void vka_hitch_jit_line(const vka_hitch_jit* j) {
    if (j->ns < 1000000ull) return;
    VLOG("hitch:   the JIT compiled %llu blocks of the game's code in this frame: %.1f ms on the guest's cores, %.1f ms of it on one core; beside it "
         "publishing them %.1f ms, waits for the blocks' lock %.1f ms, their maps grew %llu times in %.1f ms (EDEN_JIT_GROUP_SPLIT)",
         j->blocks, j->ns / 1e6, j->most_ns / 1e6, j->pub[0] / 1e6, j->pub[1] / 1e6, j->pub[2], j->pub[3] / 1e6);
}
