// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_SPEC_CS_THREADS): how many more background compiles the frames bear now. Included by vka_perf.c alone, before vka_hitch_present.
//
// In the menus and the loading before a cold race the game ran at 60 for some 90 of 165 s with every guest core idle for 5-8 ms of each frame, while
// thousands of its programs waited for one or two threads. One more is allowed for each second in which every frame came on time (within 1.5 periods) and
// the replay thread was idle for a quarter of the time or more; a late frame takes all of them back, for two seconds, and for half a minute one fewer than
// there were is the most: they may have been the reason. None while a draw waits for a compile, nor when no frame came for 100 ms (a loading that shows
// nothing)
static _Atomic int g_calm_width; static _Atomic uint64_t g_calm_t;
enum { CALM_MOST = 5 };
static int calm_next(int width, uint64_t now, uint64_t frame_ns, uint64_t idle_ns, uint64_t period_ns, int light) {
    // (the replay thread at each present) light: the work is short (vka_ip_on, translations): a late frame takes half of the threads, and three may come back
    static uint64_t since, sum, idle, capped; static int cap = CALM_MOST;
    if (frame_ns * 2 > period_ns * 3 || vka_stalled()) {
        const int least = light ? 3 : 1;
        if (width) { cap = width - 1 > least ? width - 1 : least; capped = now; }
        since = now + (light ? 300000000ull : 1000000000ull); sum = idle = 0;
        return light ? width / 2 : 0;
    }
    if (capped && now - capped > 30000000000ull) { cap = CALM_MOST; capped = 0; }
    if (now < since) return light ? width : 0;
    sum += frame_ns; idle += idle_ns;
    if (sum < 1000000000ull) return width;
    const int easy = idle * 4 >= sum;
    sum = idle = 0;
    return !easy ? (width ? width - 1 : 0) : width < cap ? width + 1 : cap;
}
// EglantinePS5 (DM_VK_LOAD_DRAWS, live, default 100; 0: never): whether the game loads now, for the compiles behind it (DM_VK_LOAD_WIDE,
// nvn_recompile_prepare.inc). Every present for half a second had fewer draws than that (a still picture, a black one with a sign in a corner), or none came
// for half a second and no draw met a shader new to the run in the last second (the replay waiting for a compile shows no picture either)
enum { LOAD_NS = 500000000 };
static _Atomic uint64_t g_load_since;   // the first present of those with few draws, 0: the last had more
static uint64_t load_next(uint64_t since, uint64_t now, uint64_t draws, int most) { return most <= 0 || draws >= (uint64_t)most ? 0 : since ? since : now; }
static int load_is(uint64_t now, uint64_t since, uint64_t last, int most) {
    return most > 0 && last && ((since && now - since >= LOAD_NS && now - last < LOAD_NS) || (now > last && now - last >= LOAD_NS && !vka_stalled_within(1000))) && !vka_stalled();
}
// The last loading's end: the first present with that many draws after LOAD_LEN of fewer or of none. A draw's wait for a compile ends none
enum { LOAD_LEN = 1000000000 };
static _Atomic uint64_t g_load_end, g_load_len;
// At a present: 0, or how long the loading it ends was
static uint64_t load_len(uint64_t since, uint64_t now, uint64_t draws, int most, uint64_t frame_ns, int stalled) {
    const uint64_t n = most <= 0 || draws < (uint64_t)most ? 0 : since ? now - since : stalled ? 0 : frame_ns;
    return n >= LOAD_LEN ? n : 0;
}
uint64_t vka_load_ended(uint64_t* len) {   // any thread: when, 0: none yet
    const uint64_t t = atomic_load_explicit(&g_load_end, memory_order_acquire); *len = atomic_load_explicit(&g_load_len, memory_order_relaxed); return t;
}
int vka_loading(void) {   // any thread
    const uint64_t since = atomic_load_explicit(&g_load_since, memory_order_relaxed), last = atomic_load_explicit(&g_calm_t, memory_order_relaxed);
    return load_is(now_ns(), since, last, VKA_ENV("DM_VK_LOAD_DRAWS", 100));
}
// Every 10 s: how long the threads were allowed how wide (the first 60 lines)
static void calm_line(uint64_t now, int width) {
    static uint64_t at, was, t[CALM_MOST + 1], quiet; static int n;
    if (was && width >= 0 && width <= CALM_MOST) { t[width] += now - was; if (vka_stalled_within(300)) quiet += now - was; }
    was = now;
    if (!at) at = now;
    if (now - at < 10000000000ull) return;
    if (n++ < 60) VLOG("further threads allowed in the last %.1f s: none more %.1f s, one %.1f, two %.1f, three %.1f, four %.1f, five %.1f; within 0.3 s of a draw's wait %.1f s (DM_VK_SPEC_CS_THREADS)",
                       (now - at) / 1e9, t[0] / 1e9, t[1] / 1e9, t[2] / 1e9, t[3] / 1e9, t[4] / 1e9, t[5] / 1e9, quiet / 1e9);
    at = now; quiet = 0; memset(t, 0, sizeof t);
}
static void calm_present(uint64_t frame_ns, uint64_t idle_ns, double period) {
    const uint64_t now = now_ns();
    static uint64_t drawn; const uint64_t d = nvn_direct_draw_count();
    const uint64_t len = load_len(atomic_load_explicit(&g_load_since, memory_order_relaxed), now, d - drawn, VKA_ENV("DM_VK_LOAD_DRAWS", 100), frame_ns, vka_stalled_within(1000));
    if (len) { atomic_store_explicit(&g_load_len, len, memory_order_relaxed); atomic_store_explicit(&g_load_end, now, memory_order_release); }
    atomic_store_explicit(&g_load_since, load_next(atomic_load_explicit(&g_load_since, memory_order_relaxed), now, d - drawn, VKA_ENV("DM_VK_LOAD_DRAWS", 100)), memory_order_relaxed);
    drawn = d;
    atomic_store_explicit(&g_calm_t, now, memory_order_relaxed);
    const int was = atomic_load_explicit(&g_calm_width, memory_order_relaxed);
    const int next = calm_next(was, now, frame_ns, idle_ns, period > 0.004 && period < 0.2 ? (uint64_t)(period * 1e9) : 16666667ull, vka_ip_on());
    calm_line(now, next);
    if (next != was) atomic_store_explicit(&g_calm_width, next, memory_order_relaxed);
}
// Whether a repeated log line has its turn: the first of a run always, then per_10s in each 10 s, so a late one is seen too.
// s: the line's own, zero at first
int vka_log_turn(_Atomic uint64_t s[2], unsigned first, unsigned per_10s) {
    if (atomic_fetch_add_explicit(&s[0], 1, memory_order_relaxed) < first) return 1;
    const uint64_t w = now_ns() / 10000000000ull + 1; uint64_t had = atomic_load_explicit(&s[1], memory_order_relaxed), next;
    do {
        next = had >> 16 == w ? had + 1 : w << 16 | 1;
        if ((next & 0xffff) > per_10s) return 0;
    } while (!atomic_compare_exchange_weak_explicit(&s[1], &had, next, memory_order_relaxed, memory_order_relaxed));
    return 1;
}
int vka_calm_width(void) {   // any thread
    const uint64_t t = atomic_load_explicit(&g_calm_t, memory_order_relaxed);
    return !t || vka_stalled() || now_ns() - t > 100000000ull ? 0 : atomic_load_explicit(&g_calm_width, memory_order_relaxed);
}
