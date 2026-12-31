// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// CPU scheduling for the replay on Android: what Apple's time-constraint policy does for nvn_mtl.m's present thread (hle_nvn.c set_time_constraint_comp), here an ADPF
// performance hint session (APerformanceHint_*, Android 13): the threads that carry a frame (the game's submitting and presenting threads, the replay's present and completion
// threads) are in one session whose target is the present period, and each frame reports how long the submitting thread worked on it (its CPU time between two presents).
// The system then keeps the clocks those threads need, and moves them to faster cores, instead of ramping down between frames and back up late (the frame-to-frame swings on the
// SM8850 phone). The replay's own threads also run at THREAD_PRIORITY_URGENT_DISPLAY (nice -8). DM_VK_ADPF=0 turns the session off.
// The entry points are looked up at run time: libandroid has them from API 33, setThreads from 34.
// From API 35 the report also carries the frame's GPU time (APerformanceHint_reportActualWorkDuration2, AWorkDuration_setActualGpuDurationNanos): the GPU's governor sees
// the frame's GPU work against the target instead of only its busy percentage (on the SM8850 phone the same replayed frame took 35 ms of GPU time right after a busy
// stretch and 94-98 ms after 2.6 s of idle GPU: its clock follows load). DM_VK_ADPF_GPU=0 (live) reports CPU time only
#if defined(__ANDROID__)
#include "vka.h"
#include "vka_hitch_gap.h"
#include "vka_hitch_jit.h"
#include <dlfcn.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <time.h>
#include <stdio.h>
#include <unistd.h>
#include <dirent.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
uint64_t vka_frame(void); double mtl_gpu_ms(uint64_t f);

typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;
static struct {
    APerformanceHintManager *(*get)(void);
    APerformanceHintSession *(*create)(APerformanceHintManager *, const int32_t *, size_t, int64_t);
    int (*target)(APerformanceHintSession *, int64_t);
    int (*report)(APerformanceHintSession *, int64_t);
    int (*threads)(APerformanceHintSession *, const int32_t *, size_t);
    void (*close)(APerformanceHintSession *);
    void *(*wd_create)(void); void (*wd_release)(void *); void (*wd_start)(void *, int64_t); void (*wd_total)(void *, int64_t); void (*wd_cpu)(void *, int64_t);
    void (*wd_gpu)(void *, int64_t); int (*report2)(APerformanceHintSession *, void *);
} H;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static APerformanceHintSession *g_s; static int g_state;   // 0 not tried, 1 usable, -1 not available / off
enum { MAXT = 16 };
static int32_t g_tid[MAXT]; static int g_nt, g_dirty;
static int64_t g_target = 16666667;

static int avail(void) {
    if (g_state) return g_state > 0;
    g_state = -1;
    const char *e = getenv("DM_VK_ADPF"); if (e && !atoi(e)) { VLOG("DM_VK_ADPF=0: no performance hint session"); return 0; }
    void *h = dlopen("libandroid.so", RTLD_NOW);
    if (!h) return 0;
    H.get = dlsym(h, "APerformanceHint_getManager"); H.create = dlsym(h, "APerformanceHint_createSession"); H.target = dlsym(h, "APerformanceHint_updateTargetWorkDuration");
    H.report = dlsym(h, "APerformanceHint_reportActualWorkDuration"); H.threads = dlsym(h, "APerformanceHint_setThreads"); H.close = dlsym(h, "APerformanceHint_closeSession");
    H.wd_create = dlsym(h, "AWorkDuration_create"); H.wd_release = dlsym(h, "AWorkDuration_release"); H.wd_start = dlsym(h, "AWorkDuration_setWorkPeriodStartTimestampNanos");
    H.wd_total = dlsym(h, "AWorkDuration_setActualTotalDurationNanos"); H.wd_cpu = dlsym(h, "AWorkDuration_setActualCpuDurationNanos");
    H.wd_gpu = dlsym(h, "AWorkDuration_setActualGpuDurationNanos"); H.report2 = dlsym(h, "APerformanceHint_reportActualWorkDuration2");
    if (!H.get || !H.create || !H.target || !H.report || !H.get()) { VRED("no ADPF performance hint manager: the frame's threads run on the default governor"); return 0; }
    g_state = 1;
    return 1;
}
static void session_update(void) {   // g_mu held
    if (!g_dirty || !g_nt) return;
    g_dirty = 0;
    if (g_s && H.threads && !H.threads(g_s, g_tid, (size_t)g_nt)) return;
    if (g_s && H.close) H.close(g_s);
    g_s = H.create(H.get(), g_tid, (size_t)g_nt, g_target);
    if (!g_s) { static int n; if (n++ < 2) VRED("ADPF session of %d threads not made", g_nt); }
    else VLOG("ADPF session: %d threads, target %.2f ms", g_nt, g_target / 1e6);
}
// The calling thread takes part in frames: into the session (once)
void vka_perf_thread(int nice) {
    static __thread int in;
    if (in) return;
    in = 1;
    if (nice) setpriority(PRIO_PROCESS, 0, nice);
    if (!avail()) return;
    int32_t t = (int32_t)gettid();
    pthread_mutex_lock(&g_mu);
    int k = 0; while (k < g_nt && g_tid[k] != t) k++;
    if (k == g_nt && g_nt < MAXT) { g_tid[g_nt++] = t; g_dirty = 1; }
    session_update();
    pthread_mutex_unlock(&g_mu);
}
// Once per frame, on the thread that presents (mtl_present): the present period the game asked for, and this thread's CPU time since its last present as the work done
// DM_VK_ADPF_SPAN=p (live; default 0 = off): the reports with GPU time say how long the frame's work took, not how long the frame was shown. Without it the total
// duration of each report is the wall time between two presents, which is the present period itself: every report reads "exactly on target" whatever the work took
// (a digging game's 20 ms of recording at 30 fps, or 36 ms at a 2 GHz cap that put it at 20 fps), so the session can neither see slack to give back nor a frame it is about to
// miss. With p > 0 the report is the newest frame whose GPU work is done: its start the replay's start of recording its first submission, its total that start to
// the GPU end of its last submission (vka_exec.c, the same span as the adaptive GPU clock floor; the game's frame-rate controller measures about the same), CPU the
// replay thread's time, GPU its busy time; the target p % of the period, at most 33.3 ms (so a game the controller dropped to 20 fps still aims at 30: with the 50 ms
// period as target the session would lower the clocks until the frame took 50 ms and keep it there). Each frame is reported once. Not phone-checked (STUTTER-TEST.md)
static int span_pct(void) { int p = VKA_ENV("DM_VK_ADPF_SPAN", 0); return p <= 0 ? 0 : p > 100 ? 100 : p; }
static int64_t span_target(double period_s, int pct) {
    double per = period_s > 0.004 && period_s < 0.2 ? period_s : 1 / 60.0; if (per > 1 / 30.0) per = 1 / 30.0;
    return (int64_t)(per * 1e9 * pct / 100);
}
uint64_t vka_floor_span_of(uint64_t f); uint64_t vka_frame_start_ns(uint64_t f); uint64_t now_ns(void);
_Atomic int64_t vka_period_ns;   // the present period the game asked for last (vka_dev.c's adaptive GPU clock floor)
void vka_perf_frame(double period_s) {
    if (period_s > 0.004 && period_s < 0.2) atomic_store_explicit(&vka_period_ns, (int64_t)(period_s * 1e9), memory_order_relaxed);
    if (!avail()) return;
    vka_perf_thread(0);
    static __thread int64_t last; struct timespec ts; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    int64_t c = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec, work = last ? c - last : 0; last = c;
    static __thread int64_t wlast; clock_gettime(CLOCK_MONOTONIC, &ts); int64_t w = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec, w0 = wlast; wlast = w;
    int64_t gpu = 0;   // the newest frame whose GPU time is in (it comes in a few frames late)
    int64_t s_start = 0, s_total = 0;   // DM_VK_ADPF_SPAN: that frame's start (CLOCK_MONOTONIC) and its span
    int with_gpu = H.report2 && H.wd_create && H.wd_gpu && VKA_ENV("DM_VK_ADPF_GPU", 1), pct = with_gpu ? span_pct() : 0;   // (the span goes in the reports with GPU time only)
    if (with_gpu) {
        static __thread uint64_t reported; uint64_t f = vka_frame();
        for (uint64_t k = 2; k < 14 && k < f; k++) {
            uint64_t g = f - k; double gm = mtl_gpu_ms(g); if (!(gm > 0)) continue;
            if (!pct) { gpu = (int64_t)(gm * 1e6); break; }
            if (g <= reported) break;   // reported already: nothing newer is in
            uint64_t sp = vka_floor_span_of(g), st = vka_frame_start_ns(g), now = now_ns();
            if (!sp || !st || st > now || now - st > 2000000000ull) continue;
            gpu = (int64_t)(gm * 1e6); s_total = (int64_t)sp; s_start = w - (int64_t)(now - st); reported = g;
            break;
        }
    }
    int64_t tgt = pct ? span_target(period_s, pct) : period_s > 0.004 && period_s < 0.2 ? (int64_t)(period_s * 1e9) : 16666667;
    pthread_mutex_lock(&g_mu);
    session_update();
    if (g_s && tgt != g_target) { g_target = tgt; H.target(g_s, tgt); VLOG("ADPF target %.2f ms", tgt / 1e6); }
    if (g_s && pct) {
        if (gpu > 0 && s_total > 0 && s_start > 0) {
            static void *wd; if (!wd) wd = H.wd_create();
            if (wd) { H.wd_start(wd, s_start); H.wd_total(wd, s_total); H.wd_cpu(wd, work > 0 ? work : 0); H.wd_gpu(wd, gpu);
                      int r = H.report2(g_s, wd); static int nl; if (r && nl++ < 3) VRED("ADPF report of the frame's span: %d", r); else if (!r && !nl++) VLOG("ADPF: frames report their span (%.2f ms, GPU %.2f ms) against %.2f ms (DM_VK_ADPF_SPAN=%d)", s_total / 1e6, gpu / 1e6, tgt / 1e6, pct); }
        }
    } else if (g_s && gpu > 0 && w0 && w > w0) {
        static void *wd; if (!wd) wd = H.wd_create();
        if (wd) { H.wd_start(wd, w0); H.wd_total(wd, w - w0); H.wd_cpu(wd, work > 0 ? work : 0); H.wd_gpu(wd, gpu);
                  int r = H.report2(g_s, wd); static int nl; if (r && nl++ < 3) VRED("ADPF report with GPU time: %d", r); else if (!r && !nl++) VLOG("ADPF: frames report their GPU time (%.2f ms)", gpu / 1e6); }
    } else if (g_s && work > 0) H.report(g_s, work);
    pthread_mutex_unlock(&g_mu);
}
// ---------- The hitch report (DM_VK_HITCH_MS, live; default 100, 0 = off) ----------
// EglantinePS5 (measurement): a racing game runs at full speed in a race but drops 1-3 single frames of 200-500 ms a 600-present window at its transitions (course
// load, race intro, menus into a race), around memory pressure, evictions, new textures, shader translations, pipeline creation and image allocations. Per replayed
// frame (between two present jobs on the replay worker) the steps of vka.h's VKA_H_* are summed, and a frame longer than DM_VK_HITCH_MS gets one line (at most 64 a run):
//   hitch: frame N took X ms (game presents G ms apart, window W ms): translate a ms (k shaders, t translated now), pipelines b ms (k, prewarm waits w ms),
//   images c ms (k new; new-texture path p ms, n), memory alloc d ms (k, max e), recover f ms (k, max e), uploads g ms (h MiB, k; batch waits w ms; scratch blocks s ms, k, MiB), evict i ms,
//   quiesce j ms, slot wait k ms, encoder wait l ms, replay busy m ms (idle n), other o ms
// and, when the frame recovered memory or used a pressure switch (EglantinePS5), "hitch:   memory: tight yes/no; scratch waits ...; image binds recovered ...; tight-mark evictions ..."
// (the scratch waits are outside "other" too)
// Steps count on whichever thread runs them (the DM_VK_PAR workers, vk-imem's spare blocks, the encoder); "pipelines" is the frame path's creation on any recording
// thread (vka_pso.c g_create_ns, read through mtl_create_ns: vka_pso.c itself is in the warm stamp); "recover" eden_memory_recover's calls (the memory service, any caller:
// RADV's allocation on PS5, VMA). "other" is the replay's busy time less its outermost steps and the pipelines (taken as the replay thread's: with DM_VK_PAR workers
// recording they may not be). "game presents" the gap between the game's mtl_present calls of this present and the one before; "window" the longest gap between two
// presents of the window (core/nvn_hook.cpp PresentDirect) since the last present job. Without the replay worker (DM_VK_WORKER=0) there is no report.
// EglantinePS5: "other" over DM_VK_OTHER_MS (50) adds "hitch:   other by part ..." (the timed parts, the job phases' rest, the longest part and its site, the lock waits
// by site, the replay thread's CPU time) and "hitch:   other, sampled ..." (the watchdog's samples by activity and by command record): vka.h VKA_A_*
vka_hitch_ctr vka_hitch_c[VKA_H_N];
_Atomic int vka_hitch_on;
_Atomic uint64_t vka_hitch_rp_attr;
__thread int vka_hitch_depth;
__thread int vka_hitch_rp;
// ---------- EglantinePS5 (measurement): "other" by part, the replay thread's activity (vka.h VKA_A_*) ----------
_Atomic uint32_t vka_rp_act, vka_rp_op;
_Atomic uint64_t vka_rp_act_t;
__thread int vka_o_depth;
__thread uint64_t vka_o_sum;
static const char *const g_act_name[VKA_A_N] = {
    "between jobs", "a submission's begin", "its commands", "its commit", "a present", "a queue's end", "a CPU event",
    "a draw's recompiled state (vka_rc_draw)", "a draw's shaders (resolve)", "a draw's pipeline lookup", "a draw's descriptors", "a mesh draw's emulation", "a dispatch's pipeline",
    "lock waits", "pools placed at first use", "image views", "samplers", "descriptor pools / sets", "helper pipelines", "sparse tile blocks", "encoder / list syncs",
    "texture passes (prepare, prefetch, write-back)"};
static const char *op_name(uint32_t op) {
    switch (op) {
    case OP_END: return "end"; case OP_JUMP: return "jump"; case OP_CALL: return "call"; case OP_SIGNAL_EVENT: return "signal event"; case OP_REPORT_COUNTER: return "report counter";
    case OP_COPY_B2B: return "buffer copy"; case OP_UPDATE_UB: return "uniform update"; case OP_SET_RT: return "set targets"; case OP_CLEAR_COLOR: return "clear color";
    case OP_CLEAR_DS: return "clear depth"; case OP_DRAW: return "draw"; case OP_DRAW_IDX: return "indexed draw"; case OP_DISPATCH: return "dispatch"; case OP_BARRIER: return "barrier";
    case OP_COPY_B2T: return "buffer-to-texture copy"; case OP_COPY_T2B: return "texture-to-buffer copy"; case OP_COPY_T2T: return "texture copy"; case OP_CLEAR_TEX: return "texture clear";
    case OP_CLEAR_BUF: return "buffer clear"; case OP_RENDER_COND: return "render condition"; case OP_FENCE_SYNC: return "fence sync"; case OP_WAIT_EVENT: return "event wait";
    case OP_WAIT_SYNC: return "sync wait"; case OP_DLSS: return "DLSS"; case OP_COOPVEC_CONVERT: return "cooperative-vector conversion"; case OP_DEBUG_LABEL: return "debug label";
    case OP_ENABLE_COND: return "enable condition"; default: return NULL;
    }
}
// The replay thread's counts since the last present job (read and cleared there, on the same thread): the timed parts' own time and count, the phases' rest, the
// longest part with its kind and site, the lock waits by call site
static uint64_t g_o_ns[VKA_A_N], g_o_n[VKA_A_N], g_o_max; static int g_o_max_k; static const char *g_o_max_file; static int g_o_max_line;
enum { OSITE = 16 };
static struct { const char *file; int line; uint64_t ns, n; } g_osite[OSITE]; static int g_nosite;
void vka_o_note(int k, uint64_t ns, const char *file, int line) {
    if (k < 0 || k >= VKA_A_N) return;
    g_o_ns[k] += ns; g_o_n[k]++;
    if (ns > g_o_max) { g_o_max = ns; g_o_max_k = k; g_o_max_file = file; g_o_max_line = line; }
    if (k == VKA_A_LOCK && file) {
        int i = 0; while (i < g_nosite && !(g_osite[i].line == line && g_osite[i].file == file)) i++;
        if (i == g_nosite) { if (g_nosite < OSITE) g_nosite++; else { i = 0; for (int j = 1; j < OSITE; j++) if (g_osite[j].ns < g_osite[i].ns) i = j; } g_osite[i].file = file; g_osite[i].line = line; g_osite[i].ns = g_osite[i].n = 0; }
        g_osite[i].ns += ns; g_osite[i].n++;
    }
}
static _Atomic uint32_t g_rp_phase; static _Atomic uint64_t g_rp_phase_t, g_rp_job_t;   // (the stall watchdog: the job's phase and its start, the job's start; 0 = no job)
vka_phase vka_phase_begin(int ph) {
    vka_phase s = {now_ns(), 0};
    s.a0 = atomic_load_explicit(&vka_hitch_rp_attr, memory_order_relaxed) + vka_o_sum;
    atomic_store_explicit(&g_rp_phase, (uint32_t)ph, memory_order_relaxed); atomic_store_explicit(&g_rp_phase_t, s.t0, memory_order_relaxed);
    atomic_store_explicit(&vka_rp_act, (uint32_t)ph, memory_order_relaxed); atomic_store_explicit(&vka_rp_act_t, s.t0, memory_order_relaxed);
    return s;
}
void vka_phase_end(int ph, vka_phase s) {
    atomic_store_explicit(&vka_rp_act, VKA_A_NONE, memory_order_relaxed); atomic_store_explicit(&g_rp_phase, VKA_A_NONE, memory_order_relaxed);
    if (!atomic_load_explicit(&vka_hitch_on, memory_order_relaxed) || ph <= 0 || ph >= VKA_A_N) return;
    const uint64_t d = now_ns() - s.t0, in = atomic_load_explicit(&vka_hitch_rp_attr, memory_order_relaxed) + vka_o_sum - s.a0;
    g_o_ns[ph] += d > in ? d - in : 0; g_o_n[ph]++;
}
void vka_rp_job(int on) { atomic_store_explicit(&g_rp_job_t, on ? now_ns() : 0, memory_order_relaxed); }
// The watchdog's samples (vk-stallwd, every DM_VK_OTHER_SAMPLE_MS while the replay runs a job): by activity, by the command record's op; read and cleared at each present job
static _Atomic uint32_t g_smp_act[VKA_A_N], g_smp_op[128], g_smp_n;
static void rp_sample(void) {
    if (!atomic_load_explicit(&vka_hitch_on, memory_order_relaxed) || !atomic_load_explicit(&g_rp_job_t, memory_order_relaxed)) return;
    const uint32_t a = atomic_load_explicit(&vka_rp_act, memory_order_relaxed), ph = atomic_load_explicit(&g_rp_phase, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_smp_act[a < VKA_A_N ? a : 0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_smp_n, 1, memory_order_relaxed);
    if (ph == VKA_A_COMMANDS) atomic_fetch_add_explicit(&g_smp_op[atomic_load_explicit(&vka_rp_op, memory_order_relaxed) & 127], 1, memory_order_relaxed);
}
static void act_now(char *o, size_t n) {   // what the replay thread is in now (the stall watchdog)
    const uint64_t t = now_ns(), job = atomic_load_explicit(&g_rp_job_t, memory_order_relaxed), at = atomic_load_explicit(&vka_rp_act_t, memory_order_relaxed);
    const uint64_t pt = atomic_load_explicit(&g_rp_phase_t, memory_order_relaxed);
    const uint32_t a = atomic_load_explicit(&vka_rp_act, memory_order_relaxed), ph = atomic_load_explicit(&g_rp_phase, memory_order_relaxed), op = atomic_load_explicit(&vka_rp_op, memory_order_relaxed);
    if (!job) { snprintf(o, n, "the replay thread is between jobs (waiting for the game's next submission or present)"); return; }
    const char *on = op_name(op); char ob[48]; if (!on) { snprintf(ob, sizeof ob, "op %u", op); on = ob; }
    snprintf(o, n, "the replay thread is in %s (%.0f ms in its innermost timed part or phase); the job's phase %s for %.0f ms, the job for %.0f ms%s%s",
             g_act_name[a < VKA_A_N ? a : 0], at && t > at ? (t - at) / 1e6 : 0.0, g_act_name[ph < VKA_A_N ? ph : 0], pt && t > pt ? (t - pt) / 1e6 : 0.0, t > job ? (t - job) / 1e6 : 0.0,
             ph == VKA_A_COMMANDS ? "; the command record: " : "", ph == VKA_A_COMMANDS ? on : "");
}
static uint64_t rp_cpu_ns(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
// The "other" lines of a hitch frame (the replay thread, vka_hitch_present): counts since the last present job, cleared after
static void other_lines(uint64_t other, uint64_t busy, uint64_t cpu, int print) {
    if (print && other > (uint64_t)VKA_ENV("DM_VK_OTHER_MS", 50) * 1000000ull) {
        char b[2400]; size_t o = (size_t)snprintf(b, sizeof b, "other by part (the replay thread outside the named steps, %.1f ms; each part's own time): timed parts", other / 1e6);
        uint64_t parts = 0;
        for (int k = VKA_A_LOCK; k < VKA_A_N && o < sizeof b; k++) { parts += g_o_ns[k]; if (g_o_n[k]) o += (size_t)snprintf(b + o, sizeof b - o, " %s %.1f ms (%llu),", g_act_name[k], g_o_ns[k] / 1e6, (unsigned long long)g_o_n[k]); }
        if (o < sizeof b) o += (size_t)snprintf(b + o, sizeof b - o, " in all %.1f ms; the job phases' rest (with the frame path's pipelines):", parts / 1e6);
        uint64_t rest = 0;
        for (int k = VKA_A_SUB_BEGIN; k <= VKA_A_EVENT && o < sizeof b; k++) { rest += g_o_ns[k]; if (g_o_n[k]) o += (size_t)snprintf(b + o, sizeof b - o, " %s %.1f ms (%llu),", g_act_name[k], g_o_ns[k] / 1e6, (unsigned long long)g_o_n[k]); }
        if (o < sizeof b) o += (size_t)snprintf(b + o, sizeof b - o, " in all %.1f ms", rest / 1e6);
        if (g_o_max && o < sizeof b) { const char *f = g_o_max_file ? strrchr(g_o_max_file, '/') : NULL;
            o += (size_t)snprintf(b + o, sizeof b - o, "; the longest part %s %.1f ms (%s:%d)", g_act_name[g_o_max_k], g_o_max / 1e6, f ? f + 1 : g_o_max_file ? g_o_max_file : "?", g_o_max_line); }
        if (g_nosite && o < sizeof b) {
            o += (size_t)snprintf(b + o, sizeof b - o, "; lock waits by site:");
            for (int r = 0; r < 4 && o < sizeof b; r++) {   // (the 4 longest)
                int m = -1; for (int i = 0; i < g_nosite; i++) if (g_osite[i].n && (m < 0 || g_osite[i].ns > g_osite[m].ns)) m = i;
                if (m < 0) break;
                const char *f = strrchr(g_osite[m].file, '/'); o += (size_t)snprintf(b + o, sizeof b - o, " %s:%d %.1f ms (%llu)", f ? f + 1 : g_osite[m].file, g_osite[m].line, g_osite[m].ns / 1e6, (unsigned long long)g_osite[m].n);
                g_osite[m].n = 0;
            }
        }
        if (o < sizeof b) snprintf(b + o, sizeof b - o, "; the replay thread's CPU time %.1f ms of busy %.1f ms", cpu / 1e6, busy / 1e6);
        VLOG("hitch:   %s", b);
        const uint32_t sn = atomic_load_explicit(&g_smp_n, memory_order_relaxed);
        if (sn) {
            char s[1400]; size_t q = (size_t)snprintf(s, sizeof s, "other, sampled every %d ms while the replay ran a job (%u samples, the whole frame's): by activity", VKA_ENV("DM_VK_OTHER_SAMPLE_MS", 10), sn);
            for (int k = 0; k < VKA_A_N && q < sizeof s; k++) { const uint32_t c = atomic_load_explicit(&g_smp_act[k], memory_order_relaxed); if (c) q += (size_t)snprintf(s + q, sizeof s - q, " %s %u,", g_act_name[k], c); }
            if (q < sizeof s) q += (size_t)snprintf(s + q, sizeof s - q, " in its commands by record:");
            for (int r = 0; r < 6 && q < sizeof s; r++) {   // (the 6 most sampled ops)
                int m = -1; uint32_t mc = 0; for (int i = 0; i < 128; i++) { const uint32_t c = atomic_load_explicit(&g_smp_op[i], memory_order_relaxed); if (c > mc) { mc = c; m = i; } }
                if (m < 0) break;
                const char *on = op_name((uint32_t)m); q += on ? (size_t)snprintf(s + q, sizeof s - q, " %s %u,", on, mc) : (size_t)snprintf(s + q, sizeof s - q, " op %d %u,", m, mc);
                atomic_store_explicit(&g_smp_op[m], 0, memory_order_relaxed);
            }
            if (q && s[q - 1] == ',') s[q - 1] = 0;
            VLOG("hitch:   %s", s);
        }
    }
    memset(g_o_ns, 0, sizeof g_o_ns); memset(g_o_n, 0, sizeof g_o_n); g_o_max = 0; g_o_max_file = NULL; g_o_max_line = 0; g_nosite = 0;
    for (int k = 0; k < VKA_A_N; k++) atomic_store_explicit(&g_smp_act[k], 0, memory_order_relaxed);
    for (int i = 0; i < 128; i++) atomic_store_explicit(&g_smp_op[i], 0, memory_order_relaxed);
    atomic_store_explicit(&g_smp_n, 0, memory_order_relaxed);
}
static _Atomic uint64_t g_win_last, g_win_max;   // the window's presents: the last one's time, the longest gap since the last present job
void nvn_direct_hitch_window_present(void) {     // (core/nvn_hook.cpp PresentDirect, once a window present)
    if (!atomic_load_explicit(&vka_hitch_on, memory_order_relaxed)) return;
    const uint64_t t = now_ns(), p = atomic_exchange_explicit(&g_win_last, t, memory_order_relaxed);
    if (!p || t <= p) return;
    const uint64_t d = t - p; uint64_t m = atomic_load_explicit(&g_win_max, memory_order_relaxed);
    while (d > m && !atomic_compare_exchange_weak_explicit(&g_win_max, &m, d, memory_order_relaxed, memory_order_relaxed)) {}
}
// EglantinePS5 (measurement): which driver call a replay stall sits in. The report above sums the frame path's pipeline time after the frame (g_create_ns) but cannot
// split it: a racing game's 1.2-1.3 s frames of 13-33 pipelines logged no build over 50 ms (whole pipelines, stage libraries and compute pipelines log one), so the
// time was in calls that log nothing (the cache-only try, the library link) or in a wait inside the driver (a background whole pipeline took 1261 ms with 28 ms of stage
// compiles and ended 50 ms before such a frame). A watchdog thread looks every 50 ms; once no present job has come for DM_VK_STALL_DUMP_MS (live; default 400, 0 off)
// it names the pipelines being made at that moment, by which thread and for how long (vka_pso.c vka_pso_wait_dump: "graphics pipeline (cache probe)", "graphics
// pipeline (no cache)" = the link, a library, "whole graphics pipeline", "compute pipeline"), once a stall, for the first 24 stalls of a run. A pause with no present
// (a loading screen) gives "no pipeline being made". EglantinePS5: then "replay stall: the replay thread is in ..." (vka.h VKA_A_*: its activity, the job's phase,
// the command record), and "replay stall: still no present job after N ms: ..." every DM_VK_STALL_DUMP_MS more while the same stall lasts (at most 8 a stall)
void (*crash_wait_dump_fn(void))(void);   // nvn_direct_host.c
static _Atomic uint64_t g_stall_last;      // the last present job's time (vka_hitch_present)
// (EglantinePS5) The freeze note: with no present job for DM_VK_FREEZE_NOTE_MS (live, default 10000; 0 = none), what the replay thread, the other renderer threads, the GPU
// and the memory service (src/guest_memory_service.inc) are at, once; again after three times as long, and then the threads' stacks are asked for too (headless/main.cpp:
// every guest thread and what it waits on; DM_VK_FREEZE_STACKS=0: not). In the kernel's log as well: when an adventure game froze (run 373) the app's own logs had stopped with
// the storage they are written to. A long loading screen without a present gives the note too: it then says "between jobs". No cost while presents come: one comparison every
// 50 ms, on this thread
void eden_memory_waits(char *out, size_t size) __attribute__((weak));
void eden_kernel_note(const char *line) __attribute__((weak));
void eden_freeze_stacks(void) __attribute__((weak));
void eden_host_stacks(void) __attribute__((weak));   // (headless/performance.cpp)
static void freeze_line(const char *what, const char *text) {
    char l[1800]; snprintf(l, sizeof l, "EDEN_FREEZE %s: %s\n", what, text);
    if (eden_kernel_note) eden_kernel_note(l);   // (first: it waits for no file)
    VLOG("EDEN_FREEZE %s: %s", what, text);
}
static void freeze_check(uint64_t t, uint64_t last) {
    static uint64_t noted; static int step, notes;
    const int ms = VKA_ENV("DM_VK_FREEZE_NOTE_MS", 10000);
    if (noted != last) {
        if (noted && step) { char b[96]; snprintf(b, sizeof b, "presents came again %.1f s after the last", (last - noted) / 1e9); freeze_line("over", b); }
        noted = last; step = 0;
    }
    if (ms <= 0 || !last || t <= last || step >= 2 || notes >= 24 || vka_prepare_on()) return;
    if (t - last < (uint64_t)ms * 1000000ull * (step ? 3 : 1)) return;
    step++; notes++;
    char b[1000];
    snprintf(b, sizeof b, "no present for %.1f s", (t - last) / 1e9); freeze_line("note", b);
    if (eden_memory_waits) { char w[1600]; eden_memory_waits(w, sizeof w); freeze_line("memory", w); }
    act_now(b, sizeof b); freeze_line("replay", b);
    if (step == 2 && eden_freeze_stacks && VKA_ENV("DM_VK_FREEZE_STACKS", 1)) eden_freeze_stacks();
    vka_block_line(0, b, sizeof b); freeze_line("renderer, the oldest", b);   // (last: it takes the fence lock)
}
static _Atomic uint64_t g_stall_cpus;     // (below)
// EglantinePS5 (DM_VK_STALL_JOB_MS, live, default 25; 0: off): a submission the replay thread has been at for so long is a stall too (DM_VK_STALL_WIDE below), whether or not it waits
// for a compile thread at this moment. In run 423a the first scene's frame kept the replay thread busy for 600 ms, most of it with work of its own (its new textures alone 311 ms); only two
// stretches of it counted as a stall, and what its next draws needed waited 835 ms for turns meanwhile: 34 libraries queued 422 ms before one of them was compiled by its draw
static void stall_long_job(void) {   // (vk-stallwd, every 10 ms)
    const int ms = VKA_ENV("DM_VK_STALL_JOB_MS", 25); if (ms <= 0) return;
    const uint64_t t = atomic_load_explicit(&g_rp_job_t, memory_order_relaxed), n = now_ns();
    if (t && n > t && n - t >= (uint64_t)ms * 1000000ull && atomic_load_explicit(&g_stall_cpus, memory_order_relaxed)) vka_stall_note();
}
static void *stall_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-stallwd");
    uint64_t dumped_for = 0, check_at = 0, again_at = 0; int n = 0, again = 0;
    for (;;) {
        // (EglantinePS5: also the replay thread's activity sampled every DM_VK_OTHER_SAMPLE_MS while it runs a job, the hitch line's "other, sampled"; the stall check stays every 50 ms)
        const int sp = VKA_ENV("DM_VK_OTHER_SAMPLE_MS", 10);
        usleep(sp > 0 && sp < 50 ? (useconds_t)sp * 1000u : 50000u);
        if (sp > 0) rp_sample();
        stall_long_job();
        if (sp > 0 && atomic_load_explicit(&vka_hitch_on, memory_order_relaxed)) vka_block_sample();   // (EglantinePS5: the other threads, the hitch line's "elsewhere", vka_dev.c)
        const uint64_t t = now_ns();
        vka_hitch_gap_look(t, atomic_load_explicit(&g_stall_last, memory_order_relaxed));   // (EglantinePS5: vka_hitch_gap.h)
        if (t < check_at) continue;
        check_at = t + 50000000ull;
        const int ms = VKA_ENV("DM_VK_STALL_DUMP_MS", 400);
        const uint64_t last = atomic_load_explicit(&g_stall_last, memory_order_relaxed);
        freeze_check(t, last);   // (EglantinePS5)
        if (ms <= 0 || !last || n >= 24) continue;
        if (t <= last || t - last < (uint64_t)ms * 1000000ull) continue;
        char act[400];
        if (last == dumped_for) {   // (EglantinePS5: the same stall still: what the replay thread is in now, every DM_VK_STALL_DUMP_MS more, at most 8 times a stall)
            if (again < 8 && t >= again_at) { again++; again_at = t + (uint64_t)ms * 1000000ull; act_now(act, sizeof act); VLOG("replay stall: still no present job after %.0f ms: %s", (t - last) / 1e6, act);
                char bl[900]; vka_block_line(0, bl, sizeof bl); VLOG("replay stall: elsewhere: the oldest %s", bl);   // (EglantinePS5: vka_dev.c vka_block_line)
                // (EglantinePS5, DM_VK_STALL_STACKS, live, default 8: at most that many times a run, 0: never) where every named thread is, in stderr.log (EDEN_HANG_STACK,
                // tools/symbolize-hang.py): twice in a stall, so a thread that stands still shows. (Build 391 asked eden_freeze_stacks: the game's threads, at ~0.1 s each,
                // 18 s a dump in an adventure game, and none of ours)
                static int ns; if ((again == 1 || again == 3) && eden_host_stacks && ns < VKA_ENV("DM_VK_STALL_STACKS", 8)) { ns++; eden_host_stacks(); } }
            continue;
        }
        dumped_for = last; again = 0; again_at = t + (uint64_t)ms * 1000000ull;
        void (*fn)(void) = crash_wait_dump_fn();
        VLOG("replay stall: no present job for %.0f ms; pipelines being made now%s", (t - last) / 1e6, fn ? ":" : ": not known (no pipeline made yet)");
        if (fn) fn();
        act_now(act, sizeof act); VLOG("replay stall: %s", act);   // (EglantinePS5: vka.h VKA_A_*)
        { char bl[900]; vka_block_line(0, bl, sizeof bl); VLOG("replay stall: elsewhere: the oldest %s", bl); }   // (EglantinePS5: what the other threads and the GPU are at, vka_dev.c)
        if (++n >= 24) VLOG("replay stall: that was the last stall dump of this run (DM_VK_STALL_DUMP_MS)");
    }
    return NULL;
}
static void stall_start(void) { pthread_t th; if (!pthread_create(&th, NULL, stall_main, NULL)) pthread_detach(th); }
// EglantinePS5 (measurement): the faults that showed the game's memory in the 64-bit fastmem window (EDEN_FASTMEM64=1), cumulative (headless/fastmem_handler.cpp): [0], [1] the
// JIT's, count and ns inside the handler; [2], [3] host code's (the front end, the replay and its upload helpers read the game's memory at arena + address: a texture's storage
// the window does not show yet takes one fault for each 2 MiB region, or each 16 KiB piece of a region that cannot be shown whole); [4], [5] the calling thread's own. The
// hitch report's second line, "guest-memory faults", gives the frame's: the kernel's delivery of each signal and the return from it are not in the times
void eden_window64_faults(unsigned long long out[6]) __attribute__((weak));
void eden_window64_times(unsigned long long out[8]) __attribute__((weak));       // where the window's faults spend their time (headless/fastmem_handler.cpp)
void eden_guest_pin_counts(unsigned long long out[4]) __attribute__((weak));     // units pinned slots gave up, and what of it came back (src/guest_memory_service.inc)
void eden_window64_kinds(unsigned long long out[12]) __attribute__((weak));      // the JIT's by what they were for: count, ns (headless/fastmem_handler.cpp)
void eden_swap_read_counts(unsigned long long out[6]) __attribute__((weak));     // reads of the swap store for the game's memory (src/guest_memory_service.inc, EDEN_SWAP_PARTS)
void eden_guest_unit_counts(unsigned long long out[6]) __attribute__((weak));    // units of the game's memory that came back (src/guest_memory_service.inc)
// (EglantinePS5) Stretches where every guest core idled at once since the last call: time, count, the longest and the host
// thread whose interrupt ended it (Eglantine/src/core/hle/kernel/physical_core.cpp)
void eden_guest_all_idle_take(unsigned long long* total_ns, unsigned long long* count, unsigned long long* max_ns,
                              const char** waker) __attribute__((weak));
// (who the host-code faults of the frame are: the code addresses, "+offset" from the app's code start, and the threads; frame != 0 marks the frame at each call)
void eden_window64_sites(char *out, size_t size, int most, int frame) __attribute__((weak));
void eden_memory_recover_times(uint64_t out[3]) __attribute__((weak));   // the memory service (src/guest_memory_service.inc): calls, ns, the longest since the last read
void mtl_create_ns(uint64_t *lib_ns, uint64_t *pso_ns); void mtl_create_stats(uint64_t *lib, uint64_t *pso); void vka_pso_waits(uint64_t *save_ns, uint64_t *pw_wait_ns);
void vka_pso_hitch_line(char *out, size_t n);   // (EglantinePS5: vka_pso.c, the "pipelines:" line)

// ---------- A waited-for thread raised to its waiter's priority (EglantinePS5; vka.h vka_boost) ----------
// The compile threads ask for nice 10 (the shader-ahead workers, the library and speculative threads, prewarm, the optimizer), which the PS5 makes priority 767,
// the lowest (EDEN_PS5_NICE_PRIO), under the game's 700; a cold 1P run went from 71-76 % to 90 % with it, but the frame path still waits for some of their work:
// a look-ahead job being translated (bench-cp-1p at 171 s: 14 waits, 218 ms in one frame), a stage library one of them makes into the library map. A thread at
// 767 gets no CPU while a thread at 700 has work on its CPUs, so the frame path waited behind the game's own threads. Raised for the wait, put back after.
// PS5: bananative/shim/ps5/posix.h (the thread's pthread_t, pthread_setschedparam on it); elsewhere setpriority on the thread's ID (Linux: one thread's nice
// value), each raised thread's own value kept here until its last waiter is done
#if defined(__PROSPERO__)
int vka_boost(int tid) { return tid > 0 && VKA_ENV("DM_VK_BOOST", 1) > 0 ? nvn_direct_ps5_boost(tid) : 0; }
void vka_unboost(int tid, int tok) { if (tok) nvn_direct_ps5_unboost(tid); }
void vka_prio_poll(void) { nvn_direct_ps5_prio_poll(); }
#else
static pthread_mutex_t g_bo_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { int tid, count, saved; } g_bo[32];   // (under g_bo_mu) the threads raised now: their waiters, their own nice value
int vka_boost(int tid) {
    if (tid <= 0 || tid == (int)gettid() || VKA_ENV("DM_VK_BOOST", 1) <= 0) return 0;
    errno = 0; const int me = getpriority(PRIO_PROCESS, 0);
    if (me == -1 && errno) return 0;
    pthread_mutex_lock(&g_bo_mu);
    int k = -1, free_k = -1;
    for (int i = 0; i < (int)(sizeof g_bo / sizeof *g_bo); i++) { if (g_bo[i].count && g_bo[i].tid == tid) k = i; if (!g_bo[i].count && free_k < 0) free_k = i; }
    if (k < 0) {
        errno = 0; const int now = getpriority(PRIO_PROCESS, (id_t)tid);
        if (free_k < 0 || (now == -1 && errno) || now <= me) { pthread_mutex_unlock(&g_bo_mu); return 0; }   // (not below the caller: nothing to lend)
        k = free_k; g_bo[k].tid = tid; g_bo[k].saved = now; g_bo[k].count = 0;
        setpriority(PRIO_PROCESS, (id_t)tid, me);
    }
    g_bo[k].count++;
    pthread_mutex_unlock(&g_bo_mu);
    return 1;
}
void vka_unboost(int tid, int tok) {
    if (!tok || tid <= 0) return;
    pthread_mutex_lock(&g_bo_mu);
    for (int i = 0; i < (int)(sizeof g_bo / sizeof *g_bo); i++)
        if (g_bo[i].count && g_bo[i].tid == tid) { if (!--g_bo[i].count) setpriority(PRIO_PROCESS, (id_t)tid, g_bo[i].saved); break; }
    pthread_mutex_unlock(&g_bo_mu);
}
void vka_prio_poll(void) {}
#endif
// ---------- As many compile threads as CPUs (EglantinePS5; DM_VK_CPU_GATE) ----------
// The background compile threads run at the lowest priority, 767, and the console's threads are SCHED_FIFO: among equals the one that runs goes on until it sleeps, and
// a compile does not sleep for seconds. An adventure game puts every thread but the game's own on CPUs 9, 11 and 12 (headless/performance.cpp, EDEN_PS5_ONE_CLUSTER),
// a dozen or so of these among them. In a stall of run 392c exactly three answered a signal, each inside the driver's compiler; six did not for 200 ms and more (five
// threads were counted in the sleep loop of a heap lock that read as free). A thread that has to stop in the middle of its work, for a lock or a system call, goes behind
// the others and gets no CPU for as long as their compiles last, with whatever it holds: a translation of 82 ms took 1.8 s, one of 23 ms 4.6 s, and what waits for
// such a thread waits as long.
// So a compile thread takes a turn before it takes its next job, holding nothing, and gives it back after: at most as many turns as the CPUs it may run on. The turns
// go in the order asked, those of work the next draws need first; the others (later: 1) leave one free, unless they have waited for a second. A turn given back is
// handed to the thread that waits: the one that gave it does not take it again before, though it still runs.
// A thread that waits here has no job, so nobody waits for it (a draw takes back or makes itself what is still queued, as before)
// ---------- While a draw waits for them, more CPUs for the compile threads, and only the draws' work (EglantinePS5, first-view; DM_VK_STALL_WIDE) ----------
// run 421a, 343 s: four vertex shaders' libraries of 68-73 ms each were compiled one after another on the replay thread, "not begun" by a worker though queued 73-186 ms
// before with two or three others before them (every cold run, at the same place). The gate has as many turns as CPUs (three: 9, 11, 12), two of them may be later work's (the optimizer,
// vk-specbig, the speculative thread), and the replay thread has the third CPU to itself while it compiles: a worker with the third turn has no CPU. Meanwhile every
// guest core idled for 283 of the 313 ms, and CPUs 8 and 10 had nothing to do all along: the game waits for the frame, so its CPUs are free when they are needed most.
// The frame path tells when it needs a translation or library that is not there (vka_stall_note). From then on, until DM_VK_STALL_MS (live, default 50) after the last such
// moment: work that no draw waits for gets no new turn; of its own CPUs a group's turns leave one to the replay thread; and as many turns more are given as there are other CPUs
// (DM_VK_STALL_CPUS, hex, live: these; default: eden_compile_borrow_cpus, all but the replay thread's and those of guest cores 0-3), whose threads run there for that one job
// and go back after it. They keep the lowest priority: a guest thread that wakes there takes its CPU at once. No thread is made for this, so no memory for one is needed.
// DM_VK_STALL_WIDE (live, default 1): 0 = as before; 2 = only the first part (no later work, no other CPUs)
static _Atomic uint64_t g_stall_t;        // the time of the last vka_stall_note
static _Atomic uint64_t g_stall_cpus;     // the replay thread's CPUs
static int g_cg_xrun, g_cg_xcap;          // (under g_cg_mu) turns out on other CPUs; how many of those there are (bit count of g_cg_xmask)
static uint64_t g_cg_xmask;
static _Atomic uint64_t g_stall_c[4];     // stretches; turns on other CPUs; the CPU ns of those; later turns held back (looks, not turns)
static _Thread_local int t_cg_x;          // this thread's turn is on other CPUs
unsigned long long eden_compile_borrow_cpus(void) __attribute__((weak));   // headless/performance.cpp
int eden_thread_cpu_set(unsigned long long cpus) __attribute__((weak));    // the calling thread on these: 0 done
int vka_stalled_within(int ms) {
    const uint64_t t = atomic_load_explicit(&g_stall_t, memory_order_relaxed);
    return t && now_ns() - t < (uint64_t)ms * 1000000ull;
}
int vka_stalled(void) {
    const uint64_t t = atomic_load_explicit(&g_stall_t, memory_order_relaxed);
    if (!t) return 0;
    const int ms = VKA_ENV("DM_VK_STALL_MS", 50);
    return ms > 0 && now_ns() - t < (uint64_t)ms * 1000000ull;
}
typedef struct cg_wait { struct cg_wait *next; uint64_t t; int later, granted; } cg_wait;   // granted: 1 on the group's CPUs, 2 on others
static struct { uint64_t mask; int cap, run, run_later, xrun; cg_wait *head; } g_cg[4];   // by the CPUs its threads may run on (under g_cg_mu); xrun: of run, the turns on other CPUs
static pthread_mutex_t g_cg_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_cg_cv = PTHREAD_COND_INITIALIZER;
static _Atomic uint64_t g_cg_c[2];   // waits, ns
// (EglantinePS5) For the frame second's line: the CPU time of the turns given back, those of work the next draws need and later ones; the turns out now.
// Is a slow stretch of a cold run the game's own, or do the compiles beside it take from it? An adventure game's village: 82-85 % cold and 85-92 % warm, at its load
static _Atomic uint64_t g_cg_cpu[2]; static _Atomic int g_cg_out[2];
static uint64_t cg_cpu_ns(void) { struct timespec ts; return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) ? 0 : (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static _Thread_local uint64_t t_cg_cpu;
static _Thread_local int t_cg, t_cg_later, t_cg_group;   // this thread has a turn (1), a later one; its group + 1 (-1: none)
unsigned long long eden_thread_cpu_mask(void) __attribute__((weak));   // headless/performance.cpp: the CPUs the calling thread may run on (0: not known)
static void cg_grant(int g) {   // (under g_cg_mu)
    // DM_VK_CPU_GATE_LATER (live, default 0: as described above): at most that many later turns at once, however long they waited (a test: fewer compiles beside the game)
    const int most = VKA_ENV("DM_VK_CPU_GATE_LATER", 0);
    int any = 0;
    const int stall = vka_stalled();
    if (stall) {   // (DM_VK_STALL_WIDE) the draws' work alone, in the order asked: on the group's CPUs but one, then on the others
        for (cg_wait **pp = &g_cg[g].head; *pp;) {
            cg_wait *const w = *pp;
            if (w->later) { atomic_fetch_add_explicit(&g_stall_c[3], 1, memory_order_relaxed); pp = &w->next; continue; }
            const int own = g_cg[g].run - g_cg[g].xrun < (g_cg[g].cap > 1 && g_cg_xcap ? g_cg[g].cap - 1 : g_cg[g].cap);
            if (!own && g_cg_xrun >= g_cg_xcap) break;
            *pp = w->next; w->granted = own ? 1 : 2; g_cg[g].run++; any = 1;
            if (!own) { g_cg[g].xrun++; g_cg_xrun++; }
        }
    } else while (g_cg[g].run - g_cg[g].xrun < g_cg[g].cap) {
        const uint64_t t = now_ns();
        cg_wait **at = NULL;
        for (cg_wait **pp = &g_cg[g].head; *pp; pp = &(*pp)->next) if (!(*pp)->later || (t - (*pp)->t > 1000000000ull && (most <= 0 || g_cg[g].run_later < most))) { at = pp; break; }
        if (!at && g_cg[g].head && g_cg[g].run_later < (most > 0 ? most : g_cg[g].cap > 1 ? g_cg[g].cap - 1 : 1)) at = &g_cg[g].head;   // (only later ones wait)
        if (!at) break;
        cg_wait *const w = *at; *at = w->next;
        w->granted = 1; g_cg[g].run++; g_cg[g].run_later += w->later; any = 1;
    }
    if (any) pthread_cond_broadcast(&g_cg_cv);
}
#include "vka_stall_guest.h"   // (EglantinePS5, DM_VK_STALL_GUEST)
void vka_stall_note(void) {
    const int on = VKA_ENV("DM_VK_STALL_WIDE", 1);
    if (on <= 0 || VKA_ENV("DM_VK_CPU_GATE", 1) <= 0) return;
    if (!atomic_load_explicit(&g_stall_cpus, memory_order_relaxed)) atomic_store_explicit(&g_stall_cpus, eden_thread_cpu_mask ? eden_thread_cpu_mask() : 0, memory_order_relaxed);
    const int was = vka_stalled();
    atomic_store_explicit(&g_stall_t, now_ns(), memory_order_relaxed);
    if (was) return;
    atomic_fetch_add_explicit(&g_stall_c[0], 1, memory_order_relaxed);
    const uint64_t guest = stall_guest_cpus(on);   // (asks the memory pool: before the lock)
    if (pthread_mutex_trylock(&g_cg_mu)) return;   // (a compile thread at the lowest priority may hold it: not waited for; the next turn asked for or given back sees it)
    const char *const forced = getenv("DM_VK_STALL_CPUS");
    const uint64_t own = atomic_load_explicit(&g_stall_cpus, memory_order_relaxed);
    g_cg_xmask = on == 2 || !own || !eden_thread_cpu_set ? 0 : (forced && *forced ? strtoull(forced, NULL, 16) : (eden_compile_borrow_cpus ? eden_compile_borrow_cpus() : 0) | guest) & ~own;
    g_cg_xcap = __builtin_popcountll(g_cg_xmask);
    static uint64_t told; static int ntold; if (told != (g_cg_xmask | 1ull << 63) && ntold++ < 16) { told = g_cg_xmask | 1ull << 63; VLOG("compile threads: while a draw waits for them they may also run on CPUs %#llx (the replay thread's: %#llx; DM_VK_STALL_WIDE)", (unsigned long long)g_cg_xmask, (unsigned long long)own); }
    for (int i = 0; i < 4; i++) if (g_cg[i].head) cg_grant(i);
    pthread_mutex_unlock(&g_cg_mu);
}
void vka_cpu_gate_in(int later) {
    if (t_cg || VKA_ENV("DM_VK_CPU_GATE", 1) <= 0 || t_cg_group < 0) return;
    pthread_mutex_lock(&g_cg_mu);
    if (!t_cg_group) {
        const uint64_t mask = eden_thread_cpu_mask ? eden_thread_cpu_mask() : 0;
        t_cg_group = -1;
        for (int i = 0; mask && i < 4; i++) if (!g_cg[i].mask || g_cg[i].mask == mask) {
            if (!g_cg[i].mask) { g_cg[i].mask = mask; g_cg[i].cap = __builtin_popcountll(mask); }
            t_cg_group = i + 1; break;
        }
        if (t_cg_group < 0) { pthread_mutex_unlock(&g_cg_mu); return; }
    }
    const int g = t_cg_group - 1;
    cg_wait w = {.t = now_ns(), .later = later != 0};
    cg_wait **pp = &g_cg[g].head; while (*pp) pp = &(*pp)->next;
    *pp = &w;
    cg_grant(g);
    if (!w.granted) {
        while (!w.granted && !vka_stopping() && !vka_leaving()) {   // (100 ms at a time: the stop wakes nobody here, and a later one's second passes)
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 100000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&g_cg_cv, &g_cg_mu, &ts);
            if (!w.granted) cg_grant(g);
        }
        if (!w.granted) for (pp = &g_cg[g].head; *pp; pp = &(*pp)->next) if (*pp == &w) { *pp = w.next; break; }
        atomic_fetch_add_explicit(&g_cg_c[0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_cg_c[1], now_ns() - w.t, memory_order_relaxed);
    }
    t_cg = w.granted != 0; t_cg_later = w.later; t_cg_x = w.granted == 2;
    const uint64_t xm = t_cg_x ? g_cg_xmask : 0;
    if (t_cg) { atomic_fetch_add_explicit(&g_cg_out[t_cg_later], 1, memory_order_relaxed); t_cg_cpu = cg_cpu_ns(); }
    pthread_mutex_unlock(&g_cg_mu);
    if (xm) (void)eden_thread_cpu_set(xm);   // (refused: the job runs on its own CPUs, one turn more than they are)
}
void vka_cpu_gate_out(void) {
    if (!t_cg) return;
    const int g = t_cg_group - 1;
    atomic_fetch_add_explicit(&g_cg_cpu[t_cg_later], cg_cpu_ns() - t_cg_cpu, memory_order_relaxed); atomic_fetch_sub_explicit(&g_cg_out[t_cg_later], 1, memory_order_relaxed);
    if (t_cg_x) {
        atomic_fetch_add_explicit(&g_stall_c[1], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_stall_c[2], cg_cpu_ns() - t_cg_cpu, memory_order_relaxed);
        (void)eden_thread_cpu_set(g_cg[g].mask);   // (the group's mask never changes)
    }
    pthread_mutex_lock(&g_cg_mu);
    if (t_cg_x) { g_cg[g].xrun--; g_cg_xrun--; t_cg_x = 0; }
    g_cg[g].run--; g_cg[g].run_later -= t_cg_later; t_cg = 0;
    cg_grant(g);
    pthread_mutex_unlock(&g_cg_mu);
}
static _Atomic uint64_t g_wait_c[VKA_W_N][4];   // count, ns, raised (set on the thread), left to the thread's poll
void vka_wait_note(int kind, uint64_t ns, int tok) {
    if (kind < 0 || kind >= VKA_W_N) return;
    atomic_fetch_add_explicit(&g_wait_c[kind][0], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_wait_c[kind][1], ns, memory_order_relaxed);
    if (tok == 1 || tok == 2) atomic_fetch_add_explicit(&g_wait_c[kind][1 + tok], 1, memory_order_relaxed);
}
void vka_wait_line(char *out, size_t n) {
    static uint64_t prev[VKA_W_N][4];
    uint64_t d[VKA_W_N][4], any = 0;
    for (int k = 0; k < VKA_W_N; k++) for (int i = 0; i < 4; i++) { const uint64_t c = atomic_load_explicit(&g_wait_c[k][i], memory_order_relaxed); d[k][i] = c - prev[k][i]; prev[k][i] = c; any |= d[k][i]; }
    static uint64_t pst[4]; uint64_t st[4];
    for (int i = 0; i < 4; i++) { const uint64_t c = atomic_load_explicit(&g_stall_c[i], memory_order_relaxed); st[i] = c - pst[i]; pst[i] = c; any |= st[i]; }
    static uint64_t pcg[2]; uint64_t cg[2];
    for (int i = 0; i < 2; i++) { const uint64_t c = atomic_load_explicit(&g_cg_c[i], memory_order_relaxed); cg[i] = c - pcg[i]; pcg[i] = c; any |= cg[i]; }
    if (!n) return;
    out[0] = 0;
    if (!any) return;
    static const char *const name[VKA_W_N] = {"shader-ahead translations", "stage libraries", "pipelines", "library helpers"};
    size_t o = (size_t)snprintf(out, n, "waits for other threads' work (DM_VK_BOOST: the waited-for thread raised meanwhile; set on it / left to it):");
    for (int k = 0; k < VKA_W_N && o < n; k++)
        o += (size_t)snprintf(out + o, n - o, "%s %s %llu (%.1f ms; raised %llu / %llu)", k ? "," : "", name[k], (unsigned long long)d[k][0], d[k][1] / 1e6,
                              (unsigned long long)d[k][2], (unsigned long long)d[k][3]);
    if (o < n) snprintf(out + o, n - o, "; compile threads that waited for a CPU's turn before their next job (DM_VK_CPU_GATE) %llu (%.1f ms)", (unsigned long long)cg[0], cg[1] / 1e6);
    o = strlen(out);
    if (o < n) snprintf(out + o, n - o, "; while draws waited (DM_VK_STALL_WIDE; %llu stretches) %llu turns on other CPUs (%.1f ms of CPU)", (unsigned long long)st[0], (unsigned long long)st[1], st[2] / 1e6);
}
#include "vka_calm.h"   // (EglantinePS5, DM_VK_SPEC_CS_THREADS)
double vka_fs_period;   // (EglantinePS5, DM_VK_FRAME_SECOND: the present's period in s, set by the replay worker before each vka_hitch_present: vka_worker.c)
void vka_hitch_present(uint64_t ticket, uint64_t frame_ns, uint64_t busy_ns, uint64_t idle_ns, uint64_t game_gap_ns) {
    static int was_on, lines; static uint64_t p_ns[VKA_H_N], p_n[VKA_H_N], p_b[VKA_H_N], p_attr, p_pso_ns, p_pso_n, p_pw, p_rec[2]; static unsigned p_made, p_kept; static unsigned long long p_wf[6];
    calm_present(frame_ns, idle_ns, vka_fs_period); vka_rp_other_ns = busy_ns > vka_tex_la_ns ? busy_ns - vka_tex_la_ns : 0; vka_tex_la_ns = 0;   // (DM_VK_TEX_POOL_AHEAD: vka_tex.c pool_ahead, this thread)
    if (!atomic_load_explicit(&g_stall_cpus, memory_order_relaxed)) atomic_store_explicit(&g_stall_cpus, eden_thread_cpu_mask ? eden_thread_cpu_mask() : 0, memory_order_relaxed);   // (this thread's: the watchdog may tell of a stall first)
    { static pthread_once_t so = PTHREAD_ONCE_INIT; pthread_once(&so, stall_start); atomic_store_explicit(&g_stall_last, now_ns(), memory_order_relaxed); }   // (the stall watchdog's heartbeat)
    const int ms = VKA_ENV("DM_VK_HITCH_MS", 100);
    if (ms <= 0) { if (was_on) { atomic_store(&vka_hitch_on, 0); atomic_store(&g_win_last, 0); was_on = 0; } return; }
    const int first = !was_on;   // (just turned on: no step was counted in this frame, its line would say nothing)
    if (first) { atomic_store(&vka_hitch_on, 1); was_on = 1; }
    static uint64_t p_cpu; const uint64_t cpu_now = rp_cpu_ns(), cpu = p_cpu && cpu_now > p_cpu ? cpu_now - p_cpu : 0; p_cpu = cpu_now;   // (EglantinePS5: the replay thread's CPU time in the frame)
    int other_done = 0, blk_taken = 0;
    uint64_t c_ns[VKA_H_N], c_n[VKA_H_N], c_b[VKA_H_N], c_max[VKA_H_N];
    for (int k = 0; k < VKA_H_N; k++) {
        vka_hitch_ctr *c = &vka_hitch_c[k];
        c_ns[k] = atomic_load_explicit(&c->ns, memory_order_relaxed); c_n[k] = atomic_load_explicit(&c->n, memory_order_relaxed);
        c_b[k] = atomic_load_explicit(&c->bytes, memory_order_relaxed); c_max[k] = atomic_exchange_explicit(&c->max, 0, memory_order_relaxed);
    }
    const uint64_t attr = atomic_load_explicit(&vka_hitch_rp_attr, memory_order_relaxed), win = atomic_exchange_explicit(&g_win_max, 0, memory_order_relaxed);
    uint64_t pso_ns = 0, pso_n = 0, pw = 0, rec[3] = {0, 0, 0}; unsigned made = 0, kept = 0;
    mtl_create_ns(NULL, &pso_ns); mtl_create_stats(NULL, &pso_n); vka_pso_waits(NULL, &pw); vka_rc_counts(&made, &kept);
    if (eden_memory_recover_times) eden_memory_recover_times(rec);
    unsigned long long wf[6] = {0}; if (eden_window64_faults) eden_window64_faults(wf);
    unsigned long long ai_ns = 0, ai_n = 0, ai_max = 0; const char* ai_waker = "";
    if (eden_guest_all_idle_take) eden_guest_all_idle_take(&ai_ns, &ai_n, &ai_max, &ai_waker);   // (each present: the frame's own)
    const vka_hitch_jit jit = vka_hitch_jit_take();   // (each present too)
    const int hitch_max = VKA_ENV("DM_VK_HITCH_MAX", 64);   // (EglantinePS5: how many hitch lines a run, default 64)
    const int wf_line = !first && frame_ns > (uint64_t)ms * 1000000ull && lines < hitch_max && wf[2] - p_wf[2] >= 64;
    static char wf_sites[900]; wf_sites[0] = 0; if (eden_window64_sites) eden_window64_sites(wf_sites, sizeof wf_sites, wf_line ? 14 : 0, 1);
    // (EglantinePS5: the frame's new textures by step, vka_tex.c; read at every present, so the line is the frame's own)
    static char nt_line[7680]; void vka_tex_burst_line(char *, size_t, int);   // (EglantinePS5: 6144, was 4096: ~2,650 characters in run 390m, ~1,300 more with DM_VK_UPLOAD_DEFER's part and the unpack-ahead counts)
    vka_tex_burst_line(nt_line, sizeof nt_line, !first && frame_ns > (uint64_t)ms * 1000000ull && lines < hitch_max);
    const char *const gap = vka_hitch_gap_take(!first && frame_ns > (uint64_t)ms * 1000000ull && lines < hitch_max);   // (each present too)
    if (!first && frame_ns > (uint64_t)ms * 1000000ull && lines < hitch_max) {
        lines++;
        uint64_t d[VKA_H_N], dn[VKA_H_N];
        for (int k = 0; k < VKA_H_N; k++) { d[k] = c_ns[k] - p_ns[k]; dn[k] = c_n[k] - p_n[k]; }
        const uint64_t dpso = pso_ns - p_pso_ns, outer = (attr - p_attr) + dpso, other = busy_ns > outer ? busy_ns - outer : 0;
        VLOG("hitch: frame %llu took %.1f ms (game presents %.1f ms apart, window %.1f ms): translate %.1f ms (%u shaders, %u translated now), pipelines %.1f ms (%llu, prewarm waits %.1f ms), "
             "images %.1f ms (%llu new; new-texture path %.1f ms, %llu), memory alloc %.1f ms (%llu, max %.1f), recover %.1f ms (%llu, max %.1f), uploads %.1f ms (%.1f MiB, %llu; batch waits %.1f ms; scratch blocks %.1f ms, %llu, %.0f MiB), "
             "evict %.1f ms, quiesce %.1f ms, slot wait %.1f ms, encoder wait %.1f ms, replay busy %.1f ms (idle %.1f), other %.1f ms%s",
             (unsigned long long)ticket, frame_ns / 1e6, game_gap_ns / 1e6, win / 1e6, d[VKA_H_TRANSLATE] / 1e6, made - p_made, (made - kept) - (p_made - p_kept),
             dpso / 1e6, (unsigned long long)(pso_n - p_pso_n), (pw - p_pw) / 1e6,
             d[VKA_H_IMAGE] / 1e6, (unsigned long long)dn[VKA_H_IMAGE], d[VKA_H_TEXNEW] / 1e6, (unsigned long long)dn[VKA_H_TEXNEW],
             d[VKA_H_IMGMEM] / 1e6, (unsigned long long)dn[VKA_H_IMGMEM], c_max[VKA_H_IMGMEM] / 1e6,
             (rec[1] - p_rec[1]) / 1e6, (unsigned long long)(rec[0] - p_rec[0]), rec[2] / 1e6,
             d[VKA_H_UPLOAD] / 1e6, (c_b[VKA_H_UPLOAD] - p_b[VKA_H_UPLOAD]) / 1048576.0, (unsigned long long)dn[VKA_H_UPLOAD], d[VKA_H_UPWAIT] / 1e6,
             d[VKA_H_SCRATCH] / 1e6, (unsigned long long)dn[VKA_H_SCRATCH], (c_b[VKA_H_SCRATCH] - p_b[VKA_H_SCRATCH]) / 1048576.0,
             d[VKA_H_EVICT] / 1e6, d[VKA_H_QUIESCE] / 1e6, d[VKA_H_SLOT] / 1e6, d[VKA_H_ENC] / 1e6, busy_ns / 1e6, idle_ns / 1e6, other / 1e6,
             lines == hitch_max ? " (the last hitch line of this run)" : "");
        other_lines(other, busy_ns, cpu, 1); other_done = 1;   // (EglantinePS5: "other" by part, when over DM_VK_OTHER_MS)
        // (EglantinePS5: memory pressure, when the frame had any: tight per vka_mem_tight now; scratch misses that waited for a busy block (DM_VK_SCRATCH_WAIT_MS); image binds
        // the driver refused that were tried again after a recovery (DM_VK_IMEM_BIND_RECOVER); images let go of by the budget's tight mark (DM_VK_BUDGET_TIGHT_IDLE))
        if (dn[VKA_H_SCRWAIT] || dn[VKA_H_BINDREC] || dn[VKA_H_TIGHTEV] || rec[0] != p_rec[0])
            VLOG("hitch:   memory: tight %s; scratch waits %.1f ms (%llu, max %.1f; %.0f MiB served); image binds recovered %.1f ms (%llu, max %.1f; %.1f MiB bound); tight-mark evictions %.1f MiB (%llu looks)",
                 vka_mem_tight() ? "yes" : "no", d[VKA_H_SCRWAIT] / 1e6, (unsigned long long)dn[VKA_H_SCRWAIT], c_max[VKA_H_SCRWAIT] / 1e6, (c_b[VKA_H_SCRWAIT] - p_b[VKA_H_SCRWAIT]) / 1048576.0,
                 d[VKA_H_BINDREC] / 1e6, (unsigned long long)dn[VKA_H_BINDREC], c_max[VKA_H_BINDREC] / 1e6, (c_b[VKA_H_BINDREC] - p_b[VKA_H_BINDREC]) / 1048576.0,
                 (c_b[VKA_H_TIGHTEV] - p_b[VKA_H_TIGHTEV]) / 1048576.0, (unsigned long long)dn[VKA_H_TIGHTEV]);
        if (nt_line[0]) VLOG("hitch:   %s", nt_line);   // (EglantinePS5: the new-texture path by step, vka_tex.c vka_tex_burst_line)
        {   // (EglantinePS5: the frame's longest slot wait, what held its fence (vka_exec.c slot_wait); the other threads sampled during the frame (vka_dev.c vka_block_take))
            char sl[1400]; void vka_slot_cause_take(char *, size_t); vka_slot_cause_take(sl, sizeof sl); if (sl[0]) VLOG("hitch:   slot wait: %s", sl);
            char bl[1400]; vka_block_take(bl, sizeof bl); if (bl[0]) VLOG("hitch:   %s", bl); blk_taken = 1;
        }
        { char al[1024]; vka_tex_adef_line(al, sizeof al); if (al[0]) VLOG("hitch:   %s", al); }   // (EglantinePS5, DM_VK_ASTC_ASYNC: vka_tex.c)
        { char gl[512]; vka_tex_gd_line(gl, sizeof gl); if (gl[0]) VLOG("hitch:   %s", gl); }   // (EglantinePS5, DM_VK_GUEST_READ_DIRECT: vka_tex.c)
        { char sl[1200]; vka_sa_line(sl, sizeof sl); if (sl[0]) VLOG("hitch:   %s", sl); vka_sa_line2(sl, sizeof sl); if (sl[0]) VLOG("hitch:   %s", sl); vka_sa_line3(sl, sizeof sl); if (sl[0]) VLOG("hitch:   %s", sl); }   // (EglantinePS5, DM_VK_SHADER_AHEAD: nvn_recompile_ahead.inc; counts since the last hitch line)
        { char pl[1600]; vka_pso_hitch_line(pl, sizeof pl); if (pl[0]) VLOG("hitch:   %s", pl); }   // (EglantinePS5: libraries ahead / made / compiled on the frame path, cache-only tries, DM_VK_PSO_PROBE_BG handoffs; since the last hitch line)
        { void vka_rc_geom_line(char *out, size_t n); char l[900]; vka_rc_geom_line(l, sizeof l); if (l[0]) VLOG("hitch:   %s", l); }   // (EglantinePS5, DM_VK_GEOM_AHEAD)
        { void vka_rc_ahead_line(char *out, size_t n); char l[1200]; vka_rc_ahead_line(l, sizeof l); if (l[0]) VLOG("hitch:   %s", l); }   // (EglantinePS5: compute pipelines made ahead, used and wasted: nvn_recompile.c)
        { char wl[840]; vka_wait_line(wl, sizeof wl); if (wl[0]) VLOG("hitch:   %s", wl); }   // (EglantinePS5: the waits for other threads' work by kind, DM_VK_BOOST)
        if (eden_swap_read_counts) {   // (EglantinePS5) a fault above whose slot was in the swap store: what its reads took, and whether a write of the store held them
            static unsigned long long p_sr[6]; unsigned long long sr[6] = {0}; eden_swap_read_counts(sr);
            if (sr[0] != p_sr[0])
                VLOG("hitch:   swap store reads since the last hitch line: %llu (%.1f ms); of 50 ms or more: %llu with a write under way in the same file, %llu in another file of the store, %llu with none (EDEN_SWAP_PARTS: %llu files)",
                     sr[0] - p_sr[0], (sr[1] - p_sr[1]) / 1e6, sr[2] - p_sr[2], sr[3] - p_sr[3], sr[4] - p_sr[4], sr[5]);
            memcpy(p_sr, sr, sizeof p_sr);
        }
        // (EglantinePS5) also for a frame where only the JIT faulted: the game-side frames (game presents late, the replay
        // idle) had their JIT's faults left out whenever host code had none
        if (wf[0] != p_wf[0] || wf[2] != p_wf[2] || wf[4] != p_wf[4])
            VLOG("hitch:   guest-memory faults: this thread %llu (%.1f ms in the handler), host code in all %llu (%.1f ms), the JIT %llu (%.1f ms)",
                 wf[4] - p_wf[4], (wf[5] - p_wf[5]) / 1e6, wf[2] - p_wf[2], (wf[3] - p_wf[3]) / 1e6, wf[0] - p_wf[0], (wf[1] - p_wf[1]) / 1e6);
        if (wf_sites[0]) VLOG("hitch:   fault %s", wf_sites);
        vka_hitch_jit_line(&jit);
        if (gap[0]) VLOG("hitch:   the game meanwhile: %s", gap);
        if (ai_n)
            VLOG("hitch:   every guest core idle %.1f ms (%llu times; the longest %.1f ms, ended by %s)", ai_ns / 1e6, ai_n, ai_max / 1e6,
                 ai_waker[0] ? ai_waker : "a core waking by itself");
    }
    {   // EglantinePS5 (DM_VK_FRAME_SECOND, live, default 1: a line for each second with 3 or more late game presents, at most 400 a run; 2: every second; 0: none).
        // An adventure game's forest village ran 88-93 % for tens of seconds (runs 91/92, 293-330 s) with the GPU 61 % busy, the replay idle 10.9 ms a frame and no
        // sync, acquire or vblank wait by the game ("late presents 291 of 300, 0 of them with a sync wait"), so the frames were lost on the guest's side, and the
        // logs could not tell whether its cores were busy (the emulated CPU too slow) or all waiting for something (a timer, a service). Each late present (the
        // game's presents over 1.05 periods apart) is put in one of: all guest cores idle under 1 ms in the gap (the guest busy: CPU-bound), 1 ms or more (the guest
        // waited; its idle time given), and counted when the replay was busy over a period for it too; with the JIT's guest-memory faults of the second
        static uint64_t fs_t0, fs_n, fs_late, fs_lost, fs_busy, fs_idle, fs_idle_ns, fs_late_idle_ns, fs_rp_over, fs_gap_max, fs_jit, fs_jit_ns, fs_ai_all; static int fs_lines, fs_kinds;
        const uint64_t tnow = now_ns(), per = vka_fs_period > 0.001 && vka_fs_period < 1.0 ? (uint64_t)(vka_fs_period * 1e9) : 16666667ull;   // (the present's period: 30 Hz scenes are not late)
        if (!fs_t0) fs_t0 = tnow;
        if (!first) {
            fs_n++; fs_ai_all += ai_ns;
            fs_jit += wf[0] - p_wf[0]; fs_jit_ns += wf[1] - p_wf[1];
            if (game_gap_ns > fs_gap_max) fs_gap_max = game_gap_ns;
            if (busy_ns > per) fs_rp_over++;
            if (game_gap_ns > per + per / 20) {
                fs_late++; fs_lost += game_gap_ns - per;
                if (ai_ns >= 1000000ull) { fs_idle++; fs_late_idle_ns += ai_ns; } else fs_busy++;
                fs_idle_ns += ai_ns;
            }
        }
        if (tnow - fs_t0 >= 1000000000ull) {
            const int mode = VKA_ENV("DM_VK_FRAME_SECOND", 1);
            static uint64_t pcg[2]; const uint64_t cgc[2] = {atomic_load_explicit(&g_cg_cpu[0], memory_order_relaxed), atomic_load_explicit(&g_cg_cpu[1], memory_order_relaxed)};
            if (mode > 0 && fs_n && (mode >= 2 || fs_late >= 3) && fs_lines < 400) {
                fs_lines++;
                VLOG("frame second (DM_VK_FRAME_SECOND): %llu presents, %llu of them late (the game's presents over 1.05 periods of %.1f ms apart; %.1f ms lost, the longest gap %.1f ms): "
                     "%llu with every guest core busy (all idle under 1 ms in the gap: the guest's own time), %llu with them all idle 1 ms or more (%.1f ms a late frame: "
                     "the game waited for a timer, a service or the renderer); guest cores all idle %.2f ms a frame in all; the replay busy over a period %llu frames; "
                     "the JIT's guest-memory faults %llu (%.1f ms); compile threads' turns that ended (DM_VK_CPU_GATE): %.0f ms of CPU for the next draws, %.0f ms later work; %d and %d out now%s",
                     (unsigned long long)fs_n, (unsigned long long)fs_late, per / 1e6, fs_lost / 1e6, fs_gap_max / 1e6, (unsigned long long)fs_busy, (unsigned long long)fs_idle,
                     fs_idle ? fs_late_idle_ns / 1e6 / (double)fs_idle : 0.0, fs_ai_all / 1e6 / (double)fs_n, (unsigned long long)fs_rp_over,
                     (unsigned long long)fs_jit, fs_jit_ns / 1e6, (cgc[0] - pcg[0]) / 1e6, (cgc[1] - pcg[1]) / 1e6, atomic_load_explicit(&g_cg_out[0], memory_order_relaxed),
                     atomic_load_explicit(&g_cg_out[1], memory_order_relaxed), fs_lines == 400 ? " (the last such line of this run)" : "");
                fs_kinds = 1;
            }
            {   // (what those faults were for, in a second with 1,000 or more of them; the counts move on in every second)
                static unsigned long long pk[12], pu[6]; unsigned long long k[12] = {0}, u[6] = {0}, d[12], e[6];
                if (eden_window64_kinds) eden_window64_kinds(k);
                if (eden_guest_unit_counts) eden_guest_unit_counts(u);
                for (int i = 0; i < 12; i++) { d[i] = k[i] - pk[i]; pk[i] = k[i]; }
                for (int i = 0; i < 6; i++) { e[i] = u[i] - pu[i]; pu[i] = u[i]; }
                if (fs_kinds && fs_jit >= 1000)
                    VLOG("frame second, the JIT's guest-memory faults by kind (count, ms in the handler): memory given back or packed wanted again %llu (%.1f); shown before and voided since "
                         "%llu (%.1f); first touch since the game mapped it %llu (%.1f); a write where it was shown read-only %llu (%.1f); 2 MiB at once %llu (%.1f); left to the slow path %llu (%.1f) | "
                         "units of 64 KiB back in memory %llu (beside the one asked for, EDEN_CRAM_BACK_RUN: %llu; voiding their 2 MiB in the window, EDEN_CRAM_PIN_QUIET: %llu); window regions voided by the "
                         "memory service %llu; pinned slots looked at to free units %llu (nothing freed: %llu)",
                         d[0], d[1] / 1e6, d[6], d[7] / 1e6, d[4], d[5] / 1e6, d[8], d[9] / 1e6, d[2], d[3] / 1e6, d[10], d[11] / 1e6, e[0], e[2], e[1], e[5], e[3], e[4]);
                static unsigned long long pt[8], pg[4]; unsigned long long t[8] = {0}, g[4] = {0};
                if (eden_window64_times) eden_window64_times(t);
                if (eden_guest_pin_counts) eden_guest_pin_counts(g);
                for (int i = 0; i < 8; i++) { const unsigned long long was = pt[i]; pt[i] = t[i]; t[i] -= was; }
                for (int i = 0; i < 4; i++) { const unsigned long long was = pg[i]; pg[i] = g[i]; g[i] -= was; }
                if (fs_kinds && fs_jit >= 1000)
                    VLOG("frame second, where the window's faults spent it: %.1f us a JIT fault; every thread: waiting for the window's lock %.1f ms (%llu faults waited; EDEN_FASTMEM64_SPIN_US), "
                         "giving memory back %.1f ms (%llu times, %llu outside that lock: EDEN_FASTMEM64_PROMOTE_OUT); the guest cores' mapping calls %.1f ms (%llu); pieces shown again beside "
                         "the one asked for %llu (EDEN_FASTMEM64_AGAIN_RUN) | pinned slots: units given up %llu, back within 30 s %llu (EDEN_CRAM_PIN_HOLD), slots left alone as nothing packs %llu, "
                         "parts of window regions voided %llu (EDEN_CRAM_PIN_PARTS)",
                         fs_jit_ns / 1e3 / (double)fs_jit, t[0] / 1e6, t[1], t[2] / 1e6, t[3], t[4], t[6] / 1e6, t[7], t[5], g[0], g[1], g[2], g[3]);
                fs_kinds = 0;
            }
            pcg[0] = cgc[0]; pcg[1] = cgc[1];
            fs_t0 = tnow; fs_n = fs_late = fs_lost = fs_busy = fs_idle = fs_idle_ns = fs_late_idle_ns = fs_rp_over = fs_gap_max = fs_jit = fs_jit_ns = fs_ai_all = 0;
        }
    }
    if (!other_done) other_lines(0, 0, 0, 0);   // (the parts' counts are the frame's: cleared)
    if (!blk_taken) { void vka_slot_cause_take(char *, size_t); char z[1]; vka_slot_cause_take(z, sizeof z); vka_block_take(NULL, 0); }   // (EglantinePS5: the frame's own)
    for (int k = 0; k < VKA_H_N; k++) { p_ns[k] = c_ns[k]; p_n[k] = c_n[k]; p_b[k] = c_b[k]; }
    p_attr = attr; p_pso_ns = pso_ns; p_pso_n = pso_n; p_pw = pw; p_rec[0] = rec[0]; p_rec[1] = rec[1]; p_made = made; p_kept = kept;
    memcpy(p_wf, wf, sizeof p_wf);
}
#endif
