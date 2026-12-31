// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (diagnostic): which program draws what is wrong on the screen. Included by vka_draw.c.
//
// DM_VK_DRAW_HIDE=<key>[,<key>...] (default: unset, off; up to 64 shader keys in hex): the draws of one of these programs at a time are left out, each for
// DM_VK_DRAW_HIDE_S seconds (default 4) in turn, then none for as long. The log names the one hidden with the process's time, as the pictures of
// EDEN_SHOT_EVERY_S have it: where a surface is missing in a picture, that program drew it.
#pragma once
static int draw_hidden(const vka_shader *const *sh) {
    static uint64_t keys[64]; static int nk = -1, was = -1; static double t0; struct timespec t;
    if (nk < 0) {
        int n = 0;
        for (const char *p = getenv("DM_VK_DRAW_HIDE"); p && *p && n < 64;) { char *e; const uint64_t k = strtoull(p, &e, 16); if (e == p) break; keys[n++] = k; p = *e ? e + 1 : e; }
        clock_gettime(CLOCK_MONOTONIC, &t); t0 = (double)t.tv_sec; nk = n;
    }
    if (!nk) return 0;
    const int s = VKA_ENV("DM_VK_DRAW_HIDE_S", 4);
    clock_gettime(CLOCK_MONOTONIC, &t);
    const int now = (int)(((double)t.tv_sec - t0) / (s > 0 ? s : 1)) % (nk + 1);
    if (now != was) { was = now; VLOG("draw hide: %016llx from now on (0: none)", (unsigned long long)(now < nk ? keys[now] : 0)); }
    for (int st = 0; now < nk && st < 5; st++) if (sh[st] && sh[st]->key == keys[now]) return 1;
    return 0;
}
