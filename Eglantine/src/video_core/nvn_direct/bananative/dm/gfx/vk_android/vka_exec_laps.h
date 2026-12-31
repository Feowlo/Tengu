// SPDX-License-Identifier: GPL-3.0-or-later
// DM_VK_PROF (live, default 0): where the replay thread's walk of the game's command lists spends a frame, by kind of
// record. Included by vka_exec.c alone.
// The draw path's own line (vka_draw_prof) covers the draws; the state records, the lists, the targets, the barriers,
// the clears and the copies between them had one number together ("the rest"), and none while the DM_VK_PAR workers
// are off. The time from one record's start to the next one's start is the first one's (xl_lap), the last one's ends
// with the walk (xl_stop).
// 1: one record in eight is timed (which ones: a generator's top bits, so no pattern of the lists falls in step with
// it), and the line gives eight times what those took and how many they were. 2: every record, as before. Every
// record timed read the clock ~26,000 times a frame in an adventure game's village (3,080 draws), each read with the
// thread's own flag before it: with the draw path's reads (vka_draw.c) that was ~0.9 ms of a 12.4 ms replay and four
// points of game speed (runs 479b / run 480q with the switch against run 475 without).
#pragma once
#include "vka.h"
#include "../nvn/nvn_obj.h"

enum { XL_DRAW, XL_STATE, XL_LIST, XL_RT, XL_BARRIER, XL_CLEAR, XL_COPY, XL_DISPATCH, XL_COND, XL_OTHER, XL_N };
static struct { uint64_t ns[XL_N], n[XL_N], last, frame0, rng; int cur, live, all; } g_xl;   // all: every record is timed (DM_VK_PROF=2)
static inline int xl_mode(int rp) { const int v = VKA_ENV("DM_VK_PROF", 0); return v != 0 && (rp < 0 ? vka_hitch_rp != 0 : rp) ? v : 0; }
static inline int xl_kind(uint32_t op) {
    switch (op) {
    case OP_DRAW: case OP_DRAW_IDX: return XL_DRAW;
    case OP_END: case OP_JUMP: case OP_BEGIN: case OP_CALL: return XL_LIST;
    case OP_SET_RT: return XL_RT;
    case OP_BARRIER: return XL_BARRIER;
    case OP_CLEAR_COLOR: case OP_CLEAR_DS: case OP_CLEAR_TEX: case OP_CLEAR_BUF: return XL_CLEAR;
    case OP_COPY_B2B: case OP_UPDATE_UB: case OP_COPY_B2T: case OP_COPY_STRIDE: case OP_COPY_T2B: case OP_COPY_T2T: return XL_COPY;
    case OP_DISPATCH: return XL_DISPATCH;
    case OP_RENDER_COND: case OP_ENABLE_COND: case OP_REPORT_COUNTER: case OP_RESET_COUNTER: case OP_FENCE_SYNC: case OP_SIGNAL_EVENT: return XL_COND;
    default: return vka_state_op_is(op) ? XL_STATE : XL_OTHER;
    }
}
// (walk) A record of the replay thread's walk begins. rp: this thread is the replay thread (-1: not known, read here)
static inline void xl_lap(uint32_t op, int rp) {
    const int mode = xl_mode(rp);
    if (!mode) { g_xl.live = 0; return; }
    g_xl.all = mode >= 2;
    g_xl.rng = g_xl.rng * 6364136223846793005ull + 1442695040888963407ull;
    const int take = g_xl.all || !(g_xl.rng >> 61);
    if (!g_xl.live && !take) return;
    const uint64_t t = now_ns();
    if (g_xl.live) g_xl.ns[g_xl.cur] += t - g_xl.last;
    g_xl.live = take;
    if (take) { g_xl.last = t; g_xl.cur = xl_kind(op); g_xl.n[g_xl.cur]++; }
}
// (exec_walk) The walk is over; a line every 300 frames
static inline void xl_stop(uint64_t frame) {
    if (!vka_hitch_rp) return;
    if (g_xl.live) { g_xl.ns[g_xl.cur] += now_ns() - g_xl.last; g_xl.live = 0; }
    if (!VKA_ENV("DM_VK_PROF", 0)) return;
    if (!g_xl.frame0) g_xl.frame0 = frame;
    if (frame - g_xl.frame0 < 300) return;
    const double f = (double)(frame - g_xl.frame0), x = g_xl.all ? 1.0 : 8.0; double all = 0;
    for (int k = 0; k < XL_N; k++) all += (double)g_xl.ns[k] * x;
#define XL_P(k) (double)g_xl.ns[k] * x / 1e6 / f, (double)g_xl.n[k] * x / f
    VLOG("replay walk by record, ms a frame (records a frame; DM_VK_PROF): %.2f in all: draws %.2f (%.0f), state records %.2f (%.0f runs), lists %.2f (%.0f), "
         "targets %.2f (%.0f), barriers %.2f (%.0f), clears %.2f (%.0f), copies and updates %.2f (%.0f), dispatches %.2f (%.0f), conditions and counters %.2f (%.0f), "
         "others %.2f (%.0f); %s", all / 1e6 / f, XL_P(XL_DRAW), XL_P(XL_STATE), XL_P(XL_LIST), XL_P(XL_RT), XL_P(XL_BARRIER), XL_P(XL_CLEAR), XL_P(XL_COPY), XL_P(XL_DISPATCH),
         XL_P(XL_COND), XL_P(XL_OTHER), g_xl.all ? "every record timed (DM_VK_PROF=2)" : "one record in 8 timed (DM_VK_PROF=1; 2: every record)");
#undef XL_P
    memset(g_xl.ns, 0, sizeof g_xl.ns); memset(g_xl.n, 0, sizeof g_xl.n); g_xl.frame0 = frame;
}
