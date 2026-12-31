// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// GPU time by step (DM_VK_GPUPROF=n, live): one frame in every n (n >= 1) gets a GPU timestamp after each full barrier the replay records (vka_barrier) and at the start of
// each submission and of each part of one (vka_exec.c chunk). Every full barrier waits for all earlier work, so the time between two timestamps is the GPU time of what was
// recorded between them: one render pass, or the clears / copies / uploads of one op. Once the frame's last submission is done the log gets one "gpu prof" block:
// the frame's GPU time by kind (passes, transfers, barriers with nothing between them) and the steps that cost most, each with the recording site of the barrier that
// ended it (file:line), the draws in it and the pass's attachments. Gaps between submissions and parts (the GPU waiting for recording) are left out.
// It costs a stall per profiled frame (timestamps), nothing when off (one cached switch read per submission)
#if defined(__ANDROID__)
#include "vka.h"
#include <stdlib.h>
#include <string.h>

enum { NQ = 8192, DESC = 144 };   // (EglantinePS5: 8192 for DM_VK_GPUPROF_DRAWS; 144: a draw's line with its instances and offsets)
typedef struct { const char *file; int line; int kind; uint64_t draws, passes, ops; char desc[DESC]; int tids[8]; uint8_t ntid; } gp_mark;   // (tids: a draw's textures, DM_VK_GPUPROF_DRAWS)   // kind: 0 barrier, 1 submission start, 2 part start, 3 commit
static gp_mark g_m[NQ]; static int g_n;
static VkQueryPool g_qp; static int g_ok = -1; static double g_tick_ns;
static PFN_vkCmdWriteTimestamp g_write; static PFN_vkCmdResetQueryPool g_reset; static PFN_vkGetQueryPoolResults g_get;
static int g_state;                     // 0 idle, 1 recording the profiled frame, 2 waiting for its last fence
static uint64_t g_frame, g_last_frame, g_fence; static VkCommandBuffer g_cb;
static char g_pass[DESC]; static int g_pass_new;   // the last pass opened (vka_gp_pass), taken by the next mark
static uint64_t g_sub_frame; static int g_sub_frame_set;
int vka_gp_active;                      // marks are taken (read by vka_barrier)

void vka_gp_sub_frame(uint64_t f) { g_sub_frame = f; g_sub_frame_set = 1; }   // the replay worker: the game frame of the submission it replays next
static int init(void) {
    if (g_ok >= 0) return g_ok;
    g_ok = 0;
    g_write = (PFN_vkCmdWriteTimestamp)vk.vkGetDeviceProcAddr(V.dev, "vkCmdWriteTimestamp"); g_reset = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool");
    g_get = (PFN_vkGetQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkGetQueryPoolResults");
    PFN_vkCreateQueryPool create = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool");
    VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = NQ};
    if (!g_write || !g_reset || !g_get || !create || create(V.dev, &ci, NULL, &g_qp) || V.props.limits.timestampPeriod <= 0) { VRED("gpu prof: no timestamp query pool"); return 0; }
    g_tick_ns = V.props.limits.timestampPeriod; g_ok = 1;
    return 1;
}
static void mark(VkCommandBuffer cb, int kind, const char *file, int line) {
    if (g_n >= NQ) return;
    gp_mark *m = &g_m[g_n]; m->file = file; m->line = line; m->kind = kind;
    uint64_t sk, di, pi; vka_draw_stats(&m->draws, &sk, &di, &pi); (void)sk; (void)di; (void)pi;
    extern uint64_t vka_n_rp; m->passes = vka_n_rp; uint64_t subs, rec; vka_exec_counts(&m->ops, &subs, &rec);
    if (g_pass_new) { memcpy(m->desc, g_pass, DESC); g_pass_new = 0; } else m->desc[0] = 0;
    vka_enc_sync();
    g_write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_qp, (uint32_t)g_n);
    g_n++;
}
void vka_gp_mark(VkCommandBuffer cb, const char *file, int line) { if (cb == g_cb) mark(cb, 0, file, line); }
void vka_gp_pass(const char *desc) { if (vka_gp_active) { snprintf(g_pass, DESC, "%s", desc); g_pass_new = 1; } }
void vka_gp_part(VkCommandBuffer cb) { if (!vka_gp_active) return; g_cb = cb; mark(cb, 2, "part", 0); }
// EglantinePS5 (DM_VK_GPUPROF_DRAWS=1): a timestamp after each draw of the profiled frame, described (the shaders), so the costliest draws of a pass show
void vka_gp_draw(VkCommandBuffer cb, const char *desc, const int *tids, int ntid) {
    if (!vka_gp_active || cb != g_cb || g_n >= NQ - 64) return;
    const int keep = g_pass_new; char save[DESC]; memcpy(save, g_pass, DESC); g_pass_new = 0;
    mark(cb, 4, "draw", 0); snprintf(g_m[g_n - 1].desc, DESC, "%s", desc);
    gp_mark *m = &g_m[g_n - 1]; m->ntid = (uint8_t)(ntid > 8 ? 8 : ntid < 0 ? 0 : ntid); for (int i = 0; i < m->ntid; i++) m->tids[i] = tids[i];
    memcpy(g_pass, save, DESC); g_pass_new = keep;
}

typedef struct { int i; double ms; } step;
static int by_ms(const void *a, const void *b) { double d = ((const step *)b)->ms - ((const step *)a)->ms; return d > 0 ? 1 : d < 0 ? -1 : 0; }
static void report(void) {
    static uint64_t t[NQ];
    if (g_get(V.dev, g_qp, 0, (uint32_t)g_n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT)) { VLOG("gpu prof: frame %llu: results not ready", (unsigned long long)g_frame); return; }
    static step s[NQ]; int ns = 0; double tot = 0, pass = 0, xfer = 0, bare = 0, first = 0; int npass = 0;
    for (int i = 1; i < g_n; i++) {
        if (g_m[i].kind == 1 || g_m[i].kind == 2) continue;   // the gap before a submission or part: the GPU waited for recording
        double ms = t[i] > t[i - 1] ? (t[i] - t[i - 1]) * g_tick_ns / 1e6 : 0;
        tot += ms; s[ns++] = (step){i, ms};
        if (g_m[i].passes > g_m[i - 1].passes || g_m[i].kind == 4 || g_m[i - 1].kind == 4) { pass += ms; if (g_m[i].passes > g_m[i - 1].passes) npass++; }
        else if (g_m[i].ops > g_m[i - 1].ops || g_m[i].draws > g_m[i - 1].draws || !strncmp(g_m[i].desc, "dispatch ", 9)) xfer += ms;   // (Lichii: a dispatch, vka_dispatch)
        else bare += ms;
        if (g_m[i - 1].kind == 1) first += ms;
    }
    VLOG("gpu prof: frame %llu: %d timestamps, %.2f ms GPU: passes %.2f ms (%d), clears / copies / dispatches %.2f ms, steps with nothing recorded (barriers, uploads, writebacks) %.2f ms",
         (unsigned long long)g_frame, g_n, tot, pass, npass, xfer, bare);
    if (VKA_ENV("DM_VK_GPUPROF_LIST", 0))   // every step in order
        for (int k = 0; k < ns; k++) { const gp_mark *a = &g_m[s[k].i - 1], *b = &g_m[s[k].i];
            VLOG("gpu prof: step #%d %.3f ms: %s:%d, %llu draws, %llu ops%s%s", s[k].i, s[k].ms, b->file, b->line, (unsigned long long)(b->draws - a->draws),
                 (unsigned long long)(b->ops - a->ops), b->desc[0] ? "; pass " : "", b->desc); }
    qsort(s, (size_t)ns, sizeof *s, by_ms);
    for (int k = 0; k < ns && k < 16; k++) {
        const gp_mark *a = &g_m[s[k].i - 1], *b = &g_m[s[k].i];
        VLOG("gpu prof:  #%d %.3f ms: %s:%d, %llu draws, %llu passes, %llu ops%s%s", s[k].i, s[k].ms, b->file, b->line, (unsigned long long)(b->draws - a->draws),
             (unsigned long long)(b->passes - a->passes), (unsigned long long)(b->ops - a->ops), b->desc[0] ? "; pass " : "", b->desc);
        if (b->kind == 4 && s[k].ms > 0.5)   // (EglantinePS5: the costly draw's textures)
            for (int j = 0; j < b->ntid; j++) { char w[320]; vka_tex_id_desc(b->tids[j], w, sizeof w); VLOG("gpu prof:     texture ID %d: %s", b->tids[j], w); }
    }
    // by barrier site: count and time
    struct { const char *f; int l; int n; double ms; } site[64]; int nsite = 0;
    for (int k = 0; k < ns; k++) { const gp_mark *b = &g_m[s[k].i]; int j = 0;
        while (j < nsite && !(site[j].l == b->line && site[j].f == b->file)) j++;
        if (j == nsite) { if (nsite == 64) continue; site[nsite++] = (typeof(site[0])){b->file, b->line, 0, 0}; }
        site[j].n++; site[j].ms += s[k].ms; }
    char line[1200]; size_t ln = 0; line[0] = 0;
    for (int j = 0; j < nsite && ln < sizeof line; j++) ln += (size_t)snprintf(line + ln, sizeof line - ln, " %s:%d %dx %.2fms;", site[j].f, site[j].l, site[j].n, site[j].ms);
    VLOG("gpu prof: by site:%s", line);
}
// mtl_sub_begin, after the command buffer begins: arms the profile at a new frame, reports a finished one
void vka_gp_sub_begin(VkCommandBuffer cb, uint64_t frame) {
    if (g_sub_frame_set) frame = g_sub_frame;
    if (g_state == 2 && vka_done() >= g_fence) { report(); g_state = 0; }
    if (g_state == 1 && frame != g_frame) { g_state = 2; vka_gp_active = 0; g_cb = VK_NULL_HANDLE; }
    if (g_state == 2 && vka_done() >= g_fence) { report(); g_state = 0; }
    if (g_state == 0) {
        int every = VKA_ENV("DM_VK_GPUPROF", 0);
        if (every <= 0 || frame == g_frame || (g_last_frame && frame < g_last_frame + (uint64_t)every) || !init()) return;
        g_state = 1; g_frame = g_last_frame = frame; g_n = 0; vka_gp_active = 1; g_pass_new = 0;
        g_reset(cb, g_qp, 0, NQ);
    }
    if (g_state == 1) { g_cb = cb; mark(cb, 1, "submission", 0); }
}
void vka_gp_commit(VkCommandBuffer cb, uint64_t fence) { if (g_state == 1 && cb == g_cb) { mark(cb, 3, "commit", 0); g_fence = fence; } }

// Lichii: the teardown (vka_dev.c vka_destroy)
static void probe_destroy(void);
void vka_gprof_destroy(void) {
    if (g_qp) ((PFN_vkDestroyQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkDestroyQueryPool"))(V.dev, g_qp, NULL);
    probe_destroy();   // (EglantinePS5)
}
// ---------- EglantinePS5 (measurement): the GPU probe, device memory by type, the extra line (vka.h "why a frame's GPU busy time doubles") ----------
// Bench-cqw2-1p (warm, one player) ran 87-108 s at 93.8 %: its frames' GPU busy time was 10-17 ms (max 35-56) where the same race's other run, and the rest of this one,
// had 6-8 ms, for as many draws, passes and barriers, with the CPU clock steady. Either the GPU ran slower (its clock, or other work on it), or the same work cost more
// (memory: where it is, how it is mapped; pipelines: a fast-linked one in an optimized one's place), or work outside the frame's passes grew. These tell them apart.

uint64_t vka_frame(void);
// -- The probe (DM_VK_GPU_PROBE, live, default 1): a command buffer of its own once a second (two in turn, each with its fence): a full barrier (everything before it on
// the queue done), a timestamp, 1024 workgroups of 64 threads each running two dependent FMA chains of 2048 steps (no memory: its time follows the shader clock and
// whether anything else shares the shader units), a full barrier, a timestamp, 256 workgroups reading a 16 MiB device-local buffer once (the memory's bandwidth through
// large pages), a full barrier, a timestamp. Read once its fence is done, at a later tick. About 0.1-0.3 ms of GPU time a second
/* probe.comp (glslangValidator -V --target-env vulkan1.1):
#version 450
layout(local_size_x = 64) in;
layout(push_constant) uniform P { uint mode; uint iters; uint words; uint seed; } pc;
layout(std430, set = 0, binding = 0) buffer B { uvec4 v[]; } b;
void main() {
    uint id = gl_GlobalInvocationID.x;
    if (pc.mode == 0u) {
        float a = float(id ^ pc.seed), c = 1.0001, d = 0.5;
        for (uint i = 0u; i < pc.iters; i++) { a = fma(a, c, d); d = fma(d, c, a); }
        if (floatBitsToUint(a) == pc.seed && floatBitsToUint(d) == pc.seed) b.v[0].x = id;
    } else {
        uint stride = gl_NumWorkGroups.x * 64u;
        uvec4 acc = uvec4(0u);
        for (uint i = id; i < pc.words; i += stride) acc ^= b.v[i];
        if (acc.x == pc.seed && acc.y == pc.seed + 1u) b.v[0].y = acc.z;
    }
}
*/
static const uint32_t vka_gpu_probe_spv[] = {
0x07230203,0x00010300,0x0008000b,0x0000008a,0x00000000,0x00020011,0x00000001,0x0006000b,
0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
0x0007000f,0x00000005,0x00000004,0x6e69616d,0x00000000,0x0000000b,0x00000057,0x00060010,
0x00000004,0x00000011,0x00000040,0x00000001,0x00000001,0x00030003,0x00000002,0x000001c2,
0x00040005,0x00000004,0x6e69616d,0x00000000,0x00030005,0x00000008,0x00006469,0x00080005,
0x0000000b,0x475f6c67,0x61626f6c,0x766e496c,0x7461636f,0x496e6f69,0x00000044,0x00030005,
0x00000010,0x00000050,0x00050006,0x00000010,0x00000000,0x65646f6d,0x00000000,0x00050006,
0x00000010,0x00000001,0x72657469,0x00000073,0x00050006,0x00000010,0x00000002,0x64726f77,
0x00000073,0x00050006,0x00000010,0x00000003,0x64656573,0x00000000,0x00030005,0x00000012,
0x00006370,0x00030005,0x0000001e,0x00000061,0x00030005,0x00000025,0x00000063,0x00030005,
0x00000027,0x00000064,0x00030005,0x00000029,0x00000069,0x00030005,0x0000004f,0x00000042,
0x00040006,0x0000004f,0x00000000,0x00000076,0x00030005,0x00000051,0x00000062,0x00040005,
0x00000056,0x69727473,0x00006564,0x00070005,0x00000057,0x4e5f6c67,0x6f576d75,0x72476b72,
0x7370756f,0x00000000,0x00030005,0x0000005d,0x00636361,0x00030005,0x0000005f,0x00000069,
0x00040047,0x0000000b,0x0000000b,0x0000001c,0x00030047,0x00000010,0x00000002,0x00050048,
0x00000010,0x00000000,0x00000023,0x00000000,0x00050048,0x00000010,0x00000001,0x00000023,
0x00000004,0x00050048,0x00000010,0x00000002,0x00000023,0x00000008,0x00050048,0x00000010,
0x00000003,0x00000023,0x0000000c,0x00040047,0x0000004e,0x00000006,0x00000010,0x00030047,
0x0000004f,0x00000002,0x00050048,0x0000004f,0x00000000,0x00000023,0x00000000,0x00040047,
0x00000051,0x00000021,0x00000000,0x00040047,0x00000051,0x00000022,0x00000000,0x00040047,
0x00000057,0x0000000b,0x00000018,0x00040047,0x00000089,0x0000000b,0x00000019,0x00020013,
0x00000002,0x00030021,0x00000003,0x00000002,0x00040015,0x00000006,0x00000020,0x00000000,
0x00040020,0x00000007,0x00000007,0x00000006,0x00040017,0x00000009,0x00000006,0x00000003,
0x00040020,0x0000000a,0x00000001,0x00000009,0x0004003b,0x0000000a,0x0000000b,0x00000001,
0x0004002b,0x00000006,0x0000000c,0x00000000,0x00040020,0x0000000d,0x00000001,0x00000006,
0x0006001e,0x00000010,0x00000006,0x00000006,0x00000006,0x00000006,0x00040020,0x00000011,
0x00000009,0x00000010,0x0004003b,0x00000011,0x00000012,0x00000009,0x00040015,0x00000013,
0x00000020,0x00000001,0x0004002b,0x00000013,0x00000014,0x00000000,0x00040020,0x00000015,
0x00000009,0x00000006,0x00020014,0x00000018,0x00030016,0x0000001c,0x00000020,0x00040020,
0x0000001d,0x00000007,0x0000001c,0x0004002b,0x00000013,0x00000020,0x00000003,0x0004002b,
0x0000001c,0x00000026,0x3f800347,0x0004002b,0x0000001c,0x00000028,0x3f000000,0x0004002b,
0x00000013,0x00000030,0x00000001,0x00040017,0x0000004d,0x00000006,0x00000004,0x0003001d,
0x0000004e,0x0000004d,0x0003001e,0x0000004f,0x0000004e,0x00040020,0x00000050,0x0000000c,
0x0000004f,0x0004003b,0x00000050,0x00000051,0x0000000c,0x00040020,0x00000053,0x0000000c,
0x00000006,0x0004003b,0x0000000a,0x00000057,0x00000001,0x0004002b,0x00000006,0x0000005a,
0x00000040,0x00040020,0x0000005c,0x00000007,0x0000004d,0x0007002c,0x0000004d,0x0000005e,
0x0000000c,0x0000000c,0x0000000c,0x0000000c,0x0004002b,0x00000013,0x00000067,0x00000002,
0x00040020,0x0000006c,0x0000000c,0x0000004d,0x0004002b,0x00000006,0x0000007b,0x00000001,
0x0004002b,0x00000006,0x00000085,0x00000002,0x0006002c,0x00000009,0x00000089,0x0000005a,
0x0000007b,0x0000007b,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,0x000200f8,
0x00000005,0x0004003b,0x00000007,0x00000008,0x00000007,0x0004003b,0x0000001d,0x0000001e,
0x00000007,0x0004003b,0x0000001d,0x00000025,0x00000007,0x0004003b,0x0000001d,0x00000027,
0x00000007,0x0004003b,0x00000007,0x00000029,0x00000007,0x0004003b,0x00000007,0x00000056,
0x00000007,0x0004003b,0x0000005c,0x0000005d,0x00000007,0x0004003b,0x00000007,0x0000005f,
0x00000007,0x00050041,0x0000000d,0x0000000e,0x0000000b,0x0000000c,0x0004003d,0x00000006,
0x0000000f,0x0000000e,0x0003003e,0x00000008,0x0000000f,0x00050041,0x00000015,0x00000016,
0x00000012,0x00000014,0x0004003d,0x00000006,0x00000017,0x00000016,0x000500aa,0x00000018,
0x00000019,0x00000017,0x0000000c,0x000300f7,0x0000001b,0x00000000,0x000400fa,0x00000019,
0x0000001a,0x00000055,0x000200f8,0x0000001a,0x0004003d,0x00000006,0x0000001f,0x00000008,
0x00050041,0x00000015,0x00000021,0x00000012,0x00000020,0x0004003d,0x00000006,0x00000022,
0x00000021,0x000500c6,0x00000006,0x00000023,0x0000001f,0x00000022,0x00040070,0x0000001c,
0x00000024,0x00000023,0x0003003e,0x0000001e,0x00000024,0x0003003e,0x00000025,0x00000026,
0x0003003e,0x00000027,0x00000028,0x0003003e,0x00000029,0x0000000c,0x000200f9,0x0000002a,
0x000200f8,0x0000002a,0x000400f6,0x0000002c,0x0000002d,0x00000000,0x000200f9,0x0000002e,
0x000200f8,0x0000002e,0x0004003d,0x00000006,0x0000002f,0x00000029,0x00050041,0x00000015,
0x00000031,0x00000012,0x00000030,0x0004003d,0x00000006,0x00000032,0x00000031,0x000500b0,
0x00000018,0x00000033,0x0000002f,0x00000032,0x000400fa,0x00000033,0x0000002b,0x0000002c,
0x000200f8,0x0000002b,0x0004003d,0x0000001c,0x00000034,0x0000001e,0x0004003d,0x0000001c,
0x00000035,0x00000025,0x0004003d,0x0000001c,0x00000036,0x00000027,0x0008000c,0x0000001c,
0x00000037,0x00000001,0x00000032,0x00000034,0x00000035,0x00000036,0x0003003e,0x0000001e,
0x00000037,0x0004003d,0x0000001c,0x00000038,0x00000027,0x0004003d,0x0000001c,0x00000039,
0x00000025,0x0004003d,0x0000001c,0x0000003a,0x0000001e,0x0008000c,0x0000001c,0x0000003b,
0x00000001,0x00000032,0x00000038,0x00000039,0x0000003a,0x0003003e,0x00000027,0x0000003b,
0x000200f9,0x0000002d,0x000200f8,0x0000002d,0x0004003d,0x00000006,0x0000003c,0x00000029,
0x00050080,0x00000006,0x0000003d,0x0000003c,0x00000030,0x0003003e,0x00000029,0x0000003d,
0x000200f9,0x0000002a,0x000200f8,0x0000002c,0x0004003d,0x0000001c,0x0000003e,0x0000001e,
0x0004007c,0x00000006,0x0000003f,0x0000003e,0x00050041,0x00000015,0x00000040,0x00000012,
0x00000020,0x0004003d,0x00000006,0x00000041,0x00000040,0x000500aa,0x00000018,0x00000042,
0x0000003f,0x00000041,0x000300f7,0x00000044,0x00000000,0x000400fa,0x00000042,0x00000043,
0x00000044,0x000200f8,0x00000043,0x0004003d,0x0000001c,0x00000045,0x00000027,0x0004007c,
0x00000006,0x00000046,0x00000045,0x00050041,0x00000015,0x00000047,0x00000012,0x00000020,
0x0004003d,0x00000006,0x00000048,0x00000047,0x000500aa,0x00000018,0x00000049,0x00000046,
0x00000048,0x000200f9,0x00000044,0x000200f8,0x00000044,0x000700f5,0x00000018,0x0000004a,
0x00000042,0x0000002c,0x00000049,0x00000043,0x000300f7,0x0000004c,0x00000000,0x000400fa,
0x0000004a,0x0000004b,0x0000004c,0x000200f8,0x0000004b,0x0004003d,0x00000006,0x00000052,
0x00000008,0x00070041,0x00000053,0x00000054,0x00000051,0x00000014,0x00000014,0x0000000c,
0x0003003e,0x00000054,0x00000052,0x000200f9,0x0000004c,0x000200f8,0x0000004c,0x000200f9,
0x0000001b,0x000200f8,0x00000055,0x00050041,0x0000000d,0x00000058,0x00000057,0x0000000c,
0x0004003d,0x00000006,0x00000059,0x00000058,0x00050084,0x00000006,0x0000005b,0x00000059,
0x0000005a,0x0003003e,0x00000056,0x0000005b,0x0003003e,0x0000005d,0x0000005e,0x0004003d,
0x00000006,0x00000060,0x00000008,0x0003003e,0x0000005f,0x00000060,0x000200f9,0x00000061,
0x000200f8,0x00000061,0x000400f6,0x00000063,0x00000064,0x00000000,0x000200f9,0x00000065,
0x000200f8,0x00000065,0x0004003d,0x00000006,0x00000066,0x0000005f,0x00050041,0x00000015,
0x00000068,0x00000012,0x00000067,0x0004003d,0x00000006,0x00000069,0x00000068,0x000500b0,
0x00000018,0x0000006a,0x00000066,0x00000069,0x000400fa,0x0000006a,0x00000062,0x00000063,
0x000200f8,0x00000062,0x0004003d,0x00000006,0x0000006b,0x0000005f,0x00060041,0x0000006c,
0x0000006d,0x00000051,0x00000014,0x0000006b,0x0004003d,0x0000004d,0x0000006e,0x0000006d,
0x0004003d,0x0000004d,0x0000006f,0x0000005d,0x000500c6,0x0000004d,0x00000070,0x0000006f,
0x0000006e,0x0003003e,0x0000005d,0x00000070,0x000200f9,0x00000064,0x000200f8,0x00000064,
0x0004003d,0x00000006,0x00000071,0x00000056,0x0004003d,0x00000006,0x00000072,0x0000005f,
0x00050080,0x00000006,0x00000073,0x00000072,0x00000071,0x0003003e,0x0000005f,0x00000073,
0x000200f9,0x00000061,0x000200f8,0x00000063,0x00050041,0x00000007,0x00000074,0x0000005d,
0x0000000c,0x0004003d,0x00000006,0x00000075,0x00000074,0x00050041,0x00000015,0x00000076,
0x00000012,0x00000020,0x0004003d,0x00000006,0x00000077,0x00000076,0x000500aa,0x00000018,
0x00000078,0x00000075,0x00000077,0x000300f7,0x0000007a,0x00000000,0x000400fa,0x00000078,
0x00000079,0x0000007a,0x000200f8,0x00000079,0x00050041,0x00000007,0x0000007c,0x0000005d,
0x0000007b,0x0004003d,0x00000006,0x0000007d,0x0000007c,0x00050041,0x00000015,0x0000007e,
0x00000012,0x00000020,0x0004003d,0x00000006,0x0000007f,0x0000007e,0x00050080,0x00000006,
0x00000080,0x0000007f,0x0000007b,0x000500aa,0x00000018,0x00000081,0x0000007d,0x00000080,
0x000200f9,0x0000007a,0x000200f8,0x0000007a,0x000700f5,0x00000018,0x00000082,0x00000078,
0x00000063,0x00000081,0x00000079,0x000300f7,0x00000084,0x00000000,0x000400fa,0x00000082,
0x00000083,0x00000084,0x000200f8,0x00000083,0x00050041,0x00000007,0x00000086,0x0000005d,
0x00000085,0x0004003d,0x00000006,0x00000087,0x00000086,0x00070041,0x00000053,0x00000088,
0x00000051,0x00000014,0x00000014,0x0000007b,0x0003003e,0x00000088,0x00000087,0x000200f9,
0x00000084,0x000200f8,0x00000084,0x000200f9,0x0000001b,0x000200f8,0x0000001b,0x000100fd,
0x00010038
};
enum { PR_BYTES = 16 << 20, PR_ALU_GROUPS = 1024, PR_ALU_ITERS = 2048, PR_RD_GROUPS = 256 };
static struct {
    int st;   // 0 not set up, 1 up, -1 failed (off for the run)
    VkDescriptorSetLayout sl; VkDescriptorPool dp; VkDescriptorSet ds; VkPipelineLayout pl; VkPipeline p; VkBuffer buf; VkDeviceMemory mem;
    VkCommandPool pool; VkCommandBuffer cb[2]; VkFence fe[2]; VkQueryPool qp; uint8_t pend[2]; int filled; uint64_t last, n;
    PFN_vkCmdWriteTimestamp write; PFN_vkCmdResetQueryPool reset; PFN_vkGetQueryPoolResults get; double tick;
} PR;
static _Atomic uint64_t g_pr_n, g_pr_alu_ns, g_pr_rd_ns, g_pr_alu_max;   // probes read so far, their summed times, the slowest ALU part so far
static int probe_setup(void) {
    PFN_vkCreateQueryPool create = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool");
    PR.write = (PFN_vkCmdWriteTimestamp)vk.vkGetDeviceProcAddr(V.dev, "vkCmdWriteTimestamp"); PR.reset = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool");
    PR.get = (PFN_vkGetQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkGetQueryPoolResults"); PR.tick = V.props.limits.timestampPeriod;
    if (!create || !PR.write || !PR.reset || !PR.get || PR.tick <= 0 || !vk.vkCreateComputePipelines || !vk.vkCreateFence || !vk.vkWaitForFences || !vk.vkResetFences) return 0;
    VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 6};
    if (create(V.dev, &qi, NULL, &PR.qp)) return 0;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = PR_BYTES, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, &PR.buf)) return 0;
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, PR.buf, &mr);
    uint32_t t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (t == UINT32_MAX) t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &PR.mem) || vk.vkBindBufferMemory(V.dev, PR.buf, PR.mem, 0)) return 0;
    VkDescriptorSetLayoutBinding lb = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &lb};
    if (vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &PR.sl)) return 0;
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps};
    if (vk.vkCreateDescriptorPool(V.dev, &pi, NULL, &PR.dp)) return 0;
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = PR.dp, .descriptorSetCount = 1, .pSetLayouts = &PR.sl};
    if (vk.vkAllocateDescriptorSets(V.dev, &dai, &PR.ds)) return 0;
    VkDescriptorBufferInfo dbi = {PR.buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = PR.ds, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi};
    vk.vkUpdateDescriptorSets(V.dev, 1, &w, 0, NULL);
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &PR.sl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vk.vkCreatePipelineLayout(V.dev, &pli, NULL, &PR.pl)) return 0;
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_gpu_probe_spv, .pCode = vka_gpu_probe_spv};
    VkShaderModule sm; if (vk.vkCreateShaderModule(V.dev, &mi, NULL, &sm)) return 0;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"}, .layout = PR.pl};
    VkResult r = vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &PR.p);
    vk.vkDestroyShaderModule(V.dev, sm, NULL);
    if (r) return 0;
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
    if (vk.vkCreateCommandPool(V.dev, &cpi, NULL, &PR.pool) || ((cai.commandPool = PR.pool), vk.vkAllocateCommandBuffers(V.dev, &cai, PR.cb))) return 0;
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    for (int i = 0; i < 2; i++) if (vk.vkCreateFence(V.dev, &fi, NULL, &PR.fe[i])) return 0;
    return 1;
}
static void probe_full_barrier(VkCommandBuffer cb) {   // (not vka_barrier: its dedup knows only the replay's command buffers)
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}
void vka_gpu_probe_tick(void) {
    if (PR.st < 0 || !VKA_ENV("DM_VK_GPU_PROBE", 1) || vka_hung() || vka_stopping()) return;
    const uint64_t now = now_ns();
    if (PR.last && now - PR.last < 1000000000ull) return;
    PR.last = now;
    if (!PR.st) {
        const uint64_t t0 = now_ns();
        PR.st = probe_setup() ? 1 : -1;
        if (PR.st < 0) { VRED("GPU probe (DM_VK_GPU_PROBE): not set up; off for this run"); return; }
        VLOG("GPU probe (DM_VK_GPU_PROBE=1): once a second, alone on the GPU: %d x 64 threads of %d dependent FMA pairs (the shader clock), a %d MiB device-local read (bandwidth); set up in %.1f ms",
             PR_ALU_GROUPS, PR_ALU_ITERS, PR_BYTES >> 20, (now_ns() - t0) / 1e6);
    }
    int s = -1;
    for (int i = 0; i < 2; i++) {
        if (vk.vkWaitForFences(V.dev, 1, &PR.fe[i], VK_TRUE, 0) != VK_SUCCESS) continue;   // (still running)
        if (PR.pend[i]) {
            PR.pend[i] = 0; uint64_t t[3];
            if (!PR.get(V.dev, PR.qp, 3 * (uint32_t)i, 3, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) && t[1] >= t[0] && t[2] >= t[1]) {
                const uint64_t a = (uint64_t)((t[1] - t[0]) * PR.tick), r = (uint64_t)((t[2] - t[1]) * PR.tick);
                atomic_fetch_add(&g_pr_alu_ns, a); atomic_fetch_add(&g_pr_rd_ns, r); atomic_fetch_add(&g_pr_n, 1);
                uint64_t m = atomic_load(&g_pr_alu_max); while (a > m && !atomic_compare_exchange_weak(&g_pr_alu_max, &m, a)) {}
            }
        }
        if (s < 0) s = i;
    }
    if (s < 0) return;
    VkCommandBuffer cb = PR.cb[s];
    if (vk.vkResetFences(V.dev, 1, &PR.fe[s]) || vk.vkResetCommandBuffer(cb, 0)) return;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vk.vkBeginCommandBuffer(cb, &bi)) return;
    PR.reset(cb, PR.qp, 3 * (uint32_t)s, 3);
    if (!PR.filled) { vk.vkCmdFillBuffer(cb, PR.buf, 0, VK_WHOLE_SIZE, 0); PR.filled = 1; }
    vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, PR.p);
    vk.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, PR.pl, 0, 1, &PR.ds, 0, NULL);
    const uint32_t alu[4] = {0, PR_ALU_ITERS, 0, 0x9e3779b9u}, rd[4] = {1, 0, PR_BYTES / 16, 0x9e3779b9u};
    probe_full_barrier(cb);
    PR.write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, PR.qp, 3 * (uint32_t)s);
    vk.vkCmdPushConstants(cb, PR.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof alu, alu);
    vk.vkCmdDispatch(cb, PR_ALU_GROUPS, 1, 1);
    probe_full_barrier(cb);
    PR.write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, PR.qp, 3 * (uint32_t)s + 1);
    vk.vkCmdPushConstants(cb, PR.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof rd, rd);
    vk.vkCmdDispatch(cb, PR_RD_GROUPS, 1, 1);
    probe_full_barrier(cb);
    PR.write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, PR.qp, 3 * (uint32_t)s + 2);
    if (vk.vkEndCommandBuffer(cb)) return;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    vka_qlock();
    VkResult r = vka_hung() ? VK_ERROR_DEVICE_LOST : vk.vkQueueSubmit(V.q, 1, &si, PR.fe[s]);
    vka_qunlock();
    if (r) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("GPU probe: submit %d", r); VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
             vk.vkDestroyFence(V.dev, PR.fe[s], NULL); if (vk.vkCreateFence(V.dev, &fi, NULL, &PR.fe[s])) PR.st = -1; return; }   // (a fence left unsignaled would never come back)
    PR.pend[s] = 1; PR.n++;
}

static void probe_destroy(void) {   // (the teardown: vka_gprof_destroy)
    if (PR.st > 0) for (int i = 0; i < 2; i++) if (PR.fe[i]) vk.vkWaitForFences(V.dev, 1, &PR.fe[i], VK_TRUE, 1000000000ull);
    for (int i = 0; i < 2; i++) if (PR.fe[i]) vk.vkDestroyFence(V.dev, PR.fe[i], NULL);
    if (PR.pool) vk.vkDestroyCommandPool(V.dev, PR.pool, NULL);
    if (PR.p) vk.vkDestroyPipeline(V.dev, PR.p, NULL);
    if (PR.pl) vk.vkDestroyPipelineLayout(V.dev, PR.pl, NULL);
    if (PR.dp) vk.vkDestroyDescriptorPool(V.dev, PR.dp, NULL);
    if (PR.sl) vk.vkDestroyDescriptorSetLayout(V.dev, PR.sl, NULL);
    if (PR.buf) vk.vkDestroyBuffer(V.dev, PR.buf, NULL);
    if (PR.mem) vk.vkFreeMemory(V.dev, PR.mem, NULL);
    if (PR.qp) ((PFN_vkDestroyQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkDestroyQueryPool"))(V.dev, PR.qp, NULL);
    memset(&PR, 0, sizeof PR);
}
// -- Device memory by type and use (DM_VK_MEM_TRACK, read once at the device's start, default 1): the vk table's vkAllocateMemory / vkFreeMemory / vkBindImageMemory /
// vkBindBufferMemory wrapped; each allocation kept (handle, size, type, use) in an open-addressed table under a mutex. Use: imported (host pointer or fd import),
// image or buffer (a dedicated allocation's, else the first bind into it), other (bound to nothing yet: sparse tile blocks, which vkQueueBindSparse binds)
enum { MU_IMG, MU_BUF, MU_IMP, MU_OTHER, MU_N };
static int g_mt_on;
static const char *const mu_name[MU_N] = {"images", "buffers", "imported", "other"};
typedef struct { uint64_t m, size; uint8_t type, use; } mt_ent;
static mt_ent *g_mt; static uint32_t g_mt_cap, g_mt_n; static pthread_mutex_t g_mt_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_mt_live[VK_MAX_MEMORY_TYPES][MU_N], g_mt_cnt[VK_MAX_MEMORY_TYPES][MU_N], g_mt_alloc[VK_MAX_MEMORY_TYPES], g_mt_freed[VK_MAX_MEMORY_TYPES], g_mt_lost;
static PFN_vkAllocateMemory mt_real_alloc; static PFN_vkFreeMemory mt_real_free; static PFN_vkBindImageMemory mt_real_bimg; static PFN_vkBindBufferMemory mt_real_bbuf;
static uint32_t mt_slot(uint64_t m) { m ^= m >> 33; m *= 0xff51afd7ed558ccdull; m ^= m >> 33; return (uint32_t)m & (g_mt_cap - 1); }
static mt_ent *mt_find(uint64_t m) {
    if (!g_mt_cap) return NULL;
    for (uint32_t i = mt_slot(m), k = 0; k < g_mt_cap; i = (i + 1) & (g_mt_cap - 1), k++) { if (g_mt[i].m == m) return &g_mt[i]; if (!g_mt[i].m) return NULL; }
    return NULL;
}
static int mt_put(mt_ent e) {
    if ((g_mt_n + 1) * 4 >= g_mt_cap * 3) {   // grow (powers of two)
        uint32_t c = g_mt_cap ? 2 * g_mt_cap : 4096; mt_ent *t = calloc(c, sizeof *t); if (!t) return 0;
        mt_ent *o = g_mt; uint32_t oc = g_mt_cap; g_mt = t; g_mt_cap = c;
        for (uint32_t i = 0; i < oc; i++) if (o[i].m) { uint32_t j = mt_slot(o[i].m); while (g_mt[j].m) j = (j + 1) & (c - 1); g_mt[j] = o[i]; }
        free(o);
    }
    uint32_t j = mt_slot(e.m); while (g_mt[j].m) j = (j + 1) & (g_mt_cap - 1);
    g_mt[j] = e; g_mt_n++; return 1;
}
static void mt_del(mt_ent *e) {   // backward-shift deletion (linear probing, no tombstones)
    uint32_t i = (uint32_t)(e - g_mt), j = i;
    for (;;) {
        g_mt[i].m = 0; 
        for (;;) {
            j = (j + 1) & (g_mt_cap - 1);
            if (!g_mt[j].m) { g_mt_n--; return; }
            const uint32_t h = mt_slot(g_mt[j].m);
            if (i <= j ? (i < h && h <= j) : (i < h || h <= j)) continue;   // (its home lies between: it stays)
            break;
        }
        g_mt[i] = g_mt[j]; i = j;
    }
}
static VKAPI_ATTR VkResult VKAPI_CALL mt_alloc(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *m) {
    const VkResult r = mt_real_alloc(d, ai, a, m);
    if (r || !m || !*m || ai->memoryTypeIndex >= VK_MAX_MEMORY_TYPES) return r;
    uint8_t use = MU_OTHER;
    for (const VkBaseInStructure *p = ai->pNext; p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT || p->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR) use = MU_IMP;
        else if (p->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO && use != MU_IMP) { const VkMemoryDedicatedAllocateInfo *dd = (const void *)p; use = dd->image ? MU_IMG : dd->buffer ? MU_BUF : use; }
    }
    const uint32_t t = ai->memoryTypeIndex;
    pthread_mutex_lock(&g_mt_mu);
    if (mt_put((mt_ent){(uint64_t)*m, ai->allocationSize, (uint8_t)t, use})) { g_mt_live[t][use] += ai->allocationSize; g_mt_cnt[t][use]++; } else g_mt_lost++;
    g_mt_alloc[t] += ai->allocationSize;
    pthread_mutex_unlock(&g_mt_mu);
    return r;
}
static VKAPI_ATTR void VKAPI_CALL mt_free(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    if (m) {
        pthread_mutex_lock(&g_mt_mu);
        mt_ent *e = mt_find((uint64_t)m);
        if (e) { g_mt_live[e->type][e->use] -= e->size; g_mt_cnt[e->type][e->use]--; g_mt_freed[e->type] += e->size; mt_del(e); }
        pthread_mutex_unlock(&g_mt_mu);
    }
    mt_real_free(d, m, a);
}
static void mt_bound(VkDeviceMemory m, uint8_t use) {
    pthread_mutex_lock(&g_mt_mu);
    mt_ent *e = mt_find((uint64_t)m);
    if (e && e->use == MU_OTHER) { g_mt_live[e->type][MU_OTHER] -= e->size; g_mt_cnt[e->type][MU_OTHER]--; e->use = use; g_mt_live[e->type][use] += e->size; g_mt_cnt[e->type][use]++; }
    pthread_mutex_unlock(&g_mt_mu);
}
static VKAPI_ATTR VkResult VKAPI_CALL mt_bimg(VkDevice d, VkImage i, VkDeviceMemory m, VkDeviceSize o) { const VkResult r = mt_real_bimg(d, i, m, o); if (!r) mt_bound(m, MU_IMG); return r; }
static VKAPI_ATTR VkResult VKAPI_CALL mt_bbuf(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize o) { const VkResult r = mt_real_bbuf(d, b, m, o); if (!r) mt_bound(m, MU_BUF); return r; }
static void mt_flags(uint32_t f, char *o, size_t n) {
    snprintf(o, n, "%s%s%s%s%s", f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? " device-local" : "", f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? " host-visible" : "",
             f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? " coherent" : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? " cached" : "", f ? "" : " none");
}
void vka_memtrack_install(void) {
    char b[1024]; size_t k = 0;
    for (uint32_t i = 0; i < V.memp.memoryTypeCount && k < sizeof b; i++) {
        char f[96]; mt_flags(V.memp.memoryTypes[i].propertyFlags, f, sizeof f);
        k += (size_t)snprintf(b + k, sizeof b - k, "%s%u:%s (heap %u)", i ? "; " : "", i, f, V.memp.memoryTypes[i].heapIndex);
    }
    VLOG("memory types: %s; images take the first device-local type their requirements allow, guest memory type %u, local type %u", b, V.guest_type, V.local_type);
    if (!VKA_ENV("DM_VK_MEM_TRACK", 1) || !vk.vkAllocateMemory || !vk.vkFreeMemory || !vk.vkBindImageMemory || !vk.vkBindBufferMemory) return;
    if (vk.vkAllocateMemory == mt_alloc) { g_mt_on = 1; return; }   // (installed already: the table was not loaded again)
    mt_real_alloc = vk.vkAllocateMemory; mt_real_free = vk.vkFreeMemory; mt_real_bimg = vk.vkBindImageMemory; mt_real_bbuf = vk.vkBindBufferMemory;
    vk.vkAllocateMemory = mt_alloc; vk.vkFreeMemory = mt_free; vk.vkBindImageMemory = mt_bimg; vk.vkBindBufferMemory = mt_bbuf;
    g_mt_on = 1;
}

// -- The extra line (vka.h): since caller who's last call (who 0: headless/cpu_seconds.cpp's seconds, 1: its 600-present windows)
void vka_gpu_extra_line(int who, char *out, size_t n) {
    if (!n) return;
    out[0] = 0; if (who < 0 || who > 1) return;
    static uint64_t l_frame[2], l_gpl[2][7], l_up[2][2], l_pr[2][3], l_alloc[2][VK_MAX_MEMORY_TYPES], l_freed[2][VK_MAX_MEMORY_TYPES];
    const uint64_t f = vka_frame(); const double fr = f > l_frame[who] ? (double)(f - l_frame[who]) : 1.0; l_frame[who] = f;
    size_t k = 0;
#define ADD(...) do { if (k < n) k += (size_t)snprintf(out + k, n - k, __VA_ARGS__); } while (0)
    {   // the probe
        const uint64_t pn = atomic_load(&g_pr_n), pa = atomic_load(&g_pr_alu_ns), pr = atomic_load(&g_pr_rd_ns);
        const uint64_t dn = pn - l_pr[who][0], da = pa - l_pr[who][1], dr = pr - l_pr[who][2]; l_pr[who][0] = pn; l_pr[who][1] = pa; l_pr[who][2] = pr;
        if (dn) ADD("GPU probe (%llu): ALU %.3f ms, %d MiB read %.3f ms (%.0f GB/s); slowest ALU so far %.3f ms", (unsigned long long)dn, da / 1e6 / dn, PR_BYTES >> 20, dr / 1e6 / dn,
                    dr ? (double)PR_BYTES * dn / dr : 0.0, atomic_load(&g_pr_alu_max) / 1e6);
        else if (PR.st > 0) ADD("GPU probe: none read");
    }
    {   // fast-linked pipelines
        uint64_t g[7]; vka_gpl_counts(g);
        const uint64_t dh = g[0] - l_gpl[who][0], dl = g[1] - l_gpl[who][1], dopt = g[2] - l_gpl[who][2], dlat = g[6] - l_gpl[who][6];
        memcpy(l_gpl[who], g, sizeof g);
        const uint64_t live = g[1] > g[2] + g[3] ? g[1] - g[2] - g[3] : 0;
        ADD("%sfast-linked pipelines: %.1f draws a frame bound one, %llu linked and %llu optimized meanwhile (%.0f ms from queued to replaced), %llu in use unreplaced (%llu waiting, the oldest %.1f s; %llu failed for good)",
            k ? "; " : "", dh / fr, (unsigned long long)dl, (unsigned long long)dopt, dopt ? dlat / 1e6 / dopt : 0.0, (unsigned long long)live, (unsigned long long)g[4], g[5] / 1e9, (unsigned long long)g[3]);
    }
    {   // upload batches
        uint64_t un, uns; vka_up_gpu_time(&un, &uns);
        const uint64_t dn = un - l_up[who][0], dns = uns - l_up[who][1]; l_up[who][0] = un; l_up[who][1] = uns;
        ADD("; upload batches on the GPU %.2f ms a frame (%llu)", dns / 1e6 / fr, (unsigned long long)dn);
    }
    if (g_mt_on) {   // device memory by type
        pthread_mutex_lock(&g_mt_mu);
        ADD("; device memory by type, MiB live (allocations) [+allocated / -freed since]:");
        for (uint32_t t = 0; t < VK_MAX_MEMORY_TYPES && t < V.memp.memoryTypeCount; t++) {
            uint64_t any = g_mt_alloc[t] != l_alloc[who][t] || g_mt_freed[t] != l_freed[who][t];
            for (int u = 0; u < MU_N; u++) any |= g_mt_cnt[t][u];
            if (!any) continue;
            char fl[96]; mt_flags(V.memp.memoryTypes[t].propertyFlags, fl, sizeof fl);
            ADD(" type %u (%s, heap %u):", t, fl + 1, V.memp.memoryTypes[t].heapIndex);
            for (int u = 0; u < MU_N; u++) if (g_mt_cnt[t][u]) ADD(" %s %.0f (%llu)", mu_name[u], g_mt_live[t][u] / 1048576.0, (unsigned long long)g_mt_cnt[t][u]);
            ADD(" [+%.0f / -%.0f];", (g_mt_alloc[t] - l_alloc[who][t]) / 1048576.0, (g_mt_freed[t] - l_freed[who][t]) / 1048576.0);
            l_alloc[who][t] = g_mt_alloc[t]; l_freed[who][t] = g_mt_freed[t];
        }
        if (g_mt_lost) ADD(" %llu not tracked;", (unsigned long long)g_mt_lost);
        pthread_mutex_unlock(&g_mt_mu);
        char h[256]; vka_heap_line(h, sizeof h); ADD(" driver %s", h);
    }
#undef ADD
}

#endif
