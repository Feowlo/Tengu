// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// The replay worker: the game's submissions and presents are replayed on a thread of their own, so the game's thread goes on to its next frame while the
// Vulkan commands of this one are recorded (on the Adreno 840 phone a digging game's level spent ~48 ms a frame recording and ~29 ms in its own
// work on the same thread, one after the other).
//
// What the game sees stays what NVN promises, as the inline replay gave it:
// - Order: submissions, presents and queue finalizations are replayed in the order the game made them (one FIFO, one thread).
// - Fences: a submission's fence is reserved when the game submits (vka_fence_next, in order), so mtl_last_fence, QueueFenceSync and the window's acquire syncs name
//   it at once; a sync fenced inside a command buffer (OP_FENCE_SYNC) is given it before the submission is queued (fence_syncs), as the game may wait on it right
//   after. A wait for a fence the worker has not submitted yet waits for it (vka_wait_done waits for completion, not for submission); the hang detection only
//   counts fences handed to the GPU.
// - Presents: the ticket is reserved when the game presents (vka_present_reserve: its order and the bound of the present queue), the frame is filled when the
//   worker reaches it, after every submission before it was handed to the queue.
// - CPU reads at replay time (deferred texture binds, render conditions, indirect counts, texture uploads from storage) happen later than inline, which is
//   closer to the GPU reading them when it runs the commands; the game cannot rely on the old timing (its GPU runs a frame or more behind).
// - mtl_finish / mtl_drain wait for the last fence reserved, so for the worker too.
// The game runs at most DM_VK_WORKER_FRAMES (default 1) presents ahead of the worker. DM_VK_WORKER=0 replays inline on the submitting thread, as before.
#if defined(__ANDROID__)
#include "vka.h"
#include "../nvn/nvn_mtl.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
uint64_t vka_frame(void);
void vka_exec_sub_frame(uint64_t f);
uint64_t mtl_upload_bytes(void);   // (vka_tex.c)
static void pipe_heavy(uint64_t fence, uint64_t bytes);   // (EglantinePS5, DM_VK_PIPELINE, below)
// EglantinePS5 (DM_VK_FTL, vka_exec.c): the frame timeline's stamps: a submission the game committed (its fence), the replay's time in it, a present's ticket and its
// presenting queue's fence (nvn_window.c sets it on the game's thread before mtl_present), the replay's present job (the line)
void vka_ftl_sub(uint64_t fence); void vka_ftl_replay(uint64_t fence, uint64_t t0, uint64_t t1, int woke, int nh); void vka_ftl_present(uint64_t tk, uint64_t fence, double period_s); void vka_ftl_frame(uint64_t tk);
extern _Thread_local uint64_t nvn_direct_present_queue_fence;
void nvn_direct_video_settle(int ms);   // (nvn_dispatch.c)
static uint64_t wns(void) { return now_ns(); }   // (EglantinePS5: the TSC (DM_NOW_TSC, nvn_direct_host.c), not clock_gettime, a system call on the PS5 (~0.9 us): six a job, each submission and present)
// Where the time goes (logged every 300 presents): the worker busy replaying, idle waiting for a job; the game waiting for room in the queue
static uint64_t g_busy_ns, g_idle_ns, g_room_ns, g_sub_ns;
// EglantinePS5: the replay's time by the game's queue (the serial a submission's queue was activated with), for the two-thread replay's design
static struct { uint64_t serial, ns, subs; } g_q_ns[8]; static int g_nq_ns;
static _Atomic uint64_t g_room_all, g_sub_all, g_sub_cpu_all;   // cumulative (vka_worker_waits: the [longframe] line's attribution); sub_cpu: the worker's CPU time in submissions
void vka_worker_waits(uint64_t *room_ns, uint64_t *sub_ns) { if (room_ns) *room_ns = atomic_load(&g_room_all); if (sub_ns) *sub_ns = atomic_load(&g_sub_all); }
uint64_t vka_worker_sub_cpu(void) { return atomic_load(&g_sub_cpu_all); }   // a recording time far above it: the replay thread was blocked in the submission, not busy
static uint64_t thread_cpu_ns(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

enum { J_SUB = 1, J_PRESENT, J_FORGET, J_EVENT };
typedef struct {
    int kind;
    uint64_t serial, fence, frame; int origin_ll;   // J_SUB: the queue, its window origin, the fence reserved for it, the game's frame when it submitted
    const uint8_t **h; int nh;                   // J_SUB: the command handles, in order
    uint64_t wait[NVN_QUEUE_WAITS]; int nwait;   // J_SUB: the fences it waits for (mtl_sub_wait)
    uint64_t ticket; tex_t t; double period; int has_crop, crop[4];   // J_PRESENT
    uint64_t ggap;                                                    // J_PRESENT (EglantinePS5, the hitch report): ns since the game's mtl_present before (0: the first)
    volatile uint32_t *ev; int ev_mode; uint32_t ev_v;                // J_EVENT: a CPU signal (mtl_event_cpu)
    uint64_t split[VKA_SPLIT_MAX]; int nsplit;   // J_SUB (EglantinePS5, DM_VK_SYNC_SPLIT): the fences reserved for its command-buffer fence syncs, in walk order
    vka_rcd *rc; int nrc, rc_mode;               // J_SUB (EglantinePS5, DM_VK_RC_SUBMIT): its render conditions as decided at the submit (vka_rc_submit_walk)
} job_t;
enum { NJOB = 256 };
static job_t g_q[NJOB]; static uint64_t g_qin, g_qout, g_pres_in, g_pres_out;   // jobs queued / done; presents queued / done
// EglantinePS5: jobs queued behind the one being replayed now (read without the lock: a measurement), for the commit wait's split (vka_exec.c)
uint64_t vka_worker_pending(void) { uint64_t a = __atomic_load_n(&g_qin, __ATOMIC_RELAXED), b = __atomic_load_n(&g_qout, __ATOMIC_RELAXED); return a > b + 1 ? a - b - 1 : 0; }
_Atomic uint64_t vka_commit_wait_ns[2];   // the commit's wait for the encoder: [0] with no job queued behind, [1] with jobs waiting (an asynchronous commit could use that time)
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_on = -1, g_frames = 1, g_up;
// The submission being gathered on the game's thread (the host submits under its own lock: one at a time)
static job_t g_cur; static int g_cur_cap, g_in_sub; static uint64_t g_pend_serial; static int g_pend_origin;

int vka_worker_on(void) {
    if (g_on < 0) { const char *e = getenv("DM_VK_WORKER"); g_on = !e || atoi(e); e = getenv("DM_VK_WORKER_FRAMES"); g_frames = e && atoi(e) > 0 ? atoi(e) : 1; }
    return g_on;
}
// Core placement experiments (live, CPU masks as decimal numbers, 0 = leave as is: 192 = cpus 6-7): DM_VK_AFF_REPLAY for this thread, DM_VK_AFF_ALL for every thread of the process (read at each job)
#include <sched.h>
#include <dirent.h>
#include <errno.h>
static void aff_set(pid_t tid, unsigned mask) {
    cpu_set_t cs; CPU_ZERO(&cs); for (int c = 0; c < 32; c++) if (mask >> c & 1) CPU_SET(c, &cs);
    if (sched_setaffinity(tid, sizeof cs, &cs)) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("sched_setaffinity(%d, %#x): errno %d", (int)tid, mask, errno); }
}
static void aff_check(void) {
    static unsigned r_was, a_was;
    unsigned r = (unsigned)VKA_ENV("DM_VK_AFF_REPLAY", 0), a = (unsigned)VKA_ENV("DM_VK_AFF_ALL", 0);
    if (a != a_was) { a_was = a; if (a) { DIR *d = opendir("/proc/self/task"); struct dirent *e; int n = 0;
            while (d && (e = readdir(d))) if (e->d_name[0] != '.') { aff_set((pid_t)atoi(e->d_name), a); n++; }
            if (d) closedir(d); VLOG("DM_VK_AFF_ALL=%#x: %d threads", a, n); } }
    if (r != r_was) { r_was = r; if (r) { aff_set(0, r); VLOG("DM_VK_AFF_REPLAY=%#x", r); } }
}
typedef struct { uint64_t ticket; tex_t t; double period; int has_crop, crop[4]; } pfill_arg;
static int job_queued(void) { return __atomic_load_n(&g_qin, __ATOMIC_ACQUIRE) != __atomic_load_n(&g_qout, __ATOMIC_RELAXED) || vka_leaving(); }   // (DM_VK_TEX_ASYNC's idle uploads stop)
static void pfill(const void *a) { pfill_arg x; memcpy(&x, a, sizeof x); vka_present_fill(x.ticket, &x.t, x.period, x.has_crop ? x.crop : NULL); }   // (the encoder thread)
// EglantinePS5 (diagnosis, DM_VK_EARLY_HOLD=<ms>, live, default 0 = off): a submission of a queue that does not present is recorded only once the presenting queue's submission or the
// present is queued behind it, at most that many ms. An adventure game submits its queues in the order 7 5 6 8 1 each frame, and seems to write uniforms that queue 5 reads after it has
// submitted it (run 434key): the replay, idle for most of the frame, was sometimes there first. The order of the submissions stays the same. White frames gone with this = the late write
// is the cause, whatever the game itself waits with. Caller holds g_mu, a job is queued
static uint64_t g_eh_main;   // the queue whose submission came last before a present
static void early_hold(void) {
    static uint64_t last, n, held, ns, given, next; const job_t *j = &g_q[g_qout % NJOB]; const int ms = VKA_ENV("DM_VK_EARLY_HOLD", 0);
    if (j->kind == J_PRESENT) g_eh_main = last; else if (j->kind == J_SUB) last = j->serial;
    if (ms <= 0 || j->kind != J_SUB || !g_eh_main || j->serial == g_eh_main) return;
    const uint64_t t0 = wns(); int w = 0; n++;
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl); { const uint64_t t = (uint64_t)dl.tv_nsec + (uint64_t)ms * 1000000ull; dl.tv_sec += (time_t)(t / 1000000000ull); dl.tv_nsec = (long)(t % 1000000000ull); }
    for (;;) { int there = 0; for (uint64_t i = g_qout + 1; i < g_qin && !there; i++) { const job_t *k = &g_q[i % NJOB]; there = k->kind == J_PRESENT || (k->kind == J_SUB && k->serial == g_eh_main); }
        if (there || vka_leaving() || vka_stopping()) break;
        w = 1; if (pthread_cond_timedwait(&g_cv, &g_mu, &dl)) { given++; break; } }
    held += (uint64_t)w; ns += wns() - t0;
    if (wns() >= next) { next = wns() + 30000000000ull; VLOG("DM_VK_EARLY_HOLD=%d: %llu submissions of other queues than %llu, %llu held, %.2f ms each, %llu given up", ms, (unsigned long long)n, (unsigned long long)g_eh_main, (unsigned long long)held, held ? ns / 1e6 / (double)held : 0.0, (unsigned long long)given); }
}
// EglantinePS5 (DM_VK_FRAME_HOLD=<ms>, live, default 40, 0 = off): a frame's submissions are recorded once the event the presenting queue's submission begins by waiting for holds its value, at
// most that many ms; their order stays as submitted. An adventure game submits its five queues, its CPU then goes on writing the frame's uniforms and signals an event; queue 1 begins with a
// wait for it and signals the others' first wait (run 437q5's event log). The replay left the waits out, so the early queues could read a buffer before the CPU wrote it (run 434key: the light
// metering with the camera and sums of two frames before; white frames). Asked of the event's memory, which the CPU writes at its signal. Only once the
// presenting queue began four frames in a row with a wait for an event the game's CPU signals: another game waits for nothing (an event another queue signals would never come while that
// queue is held). Given up in four frames in a row: off for 600 frames. Caller holds g_mu, a job is queued
static void frame_hold(void) {
    const int ms = VKA_ENV("DM_VK_FRAME_HOLD", 40); const job_t *j = &g_q[g_qout % NJOB];
    static int gave, seen, run, bad, off, nce, good; static volatile uint32_t *ce[16];   // (gave: given up once in a frame: the rest of it at once; ce: the events the CPU signalled last)
    volatile uint32_t *val; int eq, met; uint32_t v;
#define FH_CPU(p) ({ int k_ = 0; while (k_ < 16 && ce[k_] != (p)) k_++; k_ < 16; })
    if (j->kind == J_EVENT && j->ev && !FH_CPU(j->ev)) ce[nce++ & 15] = j->ev;
    if (j->kind == J_PRESENT) { good = gave || run < 4 ? 0 : good + (good < 300); bad = gave ? bad + 1 : 0; if (off) off--; if (bad >= 4) { bad = 0; off = 600; VLOG("DM_VK_FRAME_HOLD: the event did not come within %d ms in four frames in a row: off for 600 frames", ms); } gave = seen = 0; }
    if (j->kind == J_SUB && g_eh_main && j->serial == g_eh_main && !seen) { seen = 1; run = vka_first_wait(j->h, j->nh, &val, &eq, &v) && FH_CPU(val) ? run + (run < 4) : 0; }
    if (ms <= 0 || j->kind != J_SUB || !g_eh_main || gave || run < 4 || off) return;
    static uint64_t n, held, given, ns, most, next; const uint64_t t0 = wns(); int w = 0, to = 0; n++;
    // (the event came in each of the last 300 frames: it is only late now, the game's CPU held up by the swap store say, and drawing without it shows a white frame: up to
    // DM_VK_FRAME_HOLD_LONG ms, 2000; once given up, <ms> again until 300 more have come)
    const int most_ms = good >= 300 ? VKA_ENV("DM_VK_FRAME_HOLD_LONG", 2000) : ms;
    struct timespec dl;
#define DL_SET() do { clock_gettime(CLOCK_REALTIME, &dl); { const uint64_t t = (uint64_t)dl.tv_nsec + (uint64_t)ms * 1000000ull; dl.tv_sec += (time_t)(t / 1000000000ull); dl.tv_nsec = (long)(t % 1000000000ull); } } while (0)   // (<ms> at a time: a game that is closed ends the wait)
    DL_SET();
    for (;;) {
        const job_t *m = NULL; int over = 0;   // (the presenting queue's submission of this frame: the first queued from here on, before a present)
        for (uint64_t i = g_qout; i < g_qin && !m && !over; i++) { const job_t *k = &g_q[i % NJOB]; if (k->kind == J_PRESENT) over = 1; else if (k->kind == J_SUB && k->serial == g_eh_main) m = k; }
        met = 0;
        if (m) { met = !vka_first_wait(m->h, m->nh, &val, &eq, &v) || !FH_CPU(val) || (eq ? *val == v : *val >= v);
            for (uint64_t i = g_qout; i < g_qin && !met; i++) { const job_t *k = &g_q[i % NJOB]; met = k->kind == J_EVENT && k->ev == val && (eq ? k->ev_v == v : k->ev_v >= v); } }   // (signalled, and set back since: the replay is frames behind)
        if (over || met || vka_leaving() || vka_stopping()) break;
        w = 1; if (pthread_cond_timedwait(&g_cv, &g_mu, &dl)) { if (wns() - t0 >= (uint64_t)most_ms * 1000000ull) { to = gave = 1; break; } DL_SET(); } }
    atomic_thread_fence(memory_order_acquire);
    const uint64_t d = wns() - t0; held += (uint64_t)w; given += (uint64_t)to; ns += d; if (d > most) most = d;
    if (wns() >= next) { next = wns() + 10000000000ull; VLOG("DM_VK_FRAME_HOLD=%d: %llu submissions, %llu held, %.2f ms each, the longest %.2f, %llu given up", ms, (unsigned long long)n, (unsigned long long)held, held ? ns / 1e6 / (double)held : 0.0, most / 1e6, (unsigned long long)given); most = 0; }
#undef FH_CPU
#undef DL_SET
}
// (EglantinePS5, DM_VK_EVENT_ORDER; the replay thread, in a submission) the first CPU signal of the event queued behind that writes such a value: it and those before it are taken out
// of the queue (ev NULL: nothing to do in their turn), as the console's CPU has written them by now
int vka_worker_event_ahead(volatile uint32_t *val, int eq, uint32_t v, uint32_t *got) {
    int found = 0; pthread_mutex_lock(&g_mu); uint64_t at = 0;
    for (uint64_t i = g_qout + 1; i < g_qin && !found; i++) { const job_t *k = &g_q[i % NJOB]; if (k->kind == J_EVENT && k->ev == val && (eq ? k->ev_v == v : k->ev_v >= v)) { found = 1; at = i; *got = k->ev_v; } }
    if (found) for (uint64_t i = g_qout + 1; i <= at; i++) { job_t *k = &g_q[i % NJOB]; if (k->kind == J_EVENT && k->ev == val) k->ev = NULL; }
    pthread_mutex_unlock(&g_mu); return found;
}
static void *worker_main(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk-replay");
    { void vka_pso_thread_nodisk(void); vka_pso_thread_nodisk(); }   // (EglantinePS5, DM_VK_PSO_NODISK: this thread's pipeline cache lookups stay off Mesa's disk cache, vka_pso.c)
    { void nvn_direct_log_replay_thread(void); nvn_direct_log_replay_thread(); }   // (EglantinePS5: this thread's log lines are timed, nvn_direct_log.cpp)
    vka_hitch_rp = 1;   // (EglantinePS5: the hitch report's replay thread, vka.h)
    uint64_t h_last = 0, h_busy = 0, h_idle = 0;   // (the hitch report: the last present job's end, the busy and idle time since)
    for (;;) {
        uint64_t t0 = wns();
        pthread_mutex_lock(&g_mu);
        const int woke = g_qout == g_qin;   // (EglantinePS5, DM_VK_FTL: the job came while this thread slept, not queued behind the one before)
        while (g_qout == g_qin && !vka_leaving()) {
            // EglantinePS5 (DM_VK_TEX_ASYNC, vka_tex.c "Asynchronous first contents"): nothing to replay: the first contents put off are uploaded meanwhile, one texture
            // at a time until a job comes (the next job waits at most for the texture being uploaded); none waiting (always with the switch off): asleep as before
            if (atomic_load_explicit(&vka_tas_live, memory_order_relaxed) > 0) {
                pthread_mutex_unlock(&g_mu);
                const int did = vka_tex_async_idle(job_queued);
                pthread_mutex_lock(&g_mu);
                if (did) continue;
            }
            // EglantinePS5 (the write emergency, vka_tex.c): a write of the guest's memory waits for a block, maybe the game's own thread, and then no job comes: the
            // budget's look is made here, each time the guest memory service's keeper wakes this thread (vka_worker_wake, every 10 ms while it lasts)
            if (vka_tex_emergency_wanted()) {
                pthread_mutex_unlock(&g_mu);
                vka_tex_emergency();
                pthread_mutex_lock(&g_mu);
                if (g_qout != g_qin || vka_leaving()) continue;
            }
            pthread_cond_wait(&g_cv, &g_mu);
        }
        if (g_qout == g_qin) { pthread_mutex_unlock(&g_mu); break; }   // Lichii: the shutdown (vka_leaving)
        early_hold();   // (EglantinePS5: DM_VK_EARLY_HOLD)
        frame_hold();   // (EglantinePS5: DM_VK_FRAME_HOLD)
        job_t j = g_q[g_qout % NJOB];
        pthread_mutex_unlock(&g_mu);
        if (j.kind == J_SUB) nvn_direct_video_settle(VKA_ENV("DM_VK_VIDEO_WAIT", 50));   // (EglantinePS5)
        uint64_t t1 = wns(), c1 = j.kind == J_SUB ? thread_cpu_ns() : 0; g_idle_ns += t1 - t0;
        aff_check();
        vka_rp_job(1);   // (EglantinePS5: the job's phases, vka.h VKA_A_*: the stall watchdog's samples and dump, the hitch line's "other" by part)
        if (j.kind == J_SUB) {
            vka_phase ph = vka_phase_begin(VKA_A_SUB_BEGIN);
            vka_rp_queue_activate(j.serial); vka_rp_set_queue_origin(j.origin_ll);
            vka_gp_sub_frame(j.frame); vka_exec_sub_frame(j.frame); vka_rp_sub_begin();
            for (int i = 0; i < j.nwait; i++) vka_rp_sub_wait(j.wait[i]);
            if (j.nsplit) vka_rp_sub_split(j.split, j.nsplit);   // (EglantinePS5, DM_VK_SYNC_SPLIT)
            if (j.rc_mode) vka_rp_sub_rc(j.rc, j.nrc, j.rc_mode);   // (EglantinePS5, DM_VK_RC_SUBMIT: the replay frees them)
            vka_phase_end(VKA_A_SUB_BEGIN, ph); ph = vka_phase_begin(VKA_A_COMMANDS);
            const uint64_t up0 = mtl_upload_bytes();   // (EglantinePS5, DM_VK_PIPELINE: pipe_heavy)
            const int ord = !j.nsplit && !j.rc_mode && g_eh_main && vka_rp_order_on();   // (EglantinePS5, DM_VK_EVENT_ORDER: it takes j.h)
            if (ord) { vka_rp_exec_ordered(j.h, j.nh, j.fence, j.origin_ll, j.wait, j.nwait, j.serial == g_eh_main); j.h = NULL; }
            else for (int i = 0; i < j.nh; i++) vka_rp_exec(j.h[i], j.fence);
            vka_phase_end(VKA_A_COMMANDS, ph); ph = vka_phase_begin(VKA_A_COMMIT);
            pipe_heavy(j.fence, mtl_upload_bytes() - up0);   // (before the fence can read as handed over)
            vka_rp_sub_commit(j.fence);
            vka_tex_sub_last();   // (EglantinePS5, DM_VK_REL_EARLY)
            free(j.h);
            vka_phase_end(VKA_A_COMMIT, ph);
            vka_ftl_replay(j.fence, t1, wns(), woke, j.nh);   // (EglantinePS5, DM_VK_FTL)
        } else if (j.kind == J_PRESENT) {   // (EglantinePS5, DM_VK_ASYNC_COMMIT: filled once every submission before it is on the queue: by the encoder after them, in order; DM_VK_SUBMIT_LIST: from the list)
            const vka_phase ph = vka_phase_begin(VKA_A_PRESENT);
            vka_fr_present(&j.t);   // (EglantinePS5: DM_VK_FRAME_REC)
            pfill_arg x = {j.ticket, j.t, j.period, j.has_crop, {0}}; memcpy(x.crop, j.crop, sizeof x.crop);
            if (!vka_sub_call(pfill, &x, sizeof x) && (!vka_async_sub || !vka_enc_post(pfill, &x, sizeof x))) { vka_sub_sync(); vka_present_fill(j.ticket, &j.t, j.period, j.has_crop ? j.crop : NULL); }
            vka_phase_end(VKA_A_PRESENT, ph);
        }
        else if (j.kind == J_FORGET) { const vka_phase ph = vka_phase_begin(VKA_A_FORGET); vka_sub_sync(); vka_rp_queue_forget(j.serial); vka_phase_end(VKA_A_FORGET, ph); }
        else if (j.kind == J_EVENT) { const vka_phase ph = vka_phase_begin(VKA_A_EVENT); if (j.ev && (!V.multi || (vka_enc_sync(), 1))) vka_rp_event(j.ev, j.ev_mode, j.ev_v); vka_phase_end(VKA_A_EVENT, ph); }
        vka_rp_job(0);
        uint64_t t2 = wns(); g_busy_ns += t2 - t1;
        h_busy += t2 - t1; h_idle += t1 - t0;
        if (j.kind == J_PRESENT) { { extern double vka_fs_period; vka_fs_period = j.period; } vka_hitch_present(j.ticket, h_last ? t2 - h_last : 0, h_busy, h_idle, j.ggap); h_last = t2; h_busy = h_idle = 0; }   // (EglantinePS5: DM_VK_HITCH_MS, vka_perf.c)
        if (j.kind == J_SUB) {
            int qi = 0; while (qi < g_nq_ns && g_q_ns[qi].serial != j.serial) qi++;
            if (qi == g_nq_ns && g_nq_ns < 8) { g_q_ns[g_nq_ns].serial = j.serial; g_q_ns[g_nq_ns].ns = g_q_ns[g_nq_ns].subs = 0; g_nq_ns++; }
            if (qi < 8) { g_q_ns[qi].ns += t2 - t1; g_q_ns[qi].subs++; }
        }
        if (j.kind == J_SUB) { g_sub_ns += t2 - t1; atomic_fetch_add_explicit(&g_sub_all, t2 - t1, memory_order_relaxed); atomic_fetch_add_explicit(&g_sub_cpu_all, thread_cpu_ns() - c1, memory_order_relaxed); }
        if (j.kind == J_PRESENT && j.ticket % 300 == 0) {
            VLOG("replay worker up to present %llu: busy %.1f ms a frame (submissions %.1f), idle %.1f; the game waited %.1f ms a frame for the worker",
                 (unsigned long long)j.ticket, g_busy_ns / 300e6, g_sub_ns / 300e6, g_idle_ns / 300e6, g_room_ns / 300e6);
            { char qb[300] = ""; size_t qo = 0;
              for (int i = 0; i < g_nq_ns && qo < sizeof qb; i++) { qo += (size_t)snprintf(qb + qo, sizeof qb - qo, "%s queue %llu %.1f ms (%.1f submissions)", i ? "," : "", (unsigned long long)g_q_ns[i].serial,
                                                                                         g_q_ns[i].ns / 300e6, g_q_ns[i].subs / 300.0); g_q_ns[i].ns = g_q_ns[i].subs = 0; }
              if (g_nq_ns) VLOG("replay worker by queue, a frame:%s", qb); }
            { static uint64_t l0, l1; uint64_t a = vka_commit_wait_ns[0], b = vka_commit_wait_ns[1];
              VLOG("replay worker: the commit waited for the encoder %.2f ms a frame with no job queued behind, %.2f with jobs waiting", (a - l0) / 300e6, (b - l1) / 300e6); l0 = a; l1 = b; }
            g_busy_ns = g_idle_ns = g_room_ns = g_sub_ns = 0; }
        if (j.kind == J_PRESENT) vka_ftl_frame(j.ticket);   // (EglantinePS5, DM_VK_FTL: its line every 300 presents)
        // EglantinePS5: every 600 presents, this thread's time in the calls that used to wait for the console's storage or its kernel: its own log lines (now queued
        // for the log's writer thread: EDEN_LOG_ASYNC, common/logging.cpp) and its looks at the memory budget (now a read of what a background thread found:
        // EDEN_MEMORY_REFRESH_ASYNC, headless/performance.cpp), with the slowest of each, and the longest job (a submission or present) of the 600: a stall of this
        // thread shows here whatever it stood in. The log's writer thread: the lines it took and dropped (its queue full) since the start, its slowest write
        { static uint64_t worst_job; const uint64_t dj = t2 - t1; if (dj > worst_job) worst_job = dj;
          if (j.kind == J_PRESENT && j.ticket % 600 == 0) {
              void nvn_direct_log_replay_take(uint64_t out[7]); void vka_mem_budget_take(uint64_t out[3]); void vka_pso_frame_take(uint64_t out[3]);
              uint64_t lg[7], mb[3], fp[3]; nvn_direct_log_replay_take(lg); vka_mem_budget_take(mb); vka_pso_frame_take(fp);
              VLOG("replay thread blocking calls up to present %llu (600 presents): %llu log lines in %.2f ms (slowest %.2f ms); %llu memory budget looks in %.2f ms (slowest %.2f ms); "
                   "its longest job %.1f ms; the log's writer thread (EDEN_LOG_ASYNC %s): %llu lines taken, %llu dropped, slowest write %.1f ms; "
                   "frame-path pipeline creations (cache-only tries, links, whole pipelines; DM_VK_PSO_NODISK=%d) %llu in %.2f ms, the longest %.2f ms",
                   (unsigned long long)j.ticket, (unsigned long long)lg[0], lg[1] / 1e6, lg[2] / 1e6, (unsigned long long)mb[0], mb[1] / 1e6, mb[2] / 1e6, worst_job / 1e6,
                   lg[3] ? "on" : "off", (unsigned long long)lg[4], (unsigned long long)lg[5], lg[6] / 1e3,
                   VKA_ENV("DM_VK_PSO_NODISK", 1) > 0, (unsigned long long)fp[0], fp[1] / 1e6, fp[2] / 1e6);
              worst_job = 0; } }
        pthread_mutex_lock(&g_mu);
        g_qout++; if (j.kind == J_PRESENT) g_pres_out++;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
    }
    return NULL;
}
// Lichii: started once, as submissions, CPU event signals and presents may make their first call from different threads at once
static pthread_once_t g_up_once = PTHREAD_ONCE_INIT;
static int pipe_level(void);   // (EglantinePS5, DM_VK_PIPELINE: below)
static void up_once(void) {
    if (!vka_worker_on()) return;
    if (vka_thread(worker_main, NULL, vka_worker_wake)) { VRED("cannot start the replay worker: submissions are replayed inline"); g_up = -1; g_on = 0; return; }
    g_up = 1;
    pipe_level();   // (EglantinePS5, DM_VK_PIPELINE: its line at the start)
    VLOG("replay worker: submissions and presents are replayed on their own thread, at most %d frame%s behind the game (DM_VK_WORKER=0: inline)", g_frames, g_frames == 1 ? "" : "s");
}
static int up(void) { pthread_once(&g_up_once, up_once); return g_up > 0; }
static void push(const job_t *j) {
    uint64_t t0 = wns();
    pthread_mutex_lock(&g_mu);
    while (!vka_stopping() && (g_qin - g_qout >= NJOB || (j->kind == J_PRESENT && g_pres_in - g_pres_out >= (uint64_t)g_frames))) pthread_cond_wait(&g_cv, &g_mu);
    if (vka_stopping()) {   // Lichii: the emulator shuts down (vka_stop): nothing more is replayed (its fences read as done, its present shows nothing)
        pthread_mutex_unlock(&g_mu);
        if (j->kind == J_SUB) { free(j->h); free(j->rc); }
        return;
    }
    { uint64_t w = wns() - t0; g_room_ns += w; atomic_fetch_add_explicit(&g_room_all, w, memory_order_relaxed); }
    g_q[g_qin % NJOB] = *j; g_qin++; if (j->kind == J_PRESENT) g_pres_in++;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}
void vka_worker_wake(void) { pthread_mutex_lock(&g_mu); pthread_cond_broadcast(&g_cv); pthread_mutex_unlock(&g_mu); }
int vka_worker_idle(uint64_t timeout_ns) {
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);
    uint64_t ns = (uint64_t)dl.tv_nsec + timeout_ns; dl.tv_sec += (time_t)(ns / 1000000000ull); dl.tv_nsec = (long)(ns % 1000000000ull);
    pthread_mutex_lock(&g_mu);
    while (g_qout != g_qin) if (pthread_cond_timedwait(&g_cv, &g_mu, &dl)) break;
    int idle = g_qout == g_qin; pthread_mutex_unlock(&g_mu);
    return idle;
}

// Syncs fenced inside the submission's command lists (OP_FENCE_SYNC), given the submission's fence now: the lists are walked as exec walks them (jumps, calls)
static void fence_syncs(const uint8_t *p, uint64_t fence, int depth) {
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        const void *a = p + 8;
        if (h.op == OP_END) return;
        if (h.op == OP_JUMP) { memcpy(&p, a, 8); continue; }
        if (h.op == OP_CALL) { if (depth < 16) fence_syncs(vka_call_list(a), fence, depth + 1); }
        if (h.op == OP_FENCE_SYNC) { sync_t *s; memcpy(&s, a, 8); nvn_dirty_object_written(s, sizeof *s); s->fence = fence; s->fenced = 1; }   // (EglantinePS5: a sync in a tracked page, hle_nvn.c OBJ_WRITE)
        if (h.size < 8) return;
        p += h.size;
    }
}
// EglantinePS5 (DM_VK_SYNC_SPLIT=1, read once; default 0): a sync fenced inside a command buffer completes once the work before it is done, not at the end of its
// submission: each gets a fence of its own, reserved here before the submission's (fence order is queue order), and the replay ends the part at its record and
// submits it signalling that fence (vka_exec.c OP_FENCE_SYNC, chunk), with the CPU-side effects recorded before it. A part that cannot be split off (NCHUNK
// parts, no command buffer) leaves its fence unposted: the submission's fence, later on the same timeline, completes it then, as before. Only with one Vulkan
// queue (the completion thread there passes over fences never posted; with several it waits for each). At most VKA_SPLIT_MAX a submission, else none split
static int sync_split_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_SYNC_SPLIT", 0) != 0; return v; }
// The syncs fenced in the lists from p, in fence_syncs' (and the replay's) walk order: at most n kept in out from index k; returns the count so far
static int fence_sync_list(const uint8_t *p, sync_t **out, int n, int k, int depth) {
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        const void *a = p + 8;
        if (h.op == OP_END) return k;
        if (h.op == OP_JUMP) { memcpy(&p, a, 8); continue; }
        if (h.op == OP_CALL) { if (depth < 16) k = fence_sync_list(vka_call_list(a), out, n, k, depth + 1); }
        if (h.op == OP_FENCE_SYNC) { sync_t *s; memcpy(&s, a, 8); if (k < n) out[k] = s; k++; }
        if (h.size < 8) return k;
        p += h.size;
    }
}

// EglantinePS5 (DM_VK_FRAME_SYNC, live, default 0): the game's thread waits for the GPU before it goes on: 1 = at each present, for every submission made so far
// (at most 250 ms); 2 = also after each submission, for that submission (at most 30 ms: a submission that waits for another queue's event is not done until that
// queue submits). The GPU reads guest memory in place (uniform, vertex and storage buffers are the game's own pages) when it runs the commands, a replay and a GPU
// latency after the game submitted them: a game that rotates through two or three buffers a frame and runs further ahead than its console's GPU lets it has
// rewritten a buffer the GPU has yet to read. With the wait no frame's commands are outstanding when the game writes the next frame's data: a picture that
// changes with it (brightness in a three-frame cycle, objects that come and go) names that latency. Costs speed: a test, not a fix.
// One DM_VK_FRAME_SYNC line on stderr every 600 presents: the waits, their time, those that timed out
static _Atomic uint64_t g_fsy_n, g_fsy_ns, g_fsy_to;
static void frame_sync(int at_present, uint64_t fence) {
    const int m = VKA_ENV("DM_VK_FRAME_SYNC", 0);
    if (m <= 0 || (!at_present && m < 2) || !fence) return;
    const uint64_t t0 = wns(); const int ok = vka_wait_done(fence, at_present ? 250000000ull : 30000000ull);
    atomic_fetch_add_explicit(&g_fsy_n, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_fsy_ns, wns() - t0, memory_order_relaxed); if (!ok) atomic_fetch_add_explicit(&g_fsy_to, 1, memory_order_relaxed);
}
// ---------- EglantinePS5 (DM_VK_PIPELINE, read once, default 0 = off): the game's sync waits on a presented frame answered before the GPU is done ----------
// a digging game standing at the Cave-In start (run S2): one nvnSyncWait a frame, 13.4 ms after its present, on that frame's own fence (the window acquire's
// sync, nvn_window.c; with DM_VK_ACQ_PER_IMAGE=1 a sync of its own on the same fence: run G), and 0.6 ms after it the next frame's one big submission and present.
// The game has the next frame's commands built before the wait; the fence is done 24.4 ms after the commit (the replay records 16.5 ms, the workers' last part 2.9,
// the GPU 4.4 more), so the game sleeps 11 ms a frame with its commands ready and the replay thread then idles until the commit: frame = replay + GPU in series.
//   1: a wait (nvnSyncWait only: hle_nvn.c, and the halted call's check, nvn_dispatch.c) on a fence of a frame already presented is answered once every submission
//      up to that fence was handed to the queue (vka_fence_posted): the replay and its workers have read all of it from the game's memory (command lists, texture
//      handles, uploads); only the GPU still runs it. The game's next commit then comes ~4 ms sooner and the replay records it while the GPU ends the frame before.
//      What it gives up: the GPU reads uniform, vertex and storage buffers in the game's pages in place, so a game that rewrites a buffer of that frame within the
//      GPU's last milliseconds of it shows the new bytes; the fence's CPU-side effects (counters, events: the completion thread, vka_dev.c) come after the answer.
//   2: also once the frame presented before that fence's frame is done on the GPU: the game runs a whole frame further ahead (two frames in flight), bounded by the
//      replay thread (push: DM_VK_WORKER_FRAMES). Only right for a game that cycles three or more sets of command and data memory: with two it rewrites what the
//      replay still reads (the line's "command list address repeats" shows the cycle of the presenting submission's first command list).
// A fence of a frame not presented yet (a wait inside the frame: a readback), nvnQueueFinish, nvnQueueWaitSync, the texel reads and the acquire's wait for the
// composite keep the exact wait. Off with several Vulkan queues and with DM_VK_SYNC_SPLIT (fences are not handed over in order there) and without the replay worker.
// One line at the start and one every 600 presents (stderr and the log): the game's sync waits, those answered early and how long before their fence was done (the
// overlap won), the game's wait for the replay worker, the replay thread's time in submissions, the frame period.
uint64_t vka_fence_posted(void);
static _Atomic uint64_t g_pp_pf[4], g_pp_i;   // the presenting queue's fence of the last presents (slot: the present count % 4); the present count
static _Atomic uint64_t g_pp_wait_ns, g_pp_waits, g_pp_early;   // the game's blocked sync waits (mtl_pipe_waited); the waits answered early (one a fence)
static struct { _Atomic uint64_t fence, h0; } g_pp_sub[8];   // the last submissions' first command list, by fence % 8 (mtl_sub_commit)
static pthread_mutex_t g_pp_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t fence, t; } g_pp_e[16]; static uint64_t g_pp_e_last;   // (under g_pp_mu) early answers whose fence was not done yet, and when; the last fence answered early
static int pipe_level(void) {
    static _Atomic int v = -1;
    int l = atomic_load_explicit(&v, memory_order_relaxed);
    if (l >= 0) return l;
    const char *e = getenv("DM_VK_PIPELINE");
    // (EglantinePS5 2026-12-24: 0 again. It was 1 since 2026-12-16 for a digging game standing, 62.8 -> 84.2%, when the replay and the GPU were slow; the answers are mostly under 0.1 a
    // frame now, and in an adventure game (run 427flick) the 4 pictures with wrong ambient light all lay within two frames of one: the game then writes what the GPU may still read. pipe_late did not
    // see them: it asks for 4 MiB uploaded (these frames, where logged: 0.3-2 MiB) or for the frame before not done on the GPU (it was: one fence was left), and those were late by CPU
    // time in the replay. Nothing here can know what the game rewrites after the answer, so no test of lateness makes it safe)
    l = e && *e ? atoi(e) : 0;
    if (l < 0) l = 0; if (l > 2) l = 2;
    int was = -1;
    const int first = atomic_compare_exchange_strong(&v, &was, l);
    if (first && !l) VLOG("DM_VK_PIPELINE=0: a sync wait on a presented frame's fence is answered when the GPU is done with it");
    if (first && l) {
        const char *what = l == 1 ? "once its submissions are all on the queue (the GPU may still run them)" : "once the frame presented before it is done on the GPU (two frames in flight)";
        vka_errf("DM_VK_PIPELINE=%d: a sync wait on a presented frame's fence is answered %s\n", l, what);
        VLOG("DM_VK_PIPELINE=%d: a sync wait on a presented frame's fence is answered %s", l, what);
    }
    return atomic_load_explicit(&v, memory_order_relaxed);
}
// Late frames keep the exact wait: the answer is only early while the GPU is a few milliseconds behind. A racing game repaints its map once, before the second race,
// into a texture it keeps; that frame also uploads some 20 MB of new textures, the GPU ran it late, the game had already written the next frame's uniforms over it
// (one set of memory: "repeats after 1") and the map stayed white. So not early:
//   - a fence within PIPE_HEAVY_SPAN of a submission that uploaded DM_VK_PIPELINE_MAX_KB (live, default 4096; 0 = no limit) or more;
//   - while the frame presented before the fence's one is not done on the GPU.
// Both only turn towards "early" for a given fence: the heavy ones are noted before the submission is handed over.
#define PIPE_HEAVY_SPAN 4
static _Atomic uint64_t g_pp_heavy[8]; static uint32_t g_pp_nheavy;   // (written by the replay thread)
static void pipe_heavy(uint64_t fence, uint64_t bytes) {   // the submission of fence uploaded bytes
    const int kb = VKA_ENV("DM_VK_PIPELINE_MAX_KB", 4096);
    if (kb <= 0 || bytes < (uint64_t)kb * 1024u) return;
    atomic_store_explicit(&g_pp_heavy[g_pp_nheavy++ % 8], fence, memory_order_release);
}
static int pipe_late(uint64_t fence, uint64_t i) {   // 1: fence's frame may still be read for long: the exact wait
    const uint64_t done = vka_done(); uint64_t prev = 0;
    if (done >= fence) return 0;
    for (int k = 0; k < 8; k++) { const uint64_t h = atomic_load_explicit(&g_pp_heavy[k], memory_order_acquire); if (h && h <= fence && h + PIPE_HEAVY_SPAN >= fence) return 1; }
    for (uint64_t k = 0; k < 4 && k < i; k++) { const uint64_t p = atomic_load_explicit(&g_pp_pf[(i - k) % 4], memory_order_relaxed); if (p < fence && p > prev) prev = p; }
    return prev && done < prev;
}
// (the game's threads: nvnSyncWait and its halted call's check) 1: a wait on fence is answered now though the GPU is not done with it. Each condition only ever
// turns true for a given fence (the handed-over and done counts and the presents only go up), so the check and the call after it agree
int mtl_pipe_reached(uint64_t fence) {
    const int lv = pipe_level();
    if (fence) fence = vka_ord_fence(fence, 0);   // (EglantinePS5, DM_VK_EVENT_ORDER; 0: its rest is not recorded yet)
    if (lv <= 0 || !fence || g_up <= 0 || V.multi || sync_split_on()) return 0;
    const uint64_t i = atomic_load_explicit(&g_pp_i, memory_order_acquire);
    if (!i) return 0;
    const uint64_t p0 = atomic_load_explicit(&g_pp_pf[i % 4], memory_order_relaxed);
    if (!p0 || fence > p0) return 0;   // (a frame not presented yet: the exact wait)
    if (lv >= 2 && i >= 3) {
        const uint64_t p1 = atomic_load_explicit(&g_pp_pf[(i - 1) % 4], memory_order_relaxed), p2 = atomic_load_explicit(&g_pp_pf[(i - 2) % 4], memory_order_relaxed);
        const uint64_t need = fence > p1 ? p1 : fence > p2 ? p2 : 0;   // (the frame before the fence's frame)
        if (need && vka_done() >= need) return 1;
    }
    return vka_fence_posted() >= fence && !pipe_late(fence, i);
}
void mtl_pipe_early(uint64_t fence) {   // (hle_nvn.c nvnSyncWait) answered early: counted once a fence, its time kept until the fence is done (pipe_present)
    pthread_mutex_lock(&g_pp_mu);
    if (fence != g_pp_e_last) {
        g_pp_e_last = fence; atomic_fetch_add_explicit(&g_pp_early, 1, memory_order_relaxed);
        for (int k = 0; k < 16; k++) if (!g_pp_e[k].fence) { g_pp_e[k].fence = fence; g_pp_e[k].t = wns(); break; }
        // EglantinePS5: which ones, where they are few (an adventure game: 5-8 in 600 presents): the game may write that frame's memory from here on, the GPU still reading it
        static uint64_t t0; static int n; const uint64_t t = wns(); if (t - t0 > 10000000000ull) { t0 = t; n = 0; }
        if (n++ < 12) VLOG("sync wait answered before the GPU was done (DM_VK_PIPELINE): fence %llu, the GPU at %llu, the replay in frame %llu", (unsigned long long)fence, (unsigned long long)vka_done(), (unsigned long long)vka_job_frame());
    }
    pthread_mutex_unlock(&g_pp_mu);
}
void mtl_pipe_waited(uint64_t ns) {   // (nvn_dispatch.c) a sync wait of the game blocked for ns
    if (pipe_level() <= 0) return;
    atomic_fetch_add_explicit(&g_pp_wait_ns, ns, memory_order_relaxed); atomic_fetch_add_explicit(&g_pp_waits, 1, memory_order_relaxed);
}
static void pipe_present(uint64_t pf, uint64_t ticket) {   // (the presenting thread, mtl_present) pf: the presenting queue's fence
    if (pipe_level() <= 0) return;
    const uint64_t i = atomic_load_explicit(&g_pp_i, memory_order_relaxed) + 1;
    atomic_store_explicit(&g_pp_pf[i % 4], pf, memory_order_relaxed); atomic_store_explicit(&g_pp_i, i, memory_order_release);   // (the slot written is the one read by no check: four presents old)
    static uint64_t hist[8], nh, cyc[5], ahead_ns, ahead_n, f0, t0, room0, sub0;
    // The presenting submission's first command list against the 7 presents before: the same address again after 1, 2, 3, 4+ presents, or not among them
    const uint64_t h0 = pf && atomic_load_explicit(&g_pp_sub[pf % 8].fence, memory_order_acquire) == pf ? atomic_load_explicit(&g_pp_sub[pf % 8].h0, memory_order_relaxed) : 0;
    if (h0) {
        int d = 0;
        for (int k = 1; k < 8 && !d; k++) if (nh >= (uint64_t)k && hist[(nh - (uint64_t)k) % 8] == h0) d = k;
        cyc[d > 4 ? 4 : d]++; hist[nh++ % 8] = h0;
    }
    pthread_mutex_lock(&g_pp_mu);
    for (int k = 0; k < 16; k++) if (g_pp_e[k].fence) {
        uint64_t q = 0, d = 0;
        if (!vka_fence_times(g_pp_e[k].fence, &q, &d)) { g_pp_e[k].fence = 0; continue; }   // (too old to know)
        if (!d) continue;
        if (d > g_pp_e[k].t) ahead_ns += d - g_pp_e[k].t;
        ahead_n++; g_pp_e[k].fence = 0;
    }
    pthread_mutex_unlock(&g_pp_mu);
    if (ticket % 600) return;
    const uint64_t now = wns(), room = atomic_load(&g_room_all), sub = atomic_load(&g_sub_all);
    const uint64_t wn = atomic_exchange(&g_pp_waits, 0), wns_ = atomic_exchange(&g_pp_wait_ns, 0), en = atomic_exchange(&g_pp_early, 0);
    if (f0 && ticket > f0) {
        const double fr = (double)(ticket - f0), k = 1e6 * fr;
        char b[640];
        snprintf(b, sizeof b, "DM_VK_PIPELINE=%d present=%llu frames=%.0f period_ms=%.2f guest_sync_wait_ms=%.2f blocked_waits=%.2f early_answers=%.2f ahead_of_gpu_ms=%.2f (%llu resolved) "
                 "wait_for_replay_ms=%.2f replay_recorded_ms=%.2f cmd_list_repeats_after_1/2/3/4+/none=%llu/%llu/%llu/%llu/%llu",
                 pipe_level(), (unsigned long long)ticket, fr, (double)(now - t0) / k, (double)wns_ / k, (double)wn / fr, (double)en / fr, (double)ahead_ns / k, (unsigned long long)ahead_n,
                 (double)(room - room0) / k, (double)(sub - sub0) / k,
                 (unsigned long long)cyc[1], (unsigned long long)cyc[2], (unsigned long long)cyc[3], (unsigned long long)cyc[4], (unsigned long long)cyc[0]);
        vka_errf("%s\n", b);
        VLOG("%s (ms and counts a frame: the game's blocked sync waits; waits answered early and how long before their fence was done; the game's wait for the replay worker; the replay thread in submissions)", b);
    }
    f0 = ticket; t0 = now; room0 = room; sub0 = sub; ahead_ns = ahead_n = 0; memset(cyc, 0, sizeof cyc);
}
// ---------- The mtl_* calls of the host's submit (hle_nvn.c nvnQueueSubmitCommands) and present ----------
void mtl_queue_activate(uint64_t serial) { if (up()) g_pend_serial = serial; else vka_rp_queue_activate(serial); }
void mtl_set_queue_origin_lower_left(int on) { if (up()) g_pend_origin = on != 0; else vka_rp_set_queue_origin(on); }
void mtl_queue_forget(uint64_t serial) { if (up()) { job_t j = {J_FORGET}; j.serial = serial; push(&j); } else vka_rp_queue_forget(serial); }
void mtl_event_cpu(volatile uint32_t *val, int mode, uint32_t v) {
    if (!up()) { vka_rp_event(val, mode, v); return; }
    job_t j = {J_EVENT}; j.ev = val; j.ev_mode = mode; j.ev_v = v; push(&j);
}
void mtl_sub_begin(void) {
    if (!up()) { vka_rp_sub_begin(); return; }
    g_in_sub = 1; g_cur.nh = 0; g_cur.nwait = 0;
}
void mtl_sub_wait(uint64_t fence) {
    if (!g_in_sub) { vka_rp_sub_wait(fence); return; }
    if (g_cur.nwait < NVN_QUEUE_WAITS) g_cur.wait[g_cur.nwait++] = fence;
}
void mtl_exec(const uint8_t *handle) {
    if (!g_in_sub) { vka_rp_exec(handle, 0); return; }
    if (!handle) return;
    if (g_cur.nh == g_cur_cap) { g_cur_cap = g_cur_cap ? 2 * g_cur_cap : 64; g_cur.h = realloc(g_cur.h, (size_t)g_cur_cap * sizeof *g_cur.h); }
    g_cur.h[g_cur.nh++] = handle;
}
// EglantinePS5 (diagnosis, DM_VK_SUB_ORDER, live, default 0 = off): 1 = the game's submit returns once the replay and its workers have recorded that submission and handed it to the
// queue (vka_fence_posted), at most 100 ms: the game cannot write memory the recording still reads, while the worker, DM_VK_PAR and the GPU's overlap stay as they are.
// An adventure game's white frames: gone with this = something is overwritten between submit and recording; gone only with DM_VK_FRAME_SYNC=1 (the present waits for the
// GPU) = between recording and the GPU, or the game reads a result too early. Not with several Vulkan queues
static void sub_order(uint64_t fence) {
    if (VKA_ENV("DM_VK_SUB_ORDER", 0) <= 0 || V.multi || !fence) return;
    static _Atomic uint64_t n, ns, late; const uint64_t t0 = wns(); int to = 0;
    while (vka_fence_posted() < fence && !vka_stopping()) { if (wns() - t0 > 100000000ull) { to = 1; break; } const struct timespec w = {0, 50000}; nanosleep(&w, NULL); }
    const uint64_t c = atomic_fetch_add(&n, 1) + 1, a = atomic_fetch_add(&ns, wns() - t0) + (wns() - t0), l = atomic_fetch_add(&late, (uint64_t)to) + (uint64_t)to;
    if (c == 1 || c % 6000 == 0) VLOG("DM_VK_SUB_ORDER=1: %llu submits waited for their recording, %.2f ms each, %llu given up after 100 ms", (unsigned long long)c, a / 1e6 / (double)c, (unsigned long long)l);
}
uint64_t mtl_sub_commit(void) {
    if (!g_in_sub) return vka_rp_sub_commit(0);
    g_in_sub = 0;
    job_t j = {J_SUB}; j.serial = g_pend_serial; j.origin_ll = g_pend_origin; j.nh = g_cur.nh;
    j.nwait = g_cur.nwait; memcpy(j.wait, g_cur.wait, sizeof j.wait);
    j.h = malloc((size_t)(j.nh ? j.nh : 1) * sizeof *j.h); if (j.nh) memcpy(j.h, g_cur.h, (size_t)j.nh * sizeof *j.h);
    j.frame = vka_frame();
    // EglantinePS5 (DM_VK_RC_SUBMIT, default 0): the submission's render conditions decided now, on the game's thread, from what its memory holds at the submit
    if ((j.rc_mode = vka_rc_submit_mode()) && vka_ok()) j.rc = vka_rc_submit_walk(j.h, j.nh, j.rc_mode, &j.nrc); else j.rc_mode = 0;
    // EglantinePS5: the walk follows every command and call (3% of a guest core in a racing game's race, which records no fence in a command buffer):
    // only once a fence was recorded in one (hle_nvn.c; the count never goes down)
    extern _Atomic uint64_t nvn_fence_ops_recorded;
    if (atomic_load_explicit(&nvn_fence_ops_recorded, memory_order_acquire)) {
        sync_t *ss[VKA_SPLIT_MAX]; int ns = 0;
        if (sync_split_on() && vka_ok() && !V.multi) for (int i = 0; i < j.nh; i++) ns = fence_sync_list(j.h[i], ss, VKA_SPLIT_MAX, ns, 0);
        if (ns > 0 && ns <= VKA_SPLIT_MAX) {   // (DM_VK_SYNC_SPLIT: a fence each, before the submission's)
            for (int i = 0; i < ns; i++) { j.split[i] = vka_fence_next(); nvn_dirty_object_written(ss[i], sizeof *ss[i]); ss[i]->fence = j.split[i]; ss[i]->fenced = 1; }
            j.nsplit = ns;
            j.fence = vka_fence_next();
        } else {
            j.fence = vka_fence_next();
            for (int i = 0; i < j.nh; i++) fence_syncs(j.h[i], j.fence, 0);
        }
    } else j.fence = vka_fence_next();
    vka_ftl_sub(j.fence);   // (EglantinePS5, DM_VK_FTL)
    if (pipe_level() > 0) {   // (EglantinePS5, DM_VK_PIPELINE: the submission's first command list, for the present's line)
        atomic_store_explicit(&g_pp_sub[j.fence % 8].fence, 0, memory_order_relaxed); atomic_store_explicit(&g_pp_sub[j.fence % 8].h0, j.nh ? (uint64_t)(uintptr_t)j.h[0] : 0, memory_order_relaxed);
        atomic_store_explicit(&g_pp_sub[j.fence % 8].fence, j.fence, memory_order_release);
    }
    push(&j);
    sub_order(j.fence);   // (EglantinePS5, DM_VK_SUB_ORDER; j.fence as below)
    frame_sync(0, j.fence);   // (EglantinePS5, DM_VK_FRAME_SYNC=2; j is the queue's from the push on: its fence was read before)
    return j.fence;
}
uint64_t mtl_present(const tex_t *t, double period_s, const int crop[4]) {
    if (!up()) return vka_present_inline(t, period_s, crop);
    frame_sync(1, vka_fence_last());   // (EglantinePS5, DM_VK_FRAME_SYNC: the frame's submissions done on the GPU before the game goes on)
    job_t j = {J_PRESENT}; j.ticket = vka_present_reserve(); j.t = *t; j.period = period_s; j.has_crop = crop != NULL; if (crop) memcpy(j.crop, crop, sizeof j.crop);
    { static _Atomic uint64_t last; const uint64_t n = wns(), p = atomic_exchange(&last, n); j.ggap = p && n > p ? n - p : 0; }   // (EglantinePS5: the hitch report's game-side gap)
    vka_ftl_present(j.ticket, nvn_direct_present_queue_fence, period_s);   // (EglantinePS5, DM_VK_FTL)
    pipe_present(nvn_direct_present_queue_fence, j.ticket);   // (EglantinePS5, DM_VK_PIPELINE)
    push(&j);
    if (j.ticket % 600 == 0 && atomic_load_explicit(&g_fsy_n, memory_order_relaxed))
        vka_errf("DM_VK_FRAME_SYNC present=%llu mode=%d waits=%llu wait_ms=%.1f timeouts=%llu\n", (unsigned long long)j.ticket, VKA_ENV("DM_VK_FRAME_SYNC", 0), (unsigned long long)atomic_exchange(&g_fsy_n, 0),
                atomic_exchange(&g_fsy_ns, 0) / 1e6, (unsigned long long)atomic_exchange(&g_fsy_to, 0));
    return j.ticket;
}
#endif
