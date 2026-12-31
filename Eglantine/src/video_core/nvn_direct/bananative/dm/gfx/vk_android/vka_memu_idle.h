// SPDX-License-Identifier: GPL-3.0-or-later
// The mesh emulation's size windows (vka_draw.c memu_decay): which of them count. Included by vka_draw.c only, so each
// recording instance has its own counts, as it has its own blocks.
#pragma once
#include "vka.h"

// DM_VK_MESH_EMU_DECAY_IDLE (live, default 1; 0: every window counts, as before): a window of DM_VK_MESH_EMU_DECAY in
// which no submission had an emulated draw says nothing about what such draws need, so it cuts no size and leaves the
// largest draw of late as it is; the next window begins. The blocks themselves still go after their idle time
// (memu_sub_begin), so nothing is held for it: only the sizes are remembered.
// A draw that fits neither the buffer nor its ring takes scratch memory: after a cut to 8 MiB, a frame of 33 MiB draws
// takes all it needs there (464 MiB in 25 blocks where a frame needs 469 MiB), which the pool may not have.
static uint64_t g_me_used, g_me_idle_wins;

// A submission with emulated draws is done
static inline void memu_idle_used(void) { g_me_used++; }

// 1: the window that began at *win is over and its needs count. An unused one begins again here
static inline int memu_window_over(int64_t n, uint64_t subs, uint64_t *win) {
    const uint64_t len = vka_pool_critical() ? (uint64_t)(n / 8 > 1 ? n / 8 : 1) : (uint64_t)n;
    if (subs - *win < len) return 0;
    const uint64_t used = g_me_used; g_me_used = 0;
    if (used || !VKA_ENV("DM_VK_MESH_EMU_DECAY_IDLE", 1)) return 1;
    *win = subs;
    const uint64_t k = g_me_idle_wins++;
    if (!(k & (k + 1)))   // the 1st, 2nd, 4th, 8th ..
        VLOG("mesh emulation: %llu windows of %llu submissions without an emulated draw so far: the sizes stay "
             "(DM_VK_MESH_EMU_DECAY_IDLE)", (unsigned long long)g_me_idle_wins, (unsigned long long)len);
    return 0;
}
