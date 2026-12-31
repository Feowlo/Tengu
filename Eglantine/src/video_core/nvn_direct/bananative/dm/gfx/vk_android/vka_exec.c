// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// The command replay: hle_nvn.c records the game's NVN commands into the game's own command memory (nvn_obj.h records); a submission replays its handles here into one
// Vulkan command buffer (mtl_sub_begin → mtl_exec per handle → mtl_sub_commit), as nvn_mtl.m does into Metal. This milestone covers what a first frame needs: render targets,
// colour / depth-stencil / texture clears, buffer and texture copies, inline updates and fills, barriers, events, counters and fences. Draws and dispatches log once and are skipped
// until the shader side lands. Every transfer op is followed by a full memory barrier: correct, not fast
#if defined(__ANDROID__)
#include <sched.h>
#include <errno.h>
#include "vka.h"
#include "nvn_direct_front.h"
#include "../nvn/nvn_mtl.h"
#include "../nvn/nvn_timestamp.h"
#include "vka_present_rot.h"
#include "vka_exec_laps.h"
#include "vka_pw_cbs.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdio.h>

typedef struct { uint64_t serial; p_set_rt rt; int has_rt; p_scissor sc; int has_sc; int64_t copy_stride, copy_img_stride; int rc_skip, compute_skip, copy_skip; uint64_t samples; vka_dstate d; } qstate;   // what a queue keeps between submissions (d: the draw state, vka_draw.c)
static qstate S;
enum { NQS = 8 }; static qstate g_qs[NQS]; static int g_nqs;
enum { NSLOT = 8 };
enum { NCHUNK = 96 };   // (parts: every queue event signal and wait ends one when the NVN queues are Vulkan queues)
static struct { VkCommandBuffer cb; uint64_t fence; VkCommandBuffer x[NCHUNK]; } g_slot[NSLOT];   // x: the command buffers a submission goes on in once it hands its first part to the queue (chunk)
static unsigned g_slot_i;
static int g_chunk_draws = -1, g_nx; static uint64_t g_chunk_d0;   // chunk(): draws a part, parts this submission, draws at its part's start
static uint64_t g_chunk_t0, g_chunk_ops, g_n_early; static int g_early_n;   // vka_chunk_early.h
static VkCommandPool g_pool;
static VkCommandBuffer g_cb;   // the submission being recorded (NULL without a device)
VkCommandBuffer vka_rp_cb(void) { return g_cb; }
typedef struct { int kind; uint32_t mode, v, type; uint64_t addr; } pop;   // kind 1 event, 2 counter report, 3 frame span
static pop *g_post; static int g_npost, g_postcap;
static uint64_t g_frame, g_stat_ops, g_stat_draws, g_stat_skipped; uint64_t nvn_direct_draw_count(void) { return g_stat_draws; }   // (nvn_direct.h)
static int g_origin_ll = 1, g_queue_origin_ll = 1, g_depth_zero;
_Atomic int vka_synclog_n;   // DM_VK_SYNCLOG: lines left (mtl_wait)
#define g_synclog vka_synclog_n
static double ms_now(void) { return (now_ns() % 1000000000000ull) / 1e6; }
#define RC_PEND 64
static uint64_t g_rc_ts[RC_PEND]; static int g_nrc_ts;   // timestamp reports replayed in this submission (their counter field reads 0 once written)
static void dl_period(void);   // (EglantinePS5: DM_VK_DRAW_LOST)
static void rc_late_flush(void); static void rc_period(void); static void rc_seq_flush(uint64_t fence);   // (EglantinePS5: DM_VK_RC_STATS / DM_VK_RC_SEQ, with the render conditions below)
int vka_origin_ll(void) { return __atomic_load_n(&g_origin_ll, __ATOMIC_RELAXED); }
int vka_queue_origin_ll(void) { return g_queue_origin_ll; }
int vka_depth_zero(void) { return g_depth_zero; }
void mtl_set_origin_lower_left(int on) { if (__atomic_exchange_n(&g_origin_ll, on != 0, __ATOMIC_RELAXED) != (on != 0)) VLOG("window origin: %s", on ? "lower left (the present flips the picture)" : "upper left"); }
void vka_rp_set_queue_origin(int on) { g_queue_origin_ll = on != 0; }
void mtl_set_depth_zero(int on) { g_depth_zero = on != 0; }
// Replay statistics every 300 frames (DM_VK_STATS=0: none): what a frame costs the GPU in passes and barriers (each pass loads and stores its attachments on a tiler), and the
// CPU per draw (recording: mtl_sub_begin to vkEndCommandBuffer)
extern uint64_t vka_n_rp, vka_n_bar, vka_n_bar_skip; static uint64_t g_n_ub, g_n_sub, g_rec_ns, g_n_pclear, g_n_chunks;
static _Atomic uint64_t g_fstart[64], g_fstart_f[64];   // when the replay began recording each frame's first submission (its number mod 64): the adaptive floor's spans
static uint64_t g_job_frame; static int g_job_frame_set;   // the frame of the submission the worker replays (vka_exec_sub_frame)
static void early_stats(int say, uint64_t f, double n);
static uint64_t g_n_gbar;   // the game's barriers (OP_BARRIER)
void vka_exec_sub_frame(uint64_t f) { g_job_frame = f; g_job_frame_set = 1; }
uint64_t vka_job_frame(void) { return g_job_frame_set ? g_job_frame : g_frame; }   // (EglantinePS5, DM_VK_TEX_ASYNC: the frame the replay records for; the game's own may be one ahead)
uint64_t vka_frame_start_ns(uint64_t f) { unsigned k = f % 64; return atomic_load(&g_fstart_f[k]) == f ? atomic_load(&g_fstart[k]) : 0; }   // now_ns; 0 = not known (vka_perf.c)
void mtl_set_frame(uint64_t f) {
    g_frame = f; vka_ctl_frame(f);
    { if (atomic_load_explicit(&vka_synclog_n, memory_order_relaxed) > 0) VLOG("sync frame %llu begins at %.2f ms", (unsigned long long)f, (now_ns() % 1000000000000ull) / 1e6); }
    static uint64_t f0, d0, rp0, b0, bs0, ub0, s0, r0, o0, pc0, ch0;
    int on = VKA_ENV("DM_VK_STATS", 1) != 0;
    if (on && f - f0 >= 300) {
        double n = (double)(f - f0);
        if (f0) VLOG("replay up to frame %llu: per frame %.0f draws, %.0f render passes, %.0f clears / copies (%.0f in a pass), %.0f full barriers (%.0f more left out), %.0f inline uniform updates, %.1f submissions (%.1f parts); recording %.2f ms a frame (%.2f us a draw)",
                     (unsigned long long)f, (g_stat_draws - d0) / n, (vka_n_rp - rp0) / n, (g_stat_ops - o0) / n, (g_n_pclear - pc0) / n, (vka_n_bar - b0) / n, (vka_n_bar_skip - bs0) / n, (g_n_ub - ub0) / n, (g_n_sub - s0) / n, (g_n_sub - s0 + g_n_chunks - ch0) / n, (g_rec_ns - r0) / n / 1e6,
                     g_stat_draws > d0 ? (g_rec_ns - r0) / 1e3 / (double)(g_stat_draws - d0) : 0.0);
        early_stats(f0 != 0, f, n);   // (DM_VK_CHUNK_US)
        vka_cs_stats(f0 != 0, f, n, g_n_gbar);   // (DM_VK_CS_OVERLAP)
        { char pb[1152]; void vka_draw_prof(char *b, size_t n, double draws); vka_draw_prof(pb, sizeof pb, (double)(g_stat_draws - d0)); if (pb[0]) VLOG("draw path per draw (us): %s", pb);
          vka_enc_stats(pb, sizeof pb, n); if (pb[0]) VLOG("%s", pb);
          vka_floor_stats(pb, sizeof pb); if (pb[0]) VLOG("%s", pb);
          vka_rp_bar_stats(pb, sizeof pb, n); if (pb[0]) VLOG("%s", pb);
          { void vka_drv_memo_stats(char *b, size_t n); vka_drv_memo_stats(pb, sizeof pb); if (pb[0]) VLOG("%s", pb); } }
        f0 = f; d0 = g_stat_draws; rp0 = vka_n_rp; b0 = vka_n_bar; bs0 = vka_n_bar_skip; ub0 = g_n_ub; s0 = g_n_sub; r0 = g_rec_ns; o0 = g_stat_ops; pc0 = g_n_pclear; ch0 = g_n_chunks;
    }
}
uint64_t vka_frame(void) { return g_frame; }
void vka_exec_counts(uint64_t *ops, uint64_t *subs, uint64_t *rec_ns) { *ops = g_stat_ops; *subs = g_n_sub; *rec_ns = g_rec_ns; }
void mtl_prepare(void) { vka_init(); }
void mtl_sub_index(const uint64_t *h, int n) { (void)h; (void)n; }
void mtl_exec_rest(const uint64_t *handles, int n) { (void)handles; (void)n; }

void vka_rp_queue_activate(uint64_t serial) {
    if (S.serial == serial) return;
    int i = 0; while (i < g_nqs && g_qs[i].serial != S.serial) i++;
    if (S.serial) { if (i == g_nqs && g_nqs < NQS) g_nqs++; if (i < NQS) g_qs[i] = S; }
    for (i = 0; i < g_nqs; i++) if (g_qs[i].serial == serial) { S = g_qs[i]; return; }
    memset(&S, 0, sizeof S); S.serial = serial;
}
static void queue_drop(uint64_t serial); static void ord_forget(uint64_t serial);
void vka_rp_queue_forget(uint64_t serial) {
    for (int i = 0; i < g_nqs; i++) if (g_qs[i].serial == serial) { g_qs[i] = g_qs[--g_nqs]; break; }
    if (S.serial == serial) memset(&S, 0, sizeof S);
    ord_forget(serial);   // (EglantinePS5, DM_VK_EVENT_ORDER)
    queue_drop(serial);   // (its Vulkan queue goes to the next NVN queue made: work of it still there runs first, in queue order)
}

static void post(pop o) {
    if (g_npost == g_postcap) { g_postcap = g_postcap ? g_postcap * 2 : 64; g_post = realloc(g_post, (size_t)g_postcap * sizeof *g_post); }
    g_post[g_npost++] = o;
}
uint64_t guest_ns(void);
// Counter timestamps by segment (profile gpu_timestamps segment; DM_NVN_GPU_TS=segment / submission overrides it), as nvn_mtl.m's: a timestamp report also writes a GPU
// timestamp where it is recorded (TOP_OF_PIPE for TIMESTAMP_TOP, else BOTTOM_OF_PIPE), and once the submission is done each report gets the completion time less the GPU time
// from it to the submission's last report, so two reports of one submission bracket the GPU work between them (a game's dynamic resolution and frame pacing read that).
// Without it every report of a submission reads the same time (the completion)
// Lichii: DM_NVN_GPU_TS=gpu: each report reads its own GPU timestamp, on the guest clock: the device's ticks in ns plus an offset calibrated
// against CLOCK_MONOTONIC (VK_KHR/EXT_calibrated_timestamps, once a second; without it the smallest completion-time-less-GPU-time seen lately), never later than the
// completion and never before an earlier report. Not the default: a racing game puts its ~13 timestamp reports a frame in one submission, so with one time a
// submission it reads a GPU time of 0 and keeps 1080p at a 1-vblank interval; with the GPU's own times (frame span p50 10.4, p90 14.3, p99 22.7 ms: GPU work plus the
// GPU's waits for the replay's recording) it lowered its render resolution (1248x700 passes) and presented 16% of frames at 2 vblanks (22.1 ms against 17.1).
// The reports stay in 614.4 MHz ticks (nvn_timestamp.h): the game reads them through nvnDeviceGetTimestampInNanoseconds (~8 calls a frame), which turns them back into ns
enum { SEGQ = 128 };   // queries per submission slot
static VkQueryPool g_sqp; static int g_sq_n, g_sq_base, g_seg = -1;
static PFN_vkGetQueryPoolResults g_sq_get; static double g_sq_ns;
static int seg_ts(void) {
    if (g_seg < 0) { const char *e = getenv("DM_NVN_GPU_TS"); g_seg = e && *e ? (!strcmp(e, "gpu") ? 2 : !strcmp(e, "segment")) : DM_GAME_GPU_TS_SEGMENT;
                     VLOG("counter timestamps: %s (DM_NVN_GPU_TS=gpu / segment / submission)", g_seg == 2 ? "each report's GPU time on the guest clock" : g_seg ? "GPU time of their place in the submission" : "one time for the whole submission"); }
    return g_seg;
}
uint64_t guest_ns_of(uint64_t mono);   // nvn_direct_host.c: guest_ns() of a CLOCK_MONOTONIC time
static int64_t gpu_offset(uint64_t g, uint64_t tmax) {   // (completion thread) guest ns of GPU tick 0
    static PFN_vkGetCalibratedTimestampsKHR cal; static int state; static int64_t off; static uint64_t at; static int have;
    if (!state) {
        cal = (PFN_vkGetCalibratedTimestampsKHR)vk.vkGetDeviceProcAddr(V.dev, "vkGetCalibratedTimestampsKHR");
        if (!cal) cal = (PFN_vkGetCalibratedTimestampsKHR)vk.vkGetDeviceProcAddr(V.dev, "vkGetCalibratedTimestampsEXT");
        state = cal ? 1 : -1;
        VLOG("counter timestamps: GPU clock %s", cal ? "calibrated against CLOCK_MONOTONIC (calibrated timestamps)" : "placed by the completion times (no calibrated timestamps)");
    }
    if (state == 1 && (!have || g - at > 1000000000ull)) {
        VkCalibratedTimestampInfoKHR ci[2] = {{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, NULL, VK_TIME_DOMAIN_DEVICE_KHR}, {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, NULL, VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR}};
        uint64_t ts[2] = {0, 0}, dev = 0;
        if (!cal(V.dev, 2, ci, ts, &dev)) { off = (int64_t)guest_ns_of(ts[1]) - (int64_t)((double)ts[0] * g_sq_ns); at = g; have = 1; }
        else { state = -1; VRED("counter timestamps: vkGetCalibratedTimestamps refused: placed by the completion times"); }
    }
    if (state != 1) { int64_t o = (int64_t)g - (int64_t)((double)tmax * g_sq_ns); if (!have || o < off || g - at > 2000000000ull) { off = o; at = g; have = 1; } }
    return off;
}
static void post_run(void *ops_, int n) {   // the completion thread, in submission order, before the fence reads as done
    pop *ops = ops_;
    uint64_t g = guest_ns(); if (!g) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); g = (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
    uint64_t ticks = nvn_timestamp_from_ns(g);
    uint64_t gq[SEGQ], tmax = 0; int nq = 0;   // segment timestamps: each report's GPU time, the latest of them
    for (int i = 0; i < n && g_sqp; i++) if (ops[i].kind == 2 && ops[i].v) {
        uint64_t t = 0; if (g_sq_get(V.dev, g_sqp, ops[i].v - 1, 1, 8, &t, 8, VK_QUERY_RESULT_64_BIT) || !t) { ops[i].v = 0; continue; }
        if (nq < SEGQ) { gq[nq++] = t; if (t > tmax) tmax = t; } else ops[i].v = 0;
    }
    int64_t off = g_seg == 2 && nq ? gpu_offset(g, tmax) : 0;
    static uint64_t last_ts;   // (gpu) the latest report written: reports stay in submission order
    if (atomic_load_explicit(&g_synclog, memory_order_relaxed) > 0) for (int i = 0; i < n; i++) if (ops[i].kind == 2 && ops[i].type == NVN_COUNTER_TYPE_TIMESTAMP) {
        VLOG("sync done: %d reports written at %.2f ms (the submission's GPU work done)", n, ms_now()); break; }
    for (int i = 0, q = 0; i < n; i++) {
        if (ops[i].kind == 3) {   // the frame's span to here (the adaptive GPU clock floor)
            uint64_t f = ops[i].addr; unsigned k = f % 64;
            vka_floor_done(ops[i].v);
            if (atomic_load(&g_fstart_f[k]) == f) { uint64_t t0 = atomic_load(&g_fstart[k]), t1 = now_ns(); if (t1 > t0) vka_floor_span(f, t1 - t0); }
            continue;
        }
        if (ops[i].kind == 2 && ops[i].v) {   // a segment timestamp: the completion time less the GPU time from this report to the last (gpu: its own GPU time)
            uint64_t gns = (uint64_t)((double)gq[q] * g_sq_ns), back = (uint64_t)((double)(tmax - gq[q]) * g_sq_ns), ns; q++;
            if (g_seg == 2) { int64_t x = (int64_t)gns + off; ns = x < 0 ? 0 : (uint64_t)x; if (ns > g) ns = g; if (ns < last_ts) ns = last_ts; last_ts = ns; }
            else ns = g > back ? g - back : 0;
            uint64_t tk = nvn_timestamp_from_ns(ns), tt = ops[i].type;
            uint64_t rec[2] = {DM_GAME_RENDER_COND ? 0 : tk, tk}; (void)tt;
            if (ops[i].mode) { memcpy((uint8_t *)nvn_direct_writable(ops[i].addr) + 8, &rec[1], 8); continue; }   // (Lichii: its counter written at replay, rc_counter)
            memcpy(nvn_direct_writable(ops[i].addr), rec, sizeof rec); continue;   // Lichii: through the backing memory (write tracking never protects it)
        }
        if (ops[i].kind == 1) { volatile uint32_t *v = (volatile uint32_t *)nvn_direct_writable(ops[i].addr); if (ops[i].mode == NVN_EVENT_SIGNAL_MODE_ADD) *v += ops[i].v; else *v = ops[i].v; }
        else {
            if (g > last_ts) last_ts = g;
            // A timestamp report's counter: the time, or 0 under render_cond (as on the GPU, nvn_mtl.m rc_value). Samples passed: counted at replay (rc_counter_w; mode is set then)
            uint64_t t = ops[i].type, rec[2] = {t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP ? (DM_GAME_RENDER_COND ? 0 : ticks) : t == NVN_COUNTER_TYPE_SAMPLES_PASSED ? 1 : 0, ticks};
            if (ops[i].mode) memcpy((uint8_t *)nvn_direct_writable(ops[i].addr) + 8, &rec[1], 8);   // (Lichii: its counter written at replay, rc_counter)
            else memcpy(nvn_direct_writable(ops[i].addr), rec, sizeof rec);
        }
    }
    free(ops);
}

// ---------- GPU time ----------
// A timestamp at the top and the bottom of each part of a submission (chunk: a submission goes to the queue in up to NCHUNK + 1 parts, two queries per part in the slot's
// range); once the slot's fence is done the parts' busy times go to the frame the submission was recorded in, which hle_nvn.c reads 8 frames later (mtl_gpu_ms: the
// [longframe] lines, the frame statistics). The queue runs one part after another, so the sum is the frame's GPU busy time. Busy is counted per part: with one pair for the
// whole submission (before 2026-11-03) the GPU's idle time between parts, while the replay thread was still recording the next one (a pipeline compiled, a texture
// deswizzled, the encoder held up), counted as GPU time, and frames stalled on the CPU looked GPU-bound in the [longframe] lines (200-980 ms "GPU" spikes with no new
// pipeline). The span (first part's top to the last part's bottom) is kept beside it: span minus busy is the time the GPU waited for the recording (vka_gpu_span_ms).
// Without timestamps on the queue the frame reads -1 (no GPU time) instead of 0
static struct { PFN_vkCreateQueryPool create; PFN_vkCmdResetQueryPool reset; PFN_vkCmdWriteTimestamp write; PFN_vkGetQueryPoolResults get; } qf;
static VkQueryPool g_qp; static int g_ts_ok = -1; static double g_ts_ns;   // nanoseconds per tick
enum { GRING = 64 };
static struct { _Atomic uint64_t frame, ns, t0, t1, span; _Atomic int pending; _Atomic uint64_t gg[VKA_GG_N], gp[VKA_GG_N], qns[VKA_GQ_N];
                 vka_pinfo pi[8]; uint64_t pins[8]; uint8_t npi; } g_gpu[GRING];   // pi, pins, npi (EglantinePS5, DM_VK_GG_JUMP_N): the frame's passes >= 3000 wide and their GPU time (the replay thread's)   // gg, gp, qns (EglantinePS5): busy by pass group, passes by group, busy by NVN queue
static uint64_t g_slot_frame[8]; static uint8_t g_slot_ts[8]; static uint32_t g_slot_parts[8];
// EglantinePS5 (DM_VK_GPU_GROUPS, vka.h): the pass-group timestamps of each slot (a bottom-of-pipe timestamp where the main draw instance opens or ends a pass), each with
// the group it starts and the part it is in; busy time from one to the next (inside one part, clamped to the part's own top and bottom as the busy sum is) goes to the group
// the earlier one started, so the groups add up to the frame's busy time. g_slot_q: the slot's NVN queue (g_gq_serial index)
enum { GGQ = 512 };
static VkQueryPool g_ggp; static int g_gg = -1, g_gg_slot = -1;
static uint8_t g_gg_tag[NSLOT][GGQ], g_gg_part[NSLOT][GGQ], g_gg_pi[NSLOT][GGQ]; static uint16_t g_gg_n[NSLOT];   // g_gg_pi: the mark's pass record in its frame's entry (pi), 255 = none
static uint64_t g_gq_serial[VKA_GQ_N]; static uint8_t g_slot_q[NSLOT];
static int gg_on(void) { if (g_gg < 0) g_gg = VKA_ENV("DM_VK_GPU_GROUPS", 1) != 0; return g_gg; }
static int gq_index(uint64_t serial) {   // (serial + 1: 0 marks a free entry)
    for (int i = 0; i < VKA_GQ_N - 1; i++) { if (g_gq_serial[i] == serial + 1) return i; if (!g_gq_serial[i]) { g_gq_serial[i] = serial + 1; return i; } }
    return VKA_GQ_N - 1;
}
uint64_t vka_gpu_queue_serial(int i) { return i >= 0 && i < VKA_GQ_N - 1 && g_gq_serial[i] ? g_gq_serial[i] - 1 : 0; }
enum { QPS = 2 * (NCHUNK + 1) };   // queries a slot: a top and a bottom per part
static int ts_init(void) {
    if (g_ts_ok >= 0) return g_ts_ok;
    g_ts_ok = 0;
    uint32_t nq = 0; vk.vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, NULL);
    VkQueueFamilyProperties qp[16]; if (nq > 16) nq = 16; vk.vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, qp);
    if (V.qf >= nq || !qp[V.qf].timestampValidBits || V.props.limits.timestampPeriod <= 0) { VRED("GPU time: the queue has no timestamps"); return 0; }
    qf.create = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool"); qf.reset = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool");
    qf.write = (PFN_vkCmdWriteTimestamp)vk.vkGetDeviceProcAddr(V.dev, "vkCmdWriteTimestamp"); qf.get = (PFN_vkGetQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkGetQueryPoolResults");
    VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = NSLOT * QPS};
    if (!qf.create || !qf.reset || !qf.write || !qf.get || qf.create(V.dev, &ci, NULL, &g_qp)) { VRED("GPU time: no timestamp query pool"); return 0; }
    g_ts_ns = V.props.limits.timestampPeriod; g_ts_ok = 1;
    VLOG("GPU time: timestamps at %.2f ns a tick", g_ts_ns);
    return 1;
}
static void gpu_tag_begin(uint64_t f) {
    unsigned k = f % GRING;
    if (atomic_load(&g_gpu[k].frame) != f) { atomic_store(&g_gpu[k].frame, f); atomic_store(&g_gpu[k].ns, 0); atomic_store(&g_gpu[k].pending, 0); atomic_store(&g_gpu[k].t0, UINT64_MAX); atomic_store(&g_gpu[k].t1, 0); atomic_store(&g_gpu[k].span, 0);
                                         for (int i = 0; i < VKA_GG_N; i++) { atomic_store(&g_gpu[k].gg[i], 0); atomic_store(&g_gpu[k].gp[i], 0); } for (int i = 0; i < VKA_GQ_N; i++) atomic_store(&g_gpu[k].qns[i], 0);
                                         g_gpu[k].npi = 0; memset(g_gpu[k].pins, 0, sizeof g_gpu[k].pins); }
    atomic_fetch_add(&g_gpu[k].pending, 1);
}
static void gpu_slot_done(unsigned slot) {   // the slot's fence is done: its two timestamps are there
    if (!g_slot_ts[slot]) return;
    g_slot_ts[slot] = 0;
    uint32_t np = g_slot_parts[slot] ? g_slot_parts[slot] : 1; if (np > NCHUNK + 1) np = NCHUNK + 1;
    uint64_t f = g_slot_frame[slot], t[QPS]; unsigned k = f % GRING;
    const uint32_t ng = g_gg_n[slot]; g_gg_n[slot] = 0;   // (EglantinePS5: its pass-group timestamps)
    int ok = !qf.get(V.dev, g_qp, slot * QPS, 2 * np, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT);
    // EglantinePS5: a slot whose timestamps are not written although its fence is done: the fence was reported before the GPU had run the submission's end. Three racing game
    // soak runs (soak7, soak8, soakheap1) ended silently 60-90 s after that began: GPU busy read 3-5 ms a frame instead of 7.3 in a race at full speed (about
    // half of queue 1's slots dropped here, queue 6's none), the renderer's screenshot readback read its own mark right after scheduler.Finish(), and the process went at
    // the next course load (tools/patch-radv-retire.py: memory unmapped at such a fence is unmapped under the GPU). The 1st, 2nd, 4th, 8th... such slot is logged, to see
    // on the next run when it begins (the driver says on stderr when each large buffer's memory goes: "radv/ps5: retired"). Not after a hang (every fence is taken as done)
    if (!ok && !vka_hung()) {
        static _Atomic uint64_t n_early; const uint64_t c = atomic_fetch_add(&n_early, 1) + 1;
        if (!(c & (c - 1))) VRED("GPU time: the timestamps of slot %u (frame %llu, fence %llu, NVN queue %u, %u parts) are not written though its fence is done (fences done up to %llu): "
                                 "%llu such slots so far; the fence came before the GPU ran the submission's end", slot, (unsigned long long)f, (unsigned long long)g_slot[slot].fence,
                                 (unsigned)g_slot_q[slot], np, (unsigned long long)vka_done(), (unsigned long long)c);
    }
    if (atomic_load(&g_gpu[k].frame) != f) return;
    if (ok && t[2 * np - 1] > t[0]) {
        // Busy: each part from its top (or the previous part's bottom, when the part's top was written while the previous part still ran) to its bottom
        uint64_t busy = 0, prev = 0;
        for (uint32_t i = 0; i < np; i++) { uint64_t a = t[2 * i] > prev ? t[2 * i] : prev, b = t[2 * i + 1]; if (b > a) busy += b - a; if (b > prev) prev = b; }
        uint64_t s0 = (uint64_t)(t[0] * g_ts_ns), s1 = (uint64_t)(t[2 * np - 1] * g_ts_ns);
        atomic_fetch_add(&g_gpu[k].ns, (uint64_t)(busy * g_ts_ns)); atomic_fetch_add(&g_gpu[k].span, s1 - s0);
        atomic_fetch_add(&g_gpu[k].qns[g_slot_q[slot] < VKA_GQ_N ? g_slot_q[slot] : VKA_GQ_N - 1], (uint64_t)(busy * g_ts_ns));
        uint64_t g[GGQ];
        if (ng && g_ggp && !qf.get(V.dev, g_ggp, slot * GGQ, ng, ng * sizeof g[0], g, 8, VK_QUERY_RESULT_64_BIT)) {   // (EglantinePS5: the split by pass group, the same clamps)
            uint64_t gn[VKA_GG_N] = {0}; uint32_t j = 0; uint8_t tag = VKA_GG_OUT, pi = 255; prev = 0;   // pi: the pass record of the interval's mark
            for (uint32_t i = 0; i < np; i++) {
                uint64_t a = t[2 * i] > prev ? t[2 * i] : prev, b = t[2 * i + 1];
                for (; j < ng && g_gg_part[slot][j] <= i; j++) {
                    uint64_t x = g[j] < b ? g[j] : b;
                    if (x > a) { gn[tag] += x - a; if (pi < 8) g_gpu[k].pins[pi] += (uint64_t)((x - a) * g_ts_ns); a = x; }
                    tag = g_gg_tag[slot][j]; pi = g_gg_pi[slot][j];
                }
                if (b > a) { gn[tag] += b - a; if (pi < 8) g_gpu[k].pins[pi] += (uint64_t)((b - a) * g_ts_ns); }
                if (b > prev) prev = b;
            }
            for (int q = 0; q < VKA_GG_N; q++) if (gn[q]) atomic_fetch_add(&g_gpu[k].gg[q], (uint64_t)(gn[q] * g_ts_ns));
        }
        if (s0 < atomic_load(&g_gpu[k].t0)) atomic_store(&g_gpu[k].t0, s0);
        if (s1 > atomic_load(&g_gpu[k].t1)) atomic_store(&g_gpu[k].t1, s1);
    }
    atomic_fetch_sub(&g_gpu[k].pending, 1);
}
double mtl_gpu_ms(uint64_t f) {
    unsigned k = f % GRING;
    if (atomic_load(&g_gpu[k].frame) != f || atomic_load(&g_gpu[k].pending)) return -1;
    return atomic_load(&g_gpu[k].ns) / 1e6;
}
int vka_gpu_detail(uint64_t f, double out[16]) {   // (EglantinePS5, vka.h)
    unsigned k = f % GRING;
    if (atomic_load(&g_gpu[k].frame) != f || atomic_load(&g_gpu[k].pending)) return 0;
    for (int i = 0; i < VKA_GG_N; i++) { out[i] = atomic_load(&g_gpu[k].gg[i]) / 1e6; out[6 + i] = (double)atomic_load(&g_gpu[k].gp[i]); }
    for (int i = 0; i < VKA_GQ_N; i++) out[12 + i] = atomic_load(&g_gpu[k].qns[i]) / 1e6;
    return 1;
}
static void gg_write(const void *a) { struct { VkCommandBuffer cb; uint32_t q; } w; memcpy(&w, a, sizeof w); qf.write(w.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ggp, w.q); }
vka_pinfo *vka_gg_mark(VkCommandBuffer cb, int group) {   // (EglantinePS5, vka.h: the replay thread)
    if (g_gg_slot < 0 || !cb || cb != g_cb || !g_ggp) return NULL;
    const unsigned k = (unsigned)g_gg_slot; const uint32_t part = g_slot_parts[k];
    if (!g_slot_ts[k] || !part || g_gg_n[k] >= GGQ) return NULL;
    const uint32_t i = g_gg_n[k]++;
    g_gg_tag[k][i] = (uint8_t)(group >= 0 && group < VKA_GG_N ? group : VKA_GG_OUT); g_gg_part[k][i] = (uint8_t)(part - 1); g_gg_pi[k][i] = 255;
    if (group > VKA_GG_OUT && group < VKA_GG_N) atomic_fetch_add_explicit(&g_gpu[g_slot_frame[k] % GRING].gp[group], 1, memory_order_relaxed);
    struct { VkCommandBuffer cb; uint32_t q; } w = {cb, k * GGQ + i};
    if (!vka_enc_call(gg_write, &w, sizeof w)) gg_write(&w);
    const unsigned e = g_slot_frame[k] % GRING;
    if (group != VKA_GG_BIG || g_gpu[e].npi >= 8 || atomic_load(&g_gpu[e].frame) != g_slot_frame[k]) return NULL;
    const uint8_t pi = g_gpu[e].npi++; g_gg_pi[k][i] = pi;
    memset(&g_gpu[e].pi[pi], 0, sizeof g_gpu[e].pi[pi]); g_gpu[e].pins[pi] = 0;
    return &g_gpu[e].pi[pi];
}
// EglantinePS5 (DM_VK_GG_JUMP_N, vka.h): each finished frame's time in passes >= 3000 wide against the run's median (a histogram of 0.05 ms bins); a frame over
// 3x the median and 1 ms more gets its wide passes logged (at most one frame a second, DM_VK_GG_JUMP_N frames a run), and the 600th frame once as the reference
static uint64_t g_gge_next, g_gge_hist[1001], g_gge_n, g_gge_last_ns; static int g_gge_printed, g_gge_ref;
static double gge_median(void) {
    uint64_t c = 0; for (int i = 0; i <= 1000; i++) { c += g_gge_hist[i]; if (2 * c >= g_gge_n) return (i + 0.5) * 0.05; }
    return 50.0;
}
// EglantinePS5 (DM_VK_GG_FACTS, vka.h): the pass's shaders by draws again, each with what decides its depth test order on RADV (radv_shader.c
// radv_precompute_registers_hw_fs): the pixel shader's facts from its SPIR-V and the draw state of its draws (or-ed). "Z order" is the one RADV programs: late Z (and
// the shader run on HiZ fail) for memory writes without EarlyFragmentTests, else early then late. A discard (or the alpha test, alpha to coverage) moves the depth
// write after the shader; a written depth leaves HiZ with nothing to reject before it
static void gge_facts_line(uint64_t f, int i, const vka_pinfo *p) {
    int any = 0;
    for (uint32_t t = 0; t < p->ntop && t < VKA_PI_TOP; t++) any |= (p->top[t].st & VKA_ST_ON) != 0;
    if (!any) return;
    static const char *const cmp[8] = {"never", "less", "equal", "lequal", "greater", "notequal", "gequal", "always"};
    char b[1800]; size_t o = 0;
#define A(...) do { if (o < sizeof b) o += (size_t)snprintf(b + o, sizeof b - o, __VA_ARGS__); } while (0)
    A("pass %d facts:", i);
    for (uint32_t t = 0; t < p->ntop && t < VKA_PI_TOP; t++) {
        const vka_ptop *q = &p->top[t]; const uint32_t ff = q->fsf, st = q->st;
        if (!(st & VKA_ST_ON)) continue;
        A(" %016llx/%016llx: ps ", (unsigned long long)q->pre, (unsigned long long)q->fs);
        if (ff & VKA_FS_NONE) A("none");
        else if (!(ff & VKA_FS_KNOWN)) A("not read");
        else if (!(ff & (VKA_FS_DEPTH | VKA_FS_KILL | VKA_FS_MEM | VKA_FS_EARLY | VKA_FS_SAMPLE | VKA_FS_NVN_EARLY | VKA_FS_ALPHA_SPEC))) A("plain");
        else A("%s%s%s%s%s%s%s", ff & VKA_FS_DEPTH ? "writes-depth " : "", ff & VKA_FS_KILL ? "discards " : "", ff & VKA_FS_MEM ? "writes-memory " : "",
               ff & VKA_FS_EARLY ? "EarlyFragmentTests " : "", ff & VKA_FS_NVN_EARLY ? "NVN-early-z " : "", ff & VKA_FS_SAMPLE ? "sample-rate " : "", ff & VKA_FS_ALPHA_SPEC ? "alpha-test-spec " : "");
        A("; state");
        if (st & VKA_ST_DT) { A(" test"); for (int c = 0; c < 8; c++) if (st & ((uint32_t)VKA_ST_CMP0 << c)) A(":%s", cmp[c]); } else A(" no-test");
        A("%s%s%s%s%s%s%s%s%s%s", st & VKA_ST_DW ? " write" : " no-write", st & VKA_ST_BIAS ? " bias" : "", st & VKA_ST_CLAMP ? " clamp" : "", st & VKA_ST_CONS ? " conservative" : "",
          st & VKA_ST_POLY ? " line/point" : "", st & VKA_ST_A2C ? " a2c" : "", st & VKA_ST_ATEST ? " alpha-test" : "", st & VKA_ST_MSAA ? " msaa" : "", st & VKA_ST_DBT ? " bounds" : "",
          st & VKA_ST_STENCIL ? " stencil" : "");
        if (st & VKA_ST_RDISC) A(" rasterizer-discard");
        if ((ff & (VKA_FS_KNOWN | VKA_FS_NONE)) == VKA_FS_KNOWN || (ff & VKA_FS_NONE)) {
            const int late = (ff & VKA_FS_MEM) && !(ff & VKA_FS_EARLY), dlate = (ff & VKA_FS_KILL) || (st & (VKA_ST_ATEST | VKA_ST_A2C));
            A("; Z order %s%s%s;", ff & VKA_FS_EARLY ? "early (forced)" : late ? "LATE (shader runs on HiZ fail)" : "early then late", ff & VKA_FS_DEPTH ? ", shader depth (HiZ before it only conservative)" : "",
              !late && !(ff & VKA_FS_EARLY) && dlate && (st & VKA_ST_DW) ? ", depth written after the shader (discard)" : "");
        }
    }
#undef A
    VLOG("GPU wide passes, frame %llu: %s", (unsigned long long)f, b);
}
static void gge_pass_line(uint64_t f, int i, const vka_pinfo *p, uint64_t ns) {
    char b[1800]; size_t o = 0;
#define A(...) do { if (o < sizeof b) o += (size_t)snprintf(b + o, sizeof b - o, __VA_ARGS__); } while (0)
    A("pass %d: %.2f ms, %ux%ux%u, %u draws (indexed %u, indirect %u, mesh %u, emulated mesh %u, expanded %u, other %u), %.2f M vertices direct; %u late clears; attachments:",
      i, ns / 1e6, p->w, p->h, p->layers, p->draws, p->idx, p->ind, p->mesh, p->emu, p->expand, p->other, p->verts / 1e6, p->late);
    for (uint32_t a = 0; a < p->nat && a < VKA_PI_AT; a++) {
        const vka_pat *t = &p->at[a];
        A(" [serial %llu %ux%ux%u level %u layers %u+%u VkFormat %u samples %u usage %#x %s%s%s%s%s%s%s%s%s%s]", (unsigned long long)t->serial, t->w, t->h, t->layers, t->lv, t->l0, t->nl, t->fmt,
          t->samples, t->usage, t->flags & VKA_PA_DS ? "depth" : "color", t->flags & VKA_PA_CLEAR ? " CLEAR" : " LOAD", t->flags & VKA_PA_LIST ? " format-list" : "", t->flags & VKA_PA_ANYFMT ? " mutable" : "",
          t->flags & VKA_PA_SPARSE ? " sparse" : "", t->flags & VKA_PA_ZSHARED ? " zero-shared" : "", t->flags & VKA_PA_SCALED ? " scaled" : "", t->flags & VKA_PA_STORAGE ? " storage" : "",
          t->flags & VKA_PA_SAMPLED ? " sampled-in-pass" : "",
          t->flags & VKA_PA_HTILE ? " HTILE in GENERAL" : t->flags & VKA_PA_NOHTILE ? " NO HTILE (no HiZ, no Z compression)" : "");
    }
    A("; shaders by draws:");
    for (uint32_t t = 0; t < p->ntop && t < VKA_PI_TOP; t++) A(" %016llx/%016llx x%u (%.2f M vertices)", (unsigned long long)p->top[t].pre, (unsigned long long)p->top[t].fs, p->top[t].draws, p->top[t].verts / 1e6);
#undef A
    VLOG("GPU wide passes, frame %llu: %s", (unsigned long long)f, b);
    gge_facts_line(f, i, p);
}
static void gg_eval(void) {   // (the replay thread, at a submission's start)
    if (!g_ggp) return;
    if (!g_gge_next || g_frame > g_gge_next + 40) g_gge_next = g_frame > 40 ? g_frame - 40 : 1;
    for (; g_gge_next + 2 < g_frame; g_gge_next++) {
        const uint64_t f = g_gge_next; const unsigned k = f % GRING;
        if (atomic_load(&g_gpu[k].frame) != f) continue;
        if (atomic_load(&g_gpu[k].pending)) { if (g_frame - f < 24) break; continue; }
        if (!g_gpu[k].npi) continue;   // (no wide pass: menus, loading)
        const double ms = atomic_load(&g_gpu[k].gg[VKA_GG_BIG]) / 1e6;
        int bin = (int)(ms / 0.05); if (bin > 1000) bin = 1000; if (bin < 0) bin = 0;
        g_gge_hist[bin]++; g_gge_n++;
        const double med = gge_median();
        const int lim = VKA_ENV("DM_VK_GG_JUMP_N", 30);
        const int ref = g_gge_n == 600 && !g_gge_ref;
        const int jump = g_gge_n > 600 && ms > 3 * med && ms > med + 1.0 && g_gge_printed < lim && now_ns() - g_gge_last_ns >= 1000000000ull;
        if (lim <= 0 || (!ref && !jump)) continue;
        if (ref) g_gge_ref = 1; else { g_gge_printed++; g_gge_last_ns = now_ns(); }
        VLOG("GPU wide passes, frame %llu: %s %.2f ms in %u passes >= 3000 wide (median %.2f over %llu frames); the frame's busy %.2f ms, outside passes %.2f, >= 1600 wide %.2f, >= 800 %.2f, smaller %.2f%s",
             (unsigned long long)f, ref ? "reference:" : "JUMP:", ms, (unsigned)g_gpu[k].npi, med, (unsigned long long)g_gge_n, atomic_load(&g_gpu[k].ns) / 1e6,
             atomic_load(&g_gpu[k].gg[VKA_GG_OUT]) / 1e6, atomic_load(&g_gpu[k].gg[VKA_GG_FULL]) / 1e6, atomic_load(&g_gpu[k].gg[VKA_GG_HALF]) / 1e6,
             (atomic_load(&g_gpu[k].gg[VKA_GG_QUARTER]) + atomic_load(&g_gpu[k].gg[VKA_GG_SMALL])) / 1e6, jump && g_gge_printed == lim ? " (the last such line: DM_VK_GG_JUMP_N)" : "");
        for (int i = 0; i < g_gpu[k].npi && i < 8; i++) gge_pass_line(f, i, &g_gpu[k].pi[i], g_gpu[k].pins[i]);
    }
}
// The submissions' spans of frame f (first part's start to last part's end, summed over its submissions): above mtl_gpu_ms by the time the GPU waited for the recording; -1 = not in yet
double vka_gpu_span_ms(uint64_t f) {
    unsigned k = f % GRING;
    if (atomic_load(&g_gpu[k].frame) != f || atomic_load(&g_gpu[k].pending)) return -1;
    return atomic_load(&g_gpu[k].span) / 1e6;
}

void vka_perf_thread(int nice);   // vka_perf.c
// What each recent submission held, by fence, for the [RED] line of a GPU hang (vka_dev.c hang_declare)
enum { NHREC = 16 };
// EglantinePS5: the draws left out so far, those of vka_draw (no pipeline yet, ...) too: g_stat_skipped is DrawTexture's alone, and a hang's "0 skipped" hid one that mattered
static uint64_t skipped_now(void) { uint64_t n = 0; vka_draw_stats(NULL, &n, NULL, NULL); return n + g_stat_skipped; }
static struct { uint64_t fence, frame, queue, draws, ops, skipped, t_ns; } g_hrec[NHREC];
static uint64_t g_sub_u0[6], g_sub_r0[2], g_sub_tg0[5], g_sub_age0[6], g_sub_im0[4];   // + new textures by registration age (vka_tex_ages)   // + vka_tex_get's new-texture path (vka_tex_new_steps)   // + repeated GPU ASTC decodes (vka_astc_repeats)   // EglantinePS5: upload-batch steps at the submission's start (vka_up_steps)
static uint64_t g_sub_k0[3][4], g_sub_a0[4], g_sub_pso0; static double g_sub_uw0;   // + the GPU ASTC steps, frame-path pipeline ns, upload-batch waits (ms)   // EglantinePS5: uploads by path at the submission's start (vka_upload_kinds: ns, bytes, count)
static uint64_t g_sub_draws0, g_sub_ops0, g_sub_skip0, g_sub_t0, g_sub_up0;   // g_sub_up0 (EglantinePS5): texture bytes uploaded at the submission's start
static void evtr_report(void);
void vka_exec_hang_report(uint64_t fence) {
    evtr_report();
    for (int i = 0; i < NHREC; i++) if (g_hrec[i].fence == fence || g_hrec[i].fence == fence + 1) {
        VRED("GPU hang: submission %llu (frame %llu, queue serial %llu): %llu draws, %llu clears / copies, %llu draws left out on the replay thread, recorded in %.2f ms", (unsigned long long)g_hrec[i].fence,
             (unsigned long long)g_hrec[i].frame, (unsigned long long)g_hrec[i].queue, (unsigned long long)g_hrec[i].draws, (unsigned long long)g_hrec[i].ops,
             (unsigned long long)g_hrec[i].skipped, g_hrec[i].t_ns / 1e6); }
}

// The part's queue event waits and signals (the NVN queues as Vulkan queues, V.multi): timeline values of the events' semaphores, taken by the part's vkQueueSubmit
enum { PWS = 16 };
typedef struct { uint32_t nw, ns; VkSemaphore ws[PWS], ss[PWS]; uint64_t wv[PWS], sv[PWS]; } part_sync;
typedef struct { VkCommandBuffer cb; uint32_t q; int queue; part_sync sy; uint64_t fence; void *ops; int n; } part_arg;   // q: the part's bottom (part_submit) or top (part_begin) timestamp query, UINT32_MAX = none; queue: its Vulkan queue
                                                                                                                         // fence, ops, n (EglantinePS5, DM_VK_SYNC_SPLIT): the fence it signals and its CPU-side effects (0: none)
static part_sync g_psy;   // the part being recorded
static int g_qi;          // the submission's Vulkan queue (vka_rp_sub_begin: its NVN queue's)
// The Vulkan queue of an NVN queue (V.multi), given at its first submission. Lichii: the one the fewest live NVN queues use (one of its own while the family has enough), and
// of those one whose last submission is done (g_qtail: work of a finalized NVN queue may still be on it, a gate wait among it); given back when the NVN queue is finalized
// (vka_rp_queue_forget); NVN queues past the Vulkan queues share them. The table grows, so an NVN queue keeps its entry, and its Vulkan queue, until it is finalized; conflicts
// (dep, queue_move) are kept for the first 32 entries. g_qshared: a bit per Vulkan queue more than one live NVN queue uses
static struct { uint64_t serial, last; int q; uint32_t dep; } *g_qt; static int g_nqt;   // the live NVN queues (serial 0: a free entry); last: its last submission's fence; dep: entries it conflicts with
static uint64_t g_qtail[NVN_DIRECT_MAX_QUEUES];   // the last submission on each Vulkan queue
static unsigned g_qshared;
static int g_qn = -1;                                  // the submission's NVN queue's entry (-1: none)
static void qt_shared(void) {
    int n[NVN_DIRECT_MAX_QUEUES] = {0}; g_qshared = 0;
    for (int i = 0; i < g_nqt; i++) if (g_qt[i].serial && ++n[g_qt[i].q] > 1) g_qshared |= 1u << g_qt[i].q;
}
static int queue_of(uint64_t serial) {
    g_qn = -1; if (!V.multi) return 0;
    int n[NVN_DIRECT_MAX_QUEUES] = {0}, k[NVN_DIRECT_MAX_QUEUES], f = -1, q = 0;
    for (int i = 0; i < g_nqt; i++) { if (g_qt[i].serial == serial) { g_qn = i; return g_qt[i].q; } if (g_qt[i].serial) n[g_qt[i].q]++; else if (f < 0) f = i; }
    for (int i = 0; i < V.nq - 1; i++) { k[i] = 2 * n[i] + (g_qtail[i] && !vka_wait_fence(g_qtail[i], 0)); if (k[i] < k[q]) q = i; }
    if (f < 0) { int c = g_nqt ? 2 * g_nqt : 16; g_qt = realloc(g_qt, (size_t)c * sizeof *g_qt); memset(g_qt + g_nqt, 0, (size_t)(c - g_nqt) * sizeof *g_qt); f = g_nqt; g_nqt = c; }
    if (f < 32) for (int i = 0; i < g_nqt; i++) g_qt[i].dep &= ~(1u << f);
    g_qt[f].serial = serial; g_qt[f].last = 0; g_qt[f].q = q; g_qt[f].dep = 0; g_qn = f;
    qt_shared();
    VLOG("NVN queue %llu on Vulkan queue %d%s", (unsigned long long)serial, q, n[q] ? " (shared)" : "");
    return q;
}
static void queue_drop(uint64_t serial) { for (int i = 0; i < g_nqt; i++) if (g_qt[i].serial == serial) { g_qt[i].serial = 0; qt_shared(); } }
// Lichii: an NVN queue that waited ahead of a signal of another NVN queue on its Vulkan queue, or that the other waited ahead of (dep, both ways), moves before its next
// submission to the Vulkan queue the fewest live NVN queues use among those where none conflicts with it. Only once its last submission is done: nothing of it is left on
// the old queue for its next one to wait for there (its earlier fences keep the old queue's timeline values)
static int queue_move(int n) {
    int q = g_qt[n].q, cnt[NVN_DIRECT_MAX_QUEUES] = {0}, bad[NVN_DIRECT_MAX_QUEUES] = {0}, c = -1;
    for (int i = 0; i < g_nqt; i++) if (g_qt[i].serial && i != n) { cnt[g_qt[i].q]++; bad[g_qt[i].q] |= i < 32 && g_qt[n].dep >> i & 1; }
    if (!bad[q] || (g_qt[n].last && !vka_wait_fence(g_qt[n].last, 0))) return q;
    for (int i = 0; i < V.nq - 1; i++) if (i != q && !bad[i] && (c < 0 || cnt[i] < cnt[c])) c = i;
    if (c < 0) return q;
    VLOG("NVN queue %llu moves from Vulkan queue %d to %d (it waited ahead of another NVN queue's signal there, or that one ahead of its)", (unsigned long long)g_qt[n].serial, q, c);
    g_qt[n].q = c; qt_shared();
    return c;
}
// The submission's slot: the next in turn once its last submission is done. Lichii: with the NVN queues as Vulkan queues, the first in turn whose own last submission
// is done, not every fence before it as well (vka_done is in fence order): a submission whose part waits on the GPU for an event signalled by a submission 8 or more
// later, on another queue as the console allows, held the replay thread here before it could submit that signal. It still waits while every slot's submission runs
// EglantinePS5 (measurement; DM_VK_SLOT_WAIT_LOG_MS, live, default 50; 0 = one unbounded wait, no lines): a slot wait longer than that is looked at, then waited
// for in steps of 100 ms with a look at each (vka_dev.c vka_block_line: whether the slot's fence is still with the encoder, on the GPU, or past the GPU and not published
// by the completion thread, and what the completion thread, vk-after, the queue lock's holder and the encoder are doing), and logged once it ends (the first
// DM_VK_SLOT_WAIT_LOG_N, default 48: "slot wait: slot 3's last submission (fence 24894) done after 1036.4 ms (not handed to the queue yet 1000 ms, ...); at 50 ms: ...").
// The longest of a frame goes to its hitch line too ("hitch:   slot wait: ...", vka_slot_cause_take). bench-m304 (a racing game, 122.5 s): "slot wait 1036.4 ms" with the GPU busy
// 4 % of the time, and the present's "frame 6168's fence 24902 not reached in 1 s: dropped" just before: the slot's fence was not done for a second with the GPU idle
static char g_slot_cause[1400]; static uint64_t g_slot_cause_ns;   // (the replay thread's: the frame's longest slot wait, its line)
static const char *const g_bcls[VKA_B_N] = {"done", "not handed to the queue yet", "on the GPU", "on the GPU, its timeline still", "past the GPU, not published"};
static void slot_wait(unsigned k, uint64_t fence) {
    const int ms = VKA_ENV("DM_VK_SLOT_WAIT_LOG_MS", 50);
    if (ms <= 0 || vka_done() >= fence) { vka_wait_done(fence, UINT64_MAX); return; }
    const uint64_t t0 = now_ns();
    if (vka_wait_done(fence, (uint64_t)ms * 1000000ull)) return;
    char first[900], last[900] = ""; uint64_t by[VKA_B_N] = {0};
    by[vka_block_line(fence, first, sizeof first)] += (uint64_t)ms;
    uint64_t tl = now_ns();
    while (!vka_wait_done(fence, 100000000ull)) { const uint64_t t = now_ns(); by[vka_block_line(fence, last, sizeof last)] += (t - tl) / 1000000ull; tl = t; }
    const uint64_t d = now_ns() - t0;
    char split[200]; size_t o = 0; split[0] = 0;
    for (int c = 1; c < VKA_B_N; c++) if (by[c] && o < sizeof split) o += (size_t)snprintf(split + o, sizeof split - o, "%s%s %llu ms", o ? ", " : "", g_bcls[c], (unsigned long long)by[c]);
    if (d > g_slot_cause_ns) {
        g_slot_cause_ns = d;
        snprintf(g_slot_cause, sizeof g_slot_cause, "slot %u's fence %llu, %.1f ms (%s); at %d ms: %s%s%.700s", k, (unsigned long long)fence, d / 1e6, split, ms, first, last[0] ? "; last look: " : "", last);
    }
    static _Atomic int nl;
    if (atomic_fetch_add(&nl, 1) < VKA_ENV("DM_VK_SLOT_WAIT_LOG_N", 48))
        VLOG("slot wait: slot %u's last submission (fence %llu) done after %.1f ms (%s); at %d ms: %s%s%s", k, (unsigned long long)fence, d / 1e6, split, ms, first,
             last[0] ? "; last look: " : "", last);
}
void vka_slot_cause_take(char *o, size_t n) {   // (vka_perf.c, the hitch line; the replay thread) the frame's longest slot wait over DM_VK_SLOT_WAIT_LOG_MS, then cleared
    if (n) snprintf(o, n, "%s", g_slot_cause_ns ? g_slot_cause : "");
    g_slot_cause_ns = 0; g_slot_cause[0] = 0;
}
static unsigned slot_take(void) {
    while (V.multi) {
        for (unsigned i = 0; i < NSLOT; i++) { unsigned k = (g_slot_i + i) % NSLOT; if (!g_slot[k].fence || vka_wait_fence(g_slot[k].fence, 0)) { g_slot_i = k + 1; return k; } }
        vka_wait_fence(g_slot[g_slot_i % NSLOT].fence, 1000000);   // (then every slot again)
    }
    unsigned k = g_slot_i++ % NSLOT;
    if (g_slot[k].fence) slot_wait(k, g_slot[k].fence);   // (EglantinePS5: looked at when it takes DM_VK_SLOT_WAIT_LOG_MS or more)
    return k;
}
int vka_async_sub;   // EglantinePS5 (DM_VK_ASYNC_COMMIT=1): this submission ends on the encoder thread (vka_rp_sub_commit); its begin is an encoder call too
// (not with several queues: a cross-queue wait finds the fence it waits for only once that submission is queued, vka_fence_queue)
static int async_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_ASYNC_COMMIT", 1) != 0; return v && !V.multi && !VKA_ENV("DM_VK_GPUPROF", 0) && vka_enc_usable(); }
// EglantinePS5 (DM_VK_SUBMIT_LIST=1, read once; default 0): with the asynchronous commit, the submission's parts, the workers' parts and its end go to the queue from the
// ordered submit list (below chunk's part_begin) on the encoder thread, which never waits there for a worker. Never with several queues (nor is the asynchronous commit)
// EglantinePS5 (DM_VK_SUBMIT_THREAD=1, read once; default 0; it turns the list on): the list's steps are taken by a thread of their own (vk-submit: st_main, below
// vka_sub_drain), not by the encoder thread between its records. A submit is the driver's copy of the part's words, their cache flush and sceAgcDriverSubmitDcb, in
// which the thread sleeps: of the encoder thread's samples in bench-prof3-2p (2 players, 140-170 s, ~26 parts a frame) 16 % had their leaf there (2.7 ms a frame),
// 3 % waited for the queue lock, and 21 % recorded; with the list alone the encoder still made every submit between two records. The encoder thread then only records
// and ends the parts; a part goes to the queue as soon as it is ready and every step before it went (a worker's part when the worker is done with it: the worker
// wakes the submit thread itself). vka_sl_own: the list is that thread's (set before the list's first step, for good)
static int st_env(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_SUBMIT_THREAD", 0) != 0; return v; }
static int sl_env(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_SUBMIT_LIST", 0) != 0 || st_env(); return v; }
_Atomic int vka_sl_own;
static void sl_kick(void);   // whoever takes the list woken if it sleeps (the encoder thread, or the submit thread), after the caller stored what it may now find
static void st_kick(void);
static int st_up(void);
int vka_sub_list;              // this submission's steps go through the list (vka_rp_sub_begin; the replay thread's)
static _Atomic int g_sl_kick;  // the list was used: a worker that finished a segment wakes the encoder (pw_main)
static int sl_empty_here(void);
// EglantinePS5 (DM_VK_CB_IDLE, live, default 1; 0 = off): command buffers no longer used give their memory back. The driver keeps a command buffer's words in CPU
// memory (80 KiB to start with, more as a recording grows) until the command buffer is reset, and here a command buffer is reset only when it is recorded again. So
// every one of the up to 97 a slot and 32 a slot and worker kept its last recording for as long as it was not needed again: after a heavy scene, for good (soakheap2:
// the heap under radv_ps5_cs_grow went from 21 to about 100 MiB in 73 minutes of races and was still rising). Now each slot knows the most command buffers its
// submissions took over its last CB_IDLE_WIN to 2 * CB_IDLE_WIN uses; those past that are reset with VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT, which puts the
// driver's stream back on its first 80 KiB (tools/patch-radv-cs-shrink.py; without that patch the reset frees the recording's chunks and keeps the last one). A reset
// for each command buffer that stopped being used, once: nothing for the ones in use. Only command buffers of a slot whose last submission is done (slot_take) are
// reset, by the thread that resets them for recording. The parts' (chunk's x[]): the range to release, found at the slot's take on the replay thread, is released
// with the submission's first command buffer (sub_begin_cmds). The workers': pw_cb_used, below pw_n. g_cbi_rel: the releases; g_cbi_made: the parts' and workers'
// command buffers allocated (the EDEN_HOST_TABLES line, vka_host_tables_report)
enum { CB_IDLE_WIN = 16, CB_IDLE_SUBS = 256 };
static _Atomic uint64_t g_cbi_rel, g_cbi_made;
static int cb_idle_on(void) { return VKA_ENV("DM_VK_CB_IDLE", 1) != 0; }
static void cb_idle_release(VkCommandBuffer cb) {
    if (!cb) return;
    vk.vkResetCommandBuffer(cb, VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT);
    atomic_fetch_add_explicit(&g_cbi_rel, 1, memory_order_relaxed);
}
// EglantinePS5: one EDEN_HOST_TABLES line on stderr every DM_VK_HOST_TABLES_S seconds (10; 0 = none), at a present (vka_span_report): the host-side memory that grew
// through a long session (soakheap2), to see that it now levels off. Totals, not differences:
//   cs_streams, cs_held_kib: the driver's command streams alive (one a command buffer, and a few of its own) and the CPU memory of their words; cs_made: streams ever
//     made; cs_halved, cs_released: buffers halved at a reset / put back on 80 KiB by a release (tools/patch-radv-cs-shrink.py; cs=none: a driver without it)
//   cb_made, cb_idle_resets: the parts' and workers' command buffers allocated here (at most NSLOT * NCHUNK + PW_N * NSLOT * PW_NCB), and the releases (DM_VK_CB_IDLE)
//   dirty_spans, dirty_gone, dirty_kib, dirty_freed: the write tracker's live pools, the gone ones whose tables still wait, the tables' memory, the gone ones freed
//   prog_keys: the programs with keys / the slots of their table; sparse_pt: the sparse pools' page-table leaves (8 KiB each) / the most their pools can have
void eden_radv_private_radv_ps5_eden_cs_stats(uint64_t out[6]) __attribute__((weak));
void vka_host_tables_report(void) {
    static uint64_t last;
    const int every = VKA_ENV("DM_VK_HOST_TABLES_S", 10);
    const uint64_t now = now_ns();
    if (every <= 0 || (last && now - last < (uint64_t)every * 1000000000ull)) return;
    if (!last) { last = now; return; }   // (the first line a period after the first present)
    last = now;
    void nvn_tracking_stats(uint64_t out[4]); void nvn_prog_keys_stat(uint64_t *live, uint64_t *slots); void nvn_sparse_pt_stat(uint64_t *leaves, uint64_t *most);
    uint64_t cs[6] = {0}, sp[4] = {0}, pk = 0, pks = 0, lv = 0, lvm = 0; char c[160];
    if (eden_radv_private_radv_ps5_eden_cs_stats) {
        eden_radv_private_radv_ps5_eden_cs_stats(cs);
        snprintf(c, sizeof c, "cs_streams=%llu cs_held_kib=%llu cs_made=%llu cs_halved=%llu cs_released=%llu cs_shrink=%llu", (unsigned long long)cs[0], (unsigned long long)(cs[1] >> 10),
                 (unsigned long long)cs[2], (unsigned long long)cs[3], (unsigned long long)cs[4], (unsigned long long)cs[5]);
    } else snprintf(c, sizeof c, "cs=none");
    nvn_tracking_stats(sp); nvn_prog_keys_stat(&pk, &pks); nvn_sparse_pt_stat(&lv, &lvm);
    vka_errf("EDEN_HOST_TABLES %s cb_made=%llu cb_idle_resets=%llu cb_idle=%d dirty_spans=%llu dirty_gone=%llu dirty_kib=%llu dirty_freed=%llu prog_keys=%llu/%llu sparse_pt=%llu/%llu\n", c,
            (unsigned long long)atomic_load_explicit(&g_cbi_made, memory_order_relaxed), (unsigned long long)atomic_load_explicit(&g_cbi_rel, memory_order_relaxed), cb_idle_on(),
            (unsigned long long)sp[0], (unsigned long long)sp[1], (unsigned long long)(sp[2] >> 10), (unsigned long long)sp[3], (unsigned long long)pk, (unsigned long long)pks,
            (unsigned long long)lv, (unsigned long long)lvm);
}
// (the replay thread's) per slot: the most parts a submission took in this window of CB_IDLE_WIN uses of the slot and in the one before, one past the highest part
// that may hold a recording, and the uses in this window. The slot k was just taken; g_nx is still the last submission's part count, in the slot taken before
static uint8_t g_ci_cur[NSLOT], g_ci_prev[NSLOT], g_ci_hi[NSLOT], g_ci_win[NSLOT];
static void cb_idle_parts(unsigned k, uint8_t *lo, uint8_t *hi) {
    static int last = -1;
    if (last >= 0) { const uint8_t n = (uint8_t)(g_nx < NCHUNK ? g_nx : NCHUNK); if (n > g_ci_cur[last]) g_ci_cur[last] = n; if (n > g_ci_hi[last]) g_ci_hi[last] = n; }
    last = (int)k;
    if (++g_ci_win[k] < CB_IDLE_WIN) return;
    g_ci_win[k] = 0;
    const uint8_t keep = g_ci_cur[k] > g_ci_prev[k] ? g_ci_cur[k] : g_ci_prev[k];
    g_ci_prev[k] = g_ci_cur[k]; g_ci_cur[k] = 0;
    if (g_ci_hi[k] <= keep || !cb_idle_on()) return;
    *lo = keep; *hi = g_ci_hi[k]; g_ci_hi[k] = keep;
}
typedef struct { VkCommandBuffer cb; int ts, sq; uint32_t k, sq_base; int gg; uint8_t rel_lo, rel_hi; } begin_arg;   // gg (EglantinePS5): the pass-group queries reset too; rel_lo, rel_hi: the slot's parts [lo, hi) to release (DM_VK_CB_IDLE)
static void sub_begin_cmds(const void *a) {   // the submission's first command buffer reset and begun, its queries reset and the top timestamp (the replay thread, or the encoder's)
    begin_arg b; memcpy(&b, a, sizeof b);
    for (unsigned i = b.rel_lo; i < b.rel_hi && i < NCHUNK; i++) cb_idle_release(g_slot[b.k % NSLOT].x[i]);   // (EglantinePS5, DM_VK_CB_IDLE: allocated long before, by chunk)
    vk.vkResetCommandBuffer(b.cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkBeginCommandBuffer(b.cb, &bi);
    { void vka_enc_cb_begun(VkCommandBuffer); vka_enc_cb_begun(b.cb); }   // (EglantinePS5: the encoder's record of its bound pipeline starts over)
    if (b.ts) { qf.reset(b.cb, g_qp, b.k * QPS, QPS); qf.write(b.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_qp, b.k * QPS); }
    if (b.sq) qf.reset(b.cb, g_sqp, b.sq_base, SEGQ);
    if (b.gg) qf.reset(b.cb, g_ggp, b.k * GGQ, GGQ);
}
// EglantinePS5 (DM_VK_IMG_PIN, read once, default 1; 0 = as before): the DM_VK_PAR workers record their segments after this thread walked past them, and look their
// textures up then. So nothing that changes an image in place may run on this thread while a segment is queued or recording: a submission's start (the VRAM budget's
// eviction, vka_tex_prepare's re-uploads, sparse rebases and pool-table writes) waited for the workers only in par_sub_begin, after all of that (the workers' tails of the
// last submission overlapped it), and an image this thread remade (unscale, storage upgrade: their content copy recorded in this thread's part, which the queue runs after
// the worker's) was looked up by a worker recording an earlier segment, which then drew with or into the new image before its content was there. Both now wait for the
// workers first (vka_par_quiesce; the wait at a submission's start was there already, a few lines later). The thread that replays (vka_par_quiesce waits on it only)
// With DM_VK_PW_LAZY=1 the submission's start no longer waits for them as a whole (that wait was the one the lazy start took away): each of its steps that would let go
// of an image, remake one in place or rebase a sparse one waits for them first, and only when it has such work (vka_tex.c: the budget's eviction and the block
// compaction, vka_tex_budget; in vka_tex_prepare a sparse rebase, and an upload that first makes a scaled image its own size or gives a zero-shared one memory of its
// own: put off while the workers are busy, then done after vka_par_quiesce; write_tex's shader-image remakes wait as before). What the start does not wait for: re-uploads
// of an image's content (the image stays; recorded into this submission's command buffer, which the queue runs after every worker part of the last submission:
// submit_part's pw_drain, or the submit list. An ASTC one decoded on the GPU goes into the upload batch, which may reach the queue before the last submission's end: the
// wait here never ordered that), a sparse image's tiles bound again (the game's own mapping change; the binds reach the queue with the next submit, which the wait did not
// order either), pool-table writes (update-after-bind entries; for the emulator's own reasons a slot is written again only after an image swap or an eviction, which
// waited), the prefetch (new images only). g_pin_waits: vka_par_quiesce's waits (g_pin_sub0: their count at the submission's start)
static pthread_t g_rp_th; static int g_rp_th_set;
static int img_pin_on(void);
static int pw_lazy(void);
static void pw_idle(void);
static uint64_t g_pin_waits, g_pin_sub0, g_pin_sub;   // (the timers line, par_sub_begin: g_pin_sub counts the waits from a submission's start to par_sub_begin)
// EglantinePS5 (DM_VK_REL_DEFER, vka_tex.c): the last submission committed, and whether a segment of the one being replayed went to a worker (vka_rec_done)
static uint64_t g_last_commit; static int g_sub_gave;
static uint64_t ord_rec_cap(uint64_t f);   // (DM_VK_EVENT_ORDER)
uint64_t vka_rp_last_commit(void) { return g_last_commit; }
static void par_sub_end(void);
#include "vka_join.h"
void vka_rp_sub_begin(void) {
    vka_perf_thread(0); vka_ctl_sub(); vka_join_run();
    { uint64_t f = g_job_frame_set ? g_job_frame : g_frame; if (atomic_load(&g_fstart_f[f % 64]) != f) { atomic_store(&g_fstart[f % 64], now_ns()); atomic_store(&g_fstart_f[f % 64], f); } }
    g_npost = 0; g_nrc_ts = 0; g_cb = VK_NULL_HANDLE;
    vka_rp_sub_rc(NULL, 0, 0); rc_period(); dl_period();   // (EglantinePS5, DM_VK_RC_SUBMIT: the worker gives this submission's decisions after this; DM_VK_RC_STATS)
    g_rp_th = pthread_self(); g_rp_th_set = 1;
    if (img_pin_on() && !pw_lazy()) pw_idle();   // (EglantinePS5, DM_VK_IMG_PIN: the workers' last segments recorded before the budget and the prepare below touch images; see g_rp_th.
                                                  // DM_VK_PW_LAZY=1: only the steps below that change an image in place wait, vka_par_quiesce)
    g_pin_sub0 = g_pin_waits;
    if (!vka_par_busy() && ord_rec_cap(g_last_commit) > atomic_load(&vka_rec_done)) atomic_store(&vka_rec_done, ord_rec_cap(g_last_commit));   // (every segment of the last submission recorded)
    g_sub_gave = 0;
    if (!vka_init()) return;
    vka_fr_init();   // (EglantinePS5: DM_VK_FRAME_REC)
    if (__builtin_expect(vka_fr_live, 0)) { vka_fr_q = (int)S.serial; VKA_FR(FR_SUB, S.serial, 0); }
    vka_tex_sub_first();   // (EglantinePS5, DM_VK_REL_EARLY: the releases that are ready, before this submission looks anything up)
    { const uint64_t h0 = vka_hitch_begin(); vka_tex_budget(); vka_hitch_end(VKA_H_EVICT, h0, 0); }   // (EglantinePS5: the hitch report, vka.h)
    memset(&g_psy, 0, sizeof g_psy); g_qi = queue_of(S.serial); if (g_qn >= 0 && g_qshared >> g_qi & 1) g_qi = queue_move(g_qn);
    vka_gpu_floor();
    if (vka_hung()) { if (!vka_stopping()) VRED_ONCE("GPU hang: submissions from now on run their effects without the GPU"); return; }   // no command buffer: mtl_sub_commit takes the CPU path
    g_sub_draws0 = g_stat_draws; g_sub_ops0 = g_stat_ops; g_sub_skip0 = skipped_now(); g_sub_t0 = now_ns(); g_n_sub++;
    { uint64_t mtl_upload_bytes(void); g_sub_up0 = mtl_upload_bytes(); }
    { void vka_upload_kinds(uint64_t *, uint64_t *, uint64_t *); vka_upload_kinds(g_sub_k0[0], g_sub_k0[1], g_sub_k0[2]); }
    { void vka_astc_steps(uint64_t *); void mtl_create_ns(uint64_t *, uint64_t *); void vka_up_stats(uint64_t *, uint64_t *, double *);
      vka_astc_steps(g_sub_a0); mtl_create_ns(NULL, &g_sub_pso0); vka_up_stats(NULL, NULL, &g_sub_uw0); }
    { void vka_up_steps(uint64_t *); vka_up_steps(g_sub_u0); }
    { void vka_astc_repeats(uint64_t *, uint64_t *); vka_astc_repeats(&g_sub_r0[0], &g_sub_r0[1]); }
    { void vka_tex_new_steps(uint64_t *); vka_tex_new_steps(g_sub_tg0); }
    { void vka_imem_alloc_steps(uint64_t *); vka_imem_alloc_steps(g_sub_im0); }
    { void vka_tex_ages(uint64_t *); vka_tex_ages(g_sub_age0); }
    if (!g_pool) {
        VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
        VkCommandBuffer cbs[NSLOT];
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = NSLOT};
        if (vk.vkCreateCommandPool(V.dev, &pi, NULL, &g_pool) || ((ai.commandPool = g_pool), vk.vkAllocateCommandBuffers(V.dev, &ai, cbs))) { VRED("submission command buffers not made"); g_pool = VK_NULL_HANDLE; return; }
        for (int i = 0; i < NSLOT; i++) g_slot[i].cb = cbs[i];
    }
    const uint64_t h0 = vka_hitch_begin();   // (EglantinePS5: the hitch report's slot wait, vka.h)
    unsigned k = slot_take();
    vka_hitch_end(VKA_H_SLOT, h0, 0);
    if (g_slot_ts[k]) gpu_slot_done(k);
    uint64_t done = vka_done();
    for (unsigned i = 0; i < NSLOT; i++) if (g_slot_ts[i] && g_slot[i].fence <= done) gpu_slot_done(i);
    gg_eval();   // (EglantinePS5, DM_VK_GG_JUMP_N)
    g_cb = g_slot[k].cb;
    vka_async_sub = async_on();
    if (!vka_async_sub) vka_sub_sync();   // (EglantinePS5: an asynchronous commit before may still be on the encoder, in this pool; DM_VK_SUBMIT_LIST: or its steps in the list)
    begin_arg ba = {g_cb, 0, 0, k, 0, 0, 0, 0};
    cb_idle_parts(k, &ba.rel_lo, &ba.rel_hi);   // (EglantinePS5, DM_VK_CB_IDLE: the slot's parts no submission took lately)
    g_gg_slot = -1; g_gg_n[k] = 0;
    if (ts_init()) {
        ba.ts = 1;
        g_slot_frame[k] = g_frame; g_slot_ts[k] = 1; g_slot_parts[k] = 1; gpu_tag_begin(g_frame);
        g_sq_n = 0; g_sq_base = (int)k * SEGQ;
        if (seg_ts() && !g_sqp) {
            VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = NSLOT * SEGQ};
            if (qf.create(V.dev, &ci, NULL, &g_sqp)) { g_sqp = VK_NULL_HANDLE; g_seg = 0; VRED("segment timestamps: no query pool: one time for the whole submission"); }
            g_sq_get = qf.get; g_sq_ns = g_ts_ns;
        }
        if (g_sqp) { ba.sq = 1; ba.sq_base = (uint32_t)g_sq_base; }
        g_slot_q[k] = (uint8_t)gq_index(S.serial);
        if (gg_on() && !g_ggp) {   // (EglantinePS5, DM_VK_GPU_GROUPS)
            VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = NSLOT * GGQ};
            if (qf.create(V.dev, &ci, NULL, &g_ggp)) { g_ggp = VK_NULL_HANDLE; g_gg = 0; VRED("pass-group timestamps: no query pool (DM_VK_GPU_GROUPS off)"); }
            else VLOG("GPU time by pass group (DM_VK_GPU_GROUPS=1): a timestamp where each pass opens and ends (outside passes, passes >= 3000 / 1600 / 800 / 400 wide, smaller)");
        }
        if (g_ggp && gg_on()) { ba.gg = 1; g_gg_slot = (int)k; }
    }
    if (!vka_async_sub || !vka_enc_post(sub_begin_cmds, &ba, sizeof ba)) { vka_async_sub = 0; vka_sub_sync(); sub_begin_cmds(&ba); }
    vka_sub_list = vka_async_sub && sl_env() && !V.multi;   // (EglantinePS5, DM_VK_SUBMIT_LIST)
    if (vka_sub_list && !atomic_load_explicit(&g_sl_kick, memory_order_relaxed) && st_env()) st_up();   // (DM_VK_SUBMIT_THREAD: before the list's first step; not started: the encoder takes the list)
    if (vka_sub_list && !atomic_exchange(&g_sl_kick, 1) && !atomic_load(&vka_sl_own))   // (the flag: set before any segment of this submission goes to a worker)
        VLOG("submit list (DM_VK_SUBMIT_LIST=1): the encoder thread sends the parts from an ordered list and does not wait for the workers' parts");
    vka_gp_sub_begin(g_cb, g_frame);
    vka_gpu_probe_tick();   // (EglantinePS5, DM_VK_GPU_PROBE: once a second, into the upload batch)
    if (vka_async_sub) vka_enc_start_async(g_cb); else vka_enc_start(g_cb);
    vka_barrier(g_cb);   // the host's writes to guest memory before this submission (made available by the submit), and earlier submissions' writes
    const vka_ostep os = vka_o_begin(VKA_A_TEXPASS);   // (EglantinePS5: the hitch line's "other" by part; the uploads in it are "uploads")
    vka_tex_prepare(g_cb);
    vka_barrier(g_cb);   // the re-uploads of CPU-written textures before the submission's draws read them
    if (__builtin_expect(vka_fr_live, 0)) vka_fr_sample(g_cb);   // (EglantinePS5: DM_VK_FRAME_REC)
    {   // EglantinePS5: the texture prefetch, once a frame (vka_tex.c vka_tex_prefetch)
        static uint64_t pf_frame = ~0ull; void vka_tex_prefetch(VkCommandBuffer);
        if (g_frame != pf_frame) { pf_frame = g_frame; vka_tex_prefetch(g_cb); }
    }
    vka_o_end(VKA_A_TEXPASS, os);
    vka_draw_sub_begin(g_cb, k);
    { void par_sub_begin(VkCommandBuffer cb, unsigned slot); par_sub_begin(g_cb, k); }   // (EglantinePS5: the second instance's slot, DM_VK_PAR)
    { void vka_pso_pause(int on); vka_pso_pause(0); }   // the game submits: resumed (mtl_drain paused the pipeline threads)
    g_chunk_draws = VKA_ENV("DM_VK_CHUNK", 300);   // live: from the next submission (EglantinePS5: 300, was 600: the GPU starts a frame sooner; 2P window acquire waits 12 -> under 2 ms a frame)
    g_nx = 0; g_chunk_d0 = g_stat_draws;
    g_chunk_t0 = g_sub_t0; g_chunk_ops = 0; g_early_n = 0;
}

// Lichii: nvnQueueWaitSync on a fence of another NVN queue. That submission was replayed before this one (the worker's FIFO); on another Vulkan queue, this submission's
// first part waits for its timeline value (waits on one queue merged). Not found (one queue, it ran on the CPU, or more than FQ_RING fences ago): nothing to wait for on the
// GPU. Nor when other NVN queues share this submission's Vulkan queue: the fence's submission may wait for an event one of them signals behind this wait there, which
// would never run
void vka_rp_sub_wait(uint64_t fence) {
    int q; VkSemaphore s; uint64_t v;
    if (!g_cb || g_qshared >> g_qi & 1 || !vka_fence_queue(fence, &q, &s, &v) || q == g_qi) return;
    for (uint32_t i = 0; i < g_psy.nw; i++) if (g_psy.ws[i] == s) { if (g_psy.wv[i] < v) g_psy.wv[i] = v; return; }
    if (g_psy.nw < PWS) { g_psy.ws[g_psy.nw] = s; g_psy.wv[g_psy.nw++] = v; } else VRED_ONCE("more than %d waits in one part", PWS);
}

// ---------- EglantinePS5 (DM_VK_FTL): the frame timeline ----------
// DM_VK_FTL (read once, default 1; 0 = off; measurement only, a TSC read a stamp): per fence, when the game committed its submission (vka_worker.c mtl_sub_commit),
// the replay thread began and ended it (worker_main), the DM_VK_PAR workers recorded its last segment (pw_main), the encoder reached its end (commit_async; the
// replay thread without the asynchronous commit) and began its last submit (after the wait for the worker parts before it and their submits), and (vka_fence_times)
// when it was queued and published done; per present, the presenting queue's fence (the one the next window acquire's sync waits for, nvn_window.c) and the
// game's time. Each of the game's sync waits that blocked (nvn_dispatch.c) is split by where its fence was meanwhile; each frame's legs, from the game's commit of
// the presenting queue's last submission to that fence's completion, are summed; every 300 presents a line (the replay thread, vka_ftl_frame)
enum { FTL_N = 4096, FTL_P = 512 };
typedef struct { uint64_t fence, sub, rb, re, w, enc, s, tk, pres, waited; uint32_t nh, woke; } ftl_rec;   // (stamps: now_ns; 0 = not stamped. EglantinePS5: nh, its command
                                                                                                    // handles; woke: the replay thread slept when it came, vka_worker.c)
static ftl_rec g_ftl[FTL_N];
static struct { uint64_t tk, fence, t, gap, wait, per; } g_ftp[FTL_P];   // per present ticket (the game's thread)
static _Atomic uint64_t g_ftl_wait_acc, g_ftl_last_tk;   // the game's sync waits since its last present; its last present's ticket
enum { FW_LEGS = 9 };   // the waits' split: replay busy before the fence's submission, replay recording it, workers' tail, encoder behind, the worker parts before the
                        // last part (waits and their submits), the last submit, GPU (and the completion thread), published until the game saw it, not split
static _Atomic uint64_t g_fw_leg[FW_LEGS], g_fw_n, g_fw_lag[4], g_fw_after_ns, g_fw_after_n;
static int ftl_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_FTL", 1) != 0; return v; }
#define FTL_LD(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define FTL_ST(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELAXED)
static ftl_rec *ftl_of(uint64_t f) { if (!f || !ftl_on()) return NULL; ftl_rec *r = &g_ftl[f % FTL_N]; return __atomic_load_n(&r->fence, __ATOMIC_ACQUIRE) == f ? r : NULL; }
void vka_ftl_sub(uint64_t f) {   // (the game's thread, vka_worker.c) the fence reserved for a submission the game committed: its record starts
    if (!f || !ftl_on()) return;
    ftl_rec *r = &g_ftl[f % FTL_N];
    FTL_ST(r->fence, 0); FTL_ST(r->rb, 0); FTL_ST(r->re, 0); FTL_ST(r->w, 0); FTL_ST(r->enc, 0); FTL_ST(r->s, 0); FTL_ST(r->tk, 0); FTL_ST(r->pres, 0); FTL_ST(r->waited, 0);
    FTL_ST(r->nh, 0); FTL_ST(r->woke, 0);
    FTL_ST(r->sub, now_ns());
    __atomic_store_n(&r->fence, f, __ATOMIC_RELEASE);
}
void vka_ftl_replay(uint64_t f, uint64_t t0, uint64_t t1, int woke, int nh) {   // (the replay thread)
    ftl_rec *r = ftl_of(f); if (r) { FTL_ST(r->rb, t0); FTL_ST(r->re, t1); FTL_ST(r->nh, (uint32_t)nh); FTL_ST(r->woke, (uint32_t)(woke != 0)); } }
static void ftl_worker(uint64_t f, uint64_t t) {   // (a DM_VK_PAR worker) a segment of f's submission recorded at t
    ftl_rec *r = ftl_of(f); if (!r) return;
    uint64_t o = FTL_LD(r->w);
    while (o < t && !__atomic_compare_exchange_n(&r->w, &o, t, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
static void ftl_enc(uint64_t f) { ftl_rec *r = ftl_of(f); if (r) FTL_ST(r->enc, now_ns()); }   // (the encoder thread) the submission's end reached
static void ftl_s(uint64_t f, uint64_t t) { ftl_rec *r = ftl_of(f); if (r && !FTL_LD(r->s)) FTL_ST(r->s, t); }   // its last submit begins (every part before it on the queue)
void vka_ftl_present(uint64_t tk, uint64_t f, double period_s) {   // (the game's thread, vka_worker.c mtl_present) present tk, its presenting queue's fence f
    if (!ftl_on()) return;
    static uint64_t last;
    const uint64_t t = now_ns();
    typeof(g_ftp[0]) *p = &g_ftp[tk % FTL_P];
    p->fence = f; p->t = t; p->gap = last && t > last ? t - last : 0; p->wait = atomic_exchange_explicit(&g_ftl_wait_acc, 0, memory_order_relaxed);
    p->per = period_s > 0 ? (uint64_t)(period_s * 1e9) : 16666667ull;
    __atomic_store_n(&p->tk, tk, __ATOMIC_RELEASE);
    last = t;
    ftl_rec *r = ftl_of(f);
    if (r && !FTL_LD(r->tk)) { FTL_ST(r->pres, t); FTL_ST(r->tk, tk); }
    atomic_store_explicit(&g_ftl_last_tk, tk, memory_order_relaxed);
}
// The stamps of f's record as ordered boundaries (each at least the one before; one not stamped takes the one before): replay began, replay ended, workers' last
// segment, the encoder at the end, the last submit began, queued, done
static void ftl_bounds(const ftl_rec *r, uint64_t q, uint64_t d, uint64_t e[7]) {
    const uint64_t st[7] = {FTL_LD(r->rb), FTL_LD(r->re), FTL_LD(r->w), FTL_LD(r->enc), FTL_LD(r->s), q, d};
    uint64_t cur = FTL_LD(r->sub);
    for (int k = 0; k < 7; k++) { if (st[k] > cur) cur = st[k]; e[k] = cur; }
}
// (nvn_dispatch.c, the game's threads) a sync wait on fence f blocked from t0 to t1 (acq: a window acquire's)
void mtl_ftl_wait(uint64_t f, uint64_t t0, uint64_t t1, int acq) {
    (void)acq;
    if (!ftl_on() || t1 <= t0) return;
    atomic_fetch_add_explicit(&g_ftl_wait_acc, t1 - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_fw_n, 1, memory_order_relaxed);
    ftl_rec *r = ftl_of(f); uint64_t q = 0, d = 0;
    if (r) vka_fence_times(f, &q, &d);
    if (!r || !d || d > t1) { atomic_fetch_add_explicit(&g_fw_leg[FW_LEGS - 1], t1 - t0, memory_order_relaxed); atomic_fetch_add_explicit(&g_fw_lag[3], 1, memory_order_relaxed); return; }
    __atomic_fetch_add(&r->waited, t1 - t0, __ATOMIC_RELAXED);
    uint64_t e[7]; ftl_bounds(r, q, d, e);
    uint64_t lo = t0;
    for (int k = 0; k < 7; k++) { const uint64_t b = e[k] < t0 ? t0 : e[k] > t1 ? t1 : e[k]; if (b > lo) { atomic_fetch_add_explicit(&g_fw_leg[k], b - lo, memory_order_relaxed); lo = b; } }
    if (t1 > lo) atomic_fetch_add_explicit(&g_fw_leg[7], t1 - lo, memory_order_relaxed);
    const uint64_t tk = FTL_LD(r->tk), last = atomic_load_explicit(&g_ftl_last_tk, memory_order_relaxed);
    const int lag = !tk ? 3 : last <= tk ? 0 : last - tk == 1 ? 1 : 2;
    atomic_fetch_add_explicit(&g_fw_lag[lag], 1, memory_order_relaxed);
    const uint64_t pr = FTL_LD(r->pres);
    if (tk && pr && t0 > pr) { atomic_fetch_add_explicit(&g_fw_after_ns, t0 - pr, memory_order_relaxed); atomic_fetch_add_explicit(&g_fw_after_n, 1, memory_order_relaxed); }
}
static void ftl_defer_stats(double fr, char *b, size_t n);   // (DM_VK_PW_DEFER, below pw_drain_batch)
static void par_deep_line(uint64_t tk);   // (EglantinePS5, DM_VK_PAR_DEEP: its line every 600 presents, above par_run)
// (the replay thread, worker_main at each present job) the frame presented 4 presents before tk summed (its fence is done by then, or it is counted as not done);
// at every 300th present the line
void vka_ftl_frame(uint64_t tk) {
    par_deep_line(tk);   // (EglantinePS5, DM_VK_PAR_DEEP; with DM_VK_FTL=0 too)
    if (!ftl_on()) return;
    enum { FL = 8 };   // legs from the game's commit: replay queue, replay recording, workers' tail, encoder, worker parts before the last, last submit, GPU; and present to done
    static double sum[FL], late_lost, late_w_lost, late_w_wait, pres_off, worst_pd, worst_leg[FL]; static uint64_t nf, nnd, nwaited, nlate, nlate_w, nall, worst_tk, f0;
    static double woke_ms, nh_sum; static uint64_t nwoke;   // (EglantinePS5: "replay began" of the frames whose job came while the replay thread slept; their handles)
    if (tk > 4) {
        const uint64_t k = tk - 4; typeof(g_ftp[0]) *p = &g_ftp[k % FTL_P];
        if (__atomic_load_n(&p->tk, __ATOMIC_ACQUIRE) == k) {
            nall++;
            const uint64_t per = p->per ? p->per : 16666667ull;
            if (p->gap > per + per / 20) { nlate++; late_lost += (double)(p->gap - per); if (p->wait) { nlate_w++; late_w_lost += (double)(p->gap - per); late_w_wait += (double)p->wait; } }
            ftl_rec *r = ftl_of(p->fence); uint64_t q = 0, d = 0;
            if (r) vka_fence_times(p->fence, &q, &d);
            if (r && d && FTL_LD(r->sub) && d >= FTL_LD(r->sub)) {
                uint64_t e[7]; ftl_bounds(r, q, d, e);
                double leg[FL]; uint64_t lo = FTL_LD(r->sub);
                for (int i = 0; i < 7; i++) { leg[i] = (double)(e[i] - lo); lo = e[i]; }
                leg[7] = d > p->t ? (double)(d - p->t) : 0.0;
                for (int i = 0; i < FL; i++) sum[i] += leg[i];
                if (FTL_LD(r->woke)) { nwoke++; woke_ms += leg[0]; }
                nh_sum += (double)FTL_LD(r->nh);
                pres_off += p->t > FTL_LD(r->sub) ? (double)(p->t - FTL_LD(r->sub)) : 0.0;
                nf++; nwaited += FTL_LD(r->waited) != 0;
                if (leg[7] > worst_pd) { worst_pd = leg[7]; worst_tk = k; memcpy(worst_leg, leg, sizeof leg); }
            } else nnd++;
        }
    }
    if (!f0) f0 = tk;
    if (tk % 300 || tk == f0) return;
    const double fr = (double)(tk - f0); f0 = tk;
    uint64_t w[FW_LEGS], lag[4], an, ans, wn;
    for (int i = 0; i < FW_LEGS; i++) w[i] = atomic_exchange_explicit(&g_fw_leg[i], 0, memory_order_relaxed);
    for (int i = 0; i < 4; i++) lag[i] = atomic_exchange_explicit(&g_fw_lag[i], 0, memory_order_relaxed);
    an = atomic_exchange_explicit(&g_fw_after_n, 0, memory_order_relaxed); ans = atomic_exchange_explicit(&g_fw_after_ns, 0, memory_order_relaxed);
    wn = atomic_exchange_explicit(&g_fw_n, 0, memory_order_relaxed);
    const double m = nf ? 1e6 * (double)nf : 1.0;
    char df[1100]; ftl_defer_stats(fr, df, sizeof df);
    { const size_t l = strlen(df);   // (EglantinePS5) of "replay began": the frames whose job came while the replay thread slept (its wake), the others queued behind earlier jobs
      snprintf(df + l, sizeof df - l, "; replay began: %llu frames came to a sleeping replay thread (%.2f ms from the commit), %llu behind earlier jobs (%.2f); command handles a submission %.1f",
               (unsigned long long)nwoke, nwoke ? woke_ms / 1e6 / (double)nwoke : 0.0, (unsigned long long)(nf - nwoke), nf > nwoke ? (sum[0] - woke_ms) / 1e6 / (double)(nf - nwoke) : 0.0,
               nf ? nh_sum / (double)nf : 0.0); }
    VLOG("frame timeline (DM_VK_FTL=1) up to present %llu, %llu frames (%llu with their fence not done or unknown), ms from the game's commit of the presenting queue's last submission, "
         "means: replay began %.2f, recorded it %.2f more, workers' last part %.2f more, encoder at its end %.2f more, worker parts before the last part %.2f more, the last submit %.2f "
         "more, done %.2f more (present %.2f after the commit; present to done %.2f); %llu of the frames waited on by the game; the longest present to done %.1f ms at present %llu "
         "(%.1f / %.1f / %.1f / %.1f / %.1f / %.1f / %.1f)%s",
         (unsigned long long)tk, (unsigned long long)nf, (unsigned long long)nnd, sum[0] / m, sum[1] / m, sum[2] / m, sum[3] / m, sum[4] / m, sum[5] / m, sum[6] / m, pres_off / m, sum[7] / m,
         (unsigned long long)nwaited, worst_pd / 1e6, (unsigned long long)worst_tk, worst_leg[0] / 1e6, worst_leg[1] / 1e6, worst_leg[2] / 1e6, worst_leg[3] / 1e6, worst_leg[4] / 1e6,
         worst_leg[5] / 1e6, worst_leg[6] / 1e6, df);
    const double k = 1e6 * fr;
    VLOG("frame timeline: the game's sync waits %.2f a frame, %.2f ms a frame, on the frame presented last %llu, the one before %llu, older %llu, not split %llu; they began %.2f ms "
         "after that frame's present; where the fence was meanwhile, ms a frame: replay busy before its submission %.2f, replay recording it %.2f, workers' tail %.2f, encoder behind %.2f, "
         "worker parts before its last part %.2f, its last submit %.2f, GPU %.2f, published until the game saw it %.2f, not split %.2f; late presents (over 1.05 periods) %llu of %llu, "
         "%.2f ms a frame late, %llu of them with a sync wait (%.2f ms a frame late, their waits %.2f)",
         wn / fr, (w[0] + w[1] + w[2] + w[3] + w[4] + w[5] + w[6] + w[7] + w[8]) / k, (unsigned long long)lag[0], (unsigned long long)lag[1], (unsigned long long)lag[2], (unsigned long long)lag[3],
         an ? (double)ans / 1e6 / (double)an : 0.0, w[0] / k, w[1] / k, w[2] / k, w[3] / k, w[4] / k, w[5] / k, w[6] / k, w[7] / k, w[8] / k,
         (unsigned long long)nlate, (unsigned long long)nall, late_lost / k, (unsigned long long)nlate_w, late_w_lost / k, late_w_wait / k);
    memset(sum, 0, sizeof sum); late_lost = late_w_lost = late_w_wait = pres_off = worst_pd = 0; memset(worst_leg, 0, sizeof worst_leg);
    nf = nnd = nwaited = nlate = nlate_w = nall = worst_tk = 0; woke_ms = nh_sum = 0; nwoke = 0;
}

// A long submission goes to the queue in parts, so the GPU starts on its first passes while the rest is recorded: before the first pass after DM_VK_CHUNK draws (default
// 300; 0 = one part) of the part in progress, the part is ended and submitted without a signal, and the submission goes on in the slot's next command buffer. The parts run
// in order on the one queue, and the barriers recorded in a part cover what later parts do (submission order); only the last part signals the submission's fence.
// On the Adreno 840 phone, a digging game's level recorded ~45 ms a frame before its GPU work (~30 ms) began, and the game waited for that frame's fence (@sync_ms ~64)
// (EglantinePS5: the parts' submits, the workers' parts' and the submissions' ends, and their time with the wait for the queue lock, on whichever thread makes them:
// the replay thread without the encoder, the encoder thread, or the submit thread, DM_VK_SUBMIT_THREAD. The line: par_sub_begin)
static _Atomic uint64_t g_sraw_ns, g_sraw_n;
static _Atomic uint64_t g_sbatch_n, g_sbatch_parts;   // (DM_VK_SUBMIT_BATCH: the submits that took several parts, and their parts; sl_batch)
static _Atomic uint64_t g_st_sleeps, g_st_wp_ns;   // (DM_VK_SUBMIT_THREAD: the submit thread's sleeps; its time without a step to take while a worker's part was at the list's head)
static VkResult submit_raw(int queue, VkCommandBuffer cb, uint64_t fence, const part_sync *sy) {
    VkPipelineStageFlags st[PWS]; for (uint32_t i = 0; i < PWS; i++) st[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const uint64_t t0 = now_ns();
    if (fence) ftl_s(fence, t0);   // (DM_VK_FTL)
    const VkResult r = vka_submit_q(queue, cb, fence, sy->nw, sy->ws, sy->wv, st, sy->ns, sy->ss, sy->sv);
    atomic_fetch_add_explicit(&g_sraw_ns, now_ns() - t0, memory_order_relaxed); atomic_fetch_add_explicit(&g_sraw_n, 1, memory_order_relaxed);
    return r;
}
static void pw_drain(void);
static int pw_drain_batch(VkCommandBuffer *cbs, int max, int queue);
// EglantinePS5 (DM_VK_PW_BATCH, live, default 1; 0 = a submit each, as before): the worker parts queued before this part (pw_drain) go to the queue with it in one
// vkQueueSubmit, their command buffers first, in their order (one submission: the queue runs them in that order, as it ran the submits one after another). A worker
// part only ever went at the next part's submit, after its wait for the worker, so none goes later than before; the part goes ~0.1 ms a worker part sooner. A submit
// on the console is the driver's copy and cache flush of the words and one sceAgcDriverSubmitDcb, in which the thread sleeps ~0.1 ms whatever the part's size
// (vka_sub_drain's sl_batch, DM_VK_SUBMIT_BATCH): the 2P race made 25-30 submits a frame on the encoder thread (3.0-3.3 ms of its 13-15 ms busy), 9-10 of them
// workers' parts. Worker parts already recorded go together; one whose worker is not done yet sends those first, then is waited for (the GPU never waits for the
// batch). A part with waits or signals of its own (several queues: events) goes by itself after them, as does every part on another queue
static int pw_defer(VkCommandBuffer cb, int queue);
static VkResult submit_part(int queue, VkCommandBuffer cb, uint64_t fence, const part_sync *sy) {
    if (!fence && !sy->nw && !sy->ns && pw_defer(cb, queue)) return VK_SUCCESS;   // (EglantinePS5, DM_VK_PW_DEFER: queued behind a worker's part not recorded yet)
    if (VKA_ENV("DM_VK_PW_BATCH", 1) <= 0) {
        pw_drain();   // (EglantinePS5, DM_VK_PAR=2: the worker parts recorded before this part go first, in order)
        return submit_raw(queue, cb, fence, sy);
    }
    enum { NB = 32 };
    VkCommandBuffer cbs[NB + 1];
    const int n = pw_drain_batch(cbs, NB, queue);   // (the worker parts before this part, all recorded; those that could not join it are on the queue already)
    if (!n) return submit_raw(queue, cb, fence, sy);
    if (sy->nw || sy->ns) {   // (its own waits or signals would hold the worker parts too: they go first, by themselves)
        const uint64_t t0 = now_ns();
        const VkResult rw = vka_submit_qn(queue, (uint32_t)n, cbs, 0);
        atomic_fetch_add_explicit(&g_sraw_ns, now_ns() - t0, memory_order_relaxed); atomic_fetch_add_explicit(&g_sraw_n, 1, memory_order_relaxed);
        if (n > 1) { atomic_fetch_add_explicit(&g_sbatch_n, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_sbatch_parts, (uint64_t)n, memory_order_relaxed); }
        if (rw && !vka_stopping()) { static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 4) VRED("parallel translation: %d worker parts in one submit: %d", n, rw); }
        return submit_raw(queue, cb, fence, sy);
    }
    cbs[n] = cb;
    const uint64_t t0 = now_ns();
    if (fence) ftl_s(fence, t0);   // (DM_VK_FTL)
    const VkResult r = vka_submit_qn(queue, (uint32_t)n + 1, cbs, fence);
    atomic_fetch_add_explicit(&g_sraw_ns, now_ns() - t0, memory_order_relaxed); atomic_fetch_add_explicit(&g_sraw_n, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_sbatch_n, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_sbatch_parts, (uint64_t)n + 1, memory_order_relaxed);
    if (r && !vka_stopping()) { static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 4) VRED("parallel translation: %d worker parts and the part after them in one submit: %d", n, r); }
    return r;
}
static void commit_queued(uint64_t fence, VkResult r, void *ops, int n);
static void part_submit(const void *a) {   // the part ends and goes to the queue (on the encoder thread when it is on)
    part_arg pa; memcpy(&pa, a, sizeof pa); VkCommandBuffer cb = pa.cb;
    if (pa.q != UINT32_MAX) qf.write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_qp, pa.q);
    VkResult r = vk.vkEndCommandBuffer(cb);
    if (!r) r = submit_part(pa.queue, cb, pa.fence, &pa.sy);
    if (r && !vka_stopping()) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("part of a submission: %d", r); }   // (Lichii: refused after vka_stop)
    if (pa.fence) commit_queued(pa.fence, r, pa.ops, pa.n);   // (EglantinePS5, DM_VK_SYNC_SPLIT: a fence sync's own fence, handed to the completion thread)
}
static void part_begin(const void *a) {
    part_arg pa; memcpy(&pa, a, sizeof pa); VkCommandBuffer cb = pa.cb;
    vk.vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkBeginCommandBuffer(cb, &bi);
    { void vka_enc_cb_begun(VkCommandBuffer); vka_enc_cb_begun(cb); }
    if (pa.q != UINT32_MAX) qf.write(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_qp, pa.q);
}
// ---------- EglantinePS5 (DM_VK_SUBMIT_LIST): the ordered submit list ----------
// With the asynchronous commit the encoder thread ended each part and submitted it, and before a part it waited in pw_drain for the workers' parts recorded before it
// (DM_VK_PAR=2: 10-15 ms of its 25-34 ms a frame in a 4-player race). With the list the replay thread puts each step that goes to the queue in an ordered list as it
// records: its parts (PART, chunk), the workers' parts (WPART, pw_give), the submission's end (COMMIT, commit_async_post) and the calls that must follow what was queued
// before (CALL, vka_sub_call: a present's fill, the fence of a submission without the GPU). The encoder's closures only end a part (its bottom timestamp and
// vkEndCommandBuffer: sl_end) and mark it ready; the encoder thread takes the list from its head between the ring's records and before it sleeps (vka_sub_drain), each
// step once ready (a worker's part once the worker recorded it and sent its upload batch, pw_main), and never waits for one: a worker that finishes, and the replay
// thread when it adds a step, wake it if it sleeps (vka_enc_kick). The upload batches keep their place: the replay thread sends them before it adds the parts that
// follow them, a worker before its part counts as done. Single producer (the replay thread), single consumer (the encoder thread); whatever needs every step on the
// queue waits for the list to empty (vka_sub_sync)
enum { SL_N = 512, SL_ARG = 192 };
enum { SL_PART = 1, SL_WPART, SL_COMMIT, SL_CALL };
typedef struct {
    int kind, queue, w, n;   // w: a WPART's worker; n: a COMMIT's ops
    _Atomic int ready;       // PART, COMMIT: its command buffer ended (sl_end, on the encoder thread)
    VkResult r;              // PART, COMMIT: vkEndCommandBuffer's result
    VkCommandBuffer cb; uint64_t gen, fence; void *ops; part_sync sy;   // gen: a WPART's job (ready once the worker's done_gen reaches it)
    void (*fn)(const void *); void *heap; _Alignas(16) uint8_t arg[SL_ARG];   // CALL: fn(heap ? heap : arg)
} sl_ent;
static sl_ent g_sl[SL_N];
_Alignas(64) _Atomic uint64_t vka_sl_head;   // steps taken (the encoder thread)
_Alignas(64) _Atomic uint64_t vka_sl_tail;   // steps added (the replay thread)
static uint64_t g_sl_t;                      // (the replay thread's copy of the tail)
static _Alignas(64) _Atomic int g_sl_waiting;   // the replay thread waits in sl_wait
static pthread_mutex_t g_sl_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_sl_cv = PTHREAD_COND_INITIALIZER;
static int sl_empty_here(void) { return atomic_load_explicit(&vka_sl_head, memory_order_acquire) == g_sl_t; }   // (the replay thread) every step added taken
int vka_sub_empty(void) { return atomic_load_explicit(&vka_sl_head, memory_order_acquire) == atomic_load_explicit(&vka_sl_tail, memory_order_acquire); }   // (any thread: the shutdown)
static inline void sl_pause(void) {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#endif
}
// (the replay thread) Until the encoder took the list up to want: what makes its steps ready handed over (the ring published), a short spin, then a wait the encoder ends
static void sl_wait(uint64_t want) {
    if (atomic_load_explicit(&vka_sl_head, memory_order_acquire) >= want) return;
    vka_enc_flush(); sl_kick();
    const uint64_t t0 = now_ns();
    for (int i = 0;; i++) {   // the encoder is usually close behind: ~0.1 ms
        if (atomic_load_explicit(&vka_sl_head, memory_order_acquire) >= want) return;
        sl_pause();
        if ((i & 63) == 63 && now_ns() - t0 > 100000) break;
    }
    // The flag is set before the head is read again, and the encoder stores the head before it reads the flag (each with a full fence between): one of the two sees the
    // other. The encoder wakes under the lock, which this thread holds from its check until the wait releases it: the wake cannot fall between them
    pthread_mutex_lock(&g_sl_mu);
    atomic_store(&g_sl_waiting, 1);
    atomic_thread_fence(memory_order_seq_cst);
    int said = 0;
    while (atomic_load(&vka_sl_head) < want) {
        struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl); dl.tv_nsec += 2000000; if (dl.tv_nsec >= 1000000000) { dl.tv_sec++; dl.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&g_sl_cv, &g_sl_mu, &dl);   // (bounded: checks again)
        sl_kick();   // (a safety net: the list is checked again)
        if (!said && now_ns() - t0 > 500000000ull) { said = 1; VRED("submit list: the replay thread has waited %.1f s for the encoder (steps taken %llu, waited for %llu, added %llu)",
            (now_ns() - t0) / 1e9, (unsigned long long)atomic_load(&vka_sl_head), (unsigned long long)want, (unsigned long long)g_sl_t); }
    }
    atomic_store(&g_sl_waiting, 0);
    pthread_mutex_unlock(&g_sl_mu);
}
// (the replay thread) A step added: the caller sets its fields between sl_new and sl_push
static sl_ent *sl_new(int kind) {
    if (g_sl_t - atomic_load_explicit(&vka_sl_head, memory_order_acquire) >= SL_N) sl_wait(g_sl_t - SL_N + 1);   // (full: room once the encoder took the oldest)
    sl_ent *e = &g_sl[g_sl_t % SL_N];
    e->kind = kind; atomic_store_explicit(&e->ready, 0, memory_order_relaxed); e->r = VK_SUCCESS; e->fn = NULL; e->heap = NULL;
    return e;
}
static uint64_t sl_push(void) {   // the step handed over (its index); the encoder woken if it sleeps (the step may be ready now: a CALL, a worker's part already recorded)
    const uint64_t i = g_sl_t++;
    atomic_store_explicit(&vka_sl_tail, g_sl_t, memory_order_release);
    sl_kick();
    return i;
}
typedef struct { uint64_t i; uint32_t q; } sl_end_arg;   // the step; its bottom timestamp's query (UINT32_MAX: none)
static void sl_end(const void *a) {   // (the encoder thread, in order with the calls) a PART's or COMMIT's command buffer ended: ready for the queue
    sl_end_arg x; memcpy(&x, a, sizeof x); sl_ent *e = &g_sl[x.i % SL_N];
    if (e->kind == SL_COMMIT) ftl_enc(e->fence);   // (DM_VK_FTL)
    if (x.q != UINT32_MAX) qf.write(e->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_qp, x.q);
    e->r = vk.vkEndCommandBuffer(e->cb);
    atomic_store_explicit(&e->ready, 1, memory_order_release);
    if (atomic_load_explicit(&vka_sl_own, memory_order_relaxed)) st_kick();   // (DM_VK_SUBMIT_THREAD: the part can go to the queue)
}
// (the replay thread) Every deferred call made and every step of the list on the queue (with DM_VK_SUBMIT_LIST=0: vka_enc_sync)
void vka_sub_sync(void) {
    const vka_ostep os = vka_o_begin(VKA_A_SYNC);   // (EglantinePS5: the hitch line's "other" by part; the encoder wait in it is "encoder wait")
    vka_enc_sync();
    if (!sl_empty_here()) sl_wait(g_sl_t);
    vka_o_end(VKA_A_SYNC, os);
}
// (the replay thread) fn(a copy of arg) on the encoder thread once every step added before is on the queue (1), when this submission uses the list; 0: it does not
int vka_sub_call(void (*fn)(const void *), const void *arg, size_t n) {
    if (!vka_sub_list) return 0;
    void *heap = NULL;
    if (n > SL_ARG && !(heap = malloc(n))) { vka_sub_sync(); fn(arg); return 1; }   // (no memory for the copy: made here once the list is empty)
    sl_ent *e = sl_new(SL_CALL); e->fn = fn; e->heap = heap;
    memcpy(heap ? heap : (void *)e->arg, arg, n);
    sl_push();
    return 1;
}
static void labels_close(void);
// EglantinePS5 (DM_VK_SYNC_SPLIT, vka_worker.c): the fences reserved for this submission's command-buffer fence syncs, in walk order, and the next one's index;
// g_split_fence: the fence the part chunk ends now signals (OP_FENCE_SYNC). Reset at the commit
static uint64_t g_split[VKA_SPLIT_MAX], g_split_fence; static int g_split_n, g_split_i;
void vka_rp_sub_split(const uint64_t *fences, int n) {
    if (n < 0) n = 0;
    if (n > VKA_SPLIT_MAX) n = VKA_SPLIT_MAX;   // (fences not taken are completed by the submission's: the timeline passes them)
    if (n) memcpy(g_split, fences, (size_t)n * sizeof *g_split);
    g_split_n = n; g_split_i = 0; g_split_fence = 0;
}
static int chunk(void) {   // 1 = the part was ended and submitted
    unsigned k = (g_slot_i - 1) % NSLOT;
    if (g_nx >= NCHUNK) return 0;
    labels_close();
    if (!g_slot[k].x[g_nx]) {
        vka_enc_sync();   // the pool: not while the encoder thread records into one of its command buffers
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        if (vk.vkAllocateCommandBuffers(V.dev, &ai, &g_slot[k].x[g_nx])) { g_slot[k].x[g_nx] = VK_NULL_HANDLE; g_nx = NCHUNK; return 0; }
        atomic_fetch_add_explicit(&g_cbi_made, 1, memory_order_relaxed);   // (EglantinePS5: the EDEN_HOST_TABLES line)
    }
    VkCommandBuffer next = g_slot[k].x[g_nx++];
    // The part's bottom and the next part's top timestamps (the slot's queries were reset at the submission's start, in its first part)
    uint32_t part = g_slot_parts[k]; int ts = g_slot_ts[k] && part < NCHUNK + 1;
    part_arg pe = {g_cb, ts ? k * QPS + 2 * (part - 1) + 1 : UINT32_MAX, g_qi, g_psy}, pb = {next, ts ? k * QPS + 2 * part : UINT32_MAX, g_qi, {0}};
    memset(&g_psy, 0, sizeof g_psy);
    if (ts) g_slot_parts[k] = part + 1;
    if (g_split_fence) {   // (EglantinePS5, DM_VK_SYNC_SPLIT: the part signals a fence sync's fence, with the CPU-side effects recorded before it; without memory for them they stay with the submission's)
        pe.fence = g_split_fence; g_split_fence = 0;
        pe.ops = g_npost ? malloc((size_t)g_npost * sizeof *g_post) : NULL;
        if (pe.ops) { memcpy(pe.ops, g_post, (size_t)g_npost * sizeof *g_post); pe.n = g_npost; g_npost = 0; }
    }
    vka_up_flush(); vka_up_throttle();   // the upload batch goes first: the part may use what it made (vka_dev.c "Upload batches")
    // With the encoder the part's end, its submit and the next part's reset and begin are made on its thread, in order with the calls before: the replay thread goes on
    if (vka_sub_list && vka_enc_on()) {   // (EglantinePS5, DM_VK_SUBMIT_LIST: the encoder only ends the part; its submit from the list, in order)
        sl_ent *e = sl_new(SL_PART); e->queue = pe.queue; e->cb = pe.cb; e->sy = pe.sy; e->fence = pe.fence; e->ops = pe.ops; e->n = pe.n;
        sl_end_arg x = {sl_push(), pe.q};
        vka_enc_call(sl_end, &x, sizeof x); vka_enc_call(part_begin, &pb, sizeof pb); vka_enc_switch(next);
    }
    else if (vka_enc_call(part_submit, &pe, sizeof pe)) { vka_enc_call(part_begin, &pb, sizeof pb); vka_enc_switch(next); }
    else { if (!sl_empty_here()) vka_sub_sync(); part_submit(&pe); part_begin(&pb); }   // (DM_VK_SUBMIT_LIST: after the list's steps)
    g_cb = next;
    vka_draw_cb_switch(g_cb); vka_gp_part(g_cb);
    g_chunk_d0 = g_stat_draws; g_n_chunks++;
    g_chunk_t0 = now_ns(); g_chunk_ops = 0;
    return 1;
}
// DM_VK_CHUNK_PASS=n (live; default 600, 0 = off): a pass that has had n draws in the part in progress is also ended there and the part submitted; the next draw opens it again over the
// same targets (loadOp LOAD, after the pass end's barrier), so its contents and the draws' order are kept. A pass of 1,700 draws whose GPU work (14-18 ms) only began after
// all of it was recorded then starts on the GPU while the rest is recorded. A digging game's level (Adreno 840, DM_VK_GPUPROF): the extra splits cost no measurable GPU
// time (20.2-20.5 ms a frame with them, 20.8-21.0 without); with the GPU clock floor the GPU finished 6-10 ms after recording instead of 10-33
static inline void chunk_check(void) {
    if (!g_cb) return;
    uint64_t in = g_stat_draws - g_chunk_d0;
    if (g_chunk_draws > 0 && in >= (uint64_t)g_chunk_draws && vka_rp_split_ok(&S.rt, S.has_rt)) { vka_rp_end(); chunk(); return; }
    int cp = VKA_ENV("DM_VK_CHUNK_PASS", 600);
    if (cp > 0 && in >= (uint64_t)cp && vka_rp_open_for(&S.rt, S.has_rt)) { vka_rp_end(); chunk(); }
}
static uint64_t g_cur_fence;   // the fence of the submission being replayed, reserved before it (vka_worker.c); 0 = reserved at its commit
#include "vka_chunk_early.h"   // chunk_early (DM_VK_CHUNK_US): a part that ends as the GPU has nothing left to do
// EglantinePS5 (DM_VK_ASYNC_COMMIT): the submission's end on the encoder thread, in order after its calls: the last part's bottom timestamp, its end and submit (the
// workers' parts before it, submit_part), and its fence's effects handed to the completion thread once it is queued (a failed submit: the timeline signalled by the host)
typedef struct { VkCommandBuffer cb; uint64_t fence; part_sync sy; int queue, ts; uint32_t q; void *ops; int n; } commit_arg;
static void post_run(void *v, int n);
static void fence_cpu_run(const void *a) { struct { uint64_t fence; void *ops; int n; } fa; memcpy(&fa, a, sizeof fa); vka_fence_cpu(fa.fence, fa.ops, fa.n, post_run); }
static void post_run(void *v, int n);
static void commit_queued(uint64_t fence, VkResult r, void *ops, int n) {   // (the encoder thread) the submission's submit made (r: its result): its fence's effects handed over
    if (r) {
        static _Atomic int nred; if (!vka_stopping() && atomic_fetch_add(&nred, 1) < 8) VRED("submission %llu: %d (its effects run without the GPU)", (unsigned long long)fence, r);
        VkSemaphoreSignalInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = V.tl, .value = fence};
        vka_qlock();
        VkResult sr = vka_hung() ? VK_ERROR_DEVICE_LOST : V.multi ? VK_SUCCESS : vk.vkSignalSemaphore(V.dev, &si);
        if (!sr && fence > V.tl_queued) __atomic_store_n(&V.tl_queued, fence, __ATOMIC_RELEASE);
        vka_qunlock();
        if (sr) { vka_fence_cpu(fence, ops, n, post_run); return; }
    }
    vka_fence_post(fence, ops, n, post_run);
}
static void commit_async(const void *a) {
    commit_arg c; memcpy(&c, a, sizeof c);
    ftl_enc(c.fence);   // (DM_VK_FTL: the encoder reached the submission's end)
    if (c.ts) qf.write(c.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_qp, c.q);
    VkResult r = vk.vkEndCommandBuffer(c.cb);
    if (!r) r = submit_part(c.queue, c.cb, c.fence, &c.sy);
    commit_queued(c.fence, r, c.ops, c.n);
}
// EglantinePS5: the texel-buffer views of the DM_VK_PAR draw instances (vka_draw_i1-4.c) go with the fence too (only the main instance's were ever retired)
void vka_tbuf_retire_i1(uint64_t), vka_tbuf_retire_i2(uint64_t), vka_tbuf_retire_i3(uint64_t), vka_tbuf_retire_i4(uint64_t);
static void vka_tbuf_retire_par(uint64_t fence) { vka_tbuf_retire_i1(fence); vka_tbuf_retire_i2(fence); vka_tbuf_retire_i3(fence); vka_tbuf_retire_i4(fence); }
static void fence_cpu_run(const void *a);
static uint64_t commit_async_post(uint64_t fence, void *ops, int n, int tail) {   // (the replay thread) the commit's end handed to the encoder: no wait here
    unsigned k = (g_slot_i - 1) % NSLOT;
    commit_arg c = {g_cb, fence, g_psy, g_qi, g_slot_ts[k] != 0, k * QPS + 2 * (g_slot_parts[k] - 1) + 1, ops, n};
    g_rec_ns += now_ns() - g_sub_t0;
    g_hrec[fence % NHREC] = (typeof(g_hrec[0])){fence, g_frame, S.serial, g_stat_draws - g_sub_draws0, g_stat_ops - g_sub_ops0, skipped_now() - g_sub_skip0, now_ns() - g_sub_t0};
    vka_tex_gw_commit(fence);
    vka_floor_commit(tail);
    vka_up_flush(); vka_up_throttle();   // before the submission that may use what it made
    if (vka_sub_list) {   // (DM_VK_SUBMIT_LIST: the encoder only ends the last part; its submit and the fence's effects from the list, in order)
        sl_ent *e = sl_new(SL_COMMIT); e->queue = c.queue; e->cb = c.cb; e->fence = c.fence; e->sy = c.sy; e->ops = ops; e->n = n;
        sl_end_arg x = {sl_push(), c.ts ? c.q : UINT32_MAX};
        vka_enc_post(sl_end, &x, sizeof x);   // (the encoder thread is up: this submission's calls went to it, vka_enc_on)
    }
    else if (!vka_enc_post(commit_async, &c, sizeof c)) { vka_enc_sync(); commit_async(&c); }
    vka_enc_detach();
    { static int said; if (!said) { said = 1; VLOG("asynchronous commit (DM_VK_ASYNC_COMMIT=1): submissions end on the encoder thread; the replay thread goes on"); } }
    memset(&g_psy, 0, sizeof g_psy);
    g_slot[(g_slot_i - 1) % NSLOT].fence = fence;
    if (vka_nan_on()) vka_nan_commit(fence); if (vka_pd_on()) vka_pd_commit(fence); if (__builtin_expect(vka_fr_live, 0)) vka_fr_commit(fence);
    vka_scratch_retire(fence);
    vka_tbuf_retire(fence); vka_tbuf_retire_par(fence);
    g_cb = VK_NULL_HANDLE;
    return fence;
}
uint64_t vka_rp_sub_commit(uint64_t reserved) {
    par_sub_end();   // (EglantinePS5, DM_VK_PAR_BAL: its time, for the same submission of the next frame)
    uint64_t fence = reserved ? reserved : vka_fence_next(); g_cur_fence = 0;
    rc_late_flush(); rc_seq_flush(fence);   // (EglantinePS5: DM_VK_RC_SEQ)
    g_split_n = g_split_i = 0; g_split_fence = 0;   // (EglantinePS5, DM_VK_SYNC_SPLIT: the fences not taken are passed by this one)
    g_last_commit = fence;   // (EglantinePS5, DM_VK_REL_DEFER: no segment of it, nor of an earlier one, with a worker: its recording is complete)
    if (!g_sub_gave && !vka_par_busy() && ord_rec_cap(fence) > atomic_load(&vka_rec_done)) atomic_store(&vka_rec_done, ord_rec_cap(fence));
    if (g_qn >= 0) g_qt[g_qn].last = fence;   // (queue_move)
    if (V.multi) g_qtail[g_qi] = fence;
    int tail = 0;   // counted for the tail floor (DM_VK_GPU_FLOOR_AUTO=2): given back by the span op when it completes
    if (g_cb && g_stat_draws > g_sub_draws0) { int vka_floor_tail_add(void); tail = vka_floor_tail_add(); post((pop){3, 0, (uint32_t)tail, 0, g_job_frame_set ? g_job_frame : g_frame}); }   // the frame's span at the end of this submission with draws (post_run)
    pop *ops = g_npost ? malloc((size_t)g_npost * sizeof *ops) : NULL; if (ops) memcpy(ops, g_post, (size_t)g_npost * sizeof *ops);
    int n = ops ? g_npost : 0; g_npost -= n;   // (EglantinePS5: no memory for the copy: they go with the next submission)
    if (!g_cb) {   // (EglantinePS5: after any commit still on the encoder, DM_VK_ASYNC_COMMIT: it would read as done before them)
        struct { uint64_t fence; void *ops; int n; } fa = {fence, ops, n};
        if (vka_sub_call(fence_cpu_run, &fa, sizeof fa)) return fence;   // (DM_VK_SUBMIT_LIST: after the list's steps before it)
        if (!vka_async_sub || !vka_enc_post(fence_cpu_run, &fa, sizeof fa)) vka_fence_cpu(fence, ops, n, post_run);
        return fence;
    }
    vka_rp_end();
    labels_close();
    if (__builtin_expect(vka_tw_on(), 0)) vka_tw_commit(g_cb, fence);   // (EglantinePS5: DM_VK_TEX_WATCH)
    { const vka_ostep os = vka_o_begin(VKA_A_TEXPASS); vka_tex_writeback(g_cb); vka_o_end(VKA_A_TEXPASS, os); }   // linear textures the GPU wrote, back into their storage for the CPU
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT};
    vk.vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    if (vka_async_sub && vka_enc_on()) return commit_async_post(fence, ops, n, tail);   // (EglantinePS5: DM_VK_ASYNC_COMMIT)
    { uint64_t vka_worker_pending(void); extern _Atomic uint64_t vka_commit_wait_ns[2]; const uint64_t w0 = now_ns();
      vka_enc_stop();   // every call made: the command buffer is complete
      vka_commit_wait_ns[vka_worker_pending() ? 1 : 0] += now_ns() - w0; }
    ftl_enc(fence);   // (DM_VK_FTL: every record of it made)   // (EglantinePS5: the wait, by whether jobs were queued at its end)
    unsigned k = (g_slot_i - 1) % NSLOT;
    if (g_slot_ts[k]) qf.write(g_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_qp, k * QPS + 2 * (g_slot_parts[k] - 1) + 1);
    vka_gp_commit(g_cb, fence);
    VkResult r = vk.vkEndCommandBuffer(g_cb);
    g_rec_ns += now_ns() - g_sub_t0;
    {   // EglantinePS5: a submission recorded for more than 30 ms (a stall the game waits for at its next sync): what it did (the first 60)
        const uint64_t rec = now_ns() - g_sub_t0; static int nslow;
        if (rec > 30000000ull && nslow < VKA_ENV("DM_VK_SLOW_SUB_N", 60)) {   // (EglantinePS5: DM_VK_SLOW_SUB_N, how many)
            nslow++; uint64_t mtl_upload_bytes(void);
            VLOG("slow submission at frame %llu: recorded %.1f ms, %llu draws, %llu ops, %d parts, %.1f MiB of textures uploaded", (unsigned long long)g_frame, rec / 1e6,
                 (unsigned long long)(g_stat_draws - g_sub_draws0), (unsigned long long)(g_stat_ops - g_sub_ops0), g_nx + 1, (mtl_upload_bytes() - g_sub_up0) / 1048576.0);
            uint64_t k[3][4]; void vka_upload_kinds(uint64_t *, uint64_t *, uint64_t *); vka_upload_kinds(k[0], k[1], k[2]);
            static const char *const kn[4] = {"ASTC on the GPU", "sparse pool", "ASTC on the CPU", "others"};
            for (int i = 0; i < 4; i++) if (k[2][i] != g_sub_k0[2][i])
                VLOG("  uploads, %s: %llu, %.1f MiB, %.1f ms", kn[i], (unsigned long long)(k[2][i] - g_sub_k0[2][i]), (k[1][i] - g_sub_k0[1][i]) / 1048576.0, (k[0][i] - g_sub_k0[0][i]) / 1e6);
            uint64_t a[4], pso; double uw; void vka_astc_steps(uint64_t *); void mtl_create_ns(uint64_t *, uint64_t *); void vka_up_stats(uint64_t *, uint64_t *, double *);
            vka_astc_steps(a); mtl_create_ns(NULL, &pso); vka_up_stats(NULL, NULL, &uw);
            VLOG("  GPU ASTC steps: scratch %.1f ms, copy from guest memory %.1f, decode recorded %.1f, batch points %.1f; upload-batch waits %.1f ms; pipelines made on the frame path %.1f ms",
                 (a[0] - g_sub_a0[0]) / 1e6, (a[1] - g_sub_a0[1]) / 1e6, (a[2] - g_sub_a0[2]) / 1e6, (a[3] - g_sub_a0[3]) / 1e6, uw - g_sub_uw0, (pso - g_sub_pso0) / 1e6);
            uint64_t u[6]; void vka_up_steps(uint64_t *); vka_up_steps(u);
            { uint64_t g[5]; void vka_tex_new_steps(uint64_t *); vka_tex_new_steps(g);
              VLOG("  new textures: %llu, %.1f ms in all: images made %.1f, first contents %.1f, staging throttle %.1f", (unsigned long long)(g[0] - g_sub_tg0[0]),
                   (g[1] - g_sub_tg0[1]) / 1e6, (g[2] - g_sub_tg0[2]) / 1e6, (g[3] - g_sub_tg0[3]) / 1e6, (g[4] - g_sub_tg0[4]) / 1e6); }
            { uint64_t m[4]; void vka_imem_alloc_steps(uint64_t *); vka_imem_alloc_steps(m);   // (EglantinePS5: image memory allocations)
              VLOG("  image memory allocations: %llu, %.1f ms; failed %llu, %.1f ms", (unsigned long long)(m[0] - g_sub_im0[0]), (m[1] - g_sub_im0[1]) / 1e6,
                   (unsigned long long)(m[2] - g_sub_im0[2]), (m[3] - g_sub_im0[3]) / 1e6); }
            { uint64_t a[6]; void vka_tex_ages(uint64_t *); vka_tex_ages(a);
              VLOG("  new textures registered before first use: < 50 ms %llu, < 0.5 s %llu, < 2 s %llu, < 10 s %llu, older %llu, never %llu",
                   (unsigned long long)(a[0] - g_sub_age0[0]), (unsigned long long)(a[1] - g_sub_age0[1]), (unsigned long long)(a[2] - g_sub_age0[2]),
                   (unsigned long long)(a[3] - g_sub_age0[3]), (unsigned long long)(a[4] - g_sub_age0[4]), (unsigned long long)(a[5] - g_sub_age0[5])); }
            { uint64_t rn, rb; void vka_astc_repeats(uint64_t *, uint64_t *); vka_astc_repeats(&rn, &rb);
              VLOG("  GPU ASTC levels decoded before (same storage): %llu, %.1f MiB", (unsigned long long)(rn - g_sub_r0[0]), (rb - g_sub_r0[1]) / 1048576.0); }
            VLOG("  upload batches: %llu sent; ASTC flush + end %.1f ms, queue lock %.1f, submit %.1f, retire %.1f, begin %.1f",
                 (unsigned long long)(u[5] - g_sub_u0[5]), (u[0] - g_sub_u0[0]) / 1e6, (u[1] - g_sub_u0[1]) / 1e6, (u[2] - g_sub_u0[2]) / 1e6, (u[3] - g_sub_u0[3]) / 1e6, (u[4] - g_sub_u0[4]) / 1e6); }
    }
    g_hrec[fence % NHREC] = (typeof(g_hrec[0])){fence, g_frame, S.serial, g_stat_draws - g_sub_draws0, g_stat_ops - g_sub_ops0, skipped_now() - g_sub_skip0, now_ns() - g_sub_t0};
    vka_tex_gw_commit(fence);
    vka_floor_commit(tail);
    vka_up_flush(); vka_up_throttle();   // before the submission that may use what it made
    if (!sl_empty_here()) vka_sub_sync();   // (EglantinePS5, DM_VK_SUBMIT_LIST: the list's steps before it go first)
    if (!r) r = submit_part(g_qi, g_cb, fence, &g_psy);
    memset(&g_psy, 0, sizeof g_psy);
    g_slot[(g_slot_i - 1) % NSLOT].fence = fence;
    if (vka_nan_on()) vka_nan_commit(fence); if (vka_pd_on()) vka_pd_commit(fence); if (__builtin_expect(vka_fr_live, 0)) vka_fr_commit(fence);
    vka_scratch_retire(fence);
    vka_tbuf_retire(fence); vka_tbuf_retire_par(fence);   // (Lichii; EglantinePS5: the DM_VK_PAR instances' views too)
    if (r) {
        static _Atomic int nred; if (!vka_stopping() && atomic_fetch_add(&nred, 1) < 8) VRED("submission %llu: %d (its effects run without the GPU)", (unsigned long long)fence, r);
        VkSemaphoreSignalInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = V.tl, .value = fence};
        vka_qlock();   // signalled by the host: later submissions may wait for it (with several queues the completion thread does, in fence order: vka_dev.c sub_ex)
        VkResult sr = vka_hung() ? VK_ERROR_DEVICE_LOST : V.multi ? VK_SUCCESS : vk.vkSignalSemaphore(V.dev, &si);
        if (!sr && fence > V.tl_queued) __atomic_store_n(&V.tl_queued, fence, __ATOMIC_RELEASE);
        vka_qunlock();
        if (sr) { vka_fence_cpu(fence, ops, n, post_run); g_cb = VK_NULL_HANDLE; return fence; }
    }
    vka_fence_post(fence, ops, n, post_run);
    if (atomic_load_explicit(&g_synclog, memory_order_relaxed) > 0)
        VLOG("sync sub: frame %llu fence %llu: %llu draws, %d parts, recorded %.2f-%.2f ms, queued", (unsigned long long)g_frame, (unsigned long long)fence,
             (unsigned long long)(g_stat_draws - g_sub_draws0), g_nx + 1, (g_sub_t0 % 1000000000000ull) / 1e6, ms_now());
    g_cb = VK_NULL_HANDLE;
    return fence;
}
uint64_t mtl_last_fence(void) { return vka_fence_last(); }
// DM_VK_SYNCLOG=n (live): the next n of the game's blocking waits (the fence against the last reserved and the last queued, when the wait began and ended), and each
// submission's recording and queueing times (vka_rp_sub_commit), on one clock (ms): where a frame's wait goes. The count starts again when the value changes
static int synclog(void) { static int last; int v = VKA_ENV("DM_VK_SYNCLOG", 0); if (v != last) { last = v; atomic_store(&g_synclog, v); } return atomic_load(&g_synclog) > 0; }
int mtl_wait(uint64_t fence, uint64_t timeout_ns) {
    if (fence && !(fence = vka_ord_fence(fence, timeout_ns))) return 0;   // (EglantinePS5, DM_VK_EVENT_ORDER)
    if (timeout_ns && vka_done() < fence && synclog()) {
        double t0 = ms_now(); int r = vka_wait_fence(fence, timeout_ns);
        if (atomic_fetch_sub(&g_synclog, 1) > 0) VLOG("sync wait: frame %llu fence %llu (last reserved %llu, queued %llu, done %s): %.2f-%.2f ms, %.2f ms", (unsigned long long)g_frame, (unsigned long long)fence,
                                                (unsigned long long)vka_fence_last(), (unsigned long long)vka_fence_queued(), r ? "yes" : "timeout", t0, ms_now(), ms_now() - t0);
        return r;
    }
    return vka_wait_fence(fence, timeout_ns);   // (a queue's sync: its own fence)
}
int mtl_wait_acq(uint64_t fence, uint64_t timeout_ns) {
    return vka_wait_done(fence, timeout_ns);
}   // (the presenting queue's last, and every fence before it: nvn_window.c)
int mtl_fence_times(uint64_t fence, uint64_t *queued_ns, uint64_t *done_ns) { return vka_fence_times(fence, queued_ns, done_ns); }   // (EglantinePS5: nvn_dispatch.c's split of the sync waits)
void mtl_finish(void) { vka_wait_done(vka_fence_last(), UINT64_MAX); }
void mtl_present_flush(void);
void vka_pso_pause(int on);
void mtl_drain(void) { vka_pso_pause(1); vka_pso_save(1); mtl_present_flush(); mtl_finish(); if (vka_ok()) vka_queue_idle(); }

// ---------- Buffers ----------
static void buf_copy(uint64_t src, uint64_t dst, uint64_t n) {
    if (vka_hang_note_near()) vka_hang_note_mem('C', dst, n, src, NULL, 0, NULL);   // (EglantinePS5: a GPU hang's notes, vka.h)
    vka_tex_gw_copy(src, dst, n);
    while (n) {
        VkBuffer sb, db; VkDeviceSize so, dof;
        uint64_t a = vka_addr_run(src, n, &sb, &so), b = vka_addr_run(dst, n, &db, &dof), k;
        if (!a && vka_addr_place(src, n, VKA_NP_COPY)) a = vka_addr_run(src, n, &sb, &so);   // (EglantinePS5, DM_VK_PLACE_DRAW)
        if (!b && vka_addr_place(dst, n, VKA_NP_COPY)) { b = vka_addr_run(dst, n, &db, &dof); a = vka_addr_run(src, n, &sb, &so); }
        k = a < b ? a : b; if (!k) vka_addr_missing(a ? dst : src, n, VKA_NP_COPY, 0);
        if (!k) { static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 8) VRED("buffer copy %#llx → %#llx (%llu bytes): %s is not in placed guest RAM", (unsigned long long)src, (unsigned long long)dst, (unsigned long long)n, a ? "the destination" : "the source"); return; }
        VkBufferCopy c = {so, dof, k}; vk.vkCmdCopyBuffer(g_cb, sb, db, 1, &c);
        src += k; dst += k; n -= k;
    }
}
static void buf_fill(uint64_t dst, uint64_t n, uint32_t value) {
    if (vka_hang_note_near()) vka_hang_note_mem('F', dst, n, value, NULL, 0, NULL);   // (EglantinePS5: a GPU hang's notes, vka.h)
    vka_tex_gw_fill(dst, n, value);
    if ((dst | n) & 3) { VRED_ONCE("buffer fill at %#llx of %llu bytes is not 4-byte aligned", (unsigned long long)dst, (unsigned long long)n); return; }
    while (n) {
        VkBuffer b; VkDeviceSize o; uint64_t k = vka_addr_run(dst, n, &b, &o);
        if (!k && vka_addr_place(dst, n, VKA_NP_COPY)) k = vka_addr_run(dst, n, &b, &o);   // (EglantinePS5, DM_VK_PLACE_DRAW)
        if (!k) vka_addr_missing(dst, n, VKA_NP_COPY, 0);
        if (!k) { VRED_ONCE("buffer fill at %#llx is not in placed guest RAM", (unsigned long long)dst); return; }
        vk.vkCmdFillBuffer(g_cb, b, o, k & ~3ull, value); dst += k; n -= k;
    }
}
#include "vka_bufupd.inc"

// ---------- Clears ----------
static float srgb_enc(float c) { c = c < 0 ? 0 : c > 1 ? 1 : c; return c <= 0.0031308f ? 12.92f * c : 1.055f * powf(c, 1 / 2.4f) - 0.055f; }
static VkClearColorValue color_value(const vka_fmt *f, const float rgba[4]) {
    VkClearColorValue v;
    for (int i = 0; i < 4; i++) {
        if (f->kind == 1) v.uint32[i] = (uint32_t)rgba[i];
        else if (f->kind == 2) v.int32[i] = (int32_t)rgba[i];
        else v.float32[i] = f->srgb && i < 3 ? srgb_enc(rgba[i]) : rgba[i];
    }
    return v;
}
// Lichii: a colour clear's value. From ClearColori/ui (ints) the integer bits go to an integer target as they are, and a float target gets them converted
static VkClearColorValue clear_value(const vka_fmt *f, const p_clear_color *c) {
    VkClearColorValue v; uint32_t u[4]; memcpy(u, c->rgba, 16);
    if (!c->ints) return color_value(f, c->rgba);
    if (f->kind == 1 || f->kind == 2) { memcpy(v.uint32, u, 16); return v; }
    float fl[4]; for (int i = 0; i < 4; i++) fl[i] = c->ints == 1 ? (float)(int32_t)u[i] : (float)u[i];
    return color_value(f, fl);
}
static void level_size(const vka_img *im, uint32_t lv, uint32_t *w, uint32_t *h) { *w = im->w >> lv ? im->w >> lv : 1; *h = im->h >> lv ? im->h >> lv : 1; }
static void rt_range(const vka_img *im, const view_t *v, int has_v, uint32_t *lv, uint32_t *l0, uint32_t *nl) {
    *lv = has_v && v->set_levels ? v->base_level : 0;
    *l0 = has_v && v->set_layers ? v->min_layer : 0;
    if (!vka_img_lv(im, lv)) { *lv = im->levels; *nl = 0; return; }   // a level the image leaves out (a sparse texture's unmapped levels)
    uint32_t all = vka_img_slices(im, *lv);
    *nl = has_v && v->set_layers && v->nlayers ? v->nlayers : all - (*l0 < all ? *l0 : 0);
    if (*l0 + *nl > all) *nl = *l0 < all ? all - *l0 : 0;
}
static void blk_size(const vka_img *im, int blk, uint32_t *w, uint32_t *h) { if (blk) { *w = (*w + im->f.bw - 1) / im->f.bw; *h = (*h + im->f.bh - 1) / im->f.bh; } }   // (EglantinePS5, DM_VK_BLOCK_RT: a BC level seen by its blocks)
// A clear of part of a level: one dynamic-rendering pass over the attachment, vkCmdClearAttachments in the rectangle
static void clear_rect(VkCommandBuffer cb, vka_img *im, VkFormat fmt, VkImageAspectFlags asp, uint32_t lv, uint32_t l0, uint32_t nl, VkRect2D rc, const VkClearValue *val) {   // (EglantinePS5: cb, was g_cb)
    int color = asp == VK_IMAGE_ASPECT_COLOR_BIT;
    vka_fmt bf = {0}; int blk = 0;   // (EglantinePS5, DM_VK_BLOCK_RT: a BC image cleared by its blocks: fmt is of their size, clear_color)
    if (color && im->brt && fmt != im->f.vk && fmt != im->f.view) { bf.vk = bf.view = fmt; bf.bw = bf.bh = 1; bf.bpb = im->f.bpb; blk = 1; nl = 1; }
    if (!blk && !(im->usage & (color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) {
        VRED_ONCE("partial clear of a texture that cannot be an attachment (serial %llu format %#x)", (unsigned long long)im->serial, im->d.format); return; }
    VkImageView view = blk ? vka_tex_block_att(im, &bf, lv, l0, cb) : vka_view(im, fmt, nl > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, im->aspect, lv, 1, l0, nl, NULL);
    if (!view) return;
    uint32_t w, h; level_size(im, lv, &w, &h); blk_size(im, blk, &w, &h);
    VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = nl, .colorAttachmentCount = color, .pColorAttachments = color ? &a : NULL,
                          .pDepthAttachment = im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? &a : NULL, .pStencilAttachment = im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? &a : NULL};
    vk.vkCmdBeginRendering(cb, &ri);
    VkClearAttachment ca = {asp, 0, *val}; VkClearRect cr = {rc, 0, nl};
    vk.vkCmdClearAttachments(cb, 1, &ca, 1, &cr);
    vk.vkCmdEndRendering(cb);
}
#include "vka_maskclear.inc"
// EglantinePS5 (DM_VK_PAR_PASS, "Runs of pure command lists" below): who records a clear of the bound targets. The replay thread with the main draw instance, from the
// queue state S into g_cb (CLR_MAIN: as before), or a DM_VK_PAR worker with its own instance, from its copy of the queue state into its own command buffer (seg_clear):
// the instance's pass and pending clears (prep, rp_clear, rp_end: vka_draw.c's, by instance). A worker's counts go to a line of their own (g_wkc), not the replay's
typedef struct { qstate *q; VkCommandBuffer cb; void (*prep)(const p_set_rt *, int); int (*rp_clear)(const p_set_rt *, int, const vka_dstate *, const vka_pclear *); void (*rp_end)(void); int worker; void (*dyn_inv)(void); } clr_ctx;
#define CLR_MAIN ((clr_ctx){&S, g_cb, vka_rp_prep_clear, vka_rp_clear, vka_rp_end, 0, vka_dyn_invalidate})
static struct { _Alignas(64) _Atomic uint64_t ops, pclear, bars; } g_wkc;   // the workers' clears, those of them taken into a pass, their game barriers
static inline void clr_op(const clr_ctx *x) { if (x->worker) atomic_fetch_add_explicit(&g_wkc.ops, 1, memory_order_relaxed); else g_stat_ops++; }
static int scissored(const qstate *q, const vka_img *im, uint32_t lv, int blk, VkRect2D *rc) {   // 1 = the scissor leaves part of the level out; rc = what is left (may be empty)
    uint32_t w, h; level_size(im, lv, &w, &h); blk_size(im, blk, &w, &h);
    *rc = (VkRect2D){{0, 0}, {w, h}};
    if (!q->has_sc) return 0;
    int64_t x0 = q->sc.x > 0 ? q->sc.x : 0, y0 = q->sc.y > 0 ? q->sc.y : 0, x1 = (int64_t)q->sc.x + q->sc.w, y1 = (int64_t)q->sc.y + q->sc.h;
    if (im->scaled) { x0 = x0 * vka_scale_up >> vka_scale_shift; y0 = y0 * vka_scale_up >> vka_scale_shift; x1 = x1 * vka_scale_up >> vka_scale_shift; y1 = y1 * vka_scale_up >> vka_scale_shift; }   // (Lichii: the render scale)
    if (x1 > w) x1 = w; if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0) { rc->extent = (VkExtent2D){0, 0}; return 1; }
    *rc = (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
    return !(x0 == 0 && y0 == 0 && x1 == w && y1 == h);
}
// Clears of the bound targets go into the render pass over them (vka_rp_clear): the title's 63 draws took 59 passes when each clear and rebinding ended the pass. Outside a
// pass otherwise (vka_clear_outside_cb); DM_VK_PASS_CLEARS=0 keeps them all outside
static int clear_in_pass(const clr_ctx *x, const vka_pclear *c) {
    int on = VKA_ENV("DM_VK_PASS_CLEARS", 1);
    if (on && x->rp_clear(&x->q->rt, x->q->has_rt, &x->q->d, c)) { if (x->worker) atomic_fetch_add_explicit(&g_wkc.pclear, 1, memory_order_relaxed); else g_n_pclear++; return 1; }
    x->rp_end();
    return 0;
}
void vka_clear_outside_cb(VkCommandBuffer g_cb, const vka_pclear *c) {   // (EglantinePS5: the command buffer named by its recorder; the parameter hides the replay's)
    vka_img *im = c->im; VkClearValue val = c->out;
    if (c->ci >= 0) {
        int is3d = im->d.target == NVN_TEXTURE_TARGET_3D, some = is3d && (c->l0 || c->nl < vka_img_slices(im, c->lv));   // some of a 3D texture's slices: through a 2D-array view of them
        if (c->whole && c->fmt == im->f.vk && !some) {
            VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, c->lv, 1, is3d ? 0 : c->l0, is3d ? 1 : c->nl};
            vk.vkCmdClearColorImage(g_cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &val.color, 1, &rg);
        } else clear_rect(g_cb, im, c->fmt, VK_IMAGE_ASPECT_COLOR_BIT, c->lv, c->l0, c->nl, c->rc, &val);
    } else {
        if (c->whole) { VkImageSubresourceRange rg = {c->asp, c->lv, 1, c->l0, c->nl}; vk.vkCmdClearDepthStencilImage(g_cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &val.depthStencil, 1, &rg); }
        else clear_rect(g_cb, im, im->f.vk, c->asp, c->lv, c->l0, c->nl, c->rc, &val);
    }
    vka_barrier(g_cb);
}
static void clear_color(const clr_ctx *x, const p_clear_color *c) {
    const qstate *const Q = x->q; const VkCommandBuffer g_cb = x->cb;   // (EglantinePS5: the recorder's state and command buffer)
    x->prep(&Q->rt, Q->has_rt);
    if (Q->rc_skip) return;
    if (!Q->has_rt || c->index < 0 || c->index >= Q->rt.n || c->index >= 8 || !Q->rt.color[c->index]) { VRED_ONCE("color clear of target %d, which is not bound", c->index); return; }
    if (!c->mask) return;
    const tex_t *t = Q->rt.color[c->index]; const view_t *v = &Q->rt.cview[c->index]; int hv = Q->rt.has_cview[c->index];
    vka_img *im = vka_tex_get(t, g_cb); vka_fmt f;
    if (!im || !vka_fmt_of(hv && v->set_format ? v->format : t->d.format, &f)) return;
    if (f.kind >= 3) { VRED_ONCE("color clear of a depth texture (format %#x)", t->d.format); return; }
    if (!vka_tex_own_w(im, g_cb)) return;   // (zero-shared: memory of its own before the clear, which may also become the next pass's loadOp)
    uint32_t lv, l0, nl; rt_range(im, v, hv, &lv, &l0, &nl);
    if (lv >= im->levels || !nl) return;
    // (EglantinePS5: a BC texture by its blocks: its image made for that here, with no pass open over it yet)
    const int blk = vka_img_blk(im, &f) && VKA_ENV("DM_VK_BLOCK_RT", 1);
    if (blk) { if (!vka_tex_block_att(im, &f, lv, l0, g_cb)) return; nl = 1; }
    else vka_tex_refmt(im, &f, g_cb);   // (EglantinePS5, DM_VK_VIEW_REMAKE)
    VkRect2D rc; int part = scissored(Q, im, lv, blk, &rc);
    if (!rc.extent.width) return;
    vka_fmt fl = f; fl.srgb = 0;   // in a pass the attachment is the sRGB view: the clear colour stays linear there
    vka_pclear pc = {c->index, im, f.vk, VK_IMAGE_ASPECT_COLOR_BIT, lv, l0, nl, rc, !part, {.color = clear_value(&f, c)}, {.color = clear_value(&fl, c)}};
    vka_img_written(im); clr_op(x);
    if ((c->mask & 0xf) != 0xf) {   // (EglantinePS5: some channels only: a draw, vka_maskclear.inc)
        x->rp_end();
        if (blk) { VRED_ONCE("masked colour clear of a BC texture's blocks: skipped"); return; }
        color_masked(g_cb, im, &f, lv, l0, nl, rc, (uint32_t)c->mask & 0xf, &pc.out.color); x->dyn_inv(); vka_barrier(g_cb); return;
    }
    if (!clear_in_pass(x, &pc)) vka_clear_outside_cb(g_cb, &pc);
}
// A stencil clear with a write mask (agl clears single stencil bits it uses as masks): Vulkan's clears write every bit, so it is a draw. A full-viewport triangle (the present's
// rotation vertex shader, no fragment shader) with the stencil test always passing, REPLACE with the reference = the clear value, and the clear's write mask as the dynamic
// write mask; depth untouched. One pipeline per depth-stencil format and sample count
static struct { VkFormat f; uint32_t samples; VkPipeline p; } g_smc[8]; static int g_nsmc; static VkPipelineLayout g_smc_lay; static VkShaderModule g_smc_vs;
static VkPipeline smc_pipeline(const vka_img *im) {
    for (int i = 0; i < g_nsmc; i++) if (g_smc[i].f == im->f.vk && g_smc[i].samples == im->samples) return g_smc[i].p;
    if (g_nsmc == 8) return VK_NULL_HANDLE;
    VkResult r = 0;
    if (!g_smc_lay) {
        VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT, 0, 6 * sizeof(float)};
        VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
        VkShaderModuleCreateInfo mv = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_rot_vert, .pCode = vka_rot_vert};
        if ((r = vk.vkCreatePipelineLayout(V.dev, &li, NULL, &g_smc_lay)) || (r = vk.vkCreateShaderModule(V.dev, &mv, NULL, &g_smc_vs))) { VRED("masked stencil clear: layout / shader %d", r); return VK_NULL_HANDLE; }
    }
    VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = g_smc_vs, .pName = "main"};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = (VkSampleCountFlagBits)im->samples};
    VkStencilOpState so = {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS, 0xff, 0, 0};
    VkPipelineDepthStencilStateCreateInfo dss = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .stencilTestEnable = VK_TRUE, .front = so, .back = so};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dyn[4] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 4, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .depthAttachmentFormat = im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? im->f.vk : VK_FORMAT_UNDEFINED, .stencilAttachmentFormat = im->f.vk};
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rci, .stageCount = 1, .pStages = &st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &dss, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = g_smc_lay};
    VkPipeline p = VK_NULL_HANDLE;
    { const vka_ostep os = vka_o_begin(VKA_A_HELPER); r = vk.vkCreateGraphicsPipelines(V.dev, VK_NULL_HANDLE, 1, &gi, NULL, &p); vka_o_end(VKA_A_HELPER, os); }   // (EglantinePS5: "other" by part)
    if (r) { VRED_ONCE("masked stencil clear pipeline (format %d): %d", im->f.vk, r); return VK_NULL_HANDLE; }
    g_smc[g_nsmc++] = (typeof(g_smc[0])){im->f.vk, im->samples, p};
    return p;
}
static void stencil_masked(vka_img *im, uint32_t lv, uint32_t l0, uint32_t nl, VkRect2D rc, uint32_t mask, uint32_t value) {
    VkPipeline p = smc_pipeline(im);
    if (!p || !(im->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) { VRED_ONCE("stencil clear with write mask %#x: no pipeline, stencil left", mask); return; }
    uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1;
    for (uint32_t l = l0; l < l0 + nl; l++) {   // a layer at a time: the vertex shader writes no layer
        VkImageView view = vka_view(im, im->f.vk, VK_IMAGE_VIEW_TYPE_2D, im->aspect, lv, 1, l, 1, NULL);
        if (!view) return;
        VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                              .pDepthAttachment = im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? &a : NULL, .pStencilAttachment = &a};
        vk.vkCmdBeginRendering(g_cb, &ri);
        float pc[6] = {0};
        VkViewport v = {0, 0, (float)w, (float)h, 0, 1};
        vk.vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        vk.vkCmdPushConstants(g_cb, g_smc_lay, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, pc);
        vk.vkCmdSetViewport(g_cb, 0, 1, &v); vk.vkCmdSetScissor(g_cb, 0, 1, &rc);
        vk.vkCmdSetStencilWriteMask(g_cb, VK_STENCIL_FACE_FRONT_AND_BACK, mask); vk.vkCmdSetStencilReference(g_cb, VK_STENCIL_FACE_FRONT_AND_BACK, value);
        vk.vkCmdDraw(g_cb, 3, 1, 0, 0);
        vk.vkCmdEndRendering(g_cb);
    }
    vka_dyn_invalidate();   // its pipeline's static state replaced the draws' dynamic state
}
static void clear_ds(const clr_ctx *x, const p_clear_ds *c) {
    const qstate *const Q = x->q; const VkCommandBuffer g_cb = x->cb;   // (EglantinePS5: the recorder's state and command buffer)
    x->prep(&Q->rt, Q->has_rt);
    if (Q->rc_skip || !Q->has_rt || !Q->rt.depth) return;
    vka_img *im = vka_tex_get(Q->rt.depth, g_cb);
    if (!im || im->f.kind < 3 || !vka_tex_own_w(im, g_cb)) return;
    VkImageAspectFlags asp = 0; unsigned sm = (unsigned)c->stencil_mask & 0xff;
    if (c->depth_mask && (im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) asp |= VK_IMAGE_ASPECT_DEPTH_BIT;
    int masked = sm && sm != 0xff && (im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT);   // drawn (stencil_masked)
    if (sm == 0xff && (im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) asp |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!asp && !masked) return;
    uint32_t lv, l0, nl; rt_range(im, &Q->rt.dview, Q->rt.has_dview, &lv, &l0, &nl);
    if (lv >= im->levels || !nl) return;
    VkRect2D rc; int part = scissored(Q, im, lv, 0, &rc);
    // (EglantinePS5: a masked stencil clear is a draw with the replay's own pipelines and dynamic state: never a worker's, seg_op_ok keeps it out of a run)
    if (masked && x->worker) { VRED_ONCE("stencil clear with write mask %#x in a DM_VK_PAR worker's segment: stencil left", sm); masked = 0; if (!asp) return; }
    if (!rc.extent.width) return;
    VkClearValue val = {.depthStencil = {c->depth, (uint32_t)c->stencil & 0xff}};
    vka_pclear pc = {-1, im, im->f.vk, asp, lv, l0, nl, rc, !part, val, val};
    if (!masked && asp && clear_in_pass(x, &pc)) { vka_img_written(im); clr_op(x); return; }
    x->rp_end();
    if (masked) { stencil_masked(im, lv, l0, nl, rc, sm, (uint32_t)c->stencil & 0xff); vka_img_written(im); g_stat_ops++; vka_barrier(g_cb); if (!asp) return; }
    vka_clear_outside_cb(g_cb, &pc);
    vka_img_written(im); clr_op(x);
}
static void clear_tex(const p_clear_tex *c) {
    if (S.rc_skip || !c->tex) return;
    vka_img *im = vka_tex_get(c->tex, g_cb); vka_fmt f;
    if (!im || !vka_fmt_of(c->has_view && c->view.set_format ? c->view.format : c->tex->d.format, &f)) return;
    if (f.kind >= 3) { VRED_ONCE("ClearTexture of a depth / stencil texture (format %#x)", c->tex->d.format); return; }
    const uint32_t part = (uint32_t)c->mask & 0xf; if (!part) return;
    if (!vka_tex_own_w(im, g_cb)) return;
    uint32_t lv = c->has_view && c->view.set_levels ? c->view.base_level : 0, l0 = (c->has_view && c->view.set_layers ? c->view.min_layer : 0) + (uint32_t)c->r.zoffset, nl = c->r.depth > 0 ? (uint32_t)c->r.depth : 1;
    if (!vka_img_lv(im, &lv)) return;
    uint32_t all = vka_img_slices(im, lv); int is3d = im->d.target == NVN_TEXTURE_TARGET_3D;
    if (l0 >= all) return; if (l0 + nl > all) nl = all - l0;
    uint32_t w, h; level_size(im, lv, &w, &h);
    VkClearValue val;
    if (c->is_uint) for (int i = 0; i < 4; i++) val.color.uint32[i] = c->c.u[i]; else val.color = color_value(&f, c->c.f);
    int64_t x0 = c->r.xoffset, y0 = c->r.yoffset, x1 = x0 + c->r.width, y1 = y0 + c->r.height;
    if (im->scaled) { x0 = x0 * vka_scale_up >> vka_scale_shift; y0 = y0 * vka_scale_up >> vka_scale_shift; x1 = x1 * vka_scale_up >> vka_scale_shift; y1 = y1 * vka_scale_up >> vka_scale_shift;   // (Lichii: the render scale)
                      if (x1 > w) x1 = w; if (y1 > h) y1 = h; if (x1 <= x0 || y1 <= y0) return; }
    if (part != 0xf) {   // (EglantinePS5: some channels only)
        vka_rp_end(); color_masked(g_cb, im, &f, lv, l0, nl, (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}, part, &val.color); vka_dyn_invalidate();
    } else if (x0 == 0 && y0 == 0 && x1 >= w && y1 >= h && f.vk == im->f.vk && (!is3d || (!l0 && nl == all))) {
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 1, is3d ? 0 : l0, is3d ? 1 : nl}; vk.vkCmdClearColorImage(g_cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &val.color, 1, &rg);
    } else clear_rect(g_cb, im, f.vk, VK_IMAGE_ASPECT_COLOR_BIT, lv, l0, nl, (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}, &val);
    vka_img_written(im); g_stat_ops++;
    vka_barrier(g_cb);
}

#include "vka_drawtex.inc"
// ---------- Copies ----------
static VkImageAspectFlags copy_aspect(const vka_img *im, const char *what) {
    if (im->f.kind == 0 || im->f.kind == 1 || im->f.kind == 2) return VK_IMAGE_ASPECT_COLOR_BIT;
    if (im->f.vk == VK_FORMAT_D16_UNORM || im->f.vk == VK_FORMAT_D32_SFLOAT) return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (im->f.vk == VK_FORMAT_S8_UINT) return VK_IMAGE_ASPECT_STENCIL_BIT;
    VRED_ONCE("%s of a packed depth-stencil texture (format %#x) is not on Vulkan yet: NVN's buffer layout interleaves what Vulkan copies by aspect", what, im->d.format);
    return 0;
}
// Buffer ↔ texture: c->src is the buffer's guest address. Rows are SetCopyRowStride bytes apart (tightly packed without it), layers / slices SetCopyImageStride
static void cp_note(const vka_img *d, unsigned lv_tex, int dropped);
static uint64_t g_cp_astc_raw;   // (Lichii: buffer copies of ASTC textures, copy_bt)
static void copy_bt(const p_copy_b2t *c, int to_tex) {
    if (!c->tex) return;
    vka_img *im = vka_tex_get(c->tex, g_cb);
    if (!im) return;
    vka_tex_unscale(im, g_cb, to_tex ? "a buffer → texture copy" : "a texture → buffer copy");   // (Lichii: the buffer's texels are the texture's size)
    if (im->tall) { VRED_ONCE("%s of texture serial %llu, made at half its height (DM_VK_TALL_TEX): skipped", to_tex ? "buffer to texture copy" : "texture to buffer copy", (unsigned long long)im->serial); return; }
    if (to_tex && !vka_tex_own_w(im, g_cb)) return;
    VkImageAspectFlags asp = copy_aspect(im, to_tex ? "buffer → texture copy" : "texture → buffer copy"); if (!asp) return;
    // Lichii: an ASTC texture's image is BC1 / BC3 on a device without ASTC, so a copy of ASTC blocks from or into a buffer moves bytes of another block
    // size; counted, not yet decoded
    if (im->f.astc_bw && ++g_cp_astc_raw && (g_cp_astc_raw <= 8 || !(g_cp_astc_raw & (g_cp_astc_raw - 1)))) { VRED("%s of ASTC texture serial %llu %ux%u layers %u format %#x (image VkFormat %d) level %u region %dx%d: ASTC blocks copied as BC blocks (%llu so far)",
                                                                              to_tex ? "buffer → texture copy" : "texture → buffer copy", (unsigned long long)im->serial, im->d.width, im->d.height, im->layers, im->d.format, im->f.vk,
                                                                              c->has_view && c->view.set_levels ? c->view.base_level : 0, c->r.width, c->r.height, (unsigned long long)g_cp_astc_raw); }
    if (im->samples > 1) { VRED_ONCE("buffer copy of a multisampled texture"); return; }
    const vka_fmt *f = &im->f;
    unsigned lv = c->has_view && c->view.set_levels ? c->view.base_level : 0, l0 = c->has_view && c->view.set_layers ? c->view.min_layer : 0;
    { unsigned lvt = lv; int ok = vka_img_lv(im, &lv); if (to_tex) cp_note(im, lvt, !ok); if (!ok) return; }
    if (c->r.width <= 0 || c->r.height <= 0) return;
    size_t row = S.copy_stride ? (size_t)S.copy_stride : (size_t)((c->r.width + f->bw - 1) / f->bw) * f->bpb, rows = (size_t)(c->r.height + f->bh - 1) / f->bh;
    size_t img = S.copy_img_stride ? (size_t)S.copy_img_stride : row * rows;
    int is3d = im->depth > 1 || c->tex->d.target == NVN_TEXTURE_TARGET_3D, nz = c->r.depth > 0 ? c->r.depth : 1;
    // EglantinePS5: a texture stored in a wider format than its own (vka_fmt.fx, vka_tex.c fmt_of_slow: a digging game's RGB32F and A2B10G10R10 SNORM textures on
    // the PS5's RADV, which has no image of either): the buffer's texels are not the image's, so a raw copy would fill it with shifted texels (or, from the image, write
    // past the buffer's rows). Into the texture: converted on the CPU (vka_tex_fx_b2t). Into the buffer: not yet (the copy is the GPU's; the buffer keeps what it held)
    if (__builtin_expect(f->fx, 0)) {
        const VkImageSubresourceLayers sub = {asp, lv, is3d ? 0 : l0 + (uint32_t)c->r.zoffset, is3d ? 1 : (uint32_t)nz};
        if (!to_tex) VRED_ONCE("texture → buffer copy of texture serial %llu format %#x, stored as VkFormat %d on this device: not converted back yet, the buffer keeps what it held", (unsigned long long)im->serial, im->d.format, f->vk);
        else if (vka_tex_fx_b2t(im, g_cb, c->src, (size_t)S.copy_stride, (size_t)S.copy_img_stride, &sub, (VkOffset3D){c->r.xoffset, c->r.yoffset, is3d ? c->r.zoffset : 0},
                                (VkExtent3D){(uint32_t)c->r.width, (uint32_t)c->r.height, is3d ? (uint32_t)nz : 1})) vka_img_written(im);
        g_stat_ops++;
        vka_barrier(g_cb);
        return;
    }
    if (row % f->bpb) { VRED_ONCE("buffer copy row stride %zu is not a whole number of %u-byte blocks", row, f->bpb); return; }
    uint64_t span = img * (size_t)(nz - 1) + row * (rows - 1) + (size_t)((c->r.width + f->bw - 1) / f->bw) * f->bpb;
    VkBuffer b; VkDeviceSize o;
    if (!vka_addr_np(c->src, span, &b, &o, VKA_NP_COPY)) { static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 8) VRED("%s at %#llx (%llu bytes) is not in placed guest RAM", to_tex ? "buffer → texture copy source" : "texture → buffer copy destination", (unsigned long long)c->src, (unsigned long long)span); return; }
    vka_span s = {0}; VkDeviceSize al = asp == VK_IMAGE_ASPECT_COLOR_BIT ? (f->bpb % 4 == 0 ? f->bpb : f->bpb % 2 == 0 ? 2 * f->bpb : 4 * f->bpb) : 4;   // a whole block and a multiple of 4
    int bounce = o % al != 0 || (img % row) != 0;   // Vulkan wants block-aligned offsets and layers a whole number of rows apart
    if (bounce) {
        size_t wb = (size_t)((c->r.width + f->bw - 1) / f->bw) * f->bpb;
        if (!vka_scratch(wb * rows * (size_t)nz, al * 16, &s)) return;
        if (to_tex) for (int z = 0; z < nz; z++) for (size_t y = 0; y < rows; y++) { VkBufferCopy bc = {o + z * img + y * row, s.off + (z * rows + y) * wb, wb}; vk.vkCmdCopyBuffer(g_cb, b, s.buf, 1, &bc); }
        if (to_tex) vka_barrier(g_cb);
        row = wb; img = wb * rows;
    }
    // One region: array layers lie bufferRowLength × bufferImageHeight texels apart (img bytes), as 3D slices do
    const VkBufferImageCopy rg = {bounce ? s.off : o, (uint32_t)(row / f->bpb * f->bw), (uint32_t)(img / row * f->bh),
        {asp, lv, is3d ? 0 : l0 + (uint32_t)c->r.zoffset, is3d ? 1 : (uint32_t)nz}, {c->r.xoffset, c->r.yoffset, is3d ? c->r.zoffset : 0}, {(uint32_t)c->r.width, (uint32_t)c->r.height, is3d ? (uint32_t)nz : 1}};
    if (to_tex) { vk.vkCmdCopyBufferToImage(g_cb, bounce ? s.buf : b, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg); vka_img_copied(im, lv); }
    else {
        vka_tex_gw_opaque(c->src, span);
        vk.vkCmdCopyImageToBuffer(g_cb, im->img, VK_IMAGE_LAYOUT_GENERAL, bounce ? s.buf : b, 1, &rg);
        if (bounce) {
            vka_barrier(g_cb);
            size_t wb = row, srow = S.copy_stride ? (size_t)S.copy_stride : wb, simg = S.copy_img_stride ? (size_t)S.copy_img_stride : srow * rows;
            for (int z = 0; z < nz; z++) for (size_t y = 0; y < rows; y++) { VkBufferCopy bc = {s.off + (z * rows + y) * wb, o + z * simg + y * srow, wb}; vk.vkCmdCopyBuffer(g_cb, s.buf, b, 1, &bc); }
        }
    }
    g_stat_ops++;
    vka_barrier(g_cb);
}
// Lichii: copies into a texture's levels its image leaves out (a sparse texture made dense from a coarser level, vka_tex.c dense_floor), and into the
// levels it keeps, by destination, for the line every 1800 presents (lost updates of the 68-layer arrays?)
static uint64_t g_cp_drop, g_cp_kept_sparse;
void vka_copy_drop_stats(uint64_t *dropped, uint64_t *kept) { *dropped = g_cp_drop; *kept = g_cp_kept_sparse; }
static void cp_note(const vka_img *d, unsigned lv_tex, int dropped) {
    if (!d->base) return;
    if (!dropped) { g_cp_kept_sparse++; return; }
    g_cp_drop++;
    static int n; if (n++ < 16) VLOG("copy into texture serial %llu %ux%u layers %u format %#x level %u: its image starts at level %u, the copy is dropped", (unsigned long long)d->serial,
                                      d->d.width, d->d.height, d->layers, d->d.format, lv_tex, d->base);
}
// EglantinePS5 (DM_VK_LINEAR_SRC, live, default 1; 0: from the image, as before): a copy out of a linear texture the GPU once wrote. Its image was taken for its content from that
// write on, and what the CPU wrote into its storage later was never seen: a tennis game draws its letters with the CPU into a linear 8192x2048 R8 texture the GPU cleared at
// the start, and copies them from there into its glyph atlas, which stayed empty (no text at all). The GPU's writes are copied back into the storage at the end of their
// submission, so from then on the storage is the content of both: the copy reads it there, as a buffer. 0 = not this case
static int copy_lin(const p_copy_t2t *c, const vka_img *s, const vka_img *d) {
    // (EglantinePS5, DM_VK_TALL_TEX: one made at half its height, never written by the GPU: its storage is its content, the image has not its rows)
    if (s->tall ? s->gpu_owned : !s->gpu_owned || !s->lin_back || s->wb_pending) return 0;
    if (!s->mem || !(s->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) return 0;
    if (s->samples > 1 || d->samples > 1 || s->scaled || s->f.bw != 1 || d->f.bw != 1 || s->f.fx || d->f.fx || s->f.kind > 2 || d->f.kind > 2 || s->f.bpb != d->f.bpb || s->depth > 1 || d->depth > 1 || s->layers > 1
        || d->rs || (c->flags & (DM_COPY_RESOLVE | NVN_COPY_FLAGS_MIRROR_X_BIT | NVN_COPY_FLAGS_MIRROR_Y_BIT | NVN_COPY_FLAGS_MIRROR_Z_BIT)) || c->sr.width != c->dr.width || c->sr.height != c->dr.height || c->sr.width <= 0 || c->sr.height <= 0 || c->sr.xoffset < 0 || c->sr.yoffset < 0 || c->sr.zoffset > 0 || c->sr.depth > 1 || c->dr.depth > 1
        || (c->has_sv && ((c->sv.set_levels && c->sv.base_level) || (c->sv.set_layers && c->sv.min_layer)))
        || (uint32_t)(c->sr.xoffset + c->sr.width) > s->w || (uint32_t)(c->sr.yoffset + c->sr.height) > (s->tall ? (uint32_t)s->d.height : s->h) || (!s->tall && !VKA_ENV("DM_VK_LINEAR_SRC", 1))) return 0;
    const size_t row = s->d.stride ? s->d.stride : (size_t)s->w * s->f.bpb;
    const uint64_t at = (uint64_t)(uintptr_t)s->mem + (uint64_t)row * (uint32_t)c->sr.yoffset + (uint64_t)s->f.bpb * (uint32_t)c->sr.xoffset;
    VkBuffer b; VkDeviceSize o;
    if (row % s->f.bpb || !vka_addr(at, (uint64_t)row * (uint32_t)(c->sr.height - 1) + (uint64_t)s->f.bpb * (uint32_t)c->sr.width, &b, &o, NULL)) return 0;
    static uint64_t n; if (++n <= 4 || !(n & (n - 1))) VLOG("copy out of linear texture serial %llu %ux%u format %#x, %dx%d at %d,%d into serial %llu: read from its storage, the CPU may have written it since the GPU did (DM_VK_LINEAR_SRC; %llu so far)",
        (unsigned long long)s->serial, s->w, s->h, s->d.format, c->sr.width, c->sr.height, c->sr.xoffset, c->sr.yoffset, (unsigned long long)d->serial, (unsigned long long)n);
    p_copy_b2t r; memset(&r, 0, sizeof r); r.src = at; r.tex = c->dst; r.view = c->dv; r.has_view = c->has_dv; r.r = c->dr;
    const int64_t st = S.copy_stride, si = S.copy_img_stride;
    S.copy_stride = (int64_t)row; S.copy_img_stride = 0; copy_bt(&r, 1); S.copy_stride = st; S.copy_img_stride = si;
    return 1;
}
#include "vka_copy_order.h"   // (EglantinePS5: copy_swaps)
static void copy_t2t(const p_copy_t2t *c) {
    if (!c->src || !c->dst) return;
    vka_img *s = vka_tex_get(c->src, g_cb), *d = vka_tex_get(c->dst, g_cb);
    if (!s || !d) return;
    const int swaps = copy_swaps(c);
    if (!swaps && copy_lin(c, s, d)) return;
    if (s->tall || d->tall) { VRED_ONCE("texture copy serial %llu to %llu: one is made at half its height (DM_VK_TALL_TEX): skipped", (unsigned long long)s->serial, (unsigned long long)d->serial); return; }
    if (!vka_tex_own_w(d, g_cb)) return;
    vka_tex_rs_sync(d, g_cb);   // (EglantinePS5: its tiles bound before the copy writes them)
    if (s->f.astc_bw && d->f.astc_bw && !vka_tex_astc_copy(s, d, g_cb)) return;   // (Lichii: one BC block size on both sides, BC1 for opaque ASTC)
    unsigned sl = c->has_sv && c->sv.set_levels ? c->sv.base_level : 0, dl = c->has_dv && c->dv.set_levels ? c->dv.base_level : 0;
    unsigned sz0 = c->has_sv && c->sv.set_layers ? c->sv.min_layer : 0, dz0 = c->has_dv && c->dv.set_layers ? c->dv.min_layer : 0;
    { unsigned dlt = dl; int ok = vka_img_lv(d, &dl); cp_note(d, dlt, !ok); if (!ok) return; }
    if (!vka_img_lv(s, &sl)) return;
    VkImageAspectFlags sa = s->aspect & (s->f.kind >= 3 ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT), da = d->aspect;
    if ((sa == VK_IMAGE_ASPECT_COLOR_BIT) != (da == VK_IMAGE_ASPECT_COLOR_BIT)) { VRED_ONCE("texture copy between a color and a depth texture (formats %#x → %#x)", c->src->d.format, c->dst->d.format); return; }
    sa &= da;
    int s3 = s->depth > 1, d3 = d->depth > 1, nz = c->sr.depth > 0 ? c->sr.depth : 1;
    VkImageSubresourceLayers ss = {sa, sl, s3 ? 0 : sz0 + (uint32_t)c->sr.zoffset, s3 ? 1 : (uint32_t)nz}, ds = {sa, dl, d3 ? 0 : dz0 + (uint32_t)c->dr.zoffset, d3 ? 1 : (uint32_t)nz};
    if (ss.baseArrayLayer + ss.layerCount > s->layers || ds.baseArrayLayer + ds.layerCount > d->layers) { VRED_ONCE("texture copy layers out of range"); return; }
    // Lichii: with an image at the render scale the regions are in each image's own texels, and sides that differ in size then are a blit (filtered for
    // colour formats that filter; integer and depth formats blitted nearest). What neither a copy nor a blit takes (a resolve, mirroring, 3D, other formats, no blits of
    // the format) has both images made at their own size first
    const uint32_t mirror = NVN_COPY_FLAGS_MIRROR_X_BIT | NVN_COPY_FLAGS_MIRROR_Y_BIT | NVN_COPY_FLAGS_MIRROR_Z_BIT;
    int32_t sx0 = c->sr.xoffset, sy0 = c->sr.yoffset, sx1 = sx0 + c->sr.width, sy1 = sy0 + c->sr.height, dx0 = c->dr.xoffset, dy0 = c->dr.yoffset, dx1 = dx0 + c->dr.width, dy1 = dy0 + c->dr.height;
    int scale_blit = 0;
    if (s->scaled || d->scaled) {
        #define SC(im, v) ((im)->scaled ? vka_scaled(v) : (v))
        int same = SC(s, sx1) - SC(s, sx0) == SC(d, dx1) - SC(d, dx0) && SC(s, sy1) - SC(s, sy0) == SC(d, dy1) - SC(d, dy0);
        VkFormatProperties sp, dp; vk.vkGetPhysicalDeviceFormatProperties(V.pd, s->f.vk, &sp); vk.vkGetPhysicalDeviceFormatProperties(V.pd, d->f.vk, &dp);
        int copy = same && s->f.bpb == d->f.bpb && s->f.bw == d->f.bw && s->f.bh == d->f.bh;
        int blit = s->f.kind == d->f.kind && (s->f.kind < 3 || s->f.vk == d->f.vk) && (sp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) && (dp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
        if ((c->flags & (DM_COPY_RESOLVE | mirror)) || s3 || d3 || s->samples > 1 || d->samples > 1 || (!copy && !blit)) {
            vka_tex_unscale(s, g_cb, "a texture copy"); vka_tex_unscale(d, g_cb, "a texture copy"); }
        sx0 = SC(s, sx0); sy0 = SC(s, sy0); sx1 = SC(s, sx1); sy1 = SC(s, sy1); dx0 = SC(d, dx0); dy0 = SC(d, dy0); dx1 = SC(d, dx1); dy1 = SC(d, dy1);
        scale_blit = (s->scaled || d->scaled) && !copy;
        #undef SC
    }
    if (c->flags & DM_COPY_RESOLVE && s->samples > 1 && d->samples == 1) {
        VkImageResolve r = {ss, {c->sr.xoffset, c->sr.yoffset, 0}, ds, {c->dr.xoffset, c->dr.yoffset, 0}, {(uint32_t)c->sr.width, (uint32_t)c->sr.height, 1}};
        if (sa == VK_IMAGE_ASPECT_COLOR_BIT) vk.vkCmdResolveImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        else VRED_ONCE("depth resolve is not on Vulkan yet");
    } else if (!scale_blit && !swaps && sx1 - sx0 == dx1 - dx0 && sy1 - sy0 == dy1 - dy0 && !(c->flags & mirror) && s->samples == d->samples && s->f.bpb == d->f.bpb && s->f.bw == d->f.bw && s->f.bh == d->f.bh) {
        VkImageCopy r = {ss, {sx0, sy0, s3 ? c->sr.zoffset : 0}, ds, {dx0, dy0, d3 ? c->dr.zoffset : 0}, {(uint32_t)(sx1 - sx0), (uint32_t)(sy1 - sy0), s3 ? (uint32_t)nz : 1}};
        if (d->rs && !d3 && d->rs_tw && d->rs_th && dl < vks_tiled(d->rs)) {
            // EglantinePS5: into a residency image's tiled level, only its bound tiles (vka_tex_rs_sync bound what the game maps): runs of bound tiles a row, a layer at a time
            static uint64_t kept, cut; uint32_t tw = d->rs_tw, th = d->rs_th;
            for (uint32_t ly = 0; ly < ds.layerCount; ly++)
                for (int32_t ty = dy0 / (int32_t)th; ty * (int32_t)th < dy1; ty++)
                    for (int32_t tx = dx0 / (int32_t)tw, t1; tx * (int32_t)tw < dx1; tx = t1 + 1) {
                        for (t1 = tx; t1 * (int32_t)tw < dx1 && vks_tile_bound(d->rs, dl, ds.baseArrayLayer + ly, (uint32_t)t1, (uint32_t)ty); t1++) {}
                        if (t1 == tx) { cut++; continue; }
                        int32_t rx0 = tx * (int32_t)tw > dx0 ? tx * (int32_t)tw : dx0, rx1 = t1 * (int32_t)tw < dx1 ? t1 * (int32_t)tw : dx1;
                        int32_t ry0 = ty * (int32_t)th > dy0 ? ty * (int32_t)th : dy0, ry1 = (ty + 1) * (int32_t)th < dy1 ? (ty + 1) * (int32_t)th : dy1;
                        VkImageCopy p = r;
                        p.srcSubresource.baseArrayLayer = ss.baseArrayLayer + ly; p.srcSubresource.layerCount = 1;
                        p.dstSubresource.baseArrayLayer = ds.baseArrayLayer + ly; p.dstSubresource.layerCount = 1;
                        p.srcOffset.x = sx0 + (rx0 - dx0); p.srcOffset.y = sy0 + (ry0 - dy0); p.dstOffset.x = rx0; p.dstOffset.y = ry0;
                        p.extent.width = (uint32_t)(rx1 - rx0); p.extent.height = (uint32_t)(ry1 - ry0); p.extent.depth = 1;
                        vk.vkCmdCopyImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &p); kept++;
                    }
            if (cut && !(cut & (cut - 1))) VLOG("texture copies into residency images: %llu parts into bound tiles, %llu tile runs left out (not bound)", (unsigned long long)kept, (unsigned long long)cut);
        } else
        vk.vkCmdCopyImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    } else {   // a scaled, mirrored or format-changing copy: a blit (filtered with LINEAR_FILTER)
        if (!scale_blit && (s->f.kind != d->f.kind || (s->f.kind && s->f.kind < 3) || s->f.bw > 1 || d->f.bw > 1 || s->samples > 1 || d->samples > 1)) {
            VRED_ONCE("texture copy %#x → %#x needs a draw (integer, compressed, multisampled or depth with scaling)", c->src->d.format, c->dst->d.format); return; }
        int x0 = sx0, x1 = sx1, y0 = sy0, y1 = sy1, t;
        if (c->flags & NVN_COPY_FLAGS_MIRROR_X_BIT) { t = x0; x0 = x1; x1 = t; }
        if (c->flags & NVN_COPY_FLAGS_MIRROR_Y_BIT) { t = y0; y0 = y1; y1 = t; }
        VkImageBlit r = {ss, {{x0, y0, 0}, {x1, y1, 1}}, ds, {{dx0, dy0, 0}, {dx1, dy1, 1}}};
        VkFormatProperties fp; vk.vkGetPhysicalDeviceFormatProperties(V.pd, s->f.vk, &fp);
        VkFilter fl = ((c->flags & NVN_COPY_FLAGS_LINEAR_FILTER_BIT) || scale_blit) && s->f.kind == 0 && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        vk.vkCmdBlitImage(g_cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r, fl);
    }
    vka_img_copied(d, dl); g_stat_ops++;
    vka_barrier(g_cb);
}

// Lichii: nvnCommandBufferConvertCooperativeVectorMatrix, on the CPU as the console's driver converts (hle_nvn.c nvn_coopvec_convert), once the GPU has done what the
// submission recorded before it: the part ends there, signalling a timeline of its own, and the replay waits for that. The parts after it see the CPU's writes (the
// queue submit makes host writes visible). Without a part left (NCHUNK), or without the GPU, it converts at once
static VkSemaphore g_coop_sem;   // (Lichii: at file scope for the teardown)
static void coopvec_convert(const p_coopvec_convert *c) {
    static uint64_t val;
    if (g_cb && !g_coop_sem) {
        VkSemaphoreTypeCreateInfo ti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
        VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ti};
        if (vk.vkCreateSemaphore(V.dev, &si, NULL, &g_coop_sem)) { g_coop_sem = VK_NULL_HANDLE; VRED_ONCE("cooperative-vector conversion: no timeline semaphore: converted without waiting for the GPU"); }
    }
    if (g_cb && g_coop_sem) {
        vka_rp_end();
        int signalled = g_psy.ns < PWS;
        if (signalled) { g_psy.ss[g_psy.ns] = g_coop_sem; g_psy.sv[g_psy.ns++] = ++val; }
        if (signalled && chunk()) {
            vka_sub_sync();   // (the part is submitted on the encoder thread when it is on; DM_VK_SUBMIT_LIST: from the list)
            VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_coop_sem, .pValues = &val};
            VkResult r = vk.vkWaitSemaphores(V.dev, &wi, vka_hang_ns());
            if (r) VRED("cooperative-vector conversion: the submission's work before it not done in %.1f s (%d): converted anyway", vka_hang_ns() / 1e9, r);
        } else {
            if (signalled) g_psy.ns--, val--;
            VRED_ONCE("cooperative-vector conversion in a submission of more than %d parts: converted without waiting for the GPU", NCHUNK);
        }
    }
    nvn_coopvec_convert((const uint8_t *)(uintptr_t)c->src, &c->sd, (uint8_t *)(uintptr_t)c->dst, &c->dd, (uint32_t)c->rows, (uint32_t)c->cols);
}

static int rc_known(uint64_t a, uint64_t *v) {   // a counter at a: 0 for a timestamp report earlier in this submission, else what memory holds now (0 = unknown)
    for (int i = 0; i < g_nrc_ts; i++) if (g_rc_ts[i] == a) { *v = 0; return 1; }
    if (!vka_addr(a, 8, NULL, NULL, NULL)) return 0;
    memcpy(v, (const void *)(uintptr_t)a, 8); return 1;
}

// Every 10 s: the render conditions decided, skipped and changed since the last decision at the same address
// EglantinePS5 (the vanishing objects of a racing game's races): the same by address, and against the decision the game's thread would have made when it submitted
// (DM_VK_RC_SUBMIT, rcs_* below). One DM_VK_RC_STATS line on stderr every DM_VK_RC_STATS_EVERY frames (600; 0 = none), the addresses decided most often on a
// DM_VK_RC_ADDR line, and for the first DM_VK_RC_SEQ periods (3) the conditions, counter reports and counter resets (Z) of two submissions in replay order (DM_VK_RC_SEQ lines).
// All of it on the replay thread but the submit walk's own counters (atomics)
typedef struct { uint64_t addr, x, y; uint32_t n, skip, flip, mm; uint8_t last, kind; } rc_ent;   // kind: 0 / 1 render if equal / not equal, +2 compute, +4 copy
static rc_ent g_rcl[1024];
static uint64_t g_rc_n, g_rc_skip, g_rc_flip, g_rc_frame0;
static struct { uint64_t n, skip, flip, unknown, forced, reports, rep_cpu, lost, extra, desync, taken, evict, period; int seq_left, seq_subs; char seq[1536]; int seq_n; } g_rcs_st;
static _Atomic uint64_t g_rcs_walks, g_rcs_walk_ns, g_rcs_conds, g_rcs_reports;   // the game's thread: submissions walked, the time, their conditions and reports
static void rc_seq(const char *fmt, ...) {
    if (g_rcs_st.seq_subs <= 0 || g_rcs_st.seq_n >= (int)sizeof g_rcs_st.seq - 64) return;
    va_list ap; va_start(ap, fmt); g_rcs_st.seq_n += vsnprintf(g_rcs_st.seq + g_rcs_st.seq_n, sizeof g_rcs_st.seq - (size_t)g_rcs_st.seq_n, fmt, ap); va_end(ap);
    if (g_rcs_st.seq_n >= (int)sizeof g_rcs_st.seq) g_rcs_st.seq_n = (int)sizeof g_rcs_st.seq - 1;
}
static void rc_seq_flush(uint64_t fence) {   // a submission's end
    if (g_rcs_st.seq_subs <= 0) return;
    if (g_rcs_st.seq_n) { vka_errf("DM_VK_RC_SEQ frame=%llu fence=%llu:%s\n", (unsigned long long)vka_job_frame(), (unsigned long long)fence, g_rcs_st.seq); g_rcs_st.seq_subs--; }
    g_rcs_st.seq_n = 0; g_rcs_st.seq[0] = 0;
}
static void rc_period(void) {   // (vka_rp_sub_begin)
    const int every = VKA_ENV("DM_VK_RC_STATS_EVERY", 600);
    if (every <= 0) return;
    const uint64_t per = vka_job_frame() / (uint64_t)every;
    if (per == g_rcs_st.period) return;
    const int first = !g_rcs_st.period; g_rcs_st.period = per;
    const int busy = g_rcs_st.n >= 4 * (uint64_t)every;   // (a race: a racing game decides 15-19 a frame there, under 1 in its menus)
    if (!first) {
        vka_errf("DM_VK_RC_STATS frame=%llu force=%d submit=%d decided=%llu skipped=%llu flips=%llu unknown=%llu forced=%llu reports=%llu reports_cpu_value=%llu "
                        "submit_decisions=%llu submit_draw_replay_skip=%llu submit_skip_replay_draw=%llu desync=%llu table_evictions=%llu submit_walks=%llu submit_walk_us=%llu\n",
                (unsigned long long)vka_job_frame(), VKA_ENV("DM_VK_RC_FORCE", 0), VKA_ENV("DM_VK_RC_SUBMIT", 0), (unsigned long long)g_rcs_st.n, (unsigned long long)g_rcs_st.skip, (unsigned long long)g_rcs_st.flip,
                (unsigned long long)g_rcs_st.unknown, (unsigned long long)g_rcs_st.forced, (unsigned long long)g_rcs_st.reports, (unsigned long long)g_rcs_st.rep_cpu, (unsigned long long)g_rcs_st.taken,
                (unsigned long long)g_rcs_st.lost, (unsigned long long)g_rcs_st.extra, (unsigned long long)g_rcs_st.desync, (unsigned long long)g_rcs_st.evict,
                (unsigned long long)atomic_exchange(&g_rcs_walks, 0), (unsigned long long)(atomic_exchange(&g_rcs_walk_ns, 0) / 1000));
        char b[2048]; int k = 0, shown = 0;   // the 16 addresses decided most often: address:kind decided/skipped/flips/mismatches and the two counters last read
        for (int r = 0; r < 16 && k < (int)sizeof b - 120; r++) {
            int bi = -1; for (int i = 0; i < 1024; i++) if (g_rcl[i].n && (bi < 0 || g_rcl[i].n > g_rcl[bi].n)) bi = i;
            if (bi < 0) break;
            const rc_ent *e = &g_rcl[bi]; shown++;
            k += snprintf(b + k, sizeof b - (size_t)k, " %llx:%s%s n=%u skip=%u flip=%u mm=%u x=%llx y=%llx;", (unsigned long long)e->addr, e->kind & 4 ? "copy-" : e->kind & 2 ? "compute-" : "", e->kind & 1 ? "ne" : "eq",
                          e->n, e->skip, e->flip, e->mm, (unsigned long long)e->x, (unsigned long long)e->y);
            g_rcl[bi].n = 0;
        }
        if (shown) vka_errf("DM_VK_RC_ADDR frame=%llu%s\n", (unsigned long long)vka_job_frame(), b);
    }
    for (int i = 0; i < 1024; i++) g_rcl[i].n = g_rcl[i].skip = g_rcl[i].flip = g_rcl[i].mm = 0;   // (addr and last stay: a flip is counted across periods)
    g_rcs_st.n = g_rcs_st.skip = g_rcs_st.flip = g_rcs_st.unknown = g_rcs_st.forced = g_rcs_st.reports = g_rcs_st.rep_cpu = g_rcs_st.lost = g_rcs_st.extra = g_rcs_st.desync = g_rcs_st.taken = g_rcs_st.evict = 0;
    if (first) g_rcs_st.seq_left = VKA_ENV("DM_VK_RC_SEQ", 3);
    if (g_rcs_st.seq_left > 0 && busy) { g_rcs_st.seq_left--; g_rcs_st.seq_subs = 2; g_rcs_st.seq_n = 0; g_rcs_st.seq[0] = 0; }
}
// One decision: kind as rc_ent's, the counters read (known: both readable), the decision taken, and mm: the game's thread decided otherwise at the submit (rcs_take)
static void rc_note_at(uint64_t addr, int kind, int known, uint64_t x, uint64_t y, int skip, int mm) {
    g_rc_n++; g_rc_skip += skip; g_rcs_st.n++; g_rcs_st.skip += skip; if (!known) g_rcs_st.unknown++;
    unsigned k = (unsigned)((addr >> 3) * 0x9E3779B1u) & 1023;
    rc_ent *e = &g_rcl[k];
    if (e->addr != addr) { if (e->n) g_rcs_st.evict++; *e = (rc_ent){addr, x, y, 0, 0, 0, 0, (uint8_t)skip, (uint8_t)kind}; }
    else if (e->last != skip) { g_rc_flip++; g_rcs_st.flip++; e->flip++; }
    e->n++; e->skip += skip; e->mm += mm; e->last = (uint8_t)skip; e->kind = (uint8_t)kind; e->x = x; e->y = y;
    rc_seq(" C%s%s@%llx(%llx,%llx%s)%s%s", kind & 4 ? "p" : kind & 2 ? "c" : "", kind & 1 ? "ne" : "eq", (unsigned long long)(addr & 0xffffffffffull), (unsigned long long)x, (unsigned long long)y, known ? "" : ",?",
           skip ? "SKIP" : "draw", mm ? "!" : "");
    if (g_rc_n & 63) return; uint64_t t = now_ns();   // (EglantinePS5: the clock once in 64 decisions, was at each)
    if (t >= g_rc_frame0 + 10000000000ull) {
        if (g_rc_frame0) VLOG("render conditions in the last 10 s: %llu decided, %llu skipped, %llu changed since the last decision at the same address",
                              (unsigned long long)g_rc_n, (unsigned long long)g_rc_skip, (unsigned long long)g_rc_flip);
        g_rc_frame0 = t; g_rc_n = g_rc_skip = g_rc_flip = 0;
    }
}
// Lichii: a report's counter word whose value does not depend on the GPU (a timestamp's under the profile's render conditions: 0; samples passed: 1;
// the other counters: 0) is written when the replay reaches the report, in the order the GPU would write it, and the completion thread then writes only the time beside it
// (returns 1). Written at completion, it landed at a time set by the GPU's progress: a racing game reports a timestamp onto a word its CPU sets to 1 and draws only while
// the word differs from the next (SetRenderEnableConditional, render if not equal), so whether the completion of an earlier frame's report had overwritten the CPU's newer 1
// when the replay reached the condition decided whether those draws ran: background objects came and went from frame to frame
// EglantinePS5 (DM_VK_RC_SUBMIT=2): write 0 = the game's thread wrote it when it submitted (rcs_walk), in the game's own order with its CPU writes; not again here
// EglantinePS5: samples passed is a count that goes up by one at every report and is 0 again at the queue's reset (rc_samples_reset), as if a sample had passed since the
// report before. It was 1 at every report: enough where the condition compares one report with a 0 beside it (an adventure game, an older racing game: still not equal), but
// a party game reports into both words of a condition and draws while they differ: 1 and 1, so nearly all its conditional draws were skipped (238800 of
// 241800 in 10 s) and its lit 3D world was black. Until the samples are counted for real, what a query asks about counts as visible. DM_VK_SAMPLES_COUNT=0: 1 as before
// EglantinePS5: a condition of the replay's own report. The replay writes a report's CPU-known counter (rc_counter: samples passed, mostly) into guest memory and reads it back there at the condition, which the
// GPU would do in that order; the game's CPU, a frame ahead, may have cleared the word for its next frame in between (the replay is late, not the game), and the draws under
// the condition are then skipped: gone for that frame. The counts written are kept here by address; a condition that finds another value than the one written in the same
// frame is counted and told (at most 16 lines in 10 s). DM_VK_RC_OWN=1 (live, default 0): it takes the value written. Only the replay thread
enum { RCO_N = 4096 };
static struct { uint64_t a, f, v; } g_rco[RCO_N];
static unsigned rco_at(uint64_t a) { return (unsigned)(((a >> 3) * 0x9E3779B97F4A7C15ull) >> 52); }
static void rco_put(uint64_t a, uint64_t v) { const unsigned k = rco_at(a); g_rco[k].a = a; g_rco[k].f = vka_job_frame(); g_rco[k].v = v; }
static int rco_differs(uint64_t a, uint64_t mem, uint64_t *own) {
    const unsigned k = rco_at(a); if (g_rco[k].a != a || g_rco[k].f != vka_job_frame() || g_rco[k].v == mem) return 0;
    *own = g_rco[k].v; return 1;
}
#include "vka_rc_late.h"   // (EglantinePS5: rc_late_*, rc_samples_reset)
static int rc_counter_w(uint64_t a, uint32_t t, int write, uint64_t *samples) {   // samples: the count, of the queue replayed or of the game's thread
    const int ts = t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP;
    if (ts && write && samples == &S.samples && rc_late()) { const int l = rc_late_take(a); if (l >= 0) return l; } if (ts && !DM_GAME_RENDER_COND) return 0;   // (a timestamp's counter is the time otherwise: known at completion only)
    uint64_t v = t != NVN_COUNTER_TYPE_SAMPLES_PASSED ? 0 : VKA_ENV("DM_VK_SAMPLES_COUNT", 1) ? ++*samples : 1;
    if (write) memcpy(nvn_direct_writable(a), &v, 8);
    if (write && samples == &S.samples) rco_put(a, v);
    return 1;
}
// ---------- Render conditions decided when the game submits (DM_VK_RC_SUBMIT) ----------
// The replay reads a condition's two counters from guest memory when it reaches the record, up to a frame after the game submitted it (vka_worker.c), and writes a
// report's CPU-known counter (rc_counter) then too. The game's own writes to those words (a racing game sets a word to 1 on its CPU, reports a timestamp onto it,
// whose counter reads 0, and draws while the word differs from the next) are not ordered with either: a report of frame N replayed after the game set the word for
// frame N + 1 clears it, and frame N + 1's draws under the condition are skipped; a condition of frame N replayed after that write draws what frame N had not asked
// for. Which of the two happens is the two threads' timing, frame by frame.
// DM_VK_RC_SUBMIT (live per submission, default 0 = none of this): 1 = the game's thread walks each submission's lists as the replay will (calls, jumps) and decides
// each condition from what memory holds then, reports earlier in the same submission counted as written; the replay decides as before and counts where the two
// differ (DM_VK_RC_STATS submit_draw_replay_skip / submit_skip_replay_draw: 0 over a race = the timing does not matter). 2 = the replay takes the submit's decisions,
// and the reports' CPU-known counters are written by the game's thread at the submit (the order a GPU with no latency gives), not by the replay.
// A decision is matched to its record by address: a walk that differs from the replay's (a list cut, changed after the submit) is seen at the first record that
// does not match, and the rest of that submission is decided by the replay as before (desync)
static struct { vka_rcd *d; int n, i, mode; } g_rcs;   // the submission being replayed
int vka_rc_submit_mode(void) { const int m = VKA_ENV("DM_VK_RC_SUBMIT", 0); return m < 0 ? 0 : m > 2 ? 2 : m; }
static uint64_t g_rcs_samples;   // (mode 2: samples passed on the game's thread, one count for all queues; under the submit lock)
typedef struct { vka_rcd *d; int n, cap, mode, nts; uint64_t ts[RC_PEND]; } rcs_ctx;
static int rcs_known(const rcs_ctx *c, uint64_t a, uint64_t *v) {   // rc_known on the game's thread (mode 2: the reports are in memory already)
    for (int i = 0; i < c->nts; i++) if (c->ts[i] == a) { *v = 0; return 1; }
    if (!vka_addr(a, 8, NULL, NULL, NULL)) return 0;
    memcpy(v, (const void *)(uintptr_t)a, 8); return 1;
}
// EglantinePS5 (DM_VK_NULL_CALL, default 1; 0 = as before: the walks read address 0): a call of a null command handle (vka.h vka_call_list) is a call of an empty list, as a
// null handle given to a submission is (vka_rp_exec). A tennis game records one in the first frame after its title screen, two lists deep, and the shader
// look-ahead (vka_exec_lookahead), the first walk to follow it, read address 0. Any thread that walks lists
const uint8_t *vka_null_call(const void *a) {
    static const uint64_t empty[2] = {OP_END | (uint64_t)8 << 32, 0};
    if (!VKA_ENV("DM_VK_NULL_CALL", 1)) return NULL;
    VRED_ONCE("a command list calls a null command handle (the call's record at %p, frame %llu): taken as an empty list (DM_VK_NULL_CALL; said once)",
              (const void *)((const uint8_t *)a - 8), (unsigned long long)g_frame);
    return (const uint8_t *)empty;
}
static void rcs_walk(const uint8_t *p, int depth, rcs_ctx *c) {
    for (int guard = 0; p && guard < 4000000; guard++) {
        op_hdr h; memcpy(&h, p, sizeof h);
        const void *a = p + 8;
        if (h.op == OP_END) return;
        if (h.op == OP_JUMP) { memcpy(&p, a, 8); continue; }
        if (h.op == OP_CALL) { if (depth < 17) rcs_walk(vka_call_list(a), depth + 1, c); }   // (walk: WDEPTH lists deep)
        else if (h.op == OP_REPORT_COUNTER) {
            uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, (const uint8_t *)a + 8, 8); atomic_fetch_add_explicit(&g_rcs_reports, 1, memory_order_relaxed);
            if (c->mode == 2) rc_counter_w(ad, (uint32_t)t, 1, &g_rcs_samples);
            else if ((t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP) && DM_GAME_RENDER_COND && c->nts < RC_PEND) c->ts[c->nts++] = ad;
        } else if (h.op == OP_RESET_COUNTER) { if (c->mode == 2) rc_samples_reset(a, &g_rcs_samples);
        } else if (h.op == OP_RENDER_COND || h.op == OP_ENABLE_COND) {
            int mode; uint64_t ad;
            if (h.op == OP_RENDER_COND) { const p_render_cond *rc = a; mode = rc->mode; ad = rc->addr; } else { const p_enable_cond *ec = a; mode = ec->mode; ad = ec->addr; }
            if (mode < 2) {
                if (c->n == c->cap) { c->cap = c->cap ? 2 * c->cap : 32; c->d = realloc(c->d, (size_t)c->cap * sizeof *c->d); }
                vka_rcd *e = &c->d[c->n++]; uint64_t x = 0, y = 0;
                e->rec = p; e->known = (uint8_t)(rcs_known(c, ad, &x) && rcs_known(c, ad + 16, &y)); e->x = x; e->y = y;
                e->skip = (uint8_t)(e->known && (mode ? x == y : x != y));
            }
        }
        if (h.size < 8) return;
        p += h.size;
    }
}
// The game's thread, at the submit (vka_worker.c mtl_sub_commit, under the host's submit lock: one at a time, in submit order): the decisions, for vka_rp_sub_rc
vka_rcd *vka_rc_submit_walk(const uint8_t *const *h, int nh, int mode, int *n) {
    const uint64_t t0 = now_ns();
    rcs_ctx c = {0}; c.mode = mode;
    for (int i = 0; i < nh; i++) rcs_walk(h[i], 1, &c);
    atomic_fetch_add_explicit(&g_rcs_walks, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_rcs_conds, (uint64_t)c.n, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_rcs_walk_ns, now_ns() - t0, memory_order_relaxed);
    *n = c.n; return c.d;
}
// The replay thread, after vka_rp_sub_begin: the submission's decisions (owned from here: freed at its commit); mode 0 with none
void vka_rp_sub_rc(vka_rcd *d, int n, int mode) { free(g_rcs.d); g_rcs.d = d; g_rcs.n = d ? n : 0; g_rcs.i = 0; g_rcs.mode = d || mode == 2 ? mode : 0; }
static int rc_counter(uint64_t a, uint32_t t) { return rc_counter_w(a, t, g_rcs.mode != 2, &S.samples); }
// The decision the submit made for the record at p, or NULL (none walked, or the walks differ from here on)
static const vka_rcd *rcs_take(const uint8_t *p) {
    if (g_rcs.i >= g_rcs.n) { if (g_rcs.d && g_rcs.n >= 0) { g_rcs_st.desync++; g_rcs.n = -1; } return NULL; }
    if (g_rcs.d[g_rcs.i].rec != p) { g_rcs_st.desync++; g_rcs.n = -1; return NULL; }
    g_rcs_st.taken++;
    return &g_rcs.d[g_rcs.i++];
}
// A condition at record p (kind as rc_ent's): 1 = what it covers is skipped. DM_VK_RC_FORCE=1 (live, default 0): a condition on memory never skips (SetRenderEnable(false)
// still does): what the conditions hide is drawn every frame, so objects that come and go by them stay
// EglantinePS5 (diagnosis, DM_VK_DRAW_LOST=<seconds a period>, live, default 0 = off): the draws that put nothing on the screen (an older sports game's missing character).
// Draws are counted by color target, depth target and programs; each period's report lists, with what was seen of them, those of which (a) a render condition skipped
// some ("cond"), (b) some reached the replay and were not recorded ("lost": no pipeline yet, a shader refused, a SKIP), or (c) the count is the GPU's ("indirect": max is the
// largest word the CPU read in the record's count when the replay reached such a draw, so BEFORE the GPU worked on it: where the game gives the record new memory each frame
// it is what an earlier frame left there, index data too, and says nothing of the draw; DM_VK_PASS_DUMP's "indirect draw" lines have the GPU's). At most DL_LINES a period
int vka_dl_on;
enum { DL_ROWS = 2048, DL_LINES = 80 };
typedef struct { uint64_t cs, zs, p[3], n, cond, reached, drawn, ind_n, at, sh[3]; uint32_t w, h, fmt, cmax, imax; } dl_row;
static dl_row *g_dl; static int g_dln; static uint64_t g_dl_t0, g_dl_over, g_dl_cond; static pthread_mutex_t g_dlmu = PTHREAD_MUTEX_INITIALIZER;
void vka_dl_note(const vka_dstate *d, const p_set_rt *rt, int has_rt, const p_draw *dw, const p_draw_idx *di, vka_shader *const *sh, int kind) {
    const tex_t *c = has_rt ? rt->color[0] : NULL, *z = has_rt ? rt->depth : NULL; const uint64_t ind = dw ? dw->ind : di->ind;
    const uint64_t k[5] = {c ? c->serial : 0, z ? z->serial : 0, d->bst[0] ? d->bst[0]->serial : 0, d->bst[1] ? d->bst[1]->serial : 0, d->bst[2] ? d->bst[2]->serial : 0};
    pthread_mutex_lock(&g_dlmu);
    if (!g_dl) g_dl = calloc(DL_ROWS, sizeof *g_dl);
    uint64_t hs = 0; for (int i = 0; i < 5; i++) hs = (hs ^ k[i]) * 0x9E3779B97F4A7C15ull, hs ^= hs >> 29;
    dl_row *r = NULL;
    for (unsigned i = 0; g_dl && i < 64; i++) { dl_row *e = &g_dl[(hs + i) & (DL_ROWS - 1)];
        if (!e->n) { *e = (dl_row){.cs = k[0], .zs = k[1], .p = {k[2], k[3], k[4]}, .n = 0, .w = c ? c->d.width : z ? z->d.width : 0, .h = c ? c->d.height : z ? z->d.height : 0, .fmt = c ? (uint32_t)c->d.format : 0}; r = e; g_dln++; break; }
        if (e->cs == k[0] && e->zs == k[1] && e->p[0] == k[2] && e->p[1] == k[3] && e->p[2] == k[4]) { r = e; break; } }
    if (!r) g_dl_over++;
    else {
        if (kind != 1) { r->n++; const uint32_t n = (uint32_t)(dw ? dw->count : di->count); if (!ind && n > r->cmax) r->cmax = n; }
        if (kind == 2) { r->cond++; r->at = g_dl_cond; }
        if (kind == 0) r->reached++;
        if (kind == 1) { if (!r->n) r->n = 1; r->drawn++; for (int i = 0; sh && i < 3; i++) r->sh[i] = sh[i] ? sh[i]->key : 0; }
        if (ind && kind != 1) { r->ind_n++; uint32_t v = 0; if (vka_addr(ind, 4, NULL, NULL, NULL)) memcpy(&v, (const void *)(uintptr_t)nvn_direct_host_of(ind), 4); if (v > r->imax) r->imax = v; }
    }
    pthread_mutex_unlock(&g_dlmu);
}
static void dl_period(void) {   // (at each submission of the replay thread)
    const int s = VKA_ENV("DM_VK_DRAW_LOST", 0); vka_dl_on = s > 0;
    if (s <= 0) return;
    const uint64_t t = now_ns();
    if (!g_dl_t0) { g_dl_t0 = t; return; }
    if (t < g_dl_t0 + (uint64_t)s * 1000000000ull) return;
    g_dl_t0 = t;
    pthread_mutex_lock(&g_dlmu);
    uint64_t n = 0, cond = 0, lost = 0, dr = 0; int lines = 0, more = 0;
    for (int i = 0; g_dl && i < DL_ROWS; i++) { const dl_row *r = &g_dl[i]; n += r->n; cond += r->cond; dr += r->drawn; if (r->reached > r->drawn) lost += r->reached - r->drawn; }
    VLOG("draw lost: frame %llu: %llu draws in the last %d s in %d kinds: %llu recorded, %llu skipped by a render condition, %llu lost on the way (%llu not counted)", (unsigned long long)vka_job_frame(), (unsigned long long)n, s, g_dln,
         (unsigned long long)dr, (unsigned long long)cond, (unsigned long long)lost, (unsigned long long)g_dl_over);
    for (int i = 0; g_dl && i < DL_ROWS; i++) { const dl_row *r = &g_dl[i];
        const uint64_t l = r->reached > r->drawn ? r->reached - r->drawn : 0;
        if (!r->n || (!r->cond && !l && !r->ind_n)) continue;
        if (lines++ >= DL_LINES) { more++; continue; }
        char in[64] = ""; if (r->ind_n) snprintf(in, sizeof in, ", indirect %llu (stale count word up to %u)", (unsigned long long)r->ind_n, r->imax);
        VLOG("draw lost: color %llu %ux%u format %#x depth %llu programs %llu/%llu/%llu shaders vs %016llx fs %016llx gs %016llx: %llu draws, cond %llu (last at %#llx), lost %llu, recorded %llu, count up to %u%s",
             (unsigned long long)r->cs, r->w, r->h, r->fmt, (unsigned long long)r->zs, (unsigned long long)r->p[0], (unsigned long long)r->p[1], (unsigned long long)r->p[2], (unsigned long long)r->sh[0], (unsigned long long)r->sh[1],
             (unsigned long long)r->sh[2], (unsigned long long)r->n, (unsigned long long)r->cond, (unsigned long long)r->at, (unsigned long long)l, (unsigned long long)r->drawn, r->cmax, in);
    }
    if (more) VLOG("draw lost: %d more kinds not listed", more);
    if (g_dl) memset(g_dl, 0, DL_ROWS * sizeof *g_dl);
    g_dln = 0; g_dl_over = 0;
    pthread_mutex_unlock(&g_dlmu);
}
static int rc_turned;   // (the last rc_decide: draws now, and skipped at the decision before at the address, or had none)
static int rc_decide(const uint8_t *p, uint64_t addr, int kind) {
    uint64_t x = 0, y = 0; const int known = rc_known(addr, &x) && rc_known(addr + 16, &y);
    int skip = known && (kind & 1 ? x == y : x != y), mm = 0;
    if (known) {   // (EglantinePS5: rco_put above)
        uint64_t ox = x, oy = y; const int dx = rco_differs(addr, x, &ox), dy = rco_differs(addr + 16, y, &oy);
        if (__builtin_expect(dx | dy, 0)) {
            const int os = kind & 1 ? ox == oy : ox != oy; static uint64_t t0, nd, ns; static int nl;
            const uint64_t t = now_ns(); nd++; ns += os != skip;
            if (t - t0 > 10000000000ull) { t0 = t; nl = 0; }
            if (nl < 16 && (os != skip || nl < 2)) { nl++; VLOG("render condition: frame %llu, %#llx (kind %d): memory has %llx / %llx, this frame's reports wrote %llx / %llx: overwritten before it was read; %s, as reported %s (DM_VK_RC_OWN=%d; %llu so far, %llu of them decided otherwise)",
                (unsigned long long)vka_job_frame(), (unsigned long long)addr, kind, (unsigned long long)x, (unsigned long long)y, (unsigned long long)ox, (unsigned long long)oy, skip ? "skipped" : "drawn", os ? "skipped" : "drawn",
                VKA_ENV("DM_VK_RC_OWN", 0), (unsigned long long)nd, (unsigned long long)ns); }
            if (VKA_ENV("DM_VK_RC_OWN", 0)) { skip = os; x = ox; y = oy; }
        }
    }
    const vka_rcd *e = g_rcs.d ? rcs_take(p) : NULL;
    if (e) {
        mm = e->skip != skip;
        if (mm) { if (skip) g_rcs_st.lost++; else g_rcs_st.extra++; }
        if (g_rcs.mode == 2) { skip = e->skip; x = e->x; y = e->y; }
    }
    if (skip && VKA_ENV("DM_VK_RC_FORCE", 0)) { skip = 0; g_rcs_st.forced++; }
    { const rc_ent *pe = &g_rcl[(unsigned)((addr >> 3) * 0x9E3779B1u) & 1023]; rc_turned = !skip && (pe->addr != addr || pe->last); }   // (rc_note_at's entry, before it)
    rc_note_at(addr, kind, e && g_rcs.mode == 2 ? e->known : known, x, y, skip, mm);
    if (vka_hang_note_near()) { const uint64_t xy[2] = {x, y}; vka_hang_note_mem('Q', addr, 32, (uint64_t)skip, xy, sizeof xy, NULL); }   // (EglantinePS5: a GPU hang's notes, vka.h)
    return skip;
}
static void seg_write(const void *a) { struct { VkCommandBuffer cb; VkPipelineStageFlagBits st; uint32_t q; } w; memcpy(&w, a, sizeof w); qf.write(w.cb, w.st, g_sqp, w.q); }
// ---------- Queues that wait for each other's events ----------
// NVN queues run side by side and may wait for each other mid-list (CommandBufferWaitEvent): a racing game submits its second graphics queue first, and the two
// hand five stages a frame back and forth through events. Event values are kept in replay order (the signals walked, the CPU's signals in order: vka_rp_event).
enum { WDEPTH = 17, NEVV = 256 };
typedef struct { const uint8_t *p[WDEPTH]; int n; } walk_t;   // the next record of each list being walked (p[n-1]: the innermost)
static struct { volatile uint32_t *val; uint32_t v; } g_evv[NEVV]; static int g_nevv;   // event values in replay order (signals walked, CPU signals)
static uint32_t ev_get(volatile uint32_t *val) { for (int i = 0; i < g_nevv; i++) if (g_evv[i].val == val) return g_evv[i].v; return *val; }
static void ord_latch(volatile uint32_t *val, uint32_t v);   // (EglantinePS5, DM_VK_EVENT_ORDER: below)
static void ev_set(volatile uint32_t *val, int mode, uint32_t v) {
    int i = 0; while (i < g_nevv && g_evv[i].val != val) i++;
    if (i == g_nevv) { if (g_nevv == NEVV) { memmove(g_evv, g_evv + 1, (NEVV - 1) * sizeof *g_evv); i = NEVV - 1; } else g_nevv++; g_evv[i].val = val; g_evv[i].v = *val; }
    g_evv[i].v = mode == NVN_EVENT_SIGNAL_MODE_ADD ? g_evv[i].v + v : v;
    ord_latch(val, g_evv[i].v);
}
// ---------- EglantinePS5: Queues that stop at each other's events, with one Vulkan queue (DM_VK_EVENT_ORDER, live, default 0 = off) ----------
// an adventure game submits five queues a frame, 7 5 6 8 1, and queues 5, 6 and 8 wait for an event that nothing before queue 1's submission signals (run 436evt1: 3 of 4 waits a frame,
// each still not met after 20 ms with queue 1's submission queued behind). The replay walks the submissions one after the other and left the waits out, so the three queues' work ran
// before what it waits for: light metering with the last frames' buffers. With the switch a queue stops at a wait whose value is not there: its place in the lists is kept (ord_ent)
// and its rest is recorded inside a later submission, once a signal walked, or the CPU's, wrote the value. The commands of a submission so end under a later submission's fence: the
// game's waits for its own fence take that one (vka_ord_fence), and releases of textures wait for it (ord_rec_cap). A queue's submissions stay in order. The submission of the queue
// that presents leaves nothing behind: what is still waiting at its end is let through, as before, and counted. Works with one Vulkan queue, without DM_VK_SYNC_SPLIT / _RC_SUBMIT.
// DM_VK_EVENT_ORDER_QUEUE=<NVN queue> (0 = all): only that queue's waits stop it, the others' are let through. Not a cure where queues hand work back and forth: with 5 alone an adventure game
// flickered (run 437q5), as queue 1 then read queue 5's results before they were made. DM_VK_EVENT_LOG=<frame>: three frames' waits, signals and dispatches
enum { ORD_N = 32 };
typedef struct { uint64_t serial, fence; const uint8_t **h; int nh, i, mid, origin, has_we, ready, nws; p_wait_event we; uint64_t ws[NVN_QUEUE_WAITS]; walk_t w; } ord_ent;
static ord_ent g_ord[ORD_N]; static int g_nord, g_ord_on, g_ord_hit, g_ord_cur = -1; static const uint8_t *g_ord_pass; static p_wait_event g_ord_we; static uint64_t g_ord_ws;
static struct { uint64_t waits, held, resumed, passed, cpu, memory, subs, next; } g_ords;
static struct { _Atomic uint64_t f, to; } g_ordf[64]; static _Atomic int g_ord_used;   // submissions whose rest went into a later one: that one's fence (0: not recorded yet)
int vka_evlog;
static int evlog_on(void) { static int64_t at = -1; if (at < 0) at = VKA_ENV("DM_VK_EVENT_LOG", 0); const uint64_t f = g_job_frame; return at > 0 && f >= (uint64_t)at && f < (uint64_t)at + 3; }
#define EVLOG(...) do { if (__builtin_expect(vka_evlog, 0)) VLOG("event log: " __VA_ARGS__); } while (0)
void vka_evlog_dispatch(uint64_t key) { EVLOG("frame %llu queue %llu: dispatch %016llx", (unsigned long long)g_job_frame, (unsigned long long)S.serial, (unsigned long long)key); }
static int ev_sat(const p_wait_event *w, uint32_t v) { return w->mode == NVN_EVENT_WAIT_MODE_EQUAL ? v == w->value : v >= w->value; }
static void ord_latch(volatile uint32_t *val, uint32_t v) {   // (kept: the event may be reset before the queue's turn comes, which on the console has gone on by then)
    for (int k = 0; k < g_nord; k++) if (g_ord[k].has_we && g_ord[k].we.val == val && ev_sat(&g_ord[k].we, v)) g_ord[k].ready = 1; }
static int ord_met(const p_wait_event *w) {   // in the replay's order, or by the game's CPU meanwhile (its signal is queued behind the submission)
    uint32_t v; if (ev_sat(w, ev_get(w->val))) return 1;
    if (!vka_worker_event_ahead(w->val, w->mode == NVN_EVENT_WAIT_MODE_EQUAL, w->value, &v)) return 0;
    g_ords.cpu++; EVLOG("frame %llu: event %p = %u by the CPU, queued behind", (unsigned long long)g_job_frame, (void *)w->val, v);
    ev_set(w->val, NVN_EVENT_SIGNAL_MODE_WRITE, v); return 1;
}
static int ord_fence_pending(uint64_t f, int but) { for (int k = 0; k < g_nord; k++) if (k != but && g_ord[k].fence == f) return 1; return 0; }
static int ord_wait(const uint8_t *p, const p_wait_event *w) {   // a wait walked by the scheduler: 1 = the walk stops here
    if (p == g_ord_pass) { g_ord_pass = NULL; return 0; }
    g_ords.waits++; if (ord_met(w)) { EVLOG("frame %llu queue %llu: wait for %p %s %u: met", (unsigned long long)g_job_frame, (unsigned long long)S.serial, (void *)w->val, w->mode == NVN_EVENT_WAIT_MODE_EQUAL ? "==" : ">=", w->value); return 0; }
    const int only = VKA_ENV("DM_VK_EVENT_ORDER_QUEUE", 0);
    if (only > 0 && S.serial != (uint64_t)only) { g_ords.passed++; EVLOG("frame %llu queue %llu: wait for %p == or >= %u: NOT met, let through (DM_VK_EVENT_ORDER_QUEUE)", (unsigned long long)g_job_frame, (unsigned long long)S.serial, (void *)w->val, w->value); return 0; }
    EVLOG("frame %llu queue %llu: wait for %p %s %u: NOT met (order %u, memory %u): the queue stops, %llu draws into the submission", (unsigned long long)g_job_frame, (unsigned long long)S.serial, (void *)w->val,
          w->mode == NVN_EVENT_WAIT_MODE_EQUAL ? "==" : ">=", w->value, ev_get(w->val), *w->val, (unsigned long long)(g_stat_draws - g_sub_draws0));
    g_ords.held++; g_ord_hit = 1; g_ord_we = *w; return 1;
}
static int ord_wait_sync(const uint8_t *p, uint64_t f) {   // (a command buffer's wait for another queue's submission whose rest is set aside)
    if (p == g_ord_pass) { g_ord_pass = NULL; return 0; }
    if (!ord_fence_pending(f, g_ord_cur)) return 0;
    g_ords.held++; g_ord_hit = 2; g_ord_ws = f; return 1;
}
static uint64_t ord_rec_cap(uint64_t f) { for (int k = 0; k < g_nord; k++) if (g_ord[k].fence <= f) f = g_ord[k].fence - 1; return f; }   // (DM_VK_REL_DEFER: what is recorded whole)
uint64_t vka_ord_fence(uint64_t fence, uint64_t timeout_ns) {   // (any thread)
    if (!atomic_load_explicit(&g_ord_used, memory_order_relaxed) || !fence) return fence;
    typeof(g_ordf[0]) *r = &g_ordf[fence % 64]; if (atomic_load(&r->f) != fence) return fence;
    uint64_t to = atomic_load(&r->to); if (to || !timeout_ns) return to;
    static _Atomic int late; const uint64_t t0 = now_ns(), most = timeout_ns < 100000000ull ? timeout_ns : 100000000ull;
    while (!(to = atomic_load(&r->to)) && atomic_load(&r->f) == fence && now_ns() - t0 < most && !vka_stopping()) { const struct timespec z = {0, 100000}; nanosleep(&z, NULL); }
    if (!to && most == 100000000ull) { if (atomic_fetch_add(&late, 1) < 8) VRED("DM_VK_EVENT_ORDER: the game waits for fence %llu, whose queue has stopped at an event for 100 ms: not waited for", (unsigned long long)fence); return fence; }
    return to;
}
// With the NVN queues as Vulkan queues (V.multi) an event's GPU signals are counted on timeline semaphores: each signal walked is the next value of
// the event's semaphore for its Vulkan queue, whatever 32-bit value it writes, and the values written since the last CPU write are kept with the queue and timeline
// value that wrote them. A wait for "at least v" waits for the first of them that wrote v or more (that very signal, on its queue's semaphore), or, when none has yet,
// for a gate (evgate) the first later signal that writes v or more signals: a racing game's second queue waits for values 1, 2, 3 and 5 of one event before the first
// queue's signals of them are walked; mapped to "the next signal" they were met by the signal of 1 (a context-switch timeout, Xid 109, as the draws read what was not
// written yet). A CPU write is reached at once, as on the console. A GPU signal ends the part there with the signal; a wait not met on its own queue ends the part
// before it and the next part waits.
// Lichii: one semaphore per event and Vulkan queue (until 2026-11-17 one per event, its values in the order the replay walked the signals): two queues' signals of one
// event then ran in either order, so the semaphore could go back (a signal below its value, undefined in Vulkan) and a wait for one queue's signal was met by another
// queue's later one before the first had run. Each semaphore now has one signaller, its own queue, which runs its signals in order: its values only go up, and no wait
// is added between queues for it (no new cycle between them)
enum { EVW = 16 };
enum { EVG = 16 };
// A gate: waits walked for a value no signal walked so far wrote (the value a later signal will write, of this mode: 1 = equal), as a semaphore of its own: each such wait
// is its next value (val; pending: the highest not signalled yet, a round of waits the next signal that meets them signals at once), and the first signal walked that writes
// a value meeting it signals the gate there. A new round starts only once the gate's last signal has run (else another gate takes the wait): the next round's signal may
// come from another queue, and must not run before the last one. Lichii: a gate holds the waits of one Vulkan queue (q).
// Stopgap: when the signal that meets a gate is walked on the gate's own Vulkan queue, its waits sit ahead of their signal in one queue, which the GPU
// never gets past, so the host signals the gate there and its waits run before the signalling part instead of after it (that ordering is given up; the other queues'
// gates wait for the part's GPU signal). It fires only where NVN queues share a Vulkan queue: the replay gives every live NVN queue one of its own while the family has
// enough (vka_dev.c: up to NVN_DIRECT_MAX_QUEUES, the last the host's; NVIDIA's family has 16, so 15 live NVN queues), and moves one off a queue it shares with an NVN
// queue it waited for (queue_move). On a family of three queues (two for the NVN queues) an adventure game's six NVN queues share them and it fires. Ordering it instead
// needs the waiting NVN queue's work held back until its signal is handed to the queue, and that held work's fence, command buffers and queries kept out of the fence
// ledger, the slot ring and the inline replay, which assume submissions in fence order (a first attempt, reverted, broke each of them)
typedef struct { uint32_t w; int eq, q; uint32_t wn; VkSemaphore sem; uint64_t val, pending; } evgate;   // wn: the NVN queues (g_qt entries) whose waits are pending
// qs[q]: the event's semaphore for Vulkan queue q (made at its first signal there), qv[q] its last value. Invariant: only parts on queue q signal qs[q], with the next
// value, and the host never does, so it goes up in queue order. w: values written since the last CPU write (q -1: the CPU's, t 0: reached); g: gates
typedef struct { volatile uint32_t *val; VkSemaphore qs[NVN_DIRECT_MAX_QUEUES]; uint64_t qv[NVN_DIRECT_MAX_QUEUES]; uint32_t cur; int nw, ng; struct { uint32_t v; int q; uint64_t t; } w[EVW]; evgate g[EVG]; } evsem;
static evsem g_evs[NEVV]; static int g_nevs;
static int gate_met(const evgate *g, uint32_t v) { return g->eq ? v == g->w : v >= g->w; }
static int gate_ran(const evgate *g) { uint64_t c = 0; vk.vkGetSemaphoreCounterValue(V.dev, g->sem, &c); return c >= g->val; }   // its last signal has run
static evgate *gate_of(evsem *e, uint32_t w, int eq) {
    for (int i = 0; i < e->ng; i++) { evgate *g = &e->g[i]; if (g->w == w && g->eq == eq && g->q == g_qi && (g->pending || gate_ran(g))) return g; }
    // Lichii: a gate whose waits were all signalled takes the new value (its semaphore goes on counting): a frame counter waited for every frame (an adventure game) used
    // up the gates in eight frames
    for (int i = 0; i < e->ng; i++) { evgate *g = &e->g[i]; if (!g->pending && gate_ran(g)) { g->w = w; g->eq = eq; g->q = g_qi; return g; } }
    if (e->ng == EVG) { VRED_ONCE("more than %d values waited for before they were signalled on one queue event: the wait is let through", EVG); return NULL; }
    VkSemaphoreTypeCreateInfo st = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    evgate *g = &e->g[e->ng]; memset(g, 0, sizeof *g); g->w = w; g->eq = eq; g->q = g_qi;
    if (vk.vkCreateSemaphore(V.dev, &sci, NULL, &g->sem)) { VRED_ONCE("queue event gate semaphore not made: the wait is let through"); return NULL; }
    e->ng++; return g;
}
static void evsem_wrote(evsem *e, uint32_t v, int q, uint64_t t) {
    if (e->nw == EVW) { memmove(e->w, e->w + 1, (EVW - 1) * sizeof *e->w); e->nw--; }
    e->w[e->nw].v = v; e->w[e->nw].q = q; e->w[e->nw++].t = t; e->cur = v;
}
// The part's waits and signals: one entry per semaphore (the highest value)
static void psy_wait(VkSemaphore s, uint64_t v) {
    for (uint32_t i = 0; i < g_psy.nw; i++) if (g_psy.ws[i] == s) { if (g_psy.wv[i] < v) g_psy.wv[i] = v; return; }
    if (g_psy.nw < PWS) { g_psy.ws[g_psy.nw] = s; g_psy.wv[g_psy.nw++] = v; } else VRED_ONCE("more than %d event waits in one part", PWS);
}
static void psy_signal(VkSemaphore s, uint64_t v) {
    for (uint32_t i = 0; i < g_psy.ns; i++) if (g_psy.ss[i] == s) { if (g_psy.sv[i] < v) g_psy.sv[i] = v; return; }
    if (g_psy.ns < PWS) { g_psy.ss[g_psy.ns] = s; g_psy.sv[g_psy.ns++] = v; } else VRED_ONCE("more than %d event signals in one part", PWS);
}
// The last NEVTR queue-event steps in replay order (C: a CPU write, S: a GPU signal walked, W: a wait that ends the part, G: one on a gate, w: a wait met on its own queue), for a GPU hang's
// report: the stuck part's wait, the semaphores' values and the queue timelines then
enum { NEVTR = 128 };
static struct { char k; int q; uint64_t serial, fence; const void *ev; uint32_t v; uint64_t t; } g_evtr[NEVTR]; static unsigned g_nevtr;
static void evtr(char k, const evsem *e, uint32_t v, uint64_t t) {
    unsigned i = g_nevtr++ % NEVTR;
    g_evtr[i].k = k; g_evtr[i].q = k == 'C' ? -1 : g_qi; g_evtr[i].serial = S.serial; g_evtr[i].fence = g_cur_fence ? g_cur_fence : vka_fence_last() + 1;
    g_evtr[i].ev = (const void *)e->val; g_evtr[i].v = v; g_evtr[i].t = t;
}
// The completion thread saw no progress for 2 s (vka_dev.c): the event steps and semaphores are logged once, and every gate below a wait walked for it whose signal no
// submission walked yet is signalled by the host up to that wait ([RED]: the wait is let through, so a run goes on instead of ending in a GPU hang). Its waits then need
// no GPU signal (pending cleared: a signal walked later would not be above the host's). With the signal already handed to a queue the GPU is just not there yet (a long
// draw, or a hang the let-through cannot help)
static void evtr_report(void);
void vka_exec_stall(void) {
    static _Atomic int reported; if (!atomic_exchange(&reported, 1)) evtr_report();
    for (int i = 0; V.multi && i < g_nevs; i++) for (int j = 0; j < g_evs[i].ng; j++) { evgate *g = &g_evs[i].g[j]; uint64_t c = 0; vk.vkGetSemaphoreCounterValue(V.dev, g->sem, &c);
        if (c >= g->val) continue;
        if (!g->pending) { VRED("GPU stall: event %p's gate for %s %u at %llu, a wait for %llu walked: the signal that meets it is on the GPU already, not let through", (void *)g_evs[i].val,
                                g->eq ? "==" : ">=", g->w, (unsigned long long)c, (unsigned long long)g->val); continue; }
        VRED("GPU stall: event %p's gate for %s %u at %llu, a wait for %llu walked: let through by a host signal", (void *)g_evs[i].val, g->eq ? "==" : ">=", g->w, (unsigned long long)c, (unsigned long long)g->val);
        VkSemaphoreSignalInfo ss = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = g->sem, .value = g->val}; vk.vkSignalSemaphore(V.dev, &ss); g->pending = 0; g->wn = 0; }
}
static void evtr_report(void) {
    unsigned n = g_nevtr < NEVTR ? g_nevtr : NEVTR;
    for (unsigned j = g_nevtr - n; j < g_nevtr; j++) { const typeof(g_evtr[0]) *r = &g_evtr[j % NEVTR];
        VRED("GPU hang: event step %u: %c queue %d (NVN queue %llu, fence %llu) event %p value %u -> timeline %llu", j, r->k, r->q, (unsigned long long)r->serial,
             (unsigned long long)r->fence, r->ev, r->v, (unsigned long long)r->t); }
    for (int i = 0; i < g_nevs; i++) { char b[400]; size_t o = 0; b[0] = 0;
        for (int q = 0; q < NVN_DIRECT_MAX_QUEUES && o < sizeof b - 48; q++) if (g_evs[i].qs[q]) { uint64_t c = 0; vk.vkGetSemaphoreCounterValue(V.dev, g_evs[i].qs[q], &c);
            o += (size_t)snprintf(b + o, sizeof b - o, " queue %d at %llu of %llu;", q, (unsigned long long)c, (unsigned long long)g_evs[i].qv[q]); }
        VRED("GPU hang: event %p: value %u, memory %u, semaphores:%s", (void *)g_evs[i].val, g_evs[i].cur, *g_evs[i].val, o ? b : " none"); }
    for (int i = 0; V.multi && i < V.nq; i++) { uint64_t c = 0; vk.vkGetSemaphoreCounterValue(V.dev, V.qtl[i], &c); VRED("GPU hang: Vulkan queue %d timeline at %llu of %llu", i, (unsigned long long)c, (unsigned long long)V.qseq[i]); }
    if (vka_up_timeline()) { uint64_t c = 0; vk.vkGetSemaphoreCounterValue(V.dev, vka_up_timeline(), &c); VRED("GPU hang: upload timeline at %llu of %llu", (unsigned long long)c, (unsigned long long)vka_up_last()); }
}
static evsem *evsem_of(volatile uint32_t *val) {
    for (int i = 0; i < g_nevs; i++) if (g_evs[i].val == val) return &g_evs[i];
    if (g_nevs == NEVV) { VRED_ONCE("more than %d queue events: the later ones are not waited for", NEVV); return NULL; }
    evsem *e = &g_evs[g_nevs]; memset(e, 0, sizeof *e); e->val = val;
    // The value the event holds when the replay first meets it (a CPU signal before the replay was up, the last signal of a queue walked before it was waited for) is
    // reached already: a wait for it is met, as on the console
    evsem_wrote(e, ev_get(val), -1, 0);
    g_nevs++; return e;
}
static VkSemaphore evsem_queue(evsem *e, int q) {   // the event's semaphore for Vulkan queue q (VK_NULL_HANDLE: not made)
    if (e->qs[q]) return e->qs[q];
    VkSemaphoreTypeCreateInfo st = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    if (vk.vkCreateSemaphore(V.dev, &sci, NULL, &e->qs[q])) { e->qs[q] = VK_NULL_HANDLE; VRED_ONCE("queue event semaphore not made: waits for its signals are let through"); }
    return e->qs[q];
}
static void evsem_cpu(volatile uint32_t *val, int mode, uint32_t v) {
    evsem *e = evsem_of(val); if (!e) return;
    if (mode == NVN_EVENT_SIGNAL_MODE_ADD) v += e->cur;
    e->nw = 0;
    for (int i = 0; i < e->ng; i++) { evgate *g = &e->g[i];   // gates the CPU's value meets: by the host (a gate is signalled only where its waits are met)
        if (!g->pending || !gate_met(g, v)) continue;
        VkSemaphoreSignalInfo ss = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = g->sem, .value = g->pending}; vk.vkSignalSemaphore(V.dev, &ss); g->pending = 0; g->wn = 0; }
    evsem_wrote(e, v, -1, 0);
    evtr('C', e, v, 0);
}
static void evsem_signal(volatile uint32_t *val, uint32_t mode, uint32_t v) {   // a GPU signal walked here: the part ends with it
    evsem *e = evsem_of(val); if (!e || !g_cb) return;
    if (mode == NVN_EVENT_SIGNAL_MODE_ADD) v += e->cur;
    VkSemaphore s = evsem_queue(e, g_qi);
    uint64_t t = s ? ++e->qv[g_qi] : 0;   // (no semaphore: a wait for it is met)
    evsem_wrote(e, v, g_qi, t);
    evtr('S', e, v, t);
    vka_rp_end();
    if (s) psy_signal(s, t);
    for (int i = 0; i < e->ng; i++) { evgate *g = &e->g[i];
        if (!g->pending || !gate_met(g, v)) continue;
        if (g->q == g_qi) { uint64_t c = 0; vk.vkGetSemaphoreCounterValue(V.dev, g->sem, &c);   // (the stopgap above; vka_exec_stall may have signalled it already)
            if (c < g->pending) { VkSemaphoreSignalInfo ss = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = g->sem, .value = g->pending}; vk.vkSignalSemaphore(V.dev, &ss); }
            VRED_ONCE("queue event %p: a wait on Vulkan queue %d is ahead of its signal there: let through by the host before the signalling part runs", (void *)val, g_qi);
            for (int j = 0; j < 32; j++) if (g->wn >> j & 1 && j != g_qn && g_qn >= 0 && g_qn < 32) { g_qt[j].dep |= 1u << g_qn; g_qt[g_qn].dep |= 1u << j; } }   // (queue_move)
        else psy_signal(g->sem, g->pending);
        g->pending = 0; g->wn = 0; }
    if (!chunk()) VRED_ONCE("an event signal in a submission of more than %d parts: made at its end", NCHUNK);
}
// EglantinePS5 (DM_VK_EVENT_WAIT=<ms>, live, default 0 = off): a queue's wait for an event, with one Vulkan queue. It was left out there: a GPU signal walked earlier has run by then. But
// a game may submit first, write the data on its CPU and then signal the event (nvnEventSignal), the wait keeping the GPU off the data until then. Without the wait the GPU can read
// it before the game wrote it: in an adventure game (run 434key, frame 13869) the light metering's dispatch read the camera of two frames before, and dispatches later in the same submission
// the new one. With the switch the recording stops at a wait whose event does not hold the value in the replay's own order, until the game's CPU wrote it to the event's memory, at most
// that many ms. The waits, and those not met when they were walked, are counted and told with the switch off too
static void ev_wait_one(const p_wait_event *w) {
    static uint64_t n, unmet, late, ns, next; n++;
    const int eq = w->mode == NVN_EVENT_WAIT_MODE_EQUAL; const uint32_t have = ev_get(w->val);
    if (__builtin_expect(vka_fr_live, 0) && !(eq ? *w->val == w->value : *w->val >= w->value)) VKA_FR(FR_SUB, 2000 + S.serial, 0);   // (a wait left out, not signalled in memory either: 2001 = the game's CPU was later than the replay of queue 1)
    if (!(eq ? have == w->value : have >= w->value)) {
        const uint64_t t0 = now_ns(); const int64_t ms = VKA_ENV("DM_VK_EVENT_WAIT", 0); uint32_t m = *w->val; unmet++;
        if (unmet <= 4) VLOG("event wait %llu (frame %llu, NVN queue %llu): event %p, wanted %s %u, the replay's order has %u, memory %u: %s", (unsigned long long)n, (unsigned long long)vka_job_frame(), (unsigned long long)S.serial,
                             (void *)w->val, eq ? "==" : ">=", w->value, have, m, ms > 0 ? "waited for (DM_VK_EVENT_WAIT)" : "NOT waited for (DM_VK_EVENT_WAIT=0)");
        if (ms > 0) {
            while (!(eq ? m == w->value : m >= w->value) && !vka_stopping()) { if (now_ns() - t0 > (uint64_t)ms * 1000000ull) { late++; break; } const struct timespec z = {0, 30000}; nanosleep(&z, NULL); m = *w->val; }
            atomic_thread_fence(memory_order_acquire); ns += now_ns() - t0; }
    }
    if (n == 1 || now_ns() >= next) { next = now_ns() + 30000000000ull;
        VLOG("event waits of the game's queues so far: %llu, %llu not met when they were walked, waited %.1f ms in all, %llu given up (DM_VK_EVENT_WAIT)", (unsigned long long)n, (unsigned long long)unmet, ns / 1e6, (unsigned long long)late); }
}
static void evsem_wait(const p_wait_event *w) {   // a wait walked here: met on this queue already, or the part ends and the next waits
    evsem *e = evsem_of(w->val); if (!e || !g_cb) return;
    int eq = w->mode == NVN_EVENT_WAIT_MODE_EQUAL;
    if (!w->value && !eq) return;   // (at least 0: met)
    int k = 0; while (k < e->nw && !(eq ? e->w[k].v == w->value : e->w[k].v >= w->value)) k++;
    evgate *g = k < e->nw ? NULL : gate_of(e, w->value, eq);
    if (k == e->nw && !g) return;   // (let through: gate_of said why)
    VkSemaphore s = g ? g->sem : e->w[k].q >= 0 ? e->qs[e->w[k].q] : VK_NULL_HANDLE;
    uint64_t t = g ? (g->pending = ++g->val) : e->w[k].t;
    if (g && g_qn >= 0 && g_qn < 32) g->wn |= 1u << g_qn;
    if (!t || !s || (!g && e->w[k].q == g_qi)) { evtr('w', e, w->value, t); return; }   // reached already, or signalled earlier on this queue: queue order
    evtr(g ? 'G' : 'W', e, w->value, t);
    vka_rp_end();
    if (!chunk()) VRED_ONCE("an event wait in a submission of more than %d parts: the whole part waits", NCHUNK);
    psy_wait(s, t);
}
// Lichii: CommandBufferWaitSync. The sync's fence is read as the command runs; a submission on another Vulkan queue that has not completed is waited
// for from here on: the part ends and the next one waits for that queue's timeline value (as vka_rp_sub_wait for QueueWaitSync). One queue, or other NVN queues sharing
// this one: queue order already puts the fence's submission first
static void wait_sync(uint64_t fence) {
    int q; VkSemaphore sm; uint64_t v;
    if (!g_cb || !V.multi || g_qshared >> g_qi & 1 || vka_wait_fence(fence, 0) || !vka_fence_queue(fence, &q, &sm, &v) || q == g_qi) return;
    vka_rp_end();
    if (!chunk()) VRED_ONCE("a sync wait in a submission of more than %d parts: the whole part waits", NCHUNK);
    for (uint32_t i = 0; i < g_psy.nw; i++) if (g_psy.ws[i] == sm) { if (g_psy.wv[i] < v) g_psy.wv[i] = v; return; }
    if (g_psy.nw < PWS) { g_psy.ws[g_psy.nw] = sm; g_psy.wv[g_psy.nw++] = v; } else VRED_ONCE("more than %d waits in one part", PWS);
}
// Lichii: debug groups and markers as VK_EXT_debug_utils labels (V.label_begin: a debugging tool or renderer debug). Groups are kept balanced in each
// of the replay's command buffers: a pop with none open there is dropped, and the ones still open when it ends are closed (labels_close)
static int g_label_depth;
typedef struct { VkCommandBuffer cb; int what; char name[256]; } label_arg;
static void label_call(const void *a) {
    const label_arg *l = a; VkDebugUtilsLabelEXT li = {VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT, .pLabelName = l->name};
    if (l->what == LABEL_PUSH) V.label_begin(l->cb, &li); else if (l->what == LABEL_POP) V.label_end(l->cb); else V.label_insert(l->cb, &li);
}
static void label_put(int what, const char *name) {
    label_arg l = {g_cb, what}; snprintf(l.name, sizeof l.name, "%s", name ? name : "");
    size_t n = offsetof(label_arg, name) + strlen(l.name) + 1;
    if (!vka_enc_call(label_call, &l, n)) label_call(&l);
}
static void label_op(const p_debug_label *l) {
    if (l->what == LABEL_POP) { if (g_label_depth > 0) { g_label_depth--; label_put(LABEL_POP, NULL); } return; }
    if (l->what == LABEL_PUSH) g_label_depth++;
    label_put(l->what, l->name);
}
static void labels_close(void) { for (; g_label_depth > 0; g_label_depth--) label_put(LABEL_POP, NULL); }
// EglantinePS5 (study, DM_VK_LISTS=N): a submission's top-level structure, for the first N submissions of more than 1000 draws: per command list the root
// calls, its draws, render-target sets and records (are the split-screen views lists of their own?)
enum { LST_MAX = 4096 };
static struct { int on, logged, seen, n; uint32_t draws[LST_MAX], rts[LST_MAX], recs[LST_MAX]; uint8_t depth[LST_MAX]; uint32_t root_draws; } g_lst;
// ---------- EglantinePS5: runs of pure command lists (parallel translation, DM_VK_PAR; stage 1: on this thread) ----------
// A run of consecutive command-list calls whose lists (and the lists they call) hold only state, scissors and draws (no render-target set, clear,
// copy, barrier, event, counter, fence, label, condition or dispatch) and at least DM_VK_PAR_MIN draws (default 128) is translated by vka_draw.c's
// second instance (vka_draw_i1.c) from a copy of the queue state, into the same part; this instance then walks it for its state only. Both instances'
// passes are ended and their bind / dynamic-state memories forgotten at the hand-overs (they record into one command buffer)
void vka_draw_i1(vka_dstate *d, const p_set_rt *rt, int has_rt, const p_scissor *sc, int has_sc, const p_draw *dw, const p_draw_idx *di);
int vka_state_op_i1(vka_dstate *d, uint32_t op, const void *a);
int vka_state_op_known(uint32_t op);
void vka_rp_end_i1(void); void vka_dyn_invalidate_i1(void); void vka_draw_cb_switch_i1(VkCommandBuffer cb); void vka_draw_sub_begin_i1(VkCommandBuffer cb, unsigned slot);
void vka_draw_i2(vka_dstate *d, const p_set_rt *rt, int has_rt, const p_scissor *sc, int has_sc, const p_draw *dw, const p_draw_idx *di);
int vka_state_op_i2(vka_dstate *d, uint32_t op, const void *a);
void vka_rp_end_i2(void); void vka_dyn_invalidate_i2(void); void vka_draw_cb_switch_i2(VkCommandBuffer cb); void vka_draw_sub_begin_i2(VkCommandBuffer cb, unsigned slot);
void vka_draw_i3(vka_dstate *d, const p_set_rt *rt, int has_rt, const p_scissor *sc, int has_sc, const p_draw *dw, const p_draw_idx *di);
int vka_state_op_i3(vka_dstate *d, uint32_t op, const void *a);
void vka_rp_end_i3(void); void vka_dyn_invalidate_i3(void); void vka_draw_cb_switch_i3(VkCommandBuffer cb); void vka_draw_sub_begin_i3(VkCommandBuffer cb, unsigned slot);
void vka_draw_i4(vka_dstate *d, const p_set_rt *rt, int has_rt, const p_scissor *sc, int has_sc, const p_draw *dw, const p_draw_idx *di);
int vka_state_op_i4(vka_dstate *d, uint32_t op, const void *a);
void vka_rp_end_i4(void); void vka_dyn_invalidate_i4(void); void vka_draw_cb_switch_i4(VkCommandBuffer cb); void vka_draw_sub_begin_i4(VkCommandBuffer cb, unsigned slot);
int vka_pass_keep_i1(void); int vka_pass_keep_i2(void); int vka_pass_keep_i3(void); int vka_pass_keep_i4(void);
// (EglantinePS5, DM_VK_PAR_PASS: the instances' clears and game barriers)
void vka_rp_prep_clear_i1(const p_set_rt *rt, int has_rt); void vka_rp_prep_clear_i2(const p_set_rt *rt, int has_rt); void vka_rp_prep_clear_i3(const p_set_rt *rt, int has_rt); void vka_rp_prep_clear_i4(const p_set_rt *rt, int has_rt);
int vka_rp_clear_i1(const p_set_rt *rt, int has_rt, const vka_dstate *d, const vka_pclear *c); int vka_rp_clear_i2(const p_set_rt *rt, int has_rt, const vka_dstate *d, const vka_pclear *c);
int vka_rp_clear_i3(const p_set_rt *rt, int has_rt, const vka_dstate *d, const vka_pclear *c); int vka_rp_clear_i4(const p_set_rt *rt, int has_rt, const vka_dstate *d, const vka_pclear *c);
int vka_rp_game_barrier_i1(uint32_t bits); int vka_rp_game_barrier_i2(uint32_t bits); int vka_rp_game_barrier_i3(uint32_t bits); int vka_rp_game_barrier_i4(uint32_t bits);
extern uint64_t vka_n_rp_i1, vka_n_rp_i2, vka_n_rp_i3, vka_n_rp_i4;   // (the passes each instance opened: DM_VK_PAR_RT's count)
// The draw instances beside vka_draw.c's (index 1: vka_draw_i1.c, the first worker's / stage 1's; 2: vka_draw_i2.c, the second worker's)
typedef struct { void (*draw)(vka_dstate *, const p_set_rt *, int, const p_scissor *, int, const p_draw *, const p_draw_idx *); int (*state_op)(vka_dstate *, uint32_t, const void *);
                 void (*rp_end)(void), (*dyn_inv)(void), (*cb_switch)(VkCommandBuffer), (*sub_begin)(VkCommandBuffer, unsigned); int (*pass_keep)(void);
                 void (*prep_clear)(const p_set_rt *, int); int (*rp_clear)(const p_set_rt *, int, const vka_dstate *, const vka_pclear *); int (*game_barrier)(uint32_t); } par_inst;
static const par_inst g_pinst[5] = {{0},
    {vka_draw_i1, vka_state_op_i1, vka_rp_end_i1, vka_dyn_invalidate_i1, vka_draw_cb_switch_i1, vka_draw_sub_begin_i1, vka_pass_keep_i1, vka_rp_prep_clear_i1, vka_rp_clear_i1, vka_rp_game_barrier_i1},
    {vka_draw_i2, vka_state_op_i2, vka_rp_end_i2, vka_dyn_invalidate_i2, vka_draw_cb_switch_i2, vka_draw_sub_begin_i2, vka_pass_keep_i2, vka_rp_prep_clear_i2, vka_rp_clear_i2, vka_rp_game_barrier_i2},
    {vka_draw_i3, vka_state_op_i3, vka_rp_end_i3, vka_dyn_invalidate_i3, vka_draw_cb_switch_i3, vka_draw_sub_begin_i3, vka_pass_keep_i3, vka_rp_prep_clear_i3, vka_rp_clear_i3, vka_rp_game_barrier_i3},
    {vka_draw_i4, vka_state_op_i4, vka_rp_end_i4, vka_dyn_invalidate_i4, vka_draw_cb_switch_i4, vka_draw_sub_begin_i4, vka_pass_keep_i4, vka_rp_prep_clear_i4, vka_rp_clear_i4, vka_rp_game_barrier_i4}};
// DM_VK_PAR: 0 off, 1 stage 1 (the second instance on this thread), 2 the workers, -1 (default) automatic: the workers while the frames carry many draws (the game's
// split screen for 3-4 players: 7,000-9,000 draws a frame at 30 fps; one player 1,500-3,000 at 60, where the extra parts and the shared table lock cost more than the
// workers save: lap 1 at 76-87% with them, 85-100% without). Decided at a submission's start (par_sub_begin) from the draws a frame, averaged over ~8 frames:
// on above DM_VK_PAR_AUTO_ON (4000), off below DM_VK_PAR_AUTO_OFF (2000): two players (3,000-5,000 a frame at 60 fps) gain since the lazy instance start and the set cache arena; the wide gap keeps them from switching back and forth
static int g_par_mode = -2;
static int par_env(void) { static int v = -2; if (v == -2) v = vka_pd_on() || VKA_ENV("DM_VK_FRAME_REC", 0) >= 2 ? 0 : VKA_ENV("DM_VK_PAR", -1); return v; }   // (EglantinePS5: DM_VK_PASS_DUMP: one recorder, in order)
static inline int par_on(void) { if (g_par_mode == -2) g_par_mode = par_env() < 0 ? 0 : par_env(); return g_par_mode; }
static void par_w4(double avg);
static uint64_t g_w4_frames;   // (DM_VK_PAR_W4) frames the fourth worker was on (statistics)
static void par_auto(void) {
    static uint64_t f0, d0; static double avg;
    if (g_frame == f0) return;
    uint64_t d = g_stat_draws;
    if (f0 && g_frame > f0) { double per = (double)(d - d0) / (double)(g_frame - f0); avg = avg ? avg + (per - avg) * 0.125 : per; }
    f0 = g_frame; d0 = d;
    par_w4(avg);   // (DM_VK_PAR_W4)
    if (par_env() >= 0) return;
    int was = par_on(), want = was;
    if (avg > VKA_ENV("DM_VK_PAR_AUTO_ON", 4000)) want = 2; else if (avg < VKA_ENV("DM_VK_PAR_AUTO_OFF", 2000)) want = 0;
    if (want != was) { g_par_mode = want; VLOG("parallel translation (automatic): %s at frame %llu, %.0f draws a frame", want ? "the workers on" : "off", (unsigned long long)g_frame, avg); }
}
static int par_depth(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_PAR_DEPTH", 8); return v; }   // (EglantinePS5 2026-12-16: 8 by default, was 2: with EDEN_PS5_PAR_OWN a digging game standing 87 -> 100%)
static uint64_t g_par_runs, g_par_draws, g_par_log, g_par_small, g_par_badop[256];   // badop: lists found not pure, by the op that made them so (low byte)
// EglantinePS5 (DM_VK_PAR_RT, read once, default 0; 1 = on): a run may also hold render-target sets (OP_SET_RT, in its lists or between their calls) whose targets are
// ready (vka_tex.c vka_tex_rt_state: each image made, with memory of its own, written by the GPU before, not linear; all of them scaled or none), checked here as the
// run is scanned. The draw instance that translates the run then ends and begins its passes over them in its own command buffer as this thread would (pure_rec: a set
// ends the open pass when DM_VK_PASS_KEEP=0, the next draw over other targets ends it and opens one with LOAD / STORE, rp_begin; each end records the full barrier,
// whose scopes cover the parts submitted before and after it on the queue), and its pass begins only look images up: no image made, no first content, no img_own,
// no unscale, no first-write note. This thread takes the targets into its state as it walks the run (pure_rec, draw 0) and records nothing for them. A list found pure
// with sets is scanned again once a texture mapping was dropped or an image remade since (vka_tex_map_gen: list_pure_m's memo)
// DM_VK_PAR_EV (read once, default 0; 1 = on): a run may also hold event signals while the NVN queues are not Vulkan queues of their own (V.multi: a signal ends the part
// there) and counter reports that write no segment timestamp (no query written into the part). Neither records a command: the event's value goes in replay order
// (ev_set) and into memory at the submission's completion (post), the counter's CPU-known word now (rc_counter) and its time at completion;
// and counter resets (an adventure game's forest: some 1,600 reports a frame, each ended a run). This thread does them as
// it walks the run for its state (pure_rec, draw 0), in replay order; the workers skip them
// EglantinePS5 (DM_VK_PAR_PASS, read once, default 0; bits: 1 render-target sets as DM_VK_PAR_RT=1, 2 clears, 4 game barriers, 8 a run may start at a set; 15 = all): a
// run may cross render passes.
// Beside the sets, it may hold the clears of the bound targets (OP_CLEAR_COLOR with every channel, OP_CLEAR_DS without a partial stencil mask: the masked stencil
// clear is a draw with the replay's own pipelines) and the game's barriers (OP_BARRIER), which with the sets were what ended a run at every pass: a racing game's
// 2P race start has ~347 passes and 61 clears a frame, the replay thread kept ~1,600-2,000 of its ~3,000-4,800 draws (23 runs a frame too small, 600-780 draws,
// and the draws of the lists between them) while the three workers idled half of the time. The worker's draw instance takes them as this thread's takes them in
// walk, into its own command buffer, in the run's order (pure_rec): a clear is pended for the pass of its targets (vka_rp_clear: loadOp CLEAR at the next draw
// over them) or recorded outside one, followed by the full barrier; a barrier ends the instance's open pass and records the full barrier. Nothing of them is
// this thread's: it only walks the run for its state (targets, scissor, draw state), with no pass open and no clear pending (pw_give ended them before the run).
// Order on the queue is the recording order as before (the worker's part between this thread's parts), every attachment stays in GENERAL, and the full barriers
// are by submission order across parts. Which targets a worker may clear: those of a set inside the run are checked as DM_VK_PAR_RT's (rt_ready: image made, memory
// of its own, GPU-written, not linear, so vka_tex_get / vka_tex_own / vka_img_written only look up); the targets bound when the run starts are checked the same
// way before the scan, and a run starting over targets not ready is scanned without clears (g_seg_noclr: they end it, as before). Counters: g_wkc, g_par_endop.
// Bit 8 (with 1): the walk also looks for a run at a render-target set of a list at most DM_VK_PAR_DEPTH deep, not only at a call: the clears that follow the set
// then belong to the run and open the worker's pass (loadOp CLEAR). A run that starts at the first call after them leaves them pending on this thread, and the
// hand-over records them outside a pass with a full barrier (pw_give's vka_rp_end, as at every hand-over before), the worker's pass then loading what they wrote
static int par_pass(void) { static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_PAR_PASS", 0); if (v < 0) v = 0; v &= 15; } return v; }
static int par_rt(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_PAR_RT", 0) != 0 || (par_pass() & 1); return v; }
static int par_ev(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_PAR_EV", 0) != 0; return v; }
static uint64_t g_par_rt_runs, g_par_rt_sets;   // runs given that held render-target sets, and their sets
static int g_seg_noclr;   // (DM_VK_PAR_PASS; this thread, set by par_run before a scan) the run being scanned may not hold clears: the targets bound at its start are not ready
static uint64_t g_par_endop[256], g_par_noclr, g_par_cl_runs;   // runs' scans ended by a record of this op (not by DM_VK_PAR_MAXSEG); scans made without clears; runs given that held clears
static VkCommandBuffer g_seg_cb[5];   // per draw instance: the command buffer of the segment it records (pw_record; stage 1: the replay's), for the segment's clears and barriers
// The targets of a set ready (vka_tex.c vka_tex_rt_state), all of them scaled or none; taken as rp_scale_targets and rp_begin take them (colour 0..n-1 of at most 8,
// then depth). Each found ready is kept by serial with the map's generation it was checked at, read before (this thread's): while that stays, no table lock
enum { RTC_BITS = 10 };
static struct { uint64_t serial; uint32_t gen; uint8_t st; } g_rtc[1u << RTC_BITS];
static int rt_ready(const p_set_rt *rt) {
    const tex_t *t[9]; int n = 0, imgs = 0, scaled = 0;
    for (int i = 0; i < rt->n && i < 8; i++) if (rt->color[i]) t[n++] = rt->color[i];
    if (rt->depth) t[n++] = rt->depth;
    const uint32_t gen = vka_tex_map_gen();
    for (int i = 0; i < n; i++) {
        const uint64_t s = t[i]->serial; int st;
        typeof(g_rtc[0]) *c = &g_rtc[(uint32_t)((s * 0x9E3779B97F4A7C15ull) >> (64 - RTC_BITS))];
        if (s && c->serial == s && c->gen == gen) st = c->st;
        else { st = vka_tex_rt_state(t[i]); if (!st) return 0; if (s) { c->serial = s; c->gen = gen; c->st = (uint8_t)st; } }
        if (st >= 2) { imgs++; scaled += st == 3; }
    }
    return !scaled || scaled == imgs;
}
static int seg_op_ok(uint32_t op, const void *a) {   // a set, signal or report that a run may hold (the others: vka_state_op_known, scissors, draws, calls)
    switch (op) {
    case OP_SET_RT: return par_rt() && rt_ready((const p_set_rt *)a);
    // (EglantinePS5, DM_VK_PAR_PASS: par_pass's comment; a clear with no channel is nothing, clear_color)
    case OP_CLEAR_COLOR: { int32_t m; memcpy(&m, (const uint8_t *)a + offsetof(p_clear_color, mask), 4); return (par_pass() & 2) && !g_seg_noclr && (!m || (m & 0xf) == 0xf); }
    case OP_CLEAR_DS: { int32_t m; memcpy(&m, (const uint8_t *)a + offsetof(p_clear_ds, stencil_mask), 4); const unsigned sm = (unsigned)m & 0xff; return (par_pass() & 2) && !g_seg_noclr && (!sm || sm == 0xff); }
    case OP_BARRIER: return (par_pass() & 4) != 0;
    case OP_SIGNAL_EVENT: return par_ev() && !V.multi;
    case OP_RESET_COUNTER: return par_ev();   // (no command either: the samples' count is the replay thread's, walk's case)
    case OP_REPORT_COUNTER: { uint64_t t; memcpy(&t, a, 8); return par_ev() && !(g_sqp && (t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP)); }
    default: return 0;
    }
}
// EglantinePS5 (DM_VK_PURE_MEMO, read once, default 1; 0 = as before): the runs' scan remembers, for this submission, each list it scanned (list_pure_m: its draws or why it
// is not pure, by its address) and, per walk level, the last run found too small (par_run): a list called again, or met again inside a too-small run's lists when the walk
// goes into them (their calls are runs of their own one level down), and the rest of a too-small run once a list inside it was walked (the single no_lo / no_hi range is
// then another level's) are not scanned again. The lists of a submission do not change while it is replayed (the workers read their segments after this thread). Counters:
// lists scanned, lists taken from the memo, runs known too small (the rest of one found so) without a scan
static int pure_memo_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_PURE_MEMO", 1) != 0; return v; }
static uint64_t g_pm_scan, g_pm_hit, g_pm_skip;
__thread int vka_t_par_worker;   // (the calling thread is a DM_VK_PAR worker: the upload-lock timer in vka_dev.c)
__thread uint64_t vka_t_fence;   // (EglantinePS5: vka.h; set by vka_rp_exec on this thread, by pw_main from its segment's job on a worker)
_Atomic uint64_t vka_rec_done;   // (EglantinePS5: vka.h; written by this thread at a submission's start and commit)
enum { PW_N = 4 };   // the most workers (DM_VK_PAR_WORKERS, and DM_VK_PAR_W4's fourth), worker w with draw instance w + 1 (g_pinst)
static _Atomic uint64_t g_pwt_cpu[PW_N];   // (EglantinePS5: the workers' CPU time in their segments, ns, against g_pwt_busy's elapsed time: a worker that waits for a CPU)
static uint64_t pw_cpu_ns(void) { struct timespec t = {0, 0}; return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) ? 0 : (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static _Atomic uint64_t g_pwt_idle, g_pwt_drain, g_pwt_busy[PW_N];   // (DM_VK_PAR=2 wait timers, ns: the replay in pw_idle, the encoder in pw_drain; the workers recording)
// (vka_enc.c vka_enc_stats) ns so far the encoder thread waited for worker parts, and spent in the parts' queue submits (0 while another thread makes them: DM_VK_SUBMIT_THREAD)
void vka_enc_step_ns(uint64_t *drain, uint64_t *submit) {
    *drain = atomic_load_explicit(&g_pwt_drain, memory_order_relaxed);
    *submit = atomic_load_explicit(&vka_sl_own, memory_order_relaxed) || !vka_async_sub ? 0 : atomic_load_explicit(&g_sraw_ns, memory_order_relaxed);
}
static void pw_idle(void);
static int pw_n(void);
static void pw_slot(unsigned slot);
static uint64_t pw_jobs(void), pw_here(void);
static void pw_stats(uint64_t *jobs, double *upd);
static int pw_bal(void);
// EglantinePS5 (DM_VK_PAR=2): this submission's number and slot, given with each segment (pw_give): a worker starts its instance's submission (vka_draw_sub_begin_iN:
// its slot's pools and set cache back, its memos forgotten) at its first segment of a submission (pw_main), so the replay thread no longer waits here for the workers
// to finish the segments of earlier submissions (was 4-5 ms a frame in pw_idle with the asynchronous commit). Its slot's last submission is done (slot_take), every
// worker part of it with it (each part goes before its submission's end: submit_part's pw_drain, or the submit list), so nothing uses that slot's pools; the rest of
// the instance is its worker's alone while the workers are on
static uint64_t g_par_sub; static unsigned g_par_slot;
// EglantinePS5 (DM_VK_PAR_BAL, pw_give): per submission of a frame by its order in it, how long this thread took from its start to its commit (ns) and in which frame
// (g_par_pf: the frame of the one being replayed, g_par_ord: its order, g_par_live: between par_sub_begin and the commit). Counters: segments recorded here near a
// submission's guessed end, their draws; segments queued behind a busy worker (DM_VK_PAR_BAL=2); runs cut at DM_VK_PAR_MAXSEG (par_run)
static struct { uint64_t ns, f; } g_par_pred[64];
static uint64_t g_par_pf; static unsigned g_par_ord; static int g_par_live;
static uint64_t g_pw_tail_n, g_pw_tail_d, g_pw_over, g_par_cut;
static uint64_t g_par_tcut, g_par_tcut_d;   // (EglantinePS5, DM_VK_PAR_TAILCUT) runs cut smaller near a submission's end, their draws
static uint64_t g_own_lvl[5], g_small_d;   // (EglantinePS5, measurement) this thread's own draws by the walk level of their list (1..3, deeper); draws of runs found too small
// EglantinePS5 (measurement, DM_VK_REPLAY_SPLIT, read once, default 1; 0 = no clock reads): where this thread's recording time goes (ns, and how many): the draws it records
// itself, the scans for runs, the hand-overs of runs to the workers, its state walks of the runs given. Two clock reads (the TSC) each, ~3,000 a frame in the heaviest scenes
enum { RS_DRAW, RS_SCAN, RS_GIVE, RS_WALK, RS_N };
static struct { uint64_t ns, n; } g_rs[RS_N];
static int rs_on(void) { static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_REPLAY_SPLIT", 1); if (v < 0) v = 0; } return v; }   // (2: every own draw timed, as before; 1: one in eight, counted eight times)
static inline uint64_t rs_t0(void) { return rs_on() ? now_ns() : 0; } static inline uint64_t rs_td(void) { static uint64_t g; const int on = rs_on(); if (!on) return 0; g_rs[RS_DRAW].n++; g = g * 6364136223846793005ull + 1442695040888963407ull; return on >= 2 || !(g >> 61) ? now_ns() : 0; }
static inline void rs_add(int k, uint64_t t0) { if (t0) { g_rs[k].ns += now_ns() - t0; g_rs[k].n++; } } static inline void rs_addd(uint64_t t0) { if (t0) g_rs[RS_DRAW].ns += (now_ns() - t0) * (rs_on() >= 2 ? 1u : 8u); }
static double g_pw_umean;   // (EglantinePS5) the workers' mean time a draw (ns; their running means, par_sub_begin), 0 = none yet
static void par_sub_end(void) {   // (vka_rp_sub_commit) the submission's time, for the same one of the next frame
    if (!g_par_live) return;
    g_par_live = 0;
    g_par_pred[g_par_ord % 64].ns = now_ns() - g_sub_t0; g_par_pred[g_par_ord % 64].f = g_par_pf;
}
// This thread's time left in the submission (ns, from now; 0 = past the guess, within a quarter of it): 1 = known (the same submission of one of the last two frames
// timed, and this one not longer than it by more than a quarter: the frames' submissions differ then, so no guess)
static int par_rest(double *rest) {
    if (!g_par_live) return 0;
    const unsigned i = g_par_ord % 64;
    if (!g_par_pred[i].ns || g_par_pred[i].f >= g_par_pf || g_par_pred[i].f + 2 < g_par_pf) return 0;
    const double pred = (double)g_par_pred[i].ns, el = (double)(now_ns() - g_sub_t0);
    if (el > pred * 1.25) return 0;
    *rest = pred > el ? pred - el : 0.0;
    return 1;
}
// EglantinePS5 (measurement, the timers line below): per worker, the draws it recorded; its instance starts (DM_VK_PW_LAZY=1) and their time; the segments it finished
// after the replay thread had begun a later submission (g_par_sub_a: g_par_sub as the workers read it), their recording time and draws. Each written by its worker only
static _Atomic uint64_t g_pwt_draws[PW_N], g_pwt_lazy_n[PW_N], g_pwt_lazy_ns[PW_N], g_pwt_ovl_ns[PW_N], g_pwt_ovl_draws[PW_N];
static _Atomic uint64_t g_par_sub_a;
// DM_VK_PW_LAZY (read once, default 1): 1 = the workers start their instances (above); 0 = the replay thread waits for them and starts them here, as before. (With
// DM_VK_SUBMIT_LIST=1 the lazy start dropped 4P to 53-64 %: tried again without the list. Without it, 4P with DM_VK_IMG_PIN=0: replay busy 22-25 ms a frame instead
// of 28-32, 86-100 % speed; DM_VK_IMG_PIN now waits at a submission's start only for a step that changes an image in place, vka_rp_sub_begin)
static int pw_lazy(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_PW_LAZY", 1) != 0; return v; }
static int state0_lazy(void);   // (EglantinePS5, DM_VK_STATE0_LAZY: below, before walk_fast; the statistics line names it)
void par_sub_begin(VkCommandBuffer cb, unsigned slot) {
    par_auto();
    { const uint64_t f = g_job_frame_set ? g_job_frame : g_frame;   // (DM_VK_PAR_BAL: this submission's order in its frame, par_rest)
      if (f != g_par_pf) { g_par_pf = f; g_par_ord = 0; } else g_par_ord++;
      g_par_live = 1; }
    g_pin_sub += g_pin_waits - g_pin_sub0;   // (EglantinePS5: vka_par_quiesce's waits since vka_rp_sub_begin's start, the timers line)
    g_par_sub++; g_par_slot = slot;   // (in every mode: a submission's number is never one a worker started before)
    atomic_store_explicit(&g_par_sub_a, g_par_sub, memory_order_relaxed);
    {   // EglantinePS5: the parts' submits (submit_raw) a frame, about every 300 frames; DM_VK_SUBMIT_THREAD: the submit thread's sleeps and its waits for a worker's part
        static uint64_t f0, l[6];
        if (!f0) f0 = g_frame;
        if (g_frame - f0 >= 300) {
            const uint64_t v[6] = {atomic_load(&g_sraw_n), atomic_load(&g_sraw_ns), atomic_load(&g_st_sleeps), atomic_load(&g_st_wp_ns), atomic_load(&g_sbatch_n), atomic_load(&g_sbatch_parts)};
            const double fr = (double)(g_frame - f0);
            const int own = atomic_load_explicit(&vka_sl_own, memory_order_relaxed);
            if (v[0] != l[0])
                VLOG("queue submits of the parts, a frame: %.1f in %.2f ms (%.0f us each, the wait for the queue lock with it), made on the %s thread (DM_VK_SUBMIT_THREAD=%d); "
                     "%.1f of them took %.1f parts in one (DM_VK_SUBMIT_BATCH=%d, DM_VK_PW_BATCH=%d); the submit thread slept %.1f times a frame, and waited %.2f ms a frame with a worker's part "
                     "not yet recorded at the list's head",
                     (v[0] - l[0]) / fr, (v[1] - l[1]) / 1e6 / fr, (double)(v[1] - l[1]) / 1e3 / (double)(v[0] - l[0]), own ? "submit" : vka_async_sub ? "encoder" : "replay", own,
                     (v[4] - l[4]) / fr, (v[5] - l[5]) / fr, VKA_ENV("DM_VK_SUBMIT_BATCH", 1), VKA_ENV("DM_VK_PW_BATCH", 1), (v[2] - l[2]) / fr, (v[3] - l[3]) / 1e6 / fr);
            memcpy(l, v, sizeof l); f0 = g_frame;
        }
    }
    if (!par_on()) return;
    pw_slot(slot);   // (the workers' command buffers of this slot: its last submission is done, slot_take)
    { uint64_t jb[3]; double ud[3], sum = 0; int n = 0; pw_stats(jb, ud);   // (EglantinePS5, DM_VK_PAR_TAILCUT: the workers' mean time a draw)
      for (int w = 0; w < pw_n() && w < 3; w++) if (ud[w] > 0) { sum += ud[w]; n++; }
      g_pw_umean = n ? sum / n : 0; }
    if (par_on() != 2 || !pw_lazy()) {   // stage 1: instance 1 records on this thread (a worker's segment of an earlier submission done first, should any be left)
        pw_idle();
        vka_draw_sub_begin_i1(cb, slot); vka_draw_sub_begin_i2(cb, slot); vka_draw_sub_begin_i3(cb, slot); if (pw_n() > 3) vka_draw_sub_begin_i4(cb, slot);
    }
    { static uint64_t f0, l[7], lpin[2]; extern _Atomic uint64_t vka_upmu_wait_ns[2];   // the wait timers, per frame, about every 300 frames
      if (!f0) f0 = g_frame;
      if (g_frame - f0 >= 300 && par_on() == 2) {
          uint64_t v[7] = {g_pwt_idle, g_pwt_drain, g_pwt_busy[0], g_pwt_busy[1], vka_upmu_wait_ns[0], vka_upmu_wait_ns[1], g_pwt_busy[2]}; double k = 1e6 * (double)(g_frame - f0);
          const double fpin = (double)(g_frame - f0);   // (EglantinePS5, DM_VK_IMG_PIN: vka_par_quiesce's waits, part of the replay's wait above; those at a submission's start)
          VLOG("parallel translation timers, ms a frame: the replay waited for the workers %.2f; the upload lock: others waited %.2f, the workers %.2f; the encoder waited for the workers %.2f; workers recording %.2f + %.2f + %.2f; "
               "the replay's waits before an image change (DM_VK_IMG_PIN=%d, DM_VK_PW_LAZY=%d) %.2f a frame, %.2f of them at a submission's start",
               (v[0] - l[0]) / k, (v[4] - l[4]) / k, (v[5] - l[5]) / k, (v[1] - l[1]) / k, (v[2] - l[2]) / k, (v[3] - l[3]) / k, (v[6] - l[6]) / k,
               img_pin_on(), pw_lazy(), (double)(g_pin_waits - lpin[0]) / fpin, (double)(g_pin_sub - lpin[1]) / fpin);
          lpin[0] = g_pin_waits; lpin[1] = g_pin_sub;
          {   // EglantinePS5: were the workers (and this thread) on a CPU while they recorded? Elapsed against CPU time, and both a draw. On the console every thread
              // of the replay shares CPUs 5, 7 and 12 with the emulator's other secondary threads unless the port gives it CPUs of its own (headless/performance.cpp
              // PlaceSecondary: EDEN_PS5_PAR_OWN, EDEN_PS5_PLACE): elapsed time far above CPU time is a thread waiting for a CPU, not for a lock it sleeps on
              // (CPU time also stops in a sleep; a spin and a run beside a busy SMT sibling count as CPU time)
              void vka_worker_waits(uint64_t *room_ns, uint64_t *sub_ns); uint64_t vka_worker_sub_cpu(void);
              static uint64_t lc[8]; uint64_t room = 0, sub = 0; vka_worker_waits(&room, &sub);
              const uint64_t cv[8] = {g_pwt_cpu[0], g_pwt_cpu[1], g_pwt_cpu[2], g_pwt_draws[0], g_pwt_draws[1], g_pwt_draws[2], sub, vka_worker_sub_cpu()};
              const double we = (double)((v[2] - l[2]) + (v[3] - l[3]) + (v[6] - l[6])), wc = (double)((cv[0] - lc[0]) + (cv[1] - lc[1]) + (cv[2] - lc[2])), wd = (double)((cv[3] - lc[3]) + (cv[4] - lc[4]) + (cv[5] - lc[5]));
              const double re = (double)(cv[6] - lc[6]), rc = (double)(cv[7] - lc[7]);
              VLOG("parallel translation on a CPU, ms a frame: workers recording %.2f elapsed, %.2f + %.2f + %.2f = %.2f of CPU time (%.0f%% on a CPU); a worker draw %.2f us elapsed, %.2f us of CPU time; "
                   "the replay thread in submissions %.2f elapsed, %.2f of CPU time (%.0f%% on a CPU)",
                   we / k, (double)(cv[0] - lc[0]) / k, (double)(cv[1] - lc[1]) / k, (double)(cv[2] - lc[2]) / k, wc / k, we > 0 ? 100.0 * wc / we : 0.0,
                   wd > 0 ? we / 1e3 / wd : 0.0, wd > 0 ? wc / 1e3 / wd : 0.0, re / k, rc / k, re > 0 ? 100.0 * rc / re : 0.0);
              if (rs_on()) {   // (DM_VK_REPLAY_SPLIT)
                  static uint64_t lr[RS_N][2]; double ms[RS_N], nn[RS_N], sum = 0;
                  for (int i = 0; i < RS_N; i++) { ms[i] = (double)(g_rs[i].ns - lr[i][0]) / k; nn[i] = (double)(g_rs[i].n - lr[i][1]) / fpin; sum += ms[i]; lr[i][0] = g_rs[i].ns; lr[i][1] = g_rs[i].n; }
                  VLOG("the replay thread's recording, a frame (DM_VK_REPLAY_SPLIT=1): %.2f ms: draws it records itself %.2f (%.0f, %.2f us each), scans for runs %.2f (%.0f), hand-overs to the workers %.2f (%.0f asked), "
                       "state walks of the runs given %.2f (%.0f), the rest (passes, barriers, copies, dispatches, lists) %.2f", re / k, ms[RS_DRAW], nn[RS_DRAW], nn[RS_DRAW] > 0 ? 1e3 * ms[RS_DRAW] / nn[RS_DRAW] : 0.0,
                       ms[RS_SCAN], nn[RS_SCAN], ms[RS_GIVE], nn[RS_GIVE], ms[RS_WALK], nn[RS_WALK], re / k - sum);
              }
              memcpy(lc, cv, sizeof lc);
          }
          {   // (EglantinePS5) per worker: more draws, or dearer ones; the instance starts' share (DM_VK_PW_LAZY); the segments that outlived their submission's replay
              static uint64_t l2[5][3]; uint64_t u[5][3], d[5][3];
              const double fr = (double)(g_frame - f0); const uint64_t bz[3] = {v[2] - l[2], v[3] - l[3], v[6] - l[6]};
              for (int w = 0; w < 3; w++) {
                  u[0][w] = g_pwt_draws[w]; u[1][w] = g_pwt_lazy_n[w]; u[2][w] = g_pwt_lazy_ns[w]; u[3][w] = g_pwt_ovl_ns[w]; u[4][w] = g_pwt_ovl_draws[w];
                  for (int r = 0; r < 5; r++) d[r][w] = u[r][w] - l2[r][w];
              }
              memcpy(l2, u, sizeof l2);
#define PW_US(ns, n) ((n) ? (double)(ns) / 1e3 / (double)(n) : 0.0)
              // (EglantinePS5, DM_VK_PAR_BAL / _MAXSEG: the segments each took, its running time a draw pw_pick goes by; the segments kept here near a submission's
              // guessed end, queued behind a busy worker, and the runs cut, a frame)
              static uint64_t lj[3], lt[4]; uint64_t jb[3]; double ud[3]; pw_stats(jb, ud);
              const uint64_t tv[4] = {g_pw_tail_n, g_pw_tail_d, g_pw_over, g_par_cut};
              VLOG("parallel translation per worker, a frame: draws recorded %.0f + %.0f + %.0f (%.2f, %.2f, %.2f us a draw); instance starts on the worker (DM_VK_PW_LAZY=%d) %.2f + %.2f + %.2f, "
                   "%.3f + %.3f + %.3f ms; segments ended after the replay began a later submission %.2f + %.2f + %.2f ms, %.0f + %.0f + %.0f draws (%.2f, %.2f, %.2f us a draw); "
                   "segments %.1f + %.1f + %.1f (DM_VK_PAR_BAL=%d: by %.2f, %.2f, %.2f us a draw; kept here near a submission's end %.2f, %.0f draws; queued behind a busy worker %.2f); "
                   "runs cut at DM_VK_PAR_MAXSEG=%d %.2f",
                   d[0][0] / fr, d[0][1] / fr, d[0][2] / fr, PW_US(bz[0], d[0][0]), PW_US(bz[1], d[0][1]), PW_US(bz[2], d[0][2]), pw_lazy(),
                   d[1][0] / fr, d[1][1] / fr, d[1][2] / fr, d[2][0] / k, d[2][1] / k, d[2][2] / k,
                   d[3][0] / k, d[3][1] / k, d[3][2] / k, d[4][0] / fr, d[4][1] / fr, d[4][2] / fr, PW_US(d[3][0], d[4][0]), PW_US(d[3][1], d[4][1]), PW_US(d[3][2], d[4][2]),
                   (jb[0] - lj[0]) / fr, (jb[1] - lj[1]) / fr, (jb[2] - lj[2]) / fr, pw_bal(), ud[0] / 1e3, ud[1] / 1e3, ud[2] / 1e3,
                   (tv[0] - lt[0]) / fr, (tv[1] - lt[1]) / fr, (tv[2] - lt[2]) / fr, VKA_ENV("DM_VK_PAR_MAXSEG", 400), (tv[3] - lt[3]) / fr);
              memcpy(lj, jb, sizeof lj); memcpy(lt, tv, sizeof lt);
#undef PW_US
          }
          {   // (EglantinePS5, DM_VK_PAR_W4) the fourth worker's share: beside the three of the lines above
              static uint64_t l4[6]; const uint64_t v4[6] = {g_w4_frames, g_pwt_busy[3], g_pwt_cpu[3], g_pwt_draws[3], g_pwt_ovl_ns[3], g_pwt_ovl_draws[3]};
              const double fr4 = (double)(g_frame - f0);
              if (v4[0] != l4[0] || v4[3] != l4[3])
                  VLOG("parallel translation, the fourth worker (DM_VK_PAR_W4=1), a frame: on for %.0f%% of the frames; recording %.2f ms, %.2f of CPU time; draws %.0f (%.2f us a draw); "
                       "segments ended after the replay began a later submission %.2f ms, %.0f draws", 100.0 * (double)(v4[0] - l4[0]) / fr4, (double)(v4[1] - l4[1]) / k, (double)(v4[2] - l4[2]) / k,
                       (double)(v4[3] - l4[3]) / fr4, v4[3] > l4[3] ? (double)(v4[1] - l4[1]) / 1e3 / (double)(v4[3] - l4[3]) : 0.0, (double)(v4[4] - l4[4]) / k, (double)(v4[5] - l4[5]) / fr4);
              memcpy(l4, v4, sizeof l4);
          }
          memcpy(l, v, sizeof l); f0 = g_frame;
      } }
    if (g_frame - g_par_log >= 2000) {   // about every 30 s: runs translated, runs too small, lists not pure by their first other op
        {   // EglantinePS5 (DM_VK_STATE0_LAZY): this thread's state walks of the segments given away, a frame since the last line
            static uint64_t l0[2]; uint64_t v0[2]; vka_state_lazy_stats(v0); const double fr0 = (double)(g_frame - g_par_log);
            VLOG("parallel translation, the given segments' state walk (DM_VK_STATE0_LAZY=%d), a frame: %.0f deferred texture binds left unread (their slot bound again before the segment's end), %.0f read at a segment's end",
                 state0_lazy(), (v0[0] - l0[0]) / fr0, (v0[1] - l0[1]) / fr0);
            l0[0] = v0[0]; l0[1] = v0[1];
        }
        g_par_log = g_frame; char b[512]; int k = 0;
        for (int r = 0; r < 6; r++) { int bi = -1; uint64_t bv = 0; for (int i = 0; i < 256; i++) if (g_par_badop[i] > bv) { bv = g_par_badop[i]; bi = i; }
            if (bi < 0) break; k += snprintf(b + k, sizeof b - k, " op %d x%llu", bi, (unsigned long long)bv); g_par_badop[bi] = 0; }
        VLOG("parallel translation (DM_VK_PAR=%d): %llu runs, %llu draws (worker jobs %llu; draws of segments met while it was busy %llu); %llu runs too small; lists not pure, by op:%s;"
             " pure-list memo (DM_VK_PURE_MEMO=%d): %llu lists scanned, %llu from the memo, %llu runs known too small unscanned;"
             " runs with render-target sets (DM_VK_PAR_RT=%d, DM_VK_PAR_EV=%d) %llu (%llu sets); passes the draw instances recorded %llu",
             par_on(), (unsigned long long)g_par_runs, (unsigned long long)g_par_draws, (unsigned long long)pw_jobs(), (unsigned long long)pw_here(),
             (unsigned long long)g_par_small, k ? b : " none", pure_memo_on(), (unsigned long long)g_pm_scan, (unsigned long long)g_pm_hit, (unsigned long long)g_pm_skip,
             par_rt(), par_ev(), (unsigned long long)g_par_rt_runs, (unsigned long long)g_par_rt_sets, (unsigned long long)(vka_n_rp_i1 + vka_n_rp_i2 + vka_n_rp_i3 + vka_n_rp_i4));
        {   // (EglantinePS5, DM_VK_PAR_PASS) what ended the runs' scans since the last line, by op (3 = a call to a list not pure: its op above), and the workers' clears and barriers so far
            char e[256]; int ek = 0;
            for (int r = 0; r < 8; r++) { int bi = -1; uint64_t bv = 0; for (int i = 0; i < 256; i++) if (g_par_endop[i] > bv) { bv = g_par_endop[i]; bi = i; }
                if (bi < 0) break; ek += snprintf(e + ek, sizeof e - (size_t)ek, " op %d x%llu", bi, (unsigned long long)bv); g_par_endop[bi] = 0; }
            VLOG("parallel translation across passes (DM_VK_PAR_PASS=%d): runs ended at, by op:%s; runs given with clears %llu, scans without clears (targets not ready) %llu; "
                 "the workers' clears %llu (%llu into a pass), game barriers %llu", par_pass(), ek ? e : " none", (unsigned long long)g_par_cl_runs, (unsigned long long)g_par_noclr,
                 (unsigned long long)atomic_load(&g_wkc.ops), (unsigned long long)atomic_load(&g_wkc.pclear), (unsigned long long)atomic_load(&g_wkc.bars));
        }
    }
}
// EglantinePS5 (DM_VK_XFB): a DrawTransformFeedback record (a: its payload): the replay thread's alone, which knows what the captures before it left (vka_draw.c tf_find)
static inline int draw_is_tf(const void *a) { int32_t prim; memcpy(&prim, a, 4); return (prim & NVN_PRIM_TF) != 0; }
static int list_pure(const uint8_t *p, int depth, int *nrt) {   // the list's draws, -1 = not pure (nrt: its render-target sets added, DM_VK_PAR_RT)
    if (depth > 16 || !p) return -1;
    int draws = 0;
    for (int n = 0; n < 100000; n++) {
        op_hdr h; memcpy(&h, p, sizeof h); const void *a = p + 8;
        switch (h.op) {
        case OP_END: return draws;
        case OP_BEGIN: case OP_SCISSOR: break;
        case OP_DRAW: if (draw_is_tf(a)) { g_par_badop[h.op & 255]++; return -1; } draws++; break;
        case OP_DRAW_IDX: draws++; break;
        case OP_JUMP: { uint64_t t; memcpy(&t, a, 8); p = (const uint8_t *)(uintptr_t)t; continue; }
        case OP_CALL: { int d = list_pure(vka_call_list(a), depth + 1, nrt); if (d < 0) return -1; draws += d; break; }
        case OP_CLEAR_COLOR: case OP_CLEAR_DS: case OP_BARRIER:   // (DM_VK_PAR_PASS)
        case OP_SET_RT: case OP_SIGNAL_EVENT: case OP_RESET_COUNTER: case OP_REPORT_COUNTER: if (!seg_op_ok(h.op, a)) { g_par_badop[h.op & 255]++; return -1; } if (h.op == OP_SET_RT) ++*nrt; break;   // (DM_VK_PAR_RT / _EV)
        default: if (!vka_state_op_is(h.op)) { g_par_badop[h.op & 255]++; return -1; } break;
        }
        if (h.size < 8) return -1;
        p += h.size;
    }
    return -1;
}
// EglantinePS5 (DM_VK_PURE_MEMO): list_pure with a memo of this submission's lists (g_par_sub). list_pure(p, depth) depends on depth only through its limit (a list
// called deeper than 16: -1, nothing counted). A list scanned at depth d is kept with how it ended (kind), its draws and the height of the calls the scan went through
// (h: deepest call scanned, from the list; that depth passed the limit): at a depth d' with d' + h <= 16 the scan would take the same records and calls, so the same draws,
// or the same op not pure (counted again in g_par_badop, as that scan would). LP_DEEP: the limit met first at depth d; deeper, the limit is met at or before the same
// record (the calls before it were pure all through: no op is counted): -1 at any d' >= d. LP_OTHER (a record smaller than its header, too many records, a call to
// nothing): -1 at any depth, nothing counted (deeper the limit may come first: the same). Anything else is scanned again (and kept). (DM_VK_PAR_RT: a pure list with
// render-target sets, nrt, is kept with the texture map's generation its scan began at, mgen, and scanned again once that moved: its targets checked again)
enum { LP_PURE, LP_BAD, LP_OTHER, LP_DEEP };
typedef struct { int32_t d, nrt; uint8_t h, kind, op; } lp_res;   // d: draws, -1 = not pure (kind; op: LP_BAD's, low byte); nrt: its render-target sets (with its calls')
enum { PM_BITS = 13 };
typedef struct { const uint8_t *k; uint64_t sub; int32_t d, nrt; uint32_t mgen; uint8_t h, kind, op, dep; } pm_ent;   // dep: the depth it was scanned at (LP_DEEP's)
static pm_ent g_pm[1u << PM_BITS];   // by address, one entry a slot (a slot taken by another list: scanned again)
// (EglantinePS5, DM_VK_PAR_PASS: a scan made without clears, g_seg_noclr, keeps its answers apart from the submission's others: a list with a clear is pure in one, not in the other)
#define PM_SUB ((g_par_sub << 1) | (uint64_t)(g_seg_noclr != 0))
static inline pm_ent *pm_slot(const uint8_t *p) { return &g_pm[(uint32_t)(((uint64_t)(uintptr_t)p * 0x9E3779B97F4A7C15ull) >> (64 - PM_BITS))]; }
// EglantinePS5 (DM_VK_SCAN_PF, bytes, read once, default 256; 0 = off): the lists called by the records up to that many bytes ahead of the one being taken are
// fetched into the cache (their first two lines, and their pure-list memo slot) while the records before are taken: by the runs' scan (par_run, list_pure_m), the
// state walk of a run given to a worker (walk_fast, the worker's too) and the replay walk (walk). A sampled profile of the replay thread (a racing game, 2P race start, ~5000
// draws a frame, ~5600 lists scanned or looked up a frame) put 6.3 % of its time on the load of a called list's memo slot, 4.7 % on the load of its first record
// (list_pure_m), 3.2 % on the first record again in the given run's state walk and 1.9 % in walk: one miss to memory each, one after the other, as each call is met.
// Only records the walk takes later are read ahead: the look-ahead stops at a list's END or JUMP and at a record smaller than its header (walk cuts the list
// there); a prefetch changes nothing but the cache
static int scan_pf(void) { static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_SCAN_PF", 256); if (v < 0) v = 0; if (v > 4096) v = 4096; } return v; }
typedef struct { const uint8_t *p, *lim; int pm; } pf_ahead;   // p: the next record not looked at (NULL: stopped); lim: no record at or past it (NULL: none); pm: the memo slots too (this thread's)
static inline void pf_list(const uint8_t *t, int pm) { if (!t) return; __builtin_prefetch(t); __builtin_prefetch(t + 64); if (pm) __builtin_prefetch(pm_slot(t)); }
static inline void pf_ahead_to(pf_ahead *a, const uint8_t *cur, unsigned win) {   // cur: the record being taken (a record's start)
    if (!a->p) return;
    if (a->p < cur) a->p = cur;
    while (a->p < cur + win) {
        if (a->lim && a->p >= a->lim) { a->p = NULL; return; }
        op_hdr h; memcpy(&h, a->p, sizeof h);
        if (h.op == OP_END || h.op == OP_JUMP || h.size < 8) { a->p = NULL; return; }
        if (h.op == OP_CALL && h.size >= 16) { uint64_t t; memcpy(&t, a->p + 8, 8); pf_list((const uint8_t *)(uintptr_t)t, a->pm); }
        a->p += h.size;
    }
}
static lp_res list_pure_m(const uint8_t *p, int depth) {
    lp_res r = {-1, 0, 0, LP_DEEP, 0};
    if (depth > 16) return r;
    if (!p) { r.kind = LP_OTHER; return r; }
    { const pm_ent *e = pm_slot(p);
      if (e->k == p && e->sub == PM_SUB && (e->kind == LP_OTHER || (e->kind == LP_DEEP ? depth >= e->dep : depth + e->h <= 16))
          && (e->kind != LP_PURE || !e->nrt || e->mgen == vka_tex_map_gen())) {
          g_pm_hit++; if (e->kind == LP_BAD) g_par_badop[e->op]++;
          r.d = e->d; r.nrt = e->nrt; r.h = e->h; r.kind = e->kind; r.op = e->op; return r; } }   // (a pure list's op: 1 = it holds clears, DM_VK_PAR_PASS)
    g_pm_scan++;
    const uint32_t mgen = vka_tex_map_gen();   // (before its targets are checked)
    int draws = 0, h = 0, kind = LP_OTHER, op = 0, nrt = 0, cl = 0;   // cl: it or a list it calls holds a clear (DM_VK_PAR_PASS)
    const uint8_t *q = p;
    const unsigned pfw = (unsigned)scan_pf(); pf_ahead pa = {pfw ? p : NULL, NULL, 1};   // (DM_VK_SCAN_PF)
    for (int n = 0; n < 100000; n++) {
        if (pa.p) pf_ahead_to(&pa, q, pfw);
        op_hdr hd; memcpy(&hd, q, sizeof hd); const void *a = q + 8;
        switch (hd.op) {
        case OP_END: kind = LP_PURE; goto done;
        case OP_BEGIN: case OP_SCISSOR: break;
        case OP_DRAW: if (draw_is_tf(a)) { g_par_badop[hd.op & 255]++; kind = LP_BAD; op = (int)(hd.op & 255); goto done; } draws++; break;
        case OP_DRAW_IDX: draws++; break;
        case OP_JUMP: { uint64_t t; memcpy(&t, a, 8); q = (const uint8_t *)(uintptr_t)t; if (pfw) pa.p = q; continue; }
        case OP_CALL: { const lp_res c = list_pure_m(vka_call_list(a), depth + 1);
            if (c.kind != LP_DEEP && 1 + (int)c.h > h) h = 1 + (int)c.h;
            if (c.d < 0) { kind = c.kind; op = c.op; goto done; }
            draws += c.d; nrt += c.nrt; cl |= c.op; break; }
        case OP_CLEAR_COLOR: case OP_CLEAR_DS: case OP_BARRIER:   // (DM_VK_PAR_PASS)
        case OP_SET_RT: case OP_SIGNAL_EVENT: case OP_RESET_COUNTER: case OP_REPORT_COUNTER:   // (DM_VK_PAR_RT / _EV)
            if (!seg_op_ok(hd.op, a)) { g_par_badop[hd.op & 255]++; kind = LP_BAD; op = (int)(hd.op & 255); goto done; }
            if (hd.op == OP_SET_RT) nrt++;
            if (hd.op == OP_CLEAR_COLOR || hd.op == OP_CLEAR_DS) cl = 1;
            break;
        default: if (!vka_state_op_is(hd.op)) { g_par_badop[hd.op & 255]++; kind = LP_BAD; op = (int)(hd.op & 255); goto done; } break;
        }
        if (hd.size < 8) goto done;   // (LP_OTHER)
        q += hd.size;
    }
done:
    r.d = kind == LP_PURE ? draws : -1; r.nrt = nrt; r.h = (uint8_t)h; r.kind = (uint8_t)kind; r.op = (uint8_t)(kind == LP_PURE ? cl : op);
    { pm_ent *e = pm_slot(p); e->k = p; e->sub = PM_SUB; e->d = r.d; e->nrt = r.nrt; e->mgen = mgen; e->h = r.h; e->kind = r.kind; e->op = r.op; e->dep = (uint8_t)depth; }
    return r;
}
// A counter report (walk; pure_rec's walk for the state of a run, DM_VK_PAR_EV: one that writes no segment timestamp, seg_op_ok)
static void report_counter(const void *a) {
    uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, (const uint8_t *)a + 8, 8);
    uint32_t q = 0;
    if (vka_hang_note_near()) vka_hang_note_mem('R', ad, 16, t, NULL, 0, NULL);   // (EglantinePS5: a GPU hang's notes, vka.h)
    if (g_sqp && g_cb && g_sq_n < SEGQ && (t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP)) {
        q = (uint32_t)(g_sq_base + g_sq_n++) + 1;
        struct { VkCommandBuffer cb; VkPipelineStageFlagBits st; uint32_t q; } w = {g_cb, t == NVN_COUNTER_TYPE_TIMESTAMP_TOP ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, q - 1};
        if (!vka_enc_call(seg_write, &w, sizeof w)) seg_write(&w);
    }
    { const int cpu = rc_counter(ad, (uint32_t)t); g_rcs_st.reports++; g_rcs_st.rep_cpu += cpu; rc_seq(" R%llu@%llx%s", (unsigned long long)t, (unsigned long long)(ad & 0xffffffffffull), cpu ? "" : "(gpu)");
      post((pop){2, cpu, q, (uint32_t)t, ad}); }
    if ((t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP) && DM_GAME_RENDER_COND && !rc_late() && g_nrc_ts < RC_PEND) g_rc_ts[g_nrc_ts++] = ad;
    if (atomic_load_explicit(&g_synclog, memory_order_relaxed) > 0) VLOG("sync report: frame %llu type %llu at draw %llu of the submission, part %d, recording at %.2f ms", (unsigned long long)g_frame,
                                                                   (unsigned long long)t, (unsigned long long)(g_stat_draws - g_sub_draws0), g_nx + 1, ms_now());
}
static void walk_pure(const uint8_t *p, qstate *q, int draw, int depth);
// EglantinePS5 (DM_VK_PW_DRAWS_LOCAL, read once, default 1; 0 = each draw added to g_stat_draws, as before): a draw instance counts its draws on a cache line of its
// own, added to g_stat_draws once a segment (pw_main; DM_VK_PAR=1: par_run). Was g_stat_draws++ on every worker draw: the line this thread reads at every draw
// (chunk_check) and writes with g_frame / g_stat_ops beside it went back and forth between the workers' cores and this one (0.75 % of the replay thread at
// chunk_check's load alone, 2P race start). g_stat_draws counts the same draws; a worker's reach it at its segment's end instead of one by one (statistics, and
// chunk_check's count of the draws since the last part, which took the workers' draws at whatever point they were)
static int idraws_local(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_PW_DRAWS_LOCAL", 1) != 0; return v; }
static struct { _Alignas(64) uint64_t n; } g_idraws[5];
#define IDRAW_COUNT(draw) do { if (idraws_local()) g_idraws[draw].n++; else g_stat_draws++; } while (0)
static inline void idraws_flush(int draw) { const uint64_t n = g_idraws[draw].n; if (n) { g_idraws[draw].n = 0; __atomic_fetch_add(&g_stat_draws, n, __ATOMIC_RELAXED); } }
static void pure_rec(const uint8_t *p, qstate *q, int draw, int depth) {   // one record (not END / JUMP) of a pure list or segment
    op_hdr h; memcpy(&h, p, sizeof h); const void *a = p + 8;
    switch (h.op) {
    case OP_CALL: { uint64_t t; memcpy(&t, a, 8); walk_pure((const uint8_t *)(uintptr_t)t, q, draw, depth + 1); break; }
    case OP_BEGIN: break;
    case OP_SCISSOR: q->sc = *(const p_scissor *)a; q->has_sc = 1; break;
    // (EglantinePS5, DM_VK_PAR_RT: as walk's; the instance's pass over other targets ends at its next draw, rp_begin. Draw 0: the state only, no pass)
    case OP_SET_RT: q->rt = *(const p_set_rt *)a; q->has_rt = 1; if (draw && !g_pinst[draw].pass_keep()) g_pinst[draw].rp_end(); break;
    // (EglantinePS5, DM_VK_PAR_EV: this thread's alone, as walk's without V.multi; no command recorded)
    case OP_SIGNAL_EVENT: if (!draw) { uint64_t val; uint32_t m, v; memcpy(&val, a, 8); memcpy(&m, (const uint8_t *)a + 8, 4); memcpy(&v, (const uint8_t *)a + 12, 4);
                                        post((pop){1, m, v, 0, val}); ev_set((volatile uint32_t *)(uintptr_t)val, (int)m, v); } break;
    case OP_REPORT_COUNTER: if (!draw) report_counter(a); break;
    case OP_RESET_COUNTER: if (!draw) { rc_samples_reset(a, &S.samples); rc_seq(" Z%u", (unsigned)*(const uint8_t *)a); } break;   // (as walk's)
    // (EglantinePS5, DM_VK_PAR_PASS: as walk's, by the instance that records the run, into its command buffer; draw 0 records nothing and keeps no state of them)
    case OP_BARRIER: if (draw && g_seg_cb[draw]) { int32_t bits; memcpy(&bits, a, 4); atomic_fetch_add_explicit(&g_wkc.bars, 1, memory_order_relaxed);
                                                   if (!g_pinst[draw].game_barrier((uint32_t)bits)) { g_pinst[draw].rp_end(); vka_barrier(g_seg_cb[draw]); } } break;
    case OP_CLEAR_COLOR: case OP_CLEAR_DS: if (draw && g_seg_cb[draw]) {
        const par_inst *const I = &g_pinst[draw]; const clr_ctx x = {q, g_seg_cb[draw], I->prep_clear, I->rp_clear, I->rp_end, 1, I->dyn_inv};
        if (h.op == OP_CLEAR_COLOR) clear_color(&x, a); else clear_ds(&x, a); } break;
    case OP_DRAW: if (draw && !q->rc_skip) { p_draw t; IDRAW_COUNT(draw); g_pinst[draw].draw(&q->d, &q->rt, q->has_rt, &q->sc, q->has_sc, draw_rec(a, h.size, &t), NULL); } break;
    case OP_DRAW_IDX: if (draw && !q->rc_skip) { p_draw_idx t; IDRAW_COUNT(draw); g_pinst[draw].draw(&q->d, &q->rt, q->has_rt, &q->sc, q->has_sc, NULL, draw_idx_rec(a, h.size, &t)); } break;
    default: if (draw) g_pinst[draw].state_op(&q->d, h.op, a); else vka_state_op(&q->d, h.op, a); break;
    }
}
static void walk_pure(const uint8_t *p, qstate *q, int draw, int depth) {   // draw: the instance that translates (q: its copy; g_pinst), 0 = the state only (q: S)
    while (p && depth <= 16) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.op == OP_END) return;
        if (h.op == OP_JUMP) { uint64_t t; memcpy(&t, p + 8, 8); p = (const uint8_t *)(uintptr_t)t; continue; }
        pure_rec(p, q, draw, depth);
        p += h.size;
    }
}
// EglantinePS5 (DM_VK_STATE0_FAST, read once, default 1; 0 = pure_rec record by record, as before): the walk of a run given to a draw instance, by this thread for
// its state only (draw 0: no command recorded) and by the instance's worker (draw w + 1, pw_main; DM_VK_PAR=1: instance 1 here). Was pure_rec on each record,
// each state record a call of vka_state_op (with walk_pure's loop and pure_rec's switch around it): ~5 % of the replay thread in the 2P race start. Now a run of
// state records goes to the instance's vka_state_run in one call (vka_state_op's cases inlined, as walk takes them), a call is followed here, and every other
// record (scissor, render-target set, signal, counter report, draw, BEGIN) still goes to pure_rec as before. Inside a called list the records run to its END
// (JUMPs followed) as walk_pure takes them; the run's own records stop at its end (lim: vka_state_run is not given a record at or past it, they go one at a time
// to the instance's vka_state_op). The same records reach the same state and draw code in the same order: the same state and commands
static int state0_fast(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_STATE0_FAST", 1) != 0; return v; }
const uint8_t *vka_state_run_i1(vka_dstate *d, const uint8_t *p); const uint8_t *vka_state_run_i2(vka_dstate *d, const uint8_t *p); const uint8_t *vka_state_run_i3(vka_dstate *d, const uint8_t *p); const uint8_t *vka_state_run_i4(vka_dstate *d, const uint8_t *p);
static const uint8_t *(*const g_pstrun[5])(vka_dstate *, const uint8_t *) = {vka_state_run, vka_state_run_i1, vka_state_run_i2, vka_state_run_i3, vka_state_run_i4};
static int (*const g_pstop[5])(vka_dstate *, uint32_t, const void *) = {vka_state_op, vka_state_op_i1, vka_state_op_i2, vka_state_op_i3, vka_state_op_i4};
// walk_pure(p, q, draw, depth) for a list (lim NULL), or pure_rec(r, q, draw, depth) for each record r in [p, lim) (a run's own records)
// EglantinePS5 (DM_VK_STATE0_LAZY, read once, default 0: every record taken as it is met; 1 = the walk below): this thread's state-only walk of a segment it gave to a
// worker (walk_state0) leaves the deferred single-handle texture binds whose slot is bound again before the segment's end unread (vka_draw.c vka_state_run_lazy:
// the why and the rules), and takes the ones left at the walk's end. g_s0_lazy: set by this thread around that walk, read only in its own (draw 0)
static int state0_lazy(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_STATE0_LAZY", 0) != 0; return v; }
static int g_s0_lazy;
static void walk_fast(const uint8_t *p, const uint8_t *lim, qstate *q, int draw, int depth) {
    const unsigned pfw = (unsigned)scan_pf(); pf_ahead pa = {pfw ? p : NULL, lim, !draw};   // (DM_VK_SCAN_PF; a worker leaves the memo alone)
    const int lz = !draw && g_s0_lazy;   // (DM_VK_STATE0_LAZY: a worker's walk never reads the flag)
    while (p && depth <= 16) {
        if (lim && p >= lim) return;
        if (pa.p) pf_ahead_to(&pa, p, pfw);
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.size >= 8 && vka_state_op_is(h.op)) {
            if (!lim) { p = lz ? vka_state_run_lazy(&q->d, p) : g_pstrun[draw](&q->d, p); continue; }
            int (*const op)(vka_dstate *, uint32_t, const void *) = lz ? vka_state_op_lazy : g_pstop[draw];   // (the run's own records: one at a time up to its end)
            while (p < lim) { op(&q->d, h.op, p + 8); p += h.size; if (p >= lim) break; memcpy(&h, p, sizeof h); if (h.size < 8 || !vka_state_op_is(h.op)) break; }
            continue;
        }
        if (!lim) {
            if (h.op == OP_END) return;
            if (h.op == OP_JUMP) { uint64_t t; memcpy(&t, p + 8, 8); p = (const uint8_t *)(uintptr_t)t; if (pfw) pa.p = p; continue; }
        }
        if (h.op == OP_CALL) { uint64_t t; memcpy(&t, p + 8, 8); walk_fast((const uint8_t *)(uintptr_t)t, NULL, q, draw, depth + 1); }
        else { if (lz && vka_state_op_is(h.op)) vka_state_lazy_flush(&q->d);   // (DM_VK_STATE0_LAZY: a state record of a size below 8, taken by pure_rec as it is: the pending ones first)
               pure_rec(p, q, draw, depth); }
        p += h.size;
    }
}
// This thread's walk of the segment [p, q) for its state only (par_run: the segment is a draw instance's), with DM_VK_STATE0_LAZY
static void walk_state0(const uint8_t *p, const uint8_t *q) {
    if (!state0_lazy()) { walk_fast(p, q, &S, 0, 1); return; }
    g_s0_lazy = 1; walk_fast(p, q, &S, 0, 1); g_s0_lazy = 0;
    vka_state_lazy_flush(&S.d);   // (the binds left pending, before anything reads the state)
}
// ---------- DM_VK_PAR=2: the second instance on a worker thread ----------
// A segment goes to the worker when it is idle: this thread ends its pass and its part (chunk: that part is submitted, the submission goes on in the next), gives
// the worker a copy of the queue state, the segment and a command buffer of its own pool, and puts a record in the encoder's ring that waits for the worker
// (which sent the open upload batch, first contents made for the segment, once it recorded the segment) and submits the worker's part: the queue runs this thread's part before, the worker's part, then this
// thread's next part, in recording order. This thread walks the segment for its state and goes on. A segment met while the worker is busy is translated here.
// The worker's pool is touched by the worker only once made (its command buffers: vka_pw_cbs.h, at most PW_NCB a slot); a slot's buffers are reused once the slot's
// last submission is done (slot_take waits for it)
enum { PW_NCB = 32, PW_JQ = 8 };   // PW_JQ: the most segments queued for the worker (DM_VK_PAR_Q, default 1)
typedef struct { const uint8_t *from, *to; qstate snap; VkCommandBuffer cb; uint64_t gen; uint32_t draws; uint64_t sub; unsigned slot; uint64_t fence; } pw_job;   // sub, slot: its submission's (g_par_sub); fence: its submission's (vka_t_fence)
// (up to PW_N workers, worker w with draw instance w + 1: a segment goes to the one with the shorter queue)
typedef struct {
    pthread_mutex_t mu; pthread_cond_t cv, done_cv; int up, failed; uint64_t gen, done_gen;
    pw_job jq[PW_JQ]; int jh, jn;   // the queue (head, count), under mu
    VkCommandPool pool; VkCommandBuffer cbs[NSLOT][PW_NCB]; int ncb, slot;
    uint64_t jobs, draws_here;
    _Atomic(VkCommandBuffer) cur;   // the command buffer it records into (vka_par_cb)
    uint64_t qdraws;   // (EglantinePS5: the draws of the segments queued and not done, under mu: pw_pick balances by them)
    _Atomic uint64_t done_a;   // (EglantinePS5, DM_VK_SUBMIT_LIST) done_gen, for the encoder thread without the lock (sl_ready)
    uint64_t sub_begun;   // (EglantinePS5) the submission its instance was last started for (g_par_sub; the worker's own)
    // (EglantinePS5, DM_VK_PAR_BAL; under mu) its recording time a draw, ns (a running mean of its last segments, 0 = none yet; the instance start left out), and
    // when it began the segment it is recording (0 = none): pw_pick's estimate of when it would be done
    double upd; uint64_t t_cur;
    // (EglantinePS5, DM_VK_PW_SHARE: the shared queue, g_sj) per slot the submission whose jobs it took last and its command buffers taken for them (the worker's);
    // under g_sj.mu: the draws of the job it records (t_cur: when it took it, 0 = none) and its time a draw (a copy of upd)
    uint64_t sh_sub[NSLOT]; int sh_ncb[NSLOT];
    uint32_t sh_cur; double sh_upd;
    // (EglantinePS5, DM_VK_CB_IDLE: pw_cb_used and pw_cb_sweep, the worker's own) per slot: the submission whose segments it recorded last and how many of the slot's
    // command buffers they took; the most a submission took in this window of CB_IDLE_WIN submissions with a segment for it in the slot and in the window before;
    // one past the highest command buffer that may hold a recording; a fence past its last submission's (0 = not taken yet)
    uint64_t ci_sub[NSLOT], ci_mark[NSLOT]; uint8_t ci_n[NSLOT], ci_cur[NSLOT], ci_prev[NSLOT], ci_hi[NSLOT], ci_win[NSLOT];
    int ci_poke;   // (under mu) the replay thread asks the worker, should it be idle, to look at its slots (pw_slot)
} pw_t;
static pw_t g_pw[PW_N] = {{PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER}, {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER},
                          {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER}, {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER}};
#define PW g_pw[0]   // (the counters and the first worker)
static int pw_base(void) { static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_PAR_WORKERS", 3); if (v < 1) v = 1; if (v > PW_N) v = PW_N; } return v; }
// EglantinePS5 (DM_VK_PAR_W4, live, default 1; 0 = three workers as before): a fourth worker (vk-par4, vka_draw_i4.c) while the frames carry very many draws: on above
// DM_VK_PAR_W4_ON (8000) draws a frame, averaged over ~8 frames (par_auto), off below DM_VK_PAR_W4_OFF (6500). With DM_VK_PAR_WORKERS=3 and the shared queue
// (DM_VK_PW_SHARE) only. A digging game's heavy scenes (run 420, 10,600 draws a frame, 82-97 %): the game waits until its frame's last part is on the queue, 16.0 ms
// after its commit: this thread's recording (10.1 ms), then the workers' last parts (5.0 ms more); the encoder thread's 16.6 ms "busy" held 10.9 ms of waiting for those
// parts, so more encoder threads would not have moved it. The three workers recorded 12.6 ms each. Over 384-420's runs a frame is late by 0.3-0.5 ms on
// average while that time is under 13 ms, 1.4 at 14, 1.7 at 15, 2.2 at 16. The console's CPUs 10, 11 and 9 are the three workers' (EDEN_PS5_PAR_OWN); the fourth has 8,
// the emulated GPU thread's, idle under the direct renderer, and shares its core with the third: two workers on a core each took 4.4 us a draw, one alone 3.5, so the
// core records ~1.6 times what it did with one. In a lighter scene the workers keep up without it, and the third keeps its core to itself.
// The worker stays once made, asleep while off (cv4); its instance's memory is made with it (pw_ready1): none in a game that never gets there
static _Atomic int g_w4;   // the fourth worker takes segments
static inline int w4_on(void) { return atomic_load_explicit(&g_w4, memory_order_relaxed); }
static int pw_n(void) { const int b = pw_base(); return b == 3 && w4_on() ? 4 : b; }
// EglantinePS5 (DM_VK_CB_IDLE, above sub_begin_cmds): the worker's command buffers that stopped being used give their memory back. All on the worker's thread, which
// alone touches its pool. A slot's command buffers are given in order from the first for each submission (cbs[slot][0], [1], ...: pw_give and pw_loop_sh), so the
// worker counts its segments of a submission to know how many of them hold a recording.
// pw_cb_sweep: a slot the worker recorded nothing in for CB_IDLE_SUBS submissions releases all of its command buffers, once the GPU ran its last submission. That
// submission (ci_sub) was committed once the replay thread began a later one (g_par_sub_a), so its fence was reserved by then and any fence reserved afterwards
// (ci_mark) is past it; every part of it, the worker's too, went to the queue before its fence can be done (vka_done). One slot a call: a call is a few compares, or
// up to PW_NCB resets
static void pw_cb_sweep(pw_t *W) {
    if (!cb_idle_on()) return;
    const uint64_t subnow = atomic_load_explicit(&g_par_sub_a, memory_order_relaxed);
    for (unsigned s = 0; s < NSLOT; s++) {
        if (!W->ci_hi[s] || W->ci_sub[s] >= subnow) continue;   // nothing held, or its submission is not committed yet
        if (!W->ci_mark[s]) { W->ci_mark[s] = vka_fence_last() + 1; continue; }
        if (subnow - W->ci_sub[s] < CB_IDLE_SUBS || vka_done() < W->ci_mark[s]) continue;
        for (unsigned i = 0; i < W->ci_hi[s]; i++) cb_idle_release(W->cbs[s][i]);
        W->ci_hi[s] = 0;
        return;
    }
}
// The worker is about to record a segment of the submission sub into the slot's next command buffer. At its first segment of a submission the slot's last submission
// is done (slot_take), and every CB_IDLE_WIN such submissions the command buffers past the most one of them took, in this window or the one before, are released
static void pw_cb_used(pw_t *W, uint64_t sub, unsigned s) {
    if (W->ci_sub[s] == sub) {
        if (W->ci_n[s] < PW_NCB) W->ci_n[s]++;
        if (W->ci_n[s] > W->ci_hi[s]) W->ci_hi[s] = W->ci_n[s];
        return;
    }
    const uint8_t n = W->ci_n[s];   // what the slot's last submission took
    W->ci_sub[s] = sub; W->ci_n[s] = 1; W->ci_mark[s] = 0;
    if (!W->ci_hi[s]) W->ci_hi[s] = 1;
    if (n > W->ci_cur[s]) W->ci_cur[s] = n;
    if (++W->ci_win[s] >= CB_IDLE_WIN) {
        W->ci_win[s] = 0;
        uint8_t keep = W->ci_cur[s] > W->ci_prev[s] ? W->ci_cur[s] : W->ci_prev[s];
        if (keep < 1) keep = 1;   // (the first is recorded next)
        W->ci_prev[s] = W->ci_cur[s]; W->ci_cur[s] = 0;
        if (W->ci_hi[s] > keep && cb_idle_on()) { for (unsigned i = keep; i < W->ci_hi[s]; i++) cb_idle_release(W->cbs[s][i]); W->ci_hi[s] = keep; }
    }
    pw_cb_sweep(W);
}
int vka_par_cb(VkCommandBuffer cb) {
    if (!cb) return 0;
    for (int w = 0; w < PW_N; w++) if (cb == atomic_load_explicit(&g_pw[w].cur, memory_order_acquire)) return 1;
    return 0;
}
// ---------- EglantinePS5 (DM_VK_PW_SHARE): one queue of segments for every worker ----------
// DM_VK_PW_SHARE (read once, default 1 since 2026-12-16; 0 = off): the segments go into one queue (g_sj) that every worker takes from, in order, as soon as it is idle, instead of each
// to a worker chosen when it is given (pw_pick) with at most DM_VK_PAR_Q (1) queued for it. A worker records a segment into a command buffer of its own pool (its
// slot's, sh_ncb) and stores it in the job, which the queue's step (pw_submit's entry, or the submit list's WPART) names by its number (w = PW_SJ, gen = the number):
// the encoder reads the command buffer once the job is done (wp_cb), in the recording order as before. A segment a busy worker was given while another was idle
// waited for it; and a segment met while every worker had one was recorded here: in the 2P race start ~800 draws a frame of the ~2,000 this thread recorded
// itself (the "draws of segments met while it was busy" count), at ~3.5 us a draw beside the ~0.5 us of a given segment's state walk. With the queue such a segment
// is queued (up to DM_VK_PW_SHARE_Q, live, default 4, waiting) when the workers would be done with it no later than this thread with the submission (pw_give_sh:
// each worker's segment left, the queued segments placed on whichever would be free first, at their times a draw; par_rest), and recorded here otherwise, as before.
// Jobs a submission: at most PW_NCB (each worker's command buffers of a slot). A job's entry is given again (number + SJ_N) only once its command buffer was read
// for the queue (used); else the segment is recorded here. pw_idle, vka_par_busy and the image pins (DM_VK_IMG_PIN) take the queue's jobs as they took the workers'
static int pw_share(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_PW_SHARE", 1) > 0; return v; }   // (EglantinePS5 2026-12-16: on by default: a digging game standing 84.0 -> 86.9/88.9%, walking 99.4%; a racing game race and an adventure game unchanged; =0: off)
enum { SJ_N = 48, PW_SJ = PW_N };   // (a job entry holds a 33.5 KB state copy: 1.6 MB)
typedef struct {
    const uint8_t *from, *to; qstate snap; uint64_t sub, fence; unsigned slot; uint32_t draws;   // (written by this thread before the job is given; read-only until used)
    _Atomic uint64_t done;         // its number once recorded and its upload batch sent (0: not yet)
    _Atomic uint64_t used;         // its number once its command buffer was read for the queue: the entry may take the job SJ_N later
    _Atomic(VkCommandBuffer) cb;   // the command buffer the worker recorded it into (stored before done)
} sj_ent;
static struct {
    pthread_mutex_t mu; pthread_cond_t cv, done_cv, cv4;   // cv4: the fourth worker while DM_VK_PAR_W4 has it off
    uint64_t give, take, ndone;   // (under mu) jobs given (numbered from 1), taken by a worker, recorded
    uint64_t sub; int sub_n;      // (this thread) the submission of the last job given, and its jobs
    sj_ent j[SJ_N];
} g_sj = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER};
static uint64_t g_sh_queued, g_sh_queued_d, g_sh_busy, g_sh_busy_d, g_sh_full;   // (this thread) segments queued behind busy workers (their draws), recorded here as the workers were busy, entry not free
static void par_w4(double avg) {   // (this thread, once a frame at a submission's start: par_auto) the fourth worker on or off; avg: draws a frame
    const int was = w4_on(); int want = was;
    if (!VKA_ENV("DM_VK_PAR_W4", 1) || par_on() != 2 || !pw_share() || pw_base() != 3) want = 0;
    else if (avg > VKA_ENV("DM_VK_PAR_W4_ON", 8000)) want = 1;
    else if (avg < VKA_ENV("DM_VK_PAR_W4_OFF", 6500)) want = 0;
    g_w4_frames += (uint64_t)want;
    if (want == was) return;
    pthread_mutex_lock(&g_sj.mu); atomic_store(&g_w4, want); pthread_cond_broadcast(&g_sj.cv4); pthread_mutex_unlock(&g_sj.mu);
    static unsigned n; if (n++ < 8 || !(n % 64)) VLOG("parallel translation: the fourth worker %s at frame %llu, %.0f draws a frame (DM_VK_PAR_W4; %u changes)", want ? "on" : "off", (unsigned long long)g_frame, avg, n);
}
static void pw_wake(void) {
    for (int w = 0; w < PW_N; w++) { pthread_mutex_lock(&g_pw[w].mu); pthread_cond_broadcast(&g_pw[w].cv); pthread_mutex_unlock(&g_pw[w].mu); }
    pthread_mutex_lock(&g_sj.mu); pthread_cond_broadcast(&g_sj.cv); pthread_cond_broadcast(&g_sj.cv4); pthread_mutex_unlock(&g_sj.mu);   // (DM_VK_PW_SHARE)
}
// A worker's part (a queue step: w, gen as pw_give made it): recorded (and its upload batch sent); waited for; its command buffer, once recorded (DM_VK_PW_SHARE:
// the worker's that took it, read once per step by its consumer; cb: the step's own otherwise)
static inline int wp_ready(int w, uint64_t gen) {
    if (w == PW_SJ) return atomic_load_explicit(&g_sj.j[gen % SJ_N].done, memory_order_acquire) == gen;
    return atomic_load_explicit(&g_pw[w].done_a, memory_order_acquire) >= gen;
}
static void wp_wait(int w, uint64_t gen) {
    if (wp_ready(w, gen)) return;
    if (w == PW_SJ) { pthread_mutex_lock(&g_sj.mu); while (!wp_ready(w, gen)) pthread_cond_wait(&g_sj.done_cv, &g_sj.mu); pthread_mutex_unlock(&g_sj.mu); return; }
    pw_t *W = &g_pw[w]; pthread_mutex_lock(&W->mu); while (W->done_gen < gen) pthread_cond_wait(&W->done_cv, &W->mu); pthread_mutex_unlock(&W->mu);
}
static inline VkCommandBuffer wp_cb(int w, uint64_t gen, VkCommandBuffer cb) {
    if (w != PW_SJ) return cb;
    sj_ent *e = &g_sj.j[gen % SJ_N];
    const VkCommandBuffer c = atomic_load_explicit(&e->cb, memory_order_relaxed);   // (after wp_ready's acquire)
    atomic_store_explicit(&e->used, gen, memory_order_release);
    return c;
}
static _Atomic int g_pq_rp; static _Atomic uint64_t g_pq_kicks;   // (DM_VK_PW_DEFER, below pw_drain_batch)
// A worker records the segment [from, to) from the state c into cb (its instance's submission started at its first segment of sub, DM_VK_PW_LAZY): its time (ns),
// lz its instance start's (left out of its time a draw)
static uint64_t pw_record(int wi, pw_t *W, const uint8_t *from, const uint8_t *to, qstate *c, VkCommandBuffer cb, uint64_t sub, unsigned slot, uint32_t jd, uint64_t tb, uint64_t *lz) {
    const uint64_t cpu0 = pw_cpu_ns();   // (EglantinePS5: the segment's CPU time, two system calls a segment)
    pw_cb_used(W, sub, slot % NSLOT);   // (EglantinePS5, DM_VK_CB_IDLE: before cb is recorded)
    atomic_store_explicit(&W->cur, cb, memory_order_release);
    vk.vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkBeginCommandBuffer(cb, &bi);
    if (pw_lazy() && sub != W->sub_begun) {   // its first segment of this submission: the instance starts it (par_sub_begin)
        const uint64_t tl = now_ns(); W->sub_begun = sub; g_pinst[wi + 1].sub_begin(cb, slot); *lz = now_ns() - tl; g_pwt_lazy_ns[wi] += *lz; g_pwt_lazy_n[wi]++; }
    g_pinst[wi + 1].cb_switch(cb); g_seg_cb[wi + 1] = cb;   // (DM_VK_PAR_PASS: the segment's clears and barriers, pure_rec)
    if (state0_fast()) walk_fast(from, to, c, wi + 1, 1); else for (const uint8_t *r = from; r < to; ) { op_hdr h; memcpy(&h, r, sizeof h); pure_rec(r, c, wi + 1, 1); r += h.size; }   // (DM_VK_STATE0_FAST)
    g_pinst[wi + 1].rp_end(); g_pinst[wi + 1].dyn_inv(); idraws_flush(wi + 1);   // (DM_VK_PW_DRAWS_LOCAL)
    vk.vkEndCommandBuffer(cb);
    atomic_store_explicit(&W->cur, VK_NULL_HANDLE, memory_order_release);
    const uint64_t tr = now_ns() - tb;
    { const uint64_t cpu1 = pw_cpu_ns(); if (cpu0 && cpu1 > cpu0) g_pwt_cpu[wi] += cpu1 - cpu0; }
    { g_pwt_busy[wi] += tr; g_pwt_draws[wi] += jd;
      if (atomic_load_explicit(&g_par_sub_a, memory_order_relaxed) != sub) { g_pwt_ovl_ns[wi] += tr; g_pwt_ovl_draws[wi] += jd; } }   // (the replay began a later submission meanwhile)
    // EglantinePS5: the upload batch (the first contents of images the segment made) to the queue here, before the segment counts as done: the encoder submits the
    // part only after that (pw_drain), so the queue still runs the batch first. Was the encoder's, in pw_drain: it waited there for the batch lock while the replay
    // thread held it making the next submission's images (DM_VK_ASYNC_COMMIT)
    vka_up_flush();
    return tr;
}
static void pw_done_kicks(void) {   // (a worker) its segment counts as done
    ftl_worker(vka_t_fence, now_ns());   // (DM_VK_FTL)
    atomic_thread_fence(memory_order_seq_cst);   // (DM_VK_PW_DEFER: the done mark before the deferred count is read; pw_defer adds to it before it reads the marks)
    if (atomic_load_explicit(&g_pq_rp, memory_order_relaxed)) { atomic_fetch_add_explicit(&g_pq_kicks, 1, memory_order_relaxed); vka_enc_kick(); }   // (the encoder may sleep with a part behind this one)
    if (atomic_load_explicit(&g_sl_kick, memory_order_relaxed)) sl_kick();   // (DM_VK_SUBMIT_LIST: the encoder, or the submit thread, may sleep with this part at the list's head)
}
static void pw_loop_sh(int wi) {   // (DM_VK_PW_SHARE) the worker takes the shared queue's jobs in order
    pw_t *W = &g_pw[wi];
    for (;;) {
        pthread_mutex_lock(&g_sj.mu);
        // (DM_VK_PAR_W4: off, the fourth sleeps apart, where no segment's signal can be spent on it; one already asleep on cv takes the segment it is woken for)
        while (wi == 3 && pw_n() < 4 && !vka_leaving()) pthread_cond_wait(&g_sj.cv4, &g_sj.mu);
        while (g_sj.take == g_sj.give && !vka_leaving()) pthread_cond_wait(&g_sj.cv, &g_sj.mu);
        if (vka_leaving()) { pthread_mutex_unlock(&g_sj.mu); break; }
        const uint64_t gen = ++g_sj.take; sj_ent *j = &g_sj.j[gen % SJ_N];
        const uint64_t tb = now_ns(); W->t_cur = tb; W->sh_cur = j->draws;
        pthread_mutex_unlock(&g_sj.mu);
        const uint8_t *from = j->from, *to = j->to; const uint64_t sub = j->sub; const unsigned slot = j->slot; const uint32_t jd = j->draws;
        qstate c = j->snap;   // (the entry stays as given until its command buffer is read for the queue, after done)
        vka_t_fence = j->fence;   // (EglantinePS5: what this segment's lookups record for, vka_tex.c DM_VK_IMG_CHECK)
        const unsigned s = slot % NSLOT;
        if (W->sh_sub[s] != sub) { W->sh_sub[s] = sub; W->sh_ncb[s] = 0; }   // (the slot's last submission is done: slot_take; every part of it with it)
        VkCommandBuffer cb = pw_cb_take(W->pool, &W->cbs[s][W->sh_ncb[s]++ % PW_NCB], &g_cbi_made);   // (at most PW_NCB jobs a submission: pw_give_sh)
        uint64_t lz = 0;
        const uint64_t tr = pw_record(wi, W, from, to, &c, cb, sub, slot, jd, tb, &lz);
        atomic_store_explicit(&j->cb, cb, memory_order_relaxed);
        pthread_mutex_lock(&W->mu); W->jobs++;
        if (jd && tr > lz) { const double x = (double)(tr - lz) / (double)jd; W->upd = W->upd > 0 ? W->upd + (x - W->upd) * 0.25 : x; }   // (DM_VK_PAR_BAL: pw_give_sh)
        const double upd = W->upd; pthread_mutex_unlock(&W->mu);
        pthread_mutex_lock(&g_sj.mu);
        g_sj.ndone++; W->t_cur = 0; W->sh_cur = 0; W->sh_upd = upd;
        atomic_store_explicit(&j->done, gen, memory_order_release); pthread_cond_broadcast(&g_sj.done_cv);
        pthread_mutex_unlock(&g_sj.mu);
        pw_done_kicks();
    }
}
static void *pw_main(void *a) {
    int wi = (int)(intptr_t)a; pw_t *W = &g_pw[wi];
    pthread_setname_np(pthread_self(), wi == 3 ? "vk-par4" : wi == 2 ? "vk-par3" : wi ? "vk-par2" : "vk-par"); vka_t_par_worker = 1;
    { void vka_pso_thread_nodisk(void); vka_pso_thread_nodisk(); }   // (EglantinePS5, DM_VK_PSO_NODISK: a worker's pipeline cache lookups stay off Mesa's disk cache, vka_pso.c)
    {   // Its own CPU (DM_VK_PAR_CPU0..2, default 10, 11, 8; -1 = the inherited mask): the replay's threads share CPUs 5, 7 and 12 (5 and 7 the SMT siblings of guest
        // cores), so workers left there take turns with the replay and the encoder (3 workers: each 25-50 ms a frame recording, on core 12-23% of it); 10/11 (the GPU
        // back end's core, unused with the direct renderer) and 8 are idle
        static const int def[PW_N] = {10, 11, 8, 9}; char k[24]; snprintf(k, sizeof k, "DM_VK_PAR_CPU%d", wi);
        const char *ev = getenv(k); int c = ev && *ev ? atoi(ev) : def[wi % PW_N];   // (not VKA_ENV: it keeps one value per call site)
        if (c >= 0 && c < 32) { cpu_set_t cs; CPU_ZERO(&cs); CPU_SET(c, &cs);
            if (sched_setaffinity(0, sizeof cs, &cs)) VRED("parallel translation: worker %d not placed on CPU %d: errno %d", wi, c, errno);
#if defined(__PROSPERO__)
            // PS5 (EglantinePS5): sched_setaffinity does nothing there (shim/ps5/posix.h): the port places a thread by its name, on the CPUs every secondary
            // thread shares (5, 7 and 12) unless EDEN_PS5_PAR_OWN=1 or EDEN_PS5_PLACE names vk-par / vk-par2 / vk-par3 / vk-par4 (headless/performance.cpp PlaceSecondary).
            // The line said "worker N on CPU 10 / 11 / 8" on the console, where none of them ran
            else VLOG("parallel translation: worker %d placed by the port by its thread name (DM_VK_PAR_CPU%d = %d is not applied on the console; stderr: EDEN_WORKER_PLACED name=vk-par...)", wi, wi, c); }
#else
            else VLOG("parallel translation: worker %d on CPU %d", wi, c); }
#endif
    }
    if (pw_share()) { pw_loop_sh(wi); return NULL; }   // (EglantinePS5, DM_VK_PW_SHARE)
    for (;;) {
        pthread_mutex_lock(&W->mu); while (!W->jn && !W->ci_poke && !vka_leaving()) pthread_cond_wait(&W->cv, &W->mu);
        if (vka_leaving()) { pthread_mutex_unlock(&W->mu); break; }
        if (W->ci_poke) {   // (EglantinePS5, DM_VK_CB_IDLE: asked by pw_slot; with a segment waiting, pw_cb_used looks)
            W->ci_poke = 0;
            if (!W->jn) { pthread_mutex_unlock(&W->mu); pw_cb_sweep(W); continue; }
        }
        const pw_job *j = &W->jq[W->jh];   // (stays in the queue until done: pw_give does not reuse a slot the worker reads)
        const uint8_t *from = j->from, *to = j->to; qstate c = j->snap; VkCommandBuffer cb = j->cb; uint64_t gen = j->gen, sub = j->sub; unsigned slot = j->slot; const uint32_t jd = j->draws;
        vka_t_fence = j->fence;   // (EglantinePS5: what this segment's lookups record for, vka_tex.c DM_VK_IMG_CHECK)
        uint64_t tb = now_ns(), lz = 0;   // lz: its instance start's time (DM_VK_PW_LAZY), left out of upd
        W->t_cur = tb;   // (DM_VK_PAR_BAL: pw_pick)
        pthread_mutex_unlock(&W->mu);
        const uint64_t tr = pw_record(wi, W, from, to, &c, cb, sub, slot, jd, tb, &lz);
        pthread_mutex_lock(&W->mu); W->qdraws -= W->jq[W->jh].draws; W->jh = (W->jh + 1) % PW_JQ; W->jn--; W->done_gen = gen;
        W->t_cur = 0;
        if (jd && tr > lz) { const double x = (double)(tr - lz) / (double)jd; W->upd = W->upd > 0 ? W->upd + (x - W->upd) * 0.25 : x; }   // (DM_VK_PAR_BAL: pw_pick)
        atomic_store_explicit(&W->done_a, gen, memory_order_release); pthread_cond_broadcast(&W->done_cv); pthread_mutex_unlock(&W->mu);
        pw_done_kicks();
    }
    return NULL;
}
static int pw_ready1(int wi) {   // worker wi and its pool, made at the first segment (this thread)
    pw_t *W = &g_pw[wi];
    if (W->up) return 1;
    if (W->failed) return 0;
    W->failed = 1;
    { int vka_tmemo_i4_make(void); if (wi == 3 && !vka_tmemo_i4_make()) { VRED("parallel translation: no texture memo for worker %d", wi); return 0; } }   // (vka_tex.c)
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
    if (vk.vkCreateCommandPool(V.dev, &pi, NULL, &W->pool)) { VRED("parallel translation: no command pool for worker %d", wi); return 0; }
    const unsigned first = pw_cbs_first(pw_share(), PW_NCB);   // (EglantinePS5, vka_pw_cbs.h: the others when a submission first needs them)
    for (int s = 0; s < NSLOT; s++) if (!pw_cbs_make(W->pool, W->cbs[s], first)) { VRED("parallel translation: no command buffers for worker %d", wi); return 0; }
    atomic_fetch_add_explicit(&g_cbi_made, (uint64_t)NSLOT * first, memory_order_relaxed);   // (EglantinePS5: the EDEN_HOST_TABLES line)
    if (vka_thread(pw_main, (void *)(intptr_t)wi, pw_wake)) { VRED("parallel translation: no worker thread %d", wi); return 0; }
    W->failed = 0, W->up = 1, VLOG("parallel translation: worker thread %d up (DM_VK_PAR=2, %d workers)", wi, pw_n());
    return 1;
}
static void pw_idle(void) {   // every worker's last segment recorded
    uint64_t t0 = now_ns();
    for (int w = 0; w < PW_N; w++) {
        pw_t *W = &g_pw[w]; if (!W->up) continue;
        pthread_mutex_lock(&W->mu); while (W->done_gen < W->gen) pthread_cond_wait(&W->done_cv, &W->mu); pthread_mutex_unlock(&W->mu);
    }
    if (pw_share()) { pthread_mutex_lock(&g_sj.mu); while (g_sj.ndone < g_sj.give) pthread_cond_wait(&g_sj.done_cv, &g_sj.mu); pthread_mutex_unlock(&g_sj.mu); }   // (DM_VK_PW_SHARE)
    const uint64_t dt = now_ns() - t0;
    g_pwt_idle += dt;
    vka_hitch_leaf(VKA_H_QUIESCE, dt, 0);   // (EglantinePS5: the hitch report, vka.h)
}
// EglantinePS5 (DM_VK_IMG_PIN, see g_rp_th): a worker has a segment queued or recording; any thread (each worker's state under its lock)
int vka_par_busy(void) {
    for (int w = 0; w < PW_N; w++) {
        pw_t *W = &g_pw[w]; if (!W->up) continue;
        pthread_mutex_lock(&W->mu); const int b = W->done_gen < W->gen; pthread_mutex_unlock(&W->mu);
        if (b) return 1;
    }
    if (pw_share()) { pthread_mutex_lock(&g_sj.mu); const int b = g_sj.ndone < g_sj.give; pthread_mutex_unlock(&g_sj.mu); if (b) return 1; }   // (DM_VK_PW_SHARE)
    return 0;
}
static int img_pin_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_IMG_PIN", 1) != 0; return v; }
// Before this thread remakes an image in place (vka_tex.c: unscale, storage upgrade, memory of its own, an ASTC block size, a sparse rebase): the workers' segments
// recorded first. Only on the replay thread and never with the table lock, an upload batch or nvn_pool_use held (the workers take them); elsewhere nothing.
// vka_par_pin_wanted: vka_par_quiesce would wait now (any lock may be held: each worker's own only is taken). Not busy stays not busy until this thread gives a
// segment (pw_give), so a step that found it 0 needs no wait for what it does before then. vka_par_quiesce: 1 = it waited (g_pin_waits)
int vka_par_pin_wanted(void) { return !vka_t_par_worker && g_rp_th_set && pthread_equal(pthread_self(), g_rp_th) && img_pin_on() && vka_par_busy(); }
int vka_par_quiesce(const char *why) {
    if (!vka_par_pin_wanted()) return 0;
    vka_tex_jobs_finish();   // (EglantinePS5, DM_VK_UPLOAD_DEFER: this thread keeps nvn_pool_use while bytes are put off, and the workers may want it)
    pw_idle();
    if (g_pin_waits++ < 8) VLOG("image remade in place or let go of (%s) while DM_VK_PAR worker segments were queued: waited for them first (DM_VK_IMG_PIN; %llu so far)", why, (unsigned long long)g_pin_waits);
    return 1;
}
static void pw_slot(unsigned slot) {   // (the slot's last submission is done: its buffers are free)
    for (int w = 0; w < PW_N; w++) { g_pw[w].slot = (int)(slot % NSLOT); g_pw[w].ncb = 0; }
    // EglantinePS5 (DM_VK_CB_IDLE): every CB_IDLE_SUBS submissions a worker with no segment waiting is woken to look at its slots (pw_cb_sweep): one that gets no
    // segments any more (a lighter scene) would keep what its command buffers last recorded. (With DM_VK_PW_SHARE the workers wait elsewhere and look at each
    // submission they take a segment of)
    static unsigned n;
    if (++n % CB_IDLE_SUBS || !cb_idle_on()) return;
    for (int w = 0; w < PW_N; w++) {
        pw_t *W = &g_pw[w]; if (!W->up) continue;
        pthread_mutex_lock(&W->mu); W->ci_poke = 1; pthread_cond_broadcast(&W->cv); pthread_mutex_unlock(&W->mu);
    }
}
static uint64_t pw_jobs(void) { uint64_t n = 0; for (int w = 0; w < PW_N; w++) n += g_pw[w].jobs; return n; }
static uint64_t pw_here(void) { return PW.draws_here; }
static void pw_stats(uint64_t *jobs, double *upd) {   // (this thread) per worker: the segments given it, its time a draw (ns, DM_VK_PAR_BAL)
    for (int w = 0; w < 3; w++) { pw_t *W = &g_pw[w]; jobs[w] = W->jobs; pthread_mutex_lock(&W->mu); upd[w] = W->upd; pthread_mutex_unlock(&W->mu); }
}
static int pw_qmax(void) { static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_PAR_Q", 1); if (v < 1) v = 1; if (v > PW_JQ) v = PW_JQ; } return v; }
// EglantinePS5 (DM_VK_PAR_BAL, live, default 1; 0 = as before): a segment goes to the worker that would be done with it first: its draws queued and the segment's at
// its own recording time a draw (upd: the workers differ 2x, by their CPU and by what the others on its core do), less what it already spent on the segment it
// records. Was the one with the fewest draws queued, the first on a tie: with DM_VK_PAR_Q=1 an idle worker has none, so the first idle one took it however slow
// (2P race start: 1259 + 757 + 500 draws a frame at 7.2 / 6.3 / 3.8 us). 2 = as 1, and a worker whose queue is full (DM_VK_PAR_Q) may take one segment more when
// it would be done with it before this thread would be with the submission (par_rest) and the segment (pw_give); else the segment is recorded here, as before
static int pw_bal(void) { const int v = VKA_ENV("DM_VK_PAR_BAL", 1); return v < 0 ? 0 : v; }
static double pw_here_ns(void) { const int v = VKA_ENV("DM_VK_PAR_HERE_NS", 3500); return v < 1 ? 1.0 : (double)v; }   // this thread's time a draw it records itself (estimate, ns)
static double pw_est(const pw_t *W, uint64_t now, int draws) {   // (under W->mu) ns from now until W would have recorded its queue and draws more
    const double u = W->upd > 0 ? W->upd : 2.0 * pw_here_ns();   // (no segment done yet: about twice this thread's time a draw)
    double left = (double)W->qdraws * u;
    if (W->t_cur && now > W->t_cur) left -= (double)(now - W->t_cur);
    if (left < 0) left = 0;
    return left + (double)draws * u;
}
// The worker with the fewest draws queued (EglantinePS5: was the shortest queue; segments differ 10x in size) whose queue is not full and has a command buffer left; -1 = none.
// DM_VK_PAR_BAL: the one that would be done first (fin: when, ns from now); over (DM_VK_PAR_BAL=2): the one that would be done first of those with a full queue that may
// take one more (fo: when; -1 = none)
static int pw_pick(int draws, double *fin, int *over, double *fo) {
    int best = -1, bo = -1; uint64_t bd = UINT64_MAX; double bf = 0, bof = 0;
    const int bal = pw_bal(), qm = pw_qmax(), qx = bal >= 2 && qm < PW_JQ ? qm + 1 : qm;
    const uint64_t now = bal ? now_ns() : 0;
    for (int w = 0; w < pw_n(); w++) {
        pw_t *W = &g_pw[w];
        if (!pw_ready1(w) || W->ncb >= PW_NCB) continue;
        pthread_mutex_lock(&W->mu); int n = W->jn; uint64_t d = W->qdraws; const double f = bal ? pw_est(W, now, draws) : 0; pthread_mutex_unlock(&W->mu);
        if (!bal) { if (n < qm && d < bd) { bd = d; best = w; } continue; }
        if (n < qm) { if (best < 0 || f < bf) { bf = f; best = w; } }
        else if (n < qx) { if (bo < 0 || f < bof) { bof = f; bo = w; } }
    }
    *fin = bf; *over = bo; *fo = bof;
    return best;
}
typedef struct { uint64_t gen; VkCommandBuffer cb; int queue, w, rp; } pw_sub_arg;   // rp (EglantinePS5, DM_VK_PW_DEFER): a part of the replay thread's, ended (gen, w unused)
// The worker parts waiting to go to the queue, in recording order: queued by the encoder thread at the record's place (pw_submit: no wait there, the encoder
// goes on recording this thread's next part), sent before the next part of this thread goes (submit_part -> pw_drain), each once the worker recorded it and sent
// the upload batch (its first contents: pw_main). (EglantinePS5, DM_VK_PW_DEFER: with them the parts of this thread queued behind one not recorded yet, pw_defer)
enum { PWQ_N = 192 };
static struct { pw_sub_arg q[PWQ_N]; int n; pthread_mutex_t mu; } g_pwq = {.mu = PTHREAD_MUTEX_INITIALIZER};
// EglantinePS5 (DM_VK_PW_DEFER, live, default 0; 1 = on): a part of this thread's that would go to the queue (submit_part, on the encoder thread: a part ended at a
// worker hand-over or at DM_VK_CHUNK) while a worker's part before it is not recorded yet no longer makes the encoder thread wait for that worker: the part is queued
// behind it in g_pwq, in order, the parts before it that are ready go now, and the encoder goes on with the calls of the parts after it. Whatever is queued goes as
// soon as it is ready: the encoder looks between its records (vka_pw_poll, vka_enc.c) and a worker that finishes a segment wakes it if it sleeps; the submission's end
// (a part with a fence, waits or signals) waits for every one as before and takes them with it in one submit (DM_VK_PW_BATCH). The queue's order is the recording
// order, as before. In the 2P race start the encoder thread waited 6.7-7.4 ms a frame for the workers (of its 14 ms busy) while the replay thread's calls for the
// parts after that worker's piled up in its ring: they were recorded only after the wait, so the submission's end (its fence, which the next window acquire waits
// for) reached the queue that much after the last worker's part. Only with the asynchronous commit (every drain of g_pwq then on the encoder thread), one Vulkan
// queue, and on the encoder thread
static int pw_defer_on(void) { return VKA_ENV("DM_VK_PW_DEFER", 0) > 0; }
__thread int vka_t_enc;   // (the calling thread is the encoder thread: vka_enc.c enc_main)
static _Atomic int g_pq_rp;   // parts of this thread's queued in g_pwq (deferred)
static _Atomic int g_pq_hw = -1; static _Atomic uint64_t g_pq_hgen;   // g_pwq's head: its worker (-1: none, or a part of this thread's), its job: the encoder's look without the lock
static _Atomic uint64_t g_pq_def, g_pq_sends, g_pq_sent, g_pq_kicks;   // (counters) parts deferred; sends of ready parts between records, their parts; workers' wakes
static void pwq_head(void) {   // (under g_pwq.mu) the head noted
    if (g_pwq.n && !g_pwq.q[0].rp) { atomic_store_explicit(&g_pq_hgen, g_pwq.q[0].gen, memory_order_relaxed); atomic_store_explicit(&g_pq_hw, g_pwq.q[0].w, memory_order_release); }
    else atomic_store_explicit(&g_pq_hw, -1, memory_order_release);
}
static pw_sub_arg pwq_pop(void) {   // (under g_pwq.mu, n > 0)
    pw_sub_arg s = g_pwq.q[0]; memmove(g_pwq.q, g_pwq.q + 1, (size_t)(--g_pwq.n) * sizeof s);
    if (s.rp) atomic_fetch_sub_explicit(&g_pq_rp, 1, memory_order_relaxed);
    pwq_head();
    return s;
}
static inline int pwq_ready(const pw_sub_arg *s) { return s->rp || wp_ready(s->w, s->gen); }
static void pw_submit(const void *a) {
    pw_sub_arg s; memcpy(&s, a, sizeof s);
    pthread_mutex_lock(&g_pwq.mu);
    if (g_pwq.n >= PWQ_N - 1) { pthread_mutex_unlock(&g_pwq.mu); pw_drain(); pthread_mutex_lock(&g_pwq.mu); }
    g_pwq.q[g_pwq.n++] = s;
    if (g_pwq.n == 1) pwq_head();
    pthread_mutex_unlock(&g_pwq.mu);
}
static void pw_drain(void) {
    for (;;) {
        pthread_mutex_lock(&g_pwq.mu);
        if (!g_pwq.n) { pthread_mutex_unlock(&g_pwq.mu); return; }
        pw_sub_arg s = pwq_pop();
        pthread_mutex_unlock(&g_pwq.mu);
        if (!s.rp) {
            uint64_t t0 = now_ns();
            wp_wait(s.w, s.gen);   // (EglantinePS5: DM_VK_PW_SHARE's jobs too)
            g_pwt_drain += now_ns() - t0;
        }
        part_sync none; memset(&none, 0, sizeof none);
        VkResult r = submit_raw(s.queue, s.rp ? s.cb : wp_cb(s.w, s.gen, s.cb), 0, &none);
        if (r && !vka_stopping()) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("parallel translation: the worker's part: %d", r); }
    }
}
static void pw_send(int queue, int n, VkCommandBuffer *cbs) {   // n parts in one submit (no fence)
    const uint64_t t0 = now_ns();
    const VkResult r = vka_submit_qn(queue, (uint32_t)n, cbs, 0);
    atomic_fetch_add_explicit(&g_sraw_ns, now_ns() - t0, memory_order_relaxed); atomic_fetch_add_explicit(&g_sraw_n, 1, memory_order_relaxed);
    if (n > 1) { atomic_fetch_add_explicit(&g_sbatch_n, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_sbatch_parts, (uint64_t)n, memory_order_relaxed); }
    if (r && !vka_stopping()) { static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 4) VRED("parallel translation: %d worker parts in one submit: %d", n, r); }
}
// EglantinePS5 (DM_VK_PW_BATCH: submit_part) pw_drain gathering the worker parts instead of a submit each: each one, once its worker recorded it, goes into cbs (at
// most max); one whose worker is not done yet, one on another queue than queue, or one past max first sends those gathered (one submit) and is then gathered in
// their place. Returns how many are left in cbs, for the caller's submit with its part; 0 = none (every worker part before it is on the queue). (DM_VK_PW_DEFER:
// the parts of this thread's queued among them are ready, and go in their place)
static int pw_drain_batch(VkCommandBuffer *cbs, int max, int queue) {
    int n = 0, nq = queue;
    for (;;) {
        pthread_mutex_lock(&g_pwq.mu);
        if (!g_pwq.n) { pthread_mutex_unlock(&g_pwq.mu); break; }
        pw_sub_arg s = pwq_pop();
        pthread_mutex_unlock(&g_pwq.mu);
        const int done = s.rp || wp_ready(s.w, s.gen);   // (EglantinePS5: DM_VK_PW_SHARE's jobs too)
        if (n && (!done || s.queue != nq || n == max)) { pw_send(nq, n, cbs); n = 0; }   // (what was gathered goes now: the GPU does not wait for this one's worker, nor for another queue's)
        if (!done) {
            const uint64_t t0 = now_ns();
            wp_wait(s.w, s.gen);
            g_pwt_drain += now_ns() - t0;
        }
        nq = s.queue; cbs[n++] = s.rp ? s.cb : wp_cb(s.w, s.gen, s.cb);
    }
    if (n && nq != queue) { pw_send(nq, n, cbs); n = 0; }   // (the part goes to another queue: these by themselves)
    return n;
}
// (the encoder thread, DM_VK_PW_DEFER) the parts at g_pwq's head that are ready, in order up to the first worker's part not recorded yet, to the queue (a submit each
// 32). Every drain of g_pwq is the encoder thread's while parts are deferred (the asynchronous commit), and the lock is held through the submits: none goes ahead
static int pw_send_ready(void) {
    enum { NB = 32 };
    VkCommandBuffer cbs[NB]; int sent = 0;
    pthread_mutex_lock(&g_pwq.mu);
    for (;;) {
        int n = 0, queue = 0;
        while (g_pwq.n && n < NB && pwq_ready(&g_pwq.q[0]) && (!n || g_pwq.q[0].queue == queue)) { queue = g_pwq.q[0].queue; const pw_sub_arg x = pwq_pop(); cbs[n++] = x.rp ? x.cb : wp_cb(x.w, x.gen, x.cb); }
        if (!n) break;
        pw_send(queue, n, cbs); sent += n;
    }
    pthread_mutex_unlock(&g_pwq.mu);
    return sent;
}
// 1 = cb (a part of this thread's, ended, without a fence, waits or signals) was queued behind a worker's part not recorded yet, and the parts before that one went;
// 0 = none blocks it (or DM_VK_PW_DEFER is off): the caller sends it with the parts before it, as before
static int pw_defer(VkCommandBuffer cb, int queue) {
    if (!vka_t_enc || !vka_async_sub || V.multi || !pw_defer_on()) return 0;
    pthread_mutex_lock(&g_pwq.mu);
    int blocked = 0;
    for (int i = 0; i < g_pwq.n && !blocked; i++) blocked = !pwq_ready(&g_pwq.q[i]) || g_pwq.q[i].queue != queue;
    if (!blocked || g_pwq.n >= PWQ_N - 2) { pthread_mutex_unlock(&g_pwq.mu); return 0; }
    g_pwq.q[g_pwq.n++] = (pw_sub_arg){0, cb, queue, 0, 1};
    atomic_fetch_add(&g_pq_rp, 1);   // (seq_cst: before the workers' done marks are read again, pw_send_ready; a worker reads it after storing its own, pw_main)
    atomic_fetch_add_explicit(&g_pq_def, 1, memory_order_relaxed);
    pthread_mutex_unlock(&g_pwq.mu);
    pw_send_ready();
    return 1;
}
// (vka_enc.c, the encoder thread, between records and before it sleeps) a deferred part may go now: g_pwq's head is ready
int vka_pw_poll_ready(void) {
    if (!atomic_load_explicit(&g_pq_rp, memory_order_relaxed)) return 0;
    const int w = atomic_load_explicit(&g_pq_hw, memory_order_acquire);
    if (w < 0) return 1;   // (a part of this thread's at the head: ready)
    return wp_ready(w, atomic_load_explicit(&g_pq_hgen, memory_order_relaxed));
}
void vka_pw_poll(void) {
    if (!vka_pw_poll_ready()) return;
    const int n = pw_send_ready();
    if (n) { atomic_fetch_add_explicit(&g_pq_sends, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_pq_sent, (uint64_t)n, memory_order_relaxed); }
}
static void ftl_defer_stats(double fr, char *b, size_t n) {   // (the frame timeline's line) per frame since the last line
    static uint64_t l[4]; const uint64_t v[4] = {atomic_load(&g_pq_def), atomic_load(&g_pq_sends), atomic_load(&g_pq_sent), atomic_load(&g_pq_kicks)};
    int k = snprintf(b, n, "; DM_VK_PW_DEFER=%d: parts queued behind a worker's part %.1f a frame, sends between records %.1f (%.1f parts), workers' wakes of the encoder %.1f",
                     pw_defer_on(), (v[0] - l[0]) / fr, (v[1] - l[1]) / fr, (v[2] - l[2]) / fr, (v[3] - l[3]) / fr);
    memcpy(l, v, sizeof l);
    // EglantinePS5 (DM_VK_PW_SHARE, DM_VK_PAR_TAILCUT): the draws a frame, by who recorded them, and why runs stayed here (this thread's counters, read on it)
    static uint64_t m[18];
    const uint64_t u[18] = {g_stat_draws, atomic_load(&g_pwt_draws[0]) + atomic_load(&g_pwt_draws[1]) + atomic_load(&g_pwt_draws[2]) + atomic_load(&g_pwt_draws[3]), g_par_draws, PW.draws_here, g_pw_tail_d,
                            g_sh_busy_d, g_sh_queued, g_sh_queued_d, g_sh_full, g_par_tcut, g_par_tcut_d, g_par_runs,
                            g_own_lvl[1], g_own_lvl[2], g_own_lvl[3], g_own_lvl[4], g_small_d, g_par_small};
    if (k > 0 && (size_t)k < n) {
        const double dw = (double)(u[1] - m[1]);
        snprintf(b + k, n - (size_t)k, "; worker share (DM_VK_PW_SHARE=%d, DM_VK_PAR_TAILCUT=%d), a frame: draws %.0f, by the workers %.0f, here %.0f; runs given %.1f (%.0f draws); "
                 "runs not given %.0f draws (each walk level that met them), of them kept near the end %.0f, the workers busy (shared queue) %.0f; queued behind busy workers %.2f "
                 "segments (%.0f draws); queue entry not free %.2f; runs cut smaller near the end %.2f (%.0f draws), the workers' mean time a draw %.2f us; "
                 "this thread's own draws by their list's walk level 1: %.0f, 2: %.0f, 3: %.0f, deeper: %.0f; runs too small %.1f (%.0f draws, each level that scanned them)",
                 pw_share(), VKA_ENV("DM_VK_PAR_TAILCUT", 0), (u[0] - m[0]) / fr, dw / fr, ((double)(u[0] - m[0]) - dw) / fr, (u[11] - m[11]) / fr, (u[2] - m[2]) / fr,
                 (u[3] - m[3]) / fr, (u[4] - m[4]) / fr, (u[5] - m[5]) / fr, (u[6] - m[6]) / fr, (u[7] - m[7]) / fr, (u[8] - m[8]) / fr, (u[9] - m[9]) / fr, (u[10] - m[10]) / fr,
                 g_pw_umean / 1e3, (u[12] - m[12]) / fr, (u[13] - m[13]) / fr, (u[14] - m[14]) / fr, (u[15] - m[15]) / fr, (u[17] - m[17]) / fr, (u[16] - m[16]) / fr);
    }
    memcpy(m, u, sizeof m);
}
// ---------- EglantinePS5 (DM_VK_SUBMIT_LIST): the list's steps to the queue, on the encoder thread (the list: above chunk) ----------
static int sl_ready(sl_ent *e) {   // the step can go now
    if (e->kind == SL_WPART) return wp_ready(e->w, e->gen);   // (recorded and its upload batch sent: pw_main; EglantinePS5: DM_VK_PW_SHARE's jobs too)
    if (e->kind == SL_CALL) return 1;
    return atomic_load_explicit(&e->ready, memory_order_acquire);
}
// (the list's consumer) a WPART's command buffer, once ready: a DM_VK_PW_SHARE job's read from it once (its entry may be given again then), kept in the step
static VkCommandBuffer sl_wcb(sl_ent *e) { if (!e->cb) e->cb = wp_cb(e->w, e->gen, e->cb); return e->cb; }
static void sl_run(sl_ent *e) {
    switch (e->kind) {
    case SL_PART: {   // (part_submit's submit)
        VkResult r = e->r; if (!r) r = submit_raw(e->queue, e->cb, e->fence, &e->sy);
        if (r && !vka_stopping()) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("part of a submission: %d", r); }
        if (e->fence) commit_queued(e->fence, r, e->ops, e->n);   // (EglantinePS5, DM_VK_SYNC_SPLIT: a fence sync's own fence)
        break; }
    case SL_WPART: {   // (pw_drain's)
        part_sync none; memset(&none, 0, sizeof none);
        VkResult r = submit_raw(e->queue, sl_wcb(e), 0, &none);
        if (r && !vka_stopping()) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("parallel translation: the worker's part: %d", r); }
        break; }
    case SL_COMMIT: {   // (commit_async's)
        VkResult r = e->r; if (!r) r = submit_raw(e->queue, e->cb, e->fence, &e->sy);
        commit_queued(e->fence, r, e->ops, e->n);
        break; }
    case SL_CALL: e->fn(e->heap ? e->heap : (void *)e->arg); free(e->heap); e->heap = NULL; break;
    default: break;
    }
}
// EglantinePS5 (DM_VK_SUBMIT_BATCH=n, live, default 1 = each step its own submit; 2..16): up to n steps that follow one another from the list's head, all ready,
// go to the queue in one vkQueueSubmit, their command buffers in the list's order (the queue runs them in that order, as it ran the submits). A submit on the
// console is the driver's copy and cache flush of the words and one sceAgcDriverSubmitDcb, in which the thread sleeps ~0.1 ms whatever the part's size, and steps
// become ready in groups: a worker's part is often the last of three to be recorded (the part after it and the submission's end wait behind it), so the fence went
// to the queue two submits after its last part was ready. A step joins a batch when it is a part, a worker's part or a submission's end on the same queue with no
// waits and no signals of its own (there are none with one queue) and its command buffer ended well; a step with a fence (a fence sync's part, DM_VK_SYNC_SPLIT, or
// the submission's end) closes the batch, which signals that fence. Calls (a present's fill, a CPU fence) are never part of one. Returns the steps sent (0: none,
// the head step goes by itself, sl_run)
static uint64_t sl_batch(uint64_t h, uint64_t t) {
    int max = VKA_ENV("DM_VK_SUBMIT_BATCH", 1); if (max > 16) max = 16;
    if (max < 2 || t - h < 2) return 0;
    VkCommandBuffer cbs[16]; int n = 0, queue = 0; sl_ent *last = NULL;
    for (uint64_t i = h; i < t && n < max; i++) {
        sl_ent *e = &g_sl[i % SL_N];
        if (e->kind != SL_PART && e->kind != SL_WPART && e->kind != SL_COMMIT) break;
        if (!sl_ready(e)) break;
        if (e->kind != SL_WPART && (e->r || e->sy.nw || e->sy.ns)) break;   // (a worker's part has neither: sl_run)
        if (n && e->queue != queue) break;
        queue = e->queue; cbs[n++] = e->kind == SL_WPART ? sl_wcb(e) : e->cb; last = e;
        if (e->kind == SL_COMMIT || (e->kind == SL_PART && e->fence)) break;   // (its fence is the batch's signal)
    }
    if (n < 2) return 0;
    const uint64_t fence = last->kind == SL_WPART ? 0 : last->fence;
    const uint64_t t0 = now_ns();
    if (fence) ftl_s(fence, t0);   // (DM_VK_FTL)
    const VkResult r = vka_submit_qn(queue, (uint32_t)n, cbs, fence);
    atomic_fetch_add_explicit(&g_sraw_ns, now_ns() - t0, memory_order_relaxed); atomic_fetch_add_explicit(&g_sraw_n, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_sbatch_n, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_sbatch_parts, (uint64_t)n, memory_order_relaxed);
    if (r && !vka_stopping()) { static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 4) VRED("%d parts of a submission in one submit: %d", n, r); }
    if (last->kind == SL_COMMIT || fence) commit_queued(last->fence, r, last->ops, last->n);   // (sl_run's: the fence's effects handed over, or run without the GPU)
    return (uint64_t)n;
}
int vka_sub_ready(void) {   // (the encoder thread; DM_VK_SUBMIT_THREAD: the submit thread) the list's head step can go now
    const uint64_t h = atomic_load_explicit(&vka_sl_head, memory_order_relaxed);
    return h != atomic_load_explicit(&vka_sl_tail, memory_order_acquire) && sl_ready(&g_sl[h % SL_N]);
}
void vka_sub_drain(void) {   // (the encoder thread; DM_VK_SUBMIT_THREAD: the submit thread) the list's steps from its head while they are ready: never waits for one
    uint64_t h = atomic_load_explicit(&vka_sl_head, memory_order_relaxed), t = atomic_load_explicit(&vka_sl_tail, memory_order_acquire);
    for (;;) {
        if (h == t && (t = atomic_load_explicit(&vka_sl_tail, memory_order_acquire)) == h) return;
        sl_ent *e = &g_sl[h % SL_N];
        if (!sl_ready(e)) return;
        const uint64_t nb = sl_batch(h, t);
        if (nb) h += nb - 1; else sl_run(e);
        atomic_store_explicit(&vka_sl_head, ++h, memory_order_release);
        atomic_thread_fence(memory_order_seq_cst);   // the head before the replay thread's wait flag is read (sl_wait)
        if (atomic_load(&g_sl_waiting)) { pthread_mutex_lock(&g_sl_mu); pthread_cond_broadcast(&g_sl_cv); pthread_mutex_unlock(&g_sl_mu); }
    }
}
// ---------- EglantinePS5 (DM_VK_SUBMIT_THREAD): the list's steps on a thread of their own (vk-submit) ----------
// The submit thread is the list's one consumer in place of the encoder thread (vka_sl_own; the switch and why: st_env, at the top of the list). It takes the steps
// from the head while they are ready (vka_sub_drain) and sleeps when the head is not, or the list is empty. Whoever makes a step ready wakes it (st_kick): the encoder
// thread when it ends a part (sl_end), a worker when its segment is recorded and its upload batch sent (pw_main), the replay thread when it adds a step (sl_push: a
// call, or a part already ended) and when it waits for the list (sl_wait). No wake is lost: the thread sets its flag with its lock held, then looks at the head again
// and sleeps on the condition variable, which lets go of the lock in the same step; a waker stores what makes the step ready, then reads the flag (a full fence
// between, on both sides: one of the two sees the other) and signals with the lock held, so it signals only once the thread sleeps. The sleep is bounded all the
// same (DM_VK_SUBMIT_WAIT_MS, default 4): the game may wait for a fence whose part is in the list while every other thread is idle.
// What the steps do is thread-agnostic as it was on the encoder thread: vkQueueSubmit under the queue lock (the command buffers are ended; the pools they come from
// are not touched by a submit, as with the workers' parts, which the encoder thread already sent while their worker recorded its next), the fences' hand-over to
// the completion thread, a present's fill and a CPU fence (the calls). The order on the queue is the list's, as before.
// DM_VK_SUBMIT_CPU (default -1 = the inherited mask): its CPU. DM_VK_SUBMIT_SPIN_US (default 0): how long it spins for the head before it sleeps
static pthread_mutex_t g_st_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_st_cv = PTHREAD_COND_INITIALIZER;
static _Alignas(64) _Atomic int g_st_sleep;   // the submit thread sleeps, or is about to (set with g_st_mu held, before its last look at the head)
static void st_kick(void) {
    atomic_thread_fence(memory_order_seq_cst);   // the caller's store before the flag is read
    if (atomic_load(&g_st_sleep)) { pthread_mutex_lock(&g_st_mu); pthread_cond_signal(&g_st_cv); pthread_mutex_unlock(&g_st_mu); }
}
static void sl_kick(void) { if (atomic_load_explicit(&vka_sl_own, memory_order_relaxed)) st_kick(); else vka_enc_kick(); }
static void st_wake(void) { pthread_mutex_lock(&g_st_mu); pthread_cond_broadcast(&g_st_cv); pthread_mutex_unlock(&g_st_mu); }   // (the shutdown)
// The realtime clock (the condition variable's) from now_ns: read once every 256 sleeps (a system call on the console), not before each
static void st_deadline(struct timespec *dl, uint64_t ns) {
    static uint64_t off; static unsigned n;
    if (!(n++ & 255)) { struct timespec rt; clock_gettime(CLOCK_REALTIME, &rt); off = (uint64_t)rt.tv_sec * 1000000000ull + (uint64_t)rt.tv_nsec - now_ns(); }
    const uint64_t t = now_ns() + off + ns;
    dl->tv_sec = (time_t)(t / 1000000000ull); dl->tv_nsec = (long)(t % 1000000000ull);
}
static void *st_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-submit");
    vka_perf_thread(-8);   // (the encoder thread's priority: the submits were its own)
    { const char *ev = getenv("DM_VK_SUBMIT_CPU"); const int c = ev && *ev ? atoi(ev) : -1;
      if (c >= 0 && c < 32) { cpu_set_t cs; CPU_ZERO(&cs); CPU_SET(c, &cs);
          if (sched_setaffinity(0, sizeof cs, &cs)) VRED("submit thread not placed on CPU %d: errno %d", c, errno); else VLOG("submit thread on CPU %d", c); } }
    for (;;) {
        vka_sub_drain();
        if (vka_leaving()) break;
        const uint64_t t0 = now_ns();
        const uint64_t h = atomic_load_explicit(&vka_sl_head, memory_order_relaxed);
        const int wp = h != atomic_load_explicit(&vka_sl_tail, memory_order_acquire) && g_sl[h % SL_N].kind == SL_WPART;   // (a worker's part at the head, not recorded yet)
        int got = 0;
        const int spin = VKA_ENV("DM_VK_SUBMIT_SPIN_US", 0);
        if (spin > 0) for (int i = 0;; i++) { if (vka_sub_ready()) { got = 1; break; } sl_pause(); if ((i & 31) == 31 && now_ns() - t0 > (uint64_t)spin * 1000ull) break; }
        if (!got) {
            int wms = VKA_ENV("DM_VK_SUBMIT_WAIT_MS", 4); if (wms < 1) wms = 1;
            struct timespec dl; st_deadline(&dl, (uint64_t)wms * 1000000ull);   // (before the lock: a waker may wait for it)
            pthread_mutex_lock(&g_st_mu);
            atomic_store(&g_st_sleep, 1);
            atomic_thread_fence(memory_order_seq_cst);   // the flag before the head is looked at again (a waker stores, then reads the flag)
            if (!vka_sub_ready() && !vka_leaving()) { pthread_cond_timedwait(&g_st_cv, &g_st_mu, &dl); atomic_fetch_add_explicit(&g_st_sleeps, 1, memory_order_relaxed); }
            atomic_store(&g_st_sleep, 0);
            pthread_mutex_unlock(&g_st_mu);
        }
        if (wp) atomic_fetch_add_explicit(&g_st_wp_ns, now_ns() - t0, memory_order_relaxed);
    }
    return NULL;
}
static int st_up(void) {   // (the replay thread, before the list's first step) 1: the submit thread takes the list; 0: not started, the encoder thread does
    static int up; if (up) return up > 0;
    atomic_store(&vka_sl_own, 1);
    if (vka_thread(st_main, NULL, st_wake)) { atomic_store(&vka_sl_own, 0); up = -1; VRED("submit thread not started: the encoder thread takes the submit list (DM_VK_SUBMIT_LIST=1)"); return 0; }
    up = 1;
    VLOG("submit thread (DM_VK_SUBMIT_THREAD=1): the parts, the workers' parts and the submissions' ends go to the queue on a thread of their own, in the submit list's order; the encoder thread only records");
    return 1;
}
static int chunk(void);
// The segment [p, q) to the worker: 1 = given (this thread walks it for its state), 0 = not (translate it here)
// EglantinePS5 (DM_VK_PAR_BAL): this thread knows where a submission ends only once it gets there, so par_rest guesses its time left from the same submission of the
// last frame. A segment of at most DM_VK_PAR_TAILMAX draws (live, default 256; 0 = never) is recorded here when the worker would be done with it later than this
// thread with it and the rest of the submission (its fence goes to the queue only after every worker part of it: the window acquire's sync waited ~4.4 ms a frame on
// one "not queued yet" in the 2P race start, the slowest worker's last segments ending 2.6-2.9 ms after this thread began the next submission)
// EglantinePS5 (DM_VK_PW_SHARE): the segment into the shared queue (g_sj). Each worker's segment left (its time a draw), then the segments queued, placed in order on
// whichever worker would be free first, give when it would begin and be done with this one. A worker idle with nothing queued for it: given, as pw_give gives to an idle
// worker (but DM_VK_PAR_TAILMAX's kept here as there). Else queued behind the others when it would be done no later than this thread with the rest of the submission
// and the segment (par_rest; DM_VK_PAR_BAL > 0, the guess known) and fewer than DM_VK_PW_SHARE_Q are waiting; recorded here otherwise
static int pw_give_sh(const uint8_t *p, const uint8_t *q, int draws) {
    int nw = 0;
    for (int w = 0; w < pw_n(); w++) nw += pw_ready1(w);
    if (!nw) return 0;
    if (g_sj.sub != g_par_sub) { g_sj.sub = g_par_sub; g_sj.sub_n = 0; }
    if (g_sj.sub_n >= PW_NCB) return 0;   // (a worker's command buffers of a slot)
    const uint64_t gen = g_sj.give + 1;   // (this thread alone gives: read without the lock)
    sj_ent *e = &g_sj.j[gen % SJ_N];
    if (gen > SJ_N && atomic_load_explicit(&e->used, memory_order_acquire) != gen - SJ_N) { g_sh_full++; return 0; }   // (its last job's command buffer not read for the queue yet)
    const double hns = pw_here_ns(), here = (double)draws * hns; double rest = 0;
    const int known = pw_bal() && par_rest(&rest);
    double fr[PW_N], uu[PW_N]; int k = 0, nidle = 0;
    const uint64_t now = now_ns();
    pthread_mutex_lock(&g_sj.mu);
    for (int w = 0; w < pw_n(); w++) {
        const pw_t *W = &g_pw[w]; if (!W->up) continue;
        const double u = W->sh_upd > 0 ? W->sh_upd : 2.0 * hns; double left = 0;
        if (W->t_cur) { left = (double)W->sh_cur * u - (double)(now > W->t_cur ? now - W->t_cur : 0); if (left < 0) left = 0; } else nidle++;
        fr[k] = left; uu[k] = u; k++;
    }
    const uint64_t queued = g_sj.give - g_sj.take;
    for (uint64_t i = g_sj.take + 1; i <= g_sj.give; i++) { int b = 0; for (int x = 1; x < k; x++) if (fr[x] < fr[b]) b = x; fr[b] += (double)g_sj.j[i % SJ_N].draws * uu[b]; }
    pthread_mutex_unlock(&g_sj.mu);
    int b = 0; for (int x = 1; x < k; x++) if (fr[x] < fr[b]) b = x;
    const double fin = fr[b] + (double)draws * uu[b];
    if (queued < (uint64_t)nidle) {   // (a worker takes it now)
        if (known && draws <= VKA_ENV("DM_VK_PAR_TAILMAX", 256) && fin > rest + here) { g_pw_tail_n++; g_pw_tail_d += (uint64_t)draws; return 0; }
    } else if ((int64_t)queued >= VKA_ENV("DM_VK_PW_SHARE_Q", 4) || !known || fin > rest + here) { g_sh_busy++; g_sh_busy_d += (uint64_t)draws; return 0; }
    else { g_sh_queued++; g_sh_queued_d += (uint64_t)draws; }
    vka_rp_end(); vka_dyn_invalidate();
    if (!chunk()) return 0;   // (this thread's part so far goes first)
    e->from = p; e->to = q; e->snap = S; e->sub = g_par_sub; e->slot = g_par_slot; e->fence = vka_t_fence; e->draws = (uint32_t)draws;
    atomic_store_explicit(&e->done, 0, memory_order_relaxed); atomic_store_explicit(&e->cb, VK_NULL_HANDLE, memory_order_relaxed);
    pthread_mutex_lock(&g_sj.mu); g_sj.give = gen; pthread_cond_signal(&g_sj.cv); pthread_mutex_unlock(&g_sj.mu);
    g_sj.sub_n++; g_sub_gave = 1;
    pw_sub_arg s = {gen, VK_NULL_HANDLE, g_qi, PW_SJ, 0};
    if (vka_sub_list) { sl_ent *x = sl_new(SL_WPART); x->w = PW_SJ; x->gen = gen; x->queue = g_qi; x->cb = VK_NULL_HANDLE; sl_push(); return 1; }   // (DM_VK_SUBMIT_LIST: after the part chunk added)
    if (!vka_enc_call(pw_submit, &s, sizeof s)) { pw_idle(); pw_submit(&s); }
    return 1;
}
static int pw_give(const uint8_t *p, const uint8_t *q, int draws) {
    if (par_on() != 2 || !vka_enc_on() || g_nx + 2 >= NCHUNK) return 0;
    if (pw_share()) return pw_give_sh(p, q, draws);   // (EglantinePS5, DM_VK_PW_SHARE)
    double fin, fo; int wo;
    int wi = pw_pick(draws, &fin, &wo, &fo);
    if (pw_bal()) {
        const double here = (double)draws * pw_here_ns(); double rest = 0; const int known = par_rest(&rest);
        if (wo >= 0 && (wi < 0 || fo < fin) && known && fo < rest + here) { wi = wo; fin = fo; g_pw_over++; }   // (DM_VK_PAR_BAL=2: queued behind a busy worker)
        if (wi >= 0 && known && draws <= VKA_ENV("DM_VK_PAR_TAILMAX", 256) && fin > rest + here) { g_pw_tail_n++; g_pw_tail_d += (uint64_t)draws; return 0; }
    }
    if (wi < 0) return 0;
    pw_t *W = &g_pw[wi];
    vka_rp_end(); vka_dyn_invalidate();
    if (!chunk()) return 0;   // (this thread's part so far goes first)
    VkCommandBuffer cb = W->cbs[W->slot][W->ncb++];
    pthread_mutex_lock(&W->mu);
    pw_job *j = &W->jq[(W->jh + W->jn) % PW_JQ];
    j->from = p; j->to = q; j->snap = S; j->cb = cb; uint64_t gen = j->gen = ++W->gen; W->jn++; W->jobs++; j->draws = (uint32_t)draws; W->qdraws += (uint64_t)draws;
    j->sub = g_par_sub; j->slot = g_par_slot; j->fence = vka_t_fence; g_sub_gave = 1;
    pthread_cond_broadcast(&W->cv); pthread_mutex_unlock(&W->mu);
    pw_sub_arg s = {gen, cb, g_qi, wi};
    if (vka_sub_list) { sl_ent *e = sl_new(SL_WPART); e->w = wi; e->gen = gen; e->queue = g_qi; e->cb = cb; sl_push(); return 1; }   // (EglantinePS5, DM_VK_SUBMIT_LIST: after the part chunk added)
    if (!vka_enc_call(pw_submit, &s, sizeof s)) { pw_idle(); pw_submit(&s); }
    return 1;
}
// EglantinePS5 (DM_VK_PAR_DEEP, read once, default 0; 1 = on; with DM_VK_PURE_MEMO): runs for the workers at any list depth, and of a list's own draws.
// A digging game standing at the Cave-In start (d270def, DM_VK_PIPELINE=1, DM_VK_PW_SHARE=1): the game commits one submission a frame (11,750 draws) and its
// sync wait is answered once that is all on the queue, 15.8 ms (this thread's recording) + 3.1 ms (the workers' last part) after the commit: the frame period
// (19.6 ms, 85%). This thread records 4,998 of the draws itself, 4,919 of them in lists four or more levels deep, where no run was looked for (a run started only at
// a call record of a list at most DM_VK_PAR_DEPTH = 2 deep, and held at least two calls), while each of the three workers records 6.2 ms of the 19.6. Over 486
// timeline windows of the digging game runs a draw recorded here costs this thread ~2.4 us, a draw given ~0.7 us (its state walk), and a worker 4.4 us: with every pure
// stretch offered, the balance (pw_give_sh: par_rest) could end the submission ~13 ms after the commit, under the 14 ms the game needs for its own frame.
// With the switch the walk asks for a run (par_run) at a call record of a list of any depth, and at a draw record a list holds itself (a list that sets its
// targets and then draws: not pure as a whole, its draws never in a run): the run is the records from there while they are pure, as before, in that list. A run
// with draws of its own needs no second call (the rule kept a single call for the walk to go into, where its calls make smaller runs; a run that starts at a call
// and holds no draw of its own still needs two). DM_VK_PAR_MIN, DM_VK_PAR_MAXSEG, the balance and the hand-over (pw_give: this thread's pass ended, its part sent
// first, the state copied) are as for every run; the worker and this thread's state walk take a run's own draw records already (pure_rec, walk_fast's lim).
// The lists are read as before: after the commit, by this thread's scan and walk and by the workers before the submission's fence is handed over.
// g_dp_kind: what asked for the run being scanned (0: a call within DM_VK_PAR_DEPTH, as before; 1: a call deeper; 2: a draw record), set by walk.
static int g_dp_kind; static uint64_t g_dp_ask[3], g_dp_runs[3], g_dp_draws[3], g_dp_small[3], g_dp_kept[3];   // asked, given (their draws), too small, not given (their draws)
static int par_deep(void) {   // (the replay thread)
    static int v = -1;
    if (v < 0) {
        v = VKA_ENV("DM_VK_PAR_DEEP", 0) > 0 && pure_memo_on();
        if (v) { vka_errf("DM_VK_PAR_DEEP=1: runs for the replay workers at any list depth and of a list's own draws\n");
                 VLOG("DM_VK_PAR_DEEP=1: runs for the replay workers at any list depth and of a list's own draws (DM_VK_PAR_DEPTH=%d kept for the runs that start at a render-target set)", par_depth()); }
    }
    return v;
}
static void par_deep_line(uint64_t tk) {   // (the replay thread, at each present job) every 600 presents: where the draws were recorded, and the runs the switch added
    if (tk % 600 || !par_deep()) return;
    void vka_worker_waits(uint64_t *room_ns, uint64_t *sub_ns);
    static uint64_t f0, l[19];
    uint64_t room = 0, sub = 0; vka_worker_waits(&room, &sub);
    const uint64_t u[19] = {g_stat_draws, g_par_draws, sub, g_dp_ask[0], g_dp_ask[1], g_dp_ask[2], g_dp_runs[0], g_dp_runs[1], g_dp_runs[2], g_dp_draws[0], g_dp_draws[1], g_dp_draws[2],
                            g_dp_small[1] + g_dp_small[2], g_dp_kept[1] + g_dp_kept[2], g_own_lvl[1] + g_own_lvl[2] + g_own_lvl[3], g_own_lvl[4], g_par_cut, g_sh_full, (uint64_t)g_nx};
    if (f0 && tk > f0) {
        const double fr = (double)(tk - f0);
        char b[768];
        snprintf(b, sizeof b, "DM_VK_PAR_DEEP=1 present=%llu frames=%.0f replay_recorded_ms=%.2f draws=%.0f given=%.0f (runs within depth %.1f, %.0f draws; deeper calls %.1f, %.0f; "
                 "own-draw runs %.1f, %.0f) asked_deep=%.1f too_small=%.1f not_given_draws=%.0f own_draws_level_1-3=%.0f deeper=%.0f runs_cut=%.1f queue_full=%.2f last_parts=%llu",
                 (unsigned long long)tk, fr, (double)(u[2] - l[2]) / 1e6 / fr, (double)(u[0] - l[0]) / fr, (double)(u[1] - l[1]) / fr,
                 (double)(u[6] - l[6]) / fr, (double)(u[9] - l[9]) / fr, (double)(u[7] - l[7]) / fr, (double)(u[10] - l[10]) / fr, (double)(u[8] - l[8]) / fr, (double)(u[11] - l[11]) / fr,
                 (double)(u[4] - l[4] + u[5] - l[5]) / fr, (double)(u[12] - l[12]) / fr, (double)(u[13] - l[13]) / fr, (double)(u[14] - l[14]) / fr, (double)(u[15] - l[15]) / fr,
                 (double)(u[16] - l[16]) / fr, (double)(u[17] - l[17]) / fr, (unsigned long long)u[18] + 1);
        vka_errf("%s\n", b);
        VLOG("%s (a frame: the replay thread's time in submissions; the draws and those given to the workers, by what asked for their run; runs asked for by the switch, "
             "those too small, the draws of those not given; this thread's own draws by list level; the last submission's parts)", b);
    }
    f0 = tk; memcpy(l, u, sizeof l);
}
// A run starting at the call record p of the list being walked (lvl: its walk level, w->n): its end (past the run) when it was translated, else NULL
// (EglantinePS5, DM_VK_PAR_DEEP: or at a draw record of that list)
static const uint8_t *par_run(const uint8_t *p, int lvl) {
    static const uint8_t *no_lo, *no_hi;   // the last run found too small: its calls are not scanned again one by one
    // EglantinePS5 (DM_VK_PURE_MEMO): per walk level, this submission's last run found too small, its draws and calls, and the op not pure of the list whose call
    // ended it (-1: none counted). A run starting inside it is the rest of it: the same records up to the same end (the scan ended at a record, not at its count),
    // so at most as many draws and calls, too small as well; its scan would count that op again
    static struct { const uint8_t *lo, *hi; uint64_t sub; int draws, calls, bad, own; } sm[WDEPTH + 1];   // (own: DM_VK_PAR_DEEP, the run's own draw records; 0 without it)
    if (!g_cb || S.rc_skip || S.d.tf_on || (p >= no_lo && p < no_hi)) return NULL;   // (tf_on, EglantinePS5 DM_VK_XFB: captures are the main instance's)
    const int memo = pure_memo_on(), lv = lvl >= 0 && lvl <= WDEPTH ? lvl : 0;
    // (EglantinePS5, DM_VK_PAR_PASS: clears only in a run that starts over ready targets, par_pass's comment; the memos below are kept by it, PM_SUB)
    { op_hdr h0; memcpy(&h0, p, sizeof h0);   // (a run that starts at a set has no clear of the targets bound before it)
      g_seg_noclr = (par_pass() & 2) && h0.op != OP_SET_RT && S.has_rt && !rt_ready(&S.rt); }
    const int dk = g_dp_kind; g_dp_ask[dk]++;   // (DM_VK_PAR_DEEP's counters)
    if (memo && sm[lv].sub == PM_SUB && p >= sm[lv].lo && p < sm[lv].hi && ((sm[lv].calls < 2 && !sm[lv].own) || sm[lv].draws < VKA_ENV("DM_VK_PAR_MIN", 128))) {
        no_lo = p; no_hi = sm[lv].hi; g_par_small++; g_pm_skip++; if (sm[lv].bad >= 0) g_par_badop[sm[lv].bad]++;
        g_dp_small[dk]++;
        return NULL;
    }
    const int deep = par_deep(); int own = 0;   // (DM_VK_PAR_DEEP) own: the run's own draw records (counted with the switch only: 0 keeps every rule below as it was)
    const uint8_t *q = p; int draws = 0, calls = 0, bad = -1, n = 0, rts = 0, cl = 0, cut = 0;   // rts: its render-target sets (DM_VK_PAR_RT); cl: it holds clears (DM_VK_PAR_PASS); cut: ended by DM_VK_PAR_MAXSEG
    const uint64_t ts = rs_t0();   // (DM_VK_REPLAY_SPLIT)
    if (g_seg_noclr) g_par_noclr++;
    // EglantinePS5 (DM_VK_PAR_MAXSEG, live, default 400; 0 = off; with the workers only): a run ends after the call or draw that brings it to that many draws (at least
    // DM_VK_PAR_MIN) once it has two calls; the walk meets the rest at its next call, a run of its own (its own copy of the state there: this thread's catch-up over
    // the part before). A long segment given late in a submission was its tail (the fence waits for every worker part): cut, its pieces go to several workers. A cut
    // run is never too small (two calls, at least DM_VK_PAR_MIN draws), so the memo below keeps uncut runs only, whose ends are where the records stop being pure
    const int mseg = par_on() == 2 ? VKA_ENV("DM_VK_PAR_MAXSEG", 400) : 0, pmin = VKA_ENV("DM_VK_PAR_MIN", 128);
    int cap = mseg > 0 ? (mseg > pmin ? mseg : pmin) : 0;
    // EglantinePS5 (DM_VK_PAR_TAILCUT, live, default 0; 1 = on; with DM_VK_PAR_MAXSEG): near a submission's guessed end the pieces are cut smaller, where a worker would
    // record the piece in the time this thread has left in the submission (par_rest / the workers' mean time a draw, g_pw_umean; at least DM_VK_PAR_MIN): the
    // submission's fence waits for its last worker part, and its last pieces of 400 draws (~2.3 ms on a worker) ended 2.4-2.6 ms after this thread was done with it
    // in the 2P race start, the three workers each on one while this thread had nothing left. Smaller pieces end sooner and leave more of them to this thread
    // (pw_give: a worker busy, or DM_VK_PAR_TAILMAX's). Asked once a run, when it first could be cut (two calls, DM_VK_PAR_MIN draws)
    int tcut = cap && VKA_ENV("DM_VK_PAR_TAILCUT", 0) > 0;   // 1: not asked yet; 2: asked; 3: cut smaller
    const unsigned pfw = (unsigned)scan_pf(); pf_ahead pa = {pfw ? p : NULL, NULL, 1};   // (DM_VK_SCAN_PF: the run's calls ahead)
    for (; n < 200000; n++) {   // the segment: records of this list that are pure (a call to a pure list, state, a scissor, a draw; DM_VK_PAR_RT / _EV: seg_op_ok's)
        if (pa.p) pf_ahead_to(&pa, q, pfw);
        op_hdr h; memcpy(&h, q, sizeof h);
        if (h.size < 8) break;
        if (h.op == OP_CALL) { if (h.size < 16) break; const uint8_t *const t = vka_call_list(q + 8); int d, nr = 0;
            if (memo) { const lp_res c = list_pure_m(t, 1); d = c.d; nr = c.nrt; if (d < 0 && c.kind == LP_BAD) bad = c.op; else if (d >= 0) cl |= c.op; }
            else d = list_pure(t, 1, &nr);
            if (d < 0) break; draws += d; calls++; rts += nr; }
        else if (h.op == OP_DRAW && draw_is_tf(q + 8)) break;
        else if (h.op == OP_DRAW || h.op == OP_DRAW_IDX) { draws++; own += deep; }
        else if (h.op == OP_SET_RT || h.op == OP_SIGNAL_EVENT || h.op == OP_RESET_COUNTER || h.op == OP_REPORT_COUNTER || h.op == OP_CLEAR_COLOR || h.op == OP_CLEAR_DS || h.op == OP_BARRIER) {   // (DM_VK_PAR_RT / _EV / _PASS)
            if (!seg_op_ok(h.op, q + 8)) break; if (h.op == OP_SET_RT) rts++; else if (h.op == OP_CLEAR_COLOR || h.op == OP_CLEAR_DS) cl = 1; }
        else if (h.op != OP_SCISSOR && h.op != OP_BEGIN && !vka_state_op_is(h.op)) break;   // (END, JUMP and every other op end it)
        q += h.size;
        if (cap && (calls >= 2 || own) && draws >= pmin) {
            if (tcut == 1) { tcut = 2; double rest; if (par_rest(&rest) && g_pw_umean > 0) { const double c = rest / g_pw_umean; if (c < (double)cap) { cap = c > (double)pmin ? (int)c : pmin; tcut = 3; } } }
            if (draws >= cap) { g_par_cut++; cut = 1; if (tcut == 3) { g_par_tcut++; g_par_tcut_d += (uint64_t)draws; } break; }   // (DM_VK_PAR_MAXSEG, DM_VK_PAR_TAILCUT)
        }
    }
    rs_add(RS_SCAN, ts);
    if (!cut && n < 200000) { op_hdr h; memcpy(&h, q, sizeof h); g_par_endop[h.op & 255]++; }   // (EglantinePS5: what ends the runs; a call: to a list not pure, by op above)
    if ((calls < 2 && !own) || draws < VKA_ENV("DM_VK_PAR_MIN", 128)) { no_lo = p; no_hi = q; g_par_small++; g_small_d += (uint64_t)draws;
        if (memo && n < 200000) { sm[lv].lo = p; sm[lv].hi = q; sm[lv].sub = PM_SUB; sm[lv].draws = draws; sm[lv].calls = calls; sm[lv].bad = bad; sm[lv].own = own; }
        g_dp_small[dk]++;
        return NULL; }
    if (par_on() == 2) {   // the worker, if idle; else this thread's own instance (the segment is walked as usual: not intercepted)
        const uint64_t tg = rs_t0(); const int gave = pw_give(p, q, draws); rs_add(RS_GIVE, tg);
        if (!gave) { PW.draws_here += (uint64_t)draws; g_dp_kept[dk] += (uint64_t)draws; no_lo = p; no_hi = q; return NULL; }
        const uint64_t tw = rs_t0();
        if (state0_fast()) walk_state0(p, q); else for (const uint8_t *r = p; r < q; ) { op_hdr h; memcpy(&h, r, sizeof h); pure_rec(r, &S, 0, 1); r += h.size; }   // (DM_VK_STATE0_FAST; EglantinePS5: DM_VK_STATE0_LAZY)
        rs_add(RS_WALK, tw);
        g_dp_runs[dk]++; g_dp_draws[dk] += (uint64_t)draws;
        g_par_runs++; g_par_draws += (uint64_t)draws; if (rts) { g_par_rt_runs++; g_par_rt_sets += (uint64_t)rts; } g_par_cl_runs += (uint64_t)cl;
        return q;
    }
    vka_rp_end(); vka_dyn_invalidate();   // this instance's pass and memories: the second instance records next in the same command buffer
    qstate c = S;
    vka_draw_cb_switch_i1(g_cb); g_seg_cb[1] = g_cb;
    if (state0_fast()) walk_fast(p, q, &c, 1, 1); else for (const uint8_t *r = p; r < q; ) { op_hdr h; memcpy(&h, r, sizeof h); pure_rec(r, &c, 1, 1); r += h.size; }   // (DM_VK_STATE0_FAST)
    vka_rp_end_i1(); vka_dyn_invalidate_i1(); idraws_flush(1);   // (DM_VK_PW_DRAWS_LOCAL)
    if (state0_fast()) walk_state0(p, q); else for (const uint8_t *r = p; r < q; ) { op_hdr h; memcpy(&h, r, sizeof h); pure_rec(r, &S, 0, 1); r += h.size; }   // (DM_VK_STATE0_FAST; EglantinePS5: DM_VK_STATE0_LAZY)
    g_par_runs++; g_par_draws += (uint64_t)draws; if (rts) { g_par_rt_runs++; g_par_rt_sets += (uint64_t)rts; }
    return q;
}
// EglantinePS5 (study, DM_VK_REUSE_STUDY=1): could translated command lists be kept across frames? Each list called from the top two levels is hashed with
// the lists it calls (their bytes: commands and the addresses they name), alone and with the draw state it starts from; per frame, how many lists and draws
// have a key met in an earlier frame (the last one, the last 8). About every 300 frames a line. Costs a hash of every command byte (measurement only)
static int reuse_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_REUSE_STUDY", 0) != 0; return v; }
static uint64_t ru_hash_list(const uint8_t *p, int depth, uint64_t h, uint32_t *draws) {
    for (int n = 0; p && n < 20000 && depth <= 8; n++) {
        op_hdr hd; memcpy(&hd, p, sizeof hd);
        if (hd.op == OP_END) break;
        if (hd.op == OP_JUMP) { uint64_t tg; memcpy(&tg, p + 8, 8); p = (const uint8_t *)(uintptr_t)tg; continue; }
        if (hd.size < 8) break;
        for (uint32_t i = 0; i + 8 <= hd.size; i += 8) { uint64_t v; memcpy(&v, p + i, 8); h ^= v; h *= 0x100000001b3ull; h ^= h >> 31; }
        if (hd.op == OP_DRAW || hd.op == OP_DRAW_IDX) (*draws)++;
        if (hd.op == OP_CALL) { uint64_t tg; memcpy(&tg, p + 8, 8); h = ru_hash_list((const uint8_t *)(uintptr_t)tg, depth + 1, h, draws); }
        p += hd.size;
    }
    return h;
}
enum { RU_BITS = 17 };
static struct { uint64_t k; uint64_t f; } g_ru[2][1u << RU_BITS];   // [0] by content, [1] by content and starting state: key -> last frame met
static uint64_t g_ru_n, g_ru_d, g_ru_hit[2][2], g_ru_hitd[2][2], g_ru_f0;   // lists, draws; [content|state][last frame|last 8] lists and their draws
static int ru_note(int which, uint64_t k, uint64_t *prev) {   // 1: met before (prev: that frame)
    if (!k) k = 1;
    for (uint32_t i = (uint32_t)(k >> (64 - RU_BITS)), n = 0; n < 32; i = (i + 1) & ((1u << RU_BITS) - 1), n++) {
        if (g_ru[which][i].k == k) { *prev = g_ru[which][i].f; g_ru[which][i].f = g_frame; return 1; }
        if (!g_ru[which][i].k) { g_ru[which][i].k = k; g_ru[which][i].f = g_frame; return 0; }
    }
    return 0;
}
static void reuse_study(const uint8_t *call) {
    uint64_t tg; memcpy(&tg, call + 8, 8); uint32_t draws = 0;
    const uint64_t hc = ru_hash_list((const uint8_t *)(uintptr_t)tg, 0, 1469598103934665603ull, &draws);
    uint64_t hs = hc; const uint8_t *sp = (const uint8_t *)&S.d;
    for (size_t i = 0; i + 8 <= offsetof(vka_dstate, bgen); i += 8) { uint64_t v; memcpy(&v, sp + i, 8); hs ^= v; hs *= 0x100000001b3ull; hs ^= hs >> 31; }   // (EglantinePS5: not the input generations, which equal states need not share)
    g_ru_n++; g_ru_d += draws;
    for (int w = 0; w < 2; w++) { uint64_t pf = 0;
        if (ru_note(w, w ? hs : hc, &pf) && pf < g_frame) {
            if (pf + 1 >= g_frame) { g_ru_hit[w][0]++; g_ru_hitd[w][0] += draws; }
            if (pf + 8 >= g_frame) { g_ru_hit[w][1]++; g_ru_hitd[w][1] += draws; } } }
    if (!g_ru_f0) g_ru_f0 = g_frame;
    if (g_frame - g_ru_f0 >= 300) {
        double k = (double)(g_frame - g_ru_f0);
        VLOG("reuse study, a frame: %.0f lists, %.0f draws; same content as the last frame %.0f lists (%.0f draws), within 8 frames %.0f (%.0f); with the same starting state "
             "last frame %.0f (%.0f draws), within 8 %.0f (%.0f)", g_ru_n / k, g_ru_d / k, g_ru_hit[0][0] / k, g_ru_hitd[0][0] / k, g_ru_hit[0][1] / k, g_ru_hitd[0][1] / k,
             g_ru_hit[1][0] / k, g_ru_hitd[1][0] / k, g_ru_hit[1][1] / k, g_ru_hitd[1][1] / k);
        g_ru_n = g_ru_d = 0; memset(g_ru_hit, 0, sizeof g_ru_hit); memset(g_ru_hitd, 0, sizeof g_ru_hitd); g_ru_f0 = g_frame;
    }
}
// EglantinePS5 (DM_VK_WALK_PF, bytes, default 0 = off: no gain measured at 512 / 1024): the list's bytes that far ahead are fetched into the cache while the records before are taken. A sampled
// profile by line (a racing game, 2P race start) put 6.6 % of the replay thread's time on the load of each record's header: the game's lists are in guest memory,
// read once a frame, and their calls into other lists break the stream the hardware prefetcher follows
static int walk_pf(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_VK_WALK_PF"); v = e && *e ? atoi(e) : 0; if (v < 0) v = 0; } return v; }
// ---------- EglantinePS5 (DM_VK_TEX_AHEAD, live, default 1; 0: off): the storage of the textures the rest of a walk binds, touched ahead of their draws ----------
// A burst of new textures (the 2P race start: ~600 in one frame) reads storage the game loaded long before; the memory service packed it after its idle time
// (src/guest_memory_service.inc, EDEN_CRAM_IDLE_S), and the first read unpacks it on whichever thread reads it: the replay thread ("memory-service faults in the path":
// 548 ms of unpacks over 11 cold 2P runs after 70 s, 18 % of the bursts' path) or the upload helpers inside "prestaged together". vk-texwarm's touch at registration
// comes too early (no fault there: the storage was fresh then, and packed by the race). Now, once a new texture was read from storage since the last look-ahead
// (vka_ta_n[VKA_TA_NEW], any recording thread), the replay thread hands the walk's position to vk-texahead at its next call record (or the next walk's start):
// that thread walks the records from there to the end of the walk's lists (calls and jumps followed, as the shader look-ahead does), reading only the texture
// binds (BindTexture, BindTextures with their deferred source, BindTexturesDeferred: the IDs as the draw's state would hold them; handles a shader reads from a
// uniform buffer are not seen), and gives each ID once to vka_tex_ahead_ids, which queues the storage of those with no image yet for vk-texwarm, first in its
// queue. Nothing is recorded, written or made there: the walk's own reads and the touches the warm thread already makes. The lists live until the walk ends: its
// end stops the look-ahead and waits for it (ta_stop; a check every 64 records). At most 4M records and DM_VK_TEX_AHEAD_IDS (4096) IDs a walk
enum { TA_SET = 8192 };
// (the replay thread gives a look-ahead a generation, gen; vk-texahead takes it from want. A walk's end sets stop_gen to its look-ahead's generation and waits while the
// thread reads records for it (reading, cur): only the reads of the lists, not the table lookups between them, which may wait for the table lock)
static struct { pthread_mutex_t mu; pthread_cond_t cv; walk_t w; uint64_t want; _Atomic uint64_t gen, stop_gen, cur; _Atomic int reading, up; } TA = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER};
static uint64_t g_ta_last;   // (replay thread) vka_ta_n[VKA_TA_NEW] at the last look-ahead's start
static uint64_t g_ta_walk;   // (replay thread) this walk's look-ahead's generation (0: none started)
static int ta_on(void) { return g_rp_th_set && vka_tex_ahead_on(); }
static void ta_wake(void) { pthread_mutex_lock(&TA.mu); pthread_cond_broadcast(&TA.cv); pthread_mutex_unlock(&TA.mu); }   // (the shutdown: vka_thread)
typedef struct { int set[TA_SET]; uint16_t used[TA_SET / 2]; int ids[256], n, given, max; uint64_t binds; } ta_ids;   // the IDs given this look-ahead (open addressing; used: their slots)
// 1: the thread may read the walk's records (its walk's end has not come); 0: it must not (reading cleared)
static int ta_read_ok(uint64_t gen) {
    atomic_store(&TA.reading, 1);   // (seq_cst, then stop_gen: the walk's end stores stop_gen, then reads reading)
    if (atomic_load(&TA.stop_gen) < gen && !vka_leaving()) return 1;
    atomic_store(&TA.reading, 0); return 0;
}
static int ta_add(ta_ids *c, uint32_t tid, uint64_t gen) {   // tid given to vka_tex_ahead_ids once a look-ahead, 256 at a time; 0: the walk ended meanwhile
    if (!tid || c->given >= c->max) return 1;
    c->binds++;
    for (uint32_t h = (tid * 0x9E3779B1u) >> 19 & (TA_SET - 1);; h = (h + 1) & (TA_SET - 1)) {
        if (c->set[h] == (int)tid) return 1;
        if (c->set[h]) continue;
        c->set[h] = (int)tid; c->used[c->given++] = (uint16_t)h; c->ids[c->n++] = (int)tid;
        if (c->n < 256) return 1;
        atomic_store(&TA.reading, 0); vka_tex_ahead_ids(c->ids, c->n); c->n = 0;   // (no record read meanwhile: the walk's end does not wait for the table lock)
        return ta_read_ok(gen);
    }
}
static void ta_walk(walk_t *w, uint64_t gen) {   // vk-texahead
    static ta_ids C;   // (this thread's; its set cleared at the end)
    const int lim = VKA_ENV("DM_VK_TEX_AHEAD_IDS", 4096);
    C.n = C.given = 0; C.binds = 0; C.max = lim < TA_SET / 2 ? lim : TA_SET / 2;
    long recs = 0; int ok = ta_read_ok(gen);
    const uint64_t t0 = now_ns();
    for (; ok && w->n > 0 && recs < 4000000 && C.given < C.max; recs++) {
        if (!(recs & 63) && (atomic_load(&TA.stop_gen) >= gen || vka_leaving())) { ok = 0; break; }
        const uint8_t *p = w->p[w->n - 1];
        op_hdr h; memcpy(&h, p, sizeof h);
        const uint8_t *a = p + 8;
        if (h.size < 8 && h.op != OP_END && h.op != OP_JUMP) break;   // (walk cuts the list there)
        switch (h.op) {
        case OP_END: w->n--; continue;
        case OP_JUMP: memcpy(&w->p[w->n - 1], a, 8); continue;
        case OP_CALL: { const uint8_t *const t = vka_call_list(a); w->p[w->n - 1] = p + h.size; if (w->n < WDEPTH) w->p[w->n++] = t; continue; }
        case OP_BIND_TEX1: { p_bind_tex1 b; memset(&b, 0, sizeof b); memcpy(&b, a, h.size - 8 < sizeof b ? h.size - 8 : sizeof b);   // (a record without the bases is shorter: bind_rec)
            const uint64_t tid = b.h & 0xfffff; if (tid) ok = ta_add(&C, (uint32_t)(tid + (uint64_t)((b.stage & BIND_TEX1_NOBASE) ? 0 : b.tbase)), gen); break; }
        case OP_BIND_TEX: { const p_bind_handles *b = (const void *)a;
            if (b->n <= 0 || b->n > 32 || 24u + 8u * (uint32_t)b->n > h.size - 8) break;
            uint32_t wd[32]; uint64_t hd[32]; int fresh = 0;
            if (b->defer && b->src && vka_addr(b->src, 4u * (uint64_t)b->n, NULL, NULL, NULL)) { memcpy(wd, (const void *)(uintptr_t)b->src, 4 * (size_t)b->n); fresh = 1; }   // (state_op's refresh, placed memory only)
            const int nb = b->n; memcpy(hd, b->h, 8 * (size_t)nb);   // (the record's words read before ta_add may let the lists go)
            for (int k = 0; k < nb && ok; k++) ok = ta_add(&C, (uint32_t)((fresh ? wd[k] : hd[k]) & 0xfffff), gen);
            break; }
        case OP_BIND_DEFER: { const p_bind_defer *b = (const void *)a;
            if (b->kind != DEFER_TEX || b->n <= 0 || b->n > 32 || !b->src || !vka_addr(b->src, 8u * (uint64_t)b->n, NULL, NULL, NULL)) break;
            uint64_t wd[32]; const int nb = b->n; const int32_t tb = b->tbase; memcpy(wd, (const void *)(uintptr_t)b->src, 8 * (size_t)nb);
            for (int k = 0; k < nb && ok; k++) { const uint64_t tid = (uint32_t)wd[k] & 0xfffff; if (tid) ok = ta_add(&C, (uint32_t)(tid + (uint64_t)tb), gen); }
            break; }
        default: break;
        }
        if (!ok) break;   // (the walk ended while the IDs were given: p may be gone)
        w->p[w->n - 1] = p + h.size;
    }
    atomic_store(&TA.reading, 0);
    if (!ok) atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_CUT], 1, memory_order_relaxed);
    if (C.n) vka_tex_ahead_ids(C.ids, C.n);
    for (int i = 0; i < C.given; i++) C.set[C.used[i]] = 0;
    atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_RECS], (uint64_t)recs, memory_order_relaxed); atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_BINDS], C.binds, memory_order_relaxed);
    atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_WALK_NS], now_ns() - t0, memory_order_relaxed);
}
static void *ta_main(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk-texahead");
    pthread_mutex_lock(&TA.mu);
    for (;;) {
        while (!TA.want && !vka_leaving()) pthread_cond_wait(&TA.cv, &TA.mu);
        if (vka_leaving()) break;
        const uint64_t gen = TA.want; walk_t w = TA.w; TA.want = 0; atomic_store(&TA.cur, gen);
        pthread_mutex_unlock(&TA.mu);
        ta_walk(&w, gen);
        pthread_mutex_lock(&TA.mu);
    }
    TA.want = 0; atomic_store(&TA.up, 0);   // (the next game's first look-ahead starts it again)
    pthread_mutex_unlock(&TA.mu);
    return NULL;
}
// The replay thread: a look-ahead from w's position (its next record) to the end of the walk
static void ta_start(const walk_t *w) {
    g_ta_last = atomic_load_explicit(&vka_ta_n[VKA_TA_NEW], memory_order_relaxed);
    if (!atomic_load(&TA.up)) atomic_store(&TA.up, vka_thread(ta_main, NULL, ta_wake) ? -1 : 1);
    if (atomic_load(&TA.up) <= 0) { g_ta_walk = ~0ull; return; }   // (none this walk)
    pthread_mutex_lock(&TA.mu);
    TA.w = *w; TA.want = g_ta_walk = atomic_fetch_add(&TA.gen, 1) + 1;   // (one given before and not taken is replaced: its walk ended, ta_stop)
    pthread_cond_signal(&TA.cv);
    pthread_mutex_unlock(&TA.mu);
    atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_WALKS], 1, memory_order_relaxed);
}
static inline int ta_want(void) { return !g_ta_walk && atomic_load_explicit(&vka_ta_n[VKA_TA_NEW], memory_order_relaxed) != g_ta_last && ta_on(); }
// The walk's end: its lists may go from now on. A look-ahead not taken yet is dropped; one under way reads no more of them once this returns
static void ta_stop(void) {
    const uint64_t gen = g_ta_walk;
    if (!gen) return;
    g_ta_walk = 0;
    if (gen == ~0ull) return;
    pthread_mutex_lock(&TA.mu);
    const int taken = TA.want != gen;
    if (!taken) TA.want = 0;
    pthread_mutex_unlock(&TA.mu);
    if (!taken) return;
    atomic_store(&TA.stop_gen, gen);   // (seq_cst, then reading: ta_read_ok's order the other way round)
    if (!(atomic_load(&TA.reading) && atomic_load(&TA.cur) == gen)) return;
    const uint64_t t0 = now_ns();
    for (int k = 0; atomic_load(&TA.reading) && atomic_load(&TA.cur) == gen; k++) {   // (at most 64 records: the thread checks stop_gen that often)
        if (k < 4096) sl_pause();
        else { const struct timespec nap = {0, 50000}; nanosleep(&nap, NULL); }   // (EglantinePS5: it lost its CPU, maybe to this thread, which a yield leaves running there)
    }
    atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_WAITS], 1, memory_order_relaxed); atomic_fetch_add_explicit(&vka_ta_n[VKA_TA_WAIT_NS], now_ns() - t0, memory_order_relaxed);
}
// Walks w until its lists end
// EglantinePS5 (DM_VK_PASS_DUMP, vka_passdump.c): the game's clears, copies and skipped draws of the dumped frame, in their place among its passes
static void pd_op(uint32_t op, const void *a) {
    static unsigned cond;   // draws in a row that a render condition skipped
    const int dr = op == OP_DRAW || op == OP_DRAW_IDX;
    if (dr || op == OP_DISPATCH || op == OP_CLEAR_COLOR || op == OP_CLEAR_DS || op == OP_CLEAR_TEX || op == OP_COPY_B2T || op == OP_COPY_T2B || op == OP_COPY_T2T || op == OP_COPY_B2B || op == OP_CLEAR_BUF || op == OP_DLSS) vka_pd_step(dr);
    else return;
    if (op == OP_CLEAR_COLOR) { const p_clear_color *c = a; if (S.has_rt && c->index >= 0 && c->index < 8) vka_pd_target(S.rt.color[c->index], NULL); }   // (DM_VK_PASS_DUMP_RT)
    else if (op == OP_CLEAR_TEX) vka_pd_target(((const p_clear_tex *)a)->tex, NULL);
    else if (op == OP_COPY_B2T) vka_pd_target(((const p_copy_b2t *)a)->tex, NULL);
    else if (op == OP_COPY_T2T) vka_pd_target(((const p_copy_t2t *)a)->dst, NULL);
    if (!vka_pd_live) { cond = 0; return; }
    if (dr && S.rc_skip) { cond++; return; }
    if (cond) { vka_pd_log("pass dump: %u draws skipped by a render condition", cond); cond = 0; }
    #define SER(t) ((t) ? (unsigned long long)(t)->serial : 0ull)
    #define FMT(t) ((t) ? (unsigned)(t)->d.format : 0u)
    switch (op) {
    case OP_CLEAR_COLOR: { const p_clear_color *c = a; const tex_t *t = S.has_rt && c->index >= 0 && c->index < 8 ? S.rt.color[c->index] : NULL;
        vka_pd_log("pass dump: clear color %d serial %llu format %#x to %g %g %g %g mask %#x%s", c->index, SER(t), FMT(t), c->rgba[0], c->rgba[1], c->rgba[2], c->rgba[3], (unsigned)c->mask, S.rc_skip ? " SKIPPED by a render condition" : ""); break; }
    case OP_CLEAR_DS: { const p_clear_ds *c = a; const tex_t *t = S.has_rt ? S.rt.depth : NULL;
        vka_pd_log("pass dump: clear depth serial %llu to %g (mask %d), stencil %#x mask %#x%s", SER(t), c->depth, c->depth_mask, (unsigned)c->stencil, (unsigned)c->stencil_mask, S.rc_skip ? " SKIPPED by a render condition" : ""); break; }
    case OP_CLEAR_TEX: { const p_clear_tex *c = a; vka_pd_log("pass dump: clear texture serial %llu format %#x to %#x %#x %#x %#x mask %#x%s", SER(c->tex), FMT(c->tex), c->c.u[0], c->c.u[1], c->c.u[2], c->c.u[3], (unsigned)c->mask, S.rc_skip ? " SKIPPED by a render condition" : ""); break; }
    case OP_COPY_B2T: { const p_copy_b2t *c = a; vka_pd_log("pass dump: copy buffer %#llx to texture serial %llu format %#x%s", (unsigned long long)c->src, SER(c->tex), FMT(c->tex), S.copy_skip ? " SKIPPED" : ""); break; }
    case OP_COPY_T2B: { const p_copy_b2t *c = a; vka_pd_log("pass dump: copy texture serial %llu format %#x to buffer %#llx%s", SER(c->tex), FMT(c->tex), (unsigned long long)c->src, S.copy_skip ? " SKIPPED" : ""); break; }
    case OP_COPY_T2T: { const p_copy_t2t *c = a; vka_pd_log("pass dump: copy texture serial %llu format %#x to serial %llu format %#x, %dx%d to %dx%d%s", SER(c->src), FMT(c->src), SER(c->dst), FMT(c->dst), c->sr.width, c->sr.height, c->dr.width, c->dr.height,
                                                      S.copy_skip ? " SKIPPED" : ""); break; }
    case OP_DISPATCH: if (S.compute_skip) vka_pd_log("pass dump: dispatch SKIPPED by a render condition"); break;
    case OP_DLSS: vka_pd_log("pass dump: DLSS"); break;
    default: break;
    }
    #undef SER
    #undef FMT
}
// EglantinePS5 (DM_VK_TEX_WATCH, vka_tex.c): the game's clears and copies of a watched texture, and its buffer copies over one's storage
static void tw_op(uint32_t op, const void *a) {
    #define TWR(r) (r).xoffset, (r).yoffset, (r).width, (r).height
    uint64_t s;
    switch (op) {
    case OP_CLEAR_TEX: { const p_clear_tex *c = a; if (c->tex && vka_tw_is(&c->tex->d)) vka_tw_say(c->tex->serial, "ClearTexture at %d,%d %dx%d to %#x, mask %#x%s", TWR(c->r), c->c.u[0], (unsigned)c->mask, S.rc_skip ? " (SKIPPED: render condition)" : ""); break; }
    case OP_COPY_B2T: case OP_COPY_T2B: { const p_copy_b2t *c = a; const char *w = op == OP_COPY_B2T ? "from" : "to", *sk = S.copy_skip ? " (SKIPPED)" : "";
        if (c->tex && vka_tw_is(&c->tex->d)) { const uint64_t o = vka_tw_at(c->src, 1); vka_tw_say(c->tex->serial, "copy %s buffer %#llx (storage of watched serial %llu, 0 = none), row stride %lld, at %d,%d %dx%d%s", w, (unsigned long long)c->src, (unsigned long long)o, (long long)S.copy_stride, TWR(c->r), sk); }
        else if ((s = vka_tw_at(c->src, 1))) vka_tw_say(s, "copy %s its storage at %#llx, texture serial %llu, %d,%d %dx%d%s", w, (unsigned long long)c->src, c->tex ? (unsigned long long)c->tex->serial : 0ull, TWR(c->r), sk);
        break; }
    case OP_COPY_T2T: { const p_copy_t2t *c = a; if ((c->src && vka_tw_is(&c->src->d)) || (c->dst && vka_tw_is(&c->dst->d)))
        vka_tw_say(c->dst ? c->dst->serial : 0, "texture copy from serial %llu at %d,%d %dx%d to serial %llu at %d,%d %dx%d, flags %#x%s", c->src ? (unsigned long long)c->src->serial : 0ull, TWR(c->sr), c->dst ? (unsigned long long)c->dst->serial : 0ull, TWR(c->dr), (unsigned)c->flags, S.copy_skip ? " (SKIPPED)" : "");
        break; }
    case OP_COPY_B2B: { uint64_t v[3]; memcpy(v, a, 24); if ((s = vka_tw_at(v[0], v[2]))) vka_tw_say(s, "buffer copy out of its storage: %#llx to %#llx, %#llx bytes", (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2]);
        if ((s = vka_tw_at(v[1], v[2]))) vka_tw_say(s, "buffer copy INTO its storage: %#llx to %#llx, %#llx bytes", (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2]); break; }
    case OP_CLEAR_BUF: { const p_clear_buf *c = a; if ((s = vka_tw_at(c->addr, c->size))) vka_tw_say(s, "buffer clear of its storage at %#llx, %#llx bytes to %#x", (unsigned long long)c->addr, (unsigned long long)c->size, c->value); break; }
    default: break;
    }
    #undef TWR
}
static void walk(walk_t *w) {
    const int pf = walk_pf();
    // EglantinePS5: neither study changes during a walk (DM_VK_LISTS is settled by vka_rp_exec before it, DM_VK_REUSE_STUDY once): read once, not once a record
    const int fast = g_lst.on <= 0 && !reuse_on();
    // (EglantinePS5, DM_VK_SCAN_PF: a look-ahead per list level; a level reached by a call, or a list jumped to, starts its own at the list's next record; a level
    // returned to keeps the one it had)
    const unsigned pfw = (unsigned)scan_pf(); pf_ahead pa[WDEPTH]; int pa_n = 0, pa_jump = 0;
    if (pfw) memset(pa, 0, sizeof pa);
    // EglantinePS5 (DM_VK_WALK_RP_ONCE, read once, default 1; 0: read at each record, as before): whether this thread is the replay thread (vka_hitch_rp, a __thread
    // variable: on the console each read is a call of __emutls_get_address) read once a walk, not once for every record that is not a state record (each draw, call
    // and barrier: ~10,000 a frame in a digging game). A thread's vka_hitch_rp is set once, at its start (vka_worker.c), so the walk's records see the same value
    static int rp_once = -1; if (rp_once < 0) rp_once = VKA_ENV("DM_VK_WALK_RP_ONCE", 1) != 0;
    const int deep = par_deep();   // (EglantinePS5, DM_VK_PAR_DEEP: read once a walk)
    const int rp = rp_once ? vka_hitch_rp != 0 : -1;   // (-1: read at each record)
    while (w->n > 0) {
        const uint8_t *p = w->p[w->n - 1];
        if (pf) { __builtin_prefetch(p + pf); __builtin_prefetch(p + pf + 64); }
        if (pfw) { pf_ahead *pl = &pa[w->n - 1]; if (w->n > pa_n || pa_jump) { pl->p = p; pl->lim = NULL; pl->pm = w->n <= par_depth() && par_on(); pa_jump = 0; } pa_n = w->n; if (pl->p) pf_ahead_to(pl, p, pfw); }
        op_hdr h; memcpy(&h, p, sizeof h); xl_lap(h.op, rp);
        const void *a = p + 8;
        // EglantinePS5: a state record (vka_state_op's ops, none of which the switches below name) goes straight to vka_state_op, as their first switch's default
        // would, when the DM_VK_LISTS study does not count records: most of a list's records, each took the three switches and the per-op checks. It takes no
        // pass end (vka_state_op answers 1 for each of them). The run of state records from there to the next other record goes in one call (vka_state_run:
        // vka_state_op's cases inlined, no call a record); a record of a size below 8 is taken alone, as before, and cuts the list
        if (fast && vka_state_op_is(h.op)) {
            if (h.size >= 8) { w->p[w->n - 1] = vka_state_run(&S.d, p); continue; }
            vka_state_op(&S.d, h.op, a); VRED("command record of size %u at %p (op %u): the list is cut here", h.size, (const void *)p, h.op); w->n--; continue;
        }
        if (fast && (h.op == OP_END || h.op == OP_JUMP)) { if (h.op == OP_END) w->n--; else { memcpy(&w->p[w->n - 1], a, 8); pa_jump = 1; } continue; }   // (EglantinePS5: as the switches below take them, at once)
        if (rp < 0 ? vka_hitch_rp != 0 : rp) atomic_store_explicit(&vka_rp_op, h.op, memory_order_relaxed);   // (EglantinePS5: the record being replayed, for the stall watchdog, vka.h)
        int bar_kept = 0;   // a game barrier taken inside the open pass (vka_rp_game_barrier): no pass end, no full barrier
        if (h.op == OP_DRAW || h.op == OP_DRAW_IDX) chunk_check();   // before a draw that opens a new pass
        if (h.op == OP_DRAW || h.op == OP_DRAW_IDX || h.op == OP_DISPATCH) chunk_early(h.op == OP_DISPATCH);   // (DM_VK_CHUNK_US)
        if (h.op == OP_CALL && w->n <= 2 && reuse_on()) reuse_study(p);   // (EglantinePS5: DM_VK_REUSE_STUDY)
        if (h.op == OP_CALL && ta_want()) ta_start(w);   // (EglantinePS5, DM_VK_TEX_AHEAD: from this call on)
        if (!deep) {
        if ((h.op == OP_CALL || (h.op == OP_SET_RT && (par_pass() & 9) == 9)) && par_on() && w->n <= par_depth()) { const uint8_t *e = par_run(p, w->n); if (e) { w->p[w->n - 1] = e; continue; } }   // (EglantinePS5: DM_VK_PAR; segments of lists at most DM_VK_PAR_DEPTH deep: the lists inside a segment walked here are not scanned again)
        } else if (par_on()) {   // (EglantinePS5, DM_VK_PAR_DEEP: also at a call of a deeper list, and at a draw record; par_run's comment)
            const int in = w->n <= par_depth();
            const int k = h.op == OP_CALL ? (in ? 0 : 1) : h.op == OP_SET_RT ? ((par_pass() & 9) == 9 && in ? 0 : -1) : h.op == OP_DRAW || h.op == OP_DRAW_IDX ? 2 : -1;
            if (k >= 0) { g_dp_kind = k; const uint8_t *e = par_run(p, w->n); g_dp_kind = 0; if (e) { w->p[w->n - 1] = e; continue; } }
        }
        if (g_lst.on > 0) {   // (study: DM_VK_LISTS; EglantinePS5: not when it is off, -1: every record that is no state record counted into it unread)
            int seg = g_lst.n - 1;
            if (h.op == OP_CALL && w->n <= 2 && g_lst.n < LST_MAX) { seg = g_lst.n++; g_lst.draws[seg] = g_lst.rts[seg] = g_lst.recs[seg] = 0; g_lst.depth[seg] = (uint8_t)w->n; }
            else if (w->n == 1) seg = -1;
            if (seg >= 0) { g_lst.recs[seg]++; if (h.op == OP_DRAW || h.op == OP_DRAW_IDX) g_lst.draws[seg]++; if (h.op == OP_SET_RT) g_lst.rts[seg]++; }
            else if (h.op == OP_DRAW || h.op == OP_DRAW_IDX) g_lst.root_draws++;
        }
        switch (h.op) {   // a render pass a draw opened stays open across draws and state; anything else closes it first
        case OP_END: case OP_BEGIN: case OP_JUMP: case OP_CALL: case OP_SIGNAL_EVENT: case OP_REPORT_COUNTER: case OP_FENCE_SYNC: case OP_RENDER_COND: case OP_RESET_COUNTER:
        case OP_SCISSOR: case OP_COPY_STRIDE: case OP_DRAW: case OP_DRAW_IDX: case OP_ENABLE_COND: break;
        case OP_DEBUG_LABEL: if (g_cb && V.label_begin && ((const p_debug_label *)a)->what != LABEL_MARKER) vka_rp_end(); break;   // (a group begins and ends outside passes)
        case OP_SET_RT: if (g_cb && !vka_pass_keep()) vka_rp_end(); break;
        case OP_BARRIER: if (g_cb) { int32_t bits; memcpy(&bits, a, 4); bar_kept = vka_rp_game_barrier((uint32_t)bits); if (!bar_kept) vka_rp_end();
                                     if (vka_dlog_frame != ~0ull && vka_dlog_frame == g_frame) VLOG("  the game's barrier, bits %#x%s", (unsigned)bits, bar_kept ? " (taken inside the open pass: no full barrier)" : ""); } break;
        case OP_CLEAR_COLOR: case OP_CLEAR_DS: break;   // the pass is ended by the next draw over other targets, or the clear (vka_rp_clear)
        default: if (g_cb && !vka_state_op(&S.d, h.op, a)) vka_rp_end(); else if (!g_cb) vka_state_op(&S.d, h.op, a); break;
        }
        switch (h.op) {
        case OP_END: w->n--; continue;   // (the list that called it already points past the call)
        case OP_BEGIN: break;
        case OP_JUMP: memcpy(&w->p[w->n - 1], a, 8); pa_jump = 1; continue;
        case OP_CALL: { const uint8_t *const t = vka_call_list(a); w->p[w->n - 1] = p + h.size;
            if (__builtin_expect(vka_pd_live, 0)) { uint64_t th; memcpy(&th, a, 8);   // (EglantinePS5, DM_VK_PASS_DUMP: where in the frame the game calls a list it never recorded)
                if (!th) vka_pd_log("pass dump: a call of a null command handle here (its record at %p, %d lists deep; targets: color %llu, depth %llu)", (const void *)p, w->n, S.has_rt && S.rt.n > 0 && S.rt.color[0] ? (unsigned long long)S.rt.color[0]->serial : 0ull,
                              S.has_rt && S.rt.depth ? (unsigned long long)S.rt.depth->serial : 0ull); }
            if (w->n < WDEPTH) w->p[w->n++] = t; else VRED_ONCE("command lists nested deeper than 16");
            continue; }
        case OP_WAIT_EVENT: if (V.multi) evsem_wait(a); else if (g_ord_on) { if (ord_wait(p, a)) return; } else ev_wait_one(a); break;   // (EglantinePS5: DM_VK_EVENT_WAIT)
        case OP_SIGNAL_EVENT: { uint64_t val; uint32_t m, v; memcpy(&val, a, 8); memcpy(&m, (const uint8_t *)a + 8, 4); memcpy(&v, (const uint8_t *)a + 12, 4); post((pop){1, m, v, 0, val});
            EVLOG("frame %llu queue %llu: signal %p %s %u, %llu draws into the submission", (unsigned long long)g_job_frame, (unsigned long long)S.serial, (void *)(uintptr_t)val, m == NVN_EVENT_SIGNAL_MODE_ADD ? "+=" : "=", v, (unsigned long long)(g_stat_draws - g_sub_draws0));
            if (vka_hang_note_near()) vka_hang_note_mem('E', val, 4, v, NULL, 0, NULL);   // (EglantinePS5: a GPU hang's notes, vka.h)
            w->p[w->n - 1] = p + h.size;
            if (V.multi) { evsem_signal((volatile uint32_t *)(uintptr_t)val, m, v); ev_set((volatile uint32_t *)(uintptr_t)val, (int)m, v); continue; }   // (the event is first met at its value before this signal)
            ev_set((volatile uint32_t *)(uintptr_t)val, (int)m, v);
            continue; }
        case OP_REPORT_COUNTER: report_counter(a); break;
        case OP_FENCE_SYNC: {
            if (g_split_i < g_split_n) {   // (EglantinePS5, DM_VK_SYNC_SPLIT: its own fence, given at the submit, signalled by the part ending here)
                const uint64_t fx = g_split[g_split_i++];
                if (g_cb) { vka_rp_end(); g_split_fence = fx; chunk(); g_split_fence = 0; }   // (no part left: the submission's fence completes it)
                break;
            }
            sync_t *s; memcpy(&s, a, 8); nvn_dirty_object_written(s, sizeof *s); s->fence = g_cur_fence ? g_cur_fence : vka_fence_last() + 1; s->fenced = 1; break; }   // the fence this submission commits with
        case OP_RENDER_COND: { const p_render_cond *rc = a;
            if (!S.d.inited) vka_dstate_reset(&S.d);   // (before cond_once is written: the first state record's reset would clear it)
            if (rc->mode >= 2) { S.rc_skip = rc->mode == 3; S.d.cond_once = 0; }
            else { g_dl_cond = rc->addr; S.rc_skip = rc_decide(p, rc->addr, rc->mode & 1); if (S.rc_skip) VKA_FR(FR_COND, 0, 0); S.d.cond_once = rc_turned ? rc->addr : 0; }
            break; }
        case OP_RESET_COUNTER: rc_samples_reset(a, &S.samples); rc_seq(" Z%u", (unsigned)*(const uint8_t *)a); break;
        case OP_ENABLE_COND: { const p_enable_cond *ec = a; int skip = ec->mode == 3;   // (Lichii: as OP_RENDER_COND, for dispatches or copies)
            if (ec->mode < 2) skip = rc_decide(p, ec->addr, (ec->mode & 1) | (ec->target ? 4 : 2));
            if (skip) VKA_FR(FR_COND, ec->target ? 2 : 1, 0);
            if (ec->target) S.copy_skip = skip; else S.compute_skip = skip;
            break; }
        case OP_WAIT_SYNC: { const sync_t *sy; memcpy(&sy, a, 8);
            // EglantinePS5: a decoder's NvRm fences (hle_nvn.c): its frame in guest memory is complete before the commands after the wait upload it (host wait, bounded)
            if (sy && sy->magic == MAGIC('S', 'Y', 'N', 'C') && sy->fenced == NVN_SYNC_NVRM) { if (!nvn_nvrm_sync_wait(sy, 200000000ull)) VRED_ONCE("a command buffer's wait for a decoder's NvRm fence: not reached in 200 ms"); break; }
            if (sy && sy->magic == MAGIC('S', 'Y', 'N', 'C') && sy->fenced && sy->fence) { if (g_ord_on && ord_wait_sync(p, sy->fence)) return; wait_sync(sy->fence); }
            else { static uint64_t nu; if (nu++ < 4) VLOG("a command buffer's wait for a sync with no fence yet (%p, frame %llu, NVN queue %llu): not waited for", (const void *)sy, (unsigned long long)vka_job_frame(), (unsigned long long)S.serial); }   // (EglantinePS5)
            break; }
        case OP_DEBUG_LABEL: if (g_cb && V.label_begin) label_op(a); break;
        default: break;
        }
        if (__builtin_expect(vka_tw_on(), 0) && g_cb) tw_op(h.op, a);
        if (vka_pd_on() && g_cb) pd_op(h.op, a);   // (EglantinePS5: DM_VK_PASS_DUMP)
        if (__builtin_expect(vka_fr_live > 1, 0) && (h.op == OP_CLEAR_BUF || h.op == OP_COPY_B2B || h.op == OP_UPDATE_UB || h.op == OP_COPY_T2B)) {   // (EglantinePS5: DM_VK_FRAME_REC=2)
            uint64_t v[3] = {0}; memcpy(v, a, h.op == OP_COPY_B2B ? 24 : 16);
            if (h.op == OP_CLEAR_BUF) vka_fr_wr("buffer clear", ((const p_clear_buf *)a)->addr, ((const p_clear_buf *)a)->size); else if (h.op == OP_COPY_B2B) vka_fr_wr("buffer copy", v[1], v[2]);
            else if (h.op == OP_UPDATE_UB) vka_fr_wr("inline update", v[0], v[1]); else vka_fr_wr("texture copy", ((const p_copy_b2t *)a)->src, 4); }
        switch (h.op) {
        case OP_CLEAR_BUF: if (g_cb) { const p_clear_buf *cb = a; buf_fill(cb->addr, cb->size, cb->value); vka_barrier(g_cb); } break;
        case OP_COPY_B2B: if (g_cb && !S.copy_skip) { uint64_t s_, d, n; memcpy(&s_, a, 8); memcpy(&d, (const uint8_t *)a + 8, 8); memcpy(&n, (const uint8_t *)a + 16, 8); buf_copy(s_, d, n); vka_barrier(g_cb); }
            else if (g_cb && vka_hang_note_near()) { uint64_t c3[3]; memcpy(c3, a, 24); vka_hang_note_mem('K', c3[1], c3[2], c3[0], NULL, 0, NULL); }   // (EglantinePS5: a GPU hang's notes, vka.h)
            break;
        case OP_UPDATE_UB: g_n_ub++; if (g_cb) { uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, (const uint8_t *)a + 8, 8); buf_update((const uint8_t *)a + 16, d, n); vka_barrier(g_cb); } break;
        case OP_SET_RT: S.rt = *(const p_set_rt *)a; S.has_rt = 1; break;
        case OP_SCISSOR: S.sc = *(const p_scissor *)a; S.has_sc = 1; break;
        case OP_COPY_STRIDE: { const p_copy_stride *cs = a; if (cs->image) S.copy_img_stride = cs->stride; else S.copy_stride = cs->stride; break; }
        case OP_CLEAR_COLOR: if (g_cb) { const clr_ctx x = CLR_MAIN; clear_color(&x, a); } break;
        case OP_CLEAR_DS: if (g_cb) { const clr_ctx x = CLR_MAIN; clear_ds(&x, a); } break;
        case OP_CLEAR_TEX: if (g_cb) clear_tex(a); break;
        case OP_COPY_B2T: if (g_cb && !S.copy_skip) copy_bt(a, 1); break;
        case OP_COPY_T2B: if (vka_hang_note_near()) vka_hang_note_mem('T', ((const p_copy_b2t *)a)->src, 0, (uint64_t)S.copy_skip, NULL, 0, NULL);   // (EglantinePS5: a GPU hang's notes, vka.h)
            if (g_cb && !S.copy_skip) copy_bt(a, 0); break;
        case OP_COPY_T2T: if (g_cb && !S.copy_skip) copy_t2t(a); break;
        case OP_BARRIER: g_n_gbar++; if (g_cb && !bar_kept) vka_barrier(g_cb); break;
        case OP_DRAW: if (!S.rc_skip && g_cb) { p_draw t; g_stat_draws++; g_own_lvl[w->n < 4 ? w->n : 4]++; const uint64_t rt = rs_td(); vka_draw(&S.d, &S.rt, S.has_rt, &S.sc, S.has_sc, draw_rec(a, h.size, &t), NULL); rs_addd(rt); }
            else if (vka_dl_on && S.rc_skip) { p_draw t; vka_dl_note(&S.d, &S.rt, S.has_rt, draw_rec(a, h.size, &t), NULL, NULL, 2); } break;
        case OP_DRAW_IDX: if (!S.rc_skip && g_cb) { p_draw_idx t; g_stat_draws++; g_own_lvl[w->n < 4 ? w->n : 4]++; const uint64_t rt = rs_td(); vka_draw(&S.d, &S.rt, S.has_rt, &S.sc, S.has_sc, NULL, draw_idx_rec(a, h.size, &t)); rs_addd(rt); }
            else if (vka_dl_on && S.rc_skip) { p_draw_idx t; vka_dl_note(&S.d, &S.rt, S.has_rt, NULL, draw_idx_rec(a, h.size, &t), NULL, 2); } break;
        case OP_DISPATCH: if (vka_hang_note_near()) { const p_dispatch *dp = a; static const uint32_t none[6];   // (EglantinePS5: a GPU hang's notes, vka.h)
                vka_hang_note_mem('N', dp->ind, (uint64_t)dp->x * (uint64_t)dp->y * (uint64_t)dp->z, (uint64_t)S.compute_skip, dp->ind ? NULL : none, dp->ind ? 0 : sizeof none, NULL); }
            if (g_cb && !S.compute_skip) vka_dispatch(&S.d, a); break;
        case OP_DRAW_TEX: if (g_cb) draw_texture(a); break;
        case OP_DLSS: if (g_cb) { vka_dlss_eval(g_cb, a); g_stat_ops++; } break;
        case OP_COOPVEC_CONVERT: coopvec_convert(a); break;
        default: break;   // state: taken by vka_state_op above
        }
        if (h.size < 8) { VRED("command record of size %u at %p (op %u): the list is cut here", h.size, (const void *)p, h.op); w->n--; continue; }
        w->p[w->n - 1] = p + h.size;
    }
}
// ---------- EglantinePS5 (DM_VK_SHADER_AHEAD): the look-ahead for the shaders the rest of the walk meets (nvn_recompile_ahead.inc) ----------
// At the first draw or dispatch of a walk that has a stage to translate (vka_draw.c resolve), the records after it to the end of the handle's lists are walked
// with a copy of the queue state: state records through vka_state_run as walk takes them (side-effect free on a copy: the generations they take are new values),
// calls and jumps followed, and at each draw or dispatch the state a draw sets before its shaders are resolved (base instance; group counts and NVN2) before
// vka_sa_note gives the stages that need a translation a job. Render conditions and compute enables that read counters are taken as drawing; mesh draws and
// the records of an indirect-count multi-draw after its first are left. Nothing else is recorded, posted or read. Once a walk; the walk's end drops the jobs
// no draw took (vka_sa_drop)
static walk_t *g_sa_w;      // the walk under way (vka_rp_exec), NULL outside one
static int g_sa_walked;     // its look-ahead was made
static qstate g_sa_q;       // the look-ahead's copy of the queue state
int vka_exec_lookahead(const uint64_t *excl, int nexcl) {
    // (once a walk; again when the one before stopped for want of room and there is room: vka_sa_more, the caller's choice of when)
    if (!g_sa_w || !g_rp_th_set || !pthread_equal(pthread_self(), g_rp_th) || g_sa_w->n <= 0 || (g_sa_walked && !vka_sa_more(1))) return 0;
    g_sa_walked = 1;
    const uint64_t t0 = now_ns();
    walk_t w = *g_sa_w;
    { const uint8_t *p = w.p[w.n - 1]; op_hdr h; memcpy(&h, p, sizeof h); if (h.size < 8) return 0; w.p[w.n - 1] = p + h.size; }   // past the draw or dispatch being made
    g_sa_q = S;
    if (!g_sa_q.d.inited) vka_dstate_reset(&g_sa_q.d);
    vka_sa_scan_begin(excl, nexcl);
    vka_sa_set_rt(g_sa_q.has_rt ? &g_sa_q.rt : NULL);   // (cold-pso2: the targets bound now, then each SET_RT walked: the library jobs' sample count and UINT targets)
    int draws = 0;
    for (long recs = 0; w.n > 0 && recs < 4000000; recs++) {
        const uint8_t *p = w.p[w.n - 1];
        op_hdr h; memcpy(&h, p, sizeof h);
        const void *a = p + 8;
        if (h.size < 8 && h.op != OP_END && h.op != OP_JUMP) break;   // (walk cuts the list there)
        if (vka_state_op_is(h.op)) { w.p[w.n - 1] = vka_state_run(&g_sa_q.d, p); continue; }
        switch (h.op) {
        case OP_END: w.n--; continue;
        case OP_JUMP: memcpy(&w.p[w.n - 1], a, 8); continue;
        case OP_CALL: { const uint8_t *const t = vka_call_list(a); w.p[w.n - 1] = p + h.size; if (w.n < WDEPTH) w.p[w.n++] = t; continue; }
        case OP_SET_RT: g_sa_q.rt = *(const p_set_rt *)a; g_sa_q.has_rt = 1; vka_sa_set_rt(&g_sa_q.rt); break;
        case OP_RENDER_COND: { const p_render_cond *rc = a; g_sa_q.rc_skip = rc->mode == 3; break; }
        case OP_ENABLE_COND: { const p_enable_cond *ec = a; if (!ec->target) g_sa_q.compute_skip = ec->mode == 3; break; }
        case OP_DRAW: case OP_DRAW_IDX: {
            if (g_sa_q.rc_skip) break;
            p_draw t; p_draw_idx ti;
            const p_draw *dw = h.op == OP_DRAW ? draw_rec(a, h.size, &t) : NULL; const p_draw_idx *di = dw ? NULL : draw_idx_rec(a, h.size, &ti);
            const int prim = (dw ? dw->prim : di->prim) & ~NVN_PRIM_TF;
            if ((prim == NVN_PRIM_MESH && !vka_sa_mesh_fs()) || prim == NVN_PRIM_MESH_3D || ((dw ? dw->mdi_cnt : di->mdi_cnt) && (dw ? dw->mdi_i : di->mdi_i) > 0)) break;
            g_sa_q.d.b.base_instance = (uint32_t)(dw ? dw->base_instance : di->base_instance);
            draws++;
            if (!vka_sa_note(&g_sa_q.d, prim)) goto out;
            break; }
        case OP_DISPATCH: {
            if (g_sa_q.compute_skip) break;
            const p_dispatch *dp = a;
            g_sa_q.d.b.dispatch[0] = (uint32_t)dp->x; g_sa_q.d.b.dispatch[1] = (uint32_t)dp->y; g_sa_q.d.b.dispatch[2] = (uint32_t)dp->z; g_sa_q.d.b.nvn2 = (uint32_t)vka_nvn2();
            draws++;
            if (!vka_sa_note(&g_sa_q.d, -1)) goto out;
            break; }
        default: break;
        }
        w.p[w.n - 1] = p + h.size;
    }
out:
    vka_sa_scan_end(now_ns() - t0, draws);
    return 1;
}
void vka_rp_event(volatile uint32_t *val, int mode, uint32_t v) { EVLOG("frame %llu: event %p = %u by the CPU, in its turn", (unsigned long long)g_job_frame, (void *)val, v); ev_set(val, mode, v); if (V.multi && vka_ok()) evsem_cpu(val, mode, v); }
static void exec_walk(walk_t *wp);
void vka_rp_exec(const uint8_t *handle, uint64_t fence) {
    if (fence) g_cur_fence = fence;
    vka_t_fence = g_cur_fence ? g_cur_fence : vka_fence_last() + 1;   // (EglantinePS5: what this thread's lookups record for, vka_tex.c DM_VK_IMG_CHECK; inline: reserved at the commit)
    if (!handle) return;
    vka_evlog = evlog_on();   // (EglantinePS5: DM_VK_EVENT_LOG)
    walk_t w = {{handle}, 1};
    exec_walk(&w);
}
// (EglantinePS5, DM_VK_EVENT_ORDER: "Queues that stop at each other's events") entry k from where it stopped: 1 = its lists are through, 0 = it stopped at a wait again
static int ord_run(int k) {
    ord_ent *e = &g_ord[k];
    if (S.serial != e->serial) {   // another queue's state from here on, in a part of its own (which starts with nothing bound)
        vka_rp_end(); if (g_cb && !chunk()) vka_dyn_invalidate();
        vka_rp_queue_activate(e->serial); vka_rp_set_queue_origin(e->origin); vka_fr_q = (int)S.serial; VKA_FR(FR_SUB, 1000 + S.serial, 0);
    }
    if (e->mid && (e->has_we || e->nws)) { g_ord_pass = e->w.p[e->w.n - 1]; g_ords.resumed++; EVLOG("frame %llu queue %llu: goes on", (unsigned long long)g_job_frame, (unsigned long long)S.serial); }
    e->has_we = e->ready = e->nws = 0; g_ord_cur = k;
    for (; e->i < e->nh; e->i++, e->mid = 0) {
        if (!e->mid) { if (!e->h[e->i]) continue; memset(&e->w, 0, sizeof e->w); e->w.p[0] = e->h[e->i]; e->w.n = 1; e->mid = 1; }
        g_ord_hit = 0; g_ord_on = 1; exec_walk(&e->w); g_ord_on = 0;
        if (g_ord_hit == 1) { e->has_we = 1; e->we = g_ord_we; } else if (g_ord_hit) { e->nws = 1; e->ws[0] = g_ord_ws; }
        if (g_ord_hit) { g_ord_cur = -1; return 0; }
    }
    g_ord_cur = -1; g_ord_pass = NULL; return 1;
}
static void ord_forget(uint64_t serial) {   // (a finalized queue's work set aside: gone, its fences those of their own submissions again)
    for (int k = g_nord - 1; k >= 0; k--) if (g_ord[k].serial == serial) { typeof(g_ordf[0]) *r = &g_ordf[g_ord[k].fence % 64]; if (atomic_load(&r->f) == g_ord[k].fence) atomic_store(&r->to, g_ord[k].fence);
        VRED_ONCE("DM_VK_EVENT_ORDER: a queue was finalized with work waiting for an event: left out"); free((void *)g_ord[k].h); g_nord--; memmove(&g_ord[k], &g_ord[k + 1], (size_t)(g_nord - k) * sizeof *g_ord); } }
static int ord_ready(int k) {
    ord_ent *e = &g_ord[k]; for (int i = 0; i < k; i++) if (g_ord[i].serial == e->serial) return 0;   // (a queue's submissions in their order)
    for (int i = 0; i < e->nws; i++) if (ord_fence_pending(e->ws[i], k)) return 0;
    return !e->has_we || e->ready || ord_met(&e->we);
}
int vka_first_wait(const uint8_t *const *h, int nh, volatile uint32_t **val, int *eq, uint32_t *v) {   // (nothing is replayed: the records before the first work are read)
    int left = 4096;
    for (int i = 0; i < nh; i++) { if (!h[i]) continue; walk_t w = {{h[i]}, 1};
        while (w.n > 0 && left-- > 0) { const uint8_t *p = w.p[w.n - 1]; op_hdr o; memcpy(&o, p, sizeof o); const void *a = p + 8;
            if (o.op == OP_END) { w.n--; continue; }
            if (o.op == OP_JUMP) { memcpy(&w.p[w.n - 1], a, 8); continue; }
            if (o.size < 8) return 0;
            w.p[w.n - 1] = p + o.size;
            if (o.op == OP_CALL) { const uint8_t *t = vka_call_list(a); if (!t || w.n == WDEPTH) return 0; w.p[w.n++] = t; continue; }
            if (o.op == OP_WAIT_EVENT) { const p_wait_event *e = a; *val = e->val; *eq = e->mode == NVN_EVENT_WAIT_MODE_EQUAL; *v = e->value; return 1; }
            if (o.op == OP_DRAW || o.op == OP_DRAW_IDX || o.op == OP_DISPATCH || o.op == OP_SIGNAL_EVENT || o.op == OP_COPY_B2B || o.op == OP_UPDATE_UB || o.op == OP_CLEAR_COLOR || o.op == OP_CLEAR_DS) return 0; }
        if (left <= 0) return 0; }
    return 0;
}
int vka_rp_order_on(void) { return g_nord || (VKA_ENV("DM_VK_EVENT_ORDER", 0) > 0 && !V.multi && !g_split_n && !vka_rc_submit_mode()); }
void vka_rp_exec_ordered(const uint8_t **h, int nh, uint64_t fence, int origin_ll, const uint64_t *wait, int nwait, int last) {   // last: the presenting queue's submission
    g_cur_fence = fence; vka_t_fence = fence; vka_evlog = evlog_on(); atomic_store_explicit(&g_ord_used, 1, memory_order_relaxed); g_ords.subs++;
    const uint64_t own = S.serial; const int off = VKA_ENV("DM_VK_EVENT_ORDER", 0) <= 0;   // (switched off with work set aside: all of it now)
    ord_ent *e = &g_ord[g_nord++]; memset(e, 0, sizeof *e);   // (there is room: a full table is emptied below)
    e->serial = own; e->fence = fence; e->h = h; e->nh = nh; e->origin = origin_ll;
    for (int i = 0; i < nwait; i++) if (ord_fence_pending(wait[i], g_nord - 1)) e->ws[e->nws++] = wait[i];
    EVLOG("frame %llu: submission of queue %llu, fence %llu, %d lists, %d other queues' work set aside", (unsigned long long)g_job_frame, (unsigned long long)own, (unsigned long long)fence, nh, g_nord - 1);
    while (g_nord) {
        int k = 0; while (k < g_nord && !ord_ready(k)) k++;
        if (k == g_nord) {
            if (!last && !off && g_nord < ORD_N) break;   // (the rest: in a later submission)
            // Nothing can go on: this submission's own wait first, else the oldest, is let through, as every wait was before
            for (k = g_nord - 1; k > 0 && g_ord[k].fence != fence; k--) {}
            for (int i = 0; i < k; i++) if (g_ord[i].serial == g_ord[k].serial) { k = i; break; }
            const int mem = g_ord[k].has_we && ev_sat(&g_ord[k].we, *g_ord[k].we.val); g_ords.passed++; g_ords.memory += (uint64_t)mem; if (g_ord[k].has_we) VKA_FR(FR_SUB, 2000 + g_ord[k].serial, 0);   // (as ev_wait_one's)
            static int said; if (said++ < 8) VLOG("DM_VK_EVENT_ORDER: frame %llu: queue %llu's wait for %p (%s %u) let through: nothing walked signals it (order %u, memory %u)", (unsigned long long)g_job_frame, (unsigned long long)g_ord[k].serial, (void *)g_ord[k].we.val,
                                                  g_ord[k].we.mode == NVN_EVENT_WAIT_MODE_EQUAL ? "==" : ">=", g_ord[k].we.value, g_ord[k].has_we ? ev_get(g_ord[k].we.val) : 0, g_ord[k].has_we ? *g_ord[k].we.val : 0);
        }
        if (!ord_run(k)) continue;
        if (g_ord[k].fence != fence) { typeof(g_ordf[0]) *r = &g_ordf[g_ord[k].fence % 64]; if (atomic_load(&r->f) == g_ord[k].fence) atomic_store(&r->to, fence); }
        free((void *)g_ord[k].h); g_nord--; memmove(&g_ord[k], &g_ord[k + 1], (size_t)(g_nord - k) * sizeof *g_ord);
    }
    if (ord_fence_pending(fence, -1)) { typeof(g_ordf[0]) *r = &g_ordf[fence % 64]; atomic_store(&r->to, 0); atomic_store(&r->f, fence); }   // (before its commit: its fence can read as done only after)
    if (S.serial != own) { vka_rp_end(); vka_rp_queue_activate(own); vka_rp_set_queue_origin(origin_ll); }
    if (now_ns() >= g_ords.next) { static uint64_t f0; const uint64_t f = g_job_frame, n = f > f0 ? f - f0 : 1; static typeof(g_ords) l; f0 = f; g_ords.next = now_ns() + 10000000000ull;
        VLOG("DM_VK_EVENT_ORDER: a frame, over %llu frames: %.2f waits of queues for events, %.2f stopped their queue (the order changed), %.2f went on later, %.2f let through (%.2f with the value in memory), %.2f met by a CPU signal queued behind", (unsigned long long)n,
             (double)(g_ords.waits - l.waits) / (double)n, (double)(g_ords.held - l.held) / (double)n, (double)(g_ords.resumed - l.resumed) / (double)n, (double)(g_ords.passed - l.passed) / (double)n, (double)(g_ords.memory - l.memory) / (double)n, (double)(g_ords.cpu - l.cpu) / (double)n);
        l = g_ords; }
}
static void exec_walk(walk_t *wp) {
    if (g_lst.on >= 0) {
        if (!g_lst.on) { int v = VKA_ENV("DM_VK_LISTS", 0); g_lst.on = v > 0 ? 1 : -1; }
        if (g_lst.on > 0) { g_lst.n = 0; g_lst.root_draws = 0; }
    }
    if (ta_want()) ta_start(wp);   // (EglantinePS5, DM_VK_TEX_AHEAD: a burst under way: the whole walk)
    g_sa_w = wp; walk(wp); g_sa_w = NULL; xl_stop(g_frame);
    ta_stop();
    if (g_sa_walked) { g_sa_walked = 0; vka_sa_drop(); }   // (EglantinePS5, DM_VK_SHADER_AHEAD: the jobs no draw of the walk took)
    if (g_lst.on > 0) {
        uint32_t tot = g_lst.root_draws; for (int i = 0; i < g_lst.n; i++) tot += g_lst.draws[i];
        if (tot > 1000 && g_lst.seen++ % 40 == 0 && g_lst.logged < VKA_ENV("DM_VK_LISTS", 0)) {   // (every 40th: across the run)
            g_lst.logged++;
            char b[6144]; int k = snprintf(b, sizeof b, "submission lists at frame %llu: %u draws, %u at the root, %d calls (depth:draws/rt-sets/records):", (unsigned long long)g_frame, tot, g_lst.root_draws, g_lst.n);
            // the 24 lists with the most draws, in submission order (index:depth:draws/rt-sets/records)
            uint32_t cut = 0; { uint32_t top[24] = {0}; for (int i = 0; i < g_lst.n; i++) { uint32_t v = g_lst.draws[i]; for (int j = 0; j < 24; j++) if (v > top[j]) { uint32_t x = top[j]; top[j] = v; v = x; } } cut = top[23] ? top[23] : 1; }
            int shown = 0;
            for (int i = 0; i < g_lst.n && k < (int)sizeof b - 60 && shown < 24; i++) if (g_lst.draws[i] >= cut) { shown++; k += snprintf(b + k, sizeof b - k, " #%d %u:%u/%u/%u", i, g_lst.depth[i], g_lst.draws[i], g_lst.rts[i], g_lst.recs[i]); }
            VLOG("%s", b);
        }
    }
}

// Lichii: the teardown (vka_dev.c vka_destroy, after every thread left): the submissions' command pool (their command buffers with it), the queue events' and the
// conversion's semaphores, the masked stencil clear's pipelines, the timestamp query pools
void vka_exec_destroy(void) {
    if (g_pool) vk.vkDestroyCommandPool(V.dev, g_pool, NULL);
    for (int i = 0; i < g_nevs; i++) {
        for (int q = 0; q < NVN_DIRECT_MAX_QUEUES; q++) if (g_evs[i].qs[q]) vk.vkDestroySemaphore(V.dev, g_evs[i].qs[q], NULL);
        for (int k = 0; k < g_evs[i].ng; k++) vk.vkDestroySemaphore(V.dev, g_evs[i].g[k].sem, NULL);
    }
    if (g_coop_sem) vk.vkDestroySemaphore(V.dev, g_coop_sem, NULL);
    for (int i = 0; i < g_nsmc; i++) vk.vkDestroyPipeline(V.dev, g_smc[i].p, NULL);
    if (g_smc_lay) vk.vkDestroyPipelineLayout(V.dev, g_smc_lay, NULL);
    if (g_smc_vs) vk.vkDestroyShaderModule(V.dev, g_smc_vs, NULL);
    PFN_vkDestroyQueryPool destroy_qp = (PFN_vkDestroyQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkDestroyQueryPool");
    if (g_qp) destroy_qp(V.dev, g_qp, NULL);
    if (g_sqp) destroy_qp(V.dev, g_sqp, NULL);
    free(g_post); free(g_qt);
}
// (vka_enc.c vka_enc_where) the name of a call record's function of this file, NULL if another file's
const char *vka_exec_call_name(const void *fn) {
    #define CN(f) if (fn == (const void *)f) return #f;
    CN(commit_async) CN(sub_begin_cmds) CN(sl_end) CN(fence_cpu_run) CN(part_begin) CN(part_submit) CN(seg_write) CN(gg_write) CN(label_call)
    #undef CN
    return NULL;
}
#endif
