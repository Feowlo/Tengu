// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// ---------- EglantinePS5: a game's large programs made in one go, the game held meanwhile (DM_VK_PREPARE, live, default 0: off; 1: on) ----------
// A racing game sets ~5,000 large compute programs in two seconds of its first loading, 0.41 s of CPU each: beside the game 600 were made before the race
// 140 s later, and 132 of all those were dispatched in it (kb601). Nothing tells which it needs. So they are made while the game is held, with every CPU but
// guest core 3's, once: the results are kept (vka_pso_csstore.inc). The session's input thread asks, holds the game, shows the progress and lets it go
// (headless/prepare_screen.h); here is when, how far, and the end. Included by nvn_recompile_big2.inc, whose threads do the work.
//
// When (nvn_direct_prepare_due): the work waiting would take DM_VK_PREPARE_S seconds (live, default 20) or more of all those CPUs; the game has set no
// large program for half a second, so the burst is over; and it has dispatched fewer than PREP_MET large ones in this run. A game that plays with such
// programs has dispatched more than that, so its play is never held: what it sets later is made beside it, and before the play at its next start.
// In kb601 that is 24 s after the start, 2 dispatched; 21 were in the menus after it and 64 one second into the race's scene.
//
// One hold for what the game sets as it starts (DM_VK_PREPARE_WAIT_S, live, default 20; 0: at once): when the above comes true the game goes on to the end
// of its loading, which sets as much again (kb604: 1,981 large programs, 2,635 more two seconds later), or for so many seconds when none ends.
//
// Again at a loading's end (prep_again; DM_VK_PREPARE_AGAIN, live, default 1; 0: once a run): a course brings programs of its own, 2,600 after kb604's first
// time, and all 164 waits of its race were for such. As the first picture of play comes, after a loading of a second or more, the game is held again when
// what waits would take DM_VK_PREPARE_AGAIN_S (live, default 45) or more; within a minute of the last time only when what came since would take that long
// by itself; after a skip not again in this run. How many programs were dispatched says nothing then: the play has not begun.
//
// In a hold the vertex and pixel shaders go first, then the large programs, the last set first: a skip loses the least.
//
// Memory: a compile takes 30-100 MiB. One more begins only while the pool has PREP_FLOOR_MB free and DM_VK_PREPARE_JOB_MB (live, default 40) for each that
// runs. Under the pool's floor (vka_pool_critical), or when nothing was finished for 20 s, the game goes on, and so does the work as without this
enum { PREP_MET = 32, PREP_FLOOR_MB = 512, PREP_THREADS = 11, PREP_RING = 16 };   // PREP_THREADS: of nvn_recompile_big2.inc's, beside vk-specbig
enum { PREP_FINISHED = 1, PREP_STUCK, PREP_MEMORY, PREP_SKIPPED, PREP_LEFT };     // why it ended (nvn_direct.h)
static _Atomic int g_prep;         // 0 not yet, 1 now, 2 over
static _Atomic int g_prep_run;     // the jobs of these threads now
static _Atomic int g_prep_met;     // the large programs dispatched for the first time in this run
static _Atomic uint64_t g_big_set_t, g_big_ns, g_big_n;   // when the game last set a large one; what they cost so far
static _Atomic unsigned g_big_sets;                       // how many it set
static _Atomic unsigned g_prep_big_rate, g_prep_rate;     // large ones and others made in 1000 s of a hold, as measured (0: not yet)
// The holding thread's: skipped by the player; the last hold's end; the loading's end looked at; the sets by that hold's end
static uint64_t g_prep_wait;   // (its thread's) since when the first hold waits for the loading's end
static int g_prep_skipped; static uint64_t g_prep_end, g_prep_load; static unsigned g_prep_sets;
static void prep_met(void) { atomic_fetch_add_explicit(&g_prep_met, 1, memory_order_relaxed); }
static int prep_on(void) { return atomic_load_explicit(&g_prep, memory_order_acquire) == 1; }
int vka_prepare_on(void) { return prep_on(); }
static int prep_fits(int64_t free_bytes, int running, int job_mb) {   // whether running jobs (the asker's with them) have room: a negative size is not known
    return free_bytes < 0 || free_bytes >= ((int64_t)PREP_FLOOR_MB + (int64_t)running * job_mb) << 20;
}
static int prep_enter(void) {   // a turn for one job; prep_leave after it
    const int n = atomic_fetch_add(&g_prep_run, 1) + 1;
    if (!vka_pool_critical() && prep_fits(vka_pool_free(), n, VKA_ENV("DM_VK_PREPARE_JOB_MB", 40))) return 1;
    atomic_fetch_sub(&g_prep_run, 1);
    return 0;
}
static void prep_leave(void) { atomic_fetch_sub(&g_prep_run, 1); }
// ---- while the game loads (DM_VK_LOAD_WIDE, live, default 1; 0: as before) ----
// What a course brings is set after the preparation, or in a game that has none: at one's loading 2,540 large compute programs and ~2,400 vertex and pixel
// shaders waited (kb602, 157 s), the latter for one thread, and half a minute later 188 of the 253 libraries the draws waited for had not been begun. So
// while it loads (vka_loading) these threads work on the preparation's CPUs with its bounds of memory, the game running on: they have the lowest priority.
// The vertex and pixel shaders go first, then and beside the play: 50 ms each against 410, and their draws come with the first picture
static int load_on(void) {
    return VKA_ENV("DM_VK_LOAD_WIDE", 1) > 0 && !prep_on() && vka_loading() && eden_thread_cpu_set && eden_compile_prepare_cpus && !vka_pool_low();
}
static int prep_big_waiting(void) {   // the large programs the game set that wait
    const int room = !vka_cs_store_full(); int n = 0;
    sa_lock();
    for (int i = 0; i < g_nsbig; i++) n += !g_sbig[i].j && !g_sbig[i].it.learn && g_sbig[i].set;
    if (room) n += g_later_waits;
    sa_unlock();
    return n;
}
static int prep_waiting(void) {   // with the shaders on the speculative thread's queue: vertex, pixel and small compute ones, their most common state's libraries
    const int big = prep_big_waiting();
    pthread_mutex_lock(&g_spec_mu); const int n = (int)g_spec_n + g_spec_nlib; pthread_mutex_unlock(&g_spec_mu);
    return big + n;
}
// What n large ones would take on all these CPUs: as the last hold's went; before one, each its mean so far (0.35 s until eight were made)
static double prep_seconds(int n) {
    const unsigned rate = atomic_load(&g_prep_big_rate);
    if (rate) return n * 1000.0 / rate;
    const uint64_t made = atomic_load(&g_big_n), ns = atomic_load(&g_big_ns);
    const int cpus = eden_compile_prepare_cpus ? __builtin_popcountll(eden_compile_prepare_cpus()) : 0;
    return cpus ? n * (made >= 8 ? (double)ns / (double)made / 1e9 : 0.35) / cpus : 0;
}
static double prep_all_seconds(int big, int others) {   // with the others, 0.05 s each until measured
    const unsigned rate = atomic_load(&g_prep_rate); const int cpus = eden_compile_prepare_cpus ? __builtin_popcountll(eden_compile_prepare_cpus()) : 0;
    return prep_seconds(big) + (rate ? others * 1000.0 / rate : cpus ? others * 0.05 / cpus : 0);
}
// As a loading ends: all is what waits, fresh what the large ones set since the last hold would take; since_ns: since its end
static int prep_again(double all, double fresh, double least, uint64_t load_ns, uint64_t since_ns, int skipped) {
    return !skipped && load_ns >= 1000000000ull && all >= least && (since_ns >= 60000000000ull || fresh >= least);
}
// The first hold, due since `since`: now, or at the loading's end (due looks at that itself)
static int prep_first(uint64_t since, uint64_t now, int wait_s) { return wait_s <= 0 || now - since >= (uint64_t)wait_s * 1000000000ull; }
// The work left as the page counts it: a large program is about eight of the others
static int prep_units(int big, int others) { return big * 8 + others; }
static int prep_when(double seconds, double least, uint64_t since_set_ns, int met) { return seconds >= least && since_set_ns >= 500000000ull && met < PREP_MET; }
int nvn_direct_prepare_due(void) {   // (any thread, a few times a second) 1: hold the game now
    if (prep_on() || g_prep_skipped || VKA_ENV("DM_VK_PREPARE", 0) <= 0 || !vka_ok() || vka_stopping() || !eden_thread_cpu_set || !eden_compile_prepare_cpus) return 0;
    uint64_t len; const uint64_t end = vka_load_ended(&len);
    if (end != g_prep_load) {   // (looked at once; later than a second after it, another page was open: not in the middle of the play)
        g_prep_load = end;
        const uint64_t now = now_ns(); const int big = prep_big_waiting(), others = prep_waiting() - big;
        const unsigned fresh = atomic_load(&g_big_sets) - g_prep_sets;
        const int again = atomic_load(&g_prep) != 0, least = again ? VKA_ENV("DM_VK_PREPARE_AGAIN_S", 45) : VKA_ENV("DM_VK_PREPARE_S", 20);
        if ((again || g_prep_wait || atomic_load(&g_prep_met) >= PREP_MET) && now - end < 1000000000ull && (g_prep_wait || VKA_ENV("DM_VK_PREPARE_AGAIN", 1) > 0) && vka_cs_store_ready() && !vka_cs_store_full() &&
            !vka_pool_low() && prep_again(prep_all_seconds(big, others), prep_seconds((int)fresh < big ? (int)fresh : big), least, len, now - g_prep_end, g_prep_skipped)) return 1;
    }
    if (atomic_load(&g_prep)) return 0;
    const uint64_t t = atomic_load(&g_big_set_t), now = now_ns(); const int met = atomic_load(&g_prep_met);
    if (g_prep_wait && prep_first(g_prep_wait, now, VKA_ENV("DM_VK_PREPARE_WAIT_S", 20)) && !vka_pool_low() && !vka_cs_store_full() &&
        prep_seconds(prep_big_waiting()) >= VKA_ENV("DM_VK_PREPARE_S", 20)) return 1;   // (whatever it dispatched meanwhile)
    if (g_prep_wait || !t || met >= PREP_MET || now - t < 500000000ull || !vka_cs_store_ready() || vka_cs_store_full() || vka_pool_low()) return 0;
    if (!prep_when(prep_seconds(prep_big_waiting()), VKA_ENV("DM_VK_PREPARE_S", 20), now - t, met)) return 0;
    if (prep_first(now, now, VKA_ENV("DM_VK_PREPARE_WAIT_S", 20))) return 1;
    g_prep_wait = now;
    return 0;
}
// (these threads, before each job) A loading's begin and end in the log: what waited and what was left
static void load_look(int on) {
    static _Atomic int was, nl; static _Atomic uint64_t t0; static _Atomic int big0, all0;
    int had = !on;
    if (atomic_load_explicit(&was, memory_order_relaxed) == on || !atomic_compare_exchange_strong(&was, &had, on)) return;
    const int big = prep_big_waiting(), all = prep_waiting();
    if (on) { atomic_store(&t0, now_ns()); atomic_store(&big0, big); atomic_store(&all0, all); return; }
    const double s = (double)(now_ns() - atomic_load(&t0)) / 1e9; const int rest = all - big;
    if (s < 1 || atomic_load(&all0) + all < 16 || atomic_fetch_add(&nl, 1) >= 64) return;
    VLOG("recompiler: a loading of %.1f s is over: %d large compute programs and %d other shaders waited as it began, %d and %d now (about %.0f s of all its CPUs for the large ones; DM_VK_LOAD_WIDE)",
         s, atomic_load(&big0), atomic_load(&all0) - atomic_load(&big0), big, rest, prep_seconds(big));
}
// ---- how far ----
typedef struct { uint64_t t; int left; } prep_mark;
// The holding thread's. others_done, big_at: when none of the others waited any more, and the large ones then
static struct { int total, least; uint64_t begun, moved, last; prep_mark ring[PREP_RING]; int n, big, others, big_at; uint64_t others_done; } g_pr;
static int prep_step(int left, uint64_t now, int* seconds) {   // left: waiting and running. 0, or why it ends; *seconds: what is left, -1 not known yet
    // (the console rested, or this thread did not run: that time tells nothing)
    if (now - g_pr.last > 5000000000ull) { g_pr.n = 0; g_pr.moved = now; }
    g_pr.last = now;
    if (left < g_pr.least) { g_pr.least = left; g_pr.moved = now; }
    if (!g_pr.n || now - g_pr.ring[(g_pr.n - 1) % PREP_RING].t >= 1000000000ull) g_pr.ring[g_pr.n++ % PREP_RING] = (prep_mark){now, left};
    const prep_mark from = g_pr.ring[g_pr.n > PREP_RING ? g_pr.n % PREP_RING : 0];
    *seconds = now - from.t >= 3000000000ull && from.left > left ? (int)((double)left * (double)(now - from.t) / 1e9 / (from.left - left) + 0.5) : -1;
    return left <= 0 ? PREP_FINISHED : now - g_pr.moved > 20000000000ull ? PREP_STUCK : 0;
}
static void big2_start_all(void);
void nvn_direct_prepare_begin(void) {
    const uint64_t now = now_ns();
    memset(&g_pr, 0, sizeof g_pr); g_pr.big = prep_big_waiting(); g_pr.others = prep_waiting() - g_pr.big; g_pr.total = g_pr.least = prep_units(g_pr.big, g_pr.others); g_pr.begun = g_pr.moved = g_pr.last = now;
    const int64_t room = vka_pool_free();
    VLOG("prepare: the game is held: %d large programs wait (about %.0f s) and %d others; %lld MiB of memory free (DM_VK_PREPARE)", g_pr.big, prep_seconds(g_pr.big),
         g_pr.others, (long long)(room >> 20));
    atomic_store(&g_prep, 1);
    big2_start_all();
}
int nvn_direct_prepare_look(unsigned* done, unsigned* total, int* seconds) {   // 0, or why it is to end
    const int big = prep_big_waiting(), others = prep_waiting() - big, rest = others > 0 ? others : 0, left = prep_units(big, rest) + atomic_load(&g_prep_run), why = prep_step(left, now_ns(), seconds);
    *total = (unsigned)g_pr.total; *done = (unsigned)(g_pr.total > g_pr.least ? g_pr.total - g_pr.least : 0);
    if (!rest && !g_pr.others_done) { g_pr.others_done = now_ns(); g_pr.big_at = big; }
    if (*seconds < 0) *seconds = (int)(prep_all_seconds(big, rest) + 0.5);
    return why ? why : vka_stopping() ? PREP_LEFT : vka_pool_critical() ? PREP_MEMORY : 0;
}
static void prep_measure(uint64_t now, int big, int others) {   // how fast it went (the others go first): from 64 of a kind and 2 s on
    const uint64_t to = (g_pr.others_done ? g_pr.others_done : now) - g_pr.begun, tb = g_pr.others_done ? now - g_pr.others_done : 0;
    const int nb = g_pr.others_done ? g_pr.big_at - big : 0, no = g_pr.others - others;
    if (nb >= 64 && tb >= 2000000000ull) atomic_store(&g_prep_big_rate, (unsigned)((double)nb * 1e12 / (double)tb) + 1);
    if (no >= 64 && to >= 2000000000ull) atomic_store(&g_prep_rate, (unsigned)((double)no * 1e12 / (double)to) + 1);
}
void nvn_direct_prepare_end(int why) {
    const int big = prep_big_waiting(), rest = prep_waiting() - big, others = rest > 0 ? rest : 0; prep_measure(now_ns(), big, others); g_prep_wait = 0;
    g_prep_skipped |= why == PREP_SKIPPED; g_prep_end = now_ns(); g_prep_sets = atomic_load(&g_big_sets);
    atomic_store(&g_prep, 2);
    vka_cs_store_flush();
    static const char* const name[] = {"?", "finished", "nothing was finished for 20 s", "little memory is left", "skipped by the player", "the game is left"};
    const int all = g_pr.big + g_pr.others, left = big + others; const double s = (double)(now_ns() - g_pr.begun) / 1e9;
    VLOG("prepare: over after %.1f s: %s; %d of %d made (%.1f a second; the large ones %.1f, the others %.1f); %d large programs (about %.0f s of such a hold) and %d others are left to be made beside the game", s, name[why > 0 && why <= PREP_LEFT ? why : 0], all - left, all,
         s > 0 ? (all - left) / s : 0, atomic_load(&g_prep_big_rate) / 1000.0, atomic_load(&g_prep_rate) / 1000.0, big, prep_seconds(big), others);
}
// One of the speculative thread's queue, when no large one waits (its thread takes them too): 1 = done, 0 = none
static int prep_spec_one(void) {
    pthread_mutex_lock(&g_spec_mu);
    if (vka_stopping() || (!g_spec_n && !g_spec_nlib)) { pthread_mutex_unlock(&g_spec_mu); return 0; }
    atomic_fetch_add(&g_spec_busy, 1);
    spec_item it; sa_job* j = NULL;
    if (g_spec_nlib) { it = g_spec_lib[--g_spec_nlib].it; j = g_spec_lib[g_spec_nlib].j; } else it = g_spec[--g_spec_n];
    pthread_mutex_unlock(&g_spec_mu);
    if (j) spec_finish(it.key, it.code, it.size, it.control, j);
    else { t_spec_pool = it.pool; t_spec_defer = 0; spec_one(it); t_spec_pool = 0; }
    free(it.code);
    pthread_mutex_lock(&g_spec_mu); g_spec_bytes -= it.size; pthread_mutex_unlock(&g_spec_mu);
    atomic_fetch_sub(&g_spec_busy, 1);
    return 1;
}
