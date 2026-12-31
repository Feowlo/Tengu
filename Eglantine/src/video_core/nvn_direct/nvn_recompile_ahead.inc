// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 (DM_VK_SHADER_AHEAD, default 0): translations of the shaders a submission's later draws meet first, made ahead on worker threads. Included by
// nvn_recompile_disk.inc, so inside nvn_recompile.c's unit (its tables, rc_translate's callbacks) but outside NVN_RECOMPILE_STAMP and the warm stamp.
//
// The frame path translates a shader new to the run at its first draw, under g_make_mu, one after another on the replay thread: a racing game 1P met
// 32 at once in a frame of 625 ms, 237 ms of it translating (~7 ms each). When a draw finds a stage to translate (vka_draw.c resolve, vka_sa_claim), the
// replay looks ahead once a walk (vka_exec.c vka_exec_lookahead): the rest of the handle's command lists walked with a copy of the queue state, state
// records only, and at each draw or dispatch (vka_sa_note) the stages of its programs that are neither made nor kept get a job: the draw's state copied,
// the code area copied. DM_VK_SHADER_AHEAD_THREADS workers (default 6, nice 10 as the speculative ones) translate the jobs in the order the draws come.
// The draw that meets such a stage takes its job (vka_sa_claim): one not started is dropped (the frame path translates it, as before), a running one is
// waited for, a done one is checked and handed to rc_new through disk_get (sa_take), as a translation an earlier run kept: written to vk_recompiled.bin
// there, as the frame path's own disk_put would.
//
// The same SPIR-V as the frame path's: a translation is a function of the code, the control section, the code's address, the stage's settings (depth
// mode, vertex input types, a geometry shader's input primitive) and the answers of the three reads it makes through rc_translate's callbacks (constant
// buffer words, guest memory, a texture handle's target and format). A job's translation logs every answer (sa_cbuf, sa_read, sa_texture); the draw
// asks each of them again with its own state (t_draw, guest memory and the texture registry now) and copies the code area again: any difference, or a
// log over SA_LOG_MAX, and the job is dropped and the frame path translates (vka_sa_line's "not the draw's"). sa_translate builds its source as
// rc_translate does: a change there must be made here too. DM_VK_SHADER_AHEAD_CHECK=1 translates each taken job again with rc_translate and compares
// the two (a red line and the frame path's translation on any difference): for testing, it costs the time the switch saves.
// After a job's translation the worker makes its stage library (vertex, pixel) or compute pipeline for the caches as the speculative threads do
// (rc_ahead_make, here with the draw's own translation; DM_VK_SHADER_AHEAD_LIB=0: not), so the draw's pipeline may find the driver's cache warm.
// Bounded: at most DM_VK_SHADER_AHEAD_MAX jobs (default 128) and SA_MAX_BYTES held; the jobs no draw took are dropped when the walk ends (vka_sa_drop).
// The look-ahead leaves programs with task or mesh stages, mesh draws and stages without a code address; it takes the draws of render conditions that
// read counters as drawn (a job never taken is only work lost).
//
// Cold runs (no vk_recompiled.bin: bench-cnone-1p, bench-cn-2p/3p/4p). A walk that met more new stages than the table holds had jobs for the first 128 only:
// the look-ahead was made once a walk, so the rest (138 of the 271 stages of the course load's frame, 61 of 193 in a 3P race frame) were translated one after
// another on the frame path, 27-36 ms each there against ~9 ms alone (0.7 us a SPIR-V word: 136 ms for 217k words, 160 ms for 215k; the median stage has 12k).
// And a worker made each job's stage library (tens of ms, 700 for the largest) before it took the next job, so the draws caught up with the workers and took
// the jobs not started ("translated by the draw").
//   DM_VK_SHADER_AHEAD_AGAIN (default 1): a look-ahead that stopped for want of room is made again from the draw being made, when that draw has a stage
//     to translate or the table is half empty (vka_sa_more), as often as the walk needs; DM_VK_SHADER_AHEAD_MAX is 256 now.
//   DM_VK_SHADER_AHEAD_LIB_LATE (default 1): the workers translate every job waiting before they make a library; the libraries wait in a queue of their own
//     in the draws' order, and one whose draw came first is left to that draw (its pipeline is made there at once, as when the library was not ready).
//   DM_VK_SHADER_ASYNC (default 0; the last resort): a draw (not a dispatch, not a mesh draw) whose program has a stage neither made nor translated ahead is
//     SKIPPED instead of translating on the frame path: each such stage gets a job with the draw's own state at the head of the workers' queue, kept past the
//     walk, and the program's first draw after they are done takes them (a translation made from a draw's own state is the one the frame path would have
//     kept for every later draw: not checked again). Objects are missing for the frames their shaders take (counted: the hitch report's second line).
// The hitch report's second line (vka_sa_line2) has the times: the workers' translations (and the part inside the reads), the draws' checks of the jobs they
// took, and the frame path's own translations with the CPU time the thread got meanwhile (wall time far above it: the thread waited, for a CPU or a lock).

// ---------- Guest reads through the backing memory (guest-reads; DM_VK_RC_READ_DIRECT, live; default 1 on the PS5, 0 elsewhere) ----------
// A translation asks for guest memory through rc_read (constant buffer words of the draw's uniform buffers, four bytes each; what the translator reads behind a
// storage buffer pointer) and copies its code area (rc_read_code); the draw that takes a job makes every logged read again and copies the code area again
// (sa_valid). On the PS5 each went through plat_mem_read: a pipe written from the address and read back (two system calls, a pipe's lock), inside nvn_pool_use, a
// reader-writer lock the game's pool unmaps and finalizes take for writing while the new-texture path holds it for reading through a whole image's upload: a
// read behind such a writer waits for that upload. bench-pc-3p: the workers' reads took 3.4 us each at 42.9 s (22592), 22 us in the course load's first frame
// (11664), 123 us in its second (7725 reads, 953.8 ms of the 2719.7 ms they translated; the first frame with the DM_VK_PAR workers recording, 934 new textures) and
// 1.46 ms each at 60.0 s (554 reads, 810.7 ms): waits, not copies. Those counts include the texture lookups, which took the texture table's lock twice a handle
// (now vka_tex_id_info, vka_tex.c).
// Now a read of the guest's memory (an arena pointer) is a copy from its backing memory (dm_guest_run, nvn_direct_host.c: one page table lookup a page, no lock, no
// system call), as the texture uploads read theirs (DM_VK_GUEST_READ_DIRECT). The backing stays mapped whatever the guest does, so the read needs no nvn_pool_use;
// a page the guest has not mapped fails the read, as the pipe's EFAULT did. What is not the guest's memory (a host segment, a virtual pool's range) goes through
// the pipe as before. One difference: the pipe also failed on a page the guest has mapped but the 64-bit window does not show yet (rc_read_code's fallback was
// made for it); such a read now gives the page's bytes.
// The hitch report's third "shaders ahead" line counts the reads by path (vka_sa_line3).
#if defined(__PROSPERO__)
enum { GR_DEFAULT = 1 };
#else
enum { GR_DEFAULT = 0 };
#endif
const void* dm_guest_run(uintptr_t a, size_t n, size_t* len);   // nvn_direct_host.c
enum { GR_DIRECT, GR_DIRECT_BYTES, GR_UNMAPPED, GR_PIPE, GR_PIPE_NS, GR_K };
enum { GR_CODE_SAME = 2 * GR_K, GR_CODE_BYTES, GR_CODE_COPIED, GR_N };
static _Atomic uint64_t g_gr_c[GR_N];   // [who * GR_K + k]: who 0 the frame path (and the speculative threads), 1 the shader-ahead workers; then the job checks' code areas
static _Thread_local int t_gr_who;
static void gr_count(int k, uint64_t n) { atomic_fetch_add_explicit(&g_gr_c[k], n, memory_order_relaxed); }
static void gr_pipe_note(uint64_t ns) { gr_count(t_gr_who * GR_K + GR_PIPE, 1); gr_count(t_gr_who * GR_K + GR_PIPE_NS, ns); }
static int gr_read(uint64_t host, void* out, size_t n) {
    if (!n || VKA_ENV("DM_VK_RC_READ_DIRECT", GR_DEFAULT) <= 0 || nvn_direct_guest_of(host) == host) return -1;
    size_t len = 0, o = 0;
    const uint8_t* b = dm_guest_run((uintptr_t)host, n, &len);
    if (!b && !len) return -1;   // (no page table to ask)
    while (b) {
        memcpy((uint8_t*)out + o, b, len); o += len;
        if (o >= n) { gr_count(t_gr_who * GR_K + GR_DIRECT, 1); gr_count(t_gr_who * GR_K + GR_DIRECT_BYTES, n); return 1; }
        b = dm_guest_run((uintptr_t)host + o, n - o, &len);
    }
    gr_count(t_gr_who * GR_K + GR_UNMAPPED, 1);
    return 0;
}
// A job's code area against the guest's now, in place: 1 = every page mapped and the same bytes (the job's copy then stands for the draw's); 0 = not known this
// way (the caller copies and compares as before)
static int gr_code_same(uint64_t data, const uint8_t* code, uint32_t ncode) {
    if (!data || !ncode || !code || VKA_ENV("DM_VK_RC_READ_DIRECT", GR_DEFAULT) <= 0 || !vka_addr(data, ncode, NULL, NULL, NULL)) return 0;
    const uint64_t host = nvn_direct_host_of(data);
    if (nvn_direct_guest_of(host) == host) return 0;
    for (size_t o = 0; o < ncode;) {
        size_t len = 0; const uint8_t* b = dm_guest_run((uintptr_t)host + o, ncode - o, &len);
        if (!b || !len || memcmp(b, code + o, len)) return 0;
        o += len;
    }
    gr_count(GR_CODE_SAME, 1); gr_count(GR_CODE_BYTES, ncode);
    return 1;
}

// ---------- The shader-ahead locks: the holder raised for as long as the wait lasts (EglantinePS5, sa-lock; DM_VK_SA_LOCK_RAISE, live, default 1) ----------
// bench-dc2-2p (cold 2P, pgo-use197) at 90.55 s: one claim took 952 ms with 0.12 ms of CPU, 686.6 ms of it at the job table and 265.5 at the speculative lookups,
// both g_sa_mu; the hitch line: "the jobs' 8 (1016.3 ms, raised 0)", every thread's waits for it 54 (5681.6 ms), in a frame where the workers (767, the lowest
// priority) got 182 ms of CPU for 439 ms of translations. rc_olock (nvn_recompile.c) raises the thread it finds holding the lock once, after its spin, then sleeps
// in the mutex's kernel queue: it raised nobody (no holder recorded at that moment: the lock let go and handed by the kernel to a woken waiter that had not run
// yet, or taken again inside a condition wait's return), and a sleeping waiter is woken in the queue's order, so the replay waited behind every starved worker
// queued before it, each taking and letting go of the lock when it got a CPU, none of them raised. Every lock of this file a low-priority thread takes (the
// workers vk-shahead / vk-shaspare, the speculative thread, spec_finish's library threads, vk-shafree) is now taken with sl_lock:
//   - one try, then DM_VK_LOCK_SPIN tries (as before); then the waiter never sleeps in the mutex's queue: it looks at who holds the lock, raises that thread to its
//     own priority (vka_boost; the one before put back when the holder changes: each holder in turn, not only the first), sleeps DM_VK_SA_LOCK_POLL_US (default
//     50, doubling to 8 times that) and tries again. Nobody sleeps in the mutex's queue, so a release hands the lock to nobody: the first thread that runs takes it,
//     which is the waiter of the highest priority. 0 = rc_olock's way (one raise, a sleep in the queue).
//   - the condition waits on g_sa_mu (the workers' g_sa_cv, the draws' g_sa_done_cv) wait on a mutex of their own (sl_cond): the lock is let go and taken again with
//     sl_lock, never inside pthread_cond_wait's return; a wake from a thread that holds g_sa_mu only tries that mutex (a waiter between its check and its wait
//     may miss one: every such wait is bounded, SL_COND_MAX_MS).
//   - each thread's name is noted at its first lock, so the lines below name a holder: the slow-claim line (vka_sa_claim) its longest lock wait's holder, the hitch
//     line the longest wait since the last one.
// What is done under these locks is list and table updates only: memory is given back after the lock (sa_free), the workers are started after it (sa_start_locked),
// the draws' lookups that find nothing ask no lock (sa_maybe), vk-shafree never takes one but at the game's end (gsm_clear) and the frame path does not wait for its
// mutex (sa_reap_hand)
#if defined(__PROSPERO__) || defined(__linux__)
int pthread_getname_np(pthread_t thread, char* name, size_t len);
#define SL_NAMES 1
#else
#define SL_NAMES 0
#endif
enum { SL_NAME_N = 512, SL_NAME_LEN = 32, SL_COND_MAX_MS = 200 };
static struct { _Atomic int tid; char name[SL_NAME_LEN]; } g_sl_names[SL_NAME_N];   // the threads that took a lock of this file, by kernel ID (the newest entry of an ID counts)
static _Atomic int g_sl_nnames;
static _Thread_local int t_sl_named;
static void sl_name_note(void) {
    t_sl_named = 1;
#if SL_NAMES
    char n[SL_NAME_LEN] = "";
    (void)pthread_getname_np(pthread_self(), n, sizeof n);
    n[SL_NAME_LEN - 1] = 0;
    const int k = atomic_fetch_add_explicit(&g_sl_nnames, 1, memory_order_relaxed);
    if (k >= SL_NAME_N) return;
    memcpy(g_sl_names[k].name, n, sizeof n);
    atomic_store_explicit(&g_sl_names[k].tid, ol_tid(), memory_order_release);
#endif
}
static void sl_name_of(int tid, char* out, size_t n) {   // "name (thread ID)"; "nobody recorded" for 0 (the lock let go and not taken yet)
    if (tid <= 0) { snprintf(out, n, "nobody recorded"); return; }
    int k = atomic_load_explicit(&g_sl_nnames, memory_order_relaxed); if (k > SL_NAME_N) k = SL_NAME_N;
    while (k-- > 0)
        if (atomic_load_explicit(&g_sl_names[k].tid, memory_order_acquire) == tid && g_sl_names[k].name[0]) { snprintf(out, n, "%s (thread %d)", g_sl_names[k].name, tid); return; }
    snprintf(out, n, "thread %d", tid);
}
// Counted for the hitch line: waits past the spin, waits that met more than one holder, holders raised (each holder in turn); the longest wait since the line
static _Atomic uint64_t g_sl_c[3], g_sl_long_ns;
static _Atomic int g_sl_long_tid;
static const rc_olock* _Atomic g_sl_long_lock;
// (vka_sa_claim) this thread's longest lock wait in its claim now: ns, the holder that held it longest meanwhile, holders in turn, raised
static _Thread_local uint64_t t_sl_cl_ns; static _Thread_local int t_sl_cl_tid, t_sl_cl_turns, t_sl_cl_raised; static _Thread_local const rc_olock* t_sl_cl_lock;
static void sl_wait_note(const rc_olock* l, uint64_t ns, int holder, int turns, int raised) {
    atomic_fetch_add_explicit(&g_sl_c[0], 1, memory_order_relaxed);
    if (turns > 1) atomic_fetch_add_explicit(&g_sl_c[1], 1, memory_order_relaxed);
    if (raised) atomic_fetch_add_explicit(&g_sl_c[2], (uint64_t)raised, memory_order_relaxed);
    if (t_ol_claim && ns > t_sl_cl_ns) { t_sl_cl_ns = ns; t_sl_cl_tid = holder; t_sl_cl_turns = turns; t_sl_cl_raised = raised; t_sl_cl_lock = l; }
    if (ns > atomic_load_explicit(&g_sl_long_ns, memory_order_relaxed)) {   // (a measurement: two at once may mix theirs)
        atomic_store_explicit(&g_sl_long_ns, ns, memory_order_relaxed); atomic_store_explicit(&g_sl_long_tid, holder, memory_order_relaxed);
        atomic_store_explicit(&g_sl_long_lock, l, memory_order_relaxed);
    }
}
static __attribute__((noinline)) void sl_wait(rc_olock* l) {   // l was held at the first try: taken now
    const uint64_t t0 = now_ns();
    for (int i = VKA_ENV("DM_VK_LOCK_SPIN", 200); i > 0; i--) { ol_pause(); if (!pthread_mutex_trylock(&l->m)) { ol_note(l, now_ns() - t0, 0); return; } }
    const int me = ol_tid(), lift = VKA_ENV("DM_VK_LOCK_RAISE", 1) > 0;
    if (VKA_ENV("DM_VK_SA_LOCK_RAISE", 1) <= 0) {   // (rc_olock's way: the holder found now raised, a sleep in the mutex's queue)
        const int o = atomic_load_explicit(&l->owner, memory_order_relaxed);
        const int tok = o > 0 && o != me && lift ? vka_boost(o) : 0;
        (pthread_mutex_lock)(&l->m);
        vka_unboost(o, tok);
        const uint64_t ns = now_ns() - t0;
        ol_note(l, ns, tok == 1 || tok == 2); sl_wait_note(l, ns, o, o > 0, tok == 1 || tok == 2);
        return;
    }
    int poll = VKA_ENV("DM_VK_SA_LOCK_POLL_US", 50); if (poll < 1) poll = 1; if (poll > 1000) poll = 1000;
    unsigned us = (unsigned)poll;
    int cur = -1, tok = 0, raised = 0, turns = 0, best = 0;
    uint64_t since = t0, best_ns = 0;
    for (;;) {
        const int o = atomic_load_explicit(&l->owner, memory_order_relaxed);
        if (o != cur) {   // (a new holder, or none recorded: the one raised before put back, this one raised)
            const uint64_t t = now_ns();
            if (cur >= 0 && t - since >= best_ns) { best_ns = t - since; best = cur; }
            if (tok) vka_unboost(cur, tok);
            cur = o; since = t; turns += o > 0;
            tok = o > 0 && o != me && lift ? vka_boost(o) : 0;
            raised += tok == 1 || tok == 2;
        }
        int got = 0;
        if (!o) for (int i = 0; i < 64 && !got; i++) { ol_pause(); got = !pthread_mutex_trylock(&l->m); }   // (let go, or its taker not recorded yet)
        if (!got) { struct timespec ts = {0, (long)us * 1000L}; nanosleep(&ts, NULL); got = !pthread_mutex_trylock(&l->m); }
        if (got) break;
        if (us < (unsigned)poll * 8u) us *= 2;
    }
    const uint64_t t1 = now_ns();
    if (t1 - since >= best_ns) best = cur;
    if (tok) vka_unboost(cur, tok);
    ol_note(l, t1 - t0, raised != 0); sl_wait_note(l, t1 - t0, best, turns, raised);
}
static inline void sl_lock(rc_olock* l) {
    if (!t_sl_named) sl_name_note();
    if (pthread_mutex_trylock(&l->m)) sl_wait(l);
    atomic_store_explicit(&l->owner, ol_tid(), memory_order_relaxed);
}
static inline void sl_unlock(rc_olock* l) { ol_unlock(l); }
// A condition of state under a lock taken with sl_lock: wakes are counted (gen), a waiter sleeps on the condition's own mutex until the count moves
typedef struct { pthread_mutex_t m; pthread_cond_t cv; _Atomic uint64_t gen; } sl_cond;
#define SL_COND_INIT {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0}
static void sl_cond_wake(sl_cond* c, int all) {   // (the caller holds the lock the state is under)
    atomic_fetch_add_explicit(&c->gen, 1, memory_order_release);
    for (int i = 0; i < 64; i++) {
        if (!pthread_mutex_trylock(&c->m)) { if (all) pthread_cond_broadcast(&c->cv); else pthread_cond_signal(&c->cv); pthread_mutex_unlock(&c->m); return; }
        ol_pause();
    }
    if (all) pthread_cond_broadcast(&c->cv); else pthread_cond_signal(&c->cv);   // (a waiter holds the mutex, maybe preempted: not waited for)
}
static int sl_ts_before(const struct timespec* a, const struct timespec* b) { return a->tv_sec < b->tv_sec || (a->tv_sec == b->tv_sec && a->tv_nsec < b->tv_nsec); }
// The lock let go (unlock), c waited for until a wake after gen0 (read under the lock), until or SL_COND_MAX_MS; the lock taken again (lock). The condition's
// mutex is tried, not waited for in its queue (a waker of any priority holds it for its wake alone)
static void sl_cond_wait(sl_cond* c, uint64_t gen0, const struct timespec* until, void (*unlock)(void), void (*lock)(void)) {
    struct timespec lim, now; clock_gettime(CLOCK_REALTIME, &lim);
    lim.tv_nsec += (long)SL_COND_MAX_MS * 1000000L; while (lim.tv_nsec >= 1000000000L) { lim.tv_sec++; lim.tv_nsec -= 1000000000L; }
    if (until && sl_ts_before(until, &lim)) lim = *until;
    unlock();
    for (int i = 0;; i++) {
        if (atomic_load_explicit(&c->gen, memory_order_acquire) != gen0) { lock(); return; }
        if (!pthread_mutex_trylock(&c->m)) break;
        if (i < 64) { ol_pause(); continue; }
        clock_gettime(CLOCK_REALTIME, &now);
        if (!sl_ts_before(&now, &lim)) { lock(); return; }
        struct timespec ts = {0, 20000}; nanosleep(&ts, NULL);
    }
    while (atomic_load_explicit(&c->gen, memory_order_acquire) == gen0)
        if (pthread_cond_timedwait(&c->cv, &c->m, &lim)) break;
    pthread_mutex_unlock(&c->m);
    lock();
}

// ---------- Large shaders: when they were known (guest-reads; DM_VK_BIG_SHADER_WORDS, live, default 65536 SPIR-V words; 0 = no lines) ----------
// bench-pc-3p's course load (128.66 s, 1067 ms) compiled the pre-rasterization library of vertex shader 023f0b582b7902c3 (~215k words) on the frame path for
// 701.7 ms, "no library of this shader's content in the map", for a draw that may not be skipped: the run's first draw of that translation (the runs that met it
// in a menu first, bench-p-1p at 148.8 s, bench-p-2p at 91.9 s, linked it on the asynchronous threads there and paid nothing at the course). Its translation
// (~160 ms) and library (~700 ms) cannot both end before a draw 200 ms into the frame that first shows it, so only what is known before that frame helps: the
// program's shaders, set seconds earlier (the speculative translation, spec_one), if that translation is the draw's. These lines say whether it was: for each
// translation of that size a draw makes, how long ago the game set the shader, and whether the speculative translation was made, when, and with the same SPIR-V
enum { BIG_SET = 32768, BIG_SPEC = 256 };   // (8192 until run 413: an adventure game sets more shaders than that in 8 minutes)
static struct { _Atomic uint64_t key; uint64_t t, t_code; } g_big_set[BIG_SET];   // t_code (early-translate): when the code area's memory pool was made (cpool_t), 0 not known
static uint64_t cpool_t(uint64_t data);
struct sa_job;
static struct { uint64_t key, hash, t; uint32_t words; struct sa_job* asked; } g_big_spec[BIG_SPEC]; static int g_big_nspec;   // asked: what its translation asked (gen_asked)
static struct sa_job* gen_asked(const struct sa_job* j);
static int gen_check(const struct sa_job* j, const vka_dstate* d, const uint8_t* code, uint32_t ncode, char* why, size_t whyn);
static rc_olock g_big_mu = RC_OLOCK_INIT;   // (sa-lock: sl_lock; the speculative thread's big_spec, the frame path's big_draw)
static int big_words(void) { return VKA_ENV("DM_VK_BIG_SHADER_WORDS", 65536); }
static uint64_t big_hash(const nvn_direct_shader* o) {
    uint64_t h = 1469598103934665603ull; const vka_cs_ref* const ref = vka_words_ref(o->spirv, o->spirv_words); if (ref) return ref->hash;
    for (size_t i = 0; i < o->spirv_words; i++) { h = (h ^ o->spirv[i]) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    return h;
}
static void big_set(uint64_t key, uint64_t data) {
    if (big_words() <= 0) return;
    for (unsigned i = (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 49) & (BIG_SET - 1), k = 0; k < 32; k++, i = (i + 1) & (BIG_SET - 1)) {
        uint64_t none = 0;
        if (atomic_load_explicit(&g_big_set[i].key, memory_order_relaxed) == key) return;
        if (atomic_compare_exchange_strong(&g_big_set[i].key, &none, key)) { g_big_set[i].t_code = cpool_t(data); g_big_set[i].t = now_ns(); return; }
        if (none == key) return;
    }
}
// (first-encounter) when the game first set shader key (big_set's record; 0: not noted)
static uint64_t big_set_t(uint64_t key) {
    for (unsigned i = (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 49) & (BIG_SET - 1), k = 0; k < 32; k++, i = (i + 1) & (BIG_SET - 1)) {
        const uint64_t e = atomic_load_explicit(&g_big_set[i].key, memory_order_acquire);
        if (!e) return 0;
        if (e == key) return g_big_set[i].t;
    }
    return 0;
}
static _Thread_local int t_big_any;   // (EglantinePS5, spec_translate) noted whatever its size: the first translation of a program that stores to no buffer
static void big_spec(uint64_t key, const nvn_direct_shader* o, const struct sa_job* gj) {
    if (big_words() <= 0 || (o->spirv_words < (size_t)big_words() && !t_big_any)) return;
    const uint64_t h = big_hash(o);
    struct sa_job* asked = gj && VKA_ENV("DM_VK_BIG_ASKED", 0) > 0 ? gen_asked(gj) : NULL;   // (up to 64 MiB, for log lines alone)
    sl_lock(&g_big_mu);
    if (g_big_nspec < BIG_SPEC) g_big_spec[g_big_nspec++] = (typeof(g_big_spec[0])){key, h, now_ns(), (uint32_t)o->spirv_words, asked};
    sl_unlock(&g_big_mu);
}
static void gen_ptr_diff(const struct sa_job* j, const vka_dstate* d, char* out, size_t n);
static void big_draw(uint64_t key, int st, const nvn_direct_shader* o, int job, uint64_t ms) {
    if (big_words() <= 0 || o->spirv_words < (size_t)big_words()) return;
    static _Atomic int nl; if (atomic_fetch_add(&nl, 1) >= 64) return;
    const uint64_t now = now_ns(), h = big_hash(o);
    uint64_t tset = 0, tcode = 0, tspec = 0, hspec = 0; uint32_t wspec = 0; const struct sa_job* asked = NULL;
    for (unsigned i = (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 49) & (BIG_SET - 1), k = 0; k < 32; k++, i = (i + 1) & (BIG_SET - 1))
        if (atomic_load_explicit(&g_big_set[i].key, memory_order_relaxed) == key) { tset = g_big_set[i].t; tcode = g_big_set[i].t_code; break; }
    sl_lock(&g_big_mu);
    for (int i = 0; i < g_big_nspec; i++) if (g_big_spec[i].key == key && !(tspec && hspec == h)) { tspec = g_big_spec[i].t; hspec = g_big_spec[i].hash; wspec = g_big_spec[i].words; asked = g_big_spec[i].asked; }
    sl_unlock(&g_big_mu);
    char a[200] = "not noted when the game set it", b[160] = "no speculative translation of it was made";
    // (early-translate) how long the code was in a shader code memory pool before the game set it: what a translation started from the code alone could gain
    if (tset && tcode && tcode <= tset) snprintf(a, sizeof a, "set by the game %.1f s before; code seen %.1f s before (its shader code pool was made %.1f s before the game set it)", (now - tset) / 1e9, (now - tcode) / 1e9, (tset - tcode) / 1e9);
    else if (tset) snprintf(a, sizeof a, "set by the game %.1f s before; code seen: in no shader code pool noted", (now - tset) / 1e9);
    if (tspec) snprintf(b, sizeof b, "its speculative translation was made %.1f s before, %s (%u words)", (now - tspec) / 1e9,
                        hspec == h ? "the SAME SPIR-V" : "another SPIR-V (the draw's state changes it)", wspec);
    // (generic-first) What the speculative translation asked of the state, asked again of this draw's: the first answer that differs
    char c[420] = "";
    if (asked && t_draw) {
        char why[300] = "";
        if (gen_check(asked, t_draw, NULL, 0, why, sizeof why)) snprintf(c, sizeof c, "; this draw's state answers every question of the speculative translation the same");
        else snprintf(c, sizeof c, "; first answer of this draw's state that differs from the speculative translation's: %s", why);
    }
    VLOG("recompiler: large shader %016llx (NVN stage %d, %zu SPIR-V words) translated %s (%llu ms): %s; %s%s", (unsigned long long)key, st, (size_t)o->spirv_words,
         job == 2 ? "speculatively and taken by this draw (DM_VK_SHADER_GENERIC_WORDS)" : job ? "ahead for this draw by a worker" : "by its draw on the frame path", (unsigned long long)ms, a, b, c);
    if (st == 5 && tspec && hspec != h && t_draw)   // (EglantinePS5: every answer about an address each translation without a draw had wrong)
        for (int i = 0, k = 0; i < BIG_SPEC && k < 4; i++) {
            sl_lock(&g_big_mu);
            const int end = i >= g_big_nspec; const struct sa_job* const q = !end && g_big_spec[i].key == key ? g_big_spec[i].asked : NULL; const uint32_t w = q ? g_big_spec[i].words : 0;
            sl_unlock(&g_big_mu);
            if (end) break;
            if (!q) continue;
            char pl[900]; gen_ptr_diff(q, t_draw, pl, sizeof pl);
            VLOG("recompiler: compute shader %016llx, addresses its translation %d without a draw (%u words) had wrong for this dispatch: %s", (unsigned long long)key, ++k, w, pl[0] ? pl : "none");
        }
}

enum { SA_QUEUED, SA_RUNNING, SA_DONE };
enum { SA_LOG_MAX = 256 * 1024, SA_TAB = 512, SA_SEEN = 4096, SA_LIB_MAX_WORDS = 256 * 1024 };   // SA_LIB_MAX_WORDS: SPEC_MAX_WORDS's bound (no library of a larger one)
static const size_t SA_MAX_BYTES = 64u << 20;
typedef struct sa_job {
    struct sa_job* next;               // the workers' queue (oldest first: the order the look-ahead met the draws)
    uint64_t slot, key, data, vin_types, bytes;
    const rc_control* control;
    uint8_t* code; uint32_t ncode, prim_inputs;
    int st, gl_depth, state, refs, ok, taken;   // refs: the table's (or its claimer's) and a worker's while it holds the job (the library queue's while it waits there)
    int listed, inlib, keep, exact;    // in the table; in the library queue; kept past its walk (DM_VK_SHADER_ASYNC); made with a draw's own state (not checked against the draw that takes it)
    uint64_t t_add, t_done;            // when it was made; when its translation ended
    uint64_t t_start, cpu_ns;          // (EglantinePS5, sa-job) when a thread began its translation (SA_RUNNING); the CPU time that thread got for it (set before SA_DONE)
    int tid;                          // the worker translating it (SA_RUNNING): a draw that waits for it raises it meanwhile (vka_boost)
    int libonly, tries;                // (cold-pso2) a library job: no translation, the stage's library in state d (sa_lnote); how often it waited for its translation
    int libgo;                         // (early-translate) an early job's library and marks are to be made (spec_finish): at once for a set's, from its set for a code pool's
    int early, glisted;                // (early-translate) a speculative translation made on the workers from the moment the shader was known (EARLY_SET, EARLY_CODE); in g_gen
    int assume; unsigned asked_ptr, asked_2;   // (EglantinePS5, DM_VK_SPEC_POINTERS) gen_assume: what is taken as an address; how many of those questions there were; of them ones assumption 2 alone answers
    int gen, predicted; uint32_t tq;   // (generic-first) a speculative translation, made without a draw (gen_translate); storage rows taken as bound; the texture questions it asked (GEN_TQ_*)
    int wanted, gkept;                 // (EglantinePS5, spec-keep) an early job a draw ahead needs (first in its queue); a copy of this translation was put into the small ones' table
    struct lp_asked* lp;               // (EglantinePS5, resort-ahead) a speculative pixel shader's texture size queries (gen_run)
    void* zip; size_t zip_n; const struct sa_job* from;   // (spec-keep) the small ones' table's: its SPIR-V and code area packed (o.spirv, code: none); an opened copy's entry there (compared only)
    int zspk; uint64_t chash[2];       // (first-view, DM_VK_SPEC_PACK) packed with nvn_spirv_pack.h, without the code area: its hash
    int gsmall; uint64_t gbytes, tset; // (first-encounter) kept in the small ones' table (DM_VK_SHADER_GENERIC_SMALL), its bytes there, when the game set the shader
    vka_ahead_rt rt;                   // the draw's targets as the look-ahead found them (vka_sa_set_rt)
    nvn_direct_shader o;
    uint8_t* log; size_t log_n, log_cap; int log_over;
    vka_dstate d;                      // the draw's state as the look-ahead found it (last: gsm_pack's and gsm_open's jobs are allocated without it)
} sa_job;
static rc_olock g_sa_mu = RC_OLOCK_INIT;   // (EglantinePS5, claim-cost: its waiter raises its holder; sa-lock: each holder in turn, sl_lock)
static sl_cond g_sa_cv = SL_COND_INIT, g_sa_done_cv = SL_COND_INIT;   // (sa-lock: the workers wait on the first, the draws on the second)
static sa_job* g_sa_tab[SA_TAB]; static int g_sa_ntab;   // the jobs a draw may take (under g_sa_mu)
static _Atomic int g_sa_live;                           // g_sa_ntab, read without the lock
// (sa-lock) The slots of the job table and of the kept speculative translations (g_gen, g_gsm below), read without the lock by a draw that looks for its stage
// (sa_maybe): g_sa_ver is odd while one of the tables changes (under g_sa_mu), so a reader that read it even and the same before and after its look knows the
// answer; one that finds nothing takes no lock
static _Atomic uint64_t g_sa_tab_slot[SA_TAB];
static _Atomic uint64_t g_sa_ver;
static inline void sa_ver_begin(void) { atomic_store_explicit(&g_sa_ver, atomic_load_explicit(&g_sa_ver, memory_order_relaxed) + 1, memory_order_relaxed); atomic_thread_fence(memory_order_release); }
static inline void sa_ver_end(void) { atomic_store_explicit(&g_sa_ver, atomic_load_explicit(&g_sa_ver, memory_order_relaxed) + 1, memory_order_release); }
static sa_job *g_sa_head, *g_sa_tail;                   // the jobs not started (under g_sa_mu)
static sa_job *g_sa_lhead, *g_sa_ltail;                 // translated jobs whose stage library is still to make (DM_VK_SHADER_AHEAD_LIB_LATE; under g_sa_mu)
// EglantinePS5 (DM_VK_OPT_YIELD_MS, vka_pso.c opt_main): translations or stage libraries wait for a worker (a hint, read without the lock)
int vka_sa_waiting(void) { return __atomic_load_n(&g_sa_head, __ATOMIC_RELAXED) || __atomic_load_n(&g_sa_lhead, __ATOMIC_RELAXED); }
static int g_sa_nkeep;                                  // jobs of the table kept past their walk (under g_sa_mu)
static int g_sa_trunc;                                  // the walk's last look-ahead stopped for want of room (the replay thread's)
static size_t g_sa_bytes; static int g_sa_up, g_sa_sp_up;
// Counters, cumulative: [0] jobs made, [1] taken done, [2] taken while translating (waited for), [3] ns waited, [4] dropped not started (the frame path took
// them), [5] not the draw's, [6] handed to rc_new, [7] not taken (dropped at the walk's end, or handed and not made), [8] not translated, [9] look-aheads,
// [10] their ns, [11] draws they walked, [12] libraries / compute pipelines made for the caches, [13] checked the same, [14] checked different,
// [15] look-aheads made again in a walk, [16] the workers' translations, [17] their ns, [18] the reads they made, [19] the ns inside them, [20] the ns of the
// libraries, [21] libraries left to the draw, [22] the ns the draws checked their jobs, [23] stages the frame path translated with no job (its walk's first, or
// past the look-ahead), [24] the programs resolved with a stage to translate there, [25] their ns, [26] the CPU ns of the thread meanwhile, [27] draws skipped
// (DM_VK_SHADER_ASYNC), [28] jobs made for them, [29] the programs resolved from jobs alone (their shaders made: rc_make), [30] their ns, [31] the CPU ns
enum { SA_C_MADE, SA_C_READY, SA_C_WAITED, SA_C_WAIT_NS, SA_C_TAKEN_OVER, SA_C_MISMATCH, SA_C_USED, SA_C_UNUSED, SA_C_FAILED, SA_C_SCANS, SA_C_SCAN_NS,
       SA_C_SCAN_DRAWS, SA_C_LIB, SA_C_CHECK_OK, SA_C_CHECK_BAD, SA_C_AGAIN, SA_C_TR_N, SA_C_TR_NS, SA_C_CB_N, SA_C_CB_NS, SA_C_LIB_NS, SA_C_LIB_SKIP, SA_C_VALID_NS,
       SA_C_NOJOB, SA_C_FRAME_N, SA_C_FRAME_NS, SA_C_FRAME_CPU_NS, SA_C_ASYNC_SKIP, SA_C_ASYNC_JOBS, SA_C_TAKE_N, SA_C_TAKE_NS, SA_C_TAKE_CPU_NS,
       SA_C_LJOB, SA_C_LJOB_MADE, SA_C_LJOB_NOSH, SA_C_LJOB_FULL,   // (cold-pso2) library jobs made, made into a library, never had a translation, not made for want of room
       SA_C_GEN_KEPT, SA_C_GEN_TAKEN, SA_C_GEN_NOT, SA_C_GEN_LIB,
       // (EglantinePS5, measurement: vka_sa_resolve_note) resolve's whole time on the replay thread and on the DM_VK_PAR workers, its claims' time, the programs it
       // resolved outside the counted parts (no stage to translate, no job taken: a mesh program's pixel shader, a program the look-ahead leaves) and their time
       SA_C_R_MAIN_NS, SA_C_R_WORK_NS, SA_C_R_CLAIM_NS, SA_C_R_UNT_N, SA_C_R_UNT_NS,
       // (DM_VK_SHADER_AHEAD_PAR: vka_sa_par) programs whose stages were made together, the jobs made for them, the ones the draw's thread translated itself and their
       // time, the ones it waited for and their time, the ones taken
       SA_C_PAR_PROGS, SA_C_PAR_JOBS, SA_C_PAR_SELF, SA_C_PAR_SELF_NS, SA_C_PAR_WAITED, SA_C_PAR_WAIT_NS, SA_C_PAR_TAKEN,
       // (EglantinePS5, claim-cost: vka_sa_claim) the claims' time by part: the program's stages (keys, control sections), the made checks, the speculative
       // translations looked up, the job table (sa_detach without its waits for running jobs), the jobs let go (not the draw's); the claims that met a stage
       // not made, their wall and CPU time from there; the claims over SA_SLOW_NS
       SA_C_CL_STAGES_NS, SA_C_CL_MADE_NS, SA_C_CL_GEN_NS, SA_C_CL_TAB_NS, SA_C_CL_DROP_NS, SA_C_CL_N, SA_C_CL_WALL_NS, SA_C_CL_CPU_NS, SA_C_CL_SLOW,
       // (claim-cost: vka_sa_resolve_note) resolve on the replay thread by part: its claims, look-aheads, stages made together, vka_prog_shaders (with those), releases
       SA_C_R_MCLAIM_NS, SA_C_R_LOOK_NS, SA_C_R_PAR_NS, SA_C_R_SH_NS, SA_C_R_REL_NS,
       // (sa-job: sa_wait_run) the workers' translations' CPU ns and their ns in the queue before a worker began them; waits for a running job given up to the
       // frame path (DM_VK_SHADER_AHEAD_STEAL) and their ns
       SA_C_TR_CPU_NS, SA_C_TR_QUEUE_NS, SA_C_STEAL, SA_C_STEAL_NS, SA_C_N };   // (generic-first) speculative translations kept for their draws, taken by one, not the draw's, their libraries made in a draw's state
static _Atomic uint64_t g_sa_tr_max;   // the longest translation of a worker since the last hitch line, ns
static _Atomic uint64_t g_sa_c[SA_C_N];
static void sa_count(int k, uint64_t n) { atomic_fetch_add_explicit(&g_sa_c[k], n, memory_order_relaxed); }

int vka_sa_on(void) { return VKA_ENV("DM_VK_SHADER_AHEAD", 1) > 0; }   // (default 1 since pgo-use139: a cold 1P race translated 1448 ms on the frame path, 2410 without; CHECK: 0 differ)
// EglantinePS5 (DM_VK_SHADER_AHEAD_SPARE, read once; default 2 on the PS5, 0 elsewhere; at most 4): workers more, named vk-shaspare, which the PS5 port places on
// the core kept for the split GPU thread's back alone (headless/performance.cpp; the direct renderer starts no back, so it is idle). The workers above share
// CPUs 5, 7 and 12 with every secondary thread, the replay among them, at the lowest priority (767): in a frame that needs them most they got the least CPU
// (bench-cp-1p at 168.0 s: 80 translations in 512 ms, libraries 1230 ms, 7 libraries left to their draws, one of them compiled on the frame path for 167 ms; at
// 171.1 s 14 jobs waited for, 218 ms, and 5 translated by the draws, never started). They take the same jobs in the same order (translations, then libraries)
static int sa_spare(void) {
#if defined(__PROSPERO__)
    enum { SPARE_DEFAULT = 2 };
#else
    enum { SPARE_DEFAULT = 0 };
#endif
    static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_SHADER_AHEAD_SPARE", SPARE_DEFAULT); if (v < 0) v = 0; if (v > 4) v = 4; } return v;
}
static int sa_max(void) { const int v = VKA_ENV("DM_VK_SHADER_AHEAD_MAX", 256); return v < 1 ? 1 : v > SA_TAB ? SA_TAB : v; }
static int sa_async(void) { return VKA_ENV("DM_VK_SHADER_ASYNC", 0) > 0; }
// (early-translate; DM_VK_SHADER_ASYNC_BIG_KB=N, live, default 0 = off; the last resort for the large shaders alone) DM_VK_SHADER_ASYNC only for a draw whose
// program has a stage still to translate with N KiB of code or more (40: a racing game's 21 largest vertex and pixel shaders): that draw is skipped while the
// workers translate its stages (a ~217k-word vertex shader: 120-170 ms, 7-10 frames) instead of waiting for them in its frame. What is lost: the objects such a
// shader draws are missing for those frames more. They are missing already for the frames its pipeline takes afterwards (asynchronous pipelines: such a
// draw is skipped until its pipeline is made, also one that may not be skipped when its vertex shader is large, DM_VK_ASYNC_BIG_WORDS; ~0.7 s for these
// shaders), so the same objects appear ~0.15 s later than they do now. DM_VK_SHADER_ASYNC_MS (live, default 2000): a draw is not skipped for a job older than
// that (it waits for it or translates, as without the switch); both switches' bound.
static int sa_async_big(void) { return VKA_ENV("DM_VK_SHADER_ASYNC_BIG_KB", 0); }
static uint64_t sa_async_ns(void) { const int v = VKA_ENV("DM_VK_SHADER_ASYNC_MS", 2000); return (uint64_t)(v < 0 ? 0 : v) * 1000000ull; }

static int g_sa_nlj;   // library jobs queued (under g_sa_mu)
// (EglantinePS5, claim-cost) A job's memory (its SPIR-V, code area, log: up to megabytes) is given back after g_sa_mu, not under it: a worker at the lowest
// priority freeing a large translation with the lock held (the heap's own locks, pages given back) kept the draws' claims from it meanwhile. sa_free leaves the
// job on this thread's list, sa_unlock frees it
static _Thread_local sa_job* t_sa_dead;
static void sa_free(sa_job* j) {   // (caller holds g_sa_mu) its bytes out of the count now, its memory at the caller's sa_unlock
    g_sa_bytes -= j->bytes; if (j->libonly) g_sa_nlj--;
    j->next = t_sa_dead; t_sa_dead = j;
}
static void sa_free_now(sa_job* j) {
    if (j->ok) vka_shader_translated_free(&j->o);
    free(j->code); free(j->log); free(j->zip); free(j->lp); free(j);
}
// ---------- Jobs' memory given back off the frame path (EglantinePS5, first-encounter; DM_VK_SHADER_AHEAD_REAP, live, default 1; 0 = as before) ----------
// The cold 2P race start (bench-bc1-2p / bc2-2p / ws1-2p / dp1-2p, pgo-use196, 90.9-92.0 s: the split screen's first frames) spent 10-53 ms a frame on the replay
// thread in "jobs given back" (vka_sa_release after resolve, the hitch line's "resolve on the replay thread by part"): 52.7 ms in bc1's frame 4132 (94 ms, its
// "translate" 59.3), 46.0 + 20.1 + 21.0 ms in bc2's, 17.3 in dp1's, 10.3 in ws1's, against 0.0-0.2 everywhere else. vka_sa_release only drops references; the
// time is sa_free_dead's free() of the jobs it took: SPIR-V, code areas, logs, up to a megabyte each, which on the console go to the heap's shared spaces
// (headless/heap_arenas.inc: 256 KiB and more is never a thread arena's), whose locks the workers translating at the lowest priority (58 MiB of requests for a
// large translation, scratch_arena.cpp) hold while preempted in exactly those frames. The frame path no longer frees a job: the jobs a thread that resolves the
// draws' programs (vka_sa_claim: the replay thread, the DM_VK_PAR workers) lets go of go to a stack (lock-free) that a thread of their own (vk-shafree) frees; every
// other thread frees its own as before. The same memory, given back a little later; while the emulator stops (vka_stopping) or when the thread cannot be started,
// freed at once as before. Counted on the hitch report's small speculative translations' line
static sa_job* _Atomic g_sa_reap;        // jobs handed over, linked through next (a stack)
static _Atomic int g_sa_reap_up;          // vk-shafree: 0 not started (or gone with the game), 1 running, -1 could not be started
// (sa-lock) vk-shafree's wake is an sl_cond: a hand-over only tries its mutex (vk-shafree at the lowest priority holds it between its look and its wait), never
// waits for it; vk-shafree's wait is bounded (SL_COND_MAX_MS) for the wake it may miss
static sl_cond g_sa_reap_cv = SL_COND_INIT;
static _Thread_local int t_sa_frame;      // this thread resolves the draws' programs (set by vka_sa_claim): it hands its jobs to vk-shafree
static _Atomic uint64_t g_sa_reap_c[3];   // jobs handed over, the ns the handing took, jobs vk-shafree freed
static void sa_reap_wake(void) { sl_cond_wake(&g_sa_reap_cv, 1); }
static void sa_reap_nop(void) {}
static void sa_reap_drain(void) {
    sa_job* j = atomic_exchange_explicit(&g_sa_reap, NULL, memory_order_acquire);
    uint64_t n = 0;
    while (j) { sa_job* next = j->next; sa_free_now(j); j = next; n++; }
    if (n) atomic_fetch_add_explicit(&g_sa_reap_c[2], n, memory_order_relaxed);
}
static void gsm_clear(void);   // (below: the small speculative translations' table emptied when the game stops)
static void* sa_reap_main(void* a) {
    // (the lowest priority, as the workers: on the shared CPUs it takes none from the replay; a free it is late with only holds memory a little longer)
    (void)a; pthread_setname_np(pthread_self(), "vk-shafree"); setpriority(PRIO_PROCESS, 0, 10);
    for (;;) {
        const uint64_t gen0 = atomic_load_explicit(&g_sa_reap_cv.gen, memory_order_acquire);   // (before the look: a hand-over after it moves it)
        if (!atomic_load_explicit(&g_sa_reap, memory_order_acquire) && !vka_leaving()) sl_cond_wait(&g_sa_reap_cv, gen0, NULL, sa_reap_nop, sa_reap_nop);
        sa_reap_drain();
        if (vka_leaving()) break;
    }
    // (the game stops: every thread that adds to the small ones' table has stopped (vka_stopping), the teardown, vka_rc_destroy, frees the control sections they
    // point to after this thread left; they go now, with the shader context still there)
    atomic_store(&g_sa_reap_up, 0);   // (first: gsm_keep adds nothing once it reads 0 under g_sa_mu)
    gsm_clear();
    sa_reap_drain();   // (one handed over meanwhile)
    return NULL;
}
// vk-shafree started if need be: 1 = it runs
static int sa_reap_start(void) {
    if (!atomic_load(&g_sa_reap_up)) {
        static pthread_mutex_t smu = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&smu);
        if (!atomic_load(&g_sa_reap_up) && !vka_stopping() && !vka_leaving()) atomic_store(&g_sa_reap_up, vka_thread(sa_reap_main, NULL, sa_reap_wake) ? -1 : 1);
        pthread_mutex_unlock(&smu);
    }
    return atomic_load(&g_sa_reap_up) > 0;
}
// The jobs of t_sa_dead handed to vk-shafree: 1 = handed over (t_sa_dead empty), 0 = the caller frees them
static int sa_reap_hand(void) {
    if (!t_sa_frame || VKA_ENV("DM_VK_SHADER_AHEAD_REAP", 1) <= 0 || vka_stopping() || vka_leaving()) return 0;
    if (!sa_reap_start()) return 0;
    const uint64_t t0 = now_ns();
    sa_job* first = t_sa_dead; sa_job* last = first; uint64_t n = 1;
    while (last->next) { last = last->next; n++; }
    t_sa_dead = NULL;
    sa_job* old = atomic_load_explicit(&g_sa_reap, memory_order_relaxed);
    do last->next = old; while (!atomic_compare_exchange_weak_explicit(&g_sa_reap, &old, first, memory_order_release, memory_order_relaxed));
    if (!old) sl_cond_wake(&g_sa_reap_cv, 0);   // (else woken by the one that put the first; sa-lock: its mutex tried, not waited for)
    atomic_fetch_add_explicit(&g_sa_reap_c[0], n, memory_order_relaxed); atomic_fetch_add_explicit(&g_sa_reap_c[1], now_ns() - t0, memory_order_relaxed);
    return 1;
}
static void sa_free_dead(void) {
    if (sa_reap_hand()) return;
    while (t_sa_dead) {
        sa_job* j = t_sa_dead; t_sa_dead = j->next;
        sa_free_now(j);
    }
}
// (sa-lock) Workers to start once this thread lets go of g_sa_mu (sa_start_locked: a thread is not made under the lock): the general ones, the spare core's, the early-only ones
static _Thread_local unsigned char t_sa_start[5]; static _Thread_local int t_sa_starts;   // ([3], [4]: vk-specbig and its second thread, nvn_recompile.c)
static void* big_main(void* arg); static void big_wake(void); static void* big2_main(void* arg); static void big2_wake(void);
static void* sa_main(void* arg);
static void sa_wake(void);
static void sa_start_now(void) {
    t_sa_starts = 0;
    for (int k = 0; k < 3; k++) for (; t_sa_start[k]; t_sa_start[k]--) vka_thread(sa_main, k == 0 ? NULL : k == 1 ? (void*)1 : (void*)2, sa_wake);
    for (int k = 3; k < 5; k++) for (; t_sa_start[k]; t_sa_start[k]--) vka_thread(k == 3 ? big_main : big2_main, NULL, k == 3 ? big_wake : big2_wake);
}
static inline void sa_lock(void) { sl_lock(&g_sa_mu); }
static inline void sa_unlock(void) { sl_unlock(&g_sa_mu); if (t_sa_dead) sa_free_dead(); if (t_sa_starts) sa_start_now(); }
// A condition wait on g_sa_mu (released meanwhile: this thread's jobs to free are freed then). sa-lock: on the condition's own mutex (sl_cond_wait), the lock
// taken again with sl_lock
static void sa_cond_wait(sl_cond* cv, const struct timespec* until) {
    const uint64_t gen0 = atomic_load_explicit(&cv->gen, memory_order_relaxed);   // (under g_sa_mu: a wake after the caller's look moves it)
    sl_cond_wait(cv, gen0, until, sa_unlock, sa_lock);
}
static void sa_unref_locked(sa_job* j) { if (!--j->refs) sa_free(j); }
static void sa_unref(sa_job* j) { sa_lock(); sa_unref_locked(j); sa_unlock(); }

// ---------- A running job waited for (EglantinePS5, sa-job) ----------
// bench-ps1-2p (cold 2P, pgo-use171) at 89.9 s: a frame of 346.7 ms, 234.6 ms of it in 5 waits of the draw's thread for running jobs (the waited-for workers
// raised, DM_VK_BOOST: 5 / 0), while the waiting thread got 4.2 ms of CPU; a worker's translation took 246.0 ms wall, and no translation of 65536 SPIR-V words
// or more (EDEN_RC_BIG_WORDS' line) ended in that frame: the waited-for stage was a smaller one, ~0.6 us of CPU a byte of code (17.8 ms for 28 KiB, 23.9 for
// 36 KiB). What the code shows: a job is one stage (sa_add), marked SA_DONE the moment its translation ends, before its library (DM_VK_SHADER_AHEAD_LIB_LATE
// queues that behind the translations), so the draw neither waits for a library nor for other stages; what is left is the translation itself running far
// below its CPU time on a worker at the lowest priority (CPUs shared with every secondary thread; the game's CPU video decoder started 2 s before with 16
// threads), the raise notwithstanding. A draw's own translation of the same stage runs on the replay thread at its priority (the frame path's 12 programs:
// 19.0 ms with 17.5 ms of CPU in that frame).
// DM_VK_SHADER_AHEAD_STEAL (live, default 1; 0 = wait to the end as before): a draw waits for a running job at most max(DM_VK_SHADER_AHEAD_STEAL_MIN_MS
//   (default 4), DM_VK_SHADER_AHEAD_STEAL_PCT (default 150) % of the stage's expected CPU time) from the moment it met the job (its worker raised meanwhile);
//   a job still running then is let go, as DM_VK_SHADER_AHEAD_WAIT_MS lets it go: the frame path translates the stage with the draw's own state (rc_new), the
//   worker's result is dropped when it ends (no library: the job is no longer listed). Expected CPU time: the workers' CPU time a byte of code (the thread's
//   CPU clock, so a starved worker does not raise it), learned from their translations of 1 KiB of code or more, times the stage's code size, + 0.5 ms. A
//   waiting draw then costs at most that bound plus its own translation (~2.5 times the stage's CPU time) instead of whatever the worker's share of its CPUs
//   comes to. DM_VK_SHADER_AHEAD_WAIT_MS (a fixed bound, default 0 = none) still applies when it is the shorter one
// The jobs' times for the hitch report (vka_sa_line2): each translation's time in the queue, wall and CPU time; the longest of them and the longest wait for
// a running job since the last hitch line, with what the job had done when the draw met it and how long after its end the draw woke
// (EglantinePS5, translate-cold) The CPU time a byte costs grows with the stage's size: the cold 2P runs' workers took ~0.12-0.24 us a byte for 9-13 KiB of
// code, 0.55 for 23-46 KiB, 0.9 for the 146 KiB vertex shaders (215k SPIR-V words, 113-154 ms). The rate learned from the common small stages made the expected
// time of a large one far too short: bench-sx5-2p at 77.5 s waited 51.9 ms for 7303d6aa2c36a66a (148 KiB, "expected 34.5 ms of CPU"), let it go 10 ms before
// its worker ended and translated it again on the frame path (121 ms): a 191 ms frame. DM_VK_SHADER_AHEAD_STEAL_SIZE_KB=K (live, default 64; 0 = a byte
// costs the same whatever the size, as before): the rate is learned and applied per byte weighted by 1 + the stage's code size / K KiB (2.3 at 146 KiB with
// the default), so the bound of such a wait is ~1.5 times what the stage takes
static uint64_t sa_size_x1024(uint32_t ncode) {   // the weight, x1024
    const int kb = VKA_ENV("DM_VK_SHADER_AHEAD_STEAL_SIZE_KB", 64);
    return kb > 0 ? 1024u + (uint64_t)ncode / (uint64_t)kb : 1024u;
}
static _Atomic uint64_t g_sa_rate = 700u * 16u;   // the workers' CPU ns a weighted byte of code, x16 (EWMA, 1/8)
static void sa_rate_note(uint64_t cpu_ns, uint32_t ncode) {
    if (ncode < 1024 || !cpu_ns) return;
    const uint64_t r = cpu_ns * 16u * 1024u / ((uint64_t)ncode * sa_size_x1024(ncode)), o = atomic_load_explicit(&g_sa_rate, memory_order_relaxed);
    atomic_store_explicit(&g_sa_rate, o + (r > o ? (r - o) / 8 : 0) - (r < o ? (o - r) / 8 : 0), memory_order_relaxed);   // (two workers at once: one of the two)
}
static uint64_t sa_est_ns(uint32_t ncode) { return atomic_load_explicit(&g_sa_rate, memory_order_relaxed) * ncode / 16u * sa_size_x1024(ncode) / 1024u + 500000ull; }
static struct { uint64_t wall, cpu, queue, key; uint32_t ncode, words; int st; } g_sa_jw;   // the longest worker translation since the last hitch line (under g_sa_mu)
static struct { uint64_t wait, key, queue, ran, wall, cpu, lag, est; uint32_t ncode, words; int st, done, stolen, tok; } g_sa_ww;   // the longest wait (under g_sa_mu)
// (caller holds g_sa_mu) A translation that ended on thread `who` (1 a worker): its times counted, the longest kept
static void sa_ran_locked(const sa_job* j, uint64_t wall, int who) {
    sa_rate_note(j->cpu_ns, j->ncode);
    if (!who) return;
    sa_count(SA_C_TR_CPU_NS, j->cpu_ns); sa_count(SA_C_TR_QUEUE_NS, j->t_start > j->t_add ? j->t_start - j->t_add : 0);
    if (wall <= g_sa_jw.wall) return;
    g_sa_jw.wall = wall; g_sa_jw.cpu = j->cpu_ns; g_sa_jw.queue = j->t_start > j->t_add ? j->t_start - j->t_add : 0; g_sa_jw.key = j->key;
    g_sa_jw.ncode = j->ncode; g_sa_jw.words = j->ok ? (uint32_t)j->o.spirv_words : 0; g_sa_jw.st = j->st;
}
// (caller holds g_sa_mu, released meanwhile) Running job j waited for, its worker raised meanwhile; *gave_up: let go by DM_VK_SHADER_AHEAD_STEAL or _WAIT_MS
// (j->state is not SA_DONE then). The ns waited; *tok_out: vka_boost's answer (for vka_wait_note)
static uint64_t sa_wait_run(sa_job* j, int* tok_out, int* gave_up) {
    const uint64_t t0 = now_ns(), est = sa_est_ns(j->ncode);
    const int limit = VKA_ENV("DM_VK_SHADER_AHEAD_WAIT_MS", 0);
    uint64_t bound = limit > 0 ? (uint64_t)limit * 1000000ull : 0;
    if (VKA_ENV("DM_VK_SHADER_AHEAD_STEAL", 1) > 0) {
        const int mn = VKA_ENV("DM_VK_SHADER_AHEAD_STEAL_MIN_MS", 4), pct = VKA_ENV("DM_VK_SHADER_AHEAD_STEAL_PCT", 150);
        uint64_t b = est * (uint64_t)(pct > 0 ? pct : 1) / 100u; if (b < (uint64_t)(mn > 0 ? mn : 0) * 1000000ull) b = (uint64_t)mn * 1000000ull;
        if (!bound || b < bound) bound = b;
    }
    const uint64_t ran = t0 > j->t_start && j->t_start ? t0 - j->t_start : 0;
    int noted = 0;
    const int wtid = j->tid, tok = vka_boost(wtid);
    while (j->state != SA_DONE) {
        const uint64_t w = now_ns() - t0;
        if (bound && w >= bound) break;
        uint64_t step = 1000000000ull; if (bound && bound - w < step) step = bound - w;
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += (time_t)(step / 1000000000ull); ts.tv_nsec += (long)(step % 1000000000ull); if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        sa_cond_wait(&g_sa_done_cv, &ts);
        const uint64_t w2 = now_ns() - t0;
        if (j->state != SA_DONE && w2 >= 1000000000ull && !noted) { noted = 1; VRED("shaders ahead: a draw waits for the translation of %016llx (NVN stage %d) for %.1f s", (unsigned long long)j->key, j->st, w2 / 1e9); }
    }
    vka_unboost(wtid, tok);
    const uint64_t t1 = now_ns(), waited = t1 - t0;
    *tok_out = tok; *gave_up = j->state != SA_DONE;
    if (*gave_up) { sa_count(SA_C_STEAL, 1); sa_count(SA_C_STEAL_NS, waited); }
    if (waited > g_sa_ww.wait) {
        g_sa_ww.wait = waited; g_sa_ww.key = j->key; g_sa_ww.queue = j->t_start > j->t_add ? j->t_start - j->t_add : 0; g_sa_ww.ran = ran; g_sa_ww.est = est;
        g_sa_ww.done = !*gave_up; g_sa_ww.stolen = *gave_up; g_sa_ww.tok = tok;
        g_sa_ww.wall = !j->t_start ? 0 : !*gave_up && j->t_done > j->t_start ? j->t_done - j->t_start : t1 - j->t_start; g_sa_ww.cpu = !*gave_up ? j->cpu_ns : 0;
        g_sa_ww.lag = !*gave_up && t1 > j->t_done ? t1 - j->t_done : 0;
        g_sa_ww.ncode = j->ncode; g_sa_ww.words = !*gave_up && j->ok ? (uint32_t)j->o.spirv_words : 0; g_sa_ww.st = j->st;
    }
    return waited;
}
static void sa_unlist(int k) {   // (caller holds g_sa_mu)
    g_sa_tab[k]->listed = 0; if (g_sa_tab[k]->keep) g_sa_nkeep--;
    sa_ver_begin();
    g_sa_tab[k] = g_sa_tab[--g_sa_ntab]; atomic_store_explicit(&g_sa_tab_slot[k], g_sa_tab[k]->slot, memory_order_relaxed);
    atomic_store_explicit(&g_sa_live, g_sa_ntab, memory_order_relaxed);
    sa_ver_end();
}
static void sa_unqueue(sa_job** head, sa_job** tail, sa_job* j) {
    for (sa_job **q = head, *prev = NULL; *q; prev = *q, q = &(*q)->next)
        if (*q == j) { *q = j->next; if (*tail == j) *tail = prev; j->next = NULL; return; }
}
// (EglantinePS5, spec-keep; DM_VK_SPEC_YIELD, live, default 0; 1: an adventure game's) (caller holds g_sa_mu) j at the library queue's end, but before the speculative libraries of large
// shaders the game only set (early jobs): a draw of the walk needs this one. Run 413c, the village: 100 of those, ~250 ms each, stood in one queue with the draws' own
static int spec_yield(void) { return VKA_ENV("DM_VK_SPEC_YIELD", 0) > 0; }
#include "nvn_recompile_speclibs.inc"   // (EglantinePS5, DM_VK_SPEC_LIBS_STALL)
static void sa_lib_push(sa_job* j) { sa_job *prev = g_sa_ltail, *at = NULL;
    if (spec_yield() || sa_spec_most() > 0) for (sa_job *q = g_sa_lhead, *p = NULL; q; p = q, q = q->next) if (q->early) { prev = p; at = q; break; }
    j->next = at;
    if (prev) prev->next = j; else g_sa_lhead = j;
    if (!at) g_sa_ltail = j;
}
static void sa_dequeue(sa_job* j) { sa_unqueue(&g_sa_head, &g_sa_tail, j); }   // (caller holds g_sa_mu) j out of the workers' queue
// (caller holds g_sa_mu and a reference of its own) j out of the library queue, with the queue's reference: its draw took it or its walk ended
static void sa_unlib(sa_job* j) {
    if (!j->inlib) return;
    sa_unqueue(&g_sa_lhead, &g_sa_ltail, j); j->inlib = 0; sa_count(SA_C_LIB_SKIP, 1); sa_unref_locked(j);
}

// ---------- The reads a translation makes, logged ----------
typedef struct { uint8_t kind, ok, pad[2]; uint32_t a, b, c; uint64_t addr; } sa_ent;   // 0 a constant buffer word (bank a, offset b: c); 1 memory (addr, a bytes: ok, the bytes after); 2 texture (handle a: ok, target b, format c)
static void sa_log(sa_job* j, const sa_ent* e, const void* bytes, size_t n) {
    const size_t need = sizeof *e + ((n + 7) & ~(size_t)7);
    if (j->log_over) return;
    if (j->log_n + need > SA_LOG_MAX) { j->log_over = 1; return; }
    if (j->log_n + need > j->log_cap) {
        size_t c = j->log_cap ? 2 * j->log_cap : 4096; while (c < j->log_n + need) c *= 2;
        uint8_t* l = realloc(j->log, c); if (!l) { j->log_over = 1; return; }
        j->log = l; j->log_cap = c;
    }
    memcpy(j->log + j->log_n, e, sizeof *e);
    if (n) memcpy(j->log + j->log_n + sizeof *e, bytes, n);
    j->log_n += need;
}
enum { SA_SEEN_Q = 64 };
#include "nvn_recompile_asks.inc"   // (EglantinePS5, DM_VK_SHADER_AHEAD_ASKS)
static uint32_t sa_cbuf(void* ctx, uint32_t bank, uint32_t off) {
    sa_ctx* c = ctx; uint32_t av; if (sa_ask_cbuf(&c->ask, bank, off, &av)) return av;   const uint64_t t0 = bank != 1 ? now_ns() : 0; const uint32_t v = rc_cbuf(c->x, bank, off);
    if (bank != 1) { c->ns += now_ns() - t0; c->n++; }
    if (bank != 1) { const sa_ent e = {0, 1, {0, 0}, bank, off, v, 0}; sa_log(c->j, &e, NULL, 0); }   // (c1: the code area's, compared whole)
    return v;
}
static int sa_read(void* ctx, uint64_t addr, void* out, size_t n) {
    sa_ctx* c = ctx; int ar; if (sa_ask_read(&c->ask, addr, out, n, &ar)) return ar;   const uint64_t t0 = now_ns(); const int r = rc_read(NULL, addr, out, n);
    c->ns += now_ns() - t0; c->n++;
    vka_prio_poll();   // (a draw waiting for this translation may have raised this thread: vka_boost)
    if (n > SA_LOG_MAX) c->j->log_over = 1;
    else { const sa_ent e = {1, (uint8_t)(r != 0), {0, 0}, (uint32_t)n, 0, 0, addr}; sa_log(c->j, &e, out, r ? n : 0); }
    return r;
}
static int sa_texture(void* ctx, uint32_t handle, uint32_t* target, int32_t* format) {
    sa_ctx* c = ctx; const uint64_t t0 = now_ns(); const int r = rc_texture(NULL, handle, target, format);
    c->ns += now_ns() - t0; c->n++;
    const sa_ent e = {2, (uint8_t)(r != 0), {0, 0}, handle, r ? *target : 0, r ? (uint32_t)*format : 0, 0}; sa_log(c->j, &e, NULL, 0);
    return r;
}
// The job's stage translated with its draw's state, as rc_translate translates it for a draw (data != 0, no mesh emulation): keep the two the same
static void sa_translate(sa_job* j) {
    const int st = j->st;
    rc_ctx* x = calloc(1, sizeof *x);
    if (!x) { snprintf(j->o.error, sizeof j->o.error, "out of memory"); return; }
    x->d = &j->d; x->st = st; x->control = j->control; x->code = j->code; x->ncode = j->ncode;
    sa_ctx c = {x, j, 0, 0};
    nvn_direct_shader_source src = {.nvn_stage = (uint32_t)st, .control = j->control->bytes, .code = j->code, .code_size = j->ncode, .code_address = nvn_direct_guest_of(j->data),
                                    .first_binding = rc_first_binding(rc_vks(st)), .convert_depth = j->gl_depth, .per_primitive_inputs = st == 1 ? j->prim_inputs : 0,
                                    .input_topology = st == 2 && j->prim_inputs ? j->prim_inputs - 1 : 0, .context = &c,
                                    .read_cbuf = sa_cbuf, .read_memory = sa_read, .texture_info = sa_texture, .assume_pointer = sa_asks_on() ? sa_pointer : NULL};
    j->vin_types = 0;
    if (st == 0) {
        j->vin_types = j->d.vin_types;
        for (int loc = 0; loc < 32; loc++) src.vertex_input_types[loc] = (j->d.vin_types >> (2 * loc)) & 3;
    }
    t_gr_who = 1;   // (guest-reads: this thread's reads count as a worker's)
    j->ok = vka_shader_translate(&src, &j->o);
    sa_count(SA_C_CB_N, c.n); sa_count(SA_C_CB_NS, c.ns);
    free(x);
}
// The stage library (vertex, pixel) or compute pipeline of the job's translation for the caches only, as rc_ahead_make makes a speculative one, here with
// rc_make's flags (no per-primitive ones: such programs are not taken ahead)
static int sa_lib_wanted(const sa_job* j) { return j->ok && (j->st == 0 || j->st == 1 || j->st == 5) && j->o.spirv_words <= SA_LIB_MAX_WORDS; }
// (cold-pso2) j's translation's library in state d, rt (another draw's than j's own: a library job's, sa_lrun)
static void sa_lib_in(const sa_job* j, const vka_dstate* d, const vka_ahead_rt* rt) {
    const int st = j->st;
    if (!sa_lib_wanted(j)) return;
    const uint64_t t0 = now_ns();
    char why[300] = "", err[200];
    dmsh_vk_bind* b = rc_binds(&j->o, st, j->control, why, sizeof why);
    uint32_t a, e; rc_c1_range(j->control, &a, &e);
    const uint32_t c1_len = a < e && e <= j->ncode ? e - a : 0;
    vka_shlib* L = b && !*why ? rc_lib(j->key, rc_vks(st), j->o.uses_render_area ? VKA_F_RENDER_AREA : 0, &j->o, b, j->o.desc_count, c1_len ? j->code + a : NULL, c1_len,
                                       j->vin_types, err, sizeof err) : NULL;
    free(b);
    vka_shader* s = L ? vka_shader_scratch(L, j->key) : NULL;
    if (s && st == 5) vka_cs_ahead_soon(s);
    else if (s) vka_lib_ahead_draw(s, st == 0 ? 1 : 2, d, rt, 1);   // (in its draw's state: DM_VK_LIB_AHEAD_KEEP keeps it for the draw's link)
    if (s) sa_count(SA_C_LIB, 1);
    vka_shader_scratch_free(s);
    if (L) { free((void*)L->base); free(L); }
    sa_count(SA_C_LIB_NS, now_ns() - t0);
}
static void sa_lib(const sa_job* j) { vka_lib_queued(j->t_done); sa_lib_in(j, &j->d, &j->rt); }
// ---------- Speculative translations that are their draws' (generic-first; DM_VK_SPEC_PREDICT, DM_VK_SHADER_GENERIC_WORDS) ----------
// A cold course load compiled the pre-rasterization library of vertex shader 023f0b582b7902c3 (215k SPIR-V words) on the frame path for 516-700 ms after
// translating it for ~160 ms, although the game had set the shader 40 s earlier and its speculative translation (spec_one) was made 39 s earlier: that one was
// "another SPIR-V" (59 of 59 large shaders' in the cold runs; 192,940 words against 215,559), so its library served nothing. What differs: a translation asks its
// state four kinds of question (vk_nvn_direct_shaders.cpp NvnDirectEnvironment; constant propagation folds only c1, the code area's own constants):
//   - is the 64-bit word at c[bank][offset] a storage buffer's address (not zero, and readable guest memory), and is the word behind it one (a pointer table);
//   - the type, the pixel format or the integer class of the texture a handle word names;
//   - constant buffer words read for their value: an indirect branch's table, a compute program's trap guards.
// Without a draw every word read as 0, so no word was an address: the large vertex shaders read storage buffers through the driver's table in c0
// (DMSH_C0_SSBO_VS: rows 0x130, 0x160, 0x190 here), and their loads were translated as reads of nothing (the 22k words less). Their one texture (c2 + 0x20, a
// 2D array) is only sampled, so its type is the instruction's and the answer of "no texture" (not an integer format) is the draw's. The large pixel shaders
// (no storage buffers) were "the SAME SPIR-V" already.
// DM_VK_SPEC_PREDICT (read at each translation, default 1): a speculative translation takes each row of its stage's storage buffer table in c0 (a compute program's
//   uniform rows too, which it reads the same way) as a bound buffer: the answer every draw that binds the buffers its shader reads gives. The translation is still
//   only for the caches (its library, its compute pipeline), so a wrong guess costs what every guess cost before. 0: every word 0 as before, the questions
//   still logged for the line below; -1: spec_one as it was (rc_translate, nothing logged or kept).
// DM_VK_SPEC_KEEP_WORDS=N (live, default 65536; 0 = none): the stage library of a speculative vertex or pixel translation of N SPIR-V words or more goes into the
//   library map and stays (vka_lib_ahead_shader_keep; the others' are destroyed once made, DM_VK_LIB_AHEAD_KEEP_SPEC): the frame path makes such a vertex shader's
//   library without optimization (DM_VK_LIB_FAST_WORDS), another create info than the speculative thread's, so the driver's caches alone would not serve it. A
//   draw whose own translation has the same content then links the kept library, or waits for the one being made; any other finds nothing, as before.
// The translation logs what it asked in those terms (gen_cbuf, gen_read, gen_texture), not as the words read: the large shaders' first-draw line (big_draw) asks
// the draw's state the same questions and names the first answer that differs (gen_check), with either value of the switch.
// DM_VK_SHADER_GENERIC_WORDS=N (live, default 0 = off): a vertex or pixel shader's speculative translation of N SPIR-V words or more is kept (at most GEN_MAX) and
//   handed to the first draw whose state answers every question as the translation took it (sa_valid, with the same code area, address, depth mode and no
//   retyped vertex input): the draw's own translation would be the same SPIR-V, so it is taken as a look-ahead job's is (sa_take, written to vk_recompiled.bin)
//   and nothing is translated in the draw's frame. Its library is made into the library map and kept there (vka_lib_ahead_shader_keep), not destroyed for the
//   driver's caches alone, so the draw's link finds it or waits for the one being made; the look-ahead gives such a stage no job, only a library job when the
//   draw's state is not the common one (sa_lrun). A draw that answers differently translates as before. DM_VK_SHADER_AHEAD_CHECK=1 compares each one taken
//   with the draw's own translation, as for the jobs. Compute programs are not handed here (their trap guards read the words themselves): see DM_VK_SPEC_CS_KEEP_MIB.
enum { GEN_MAX = 64, GEN_TQ_TYPE = 1, GEN_TQ_FORMAT = 2, GEN_TQ_INTEGER = 4 };
enum { GEN_PTR_HI = 0x7ead0000u, GEN_PTR_LO = 0x10000000u };   // a predicted row's address: high word GEN_PTR_HI | the row's offset (no guest address is there), low word GEN_PTR_LO
static sa_job* g_gen[GEN_MAX]; static int g_ngen;   // the kept ones, by slot (under g_sa_mu)
static _Atomic int g_gen_live;                     // g_ngen, read without the lock
static _Atomic uint64_t g_gen_slot[GEN_MAX];       // (sa-lock) their slots, for sa_maybe (g_sa_ver)
static int gen_words(void) { return VKA_ENV("DM_VK_SHADER_GENERIC_WORDS", 65536); }   // (default 65536 since pgo-use153: CHECK 0 differ)
// The row of stage st's driver tables in c0 that holds a buffer's address and has offset off in it (its first eight bytes): the row's offset; -1 none
static int gen_row(int st, const rc_control* control, uint32_t bank, uint32_t off) {
    if (bank != 0) return -1;
    uint32_t a, e;
    if (st == 5 && nvn2_control(control->bytes)) { const cs_layout l = cs_layout_of(control->bytes); a = l.ub; e = l.hb; }   // (uniform rows, then storage rows)
    else if (st == 5) { a = DMSH_C0_CS_UBO; e = DMSH_C0_SSBO_CS + DMSH_C0_ROW * DMSH_C0_SSBO_SLOTS; }
    else { const int t = c0_ssbo_table(st); if (t < 0) return -1; a = (uint32_t)t; e = a + DMSH_C0_ROW * DMSH_C0_SSBO_SLOTS; }
    if (off < a || off >= e || e > DMSH_DRV_SIZE || (off - a) % DMSH_C0_ROW >= 8 || (off - a) / DMSH_C0_ROW >= 32) return -1;
    return (int)(off - (off - a) % DMSH_C0_ROW);
}
static uint32_t gen_cbuf(void* ctx, uint32_t bank, uint32_t off) {
    sa_ctx* c = ctx;
    if (bank == 1) return rc_cbuf(c->x, bank, off);   // (the code area's, compared whole)
    const int row = c->j->predicted ? gen_row(c->j->st, c->j->control, bank, off) : -1;
    if (row >= 0) { const sa_ent e = {3, 1, {0, 0}, bank, (uint32_t)row, 1, 0}; sa_log(c->j, &e, NULL, 0); return off - (uint32_t)row < 4 ? GEN_PTR_LO : GEN_PTR_HI | (uint32_t)row; }
    if (c->skip > 0 && bank == c->skip_bank && off - c->skip_off <= 4) { c->skip--; return 0; }   // (logged as the question it is, gen_assume)
    const sa_ent e = {0, 1, {0, 0}, bank, off, 0, 0}; sa_log(c->j, &e, NULL, 0);
    return 0;   // (no draw: rc_cbuf's answer)
}
// (EglantinePS5, DM_VK_SPEC_POINTERS: spec_translate) j->assume 1: a pointer table behind a bound buffer holds a buffer's address where the program loads one from it to
// store or read through; 2: a word pair of a uniform buffer (c3 and on) the program builds an address of, too. 0: not taken so, only counted
// run 396c: with 1 and 2 as they were (table entries; then every uniform word pair) all 16 such programs were "left so": 550-930 questions each, most of them about sizes and
// strides that are summed into an address too. So first the pairs whose high word goes into the address's high half (gen_pair), which only a pointer's does: 1 those, 2
// table entries too, 3 every uniform word pair
// run 397c: 1 and 2 still left the three programs so. The pairs told then were the ones of TrackPointerAddend alone, which leaves out a word summed with two others (it
// may step a loop), looks through no value made uniform, and does not see an array of pointers read at a run-time offset (c4 + 0xe0, + 0xf0, ..: 16 slots are asked for
// each). The pass now tells all of those (NotePointers): 1 the pairs, 2 the arrays' slots, table entries and pairs of two addresses' halves (weak) too, 3 as before;
// 4 what an earlier dispatch of a program like it answered (g_learn), 1 where it was not asked
enum { PAIR_MAX = 512, PAIR_SLOTS = 16 };   // PAIR_SLOTS: an array's slots the pass asks for (NativePointerCandidates max_slots)
static _Thread_local struct { uint32_t bank, off, stride; int weak; } t_pair[PAIR_MAX]; static _Thread_local int t_npair;   // (this thread's program being translated: spec_translate)
static void gen_pair(void* ctx, uint32_t bank, uint32_t off, uint32_t stride, int weak) {
    (void)ctx;
    for (int i = 0; i < t_npair; i++) if (t_pair[i].bank == bank && t_pair[i].off == off && t_pair[i].stride == stride) return;
    if (t_npair < PAIR_MAX) { t_pair[t_npair].bank = bank; t_pair[t_npair].off = off; t_pair[t_npair].stride = stride; t_pair[t_npair++].weak = weak; }
}
static int gen_paired(uint32_t bank, uint32_t off) {   // from which assumption on c[bank][off] is an address: 1, 2; 99 not known to be one
    int l = 99;
    for (int i = 0; i < t_npair && l > 1; i++) {
        if (t_pair[i].bank != bank || off < t_pair[i].off) continue;
        const uint32_t d = off - t_pair[i].off, s = t_pair[i].stride;
        if (!s ? !d : d % s == 0 && d / s < PAIR_SLOTS) l = s || t_pair[i].weak ? 2 : 1;
    }
    return l;
}
// What the dispatches of programs translated for no buffer answered (cs_learn): c[bank][off] (ind not ~0: the word at + ind behind it) was a buffer's address or none.
// The game's programs of one kind read one table: an adventure game's three ask the same words of c4 within 2.2 s, 20 of them addresses in each. Under g_sa_mu; a
// translation takes a copy (t_learn)
typedef struct { uint32_t bank, off, ind; int yes; } learn_ent;   // yes: 1, 0, LEARN_MAYBE (a seed's '?')
enum { LEARN_MAX = 2048, LEARN_MAYBE = 2 };
static learn_ent g_learn[LEARN_MAX]; static int g_nlearn; static _Atomic unsigned g_learn_gen;
static _Thread_local learn_ent* t_learn; static _Thread_local int t_nlearn;
static int learn_find(const learn_ent* l, int n, uint32_t bank, uint32_t off, uint32_t ind) { for (int i = 0; i < n; i++) if (l[i].off == off && l[i].bank == bank && l[i].ind == ind) return i; return -1; }
static _Atomic int g_nfam;   // (nvn_recompile.c g_fam) the programs kept to learn for
// EglantinePS5 (DM_VK_SPEC_LEARN_SEED, a title's, read once; unset or empty: none): answers known before the first dispatch, as cs_learn would note them. The first program of
// such a kind has none to learn from: an adventure game's a039399e compiled for 667 ms at its dispatch in every cold run, and the others were made again only from then on,
// with the game waiting. Lists of hex offsets by ';': "4:0,10,..": c4 + each holds a buffer's address; "4!90,..": none; "4*0,..": the first word pair behind c4 + each does;
// "3?60": in some of the programs only (gen_assume 6 takes it as one, 4 and 5 do not).
// A wrong one costs what a wrong guess always did: a pipeline made ahead that no dispatch takes; the first dispatch's own answers then replace it (cs_learn)
static void learn_seed(void) {
    static _Atomic int done;
    if (atomic_load_explicit(&done, memory_order_acquire)) return;
    sa_lock();
    if (!atomic_load(&done)) {
        const char* p = getenv("DM_VK_SPEC_LEARN_SEED"); int n = 0;
        while (p && *p) {
            char* e; const unsigned long bank = strtoul(p, &e, 10); const char how = *e;
            if (e == p || bank > 18 || (how != ':' && how != '!' && how != '*' && how != '?')) { VLOG("recompiler: DM_VK_SPEC_LEARN_SEED not understood from \"%.24s\" on", p); break; }
            do {
                const char* const q = e + 1; const unsigned long off = strtoul(q, &e, 16);
                if (e == q) break;
                const uint32_t ind = how == '*' ? 0 : ~0u;
                if (off < 0x10000 && g_nlearn < LEARN_MAX && learn_find(g_learn, g_nlearn, (uint32_t)bank, (uint32_t)off, ind) < 0) { g_learn[g_nlearn++] = (learn_ent){(uint32_t)bank, (uint32_t)off, ind, how == '?' ? LEARN_MAYBE : how != '!'}; n++; }
            } while (*e == ',');
            if (*e && *e != ';') { VLOG("recompiler: DM_VK_SPEC_LEARN_SEED not understood from \"%.24s\" on", e); break; }
            p = *e ? e + 1 : e;
        }
        if (n) { atomic_fetch_add_explicit(&g_learn_gen, 1, memory_order_release); VLOG("recompiler: %d answers about buffers' addresses known from the start (DM_VK_SPEC_LEARN_SEED)", n); }
        atomic_store_explicit(&done, 1, memory_order_release);
    }
    sa_unlock();
}
// EglantinePS5 (DM_VK_SPEC_PTR_RANGE, live, default 1; 0: not looked at): a constant buffer has 64 KiB, so no draw reads an address past that, and rc_bind refuses a buffer
// found there. An adventure game's 3a26262e and four more pair "c4 + 0x42c80000" (100.0f, a value of theirs that reaches an address's two halves): taken as an address it gave a
// translation that was refused without a word (3a26262e: 0.2 ms after it, run 401c, with 1.2 s to go) and was not the dispatch's either, which compiled for 671 ms
static int gen_no_word(uint32_t off, uint32_t ind) { return (off >= 0x10000 || (ind != ~0u && ind >= 0x10000)) && VKA_ENV("DM_VK_SPEC_PTR_RANGE", 1) > 0; }
// EglantinePS5 (DM_VK_SPEC_LEARN_ALT, spec_translate): 4 takes a pair the program builds an address of as one where no answer is known. Run 403c: each such pair makes a program
// ~849 words longer (told by the sizes), and a039399e's was 1698 longer than its dispatch's with no address missed (two taken that were none), 3a26262e's 4 longer with c3 + 0x60 missed (+845) and
// one taken that was none (-849). A dispatch's table has the known addresses and no others, so 5: what no answer is known for is none; 6: as 5, with the answers that
// differ between the programs (LEARN_MAYBE) taken as addresses
static int gen_learnt(const sa_job* j, uint32_t bank, uint32_t off, uint32_t indirect) {   // 1 an address, 0 none, -1 not known
    if (j->assume < 4) return -1;
    const int i = learn_find(t_learn, t_nlearn, bank, off, indirect), yes = i >= 0 ? t_learn[i].yes : -1;
    if (yes == 0 || yes == 1) return yes;
    return j->assume == 4 ? -1 : j->assume == 6 && yes == LEARN_MAYBE;
}
static int gen_assume(void* ctx, uint32_t bank, uint32_t off, uint32_t indirect) {
    sa_job* const j = ((sa_ctx*)ctx)->j;
    if (indirect == ~0u && (bank == 1 || (j->predicted && gen_row(j->st, j->control, bank, off) >= 0))) return 0;   // (the code area's own; a row is taken as bound already)
    j->asked_ptr++;
    const int pl = indirect != ~0u ? 2 : gen_paired(bank, off), known = gen_learnt(j, bank, off, indirect);
    if (pl == 2) j->asked_2++;
    if (gen_no_word(off, indirect) || (known >= 0 ? !known : (j->assume == 4 ? 1 : j->assume) < (pl == 99 && bank >= 3 ? 3 : pl))) {
        // (the word pair is then read as 0, no address: what counts of a draw's words is that they are none either, not their values: sizes and strides are asked too)
        // (first-view; DM_VK_SPEC_NO_ENTRY, live, default 1; 0: as before) The word behind a buffer's address, taken as none: the pass then reads the address as 0 to look there. That 0 was logged
        // as the words' value, and no dispatch's buffer lies at 0: in run 423a a039399e, 3a26262e and 5a2e3705 were refused for "c4 + 0xe0 is 0x727ca000 for the draw, 0 without one", each with
        // the same SPIR-V kept, and translated again on the replay thread (34, 28 and 37 ms). What the translation took is that no buffer's address lies there, and that is asked now (8)
        if (indirect != ~0u && bank != 1 && !(j->predicted && gen_row(j->st, j->control, bank, off) >= 0) && VKA_ENV("DM_VK_SPEC_NO_ENTRY", 1) > 0) {
            const sa_ent e = {8, 1, {0, 0}, bank, off, indirect, 0}; sa_log(j, &e, NULL, 0); ((sa_ctx*)ctx)->skip = 2; ((sa_ctx*)ctx)->skip_bank = bank; ((sa_ctx*)ctx)->skip_off = off;
        }
        if (indirect == ~0u) { const sa_ent e = {6, 1, {0, 0}, bank, off, 0, 0}; sa_log(j, &e, NULL, 0); ((sa_ctx*)ctx)->skip = 2; ((sa_ctx*)ctx)->skip_bank = bank; ((sa_ctx*)ctx)->skip_off = off; }
        return 0;
    }
    const sa_ent e = {5, 1, {0, 0}, bank, off, indirect, 0}; sa_log(j, &e, NULL, 0);
    return 1;
}
// What a dispatch's own translation asks about addresses, noted as it asks (the answer is always 0: read and decided as without this), for cs_learn
enum { ASK_MAX = 1024 };
static _Thread_local struct { uint64_t data; int n; struct { uint32_t bank, off, ind; } e[ASK_MAX]; }* t_ask;
static int ask_note(void* ctx, uint32_t bank, uint32_t off, uint32_t ind) {
    (void)ctx;
    for (int i = t_ask->n; i-- > 0;) if (t_ask->e[i].off == off && t_ask->e[i].bank == bank && t_ask->e[i].ind == ind) return 0;
    if (t_ask->n < ASK_MAX) { t_ask->e[t_ask->n].bank = bank; t_ask->e[t_ask->n].off = off; t_ask->e[t_ask->n++].ind = ind; }
    return 0;
}
static int ask_begin(uint64_t data, uint32_t ncode) {   // 1 = ask_note may be given to the translation
    if (t_ask) { t_ask->data = 0; t_ask->n = 0; }
    if (ncode < 16384 || VKA_ENV("DM_VK_SPEC_LEARN", 1) <= 0 || !atomic_load_explicit(&g_nfam, memory_order_relaxed)) return 0;
    if (!t_ask && !(t_ask = calloc(1, sizeof *t_ask))) return 0;
    t_ask->data = data;
    return 1;
}
static int gen_read(void* ctx, uint64_t addr, void* out, size_t n) {
    sa_ctx* c = ctx;
    if (c->j->early) vka_prio_poll();   // (a draw waiting for this translation may have raised this thread: vka_boost)
    if ((uint32_t)(addr >> 32 & 0xffff0000u) == GEN_PTR_HI) {   // a predicted row's buffer: readable; what lies behind it is not known (no pointer table)
        const uint32_t row = (uint32_t)(addr >> 32) & 0xffff, ind = (uint32_t)addr - GEN_PTR_LO;
        if (!ind && n == 1) { memset(out, 0, n); return 1; }
        if (n != 8) c->j->log_over = 1;   // (not IsCbufIndirectStorageBufferPointer's read: not handed to a draw)
        const sa_ent e = {4, 0, {0, 0}, 0, row, ind, 0}; sa_log(c->j, &e, NULL, 0);
        return 0;
    }
    const int r = rc_read(NULL, addr, out, n);   // (an address the code area names: read and logged as a job's, sa_read)
    if (n > SA_LOG_MAX) c->j->log_over = 1;
    else { const sa_ent e = {1, (uint8_t)(r != 0), {0, 0}, (uint32_t)n, 0, 0, addr}; sa_log(c->j, &e, out, r ? n : 0); }
    return r;
}
// (EglantinePS5, first-view; DM_VK_SPEC_TEXASK, live, default 1; 0: as before) Which texture each question is about. The pass asks for nearly every 2D sample whether its texture is a
// rectangle, so nearly every pixel shader had asked "the type", and a draw was refused when ANY texture of the shader was no 2D one, though a 3D, cube or array texture is sampled
// by the instruction's own type and nothing was asked about it: run 421a and b, every refusal logged ("taken as 2D"; NVN target 2, 4 and 8), 144 of the 322 kept translations its
// draws looked at by 343 s, each translated again with the replay waiting. Now each question is logged with its handle's words and what counts of the answer (gen_note, entry
// kind 7) and only that is asked of the draw (gen_check). And a size query, the one question that needs the type itself, takes the type another instruction samples the same
// handle with (no_draw, as compute programs' did: DM_VK_SPEC_TEXTYPE), which is logged and asked of the draw too: the compute programs' guess was not
static int spec_texask(void) { return VKA_ENV("DM_VK_SPEC_TEXASK", 1) > 0; }
static void gen_note(void* ctx, const uint32_t w[6], uint32_t question, uint32_t type) {
    sa_ctx* c = ctx;
    if ((w[0] | w[3]) > 0xff) { c->j->log_over = 1; return; }   // (no such bank)
    const sa_ent e = {7, 1, {0, 0}, w[0] | w[3] << 8 | (w[2] & 31) << 16 | (w[5] & 31) << 24, w[1], w[4], question | (uint64_t)type << 8};
    // (asked again for each instruction that reads the texture: noted once; the last SA_SEEN_Q of them are looked at)
    uint64_t h = (e.a * 0x9E3779B97F4A7C15ull ^ e.b) * 0x9E3779B97F4A7C15ull ^ (uint64_t)e.c << 20 ^ e.addr; h ^= h >> 31; h |= 1;
    uint64_t* const s = &c->noted[h >> 1 & (SA_SEEN_Q - 1)];
    if (*s == h) return;
    *s = h;
    sa_log(c->j, &e, NULL, 0);
}
static int gen_texture(void* ctx, uint32_t handle, uint32_t* target, int32_t* format) {
    sa_ctx* c = ctx;
    const uint32_t asks = *target;
    if (!c->notes) c->j->tq |= asks == NVN_DIRECT_TEXTURE_ASKS_TYPE ? GEN_TQ_TYPE : asks == NVN_DIRECT_TEXTURE_ASKS_INTEGER ? GEN_TQ_INTEGER : GEN_TQ_FORMAT;
    if (handle) c->j->log_over = 1;   // (a handle not read from a draw's buffers: not handed to a draw)
    return rc_texture(NULL, handle, target, format);
}
// A shader the game set, translated without a draw (spec_one): what rc_translate(data, code, size, control, NULL, 0, gl_depth) gives, with the storage rows
// predicted (DM_VK_SPEC_PREDICT) and what it asked logged. The job is the caller's (gen_keep, then sa_unref); its code is the caller's bytes until gen_keep
// copies them. NULL: out of memory
static sa_job* gen_new(uint64_t key, uint64_t data, const rc_control* control, int gl_depth) {
    const int st = (int)control->stage;
    sa_job* j = calloc(1, sizeof *j);
    if (!j) return NULL;
    j->gen = 1; j->predicted = VKA_ENV("DM_VK_SPEC_PREDICT", 1) > 0; j->slot = rc_translation_slot(key, 0, st, gl_depth, 0); j->key = key; j->data = data; j->control = control;
    j->st = st; j->gl_depth = gl_depth; j->state = SA_DONE; j->refs = 1; j->t_add = now_ns();
    return j;
}
// (EglantinePS5, resort-ahead) The size queries of a pixel shader's translation without a draw ("Pixel shaders made ahead with the texture types their draws had", below)
enum { LP_MAX = 3072, LP_Q = 8, LP_VAR = 2, LP_ROWS = 1024, LP_EVERY = 4, LP_T = 11 };
typedef struct lp_q { uint32_t a, b, c; uint8_t s, t; } lp_q;   // a, b, c: the handle's words (gen_note's e.a, e.b, e.c); s: the sampled type (NVN target); t: the one taken
typedef struct lp_asked { int n, over; lp_q q[LP_Q]; } lp_asked;
static _Thread_local lp_asked t_lp;   // the size queries of the translation this thread makes without a draw
static int lp_most(void);
static int lv_why(void);
static uint32_t lp_assume(void* ctx, const uint32_t w[6], uint32_t sampled);
// gen_new's job translated from code (the caller's bytes, or the job's own: an early one's). j->ok is set last (an early job is in g_gen meanwhile: nothing of it
// is read before its state is SA_DONE)
// emu (EglantinePS5, DM_VK_SPEC_MESH: nvn_recompile_emu.inc): the mesh emulation's translation, as rc_translate's emu; NULL: the stage's own
static void gen_run(sa_job* j, const uint8_t* code, uint32_t size, const rc_emu* emu) {
    const int st = j->st; const rc_control* control = j->control;
    learn_seed();
    rc_ctx* x = calloc(1, sizeof *x);
    if (!x) { snprintf(j->o.error, sizeof j->o.error, "out of memory"); j->t_done = now_ns(); return; }
    x->st = st; x->control = control; x->code = code; x->ncode = size;
    sa_ctx c = {x, j, 0, 0};
    c.notes = spec_texask();
    nvn_direct_shader_source src = {.nvn_stage = (uint32_t)st, .control = control->bytes, .code = code, .code_size = size, .code_address = j->data ? nvn_direct_guest_of(j->data) : 0,
                                    .first_binding = rc_first_binding(rc_vks(st)), .convert_depth = j->gl_depth, .context = &c,
                                    .read_cbuf = gen_cbuf, .read_memory = gen_read, .texture_info = gen_texture,
                                    .input_topology = st == 2 && j->prim_inputs ? j->prim_inputs - 1 : 0, .xfb = t_xfb,   // (EglantinePS5, DM_VK_GEOM_AHEAD: nvn_recompile_geom.inc; as rc_translate)
                                    .mesh_emulation = emu ? emu->emulation : 0, .mesh_payload_stride = emu ? emu->payload_stride : 0,
                                    .no_draw = st == 5 ? VKA_ENV("DM_VK_SPEC_TEXTYPE", 1) > 0 : c.notes, .note_texture = c.notes ? gen_note : NULL, .assume_integer = c.notes ? ti_assume : NULL, .assume_pointer = gen_assume, .note_pointer = st == 5 ? gen_pair : NULL};
    if (st == 0 && j->vin_types) for (int loc = 0; loc < 32; loc++) src.vertex_input_types[loc] = (j->vin_types >> (2 * loc)) & 3;   // (shaders ahead: as sa_translate; 0 for every other speculative one)
    // (DM_VK_SPEC_TEXTYPE, live, default 1; 0: a texture whose size is asked is taken as 2D, as before: 50d3050cfa7cded5 and 3d0d6d61bb9076e7 of an adventure game, each compiled
    // again at its dispatch for ~200 ms. Compute programs: their translations are never handed to a draw, so a wrong guess is only a miss; first-view: with
    // DM_VK_SPEC_TEXASK the guess is noted and asked of the draw, so the other stages take it too and compute programs are handed over: cs_keep)
    const int lp = st == 1 && c.notes && !emu && (lp_most() > 0 || lv_why());   // (resort-ahead)
    if (lp) { t_lp.n = t_lp.over = 0; src.assume_texture = lp_assume; }
    // (EglantinePS5, a creature game; DM_VK_SPEC_TEXBUF, live, default 1; 0: a 1D fetch's texture taken as no buffer, as before) TLD names a texel buffer and a 1D texture alike, and NVN games fetch from
    // buffers: a creature game's compute programs 1efd7d1ebc9c2c64, 19391de31e77a42b, 6bef3d23a8ddeafd, 4fb03a033366f0b2 (90,000-406,000 SPIR-V words, up to 13.7 s of CPU each on vk-specbig) were
    // all refused at their dispatches 200 s later for this one answer and made again on the frame path: 19.6 s in one frame (run 453, 216-236 s); its pixel shaders aba304bf2c14092b and
    // 81a86b8f6a8add2e too. The answer is logged (kind 7) and a draw takes the translation only when its texture IS a buffer (gen_tex_answer): a wrong guess costs the work alone
    src.assume_fetch_buffer = c.notes && VKA_ENV("DM_VK_SPEC_TEXBUF", 1) > 0; src.assume_integer_typed = c.notes && VKA_ENV("DM_VK_SPEC_TEXINT_TYPED", 1) > 0;
    int ok = 0; src.scratch_limit = spec_scratch_limit(st);
    if (st > 7 || rc_vks(st) < 0) snprintf(j->o.error, sizeof j->o.error, "NVN stage %d", st);
    else ok = vka_shader_translate(&src, &j->o);
    if (lp && ok && !j->lp && (j->lp = malloc(sizeof *j->lp))) *j->lp = t_lp;
    j->t_done = now_ns();
    j->ok = ok;
    free(x);
}
static sa_job* gen_translate(uint64_t key, uint64_t data, const uint8_t* code, uint32_t size, const rc_control* control, int gl_depth) {
    sa_job* j = gen_new(key, data, control, gl_depth);
    if (j) gen_run(j, code, size, NULL);
    return j;
}
// What j's translation asked, without the translation (its descriptors copied): for gen_check alone, kept for the run (big_spec)
static sa_job* gen_asked(const sa_job* j) {
    sa_job* a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->gen = 1; a->predicted = j->predicted; a->tq = j->tq; a->st = j->st; a->control = j->control; a->log_over = j->log_over;
    if (j->log_n && (a->log = malloc(j->log_n))) { memcpy(a->log, j->log, j->log_n); a->log_n = a->log_cap = j->log_n; } else if (j->log_n) a->log_over = 1;
    if (j->ok && j->o.desc_count && (a->o.descs = malloc((size_t)j->o.desc_count * sizeof *a->o.descs))) { memcpy(a->o.descs, j->o.descs, (size_t)j->o.desc_count * sizeof *a->o.descs); a->o.desc_count = j->o.desc_count; }
    else if (j->ok && j->o.desc_count) a->log_over = 1;
    return a;
}
static int gen_tex_desc(const nvn_direct_shader_desc* s) {
    return (s->kind == NVN_DIRECT_DESC_TEXTURE || s->kind == NVN_DIRECT_DESC_TEXTURE_BUFFER || s->kind == NVN_DIRECT_DESC_IMAGE || s->kind == NVN_DIRECT_DESC_IMAGE_BUFFER) &&
           !s->pool && s->unsupported != NVN_DIRECT_UNSUPPORTED_HANDLE_PROGRAM;
}
// c[bank][off] is a handle word of one of o's textures or images: read only to name the texture (its value is asked through the texture, gen_check)
static int gen_handle_word(const nvn_direct_shader* o, uint32_t bank, uint32_t off) {
    for (uint32_t k = 0; k < o->desc_count; k++) {
        const nvn_direct_shader_desc* s = &o->descs[k];
        if (!gen_tex_desc(s)) continue;
        const uint32_t span = s->count > 1 ? s->count << (s->size_shift < 8 ? s->size_shift : 8) : 4;
        if (bank == s->cbuf_index && off >= s->cbuf_offset && off - s->cbuf_offset < span) return 1;
        if (s->has_secondary && bank == s->secondary_index && off >= s->secondary_offset && off - s->secondary_offset < span) return 1;
    }
    return 0;
}
// (first-view) A texture of NVN target t (-1: the handle names none) and NVN format f answers question q as a translation without a draw took it: a floating-point texture of target
// type (q NVN_DIRECT_TEXQ_TYPE; 2D unless another instruction told it), no rectangle, no buffer, the format of none
static void texbuf_note(int right) {   // (DM_VK_SPEC_TEXBUF) how often a draw's texture was the buffer it was taken as (asked at each look at a kept translation)
    static _Atomic unsigned n[2];
    const unsigned k = atomic_fetch_add_explicit(&n[right], 1, memory_order_relaxed) + 1;
    if (!(k & (k - 1)) && (k <= 4 || k >= 64)) VLOG("shaders ahead: 1D fetches taken as texel buffers' without a draw: right %u times, wrong %u times (DM_VK_SPEC_TEXBUF)", atomic_load(&n[1]), atomic_load(&n[0]));
}
static int gen_tex_answer(int t, int f, uint32_t q, uint32_t type, char* why, size_t whyn) {
    const uint32_t now = t < 0 ? 1u : t == 6 ? 4u : t == 5 || t > 10 ? 1u : (uint32_t)t;   // (vk_nvn_direct_shaders.cpp TextureTypeOf: multisample as the plain one, unknown ones 2D)
    switch (q) {
    case NVN_DIRECT_TEXQ_TYPE: if (now == type) return 1; snprintf(why, whyn, "NVN target %d for the draw, its size taken as target %u's", t, type); return 0;
    case NVN_DIRECT_TEXQ_RECT: if (now != 7) return 1; snprintf(why, whyn, "a rectangle for the draw, taken as none"); return 0;
    case NVN_DIRECT_TEXQ_BUFFER:
        if (type == 10) { texbuf_note(now == 10); if (now == 10) return 1; snprintf(why, whyn, "no buffer for the draw (NVN target %d; -1: none bound), taken as one (DM_VK_SPEC_TEXBUF)", t); return 0; }
        if (now != 10) return 1; snprintf(why, whyn, "a buffer for the draw, taken as none"); return 0;
    case NVN_DIRECT_TEXQ_FORMAT: if (t < 0) return 1; snprintf(why, whyn, "its pixel format was asked (NVN format %#x for the draw, none without one)", f); return 0;
    case NVN_DIRECT_TEXQ_INTEGER: return ti_answer(t, f, type, why, whyn);   // (nvn_recompile_texint.inc)
    default: snprintf(why, whyn, "an unknown question"); return 0;
    }
}
// Draw state d answers what j's translation asked as the translation took it: 1; 0 with the first difference in why (NULL: not wanted). code: the code area
// (NULL: c1 reads as 0, which no question here reads)
static int gen_check(const sa_job* j, const vka_dstate* d, const uint8_t* code, uint32_t ncode, char* why, size_t whyn) {
#define GEN_NO(...) do { if (why) snprintf(why, whyn, __VA_ARGS__); ok = 0; } while (0)
    int ok = 1;
    if (j->log_over) { if (why) snprintf(why, whyn, "not known (its questions were not all kept)"); return 0; }
    rc_ctx* x = calloc(1, sizeof *x);
    if (!x) return 0;
    x->d = d; x->st = j->st; x->control = j->control; x->code = code; x->ncode = code ? ncode : 0;
    uint8_t small[64], byte;
    for (size_t at = 0; ok && at + sizeof(sa_ent) <= j->log_n;) {
        sa_ent e; memcpy(&e, j->log + at, sizeof e); at += sizeof e;
        switch (e.kind) {
        case 0: {
            if (gen_handle_word(&j->o, e.a, e.b)) break;
            const uint32_t v = rc_cbuf(x, e.a, e.b);
            if (v != e.c) {
                const int row = gen_row(j->st, j->control, e.a, e.b);
                if (row >= 0) GEN_NO("the storage buffer address at c%u + %#x (the driver's table) is set for the draw and was read as 0 (DM_VK_SPEC_PREDICT=0)", e.a, (unsigned)row);
                else GEN_NO("constant buffer word c%u + %#x is %#x for the draw, %#x without one", e.a, e.b, v, e.c);
            }
            break; }
        case 1: {
            uint8_t* b = e.a <= sizeof small ? small : malloc(e.a);
            const int r = b ? rc_read(NULL, e.addr, b, e.a) : 0;
            if (!b || (r != 0) != (e.ok != 0) || (r && memcmp(b, j->log + at, e.a))) GEN_NO("%u bytes of memory at %#llx", e.a, (unsigned long long)e.addr);
            if (b != small) free(b);
            if (e.ok) at += ((size_t)e.a + 7) & ~(size_t)7;
            break; }
        case 3: case 4: {   // a predicted row: a bound buffer (3), with no pointer table behind it at + c (4)
            const uint64_t p = (uint64_t)rc_cbuf(x, e.a, e.b) | (uint64_t)rc_cbuf(x, e.a, e.b + 4) << 32;
            const int bound = p && rc_read(NULL, p, &byte, 1);
            if (e.kind == 3 && !bound) GEN_NO("the storage buffer at c%u + %#x (the driver's table) is %s for the draw (address %#llx) and was taken as bound", e.a, e.b, p ? "not readable" : "not bound", (unsigned long long)p);
            uint64_t q = 0;
            if (e.kind == 4 && bound && rc_read(NULL, p + e.c, &q, sizeof q) && q && rc_read(NULL, q, &byte, 1))
                GEN_NO("the storage buffer at c%u + %#x holds a buffer's address at + %#x for the draw (a pointer table) and was taken as holding none", e.a, e.b, e.c);
            break; }
        case 6: {   // (EglantinePS5) taken as no buffer's address
            const uint64_t p = (uint64_t)rc_cbuf(x, e.a, e.b) | (uint64_t)rc_cbuf(x, e.a, e.b + 4) << 32;
            if (p && rc_read(NULL, p, &byte, 1)) GEN_NO("c%u + %#x is a buffer's address for the draw (%#llx) and was taken as none", e.a, e.b, (unsigned long long)p);
            break; }
        case 5: {   // (EglantinePS5) taken as a buffer's address, or the word at + c behind it
            const uint64_t p = (uint64_t)rc_cbuf(x, e.a, e.b) | (uint64_t)rc_cbuf(x, e.a, e.b + 4) << 32; uint64_t q = p;
            if (e.c != ~0u && !(p && rc_read(NULL, p + e.c, &q, sizeof q))) q = 0;
            if (!q || !rc_read(NULL, q, &byte, 1)) GEN_NO("c%u + %#x (at + %#x behind it; ffffffff: itself) is no buffer's address for the draw (%#llx) and was taken as one (DM_VK_SPEC_POINTERS)", e.a, e.b, e.c, (unsigned long long)q);
            break; }
        case 8: {   // (EglantinePS5, first-view) the word at + c behind a buffer's address taken as none (IsCbufIndirectStorageBufferPointer's own test)
            const uint64_t p = (uint64_t)rc_cbuf(x, e.a, e.b) | (uint64_t)rc_cbuf(x, e.a, e.b + 4) << 32; uint64_t q = 0;
            if (p && rc_read(NULL, p, &byte, 1) && rc_read(NULL, p + e.c, &q, sizeof q) && q && rc_read(NULL, q, &byte, 1))
                GEN_NO("c%u + %#x points at a buffer's address at + %#x for the draw (%#llx) and was taken as pointing at none", e.a, e.b, e.c, (unsigned long long)q);
            break; }
        case 7: {   // (EglantinePS5, first-view) a question about the texture a handle names: what counted of the answer
            const uint32_t b1 = e.a & 0xff, b2 = e.a >> 8 & 0xff, h = rc_cbuf(x, b1, e.b) << (e.a >> 16 & 31) | rc_cbuf(x, b2, e.c) << (e.a >> 24 & 31);
            const int id = (int)(h & 0xfffff); int t = -1, f = -1;
            if (id) vka_tex_id_info(id, &t, &f);
            char w2[200] = "";
            ti_met(e.a, e.b, e.c, (uint32_t)e.addr, t, f);
            if (!gen_tex_answer(t, f, (uint32_t)(e.addr & 0xff), (uint32_t)(e.addr >> 8), w2, sizeof w2) && !ti_float_ok(&j->o, b1, e.b, e.addr)) GEN_NO("the texture at c%u + %#x: %s", b1, e.b, w2);
            break; }
        default: GEN_NO("an unknown question"); break;
        }
    }
    // The textures: without a draw every handle named none (a 2D texture of a format that is not an integer one). Only what was asked counts
    for (uint32_t k = 0; ok && j->tq && k < j->o.desc_count; k++) {
        const nvn_direct_shader_desc* s = &j->o.descs[k];
        if (!gen_tex_desc(s)) continue;
        const uint32_t si = s->has_secondary ? s->secondary_index : s->cbuf_index, so = s->has_secondary ? s->secondary_offset : s->cbuf_offset;
        const uint32_t h = rc_cbuf(x, s->cbuf_index, s->cbuf_offset) << (s->shift_left & 31) | rc_cbuf(x, si, so) << (s->secondary_shift_left & 31);   // (texture_pass.cpp GetTextureHandleCached)
        int id = (int)(h & 0xfffff), t = -1, f = -1;
        if (id) vka_tex_id_info(id, &t, &f);
        if (t < 0) continue;   // (none for the draw either)
        vka_fmt vf;
        if (j->tq & GEN_TQ_FORMAT) GEN_NO("the pixel format of the texture at c%u + %#x (NVN format %#x for the draw, none without one)", s->cbuf_index, s->cbuf_offset, f);
        else if ((j->tq & GEN_TQ_TYPE) && (t == 0 || t == 2 || t == 3 || t == 4 || (t >= 6 && t <= 10)))   // (vk_nvn_direct_shaders.cpp TextureTypeOf: the others are 2D)
            GEN_NO("the type of the texture at c%u + %#x (NVN target %d for the draw, taken as 2D)", s->cbuf_index, s->cbuf_offset, t);
        else if ((j->tq & GEN_TQ_INTEGER) && (f < 0 || !vka_fmt_of(f, &vf) || vf.kind == 1 || vf.kind == 2))
            GEN_NO("the texture at c%u + %#x has an integer format for the draw (NVN format %#x), taken as not one", s->cbuf_index, s->cbuf_offset, f);
    }
    free(x);
    return ok;
#undef GEN_NO
}
// (EglantinePS5) What j's translation took wrongly for d about addresses, as text (the first 24): "missed" is a buffer's address, "taken" is none
static void gen_ptr_diff(const sa_job* j, const vka_dstate* d, char* out, size_t n) {
    size_t o = 0; int k = 0; uint32_t seen[24][3];
    out[0] = 0;
    rc_ctx* x = calloc(1, sizeof *x);
    if (!x) return;
    x->d = d; x->st = j->st; x->control = j->control;
    for (size_t at = 0; k < 24 && o < n && at + sizeof(sa_ent) <= j->log_n;) {
        sa_ent e; memcpy(&e, j->log + at, sizeof e); at += sizeof e;
        if (e.kind == 1 && e.ok) at += ((size_t)e.a + 7) & ~(size_t)7;
        const int took = e.kind == 5, ind = e.kind == 4 || (took && e.c != ~0u);
        if (!took && !ind && e.kind != 6) continue;
        int dup = 0; for (int i = 0; i < k && !dup; i++) dup = seen[i][0] == e.a && seen[i][1] == e.b && seen[i][2] == (ind ? e.c : ~0u);
        if (dup) continue;
        const uint64_t p = (uint64_t)rc_cbuf(x, e.a, e.b) | (uint64_t)rc_cbuf(x, e.a, e.b + 4) << 32; uint64_t q = p; uint8_t byte;
        if ((p && rc_read(NULL, p, &byte, 1) && (!ind || (rc_read(NULL, p + e.c, &q, sizeof q) && q && rc_read(NULL, q, &byte, 1)))) == took) continue;
        seen[k][0] = e.a; seen[k][1] = e.b; seen[k++][2] = ind ? e.c : ~0u;
        o += (size_t)snprintf(out + o, n - o, ind ? "%s%s *(c%u + %#x) + %#x" : "%s%s c%u + %#x", k > 1 ? ", " : "", took ? "taken" : "missed", e.a, e.b, e.c);
    }
    free(x);
}
// ---------- The smaller speculative translations kept for their draws (EglantinePS5, first-encounter; DM_VK_SHADER_GENERIC_SMALL, live, default 4096; 0 = off) ----------
// The cold 2P race start (bench-bc1-2p / bc2-2p / ws1-2p / dp1-2p, 89-93 s) still translated 33-70 stages a run on the frame path with no job ("stages without a
// finished job": a walk's first new stage, a draw past the look-ahead, the split screen's other submissions; 68-141 ms a run) and waited 29-58 ms for workers that
// were translating the look-ahead's jobs, although the game had set those programs at the course load seconds before (1a4feb8f91d876d9: set at 85.9 s, drawn at
// 89.1 s) and the speculative thread (spec_one, newest set first) translates every shader the game sets: for a shader under DM_VK_SHADER_GENERIC_WORDS (65536)
// that translation only made a library for the driver's caches and was thrown away, so the draw translated the same code again. Now such a vertex or pixel
// shader's speculative translation is kept as the large ones are (gen_keep: every question it asked kept, its code area copied) in a table of its own, and handed
// to the first draw whose state answers every question as the translation took it (vka_sa_claim, sa_valid_d / gen_check, the look-ahead's gen_ready: no job for
// it): the same SPIR-V as the draw's own translation (DM_VK_SHADER_AHEAD_CHECK=1 compares them, as for the jobs); a draw that answers differently translates as
// before. Its library is NOT kept in the library map (only the large ones' are: DM_VK_SPEC_KEEP_WORDS); the look-ahead's library jobs make the draws' states'
// libraries from it (sa_lrun, as for the large ones). Bounded: at most DM_VK_SHADER_GENERIC_SMALL of them (at most GSM_CAP) and DM_VK_SHADER_GENERIC_SMALL_MB
// (default 32) MiB of their SPIR-V, descriptors, code areas and logs; when full, the one whose shader the game set longest ago (big_set's time) makes room for a
// newer set, and a translation of an older set than all of them is not kept (the speculative thread works newest first: a course's sets come before the boot's
// backlog). The memory is the speculative thread's translation's (no translation more); a draw that takes one frees it later (vka_sa_release).
enum { GSM_CAP = 4096 };
static sa_job* g_gsm[GSM_CAP]; static _Atomic uint64_t g_gsm_slot[GSM_CAP]; static uint64_t g_gsm_tset[GSM_CAP]; static int g_ngsm;   // (under g_sa_mu) the kept ones, their slots and set times side by side (scanned)
static uint64_t g_gsm_bytes;                                                              // (under g_sa_mu)
static _Atomic int g_gsm_live;                                                            // g_ngsm, read without the lock
enum { GSM_C_KEPT, GSM_C_TAKEN, GSM_C_NOT, GSM_C_OUT, GSM_C_REFUSED, GSM_C_N };   // kept; taken by their draws; not their draws'; put out for a newer set; not kept (older than all)
static _Atomic uint64_t g_gsm_c[GSM_C_N];
static int gsm_max(void) { const int v = VKA_ENV("DM_VK_SHADER_GENERIC_SMALL", 4096); return v < 0 ? 0 : v > GSM_CAP ? GSM_CAP : v; }
// (first-view) The room the kept compute translations (csk_keep) take is this table's: what they hold comes off it, down to half of it
static uint64_t g_csk_bytes;   // (under g_sa_mu)
static uint64_t gsm_max_bytes(void) { const int v = VKA_ENV("DM_VK_SHADER_GENERIC_SMALL_MB", 64); return (uint64_t)(v < 0 ? 0 : v) << 20; }
static uint64_t gsm_room_locked(void) { const uint64_t m = gsm_max_bytes(); return vka_ip_on() ? m : g_csk_bytes < m / 2 ? m - g_csk_bytes : m / 2; }
static void gsm_unlist_locked(int k) {   // (caller holds g_sa_mu) entry k out of the table; the table's reference is the caller's now
    sa_job* j = g_gsm[k];
    g_gsm_bytes -= j->gbytes;
    sa_ver_begin();   // (sa-lock: g_gsm_slot is read without the lock, sa_maybe)
    g_gsm[k] = g_gsm[--g_ngsm]; atomic_store_explicit(&g_gsm_slot[k], atomic_load_explicit(&g_gsm_slot[g_ngsm], memory_order_relaxed), memory_order_relaxed); g_gsm_tset[k] = g_gsm_tset[g_ngsm];
    atomic_store_explicit(&g_gsm_live, g_ngsm, memory_order_relaxed);
    sa_ver_end();
    j->glisted = 0;
}
static void csk_clear_locked(void);
static void gsm_clear(void) {   // (vk-shafree, the game stopping) every small one out of the table, freed by this thread at sa_unlock
    sa_lock();
    while (g_ngsm) { sa_job* j = g_gsm[g_ngsm - 1]; gsm_unlist_locked(g_ngsm - 1); sa_unref_locked(j); }
    csk_clear_locked();
    sa_unlock();
}
// (EglantinePS5, spec-keep) The table's entries are packed. An adventure game (run 413c) threw away what it needed later: 350 vertex and pixel shaders of 40 KiB of code and more were
// translated as the game set them (10 s of CPU), but only those of 65536 words and more were kept, 6 of them; 5b7c872c170b9e6b (52352 words), translated at 41.6 s, was translated
// again at its draw at 412.9 s with the replay waiting. An entry is a copy of the job without its draw state, its SPIR-V and code area as one zstd block (level 1: ~0.7 ms for 250 KiB,
// about a fourth of the size); the draw that takes it opens a copy of its own (~0.2 ms against 7-30 ms of translating)
size_t ZSTD_compress(void* dst, size_t dst_cap, const void* src, size_t src_size, int level);
size_t ZSTD_decompress(void* dst, size_t dst_cap, const void* src, size_t src_size);
size_t ZSTD_compressBound(size_t n);
unsigned ZSTD_isError(size_t code);
static sa_job* gsm_copy(const sa_job* j) {   // j without its SPIR-V, code area and draw state
    sa_job* c = calloc(1, offsetof(sa_job, d));
    if (!c) return NULL;
    // (field by field: j's queue links, state and references change under g_sa_mu meanwhile)
    c->slot = j->slot; c->key = j->key; c->data = j->data; c->control = j->control; c->ncode = j->ncode; c->st = j->st; c->gl_depth = j->gl_depth; c->ok = 1;
    c->vin_types = j->vin_types; c->prim_inputs = j->prim_inputs;
    c->t_add = j->t_add; c->t_done = j->t_done; c->assume = j->assume; c->gen = 1; c->predicted = j->predicted; c->tq = j->tq; c->state = SA_DONE; c->refs = 1;
    c->o = j->o; c->o.spirv = NULL; c->o.descs = NULL; c->o.vs_spirv = NULL; c->o.vs_words = 0;
    const size_t nd = (size_t)j->o.desc_count * sizeof *j->o.descs;
    c->o.descs = malloc(nd ? nd : 1); c->log = j->log_n ? malloc(j->log_n) : NULL;
    if (!c->o.descs || (j->log_n && !c->log)) { free(c->o.descs); free(c->log); free(c); return NULL; }
    if (nd) memcpy(c->o.descs, j->o.descs, nd);
    if (j->log_n) memcpy(c->log, j->log, j->log_n);
    c->log_n = c->log_cap = j->log_n;
    return c;
}
// (first-view; DM_VK_SPEC_PACK, live, default 1; 0: as before) More of them in the same room. In run 421a the table was full from the forest's load on (1627 of 5177 translations, 48 MiB:
// 2750 not kept, 1000 put out again), and of the stages the draws found no translation for afterwards 28 of 28 (410 s), 89 of 110 (292 s) and 18 of 28 (343 s) had been "made
// but not kept". An entry held its SPIR-V about 3.9 times smaller, its code area, and its questions as they were. Now the SPIR-V is rearranged first (nvn_spirv_pack.h: 4.9-6.6 times
// smaller), of the code area only 128 bits of hash stay (the draw's is the game's memory now, which it was compared with anyway: gsm_open), and of the questions those that
// gen_check asks, each once
static int gen_handle_word(const nvn_direct_shader* o, uint32_t bank, uint32_t off);
static void gsm_slim(sa_job* c) {
    uint64_t seen[256] = {0}; size_t to = 0;
    for (size_t at = 0; at + sizeof(sa_ent) <= c->log_n;) {
        sa_ent e; memcpy(&e, c->log + at, sizeof e);
        const size_t n = sizeof e + (e.kind == 1 && e.ok ? ((size_t)e.a + 7) & ~(size_t)7 : 0);
        int drop = 0;
        if (e.kind == 0) drop = gen_handle_word(&c->o, e.a, e.b);
        if (e.kind != 1 && !drop) {
            uint64_t h[2]; spk_hash((const uint8_t*)&e, sizeof e, h); h[0] |= 1;
            uint64_t* const s = &seen[h[1] & 255]; drop = *s == h[0]; *s = h[0];
        }
        if (!drop) { memmove(c->log + to, c->log + at, n); to += n; }
        at += n;
    }
    c->log_n = to;
    uint8_t* const l = to ? realloc(c->log, to) : NULL; if (l) { c->log = l; c->log_cap = to; }
}
static sa_job* gsm_pack(const sa_job* j, const uint8_t* code, uint32_t size) {
    const int spk = j->data && VKA_ENV("DM_VK_SPEC_PACK", 1) > 0;
    const size_t w = j->o.spirv_words * 4, n = spk ? spk_bound(j->o.spirv_words) : w + size, cap = ZSTD_compressBound(n);
    if (!w || !size || j->o.vs_spirv) return NULL;
    sa_job* c = gsm_copy(j);
    uint8_t *raw = c ? malloc(n) : NULL, *z = raw ? malloc(cap) : NULL;
    size_t zn = 0;
    if (z && spk) { spk_put(j->o.spirv, j->o.spirv_words, raw); zn = ZSTD_compress(z, cap, raw, n, 3); spk_hash(code, size, c->chash); c->zspk = 1; gsm_slim(c); }
    else if (z) { memcpy(raw, j->o.spirv, w); memcpy(raw + w, code, size); zn = ZSTD_compress(z, cap, raw, n, 1); }
    free(raw);
    if (!z || ZSTD_isError(zn)) { free(z); if (c) sa_free_now(c); return NULL; }
    void* s = realloc(z, zn);
    c->zip = s ? s : z; c->zip_n = zn; c->ncode = size; c->glisted = c->gsmall = 1;
    c->gbytes = offsetof(sa_job, d) + zn + (uint64_t)j->o.desc_count * sizeof *j->o.descs + c->log_n;
    return c;
}
// Entry g (the caller's reference) as a job a draw or a library can use: its own copy, one reference the caller's; NULL: no memory, or not what was packed
static sa_job* gsm_open(const sa_job* g) {
    const size_t w = g->o.spirv_words * 4, n = g->zspk ? spk_bound(g->o.spirv_words) : w + g->ncode;
    sa_job* c = gsm_copy(g);
    if (g->zspk) {   // (first-view: the code area as the game's memory holds it now, when it is what was translated)
        uint32_t nc = 0; uint8_t* raw = c ? malloc(n) : NULL; uint64_t h[2] = {0, 0};
        if (raw) { c->o.spirv = malloc(w); c->code = rc_copy_code(g->data, g->control, &nc); }
        if (raw && c->code && nc == g->ncode) spk_hash(c->code, nc, h);
        const int ok = raw && c->o.spirv && c->code && nc == g->ncode && h[0] == g->chash[0] && h[1] == g->chash[1] &&
                       ZSTD_decompress(raw, n, g->zip, g->zip_n) == n && spk_get(raw, n, c->o.spirv, g->o.spirv_words);
        free(raw);
        if (!ok) { if (c) sa_free_now(c); return NULL; }
        c->gsmall = 1; c->from = g;
        return c;
    }
    uint8_t* raw = c ? malloc(n) : NULL;
    if (raw) { c->o.spirv = malloc(w); c->code = malloc(g->ncode); }
    const size_t r = raw && c->o.spirv && c->code ? ZSTD_decompress(raw, n, g->zip, g->zip_n) : 0;
    if (!raw || ZSTD_isError(r) || r != n) { free(raw); if (c) sa_free_now(c); return NULL; }
    memcpy(c->o.spirv, raw, w); memcpy(c->code, raw + w, g->ncode);
    free(raw);
    c->gsmall = 1; c->from = g;
    return c;
}
// Entry g's answers are draw state d's (its code area is not looked at: the draw's claim does that with the opened copy)
static int gsm_answers(const sa_job* g, const prog_t* p, unsigned i, int gl_depth, uint32_t prim_inputs, const vka_dstate* d, char* why, size_t whyn) {
    if (p->sd[i].data != g->data || g->gl_depth != gl_depth || prim_inputs || (g->st == 0 && d->vin_types != g->vin_types)) { if (why) snprintf(why, whyn, "its code's address, depth mode or vertex input types"); return 0; }
    return gen_check(g, d, NULL, 0, why, whyn);
}
// ---------- Large vertex shaders made ahead again, as the draws have them (EglantinePS5, shaders ahead; DM_VK_SPEC_AGAIN=N, live, default 192; 0: off; DM_VK_SPEC_WHY, live, default 0) ----------
// an adventure game's pause at ~343 s (every cold run): some 20 vertex shaders of 31,000-36,000 SPIR-V words, 70-110 ms of library each. The game had set them minutes before (the stages
// left to the frame path there: 14 of 16 set over 10 s before, none without a speculative translation), and each had its library made speculatively, for the driver's pipeline cache:
// five of that size take 0.1-0.3 ms at their draws in every run (runs 444-447), the others miss, every time the same ones. So theirs is not the library the draws ask for. A
// speculative translation takes every vertex input as a float and the library no depth clamp; no draw's state is known then. It is not logged which of the two it is
// (the ring of DM_VK_LIB_TRACE_MS has long lost them by then): DM_VK_SPEC_WHY=1 says it at each one's first draw.
// With N: the vertex input types and the depth clamp of the draws that need a vertex shader's translation (any size), and of those the look-ahead meets of large ones, are remembered
// with the inputs the shader reads (its vertex layout), and
// the large vertex shaders not drawn yet are made again as those with the same inputs were met (LV_PER at most each; at most N in a run), by the speculative thread when it has nothing
// else to do. The library goes to the pipeline cache as every speculative one does (nothing in the library map), the translation packed into the small ones' table
// (DM_VK_SHADER_GENERIC_SMALL's room: the entries set longest ago leave for it) under the draw's own slot.
// A wrong guess costs the work alone: a draw takes a kept translation only when its vertex input types are the same and its state answers every question as taken (gsm_answers,
// sa_valid_d), and a library only when the driver finds the draw's own SPIR-V and state under the key
enum { LV_MAX = 2048, LV_ST = 192, LV_PER = 3, LV_WORDS = 24000 };
typedef struct { uint64_t vin, hash; uint8_t clamp; } lv_var;   // vin: the draws' whole vertex input types (the slot's); hash: its SPIR-V's (big_hash), 0 not made
static struct { uint64_t key, data, hash, t; const rc_control* control; uint32_t words, mask; uint8_t drawn, nvar; uint32_t seen; lv_var var[LV_PER]; } g_lv[LV_MAX]; static uint64_t g_lv_key[LV_MAX]; static _Atomic int g_nlv;   // under g_lv_mu; mask: the inputs it reads
static struct { uint64_t vin; uint32_t mask, n; uint8_t clamp; } g_lvs[LV_ST]; static int g_nlvs;   // the states met: by how many draws' look-aheads
static rc_olock g_lv_mu = RC_OLOCK_INIT;
static _Atomic int g_lv_go;                                    // 1: there may be one to make (a state or a shader is new)
static _Atomic unsigned g_lv_made, g_lv_right, g_lv_wrong;     // made again; of those drawn: one of them the draw's vertex input types, none
static int lv_again(void) { return VKA_ENV("DM_VK_SPEC_AGAIN", 192); }
static uint32_t lv_words(void) { const int v = VKA_ENV("DM_VK_SPEC_AGAIN_WORDS", LV_WORDS); return v < 0 ? 0 : (uint32_t)v; }   // (live) vertex shaders of that many SPIR-V words and more
static int lv_why(void) { return VKA_ENV("DM_VK_SPEC_WHY", 0) > 0; }
static void lv_wake(void);   // nvn_recompile.c
static uint64_t lv_read(uint64_t vin, uint32_t mask) {   // of the types those of the inputs the shader reads: only they are in its SPIR-V
    uint64_t v = 0;
    for (int l = 0; l < 32; l++) if (mask >> l & 1) v |= vin & 3ull << (2 * l);
    return v;
}
static int lv_find_locked(uint64_t key) { for (int i = 0, n = atomic_load_explicit(&g_nlv, memory_order_relaxed); i < n; i++) if (g_lv_key[i] == key) return i; return -1; }
// (spec_finish) j: a vertex shader's speculative translation, about to have its library made
static void lv_note(const sa_job* j) {
    if (j->st != 0 || !j->ok || j->vin_types || !j->data || j->o.spirv_words < lv_words() || !nvn2_control(j->control->bytes) || (lv_again() <= 0 && !lv_why())) return;
    const uint64_t h = big_hash(&j->o);
    sl_lock(&g_lv_mu);
    const int n = atomic_load_explicit(&g_nlv, memory_order_relaxed);
    if (n < LV_MAX && lv_find_locked(j->key) < 0) {
        g_lv[n] = (typeof(g_lv[0])){.key = j->key, .data = j->data, .hash = h, .t = j->t_done, .control = j->control, .words = (uint32_t)j->o.spirv_words, .mask = j->o.input_mask};
        g_lv_key[n] = j->key;
        atomic_store_explicit(&g_nlv, n + 1, memory_order_release);
        if (g_nlvs) atomic_store_explicit(&g_lv_go, 1, memory_order_release);   // (the thread that calls this looks before it sleeps)
    }
    sl_unlock(&g_lv_mu);
}
// A draw of a vertex shader that reads the inputs in mask has these types and clamp: 1 = not met before
static int lv_state_locked(uint32_t mask, uint64_t vin, uint8_t clamp) {
    int k = 0;
    while (k < g_nlvs && !(g_lvs[k].mask == mask && g_lvs[k].vin == vin && g_lvs[k].clamp == clamp)) k++;
    if (k < g_nlvs) { g_lvs[k].n++; return 0; }
    if (k == LV_ST) return 0;
    g_lvs[k].vin = vin; g_lvs[k].mask = mask; g_lvs[k].clamp = clamp; g_lvs[k].n = 1; g_nlvs++;
    atomic_store_explicit(&g_lv_go, 1, memory_order_release);
    return 1;
}
// (vka_sa_note) The look-ahead met a draw of vertex shader key in a state new to it
static void lv_met(uint64_t key, const vka_dstate* d) {
    if (!atomic_load_explicit(&g_nlv, memory_order_acquire) || lv_again() <= 0) return;
    int fresh = 0;
    sl_lock(&g_lv_mu);
    const int i = lv_find_locked(key);
    if (i >= 0) {
        g_lv[i].drawn = 1;   // (its own jobs of the look-ahead make what it needs from now on)
        fresh = lv_state_locked(g_lv[i].mask, d->vin_types, d->depth_clamp != 0);
    }
    sl_unlock(&g_lv_mu);
    if (fresh) lv_wake();
}
// The next one to make: the state met most often for the inputs an undrawn shader reads, not made for it yet. 0: none
typedef struct { uint64_t key, data, vin; const rc_control* control; int i, v; uint8_t clamp, lib; } lv_job;
static int lv_pick(lv_job* out) {
    const int most = lv_again();
    int bi = -1, bs = -1;
    sl_lock(&g_lv_mu);
    if (most > 0 && atomic_load_explicit(&g_lv_made, memory_order_relaxed) < (unsigned)most)
        for (int i = atomic_load_explicit(&g_nlv, memory_order_relaxed); i-- > 0;) {   // (the newest first among equals)
            if (g_lv[i].drawn || g_lv[i].nvar >= LV_PER || g_lv[i].seen == (uint32_t)g_nlvs) continue;   // (seen: nothing for it among that many states)
            int any = 0;
            for (int s = 0; s < g_nlvs; s++) {
                if (g_lvs[s].mask != g_lv[i].mask || (!g_lvs[s].vin && !g_lvs[s].clamp)) continue;   // (no types, no clamp: the first one's)
                int had = 0; for (int v = 0; v < g_lv[i].nvar; v++) had |= lv_read(g_lv[i].var[v].vin ^ g_lvs[s].vin, g_lv[i].mask) == 0 && g_lv[i].var[v].clamp == g_lvs[s].clamp;
                any |= !had;
                if (!had && (bs < 0 || g_lvs[s].n > g_lvs[bs].n)) { bi = i; bs = s; }
            }
            if (!any) g_lv[i].seen = (uint32_t)g_nlvs;
        }
    if (bi >= 0) {
        const int lib = lv_read(g_lvs[bs].vin, g_lv[bi].mask) || g_lvs[bs].clamp;   // (else the first library is this one's: only its translation is another slot's)
        *out = (lv_job){g_lv[bi].key, g_lv[bi].data, g_lvs[bs].vin, g_lv[bi].control, bi, g_lv[bi].nvar, g_lvs[bs].clamp, (uint8_t)lib};
        g_lv[bi].var[g_lv[bi].nvar++] = (lv_var){g_lvs[bs].vin, 0, g_lvs[bs].clamp};
        atomic_fetch_add_explicit(&g_lv_made, 1, memory_order_relaxed);
    } else atomic_store_explicit(&g_lv_go, 0, memory_order_release);
    sl_unlock(&g_lv_mu);
    return bi >= 0;
}
static void lv_made(const lv_job* q, uint64_t hash) { sl_lock(&g_lv_mu); if (q->i < atomic_load_explicit(&g_nlv, memory_order_relaxed) && g_lv[q->i].key == q->key) g_lv[q->i].var[q->v].hash = hash; sl_unlock(&g_lv_mu); }
// A draw's translation of vertex shader key is there (rc_new's own, or a job's, sa_take; how): what became of the ones made ahead
static void lp_drawn(uint64_t key, const nvn_direct_shader* o, const char* how);
static void lv_drawn(uint64_t key, int st, const nvn_direct_shader* o, uint64_t vin, const char* how) {
    if (st == 1) { lp_drawn(key, o, how); return; }   // (resort-ahead)
    const int why = st == 0 && o->spirv_words >= lv_words() && lv_why();
    if (st != 0 || (!why && lv_again() <= 0)) return;
    const uint64_t h = why ? big_hash(o) : 0;
    typeof(g_lv[0]) e; int same = 0, fresh = 0;
    sl_lock(&g_lv_mu);
    const int i = o->spirv_words >= lv_words() ? lv_find_locked(key) : -1;
    if (i >= 0) { g_lv[i].drawn = 1; e = g_lv[i]; }
    if (t_draw && lv_again() > 0) fresh = lv_state_locked(o->input_mask, vin, t_draw->depth_clamp != 0);
    sl_unlock(&g_lv_mu);
    if (fresh) lv_wake();
    if (i >= 0 && e.nvar) {
        for (int v = 0; v < e.nvar; v++) same |= e.var[v].hash && lv_read(e.var[v].vin, e.mask) == lv_read(vin, e.mask);
        atomic_fetch_add_explicit(same ? &g_lv_right : &g_lv_wrong, 1, memory_order_relaxed);
    }
    static _Atomic int nl; if (!why || atomic_fetch_add(&nl, 1) >= 256) return;
    const uint64_t now = now_ns(), ts = big_set_t(key);
    char a[64] = "not noted when", b[200] = "no speculative translation of it noted", c[360] = ""; size_t q = 0;
    if (ts) snprintf(a, sizeof a, "%.1f s before", (now - ts) / 1e9);
    if (i >= 0) snprintf(b, sizeof b, "its speculative one %.1f s before (all inputs floats, no depth clamp): %s, %u words", (now - e.t) / 1e9, e.hash == h ? "the SAME SPIR-V" : "another SPIR-V", e.words);
    for (int v = 0; i >= 0 && v < e.nvar && q < sizeof c; v++)
        q += (size_t)snprintf(c + q, sizeof c - q, "; made again for input types %#llx, depth clamp %d: %s", (unsigned long long)e.var[v].vin, e.var[v].clamp, !e.var[v].hash ? "not done" : e.var[v].hash == h ? "the SAME SPIR-V" : "another SPIR-V");
    VLOG("large vertex shader %016llx (%zu SPIR-V words) first drawn, translated %s: set by the game %s; reads inputs %#x, the draw's integer ones among them %#llx (all: %#llx), depth clamp %d; %s%s (DM_VK_SPEC_WHY)", (unsigned long long)key,
         (size_t)o->spirv_words, how, a, o->input_mask, (unsigned long long)lv_read(vin, o->input_mask), (unsigned long long)vin, t_draw ? t_draw->depth_clamp != 0 : -1, b, c);
}

// ---------- Pixel shaders made ahead with the texture types their draws had (EglantinePS5, resort-ahead; DM_VK_SPEC_AGAIN_PS=N, live, default 400; 0: off) ----------
// a sports game and a team shooter's successor compile pixel shaders of ~27,000-34,000 words on the frame path (50-70 ms each) whose speculative library was there: "differs in module,
// layout", the draw's 19 or 33 words longer, the same two numbers in every run and both games. Taken to be a texture descriptor (from the code and the sizes; DM_VK_SPEC_WHY=1 tells). A texture's size query (textureSize) names no type; the
// translation of a draw asks the bound texture, one without a draw takes the type the shader samples the same handle with (KnowsTextureTypes). When the draw's texture has another type
// (or none is bound: 2D), the query gets a descriptor of its own beside the sampling's: one binding more in the layout. (Until that rule every size query was taken as 2D, and the same
// kind of shader was 20 or 37 words SHORTER at its draw, run 422: neither answer is right for all.)
// With the switch: at a pixel shader's first draw the bound type of each such texture is noted by the handle's constant buffer words and the sampled type, and by the sampled type alone.
// From then on a speculative translation takes the type met most often (no work more), and shaders translated before that and not drawn yet are made again when an answer of theirs
// changed: at most N in a run, LP_VAR a shader, those of DM_VK_SPEC_AGAIN_PS_WORDS (live, default 8000) SPIR-V words and more; by the speculative thread, one after every LP_EVERY of
// its other jobs or when it has none. A guess is logged as the question's answer (kind 7), so a draw takes a kept translation only when its texture IS of that type (gen_check); the
// library goes to the pipeline cache, where only the draw's own SPIR-V, layout and state find it. Counters: the "pixel shaders' texture types" line
static uint64_t g_lp_key[LP_MAX];   // (all under g_lv_mu)
static struct { uint64_t data, hash, t; const rc_control* control; uint32_t words, gen; uint8_t drawn, n, nvar, over; lp_q q[LP_Q]; uint8_t var[LP_VAR][LP_Q]; uint64_t vhash[LP_VAR]; } g_lp[LP_MAX]; static _Atomic int g_nlp;
static struct { uint32_t a, b, c; uint8_t s, used; uint16_t n[LP_T]; } g_lpr[LP_ROWS];
static uint32_t g_lpm[LP_T][LP_T]; static uint32_t g_lp_gen = 1;   // [sampled][bound]; moves when an answer changes
static _Atomic int g_lp_go;
enum { LP_C_DRAWN, LP_C_FIRST, LP_C_AGAIN, LP_C_WRONG, LP_C_MADE, LP_C_GUESS, LP_C_N };   // drawn, of the ones noted; the first translation's types right; one's made again; none's; made again; first translations with another type than sampled
static _Atomic unsigned g_lp_c[LP_C_N];
static int lp_most(void) { return VKA_ENV("DM_VK_SPEC_AGAIN_PS", 400); }
static uint32_t lp_words(void) { const int v = VKA_ENV("DM_VK_SPEC_AGAIN_PS_WORDS", 8000); return v < 0 ? 0 : (uint32_t)v; }
static int lp_target(int t) { return t < 0 ? 1 : t == 6 ? 4 : t == 5 || t > 10 ? 1 : t; }   // (as gen_tex_answer)
static int lp_row_locked(uint32_t a, uint32_t b, uint32_t c, uint8_t s, int add) {
    const uint64_t h = ((a * 0x9E3779B97F4A7C15ull ^ b) * 0x9E3779B97F4A7C15ull ^ (uint64_t)c << 8 ^ s) * 0x9E3779B97F4A7C15ull;
    for (unsigned i = (unsigned)(h >> 54) & (LP_ROWS - 1), k = 0; k < 24; k++, i = (i + 1) & (LP_ROWS - 1)) {
        if (g_lpr[i].used) { if (g_lpr[i].a == a && g_lpr[i].b == b && g_lpr[i].c == c && g_lpr[i].s == s) return (int)i; continue; }
        if (!add) return -1;
        g_lpr[i].used = 1; g_lpr[i].a = a; g_lpr[i].b = b; g_lpr[i].c = c; g_lpr[i].s = s;
        return (int)i;
    }
    return -1;
}
static uint8_t lp_answer_locked(uint32_t a, uint32_t b, uint32_t c, uint8_t s) {   // the type to take: the handle's most frequent one, else the sampled type's, else the sampled type
    const int r = lp_row_locked(a, b, c, s, 0); int best = s;
    if (r >= 0) { for (int t = 0; t < LP_T; t++) if (g_lpr[r].n[t] > g_lpr[r].n[best]) best = t; }
    else for (int t = 0; t < LP_T; t++) if (g_lpm[s][t] > g_lpm[s][best]) best = t;
    return (uint8_t)best;
}
static void lp_met_locked(uint32_t a, uint32_t b, uint32_t c, uint8_t s, uint8_t t) {
    const uint8_t was = lp_answer_locked(a, b, c, s); uint32_t *const m = g_lpm[s]; int mb = s, ma = s;
    for (int k = 0; k < LP_T; k++) if (m[k] > m[mb]) mb = k;
    m[t]++;
    for (int k = 0; k < LP_T; k++) if (m[k] > m[ma]) ma = k;
    const int r = lp_row_locked(a, b, c, s, 1);
    if (r >= 0 && g_lpr[r].n[t] < 0xffff) g_lpr[r].n[t]++;
    if (ma != mb || lp_answer_locked(a, b, c, s) != was) { g_lp_gen++; atomic_store_explicit(&g_lp_go, 1, memory_order_release); }
}
static uint32_t lp_assume(void* ctx, const uint32_t w[6], uint32_t sampled) {
    (void)ctx;
    if ((w[0] | w[3]) > 0xff || sampled >= LP_T) return sampled;
    const uint32_t a = w[0] | w[3] << 8 | (w[2] & 31) << 16 | (w[5] & 31) << 24;   // (gen_note's)
    for (int i = 0; i < t_lp.n; i++) if (t_lp.q[i].a == a && t_lp.q[i].b == w[1] && t_lp.q[i].c == w[4]) return t_lp.q[i].t;   // (one handle, one answer)
    if (t_lp.n == LP_Q) { t_lp.over = 1; return sampled; }
    sl_lock(&g_lv_mu); const uint8_t t = lp_most() > 0 ? lp_answer_locked(a, w[1], w[4], (uint8_t)sampled) : (uint8_t)sampled; sl_unlock(&g_lv_mu);
    t_lp.q[t_lp.n++] = (lp_q){a, w[1], w[4], (uint8_t)sampled, t};
    return t;
}
static int lp_find_locked(uint64_t key) { for (int i = 0, n = atomic_load_explicit(&g_nlp, memory_order_relaxed); i < n; i++) if (g_lp_key[i] == key) return i; return -1; }
// (spec_finish) j: a pixel shader's speculative translation, about to have its library made; its size queries in j->lp (gen_run)
static void lp_note(const sa_job* j) {
    if (j->st != 1 || !j->ok || !j->lp || !j->data || !nvn2_control(j->control->bytes) || (!j->lp->n && j->o.spirv_words < lp_words())) return;
    const uint64_t h = big_hash(&j->o); int guess = 0;
    for (int k = 0; k < j->lp->n; k++) guess |= j->lp->q[k].t != j->lp->q[k].s;
    if (guess) atomic_fetch_add_explicit(&g_lp_c[LP_C_GUESS], 1, memory_order_relaxed);
    sl_lock(&g_lv_mu);
    const int n = atomic_load_explicit(&g_nlp, memory_order_relaxed);
    if (n < LP_MAX && lp_find_locked(j->key) < 0) {
        g_lp_key[n] = j->key; memset(&g_lp[n], 0, sizeof g_lp[n]);
        g_lp[n].data = j->data; g_lp[n].hash = h; g_lp[n].t = j->t_done; g_lp[n].control = j->control; g_lp[n].words = (uint32_t)j->o.spirv_words; g_lp[n].n = (uint8_t)j->lp->n; g_lp[n].over = (uint8_t)j->lp->over;
        memcpy(g_lp[n].q, j->lp->q, sizeof g_lp[n].q);
        atomic_store_explicit(&g_nlp, n + 1, memory_order_release);
        if (j->lp->n) atomic_store_explicit(&g_lp_go, 1, memory_order_release);   // (an answer may have changed since its translation)
    }
    sl_unlock(&g_lv_mu);
}
// The next pixel shader to make again: an answer of its first translation (and of the ones made again) is not the one to take now. The newest first. 0: none
typedef struct { uint64_t key, data; const rc_control* control; int i, v; } lp_job;
static int lp_pick(lp_job* out) {
    int got = 0;
    atomic_store_explicit(&g_lp_go, 0, memory_order_release);
    if (lp_most() <= 0 || atomic_load(&g_lp_c[LP_C_MADE]) >= (unsigned)lp_most()) return 0;
    for (int at = atomic_load_explicit(&g_nlp, memory_order_acquire); at > 0 && !got; at -= 128) {   // (128 at a time: a draw may wait for the lock)
        sl_lock(&g_lv_mu);
        for (int i = at - 1; i >= 0 && i >= at - 128 && !got; i--) {
            if (g_lp[i].drawn || !g_lp[i].n || g_lp[i].nvar >= LP_VAR || g_lp[i].gen == g_lp_gen || g_lp[i].words < lp_words()) continue;
            uint8_t v[LP_Q] = {0}; int same = 1;
            for (int k = 0; k < g_lp[i].n; k++) { v[k] = lp_answer_locked(g_lp[i].q[k].a, g_lp[i].q[k].b, g_lp[i].q[k].c, g_lp[i].q[k].s); same &= v[k] == g_lp[i].q[k].t; }
            for (int m = 0; m < g_lp[i].nvar; m++) same |= !memcmp(g_lp[i].var[m], v, LP_Q);
            g_lp[i].gen = g_lp_gen;
            if (same) continue;
            memcpy(g_lp[i].var[g_lp[i].nvar], v, LP_Q); g_lp[i].vhash[g_lp[i].nvar] = 0;
            *out = (lp_job){g_lp_key[i], g_lp[i].data, g_lp[i].control, i, g_lp[i].nvar++}; got = 1;
        }
        sl_unlock(&g_lv_mu);
    }
    if (got) { atomic_fetch_add(&g_lp_c[LP_C_MADE], 1); atomic_store_explicit(&g_lp_go, 1, memory_order_release); }   // (looked again after it)
    return got;
}
// What was made again (its answers as the translation took them, an answer may have moved meanwhile)
static void lp_made(const lp_job* q, const sa_job* j) {
    const uint64_t h = big_hash(&j->o);
    sl_lock(&g_lv_mu);
    if (q->i < atomic_load_explicit(&g_nlp, memory_order_relaxed) && g_lp_key[q->i] == q->key) {
        g_lp[q->i].vhash[q->v] = h;
        for (int k = 0; k < g_lp[q->i].n; k++) for (int m = 0; j->lp && m < j->lp->n; m++)
            if (j->lp->q[m].a == g_lp[q->i].q[k].a && j->lp->q[m].b == g_lp[q->i].q[k].b && j->lp->q[m].c == g_lp[q->i].q[k].c) g_lp[q->i].var[q->v][k] = j->lp->q[m].t;
    }
    sl_unlock(&g_lv_mu);
}
static void lp_line(const char* at) {
    VLOG("pixel shaders' texture types (DM_VK_SPEC_AGAIN_PS), %s: %d noted, %u made again, %u first translated with a type met at draws; of %u drawn since: the first translation's types right %u, one's made again %u, none's %u",
         at, atomic_load(&g_nlp), atomic_load(&g_lp_c[LP_C_MADE]), atomic_load(&g_lp_c[LP_C_GUESS]), atomic_load(&g_lp_c[LP_C_DRAWN]), atomic_load(&g_lp_c[LP_C_FIRST]), atomic_load(&g_lp_c[LP_C_AGAIN]), atomic_load(&g_lp_c[LP_C_WRONG]));
}
// (lv_drawn) A draw's translation of pixel shader key is there: the types its textures have at t_draw
static void lp_drawn(uint64_t key, const nvn_direct_shader* o, const char* how) {
    const int why = o->spirv_words >= lp_words() && lv_why();
    if (!t_draw || (lp_most() <= 0 && !why)) return;
    typeof(g_lp[0]) e;
    sl_lock(&g_lv_mu);
    const int i = lp_find_locked(key);
    if (i >= 0) { e = g_lp[i]; g_lp[i].drawn = 1; }
    sl_unlock(&g_lv_mu);
    uint8_t now[LP_Q] = {0}; char w[400] = ""; size_t q = 0; int first = 0, again = 0;
    if (i >= 0 && !e.drawn) {
        rc_ctx* x = e.n ? calloc(1, sizeof *x) : NULL;
        if (x) { x->d = t_draw; x->st = 1; x->control = e.control; }
        first = 1;
        for (int k = 0; x && k < e.n; k++) {
            const uint32_t b1 = e.q[k].a & 0xff, b2 = e.q[k].a >> 8 & 0xff, h = rc_cbuf(x, b1, e.q[k].b) << (e.q[k].a >> 16 & 31) | rc_cbuf(x, b2, e.q[k].c) << (e.q[k].a >> 24 & 31);
            const int id = (int)(h & 0xfffff); int t = -1, f = -1;
            if (id) vka_tex_id_info(id, &t, &f);
            now[k] = (uint8_t)lp_target(t); first &= now[k] == e.q[k].t;
            if (why && q < sizeof w) q += (size_t)snprintf(w + q, sizeof w - q, "%sc%u + %#x sampled as target %u, taken as %u, is %s%u", k ? "; " : "", b1, e.q[k].b, e.q[k].s, e.q[k].t, id && t >= 0 ? "" : "not bound: ", now[k]);
        }
        for (int m = 0; m < e.nvar; m++) again |= e.vhash[m] && !memcmp(e.var[m], now, LP_Q);
        if (x && lp_most() > 0) { sl_lock(&g_lv_mu); for (int k = 0; k < e.n; k++) lp_met_locked(e.q[k].a, e.q[k].b, e.q[k].c, e.q[k].s, now[k]); sl_unlock(&g_lv_mu); if (atomic_load(&g_lp_go)) lv_wake(); }
        free(x);
        if (e.n) {
            atomic_fetch_add(&g_lp_c[first ? LP_C_FIRST : again ? LP_C_AGAIN : LP_C_WRONG], 1);
            const unsigned n = atomic_fetch_add(&g_lp_c[LP_C_DRAWN], 1) + 1;
            if (!(n & (n - 1)) || n % 128 == 0) lp_line("so far");
        }
    }
    static _Atomic int nl; if (!why || (i >= 0 && e.drawn) || atomic_fetch_add(&nl, 1) >= 384) return;
    const uint64_t h = big_hash(o), nw = now_ns(), ts = big_set_t(key); uint32_t nctl = 0, ncode = 0; const rc_control* const ctl = i >= 0 ? e.control : NULL;
    if (ctl) nvn_ctl_lens(ctl->bytes, &nctl, &ncode);
    char a[48] = "not noted when", b[200] = "no speculative translation of it noted", c[160] = "";
    if (ts) snprintf(a, sizeof a, "%.1f s before", (nw - ts) / 1e9);
    if (i >= 0) snprintf(b, sizeof b, "its speculative one %.1f s before: %s, %u words", (nw - e.t) / 1e9, e.hash == h ? "the SAME SPIR-V" : "another SPIR-V", e.words);
    q = 0; for (int m = 0; i >= 0 && m < e.nvar; m++) q += (size_t)snprintf(c + q, sizeof c - q, "; made again: %s", !e.vhash[m] ? "not done" : e.vhash[m] == h ? "the SAME SPIR-V" : "another SPIR-V");
    VLOG("large pixel shader %016llx (%zu SPIR-V words, %u KiB of code) first drawn, translated %s: set by the game %s; %s%s; size queries: %s%s (DM_VK_SPEC_WHY)", (unsigned long long)key, (size_t)o->spirv_words, ncode >> 10, how, a, b, c,
         w[0] ? w : "none", i >= 0 && e.over ? " and more" : "");
}

// The shaders whose speculative translation was made in this run (for the lines alone): open addressing, never emptied
enum { SPT_N = 32768 };
static _Atomic uint64_t g_spt[SPT_N];
static int spt_look(uint64_t key, int note) {   // 1: it was
    for (unsigned i = (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 49) & (SPT_N - 1), k = 0; k < 32; k++, i = (i + 1) & (SPT_N - 1)) {
        uint64_t e = atomic_load_explicit(&g_spt[i], memory_order_relaxed);
        if (e == key) return 1;
        if (e) continue;
        if (!note) return 0;
        if (atomic_compare_exchange_strong(&g_spt[i], &e, key) || e == key) return 1;
    }
    return 0;
}
// The stages a draw's claim left to the frame path: by how long ago the game set the shader (not noted; under 50 ms, 200 ms, 1 s, 10 s; longer) and what became of its speculative
// translation (none made yet; made, and not kept any more; kept, its answers not the draw's)
static _Atomic uint64_t g_left_c[6][3];
static _Atomic uint64_t g_left_vin;   // (first-view) of them vertex shaders whose draw retypes their inputs (integer ones: another translation than the speculative one, never looked for)
static void left_note(uint64_t key, int refused, int vin) {
    if (vin) atomic_fetch_add_explicit(&g_left_vin, 1, memory_order_relaxed);
    const uint64_t t = big_set_t(key), age = t ? (now_ns() - t) / 1000000ull : 0;
    atomic_fetch_add_explicit(&g_left_c[!t ? 0 : age < 50 ? 1 : age < 200 ? 2 : age < 1000 ? 3 : age < 10000 ? 4 : 5][refused ? 2 : spt_look(key, 0)], 1, memory_order_relaxed);
}
// The kept one of slot with a reference for the caller (sa_unref), NULL none
static sa_job* gen_get_locked(uint64_t slot) {
    for (int k = 0; k < g_ngen; k++) if (g_gen[k]->slot == slot) { g_gen[k]->refs++; return g_gen[k]; }
    for (int k = 0; k < g_ngsm; k++) if (atomic_load_explicit(&g_gsm_slot[k], memory_order_relaxed) == slot) { g_gsm[k]->refs++; return g_gsm[k]; }   // (first-encounter: the small ones)
    return NULL;
}
// (sa-lock) Slot may be listed (1) in the job table (tab) or among the kept speculative translations (!tab); 0 = it is not, known without g_sa_mu (the tables
// did not change during the look: g_sa_ver)
static _Atomic uint64_t g_sa_maybe_c[2];   // looks answered without the lock, looks that took it
static int sa_maybe(uint64_t slot, int tab) {
    for (int tries = 0; tries < 4; tries++) {
        const uint64_t v = atomic_load_explicit(&g_sa_ver, memory_order_acquire);
        if (v & 1) { ol_pause(); continue; }
        int found = 0;
        if (tab) {
            int n = atomic_load_explicit(&g_sa_live, memory_order_relaxed); if (n > SA_TAB) n = SA_TAB;
            for (int k = 0; k < n && !found; k++) found = atomic_load_explicit(&g_sa_tab_slot[k], memory_order_relaxed) == slot;
        } else {
            int n = atomic_load_explicit(&g_gen_live, memory_order_relaxed); if (n > GEN_MAX) n = GEN_MAX;
            for (int k = 0; k < n && !found; k++) found = atomic_load_explicit(&g_gen_slot[k], memory_order_relaxed) == slot;
            n = atomic_load_explicit(&g_gsm_live, memory_order_relaxed); if (n > GSM_CAP) n = GSM_CAP;
            for (int k = 0; k < n && !found; k++) found = atomic_load_explicit(&g_gsm_slot[k], memory_order_relaxed) == slot;
        }
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&g_sa_ver, memory_order_relaxed) == v) { if (!found) atomic_fetch_add_explicit(&g_sa_maybe_c[0], 1, memory_order_relaxed); return found; }
    }
    return 1;   // (the tables changing meanwhile: asked under the lock)
}
static sa_job* gen_get(uint64_t slot) {
    if (!sa_maybe(slot, 0)) return NULL;   // (sa-lock: not kept, known without the lock)
    atomic_fetch_add_explicit(&g_sa_maybe_c[1], 1, memory_order_relaxed);
    sa_lock(); sa_job* j = gen_get_locked(slot); sa_unlock();
    return j;
}
// j out of the kept ones (a draw took it, or it cannot be made into a shader): the table's reference given back
static sa_job *g_sa_ehead, *g_sa_etail;   // (early-translate) early jobs not started (under g_sa_mu): the workers take them before any other job
static void gen_remove_locked(sa_job* j) {   // (caller holds g_sa_mu and a reference of its own)
    if (j->gsmall) {   // (first-encounter: one of the small ones)
        for (int k = 0; k < g_ngsm; k++) if (g_gsm[k] == j || (j->from && g_gsm[k] == j->from && g_gsm[k]->slot == j->slot)) { j = g_gsm[k]; gsm_unlist_locked(k); sa_unref_locked(j); break; }
        return;
    }
    for (int k = 0; k < g_ngen; k++) if (g_gen[k] == j) {
        sa_ver_begin();
        g_gen[k] = g_gen[--g_ngen]; atomic_store_explicit(&g_gen_slot[k], g_gen[k]->slot, memory_order_relaxed); atomic_store_explicit(&g_gen_live, g_ngen, memory_order_relaxed);
        sa_ver_end();
        if (j->early && j->state == SA_QUEUED) sa_unqueue(&g_sa_ehead, &g_sa_etail, j);   // (an early job no worker started: never translated)
        j->glisted = 0;
        sa_unref_locked(j); break;
    }
}
static void gen_remove(sa_job* j) { sa_lock(); gen_remove_locked(j); sa_unlock(); }
// (spec-keep) slot's stage is made for a draw now: no other draw asks for its packed copy
static void gsm_drop(uint64_t slot) {
    if (!sa_maybe(slot, 0)) return;
    sa_lock();
    for (int k = 0; k < g_ngsm; k++) if (g_gsm[k]->slot == slot) { sa_job* const j = g_gsm[k]; gsm_unlist_locked(k); sa_unref_locked(j); break; }
    sa_unlock();
}
// spec_one, after gen_translate and before the library: j kept for its draw when it is one to hand (the switch, its size, a vertex or pixel shader, every
// question kept). 1 = kept (its library is to be kept too); the caller's reference stays the caller's
static int gsm_keep(sa_job* j, const uint8_t* code, uint32_t size);
static int gen_keep(sa_job* j, const uint8_t* code, uint32_t size) {
    const int n = gen_words();
    if (!j->early && n > 0 && j->ok && j->o.spirv_words < (size_t)n) { gsm_keep(j, code, size); return 0; }   // (first-encounter: a small one; its library is not kept)
    if (j->early && n > 0 && j->ok && j->o.spirv_words < (size_t)n) gsm_keep(j, code, size);   // (spec-keep: out of g_gen below, a packed copy stays for its draw)
    if (n <= 0 || !j->ok || j->log_over || (j->st != 0 && j->st != 1) || j->o.spirv_words < (size_t)n || !vka_sa_on()) { if (j->early) gen_remove(j); return 0; }
    if (j->early) {   // (early-translate: in g_gen with its own code since it was queued, unless a draw took it meanwhile)
        sa_lock(); const int listed = j->glisted; sa_unlock();
        if (listed) sa_count(SA_C_GEN_KEPT, 1);
        return listed;
    }
    uint8_t* copy = malloc(size ? size : 1);
    if (!copy) return 0;
    memcpy(copy, code, size);
    sa_lock();
    int dup = g_ngen >= GEN_MAX;
    for (int k = 0; k < g_ngen && !dup; k++) dup = g_gen[k]->slot == j->slot;
    if (!dup) {
        j->code = copy; j->ncode = size; j->refs++; j->glisted = 1;
        sa_ver_begin(); atomic_store_explicit(&g_gen_slot[g_ngen], j->slot, memory_order_relaxed); g_gen[g_ngen++] = j; atomic_store_explicit(&g_gen_live, g_ngen, memory_order_relaxed); sa_ver_end();
    }
    sa_unlock();
    if (dup) { free(copy); return 0; }
    sa_count(SA_C_GEN_KEPT, 1);
    return 1;
}
// (first-encounter) A speculative translation j of a vertex or pixel shader under DM_VK_SHADER_GENERIC_WORDS: a packed copy of it (gsm_pack) kept in the small ones' table: 1 = kept.
// The caller's reference stays the caller's. An early job (40 KiB of code and more) is kept with DM_VK_SPEC_EARLY_KEEP (live, default 1) also where the others are not
// (DM_VK_SHADER_GENERIC_SMALL=0)
static int gsm_keep(sa_job* j, const uint8_t* code, uint32_t size) {
    const int early = j->early && VKA_ENV("DM_VK_SPEC_EARLY_KEEP", 1) > 0;
    const int small = gsm_max(), max = early && small < 512 ? 512 : small;
    if (max <= 0 || j->gkept || !j->ok || j->log_over || (j->st != 0 && j->st != 1) || !vka_sa_on() || vka_stopping()) return 0;
    if (!sa_reap_start()) return 0;   // (vk-shafree empties the table when the game stops: none kept without it)
    j->gkept = 1;
    sa_job* const c = gsm_pack(j, code, size);
    if (!c) return 0;
    const uint64_t bytes = c->gbytes; uint64_t cap = 0;
    uint64_t tset = j->tset ? j->tset : big_set_t(j->key);   // (j->tset: made again, lv_run)
    if (!tset) tset = j->t_done ? j->t_done : now_ns();
    c->tset = tset;
    sl_lock(&g_mu); const int made = rc_find(&g_sh, j->slot) != NULL; sl_unlock(&g_mu);   // (a draw has the stage already)
    sa_job* out[8]; int nout = 0, kept = 0;
    sa_lock();
    cap = gsm_room_locked();
    int dup = made || bytes > cap / 4 || (j->early && !j->glisted);   // (a quarter of the room at most; an early job a draw took meanwhile)
    for (int k = 0; k < g_ngsm && !dup; k++) dup = atomic_load_explicit(&g_gsm_slot[k], memory_order_relaxed) == j->slot;
    for (int k = 0; k < g_ngen && !dup; k++) dup = g_gen[k] != j && g_gen[k]->slot == j->slot;
    // (room: the entries whose shaders the game set longest ago go, while they are older than this one; at most 8 at a time)
    while (!dup && nout < 8 && g_ngsm && (g_ngsm >= max || g_gsm_bytes + bytes > cap)) {
        int o = 0;
        for (int k = 1; k < g_ngsm; k++) if (g_gsm_tset[k] < g_gsm_tset[o]) o = k;
        if (g_gsm_tset[o] >= tset) break;
        out[nout++] = g_gsm[o]; gsm_unlist_locked(o);
    }
    if (!dup && g_ngsm < max && g_ngsm < GSM_CAP && g_gsm_bytes + bytes <= cap && atomic_load(&g_sa_reap_up) > 0 && !vka_stopping()) {
        if (j->early) gen_remove_locked(j);   // (its place there for the next one, GEN_MAX: "no room" 57 and 39 times in run 413c's loads)
        sa_ver_begin();
        atomic_store_explicit(&g_gsm_slot[g_ngsm], j->slot, memory_order_relaxed); g_gsm_tset[g_ngsm] = tset; g_gsm[g_ngsm++] = c; g_gsm_bytes += bytes;
        atomic_store_explicit(&g_gsm_live, g_ngsm, memory_order_relaxed);
        sa_ver_end();
        kept = 1;
    }
    for (int k = 0; k < nout; k++) sa_unref_locked(out[k]);   // (their memory given back at sa_unlock)
    if (!kept) sa_unref_locked(c);
    sa_unlock();
    if (nout) atomic_fetch_add_explicit(&g_gsm_c[GSM_C_OUT], (uint64_t)nout, memory_order_relaxed);
    if (!dup) atomic_fetch_add_explicit(&g_gsm_c[kept ? GSM_C_KEPT : GSM_C_REFUSED], 1, memory_order_relaxed);
    return kept;
}
// ---------- Compute programs' translations made ahead, kept for their dispatches (EglantinePS5, first-view; DM_VK_SPEC_CS_KEEP_MIB, live, default 16; 0: none, as before) ----------
// vk-specbig translates the large compute programs of the code pools and of the game's sets and makes their pipelines, 60-110 s before their first dispatch in run 421a; the
// translation was thrown away and the dispatch made it again, on the replay thread or with it waiting: in the forest's first frames (196.3-197.6 s) thirteen programs of 68747 to 150087 SPIR-V
// words, every one "the SAME SPIR-V", 254 ms of translating on the replay thread and part of its 217 ms of waits for workers there. They were left out because "their trap guards read the words
// themselves": such a word is a question like any other (entry kind 0: its value is compared with the draw's), and what they had beside it, a texture's type taken from
// another instruction, is one now too (kind 7, DM_VK_SPEC_TEXASK: without it none is kept). So a dispatch whose state answers every question as a kept translation took it takes that one.
// A program may have several (DM_VK_SPEC_POINTERS_ALT, DM_VK_SPEC_LEARN_ALT: each took other words as addresses): all are kept, up to CSK_ALT, and the dispatch takes the one
// that is its own; then all of them go. Packed as the small ones (gsm_pack: ~70 KiB for 100,000 words), at most this many MiB, taken from DM_VK_SHADER_GENERIC_SMALL_MB's
// room where that table is on (gsm_room_locked). DM_VK_SHADER_AHEAD_CHECK=1 compares each taken with the dispatch's own translation
enum { CSK_MAX = 8192, CSK_ALT = 4 };
static struct { uint64_t slot, hash; sa_job* j; } g_csk[CSK_MAX]; static _Atomic int g_ncsk;   // (under g_sa_mu; the count read without it)
enum { CSK_C_KEPT, CSK_C_TAKEN, CSK_C_NOT, CSK_C_ROOM, CSK_C_N };   // kept; taken by their dispatches; dispatches none of a program's was right for; no room
static _Atomic uint64_t g_csk_c[CSK_C_N];
static int ctl_same(const rc_control* a, const rc_control* b);
#include "nvn_recompile_ref.inc"   // (DM_VK_CS_REF_MB)
static void csk_out_locked(int k) {
    sa_job* const j = g_csk[k].j; const int n = atomic_load_explicit(&g_ncsk, memory_order_relaxed) - 1;
    g_csk_bytes -= j->gbytes; g_csk[k] = g_csk[n]; atomic_store_explicit(&g_ncsk, n, memory_order_relaxed);
    sa_unref_locked(j);
}
static void csk_clear_locked(void) { for (int n; (n = atomic_load_explicit(&g_ncsk, memory_order_relaxed)) > 0;) csk_out_locked(n - 1); }   // (gsm_clear)
static void csk_drop(uint64_t slot) {   // the program is made for its dispatches now
    if (!atomic_load_explicit(&g_ncsk, memory_order_relaxed)) return;
    sa_lock();
    for (int k = atomic_load_explicit(&g_ncsk, memory_order_relaxed); k-- > 0;) if (g_csk[k].slot == slot) csk_out_locked(k);
    sa_unlock();
}
static void csk_keep(const sa_job* j, const uint8_t* code, uint32_t size) {   // (spec_finish) j: a compute program's translation, the caller's
    const int mib = csk_mib();
    if (mib <= 0 || j->st != 5 || !j->ok || j->log_over || !j->data || !j->predicted || !spec_texask() || !vka_sa_on() || vka_stopping() || !sa_reap_start()) return;
    sa_job* const c = gsm_pack(j, code, size);
    if (!c) return;
    c->gsmall = 0; c->glisted = 0;
    const uint64_t h = big_hash(&j->o);
    int same = 0, dup = 0, ok = 0;
    sa_lock();
    const int n = atomic_load_explicit(&g_ncsk, memory_order_relaxed);
    for (int k = 0; k < n; k++) if (g_csk[k].slot == j->slot) { same++; dup |= g_csk[k].hash == h; }
    if (!dup && same < CSK_ALT && n < CSK_MAX && g_csk_bytes + c->gbytes <= (uint64_t)mib << 20 && atomic_load(&g_sa_reap_up) > 0 && !vka_stopping()) {
        g_csk[n].slot = j->slot; g_csk[n].hash = h; g_csk[n].j = c; g_csk_bytes += c->gbytes; ok = 1;
        atomic_store_explicit(&g_ncsk, n + 1, memory_order_release);
    } else sa_unref_locked(c);
    sa_unlock();
    if (!dup) atomic_fetch_add_explicit(&g_csk_c[ok ? CSK_C_KEPT : CSK_C_ROOM], 1, memory_order_relaxed);
}
// The kept translation of compute program p's stage i that state d's own would be, opened (the caller's reference), or with open 0 only whether there is one (NULL: no; the
// entry itself, no reference: not to be used). *none: 1 when the program has kept ones and none is
static sa_job* csk_find(uint64_t slot, uint64_t key, const rc_control* control, const prog_t* p, unsigned i, int gl_depth, const vka_dstate* d, int open, int* none) {
    *none = 0;
    sa_job* const by_ref = d ? ref_find(slot, key, control, p->sd[i].data, gl_depth, d, open, none) : NULL; if (by_ref || !d || !atomic_load_explicit(&g_ncsk, memory_order_acquire)) return by_ref;
    sa_job* alt[CSK_ALT]; int n = 0;
    sa_lock();
    for (int k = 0, m = atomic_load_explicit(&g_ncsk, memory_order_relaxed); k < m && n < CSK_ALT; k++) if (g_csk[k].slot == slot) { alt[n] = g_csk[k].j; alt[n++]->refs++; }
    sa_unlock();
    if (!n) return NULL;
    sa_job* o = NULL; char why[240] = "";
    for (int k = 0; k < n && !o; k++) {
        const sa_job* const g = alt[k];
        if (g->key != key || g->data != p->sd[i].data || g->gl_depth != gl_depth || !ctl_same(g->control, control)) { snprintf(why, sizeof why, "its code's address, depth mode or control section"); continue; }
        if (!gen_check(g, d, NULL, 0, why, sizeof why)) continue;
        if (!open) o = alt[k];
        else if ((o = gsm_open(g))) { o->gsmall = 0; o->from = NULL; o->control = control; }   // (a code pool's copy of the control section: the same bytes)
        else snprintf(why, sizeof why, "its code area is not what was translated, or no memory");
    }
    sa_lock(); for (int k = 0; k < n; k++) sa_unref_locked(alt[k]); sa_unlock();
    if (o) return o;
    *none = 1;
    static _Atomic int nl; if (open && atomic_fetch_add(&nl, 1) < 32)
        VLOG("shaders ahead: compute shader %016llx: none of the %d translations kept for its dispatch is this one's: %s (the last one's; DM_VK_SPEC_CS_KEEP_MIB)", (unsigned long long)key, n, why);
    return NULL;
}
// spec_one: j's stage library is kept in the library map (DM_VK_SPEC_KEEP_WORDS=N, live, default 65536, 0 = none: a vertex or pixel shader of N words or more)
static int gen_lib_keep(const sa_job* j) {
    const int n = VKA_ENV("DM_VK_SPEC_KEEP_WORDS", 65536);
    return n > 0 && j->ok && (j->st == 0 || j->st == 1) && j->o.spirv_words >= (size_t)n;
}
static int sa_valid_d(sa_job* j, const prog_t* p, unsigned i, int gl_depth, uint32_t prim_inputs, const vka_dstate* d, int check);

// ---------- Large shaders' speculative translations at once (early-translate; DM_VK_SPEC_EARLY_KB, live, default 40; 0 = off) ----------
// The cold runs' last long frames (bench-g1-1p 62.1 s, 135 ms; bench-g2-2p 82.6 s, 185 ms) waited for the translations of vertex shaders of ~217k SPIR-V words
// (7303d6aa2c36a66a, 023f0b582b7902c3: 117-165 ms each) that the game had set only 0.2 s before their first draw: "no speculative translation of it was made". The
// one speculative thread (spec_main; the console has 8 CPUs) takes what the game set last first and makes each shader's library before it takes the next, so in
// a burst of new programs a large shader waited behind the others' translations and libraries; its translation began with the look-ahead of the walk that drew it.
// Now a vertex or pixel shader whose code area has DM_VK_SPEC_EARLY_KB KiB or more (a racing game: 40 KiB takes the 14 of 65536 SPIR-V words or more, 0.5-0.9
// bytes a word, and 7 smaller ones) is not queued for that thread: nvnProgramSetShaders (spec_add) makes its speculative job at once (gen_early: in g_gen, state
// SA_QUEUED, with its own copy of the code) and the shader-ahead workers take such a job before any other; DM_VK_SPEC_EARLY_THREADS workers more (default 1,
// read once, at most 2; named vk-shaspare, so on the PS5's spare core) take nothing else, so one starts although every other worker is inside a library. The
// translation is spec_one's (gen_run: storage rows predicted, questions logged); what spec_one does after it (spec_finish: the library kept in the library map,
// the marks in the file) waits its turn in the workers' library queue, so the next early translation does not wait for a 700 ms library.
// A draw that meets the stage while its early job runs waits for it (early_wait, the worker raised meanwhile, as sa_detach waits for a look-ahead job) and takes
// it when its state answers the job's questions as predicted (sa_valid, as any kept speculative translation); the look-ahead gives such a stage no job of its
// own (gen_ready 2). An early job no worker started when the draw comes is dropped; the look-ahead gave its stage a job of its own, as before. The SPIR-V a draw takes is checked as before (DM_VK_SHADER_AHEAD_CHECK=1 compares each with the draw's own translation).
// The large shaders' first-draw line (big_draw) also says how long the code was in a shader code memory pool before the game set it ("code seen": vka_rc_code_pool,
// from nvnMemoryPoolInitialize of a pool with NVN_MEMORY_POOL_FLAGS_SHADER_CODE).
enum { EARLY_SET = 1, EARLY_CODE = 2 };
// The shader code memory pools the game made (nvnMemoryPoolInitialize with NVN_MEMORY_POOL_FLAGS_SHADER_CODE: mtl_pool_code), by the game's address, and when:
// a pool made again at an address takes its entry's place. cpool_t: when the newest pool over a code area was made (0: in none noted)
enum { CPOOL_MAX = 2048 };
static struct { uint64_t mem, size, t; } g_cpool[CPOOL_MAX]; static _Atomic unsigned g_ncpool;
static pthread_mutex_t g_cpool_mu = PTHREAD_MUTEX_INITIALIZER;
static void cscan_queue(uint64_t mem, uint64_t size, uint64_t t);
void vka_rc_code_pool(const void* mem, uint64_t size) {
    if (!mem || !size || big_words() <= 0) return;
    const uint64_t a = nvn_direct_guest_of((uint64_t)(uintptr_t)mem), t = now_ns();
    pthread_mutex_lock(&g_cpool_mu);
    unsigned n = atomic_load_explicit(&g_ncpool, memory_order_relaxed), k = 0;
    while (k < n && g_cpool[k].mem != a) k++;
    if (k < CPOOL_MAX) {
        g_cpool[k].mem = a; g_cpool[k].size = size; g_cpool[k].t = t;
        if (k == n) atomic_store_explicit(&g_ncpool, n + 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_cpool_mu);
    if (k == n && (n < 8 || !((n + 1) & n)))
        VLOG("recompiler: shader code memory pool %u made: %.0f KiB at %#llx (the large shaders' first-draw lines say how long before the game set them)", n + 1, size / 1024.0, (unsigned long long)a);
    cscan_queue((uint64_t)(uintptr_t)mem, size, t);
}
static uint64_t cpool_t(uint64_t data) {
    if (!data) return 0;
    const uint64_t a = nvn_direct_guest_of(data);
    uint64_t t = 0;
    pthread_mutex_lock(&g_cpool_mu);
    for (unsigned i = 0, n = atomic_load_explicit(&g_ncpool, memory_order_relaxed); i < n; i++) if (a - g_cpool[i].mem < g_cpool[i].size && g_cpool[i].t > t) t = g_cpool[i].t;
    pthread_mutex_unlock(&g_cpool_mu);
    return t;
}
enum { EC_SET, EC_CODE, EC_RAN, EC_RAN_NS, EC_WAITED, EC_WAIT_NS, EC_DROPPED, EC_FULL, EC_N };   // queued at a set, from a code pool; translated; waited for by a draw; not started when met; no room
static _Atomic uint64_t g_ec[EC_N];
static void ec_count(int k, uint64_t n) { atomic_fetch_add_explicit(&g_ec[k], n, memory_order_relaxed); }
static void sa_start_locked(void);
static int g_sa_e_up;   // the early-only workers started (under g_sa_mu)
static void* sa_main(void* arg);
static void sa_wake(void);
static void spec_finish(uint64_t key, const uint8_t* code, uint32_t size, const rc_control* control, sa_job* gj);   // nvn_recompile.c
static int big_lib_locked(sa_job* j), big_lib_set_locked(sa_job* j);   // nvn_recompile.c (vk-specbig)
static void big_again_locked(uint64_t mem, uint64_t size, uint64_t t);
static int early_kb(void) { return VKA_ENV("DM_VK_SPEC_EARLY_KB", 40); }
// (caller holds g_sa_mu) Early job j into the workers' early queue. (translate-cold) The shaders the game set (an EARLY_SET job, or a code pool's job whose set
// came: libgo) go before the code pools' jobs still waiting for a set, in the order they came: those are for a set that may come much later, or never
static void early_enqueue_locked(sa_job* j) {
    j->next = NULL;
    if (!j->libgo) { if (g_sa_etail) g_sa_etail->next = j; else g_sa_ehead = j; g_sa_etail = j; return; }
    sa_job** q = &g_sa_ehead;
    while (*q && (*q)->libgo) q = &(*q)->next;
    j->next = *q; *q = j;
    if (!j->next) g_sa_etail = j;
}
// A shader the game set (spec_add, how EARLY_SET) or whose code was found in a new shader code pool (EARLY_CODE): 1 = its speculative translation is queued
// for the workers now (or, for a set, a code pool's job is this set's already: cscan_set) and code (malloc'd) is the job's (freed); 0 = not one for this
// path (spec_add queues it for the speculative thread as before)
static int gen_early(uint64_t key, uint64_t data, const rc_control* control, uint8_t* code, uint32_t size, int how) {
    const int kb = early_kb();
    if (kb <= 0 || size < (uint32_t)kb * 1024u || control->stage > 1 || gen_words() <= 0 || VKA_ENV("DM_VK_SPEC_PREDICT", 1) < 0 || !vka_sa_on() || vka_stopping()) return 0;
    const int gl_depth = !vka_depth_zero();
    const uint64_t slot = rc_translation_slot(key, 0, (int)control->stage, gl_depth, 0);
    sl_lock(&g_mu); disk_open(); const int known = rc_find(&g_disk, key) || rc_find(&g_sh, key) || rc_find(&g_spec_done, key) || rc_find(&g_sh, slot); sl_unlock(&g_mu);
    if (known) return 0;   // (spec_one's own answer: kept from an earlier run, met by a draw already, or done speculatively before)
    if (how == EARLY_SET) {   // (translate-cold) a code pool's job for this set: the same slot, key, code address and control section (cscan_set gave it the set's)
        sa_lock();
        int mine = 0;
        for (int k = 0; k < g_ngen && !mine; k++) { const sa_job* g = g_gen[k]; mine = g->slot == slot && g->early == EARLY_CODE && g->key == key && g->data == data && g->control == control; }
        sa_unlock();
        if (mine) { free(code); return 1; }
    }
    sa_job* j = gen_new(key, data, control, gl_depth);
    if (!j) return 0;
    j->early = how; j->state = SA_QUEUED; j->code = code; j->ncode = size; j->glisted = 1; j->libgo = how == EARLY_SET;
    sa_lock();
    int dup = g_ngen >= GEN_MAX;
    for (int k = 0; k < g_ngen && !dup; k++) dup = g_gen[k]->slot == j->slot;
    if (!dup) {
        sa_ver_begin(); atomic_store_explicit(&g_gen_slot[g_ngen], j->slot, memory_order_relaxed); g_gen[g_ngen++] = j; atomic_store_explicit(&g_gen_live, g_ngen, memory_order_relaxed); sa_ver_end();
        early_enqueue_locked(j);
        sa_start_locked();
        static int n = -1; if (n < 0) { n = VKA_ENV("DM_VK_SPEC_EARLY_THREADS", 1); if (n < 0) n = 0; if (n > 2) n = 2; }
        for (; g_sa_e_up < n; g_sa_e_up++) { t_sa_start[2]++; t_sa_starts = 1; }   // (sa-lock: started at sa_unlock)
        sl_cond_wake(&g_sa_cv, 1);
    }
    sa_unlock();
    if (dup) { free(j); ec_count(EC_FULL, 1); return 0; }
    ec_count(how == EARLY_CODE ? EC_CODE : EC_SET, 1);
    static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 48)
        VLOG("shaders ahead: %016llx (NVN stage %d, %u KiB of code) queued for a speculative translation on the workers %s (DM_VK_SPEC_EARLY_KB)", (unsigned long long)key, j->st, size >> 10,
             how == EARLY_CODE ? "from its shader code pool, before the game set it" : "as the game set it");
    return 1;
}
// (caller holds g_sa_mu and a reference that becomes the queue's) An early job's library and marks queued for the workers
static void early_lib_locked(sa_job* j) {
    j->inlib = 1; j->next = NULL;
    if (g_sa_ltail) g_sa_ltail->next = j; else g_sa_lhead = j;
    g_sa_ltail = j;
    sl_cond_wake(&g_sa_cv, 1);
}
// (caller holds g_sa_mu, released meanwhile) The oldest early job, taken from its queue by a worker: translated; its library and marks (spec_finish) wait in
// the library queue with this thread's reference
static void early_run(void) {
    sa_job* j = g_sa_ehead; g_sa_ehead = j->next; if (!g_sa_ehead) g_sa_etail = NULL; j->next = NULL;
    j->state = SA_RUNNING; j->refs++; j->tid = (int)gettid(); j->t_start = now_ns();
    sa_unlock();
    vka_prio_poll();
    const uint64_t t0 = now_ns(), c0 = vka_sa_cpu_ns();
    gen_run(j, j->code, j->ncode, NULL);
    const uint64_t dt = now_ns() - t0;
    j->cpu_ns = vka_sa_cpu_ns() - c0;
    ec_count(EC_RAN, 1); ec_count(EC_RAN_NS, dt);
    static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 48)
        VLOG("shaders ahead: %016llx (NVN stage %d) translated speculatively on a worker in %.1f ms, begun %.1f ms after it was queued (%s): %zu SPIR-V words%s%s", (unsigned long long)j->key, j->st, dt / 1e6,
             (t0 - j->t_add) / 1e6, j->early == EARLY_CODE ? "from its shader code pool" : "as the game set it", j->ok ? (size_t)j->o.spirv_words : (size_t)0, j->ok ? "" : ": not translated: ", j->ok ? "" : j->o.error);
    sa_lock();
    sa_ran_locked(j, dt, 1);   // (gen_run set t_done)
    j->state = SA_DONE; sl_cond_wake(&g_sa_done_cv, 1);
    if (j->ok) spt_look(j->key, 1);
    if (j->libgo && j->ok && j->o.spirv_words < (size_t)gen_words()) { sa_unlock(); gsm_keep(j, j->code, j->ncode); sa_lock(); }   // (spec-keep: now, not after the libraries that wait)
    // (a code pool's job: its marks when the game sets the shader, cscan_set; its library then too, or before on vk-specbig, which takes this thread's reference)
    if (!j->libgo) { if (!big_lib_locked(j)) sa_unref_locked(j); return; }
    early_lib_locked(j);   // (this thread's reference becomes the library queue's: spec_finish gives it back)
}
// An early job (the caller's reference) a draw's claim met, same: for this draw's stage as far as known without its translation. 1 = done (waited for when a
// worker was translating it); 0 = not this draw's: not started (dropped: the look-ahead's job or the frame path translates) or another's
static _Thread_local uint64_t t_sa_waited;
static int early_wait(sa_job* j, int same) {
    t_sa_waited = 0;
    sa_lock();
    if (j->state == SA_QUEUED) { if (j->glisted) { gen_remove_locked(j); ec_count(EC_DROPPED, 1); } sa_unlock(); return 0; }
    if (j->state == SA_RUNNING && same) {
        int tok, gave_up;   // (sa-job: DM_VK_SHADER_AHEAD_STEAL, _WAIT_MS: a job still running then is not this draw's, the stage goes on without it)
        t_sa_waited = sa_wait_run(j, &tok, &gave_up);
        ec_count(EC_WAITED, 1); ec_count(EC_WAIT_NS, t_sa_waited);
        sa_count(SA_C_WAITED, 1); sa_count(SA_C_WAIT_NS, t_sa_waited); vka_wait_note(VKA_W_SHADER, t_sa_waited, tok);
    }
    const int done = j->state == SA_DONE && same;
    sa_unlock();
    return done;
}

// ---------- Large shaders found in a new shader code pool (early-translate; DM_VK_SPEC_CODE, live, default 2 since translate-cold) ----------
// A translation started as the game sets a shader has the 0.2 s to its first draw; the code itself lies in its memory pool from the moment the game loaded
// the shader file, with its control section beside it. When a shader code pool is made (vka_rc_code_pool) a worker looks for the container the pool is cut
// from, below the pool at a multiple of 4 KiB (at most CS_BACK back): agl's BAHS (version 11: the pool is the file's end, header +28; a table of records
// with a control section and a code offset each) or nn::gfx's BNSH (the pool lies inside the file; a variation's program names its stages' control sections
// and code, as offsets or, once the game relocated the file, addresses): the layouts of the game-file readers (video_core/shader_warm/shader_archives.cpp
// ParseBahs, ParseBnsh), read here from the game's memory with every extent checked. For each vertex or pixel shader of DM_VK_SPEC_EARLY_KB KiB of code or
// more whose graphics header names its stage, the shader key is computed (nvn_shader_hash, as nvnProgramSetShaders will) and noted with the code's address.
//   1: only that. When the game sets a noted shader a line says how long before the scan found it and whether at the address the game gives
//     (cscan_set), and the pool's line counts what the scan found: what a translation from the pool would gain, without making any.
//   2 (the default since translate-cold): also the speculative translation of each such shader with DM_VK_SPEC_CODE_KB KiB of code or more (live, default
//     128) is queued for the workers at once (gen_early, EARLY_CODE), at most DM_VK_SPEC_CODE_MAX of them a run (default 16; a file holds variations the game
//     never sets, and each kept translation holds ~1 MiB). Its library and marks wait for the set (cscan_set: no 700 ms library for a shader never set). The
//     job has its own copy of the scan's control section (not put in g_ctl: every translation of the key reads the control section the game gives, kept by
//     vka_rc_keep at the set); a set whose code address or control section (all NVN_DIRECT_NVN2_CONTROL_SIZE bytes, not only the 0x48 the key hashes)
//     differs from the scan's drops the job and goes on as a set without one (spec_add). Else the job takes the set's control section (the same bytes) and
//     is the set's own early job (gen_early finds it). The code pools' jobs go after the shaders the game set (early_enqueue_locked), and a general worker
//     takes one only when no look-ahead translation or library waits (the DM_VK_SPEC_EARLY_THREADS worker on the PS5's spare core takes them at once).
//     (EglantinePS5, DM_VK_SPEC_POOL_LIBS: since run 389 the library itself is made before the set, on vk-specbig at the lowest priority: nvn_recompile.c.)
//     (translate-cold) Why: in every cold 2P run of pgo-use180..189 (bench-ta*, fp*, sx*, cq*) the course load's worst translate frames were the vertex shaders
//     023f0b582b7902c3 (146 KiB of code, 215k SPIR-V words) and 7303d6aa2c36a66a (148 KiB): the game sets them 0.1-0.3 s before their first draw, their
//     translations take 112-154 ms on a worker (as the game set them), and the draws waited 24-68 ms for them (sx5: 52 ms, then 121 ms translating it again),
//     while two workers were out of the burst of the look-ahead's jobs (222-1484 ms of jobs queued before a worker began them in those frames). Their code
//     was in its shader code pool 68.7-72.1 s before the set (the pool made at ~6 s, "a BAHS container below it", "at the code address the game gives").
//   0: no scan.
// Not known from here: whether a racing game's pools are cut from such a file in place (a pool with a copy of the code has no container below it: "no
// container"), and how many large variations its files hold beside the ones it sets. The lines say.
enum { CS_Q = 64, CS_SEEN = 1024, ECODE_MAX = 256 };
static const uint64_t CS_BACK = 16u << 20;
// (EglantinePS5, DM_VK_SPEC_CODE_SNAP, live, default 1; 0: read from the game's memory by the worker, as before) The container's front (header and record table) of an agl
// BAHS file as it is while the game is still inside nvnMemoryPoolInitialize. The game goes over the records right after that call and changes them where they are: the
// worker finds the first ones whole and not the others (an adventure game's 353 compute programs of run 395c: 338 not as expected, 0.2 ms after the call; the later
// looks, up to 8 s after, found no more). Copied on the game's thread: 0.1-1.7 MiB once for a file; given back when the worker's scan is done
typedef struct { uint64_t base; uint32_t n; uint8_t b[]; } cs_snap;
static int gr_read(uint64_t host, void* out, size_t n);
static cs_snap* cs_snap_take(uint64_t mem, uint64_t size) {
    if (VKA_ENV("DM_VK_SPEC_CODE_SNAP", 1) <= 0) return NULL;
    for (uint64_t off = 0; off <= CS_BACK; off += 0x1000) {
        uint32_t h[8], t[2]; const uint64_t a = (mem & ~0xfffull) - off;
        if (gr_read(a, h, sizeof h) <= 0) return NULL;   // (not the game's memory, or not readable in place: no copy)
        if (!memcmp(h, "BNSH\0\0\0\0", 8) && mem - a < h[7]) return NULL;   // (nn::gfx's: read in either form, cs_bnsh)
        if (memcmp(h, "BAHS", 4) || a + h[7] != mem || h[6] > size) continue;
        const uint64_t table = (uint64_t)h[5] + 0x150;
        if (h[5] < 32 || table + 8 > h[7] || gr_read(a + table, t, sizeof t) <= 0 || t[0] < 8 || table + t[0] > h[7] || table + t[0] > (8u << 20)) return NULL;
        const uint32_t n = (uint32_t)(table + t[0]);
        cs_snap* s = malloc(sizeof *s + n);
        if (!s) return NULL;
        s->base = a; s->n = n;
        if (gr_read(a, s->b, n) > 0) return s;
        free(s); return NULL;
    }
    return NULL;
}
static struct { uint64_t mem, size, t; cs_snap* snap; } g_csq[CS_Q]; static int g_csq_n;   // pools to scan (under g_sa_mu)
static struct { uint64_t key, data, t; uint8_t set, ctl; } g_ecode[ECODE_MAX];   // the shaders the scans noted (under g_ecode_mu); ctl: a speculative translation of the scan's was queued (EARLY_CODE)
static _Atomic int g_necode; static int g_ecode_jobs;
static rc_olock g_ecode_mu = RC_OLOCK_INIT;   // (sa-lock: sl_lock; the workers' cs_record, the game's sets' cscan_set)
static int spec_code_mode(void) { return VKA_ENV("DM_VK_SPEC_CODE", 2); }
static int spec_code_kb(void) { return VKA_ENV("DM_VK_SPEC_CODE_KB", 128); }
static void cscan_queue(uint64_t mem, uint64_t size, uint64_t t) {
    if (spec_code_mode() <= 0 || early_kb() <= 0 || !vka_sa_on() || vka_stopping()) return;
    cs_snap* snap = cs_snap_take(mem, size);
    sa_lock();
    if (g_csq_n < CS_Q) { g_csq[g_csq_n].snap = snap; snap = NULL; g_csq[g_csq_n].mem = mem; g_csq[g_csq_n].size = size; g_csq[g_csq_n].t = t; g_csq_n++; sa_start_locked(); sl_cond_wake(&g_sa_cv, 0); }
    sa_unlock();
    free(snap);
}
// n bytes of the game's memory at a host address: 1 = read, 0 = not mapped
static int ec_read(uint64_t host, void* out, size_t n) {
    const int d = gr_read(host, out, n);
    if (d >= 0) return d;
    nvn_pool_use(1); const int r = !plat_mem_read(host, out, n); nvn_pool_use(0);
    return r;
}
enum { CS_W_REC, CS_W_READ, CS_W_MAGIC, CS_W_STAGE, CS_W_RANGE, CS_W_CODE, CS_WHY };   // (EglantinePS5) why a stage was not as expected: record in neither form, control not readable, no control magic, another stage's, code out of the pool, code not readable
typedef struct { uint64_t mem, size, t, seen[CS_SEEN][2]; int mode; unsigned nseen, records, graphics, bad, big, again, noted, queued, inplace, cs, cs_bad, cs_big, cs_known, cs_full, cs_queued, why[CS_WHY]; const cs_snap* snap; } cs_ctx;   // inplace, cs*: (EglantinePS5) records turned into addresses; compute stages: all, not as expected, of the size, known already, no room, queued
// The container's bytes: the copy made in nvnMemoryPoolInitialize, else the game's memory
static int cs_rd(const cs_ctx* x, uint64_t host, void* out, size_t n) {
    if (x->snap && host >= x->snap->base && host - x->snap->base < x->snap->n && n <= x->snap->n - (host - x->snap->base)) { memcpy(out, x->snap->b + (host - x->snap->base), n); return 1; }
    return ec_read(host, out, n);
}
static int cs_ctl(cs_ctx* x, uint64_t control, int st, uint8_t* c) {   // its control section: 1 = one of stage st
    const int w = !cs_rd(x, control, c, NVN_DIRECT_NVN2_CONTROL_SIZE) ? CS_W_READ : !nvn2_control(c) ? CS_W_MAGIC : c[0x56] != st ? CS_W_STAGE : -1;
    if (w >= 0) x->why[w]++;
    return w < 0;
}
// A record that was not as expected, as it is in the game's memory now and in the copy (the first 24 in all, 4 of a pool)
static void cs_raw(cs_ctx* x, uint64_t base, uint64_t cur, const char* what) {
    static _Atomic int nl;
    if (x->bad + x->cs_bad > 4 || atomic_fetch_add(&nl, 1) >= 24) return;
    uint32_t r[16] = {0}; const int live = ec_read(base + cur, r, sizeof r);
    VLOG("recompiler: shader code pool at %#llx: record %u at + %#llx (%s) not as expected, in the game's memory%s: %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x", (unsigned long long)nvn_direct_guest_of(x->mem), x->records - 1,
         (unsigned long long)cur, what, live ? "" : " (not readable)", r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}
// A vertex (st 0) or pixel (st 1) stage of the container: its control section and code area (host addresses), code_size as the container gives it (0: not given)
static void cs_record(cs_ctx* x, int st, uint64_t control, uint64_t code, uint32_t code_size) {
    x->graphics++;
    uint8_t c[NVN_DIRECT_NVN2_CONTROL_SIZE];
    if (!cs_ctl(x, control, st, c)) { x->bad++; return; }
    uint32_t nctl, ncode; nvn_ctl_lens(c, &nctl, &ncode);
    if ((code_size && ncode != code_size) || ncode < 0x80 || ncode >= (1u << 24) || code < x->mem || code - x->mem > x->size || ncode > x->size - (code - x->mem)) { x->bad++; x->why[CS_W_RANGE]++; return; }
    if (ncode < (uint32_t)early_kb() * 1024u) return;
    for (unsigned i = 0; i < x->nseen; i++) if (x->seen[i][0] == control && x->seen[i][1] == code) { x->again++; return; }
    if (x->nseen < CS_SEEN) { x->seen[x->nseen][0] = control; x->seen[x->nseen][1] = code; x->nseen++; }
    x->big++;
    if (atomic_load_explicit(&g_necode, memory_order_relaxed) >= ECODE_MAX) return;
    uint8_t* bytes = malloc(ncode);
    if (!bytes || !ec_read(code, bytes, ncode) || (rd32(bytes, 0) >> 10 & 0xf) != (st == 0 ? 1u : 5u)) { free(bytes); x->bad++; return; }   // (the graphics header: 1 vertex, 5 pixel)
    uint8_t md[8]; nvn_shader_hash(c, bytes, ncode, md);
    const uint64_t key = rc_key(vka_shlib_key(md));
    // (translate-cold) the job's own copy of the control section (not g_ctl's: see above); kept for the run once queued (a running translation may read it
    // after the set gave the job the game's: at most DM_VK_SPEC_CODE_MAX copies of NVN_DIRECT_NVN2_CONTROL_SIZE bytes). (sa-lock) Made before g_ecode_mu, given
    // back after it when not queued: no allocation or free under the lock the game's sets take (cscan_set)
    const int kb = spec_code_kb(), jmax = VKA_ENV("DM_VK_SPEC_CODE_MAX", 16);
    rc_control* copy = x->mode >= 2 && kb > 0 && ncode >= (uint32_t)kb * 1024u ? malloc(sizeof *copy + sizeof c) : NULL;   // (DM_VK_SPEC_CODE_MAX asked under the lock)
    if (copy) { copy->stage = (uint32_t)st; copy->size = sizeof c; memcpy(copy->bytes, c, sizeof c); }
    sl_lock(&g_ecode_mu);
    const int n = atomic_load_explicit(&g_necode, memory_order_relaxed);
    int dup = n >= ECODE_MAX;
    for (int i = 0; i < n && !dup; i++) dup = g_ecode[i].key == key;
    if (!dup) {
        typeof(g_ecode[0])* e = &g_ecode[n];
        e->key = key; e->data = code; e->t = x->t; e->set = e->ctl = 0;
        atomic_store_explicit(&g_necode, n + 1, memory_order_release);
        x->noted++;
        if (copy && g_ecode_jobs < jmax) {
            sl_lock(&g_mu); const int have = rc_find(&g_ctl, key) != NULL; sl_unlock(&g_mu);
            if (have) e->set = 1;   // (the game set it already: spec_add's)
            else if (gen_early(key, code, copy, bytes, ncode, EARLY_CODE)) { e->ctl = 1; bytes = NULL; copy = NULL; g_ecode_jobs++; x->queued++; }
        }
    } else x->again++;
    sl_unlock(&g_ecode_mu);
    free(copy);
    free(bytes);
}
// A compute stage of the container (DM_VK_SPEC_CODE_CS_KB, live, default 16, 96 until build 390; 0 = off): one of that many KiB of code or more is translated and its
// pipeline made on vk-specbig before the game sets it, at most DM_VK_SPEC_CODE_CS_MAX (default 192, 64 until build 393: half of those are gone once an adventure game's
// first pools are read; ~100-600 KiB of binary each stay) a run. 16 KiB is about 50,000 SPIR-V words: an adventure game's
// large ones took 0.3-7 s each at their dispatch and have 20-93 KiB; most lay in pools made 216-226 s before their set (run 389c). A dispatch is never skipped, so the first one of a program compiles on the frame path,
// and the game sets such a program too late to be ahead of it: a racing game's a92b80b99ab276b9 (344511 SPIR-V words, 1.28 s) lay in its pool 14.9 s before its set
// and was set 0.2 s before its dispatch (run 387). The dispatch still translates it with its own state; the same SPIR-V then finds the pipeline in the pipeline cache's
// memory, another makes its own as before. A stage that does not check out is left alone, as every compute stage was
static int spec_pool_add(uint64_t key, uint64_t data, const rc_control* control, uint8_t* code, uint32_t size);   // nvn_recompile.c
static void cs_compute(cs_ctx* x, uint64_t control, uint64_t code) {
    static _Atomic int jobs;
    const int kb = VKA_ENV("DM_VK_SPEC_CODE_CS_KB", 16), jmax = VKA_ENV("DM_VK_SPEC_CODE_CS_MAX", 192);
    x->cs++;
    if (x->mode < 2 || kb <= 0) return;
    uint8_t c[NVN_DIRECT_NVN2_CONTROL_SIZE];
    if (!cs_ctl(x, control, 5, c)) { x->cs_bad++; return; }
    uint32_t nctl, ncode; nvn_ctl_lens(c, &nctl, &ncode);
    if (ncode >= (1u << 24) || code < x->mem || code - x->mem > x->size || ncode > x->size - (code - x->mem)) { x->cs_bad++; x->why[CS_W_RANGE]++; return; }
    if (ncode < (uint32_t)kb * 1024u) return;
    for (unsigned i = 0; i < x->nseen; i++) if (x->seen[i][0] == control && x->seen[i][1] == code) return;
    if (x->nseen < CS_SEEN) { x->seen[x->nseen][0] = control; x->seen[x->nseen][1] = code; x->nseen++; }
    x->cs_big++;
    if (atomic_load(&jobs) >= jmax) { x->cs_full++; return; }
    uint8_t* bytes = malloc(ncode); rc_control* copy = malloc(sizeof *copy + sizeof c);
    if (bytes && copy && ec_read(code, bytes, ncode)) {
        copy->stage = 5; copy->size = sizeof c; memcpy(copy->bytes, c, sizeof c);
        uint8_t md[8]; nvn_shader_hash(c, bytes, ncode, md);
        const uint64_t key = rc_key(vka_shlib_key(md));
        sl_lock(&g_mu); disk_open();
        const int known = rc_find(&g_ctl, key) || rc_find(&g_disk, key) || rc_find(&g_sh, key) || rc_find(&g_spec_done, key);   // (set by the game already, kept, or made)
        sl_unlock(&g_mu);
        if (known) x->cs_known++;
        else if (!spec_pool_add(key, code, copy, bytes, ncode)) x->cs_full++;   // (or listed from an earlier look)
        else {
            bytes = NULL; copy = NULL; atomic_fetch_add(&jobs, 1); x->cs_queued++;
            static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 96)
            VLOG("recompiler: compute shader %016llx (%u KiB of code) queued for a speculative translation and pipeline from its shader code pool, before the game set it (DM_VK_SPEC_CODE_CS_KB)", (unsigned long long)key, ncode >> 10);
        }
    } else { x->cs_bad++; x->why[CS_W_CODE]++; }
    free(bytes); free(copy);
}
// (EglantinePS5, DM_VK_SPEC_CODE_INPLACE, live, default 1; 0: as before) A BAHS record's 16 bytes at r[4] are, in the file, the code's offset in the pool (8), the
// control section's size (4) and its place from the record (4). The game turns the same 16 bytes into an NVNshaderData, the code's address and the control section's
// pointer (what it hands nvnProgramSetShaders), from the moment the pool is made: the scan, which hashes code as it goes, is overtaken by that. Every record after was
// refused: in 1064 looks at such containers over all runs no record's length was ever wrong, but in 213 of the looks up to 960 of 1514 stages were "not as expected", and
// a compute stage was left out without a word. An adventure game's pool of 353 programs gave 6-8 of its large compute shaders, others in each run (runs 390-393), and the
// forest's a039399e6336de1b, a22751e0034b3981, d731a68214175cbc, e855420a39e60874 ... in none: 2 s of its first freeze, 190 s after their code was in memory. Now
// either form is read. An address v (the game's or the host's) in the size bytes at host address base: its offset; ~0 = not in them
static uint64_t cs_off(uint64_t v, uint64_t base, uint64_t size) {
    if (VKA_ENV("DM_VK_SPEC_CODE_INPLACE", 1) <= 0) return ~0ull;
    const uint64_t o = nvn_direct_guest_of(v) - nvn_direct_guest_of(base);
    return o < size ? o : ~0ull;
}
// Record r's (at offset cur; the file's table from first to end) code offset in the pool and control section offset in the file: 1 = both found
static int cs_bahs_rec(cs_ctx* x, uint64_t base, const uint32_t r[8], uint64_t cur, uint64_t first, uint64_t end, uint64_t pool_size, uint64_t* code, uint64_t* control) {
    uint64_t c, p; memcpy(&c, &r[4], 8); memcpy(&p, &r[6], 8);
    int in = 0;
    if (c >= pool_size) { c = cs_off(c, x->mem, pool_size); in = 1; }
    const int64_t rel = (int64_t)(cur + 16) + (int32_t)r[7];
    uint64_t o = (uint64_t)rel;
    if (!(r[6] >= 104 && rel >= (int64_t)first && o + r[6] <= end)) { o = cs_off(p, base, end); in = 1; if (o == ~0ull || o < first || o + 104 > end) return 0; }
    if (c == ~0ull) return 0;
    x->inplace += (unsigned)in; *code = c; *control = o;
    return 1;
}
// agl's BAHS at base (ParseBahs): 1 = the pool's container, walked; 0 = not it; -1 = it, with a table that does not check out (walked up to there)
static int cs_bahs(cs_ctx* x, uint64_t base) {
    uint32_t h[8];
    if (!cs_rd(x, base, h, sizeof h)) return 0;
    const uint64_t fsize = h[2], meta = h[5], pool_size = h[6], pool = h[7];
    if (h[1] != 11 || h[3] != 5 || h[4] != 0 || base + pool != x->mem || pool_size > x->size || pool + pool_size != fsize) return 0;
    const uint64_t table = meta + 0x150;
    uint32_t t[2];
    if (meta < 32 || table + 8 > pool || !cs_rd(x, base + table, t, sizeof t)) return -1;
    const uint64_t end = table + t[0];
    if (t[0] < 8 || end > pool || !t[1] || t[1] > (t[0] - 8) / 32) return -1;
    uint64_t cur = table + 8;
    for (uint32_t i = 0; i < t[1]; i++) {
        uint32_t r[8];
        if (cur + 32 > end || !cs_rd(x, base + cur, r, sizeof r)) return -1;
        const uint64_t length = r[0]; uint64_t code_rel = 0, coff = 0;
        if (length < 32 || r[3] != length - 16 || cur + length > end) return -1;
        x->records++;
        if (r[1] == 0 || r[1] == 1 || r[1] == 3) {   // (slot 0 vertex, 1 pixel, 3 compute)
            const unsigned bad = x->bad + x->cs_bad;
            if (cs_bahs_rec(x, base, r, cur, table + 8, end, pool_size, &code_rel, &coff)) {
                if (r[1] == 3) cs_compute(x, base + coff, x->mem + code_rel);
                else cs_record(x, (int)r[1], base + coff, x->mem + code_rel, 0);
            } else {
                x->why[CS_W_REC]++;
                if (r[1] == 3) { x->cs++; x->cs_bad++; } else { x->graphics++; x->bad++; }
            }
            if (x->bad + x->cs_bad != bad) cs_raw(x, base, cur, r[1] == 3 ? "compute" : r[1] ? "pixel" : "vertex");
        }
        cur += length;
    }
    return 1;
}
// nn::gfx's BNSH at base (ParseBnsh), as the file or relocated: as cs_bahs
static int cs_bnsh(cs_ctx* x, uint64_t base) {
    uint8_t h[0x98];
    if (!ec_read(base, h, sizeof h) || memcmp(h + 0x60, "grsc", 4) || h[0xc] != 0xff || h[0xd] != 0xfe) return 0;
    const uint64_t fsize = rd32(h, 0x1c), gbase = nvn_direct_guest_of(base);
    if (fsize < sizeof h || x->mem < base || x->mem - base >= fsize) return 0;   // (the pool lies in this file)
    uint16_t api[2]; memcpy(api, h + 0x70, 4);
    if (api[0] != 4 || api[1] != 200) return -1;
#define CS_PTR(v) ((v) == 0 ? 0 : (v) < fsize ? base + (v) : (v) - gbase < fsize ? base + ((v) - gbase) : 0)   // an offset in the file, or the game's address of it
    const uint32_t count = rd32(h, 0x7c);
    uint64_t vars; memcpy(&vars, h + 0x80, 8); vars = CS_PTR(vars);
    if (count > 65536 || (count && !vars)) return -1;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t prog, slot[6];
        if (!ec_read(vars + (uint64_t)i * 0x40 + 0x10, &prog, 8)) return -1;
        prog = CS_PTR(prog);
        if (!prog || !ec_read(prog + 8, slot, sizeof slot)) return -1;
        for (int k = 0; k < 5; k += 4) {   // (+0x08 the vertex stage, +0x28 the pixel stage)
            const uint64_t rec = CS_PTR(slot[k]);
            uint64_t r[4];
            if (!rec) continue;
            x->records++;
            if (!ec_read(rec, r, sizeof r)) return -1;
            const uint64_t control = CS_PTR(r[1]), code = CS_PTR(r[2]); const uint32_t code_size = (uint32_t)r[3];
            if (!control || !code || !code_size) { x->graphics++; x->bad++; continue; }
            cs_record(x, k ? 1 : 0, control, code, code_size);
        }
        const uint64_t crec = CS_PTR(slot[5]); uint64_t cr[4];   // (+0x30 the compute stage)
        if (crec && ec_read(crec, cr, sizeof cr)) { const uint64_t control = CS_PTR(cr[1]), code = CS_PTR(cr[2]); if (control && code) cs_compute(x, control, code); }
    }
#undef CS_PTR
    return 1;
}
// A worker: the pool at host address mem, made at t
// again (EglantinePS5, DM_VK_SPEC_CODE_AGAIN): a later look at a pool whose container was not found, or had stages that were not as expected: 1 = nothing left to look for
// snap (EglantinePS5): the container's front copied when the pool was made (cs_snap_take), or NULL; the caller's
static int cscan(uint64_t mem, uint64_t size, uint64_t t, int again, const cs_snap* snap) {
    const int mode = spec_code_mode();
    cs_ctx* x = mode > 0 && early_kb() > 0 ? calloc(1, sizeof *x) : NULL;
    if (!x) return 1;
    x->mem = mem; x->size = size; x->t = t; x->mode = mode; x->snap = snap;
    const uint64_t t0 = now_ns();
    int found = 0; const char* kind = "no"; uint64_t back = 0;
    if (snap && (found = cs_bahs(x, snap->base))) { kind = "a BAHS"; back = mem - snap->base; }   // (its magic may be gone by now)
    for (uint64_t off = 0; off <= CS_BACK && !found; off += 0x1000) {
        uint8_t m[8]; const uint64_t a = (mem & ~0xfffull) - off;
        if (!ec_read(a, m, sizeof m)) break;   // (not the game's memory any more)
        if (!memcmp(m, "BAHS", 4)) { if ((found = cs_bahs(x, a))) { kind = "a BAHS"; back = mem - a; } }
        else if (!memcmp(m, "BNSH\0\0\0\0", 8)) { if ((found = cs_bnsh(x, a))) { kind = "a BNSH"; back = mem - a; } }
    }
    // (what the game made of a record meanwhile: the first one that differs from the copy, of the first 8 pools that have one)
    static _Atomic int nld;
    for (uint32_t o = 32; snap && o + 64 <= snap->n && atomic_load(&nld) < 8; o += 16) {
        uint32_t a[16], b[16]; memcpy(a, snap->b + o, sizeof a);
        if (!ec_read(snap->base + o, b, sizeof b)) break;
        if (!memcmp(a, b, 16)) continue;
        if (atomic_fetch_add(&nld, 1) < 8)
            VLOG("recompiler: shader code pool at %#llx: the container's bytes at + %#x were %08x %08x %08x %08x %08x %08x %08x %08x when the pool was made and are %08x %08x %08x %08x %08x %08x %08x %08x now", (unsigned long long)nvn_direct_guest_of(mem), o,
                 a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
        break;
    }
    const int all = found > 0 && !x->bad && !x->cs_bad;
    static _Atomic int nl, nla; if (!again ? atomic_fetch_add(&nl, 1) < 128 : (x->queued || x->noted || x->cs_queued || all || x->cs_bad) && atomic_fetch_add(&nla, 1) < 64)
        VLOG("recompiler: %sshader code pool at %#llx (%.0f KiB): %s container below it%s (%.0f KiB back); %u records, %u vertex and pixel stages, %u of them not readable or not as expected, "
             "%u with %d KiB of code or more (%u met again), %u noted for their sets, %u queued for a speculative translation (DM_VK_SPEC_CODE=%d); compute stages: %u, %u of them not as expected, %u large (%u known already, %u no room or listed, %u queued); "
             "%u records turned into addresses by the game (DM_VK_SPEC_CODE_INPLACE); read from %s; not as expected: record %u, control not readable %u, no control magic %u, another stage %u, code outside %u, code not readable %u; %.1f ms",
             again ? "looked at again: " : "", (unsigned long long)nvn_direct_guest_of(mem), size / 1024.0, kind, found < 0 ? ", walked in part: its tables do not check out" : "", back / 1024.0, x->records, x->graphics, x->bad,
             x->big, early_kb(), x->again, x->noted, x->queued, mode, x->cs, x->cs_bad, x->cs_big, x->cs_known, x->cs_full, x->cs_queued, x->inplace, snap ? "the copy made with the pool (DM_VK_SPEC_CODE_SNAP)" : "the game's memory",
             x->why[CS_W_REC], x->why[CS_W_READ], x->why[CS_W_MAGIC], x->why[CS_W_STAGE], x->why[CS_W_RANGE], x->why[CS_W_CODE], (now_ns() - t0) / 1e6);
    free(x);
    return all;
}
// nvnProgramSetShaders (vka_rc_keep), a stage's key and code address: a shader a scan noted is marked set (its line, its set time, an EARLY_CODE job's
// library queued). 1 = the scan kept its control section but no translation of it is the set's (none queued, or for another code address: dropped): the
// caller queues the set's own speculative translation (spec_add), as for a control section met for the first time
// (translate-cold) vka_rc_keep kept the game's control section before this call: a code pool's job is the set's only when its own copy (the scan's) has the
// same bytes; it then takes the game's (the claims and gen_early compare the pointer). A job no worker has started goes to the front of the early queue
static int ctl_same(const rc_control* a, const rc_control* b) { return a && b && a->stage == b->stage && a->size == b->size && !memcmp(a->bytes, b->bytes, a->size); }
static int cscan_set(uint64_t key, uint64_t data) {
    // (sa-lock) every nvnProgramSetShaders comes here once a scan noted a shader: the noted keys are looked at without g_ecode_mu first (an entry's key is
    // written before g_necode counts it, and never changes); only a noted one takes the lock
    const int n0 = atomic_load_explicit(&g_necode, memory_order_acquire);
    int noted = 0;
    for (int i = 0; i < n0 && !noted; i++) noted = g_ecode[i].key == key;
    if (!noted) return 0;
    const rc_control* gc = rc_control_of(key);   // (g_mu, before g_ecode_mu and g_sa_mu: as gen_early's order)
    int again = 0, found = 0, same = 0, job = 0, ctl_differs = 0; uint64_t t = 0;
    sl_lock(&g_ecode_mu);
    for (int i = 0, n = atomic_load_explicit(&g_necode, memory_order_relaxed); i < n && !found; i++) {
        typeof(g_ecode[0])* e = &g_ecode[i];
        if (e->key != key || e->set) continue;
        e->set = 1; found = 1; t = e->t; same = nvn_direct_guest_of(e->data) == nvn_direct_guest_of(data);
        if (!e->ctl) continue;
        sa_lock();
        sa_job* j = NULL;
        for (int k = 0; k < g_ngen && !j; k++) if (g_gen[k]->early == EARLY_CODE && g_gen[k]->key == key) j = g_gen[k];
        const int cs = j && ctl_same(j->control, gc);
        if (j && j->data == data && cs) {
            job = 1 + j->state;
            j->control = gc;   // (the same bytes; the scan's copy stays allocated: a running translation may read it)
            if (!j->libgo) {
                j->libgo = 1;
                if (j->state == SA_DONE) {   // (its library waits on vk-specbig: a worker's now; is being made there: queued for its marks at its end)
                    const int b = big_lib_set_locked(j);
                    if (!b) j->refs++;
                    if (b < 2) early_lib_locked(j);
                }
                else if (j->state == SA_QUEUED) { sa_unqueue(&g_sa_ehead, &g_sa_etail, j); early_enqueue_locked(j); sl_cond_wake(&g_sa_cv, 1); }   // (now the set's: before the code pools' others)
            }
        } else {
            if (j) { ctl_differs = j->data == data && !cs; j->refs++; gen_remove_locked(j); sa_unref_locked(j); }
            again = 1;
        }
        sa_unlock();
    }
    sl_unlock(&g_ecode_mu);
    if (!found) return 0;
    big_set(key, data);
    static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 64)
        VLOG("recompiler: large shader %016llx set by the game: found in its shader code pool %.1f s before (DM_VK_SPEC_CODE), %s; its translation from the pool: %s", (unsigned long long)key,
             (now_ns() - t) / 1e9, same ? "at the code address the game gives" : "at ANOTHER code address than the game gives",
             job == 1 + SA_DONE ? "done" : job == 1 + SA_RUNNING ? "running" : job ? "queued (now before the others)" :
             ctl_differs ? "dropped: the game's control section differs from the scan's; the set's own is queued" : again ? "none for this address: the set's own is queued" :
             "none (DM_VK_SPEC_CODE=1 only notes, or less code than DM_VK_SPEC_CODE_KB, or DM_VK_SPEC_CODE_MAX reached)");
    return again;
}

#include "nvn_recompile_met.inc"   // (DM_VK_LIB_SCAN)
// (cold-pso2) A library job (sa_lnote): the stage's library in the state of the draw it was met at, from the run's own shader once the stage is translated (a
// draw took its job, or it was translated before the walk), else from its job's translation once that is done; else it waits behind the queue (2 s at most).
// 1 = done with it; 0 = put back at the queue's tail. Caller holds g_sa_mu (released meanwhile)
static int sa_lrun(sa_job* j) {
    vka_lib_queued(j->t_add);
    sa_unlock();   // (the recompiler's lock is never taken inside the look-ahead's)
    vka_shader* const sh = sa_run_shader(j);
    sa_lock();
    if (sh) {
        sa_unlock();
        const uint64_t t0 = now_ns();
        vka_prio_poll();
        vka_lib_ahead_draw(sh, j->st == 0 ? 1 : 2, &j->d, &j->rt, 0);
        sa_count(SA_C_LJOB_MADE, 1); sa_count(SA_C_LIB_NS, now_ns() - t0);
        sa_lock();
        return 1;
    }
    sa_job* src = NULL;
    for (int k = 0; k < g_sa_ntab && !src; k++) if (g_sa_tab[k]->slot == j->slot) src = g_sa_tab[k];
    if (src && src->state == SA_DONE && src->ok) {
        src->refs++;
        sa_unlock();
        vka_prio_poll();
        sa_lib_in(src, &j->d, &j->rt);
        sa_count(SA_C_LJOB_MADE, 1);
        sa_lock();
        sa_unref_locked(src);
        return 1;
    }
    sa_job* g = !src ? gen_get_locked(j->slot) : NULL;   // (generic-first: the speculative translation kept for the stage's draw, which the look-ahead found to be its own)
    if (g && g->state != SA_DONE) { sa_unref_locked(g); g = NULL; if (now_ns() - j->t_add < 2000000000ull) { j->tries++; return 0; } }   // (early-translate: being translated: 2 s at most)
    if (g) {
        sa_unlock();
        vka_prio_poll();
        sa_job* const go = g->zip ? gsm_open(g) : g;   // (spec-keep)
        if (go) sa_lib_in(go, &j->d, &j->rt);
        if (go && go != g) sa_unref(go);
        sa_count(SA_C_LJOB_MADE, 1); sa_count(SA_C_GEN_LIB, 1);
        sa_lock();
        sa_unref_locked(g);
        return 1;
    }
    // (its translation not done yet: a job's, 2 s at most; none listed: the draw being made translates it now, 300 ms at most)
    if ((!src || src->state != SA_DONE) && now_ns() - j->t_add < (src ? 2000000000ull : 300000000ull)) { j->tries++; return 0; }
    sa_count(SA_C_LJOB_NOSH, 1);
    return 1;
}
// EglantinePS5 (DM_VK_SHADER_AHEAD_BIG_WORDS, live, default 0: off; 24000: an adventure game's): a large vertex shader's library before the translations that wait. "Translations first" kept
// every library waiting while a new place's shaders were translated, and the draws came in the meantime: in all of an adventure game's cold runs (400c, c2, c3, 401c, at 345 s) four of
// 34-35 thousand SPIR-V words were compiled one after another on the frame path, ~70 ms each (a frame of 340 ms), "not begun" though queued 73-191 ms before with 2 or 3 before them;
// right after it three were made at a time.
// Off again: with 24000 that frame took 507 ms (run 403c), its libraries 116 ms less and its translations 285 ms more, the workers being at the libraries.
// How it works: Pixel shaders' and small ones' stay behind; at most SA_BIG_RUN at once, so translations go on beside them. Not those of
// DM_VK_LIB_FAST_WORDS and more: the frame path makes them the short way, and a draw that met one here would wait for the long one (a racing game's 215k: 0.7 s)
// (caller holds g_sa_mu) The oldest such library, taken out of the queue (its reference the caller's), or NULL
// (first-view; DM_VK_STALL_BIG_WORDS, live, default 24000; 0: not) On again while draws wait and other CPUs are to be had for it (DM_VK_STALL_WIDE), which is what it lacked: the workers
// had one CPU then. Up to SA_BIG_WIDE at once, and before smaller libraries that wait too (4671e5e647fc5455, 66-71 ms on the replay thread in both runs of run 421: queued 185-297 ms
// before with 71 and 82 before it). DM_VK_STALL_BIG_FS (live, default 0: off; 1): pixel shaders' too: a64db75a9fd42c53 (42,056 words, 105 ms), queued 115-125 ms before its draw, begun 82-86 ms later, waited for 68-72 ms (runs fe483, fe485)
enum { SA_BIG_RUN = 2, SA_BIG_WIDE = 3 };
static int g_sa_big_run;
static int sa_big_wide(void) { return VKA_ENV("DM_VK_STALL_WIDE", 1) == 1 && vka_stalled() ? VKA_ENV("DM_VK_STALL_BIG_WORDS", 24000) : 0; }
static sa_job* sa_big_lib_locked(void) {
    const int wide = g_sa_lhead ? sa_big_wide() : 0;
    if (!g_sa_lhead || g_sa_big_run >= (wide > 0 ? SA_BIG_WIDE : SA_BIG_RUN)) return NULL;
    const int words = wide > 0 ? wide : g_sa_head ? VKA_ENV("DM_VK_SHADER_AHEAD_BIG_WORDS", 0) : 0, fast = VKA_ENV("DM_VK_LIB_FAST_WORDS", 100000), fs = wide > 0 && VKA_ENV("DM_VK_STALL_BIG_FS", 0) > 0;
    if (words <= 0) return NULL;
    for (sa_job* q = g_sa_lhead; q; q = q->next)
        if (!q->libonly && !q->early && (q->st == 0 || (fs && q->st == 1)) && q->ok && q->o.spirv_words >= (size_t)words && (fast <= 0 || q->o.spirv_words < (size_t)fast)) { sa_unqueue(&g_sa_lhead, &g_sa_ltail, q); q->inlib = 0; g_sa_big_run++; return q; }
    return NULL;
}
static void* sa_main(void* arg) {
    pthread_setname_np(pthread_self(), arg ? "vk-shaspare" : "vk-shahead"); setpriority(PRIO_PROCESS, 0, 10);   // (vk-shaspare: DM_VK_SHADER_AHEAD_SPARE, its own core)
    const int only = arg == (void*)2;   // (early-translate: DM_VK_SPEC_EARLY_THREADS, a worker for the early jobs alone)
    int gated = 0;   // (EglantinePS5, DM_VK_CPU_GATE: this thread has a CPU's turn, for one job)
    sa_lock();
    for (;;) {
        if (gated) { sa_unlock(); vka_cpu_gate_out(); gated = 0; sa_lock(); }
#define SA_IDLE() (!g_sa_ehead && (only || (!g_sa_head && !sa_lib_next() && !g_csq_n)) && !vka_stopping())
        if (SA_IDLE()) {   // (EglantinePS5: about to wait; the heap call outside the lock the draws queue jobs under)
            sa_unlock(); eden_heap_thread_idle(); sa_lock();
        }
        while (SA_IDLE()) sa_cond_wait(&g_sa_cv, NULL);
        if (!vka_stopping()) { sa_unlock(); vka_cpu_gate_in(0); gated = 1; sa_lock(); if (SA_IDLE()) continue; }   // (another one took the job meanwhile)
#undef SA_IDLE
        if (vka_stopping()) break;
        // (early-translate: a large shader's speculative translation, before any other job; translate-cold: a code pool's job the game has not set yet only on
        // an early-only worker, or on this one when no look-ahead translation or library waits)
        const int ecode = g_sa_ehead && !g_sa_ehead->libgo && !only;
        // (spec-keep, DM_VK_SPEC_YIELD) a set's early job no draw ahead asked for yet leaves the way to the look-ahead's translations, whose draws come next (run 413c, 412.9 s: 8 of them
        // waited 500 ms each behind 51 early ones). Not a very large one: its draw would wait longest (a racing game's two of 146 KiB)
        const int yields = g_sa_ehead && !only && !ecode && !g_sa_ehead->wanted && g_sa_head && g_sa_ehead->ncode < 96u << 10 && spec_yield();
        if (g_sa_ehead && !ecode && !yields) { early_run(); continue; }
        if (!only && g_csq_n) {   // (early-translate: a new shader code pool to look through, cscan)
            const typeof(g_csq[0]) q = g_csq[--g_csq_n];
            sa_unlock(); const int all = cscan(q.mem, q.size, q.t, 0, q.snap); free(q.snap); sa_lock();
            if (!all) big_again_locked(q.mem, q.size, q.t);
            continue;
        }
        if (ecode && !g_sa_head && !sa_lib_next()) { early_run(); continue; }
        sa_job* const big = !only ? sa_big_lib_locked() : NULL;
        if (big) {
            sa_unlock();
            vka_prio_poll();
            const uint64_t t0 = now_ns();
            sa_lib(big);
            static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 48)
                VLOG("recompiler: large %s shader %016llx (%zu SPIR-V words): its library made before the translations that waited, begun %.1f ms after it was queued, %.1f ms (DM_VK_SHADER_AHEAD_BIG_WORDS)",
                     big->st == 0 ? "vertex" : "pixel", (unsigned long long)big->key, (size_t)big->o.spirv_words, (t0 - big->t_done) / 1e6, (now_ns() - t0) / 1e6);
            sa_lock();
            g_sa_big_run--;
            sa_unref_locked(big);
            continue;
        }
        if (!g_sa_head) {   // nothing to translate: the oldest library waiting (the queue's reference becomes this thread's)
            sa_job* j = sa_lib_take(); if (!j) continue;   // (held back meanwhile, DM_VK_SPEC_LIBS_STALL)
            if (j->early) {   // (early-translate: what spec_one does after its translation; this thread's reference is given back there)
                sa_unlock();
                vka_prio_poll();
                const uint64_t t0 = now_ns();
                spec_finish(j->key, j->code, j->ncode, j->control, j);
                sa_count(SA_C_LIB_NS, now_ns() - t0);
                sa_lock(); g_sa_spec_run--;
                continue;
            }
            if (j->libonly) {   // (cold-pso2: a library job; back at the tail while its translation is not done, behind the other jobs)
                if (!sa_lrun(j)) {
                    j->inlib = 1;
                    if (g_sa_ltail) g_sa_ltail->next = j; else g_sa_lhead = j;
                    g_sa_ltail = j;
                    sa_unlock(); vka_cpu_gate_out(); gated = 0; sa_lock();   // (not with a turn held)
                    if (!g_sa_head) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 2000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
                                      sa_cond_wait(&g_sa_cv, &ts); }   // (not a busy loop: 2 ms or the next job)
                    continue;
                }
                sa_unref_locked(j);
                continue;
            }
            sa_unlock();
            vka_prio_poll();
            sa_lib(j);
            sa_lock();
            sa_unref_locked(j);
            continue;
        }
        sa_job* j = g_sa_head; g_sa_head = j->next; if (!g_sa_head) g_sa_tail = NULL; j->next = NULL;
        j->state = SA_RUNNING; j->refs++; j->tid = (int)gettid(); j->t_start = now_ns();
        sa_unlock();
        vka_prio_poll();
        const uint64_t t0 = now_ns(), c0 = vka_sa_cpu_ns();
        sa_translate(j);
        const uint64_t dt = now_ns() - t0;
        j->cpu_ns = vka_sa_cpu_ns() - c0;
        sa_count(SA_C_TR_N, 1); sa_count(SA_C_TR_NS, dt);
        if (dt > atomic_load_explicit(&g_sa_tr_max, memory_order_relaxed)) atomic_store_explicit(&g_sa_tr_max, dt, memory_order_relaxed);   // (two workers at once: one of the two)
        if (!j->ok) sa_count(SA_C_FAILED, 1);
        sa_lock();
        if (j->ok) { j->bytes += j->o.spirv_words * 4 + (size_t)j->o.desc_count * sizeof *j->o.descs; g_sa_bytes += j->o.spirv_words * 4 + (size_t)j->o.desc_count * sizeof *j->o.descs; }
        j->bytes += j->log_cap; g_sa_bytes += j->log_cap;
        j->t_done = now_ns(); sa_ran_locked(j, dt, 1);
        j->state = SA_DONE; sl_cond_wake(&g_sa_done_cv, 1);
        const int lib = sa_lib_wanted(j) && VKA_ENV("DM_VK_SHADER_AHEAD_LIB", 1) > 0 && !vka_stopping();
        if (lib && VKA_ENV("DM_VK_SHADER_AHEAD_LIB_LATE", 1) > 0) {
            // Translations first: the library waits its turn (this thread's reference becomes the queue's), unless its draw took the job already
            if (!j->listed) { if (j->st <= 1) vka_lib_left(j->key, j->st == 1, j->t_done, 0); sa_count(SA_C_LIB_SKIP, 1); sa_unref_locked(j); continue; }
            j->inlib = 1; sa_lib_push(j);
            sl_cond_wake(&g_sa_cv, 0);
            continue;
        }
        sa_unlock();
        if (lib) sa_lib(j);   // (the claimer reads the job meanwhile: both only read it)
        sa_lock();
        sa_unref_locked(j);
    }
    sa_unlock();
    if (gated) vka_cpu_gate_out();
    return NULL;
}
static void sa_wake(void) { sa_lock(); sl_cond_wake(&g_sa_cv, 1); sa_unlock(); }

// ---------- A program's stages as vka_prog_shaders resolves them ----------
typedef struct { uint64_t key, slot; const rc_control* control; int st; unsigned i; uint32_t pin; } sa_stage;
// The geometry stage's input primitive at a draw of NVN primitive prim, as vka_rc_gs_input gives it for the draw being made
static uint32_t sa_gs_input(int prim) {
    switch (prim) {
    case NVN_DRAW_PRIMITIVE_POINTS: return 1 + 0;
    case NVN_DRAW_PRIMITIVE_LINES: case NVN_DRAW_PRIMITIVE_LINE_LOOP: case NVN_DRAW_PRIMITIVE_LINE_STRIP: return 1 + 1;
    case NVN_DRAW_PRIMITIVE_LINES_ADJACENCY: case NVN_DRAW_PRIMITIVE_LINE_STRIP_ADJACENCY: return 1 + 2;
    case NVN_DRAW_PRIMITIVE_TRIANGLES_ADJACENCY: case NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP_ADJACENCY: return 1 + 4;
    case NVN_DRAW_PRIMITIVE_PATCHES: return 1 + NVN_DIRECT_TOPOLOGY_TESSELLATED;
    default: return 1 + 3;
    }
}
// (EglantinePS5, claim-cost) What the claims (vka_sa_claim) and the look-ahead (vka_sa_note) ask g_mu for every stage of every program they look at, answered
// without it once known: a key's control section (never replaced once kept, vka_rc_keep; freed at the teardown, after every thread left) and that a slot is
// made (it stays made). Tables that only grow (open addressing, a key or slot claimed by its compare-exchange; a control section's pointer stored after its key:
// a reader that finds the key without it yet asks under the lock); a full probe asks under the lock as before
enum { SA_CTL_N = 4096, SA_MADE_N = 8192, SA_PROBE = 16 };
static struct { _Atomic uint64_t key; _Atomic(const rc_control*) c; } g_sa_ctl[SA_CTL_N];
static _Atomic uint64_t g_sa_made[SA_MADE_N];
static _Atomic uint64_t g_sa_fast[2];   // answered without g_mu: control sections, made slots
static const rc_control* sa_control_of(uint64_t key) {
    const uint64_t k = rc_key(key);
    const unsigned h = (unsigned)((k * 0x9E3779B97F4A7C15ull) >> 52) & (SA_CTL_N - 1);
    for (unsigned i = h, n = 0; n < SA_PROBE; n++, i = (i + 1) & (SA_CTL_N - 1)) {
        const uint64_t e = atomic_load_explicit(&g_sa_ctl[i].key, memory_order_acquire);
        if (!e) break;
        if (e != k) continue;
        const rc_control* c = atomic_load_explicit(&g_sa_ctl[i].c, memory_order_acquire);
        if (c) { atomic_fetch_add_explicit(&g_sa_fast[0], 1, memory_order_relaxed); return c; }
        break;
    }
    const rc_control* c = rc_control_of(key);
    if (!c) return NULL;
    for (unsigned i = h, n = 0; n < SA_PROBE; n++, i = (i + 1) & (SA_CTL_N - 1)) {
        uint64_t e = 0;
        if (atomic_compare_exchange_strong(&g_sa_ctl[i].key, &e, k)) { atomic_store_explicit(&g_sa_ctl[i].c, c, memory_order_release); break; }
        if (e == k) break;   // (another thread's, or this key's already)
    }
    return c;
}
static int sa_made_known(uint64_t slot) {
    const unsigned h = (unsigned)((slot * 0x9E3779B97F4A7C15ull) >> 51) & (SA_MADE_N - 1);
    for (unsigned i = h, n = 0; n < SA_PROBE; n++, i = (i + 1) & (SA_MADE_N - 1)) {
        const uint64_t e = atomic_load_explicit(&g_sa_made[i], memory_order_relaxed);
        if (e == slot) return 1;
        if (!e) return 0;
    }
    return 0;
}
static void sa_made_note(uint64_t slot) {
    const unsigned h = (unsigned)((slot * 0x9E3779B97F4A7C15ull) >> 51) & (SA_MADE_N - 1);
    for (unsigned i = h, n = 0; n < SA_PROBE; n++, i = (i + 1) & (SA_MADE_N - 1)) {
        uint64_t e = 0;
        if (atomic_compare_exchange_strong_explicit(&g_sa_made[i], &e, slot, memory_order_relaxed, memory_order_relaxed) || e == slot) return;
    }
}
// p's stages with a kept control section, each with its translation slot (vka_rc_shader's) for geometry input gs_in, vertex input types vin and depth mode
// gl_depth; -1: a program with a task or mesh stage (its pixel shader's slot follows the mesh shader's outputs: not taken ahead)
// (EglantinePS5, first-view; DM_VK_SHADER_AHEAD_MESH_FS, live, default 1; 0: as before) Not where mesh programs are emulated (vka_mesh_emu_on): their pixel shader is then resolved as any
// other, with no per-primitive inputs (vka_prog_shaders), so its kept translation serves its draw too. In run 421a the replay thread translated these itself: "programs with nothing to translate and no
// job", 78 in 85.7 ms, 31 in 11.4 and 19 in 51.8 in the forest's first frames
int vka_sa_mesh_fs(void) { return vka_mesh_emu_on() && VKA_ENV("DM_VK_SHADER_AHEAD_MESH_FS", 1) > 0; }   // (vka_exec.c vka_exec_lookahead: mesh draws are looked at too)
static int sa_stages(const prog_t* p, uint32_t gs_in, uint64_t vin, int gl_depth, sa_stage* out) {
    int n = 0;
    for (unsigned i = 0; i < p->nstage && i < 6; i++) {
        uint8_t md[8];
        if (!prog_key(p, i, md)) continue;
        const uint64_t key = vka_shlib_key(md);
        const rc_control* c = sa_control_of(key);
        if (!c) continue;
        const int st = (int)c->stage;
        if (st == 6 || st == 7) { if (vka_sa_mesh_fs()) continue; return -1; }
        if (st > 5 || rc_vks(st) < 0) continue;
        const uint32_t pin = st == 2 ? gs_in : 0;
        out[n++] = (sa_stage){key, rc_translation_slot(key, pin, st, gl_depth, vin), c, st, i, pin};
    }
    return n;
}
static int sa_made(uint64_t slot) {   // translated in this run or kept from an earlier one
    if (sa_made_known(slot)) { atomic_fetch_add_explicit(&g_sa_fast[1], 1, memory_order_relaxed); return 1; }
    sl_lock(&g_mu); disk_open(); rc_ent* e = rc_find(&g_disk, slot); const int m = rc_find(&g_sh, slot) || (e && e->val); sl_unlock(&g_mu);
    if (m) sa_made_note(slot);
    return m;
}

// (generic-first) Stage s of p has a kept speculative translation that draw state d would translate the same: the look-ahead gives it no job, a draw is not
// skipped for it (DM_VK_SHADER_ASYNC); the draw takes it (vka_sa_claim)
static int gen_ready(const prog_t* p, const sa_stage* s, const vka_dstate* d, int gl_depth) {
    if (s->st == 5) { int none; return csk_find(s->slot, s->key, s->control, p, s->i, gl_depth, d, 0, &none) != NULL; }   // (first-view)
    sa_job* j = d ? gen_get(s->slot) : NULL;
    if (!j) return 0;
    if (j->early) {   // (early-translate) 2 = a worker translates it now: no job of the look-ahead's, the draw's claim waits for it (early_wait). One no worker has
                      // started yet is no answer (0): the look-ahead makes its own job, and the claim drops the early one if it still waits then
        sa_lock();
        const int state = j->state, same = j->control == s->control && j->key == s->key && p->sd[s->i].data == j->data && j->gl_depth == gl_depth;
        // (spec-keep, DM_VK_SPEC_YIELD) not started: it goes before everything the workers have, behind the ones asked for before it, and no second translation is made
        const int ask = state == SA_QUEUED && same && j->libgo && j->glisted && spec_yield();
        if (ask && !j->wanted) {
            sa_unqueue(&g_sa_ehead, &g_sa_etail, j);
            sa_job** q = &g_sa_ehead; while (*q && (*q)->wanted) q = &(*q)->next;
            j->next = *q; *q = j; if (!j->next) g_sa_etail = j;
            j->wanted = 1; sl_cond_wake(&g_sa_cv, 1);
        }
        sa_unlock();
        if (state != SA_DONE) { sa_unref(j); return (state == SA_RUNNING && same) || ask ? 2 : 0; }
    }
    if (j->zip) {   // (spec-keep: the draw's claim opens it and compares the code area)
        const int zok = j->control == s->control && j->key == s->key && gsm_answers(j, p, s->i, gl_depth, s->pin, d, NULL, 0);
        sa_unref(j);
        return zok;
    }
    const int ok = j->control == s->control && j->key == s->key && sa_valid_d(j, p, s->i, gl_depth, s->pin, d, 0);
    sa_unref(j);
    return ok;
}

// ---------- The look-ahead (vka_exec.c vka_exec_lookahead, the replay thread) ----------
static uint64_t g_sa_ex[6]; static int g_sa_nex;   // the slots the draw that started it translates itself
static uint64_t g_sa_seen[SA_SEEN];                // programs looked at in this look-ahead, by serial, vertex input types, geometry input and depth mode (0: empty)
void vka_sa_scan_begin(const uint64_t* excl, int nexcl) {
    g_sa_nex = nexcl < 0 ? 0 : nexcl > 6 ? 6 : nexcl; memcpy(g_sa_ex, excl, (size_t)g_sa_nex * sizeof *excl);
    memset(g_sa_seen, 0, sizeof g_sa_seen);
    if (g_sa_trunc) sa_count(SA_C_AGAIN, 1);
    g_sa_trunc = 0;
}
// The walk's last look-ahead stopped for want of room, and there is room again: vka_exec_lookahead is made again (DM_VK_SHADER_AHEAD_AGAIN). any: for a draw
// with a stage to translate, whatever room there is (the jobs of draws a render condition skipped stay in the table to the walk's end); else once the draws
// took half of the table
int vka_sa_more(int any) {
    if (!g_sa_trunc || VKA_ENV("DM_VK_SHADER_AHEAD_AGAIN", 1) <= 0) return 0;
    const int live = atomic_load_explicit(&g_sa_live, memory_order_relaxed);
    if (live >= sa_max() || (!any && 2 * live > sa_max())) return 0;
    sa_lock(); const int room = g_sa_bytes < (any ? SA_MAX_BYTES : SA_MAX_BYTES / 2); sa_unlock();
    return room;
}
static int sa_seen(uint64_t h) {   // 1: looked at already
    h |= 1;
    for (unsigned i = (unsigned)((h * 0x9E3779B97F4A7C15ull) >> 52) & (SA_SEEN - 1), k = 0; k < 64; k++, i = (i + 1) & (SA_SEEN - 1)) {
        if (g_sa_seen[i] == h) return 1;
        if (!g_sa_seen[i]) { g_sa_seen[i] = h; return 0; }
    }
    return 0;   // (crowded: looked at again)
}
static int sa_listed(uint64_t slot) {   // (caller holds g_sa_mu)
    for (int k = 0; k < g_sa_ntab; k++) if (g_sa_tab[k]->slot == slot) return 1;
    return 0;
}
static void sa_start_locked(void) {   // (caller holds g_sa_mu) the workers, at the first job (sa-lock: started at the caller's sa_unlock, after the lock)
    for (; g_sa_up < sa_threads(); g_sa_up++) { t_sa_start[0]++; t_sa_starts = 1; }
    for (; g_sa_sp_up < sa_spare(); g_sa_sp_up++) { t_sa_start[1]++; t_sa_starts = 1; }
}

// ---------- Library jobs (cold-pso2; DM_VK_SHADER_AHEAD_LIBJOBS, live, default 1) ----------
// The look-ahead gave a job only to the stages still to translate, and the job's library was made in the state of the first draw that met it. bench-n-1p's
// course load (166.9 s, 1099 ms) still compiled 7 stage libraries on the frame path (709.8 ms: "no library of the shader" 4, "one in another state" 3), one a
// 693 ms pre-rasterization library of vertex 023f0b582b7902c3 for a draw that may not be skipped: a shader the run had translated long before (bench-nlp-1p:
// at 148.7 s), so the look-ahead gave it nothing; and a stage met again in another state (depth clamp, samples, a UINT target) had its library in the first
// state only. Now each vertex and pixel stage of a draw the look-ahead meets (programs without geometry, tessellation or mesh stages) gets a library job for
// every state of it the run has not met yet (sa_lstate: what vka_lib_ahead_draw keys a stage library on), whether the stage is translated already or has a
// job: the workers make it in the draws' order after the translations (sa_lrun), into the library map (DM_VK_LIB_AHEAD_KEEP), from the run's shader or the
// job's translation. At most SA_LJ_MAX queued; a state is met once a run (SA_LSEEN, a set of hashes: a full set takes no more)
enum { SA_LSEEN = 32768, SA_LJ_MAX = 1024 };
static uint64_t g_sa_lseen[SA_LSEEN];   // (the replay thread's)
static vka_ahead_rt g_sa_rt;            // the look-ahead's targets now (vka_sa_set_rt; the replay thread's)
static int sa_lseen(uint64_t h) {   // 1: met already (or the set is crowded)
    h |= 1;
    for (unsigned i = (unsigned)((h * 0x9E3779B97F4A7C15ull) >> 49) & (SA_LSEEN - 1), k = 0; k < 64; k++, i = (i + 1) & (SA_LSEEN - 1)) {
        if (g_sa_lseen[i] == h) return 1;
        if (!g_sa_lseen[i]) { g_sa_lseen[i] = h; return 0; }
    }
    return 1;
}
// The targets of a SET_RT record the look-ahead walked (NULL: none bound), as vka_draw.c's pass reads them: the sample count, the colour targets bound and the UINT ones
void vka_sa_set_rt(const p_set_rt* rt) {
    vka_ahead_rt t; memset(&t, 0, sizeof t); t.set = 1; t.samples = 1;
    const int n = rt ? (rt->n < 8 ? rt->n : 8) : 0;
    uint32_t smp = 0;
    for (int i = 0; i < n; i++) {
        const tex_t* x = rt->color[i]; vka_fmt f;
        if (!x || !vka_fmt_of(rt->has_cview[i] && rt->cview[i].set_format ? rt->cview[i].format : x->d.format, &f) || f.kind >= 3) continue;
        t.amask |= (uint8_t)(1u << i); if (f.kind == 1) t.umask |= (uint8_t)(1u << i);
        if (!smp) smp = x->d.samples > 1 ? (uint32_t)x->d.samples : 1;
    }
    if (!smp && rt && rt->depth) smp = rt->depth->d.samples > 1 ? (uint32_t)rt->depth->d.samples : 1;
    t.samples = (uint8_t)(smp ? smp : 1);
    g_sa_rt = t;
}
// A stage's library state at draw d (what vka_lib_ahead_draw keys it on), hashed with the stage's translation slot and part (1 pre-rasterization, 2 pixel,
// 3 both: a program's)
static uint64_t sa_lstate(uint64_t slot, int part, const vka_dstate* d) {
    const unsigned smp = g_sa_rt.samples ? g_sa_rt.samples : 1;
    uint64_t v[5] = {slot, (uint64_t)part | (uint64_t)smp << 8 | (uint64_t)(d->poly.mode & 0xff) << 16 | (uint64_t)(d->ms.a2c != 0) << 24 |
                     (uint64_t)(d->sample_mask & ((1u << smp) - 1) & 0xffff) << 32, 0, 0, 0};
    if (part & 1) { uint32_t vsw; memcpy(&vsw, d->vp_sw[0], 4); v[2] = (uint64_t)(d->depth_clamp != 0) | (uint64_t)(d->cons != 0) << 1 | (uint64_t)(d->provoking == 1) << 2 | (uint64_t)vsw << 8;
                    v[3] = d->cons ? (uint64_t)(d->dilate * 4.0f + 0.5f) : 0; }
    if (part & 2) v[4] = (uint64_t)(d->color.alpha_func & 0xff) | (uint64_t)g_sa_rt.amask << 8 | (uint64_t)g_sa_rt.umask << 16;
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 5; i++) { h = (h ^ v[i]) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    return h;
}
static int sa_lroom(void) {
    sa_lock();
    const int room = g_sa_nlj < SA_LJ_MAX && g_sa_bytes < SA_MAX_BYTES;
    sa_unlock();
    if (!room) sa_count(SA_C_LJOB_FULL, 1);
    return room;
}
// A library job for stage s at state d (met for the first time): 1 = queued
static int sa_lnote(const sa_stage* s, const vka_dstate* d, int gl_depth) {
    sa_job* j = calloc(1, sizeof *j);
    if (!j) return 0;
    j->libonly = 1; j->slot = s->slot; j->key = s->key; j->control = s->control; j->st = s->st; j->gl_depth = gl_depth; j->prim_inputs = s->pin;
    j->vin_types = s->st == 0 ? d->vin_types : 0; j->state = SA_DONE; j->refs = 1; j->d = *d; j->rt = g_sa_rt; j->bytes = sizeof *j; j->t_add = now_ns(); j->inlib = 1;
    sa_lock();
    g_sa_bytes += j->bytes; g_sa_nlj++;
    sa_lib_push(j);
    sa_start_locked();
    sl_cond_wake(&g_sa_cv, 0);
    sa_unlock();
    sa_count(SA_C_LJOB, 1);
    return 1;
}
// A job for stage s of p at draw state d: 0 = no room (the look-ahead stops), 2 = made, 1 = none needed or possible. now: for the draw being made, whose own state d
// is (DM_VK_SHADER_ASYNC): first in the workers' queue, kept past the walk, taken unchecked
static int sa_add(const prog_t* p, const sa_stage* s, const vka_dstate* d, int gl_depth, int now) {
    const uint64_t data = p->sd[s->i].data;
    if (!data) return 1;
    sa_lock();
    const int room = g_sa_ntab < sa_max() && g_sa_bytes < SA_MAX_BYTES, dup = sa_listed(s->slot);
    sa_unlock();
    if (!room) return 0;
    if (dup) return 1;
    uint32_t ncode = 0; uint8_t* code = rc_copy_code(data, s->control, &ncode);
    if (!code) return 1;
    sa_job* j = calloc(1, sizeof *j);
    if (!j) { free(code); return 0; }
    j->slot = s->slot; j->key = s->key; j->data = data; j->control = s->control; j->code = code; j->ncode = ncode; j->prim_inputs = s->pin;
    j->st = s->st; j->gl_depth = gl_depth; j->state = SA_QUEUED; j->refs = 1; j->d = *d; if (!now) j->rt = g_sa_rt; j->bytes = sizeof *j + ncode;   // (now: d is the draw's own, its samples set by its pass)
    j->listed = 1; j->keep = j->exact = now != 0; j->t_add = now_ns();
    sa_lock();
    if (g_sa_ntab >= SA_TAB || sa_listed(s->slot)) { sa_unlock(); free(code); free(j); return 1; }   // (another thread's meanwhile)
    sa_ver_begin();
    atomic_store_explicit(&g_sa_tab_slot[g_sa_ntab], j->slot, memory_order_relaxed); g_sa_tab[g_sa_ntab++] = j; atomic_store_explicit(&g_sa_live, g_sa_ntab, memory_order_relaxed);
    sa_ver_end();
    if (now) { g_sa_nkeep++; j->next = g_sa_head; g_sa_head = j; if (!g_sa_tail) g_sa_tail = j; }
    else { if (g_sa_tail) g_sa_tail->next = j; else g_sa_head = j; g_sa_tail = j; }
    g_sa_bytes += j->bytes;
    sa_start_locked();
    sl_cond_wake(&g_sa_cv, 0);
    sa_unlock();
    sa_count(now == 2 ? SA_C_PAR_JOBS : now ? SA_C_ASYNC_JOBS : SA_C_MADE, 1);
    return 2;
}
// A draw (prim: its NVN primitive) or a dispatch (prim -1) the look-ahead walked, at state d: its programs' stages that need a translation get a job.
// 0 = no room for more (the look-ahead stops)
int vka_sa_note(const vka_dstate* d, int prim) {
    if (vka_stopping()) return 0;
    const prog_t* ps[5]; int np = 0;
    if (prim < 0) { if (d->cprog) ps[np++] = d->cprog; }
    else for (int st = 0; st < 5; st++) {
        const prog_t* p = d->bst[st]; int dup = !p;
        for (int k = 0; k < np && !dup; k++) dup = ps[k] == p;
        if (!dup) ps[np++] = p;
    }
    const int gl_depth = !vka_depth_zero();
    const uint32_t gs_in = sa_gs_input(prim);
    // (cold-pso2: library jobs, a program's state met for the first time: sa_lnote)
    const int lj = prim >= 0 && VKA_ENV("DM_VK_SHADER_AHEAD_LIBJOBS", 1) > 0 && VKA_ENV("DM_VK_SHADER_AHEAD_LIB", 1) > 0;
    for (int k = 0; k < np; k++) {
        const prog_t* p = ps[k];
        if (!p->serial) continue;
        const int seen = sa_seen(p->serial * 0x9E3779B97F4A7C15ull ^ d->vin_types * 0xC2B2AE3D27D4EB4Full ^ (uint64_t)gs_in << 56 ^ (uint64_t)gl_depth << 60);
        const int lnew = lj && !met_no_lib(p) && !sa_lseen(sa_lstate(p->serial ^ d->vin_types * 0xC2B2AE3D27D4EB4Full ^ (uint64_t)gl_depth << 60, 3, d));
        if (seen && !lnew) continue;
        sa_stage s[6]; const int n = sa_stages(p, gs_in, d->vin_types, gl_depth, s);
        int plain = n > 0; for (int i = 0; i < n; i++) if (s[i].st != 0 && s[i].st != 1) plain = 0;
        for (int i = 0; i < n; i++) {
            int ex = 0; for (int e = 0; e < g_sa_nex && !ex; e++) ex = g_sa_ex[e] == s[i].slot;
            if (lnew && s[i].st == 0) lv_met(s[i].key, d);   // (shaders ahead)
            const int made = ex || sa_made(s[i].slot) || gen_ready(p, &s[i], d, gl_depth);   // (generic-first: or its speculative translation is this draw's)
            int job = 0;
            if (!seen && !made) { const int r = sa_add(p, &s[i], d, gl_depth, 0); if (!r) { g_sa_trunc = 1; return 0; } job = r == 2; }
            // (a job just made makes its library in this state itself, sa_lib: the state is only marked met; one not queued for want of room is not marked)
            if (lnew && plain) {
                const uint64_t h = sa_lstate(s[i].slot, s[i].st == 0 ? 1 : 2, d);
                if (job) sa_lseen(h);
                else if (sa_lroom() && !sa_lseen(h)) sa_lnote(&s[i], d, gl_depth);
            }
        }
    }
    return 1;
}
void vka_sa_scan_end(uint64_t ns, int draws) {
    sa_count(SA_C_SCANS, 1); sa_count(SA_C_SCAN_NS, ns); sa_count(SA_C_SCAN_DRAWS, (uint64_t)draws);
    const uint64_t n = atomic_load_explicit(&g_sa_c[SA_C_SCANS], memory_order_relaxed);
    if (n <= 4 || !(n & (n - 1)))
        VLOG("shaders ahead: look-ahead %llu walked %d draws in %.2f ms, %d jobs waiting for the draws (%llu made so far)", (unsigned long long)n, draws, ns / 1e6,
             atomic_load_explicit(&g_sa_live, memory_order_relaxed), (unsigned long long)atomic_load_explicit(&g_sa_c[SA_C_MADE], memory_order_relaxed));
}
// The walk ended (vka_exec.c vka_rp_exec): its draws are made, the jobs none took are dropped (a running one when its worker lets go of it)
void vka_sa_drop(void) {
    g_sa_trunc = 0;
    sa_lock();
    int n = 0; const uint64_t now = g_sa_nkeep ? now_ns() : 0;
    for (int k = 0; k < g_sa_ntab;) {
        sa_job* j = g_sa_tab[k];
        // (DM_VK_SHADER_ASYNC: a job of a skipped draw stays for the program's next draw, 10 s after its translation at most)
        if (j->keep && !(j->state == SA_DONE && now - j->t_done > 10000000000ull)) { k++; continue; }
        sa_unlist(k);
        if (j->state == SA_QUEUED) sa_dequeue(j);
        sa_unlib(j);
        sa_unref_locked(j); n++;
    }
    sa_unlock();
    if (n) sa_count(SA_C_UNUSED, (uint64_t)n);
}

// ---------- The draw takes its jobs (vka_draw.c resolve, on the thread making the draw: t_draw is its state) ----------
static _Thread_local sa_job* t_sa_hand[6]; static _Thread_local int t_sa_n;   // jobs checked for the program being resolved, for rc_new (sa_take)
// The job of slot out of the table: NULL when there is none or it was not started (dropped: the frame path translates); a running one is waited for
// (EglantinePS5, claim-cost) t_sa_waited (above): the ns this thread's last sa_detach (or early_wait) waited for a running job
static sa_job* sa_detach(uint64_t slot) {
    t_sa_waited = 0;
    if (!sa_maybe(slot, 1)) return NULL;   // (sa-lock: no job of the slot, known without the lock)
    atomic_fetch_add_explicit(&g_sa_maybe_c[1], 1, memory_order_relaxed);
    sa_lock();
    sa_job* j = NULL;
    for (int k = 0; k < g_sa_ntab && !j; k++) if (g_sa_tab[k]->slot == slot) { j = g_sa_tab[k]; sa_unlist(k); }
    if (j && j->inlib && j->st <= 1) { uint32_t n = 0; for (const sa_job* q = g_sa_lhead; q && q != j; q = q->next) n++; vka_lib_left(j->key, j->st == 1, j->t_done, n); }   // (DM_VK_LIB_TRACE_MS)
    if (j) sa_unlib(j);   // (its library, when no worker began it: the draw makes its own pipeline now)
    if (j && j->state == SA_QUEUED) { sa_dequeue(j); sa_unref_locked(j); j = NULL; sa_count(SA_C_TAKEN_OVER, 1); }
    else if (j && j->state == SA_RUNNING) {
        // (EglantinePS5: its worker raised to this thread's priority while it waits, DM_VK_BOOST; sa-job: DM_VK_SHADER_AHEAD_STEAL, _WAIT_MS: a job still
        // running then is let go below, and the frame path translates the stage itself)
        int tok, gave_up;
        t_sa_waited = sa_wait_run(j, &tok, &gave_up);
        sa_count(SA_C_WAITED, 1); sa_count(SA_C_WAIT_NS, t_sa_waited); vka_wait_note(VKA_W_SHADER, t_sa_waited, tok);
        if (j->state != SA_DONE) { sa_unref_locked(j); j = NULL; }
    } else if (j) sa_count(SA_C_READY, 1);
    sa_unlock();
    return j;
}
static int sa_same(const nvn_direct_shader* a, uint64_t va, const nvn_direct_shader* b, uint64_t vb) {
    const vka_cs_ref* const ref = vka_words_ref(a->spirv, a->spirv_words); if ((ref ? ref->words : a->spirv_words) != b->spirv_words || a->desc_count != b->desc_count || memcmp(a->local, b->local, sizeof a->local) || a->shared != b->shared || a->input_mask != b->input_mask ||
        a->output_mask != b->output_mask || a->per_primitive_outputs != b->per_primitive_outputs || a->ssbo_align != b->ssbo_align || a->uses_render_area != b->uses_render_area || va != vb ||
        (ref ? ref->hash != big_hash(b) : memcmp(a->spirv, b->spirv, a->spirv_words * 4)))
        return 0;
    for (uint32_t k = 0; k < a->desc_count; k++) if (memcmp(&a->descs[k], &b->descs[k], offsetof(nvn_direct_shader_desc, pool) + 1)) return 0;   // (not the padding after pool)
    return 1;
}
// Job j as the draw being made would translate its stage (stage i of p): the same code, address, settings and answers to every read its translation made
// (generic-first) d: the draw's state (t_draw for the draw being made, the look-ahead's for gen_ready); a kept speculative translation (j->gen) is asked its
// questions in their own terms (gen_check). check: DM_VK_SHADER_AHEAD_CHECK applies (d is t_draw)
static int sa_valid_d(sa_job* j, const prog_t* p, unsigned i, int gl_depth, uint32_t prim_inputs, const vka_dstate* d, int check) {
    if (!j->ok || !d || p->sd[i].data != j->data || j->gl_depth != gl_depth || j->prim_inputs != prim_inputs || (j->st == 0 && d->vin_types != (j->gen ? j->vin_types : j->d.vin_types))) return 0;   // (gen: translated without retyped inputs, or for those of lv_pick; may have no d: gsm_open)
    if (j->exact) return 1;   // (made with the state of a draw of this program that was skipped for it: what the frame path would have translated there and kept)
    if (j->log_over) return 0;
    // (guest-reads: the code area compared where it lies, gr_code_same; else copied and compared as before)
    uint32_t n = 0; uint8_t* code = NULL; const uint8_t* cur = NULL;
    int ok = gr_code_same(j->data, j->code, j->ncode);
    if (ok) { cur = j->code; n = j->ncode; }
    else { code = rc_copy_code(j->data, j->control, &n); ok = code && n == j->ncode && !memcmp(code, j->code, n); cur = code; gr_count(GR_CODE_COPIED, 1); }
    if (ok && j->gen) ok = gen_check(j, d, cur, n, NULL, 0);
    rc_ctx* x = ok && !j->gen ? calloc(1, sizeof *x) : NULL;
    if (x) { x->d = d; x->st = j->st; x->control = j->control; x->code = cur; x->ncode = n; } else if (!j->gen) ok = 0;
    uint8_t small[64]; sa_ent last = {.kind = 255};   // last: the answer that differs (255: the code), for sa_not_note
    for (size_t at = 0; !j->gen && ok && at + sizeof(sa_ent) <= j->log_n;) {
        sa_ent e; memcpy(&e, j->log + at, sizeof e); at += sizeof e;
        switch (e.kind) {
        case 0: ok = rc_cbuf(x, e.a, e.b) == e.c; break;
        case 1: {
            uint8_t* b = e.a <= sizeof small ? small : malloc(e.a);
            const int r = b ? rc_read(NULL, e.addr, b, e.a) : 0;
            ok = b && (r != 0) == (e.ok != 0) && (!r || !memcmp(b, j->log + at, e.a));
            if (b != small) free(b);
            if (e.ok) at += ((size_t)e.a + 7) & ~(size_t)7;
            break; }
        case 2: { uint32_t t = 0; int32_t f = 0; const int r = rc_texture(NULL, e.a, &t, &f); ok = (r != 0) == (e.ok != 0) && (!r || (t == e.b && (uint32_t)f == e.c)); break; }
        case 9: { sa_ask k; ok = sa_ask_answer(x, e.a, e.b, e.c, &k) == (e.ok != 0); break; } default: ok = 0; break;   // (9: DM_VK_SHADER_AHEAD_ASKS)
        } if (!ok) last = e;
    }
    if (ok && check && VKA_ENV("DM_VK_SHADER_AHEAD_CHECK", 0) > 0) {   // the frame path's own translation, compared
        nvn_direct_shader o; uint64_t vin = 0; char why[300] = "";
        const int tr = rc_translate(j->data, cur, n, j->control, d, prim_inputs, gl_depth, &o, &vin, why, sizeof why, NULL);
        ok = tr && sa_same(&j->o, j->vin_types, &o, vin);
        if (tr) vka_shader_translated_free(&o);
        sa_count(ok ? SA_C_CHECK_OK : SA_C_CHECK_BAD, 1);
        if (!ok) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 16) VRED("shaders ahead: %016llx (NVN stage %d) translated %s differs from the draw's own translation%s%s: the draw's is taken",
                                                                                 (unsigned long long)j->key, j->st, j->gen ? "speculatively (DM_VK_SHADER_GENERIC_WORDS)" : "ahead", tr ? "" : " (not translated: ", tr ? "" : why); }
    }
    free(x); free(code); if (!ok && check && !j->gen) sa_not_note(j, &last);
    return ok;
}
static int sa_valid(sa_job* j, const prog_t* p, unsigned i, int gl_depth, uint32_t prim_inputs) { return sa_valid_d(j, p, i, gl_depth, prim_inputs, t_draw, 1); }
// DM_VK_SHADER_ASYNC, a draw of program p (its stages s): 1 = every stage is made or has a finished job (the draw takes them below); 0 = some are being
// translated: each has a job now (one made here has the draw's own state and goes first), all of them kept past the walk for the program's next draw, and the
// draw is skipped. A stage that gets no job (no room, no code) is left to the frame path, as without the switch
static int sa_async_ready(const prog_t* p, const sa_stage* s, int n, int gl_depth) {
    int pending = 0;
    for (int k = 0; k < n; k++) {
        if (sa_made(s[k].slot)) continue;
        const int gr = gen_ready(p, &s[k], t_draw, gl_depth);
        if (gr == 2) {   // (early-translate: its speculative translation runs on a worker now)
            sa_job* g = gen_get(s[k].slot);
            if (g) { if (now_ns() - g->t_add < sa_async_ns()) pending++; sa_unref(g); }
        }
        if (gr) continue;
        sa_lock();
        sa_job* j = NULL;
        for (int i = 0; i < g_sa_ntab && !j; i++) if (g_sa_tab[i]->slot == s[k].slot) j = g_sa_tab[i];
        if (j) {
            if (!j->keep) { j->keep = 1; g_sa_nkeep++; }
            if (j->state == SA_QUEUED && g_sa_head != j) { sa_dequeue(j); j->next = g_sa_head; g_sa_head = j; if (!g_sa_tail) g_sa_tail = j; }
            if (j->state != SA_DONE && now_ns() - j->t_add < sa_async_ns()) pending++;   // (2 s without a translation, DM_VK_SHADER_ASYNC_MS: the frame path's after all, as without the switch)
        }
        sa_unlock();
        if (!j && sa_add(p, &s[k], t_draw, gl_depth, 1) == 2) pending++;
    }
    return !pending;
}
// (sa-lock) A lock of this file by name, for the lines
static const char* sl_lock_name(const rc_olock* l) {
    return l == &g_sa_mu ? "the jobs' lock" : l == &g_mu ? "the recompiler's tables" : l == &g_big_mu ? "the large shaders' notes" : l == &g_ecode_mu ? "the code pools' notes" : l ? "a lock" : "none";
}
// Before program p is resolved at the draw being made: its stages' jobs taken (the ones that are the draw's go to rc_new, sa_take). The answer is how many
// stages are left for the frame path to translate, their slots in excl (at most 6): the caller looks ahead for the rest of the walk then.
// -1 (DM_VK_SHADER_ASYNC): stages are being translated on the workers and the draw is to be skipped
// (EglantinePS5, claim-cost) Timed by part for the hitch report's "resolve" line (vka_sa_line2: the claims' time outside the waits for running jobs and the
// checks was not known): each part's wall time; from the first stage not made, the claim's wall and CPU time (two clock reads only for such claims, ~50 a cold
// frame, not for the thousands that find every stage made); a claim over SA_SLOW_NS logs its parts (the first SA_SLOW_LINES of a run)
enum { SA_SLOW_LINES = 32 };
static const uint64_t SA_SLOW_NS = 2000000ull;
int vka_sa_claim(const prog_t* p, uint64_t* excl, int* nexcl) {
    *nexcl = 0;
    if (!p || !p->serial || !t_draw) return 0;
    t_sa_frame = 1;   // (first-encounter: this thread's jobs are freed on vk-shafree, DM_VK_SHADER_AHEAD_REAP)
    const uint64_t c0 = now_ns();
    t_ol_claim = 1;   // (rc_olock: lock waits counted as the claims')
    t_sl_cl_ns = 0; t_sl_cl_tid = t_sl_cl_turns = t_sl_cl_raised = 0; t_sl_cl_lock = NULL;   // (sa-lock: its longest lock wait, for its slow line)
    const int gl_depth = !vka_depth_zero();
    sa_stage s[6]; const int n = sa_stages(p, vka_rc_gs_input(), vka_rc_vin_types(), gl_depth, s);
    uint64_t t = now_ns(), part[5] = {t - c0, 0, 0, 0, 0}, w0 = 0, cpu0 = 0, waited = 0, valid_ns = 0;   // part: stages, made, gen, table, drop
    int async = n > 0 && t_prim >= 0 && sa_async();
    if (!async && n > 0 && t_prim >= 0 && sa_async_big() > 0) {   // (DM_VK_SHADER_ASYNC_BIG_KB: only for a program with a large stage not made yet)
        for (int k = 0; k < n && !async; k++) {
            uint32_t nctl, ncode; nvn_ctl_lens(s[k].control->bytes, &nctl, &ncode);
            async = ncode >= (uint32_t)sa_async_big() * 1024u && ncode < (1u << 24) && !sa_made(s[k].slot);
        }
    }
    if (async && !sa_async_ready(p, s, n, gl_depth)) {
        static _Atomic int nl; if (!sa_async() && atomic_fetch_add(&nl, 1) < 16) VLOG("shaders ahead: a draw of program serial %llu is skipped while its large shader is translated on the workers (DM_VK_SHADER_ASYNC_BIG_KB)", (unsigned long long)p->serial);
        sa_count(SA_C_ASYNC_SKIP, 1); t_ol_claim = 0; sa_count(SA_C_CL_STAGES_NS, part[0]); return -1;
    }
    int need = 0;
#define SA_PART(k) do { const uint64_t u_ = now_ns(); part[k] += u_ - t; t = u_; } while (0)
    for (int k = 0; k < n; k++) {
        const int made = sa_made(s[k].slot);
        SA_PART(1);
        if (made) continue;
        if (!w0) { w0 = t; cpu0 = vka_sa_cpu_ns(); vka_stall_note(); }   // (first-view, DM_VK_STALL_WIDE: a draw that met a stage new to the run: more of them come, and their libraries)
        // (generic-first) the stage's speculative translation, when it is this draw's: taken before any job of the look-ahead (which made none for it when it
        // found the same; one made all the same is left to the walk's end, not waited for)
        sa_job* g = gen_get(s[k].slot);
        SA_PART(2);
        if (g && g->early) {   // (early-translate) a worker translates it now: waited for; not started: dropped, and the stage goes on as without it
            const int same = g->control == s[k].control && g->key == s[k].key && p->sd[s[k].i].data == g->data && g->gl_depth == gl_depth;
            if (!early_wait(g, same)) { sa_unref(g); g = NULL; }
            const uint64_t u = now_ns(); waited += t_sa_waited; part[2] += u - t - (t_sa_waited < u - t ? t_sa_waited : u - t); t = u;
        }
        int refused = 0;
        if (!g && s[k].st == 5) { g = csk_find(s[k].slot, s[k].key, s[k].control, p, s[k].i, gl_depth, t_draw, 1, &refused); if (refused) atomic_fetch_add_explicit(&g_csk_c[CSK_C_NOT], 1, memory_order_relaxed); SA_PART(2); }   // (first-view)
        if (g && g->zip) {   // (spec-keep: its answers looked at first, then a copy opened for this draw)
            char why[200] = "";
            sa_job* const o = g->control == s[k].control && g->key == s[k].key && gsm_answers(g, p, s[k].i, gl_depth, s[k].pin, t_draw, why, sizeof why) ? gsm_open(g) : NULL;
            if (!o) {
                refused = 1; sa_count(SA_C_GEN_NOT, 1); atomic_fetch_add_explicit(&g_gsm_c[GSM_C_NOT], 1, memory_order_relaxed);
                static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 40)
                    VLOG("shaders ahead: %016llx (NVN stage %d, %zu SPIR-V words): the translation kept for its draw is not this draw's: %s", (unsigned long long)g->key, g->st, (size_t)g->o.spirv_words, why[0] ? why : "its control section, or no memory");
            }
            sa_unref(g); g = o;
            SA_PART(2);
        }
        if (g) {
            const uint64_t tg = now_ns();
            const int gv = g->control == s[k].control && g->key == s[k].key && t_sa_n < 6 && sa_valid(g, p, s[k].i, gl_depth, s[k].pin);
            t = now_ns(); sa_count(SA_C_VALID_NS, t - tg); valid_ns += t - tg;
            if (gv) { t_sa_hand[t_sa_n++] = g; continue; }
            sa_count(SA_C_GEN_NOT, 1); if (g->gsmall) atomic_fetch_add_explicit(&g_gsm_c[GSM_C_NOT], 1, memory_order_relaxed); sa_unref(g);
            refused = 1;
            SA_PART(4);
        }
        const int live = atomic_load_explicit(&g_sa_live, memory_order_relaxed) != 0;
        sa_job* j = live ? sa_detach(s[k].slot) : NULL;
        if (live) { const uint64_t u = now_ns(); waited += t_sa_waited; part[3] += u - t - (t_sa_waited < u - t ? t_sa_waited : u - t); t = u; }
        const uint64_t t0 = j ? now_ns() : 0;
        const int valid = j && j->control == s[k].control && j->key == s[k].key && t_sa_n < 6 && sa_valid(j, p, s[k].i, gl_depth, s[k].pin);
        if (j) { t = now_ns(); sa_count(SA_C_VALID_NS, t - t0); valid_ns += t - t0; }
        if (valid) { t_sa_hand[t_sa_n++] = j; continue; }
        if (j) { if (j->ok) sa_count(SA_C_MISMATCH, 1); sa_unref(j); SA_PART(4); } else sa_count(SA_C_NOJOB, 1);
        left_note(s[k].key, refused, s[k].st == 0 && vka_rc_vin_types()); if (refused) { gsm_drop(s[k].slot); if (s[k].st == 5) csk_drop(s[k].slot); }
        excl[(*nexcl)++] = s[k].slot; need++;
    }
#undef SA_PART
    t_ol_claim = 0;
    sa_count(SA_C_CL_STAGES_NS, part[0]); sa_count(SA_C_CL_MADE_NS, part[1]); if (part[2]) sa_count(SA_C_CL_GEN_NS, part[2]);
    if (part[3]) sa_count(SA_C_CL_TAB_NS, part[3]); if (part[4]) sa_count(SA_C_CL_DROP_NS, part[4]);
    const uint64_t all = now_ns() - c0, w = w0 ? now_ns() - w0 : 0, cpu = w0 ? vka_sa_cpu_ns() - cpu0 : 0;
    if (w0) { sa_count(SA_C_CL_N, 1); sa_count(SA_C_CL_WALL_NS, w); sa_count(SA_C_CL_CPU_NS, cpu); }
    if (all - (waited + valid_ns < all ? waited + valid_ns : all) >= SA_SLOW_NS) {   // (over it outside the waits for jobs and the checks)
        sa_count(SA_C_CL_SLOW, 1);
        static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < SA_SLOW_LINES) {
            // (sa-lock) its longest wait for a lock of this file (sl_lock), the lock and the thread that held it longest meanwhile
            char who[SL_NAME_LEN + 32] = "", lk[200] = "no lock of the shader-ahead tables waited for past its spin";
            if (t_sl_cl_ns) {
                sl_name_of(t_sl_cl_tid, who, sizeof who);
                snprintf(lk, sizeof lk, "the longest lock wait %.2f ms (%s), held longest meanwhile by %s; %d holders in turn, %d raised", t_sl_cl_ns / 1e6, sl_lock_name(t_sl_cl_lock), who,
                         t_sl_cl_turns, t_sl_cl_raised);
            }
            VLOG("shaders ahead: a claim took %.2f ms (program serial %llu, %d stages, %d left to the frame path): stages %.2f, made checks %.2f, speculative lookups %.2f, "
                 "job table %.2f, waits for running jobs %.2f, checks %.2f, jobs let go %.2f; %.2f ms of CPU in the %.2f ms from its first stage not made (0: every stage made); %s",
                 all / 1e6, (unsigned long long)p->serial, n, need, part[0] / 1e6, part[1] / 1e6, part[2] / 1e6, part[3] / 1e6, waited / 1e6, valid_ns / 1e6, part[4] / 1e6, cpu / 1e6, w / 1e6, lk);
        }
    }
    return need;
}
// The frame path resolved a program (vka_draw.c resolve) with stages to translate itself (self), or from the jobs it took alone: the time it took and the
// CPU time the thread got meanwhile
uint64_t vka_sa_cpu_ns(void) { struct timespec ts; return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) ? 0 : (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
int vka_sa_handed(void) { return t_sa_n; }
void vka_sa_frame_time(int self, uint64_t wall_ns, uint64_t cpu_ns) {
    sa_count(self ? SA_C_FRAME_N : SA_C_TAKE_N, 1); sa_count(self ? SA_C_FRAME_NS : SA_C_TAKE_NS, wall_ns); sa_count(self ? SA_C_FRAME_CPU_NS : SA_C_TAKE_CPU_NS, cpu_ns);
}
// After the program is resolved: the jobs it took given back (rc_new copied what it made from them)
void vka_sa_release(void) {
    if (!t_sa_n) return;
    sa_lock();   // (sa-lock: once for them all)
    for (int k = 0; k < t_sa_n; k++) { if (!t_sa_hand[k]->taken && !t_sa_hand[k]->gen) sa_count(SA_C_UNUSED, 1); sa_unref_locked(t_sa_hand[k]); t_sa_hand[k] = NULL; }
    t_sa_n = 0;
    sa_unlock();
}
// ---------- Stages a draw translates itself, made together (DM_VK_SHADER_AHEAD_PAR, live; default 1, 0 = one after another as before) ----------
// A program whose draw finds two or more stages with no job (the walk's first draw, a stage past the look-ahead) had them translated one after another on the
// frame path, under g_make_mu (rc_new): a cold vertex and pixel shader pair costs both their times there. Now each such stage gets a job with the draw's own
// state at the head of the workers' queue (sa_add, as DM_VK_SHADER_ASYNC's: made with the draw's state, so taken without the checks), this thread translates the
// ones no worker has started yet (it steals them from the queue), waits for those a worker runs, and the draw takes them all as jobs (sa_take through rc_new).
// With the workers idle the pair takes the longer of the two; with them busy this thread translates both, as before. Called by resolve (vka_draw.c) after its
// look-ahead (the later draws' jobs queue behind these). A stage that gets no job (no room) or whose job a check refuses is translated by rc_new as before
int vka_sa_par(const prog_t* p, const uint64_t* excl, int nexcl) {
    if (VKA_ENV("DM_VK_SHADER_AHEAD_PAR", 1) <= 0 || !p || !p->serial || !t_draw || nexcl < 2 || vka_stopping()) return 0;
    const int gl_depth = !vka_depth_zero();
    sa_stage s[6]; const int n = sa_stages(p, vka_rc_gs_input(), vka_rc_vin_types(), gl_depth, s);
    sa_stage mine[6]; int nm = 0;
    for (int k = 0; k < n; k++)
        for (int e = 0; e < nexcl; e++) if (s[k].slot == excl[e]) { mine[nm++] = s[k]; break; }
    if (nm < 2) return 0;
    int jobs = 0;
    for (int k = 0; k < nm; k++) if (sa_add(p, &mine[k], t_draw, gl_depth, 2)) jobs++;   // (1: one was listed already, another thread's: taken the same way)
    if (!jobs) return 0;
    sa_count(SA_C_PAR_PROGS, 1);
    // The jobs no worker has started, translated here one after another (the workers take the others meanwhile)
    const int who = t_gr_who;
    for (;;) {
        sa_job* j = NULL;
        sa_lock();
        for (int k = 0; k < g_sa_ntab && !j; k++) {
            sa_job* q = g_sa_tab[k];
            if (q->state != SA_QUEUED) continue;
            for (int m = 0; m < nm && !j; m++) if (q->slot == mine[m].slot) j = q;
        }
        if (j) { sa_dequeue(j); j->state = SA_RUNNING; j->refs++; j->tid = (int)gettid(); j->t_start = now_ns(); }
        sa_unlock();
        if (!j) break;
        const uint64_t t0 = now_ns(), c0 = vka_sa_cpu_ns();
        sa_translate(j);
        const uint64_t dt = now_ns() - t0;
        j->cpu_ns = vka_sa_cpu_ns() - c0;
        sa_count(SA_C_PAR_SELF, 1); sa_count(SA_C_PAR_SELF_NS, dt);
        if (!j->ok) sa_count(SA_C_FAILED, 1);
        sa_lock();
        if (j->ok) { const size_t b = j->o.spirv_words * 4 + (size_t)j->o.desc_count * sizeof *j->o.descs; j->bytes += b; g_sa_bytes += b; }
        j->bytes += j->log_cap; g_sa_bytes += j->log_cap;
        j->t_done = now_ns(); sa_ran_locked(j, dt, 0); j->state = SA_DONE; sl_cond_wake(&g_sa_done_cv, 1);
        sa_unref_locked(j);   // (the table's reference stays: taken below; no library: the draw makes its pipeline now)
        sa_unlock();
    }
    t_gr_who = who;
    // Each stage's job taken (one a worker runs waited for), as vka_sa_claim takes the look-ahead's
    int taken = 0;
    for (int k = 0; k < nm; k++) {
        const uint64_t t0 = now_ns();
        sa_job* j = sa_detach(mine[k].slot);
        const uint64_t t1 = now_ns();
        if (t1 - t0 > 100000ull) { sa_count(SA_C_PAR_WAITED, 1); sa_count(SA_C_PAR_WAIT_NS, t1 - t0); }
        if (!j) continue;
        const int valid = j->control == mine[k].control && j->key == mine[k].key && t_sa_n < 6 && sa_valid(j, p, mine[k].i, gl_depth, mine[k].pin);
        sa_count(SA_C_VALID_NS, now_ns() - t1);
        if (valid) { t_sa_hand[t_sa_n++] = j; taken++; continue; }
        if (j->ok) sa_count(SA_C_MISMATCH, 1);
        sa_unref(j);
    }
    sa_count(SA_C_PAR_TAKEN, (uint64_t)taken);
    return taken;
}
// resolve (vka_draw.c), every program it looked up past its memo: its whole time (on the replay thread or a DM_VK_PAR worker), its claim's, and when it had nothing
// to translate and took no job (the counted parts of the hitch report's lines leave such a program out), how long vka_prog_shaders took
// (EglantinePS5, claim-cost) and, on the replay thread, its other parts: the look-aheads it started, the stages made together (vka_sa_par), vka_prog_shaders with
// them, the jobs given back (vka_sa_release): what is left of its time is the hitch report's "the rest"
void vka_sa_resolve_note(int worker, uint64_t all_ns, uint64_t claim_ns, uint64_t untimed_ns, int untimed, uint64_t look_ns, uint64_t par_ns, uint64_t shaders_ns, uint64_t rel_ns) {
    sa_count(worker ? SA_C_R_WORK_NS : SA_C_R_MAIN_NS, all_ns);
    if (claim_ns) sa_count(SA_C_R_CLAIM_NS, claim_ns);
    if (untimed) { sa_count(SA_C_R_UNT_N, 1); sa_count(SA_C_R_UNT_NS, untimed_ns); }
    if (worker) return;
    if (claim_ns) sa_count(SA_C_R_MCLAIM_NS, claim_ns);
    if (look_ns) sa_count(SA_C_R_LOOK_NS, look_ns);
    if (par_ns) sa_count(SA_C_R_PAR_NS, par_ns);
    sa_count(SA_C_R_SH_NS, shaders_ns);
    if (rel_ns) sa_count(SA_C_R_REL_NS, rel_ns);
}

// disk_get for a slot no earlier run kept: a job this thread took for it, as a kept translation (its arrays the job's, given back by vka_sa_release),
// written to the file as rc_new's own translation would be (disk_put). rc_new counts it as kept (g_cached): taken back here, as it was translated in this run
static int sa_take(uint64_t slot, nvn_direct_shader* o, uint64_t* vin_types, int* gl_depth, uint32_t* prim, const rc_control** control, const uint8_t** c1, uint32_t* c1_len) {
    sa_job* j = NULL;
    for (int k = 0; k < t_sa_n && !j; k++) if (t_sa_hand[k]->slot == slot && !t_sa_hand[k]->taken) j = t_sa_hand[k];
    if (!j) return 0;
    j->taken = 1;
    *o = j->o; *vin_types = j->vin_types; *gl_depth = j->gl_depth; *prim = j->o.per_primitive_outputs; *control = j->control;
    uint32_t a, e; rc_c1_range(j->control, &a, &e);
    *c1 = a < e && e <= j->ncode ? j->code + a : NULL; *c1_len = *c1 ? e - a : 0;
    disk_put(slot, j->key, j->prim_inputs, &j->o, j->vin_types, j->gl_depth, j->control, *c1, *c1_len);
    lv_drawn(j->key, j->st, &j->o, j->vin_types, j->gen ? "ahead of the look-ahead" : "by the look-ahead");
    big_draw(j->key, j->st, &j->o, j->gen ? 2 : 1, 0);   // (guest-reads: a large shader's line)
    if (j->st == 5) cs_learn(j->key, &j->o, j->data);
    g_cached--;
    if (j->gen) {   // (generic-first: out of the kept ones; this thread's reference holds it until vka_sa_release)
        if (j->st == 5) atomic_fetch_add_explicit(&g_csk_c[CSK_C_TAKEN], 1, memory_order_relaxed);   // (first-view: its entries go below)
        else gen_remove(j);
        sa_count(SA_C_GEN_TAKEN, 1); if (j->gkept) gsm_drop(j->slot);
        if (j->gsmall) atomic_fetch_add_explicit(&g_gsm_c[GSM_C_TAKEN], 1, memory_order_relaxed);   // (first-encounter: counted on its own line, not logged one by one)
        static _Atomic int n; if (!j->gsmall && atomic_fetch_add(&n, 1) < 64) VLOG("shaders ahead: %016llx (NVN stage %d, %zu SPIR-V words) taken from its speculative translation, made %.1f s before its first draw (DM_VK_SHADER_GENERIC_WORDS; compute: DM_VK_SPEC_CS_KEEP_MIB)",
                                                                     (unsigned long long)j->key, j->st, (size_t)j->o.spirv_words, (now_ns() - j->t_done) / 1e9);
    } else
    sa_count(SA_C_USED, 1);
    if (j->st == 5) csk_drop(j->slot);
    return 1;
}

// The hitch report's line (vka_perf.c): the counts since its last line, then the run's ("" before the first look-ahead)
void vka_sa_line(char* out, size_t n) {
    static uint64_t prev[SA_C_N];
    uint64_t c[SA_C_N], d[SA_C_N];
    for (int k = 0; k < SA_C_N; k++) { c[k] = atomic_load_explicit(&g_sa_c[k], memory_order_relaxed); d[k] = c[k] - prev[k]; prev[k] = c[k]; }
    out[0] = 0;
    if (!c[SA_C_SCANS]) return;
    snprintf(out, n, "shaders ahead, since the last hitch line: %llu started (%llu look-aheads, %.1f ms, %llu draws), %llu ready in time, %llu waited for (%.1f ms), %llu translated by the draw (not started), "
                     "%llu not the draw's, %llu not used, %llu not translated, %llu made into the caches%s; so far %llu started, %llu taken (%llu ready, %llu waited for %.1f ms), %llu not the draw's",
             (unsigned long long)d[SA_C_MADE], (unsigned long long)d[SA_C_SCANS], d[SA_C_SCAN_NS] / 1e6, (unsigned long long)d[SA_C_SCAN_DRAWS], (unsigned long long)d[SA_C_READY],
             (unsigned long long)d[SA_C_WAITED], d[SA_C_WAIT_NS] / 1e6, (unsigned long long)d[SA_C_TAKEN_OVER], (unsigned long long)d[SA_C_MISMATCH], (unsigned long long)d[SA_C_UNUSED],
             (unsigned long long)d[SA_C_FAILED], (unsigned long long)d[SA_C_LIB], c[SA_C_CHECK_OK] + c[SA_C_CHECK_BAD] ? (c[SA_C_CHECK_BAD] ? " (CHECK: differences)" : " (CHECK: the same)") : "",
             (unsigned long long)c[SA_C_MADE], (unsigned long long)c[SA_C_USED], (unsigned long long)c[SA_C_READY], (unsigned long long)c[SA_C_WAITED], c[SA_C_WAIT_NS] / 1e6,
             (unsigned long long)c[SA_C_MISMATCH]);
}

// The hitch report's second line: times and the cold-run switches' counts since its last line ("" when nothing happened)
void vka_sa_line2(char* out, size_t n) {
    static uint64_t prev[SA_C_N];
    uint64_t c[SA_C_N], d[SA_C_N];
    for (int k = 0; k < SA_C_N; k++) { c[k] = atomic_load_explicit(&g_sa_c[k], memory_order_relaxed); d[k] = c[k] - prev[k]; prev[k] = c[k]; }
    const uint64_t mx = atomic_exchange_explicit(&g_sa_tr_max, 0, memory_order_relaxed);
    out[0] = 0;
    // (EglantinePS5, measurement) Where resolve's time went (the hitch's "translate" is its sum over every thread): bench-t2-3p's frame 1626 had translate 1819 ms
    // while the counted parts below came to ~50 ms
    // (claim-cost) the claims' time by part, the stage lookups answered without g_mu, and the waits for g_mu and g_sa_mu (rc_olock): in the claims, and everywhere
    static uint64_t fprev[2], lprev[2][2][3];
    uint64_t fd[2], ld[2][2][3], lc[2][2][3];
    for (int k = 0; k < 2; k++) { const uint64_t f = atomic_load_explicit(&g_sa_fast[k], memory_order_relaxed); fd[k] = f - fprev[k]; fprev[k] = f; }
    ol_counts(&g_mu, lc[0]); ol_counts(&g_sa_mu, lc[1]);
    for (int l = 0; l < 2; l++) for (int w = 0; w < 2; w++) for (int k = 0; k < 3; k++) { ld[l][w][k] = lc[l][w][k] - lprev[l][w][k]; lprev[l][w][k] = lc[l][w][k]; }
    // (sa-lock) the waits through sl_lock since the last line: past the spin, met more than one holder, holders raised; the longest and its holder; the draws'
    // lookups answered without the lock (sa_maybe)
    static uint64_t slprev[3], mprev[2];
    uint64_t sld[3], md[2];
    for (int k = 0; k < 3; k++) { const uint64_t v = atomic_load_explicit(&g_sl_c[k], memory_order_relaxed); sld[k] = v - slprev[k]; slprev[k] = v; }
    for (int k = 0; k < 2; k++) { const uint64_t v = atomic_load_explicit(&g_sa_maybe_c[k], memory_order_relaxed); md[k] = v - mprev[k]; mprev[k] = v; }
    char sl[360], slwho[SL_NAME_LEN + 32];
    const uint64_t slong = atomic_exchange_explicit(&g_sl_long_ns, 0, memory_order_relaxed);
    sl_name_of(atomic_load_explicit(&g_sl_long_tid, memory_order_relaxed), slwho, sizeof slwho);
    snprintf(sl, sizeof sl, "the shader-ahead locks (DM_VK_SA_LOCK_RAISE: each holder raised in turn): %llu waits past the spin, %llu of them met more than one holder, %llu holders "
             "raised, the longest %.2f ms (%s, held longest by %s); stage lookups without the jobs' lock %llu, with it %llu",
             (unsigned long long)sld[0], (unsigned long long)sld[1], (unsigned long long)sld[2], slong / 1e6, sl_lock_name(atomic_load_explicit(&g_sl_long_lock, memory_order_relaxed)),
             slong ? slwho : "-", (unsigned long long)md[0], (unsigned long long)md[1]);
    if (d[SA_C_R_MAIN_NS] + d[SA_C_R_WORK_NS] >= 1000000ull) {
        VLOG("hitch:   shaders ahead, resolve since the last hitch line: %.1f ms on the replay thread, %.1f ms on the DM_VK_PAR workers; claims %.1f ms (waits for running jobs "
             "%.1f, checks %.1f); programs with nothing to translate and no job %llu (%.1f ms); made together (DM_VK_SHADER_AHEAD_PAR) %llu programs, %llu jobs, %llu translated "
             "by the draw's thread (%.1f ms), %llu waited for (%.1f ms), %llu taken",
             d[SA_C_R_MAIN_NS] / 1e6, d[SA_C_R_WORK_NS] / 1e6, d[SA_C_R_CLAIM_NS] / 1e6, d[SA_C_WAIT_NS] / 1e6, d[SA_C_VALID_NS] / 1e6,
             (unsigned long long)d[SA_C_R_UNT_N], d[SA_C_R_UNT_NS] / 1e6, (unsigned long long)d[SA_C_PAR_PROGS], (unsigned long long)d[SA_C_PAR_JOBS],
             (unsigned long long)d[SA_C_PAR_SELF], d[SA_C_PAR_SELF_NS] / 1e6, (unsigned long long)d[SA_C_PAR_WAITED], d[SA_C_PAR_WAIT_NS] / 1e6,
             (unsigned long long)d[SA_C_PAR_TAKEN]);
        // (claim-cost; a line of its own: a log line holds 1024 bytes) the rest of the claims' time by part (the waits for running jobs and the checks are above)
        const uint64_t known = d[SA_C_R_MCLAIM_NS] + d[SA_C_R_LOOK_NS] + d[SA_C_R_SH_NS] + d[SA_C_R_REL_NS];
        VLOG("hitch:   shaders ahead, resolve on the replay thread by part: claims %.1f ms, look-aheads %.1f, the program's shaders %.1f (of it stages made together %.1f), "
             "jobs given back %.1f, the rest %.1f",
             d[SA_C_R_MCLAIM_NS] / 1e6, d[SA_C_R_LOOK_NS] / 1e6, d[SA_C_R_SH_NS] / 1e6, d[SA_C_R_PAR_NS] / 1e6, d[SA_C_R_REL_NS] / 1e6,
             (d[SA_C_R_MAIN_NS] > known ? d[SA_C_R_MAIN_NS] - known : 0) / 1e6);
        VLOG("hitch:   shaders ahead, the claims' parts: stages %.1f ms, made checks %.1f, speculative lookups %.1f, job table %.1f, jobs let go %.1f (control sections "
             "and made slots known without the recompiler's lock %llu / %llu); %llu claims met a stage not made: %.1f ms from there with %.1f ms of CPU, %llu over %.0f ms "
             "outside the waits and checks; lock waits in the claims (DM_VK_LOCK_RAISE: the holder raised meanwhile): the recompiler's tables %llu (%.1f ms, raised %llu), "
             "the jobs' %llu (%.1f ms, raised %llu); all threads' waits for them %llu (%.1f ms) and %llu (%.1f ms)",
             d[SA_C_CL_STAGES_NS] / 1e6, d[SA_C_CL_MADE_NS] / 1e6, d[SA_C_CL_GEN_NS] / 1e6, d[SA_C_CL_TAB_NS] / 1e6, d[SA_C_CL_DROP_NS] / 1e6,
             (unsigned long long)fd[0], (unsigned long long)fd[1], (unsigned long long)d[SA_C_CL_N], d[SA_C_CL_WALL_NS] / 1e6, d[SA_C_CL_CPU_NS] / 1e6,
             (unsigned long long)d[SA_C_CL_SLOW], SA_SLOW_NS / 1e6,
             (unsigned long long)ld[0][1][0], ld[0][1][1] / 1e6, (unsigned long long)ld[0][1][2], (unsigned long long)ld[1][1][0], ld[1][1][1] / 1e6, (unsigned long long)ld[1][1][2],
             (unsigned long long)(ld[0][0][0] + ld[0][1][0]), (ld[0][0][1] + ld[0][1][1]) / 1e6, (unsigned long long)(ld[1][0][0] + ld[1][1][0]), (ld[1][0][1] + ld[1][1][1]) / 1e6);
        VLOG("hitch:   shaders ahead, %s", sl);   // (sa-lock; a line of its own: a log line holds 1024 bytes)
    }
    {   // (early-translate) the large shaders' speculative translations made on the workers
        static uint64_t eprev[EC_N]; uint64_t e[EC_N], ed[EC_N], any = 0;
        for (int k = 0; k < EC_N; k++) { e[k] = atomic_load_explicit(&g_ec[k], memory_order_relaxed); ed[k] = e[k] - eprev[k]; eprev[k] = e[k]; any |= ed[k]; }
        if (any) VLOG("hitch:   shaders ahead, large shaders' speculative translations on the workers (DM_VK_SPEC_EARLY_KB) since the last hitch line: queued as the game set them %llu, "
                      "from shader code pools %llu, translated %llu (%.1f ms), waited for by a draw %llu (%.1f ms), not started when their stage was met (dropped) %llu, no room %llu; "
                      "so far %llu queued, %llu translated, %llu waited for (%.1f ms), %llu dropped",
                      (unsigned long long)ed[EC_SET], (unsigned long long)ed[EC_CODE], (unsigned long long)ed[EC_RAN], ed[EC_RAN_NS] / 1e6, (unsigned long long)ed[EC_WAITED], ed[EC_WAIT_NS] / 1e6,
                      (unsigned long long)ed[EC_DROPPED], (unsigned long long)ed[EC_FULL], (unsigned long long)(e[EC_SET] + e[EC_CODE]), (unsigned long long)e[EC_RAN],
                      (unsigned long long)e[EC_WAITED], e[EC_WAIT_NS] / 1e6, (unsigned long long)e[EC_DROPPED]);
    }
    {   // (first-encounter) the small speculative translations kept for their draws (DM_VK_SHADER_GENERIC_SMALL) and the jobs freed on vk-shafree (DM_VK_SHADER_AHEAD_REAP)
        static uint64_t gprev[GSM_C_N], rprev[3]; uint64_t g[GSM_C_N], gd[GSM_C_N], r[3], rd[3], any = 0;
        for (int k = 0; k < GSM_C_N; k++) { g[k] = atomic_load_explicit(&g_gsm_c[k], memory_order_relaxed); gd[k] = g[k] - gprev[k]; gprev[k] = g[k]; any |= gd[k]; }
        for (int k = 0; k < 3; k++) { r[k] = atomic_load_explicit(&g_sa_reap_c[k], memory_order_relaxed); rd[k] = r[k] - rprev[k]; rprev[k] = r[k]; any |= rd[k]; }
        if (any) {
            sa_lock(); const int nk = g_ngsm; const uint64_t kb = g_gsm_bytes; sa_unlock();
            VLOG("hitch:   shaders ahead, small speculative translations kept for their draws (DM_VK_SHADER_GENERIC_SMALL) since the last hitch line: kept %llu, taken by "
                 "their draws %llu, not their draws' %llu, put out for newer sets %llu, not kept (older sets) %llu; held now %d (%.1f MiB); so far kept %llu, taken %llu, "
                 "not their draws' %llu; jobs' memory handed to vk-shafree (DM_VK_SHADER_AHEAD_REAP) %llu (%.2f ms), freed there %llu",
                 (unsigned long long)gd[GSM_C_KEPT], (unsigned long long)gd[GSM_C_TAKEN], (unsigned long long)gd[GSM_C_NOT], (unsigned long long)gd[GSM_C_OUT],
                 (unsigned long long)gd[GSM_C_REFUSED], nk, kb / 1048576.0, (unsigned long long)g[GSM_C_KEPT], (unsigned long long)g[GSM_C_TAKEN],
                 (unsigned long long)g[GSM_C_NOT], (unsigned long long)rd[0], rd[1] / 1e6, (unsigned long long)rd[2]);
        }
    }
    {   // (first-view) the compute translations kept for their dispatches (DM_VK_SPEC_CS_KEEP_MIB)
        static uint64_t kp[CSK_C_N]; uint64_t kc[CSK_C_N], kd[CSK_C_N], any = 0;
        for (int k = 0; k < CSK_C_N; k++) { kc[k] = atomic_load_explicit(&g_csk_c[k], memory_order_relaxed); kd[k] = kc[k] - kp[k]; kp[k] = kc[k]; any |= kd[k]; }
        if (any) {
            sa_lock(); const int nk = atomic_load_explicit(&g_ncsk, memory_order_relaxed); const uint64_t kb = g_csk_bytes; sa_unlock();
            VLOG("hitch:   shaders ahead, compute translations kept for their dispatches (DM_VK_SPEC_CS_KEEP_MIB) since the last hitch line: kept %llu, taken %llu, programs none was right for %llu, "
                 "no room %llu; held now %d (%.1f MiB); so far kept %llu, taken %llu, none right %llu", (unsigned long long)kd[CSK_C_KEPT], (unsigned long long)kd[CSK_C_TAKEN], (unsigned long long)kd[CSK_C_NOT],
                 (unsigned long long)kd[CSK_C_ROOM], nk, kb / 1048576.0, (unsigned long long)kc[CSK_C_KEPT], (unsigned long long)kc[CSK_C_TAKEN], (unsigned long long)kc[CSK_C_NOT]);
        }
    }
    {   // (spec-keep) the stages the draws' claims left to the frame path (left_note)
        static uint64_t lp[6][3]; uint64_t ld[6][3], any = 0;
        for (int a = 0; a < 6; a++) for (int b = 0; b < 3; b++) { const uint64_t c = atomic_load_explicit(&g_left_c[a][b], memory_order_relaxed); ld[a][b] = c - lp[a][b]; lp[a][b] = c; any |= ld[a][b]; }
#define LD_(a) (unsigned long long)ld[a][0], (unsigned long long)ld[a][1], (unsigned long long)ld[a][2]
        if (any) VLOG("hitch:   shaders ahead, stages the draws found no translation for since the last hitch line, by how long before the game set them (no speculative translation yet / made but not kept / kept "
                      "and not the draw's): under 50 ms %llu/%llu/%llu, 200 ms %llu/%llu/%llu, 1 s %llu/%llu/%llu, 10 s %llu/%llu/%llu, longer %llu/%llu/%llu, not known %llu/%llu/%llu; of all so far %llu vertex shaders with integer inputs",
                      LD_(1), LD_(2), LD_(3), LD_(4), LD_(5), LD_(0), (unsigned long long)atomic_load_explicit(&g_left_vin, memory_order_relaxed));
#undef LD_
    }
    {   // (sa-job) the longest worker translation and the longest wait for a running job since the last hitch line (sa_ran_locked, sa_wait_run)
        sa_lock(); const typeof(g_sa_jw) jw = g_sa_jw; const typeof(g_sa_ww) ww = g_sa_ww; memset(&g_sa_jw, 0, sizeof g_sa_jw); memset(&g_sa_ww, 0, sizeof g_sa_ww); sa_unlock();
        if (jw.wall || ww.wait)
            VLOG("hitch:   shaders ahead, jobs since the last hitch line: the workers' %llu translations %.1f ms wall, %.1f ms of their CPU, %.1f ms queued before a worker began "
                 "them (expected now %.2f us of CPU a byte of code); the longest %016llx (NVN stage %d, %.1f KiB of code, %u SPIR-V words): queued %.1f ms, %.1f ms wall with "
                 "%.1f ms of CPU; the longest wait for a running job %.1f ms: %016llx (NVN stage %d, %.1f KiB of code, %u SPIR-V words; expected %.1f ms of CPU), queued %.1f ms, "
                 "running %.1f ms when the draw met it (worker raised: %d), %s %.1f ms wall with %.1f ms of CPU, the draw woke %.2f ms after its end; "
                 "given up to the frame path (DM_VK_SHADER_AHEAD_STEAL) %llu (%.1f ms waited)",
                 (unsigned long long)d[SA_C_TR_N], d[SA_C_TR_NS] / 1e6, d[SA_C_TR_CPU_NS] / 1e6, d[SA_C_TR_QUEUE_NS] / 1e6,
                 atomic_load_explicit(&g_sa_rate, memory_order_relaxed) / 16e3,
                 (unsigned long long)jw.key, jw.st, jw.ncode / 1024.0, jw.words, jw.queue / 1e6, jw.wall / 1e6, jw.cpu / 1e6,
                 ww.wait / 1e6, (unsigned long long)ww.key, ww.st, ww.ncode / 1024.0, ww.words, ww.est / 1e6, ww.queue / 1e6, ww.ran / 1e6, ww.tok,
                 ww.stolen ? "let go (still running) after" : "ended at", ww.wall / 1e6, ww.cpu / 1e6, ww.lag / 1e6,
                 (unsigned long long)d[SA_C_STEAL], d[SA_C_STEAL_NS] / 1e6);
    }
    if (!d[SA_C_TR_N] && !d[SA_C_FRAME_N] && !d[SA_C_TAKE_N] && !d[SA_C_ASYNC_SKIP] && !d[SA_C_LIB_NS] && !d[SA_C_LJOB]) return;
    snprintf(out, n, "shaders ahead, times since the last hitch line: workers translated %llu in %.1f ms with %.1f ms of CPU (longest %.1f; %.1f ms in %llu reads), libraries %.1f ms (%llu left to their draws); "
                     "draws checked their jobs %.1f ms and made %llu programs' shaders from them in %.1f ms with %.1f ms of CPU; the frame path translated for %llu programs %.1f ms with %.1f ms of CPU "
                     "(%llu stages without a finished job); %llu look-aheads made again; "
                     "async: %llu draws skipped, %llu jobs (so far %llu skipped); library jobs (DM_VK_SHADER_AHEAD_LIBJOBS) %llu, made %llu, no translation %llu, no room %llu; "
                     "speculative translations (DM_VK_SHADER_GENERIC_WORDS) kept so far %llu, taken by their draws %llu, not their draws' %llu, libraries in a draw's state %llu",
             (unsigned long long)d[SA_C_TR_N], d[SA_C_TR_NS] / 1e6, d[SA_C_TR_CPU_NS] / 1e6, mx / 1e6, d[SA_C_CB_NS] / 1e6, (unsigned long long)d[SA_C_CB_N], d[SA_C_LIB_NS] / 1e6, (unsigned long long)d[SA_C_LIB_SKIP],
             d[SA_C_VALID_NS] / 1e6, (unsigned long long)d[SA_C_TAKE_N], d[SA_C_TAKE_NS] / 1e6, d[SA_C_TAKE_CPU_NS] / 1e6, (unsigned long long)d[SA_C_FRAME_N], d[SA_C_FRAME_NS] / 1e6, d[SA_C_FRAME_CPU_NS] / 1e6, (unsigned long long)d[SA_C_NOJOB], (unsigned long long)d[SA_C_AGAIN],
             (unsigned long long)d[SA_C_ASYNC_SKIP], (unsigned long long)d[SA_C_ASYNC_JOBS], (unsigned long long)c[SA_C_ASYNC_SKIP],
             (unsigned long long)d[SA_C_LJOB], (unsigned long long)d[SA_C_LJOB_MADE], (unsigned long long)d[SA_C_LJOB_NOSH], (unsigned long long)d[SA_C_LJOB_FULL],
             (unsigned long long)c[SA_C_GEN_KEPT], (unsigned long long)c[SA_C_GEN_TAKEN], (unsigned long long)c[SA_C_GEN_NOT], (unsigned long long)c[SA_C_GEN_LIB]);
}

// The hitch report's third line (guest-reads): the translations' and the job checks' reads by path since its last line ("" when there were none)
void vka_sa_line3(char* out, size_t n) {
    static uint64_t prev[GR_N], tprev[4];
    uint64_t d[GR_N], t[4], td[4], any = 0;
    for (int k = 0; k < GR_N; k++) { const uint64_t c = atomic_load_explicit(&g_gr_c[k], memory_order_relaxed); d[k] = c - prev[k]; prev[k] = c; any |= d[k]; }
    vka_tex_id_info_counts(t);
    for (int k = 0; k < 4; k++) { td[k] = t[k] - tprev[k]; tprev[k] = t[k]; any |= td[k]; }
    out[0] = 0;
    if (!any) return;
    const uint64_t* f = d; const uint64_t* w = d + GR_K;
    snprintf(out, n, "shaders ahead, guest reads since the last hitch line (DM_VK_RC_READ_DIRECT): the workers %llu through the backing (%.1f KiB), %llu through the pipe (%.1f ms), "
                     "%llu of pages not mapped; the frame path (job checks, its own translations; the speculative threads) %llu through the backing (%.1f KiB), %llu through the pipe "
                     "(%.1f ms), %llu not mapped; job code areas compared in place %llu (%.1f KiB), copied %llu; texture lookups %llu without the table lock (%llu of them from the "
                     "registration queue), %llu under it (%.1f ms)",
             (unsigned long long)w[GR_DIRECT], w[GR_DIRECT_BYTES] / 1024.0, (unsigned long long)w[GR_PIPE], w[GR_PIPE_NS] / 1e6, (unsigned long long)w[GR_UNMAPPED],
             (unsigned long long)f[GR_DIRECT], f[GR_DIRECT_BYTES] / 1024.0, (unsigned long long)f[GR_PIPE], f[GR_PIPE_NS] / 1e6, (unsigned long long)f[GR_UNMAPPED],
             (unsigned long long)d[GR_CODE_SAME], d[GR_CODE_BYTES] / 1024.0, (unsigned long long)d[GR_CODE_COPIED],
             (unsigned long long)td[0], (unsigned long long)td[3], (unsigned long long)td[1], td[2] / 1e6);
}
