// SPDX-License-Identifier: GPL-3.0-or-later
// DM_VK_RC_LATE (live, default 0 = at once, as before): when a timestamp report's counter, 0, is there for render
// conditions. Included by vka_exec.c only.
//
// A game may put a word to 1 with its CPU and guard a row of dispatches with it, each followed by a report onto the word.
// The GPU writes a report when the work before it is done, long after its front end has read the conditions behind it, so
// the whole row runs. Written at once, only its first does.
//   1  with the submission's end
//   2  once the GPU is done with it (the completion thread, as every report the CPU does not know)
#pragma once

static struct { uint64_t a[RC_PEND]; int n; } g_rc_late;
static int rc_late(void) { return VKA_ENV("DM_VK_RC_LATE", 0); }

// 0: left to the completion thread, 1: taken for the submission's end, -1: written at once
static int rc_late_take(uint64_t a) {
    if (rc_late() == 2) return 0;
    if (g_rc_late.n >= RC_PEND) return -1;
    g_rc_late.a[g_rc_late.n++] = a;
    return 1;
}

static void rc_late_flush(void) {   // (the submission's end)
    static const uint64_t v = 0;
    for (int i = 0; i < g_rc_late.n; i++) { memcpy(nvn_direct_writable(g_rc_late.a[i]), &v, 8); rco_put(g_rc_late.a[i], 0); }
    g_rc_late.n = 0;
}

static void rc_samples_reset(const void *a, uint64_t *samples) { uint64_t t; memcpy(&t, a, 8); if (t == NVN_COUNTER_TYPE_SAMPLES_PASSED) *samples = 0; }
