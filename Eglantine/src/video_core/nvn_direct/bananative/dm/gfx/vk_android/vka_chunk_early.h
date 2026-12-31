// SPDX-License-Identifier: GPL-3.0-or-later
// Included by vka_exec.c, after chunk().
//
// DM_VK_CHUNK_US=n (live; default 1500, 0 = off): a part that has been recorded for n us while the GPU
// has nothing left of the submissions before it is ended at the next dispatch, or the next draw that
// opens a pass, and goes to the queue. DM_VK_CHUNK counts draws alone: a frame of a few hundred draws
// and as many dispatches, each costly on the GPU, went out in two parts, the first after more than half
// of its 11 ms of recording, and a game that waits for each frame's fence had the GPU idle meanwhile.
//
// The k-th such part of a submission takes k * n us (they end at 1.5, 4.5, 9, 15 and 22.5 ms with the
// default), and there are at most EARLY_MAX: each costs a queue submit on the encoder thread. A GPU
// still busy with an earlier submission has work, and nothing is ended for it.
//
// Only the place of the cut is new: chunk() ends the part as it does for DM_VK_CHUNK and for an event,
// outside passes; the parts run in order on the one queue, and the barriers in one cover the next.
enum { EARLY_MAX = 5 };
static void chunk_early(int dispatch) {
    if (!g_cb || (dispatch ? S.compute_skip : S.rc_skip)) return;
    g_chunk_ops++;
    if (g_early_n >= EARLY_MAX || (g_chunk_ops & 7)) return;   // (the clock is read at every eighth)
    const int us = VKA_ENV("DM_VK_CHUNK_US", 1500);
    if (us <= 0 || g_nx >= NCHUNK / 2) return;   // (the parts left are the events')
    if (!dispatch && !vka_rp_split_ok(&S.rt, S.has_rt)) { g_chunk_ops--; return; }   // (in a pass: asked again at the next draw)
    if (now_ns() - g_chunk_t0 < (uint64_t)us * 1000 * (uint64_t)(g_early_n + 1)) return;
    if (vka_done() < (g_cur_fence ? g_cur_fence - 1 : vka_fence_last())) return;
    vka_rp_end();
    if (chunk()) { g_early_n++; g_n_early++; }
}
static void early_stats(int say, uint64_t f, double n) {   // (every 300 frames, mtl_set_frame)
    static uint64_t was;
    if (say && g_n_early != was)
        VLOG("early parts up to frame %llu: %.1f parts a frame went to the queue as the GPU had nothing left to do (DM_VK_CHUNK_US)",
             (unsigned long long)f, (double)(g_n_early - was) / n);
    was = g_n_early;
}
