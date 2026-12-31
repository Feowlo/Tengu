// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// Draws and dispatches of the Vulkan replay: nvn_mtl.m's draw path on Vulkan. vka_exec.c walks the records; state records land in the queue's vka_dstate (vka_state_op),
// and each draw resolves its program to shaders (vka_shader.c), opens the dynamic-rendering pass of the bound targets if none is open, takes a pipeline keyed on the state
// Vulkan cannot set dynamically here (vka_pso.c), writes set 0 from the binding records (vka_bind.c's walker: push descriptors when they fit, else a set from the submission
// slot's pool), sets the dynamic state and draws. The pass stays open across draws and closes at anything else (vka_rp_end), followed by a full barrier.
// What is not here yet, each logged once: SINT attachments and integer vertex formats (no variants), transform feedback of mesh draws, DrawTexture,
// texel buffers, viewport swizzles other than a y flip without VK_NV_viewport_swizzle
#if defined(__ANDROID__)
#include "vka.h"
#include "nvn_direct_front.h"
#include "nvn_direct.h"   // Lichii: the render scale's push constants
#include "vka_indx_spv.h"
#include "../nvn/nvn_mtl.h"
#include "../../host/plat/plat.h"
#include "vka_draw_pf.h"
#include <math.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "vka_draw_pl.h"

static int g_gp_tid[8], g_gp_ntid;   // (EglantinePS5: the draw's texture IDs for DM_VK_GPUPROF_DRAWS)
static VkCommandBuffer g_cb; static unsigned g_slot; static int g_prof, g_pn, g_dyn_filter = 1, g_pass_keep = 1, g_vb_filter = 1;   // DM_VK_PROF
// EglantinePS5 (DM_VK_VIN_KEEP, live; PS5 default 1, elsewhere 0 = as before): the dynamic vertex input is not set again after a pipeline bind (vin_bind, vka_draw)
#if defined(__PROSPERO__)
#define VKA_VIN_KEEP_DEF 1
#else
#define VKA_VIN_KEEP_DEF 0
#endif
static int g_vin_keep = VKA_VIN_KEEP_DEF, g_vin_mesh; static uint64_t g_vin_binds, g_vin_sets, g_vin_kept;   // g_vin_mesh: the pipeline bound last is a mesh pipeline; pipeline binds, vertex input sets, binds that left it
uint64_t vka_n_rp;   // render passes the draws opened (vka_exec.c replay statistics)
static uint64_t g_draws, g_skipped, g_dispatches;
uint64_t vka_skip_line[2048];   // x86-64: skipped draws by the line that skipped them
// Lichii: the draws skipped since the last call, by the vka_draw.c line that skipped them (the replay thread writes, this reads: approximate)
void vka_skip_report(void) {
    static uint64_t last[2048]; char b[512]; size_t o = 0; uint64_t all = 0;
    for (int i = 0; i < 2048; i++) { uint64_t d = vka_skip_line[i] - last[i]; last[i] += d; all += d;
        if (d && o < sizeof b - 32) o += (size_t)snprintf(b + o, sizeof b - o, " line %d: %llu", i, (unsigned long long)d); }
    VLOG("draws skipped since the last report: %llu%s", (unsigned long long)all, o ? b : "");
    static uint64_t kn, kt; const uint64_t n1 = atomic_load(&vka_kept_n), t1 = atomic_load(&vka_kept_ns);
    VLOG("draws of things on screen before that waited for their pipeline since the last report: %llu, %.1f ms in all (DM_VK_KEEP_DRAWN)", (unsigned long long)(n1 - kn), (double)(t1 - kt) / 1e6); kn = n1; kt = t1;
}
// Render-target sizes (whether a game's dynamic resolution shrinks its scene targets or viewports): passes at least 640 wide by render area, first viewport and whether they
// have depth, since the last report (every 1800 presents, nvn_present.c)
enum { NRTS = 64 };
static struct { uint32_t w, h, vw, vh, depth; uint64_t n; } g_rts[NRTS];
static uint64_t g_rts_other;
static void rts_note(uint32_t w, uint32_t h, const vka_dstate *d, int depth) {
    if (w < 640) return;
    const uint32_t vw = d->has_vp ? (uint32_t)fabsf(d->vp[0][2]) : 0, vh = d->has_vp ? (uint32_t)fabsf(d->vp[0][3]) : 0;
    for (int i = 0; i < NRTS; i++) {
        if (!g_rts[i].n) { g_rts[i].w = w; g_rts[i].h = h; g_rts[i].vw = vw; g_rts[i].vh = vh; g_rts[i].depth = (uint32_t)depth; g_rts[i].n = 1; return; }
        if (g_rts[i].w == w && g_rts[i].h == h && g_rts[i].vw == vw && g_rts[i].vh == vh && g_rts[i].depth == (uint32_t)depth) { g_rts[i].n++; return; }
    }
    g_rts_other++;
}
void vka_rt_size_report(void) {
    char b[700]; size_t o = 0;
    for (int t = 0; t < 10; t++) {
        int best = -1; for (int i = 0; i < NRTS; i++) if (g_rts[i].n && (best < 0 || g_rts[i].n > g_rts[best].n)) best = i;
        if (best < 0) break;
        if (o < sizeof b) o += (size_t)snprintf(b + o, sizeof b - o, " %ux%u vp %ux%u%s x%llu;", g_rts[best].w, g_rts[best].h, g_rts[best].vw, g_rts[best].vh, g_rts[best].depth ? " +depth" : "", (unsigned long long)g_rts[best].n);
        g_rts[best].n = 0;
    }
    VLOG("render passes >= 640 wide since the last report (area, first viewport):%s others %llu", o ? b : " none;", (unsigned long long)g_rts_other);
    memset(g_rts, 0, sizeof g_rts); g_rts_other = 0;
}
static uint32_t g_claim_words;   // the draw's claim words (an upper bound of its primitives): 0 = its geometry shader takes no claim
static VkDescriptorBufferInfo g_memu_bi[4];   // Lichii: the mesh emulation's buffers of the draw or dispatch being bound, by NVN_DIRECT_MESH_EMU_* (VKA_R_MESH_EMU, "Mesh emulation")
#define SKIP(...) do { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0); static _Atomic int n_; if (atomic_fetch_add(&n_, 1) < 4) VRED(__VA_ARGS__); return; } while (0)

// Whether draws and dispatches run. Without placed guest memory (an emulator's driver) the GPU sees no memory pool, so a game's draws would read nothing and only cost:
// pipeline compiles there take minutes each. Off there by default, on with placed memory; DM_VK_DRAW=0 / 1 overrides, the selftest turns them on for its own memory
static int g_force_draws;
void vka_draw_force(int on) { g_force_draws = on; }
static int draws_on(void) {
    int env = VKA_ENV("DM_VK_DRAW", -1); if (env > 0) env = 1;
    int on = g_force_draws || (env >= 0 ? env : V.placed || V.host_import);   // Lichii: or imported pools (vka_mem.c)
    if (!on) VRED_ONCE("draws and dispatches are off (%s): their records are skipped; events, counters and fences still signal", env == 0 ? "DM_VK_DRAW=0" : "no placed guest memory, so the GPU would see no pool; DM_VK_DRAW=1 turns them on");
    return on;
}

// ---------- State ----------
// EglantinePS5: the driver segments' input generations (vka_dstate bgen / pgen): this instance's count with its number in the low bits (vka_draw_i1.c .. i4.c set it),
// so no two instances give the same value. An instance's state ops run on one thread (the main instance's on the replay thread, a worker's instance on that worker)
#ifndef VKA_BGEN_INST
#define VKA_BGEN_INST 0
#endif
_Static_assert(VKA_BGEN_INST >= 0 && VKA_BGEN_INST < 8, "VKA_BGEN_INST: three bits");
static uint64_t g_bgen;
static inline uint64_t bgen_new(void) { return ++g_bgen << 3 | (uint64_t)VKA_BGEN_INST; }
static void bgen_all(vka_dstate *d) { for (int st = 0; st < VKA_NSTAGE; st++) { d->bgen[st][0] = bgen_new(); d->bgen[st][1] = bgen_new(); } d->pgen[0] = bgen_new(); d->pgen[1] = bgen_new();
                                      for (int g = 0; g < VKA_DG_N; g++) d->dgen[g] = bgen_new(); }
// ---------- Dirty tracking (EglantinePS5, DM_VK_DIRTY) ----------
// Consecutive draws mostly change only bindings and push constants. vka_state_op gives a state group a new generation (vka_dstate.dgen) at each write of a field of it;
// this instance's memos of the last draw hold the generations (and the other inputs) they were made from: PM the pipeline key and vertex input (VI) it built, with its
// shaders, layout, the draw's own inputs to the key and the depth mode; VBM the vertex buffers it bound (VI as vin_build left it, the segment table's generation); DM the
// dynamic state groups it set (with the window and queue origins and the render scale they read). A draw whose inputs are a memo's takes its pipeline again
// (vka_gfx_pipeline_last: the same entry the key would find), skips vin_bind or a group's DY_SETs: each would compute the values the command buffer already holds, as its
// filters (DY, VB) would find. dirty_all forgets them all: with the dynamic state (vka_dyn_invalidate: a new command buffer, part or submission, another pipeline bound or
// another layout's descriptors pushed), at a pass begun or ended (the key's attachments, the render area the viewport and depth tests read), at a dispatch, at a state reset.
// DM_VK_DIRTY=0 (read once): every draw builds its key and vertex input and sets each group, as before
static struct { int valid; uint64_t gen; vka_shader *sh[VKA_NSTAGE]; VkPipelineLayout layout; uint32_t envg; uint8_t topo, mesh, gs_fx, dz, excl, atest; } PM;
static struct { int valid; uint64_t gen, mem, vi; } VBM;
static struct { int valid; uint64_t gen[VKA_DG_N]; int oll, qll; uint32_t sup, ssh; } DM;
static uint64_t g_vi_serial;   // vin_build's calls: VI is as the last vin_bind read it while this is VBM.vi
static uint64_t g_dt_draws, g_dt_key, g_dt_vb, g_dt_dyn[VKA_DG_N];   // draws that reached the key; of them, the key and pipeline again, vin_bind skipped, each group skipped
static void dirty_all(void) { PM.valid = 0; VBM.valid = 0; DM.valid = 0; }
static int dirty_on(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_DIRTY", 1) != 0; return on; }
void vka_dstate_reset(vka_dstate *d) {   // NVN's defaults (nvn_mtl.m state_reset)
    memset(d, 0, sizeof *d); d->inited = 1;
    for (int i = 0; i < 8; i++) d->blend[i] = (blend_st){i, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO, NVN_BLEND_EQUATION_ADD, NVN_BLEND_EQUATION_ADD};
    d->color = (color_st){0, NVN_LOGIC_OP_COPY, NVN_ALPHA_FUNC_ALWAYS}; d->chmask.mask = 0xffffffffu;
    d->poly = (poly_st){NVN_FACE_NONE, NVN_FRONT_FACE_CCW, NVN_POLYGON_MODE_FILL, 0};
    d->ds = (ds_st){0, 1, NVN_DEPTH_FUNC_LESS, 0, NVN_STENCIL_FUNC_ALWAYS, NVN_STENCIL_FUNC_ALWAYS, 1, 1, 1, 1, 1, 1};
    d->st_vmask[0] = d->st_vmask[1] = d->st_wmask[0] = d->st_wmask[1] = 0xff; d->dr[1] = 1; d->b.samples = 1;
    d->sample_mask = 0xffff; d->patch = 3; d->tess_inner[0] = d->tess_inner[1] = 1; for (int i = 0; i < 4; i++) d->tess_outer[i] = 1;   // (Lichii)
    memset(d->vrs_pal, 5, sizeof d->vrs_pal);   // one invocation a pixel
    bgen_all(d);   // (EglantinePS5: after the memset)
    dirty_all();   // (EglantinePS5: the new generations already differ from the memos'; forgotten anyway)
}
static int cpu_read(uint64_t addr, void *out, size_t n);
static void hang_note_ssbos(int kind, const vka_dstate *d, int st, uint64_t key);
// Lichii: a deferred bind (Bind*Deferred) as the memory at its source holds it now, applied as the bind it names (hle_nvn.c bind_handles' pool bases)
static void bind_deferred(vka_dstate *d, const p_bind_defer *b) {
    if (b->stage < 0 || b->stage >= VKA_NSTAGE || b->n <= 0 || b->n > 32) return;
    uint64_t w[64]; const int buf = b->kind == DEFER_UBO || b->kind == DEFER_SSBO;
    if (!cpu_read(b->src, w, (buf ? 16 : 8) * (size_t)b->n)) { VRED_ONCE("deferred bind at %#llx is not readable: not bound", (unsigned long long)b->src); return; }
    int ch = 0;   // (EglantinePS5: a value written differs from the one held; none does: the inputs' generation stays, drv_seg)
    for (int i = 0; i < b->n; i++) {
        const int s = b->first + i;
        if (buf) { if (s < 16) { vka_range *r = &(b->kind == DEFER_UBO ? d->b.ubo : d->b.ssbo)[b->stage][s]; const vka_range nr = {nvn_direct_host_of(w[2 * i]), w[2 * i + 1]};
                                 ch |= r->addr != nr.addr || r->size != nr.size; *r = nr; } continue; }
        uint64_t v = (uint32_t)w[i], tid = v & 0xfffff, sid = v >> 20;
        if (b->kind == DEFER_SAMP) { if (s < 128) { const uint64_t nv = sid ? (sid + (uint64_t)b->sbase) << 20 : v; ch |= d->b.samp[b->stage][s] != nv; d->b.samp[b->stage][s] = nv; } continue; }
        if (tid) tid += (uint64_t)b->tbase;
        if (sid && b->kind == DEFER_TEX) sid += (uint64_t)b->sbase;
        const uint64_t nv = tid | sid << 20;
        if (b->kind == DEFER_IMG) { if (s < 32) { ch |= d->b.img[b->stage][s] != nv; d->b.img[b->stage][s] = nv; } }
        else if (s < VKA_NTEX) { ch |= d->b.tex[b->stage][s] != nv; d->b.tex[b->stage][s] = nv; }
    }
    if (ch) { if (b->kind == DEFER_SSBO) d->bgen[b->stage][0] = bgen_new(); else if (b->kind != DEFER_UBO) d->bgen[b->stage][1] = bgen_new(); }   // (EglantinePS5: drv_seg)
}
int nvn_dpool_base(const void *pool, int tex);   // hle_nvn.c: where a descriptor pool's IDs start in the host table
#define DG(g) (d->dgen[VKA_DG_##g] = bgen_new())   // (EglantinePS5: the group's fields written, DM_VK_DIRTY)
// EglantinePS5 (DM_VK_VIN_TYPE_MEMO, read once, default 1; 0: vka_fmt_of at each attribute): a vertex attribute format's shader input type (DMSH_VK_TYPE_*, + 1; 0 not
// known yet), this instance's own. vka_fmt_of's answer for a format never changes once given (its own memo), so neither does this; the call (with the vzeroupper
// before it) was ~0.7 % of the replay thread in a 2P race-start profile, at each attribute of each vertex attribute record
static uint8_t g_vtype[256];
static int vin_type_memo_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_VIN_TYPE_MEMO", 1) != 0; return v; }
static __attribute__((noinline)) uint64_t vin_type_slow(uint32_t fmt) {
    vka_fmt vf;
    const uint64_t type = !fmt || !vka_fmt_of((int)fmt, &vf) ? DMSH_VK_TYPE_FLOAT : vf.kind == 1 ? DMSH_VK_TYPE_UINT : vf.kind == 2 ? DMSH_VK_TYPE_SINT : DMSH_VK_TYPE_FLOAT;
    if (fmt < 256 && vin_type_memo_on()) g_vtype[fmt] = (uint8_t)(type + 1);
    return type;
}
static inline uint64_t vin_type_of(uint32_t fmt) { return fmt < 256 && g_vtype[fmt] ? (uint64_t)g_vtype[fmt] - 1 : vin_type_slow(fmt); }
// ---------- Transform feedback (EglantinePS5, DM_VK_XFB, live, default 1; 0 = as before: a capturing draw that rasterizes nothing is skipped, another drawn without capture) ----------
// a role-playing game draws so from its loading of the first scene on: a vertex program under rasterizer discard whose outputs go into buffers that later draws read.
// VK_EXT_transform_feedback does it (vka_dev.c says why it can be relied on). The capture is begun and ended around each draw, as a pipeline bind or a pass end may not come
// inside one in Vulkan. The offsets (NVN keeps them in a 32-byte control buffer that is the driver's own format, opaque to the game) stay in a buffer of the replay's: 16 bytes
// (four byte offsets, Vulkan's counter format) per BeginTransformFeedback, 16384 in turn. Pause and End only note which of them their control address stands for (g_tfm),
// Resume goes on from it, DrawTransformFeedback counts from it: no copy, no barrier. The game's control buffer itself is not written, and one the game copies elsewhere is not
// followed (a red line at its use). All of it on the replay thread with the main draw instance (vka.h vka_state_op_is, vka_exec.c draw_is_tf)
enum { TF_SLOTS = 16384, TF_MAP = 1024 };
static struct { VkBuffer buf; VkDeviceMemory mem; int failed; uint64_t begun; } g_tfs;   // begun: the Begins that captured (a slot is its count modulo TF_SLOTS)
typedef struct { uint64_t ctl, begun; uint32_t slot, b, stride; } tf_ent;                // stride 0: nothing was captured
static tf_ent g_tfm[TF_MAP];
static uint64_t g_tf_n, g_tf_lost, g_tf_draws;   // draws captured, captures not made, DrawTransformFeedbacks
typedef struct { VkCommandBuffer cb; uint32_t mask, go_on, stride; VkBuffer state, b[4]; VkDeviceSize so, o[4], s[4]; } tf_arg;
static tf_arg g_tf_open;
static int tf_on_(void) { return V.xfb && VKA_ENV("DM_VK_XFB", 1); }
#ifdef VKA_NO_ENC
#define TF_CALL(fn, x) fn(&(x))
#else
#define TF_CALL(fn, x) do { if (!vka_enc_call(fn, &(x), sizeof(x))) fn(&(x)); } while (0)   // (through the encoder thread when it records, in order)
#endif
static void tf_run_begin(const void *a) {
    tf_arg x; memcpy(&x, a, sizeof x);
    for (uint32_t i = 0; i < 4; i++) if (x.mask >> i & 1) V.xfb_bind(x.cb, i, 1, &x.b[i], &x.o[i], &x.s[i]);
    const VkBuffer c[4] = {x.state, x.state, x.state, x.state}; const VkDeviceSize o[4] = {x.so, x.so + 4, x.so + 8, x.so + 12};
    if (x.go_on) V.xfb_begin(x.cb, 0, 4, c, o); else V.xfb_begin(x.cb, 0, 0, NULL, NULL);
}
static void tf_run_end(const void *a) {
    tf_arg x; memcpy(&x, a, sizeof x);
    const VkBuffer c[4] = {x.state, x.state, x.state, x.state}; const VkDeviceSize o[4] = {x.so, x.so + 4, x.so + 8, x.so + 12};
    V.xfb_end(x.cb, 0, 4, c, o);
}
static void tf_run_draw(const void *a) { tf_arg x; memcpy(&x, a, sizeof x); V.xfb_draw(x.cb, 1, 0, x.state, x.so, 0, x.stride); }
static tf_ent *tf_at(uint64_t ctl, int make) {
    const uint32_t h = (uint32_t)((ctl >> 2) * 0x9E3779B97F4A7C15ull >> 54); tf_ent *old = NULL;
    for (uint32_t i = 0; i < 16; i++) {
        tf_ent *e = &g_tfm[(h + i) & (TF_MAP - 1)];
        if (e->ctl == ctl) return e;
        if (!old || (old->ctl && (!e->ctl || e->begun < old->begun))) old = e;   // (an empty one, else the one noted longest ago)
    }
    if (!make) return NULL;
    memset(old, 0, sizeof *old); old->ctl = ctl; return old;
}
static int tf_find(uint64_t ctl, tf_ent *out) {
    const tf_ent *e = ctl ? tf_at(ctl, 0) : NULL;
    if (!e || (e->stride && g_tfs.begun - e->begun >= TF_SLOTS)) return 0;
    *out = *e; return 1;
}
static __attribute__((noinline)) void tf_state(vka_dstate *d, const p_tf_state *b) {   // what: 0 begin, 1 end, 2 pause, 3 resume
    if (b->what == 1 || b->what == 2) {
        const uint64_t ctl = b->ctl ? b->ctl : d->tf_ctl;
        if (d->tf_on && ctl) { tf_ent *e = tf_at(ctl, 1); e->begun = g_tfs.begun; e->slot = d->tf_slot; e->b = d->tf_b; e->stride = d->tf_fresh ? 0 : d->tf_stride; }
        d->tf_on = 0; return;
    }
    d->tf_on = 1; d->tf_ctl = b->ctl; d->tf_fresh = 1;
    if (b->what == 3) {
        tf_ent e;
        if (!tf_find(b->ctl, &e)) { if (tf_on_()) VRED_ONCE("ResumeTransformFeedback of %#llx, where none was paused: captured from the buffers' start", (unsigned long long)b->ctl); return; }
        if (e.stride) { d->tf_fresh = 0; d->tf_slot = e.slot; d->tf_b = e.b; d->tf_stride = e.stride; }
    }
}
static int tf_store(void) {   // the offsets' buffer, made at the first capture
    if (g_tfs.buf || g_tfs.failed) return g_tfs.buf != VK_NULL_HANDLE;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = TF_SLOTS * 16, .usage = VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT};
    VkMemoryRequirements mr; VkResult r = vk.vkCreateBuffer(V.dev, &bi, NULL, &g_tfs.buf);
    if (!r) {
        vk.vkGetBufferMemoryRequirements(V.dev, g_tfs.buf, &mr);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
        r = ai.memoryTypeIndex == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vk.vkAllocateMemory(V.dev, &ai, NULL, &g_tfs.mem);
        if (!r) { vka_mem_grew(mr.size); r = vk.vkBindBufferMemory(V.dev, g_tfs.buf, g_tfs.mem, 0); }
    }
    if (r) {
        VRED("transform feedback: the offsets' buffer: %d; captures are skipped", r);
        if (g_tfs.buf) vk.vkDestroyBuffer(V.dev, g_tfs.buf, NULL);
        if (g_tfs.mem) vk.vkFreeMemory(V.dev, g_tfs.mem, NULL);
        g_tfs.buf = VK_NULL_HANDLE; g_tfs.mem = VK_NULL_HANDLE; g_tfs.failed = 1;
    }
    return !r;
}
static void tf_destroy(void) {
    if (g_tfs.buf) vk.vkDestroyBuffer(V.dev, g_tfs.buf, NULL);
    if (g_tfs.mem) vk.vkFreeMemory(V.dev, g_tfs.mem, NULL);
    memset(&g_tfs, 0, sizeof g_tfs); memset(g_tfm, 0, sizeof g_tfm); g_tf_n = g_tf_lost = g_tf_draws = 0;
}
static uint64_t addr_run_np(uint64_t addr, uint64_t len, uint64_t look, VkBuffer *buf, VkDeviceSize *off, int kind);
// The bound buffers capture x writes, into a; tf_b, tf_stride: the first one's, which a DrawTransformFeedback counts by. 0 = one is missing (a red line)
static int tf_buffers(vka_dstate *d, const nvn_direct_xfb *x, uint64_t key, tf_arg *a) {
    memset(a, 0, sizeof *a);
    if (!tf_store()) return 0;
    for (int i = 3; i >= 0; i--) if (x->stride[i]) {
        const uint64_t ad = d->tf_buf[i].addr, n = d->tf_buf[i].size & ~3ull; static _Atomic int k, k2;
        const uint64_t run = ad && n ? addr_run_np(ad, n, n, &a->b[i], &a->o[i], VKA_NP_SSBO) : 0;
        if (!run || (a->o[i] & 3)) {
            if (atomic_fetch_add(&k, 1) < 8) VRED("transform feedback buffer %d of shader %016llx (%#llx, %llu bytes) is not bound, not in placed guest RAM or not aligned: not captured", i, (unsigned long long)key, (unsigned long long)ad, (unsigned long long)n);
            return 0;
        }
        if (run < n && atomic_fetch_add(&k2, 1) < 8) VRED("transform feedback buffer %d of shader %016llx (%#llx, %llu bytes) crosses two placed segments: captured up to byte %llu", i, (unsigned long long)key, (unsigned long long)ad, (unsigned long long)n, (unsigned long long)run);
        a->s[i] = (run < n ? run : n) & ~3ull; a->mask |= 1u << i; d->tf_b = (uint32_t)i; d->tf_stride = x->stride[i];
        vka_tex_gw_opaque(ad, a->s[i]);   // (a texture there: written by the GPU)
    }
    return a->mask != 0;
}
// Around one draw, inside its pass
static void tf_open(vka_dstate *d, tf_arg *a) {
    a->cb = g_cb; a->state = g_tfs.buf; a->go_on = !d->tf_fresh;
    if (d->tf_fresh) d->tf_slot = (uint32_t)(g_tfs.begun++ % TF_SLOTS);
    a->so = (VkDeviceSize)d->tf_slot * 16; d->tf_fresh = 0;
    TF_CALL(tf_run_begin, *a); g_tf_open = *a;
    static uint64_t t0, l0; const uint64_t t = now_ns(); g_tf_n++;
    if (g_tf_n < l0) l0 = 0;   // (another game in the process: tf_destroy)
    if (g_tf_n == 1 || t - t0 > 30000000000ull) {   // (every 30 s while there are any)
        VLOG("transform feedback (DM_VK_XFB=1): %llu draws captured so far (%llu since the last line), %llu begun, %llu DrawTransformFeedback, %llu captures not made; this one into buffer %u, %#llx, %llu bytes%s", (unsigned long long)g_tf_n,
             (unsigned long long)(g_tf_n - l0), (unsigned long long)g_tfs.begun, (unsigned long long)g_tf_draws, (unsigned long long)g_tf_lost, d->tf_b, (unsigned long long)d->tf_buf[d->tf_b].addr, (unsigned long long)a->s[d->tf_b],
             d->rast_discard ? "" : ", rasterized too");
        t0 = t; l0 = g_tf_n;
    }
}
static void tf_close(int *open) { if (*open) { *open = 0; TF_CALL(tf_run_end, g_tf_open); } }
// EglantinePS5: vka_state_op's cases, d already initialized (vka_state_op and vka_state_run see to it first). Inlined in both: a run of state records (vka_state_run)
// takes them without a call, a prologue and an epilogue each (a sampled profile, a racing game 2P: 9.5 % of the replay thread in vka_state_op, its return line 2.9 %)
// EglantinePS5: n bytes of the game's memory at addr (an arena pointer) from its backing memory when all of them lie mapped in one run there
// (dm_guest_run): a memcpy where plat_mem_read writes and reads a pipe (two system calls a read; a digging game's replay spent 9.5 %
// of its samples there, its deferred texture handles). 0: not the game's memory, a page it has not mapped, or several runs (the callers
// read as before)
const void *dm_guest_run(uintptr_t a, size_t n, size_t *len);
static int guest_words(uint64_t addr, void *out, size_t n) {
    size_t len = 0; const void *b = dm_guest_run((uintptr_t)addr, n, &len);
    if (!b || len < n) return 0;
    memcpy(out, b, n); return 1;
}
static inline __attribute__((always_inline)) int state_op(vka_dstate *d, uint32_t op, const void *a) {
    switch (op) {
    case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: { int tex = op == OP_SET_TEX_POOL, b = nvn_dpool_base(((const p_set_pool *)a)->pool, tex); if (tex) d->b.tex_base = b; else d->b.samp_base = b; break; }
    case OP_BIND_PROGRAM: { const p_bind_program *b = a;
        if (b->stages & 0x20) d->cprog = b->prog;
        for (int st = 0; st < VKA_NSTAGE; st++) if (st != 5 && (b->stages >> st & 1)) d->bst[st] = b->prog;   // NVN binds per stage (nvn_mtl.m bind_stages); 6 / 7: NVN2's task and mesh
        DG(PIPE); break; }
    case OP_BIND_STATE: {
        const p_bind_state *b = a; blend_st bs;
        switch (b->kind) {
        case 0: memcpy(&bs, b->bytes, sizeof bs); d->blend[bs.target] = bs; DG(PIPE); break;
        case 1: memcpy(&d->color, b->bytes, sizeof d->color); DG(PIPE); break;
        case 2: memcpy(&d->chmask, b->bytes, sizeof d->chmask); DG(PIPE); break;
        case 3: memcpy(&d->ms, b->bytes, sizeof d->ms); DG(PIPE); break;
        case 4: memcpy(&d->poly, b->bytes, sizeof d->poly); DG(PIPE); DG(RAST); DG(BIAS); break;   // (the polygon mode is the key's and the bias's, cull and front face the rasterizer's)
        case 5: memcpy(&d->ds, b->bytes, sizeof d->ds); DG(DS); break;
        }
        break; }
    case OP_BIND_VATTR: {
        const p_bind_vattr *b = a;
        if (b->first < 0 || b->n < 0 || b->first > 32 || b->n > 32 - b->first) break;
        const int end = b->first + b->n;
        for (int loc = b->first; loc < end; loc++) {
            memcpy(&d->attr[loc], &b->st[loc - b->first], sizeof d->attr[loc]);
            const uint64_t type = vin_type_of(d->attr[loc].fmt);   // (EglantinePS5: DM_VK_VIN_TYPE_MEMO; was vka_fmt_of here, the same answer)
            d->vin_types = (d->vin_types & ~(3ull << (2 * loc))) | (type << (2 * loc));
        }
        if (end > d->nattr) d->nattr = end;
        DG(PIPE); break;
    }
    case OP_BIND_VSTREAM: { const p_bind_vstream *b = a; if (b->first >= 0 && b->first + b->n <= 16) { memcpy(&d->stream[b->first], b->st, 8 * (size_t)b->n); if (b->first + b->n > d->nstream) d->nstream = b->first + b->n; DG(PIPE); } break; }
    case OP_BIND_VBUF: { const p_bind_vbuf *b = a; if (b->first >= 0 && b->first + b->n <= 16) { memcpy(&d->vbuf[b->first], b->r, sizeof *b->r * (size_t)b->n); DG(VBUF); } break; }
    case OP_BIND_VBUF1: { const p_bind_vbuf1 *b = a; const int32_t f = (int32_t)b->index;   // (EglantinePS5: vbuf_rec's one range, stored without its copy and the call to copy it)
        if (f >= 0 && f < 16) { d->vbuf[f] = (NVNbufferRange){b->addr, b->size}; DG(VBUF); } break; }
    case OP_BIND_UBO: case OP_BIND_UBO_SMALL: { p_bind_buf tmp; const p_bind_buf *b = bind_buf_rec(op, a, &tmp); if (b->stage >= 0 && b->stage < VKA_NSTAGE && b->index >= 0 && b->index < 16) d->b.ubo[b->stage][b->index] = (vka_range){b->addr, b->size}; break; }
    case OP_BIND_SSBO: { const p_bind_buf *b = a; if (b->stage >= 0 && b->stage < VKA_NSTAGE && b->index >= 0 && b->index < 16) {   // (EglantinePS5: the range held already keeps its generation)
        vka_range *r = &d->b.ssbo[b->stage][b->index]; if (r->addr != b->addr || r->size != b->size) { *r = (vka_range){b->addr, b->size}; d->bgen[b->stage][0] = bgen_new(); } } break; }
    case OP_BIND_TEX1: { const p_bind_tex1 *b = a;   // (EglantinePS5: bind_rec's one handle, compared and stored as a word: no record copy, no calls to copy and compare)
        const uint64_t tid = b->h & 0xfffff, sid = (uint32_t)b->h >> 20; const int nobase = b->stage & BIND_TEX1_NOBASE;
        const int32_t st = b->stage & ~BIND_TEX1_NOBASE, s = b->slot, tb = nobase ? 0 : b->tbase, sb = nobase ? 0 : b->sbase;
        const uint64_t nv = (tid ? tid + (uint64_t)tb : 0) | (sid ? sid + (uint64_t)sb : 0) << 20;
        if (st >= 0 && st < VKA_NSTAGE && s >= 0 && s < VKA_NTEX && d->b.tex[st][s] != nv) { d->b.tex[st][s] = nv; d->bgen[st][1] = bgen_new(); dpf_bind(nv); }   // (handles held already keep their generation)
        break; }
    case OP_BIND_TEX: { const p_bind_handles *b = a;
        if (b->n < 0 || b->n > 32) { VRED_ONCE("texture bind record with count %d: overwritten after recording", b->n); break; }
        const uint64_t *hs = b->h; uint64_t h[32];   // (EglantinePS5: the record's handles as they are, copied only to be refreshed)
        if (b->defer && b->src && b->n) {   // BindTexturesDeferred: the handles as memory holds them now (nvn_mtl.m bh_fresh); placed guest memory read directly, else word by word through the fault-safe read
            uint32_t w[32]; memcpy(h, b->h, 8 * (size_t)b->n); hs = h;
            if (vka_addr(b->src, 4u * (uint64_t)b->n, NULL, NULL, NULL)) { memcpy(w, (const void *)(uintptr_t)b->src, 4 * (size_t)b->n); for (int k = 0; k < b->n; k++) h[k] = w[k]; }
            else if (guest_words(b->src, w, 4 * (size_t)b->n)) for (int k = 0; k < b->n; k++) h[k] = w[k];   // (EglantinePS5: the game's heap through its backing memory)
            else if (!plat_mem_read(b->src, w, 4 * (size_t)b->n)) for (int k = 0; k < b->n; k++) h[k] = w[k];   // one read for the run (they are in the game's heap; profile p2: 3.4 % in process_vm_readv)
            else for (int k = 0; k < b->n; k++) if (!plat_mem_read(b->src + 4u * k, &w[k], 4)) h[k] = w[k];   // a run across an unreadable page: word by word
        }
        if (b->stage >= 0 && b->stage < VKA_NSTAGE && b->first >= 0 && b->first + b->n <= VKA_NTEX && memcmp(&d->b.tex[b->stage][b->first], hs, 8 * (size_t)b->n)) {   // (EglantinePS5: handles held already keep their generation)
            memcpy(&d->b.tex[b->stage][b->first], hs, 8 * (size_t)b->n); d->bgen[b->stage][1] = bgen_new(); for (int k = 0; k < b->n; k++) dpf_bind(hs[k]); }
        break; }
    case OP_BIND_SAMP: { const p_bind_handles *b = a; if (b->stage >= 0 && b->stage < VKA_NSTAGE && b->first >= 0 && b->n >= 0 && b->first + b->n <= 128 && memcmp(&d->b.samp[b->stage][b->first], b->h, 8 * (size_t)b->n)) {
        memcpy(&d->b.samp[b->stage][b->first], b->h, 8 * (size_t)b->n); d->bgen[b->stage][1] = bgen_new(); } break; }   // (EglantinePS5: handles held already keep their generation)
    case OP_BIND_IMG: { const p_bind_handles *b = a; if (b->stage >= 0 && b->stage < VKA_NSTAGE && b->first >= 0 && b->n >= 0 && b->first + b->n <= 32 && memcmp(&d->b.img[b->stage][b->first], b->h, 8 * (size_t)b->n)) {
        memcpy(&d->b.img[b->stage][b->first], b->h, 8 * (size_t)b->n); d->bgen[b->stage][1] = bgen_new(); } break; }
    case OP_STENCIL: { const p_stencil *b = a;
        for (int f = 0; f < 2; f++) if (b->face & (1 << f)) { if (b->which == 0) d->st_vmask[f] = (uint32_t)b->value_mask; else if (b->which == 1) d->st_wmask[f] = (uint32_t)b->mask; else d->st_ref[f] = (uint32_t)b->ref; }
        DG(STENCIL); break; }
    case OP_POLY_OFFSET: d->po = *(const p_poly_offset *)a; DG(BIAS); break;
    case OP_VIEWPORTS: { const p_viewports *b = a; for (int i = 0; i < b->n && b->first + i < 16; i++) memcpy(d->vp[b->first + i], b->v[i], 16); d->has_vp = 1; DG(VP); break; }
    case OP_DEPTH_RANGE: { const p_depth_range *b = a; d->dr[0] = b->n; d->dr[1] = b->f; DG(VP); break; }
    case OP_DEPTH_CLAMP: d->depth_clamp = ((const p_depth_clamp *)a)->on; DG(PIPE); break;
    case OP_DEPTH_BOUNDS: d->dbounds = *(const p_depth_bounds *)a; DG(DS); break;
    case OP_VP_SWIZZLE: { const p_vp_swizzle *b = a; if (b->first >= 0 && b->first + b->n <= 16) { memcpy(d->vp_sw[b->first], b->sw, 4 * (size_t)b->n); DG(PIPE); DG(VP); } break; }
    case OP_BLEND_COLOR: memcpy(d->blend_color, ((const p_blend_color *)a)->rgba, 16); DG(BLEND); break;
    case OP_ALPHA_REF: d->alpha_ref = ((const p_alpha_ref *)a)->ref; break;   // (EglantinePS5: read at each draw, aref_push)
    case OP_PUSH_CONST: { const p_push_const *b = a; if ((uint32_t)b->offset + b->size <= DMSH_PUSH_SIZE && memcmp(d->b.push[b->compute ? 1 : 0] + b->offset, b->data, b->size)) {   // (EglantinePS5: bytes held already keep their generation)
        memcpy(d->b.push[b->compute ? 1 : 0] + b->offset, b->data, b->size); d->pgen[b->compute ? 1 : 0] = bgen_new(); } break; }
    case OP_TF_BIND: { const p_tf_bind *b = a; if (b->index >= 0 && b->index < 4) { d->tf_buf[b->index].addr = b->addr; d->tf_buf[b->index].size = b->size; } break; }   // (EglantinePS5: DM_VK_XFB)
    case OP_TF_STATE: tf_state(d, a); DG(PIPE); break;
    case OP_PRIM_RESTART: d->restart = *(const p_prim_restart *)a; break;
    case OP_RAST_DISCARD: d->rast_discard = ((const p_rast_discard *)a)->on; DG(PIPE); DG(RAST); break;
    case OP_PATCH_SIZE: d->patch = ((const p_patch_size *)a)->n; DG(PIPE); break;
    case OP_TESS_LEVELS: { const p_tess_levels *b = a; if (b->outer) memcpy(d->tess_outer, b->v, sizeof d->tess_outer); else memcpy(d->tess_inner, b->v, sizeof d->tess_inner); break; }
    case OP_SAMPLE_MASK: d->sample_mask = ((const p_sample_mask *)a)->mask; DG(PIPE); break;
    case OP_RASTER: { const p_raster *b = a;
        switch (b->what) {
        case RASTER_CONSERVATIVE: d->cons = b->a; break;
        case RASTER_DILATE: d->dilate = b->f; break;
        case RASTER_CONSERVATIVE_MODE: d->cons_mode = b->a; break;
        case RASTER_SUBPIXEL_BIAS: d->subpixel_bias[0] = b->a; d->subpixel_bias[1] = b->b; break;
        case RASTER_PROVOKING: d->provoking = b->a; break;
        }
        DG(PIPE); break; }
    case OP_EXCL_SCISSOR: { const p_excl_scissor *b = a;
        if (!b->what) d->excl_on = b->first;
        else if (b->first >= 0 && b->n >= 0 && b->first + b->n <= 16) { memcpy(d->excl[b->first], b->r, 16 * (size_t)b->n); if (b->first + b->n > d->excl_n) d->excl_n = b->first + b->n; }
        DG(PIPE); break; }
    case OP_VRS_IMAGE: d->vrs = *(const p_vrs_image *)a; DG(PIPE); break;   // (the pass's: a pass begun forgets the memos anyway)
    case OP_VRS_PALETTE: { const p_vrs_palette *b = a; memcpy(d->vrs_pal[b->viewport & 15], b->rate, 16); DG(PIPE);
        static _Atomic int noted; int coarse = 0; for (int i = 0; i < 16; i++) coarse |= b->rate[i] != 5;
        if (coarse && !atomic_exchange(&noted, 1)) VLOG("shading-rate palette: the first with rates other than one invocation a pixel, viewport %d: %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u", b->viewport,
                                                        b->rate[0], b->rate[1], b->rate[2], b->rate[3], b->rate[4], b->rate[5], b->rate[6], b->rate[7], b->rate[8], b->rate[9], b->rate[10], b->rate[11], b->rate[12], b->rate[13], b->rate[14], b->rate[15]);
        break; }
    case OP_BIND_DEFER: bind_deferred(d, a); break;
    case OP_PUSH_DEFER: { const p_push_defer *b = a;
        if ((uint32_t)b->offset + b->size <= DMSH_PUSH_SIZE) {   // (EglantinePS5: drv_seg: the bytes read first, the same as held keep the generation; a failed read is made again in place, as before (it may leave part written), with a new one)
            uint8_t *t = d->b.push[b->compute ? 1 : 0] + b->offset, w[DMSH_PUSH_SIZE];
            if (cpu_read(b->src, w, b->size)) { if (memcmp(t, w, b->size)) { memcpy(t, w, b->size); d->pgen[b->compute ? 1 : 0] = bgen_new(); } }
            else { d->pgen[b->compute ? 1 : 0] = bgen_new();
                   if (!cpu_read(b->src, t, b->size)) VRED_ONCE("deferred push constants at %#llx are not readable: not pushed", (unsigned long long)b->src); } }
        break; }
    default: return 0;   // (EglantinePS5: every other case is one of vka_state_op_is's ops, and the only ones it names)
    }
    return 1;
}
int vka_state_op(vka_dstate *d, uint32_t op, const void *a) {
    if (!d->inited) vka_dstate_reset(d);
    return state_op(d, op, a);
}
// EglantinePS5 (vka.h): the state records from p on, as vka_state_op takes them one by one. d is initialized at the first record taken, as vka_state_op would;
// no state record makes it uninitialized again, so the check is made once a run instead of once a record
const uint8_t *vka_state_run(vka_dstate *d, const uint8_t *p) {
    op_hdr h; memcpy(&h, p, sizeof h);
    if (h.size < 8 || !vka_state_op_is(h.op)) return p;
    if (!d->inited) vka_dstate_reset(d);
    for (;;) {
        state_op(d, h.op, p + 8);
        p += h.size;
        memcpy(&h, p, sizeof h);
        if (h.size < 8 || !vka_state_op_is(h.op)) return p;
    }
}
#undef DG
#ifndef VKA_NO_ENC   // (the main instance's alone: the replay thread's state walk of a segment it gave away, vka_exec.c par_run)
// EglantinePS5 (DM_VK_STATE0_LAZY, vka_exec.c walk_state0): the state records of a segment given to a DM_VK_PAR worker, walked by the replay thread for its state
// only (no draw is recorded from it there). A digging game binds each texture of each draw with BindTexturesDeferred, one handle a call: the replay reads the
// handle at its address in the game's heap when it takes the record (state_op, OP_BIND_TEX: a segment lookup that fails, the guest's page table, a copy), and in a
// segment of 400 draws the same few slots are bound hundreds of times: every read but each slot's last is written over before anything reads the slot (the draws of
// the segment are the worker's, from its own walk of the same records). Here such a record (one handle, deferred, its stage and slot in range: state_op then writes
// the slot whatever the read gives) is kept pending by its slot instead of taken; a later record that is certain to write the slot (another such record; a texture
// bind in range, OP_BIND_TEX / OP_BIND_TEX1) drops it unread; a record that may or may not write texture slots (OP_BIND_DEFER: its read can fail) has the pending ones
// taken first; and the walk's end takes those left (vka_state_lazy_flush), each by state_op as before. The slots then hold what taking every record in order leaves
// in them (a pending record is read at the segment's end instead of at its place in it: the worker that records the segment reads it later still). The stage's
// handle generation (bgen[st][1]) changes when a record taken changes a slot, as before; when the records left unread changed slots that end as they began, it now
// stays, which is what it stands for (equal generations, equal handles). g_lz: the pending record of each slot, the slots that have (or had) one, and the counts
// (records left unread, records read at a walk's end)
enum { LZ_MAX = 512 };
static struct { const void *rec[VKA_NSTAGE][VKA_NTEX]; uint16_t at[LZ_MAX]; int n; uint64_t left, read; } g_lz;
void vka_state_lazy_flush(vka_dstate *d) {
    for (int i = 0; i < g_lz.n; i++) {
        const void **r = &g_lz.rec[g_lz.at[i] / VKA_NTEX][g_lz.at[i] % VKA_NTEX];
        if (*r) { const void *a = *r; *r = NULL; g_lz.read++; vka_state_op(d, OP_BIND_TEX, a); }
    }
    g_lz.n = 0;
}
static inline int lz_take(vka_dstate *d, uint32_t op, const void *a) {   // 1: the record is kept pending (not taken now); 0: the caller takes it
    if (op == OP_BIND_TEX) { const p_bind_handles *b = a;
        if (b->n >= 1 && b->n <= 32 && b->stage >= 0 && b->stage < VKA_NSTAGE && b->first >= 0 && b->first + b->n <= VKA_NTEX) {   // (state_op writes its slots)
            if (b->n == 1 && b->defer && b->src) {
                const void **r = &g_lz.rec[b->stage][b->first];
                if (*r) g_lz.left++;   // (the slot's pending record: written over unread)
                else { if (g_lz.n == LZ_MAX) vka_state_lazy_flush(d); g_lz.at[g_lz.n++] = (uint16_t)(b->stage * VKA_NTEX + b->first); }
                *r = a; return 1;
            }
            for (int i = 0; i < b->n; i++) { const void **r = &g_lz.rec[b->stage][b->first + i]; if (*r) { *r = NULL; g_lz.left++; } }
        }
    } else if (op == OP_BIND_TEX1) { const p_bind_tex1 *b = a; const int32_t st = b->stage & ~BIND_TEX1_NOBASE, s = b->slot;
        if (st >= 0 && st < VKA_NSTAGE && s >= 0 && s < VKA_NTEX && g_lz.rec[st][s]) { g_lz.rec[st][s] = NULL; g_lz.left++; }   // (state_op leaves the slot at this handle)
    } else if (op == OP_BIND_DEFER && g_lz.n) vka_state_lazy_flush(d);
    return 0;
}
const uint8_t *vka_state_run_lazy(vka_dstate *d, const uint8_t *p) {   // vka_state_run, the deferred single-handle texture binds kept pending
    op_hdr h; memcpy(&h, p, sizeof h);
    if (h.size < 8 || !vka_state_op_is(h.op)) return p;
    if (!d->inited) vka_dstate_reset(d);
    for (;;) {
        if (!lz_take(d, h.op, p + 8)) state_op(d, h.op, p + 8);
        p += h.size;
        memcpy(&h, p, sizeof h);
        if (h.size < 8 || !vka_state_op_is(h.op)) return p;
    }
}
int vka_state_op_lazy(vka_dstate *d, uint32_t op, const void *a) {   // vka_state_op, the same
    if (!d->inited) vka_dstate_reset(d);
    if (lz_take(d, op, a)) return 1;
    return vka_state_op(d, op, a);
}
void vka_state_lazy_stats(uint64_t out[2]) { out[0] = g_lz.left; out[1] = g_lz.read; }
#endif

// EglantinePS5: whether vka_state_op takes op (the same cases): a command list of these, scissors and draws is translated apart (vka_exec.c, DM_VK_PAR). vka.h's table
int vka_state_op_known(uint32_t op) { return vka_state_op_is(op); }

// ---------- Static buffers: zeros, a write sink, the support buffer ----------
static vka_span g_zero, g_sink, g_support;
static int statics(void) {
    static int ok = -1; if (ok >= 0) return ok;
    ok = vka_static(65536, V.ub_align > V.sb_align ? V.ub_align : V.sb_align, &g_zero) && vka_static(65536, V.sb_align, &g_sink) && vka_static(VKA_SUPPORT_SIZE, V.ub_align, &g_support);
    if (ok) { memset(g_zero.ptr, 0, 65536); memset(g_sink.ptr, 0, 65536); vka_support_fill(g_support.ptr, VKA_SUPPORT_SIZE); }
    return ok;
}

static int vka_unbound_one(uint8_t dim);   // (EglantinePS5: DM_VK_UNBOUND_ONE; static: this file is built once per instance)

// ---------- Descriptor sets that do not fit a push (per submission slot) ----------
enum { NSLOT = 8, MAXPOOLS = 64 };
static VkDescriptorPool g_dp[NSLOT][MAXPOOLS]; static int g_ndp[NSLOT], g_cur_dp[NSLOT];
// EglantinePS5: the draws' own sets (set 0 of non-push layouts, the pixel shader's sets) come from pools of their own, which only the binding step uses (bind_tail):
// on the encoder thread while it records (DM_VK_ENC_BIND), else on the replay thread with the encoder drained
static VkDescriptorPool g_edp[NSLOT][MAXPOOLS]; static int g_endp[NSLOT], g_ecur[NSLOT];
void vka_dyn_invalidate(void);
static void drv_memo_reset(void);
static void fsc_reset(void);
static void fsc_reset_slot(unsigned s);
static void memu_sub_begin(unsigned s);
static void dp_reserve_fill(void);
static void ix_tell(void);
void vka_draw_sub_begin(VkCommandBuffer cb, unsigned slot) {
    g_cb = cb; g_slot = slot % NSLOT; vka_dyn_invalidate();
    memu_sub_begin(g_slot);   // (Lichii: the mesh emulation's buffers of the slot are free again)
    ix_tell();   // (EglantinePS5: an indirect draw of quads over its limit)
#ifndef VKA_NO_ENC   // (EglantinePS5: not a DM_VK_PAR instance's, which a worker starts on its own thread: the replay thread's alone, which started the main instance before)
    { void vka_mem_rec_thread(void); vka_mem_rec_thread(); }   // the address lookups' cache outside TLS for the recording thread (vka_mem.c)
#endif
    drv_memo_reset();   // the last submission's scratch spans go with its fence
    g_dpf = VKA_ENV("DM_VK_DRAW_PF", 15); g_pl_on = VKA_ENV("DM_VK_PROG_LAST", 1); g_prof = VKA_ENV("DM_VK_PROF", 0); g_dyn_filter = VKA_ENV("DM_VK_DYN_FILTER", 1); g_pass_keep = VKA_ENV("DM_VK_PASS_KEEP", 1); g_vb_filter = VKA_ENV("DM_VK_VB_FILTER", 1);   // live: from this submission
    g_vin_keep = VKA_ENV("DM_VK_VIN_KEEP", VKA_VIN_KEEP_DEF) != 0;
    for (int i = 0; i < g_ndp[g_slot]; i++) vk.vkResetDescriptorPool(V.dev, g_dp[g_slot][i], 0);   // the slot's last submission is done (mtl_sub_begin waited for it)
    g_cur_dp[g_slot] = 0; dp_reserve_fill();
#ifndef VKA_NO_ENC
    // (EglantinePS5) The binding step's pools and set cache are the encoder's while it records: drained first. With DM_VK_ASYNC_COMMIT the encoder may still bind an
    // earlier submission, but in its own slot's pools and cache (by slot since): this slot's last submission is done (slot_take), so they are not the encoder's now
    if (!vka_async_sub) vka_enc_sync();
#endif
    for (int i = 0; i < g_endp[g_slot]; i++) vk.vkResetDescriptorPool(V.dev, g_edp[g_slot][i], 0);
    g_ecur[g_slot] = 0;
    fsc_reset_slot(g_slot);   // (Lichii: its sets were the slot's)
#ifndef VKA_NO_ENC   // (EglantinePS5: the main instance's, on the replay thread, at every submission; its timers are not for a worker's thread)
    vka_pso_save(0);
#endif
    static int ph; VkImageView placeholder(uint8_t dim, int storage);
    if ((!V.null_desc || vka_unbound_one(1) || vka_unbound_one(2) || vka_unbound_one(3) || VKA_ENV("DM_VK_ONES_CYCLE", 0) > 0) && !ph && statics()) {   // no null descriptors (EglantinePS5: or DM_VK_UNBOUND_ONE, DM_VK_ONES_CYCLE): the placeholders are made here, outside any pass (their first use records a clear)
        ph = 1; static const uint8_t dims[] = {1, 2, 3, 1 | DMSH_VK_DIM_ARRAY, 3 | DMSH_VK_DIM_ARRAY};
        for (size_t i = 0; i < sizeof dims; i++) for (int c = 0; c < 3; c++) placeholder(dims[i] | (c == 1 ? DMSH_VK_DIM_SINT : c == 2 ? DMSH_VK_DIM_UINT : 0), 0);
    }
}
int vka_dpool_count(void) { int n = 0; for (int i = 0; i < NSLOT; i++) n += g_ndp[i]; return n; }   // (Lichii: the VRAM line)
static VkDescriptorSet set_alloc_in(VkDescriptorPool dp[][MAXPOOLS], int *ndp, int *cur, unsigned slot, VkDescriptorSetLayout l);
static VkDescriptorSet set_alloc(VkDescriptorSetLayout l) { return set_alloc_in(g_dp, g_ndp, g_cur_dp, (unsigned)g_slot, l); }
static VkDescriptorSet set_alloc_e(VkDescriptorSetLayout l, unsigned slot) { return set_alloc_in(g_edp, g_endp, g_ecur, slot % NSLOT, l); }   // (the binding step's)
// EglantinePS5: a pool that cannot be made must not leave a draw without its set: the draw is recorded all the same, and its shader then reads whatever the set's user
// registers hold as an address (an adventure game on the console, 861 s, the memory pool empty: "descriptor pool not made", then a GPU page fault at 0x200000000).
// A pool of an eighth of the size is tried next, then the instance's reserve is taken, a full pool made while there was memory (vka_draw_sub_begin -> dp_reserve_fill)
static VkResult dpool_make(uint32_t div, VkDescriptorPool *out) {
    VkDescriptorPoolSize ps[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8192 / div}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048 / div}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8192 / div},
                                 {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024 / div}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024 / div}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024 / div},
                                 {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 256 / div}, {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 256 / div}};
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1024 / div, .poolSizeCount = sizeof ps / sizeof *ps, .pPoolSizes = ps};
    *out = VK_NULL_HANDLE; const VkResult r = vk.vkCreateDescriptorPool(V.dev, &pi, NULL, out);
    if (r) *out = VK_NULL_HANDLE;
    return r;
}
static _Atomic uint64_t g_dp_res;   // the reserve (a VkDescriptorPool, 0: none): filled by the recording thread, taken by it or by the encoder's
static void dp_reserve_fill(void) {
    static uint64_t next; if (atomic_load_explicit(&g_dp_res, memory_order_relaxed)) return;
    const uint64_t t = now_ns(); if (t < next || (next && vka_pool_short())) return;   // (not while the pool is short: a failing allocation can wait seconds for the memory service)
    next = t + 5000000000ull;
    VkDescriptorPool p; if (!dpool_make(1, &p)) atomic_store_explicit(&g_dp_res, (uint64_t)(uintptr_t)p, memory_order_release);
}
static VkDescriptorSet set_alloc_in(VkDescriptorPool dp[][MAXPOOLS], int *ndp, int *cur, unsigned slot, VkDescriptorSetLayout l) {
    for (;;) {
        int i = cur[slot];
        if (i == ndp[slot]) {
            if (i == MAXPOOLS) { VRED_ONCE("descriptor pools exhausted in one submission"); return VK_NULL_HANDLE; }
            const vka_ostep os = vka_o_begin(VKA_A_DESC);   // (EglantinePS5: the hitch line's "other" by part)
            VkResult rp = dpool_make(1, &dp[slot][i]);
            if (rp && !dpool_make(8, &dp[slot][i])) { rp = VK_SUCCESS; VRED_ONCE("descriptor pool not made: one of an eighth of the size taken"); }
            if (rp && (dp[slot][i] = (VkDescriptorPool)(uintptr_t)atomic_exchange_explicit(&g_dp_res, 0, memory_order_acquire))) { rp = VK_SUCCESS; VRED_ONCE("descriptor pool not made: the reserve taken"); }
            vka_o_end(VKA_A_DESC, os);
            if (rp) { VRED_ONCE("descriptor pool not made"); return VK_NULL_HANDLE; }
            ndp[slot]++;
        }
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp[slot][i], .descriptorSetCount = 1, .pSetLayouts = &l};
        VkDescriptorSet s; VkResult r = vk.vkAllocateDescriptorSets(V.dev, &ai, &s);
        if (!r) return s;
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) { VRED_ONCE("vkAllocateDescriptorSets %d", r); return VK_NULL_HANDLE; }
        cur[slot]++;
    }
}

// ---------- The render pass ----------
static struct {
    int on; VkRect2D area; uint32_t layers, samples;
    uint32_t ncolor; VkFormat cf[8]; uint8_t ckind[8]; VkFormat df, sf;
    vka_img *cim[8]; uint32_t clv[8], cl0[8]; int nci;   // the colour attachments (DM_VK_NANSCAN)
    uint32_t cnc[8], floop, floopx;                      // EglantinePS5 (DM_VK_FB_LOOP): their layers, by the same index; those the pass samples too, in the feedback loop layout (bits); those asked for and refused
    p_set_rt rt; int has_rt;                             // the targets it was opened for: a later SET_RT of the same targets keeps it open
    uint32_t cnl[8], dnl; VkExtent2D cext[8], dext;      // each attachment's layers and level size (clears in the pass must cover what they would outside it)
    int tf;                                              // EglantinePS5 (DM_VK_XFB): a draw of the pass captured outputs
    int swrite;                                          // a draw of the pass wrote memory (storage buffers or images, raw global stores, a geometry shader's claim)
    int bar_pending;                                     // a game barrier came inside the pass and was taken there (vka_rp_game_barrier): the draws after it are checked (bar_hazard)
    int scaled;                                          // Lichii: its targets are at the render scale: viewports and scissors scaled
    VkExtent2D own;                                      // Lichii: the area in the targets' own texels (not scaled): the render area shaders read
    int again;                                           // Lichii: every target was drawn in the frames just before too (drawn_again): only such draws are skipped while their pipeline is made asynchronously
    int vrs; uint64_t vrs_serial; view_t vrs_view; uint8_t vrs_has_view, vrs_rate[16];   // Lichii: its shading-rate attachment's image and palette (vrs_key)
} R;
// Lichii: the render scale's push constants of the draw or dispatch being bound (nvn_direct.h NVN_DIRECT_SCALE_PUSH_SIZE: the scaled textures' bits, the
// pixel stage's down factor; no image is scaled: vka_tex.c img_unscale), and the last pushed, which stays while every layout has the same push constant range (vka_dyn_invalidate forgets it)
static struct { uint32_t tex[4], img[2]; float down, pad; } g_scale_push;
static struct { typeof(g_scale_push) p; int valid; } g_scale_pushed;
// Lichii: the render area pushed last (nvn_direct.h NVN_DIRECT_RENDER_AREA_OFFSET), for draws whose shaders read it (VKA_F_RENDER_AREA)
static struct { float a[3]; int valid; } g_area_pushed;   // (EglantinePS5: without its fourth component, the alpha test's reference)
// EglantinePS5 (DM_VK_ALPHA_TEST): the alpha test's reference pushed last (NVN_DIRECT_ALPHA_REF_OFFSET); only draws whose pixel module has the test (vka_shader_atest_module) push it
static struct { uint32_t ref; int valid; } g_aref_pushed;
static void aref_push(VkPipelineLayout l, float ref) {
    uint32_t r; memcpy(&r, &ref, 4);
    if (g_aref_pushed.valid && g_aref_pushed.ref == r) return;
    vk.vkCmdPushConstants(g_cb, l, VK_SHADER_STAGE_ALL, NVN_DIRECT_ALPHA_REF_OFFSET, 4, &r);
    g_aref_pushed.ref = r; g_aref_pushed.valid = 1;
    vka_alpha_ref_note(r);
}
_Static_assert(sizeof g_scale_push == NVN_DIRECT_SCALE_PUSH_SIZE && offsetof(typeof(g_scale_push), img) == NVN_DIRECT_SCALE_IMAGES_OFFSET && offsetof(typeof(g_scale_push), down) == NVN_DIRECT_SCALE_DOWN_FACTOR_OFFSET, "RescalingLayout");
// Clears waiting for the pass of their targets (vka_rp_clear), in order: the next draw over the same targets opens its pass with them (loadOp CLEAR, or vkCmdClearAttachments),
// anything else does them outside a pass first (pc_flush), as before
enum { NPC = 16 };
static struct { int n; p_set_rt rt; vka_pclear c[NPC]; } PC;
// (EglantinePS5, DM_VK_PAR_PASS: into this instance's command buffer, which is the replay's for the main instance and a worker's own for the others; was vka_exec.c's)
static void pc_flush(void) { int n = PC.n; PC.n = 0; for (int i = 0; i < n; i++) vka_clear_outside_cb(g_cb, &PC.c[i]); }
// The same targets: the same textures and the same views of them (field by field: the records' padding is not compared)
static int view_same(const view_t *a, const view_t *b) {
    return a->set_levels == b->set_levels && a->set_layers == b->set_layers && a->set_format == b->set_format && (!a->set_levels || (a->base_level == b->base_level && a->nlevels == b->nlevels)) &&
           (!a->set_layers || (a->min_layer == b->min_layer && a->nlayers == b->nlayers)) && (!a->set_format || a->format == b->format);
}
static int rt_same(const p_set_rt *a, int ha, const p_set_rt *b, int hb) {
    if (!ha || !hb) return !ha && !hb;
    if (a->n != b->n || a->depth != b->depth || !!a->has_dview != !!b->has_dview || (a->has_dview && !view_same(&a->dview, &b->dview))) return 0;
    for (int i = 0; i < a->n && i < 8; i++) {
        if (a->color[i] != b->color[i] || !!a->has_cview[i] != !!b->has_cview[i]) return 0;
        if (a->color[i] && a->has_cview[i] && !view_same(&a->cview[i], &b->cview[i])) return 0;
    }
    return 1;
}
// Game barriers (OP_BARRIER) that came with a pass open: taken inside it (DM_VK_BAR_KEEP), ended it at once, ended it later at a draw that needed it (bar_hazard)
static uint64_t g_bar_in, g_bar_kept, g_bar_late;
#ifndef VKA_NO_ENC
// EglantinePS5 (DM_VK_GG_JUMP_N, vka.h): the open pass's record when it is >= 3000 wide (vka_exec.c vka_gg_mark), NULL otherwise
static vka_pinfo *g_gpi;
// EglantinePS5 (DM_VK_GG_FACTS, vka.h): whether the driver keeps a depth attachment compressed (HTILE: HiZ and Z compression) in the layout the pass uses (GENERAL),
// asked through VK_EXT_image_compression_control's subresource query where the host enabled it; 0 = not asked
static uint32_t gpi_htile(const vka_img *im, uint32_t lv) {
    static PFN_vkGetImageSubresourceLayout2 fn; static int tried;
    if (!tried) {
        tried = 1;
        if (vka_dev_ext(VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME)) {
            static const char *const names[] = {"vkGetImageSubresourceLayout2EXT", "vkGetImageSubresourceLayout2KHR", "vkGetImageSubresourceLayout2"};
            for (int i = 0; i < 3 && !fn; i++) fn = (PFN_vkGetImageSubresourceLayout2)vk.vkGetDeviceProcAddr(V.dev, names[i]);
        }
    }
    if (!fn || !im->img || !(im->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) return 0;
    VkImageCompressionPropertiesEXT cp = {VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT};
    VkSubresourceLayout2 sl = {VK_STRUCTURE_TYPE_SUBRESOURCE_LAYOUT_2, &cp};
    VkImageSubresource2 sr = {VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2, NULL, {im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT, lv, 0}};
    fn(V.dev, im->img, &sr, &sl);
    return cp.imageCompressionFlags & VK_IMAGE_COMPRESSION_DISABLED_EXT ? VKA_PA_NOHTILE : VKA_PA_HTILE;
}
static void gpi_at(vka_pinfo *P, const vka_img *im, uint32_t lv, uint32_t l0, uint32_t nl, int clear, uint32_t fl) {
    if (!im || P->nat >= VKA_PI_AT) return;
    vka_pat *t = &P->at[P->nat++];
    t->serial = im->serial; t->w = im->w; t->h = im->h; t->layers = im->layers; t->lv = lv; t->l0 = l0; t->nl = nl; t->fmt = (uint32_t)im->f.vk; t->samples = im->samples; t->usage = im->usage;
    t->flags = fl | (clear ? VKA_PA_CLEAR : 0) | (im->alt != VK_FORMAT_UNDEFINED || im->nx ? VKA_PA_LIST : 0) | (im->any_fmt ? VKA_PA_ANYFMT : 0) | (im->rs ? VKA_PA_SPARSE : 0)
             | (im->m.z ? VKA_PA_ZSHARED : 0) | (im->scaled ? VKA_PA_SCALED : 0) | (im->usage & VK_IMAGE_USAGE_STORAGE_BIT ? VKA_PA_STORAGE : 0);
    if ((fl & VKA_PA_DS) && VKA_ENV("DM_VK_GG_FACTS", 1)) t->flags |= gpi_htile(im, lv);
}
// EglantinePS5 (DM_VK_GG_FACTS): a pixel shader's facts (VKA_FS_*) from its base module's SPIR-V: what makes RADV test depth late (DB_SHADER_CONTROL Z_ORDER LATE_Z
// and EXEC_ON_HIER_FAIL for memory writes without EarlyFragmentTests; Z_EXPORT for a written depth; KILL_ENABLE for discards)
static uint32_t spv_ps_facts(const uint32_t *w, size_t n) {
    if (n < 5 || w[0] != 0x07230203u || !w[3] || w[3] > (1u << 22)) return 0;
    const uint32_t bound = w[3];
    uint8_t *mem = calloc(bound, 1);   // 1: a pointer type into memory others see (Uniform buffer blocks, CrossWorkgroup, Image, StorageBuffer, PhysicalStorageBuffer); 2: such a pointer
    if (!mem) return 0;
    uint32_t f = VKA_FS_KNOWN;
    for (size_t i = 5; i < n;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > n) break;
        const uint32_t *o = w + i + 1, no = wc - 1;
        switch (op) {
        case 17: if (no >= 1 && o[0] == 35) f |= VKA_FS_SAMPLE; break;   // OpCapability SampleRateShading
        case 16: if (no >= 2) { if (o[1] == 12) f |= VKA_FS_DEPTH; else if (o[1] == 9) f |= VKA_FS_EARLY; } break;   // OpExecutionMode DepthReplacing / EarlyFragmentTests
        case 71: case 72: {   // OpDecorate / OpMemberDecorate BuiltIn FragDepth, SampleId, SamplePosition
            const uint32_t at = op == 71 ? 1 : 2;
            if (no > at + 1 && o[at] == 11) { const uint32_t b = o[at + 1]; if (b == 22) f |= VKA_FS_DEPTH; else if (b == 18 || b == 19) f |= VKA_FS_SAMPLE; }
            break; }
        case 32: if (no >= 2 && o[0] < bound && (o[1] == 2 || o[1] == 5 || o[1] == 11 || o[1] == 12 || o[1] == 5349)) mem[o[0]] = 1; break;   // OpTypePointer
        case 59: case 65: case 66: case 67: case 70: case 83: case 120: case 124: case 169: case 245:   // pointers made from such pointer types (variables, access chains, copies, casts)
            if (no >= 2 && o[0] < bound && o[1] < bound && mem[o[0]] == 1) mem[o[1]] = 2;
            break;
        case 62: case 63: if (no >= 1 && o[0] < bound && mem[o[0]] == 2) f |= VKA_FS_MEM; break;   // OpStore / OpCopyMemory into such memory
        case 99: f |= VKA_FS_MEM; break;   // OpImageWrite
        case 228: case 229: case 230: case 231: case 232: case 233: case 234: case 235: case 236: case 237: case 238: case 239: case 240: case 241: case 242:
        case 5614: case 5615: case 6035: f |= VKA_FS_MEM; break;   // atomics (but loads)
        case 252: case 4416: case 5380: f |= VKA_FS_KILL; break;   // OpKill, OpTerminateInvocation, OpDemoteToHelperInvocation
        default: break;
        }
        i += wc;
    }
    free(mem);
    return f;
}
static uint32_t gpi_fs_facts(const vka_shader *s) {   // (the replay thread; one scan per shader key and run, kept in a small table)
    if (!s) return VKA_FS_NONE;
    enum { NF = 1024 };
    static struct { uint64_t key; uint32_t f; } tab[NF];
    const size_t h = (size_t)((s->key * 0x9E3779B97F4A7C15ull) >> 54) & (NF - 1);
    for (size_t k = 0, j = h; k < 8; k++, j = (j + 1) & (NF - 1)) if (tab[j].f && tab[j].key == s->key) return tab[j].f;
    uint32_t f = 0;
    if (s->lib && s->e) {
        const dmsh_vk_module *m = vka_shlib_module(s->lib, s->e, DMSH_VK_MOD_BASE);
        size_t nb = 0; char err[128] = "";
        uint32_t *w = m ? vka_shlib_spirv(s->lib, m, &nb, err, sizeof err) : NULL;
        if (w) { f = spv_ps_facts(w, nb / 4); free(w); }
        if (f) f |= (s->e->flags & DMSH_VK_F_EARLY_Z ? VKA_FS_NVN_EARLY : 0) | (s->e->flags & DMSH_VK_F_ALPHA_TEST ? VKA_FS_ALPHA_SPEC : 0);
    }
    if (!f) return 0;
    for (size_t k = 0, j = h; k < 8; k++, j = (j + 1) & (NF - 1)) if (!tab[j].f) { tab[j].key = s->key; tab[j].f = f; break; }
    return f;
}
static void gpi_draw(vka_pinfo *P, vka_shader *const *sh, int kind, uint64_t verts, uint32_t st) {   // kind: 0 direct, 1 indexed, 2 indirect, 3 mesh, 4 emulated mesh, 5 expanded (quads, loops)
    P->draws++;
    if (kind == 1) P->idx++; else if (kind == 2) P->ind++; else if (kind == 3) P->mesh++; else if (kind == 4) P->emu++; else if (kind == 5) P->expand++; else P->other++;
    if (kind == 0 || kind == 1 || kind == 5) P->verts += verts;
    const uint64_t pre = sh[7] ? sh[7]->key : sh[0] ? sh[0]->key : 0, fs = sh[1] ? sh[1]->key : 0;
    uint32_t lo = 0;
    for (uint32_t i = 0; i < P->ntop; i++) {
        if (P->top[i].pre == pre && P->top[i].fs == fs) { P->top[i].draws++; P->top[i].st |= st; if (kind == 0 || kind == 1 || kind == 5) P->top[i].verts += verts; return; }
        if (P->top[i].draws < P->top[lo].draws) lo = i;
    }
    if (P->ntop < VKA_PI_TOP) lo = P->ntop++;
    else if (P->top[lo].draws > 1) return;   // (full: an entry drawn once gives way)
    P->top[lo] = (vka_ptop){pre, fs, 1, kind == 0 || kind == 1 || kind == 5 ? verts : 0, st ? gpi_fs_facts(sh[1]) : 0, st};
}
#endif
#ifndef VKA_NO_ENC
// EglantinePS5 (DM_VK_PASS_DUMP, vka_passdump.c): the dumped frame's passes, draws and dispatches
static struct { uint32_t step, draws, nkey; uint64_t skipped, key[64][2]; int32_t tid[256]; int ntid, open; const tex_t *depth; view_t dv; int has_dv; } PD;
static void rt_range(const vka_img *im, const view_t *v, int has_v, uint32_t *lv, uint32_t *l0, uint32_t *nl);
static void pd_tids(const vka_res *r, int n) { for (int i = 0; i < n; i++) if (r[i].what == VKA_R_TEX && r[i].tid > 0) { int k = 0; while (k < PD.ntid && PD.tid[k] != r[i].tid) k++; if (k == PD.ntid && k < (vka_pd_all ? 256 : 24)) PD.tid[PD.ntid++] = r[i].tid; } }
static int pd_reads(void) {   // the textures of PD.tid, sampled: 1 = a barrier is due
    int any = 0;
    for (int i = 0; i < PD.ntid; i++) {
        uint32_t lv, l0; vka_tex_id_sub(PD.tid[i], &lv, &l0); vka_img *im = vka_tex_id_img(PD.tid[i], g_cb);
        if (!im) { vka_pd_log("pass dump:   sample: read T%d: NO IMAGE", PD.tid[i]); continue; }
        char b[40]; snprintf(b, sizeof b, "read T%d", PD.tid[i]); any |= vka_img_lv(im, &lv) && vka_pd_sample(g_cb, im, lv, l0, b);
    }
    return any;
}
static void pd_skips(void) {   // the draws not made since the last call, by the line of this file that left them out (DM_VK_PASS_DUMP_ALL)
    static uint64_t last[2048]; static int live;
    if (live != vka_pd_live) { live = vka_pd_live; memcpy(last, vka_skip_line, sizeof last); return; }
    for (int i = 0; i < 2048; i++) if (vka_skip_line[i] != last[i]) { vka_pd_log("pass dump: %llu draws not made: vka_draw.c line %d, or that plus or minus 2048", (unsigned long long)(vka_skip_line[i] - last[i]), i); last[i] = vka_skip_line[i]; }
}
static void pd_pass_begin(const p_set_rt *rt, int n, const VkRenderingAttachmentInfo *ca, const VkRenderingAttachmentInfo *dp, const VkRenderingAttachmentInfo *sp) {
    vka_pd_ind_reset(g_cb); if (vka_pd_all) pd_skips();
    memset(&PD, 0, sizeof PD); PD.step = vka_pd_next(); PD.skipped = g_skipped; PD.open = vka_pd_live;
    vka_pd_log("pass dump: pass %u: %ux%u, %u layers, %u samples%s", PD.step, R.area.extent.width, R.area.extent.height, R.layers, R.samples, R.vrs ? ", with a shading-rate image" : "");
    for (int i = 0, ci = 0; i < n; i++) {
        const tex_t *t = rt->color[i]; if (!t) continue;
        const int vf = rt->has_cview[i] && rt->cview[i].set_format ? rt->cview[i].format : 0;
        if (!ca[i].imageView) { vka_pd_log("pass dump:   target %d: serial %llu format %#x view format %#x %ux%u: NOT DRAWN INTO (no image, or no view of it)", i, (unsigned long long)t->serial, t->d.format, vf, t->d.width, t->d.height); continue; }
        const vka_img *im = R.cim[ci];
        vka_pd_log("pass dump:   target %d: serial %llu format %#x view format %#x (VkFormat %d), image of serial %llu format %#x %ux%u, level %u layer %u+%u, %s", i, (unsigned long long)t->serial, t->d.format, vf, R.cf[i],
             (unsigned long long)im->serial, im->d.format, im->w, im->h, R.clv[ci], R.cl0[ci], R.cnl[i], ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? "clear" : "load");
        ci++;
    }
    if (R.has_rt && rt->depth) {
        if (dp || sp) { PD.depth = rt->depth; PD.dv = rt->dview; PD.has_dv = rt->has_dview; }
        vka_pd_log("pass dump:   depth: serial %llu format %#x %ux%u%s", (unsigned long long)rt->depth->serial, rt->depth->d.format, rt->depth->d.width, rt->depth->d.height,
             !dp && !sp ? ": NOT USED (no image, or no view of it)" : (dp ? dp : sp)->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? ", clear" : ", load");
    }
}
static void pd_draw(const vka_dstate *d, vka_shader *const sh[VKA_NSTAGE], const p_draw *dw, const p_draw_idx *di, const p_scissor *sc);
static void pd_pass_end(void) {   // after the pass and its barrier
    if (PD.open != vka_pd_live) return;   // (a pass begun before the dump)
    PD.open = 0; int any = 0;
    vka_pd_log("pass dump: pass %u ends: %u draws, %u pairs of shaders, %llu draws not made", PD.step, PD.draws, PD.nkey, (unsigned long long)(g_skipped - PD.skipped));
    if (vka_pd_all) pd_skips();
    if (PD.draws <= 4 || vka_pd_all) any |= pd_reads();   // (what it read, as it is after it)
    for (uint32_t i = 0; i < R.nci; i++) { char b[40]; snprintf(b, sizeof b, "written, target %u", i); any |= vka_pd_sample(g_cb, R.cim[i], R.clv[i], R.cl0[i], b); }
    if (PD.depth) { vka_img *im = vka_tex_get(PD.depth, g_cb); uint32_t lv, l0, nl; if (im) { rt_range(im, &PD.dv, PD.has_dv, &lv, &l0, &nl); any |= vka_pd_sample(g_cb, im, lv, l0, "written, depth"); } }
    any |= vka_pd_ind_copy(g_cb); any |= vka_pd_geo_copy(g_cb);
    if (any) vka_barrier(g_cb);
}
#endif
static void fb_loop_layouts(uint32_t set, int in);   // (EglantinePS5, DM_VK_FB_LOOP: above rp_begin)
void vka_rp_end(void) {
    if (PC.n) pc_flush();
    if (!R.on) return;
    dirty_all();   // (EglantinePS5: the memos were the pass's)
    vk.vkCmdEndRendering(g_cb);
#ifndef VKA_NO_ENC
    vka_gg_mark(g_cb, VKA_GG_OUT);   // (EglantinePS5, DM_VK_GPU_GROUPS: the main instance's passes only)
    g_gpi = NULL;
#endif
    vka_barrier(g_cb);   // the pass's writes before whatever reads them next (copies, the present, the next pass's samples)
    if (R.floop) fb_loop_layouts(R.floop, 0);
    R.on = 0; vka_tex_feedback(NULL, NULL, 0);
    if (vka_nan_on()) vka_nan_pass(g_cb, R.cim, R.clv, R.cl0, R.nci);
#ifndef VKA_NO_ENC
    if (vka_pd_live) pd_pass_end();   // (EglantinePS5: DM_VK_PASS_DUMP)
    if (__builtin_expect(vka_fr_live >= 2, 0)) { int any = 0; for (uint32_t i = 0; i < R.nci; i++) any |= vka_fr_img(g_cb, R.cim[i], R.clv[i], R.cl0[i], 0); if (any) vka_barrier(g_cb); }   // (DM_VK_FRAME_REC=2)
#endif
}
static void rt_range(const vka_img *im, const view_t *v, int has_v, uint32_t *lv, uint32_t *l0, uint32_t *nl) {
    *lv = has_v && v->set_levels ? v->base_level : 0;
    *l0 = has_v && v->set_layers ? v->min_layer : 0;
    if (!vka_img_lv(im, lv)) { *lv = im->levels; *nl = 0; return; }   // a level the image leaves out (a sparse texture's unmapped levels)
    uint32_t all = vka_img_slices(im, *lv);
    *nl = has_v && v->set_layers && v->nlayers ? v->nlayers : all - (*l0 < all ? *l0 : 0);
    if (*l0 + *nl > all) *nl = *l0 < all ? all - *l0 : 0;
}
// Lichii: a pass over scaled targets and targets at their own size (beside a small target, or one made at its own size again) draws them all at their own size
static void rp_scale_targets(const p_set_rt *rt, int has_rt) {
    if (!has_rt) return;
    vka_img *ims[9]; int n = 0, scaled = 0;
    for (int i = 0; i < rt->n && i < 8; i++) if (rt->color[i]) { vka_img *im = vka_tex_get(rt->color[i], g_cb); if (im) { ims[n++] = im; scaled += im->scaled; } }
    if (rt->depth) { vka_img *im = vka_tex_get(rt->depth, g_cb); if (im) { ims[n++] = im; scaled += im->scaled; } }
    if (!scaled || scaled == n) return;
    if (PC.n) pc_flush();   // (their rectangles are in their images' sizes)
    for (int i = 0; i < n; i++) if (ims[i]->scaled) vka_tex_unscale(ims[i], g_cb, "a pass with targets at their own size");
}
// Lichii: an attachment's level size in its texture's own texels (lw, lh: the image's), into the smallest so far
static void own_min(const vka_img *im, uint32_t lv, uint32_t lw, uint32_t lh, uint32_t *ow, uint32_t *oh) {
    if (im->scaled) { lw = im->d.width >> lv ? im->d.width >> lv : 1; lh = im->d.height >> lv ? im->d.height >> lv : 1; }
    if (lw < *ow) *ow = lw; if (lh < *oh) *oh = lh;
}
// Lichii: marks im drawn in this frame (the presents the replay filled so far); returns whether a pass drew into it in one of the 3 frames before too
// (targets the game draws every frame, double or triple buffered)
static int drawn_again(vka_img *im) {
    uint64_t vka_present_filled(void); const uint64_t f = vka_present_filled() + 1;
    if (im->drawn[0] != f) { im->drawn[1] = im->drawn[0]; im->drawn[0] = f; }
    return im->drawn[1] && im->drawn[1] + 3 >= f;
}
// EglantinePS5 (diagnosis, DM_VK_COND_LOG=<lines>, live, default 0 = none): that many draws a draw instance, each skipped because its pipeline is not made yet, or let
// through by a render condition that skipped it before (cond_once): what it draws with and into. A draw made once that is lost shows as "SKIPPED" with a condition's address
static void cond_log(const vka_dstate *d, vka_shader *const sh[VKA_NSTAGE], const p_set_rt *rt, int has_rt, int made) {
    static int n; const int most = VKA_ENV("DM_VK_COND_LOG", 0);
    if (n >= most) return;
    n++;
    const tex_t *c = has_rt ? rt->color[0] : NULL, *z = has_rt ? rt->depth : NULL;
    VLOG("condition log: frame %llu, a draw %s, condition %#llx: shaders vs %016llx fs %016llx, color serial %llu %ux%u format %#x, depth serial %llu", (unsigned long long)vka_job_frame(),
         made ? "made" : "SKIPPED (no pipeline yet)", (unsigned long long)d->cond_once, sh[0] ? (unsigned long long)sh[0]->key : 0ull, sh[1] ? (unsigned long long)sh[1]->key : 0ull,
         c ? (unsigned long long)c->serial : 0ull, c ? c->d.width : 0u, c ? c->d.height : 0u, c ? c->d.format : 0, z ? (unsigned long long)z->serial : 0ull);
}
// ---------- Variable-rate shading (Lichii) ----------
// NVN's shading-rate image (BindShadingRateImage) holds a palette index per 16x16-pixel tile, and a viewport's palette (ShadingRateImagePalette) the rates, as
// VK_NV_shading_rate_image's VkShadingRatePaletteEntryNV. A pass whose draws have an image bound gets a VK_KHR_fragment_shading_rate attachment made from them just
// before it begins (vulkan_nvn_direct_shading_rate.comp): per tile the rate of its index in viewport 0's palette (the replay draws with one viewport). The pipelines
// replace their own rate with the attachment's (vka_pso.c). One attachment per submission slot (slots may run at once on other queues), at most VRS_MAX texels a side
#include "video_core/host_shaders/vulkan_nvn_direct_shading_rate_comp_spv.h"
enum { VRS_TEXEL = 16, VRS_MAX = 1024 };
static struct { VkImage img; VkDeviceMemory mem; VkImageView view; } g_vrs_att[NSLOT];
static struct { VkDescriptorSetLayout dsl; VkPipelineLayout layout; VkPipeline pipe; int failed; } g_vrs;
typedef struct { const tex_t *tex; uint64_t serial; view_t view; uint8_t has_view, rate[16]; } vrs_key;
// A palette entry as a Vulkan rate ((log2 width) << 2 | log2 height): no invocations and several a pixel have none, they shade at full rate
static uint8_t vrs_rate(uint8_t e) {
    static const uint8_t rate[12] = {[6] = 4, [7] = 1, [8] = 5, [9] = 6, [10] = 9, [11] = 10};
    if (e != 5 && (e < 6 || e > 11)) VRED_ONCE("shading-rate palette entry %u (no invocations, or several a pixel) has no Vulkan rate: shaded at full rate", e);
    return e < 12 ? rate[e] : 0;
}
static int vrs_want(const vka_dstate *d, vrs_key *k) {
    memset(k, 0, sizeof *k);
    if (!d->vrs.tex || d->rast_discard) return 0;
    if (d->vrs.tex->magic != MAGIC('T', 'E', 'X', 0)) { VRED_ONCE("the bound shading-rate image's snapshot is no longer a texture (its command memory was reused): drawn at full rate"); return 0; }
    if (!V.vrs) { VRED_ONCE("a shading-rate image is bound and the device has no VK_KHR_fragment_shading_rate attachment of 16x16-pixel texels: drawn at full rate"); return 0; }
    k->tex = d->vrs.tex; k->serial = d->vrs.tex->serial; k->has_view = d->vrs.has_view; if (k->has_view) k->view = d->vrs.view;
    for (int i = 0; i < 16; i++) k->rate[i] = vrs_rate(d->vrs_pal[0][i]);
    return 1;
}
static int vrs_same(const vrs_key *k, int on) {
    return (R.vrs != 0) == on && (!on || (R.vrs_serial == k->serial && R.vrs_has_view == k->has_view && (!k->has_view || view_same(&R.vrs_view, &k->view)) && !memcmp(R.vrs_rate, k->rate, 16)));
}
static int vrs_pipeline(void) {
    if (g_vrs.pipe || g_vrs.failed) return g_vrs.pipe != VK_NULL_HANDLE;
    g_vrs.failed = 1;
    const VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = V.push_desc ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0, .bindingCount = 2, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof VULKAN_NVN_DIRECT_SHADING_RATE_COMP_SPV, .pCode = VULKAN_NVN_DIRECT_SHADING_RATE_COMP_SPV};
    VkShaderModule m = VK_NULL_HANDLE; VkResult r = vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &g_vrs.dsl);
    VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &g_vrs.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (!r) r = vk.vkCreatePipelineLayout(V.dev, &pi, NULL, &g_vrs.layout);
    if (!r) r = vk.vkCreateShaderModule(V.dev, &mi, NULL, &m);
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"}, .layout = g_vrs.layout};
    if (!r) { const vka_ostep os = vka_o_begin(VKA_A_HELPER); r = vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &g_vrs.pipe); vka_o_end(VKA_A_HELPER, os); }   // (EglantinePS5: "other" by part)
    if (m) vk.vkDestroyShaderModule(V.dev, m, NULL);
    if (r) { VRED("shading-rate attachment pipeline: %d; shading-rate images are drawn at full rate", r); g_vrs.pipe = VK_NULL_HANDLE; return 0; }
    g_vrs.failed = 0; return 1;
}
static VkImageView vrs_attachment(void) {
    typeof(g_vrs_att[0]) *a = &g_vrs_att[g_slot];
    if (a->view) return a->view;
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8_UINT, .extent = {VRS_MAX, VRS_MAX, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR};
    VkMemoryRequirements mr; uint32_t t;
    if (vk.vkCreateImage(V.dev, &ii, NULL, &a->img)) { VRED_ONCE("shading-rate attachment not made: drawn at full rate"); a->img = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
    vk.vkGetImageMemoryRequirements(V.dev, a->img, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = a->img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8_UINT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &a->mem) || vk.vkBindImageMemory(V.dev, a->img, a->mem, 0) || vk.vkCreateImageView(V.dev, &vi, NULL, &a->view)) {
        VRED_ONCE("shading-rate attachment memory not made: drawn at full rate"); a->view = VK_NULL_HANDLE; return VK_NULL_HANDLE; }   // (kept: not tried again for this slot)
    vka_mem_grew(mr.size);
    vka_img_barrier(g_cb, a->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    return a->view;
}
// The slot's attachment filled for a pass of this area (no pass open): VK_NULL_HANDLE = the pass draws at full rate
static VkImageView vrs_fill(const vrs_key *k, VkExtent2D area) {
    const uint32_t tw = (area.width + VRS_TEXEL - 1) / VRS_TEXEL, th = (area.height + VRS_TEXEL - 1) / VRS_TEXEL;
    if (tw > VRS_MAX || th > VRS_MAX) { VRED_ONCE("a pass of %ux%u with a shading-rate image: larger than the attachment's %d texels a side, drawn at full rate", area.width, area.height, VRS_MAX); return VK_NULL_HANDLE; }
    vka_img *im = vka_tex_get(k->tex, g_cb); if (!im) return VK_NULL_HANDLE;
    if (im->f.kind != 1 || !(im->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) { VRED_ONCE("shading-rate image (format %#x) is not a sampled unsigned integer texture: drawn at full rate", im->d.format); return VK_NULL_HANDLE; }
    uint32_t lv = k->has_view && k->view.set_levels ? k->view.base_level : 0, l0 = k->has_view && k->view.set_layers ? k->view.min_layer : 0;
    if (!vka_img_lv(im, &lv) || l0 >= im->layers) return VK_NULL_HANDLE;
    VkImageView src = vka_view(im, im->f.view, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, lv, 1, l0, 1, NULL), att = vrs_attachment();
    if (!src || !att || !vrs_pipeline()) return VK_NULL_HANDLE;
    VkDescriptorImageInfo ii[2] = {{vka_samp_default(), src, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, att, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[0]},
                                 {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &ii[1]}};
    vk.vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_vrs.pipe);
    if (V.push_desc) vk.vkCmdPushDescriptorSetKHR(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_vrs.layout, 0, 2, w);
    else { VkDescriptorSet s = set_alloc(g_vrs.dsl); if (!s) return VK_NULL_HANDLE;
           w[0].dstSet = w[1].dstSet = s; vk.vkUpdateDescriptorSets(V.dev, 2, w, 0, NULL); vk.vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_vrs.layout, 0, 1, &s, 0, NULL); }
    // An index texel covers 16x16 of the texture's own pixels: with the render scale, the pass's texels are scaled pixels, and the index image may or may not be scaled
    const float s = (float)vka_scale_up / (float)(1u << vka_scale_shift);
    struct { uint8_t rate[16]; uint32_t size[2]; float index_scale; int32_t level; } pc = {.size = {tw, th}, .index_scale = (im->scaled ? s : 1.0f) / (R.scaled ? s : 1.0f)};
    memcpy(pc.rate, k->rate, 16);
    vk.vkCmdPushConstants(g_cb, g_vrs.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vk.vkCmdDispatch(g_cb, (tw + 7) / 8, (th + 7) / 8, 1);
    vka_barrier(g_cb);
    vka_dyn_invalidate();   // (the compute pipeline's push constants and descriptors disturb the draws' ones)
    static _Atomic int noted;
    if (!atomic_exchange(&noted, 1)) VLOG("shading-rate attachment: first pass %ux%u, from texture serial %llu (%ux%u format %#x%s), viewport 0's rates %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                                          area.width, area.height, (unsigned long long)k->serial, im->w, im->h, im->d.format, im->scaled ? ", scaled" : "", k->rate[0], k->rate[1], k->rate[2], k->rate[3],
                                          k->rate[4], k->rate[5], k->rate[6], k->rate[7], k->rate[8], k->rate[9], k->rate[10], k->rate[11]);
    return att;
}
// EglantinePS5 (DM_VK_FB_LOOP, live, default 1; 0: as before): a draw that samples the very level it draws into (a feedback loop). NVN allows it as long as no pixel reads
// what another draw of the pass wrote, and a tennis game lights its scene so: 24 tiles that read their own pixel of the HDR target and write it, and a cloud pass
// after it. The replay keeps every image in GENERAL, where RADV keeps a colour target DCC compressed (GFX10 on): the texture unit then reads blocks whose metadata and data
// the colour unit is writing, and texels came out as garbage that bloom spread into coloured balls (none with RADV_DEBUG=nodcc). For such a pass alone the attachment goes
// to ATTACHMENT_FEEDBACK_LOOP_OPTIMAL (RADV expands its DCC and writes it uncompressed) and back to GENERAL at the pass's end, where later passes compress it again. The
// image itself is not made again, so nothing another recording thread holds changes. Found at the draw (fb_loop_find), before it is recorded: the pass is ended and begun
// again with the layout, so the first such draw is right too. Only the attached level and layers go through it. Depth is left alone (sampled with depth writes off).
// RADV wants no pipeline flag for a colour loop (it reads the depth-stencil one only), so pipelines stay as they are
static uint32_t g_floop_want;   // the attachments (R.cim's index) rp_begin is to open in that layout
static void fb_loop_layouts(uint32_t set, int in) {
    for (int i = 0; i < R.nci; i++) if (set >> i & 1) {
        const VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = in ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT, .newLayout = in ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT : VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = R.cim[i]->img,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, R.clv[i], 1, R.cl0[i], R.cnc[i]}};
        vk.vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    }
}
// Opens the pass over the bound targets: 0 = it cannot (no target can be an attachment), logged
static int rp_begin(const p_set_rt *rt, int has_rt, const vka_dstate *d) {
    vrs_key vk_; const int vrs = vrs_want(d, &vk_);
    if (R.on) { if ((!g_pass_keep || rt_same(rt, has_rt, &R.rt, R.has_rt)) && vrs_same(&vk_, vrs)) return 1; vka_rp_end(); }   // a new SET_RT of other targets ends the pass at its first draw (exec does not)
    if (PC.n && !rt_same(rt, has_rt, &PC.rt, 1)) pc_flush();                             // clears of other targets: done before
    if (vka_scale_on()) rp_scale_targets(rt, has_rt);
    VkRenderingAttachmentInfo ca[8], da = {0}, sa; uint32_t w = UINT32_MAX, h = UINT32_MAX, layers = UINT32_MAX, samples = 0, ow = UINT32_MAX, oh = UINT32_MAX;
    vka_img *fb_im[9]; uint32_t fb_lv[9]; int nfb = 0;   // the attachments' images and levels (vka_tex_feedback)
    memset(&R, 0, sizeof R); dirty_all();   // (EglantinePS5: the key's attachments, the render area: the memos were the last pass's)
    if (has_rt) R.rt = *rt; R.has_rt = has_rt;
    int n = has_rt ? (rt->n < 8 ? rt->n : 8) : 0;
    for (int i = 0; i < n; i++) {
        ca[i] = (VkRenderingAttachmentInfo){VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        R.cf[i] = VK_FORMAT_UNDEFINED;
        const tex_t *t = rt->color[i]; if (!t) continue;
        vka_img *im = vka_tex_get(t, g_cb); vka_fmt f;
        if (!im || !vka_fmt_of(rt->has_cview[i] && rt->cview[i].set_format ? rt->cview[i].format : t->d.format, &f)) continue;
        const int blk = vka_img_blk(im, &f) && VKA_ENV("DM_VK_BLOCK_RT", 1);   // (EglantinePS5: a BC texture through a view of its blocks, vka.h)
        if (!blk && (!(im->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || f.kind >= 3)) { VRED_ONCE("colour target %d (format %#x, view format %#x, %ux%u) cannot be a Vulkan colour attachment: not drawn into", i, t->d.format, rt->has_cview[i] && rt->cview[i].set_format ? rt->cview[i].format : 0, im->w, im->h); continue; }
        if (im->depth > 1 && !(im->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) continue;   // its slices are drawn into through 2D-array views (img_create)
        uint32_t lv, l0, nl; rt_range(im, &rt->cview[i], rt->has_cview[i], &lv, &l0, &nl);
        if (lv >= im->levels || !nl) continue;
        if (samples && im->samples != samples) { VRED_ONCE("colour targets of different sample counts"); continue; }
        vka_tex_own(im, g_cb);   // (a zero-shared image gets memory of its own before it is drawn into: no pass is open here)
        if (!blk) {   // (EglantinePS5, DM_VK_VIEW_REMAKE: not one this pass has a view of already: at the next submission's start)
            int had = 0; for (int k = 0; k < R.nci; k++) had |= R.cim[k] == im;
            vka_tex_refmt(im, &f, had ? VK_NULL_HANDLE : g_cb); }
        if (blk && nl > 1) { VRED_ONCE("colour target %d (format %#x by its blocks): %u layers in one pass, drawn into the first only", i, t->d.format, nl); nl = 1; }
        VkImageView v = blk ? vka_tex_block_att(im, &f, lv, l0, g_cb) : vka_view(im, f.view, nl > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, lv, 1, l0, nl, NULL);
        if (!v) continue;
        ca[i].imageView = v; R.cf[i] = f.view; R.ckind[i] = f.kind; samples = im->samples; fb_im[nfb] = im; fb_lv[nfb++] = lv;
        if (g_floop_want >> R.nci & 1 && blk) R.floopx |= 1u << R.nci;   // (a BC texture by its blocks: no compression to expand; not asked for again in this pass)
        else if (g_floop_want >> R.nci & 1) { R.floop |= 1u << R.nci; ca[i].imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT; }   // (DM_VK_FB_LOOP)
        R.cnc[R.nci] = im->depth > 1 ? 1 : nl;
        R.cim[R.nci] = im; R.clv[R.nci] = lv; R.cl0[R.nci++] = l0; R.scaled |= im->scaled;
        uint32_t lw = im->w >> lv ? im->w >> lv : 1, lh = im->h >> lv ? im->h >> lv : 1;
        if (blk) { lw = (lw + im->f.bw - 1) / im->f.bw; lh = (lh + im->f.bh - 1) / im->f.bh; }
        R.cnl[i] = nl; R.cext[i] = (VkExtent2D){lw, lh};
        if (lw < w) w = lw; if (lh < h) h = lh; if (nl < layers) layers = nl;
        own_min(im, lv, lw, lh, &ow, &oh);
        vka_img_written(im);
    }
    R.ncolor = (uint32_t)n;
    VkRenderingAttachmentInfo *dp = NULL, *sp = NULL;
    if (has_rt && rt->depth) {
        vka_img *im = vka_tex_get(rt->depth, g_cb);
        if (im && im->f.kind >= 3 && (im->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && (!samples || im->samples == samples)) {
            uint32_t lv, l0, nl; rt_range(im, &rt->dview, rt->has_dview, &lv, &l0, &nl);
            if (lv < im->levels && nl) vka_tex_own(im, g_cb);
            VkImageView v = lv < im->levels && nl ? vka_view(im, im->f.vk, nl > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, im->aspect, lv, 1, l0, nl, NULL) : VK_NULL_HANDLE;
            if (v) {
                da = (VkRenderingAttachmentInfo){VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
                if (im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { dp = &da; R.df = im->f.vk; }
                if (im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { sp = &da; R.sf = im->f.vk; }
                samples = im->samples; fb_im[nfb] = im; fb_lv[nfb++] = lv; R.scaled |= im->scaled;
                uint32_t lw = im->w >> lv ? im->w >> lv : 1, lh = im->h >> lv ? im->h >> lv : 1;
                R.dnl = nl; R.dext = (VkExtent2D){lw, lh};
                if (lw < w) w = lw; if (lh < h) h = lh; if (nl < layers) layers = nl;
                own_min(im, lv, lw, lh, &ow, &oh);
                vka_img_written(im);
            }
        } else if (im) VRED_ONCE("depth target (format %#x) cannot be a Vulkan depth attachment: drawn without depth", rt->depth->d.format);
    }
    R.again = nfb > 0;
    for (int i = 0; i < nfb; i++) { const int again = drawn_again(fb_im[i]); R.again &= again; }
    if (w == UINT32_MAX) {   // no attachment at all (rasterizer discard, or targets Vulkan cannot take): the viewport's size, for side effects
        if (!d->has_vp) { VRED_ONCE("a draw with no render target and no viewport: skipped"); return 0; }
        w = (uint32_t)fabsf(d->vp[0][2]); h = (uint32_t)fabsf(d->vp[0][3]); if (!w) w = 1; if (!h) h = 1; layers = 1;
    }
    R.area = (VkRect2D){{0, 0}, {w, h}}; R.layers = layers; R.samples = samples ? samples : 1;
    R.own = ow == UINT32_MAX ? R.area.extent : (VkExtent2D){ow, oh};
    // The pending clears of these targets (PC): loadOp CLEAR when one covers its attachment and the attachment is the render area, else vkCmdClearAttachments once the pass
    // begins when the rectangle is inside the render area and the attachment has the pass's layers, else outside before it begins
    int nlate = 0; vka_pclear *late[NPC];
    sa = da;
    for (int k = 0; k < PC.n; k++) {
        vka_pclear *c = &PC.c[k]; int ci = c->ci;
        int att = ci >= 0 ? ci < n && ca[ci].imageView && R.cnl[ci] == layers && R.cnl[ci] == c->nl
                          : R.dnl == layers && R.dnl == c->nl && (!(c->asp & VK_IMAGE_ASPECT_DEPTH_BIT) || dp) && (!(c->asp & VK_IMAGE_ASPECT_STENCIL_BIT) || sp);
        VkExtent2D e = ci >= 0 ? (ci < 8 ? R.cext[ci] : (VkExtent2D){0, 0}) : R.dext;
        int whole = att && !c->rc.offset.x && !c->rc.offset.y && c->rc.extent.width == w && c->rc.extent.height == h && e.width == w && e.height == h;
        int inarea = att && (uint32_t)c->rc.offset.x + c->rc.extent.width <= w && (uint32_t)c->rc.offset.y + c->rc.extent.height <= h;
        if (whole && !nlate) {   // (after a late one it would come first: late too)
            if (ci >= 0) { ca[ci].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca[ci].clearValue = c->in; }
            else { if (c->asp & VK_IMAGE_ASPECT_DEPTH_BIT) { da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; da.clearValue.depthStencil.depth = c->in.depthStencil.depth; }
                   if (c->asp & VK_IMAGE_ASPECT_STENCIL_BIT) { sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; sa.clearValue.depthStencil.stencil = c->in.depthStencil.stencil; } }
        } else if (inarea) late[nlate++] = c;
        else vka_clear_outside_cb(g_cb, c);
    }
    if (sp) sp = &sa;
    #undef INAREA
    #undef WHOLE
    VkRenderingFragmentShadingRateAttachmentInfoKHR fsr = {VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR, .imageView = vrs ? vrs_fill(&vk_, R.area.extent) : VK_NULL_HANDLE,
                                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .shadingRateAttachmentTexelSize = {VRS_TEXEL, VRS_TEXEL}};
    // (-1: it wanted an attachment and none could be made: the draws after it with the same image do not open the pass again)
    if (vrs) { R.vrs = fsr.imageView ? 1 : -1; R.vrs_serial = vk_.serial; R.vrs_view = vk_.view; R.vrs_has_view = vk_.has_view; memcpy(R.vrs_rate, vk_.rate, 16); }
    vka_tex_feedback(fb_im, fb_lv, nfb);
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .pNext = fsr.imageView ? &fsr : NULL, .renderArea = R.area, .layerCount = layers, .colorAttachmentCount = (uint32_t)n, .pColorAttachments = ca,
                          .pDepthAttachment = dp, .pStencilAttachment = sp};
    if (vka_gp_active) {   // DM_VK_GPUPROF: what the pass is, for the step it ends
        char b[96]; size_t bn = (size_t)snprintf(b, sizeof b, "%ux%ux%u", w, h, layers);
        for (int i = 0; i < n && bn < sizeof b; i++) if (ca[i].imageView) bn += (size_t)snprintf(b + bn, sizeof b - bn, " c%d:%d%s", i, R.cf[i], ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? "C" : "");
        if (dp || sp) snprintf(b + bn, bn < sizeof b ? sizeof b - bn : 0, " d:%d%s", R.df ? R.df : R.sf, (dp ? dp : sp)->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? "C" : "");
        vka_gp_pass(b);
    }
    rts_note(w, h, d, dp || sp);
#ifndef VKA_NO_ENC
    if ((g_gpi = vka_gg_mark(g_cb, vka_gg_group(w)))) {   // (EglantinePS5, DM_VK_GPU_GROUPS; a pass >= 3000 wide: its record, DM_VK_GG_JUMP_N)
        vka_pinfo *P = g_gpi; P->w = w; P->h = h; P->layers = layers; P->late = (uint32_t)nlate;
        for (int i = 0, ci = 0; i < n; i++) if (ca[i].imageView && ci < (int)R.nci) { gpi_at(P, R.cim[ci], R.clv[ci], R.cl0[ci], R.cnl[i], ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR, 0); ci++; }
        if ((dp || sp) && nfb > 0) gpi_at(P, fb_im[nfb - 1], fb_lv[nfb - 1], 0, R.dnl, (dp ? dp : sp)->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR, VKA_PA_DS);
    }
#endif
#ifndef VKA_NO_ENC
    if (vka_pd_on()) for (int i = 0, ci = 0; i < n; i++) if (rt->color[i]) vka_pd_target(rt->color[i], ca[i].imageView ? R.cim[ci++] : NULL);   // (DM_VK_PASS_DUMP_RT)
    if (vka_pd_live) pd_pass_begin(rt, n, ca, dp, sp);   // (EglantinePS5: DM_VK_PASS_DUMP)
#endif
    if (R.floop) fb_loop_layouts(R.floop, 1);
    vk.vkCmdBeginRendering(g_cb, &ri);
    R.on = 1; vka_n_rp++; if (g_dyn_filter == 2) vka_dyn_invalidate();   // DM_VK_DYN_FILTER=2: the dynamic state set again at each pass (bisect)
    for (int k = 0; k < nlate; k++) { VkClearAttachment c = {late[k]->asp, late[k]->ci >= 0 ? (uint32_t)late[k]->ci : 0, late[k]->in}; VkClearRect cr = {late[k]->rc, 0, layers}; vk.vkCmdClearAttachments(g_cb, 1, &c, 1, &cr); }
    PC.n = 0;
    return 1;
}
int vka_pass_keep(void) { return g_pass_keep; }
// A game barrier (nvnCommandBufferBarrier) with a draw pass open. NVN orders the work before it against the work after it (ORDER_PRIMITIVES / ORDER_FRAGMENTS, the cache
// invalidations); the replay used to end the pass there and record a full barrier, so every barrier between draws into the same targets cost a pass end, a store and a
// load of every attachment on a tiler (the next draw reopens it with LOAD). Inside a pass Vulkan already keeps the attachment writes of draws in rasterization order, so
// what a barrier between two draws of one pass can order is: memory the earlier draws wrote with shader stores (the pass then ends at once, as nvn_mtl.m's OP_BARRIER
// does for a pass with shader writes), and an attachment of the pass that a later draw samples (a feedback read: the pass ends before that draw, bar_hazard). Everything
// else the draws read was written before the pass began, behind the barrier that ended what wrote it. DM_VK_BAR_KEEP=1 takes such barriers inside the pass (live;
// default 0 until phone-checked); the counts are in the replay statistics line either way
int vka_rp_game_barrier(uint32_t bits) {
    (void)bits;
    if (!R.on) return 0;
    g_bar_in++;
    if (R.swrite || !VKA_ENV("DM_VK_BAR_KEEP", 0)) return 0;
    R.bar_pending = 1; g_bar_kept++;
    return 1;
}
void vka_rp_bar_stats(char *b, size_t n, double frames) {
    static uint64_t i0, k0, l0;
    if (frames <= 0 || g_bar_in == i0) { if (n) b[0] = 0; i0 = g_bar_in; k0 = g_bar_kept; l0 = g_bar_late; return; }
    snprintf(b, n, "game barriers inside a draw pass per frame: %.1f, %.1f taken inside it (DM_VK_BAR_KEEP), %.1f of those ended it later at a draw sampling its targets or writing memory",
             (g_bar_in - i0) / frames, (g_bar_kept - k0) / frames, (g_bar_late - l0) / frames);
    i0 = g_bar_in; k0 = g_bar_kept; l0 = g_bar_late;
}
int vka_rp_is_open(void) { return R.on; }
int vka_rp_open_for(const p_set_rt *rt, int has_rt) { return R.on && rt_same(rt, has_rt, &R.rt, R.has_rt); }
// The draw about to come may start a new part of the submission: no pass is open over its targets and no clear waits for them (an open pass over other targets ends at it anyway)
int vka_rp_split_ok(const p_set_rt *rt, int has_rt) { return R.on ? !rt_same(rt, has_rt, &R.rt, R.has_rt) : PC.n ? has_rt && !rt_same(rt, has_rt, &PC.rt, 1) : 1; }
void vka_draw_cb_switch(VkCommandBuffer cb) { g_cb = cb; vka_dyn_invalidate(); }   // the submission goes on in another command buffer (vka_exec.c chunk): its bound state is gone
// Before a clear of these targets records anything (vka_tex_get may record a first upload): a pass over other targets ends, pending clears of other targets are done
void vka_rp_prep_clear(const p_set_rt *rt, int has_rt) {
    if (R.on) { if (!rt_same(rt, has_rt, &R.rt, R.has_rt)) vka_rp_end(); }
    else if (PC.n && !rt_same(rt, has_rt, &PC.rt, 1)) pc_flush();
}
// A clear of one of the bound targets (colour index ci, or depth / stencil when ci < 0) inside the render pass: an open pass over the same targets takes it as
// vkCmdClearAttachments (rasterization-ordered with its draws), a closed one opens over them with it (loadOp CLEAR). 0 = not here: the caller ends the pass and clears outside.
// rc is in the attachment's level (the scissored part), nl the layers the clear names: they must be the attachment's own, within the render area
int vka_rp_clear(const p_set_rt *rt, int has_rt, const vka_dstate *d, const vka_pclear *c) {
    (void)d;
    if (!g_cb || !has_rt || !draws_on()) return 0;
    if (R.on && !rt_same(rt, has_rt, &R.rt, R.has_rt)) return 0;
    if (!R.on) {
        if (PC.n && (!rt_same(rt, has_rt, &PC.rt, 1) || PC.n == NPC)) pc_flush();
        if (!PC.n) PC.rt = *rt;
        PC.c[PC.n++] = *c;
        return 1;
    }
    int ci = c->ci; uint32_t nl = c->nl; VkRect2D rc = c->rc;
    if (ci >= 0 ? ci >= 8 || !R.cf[ci] || R.cnl[ci] != nl || nl != R.layers : ((c->asp & VK_IMAGE_ASPECT_DEPTH_BIT) && !R.df) || ((c->asp & VK_IMAGE_ASPECT_STENCIL_BIT) && !R.sf) || R.dnl != nl || nl != R.layers) return 0;
    if ((uint32_t)rc.offset.x + rc.extent.width > R.area.extent.width || (uint32_t)rc.offset.y + rc.extent.height > R.area.extent.height) return 0;
    VkClearAttachment ca = {c->asp, ci >= 0 ? (uint32_t)ci : 0, c->in}; VkClearRect cr = {rc, 0, nl};
    vk.vkCmdClearAttachments(g_cb, 1, &ca, 1, &cr);
    return 1;
}

// ---------- Formats and fixed-function mappings ----------
// NVN vertex formats 0x01-0x30: four rows (1-4 components) of {UNORM8, SNORM8, UINT8, SINT8, FLOAT16, UNORM16, SNORM16, UINT16, SINT16, FLOAT32, UINT32, SINT32}
#define VF(n, s) VK_FORMAT_##n##_##s
static const VkFormat VROW[4][12] = {
    {VF(R8, UNORM), VF(R8, SNORM), VF(R8, UINT), VF(R8, SINT), VF(R16, SFLOAT), VF(R16, UNORM), VF(R16, SNORM), VF(R16, UINT), VF(R16, SINT), VF(R32, SFLOAT), VF(R32, UINT), VF(R32, SINT)},
    {VF(R8G8, UNORM), VF(R8G8, SNORM), VF(R8G8, UINT), VF(R8G8, SINT), VF(R16G16, SFLOAT), VF(R16G16, UNORM), VF(R16G16, SNORM), VF(R16G16, UINT), VF(R16G16, SINT), VF(R32G32, SFLOAT), VF(R32G32, UINT), VF(R32G32, SINT)},
    {VF(R8G8B8, UNORM), VF(R8G8B8, SNORM), VF(R8G8B8, UINT), VF(R8G8B8, SINT), VF(R16G16B16, SFLOAT), VF(R16G16B16, UNORM), VF(R16G16B16, SNORM), VF(R16G16B16, UINT), VF(R16G16B16, SINT), VF(R32G32B32, SFLOAT), VF(R32G32B32, UINT), VF(R32G32B32, SINT)},
    {VF(R8G8B8A8, UNORM), VF(R8G8B8A8, SNORM), VF(R8G8B8A8, UINT), VF(R8G8B8A8, SINT), VF(R16G16B16A16, SFLOAT), VF(R16G16B16A16, UNORM), VF(R16G16B16A16, SNORM), VF(R16G16B16A16, UINT), VF(R16G16B16A16, SINT), VF(R32G32B32A32, SFLOAT), VF(R32G32B32A32, UINT), VF(R32G32B32A32, SINT)},
};
static const VkFormat VSCALED[4][2][2] = {   // [components][8 / 16 bits][unsigned / signed]
    {{VF(R8, USCALED), VF(R8, SSCALED)}, {VF(R16, USCALED), VF(R16, SSCALED)}}, {{VF(R8G8, USCALED), VF(R8G8, SSCALED)}, {VF(R16G16, USCALED), VF(R16G16, SSCALED)}},
    {{VF(R8G8B8, USCALED), VF(R8G8B8, SSCALED)}, {VF(R16G16B16, USCALED), VF(R16G16B16, SSCALED)}}, {{VF(R8G8B8A8, USCALED), VF(R8G8B8A8, SSCALED)}, {VF(R16G16B16A16, USCALED), VF(R16G16B16A16, SSCALED)}}};
#undef VF
// The Vulkan format for NVN vertex format f whose shader input has class want (DMSH_VK_TYPE_*): the format's own when its class matches, else the same layout in that class
// (Vulkan wants the classes equal). An integer format into a float input keeps its own format and *retype says the input's class must change (DMSH_VK_TYPE_SINT / UINT):
// Maxwell's fetch puts the integer's bits in the register the shader bit-casts, so the vertex module is rewritten to declare that input as an integer vector (vka_spvpatch.c).
// VK_FORMAT_UNDEFINED = not mapped
static VkFormat vin_format(int f, int want, int *changed, int *retype) {
    *changed = 0; *retype = 0;
    int n = 0, col = -1;   // row (components) and column of VROW, or a scaled / packed format
    if (f >= 0x01 && f <= 0x30) { n = (f - 1) / 12 + 1; col = (f - 1) % 12; }
    else if (f >= 0x51 && f <= 0x68) {   // integers read as floats (nvn_mtl.m vconv_i2f): USCALED / SSCALED, none for 32 bits
        int i = (f - 0x51) >> 1, sg = (f - 0x51) & 1, bits = 8 << (i % 3); n = i / 3 + 1;
        if (bits < 32 && want == DMSH_VK_TYPE_FLOAT) return VSCALED[n - 1][bits == 16][sg];
        col = bits == 8 ? 2 + sg : bits == 16 ? 7 + sg : 10 + sg; *changed = want == DMSH_VK_TYPE_FLOAT;
        if (want == DMSH_VK_TYPE_FLOAT) return VROW[n - 1][col];
    } else {
        VkFormat p = f == 0x3D ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : f == 0x69 ? VK_FORMAT_A2B10G10R10_SNORM_PACK32 : f == 0x3F ? VK_FORMAT_B10G11R11_UFLOAT_PACK32 : f == 0x9A ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_UNDEFINED;
        if (p && want != DMSH_VK_TYPE_FLOAT) { *changed = 1; return want == DMSH_VK_TYPE_UINT ? VK_FORMAT_R32_UINT : VK_FORMAT_R32_SINT; }
        return p;
    }
    static const int8_t cls[12] = {0, 0, 2, 1, 0, 0, 0, 2, 1, 0, 2, 1};   // DMSH_VK_TYPE_* of each column
    if (cls[col] == want) return VROW[n - 1][col];
    if (want == DMSH_VK_TYPE_FLOAT && retype) { *retype = cls[col]; return VROW[n - 1][col]; }
    *changed = 1;
    int bits = col < 4 ? 8 : col < 9 ? 16 : 32, sg = col == 1 || col == 3 || col == 6 || col == 8 || col == 11;
    if (want == DMSH_VK_TYPE_FLOAT) return bits < 32 ? VSCALED[n - 1][bits == 16][sg] : VROW[n - 1][9];
    int base = bits == 8 ? 2 : bits == 16 ? 7 : 10;   // the integer of the same width, in the class asked
    return VROW[n - 1][base + (want == DMSH_VK_TYPE_SINT)];
}
static VkBlendFactor bfac(int f) {
    switch (f) {
    case NVN_BLEND_FUNC_ZERO: return VK_BLEND_FACTOR_ZERO; case NVN_BLEND_FUNC_ONE: return VK_BLEND_FACTOR_ONE;
    case NVN_BLEND_FUNC_SRC_COLOR: return VK_BLEND_FACTOR_SRC_COLOR; case NVN_BLEND_FUNC_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case NVN_BLEND_FUNC_SRC_ALPHA: return VK_BLEND_FACTOR_SRC_ALPHA; case NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case NVN_BLEND_FUNC_DST_ALPHA: return VK_BLEND_FACTOR_DST_ALPHA; case NVN_BLEND_FUNC_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case NVN_BLEND_FUNC_DST_COLOR: return VK_BLEND_FACTOR_DST_COLOR; case NVN_BLEND_FUNC_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case NVN_BLEND_FUNC_SRC_ALPHA_SATURATE: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case NVN_BLEND_FUNC_SRC1_COLOR: return VK_BLEND_FACTOR_SRC1_COLOR; case NVN_BLEND_FUNC_ONE_MINUS_SRC1_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case NVN_BLEND_FUNC_SRC1_ALPHA: return VK_BLEND_FACTOR_SRC1_ALPHA; case NVN_BLEND_FUNC_ONE_MINUS_SRC1_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case NVN_BLEND_FUNC_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_COLOR; case NVN_BLEND_FUNC_ONE_MINUS_CONSTANT_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case NVN_BLEND_FUNC_CONSTANT_ALPHA: return VK_BLEND_FACTOR_CONSTANT_ALPHA; case NVN_BLEND_FUNC_ONE_MINUS_CONSTANT_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    }
    return VK_BLEND_FACTOR_ONE;
}
static VkBlendOp bop(int e) { return e >= 1 && e <= 5 ? (VkBlendOp)(e - 1) : VK_BLEND_OP_ADD; }
static int is_src1(int f) { return f >= NVN_BLEND_FUNC_SRC1_COLOR && f <= NVN_BLEND_FUNC_ONE_MINUS_SRC1_ALPHA; }
static int zero_src1(int f) { return f == NVN_BLEND_FUNC_SRC1_COLOR || f == NVN_BLEND_FUNC_SRC1_ALPHA ? NVN_BLEND_FUNC_ZERO : f == NVN_BLEND_FUNC_ONE_MINUS_SRC1_COLOR || f == NVN_BLEND_FUNC_ONE_MINUS_SRC1_ALPHA ? NVN_BLEND_FUNC_ONE : f; }
// An advanced blend mode as fixed-function factors where one exists (nvn_mtl.m adv_blend: the Porter-Duff modes with uncorrelated overlap)
static blend_st adv_blend(blend_st b) {
    if (!b.adv) return b;
    enum { Z = NVN_BLEND_FUNC_ZERO, O = NVN_BLEND_FUNC_ONE, SA = NVN_BLEND_FUNC_SRC_ALPHA, ISA = NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA, DA = NVN_BLEND_FUNC_DST_ALPHA, IDA = NVN_BLEND_FUNC_ONE_MINUS_DST_ALPHA };
    static const uint8_t pd[][4] = {
        [NVN_BLEND_ADVANCED_MODE_ZERO] = {Z, Z, Z, Z},        [NVN_BLEND_ADVANCED_MODE_SRC] = {O, Z, O, Z},           [NVN_BLEND_ADVANCED_MODE_DST] = {Z, O, Z, O},
        [NVN_BLEND_ADVANCED_MODE_SRC_OVER] = {O, ISA, O, ISA}, [NVN_BLEND_ADVANCED_MODE_DST_OVER] = {IDA, O, IDA, O},
        [NVN_BLEND_ADVANCED_MODE_SRC_IN] = {DA, Z, DA, Z},     [NVN_BLEND_ADVANCED_MODE_DST_IN] = {Z, SA, Z, SA},
        [NVN_BLEND_ADVANCED_MODE_SRC_OUT] = {IDA, Z, IDA, Z},  [NVN_BLEND_ADVANCED_MODE_DST_OUT] = {Z, ISA, Z, ISA},
        [NVN_BLEND_ADVANCED_MODE_SRC_ATOP] = {DA, ISA, Z, O},  [NVN_BLEND_ADVANCED_MODE_DST_ATOP] = {IDA, SA, O, Z},
        [NVN_BLEND_ADVANCED_MODE_XOR] = {IDA, ISA, IDA, ISA},  [NVN_BLEND_ADVANCED_MODE_PLUS] = {O, O, O, O},
        [NVN_BLEND_ADVANCED_MODE_PLUS_CLAMPED] = {O, O, O, O}, [NVN_BLEND_ADVANCED_MODE_PLUS_CLAMPED_ALPHA] = {O, O, O, O},
    };
    const uint8_t *f = b.adv < sizeof pd / sizeof *pd && pd[b.adv][0] ? pd[b.adv] : NULL;
    if (!f || b.adv_ovl || (b.adv_npm && f[0] != O && f[0] != Z)) { VRED_ONCE("advanced blend mode %#x has no fixed-function equivalent: the state's blend functions are used", (unsigned)b.adv); return b; }
    b.src_rgb = b.adv_npm && f[0] == O ? SA : f[0]; b.dst_rgb = f[1]; b.src_a = f[2]; b.dst_a = f[3];
    b.eq_rgb = b.eq_a = NVN_BLEND_EQUATION_ADD;
    return b;
}
// NVN primitive → Vulkan topology; *expand: 1 quads, 2 line loop (indices made on the CPU), 0 none; -1 = not drawable
static VkPrimitiveTopology topology(int prim, int *expand) {
    *expand = 0;
    switch (prim) {
    case NVN_DRAW_PRIMITIVE_POINTS: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case NVN_DRAW_PRIMITIVE_LINES: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case NVN_DRAW_PRIMITIVE_LINE_LOOP: *expand = 2; return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case NVN_DRAW_PRIMITIVE_LINE_STRIP: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case NVN_DRAW_PRIMITIVE_TRIANGLES: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP: case NVN_DRAW_PRIMITIVE_QUAD_STRIP: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;   // a quad strip rasterizes as the triangle strip of its vertices
    case NVN_DRAW_PRIMITIVE_TRIANGLE_FAN: case NVN_DRAW_PRIMITIVE_POLYGON: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    case NVN_DRAW_PRIMITIVE_QUADS: *expand = 1; return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case NVN_DRAW_PRIMITIVE_LINES_ADJACENCY: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
    case NVN_DRAW_PRIMITIVE_LINE_STRIP_ADJACENCY: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY;
    case NVN_DRAW_PRIMITIVE_TRIANGLES_ADJACENCY: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
    case NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP_ADJACENCY: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
    case NVN_DRAW_PRIMITIVE_PATCHES: return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
    }
    *expand = -1; return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
}
static VkPrimitiveTopology topo_class(VkPrimitiveTopology t) {   // the pipeline's topology: one of each class, the draw sets its own dynamically
    switch (t) {
    case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return t;
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST: return t;
    default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

// ---------- Guest memory as descriptors ----------
static int cpu_read(uint64_t addr, void *out, size_t n) {   // guest bytes as the CPU sees them now
    // Lichii: addr may be the game's own (a GPU address the game wrote into its data): read at its host pointer
    if (vka_addr(addr, n, NULL, NULL, NULL)) { memcpy(out, (const void *)(uintptr_t)nvn_direct_host_of(addr), n); return 1; }
    return !plat_mem_read(addr, out, n);
}
#include "vka_look.h"
// (EglantinePS5, DM_VK_GW_UBO: with the inline updates and fills recorded before this draw that the GPU has not done yet, vka_tex.c vka_tex_gw_patch)
static int rd_cb(void *ctx, uint64_t addr, void *out, size_t n) {
    (void)ctx;
    if (!vka_tex_gw_data()) return cpu_read(addr, out, n);
    const uint64_t done = vka_done();
    if (!cpu_read(addr, out, n)) return 0;
    vka_tex_gw_patch(addr, out, n, done);
    return 1;
}
// EglantinePS5 (DM_VK_LC_DRAW, read once, default 1; 0: each lookup finds it): the segment lookups of a draw's or dispatch's descriptors, vertex and index buffers
// take this thread's lookup cache from g_lc (vka_mem.c vka_mem_lc), found once at vka_draw's and vka_dispatch's start (act_begin), instead of by pthread_self and the
// slots' search at each of ~10 lookups a draw. Only the functions those two call use it (ubo_desc, ssbo_desc, tbuf_view, vin_bind, the index buffer's lookup), on the
// thread that set it; cpu_read (also the state records' deferred binds, outside a draw) finds it itself. NULL: none (the lookup finds it, as before)
void *vka_mem_lc(void);
uint64_t vka_addr_run_lc(void *lc, uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off);
int vka_addr_lc(void *lc, uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off, VkDeviceAddress *bda);
static void *g_lc;
static int lc_draw_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_LC_DRAW", 1) != 0; return v; }
static inline uint64_t addr_run_d(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off) { return g_lc ? vka_addr_run_lc(g_lc, addr, len, buf, off) : vka_addr_run(addr, len, buf, off); }
static inline int addr_d(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off, VkDeviceAddress *bda) { return g_lc ? vka_addr_lc(g_lc, addr, len, buf, off, bda) : vka_addr(addr, len, buf, off, bda); }
// ---------- Ranges across two placed segments ----------
// EglantinePS5: a pool placed by parts (vka_mem.c: of 2 MiB granules on the PS5, pools of 16 MiB and more) holds a part placed earlier and one placed later as two
// segments, each a VkBuffer of its own, and a lookup answers for one. Index data across the join was not found and its draw skipped ("index buffer ... is not in
// placed guest RAM": up to 1360 draws in 30 s of a racing game race, a mesh of the course missing whenever it was in view); a vertex stream, a uniform block
// and a storage buffer were bound as far as their first segment went, without a word, and read past the buffer's end from there.
// DM_VK_SPAN_COPY (live, default 1; 0 = as before): index data, a vertex stream of at most DM_VK_SPAN_VB_MAX_KB (8192) and a uniform block across a join are bound
// as a copy of the CPU's bytes in scratch memory, made once a submission by an instance (what the GPU reads there in place, unless the GPU wrote them earlier in
// the frame: as the copies of unaligned uniform buffers). Storage and texel buffers across a join stay as they were. All of them counted (vka.h VKA_SPAN_*,
// DM_VK_SPAN_STATS)
int vka_addr_own(uint64_t addr, uint64_t len);
static int span_on(void) { return VKA_ENV("DM_VK_SPAN_COPY", 1) != 0; }
static void span_count(int what, uint64_t n) { atomic_fetch_add_explicit(&vka_span_n[what], n, memory_order_relaxed); }
// 1 = [addr, addr + len) lies in placed segments with memory of their own that follow each other without a hole (run: its part in the first one, 0 < run < len)
static int span_joined(uint64_t addr, uint64_t run, uint64_t len) {
    if (!run || run >= len || !vka_addr_own(addr, run)) return 0;
    for (int k = 0; run < len && k < 64; k++) {
        VkBuffer b; VkDeviceSize o; const uint64_t r = addr_run_d(addr + run, len - run, &b, &o);
        if (!r || !vka_addr_own(addr + run, r)) return 0;
        run += r;
    }
    return run >= len;
}
static struct { uint64_t addr, len; vka_span s; } g_spm[16]; static unsigned g_spm_n;   // this submission's copies (forgotten with the driver segments' memo: their spans go with its fence)
static int span_copy(uint64_t addr, uint64_t len, vka_span *s) {   // (a joined range: every byte in placed memory)
    for (unsigned i = 0; i < 16; i++) if (g_spm[i].len == len && g_spm[i].addr == addr) { *s = g_spm[i].s; return 1; }
    if (!vka_scratch(len, V.ub_align > 16 ? V.ub_align : 16, s)) return 0;
    memcpy(s->ptr, (const void *)(uintptr_t)nvn_direct_host_of(addr), len);
    span_count(VKA_SPAN_COPY_BYTES, len);
    g_spm[g_spm_n++ & 15] = (__typeof__(g_spm[0])){addr, len, *s};
    return 1;
}
// EglantinePS5 (vka.h VKA_NP_*, DM_VK_PLACE_DRAW): addr_run_d, and where no segment holds addr its pool is placed now and looked up again (len 0: not known)
static uint64_t addr_run_np(uint64_t addr, uint64_t len, uint64_t look, VkBuffer *buf, VkDeviceSize *off, int kind) {
    const uint64_t r = addr_run_d(addr, look, buf, off);
    return r || !addr || !vka_addr_place(addr, len, kind) ? r : addr_run_d(addr, look, buf, off);
}
// ... and where it could not be placed (no memory for the import): a copy of the CPU's bytes, when a live pool holds all of them
static int np_copy(uint64_t addr, uint64_t len, vka_span *s) {
    if (!len || len > (uint64_t)VKA_ENV("DM_VK_SPAN_VB_MAX_KB", 8192) << 10 || !VKA_ENV("DM_VK_PLACE_DRAW", 1)) return 0;
    for (unsigned i = 0; i < 16; i++) if (g_spm[i].len == len && g_spm[i].addr == addr) { *s = g_spm[i].s; return 1; }
    if (!vka_pool_has(addr, len) || !vka_scratch(len, V.ub_align > 16 ? V.ub_align : 16, s) || !cpu_read(addr, s->ptr, len)) return 0;
    span_count(VKA_SPAN_COPY_BYTES, len);
    g_spm[g_spm_n++ & 15] = (__typeof__(g_spm[0])){addr, len, *s};
    return 1;
}
// EglantinePS5: a buffer bound by run (addr_run_d) whose placed segment ends before the buffer does: the GPU reads the rest past that segment's view, which is other
// memory (vka_mem.c span_merge makes such segments one; what is left is counted here and logged, the first 8, and shows in vka_part_report's line). kind: 0 a vertex
// stream, 1 a storage buffer, 2 a uniform buffer
extern _Atomic uint64_t vka_span_clips[3];   // vka_mem.c
static void span_clip(int kind, uint64_t addr, uint64_t size, uint64_t run) {
    static const char *const what[3] = {"vertex stream", "storage buffer", "uniform buffer"};
    static _Atomic int said;
    atomic_fetch_add_explicit(&vka_span_clips[kind], 1, memory_order_relaxed);
    if (atomic_load_explicit(&said, memory_order_relaxed) < 8 && atomic_fetch_add(&said, 1) < 8)
        VRED("%s at %#llx+%#llx: only its first %#llx bytes lie in one placed segment: the GPU reads the rest past the segment's end", what[kind], (unsigned long long)addr, (unsigned long long)size, (unsigned long long)run);
}
// A uniform buffer: bound in place when Vulkan's offset alignment allows, else a copy of what the CPU sees now (a GPU write earlier in this submission is missed: logged)
static int ubo_desc(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *bi) {
    const int known = size && size <= V.ub_range;
    if (!size || size > V.ub_range) size = size ? V.ub_range : 65536 < V.ub_range ? 65536 : V.ub_range;
    VkBuffer b; VkDeviceSize o;
    uint64_t run = addr_run_np(addr, known ? size : 1, size, &b, &o, VKA_NP_UBO);
    const int cut = run && run < size && known, inplace = run && !((o | addr) & (V.ub_align - 1));   // (EglantinePS5) cut: a buffer of a known size across two segments
    if (cut) span_clip(2, addr, size, run);
    if (inplace && !cut) { *bi = (VkDescriptorBufferInfo){b, o, run}; return 1; }
    if (!run && addr) vka_addr_missing(addr, size, VKA_NP_UBO, 1);
    vka_span s; if (!vka_scratch(size, V.ub_align, &s)) return 0;
    if (!cpu_read(addr, s.ptr, size)) {
        if (cut && inplace) { *bi = (VkDescriptorBufferInfo){b, o, run}; return 1; }   // (its end is not the guest's to read: the run, as before)
        memset(s.ptr, 0, size); VRED_ONCE("uniform buffer at %#llx is not readable: it reads zeros", (unsigned long long)addr); }
    else if (cut) VRED_ONCE("uniform buffer at %#llx+%#llx lies across two placed segments: bound as a copy of the CPU's bytes", (unsigned long long)addr, (unsigned long long)size);
    else if (run) VRED_ONCE("uniform buffer at %#llx is not %llu-byte aligned: bound as a copy of the CPU's bytes", (unsigned long long)addr, (unsigned long long)V.ub_align);
    else VRED_ONCE("uniform buffer at %#llx is not in placed guest RAM: bound as a copy of the CPU's bytes", (unsigned long long)addr);
    *bi = (VkDescriptorBufferInfo){s.buf, s.off, size}; return 1;
}
void vka_join_note(uint64_t addr, uint64_t run);   // (EglantinePS5, vka_join.h)
static int ssbo_desc(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *bi) {
    VkBuffer b; VkDeviceSize o;
    uint64_t run = addr_run_np(addr, size, size ? size : V.sb_range, &b, &o, VKA_NP_SSBO);
    if (!run && addr) vka_addr_missing(addr, size, VKA_NP_SSBO, 0);
    if (!run) { VRED_ONCE("storage buffer at %#llx is not in placed guest RAM: it is not bound", (unsigned long long)addr); return 0; }
    if (!size) vka_join_note(addr, run);
    if (size && run < size) span_clip(1, addr, size, run);   // (EglantinePS5)
    if (size && run < size && span_joined(addr, run, size)) span_count(VKA_SPAN_SSBO_SHORT, 1);   // (EglantinePS5: across two segments: bound as far as the first goes)
    if (run > V.sb_range) run = V.sb_range;
    *bi = (VkDescriptorBufferInfo){b, o, run}; return 1;
}
// EglantinePS5 (DM_VK_SSBO_DL, live per submission, default 0): read-only guest buffers bound as a copy in device-local memory instead of in place. Guest memory is
// imported host memory of a host-cached type (memory type 5 on the PS5: host-visible, coherent, cached, not device-local), which the GPU reads coherently with the
// CPU's caches. A skinned vertex shader reads its bone matrices from such a storage buffer: 25 to 37 dword loads a vertex, every vertex (a racing game's karts and
// drivers: vertex shaders 02cd0a028c99bc3b / 29971d2dec4ae76b in the shadow cascades, 6e5f8365b7dc4862 in the main pass, ~5,300 indices a draw), and those draws cost
// 0.15-0.6 ms each where draws of plain vertices cost a tenth of that per vertex, and 2-3 ms each in a frame where the CPU side was busy (bench-gd2-1p frame 12301).
// Bits: 1 storage buffers the shader does not write (no DMSH_VK_BF_RW), 2 uniform buffers, 4 compute too (else graphics stages only). Only a buffer whose size is known and at
// most DM_VK_SSBO_DL_KB (default 64), placed in one segment with memory of its own (not a virtual pool's alias), and with no GPU write into it pending (vka_tex_gw_pending:
// one recorded in this submission or not yet done, or any raw global memory write log in flight): its bytes as the CPU sees them now are what the GPU would read, so the
// copy is the same bytes (a GPU write the replay does not keep in its write log would be missed: none is known). One copy per buffer (address and size) per submission,
// bound again while no GPU write kept since (vka_tex_gw_gen) lies over it; vka_scratch_dl's memory lives until the submission's fence. Everything else is bound in place
enum { RODL_N = 256 };
static struct { uint64_t addr, size, gen; vka_span s; int storage, valid; } g_rodl_m[RODL_N];
static int g_rodl; static uint64_t g_rodl_cap, g_rodl_st[6];   // st: copies, bytes copied, memo hits, pending GPU writes (in place), too big or size unknown (in place), no memory (in place)
static void rodl_reset(void) {
    for (int i = 0; i < RODL_N; i++) g_rodl_m[i].valid = 0;
    g_rodl = (int)VKA_ENV("DM_VK_SSBO_DL", 0); g_rodl_cap = (uint64_t)VKA_ENV("DM_VK_SSBO_DL_KB", 64) << 10;
    static uint64_t nsub; if (g_rodl && !(++nsub % 1800) && (g_rodl_st[0] | g_rodl_st[2] | g_rodl_st[3] | g_rodl_st[4] | g_rodl_st[5])) {
        VLOG("read-only buffers in device-local memory (DM_VK_SSBO_DL=%d, at most %llu KiB): %llu copies (%.1f MiB), %llu bound again from this submission's copy; bound in place: "
             "%llu with a GPU write pending, %llu too big or of unknown size, %llu with no device-local memory (since the last line)", g_rodl, (unsigned long long)(g_rodl_cap >> 10),
             (unsigned long long)g_rodl_st[0], g_rodl_st[1] / 1048576.0, (unsigned long long)g_rodl_st[2], (unsigned long long)g_rodl_st[3], (unsigned long long)g_rodl_st[4],
             (unsigned long long)g_rodl_st[5]);
        memset(g_rodl_st, 0, sizeof g_rodl_st);
    }
}
static int rodl_bind(int st, int storage, const vka_res *r, VkDescriptorBufferInfo *bi) {
    if (!(g_rodl & (storage ? 1 : 2)) || (st == 5 && !(g_rodl & 4)) || (storage && (r->flags & DMSH_VK_BF_RW))) return 0;
    const uint64_t addr = r->addr, size = r->size;
    if (!size || size > g_rodl_cap || (!storage && size > V.ub_range)) { g_rodl_st[4]++; return 0; }
    const uint64_t gen = vka_tex_gw_gen();
    const unsigned h = (unsigned)((addr * 0x9E3779B97F4A7C15ull ^ size * 0xC2B2AE3D27D4EB4Full) >> 56) & (RODL_N - 1);
    typeof(g_rodl_m[0]) *m = &g_rodl_m[h];
    const int same = m->valid && m->addr == addr && m->size == size && m->storage == storage;
    if (same && m->gen == gen) { g_rodl_st[2]++; *bi = (VkDescriptorBufferInfo){m->s.buf, m->s.off, size}; return 1; }
    if (!same && !vka_addr_own(addr, size)) { g_rodl_st[4]++; return 0; }
    if (vka_tex_gw_pending(addr, addr + size)) { g_rodl_st[3]++; if (same) m->valid = 0; return 0; }   // (a write kept since the copy, over it: in place from now on)
    if (same) { m->gen = gen; g_rodl_st[2]++; *bi = (VkDescriptorBufferInfo){m->s.buf, m->s.off, size}; return 1; }   // (writes kept since, none over it: the copy holds)
    vka_span sp; if (!vka_scratch_dl((size + 15) & ~(uint64_t)15, storage ? V.sb_align : V.ub_align, &sp)) { g_rodl_st[5]++; return 0; }
    if (!cpu_read(addr, sp.ptr, size)) return 0;   // (the span stays unused until the fence)
    m->valid = 1; m->addr = addr; m->size = size; m->storage = storage; m->gen = gen; m->s = sp;
    g_rodl_st[0]++; g_rodl_st[1] += size;
    *bi = (VkDescriptorBufferInfo){sp.buf, sp.off, size}; return 1;
}
// Driver segments (c0, c2, the push bank) and raw global memory's table, kept from the last draw of this submission that filled them: a draw whose segment holds the same
// bytes binds the same scratch span (DM_VK_DRV_MEMO, live, default 1). Each draw used to fill a fresh 2.5 KB span per segment it reads (memset and fill into scratch, under
// the scratch lock: ~10 KB of writes a draw, ~80 MB a frame in a digging game's level), so no two draws' pushes were ever the same and the push dedupe (push_same) never matched them.
// Graphics stages only: an indirect dispatch's counts are copied into its c0 by the GPU (vka_dispatch). A span lives until the submission's fence (vka_scratch_retire at
// its commit), so the memo is forgotten at each submission's start (vka_draw_sub_begin)
typedef struct { VkBuffer buf; VkDeviceSize off; } c0_at;
// EglantinePS5: with the inputs it was filled from (gen: their generation, vka_dstate bgen / pgen; k: the rest, drv_seg), so a draw with the same ones binds it again
// without the fill and the compare
// (EglantinePS5, DM_VK_DRV_SWAP, read once, default 1; 0: one copy, the fill in a scratch array copied into it): two copies, b[cur] the segment bound last; a fill goes
// into the other, is compared with b[cur] and becomes b[cur] when it differs, instead of a 2.5 KB copy into b at each fill that differed (~70 % of the fills: the
// system memcpy at drv_seg was ~1.2 % of the replay thread in a 2P race-start profile, with the copy into the scratch span, which stays)
static struct { int valid; uint32_t k[3]; uint64_t gen; vka_span s; uint8_t b[DMSH_DRV_SIZE]; uint8_t b2[2][DMSH_DRV_SIZE]; int cur; } g_dm[VKA_NSTAGE][3];
static int drv_swap_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_DRV_SWAP", 1) != 0; return v; }
static struct { int valid; uint64_t gen; vka_span s; } g_gm;
static struct { int valid; uint32_t ref; vka_span s; } g_sm_ref;   // the support buffer with the alpha test's reference (stage_writes)
static int g_drv_memo = 1; static uint64_t g_dm_hit, g_dm_miss, g_dm_gen;
static void drv_memo_reset(void) { for (int st = 0; st < VKA_NSTAGE; st++) for (int b = 0; b < 3; b++) g_dm[st][b].valid = 0; g_gm.valid = 0; g_sm_ref.valid = 0; g_drv_memo = VKA_ENV("DM_VK_DRV_MEMO", 1);
                                  memset(g_spm, 0, sizeof g_spm); g_spm_n = 0;   // (EglantinePS5: the copies of ranges across two segments, DM_VK_SPAN_COPY)
                                  rodl_reset(); }   // (EglantinePS5: DM_VK_SSBO_DL's copies go with the submission's fence too)
static int drv_seg(const vka_dstate *d, int st, int bank, int pool, VkDescriptorBufferInfo *bi, c0_at *c0, const vka_shader *sh) {
    size_t sz = vka_drv_size(bank); vka_span s;
    if (bank == VKA_BANK_NVN2_CS_C0) {   // Lichii: a recompiled compute shader's c[0] in its own layout (nvn_recompile.c)
        if (!vka_scratch(DMSH_DRV_SIZE, V.ub_align, &s)) return 0;
        vka_rc_cs_c0(sh, &d->b, s.ptr);
        *bi = (VkDescriptorBufferInfo){s.buf, s.off, DMSH_DRV_SIZE};
        if (c0) { c0->buf = s.buf; c0->off = s.off; }
        return 1;
    }
    // One memo slot per segment kind: c0, c2 and the push bank. Any other driver bank (an all-zero c17-style read of DMSH_DRV_SIZE bytes) takes the fill below: sharing
    // the push bank's slot, an all-zero push block matched it and the 0x100-byte span was bound with a 0xA00-byte range (other draws' scratch, or past the buffer)
    int bi_ = bank == 0 ? 0 : bank == 2 ? 1 : bank == DMSH_PUSH_BANK ? 2 : -1;
    if (g_drv_memo && bi_ >= 0 && st != 5 && sz <= DMSH_DRV_SIZE) {
        typeof(g_dm[0][0]) *m = &g_dm[st][bi_];
        // EglantinePS5: everything the fill reads (vka_bind.c vka_drv_fill, a graphics stage): c0 the stage's storage buffers (their generation), the draw's base instance and
        // the pixel stage's samples; c2 the stage's textures, samplers and images (their generation), whether the shader reads the pools and then their bases; the push bank
        // the graphics push constants (their generation). All the same as the memo's: its span again, without the fill and the compare (DM_VK_DRV_MEMO=2: never)
        const uint64_t gen = bi_ == 2 ? d->pgen[0] : d->bgen[st][bi_];
        const uint32_t k0 = bi_ == 0 ? d->b.base_instance : bi_ == 1 ? (uint32_t)(pool != 0) : 0u, k1 = bi_ == 0 && st == 1 ? d->b.samples : bi_ == 1 && pool ? (uint32_t)d->b.tex_base : 0u,
                       k2 = bi_ == 1 && pool ? (uint32_t)d->b.samp_base : 0u;
        if (m->valid && gen && m->gen == gen && m->k[0] == k0 && m->k[1] == k1 && m->k[2] == k2 && g_drv_memo != 2) {
            g_dm_hit++; g_dm_gen++; *bi = (VkDescriptorBufferInfo){m->s.buf, m->s.off, sz}; return 1; }
        if (drv_swap_on()) {   // (EglantinePS5, DM_VK_DRV_SWAP: as below, the fill into the other copy)
            uint8_t *nb = m->b2[m->cur ^ 1];
            vka_drv_fill(&d->b, st, bank, pool, nb);
            if (m->valid && !memcmp(m->b2[m->cur], nb, sz)) { g_dm_hit++; m->gen = gen; m->k[0] = k0; m->k[1] = k1; m->k[2] = k2; *bi = (VkDescriptorBufferInfo){m->s.buf, m->s.off, sz}; return 1; }
            if (!vka_scratch(sz, V.ub_align, &s)) return 0;
            memcpy(s.ptr, nb, sz); m->cur ^= 1; m->s = s; m->valid = 1; m->gen = gen; m->k[0] = k0; m->k[1] = k1; m->k[2] = k2; g_dm_miss++;
            *bi = (VkDescriptorBufferInfo){s.buf, s.off, sz};
            return 1;
        }
        static uint8_t tmp[DMSH_DRV_SIZE];
        vka_drv_fill(&d->b, st, bank, pool, tmp);
        if (m->valid && !memcmp(m->b, tmp, sz)) { g_dm_hit++; m->gen = gen; m->k[0] = k0; m->k[1] = k1; m->k[2] = k2; *bi = (VkDescriptorBufferInfo){m->s.buf, m->s.off, sz}; return 1; }
        if (!vka_scratch(sz, V.ub_align, &s)) return 0;
        memcpy(s.ptr, tmp, sz); memcpy(m->b, tmp, sz); m->s = s; m->valid = 1; m->gen = gen; m->k[0] = k0; m->k[1] = k1; m->k[2] = k2; g_dm_miss++;
        *bi = (VkDescriptorBufferInfo){s.buf, s.off, sz};
        return 1;
    }
    if (!vka_scratch(sz, V.ub_align, &s)) return 0;
    vka_drv_fill(&d->b, st, bank, pool, s.ptr);
    *bi = (VkDescriptorBufferInfo){s.buf, s.off, sz};
    if (bank == 0 && c0) { c0->buf = s.buf; c0->off = s.off; }
    return 1;
}
// Raw global memory's table (dmsh_abi.h DMSH_GMEM_MAP_*): entry 0 empty, then the placed chunks by address with delta = device address - guest address, unused entries at ~0
// (kept while no segment comes or goes: vka_mem_gen, and DM_VK_DRV_MEMO)
uint64_t vka_mem_gen(void);
static int gmem_map(VkDescriptorBufferInfo *bi) {
    size_t n = (size_t)DMSH_GMEM_MAP_ENTRIES * DMSH_GMEM_MAP_ENTRY;
    uint64_t gen = vka_mem_gen();
    if (g_drv_memo && g_gm.valid && g_gm.gen == gen) { *bi = (VkDescriptorBufferInfo){g_gm.s.buf, g_gm.s.off, n}; return 1; }
    vka_span s; if (!vka_scratch(n, V.sb_align, &s)) return 0;
    memset(s.ptr, 0xff, n); memset(s.ptr, 0, DMSH_GMEM_MAP_ENTRY);
    static uint64_t lo[DMSH_GMEM_MAP_ENTRIES], hi[DMSH_GMEM_MAP_ENTRIES], bda[DMSH_GMEM_MAP_ENTRIES];
    int k = vka_mem_chunks(lo, hi, bda, DMSH_GMEM_MAP_ENTRIES - 1);
    if (vka_hang_note_near()) { const uint64_t nk = vka_mem_gen(), v[3] = {gen, nk, 0}; vka_hang_note_mem('M', 0, (uint64_t)k, gen != nk, v, sizeof v, cpu_read); }   // (EglantinePS5: a GPU hang's notes, vka.h)
    for (int i = 0; i < k && i + 1 < DMSH_GMEM_MAP_ENTRIES; i++) { uint64_t e[4] = {lo[i], hi[i], bda[i] - lo[i], 0}; memcpy(s.ptr + (size_t)(i + 1) * DMSH_GMEM_MAP_ENTRY, e, sizeof e); }
    g_gm.valid = 1; g_gm.gen = gen; g_gm.s = s;   // (a segment that came between the read of gen and the table: the next draw sees a new gen and builds it again)
    *bi = (VkDescriptorBufferInfo){s.buf, s.off, n}; return 1;
}
// A compute program's shared memory past the device's limit (DMSH_VK_KIND_SHARED_SPILL; Ryujinx StructuredIr/SharedSpillInfo.cs): one buffer for the process
// (DM_VK_SHARED_SPILL_MB, default 16 MiB, at least one slice), reused by every such dispatch: each dispatch ends with a barrier (vka_dispatch), so the next one finds it free.
// A dispatch binds slices for as many workgroups as it has, or as the buffer holds; workgroup w takes slice w mod the slices bound. A dispatch with more workgroups than
// that runs in parts (vkCmdDispatchBase, a barrier between them), each part's linear indices a contiguous run no longer than the slices, so no two workgroups that may run
// at once share a slice. An indirect dispatch's group count is known only on the GPU: it gets the whole buffer (open: correct while no two workgroups the buffer's slice
// count apart run at once, which in-order workgroup launch makes very likely but Vulkan does not promise)
static vka_span g_spill; static VkDeviceSize g_spill_cap, g_spill_range;
static uint32_t spill_bytes(const vka_shader *cs) {
    for (unsigned i = 0; i < cs->e->bind_count; i++) if (cs->b[i].kind == DMSH_VK_KIND_SHARED_SPILL) return cs->b[i].bytes;
    return 0;
}
static int spill_buf(uint32_t slice) {
    static int failed;
    if (!g_spill.buf && !failed) {   // made once, at the first such dispatch (one try: a failure is logged once and their dispatches are skipped)
        VkDeviceSize cap = (VkDeviceSize)VKA_ENV("DM_VK_SHARED_SPILL_MB", 16) << 20, lim = V.props.limits.maxStorageBufferRange;
        if (lim && cap > lim) cap = lim;
        if (cap < (VkDeviceSize)DMSH_VK_SHARED_MAX * 2) cap = (VkDeviceSize)DMSH_VK_SHARED_MAX * 2;   // at least one slice of any program the build moves (they declare under twice the limit)
        if ((lim && cap > lim) || !vka_static(cap, V.sb_align, &g_spill)) { failed = 1; g_spill.buf = VK_NULL_HANDLE; VRED("no shared memory spill buffer of %llu bytes", (unsigned long long)cap); return 0; }
        g_spill_cap = cap;
        VLOG("shared memory spill buffer: %llu KiB (%llu slices of the first program's %u bytes)", (unsigned long long)(cap >> 10), (unsigned long long)(cap / slice), slice);
    }
    return g_spill.buf && g_spill_cap >= slice;
}
static void spill_dispatch(uint32_t x, uint32_t y, uint32_t z, uint64_t ns) {
    int first = 1;
    #define PART(bx, by, bz, cx, cy, cz) do { if (!first) vka_barrier(g_cb); first = 0; vk.vkCmdDispatchBase(g_cb, bx, by, bz, cx, cy, cz); } while (0)
    #define MIN(a, b) ((a) < (b) ? (a) : (b))
    if ((uint64_t)x * y <= ns) { uint32_t c = (uint32_t)(ns / ((uint64_t)x * y)); for (uint32_t z0 = 0; z0 < z; z0 += c) PART(0, 0, z0, x, y, MIN(c, z - z0)); }
    else if (x <= ns) { uint32_t c = (uint32_t)(ns / x); for (uint32_t zz = 0; zz < z; zz++) for (uint32_t y0 = 0; y0 < y; y0 += c) PART(0, y0, zz, x, MIN(c, y - y0), 1); }
    else for (uint32_t zz = 0; zz < z; zz++) for (uint32_t yy = 0; yy < y; yy++) for (uint32_t x0 = 0; x0 < x; x0 += (uint32_t)ns) PART(x0, yy, zz, MIN((uint32_t)ns, x - x0), 1, 1);
    #undef PART
    #undef MIN
}
static int gmem_log(VkDescriptorBufferInfo *bi) {
    if (vka_tex_gml_take(bi)) return 1;   // read when the submission is done: the textures over the pages its stores wrote are uploaded again
    size_t n = ((size_t)1 + (1u << DMSH_GMEM_LOG_LOG2)) * 4;
    vka_span s; if (!vka_scratch(n, V.sb_align, &s)) return 0;
    memset(s.ptr, 0, n);
    *bi = (VkDescriptorBufferInfo){s.buf, s.off, n}; return 1;
}

// EglantinePS5 (diagnosis, DM_VK_UNBOUND_ONE=cube / 3d / 2d / all): texture bindings of those shapes left unbound (no texture, or none of the shape) read ones
// instead of zeros, through a placeholder's view swizzled to ONE: an A/B for what a shader multiplies by. 0 / unset: zeros, the default
static int vka_unbound_one(uint8_t dim) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("DM_VK_UNBOUND_ONE"); m = !e ? 0 : !strcmp(e, "cube") ? 1 : !strcmp(e, "3d") ? 2 : !strcmp(e, "2d") ? 4 : !strcmp(e, "all") ? 7 : 0;
                 if (m) VLOG("DM_VK_UNBOUND_ONE=%s: unbound texture bindings of that shape read ones (a diagnosis)", e); }
    const int d = dim & DMSH_VK_DIM_MASK;
    return (m & 1 && d == 3) || (m & 2 && d == 2) || (m & 4 && d == 1);
}
// Placeholders for unbound images when the device has no null descriptors: 1x1 images of the shapes a shader may declare, zero (float, sint and uint views)
static VkImageView placeholder_x(uint8_t dim, int storage, int one);
VkImageView placeholder(uint8_t dim, int storage) { return placeholder_x(dim, storage, 0); }
static VkImageView placeholder_x(uint8_t dim, int storage, int one) {   // (EglantinePS5: one, a sampled view swizzled to ONE: unbound_one)
    static vka_img *im2, *im3, *im1; static VkImageView cache[3][7][3], cache1[7][3];
    if (one && storage) return VK_NULL_HANDLE;
    int cls = dim & DMSH_VK_DIM_SINT ? 1 : dim & DMSH_VK_DIM_UINT ? 2 : 0, d = dim & DMSH_VK_DIM_MASK, a = (dim & DMSH_VK_DIM_ARRAY) != 0;
    if ((dim & DMSH_VK_DIM_MS) || d == 0) return VK_NULL_HANDLE;   // 1D shapes: the replay makes no 1D images (vka_tex.c img_create) and the translator declares none
    VkImageViewType vt = d == 0 ? (a ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D) : d == 2 ? VK_IMAGE_VIEW_TYPE_3D : d == 3 ? (a ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE) : a ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    if (one ? cache1[vt][cls] != VK_NULL_HANDLE : cache[storage][vt][cls] != VK_NULL_HANDLE) return one ? cache1[vt][cls] : cache[storage][vt][cls];
    vka_img **pim = d == 2 ? &im3 : d == 0 ? &im1 : &im2;
    if (!*pim) {   // a texture of our own, made through the same path as the game's (zeroed at first use)
        static tex_t t[3]; tex_t *tt = &t[d == 2 ? 1 : d == 0 ? 2 : 0]; memset(tt, 0, sizeof *tt);
        tt->d.target = d == 2 ? NVN_TEXTURE_TARGET_3D : d == 0 ? NVN_TEXTURE_TARGET_1D_ARRAY : NVN_TEXTURE_TARGET_CUBEMAP_ARRAY; tt->d.format = NVN_FORMAT_RGBA8;
        tt->d.width = 1; tt->d.height = 1; tt->d.depth = d == 2 ? 1 : 6; tt->d.levels = 1; tt->d.flags = NVN_TEXTURE_FLAGS_IMAGE;
        nvn_tex_layout(&tt->d, &tt->L); tt->serial = nvn_new_serial();
        *pim = vka_tex_get(tt, g_cb);
        if (!*pim) return VK_NULL_HANDLE;
    }
    static const VkFormat f[3] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_UINT};
    uint32_t na = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY ? 6 : vt == VK_IMAGE_VIEW_TYPE_2D_ARRAY || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? (*pim)->layers : 1;
    if (one) {
        static const VkComponentMapping ones = {VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
        return cache1[vt][cls] = vka_view(*pim, f[cls], vt, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, na, &ones);
    }
    return cache[storage][vt][cls] = vka_view(*pim, f[cls], vt, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, na, NULL);
}

// Where a draw's CPU time goes (DM_VK_PROF, logged with the replay statistics): the virtual counter at each phase boundary of vka_draw
static uint64_t g_pt_last, g_pt[9], g_ps[6], g_pi[4], g_fsc_t; static int g_pt_ph;   // g_fsc_t (EglantinePS5): the fragment set cache's misses' time   // g_pi (EglantinePS5): the images+pass+key stage's walk, images, pass, key
#if defined(__x86_64__)   // x86-64: a nanosecond counter stands in for the generic timer
#if defined(__PROSPERO__)
// EglantinePS5: the TSC (1.5963 GHz on the console): clock_gettime is a system call there (~1 us), as long as the phases it timed
static inline uint64_t cntvct(void) { return __builtin_ia32_rdtsc(); }
#else
static inline uint64_t cntvct(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
#endif
#else
static inline uint64_t cntvct(void) { uint64_t v; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v)); return v; }
#endif
// Lichii: texel buffers. A view of a buffer texture's storage where it lies in placed guest RAM, in its NVN format (vka_tex_id_buffer), as the console's texture header
// describes it to the shader. Views are made on the recording thread, once per submission for the same range and format, and destroyed once the GPU reached the
// fence of the submission that made them (vka_tbuf_retire at its commit). Orbitals' (Unreal Engine 5) particle and compute shaders read and write theirs this way
typedef struct { VkBuffer buf; VkDeviceSize off, range; VkFormat f; VkBufferView v; uint64_t fence; } tbv_ent;
static tbv_ent *g_tbv; static size_t g_ntbv, g_ctbv, g_tbv_open;   // [g_tbv_open, g_ntbv): the views of the submission being recorded
static pthread_mutex_t g_tbv_mu = PTHREAD_MUTEX_INITIALIZER;
static VkBufferView tbv_get(VkBuffer buf, VkDeviceSize off, VkDeviceSize range, VkFormat f) {
    pthread_mutex_lock(&g_tbv_mu);
    for (size_t i = g_tbv_open; i < g_ntbv; i++)
        if (g_tbv[i].buf == buf && g_tbv[i].off == off && g_tbv[i].range == range && g_tbv[i].f == f) { VkBufferView v = g_tbv[i].v; pthread_mutex_unlock(&g_tbv_mu); return v; }
    VkBufferView v = VK_NULL_HANDLE;
    VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = buf, .format = f, .offset = off, .range = range};
    if (g_ntbv == g_ctbv) { size_t c = g_ctbv ? 2 * g_ctbv : 64; tbv_ent *n = realloc(g_tbv, c * sizeof *n); if (n) { g_tbv = n; g_ctbv = c; } }
    if (g_ntbv < g_ctbv && vk.vkCreateBufferView(V.dev, &ci, NULL, &v) == VK_SUCCESS) g_tbv[g_ntbv++] = (tbv_ent){buf, off, range, f, v, 0};
    pthread_mutex_unlock(&g_tbv_mu);
    return v;
}
void vka_tbuf_retire(uint64_t fence) {
    pthread_mutex_lock(&g_tbv_mu);
    for (size_t i = g_tbv_open; i < g_ntbv; i++) g_tbv[i].fence = fence;
    uint64_t done = vka_done(); size_t m = 0;
    for (size_t i = 0; i < g_ntbv; i++) {
        if (g_tbv[i].fence <= done) vk.vkDestroyBufferView(V.dev, g_tbv[i].v, NULL);
        else g_tbv[m++] = g_tbv[i];
    }
    g_ntbv = g_tbv_open = m;
    pthread_mutex_unlock(&g_tbv_mu);
}
// Texture ID r->tid as the texel buffer binding r: VK_NULL_HANDLE (unbound, reported once) when it is not a buffer texture Vulkan can view where it lies
static VkBufferView tbuf_view(const vka_shader *sh, const vka_res *r) {
    int storage = r->desc == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
    uint64_t addr = 0, bytes = 0; uint32_t texel = 1; VkBuffer b; VkDeviceSize o;
    VkFormat f = vka_tex_id_buffer(r->tid, storage, &addr, &bytes, &texel);
    uint64_t run = f != VK_FORMAT_UNDEFINED && bytes ? addr_run_np(addr, bytes, bytes, &b, &o, VKA_NP_TEXEL) : 0;   // (bytes: whole texels)
    if (!run && addr && bytes && f != VK_FORMAT_UNDEFINED) vka_addr_missing(addr, bytes, VKA_NP_TEXEL, 0);
    // The view's offset: a whole texel where the device takes single-texel alignment (a three-component format's texel being one component), else its alignment in bytes,
    // as GPU emulation binds texel buffers. A game's buffer textures sit at any texel of its pools
    const uint32_t unit = texel % 3 ? texel : texel / 3, bytes_align = storage ? V.tb_salign : V.tb_ualign;
    const uint64_t align = (storage ? V.tb_ssingle : V.tb_usingle) && unit < bytes_align ? unit : bytes_align;
    const char *why = f == VK_FORMAT_UNDEFINED ? "not a buffer texture in a format the device views" : !run ? "its storage is not in placed guest RAM"
                    : run < bytes ? "its storage lies across two placed segments (one view holds one buffer)"
                    : o % align ? "its storage is not at an offset the device views" : NULL;
    if (why) {
        if (run && run < bytes) span_count(VKA_SPAN_TEXEL_NONE, 1);   // (EglantinePS5: DM_VK_SPAN_STATS)
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) { char d[320]; vka_tex_id_desc(r->tid, d, sizeof d);
            VRED("shader %016llx binding %u: texture ID %d as a texel buffer: %s, it reads as unbound (%s; offset %#llx, alignment %llu)", (unsigned long long)sh->key, r->binding, r->tid, why, d,
                 (unsigned long long)o, (unsigned long long)align); }
        return VK_NULL_HANDLE;
    }
    if (storage && (r->flags & DMSH_VK_BF_RW)) vka_tex_gw_opaque(addr, run);   // the shader may store into it
    return tbv_get(b, o, run, f);
}
// ---------- Set 0 from the walk ----------
typedef struct { VkWriteDescriptorSet w[512]; VkDescriptorBufferInfo bi[512]; VkDescriptorImageInfo ii[512]; VkBufferView bv[512]; uint32_t n; } writes_t;
static writes_t g_w;
// EglantinePS5: a write of the compact binding record (bind_run_c, DM_VK_ENC_COMPACT). kind: 0 none, 1 buffer (buffer, offset, range), 2 image (sampler, view, layout),
// 3 texel buffer view. While the encoder takes that record (g_cw_on, set by bind_sets), the draw's writes are made in this form in g_cw (g_w.n counting them), not as
// Vulkan's structs bind_sets then repacked; were the encoder to stop meanwhile, cw_unpack makes the structs from them
typedef struct { uint32_t type, binding, elem, kind; uint64_t a, b, c; } cwrite;
static cwrite g_cw[512]; static int g_cw_on;
// EglantinePS5 (DM_VK_DESC_TMPL, default 1, live; 0 = the writes' path): a draw whose layout has update templates (vka_pso.c dtmpl_get) is bound from their payloads,
// set 0's in g_tp[0] and the pixel shader set's in g_tp[1] (vka.h vka_dslot slots): bind_sets sets them up (tm_begin: null descriptors and the default sampler, tm_dflt),
// stage_writes puts each descriptor in its slot (tm_slot; g_tm set, g_tcur / g_tpay the template and payload being written; no compact write made), and the payloads
// are copied whole into the encoder's record (bind_run_t), where the encoder pushes or updates with the templates (bind_tail_t): no VkWriteDescriptorSet is made.
// Only while the encoder takes the compact record (g_cw_on) and with null descriptors. g_tm_draws / g_tm_fb: the draws bound so / by writes (statistics line).
// EglantinePS5: a DM_VK_PAR worker's instance (VKA_NO_ENC) too, which binds its draws itself: bind_tail_t called here, on the worker's thread, into its own command
// buffer (its push dedupe, pixel shader set cache and pools are this instance's statics). The templates are shared by every instance (vka_pso.c, under its lock; the
// driver's template objects need no external synchronization): only their default payload is made lazily, once, by whichever thread takes it first (tm_dflt)
_Static_assert(sizeof(VkDescriptorBufferInfo) == sizeof(vka_dslot) && sizeof(VkDescriptorImageInfo) == sizeof(vka_dslot) && offsetof(VkDescriptorImageInfo, imageLayout) == 16, "vka_dslot");
static vka_dslot g_tp[2][VKA_DTMPL_MAX];
static uint64_t g_tm_draws, g_tm_fb;
static int g_tm; static const vka_dtmpl *g_tcur; static vka_dslot *g_tpay; static vka_dslot g_tjunk;
// The slot of the payload being written (g_tpay, template g_tcur's) for binding b's element e of descriptor type `type`. A template's layout is made from the binding
// records the walk reads (every element of every binding of the set, vka_pso.c layout_slow, vka_bind.c vka_walk), so a write has its slot; one without (logged once)
// is dropped into g_tjunk and its slot keeps tm_dflt's null descriptor (by writes, a write to a binding the layout lacks is not valid either)
static inline vka_dslot *tm_slot(uint32_t b, uint32_t e, uint32_t type) {
    const vka_dtmpl *t = g_tcur;
    if (t && b < t->nb && e < t->map[b].count && t->map[b].type == type) return &g_tpay[t->map[b].base + e];
    VRED_ONCE("binding %u element %u (descriptor type %u) is not in its layout's update template: the write is dropped, its slot reads as null", b, e, type);
    return &g_tjunk;
}
#include "vka_hide.h"
static vka_res g_res[512];   // the NaN scan's own walk (DM_VK_NANSCAN_FS)
// EglantinePS5 (diagnosis, DM_VK_DRAW_TRACE=<key>[,<key>...], up to 8 shader keys in hex; DM_VK_DRAW_TRACE_N draws each, default 3): every binding a draw
// resolved for a stage of one of those shaders, logged: its descriptor type, the walk's answer (buffer: address, size and its first 16 words as floats; texture:
// the ID described, the sampler's filters, compare mode and function, reduction), so a shader that renders wrong shows what it read (a party game's
// black lit materials: which binding reads zeros)
int vka_cap_sreg(int id, samp_par *p, int *n);   // vka_tex.c
uint64_t vka_frame(void);
static int reads_cube(const vka_res *r, int n) { for (int i = 0; i < n; i++) if (r[i].desc == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && (r[i].dim & DMSH_VK_DIM_MASK) == 3) return 1; return 0; }
// (diagnosis, DM_VK_DRAW_TRACE_FULL=<frames>: the draw trace in full, one draw of each traced shader every so many frames, 10 times each. Its keys are DM_VK_DRAW_TRACE's and,
// up to 8, the first pixel shaders drawn that sample a cube texture, as lit materials do.) A shader's SPIR-V, once, in hex (64 words a line, with their offset), and the game's
// own code it was translated from (vka_rc_trace_guest, so its translation can be followed off the console); then each
// draw's bindings: where the handle or address came from; a uniform buffer whole, as the GPU will read it (rd_cb: with the inline updates not done yet), its rows of zeros
// left out; a storage buffer's bytes set and its first rows; a texture's storage and how its image got its content (vka_tex_id_content). Every line starts "full trace:"
static void trace_rows(const vka_res *r, const uint32_t *w, size_t nb, int most) {
    char ln[256]; int o = 0, k = 0, said = 0;
    for (size_t i = 0; i + 16 <= nb && said < most; i += 16) {
        const uint32_t *q = w + i / 4; if (!(q[0] | q[1] | q[2] | q[3])) continue;
        o += snprintf(ln + o, sizeof ln - (size_t)o, " +%05zx %08x %08x %08x %08x", i, q[0], q[1], q[2], q[3]); said++;
        if (++k == 4) { VLOG("full trace: b%u%s", r->binding, ln); o = k = 0; }
    }
    if (k) VLOG("full trace: b%u%s", r->binding, ln);
}
// n bytes at addr as rd_cb gives them, but read page by page through the page tables, so that memory the guest has not mapped (or a virtual pool's range, which may show
// nothing at its own addresses) reads as zeros instead of ending the process; *miss: the pages not mapped, added up
static void trace_read(uint64_t addr, void *out, size_t n, uint64_t *miss) {
    const uint64_t done = vka_done();
    *miss += dm_guest_read_mapped(out, (uintptr_t)nvn_direct_host_of(addr), n);
    if (vka_tex_gw_data()) vka_tex_gw_patch(addr, out, n, done);
}
static void draw_trace_full(int st, const vka_shader *sh, const prog_t *p, const vka_res *r, int n, int round) {
    const unsigned long long key = (unsigned long long)sh->key;
    if (!round) {
        char err[160] = ""; size_t nb = 0; const dmsh_vk_module *m = vka_shlib_module(sh->lib, sh->e, DMSH_VK_MOD_BASE);
        uint32_t *w = m ? vka_shlib_spirv(sh->lib, m, &nb, err, sizeof err) : NULL;
        VLOG("full trace: SPIR-V %016llx words %zu %s", key, nb / 4, w ? "" : err);
        for (size_t i = 0; w && i < nb / 4; i += 64) {
            char ln[64 * 9 + 1]; int o = 0;
            for (size_t j = i; j < i + 64 && j < nb / 4; j++) o += snprintf(ln + o, sizeof ln - (size_t)o, " %08x", w[j]);
            VLOG("full trace: spv %016llx %zu%s", key, i, ln);
        }
        free(w);
        vka_rc_trace_guest(p, sh->key);
    }
    VLOG("full trace: draw of %016llx (NVN stage %d), round %d, frame %llu, %d bindings", key, st, round, (unsigned long long)vka_frame(), n);
    static uint32_t buf[65536 / 4];
    for (int i = 0; i < n; i++) {
        const dmsh_vk_bind *b = NULL; for (unsigned k = 0; k < sh->e->bind_count; k++) if (sh->b[k].binding == r[i].binding && sh->b[k].set == DMSH_VK_SET_DRAW) b = &sh->b[k];
        char at[96] = ""; if (b) snprintf(at, sizeof at, "kind %u reg %d off %#x", b->kind, b->reg, b->off);
        if (r[i].what == VKA_R_BUF) {
            const int storage = r[i].desc == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            size_t sz = r[i].size && r[i].size < 262144 ? (size_t)r[i].size : r[i].size ? 262144 : 65536, set = 0, first = 0; uint64_t miss = 0; const int rd = r[i].addr && vka_addr(r[i].addr, 1, NULL, NULL, NULL);
            if (!storage && sz > sizeof buf) sz = sizeof buf;
            for (size_t o = 0; o < sz && rd; o += sizeof buf) {
                const size_t k = sz - o < sizeof buf ? sz - o : sizeof buf;
                trace_read(r[i].addr + o, buf, k, &miss);
                for (size_t j = 0; j < k; j++) if (((const uint8_t *)buf)[j] && !set++) first = o + j;
            }
            VLOG("full trace: b%u %s (%s) %#llx+%#llx%s: %zu of %zu bytes set, the first at %#zx, %llu pages not mapped; a GPU write into it pending %d", r[i].binding, storage ? "storage buffer" : "uniform buffer", at,
                 (unsigned long long)r[i].addr, (unsigned long long)r[i].size, rd ? "" : " (not readable)", set, rd ? sz : 0, first, (unsigned long long)miss, vka_tex_gw_pending(r[i].addr, r[i].addr + sz));
            if (!set) continue;
            // (a storage buffer: up to 64 KiB from the first byte set)
            const size_t from = storage ? first & ~(size_t)15 : 0, k = sz - from < sizeof buf ? sz - from : sizeof buf;
            if (from) VLOG("full trace: b%u rows from %#zx", r[i].binding, from);
            trace_read(r[i].addr + from, buf, k, &miss); trace_rows(&r[i], buf, k, storage ? 64 : 1024);
        } else if (r[i].what == VKA_R_TEX || r[i].what == VKA_R_IMG || r[i].what == VKA_R_TBUF) {
            char t[320] = "none", c[256] = ""; if (r[i].tid) { vka_tex_id_desc(r[i].tid, t, sizeof t); vka_tex_id_content(r[i].tid, c, sizeof c); }
            VLOG("full trace: b%u[%u] texture (%s) dim %#x ID %d sampler %d: %s; %s", r[i].binding, r[i].elem, at, r[i].dim, r[i].tid, r[i].sid, t, c);
            samp_par sp; int ns = 0;
            if (r[i].sid && vka_cap_sreg(r[i].sid, &sp, &ns))
                VLOG("full trace: b%u[%u] sampler %d: min %u mag %u, wrap %u %u %u, compare mode %u function %u, reduction %u, lod %g to %g bias %g", r[i].binding, r[i].elem, r[i].sid, sp.minf, sp.magf, sp.ws, sp.wt, sp.wr,
                     (unsigned)sp.cmp_mode, sp.cmp_func, sp.reduction, sp.lod_min, sp.lod_max, sp.lod_bias);
        } else if (!r[i].elem) VLOG("full trace: b%u (%s) kind of answer %d", r[i].binding, at, (int)r[i].what);
    }
    VLOG("full trace: end of %016llx round %d", key, round);
}
// EglantinePS5 (diagnosis, DM_VK_ONES_CYCLE=<seconds>, at 60 frames a second): every pixel shader that samples a cube texture (lit materials) has some of its textures read ones,
// by turns, each for so many seconds: 0 none, 1 its one-texel 2D textures (an engine's stand-ins), 2 its 3D slots, 3 its cube slots, 4 all of those, 5 every texture. What
// lights a black material names the input that is zero; black in every turn: its buffers, or its code. Each turn is logged with its frame and how many bindings it changed
static uint64_t g_ones_n;
static int ones_turn(const vka_res *r, int n) {
    static int s = -1; if (s < 0) s = VKA_ENV("DM_VK_ONES_CYCLE", 0);
    if (s <= 0 || !reads_cube(r, n)) return 0;
    static const char *const what[6] = {"none", "one-texel 2D textures", "3D slots", "cube slots", "one-texel 2D, 3D and cube", "every texture"};
    static int last = -1; const int t = (int)(vka_frame() / (60u * (unsigned)s) % 6);
    if (t != last) { VLOG("ones cycle: turn %d from frame %llu: %s read ones (the turn before changed %llu bindings)", t, (unsigned long long)vka_frame(), what[t], (unsigned long long)g_ones_n); last = t; g_ones_n = 0; }
    return t;
}
static int ones_takes(int t, const vka_res *r) {
    const int d = r->dim & DMSH_VK_DIM_MASK;
    if (!t || (r->dim & DMSH_VK_DIM_DEPTH)) return 0;
    return t == 5 || (d == 3 && t >= 3) || (d == 2 && (t == 2 || t == 4)) || (d == 1 && (t == 1 || t == 4) && vka_tex_id_one_texel(r->tid));
}
// EglantinePS5: each shader's binding once, 128 at most: the first 8 lines of any used to be all (run 403c: one volume texture took them at 52 s, and nothing after was named)
static int unbound_new(uint64_t key, uint32_t binding) {
    static _Atomic uint64_t seen[256]; static _Atomic int said; const uint64_t k = (key ^ (uint64_t)(binding + 1) * 0x9E3779B97F4A7C15ull) | 1;
    for (unsigned i = (unsigned)(k >> 56), n = 0; n < 256; n++, i = (i + 1) & 255) {
        uint64_t o = atomic_load_explicit(&seen[i], memory_order_relaxed);
        if (o == k) return 0;
        if (o) continue;
        if (atomic_load_explicit(&said, memory_order_relaxed) >= 128) return 0;
        if (atomic_compare_exchange_strong(&seen[i], &o, k)) { atomic_fetch_add(&said, 1); return 1; }
        if (o == k) return 0;
    }
    return 0;
}
static int g_dtr_off;   // (EglantinePS5: no key and no full trace were asked for, read once below: stage_writes asks no more, was a call a stage of every draw)
static void draw_trace(int st, const vka_shader *sh, const prog_t *p, const vka_res *r, int n) {
    static int ready; static uint64_t keys[8]; static int nk, per, full; static _Atomic int seen[8]; static int rounds[8]; static uint64_t next[8];
    if (!ready) {
        const char *e = getenv("DM_VK_DRAW_TRACE");
        for (const char *p = e; p && *p && nk < 8;) { char *end; uint64_t k = strtoull(p, &end, 16); if (end == p) break; keys[nk++] = k; p = *end ? end + 1 : end; }
        const char *pn = getenv("DM_VK_DRAW_TRACE_N"); per = pn ? atoi(pn) : 3; if (per <= 0) per = 3;
        full = VKA_ENV("DM_VK_DRAW_TRACE_FULL", 0); if (full > 0) VLOG("full trace: on, %d keys given, a draw of each every %d frames", nk, full);
        ready = 1; g_dtr_off = !nk && full <= 0;
    }
    if (!sh || (!nk && full <= 0)) return;
    if (full > 0) {
        int k = 0; while (k < nk && keys[k] != sh->key) k++;
        if (k == nk) { if (nk == 8 || st != 1 || !reads_cube(r, n)) return; keys[nk++] = sh->key; }
        const uint64_t f = vka_frame(); if (rounds[k] >= 10 || f < next[k]) return;
        next[k] = f + (uint64_t)full; draw_trace_full(st, sh, p, r, n, rounds[k]++); return;
    }
    int ki = -1; for (int i = 0; i < nk; i++) if (keys[i] == sh->key) ki = i;
    if (ki < 0) return;
    const int ord = atomic_fetch_add(&seen[ki], 1);
    if (ord >= per * VKA_NSTAGE) return;
    VLOG("draw trace: shader %016llx (NVN stage %d), draw %d of the trace: %d bindings", (unsigned long long)sh->key, st, ord, n);
    for (int i = 0; i < n; i++) {
        char what[400] = "";
        if (r[i].what == VKA_R_BUF) {
            float f[16] = {0}; const int rd = r[i].addr && cpu_read(r[i].addr, f, sizeof f);
            snprintf(what, sizeof what, "buffer %#llx+%#llx%s: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", (unsigned long long)r[i].addr, (unsigned long long)r[i].size,
                     rd ? "" : " (not readable)", f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15]);
        } else if (r[i].what == VKA_R_TEX || r[i].what == VKA_R_IMG || r[i].what == VKA_R_TBUF) {
            char t[320] = "none"; if (r[i].tid) vka_tex_id_desc(r[i].tid, t, sizeof t);
            samp_par sp; int ns = 0; const int hs = r[i].sid && vka_cap_sreg(r[i].sid, &sp, &ns);
            if (hs) snprintf(what, sizeof what, "texture ID %d (%s), sampler %d: min %u mag %u, compare mode %u function %u, reduction %u", r[i].tid, t, r[i].sid, sp.minf, sp.magf, (unsigned)sp.cmp_mode, sp.cmp_func, sp.reduction);
            else snprintf(what, sizeof what, "texture ID %d (%s), sampler %d", r[i].tid, t, r[i].sid);
        } else snprintf(what, sizeof what, "kind %d", (int)r[i].what);
        VLOG("draw trace:   binding %u[%u] type %u dim %#x: %s", r[i].binding, r[i].elem, r[i].desc, r[i].dim, what);
    }
}
// (EglantinePS5, DM_VK_PUSH_C17) a shader that reads the graphics push constants, logged once with what it is given, up to 16 of them
static void push_note(const vka_dstate *d, int st, const vka_shader *sh) {
    static const vka_shader *seen[16]; static int n;
    for (int i = 0; i < n; i++) if (seen[i] == sh) return;
    if (n == 16) return;
    seen[n++] = sh;
    float f[12]; int32_t w[8]; memcpy(f, d->b.push[0], sizeof f); memcpy(w, d->b.push[0] + 0x40, sizeof w);
    VLOG("push constants: shader %016llx (NVN stage %d) reads them: %g %g %g %g | %g %g %g %g | %g %g %g %g | %#x %#x %#x %#x | %d %d %d %d", (unsigned long long)sh->key, st,
         f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
}
// One stage's results as descriptor writes. 0 = the draw cannot run (logged). tk: the bindings' texture lookups from make_images (vka_tref), NULL = none
static int stage_writes(const vka_dstate *d, int st, const vka_shader *sh, const vka_res *r, int n, int pool, c0_at *c0, const vka_tref *tk) {
    if (!g_dtr_off) draw_trace(st, sh, st == 5 ? d->cprog : d->bst[st], r, n);
    const int ones = st == 1 ? ones_turn(r, n) : 0;   // (EglantinePS5: DM_VK_ONES_CYCLE)
    const int cw = g_cw_on;   // (EglantinePS5: the writes in the compact record's form, g_cw)
    const int tm = g_tm;      // (EglantinePS5, DM_VK_DESC_TMPL: or each descriptor in its slot of the template's payload, tm_slot; cw is set then too, but in a worker's instance)
    for (int i = 0; i < n; i++) {
        if (g_w.n == 512) { VRED_ONCE("more than 512 descriptors in one draw"); return 0; }
        uint32_t k = g_w.n;
        VkDescriptorBufferInfo cbi; VkDescriptorImageInfo cii;   // (cw: the infos, copied into g_cw[k]; tm: into the payload's slot)
        VkWriteDescriptorSet *w = &g_w.w[k]; VkDescriptorBufferInfo *bi = cw || tm ? &cbi : &g_w.bi[k]; VkDescriptorImageInfo *ii = cw || tm ? &cii : &g_w.ii[k];
        vka_dslot *ts = NULL;
        if (tm) ts = tm_slot(r[i].binding, r[i].elem, r[i].desc);
        else if (cw) g_cw[k] = (cwrite){(uint32_t)(VkDescriptorType)r[i].desc, r[i].binding, r[i].elem, 0, 0, 0, 0};
        else *w = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = r[i].binding, .dstArrayElement = r[i].elem, .descriptorCount = 1, .descriptorType = (VkDescriptorType)r[i].desc};
        int ok = 1;
        switch (r[i].desc) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
            int storage = r[i].desc == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            switch (r[i].what) {
            case VKA_R_BUF: ok = (g_rodl && rodl_bind(st, storage, &r[i], bi)) || (storage ? ssbo_desc(r[i].addr, r[i].size, bi) : ubo_desc(r[i].addr, r[i].size, bi));   // (EglantinePS5: DM_VK_SSBO_DL)
                if (ok && storage && (r[i].flags & DMSH_VK_BF_RW)) vka_tex_gw_opaque(r[i].addr, bi->range);   // the shader may store into it
                if (!ok) vka_shader_lost_buffer(sh, r[i].binding, r[i].addr);
                break;
            case VKA_R_C1: if (sh->c1_len) *bi = (VkDescriptorBufferInfo){sh->c1.buf, sh->c1.off, (sh->c1_len + 15) & ~(VkDeviceSize)15}; else ok = 0; break;
            case VKA_R_SUPPORT:
                if (st == 1 && (sh->e->flags & DMSH_VK_F_ALPHA_TEST) && d->color.alpha_func && d->color.alpha_func != NVN_ALPHA_FUNC_ALWAYS) {   // word 0: the alpha test's reference
                    vka_span s;
                    if (g_drv_memo && g_sm_ref.valid && !memcmp(&g_sm_ref.ref, &d->alpha_ref, 4)) s = g_sm_ref.s;   // the same reference as the last alpha-tested draw: its copy (DM_VK_DRV_MEMO)
                    else { if (!vka_scratch(VKA_SUPPORT_SIZE, V.ub_align, &s)) return 0;
                           memcpy(s.ptr, g_support.ptr, VKA_SUPPORT_SIZE); memcpy(s.ptr, &d->alpha_ref, 4);
                           g_sm_ref.valid = 1; memcpy(&g_sm_ref.ref, &d->alpha_ref, 4); g_sm_ref.s = s; }
                    *bi = (VkDescriptorBufferInfo){s.buf, s.off, VKA_SUPPORT_SIZE};
                } else *bi = (VkDescriptorBufferInfo){g_support.buf, g_support.off, VKA_SUPPORT_SIZE};
                break;
            case VKA_R_DRV: { uint64_t td_ = g_pn ? cntvct() : 0;
                if (r[i].bank == DMSH_PUSH_BANK) push_note(d, st, sh);
                if (!drv_seg(d, st, r[i].bank, pool, bi, c0, sh)) return 0;
                if (g_pn) g_ps[3] += cntvct() - td_;
                break; }
            case VKA_R_GMEM_MAP: ok = gmem_map(bi); break;
            case VKA_R_GMEM_LOG: ok = gmem_log(bi); break;
            case VKA_R_SHARED_SPILL: ok = st == 5 && g_spill_range && g_spill.buf; if (ok) *bi = (VkDescriptorBufferInfo){g_spill.buf, g_spill.off, g_spill_range}; break;
            case VKA_R_LOOP_GUARD: ok = sh->loop_guard.buf != VK_NULL_HANDLE; if (ok) *bi = (VkDescriptorBufferInfo){sh->loop_guard.buf, sh->loop_guard.off, 16}; break;   // (Lichii, nvn_recompile.c)
            case VKA_R_INTERP: *bi = (VkDescriptorBufferInfo){vka_ip_buf(), r[i].addr, r[i].size}; break;   // (EglantinePS5, DM_VK_CS_INTERP)
            case VKA_R_MESH_EMU: ok = r[i].bank >= 0 && r[i].bank < 4 && g_memu_bi[r[i].bank].buffer != VK_NULL_HANDLE; if (ok) *bi = g_memu_bi[r[i].bank]; break;   // (Lichii: "Mesh emulation")
            default: ok = 0; break;
            }
            if (!ok) { if (V.null_desc) *bi = (VkDescriptorBufferInfo){VK_NULL_HANDLE, 0, VK_WHOLE_SIZE}; else *bi = (VkDescriptorBufferInfo){storage ? g_sink.buf : g_zero.buf, storage ? g_sink.off : g_zero.off, 65536}; }
            if (ts) *ts = (vka_dslot){(uint64_t)(uintptr_t)bi->buffer, bi->offset, bi->range};
            else if (cw) { g_cw[k].kind = 1; g_cw[k].a = (uint64_t)(uintptr_t)bi->buffer; g_cw[k].b = bi->offset; g_cw[k].c = bi->range; }
            else w->pBufferInfo = bi;
            break; }
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: case VK_DESCRIPTOR_TYPE_SAMPLER: case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
            int storage = r[i].desc == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; uint64_t ti_ = g_pn ? cntvct() : 0;
            VkImageView v = VK_NULL_HANDLE; VkSampler s = VK_NULL_HANDLE; VkImageLayout lay = VK_IMAGE_LAYOUT_GENERAL;
            if (r[i].desc != VK_DESCRIPTOR_TYPE_SAMPLER) {
                int tid = (r[i].what == VKA_R_TEX || r[i].what == VKA_R_IMG) ? r[i].tid : 0, scaled = 0;
                if (tid) v = vka_tex_id_view_rec_t(tk ? &tk[i] : NULL, tid, g_cb, r[i].dim, storage && !(r[i].flags & DMSH_VK_BF_RW) ? 2 : storage, &lay, &scaled);   // (EglantinePS5: from make_images' lookup while it holds)
                if (__builtin_expect(R.on && R.floop, 0) && v && !storage) for (int c = 0; c < R.nci; c++) if (R.floop >> c & 1 && vka_tex_id_reads_level(tid, R.cim[c], R.clv[c], R.cl0[c], R.cnc[c])) lay = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;   // (DM_VK_FB_LOOP)
                if (tid && vka_gp_active && g_gp_ntid < 8) g_gp_tid[g_gp_ntid++] = tid;   // (EglantinePS5: DM_VK_GPUPROF_DRAWS)
                if (scaled && r[i].what == VKA_R_TEX && r[i].binding >= sh->scale_tex_binding && r[i].binding - sh->scale_tex_binding < sh->scale_tex_bits) {   // (the render scale: RescalingPass's bit)
                    unsigned b = sh->scale_tex_bit + r[i].binding - sh->scale_tex_binding; g_scale_push.tex[b >> 5] |= 1u << (b & 31); }
                // A 2D texture in a 3D or cube slot: what the game leaves bound where a shader's branch does not sample (a digging game's materials keep a 1x1 2D texture in their volume slot 12).
                // It reads as unbound, zeros, as nvn_mtl.m's zero 3D / zero cube fallback does; noted once. Other mismatches are reported
                // (EglantinePS5: the target from the binding's memo entry, vka_tex_id_target_rec: was the table lock at every draw for a binding left so)
                int dd = r[i].dim & DMSH_VK_DIM_MASK, tt = tid && !v ? vka_tex_id_target_rec(tid, r[i].dim) : -1;
                // (EglantinePS5: a 2D texture in a 3D slot is sampled as the console samples it, through its 3D twin, vka_tex_id_view_3d: a party game's lit materials multiply by one)
                if (tid && !v && dd == 2 && tt == NVN_TEXTURE_TARGET_2D && (v = vka_tex_id_view_3d(tid, g_cb, r[i].dim, &lay))) {
                    static _Atomic uint64_t n3; const uint64_t k3 = atomic_fetch_add(&n3, 1) + 1;
                    if (k3 <= 2 || !(k3 & (k3 - 1))) { char why[320]; vka_tex_id_desc(tid, why, sizeof why);
                        VLOG("3D binding: shader %016llx binding %u, texture ID %d is a 2D texture (%s): sampled through its 3D twin, as the console reads it (%llu binds so far)",
                             (unsigned long long)sh->key, r[i].binding, tid, why, (unsigned long long)k3); }
                } else if (tid && !v && (dd == 2 || dd == 3) && (tt == NVN_TEXTURE_TARGET_2D || tt == NVN_TEXTURE_TARGET_2D_ARRAY)) {
                    static _Atomic int noted; if (!atomic_exchange(&noted, 1)) { char why[320]; vka_tex_id_desc(tid, why, sizeof why);
                        VLOG("%s binding fallback: shader %016llx binding %u, texture ID %d is a 2D texture (%s): it reads as zeros (the shader may leave it unused)", dd == 2 ? "3D" : "cube", (unsigned long long)sh->key, r[i].binding, tid, why); }
                } else if (tid && !v) { VKA_FR(FR_UNBOUND, sh->key, r[i].binding | (uint32_t)(storage != 0) << 16); if (unbound_new(sh->key, r[i].binding) || vka_pd_live) { char why[320]; vka_tex_id_desc(tid, why, sizeof why);   // (EglantinePS5: every one in a frame of DM_VK_PASS_DUMP)
                    VRED("shader %016llx binding %u: texture ID %d has no view of shape %#x%s: it reads as unbound (%s)", (unsigned long long)sh->key, r[i].binding, tid, r[i].dim, storage ? " (storage)" : "", why); } }
                if (!v && !storage && vka_unbound_one(r[i].dim)) v = placeholder_x(r[i].dim, 0, 1);   // (EglantinePS5: DM_VK_UNBOUND_ONE)
                if (ones && !storage && ones_takes(ones, &r[i])) { const VkImageView o = placeholder_x(r[i].dim, 0, 1); if (o) { v = o; lay = VK_IMAGE_LAYOUT_GENERAL; g_ones_n++; } }
                if (!v && !V.null_desc) v = placeholder(r[i].dim, storage);
                if (!v && !V.null_desc) { VRED_ONCE("an unbound image of shape %#x and no null descriptors: the draw is skipped", r[i].dim); return 0; }
            }
            if (r[i].desc == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || r[i].desc == VK_DESCRIPTOR_TYPE_SAMPLER) {
                s = r[i].sid ? vka_samp_id_rec(r[i].sid) : VK_NULL_HANDLE;
                if (!s) s = vka_samp_default();
            }
            *ii = (VkDescriptorImageInfo){s, v, lay};
            if (ts) *ts = (vka_dslot){(uint64_t)(uintptr_t)ii->sampler, (uint64_t)(uintptr_t)ii->imageView, (uint64_t)ii->imageLayout};
            else if (cw) { g_cw[k].kind = 2; g_cw[k].a = (uint64_t)(uintptr_t)ii->sampler; g_cw[k].b = (uint64_t)(uintptr_t)ii->imageView; g_cw[k].c = (uint64_t)ii->imageLayout; }
            else w->pImageInfo = ii;
            if (g_pn) { g_ps[4] += cntvct() - ti_; g_ps[5]++; }
            break; }
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            g_w.bv[k] = r[i].what == VKA_R_TBUF ? tbuf_view(sh, &r[i]) : VK_NULL_HANDLE;   // (Lichii)
            if (!g_w.bv[k] && !V.null_desc) { VRED_ONCE("an unbound texel buffer and no null descriptors: the draw is skipped"); return 0; }
            if (ts) *ts = (vka_dslot){(uint64_t)(uintptr_t)g_w.bv[k], 0, 0};
            else if (cw) { g_cw[k].kind = 3; g_cw[k].a = (uint64_t)(uintptr_t)g_w.bv[k]; }
            else w->pTexelBufferView = &g_w.bv[k];
            break;
        default: VRED_ONCE("descriptor type %u in a binding record", r[i].desc); return 0;
        }
        g_w.n++;
    }
    return 1;
}
// Each stage's bindings, walked once a draw or dispatch (walk_all): the images first used are made from them (make_images), then set 0 is written from them (bind_sets)
// (EglantinePS5: tk, each texture binding's memo lookup made by make_images' pending check and taken by stage_writes' view lookup: once a binding a draw, was twice.
// An entry is checked as it is taken (vka_tex_id_view_rec_tm), so one from an earlier walk, a dispatch's that make_images did not see, falls back to the lookup)
static struct { int n[VKA_NSTAGE], pool[VKA_NSTAGE]; char why[VKA_NSTAGE][200]; vka_res r[VKA_NSTAGE][512]; vka_tref tk[VKA_NSTAGE][512]; } g_wk;
uint64_t vka_frame(void);
#include "vka_draw_walk.h"
// Writes set 0 from the walk (walk_all, just before) and binds it (and set 1 for shaders that read the pools). c0: where the compute stage's c0 went (an indirect dispatch copies its counts there)
// The last push descriptor set per bind point, as the words that decide it (layout, each write's binding, type and count, each descriptor's info): a draw whose writes
// are the same word for word skips its push (DM_VK_PUSH_DEDUP=0: every draw pushes). Pushed descriptors stay bound across draws and pipeline binds while the layout stays
// the same (Vulkan's pipeline layout compatibility); a new command buffer or a set bound in their place forgets them (vka_dyn_invalidate, bind_sets)
static struct { uint64_t *w; size_t n, cap; } g_pd[2];
static uint64_t g_pd_skip, g_pd_push, g_pd_skip_all, g_pd_push_all, g_pd_delta_w, g_pd_delta_all;
// (EglantinePS5, DM_VK_PUSH_DELTA_T, push_same_t) partial template pushes, their writes, their sets' slots; counted only: pushes after one of the same layout, their changed slots, their slots
static uint64_t g_pdt_n, g_pdt_w, g_pdt_all, g_pdt_seen, g_pdt_chg, g_pdt_slots;
// The replay statistics' line: driver segments bound again (DM_VK_DRV_MEMO) and pushes skipped (DM_VK_PUSH_DEDUP) since the last line
void vka_drv_memo_stats(char *b, size_t n) {
    static uint64_t h0, m0, s0, p0, g0;
    uint64_t h = g_dm_hit - h0, m = g_dm_miss - m0, sk = g_pd_skip_all - s0, pu = g_pd_push_all - p0, gh = g_dm_gen - g0;
    h0 = g_dm_hit; m0 = g_dm_miss; s0 = g_pd_skip_all; p0 = g_pd_push_all; g0 = g_dm_gen;
    if (!h && !m && !sk && !pu) { if (n) b[0] = 0; return; }
    int o = snprintf(b, n, "descriptors: driver segments %.0f %% the same bytes as the draw before (bound again: DM_VK_DRV_MEMO); push descriptor sets %.0f %% skipped as the same (DM_VK_PUSH_DEDUP); "
                     "partial pushes (DM_VK_PUSH_DELTA) wrote %.0f %% of their descriptors; driver segments %.0f %% bound again by their inputs' generations (no fill)",
                     h + m ? 100.0 * h / (double)(h + m) : 0.0, sk + pu ? 100.0 * sk / (double)(sk + pu) : 0.0,
                     g_pd_delta_all ? 100.0 * g_pd_delta_w / (double)g_pd_delta_all : 0.0, h + m ? 100.0 * gh / (double)(h + m) : 0.0);
    g_pd_delta_w = g_pd_delta_all = 0;
    {   // EglantinePS5 (DM_VK_DIRTY): the draws (of those that reached their key) that took each skip of the dirty tracking since the last line
        static uint64_t d0, k0, v0, y0[VKA_DG_N]; const uint64_t dn = g_dt_draws - d0; uint64_t y[VKA_DG_N];
        for (int g = 0; g < VKA_DG_N; g++) { y[g] = g_dt_dyn[g] - y0[g]; y0[g] = g_dt_dyn[g]; }
        const double pc = dn ? 100.0 / (double)dn : 0.0, kk = (double)(g_dt_key - k0), vv = (double)(g_dt_vb - v0);
        d0 = g_dt_draws; k0 = g_dt_key; v0 = g_dt_vb;
        if (dn && o >= 0 && (size_t)o < n)
            o += snprintf(b + o, n - (size_t)o, "; draw state unchanged (DM_VK_DIRTY), %% of draws: key and pipeline %.0f, vertex buffers %.0f, viewport %.0f, rasterizer %.0f, depth / stencil %.0f, "
                     "stencil masks %.0f, depth bias %.0f, blend constants %.0f", kk * pc, vv * pc, (double)y[VKA_DG_VP] * pc, (double)y[VKA_DG_RAST] * pc, (double)y[VKA_DG_DS] * pc,
                     (double)y[VKA_DG_STENCIL] * pc, (double)y[VKA_DG_BIAS] * pc, (double)y[VKA_DG_BLEND] * pc);
    }
    {   // EglantinePS5 (DM_VK_DESC_TMPL): the draws and dispatches bound from update templates' payloads since the last line, and by descriptor writes
        static uint64_t t0, f0; const uint64_t td = g_tm_draws - t0, tf = g_tm_fb - f0; t0 = g_tm_draws; f0 = g_tm_fb;
        if (td + tf && o >= 0 && (size_t)o < n)
            o += snprintf(b + o, n - (size_t)o, "; bound from update templates (DM_VK_DESC_TMPL) %.0f %% of draws (%llu by writes)", 100.0 * (double)td / (double)(td + tf), (unsigned long long)tf);
    }
    {   // EglantinePS5 (DM_VK_WALK_MEMO): the stages' binding walks answered by the last one since the last line
        static uint64_t h0_, m0_, u0_, t0_; const uint64_t wh = g_wm_hit - h0_, wm = g_wm_miss - m0_, wu = g_wm_ubo - u0_, wt = g_wm_tex - t0_, wa = wh + wm + wu;
        h0_ = g_wm_hit; m0_ = g_wm_miss; u0_ = g_wm_ubo; t0_ = g_wm_tex;
        if (wa && o >= 0 && (size_t)o < n)   // (EglantinePS5, DM_VK_WALK_UBO: vka_draw_walk.h)
            o += snprintf(b + o, n - (size_t)o, "; binding walks taken from the last (DM_VK_WALK_MEMO) %.0f %% of %llu, %.0f %% more made from their uniform ranges alone (DM_VK_WALK_UBO=%d), "
                          "%.0f %% walked whole with the last walk's handles; the check's differences so far %llu", 100.0 * (double)wh / (double)wa, (unsigned long long)wa, 100.0 * (double)wu / (double)wa,
                          VKA_ENV("DM_VK_WALK_UBO", 1), 100.0 * (double)wt / (double)wa, (unsigned long long)g_wm_bad);
        static uint64_t ph0, pm0, lh0, lm0; const uint64_t ph = g_pl_hit - ph0, pm = g_pl_miss - pm0, lh = g_pll_hit - lh0, lm = g_pll_miss - lm0;
        ph0 = g_pl_hit; pm0 = g_pl_miss; lh0 = g_pll_hit; lm0 = g_pll_miss;
        if (ph + pm + lh + lm && o >= 0 && (size_t)o < n)   // (EglantinePS5, DM_VK_PROG_LAST: vka_draw_pl.h)
            o += snprintf(b + o, n - (size_t)o, "; the last draw's shaders taken again (DM_VK_PROG_LAST=%d) by %.0f %% of %llu draws, the last layout by %.0f %% of %llu lookups (%llu so far in neither it nor the hashed memo, DM_VK_LAYOUT_MEMO_SETS); the check's differences so far %llu",
                          g_pl_on, ph + pm ? 100.0 * (double)ph / (double)(ph + pm) : 0.0, (unsigned long long)(ph + pm), lh + lm ? 100.0 * (double)lh / (double)(lh + lm) : 0.0, (unsigned long long)(lh + lm), (unsigned long long)pl_lmw_miss(), (unsigned long long)g_pl_bad);
    }
    {   // EglantinePS5 (DM_VK_PUSH_DELTA_T): the template pushes made partial since the last line and the share of their sets' slots they wrote; -1: what they would write
        static uint64_t n0, w0, a0, e0, c0_, l0; const uint64_t dn = g_pdt_n - n0, dw = g_pdt_w - w0, da = g_pdt_all - a0, de = g_pdt_seen - e0, dc = g_pdt_chg - c0_, dl = g_pdt_slots - l0;
        n0 = g_pdt_n; w0 = g_pdt_w; a0 = g_pdt_all; e0 = g_pdt_seen; c0_ = g_pdt_chg; l0 = g_pdt_slots;
        if (dn && o >= 0 && (size_t)o < n)
            o += snprintf(b + o, n - (size_t)o, "; partial template pushes (DM_VK_PUSH_DELTA_T) %.0f %% of the pushes, writing %.0f %% of their slots (%.1f of %.1f a push)", pu ? 100.0 * (double)dn / (double)pu : 0.0,
                          da ? 100.0 * (double)dw / (double)da : 0.0, (double)dw / (double)dn, (double)da / (double)dn);
        if (de && o >= 0 && (size_t)o < n)
            o += snprintf(b + o, n - (size_t)o, "; template pushes after one of the same layout (DM_VK_PUSH_DELTA_T=-1, counted only) %.0f %% of the pushes, %.0f %% of their slots changed (%.1f of %.1f a push)",
                          pu ? 100.0 * (double)de / (double)pu : 0.0, dl ? 100.0 * (double)dc / (double)dl : 0.0, (double)dc / (double)de, (double)dl / (double)de);
    }
    {   // EglantinePS5 (DM_VK_VIN_KEEP): the graphics pipeline binds since the last line that left the vertex input as it was, and the vertex input sets a bind
        static uint64_t b0, s0_, k0_; const uint64_t db = g_vin_binds - b0, dsn = g_vin_sets - s0_, dk = g_vin_kept - k0_; b0 = g_vin_binds; s0_ = g_vin_sets; k0_ = g_vin_kept;
        if (db && o >= 0 && (size_t)o < n)
            o += snprintf(b + o, n - (size_t)o, "; graphics pipeline binds %llu, %.0f %% left the vertex input (DM_VK_VIN_KEEP=%d), %.2f vertex input sets a bind", (unsigned long long)db,
                          100.0 * (double)dk / (double)db, g_vin_keep, (double)dsn / (double)db);
    }
}
static VkWriteDescriptorSet g_dw[512]; static uint32_t g_dwn;   // the writes that changed (push_same returns 2)
static int push_same(VkPipelineBindPoint bp, VkPipelineLayout layout, const VkWriteDescriptorSet *ws, uint32_t nw) {
    static uint64_t *buf; static size_t cap;
    size_t need = 2 + (size_t)nw * 5, k = 0;
    if (need > cap) { cap = need * 2; buf = realloc(buf, cap * sizeof *buf); if (!buf) { cap = 0; return 0; } }
    buf[k++] = (uint64_t)layout; buf[k++] = nw;
    for (uint32_t i = 0; i < nw; i++) {
        const VkWriteDescriptorSet *w = &ws[i];
        buf[k++] = (uint64_t)w->dstBinding | (uint64_t)w->dstArrayElement << 16 | (uint64_t)w->descriptorType << 32 | (uint64_t)w->descriptorCount << 48;
        if (w->descriptorCount != 1) return (g_pd[bp == VK_PIPELINE_BIND_POINT_COMPUTE].n = 0), 0;   // (the walk writes one descriptor per write)
        if (w->pBufferInfo) { buf[k++] = (uint64_t)w->pBufferInfo->buffer; buf[k++] = w->pBufferInfo->offset; buf[k++] = w->pBufferInfo->range; }
        else if (w->pImageInfo) { buf[k++] = (uint64_t)w->pImageInfo->sampler; buf[k++] = (uint64_t)w->pImageInfo->imageView; buf[k++] = w->pImageInfo->imageLayout; }
        else if (w->pTexelBufferView) { buf[k++] = (uint64_t)*w->pTexelBufferView; buf[k++] = 0; buf[k++] = 0; }
        else { buf[k++] = 1; buf[k++] = 1; buf[k++] = 1; }
    }
    int c = bp == VK_PIPELINE_BIND_POINT_COMPUTE;
    if (VKA_ENV("DM_VK_PUSH_DEDUP", 1) && g_pd[c].n == k && !memcmp(g_pd[c].w, buf, k * sizeof *buf)) { g_pd_skip++; g_pd_skip_all++; return 1; }
    // DM_VK_PUSH_DELTA=1 (live, default 0 until phone-checked): the same layout and the same writes in the same order as the last push, some of them with other descriptors:
    // only those are pushed. Vulkan lets push descriptors be updated incrementally; the others stay as the last push left them (until the set is disturbed: a new command
    // buffer or part, a set bound in its place, which forget g_pd)
    g_dwn = 0;
    if (VKA_ENV("DM_VK_PUSH_DELTA", 0) && g_pd[c].n == k && g_pd[c].w[0] == buf[0] && g_pd[c].w[1] == buf[1]) {
        int ok = 1;
        for (uint32_t i = 0; i < nw && ok; i++) {
            const uint64_t *a = g_pd[c].w + 2 + 4 * (size_t)i, *b = buf + 2 + 4 * (size_t)i;
            if (a[0] != b[0]) ok = 0; else if (memcmp(a + 1, b + 1, 3 * sizeof *a)) g_dw[g_dwn++] = ws[i];
        }
        if (!ok) g_dwn = 0;
    }
    if (k > g_pd[c].cap) { g_pd[c].cap = k * 2; g_pd[c].w = realloc(g_pd[c].w, g_pd[c].cap * sizeof *buf); if (!g_pd[c].w) { g_pd[c].cap = g_pd[c].n = 0; return 0; } }
    memcpy(g_pd[c].w, buf, k * sizeof *buf); g_pd[c].n = k; g_pd_push++; g_pd_push_all++;
    if (g_dwn) { g_pd_delta_w += g_dwn; g_pd_delta_all += nw; return 2; }
    return 0;
}
// EglantinePS5 (DM_VK_PUSH_DELTA_T, live, default 0 = every push writes the whole set; n = 1..100: a partial push when at most n % of the slots changed; -1: counted
// only): the same layout and template as the last push at the bind point with some slots' descriptors changed: only those are pushed, as writes (g_dwt, 2), each
// pointing at its slot of the payload (a vka_dslot is the write's info struct). Vulkan keeps a push descriptor set's other descriptors as the last push left them, and
// RADV writes the changed ones into the same set memory (radv_push_descriptor_set); the template push built every descriptor of the set again at every draw (the
// encoder profile, 2P: ~10 % of its working time under vkCmdPushDescriptorSetWithTemplateKHR, a third of it building buffer descriptors). What forgets the last push
// (a new command buffer or part, set 0 bound as a set: g_pd's n) makes the next one whole. can: the caller has the entry point for the writes
static VkWriteDescriptorSet g_dwt[VKA_DTMPL_MAX]; static uint32_t g_dwtn;
static int push_delta_t(const vka_dtmpl *t, const vka_dslot *old, const vka_dslot *p, int pc) {
    const uint32_t lim = pc < 0 ? t->nslot : (uint32_t)((uint64_t)t->nslot * (uint32_t)(pc > 100 ? 100 : pc) / 100);
    uint32_t n = 0;
    for (uint32_t b = 0; b < t->nb; b++) for (uint32_t e = 0; e < t->map[b].count; e++) {
        const uint32_t sl = t->map[b].base + e;
        if (sl >= t->nslot || (old[sl].a == p[sl].a && old[sl].b == p[sl].b && old[sl].c == p[sl].c)) continue;
        if (n >= lim || n >= VKA_DTMPL_MAX) return 0;
        VkWriteDescriptorSet *w = &g_dwt[n++];
        *w = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b, .dstArrayElement = e, .descriptorCount = 1, .descriptorType = (VkDescriptorType)t->map[b].type};
        switch (t->map[b].type) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: w->pBufferInfo = (const VkDescriptorBufferInfo *)&p[sl]; break;
        case VK_DESCRIPTOR_TYPE_SAMPLER: case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            w->pImageInfo = (const VkDescriptorImageInfo *)&p[sl]; break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: w->pTexelBufferView = (const VkBufferView *)&p[sl].a; break;
        default: return 0;   // (a type the walk does not write: the whole set)
        }
    }
    g_dwtn = n;
    return n != 0;
}
// EglantinePS5 (DM_VK_DESC_TMPL): push_same for a template's payload: the same layout and payload bytes as the last push at the bind point skip the push
// (DM_VK_PUSH_DEDUP). Its words in g_pd: the layout, the payload's size with the top bit set (never a write count: a push of writes and one of a payload never match), the payload.
// 0: push the payload with the template; 1: nothing to push; 2: push g_dwt's g_dwtn writes (DM_VK_PUSH_DELTA_T, push_delta_t)
static int push_same_t(int c, VkPipelineLayout layout, const vka_dtmpl *t, const vka_dslot *p, uint32_t bytes, int can) {
    const size_t k = 2 + bytes / 8; const uint64_t sz = 1ull << 63 | bytes;
    const int was = g_pd[c].n == k && g_pd[c].w[0] == (uint64_t)layout && g_pd[c].w[1] == sz;   // (the last push: this layout's, a payload of this size)
    if (VKA_ENV("DM_VK_PUSH_DEDUP", 1) && was && !memcmp(g_pd[c].w + 2, p, bytes)) { g_pd_skip++; g_pd_skip_all++; return 1; }
    int r = 0;
    const int pc = VKA_ENV("DM_VK_PUSH_DELTA_T", 0);
    if (pc && was && can && t && t->map && t->nslot && bytes == t->bytes && bytes <= VKA_DTMPL_MAX * sizeof(vka_dslot)) {
        const int d = push_delta_t(t, (const vka_dslot *)(g_pd[c].w + 2), p, pc);
        if (pc < 0) { g_pdt_seen++; g_pdt_slots += t->nslot; g_pdt_chg += d ? g_dwtn : t->nslot; }
        else if (d) { r = 2; g_pdt_n++; g_pdt_w += g_dwtn; g_pdt_all += t->nslot; }
    }
    if (k > g_pd[c].cap) { g_pd[c].cap = k * 2; g_pd[c].w = realloc(g_pd[c].w, g_pd[c].cap * sizeof *g_pd[c].w); if (!g_pd[c].w) { g_pd[c].cap = g_pd[c].n = 0; return 0; } }
    g_pd[c].w[0] = (uint64_t)layout; g_pd[c].w[1] = sz; memcpy(g_pd[c].w + 2, p, bytes); g_pd[c].n = k; g_pd_push++; g_pd_push_all++;
    return r;
}
// Lichii: the pixel shader's set (VKA_SET_FS) of a draw, allocated from the submission slot's pools and written, or the one an earlier draw of the slot
// wrote with the same descriptors (draws repeat a material's textures and constants). Its own set lets the fragment shader library depend on that shader only (vka_pso.c)
enum { FSC = 8192, FSC_PROBE = 16 };
// (EglantinePS5) one table per submission slot (made at its first use): a slot's table is reset when the slot is taken again while the encoder may still bind
// another slot's submission from its own (DM_VK_ASYNC_COMMIT); with one table the reset had to wait for the encoder, or run on it (where it blocked)
// EglantinePS5: an entry is live while its gen is its slot's (g_fscs_gen + 1), and its key words are in the slot's arena (FSA_CH chunks, kept): a slot's reset is a
// generation step, not a free() of each of up to 8192 keys and a 320 KiB clear. The resets ran for every draw instance at every submission (4 a frame each); one on a
// DM_VK_PAR worker (DM_VK_PW_LAZY=1) took 13-21 ms (counters, 4P), and __wrap_free was 1-1.6 % of the replay thread
typedef struct { uint64_t h; VkDescriptorSetLayout l; uint64_t *w; uint32_t n; VkDescriptorSet set; uint32_t gen; } fsc_ent;
static fsc_ent *g_fscs[NSLOT]; static unsigned g_fscs_n[NSLOT]; static uint32_t g_fscs_gen[NSLOT]; static uint64_t g_fsc_hit, g_fsc_miss;
enum { FSA_CH = 256 * 1024, FSA_NCH = 32 };
static uint8_t *g_fsa[NSLOT][FSA_NCH]; static unsigned g_fsa_c[NSLOT]; static size_t g_fsa_u[NSLOT];
static inline uint32_t fsc_cur(unsigned s) { return g_fscs_gen[s] + 1; }
#define FSC_LIVE(e, cur) ((e).set && (e).gen == (cur))
static void *fsa_alloc(unsigned s, size_t n) {   // the slot's arena: NULL when full (the entry is not kept)
    n = (n + 7) & ~(size_t)7; if (!n || n > FSA_CH) return NULL;
    unsigned c = g_fsa_c[s];
    if (g_fsa[s][c] && g_fsa_u[s] + n > FSA_CH) { if (c + 1 >= FSA_NCH) return NULL; c = ++g_fsa_c[s]; g_fsa_u[s] = 0; }
    if (!g_fsa[s][c] && !(g_fsa[s][c] = malloc(FSA_CH))) return NULL;
    void *r = g_fsa[s][c] + g_fsa_u[s]; g_fsa_u[s] += n; return r;
}
static void fsc_reset_slot(unsigned s) {
    s %= NSLOT;
    if (!g_fscs[s] || !g_fscs_n[s]) return;
    g_fscs_gen[s]++; g_fscs_n[s] = 0; g_fsa_c[s] = 0; g_fsa_u[s] = 0;
}
static void fsc_reset(void) {   // (every slot's: the teardown)
    for (unsigned s = 0; s < NSLOT; s++) {
        fsc_reset_slot(s);
        for (unsigned c = 0; c < FSA_NCH; c++) { free(g_fsa[s][c]); g_fsa[s][c] = NULL; }
        g_fsa_c[s] = 0; g_fsa_u[s] = 0;
    }
}
void vka_fsc_stats(uint64_t *hit, uint64_t *miss) { *hit = g_fsc_hit; *miss = g_fsc_miss; }
// EglantinePS5 (study): how many of the fragment set cache's misses an earlier submission had (a key table kept across submissions), and how many views, buffers
// and samplers are destroyed (a cache kept across submissions has to be emptied at each, as a new object may take a destroyed one's handle)
static uint64_t g_fsx[1 << 16]; static uint64_t g_fsx_hit, g_fsx_new;
static _Atomic uint64_t g_n_destroyed;
static PFN_vkDestroyImageView real_dv; static PFN_vkDestroyBuffer real_db; static PFN_vkDestroySampler real_ds;
static VKAPI_ATTR void VKAPI_CALL cnt_dv(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) { if (v) atomic_fetch_add_explicit(&g_n_destroyed, 1, memory_order_relaxed); real_dv(d, v, a); }
static VKAPI_ATTR void VKAPI_CALL cnt_db(VkDevice d, VkBuffer v, const VkAllocationCallbacks *a) { if (v) atomic_fetch_add_explicit(&g_n_destroyed, 1, memory_order_relaxed); real_db(d, v, a); }
static VKAPI_ATTR void VKAPI_CALL cnt_ds(VkDevice d, VkSampler v, const VkAllocationCallbacks *a) { if (v) atomic_fetch_add_explicit(&g_n_destroyed, 1, memory_order_relaxed); real_ds(d, v, a); }
void vka_destroy_count_install(void) {
    if (!VKA_ENV("DM_VK_PROF", 0)) return;
    real_dv = vk.vkDestroyImageView; real_db = vk.vkDestroyBuffer; real_ds = vk.vkDestroySampler;
    if (real_dv) vk.vkDestroyImageView = cnt_dv; if (real_db) vk.vkDestroyBuffer = cnt_db; if (real_ds) vk.vkDestroySampler = cnt_ds;
}
static void fsx_note(uint64_t h) {
    if (!h) h = 1;
    for (unsigned p = 0; p < 64; p++) { uint64_t *e = &g_fsx[(h + p) & ((1u << 16) - 1)]; if (*e == h) { g_fsx_hit++; return; } if (!*e) { *e = h; g_fsx_new++; return; } }
    g_fsx_new++;
}
static VkDescriptorSet fs_set_of(VkDescriptorSetLayout l, VkWriteDescriptorSet *w, uint32_t n, unsigned sub_slot) {
    static uint64_t *buf; static size_t cap;
    size_t need = 1 + 4 * (size_t)n, k = 0; int keyed = 1;
    if (need > cap) { cap = need * 2; buf = realloc(buf, cap * sizeof *buf); if (!buf) { cap = 0; keyed = 0; } }
    uint64_t h = 1469598103934665603ull ^ (uint64_t)l;
    for (uint32_t i = 0; keyed && i < n; i++) {
        if (w[i].descriptorCount != 1) { keyed = 0; break; }
        uint64_t a = (uint64_t)w[i].dstBinding | (uint64_t)w[i].dstArrayElement << 16 | (uint64_t)w[i].descriptorType << 32, b = 0, c = 0, e = 0;
        if (w[i].pBufferInfo) { b = (uint64_t)w[i].pBufferInfo->buffer; c = w[i].pBufferInfo->offset; e = w[i].pBufferInfo->range; }
        else if (w[i].pImageInfo) { b = (uint64_t)w[i].pImageInfo->sampler; c = (uint64_t)w[i].pImageInfo->imageView; e = w[i].pImageInfo->imageLayout; }
        else if (w[i].pTexelBufferView) b = (uint64_t)*w[i].pTexelBufferView;
        buf[k++] = a; buf[k++] = b; buf[k++] = c; buf[k++] = e;
        for (int q = 0; q < 4; q++) { h ^= buf[k - 4 + q]; h *= 0x100000001b3ull; h ^= h >> 29; }
    }
    unsigned slot = 0;
    const unsigned ss = sub_slot % NSLOT; fsc_ent *g_fsc = g_fscs[ss];   // (EglantinePS5: the slot's table)
    if (!g_fsc && keyed && !(g_fsc = g_fscs[ss] = calloc(FSC, sizeof *g_fsc))) keyed = 0;
    const uint32_t cur = fsc_cur(ss);
    if (keyed) for (unsigned p = 0; p < FSC_PROBE; p++) {
        slot = (unsigned)(h + p) & (FSC - 1);
        if (!FSC_LIVE(g_fsc[slot], cur)) break;
        if (g_fsc[slot].h == h && g_fsc[slot].l == l && g_fsc[slot].n == n && !memcmp(g_fsc[slot].w, buf, k * sizeof *buf)) { g_fsc_hit++; return g_fsc[slot].set; }
        slot = FSC;   // (full probe: not kept)
    }
    g_fsc_miss++;
    if (g_prof && keyed) fsx_note(h ^ (uint64_t)l * 0x9E3779B97F4A7C15ull);
    const uint64_t miss0_ = g_prof ? cntvct() : 0;
    VkDescriptorSet set = set_alloc_e(l, sub_slot); if (!set) return VK_NULL_HANDLE;
    for (uint32_t i = 0; i < n; i++) w[i].dstSet = set;
    if (n) vk.vkUpdateDescriptorSets(V.dev, n, w, 0, NULL);   // (EglantinePS5: on the thread that binds: the encoder's while it records)
    if (keyed && slot < FSC && !FSC_LIVE(g_fsc[slot], cur) && 4 * (g_fscs_n[ss] + 1) <= 3 * FSC) {
        uint64_t *c = fsa_alloc(ss, (k ? k : 1) * sizeof *c);
        if (c) { memcpy(c, buf, k * sizeof *c); g_fsc[slot] = (fsc_ent){h, l, c, n, set, cur}; g_fscs_n[ss]++; }
    }
    if (g_prof) g_fsc_t += cntvct() - miss0_;
    return set;
}
// EglantinePS5 (DM_VK_DESC_TMPL): fs_set_of for a template's payload (bytes of it): keyed by the layout and the payload's bytes, hashed in one pass over them and
// compared whole; a miss allocates the set and updates it with the template (vkUpdateDescriptorSetWithTemplate). Its entries' n is the payload's words with the top bit
// set, so an entry of the writes' key (n: their count) never matches one of these
static VkDescriptorSet fs_set_of_t(VkDescriptorSetLayout l, const vka_dtmpl *t, const vka_dslot *p, uint32_t bytes, unsigned sub_slot) {
    const uint64_t *wd = (const uint64_t *)p; const uint32_t nw = bytes / 8, tag = 0x80000000u | nw;
    // (EglantinePS5: four independent lanes, joined at the end: one chain of multiplies over the payload's words was 2.5 % of the encoder thread)
    uint64_t h0 = 1469598103934665603ull ^ (uint64_t)l ^ 0x2545F4914F6CDD1Dull, h1 = h0 ^ 0x9E3779B97F4A7C15ull, h2 = h0 ^ 0xC2B2AE3D27D4EB4Full, h3 = h0 ^ 0x165667B19E3779F9ull;
    uint32_t i = 0;
    for (; i + 4 <= nw; i += 4) {
        h0 ^= wd[i]; h0 *= 0x100000001b3ull; h0 ^= h0 >> 29;
        h1 ^= wd[i + 1]; h1 *= 0x100000001b3ull; h1 ^= h1 >> 29;
        h2 ^= wd[i + 2]; h2 *= 0x100000001b3ull; h2 ^= h2 >> 29;
        h3 ^= wd[i + 3]; h3 *= 0x100000001b3ull; h3 ^= h3 >> 29;
    }
    for (; i < nw; i++) { h0 ^= wd[i]; h0 *= 0x100000001b3ull; h0 ^= h0 >> 29; }
    uint64_t h = h0 ^ (h1 * 0x9E3779B97F4A7C15ull) ^ (h2 * 0xC2B2AE3D27D4EB4Full) ^ (h3 * 0x165667B19E3779F9ull); h ^= h >> 31; h *= 0x100000001b3ull; h ^= h >> 29;
    unsigned slot = 0; int keyed = 1;
    const unsigned ss = sub_slot % NSLOT; fsc_ent *g_fsc = g_fscs[ss];   // (the slot's table)
    if (!g_fsc && !(g_fsc = g_fscs[ss] = calloc(FSC, sizeof *g_fsc))) keyed = 0;
    const uint32_t cur = fsc_cur(ss);
    if (keyed) for (unsigned q = 0; q < FSC_PROBE; q++) {
        slot = (unsigned)(h + q) & (FSC - 1);
        if (!FSC_LIVE(g_fsc[slot], cur)) break;
        if (g_fsc[slot].h == h && g_fsc[slot].l == l && g_fsc[slot].n == tag && !memcmp(g_fsc[slot].w, wd, bytes)) { g_fsc_hit++; return g_fsc[slot].set; }
        slot = FSC;   // (full probe: not kept)
    }
    g_fsc_miss++;
    if (g_prof && keyed) fsx_note(h ^ (uint64_t)l * 0x9E3779B97F4A7C15ull);
    const uint64_t miss0_ = g_prof ? cntvct() : 0;
    VkDescriptorSet set = set_alloc_e(l, sub_slot); if (!set) return VK_NULL_HANDLE;
    if (bytes && t && t->t) vk.vkUpdateDescriptorSetWithTemplate(V.dev, set, t->t, p);   // (on the thread that binds: the encoder's while it records)
    if (keyed && slot < FSC && !FSC_LIVE(g_fsc[slot], cur) && 4 * (g_fscs_n[ss] + 1) <= 3 * FSC) {
        uint64_t *c = fsa_alloc(ss, bytes ? bytes : 8);
        if (c) { if (bytes) memcpy(c, wd, bytes); g_fsc[slot] = (fsc_ent){h, l, c, tag, set, cur}; g_fscs_n[ss]++; }
    }
    if (g_prof) g_fsc_t += cntvct() - miss0_;
    return set;
}
// EglantinePS5: the binding step of a draw's set 0 (push or set) and the pixel shader's set, from its descriptor writes: on the encoder thread while it records
// (bind_run: the writes copied into the ring in one piece, the encoder makes the calls itself, DM_VK_ENC_BIND=0: on the replay thread), else here. Its state (the last
// push, the pixel shader's set cache, their pools) is used by this step alone. A set that cannot be allocated leaves the draw unbound (logged), as the draw is recorded
typedef struct { VkPipelineBindPoint bp; VkPipelineLayout layout; VkDescriptorSetLayout set0, set_fs; uint32_t npre, nall, slot; uint8_t push, fs_own; VkCommandBuffer cb; } bind_hdr;
typedef struct { bind_hdr h; const vka_dtmpl *t0, *tf; uint32_t b0, bf; } bind_thdr;   // EglantinePS5 (DM_VK_DESC_TMPL): bind_run_t's record (the payloads' templates and bytes)
// (push / bind: the driver's own entry points on the encoder thread, the ones vk.* holds on the replay thread, which go through the ring while the encoder records)
static void bind_tail(const bind_hdr *h, VkWriteDescriptorSet *w, PFN_vkCmdPushDescriptorSetKHR g_rpush, PFN_vkCmdBindDescriptorSets g_rbind) {
    const int c = h->bp == VK_PIPELINE_BIND_POINT_COMPUTE;
    if (h->push) { int ps = h->npre ? push_same(h->bp, h->layout, w, h->npre) : 1;
                   if (ps == 0) g_rpush(h->cb, h->bp, h->layout, 0, h->npre, w);
                   else if (ps == 2) g_rpush(h->cb, h->bp, h->layout, 0, g_dwn, g_dw); }
    else if (h->set0) {
        g_pd[c].n = 0;   // set 0 bound as a set: the last push is no longer what the draws see
        VkDescriptorSet set = set_alloc_e(h->set0, h->slot);
        if (set) { for (uint32_t i = 0; i < h->npre; i++) w[i].dstSet = set;
                   if (h->npre) vk.vkUpdateDescriptorSets(V.dev, h->npre, w, 0, NULL);
                   g_rbind(h->cb, h->bp, h->layout, 0, 1, &set, 0, NULL); }
        else VRED_ONCE("a draw's set 0 not allocated: its descriptors are not bound");
    }
    if (h->fs_own) {
        VkDescriptorSet fs = fs_set_of(h->set_fs, w + h->npre, h->nall - h->npre, h->slot);
        if (fs) g_rbind(h->cb, h->bp, h->layout, VKA_SET_FS, 1, &fs, 0, NULL); else VRED_ONCE("a pixel shader's set not allocated: its descriptors are not bound");
    }
}
#define BA8(n) (((size_t)(n) + 7) & ~(size_t)7)
static void bind_run(const void *a) {   // (the encoder thread: the record's writes, their descriptor infos after them by index)
    const bind_hdr *h = a; const uint32_t n = h->nall;
    VkWriteDescriptorSet *w = (VkWriteDescriptorSet *)((uint8_t *)a + BA8(sizeof *h));
    VkDescriptorBufferInfo *bi = (VkDescriptorBufferInfo *)(w + n); VkDescriptorImageInfo *ii = (VkDescriptorImageInfo *)(bi + n); VkBufferView *bv = (VkBufferView *)(ii + n);
    for (uint32_t k = 0; k < n; k++) {
        if (w[k].pBufferInfo) w[k].pBufferInfo = &bi[k];
        if (w[k].pImageInfo) w[k].pImageInfo = &ii[k];
        if (w[k].pTexelBufferView) w[k].pTexelBufferView = &bv[k];
    }
    static PFN_vkCmdPushDescriptorSetKHR push; static PFN_vkCmdBindDescriptorSets bind;
    if (!push) { vka_enc_real_desc(&push, &bind); if (!push) push = vk.vkCmdPushDescriptorSetKHR; if (!bind) bind = vk.vkCmdBindDescriptorSets; }
    bind_tail(h, w, push, bind);
}
// EglantinePS5: the same record in a compact form (DM_VK_ENC_COMPACT, default 1): per write its type, binding, element and what it points to (a buffer
// range, a sampler / view / layout, or a texel buffer view), 40 bytes instead of a VkWriteDescriptorSet and three info structs (~120): the replay thread copied ~1.2 KB
// into the ring a draw (0.33-0.40 us of its ~3.5 us). The encoder thread makes the Vulkan structs again here
// (cwrite: with writes_t above)
static void bind_run_c(const void *a) {
    const bind_hdr *h = a; const uint32_t n = h->nall;
    const cwrite *c = (const cwrite *)((const uint8_t *)a + BA8(sizeof *h));
    static VkWriteDescriptorSet w[512]; static VkDescriptorBufferInfo bi[512]; static VkDescriptorImageInfo ii[512]; static VkBufferView bv[512];
    for (uint32_t k = 0; k < n && k < 512; k++) {
        w[k] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = c[k].binding, .dstArrayElement = c[k].elem, .descriptorCount = 1, .descriptorType = (VkDescriptorType)c[k].type};
        switch (c[k].kind) {
        case 1: bi[k] = (VkDescriptorBufferInfo){(VkBuffer)(uintptr_t)c[k].a, c[k].b, c[k].c}; w[k].pBufferInfo = &bi[k]; break;
        case 2: ii[k] = (VkDescriptorImageInfo){(VkSampler)(uintptr_t)c[k].a, (VkImageView)(uintptr_t)c[k].b, (VkImageLayout)c[k].c}; w[k].pImageInfo = &ii[k]; break;
        case 3: bv[k] = (VkBufferView)(uintptr_t)c[k].a; w[k].pTexelBufferView = &bv[k]; break;
        default: break;
        }
    }
    static PFN_vkCmdPushDescriptorSetKHR push; static PFN_vkCmdBindDescriptorSets bind;
    if (!push) { vka_enc_real_desc(&push, &bind); if (!push) push = vk.vkCmdPushDescriptorSetKHR; if (!bind) bind = vk.vkCmdBindDescriptorSets; }
    bind_tail(h, w, push, bind);
}
static int enc_compact_on(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_ENC_COMPACT", 1) != 0; return on; }
// EglantinePS5: g_cw's n writes as Vulkan's structs in g_w, as bind_run_c makes them (the encoder stopped while a draw's compact writes were made)
static void cw_unpack(size_t n) {
    for (size_t k = 0; k < n && k < 512; k++) {
        const cwrite *c = &g_cw[k];
        g_w.w[k] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = c->binding, .dstArrayElement = c->elem, .descriptorCount = 1, .descriptorType = (VkDescriptorType)c->type};
        switch (c->kind) {
        case 1: g_w.bi[k] = (VkDescriptorBufferInfo){(VkBuffer)(uintptr_t)c->a, c->b, c->c}; g_w.w[k].pBufferInfo = &g_w.bi[k]; break;
        case 2: g_w.ii[k] = (VkDescriptorImageInfo){(VkSampler)(uintptr_t)c->a, (VkImageView)(uintptr_t)c->b, (VkImageLayout)c->c}; g_w.w[k].pImageInfo = &g_w.ii[k]; break;
        case 3: g_w.bv[k] = (VkBufferView)(uintptr_t)c->a; g_w.w[k].pTexelBufferView = &g_w.bv[k]; break;
        default: break;
        }
    }
}
// EglantinePS5 (DM_VK_DESC_TMPL): bind_tail from the templates' payloads (p0: set 0's, th->b0 bytes; pf: the pixel shader set's, th->bf bytes): set 0 pushed with its
// template (skipped when the payload is the last push's, push_same_t) or allocated and updated with it, the pixel shader's set from the slot's cache by the payload's
// bytes (fs_set_of_t). vkCmdPushDescriptorSetWithTemplateKHR is the driver's own (the encoder does not hook it, vka.h): called by the thread that records the command
// buffer, the encoder here (bind_run_t), the replay thread when the encoder stopped meanwhile
static void bind_tail_t(const bind_thdr *th, const vka_dslot *p0, const vka_dslot *pf, PFN_vkCmdPushDescriptorSetKHR g_rpush, PFN_vkCmdBindDescriptorSets g_rbind) {
    const bind_hdr *h = &th->h; const int c = h->bp == VK_PIPELINE_BIND_POINT_COMPUTE;
    if (h->push) { if (th->t0 && th->b0) { const int ps = push_same_t(c, h->layout, th->t0, p0, th->b0, g_rpush != NULL);
                                           if (ps == 0) vk.vkCmdPushDescriptorSetWithTemplateKHR(h->cb, th->t0->t, h->layout, 0, p0);
                                           else if (ps == 2) g_rpush(h->cb, h->bp, h->layout, 0, g_dwtn, g_dwt); } }   // (DM_VK_PUSH_DELTA_T: the slots that changed)
    else if (h->set0) {
        g_pd[c].n = 0;   // set 0 bound as a set: the last push is no longer what the draws see
        VkDescriptorSet set = set_alloc_e(h->set0, h->slot);
        if (set) { if (th->t0 && th->b0) vk.vkUpdateDescriptorSetWithTemplate(V.dev, set, th->t0->t, p0);
                   g_rbind(h->cb, h->bp, h->layout, 0, 1, &set, 0, NULL); }
        else VRED_ONCE("a draw's set 0 not allocated: its descriptors are not bound");
    }
    if (h->fs_own) {
        VkDescriptorSet fs = fs_set_of_t(h->set_fs, th->tf, pf, th->bf, h->slot);
        if (fs) g_rbind(h->cb, h->bp, h->layout, VKA_SET_FS, 1, &fs, 0, NULL); else VRED_ONCE("a pixel shader's set not allocated: its descriptors are not bound");
    }
}
static void bind_run_t(const void *a) {   // (the encoder thread: the record's header, set 0's payload after it, then the pixel shader set's)
    const bind_thdr *th = a;
    const vka_dslot *p0 = (const vka_dslot *)((const uint8_t *)a + BA8(sizeof *th)), *pf = (const vka_dslot *)((const uint8_t *)p0 + th->b0);
    static PFN_vkCmdPushDescriptorSetKHR push; static PFN_vkCmdBindDescriptorSets bind;   // (the driver's own: vk.*'s go through the ring on the replay thread)
    if (!bind) { vka_enc_real_desc(&push, &bind); if (!push) push = vk.vkCmdPushDescriptorSetKHR; if (!bind) bind = vk.vkCmdBindDescriptorSets; }
    bind_tail_t(th, p0, pf, push, bind);
}
static int desc_tmpl_on(void) { return VKA_ENV("DM_VK_DESC_TMPL", 1) != 0; }
// A template's payload before a draw's writes (made at its first use, kept with it): null descriptors (robustness2's nullDescriptor: a buffer {VK_NULL_HANDLE, 0,
// VK_WHOLE_SIZE}, an image view or texel buffer view VK_NULL_HANDLE) and the default sampler where the descriptor has one (a combined image sampler's may not be
// null), as stage_writes writes an unbound slot. NULL: no memory, or a template without descriptors.
// (EglantinePS5: the templates are every draw instance's, the workers' too: made by the first thread that takes it, published with a compare-and-swap; a thread that
// lost the race frees its copy and takes the winner's, which is the same bytes)
static const vka_dslot *tm_dflt(vka_dtmpl *t) {
    vka_dslot *had = __atomic_load_n(&t->dflt, __ATOMIC_ACQUIRE);
    if (had || !t->nslot) return had;
    vka_dslot *d = calloc(t->nslot, sizeof *d); if (!d) return NULL;
    for (uint32_t b = 0; b < t->nb; b++) for (uint32_t e = 0; e < t->map[b].count && t->map[b].base + e < t->nslot; e++) {
        vka_dslot *s = &d[t->map[b].base + e];
        switch (t->map[b].type) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: s->c = VK_WHOLE_SIZE; break;
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: case VK_DESCRIPTOR_TYPE_SAMPLER: s->a = (uint64_t)(uintptr_t)vka_samp_default(); s->c = VK_IMAGE_LAYOUT_GENERAL; break;
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: s->c = VK_IMAGE_LAYOUT_GENERAL; break;
        default: break;
        }
    }
    vka_dslot *none = NULL;
    if (!__atomic_compare_exchange_n(&t->dflt, &none, d, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { free(d); return none; }
    return d;
}
// The draw's payloads (g_tp: set 0's, then the pixel shader set's) as tm_dflt has them, before its writes (stage_writes, tm_slot), when its layout has the templates;
// t0 / tf: set 0's and the pixel shader set's (NULL where the layout has no such set). 0: the writes' path (g_cw)
static int tm_begin(const vka_layout *lay, int fs_own, vka_dtmpl **t0, vka_dtmpl **tf) {
    if (!V.null_desc || !desc_tmpl_on()) return 0;
    *t0 = lay->set0 ? lay->t0 : NULL; *tf = fs_own ? lay->tfs : NULL;
    if ((lay->set0 && !*t0) || (fs_own && !*tf) || (*t0 && (*t0)->push != (lay->push != 0))) return 0;
    const vka_dslot *d;
    if (*t0 && (*t0)->nslot) { if (!(d = tm_dflt(*t0))) return 0; memcpy(g_tp[0], d, (*t0)->bytes); }
    if (*tf && (*tf)->nslot) { if (!(d = tm_dflt(*tf))) return 0; memcpy(g_tp[1], d, (*tf)->bytes); }
    return 1;
}
static void pd_forget_run(const void *a) { (void)a; g_pd[0].n = g_pd[1].n = 0; }
#ifdef VKA_NO_ENC   // EglantinePS5: an instance that records on a thread of its own (vka_draw_i1.c, a worker's command buffer): never through the encoder's ring
static int enc_bind_on(void) { return 0; }
#else
static int enc_bind_on(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_ENC_BIND", 1) != 0; return on; }
#endif
// One stage's descriptor writes, appended to g_w. 0 = the draw cannot run (logged)
static int stage_bind(const vka_dstate *d, vka_shader *const sh[VKA_NSTAGE], int st, c0_at *c0, int *any_pool) {
    vka_shader *s = sh[st]; if (!s) return 1;
    if (st == 1 && d->rast_discard) return 1;   // no fragments: its stage's records are not read (the layout keeps them unwritten: partially bound is not needed for push descriptors)
    int n = g_wk.n[st];
    if (n < 0) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 16) VRED("shader %016llx: %s; skipped", (unsigned long long)s->key, g_wk.why[st]); return 0; }
    *any_pool |= g_wk.pool[st];
    // (EglantinePS5: such a shader indexes the host tables with the game's own IDs, so with a second pool bound it reads the first pool's entries)
    if (g_wk.pool[st] && (d->b.tex_base || d->b.samp_base))
        VRED_ONCE("shader %016llx reads the descriptor pools itself with pools numbered from %d / %d bound: it reads the first pools' entries", (unsigned long long)sh[st]->key, d->b.tex_base, d->b.samp_base);
    return stage_writes(d, st, s, g_wk.r[st], n, g_wk.pool[st], st == 5 ? c0 : NULL, g_wk.tk[st]);
}
#ifdef VKA_NO_ENC
// EglantinePS5: the address lookups' cache outside TLS (vka_mem.c vka_mem_rec_thread) for the thread that records with this instance: noted at its first draw on it
// (the replay thread starts the instances' submissions unless DM_VK_PW_LAZY, so vka_draw_sub_begin is not the worker's thread). A worker's lookups (~10 a draw) went
// through its thread-local cache, an emulated TLS access each on the PS5
static void rec_thread_note(void) {
    static pthread_t tp; static int have;
    const pthread_t t = pthread_self();
    if (have && pthread_equal(t, tp)) return;
    tp = t; have = 1;
    void vka_mem_rec_thread(void); vka_mem_rec_thread();
}
#endif
// EglantinePS5 (vka.h VKA_A_*): the draw's parts named for the stall watchdog (a tag each, no time)
// EglantinePS5 (DM_VK_ACT_CACHE, read once, default 1; 0: vka.h's vka_act_set reads it at each tag): whether this thread is the replay thread (vka_hitch_rp, a
// __thread variable: on the console each read is a call of __emutls_get_address) read once at vka_draw's and vka_dispatch's start (act_begin) into g_act_rp, and the
// tags below take it from there: ~8 reads a draw before (resolve's five stages, the binding step, the state shaders' and the pipeline lookup's tags; the DM_VK_PAR
// workers' instances read it as well, to find 0). __emutls_get_address was ~1.5 % of the replay thread in a 2P race-start profile (bench-dp1-2p). Everything from here
// on is reached from vka_draw and vka_dispatch only, after act_begin; the same tags are set (a thread's vka_hitch_rp is set once, at its start: vka_worker.c)
static int g_act_rp = -1;   // (-1: not read, vka_act_set's own read)
static int act_cache_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_ACT_CACHE", 1) != 0; return v; }
static inline void act_begin(void) { g_act_rp = act_cache_on() ? vka_hitch_rp != 0 : -1; g_lc = lc_draw_on() ? vka_mem_lc() : NULL; }   // (and DM_VK_LC_DRAW's g_lc)
static inline int act_set_c(int a) {
    if (g_act_rp < 0) return vka_act_set(a);
    if (!g_act_rp) return -1;
    const int p = (int)atomic_load_explicit(&vka_rp_act, memory_order_relaxed); atomic_store_explicit(&vka_rp_act, (uint32_t)a, memory_order_relaxed); return p;   // (as vka_act_set)
}
#define vka_act_set(a) act_set_c(a)
static int bind_sets_(const vka_dstate *d, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, VkPipelineBindPoint bp, c0_at *c0);
static int bind_sets(const vka_dstate *d, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, VkPipelineBindPoint bp, c0_at *c0) {
    const int pa = vka_act_set(VKA_A_BIND); const int r = bind_sets_(d, sh, lay, bp, c0); vka_act_back(pa); return r;
}
static int bind_sets_(const vka_dstate *d, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, VkPipelineBindPoint bp, c0_at *c0) {
#ifdef VKA_NO_ENC
    rec_thread_note();
#endif
    g_w.n = 0;
    g_cw_on = enc_bind_on() && enc_compact_on() && vka_enc_on();   // (EglantinePS5: the encoder takes the compact record: the writes are made in its form, stage_writes)
    if (vka_scale_on()) memset(&g_scale_push, 0, sizeof g_scale_push);
    int any_pool = 0;
    const int fs_own = bp == VK_PIPELINE_BIND_POINT_GRAPHICS && lay->set_fs;   // (Lichii: the pixel shader's writes go to its own set, after the others)
    vka_dtmpl *t0 = NULL, *tf = NULL;   // EglantinePS5 (DM_VK_DESC_TMPL): the writes made in the templates' payloads (set 0's first, the pixel shader set's below)
#ifdef VKA_NO_ENC   // (EglantinePS5: a worker's instance binds from the payloads itself, bind_tail_t below; DM_VK_DESC_TMPL=0: by writes, as before. Not into the encoder's
                    // command buffer (DM_VK_PAR=1: the instance records on the replay thread into its command buffer): the template push is not hooked, so by writes there)
    g_tm = !vka_enc_mine(g_cb) && tm_begin(lay, fs_own, &t0, &tf); g_tcur = t0; g_tpay = g_tp[0];
#else
    g_tm = g_cw_on && tm_begin(lay, fs_own, &t0, &tf); g_tcur = t0; g_tpay = g_tp[0];
#endif
    uint64_t t1_ = g_pn ? cntvct() : 0;
    for (int st = 0; st < VKA_NSTAGE; st++) if (!(fs_own && st == 1) && !stage_bind(d, sh, st, c0, &any_pool)) return 0;
    if (g_pn) g_ps[1] += cntvct() - t1_;
    if (sh[2] && sh[2]->gs_fx > 0 && bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {   // the claim words, zeroed (vka_spv_gs_claim); bound also when the draw takes no claim (the layout has them)
        if (g_w.n == 512) { VRED_ONCE("more than 512 descriptors in one draw"); return 0; }
        const int one = vka_gs_one();   // (EglantinePS5, DM_VK_GS_ONE: word 0 is 1 for a draw without a claim, the claims are the words after it)
        VkDeviceSize n = 4 * ((VkDeviceSize)(g_claim_words ? g_claim_words : 1) + (one ? 1 : 0)); vka_span cs;
        if (!vka_scratch(n, V.sb_align, &cs)) return 0;
        memset(cs.ptr, VKA_ENV("DM_VK_GS_NOWRITE", 0) ? 0xff : 0, (size_t)n);   // (DM_VK_GS_NOWRITE, diagnosis: every primitive reads as claimed already)
        if (one) { const uint32_t w0 = g_claim_words == 0; memcpy(cs.ptr, &w0, 4); }
        uint32_t k = g_w.n++;
        if (g_tm) *tm_slot(VKA_GS_CLAIM_BINDING, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) = (vka_dslot){(uint64_t)(uintptr_t)cs.buf, cs.off, n};
        else if (g_cw_on) g_cw[k] = (cwrite){(uint32_t)VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VKA_GS_CLAIM_BINDING, 0, 1, (uint64_t)(uintptr_t)cs.buf, cs.off, n};
        else { g_w.bi[k] = (VkDescriptorBufferInfo){cs.buf, cs.off, n};
               g_w.w[k] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = VKA_GS_CLAIM_BINDING, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &g_w.bi[k]}; }
    }
    const uint32_t npre = g_w.n;
    if (fs_own) { g_tcur = tf; g_tpay = g_tp[1]; }   // (EglantinePS5: the pixel shader's writes, in its set's payload)
    if (fs_own && !stage_bind(d, sh, 1, c0, &any_pool)) return 0;
    const uint32_t nall = g_w.n;
    g_w.n = npre;   // set 0: the writes before the pixel shader's
    uint64_t t2_ = g_pn ? cntvct() : 0;
    {   // EglantinePS5: the binding step (bind_tail), on the encoder thread while it records
        const bind_hdr h = {bp, lay->layout, lay->set0, lay->set_fs, npre, nall, (uint32_t)g_slot, (uint8_t)(lay->push != 0), (uint8_t)fs_own, g_cb};
        const size_t n = nall, bytes = BA8(sizeof h) + n * (sizeof(VkWriteDescriptorSet) + sizeof(VkDescriptorBufferInfo) + sizeof(VkDescriptorImageInfo) + sizeof(VkBufferView));
        uint8_t *p = NULL;
        if (g_tm) {   // EglantinePS5 (DM_VK_DESC_TMPL): the templates' payloads stage_writes made, bound by bind_tail_t
            const bind_thdr th = {h, t0, tf, t0 ? t0->bytes : 0, tf ? tf->bytes : 0};
            if (enc_bind_on() && (p = vka_enc_call_begin(bind_run_t, BA8(sizeof th) + th.b0 + th.bf))) {   // (never in a worker's instance: enc_bind_on 0)
                memcpy(p, &th, sizeof th); memcpy(p + BA8(sizeof th), g_tp[0], th.b0); memcpy(p + BA8(sizeof th) + th.b0, g_tp[1], th.bf);
                vka_enc_call_end();
            } else bind_tail_t(&th, g_tp[0], g_tp[1], vk.vkCmdPushDescriptorSetKHR, vk.vkCmdBindDescriptorSets);   // (the encoder stopped meanwhile, or a worker's instance: bound here, the calls direct)
            g_tm_draws++;
        } else {
            g_tm_fb++;
            if (g_cw_on && !(p = vka_enc_call_begin(bind_run_c, BA8(sizeof h) + n * sizeof(cwrite)))) cw_unpack(n);   // (the encoder stopped meanwhile: Vulkan's structs, bound below)
            if (p) {   // (EglantinePS5: the writes stage_writes made in the compact form)
                memcpy(p, &h, sizeof h); memcpy(p + BA8(sizeof h), g_cw, n * sizeof *g_cw);
                vka_enc_call_end();
            } else if (!g_cw_on && enc_bind_on() && enc_compact_on() && (p = vka_enc_call_begin(bind_run_c, BA8(sizeof h) + n * sizeof(cwrite)))) {   // (EglantinePS5: compact, bind_run_c)
                memcpy(p, &h, sizeof h); cwrite *c = (cwrite *)(p + BA8(sizeof h));
                for (size_t k = 0; k < n; k++) {
                    const VkWriteDescriptorSet *w = &g_w.w[k];
                    c[k] = (cwrite){(uint32_t)w->descriptorType, w->dstBinding, w->dstArrayElement, 0, 0, 0, 0};
                    if (w->pBufferInfo) { c[k].kind = 1; c[k].a = (uint64_t)(uintptr_t)w->pBufferInfo->buffer; c[k].b = w->pBufferInfo->offset; c[k].c = w->pBufferInfo->range; }
                    else if (w->pImageInfo) { c[k].kind = 2; c[k].a = (uint64_t)(uintptr_t)w->pImageInfo->sampler; c[k].b = (uint64_t)(uintptr_t)w->pImageInfo->imageView; c[k].c = (uint64_t)w->pImageInfo->imageLayout; }
                    else if (w->pTexelBufferView) { c[k].kind = 3; c[k].a = (uint64_t)(uintptr_t)*w->pTexelBufferView; }
                }
                vka_enc_call_end();
            } else if ((p = enc_bind_on() ? vka_enc_call_begin(bind_run, bytes) : NULL)) {
                memcpy(p, &h, sizeof h); uint8_t *q = p + BA8(sizeof h);
                memcpy(q, g_w.w, n * sizeof *g_w.w); q += n * sizeof *g_w.w;
                memcpy(q, g_w.bi, n * sizeof *g_w.bi); q += n * sizeof *g_w.bi;
                memcpy(q, g_w.ii, n * sizeof *g_w.ii); q += n * sizeof *g_w.ii;
                memcpy(q, g_w.bv, n * sizeof *g_w.bv);
                vka_enc_call_end();
            } else bind_tail(&h, g_w.w, vk.vkCmdPushDescriptorSetKHR, vk.vkCmdBindDescriptorSets);
        }
    }
    g_w.n = nall;
    if (g_pn) g_ps[2] += cntvct() - t2_;
    if (any_pool && bp == VK_PIPELINE_BIND_POINT_COMPUTE && vka_tex_lazy_pending()) vka_tex_lazy_make(g_cb);   // (Lichii: as make_images does for draws; no pass is open)
    if (any_pool) vka_tex_pool_read();   // (EglantinePS5, DM_VK_EVICT_POOL_GUARD: the pool read by index now)
    if (any_pool) { VkDescriptorSet ps = vka_bindless_set(); if (ps) vk.vkCmdBindDescriptorSets(g_cb, bp, lay->layout, 1, 1, &ps, 0, NULL); else VRED_ONCE("a shader reads the texture pool and there is no pool set"); }
    if (vka_scale_on()) {   // the render scale's push constants (Lichii's RescalingLayout): every layout has them while it scales (vka_pso.c pipe_layout)
        g_scale_push.down = bp == VK_PIPELINE_BIND_POINT_GRAPHICS && R.scaled ? (float)(1u << vka_scale_shift) / (float)vka_scale_up : 1.0f;
        if (!g_scale_pushed.valid || memcmp(&g_scale_pushed.p, &g_scale_push, sizeof g_scale_push)) {
            vk.vkCmdPushConstants(g_cb, lay->layout, VK_SHADER_STAGE_ALL, 0, sizeof g_scale_push, &g_scale_push);
            g_scale_pushed.p = g_scale_push; g_scale_pushed.valid = 1;
        }
    }
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {   // the render area, for shaders that read it in place of the console's blit parameters (Lichii's BlitConstantsPass)
        int area = 0;
        for (int st = 0; st < VKA_NSTAGE; st++) if (sh[st] && (sh[st]->e->flags & VKA_F_RENDER_AREA)) area = 1;
        float a[3] = {(float)R.own.width, (float)R.own.height, 0};
        if (area && (!g_area_pushed.valid || memcmp(g_area_pushed.a, a, sizeof a))) {
            vk.vkCmdPushConstants(g_cb, lay->layout, VK_SHADER_STAGE_ALL, NVN_DIRECT_RENDER_AREA_OFFSET, sizeof a, a);
            memcpy(g_area_pushed.a, a, sizeof a); g_area_pushed.valid = 1;
        }
    }
    return 1;
}
// Images first used by a draw (from the walk, walk_all), or remade with storage use (vka_tex.c img_storage_upgrade): dry = only whether there is one
static int make_images(const vka_dstate *d, vka_shader *const sh[VKA_NSTAGE], int dry) {
    (void)d; int any = 0;
    // EglantinePS5 (DM_VK_TEX_PREP, vka_tex.c vka_tex_prep_ids): the draw's new sampled textures first, their ASTC storage read and scanned together on the upload
    // helpers; the loop below then makes their images one by one as before, each taking what was read for it. Only here (the draws with an image to make: the dry pass
    // before found one), so a draw with none checks its bindings once, as before
    if (!dry && vka_tex_prep_on()) {
        int ids[64], nid = 0;
        for (int st = 0; st < VKA_NSTAGE && nid < 64; st++) {
            if (!sh[st]) continue;
            const vka_res *r = g_wk.r[st];
            for (int i = 0; i < g_wk.n[st] && nid < 64; i++) if (r[i].what == VKA_R_TEX && r[i].tid && vka_tex_id_pending_rec_t(r[i].tid, r[i].dim, NULL)) {
                int k = 0; while (k < nid && ids[k] != r[i].tid) k++;
                if (k == nid) ids[nid++] = r[i].tid; }
        }
        if (nid >= 2) vka_tex_prep_ids(ids, nid, g_cb);
    }
    for (int st = 0; st < VKA_NSTAGE; st++) {
        if (!sh[st]) continue;
        const vka_res *r = g_wk.r[st];
        for (int i = 0; i < g_wk.n[st]; i++) if ((r[i].what == VKA_R_TEX || r[i].what == VKA_R_IMG) && r[i].tid
                                                 && (vka_tex_id_pending_rec_t(r[i].tid, r[i].dim, &g_wk.tk[st][i]) || (r[i].what == VKA_R_IMG && vka_tex_id_storage_pending(r[i].tid)))) {   // (an image remade with storage use copies its content: outside the pass)
            any = 1; if (dry) return 1;
            vka_tex_id_view(r[i].tid, g_cb, r[i].dim, r[i].what != VKA_R_IMG ? 0 : r[i].flags & DMSH_VK_BF_RW ? 1 : 2, NULL);   // (2: an image the shader only reads, DM_VK_LINEAR_RO)
        }
        if (g_wk.pool[st] && vka_tex_lazy_pending()) { any = 1; if (dry) return 1; vka_tex_lazy_make(g_cb); }   // (Lichii: the pool read by index: every ID's image first)
    }
    if (!dry) vka_tex_prep_end();   // (EglantinePS5, DM_VK_TEX_PREP: what no image took is dropped)
    else if (g_dpf & 8) for (int st = 0; st < VKA_NSTAGE; st++) if (sh[st] && (g_dpf_chg >> st & 1) && g_wk.n[st] > 0) dpf_ims(g_wk.tk[st], g_wk.r[st], g_wk.n[st]);   // (DM_VK_DRAW_PF: no image to make)
    return any;
}

// The draw writes memory: a storage buffer or image it writes, raw global stores (their write log), a geometry shader's claimed writes (from the walk, walk_all)
static int draw_writes(vka_shader *const sh[VKA_NSTAGE], const vka_dstate *d) {
    if (sh[2] && sh[2]->gs_fx > 0) return 1;
    for (int st = 0; st < VKA_NSTAGE; st++) {
        if (!sh[st] || (st == 1 && d->rast_discard)) continue;
        const vka_res *r = g_wk.r[st];
        for (int i = 0; i < g_wk.n[st]; i++) if ((r[i].flags & DMSH_VK_BF_RW) || r[i].what == VKA_R_IMG || r[i].what == VKA_R_GMEM_LOG) return 1;
    }
    return 0;
}
// EglantinePS5 (DM_VK_EMPTY_SC_WRITES, live, default 1; 0: such a draw is left out, as before): whether a draw whose scissor is empty is made all the same, as a stage
// before the pixel stage writes memory: the scissor test takes pixels away, not vertices. (Made while looking for an older sports game's GPU hang, which it was not: run
// sp424a has no such draw; see DM_VK_KEEP_WRITES)
static int empty_sc_runs(vka_shader *const sh[VKA_NSTAGE], int64_t count, const p_scissor *sc) {
    int w = sh[2] && sh[2]->gs_fx > 0;
    for (int st = 0; st < VKA_NSTAGE && !w; st++) {
        if (!sh[st] || st == 1) continue;
        const vka_res *r = g_wk.r[st];
        for (int i = 0; i < g_wk.n[st]; i++) if ((r[i].flags & DMSH_VK_BF_RW) || r[i].what == VKA_R_IMG || r[i].what == VKA_R_GMEM_LOG) { w = 1; break; }
    }
    if (!w) return 0;
    const int run = VKA_ENV("DM_VK_EMPTY_SC_WRITES", 1) != 0;
    static _Atomic uint32_t n; const uint32_t k = atomic_fetch_add_explicit(&n, 1, memory_order_relaxed) + 1;
    if (k <= 8 || !(k & (k - 1))) VLOG("a draw that writes memory before the pixel stage has an empty scissor (%d %d %d %d): vs %016llx, count %lld, frame %llu: %s (DM_VK_EMPTY_SC_WRITES=%d; %u so far)", sc->x, sc->y, sc->w, sc->h,
                                       sh[0] ? (unsigned long long)sh[0]->key : 0ull, (long long)count, (unsigned long long)vka_job_frame(), run ? "made" : "left out", run, k);
    return run;
}
// After a game barrier taken inside the pass (vka_rp_game_barrier): this draw needs the pass ended first when it writes memory (earlier draws of the pass may read what it
// overwrites), reads the texture pool directly (any texture, the pass's targets among them), or samples a texture whose image the pass draws into
static int bar_hazard(vka_shader *const sh[VKA_NSTAGE], const vka_dstate *d) {
    if (draw_writes(sh, d)) return 1;
    for (int st = 0; st < VKA_NSTAGE; st++) {
        if (!sh[st] || (st == 1 && d->rast_discard)) continue;
        if (g_wk.pool[st] || g_wk.n[st] < 0) return 1;
        const vka_res *r = g_wk.r[st];
        // (EglantinePS5: from the binding's memo entry while it holds, vka_tex_id_in_pass_rec: was the table lock for every texture binding of every draw checked)
        for (int i = 0; i < g_wk.n[st]; i++) if ((r[i].what == VKA_R_TEX || r[i].what == VKA_R_TBUF) && r[i].tid && vka_tex_id_in_pass_rec(r[i].tid, r[i].dim)) return 1;
    }
    return 0;
}

// EglantinePS5 (DM_VK_FB_LOOP, above rp_begin): the open pass's colour attachments this draw samples at the level and layers it draws into, as bits of R.cim's index. Every
// draw of a pass with colour targets asks: a pointer compare per texture binding, by the image make_images' lookup just found (vka_tref); the view is looked at for a match only
static int fb_loop_able(void) { static int v = -1; if (v < 0) v = vka_dev_ext(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME); return v; }
static uint32_t fb_loop_find(vka_shader *const sh[VKA_NSTAGE]) {
    uint32_t set = 0;
    for (int st = 0; st < VKA_NSTAGE; st++) {
        if (!sh[st]) continue;
        const vka_res *r = g_wk.r[st]; const vka_tref *tk = g_wk.tk[st];
        for (int i = 0; i < g_wk.n[st]; i++) {
            if (r[i].what != VKA_R_TEX || !r[i].tid) continue;
            for (int c = 0; c < R.nci; c++)
                if ((!tk[i].ok || tk[i].im == R.cim[c]) && !(set >> c & 1) && !(R.cim[c]->depth > 1) && vka_tex_id_reads_level(r[i].tid, R.cim[c], R.clv[c], R.cl0[c], R.cnc[c])) {
                    set |= 1u << c;
                    // (one line per shader, for the first 16 of them)
                    static _Atomic uint64_t said[16]; int k = 0;
                    if (!(R.floop >> c & 1)) for (; k < 16; k++) { uint64_t was = 0; if (atomic_compare_exchange_strong(&said[k], &was, (uint64_t)sh[st]->key)) break; if (was == (uint64_t)sh[st]->key) k = 16; }
                    if (!(R.floop >> c & 1) && k < 16)
                        VLOG("feedback loop: shader %016llx binding %u samples the target it draws into (serial %llu %ux%u format %#x, level %u layer %u+%u): the pass runs in the feedback loop layout (DM_VK_FB_LOOP)",
                             (unsigned long long)sh[st]->key, r[i].binding, (unsigned long long)R.cim[c]->serial, R.cim[c]->w, R.cim[c]->h, R.cim[c]->d.format, R.clv[c], R.cl0[c], R.cnc[c]);
                }
        }
    }
    return set;
}

// ---------- Draws ----------
// A program's shaders by its serial (a program that gets new shaders gets a new serial, hle_nvn.c), remembered for the draws after: the shader table's lock and lookup
// were taken once per stage of every draw
static struct { uint64_t serial; vka_progsh ps; } g_pm[64];
// EglantinePS5 (DM_VK_PROG_MEMO_WAYS, read once, default 1; 0: g_pm above, 64 entries by serial): the same memo, 512 entries in sets of four by the serial's hash. The
// race's draws bind a few hundred programs a frame, so 64 direct-mapped entries missed ~1,300 times a frame (the hitch line's "programs with nothing to translate
// and no job", ~0.35 us each: 2 % of the replay thread, ~1 % of each DM_VK_PAR worker), each taking the slow path (the shaders-ahead check, the shader table's lock
// and lookup) to find the same shaders. A set keeps one program's variants side by side (its shaders for another vertex input or depth mode: vka_progsh_current
// picks the one that fits). An entry is found and taken as g_pm's: its serial, and its shaders current
enum { PMW_SETS = 128, PMW_WAYS = 4 };
static struct { uint64_t serial; vka_progsh ps; } g_pmw[PMW_SETS * PMW_WAYS];
static uint8_t g_pmw_rr[PMW_SETS];
static int pmw_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_PROG_MEMO_WAYS", 1) != 0; return v; }
static inline unsigned pmw_set(uint64_t sr) { return (unsigned)((sr * 0x9E3779B97F4A7C15ull) >> 57); }   // (PMW_SETS = 128: seven bits)
// EglantinePS5 (DM_VK_SHADER_AHEAD): the programs vka_prog_shaders resolved, by serial, with what vka_progsh_current reads: one found here fits (as the shader table's
// entry would) and has nothing to translate, so its jobs are not looked for (nvn_recompile_ahead.inc vka_sa_claim: a few table lookups a stage)
static struct { uint64_t serial, vin_types; uint8_t depth, gs_in; } g_sam[4096];
static int sa_wanted(const prog_t *p) {
    if (!p->serial || !vka_sa_on()) return 0;
    const typeof(g_sam[0]) *m = &g_sam[(p->serial * 0x9E3779B97F4A7C15ull) >> 52];
    if (m->serial != p->serial) return 1;
    vka_progsh t; memset(&t, 0, sizeof t); t.vin_types = m->vin_types; t.depth = m->depth; t.gs_in = m->gs_in;
    return !vka_progsh_current(&t);
}
static void sa_resolved(const prog_t *p, const vka_progsh *ps) {
    typeof(g_sam[0]) *m = &g_sam[(p->serial * 0x9E3779B97F4A7C15ull) >> 52];
    m->serial = p->serial; m->vin_types = ps->vin_types; m->depth = ps->depth; m->gs_in = ps->gs_in;
    vka_sa_met(p->serial);
}
static int g_sa_skip;   // (EglantinePS5, DM_VK_SHADER_ASYNC) resolve answered 0 for a draw whose shaders are being translated on the workers: skipped without a line
// EglantinePS5 (nvn_recompile_ahead.inc): the stages a program's draw has to translate itself made at once, on the workers and this thread (DM_VK_SHADER_AHEAD_PAR);
// where resolve's time goes besides the counted parts (the hitch report's "resolve" line)
int vka_sa_par(const prog_t *p, const uint64_t *excl, int nexcl);
void vka_sa_resolve_note(int worker, uint64_t all_ns, uint64_t claim_ns, uint64_t untimed_ns, int untimed, uint64_t look_ns, uint64_t par_ns, uint64_t shaders_ns, uint64_t rel_ns);
static int resolve_(const prog_t *p, int st, vka_shader **out, unsigned *bad, vka_progsh *pso, int *got);
// EglantinePS5 (DM_VK_RESOLVE_ONCE, read once, default 1; 0: every stage resolved on its own, as before): within one draw or dispatch, a stage whose program is the
// one an earlier stage resolved takes that resolve's shaders (g_rl), and a stage without a program is answered before the tag. NVN binds a program for its stages
// together (vertex and pixel), and vka_draw resolved each of the five stages of every draw: each time the tag, the program memo's line and vka_progsh_current (the state
// shaders' __thread state read twice, __emutls_get_address). The answer cannot differ within the draw: what vka_progsh_current reads is the draw's state (vka_rc_draw,
// before the stages), and the second call found the entry the first one left in g_pm (its serial, its shaders as current) and took it. g_rl is forgotten at each
// vka_draw's and vka_dispatch's start; it is kept only after resolve_ reached its shaders (not after a skip, DM_VK_SHADER_ASYNC, or a failure)
static struct { const prog_t *p; uint64_t serial; vka_progsh ps; } g_rl;
static int resolve_once_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_RESOLVE_ONCE", 1) != 0; return v; }
static int resolve(const prog_t *p, int st, vka_shader **out, unsigned *bad) {   // (EglantinePS5: tagged, vka.h VKA_A_RESOLVE)
    const int once = resolve_once_on();
    if (once) {
        if (!p) { *out = NULL; return 1; }
        if (g_rl.p == p && g_rl.serial == p->serial) {   // (as resolve_'s end with g_rl's shaders)
            *out = NULL;
            if (g_rl.ps.bad & (1u << st | VKA_BAD_MISSING)) { *bad |= 1u << st; return 1; }
            *out = g_rl.ps.sh[st]; return 1;
        }
    }
    vka_progsh ps; int got = 0;
    const int pa = vka_act_set(VKA_A_RESOLVE); const int r = resolve_(p, st, out, bad, once ? &ps : NULL, &got); vka_act_back(pa);
    if (once && r && got) { g_rl.p = p; g_rl.serial = p->serial; g_rl.ps = ps; }
    return r;
}
static int resolve_(const prog_t *p, int st, vka_shader **out, unsigned *bad, vka_progsh *pso, int *got) {
    *out = NULL; if (!p) return 1;
    vka_progsh ps;
    uint64_t sr = p->serial; typeof(g_pm[0]) *m = &g_pm[(sr ^ sr >> 6) & 63];
    const int ways = pmw_on(); int hit = 0;
    if (ways) { if (sr) { typeof(g_pmw[0]) *w = &g_pmw[pmw_set(sr) * PMW_WAYS];
                          for (int i = 0; i < PMW_WAYS; i++) if (w[i].serial == sr && vka_progsh_current(&w[i].ps)) { ps = w[i].ps; hit = 1; break; } } }
    else if (sr && m->serial == sr && vka_progsh_current(&m->ps)) { ps = m->ps; hit = 1; }
    if (!hit) {   // (EglantinePS5: timed for the hitch report, vka.h VKA_H_TRANSLATE: a shader new to this run is translated or made here)
        const uint64_t h0 = vka_hitch_begin(), r0 = now_ns();
        uint64_t claim_ns = 0, look_ns = 0, par_ns = 0, rel_ns = 0;   // (EglantinePS5, claim-cost: resolve's parts for the hitch report, vka_sa_resolve_note)
        // (EglantinePS5, DM_VK_SHADER_AHEAD: the program's stages translated ahead taken first; a stage left to translate here starts the look-ahead over the rest
        // of the walk, the main instance's on the replay thread only, so the later draws' new stages translate on the workers while this one translates here)
        const int sa = sa_wanted(p);
        int need = 0;
        uint64_t ex[6]; int nex = 0;
        if (sa) {
            need = vka_sa_claim(p, ex, &nex);
            claim_ns = now_ns() - r0;
#if VKA_BGEN_INST == 0
            if (need || vka_sa_more(0)) { const uint64_t l0 = now_ns(); vka_exec_lookahead(ex, nex); look_ns = now_ns() - l0; }   // (also once a look-ahead that found no room has room again: DM_VK_SHADER_AHEAD_AGAIN)
#endif
            // (DM_VK_SHADER_ASYNC: its stages are being translated on the workers; the draw is skipped and the program resolved at a later draw)
            if (need < 0) { vka_sa_release(); vka_hitch_end(VKA_H_TRANSLATE, h0, 0); g_sa_skip = 1; return 0; }
        }
        const int timed = need > 0 || (sa && vka_sa_handed());   // (new shaders: translated here, or made from the jobs taken; for the hitch report's vka_sa_line2)
        const uint64_t w0 = now_ns(), c0 = timed ? vka_sa_cpu_ns() : 0;
        // (EglantinePS5, DM_VK_SHADER_AHEAD_PAR: two or more stages to translate here are translated together, on the workers and this thread, then taken as jobs)
        if (need >= 2) { vka_sa_par(p, ex, nex); par_ns = now_ns() - w0; }
        const int ok = vka_prog_shaders(p, &ps);
        const uint64_t w1 = now_ns();
        if (timed) vka_sa_frame_time(need > 0, w1 - w0, vka_sa_cpu_ns() - c0);
        if (sa) { const uint64_t e0 = now_ns(); vka_sa_release(); rel_ns = now_ns() - e0; if (ok) sa_resolved(p, &ps); }
        vka_hitch_end(VKA_H_TRANSLATE, h0, 0);
        vka_sa_resolve_note(VKA_BGEN_INST != 0, now_ns() - r0, claim_ns, timed ? 0 : w1 - w0, !timed, look_ns, par_ns, w1 - w0, rel_ns);
        if (!ok) return 0;
        if (sr && ways) {   // (an empty way of the set first, else the next by turns)
            const unsigned set = pmw_set(sr); typeof(g_pmw[0]) *w = &g_pmw[set * PMW_WAYS]; int k = -1;
            for (int i = 0; i < PMW_WAYS && k < 0; i++) if (!w[i].serial) k = i;
            if (k < 0) { k = g_pmw_rr[set] % PMW_WAYS; g_pmw_rr[set] = (uint8_t)(k + 1); }
            w[k].serial = sr; w[k].ps = ps;
        } else if (sr) { m->serial = sr; m->ps = ps; }
    }
    if (pso && sr) { *pso = ps; *got = 1; }   // (EglantinePS5, DM_VK_RESOLVE_ONCE: the draw's later stages of this program take these, g_rl; a program without a serial is not kept, as g_pm keeps none)
    if (ps.bad & (1u << st | VKA_BAD_MISSING)) { *bad |= 1u << st; return 1; }
    *out = ps.sh[st]; return 1;
}
// Vertex input: an attribute per input location the vertex shader reads (Location = NVN attribute index), each from its stream; an input no attribute feeds reads a zero buffer.
// With VK_EXT_vertex_input_dynamic_state the descriptions are set per draw, else they go into the pipeline key
static struct { VkVertexInputBindingDescription2EXT b[33]; VkVertexInputAttributeDescription2EXT a[32]; uint32_t nb, na, used, zb; int zero; } VI;
static void vin_build(const vka_dstate *d, const vka_shader *vs, vka_gkey *k) {
    VI.nb = VI.na = VI.used = 0; VI.zero = 0; g_vi_serial++;
    k->vin_types = vs->e->vin_types;
    VI.zb = V.max_vin_bindings > 32 ? 31 : V.max_vin_bindings > 16 ? V.max_vin_bindings - 1 : 15;   // the zero buffer's binding: past the 16 streams when the device has room
    for (uint32_t loc = 0; loc < 32; loc++) {
        if (!(vs->e->vin_mask >> loc & 1)) continue;
        int want = (int)(vs->e->vin_types >> (2 * loc) & 3), changed = 0, retype = 0;
        const va_st *a = (int)loc < d->nattr ? &d->attr[loc] : NULL;
        VkFormat f = a && a->fmt ? vin_format(a->fmt, want, &changed, &retype) : VK_FORMAT_UNDEFINED;
        if (retype == DMSH_VK_TYPE_UINT) k->vin_u |= 1u << loc; else if (retype == DMSH_VK_TYPE_SINT) k->vin_s |= 1u << loc;
        if (a && a->fmt && !f) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("vertex attribute format %#x is not mapped: the input reads zeros", a->fmt); }
        if (changed) { static uint64_t seen[4]; unsigned b = a->fmt & 255; if (!(seen[b >> 6] >> (b & 63) & 1)) { seen[b >> 6] |= 1ull << (b & 63);
            VRED("vertex attribute format %#x feeds a %s input: bound as VkFormat %d of that class (values may differ from Maxwell's fetch)", a->fmt, want == 0 ? "float" : want == 1 ? "sint" : "uint", f); } }
        if (!f) {
            f = want == DMSH_VK_TYPE_UINT ? VK_FORMAT_R32G32B32A32_UINT : want == DMSH_VK_TYPE_SINT ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_SFLOAT;
            VI.a[VI.na++] = (VkVertexInputAttributeDescription2EXT){VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT, NULL, loc, VI.zb, f, 0};
            VI.zero = 1; continue;
        }
        uint32_t st = a->stream & 15;
        VI.a[VI.na++] = (VkVertexInputAttributeDescription2EXT){VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT, NULL, loc, st, f, a->offset};
        VI.used |= 1u << st;
    }
    for (uint32_t st = 0; st < 16; st++) if (VI.used >> st & 1) {
        uint32_t div = d->stream[st].divisor;
        if (div > 1 && !V.divisor) { VRED_ONCE("instance divisor %u and no vertexAttributeInstanceRateDivisor: drawn with divisor 1", div); div = 1; }
        VI.b[VI.nb++] = (VkVertexInputBindingDescription2EXT){VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, NULL, st, d->stream[st].stride,
                                                               div ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX, div ? div : 1};
    }
    if (VI.zero) VI.b[VI.nb++] = (VkVertexInputBindingDescription2EXT){VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, NULL, VI.zb, 0, VK_VERTEX_INPUT_RATE_VERTEX, 1};
    if (!V.vin_dyn) {
        k->vin_static = 1;
        for (uint32_t i = 0; i < VI.na; i++) { uint32_t l = VI.a[i].location; k->va[l].fmt = VI.a[i].format; k->va[l].offset = VI.a[i].offset; k->va[l].binding = (uint8_t)VI.a[i].binding; k->va[l].used = 1; }
        for (uint32_t i = 0; i < VI.nb; i++) { uint32_t b = VI.b[i].binding; k->vb[b].stride = VI.b[i].stride; k->vb[b].divisor = VI.b[i].inputRate ? VI.b[i].divisor : 0; k->vb[b].used = 1; }
    }
}
// The vertex buffers the command buffer holds (slot: buffer, offset, size): a draw binds only the slots that changed, consecutive ones in one call. Vulkan keeps vertex
// buffer bindings across pipeline binds and passes for the life of the command buffer; forgotten with the dynamic state (vka_dyn_invalidate: a new command buffer or
// part). Profile p2: vin_bind was 13 % of the replay thread, one vkCmdBindVertexBuffers2 a stream a draw. DM_VK_VB_FILTER=0 (live): every slot every draw
static struct { int valid, vin_stale; VkBuffer b[33]; VkDeviceSize o[33], sz[33]; uint32_t vnb, vna; VkVertexInputBindingDescription2EXT vb[33]; VkVertexInputAttributeDescription2EXT va[32]; } VB;
static void vb_set(uint32_t slot, VkBuffer b, VkDeviceSize o, VkDeviceSize sz, uint32_t *n0, uint32_t *nn, VkBuffer *rb, VkDeviceSize *ro, VkDeviceSize *rs) {
    if (slot >= 33) return;
    if (VB.valid && g_vb_filter && VB.b[slot] == b && VB.o[slot] == o && VB.sz[slot] == sz) return;
    VB.b[slot] = b; VB.o[slot] = o; VB.sz[slot] = sz;
    if (*nn && *n0 + *nn != slot) { vk.vkCmdBindVertexBuffers2(g_cb, *n0, *nn, rb, ro, rs, NULL); *nn = 0; }   // a run ends: bound in one call
    if (!*nn) *n0 = slot;
    rb[*nn] = b; ro[*nn] = o; rs[*nn] = sz; (*nn)++;
}
static void vin_bind(const vka_dstate *d) {
    if (!VB.valid) memset(&VB, 0, sizeof VB);
    // The vertex input state too only when it changed (it was set every draw: up to 65 descriptions copied into the encoder's ring and the driver), and again after
    // every pipeline bind: Vulkan keeps dynamic vertex input across vkCmdBindPipeline, but drivers have lost it there before (hardening; the buffers stay filtered).
    // EglantinePS5 (DM_VK_VIN_KEEP): not after a bind between two pipelines with dynamic vertex input (vka_draw: vin_stale only around a mesh pipeline). RADV copies a
    // pipeline's vertex input only where it is static (radv_bind_dynamic_state), and every pipeline of the draws but the mesh ones has it dynamic (vka_pso.c); its
    // vkCmdSetVertexInputEXT builds every attribute again and has the next draw write the vertex buffer descriptors again. Each pipeline bind
    // also sent the vertex input (up to 65 descriptions through the ring) and looked every stream's buffer up again (the DM_VK_DIRTY skip asks for !vin_stale)
    if (V.vin_dyn) {
        int same = VB.valid && !VB.vin_stale && g_vb_filter && VB.vnb == VI.nb && VB.vna == VI.na && !memcmp(VB.vb, VI.b, VI.nb * sizeof *VI.b) && !memcmp(VB.va, VI.a, VI.na * sizeof *VI.a);
        if (!same) { g_vin_sets++; vk.vkCmdSetVertexInputEXT(g_cb, VI.nb, VI.b, VI.na, VI.a); VB.vnb = VI.nb; VB.vna = VI.na; memcpy(VB.vb, VI.b, VI.nb * sizeof *VI.b); memcpy(VB.va, VI.a, VI.na * sizeof *VI.a); }
        VB.vin_stale = 0;
    }
    VkBuffer rb[33]; VkDeviceSize ro[33], rs[33]; uint32_t n0 = 0, nn = 0;
    for (uint32_t st = 0; st < 16; st++) if (VI.used >> st & 1) {   // each stream at its address, as far as it is bound and placed
        VkBuffer b = g_zero.buf; VkDeviceSize o = g_zero.off, sz = 65536;
        uint64_t addr = d->vbuf[st].address, size = d->vbuf[st].size;
        if (addr) { VkBuffer cb; VkDeviceSize co; uint64_t run = addr_run_np(addr, size, size ? size : 1ull << 30, &cb, &co, VKA_NP_VB); vka_span ns;
                    if (run) { b = cb; o = co; sz = run; if (size && run < size) span_clip(0, addr, size, run); }   // (EglantinePS5)
                    else if (np_copy(addr, size, &ns)) { b = ns.buf; o = ns.off; sz = size; vka_addr_missing(addr, size, VKA_NP_VB, 1); }
                    else if (vka_addr_missing(addr, size, VKA_NP_VB, 0), 1) VRED_ONCE("vertex stream at %#llx is not in placed guest RAM: it reads zeros", (unsigned long long)addr);
                    if (run && size && run < size && span_joined(addr, run, size)) {   // (EglantinePS5: the stream lies across two segments: a copy, or bound as far as the first goes)
                        vka_span js;
                        if (span_on() && size <= (uint64_t)VKA_ENV("DM_VK_SPAN_VB_MAX_KB", 8192) << 10 && span_copy(addr, size, &js)) { span_count(VKA_SPAN_VB_COPY, 1); b = js.buf; o = js.off; sz = size; }
                        else span_count(VKA_SPAN_VB_SHORT, 1);
                    } }
        vb_set(st, b, o, sz, &n0, &nn, rb, ro, rs);
    }
    if (VI.zero) vb_set(VI.zb, g_zero.buf, g_zero.off, 65536, &n0, &nn, rb, ro, rs);
    if (nn) vk.vkCmdBindVertexBuffers2(g_cb, n0, nn, rb, ro, rs, NULL);
    VB.valid = 1;
}

// The guest indices of an indexed draw as 32-bit values (the CPU's view): for primitives Vulkan has no topology for and 8-bit indices on a device without them
static uint32_t *read_indices(uint64_t addr, int itype, uint32_t count) {
    size_t isz = itype == 0 ? 1 : itype == 1 ? 2 : 4; uint8_t *raw = malloc(isz * count + 4); uint32_t *o = malloc(4 * (size_t)count + 4);
    if (!raw || !o || !cpu_read(addr, raw, isz * count)) { free(raw); free(o); return NULL; }
    for (uint32_t i = 0; i < count; i++) o[i] = isz == 1 ? raw[i] : isz == 2 ? ((uint16_t *)raw)[i] : ((uint32_t *)raw)[i];
    free(raw); return o;
}

// The dynamic state the command buffer holds: each draw sets only what changed (the draw path set some 25 states a draw). Valid from the first draw of a submission until
// something else binds a graphics pipeline with static state (the masked stencil clear: vka_dyn_invalidate) or the submission ends; every graphics pipeline of the draws has
// the same dynamic states (vka_pso.c), so binding one keeps them, except a mesh pipeline, which has no topology or primitive restart (vka_draw resets DY.topo / DY.pr after one)
static struct { int valid; VkPipeline pipe; VkViewport vp; VkRect2D sc; uint32_t cull, ff, topo, dt, dw, dc, dbt, stt, dbe, rd, pr, sop[8], smask[6]; float db[3], bc[4], dbr[2]; } DY;
#define DY_SET(f, val, call) do { if (!DY.valid || !g_dyn_filter || memcmp(&DY.f, &(val), sizeof DY.f)) { memcpy(&DY.f, &(val), sizeof DY.f); call; } } while (0)
#define DY_SET1(f, val, call) do { uint32_t v_ = (val); if (!DY.valid || !g_dyn_filter || DY.f != v_) { DY.f = v_; call; } } while (0)
// The index buffer the command buffer holds: bound again only when it changes (DM_VK_VB_FILTER), forgotten with the dynamic state
static struct { int valid; VkBuffer b; VkDeviceSize o; VkIndexType t; } IB;
static void ib_bind(VkBuffer b, VkDeviceSize o, VkIndexType t) {
    if (IB.valid && g_vb_filter && IB.b == b && IB.o == o && IB.t == t) return;
    vk.vkCmdBindIndexBuffer(g_cb, b, o, t); IB.valid = 1; IB.b = b; IB.o = o; IB.t = t;
}
void vka_dyn_invalidate(void) {
    DY.valid = 0; VB.valid = 0; IB.valid = 0; g_scale_pushed.valid = 0; g_area_pushed.valid = 0; g_aref_pushed.valid = 0; dirty_all();
    static const char one = 1; if (!enc_bind_on() || !vka_enc_call(pd_forget_run, &one, 1)) pd_forget_run(NULL);   // (EglantinePS5: the last push is the binding step's: forgotten in order with it)
}
#define PT(i) do { if (g_pn) { uint64_t t_ = cntvct(); if ((i) > 0 && g_pt_ph == (i) - 1) g_pt[(i) > 0 ? (i) - 1 : 0] += t_ - g_pt_last; g_pt_last = t_; g_pt_ph = (i); } } while (0)
#include "vka_draw_prof.h"
typedef struct { VkCommandBuffer cb; VkRect2D r; } excl_arg;   // Lichii: the exclusive scissor, through the encoder thread when it records
static void excl_call(const void *a) { const excl_arg *x = a; V.set_excl_scissor(x->cb, 0, 1, &x->r); }
// The records of an indirect mesh draw of one dimension are {count, first} (DrawMeshTasksIndirect: derived from the NVN2 driver in an adventure game's sdk NSO, function at sdk+0x6814e0,
// a 2-word DMA into the draw method that DrawMeshTasks writes count, first to); VK_EXT_mesh_shader reads {x, y, z}. Each record's count is copied on the GPU into {count, 1, 1}
// of scratch memory, outside the render pass (the game's culling writes the records earlier in the frame). first is not applied, as for the direct draw
static int mesh_records(const p_draw *dw, vka_span *s) {
    const uint32_t n = dw->mdi_max > 0 ? (uint32_t)dw->mdi_max : 1, st = dw->mdi_stride > 0 ? (uint32_t)dw->mdi_stride : 8;
    VkBuffer b; VkDeviceSize o;
    if (!vka_addr_np(dw->ind, (uint64_t)(n - 1) * st + 4, &b, &o, VKA_NP_IND) || !vka_scratch(12 * (VkDeviceSize)n, 16, s)) return 0;
    VkBufferCopy *c = malloc(n * sizeof *c);
    if (!c) return 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t w[3] = {0, 1, 1}; memcpy(s->ptr + 12 * (size_t)i, w, 12);
        c[i] = (VkBufferCopy){o + (VkDeviceSize)i * st, s->off + 12 * (VkDeviceSize)i, 4};
    }
    vka_rp_end(); vka_barrier(g_cb);
    vk.vkCmdCopyBuffer(g_cb, b, s->buf, n, c);
    vka_barrier(g_cb);
    free(c);
    return 1;
}
// ---------- Mesh emulation ----------
// Lichii: NVN2 task and mesh programs on a device without VK_EXT_mesh_shader (the PS5, whose GPU native mesh pipelines hang: DM_VK_MESH=0), drawn as Lichii's GPU emulation
// draws them there (vk_pipeline_cache.cpp, vk_graphics_pipeline.cpp, vk_rasterizer.cpp). nvn_recompile.c vka_rc_mesh_emu translates the program's task program (if any) and
// mesh program as compute shaders and makes the vertex shader that draws their output. A draw, outside the render pass (which opens again for the draw):
// - without a task program: the mesh program's dispatch writes each workgroup's block (vertices, then primitive indices, then per-primitive outputs) into a buffer of the
//   draw, and the draw is groups * group_vertices vertices of a point, line or triangle list;
// - with a task program: the task program's dispatch writes each task workgroup's payload; a one-invocation distribution pass sums the mesh workgroups the tasks ask for,
//   places the draw's blocks in the submission's output arena (a counter the GPU advances: the host reads it once the submission is done and grows the arenas for the
//   ones after) and writes the mesh dispatch's and the draw's arguments; the mesh dispatch and the draw are indirect;
// - an indirect draw's {count, first} record (written by the GPU earlier in the frame) is turned into the dispatch's (and the draw's) arguments by a one-invocation pass,
//   with room for DM_VK_MESH_EMU_IND workgroups (task workgroups with a task program; default 2048): a larger count is cut there. Multi-draws take each record in turn
//   (an indirect-count one reads its count on the CPU at replay, as without drawIndirectCount).
// Per-primitive outputs reach the pixel shader flat from each primitive's own vertices (vka_rc_mesh_emu_fs). Not emulated (skipped, logged): 3D mesh draws, a draw's
// first workgroup (drawn from 0, as natively). DM_VK_MESH_EMU: 1 (default) emulate without VK_EXT_mesh_shader, 2 always, 0 never (the draws are skipped as before)
static int g_memu_on = -1;
int vka_mesh_emu_on(void) {
    if (g_memu_on < 0) {
        const char *e = getenv("DM_VK_MESH_EMU"); int v = e && *e ? atoi(e) : 1; g_memu_on = v >= 2 || (v == 1 && !V.mesh);
        VLOG("mesh emulation (NVN2 task and mesh programs as compute passes and a vertex draw): %s", g_memu_on ? (V.mesh ? "on (DM_VK_MESH_EMU=2)" : "on (no VK_EXT_mesh_shader or DM_VK_MESH=0)")
                                                                                                              : V.mesh ? "off (native mesh shaders)" : "off (DM_VK_MESH_EMU=0): mesh draws are skipped");
    }
    return g_memu_on;
}
typedef struct { VkBuffer buf; VkDeviceMemory mem; VkDeviceSize size; int *ref; } memu_buf;   // (ref, EglantinePS5, DM_VK_MESH_EMU_SHARE: how many blocks hold this buffer)
// Blocks of the submissions with emulated draws, at most one per submission slot: the task draws' output arena (gpu) and the buffers sized at recording (cpu: outputs
// without a task program, payloads, offsets, arguments; one that does not fit takes scratch memory), what the recording took of cpu, whether a task draw used the
// arena's counter; busy from the submission's first emulated draw until its slot is taken again (vka_draw_sub_begin: the submission is done). As many are made as
// submissions with such draws are in flight (not one per slot), and one left idle for 1,000 submissions is freed
static struct { memu_buf gpu, cpu; VkDeviceSize cpu_used; int task, busy; unsigned owner; uint64_t last;
                VkDeviceSize draw_at, draw_max, cpu_sum; uint32_t wraps; int join; } g_me[NSLOT];   // (EglantinePS5, DM_VK_MESH_EMU_RING_MB: where the draw in progress began in cpu, the most one draw took, the bytes taken before cpu last began again, how often it did)
static int g_me_cur[NSLOT];   // by slot: 1 + the block of the submission recorded there (0: none yet)
static uint64_t g_me_subs;
static VkDeviceSize g_me_want[2] = {16u << 20, 8u << 20};   // the sizes the blocks' gpu and cpu buffers are made at (grown by what submissions needed)
static vka_span g_me_cnt;   // the arena counters (static, host-visible memory), one word per block V.sb_align apart: output words the distribution passes allocated
static uint64_t g_me_draws, g_me_recs, g_me_task, g_me_fail;
static uint64_t g_me_given;   // (EglantinePS5, DM_VK_MESH_EMU_DECAY) bytes of oversized buffers given back
static VkDeviceSize memu_max(void) {   // DM_VK_MESH_EMU_MB: the most a block's buffer grows to (default 512 MiB), within one storage buffer binding
    VkDeviceSize m = (VkDeviceSize)VKA_ENV("DM_VK_MESH_EMU_MB", 512) << 20;
    if (V.sb_range && m > V.sb_range) m = V.sb_range & ~(VkDeviceSize)0xFFFF;
    return m < (1u << 20) ? 1u << 20 : m;
}
// EglantinePS5 (DM_VK_MESH_EMU_RING_MB, live, default 64; 0: off, each draw its own bytes for the whole submission as before): the per-draw buffer is used again
// within a submission once it would pass that size. Every emulated draw took its own bytes of the block's cpu buffer until the submission was done: an indirect
// record without a task program takes room for DM_VK_MESH_EMU_IND (2048) workgroups whatever the GPU's count turns out to be, and an adventure game draws 40-75 of
// them a frame, so a block's buffer was made at 512 MiB (two of them in flight: 1,152 MiB of the main instance's buffers for the whole of the play, a quarter of
// what the driver held when the pool ran out at 419 s of library-20261221) though each of those bytes is written by one draw's compute passes and read by that
// draw alone, the next command. The size a submission's draws need in all is kept as before (g_me_want, DM_VK_MESH_EMU_DECAY), but the buffer is made no larger
// than this many MiB, or twice the largest draw of late when that is more (memu_want): a submission that needs less never starts the buffer again, and nothing
// is made larger than before. Where the buffer is the smaller one, a draw's bytes are taken where the draws before it left off only while there is room for
// one more draw (as large as the largest of late); else the draw starts at 0 again, after a full barrier (vka_barrier: every command before it is done with the
// bytes: the draws read them in their vertex stage and as indirect arguments, in command order; this instance's command buffers run on the queue in the order
// they were recorded, and the barrier's scope is the queue's order). A draw is never split: the buffer starts again only between draws (memu_compute), so the
// records of a multi-draw keep their bytes until its last vkCmdDraw; what does not fit after all takes scratch memory, as before. The task draws' output arena
// is as before (the GPU places the draws in it). Cost: one full barrier each time the buffer starts again ("ring" in the mesh emulation line: starts a
// submission); an emulated draw has two to four of its own
// EglantinePS5 (DM_VK_POOL_RISE, DM_VK_MESH_EMU_RELIEF, live, default 1; 0: as before): while the pool's free memory falls fast or is under its floor, the buffer is made at the
// largest draw of late (16 MiB at least) instead of twice it, so it begins again more often (a barrier each), larger ones not in use go back, and a block idle for
// 64 submissions goes instead of 1,000. Run 371 at 412 s: 598 MiB of these buffers in all instances, 262 of them the main one's two blocks (64 + 67 MiB each)
static int memu_relief(void) { return VKA_ENV("DM_VK_MESH_EMU_RELIEF", 1) && vka_pool_rise(); }
static VkDeviceSize memu_ring(void) { const int64_t v = VKA_ENV("DM_VK_MESH_EMU_RING_MB", 64); return v > 0 ? (VkDeviceSize)v << 20 : 0; }
static uint64_t g_me_wraps;
// EglantinePS5 (DM_VK_MESH_EMU_SHARE, read once, default 0: off, as before; headless/main.cpp sets 1 for an adventure game): the submissions in flight share one pair of buffers.
// Each submission had a block of its own, so the main instance and each DM_VK_PAR worker's kept two pairs of 32 + 34 MiB or so: 465-600 MiB in all from 700 s of
// run 376 on, while the pool stood at 0-300 MiB. What a pair holds is read only by the draws of the submission that wrote it (the arena's counter, which the host
// reads later, is a word per block and stays one), and an instance's submissions run on the one queue in the order it records them: a new submission may
// start the same buffers at 0 again after a full barrier, as the ring does within a submission (above). Not with several queues (V.multi). Which
// buffers: those most blocks hold, of the sizes wanted now; a block not in use lets go of buffers another block holds too. Cost: one barrier a submission
static int memu_share(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_MESH_EMU_SHARE", 0) != 0; return v && !V.multi; }
static VkDeviceSize g_me_dpeak, g_me_dkeep;   // the largest draw's bytes in DM_VK_MESH_EMU_DECAY's window so far, and in the window before
static VkDeviceSize memu_draw_est(void) { return g_me_dpeak > g_me_dkeep ? g_me_dpeak : g_me_dkeep; }
static VkDeviceSize memu_want(int k) {   // the size a block's buffer of kind k is made at now
    VkDeviceSize w = g_me_want[k]; const VkDeviceSize mx = memu_max(), r = k ? memu_ring() : 0;
    if (r) { const int rl = memu_relief(); const VkDeviceSize lo = rl && r > (16u << 20) ? 16u << 20 : r;
        VkDeviceSize cap = ((rl ? 1 : 2) * memu_draw_est() + 0xFFFFF) & ~(VkDeviceSize)0xFFFFF; if (cap < lo) cap = lo; if (w > cap) w = cap; }
    return w > mx ? mx : w;
}
static void memu_grow(int k, VkDeviceSize need) {
    VkDeviceSize mx = memu_max(), w = g_me_want[k];
    while (w < need + need / 4 && w < mx) w *= 2;
    if (w > mx) w = mx;
    if (w != g_me_want[k]) {
        VLOG("mesh emulation: a submission needed %.1f MiB of %s: those buffers are made at %.0f MiB from now on%s", need / 1048576.0, k ? "per-draw buffers" : "task draw output", w / 1048576.0,
             k && memu_ring() ? " (or at DM_VK_MESH_EMU_RING_MB's size when that is less: the buffer then begins again within a submission)" : "");
        g_me_want[k] = w;
    }
}
static void memu_free(memu_buf *b) {
    if (b->ref && --*b->ref > 0) { memset(b, 0, sizeof *b); return; }   // (EglantinePS5, DM_VK_MESH_EMU_SHARE: another block holds it)
    free(b->ref);
    if (b->buf) vk.vkDestroyBuffer(V.dev, b->buf, NULL);
    if (b->mem) vk.vkFreeMemory(V.dev, b->mem, NULL);
    if (b->size) atomic_fetch_sub_explicit(&vka_memu_bytes, b->size, memory_order_relaxed);   // (EglantinePS5: the VRAM line's count; size is set once the buffer is made)
    memset(b, 0, sizeof *b);
}
static int memu_make(memu_buf *b, VkDeviceSize size) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkMemoryRequirements mr = {0}; uint32_t t = UINT32_MAX;
    if (!vk.vkCreateBuffer(V.dev, &bi, NULL, &b->buf)) { vk.vkGetBufferMemoryRequirements(V.dev, b->buf, &mr); t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0); }
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (!b->buf || t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &b->mem) || vk.vkBindBufferMemory(V.dev, b->buf, b->mem, 0)) {
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("mesh emulation: a buffer of %.0f MiB not made", size / 1048576.0);
        memu_free(b); return 0;
    }
    b->size = size; vka_mem_grew(mr.size); atomic_fetch_add_explicit(&vka_memu_bytes, size, memory_order_relaxed);
    if ((b->ref = malloc(sizeof *b->ref))) *b->ref = 1;   // (none: not shared)
    return 1;
}
// vka_draw_sub_begin: the slot's last submission is done, and so is its block
// EglantinePS5 (DM_VK_MESH_EMU_DECAY, live, default 600 submissions; 0: the sizes only grow, as before): the sizes the blocks are made at come down again. An adventure game's
// first forest village frame (one submission of 3,656 new textures) needed 469 MiB of per-draw buffers and 52 MiB of task output once: from then on every block
// of the main instance was made at 512 + 128 MiB, and two of them stayed for the run (C3: device-local buffers 1,296 MiB in 5 allocations from 201 s, of the
// 1,680 MiB in 37 with the DM_VK_PAR workers' blocks), while the pool ran out and the system killed the process at 376 s. Each window of that many submissions the
// largest need of each kind (a finished block's per-draw bytes, its task counter's output words) is kept; at the window's end a size more than twice what the window
// needed (rounded up to a power of two, never under the first sizes, 16 / 8 MiB) comes down to that, and a block not in use whose buffers are larger than twice the
// size gives them back (made again at its next use at the size). Safe: a block is freed or made again only once its submission is done (busy 0, as the 1,000-submission
// idle rule); a draw whose per-draw bytes do not fit takes scratch memory, as at every growth before; task output that did not fit grows the arena for the
// submissions after, as before (twice the window's largest need is kept for it). While the pool is critical (vka_pool_critical) a window is an eighth as long
static VkDeviceSize g_me_peak[2]; static uint64_t g_me_win, g_me_decays;
#include "vka_memu_idle.h"
static void memu_decay(void) {
    const int64_t n = VKA_ENV("DM_VK_MESH_EMU_DECAY", 600); if (n <= 0) return;
    if (!memu_window_over(n, g_me_subs, &g_me_win)) return;   // (vka_memu_idle.h: over, and a submission used it)
    static const VkDeviceSize first[2] = {16u << 20, 8u << 20};
    for (int k = 0; k < 2; k++) {
        VkDeviceSize w = first[k]; const VkDeviceSize mx = memu_max();
        while (w < 2 * g_me_peak[k] && w < mx) w *= 2;
        if (w > mx) w = mx;
        if (w < g_me_want[k] / 2 || (w < g_me_want[k] && vka_pool_critical())) {
            static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 16)
                VLOG("mesh emulation: the last %llu submissions needed at most %.1f MiB of %s: those buffers are made at %.0f MiB from now on (were %.0f; DM_VK_MESH_EMU_DECAY)", (unsigned long long)(g_me_subs - g_me_win),
                     g_me_peak[k] / 1048576.0, k ? "per-draw buffers" : "task draw output", w / 1048576.0, g_me_want[k] / 1048576.0);
            g_me_want[k] = w; g_me_decays++;
        }
        g_me_peak[k] = 0;
    }
    g_me_dkeep = g_me_dpeak; g_me_dpeak = 0;   // (EglantinePS5, DM_VK_MESH_EMU_RING_MB: memu_draw_est)
    g_me_win = g_me_subs;
}
static int memu_oversized(const memu_buf *b, int k) { const VkDeviceSize w = memu_want(k); return b->buf && VKA_ENV("DM_VK_MESH_EMU_DECAY", 600) > 0 && b->size > (k && memu_ring() && memu_relief() ? w + w / 4 : 2 * w); }
static void memu_sub_begin(unsigned s) {
    g_me_subs++;
    const uint64_t idle = memu_relief() ? 64 : 1000;
    for (int b = 0; b < NSLOT; b++) {
        typeof(g_me[0]) *m = &g_me[b];
        if (m->busy && m->owner == s) {
            if (m->task && g_me_cnt.ptr) {   // what its task draws asked for, those that did not fit included
                uint32_t w; memcpy(&w, g_me_cnt.ptr + (size_t)b * V.sb_align, 4);
                if ((VkDeviceSize)w * 4 > m->gpu.size) memu_grow(0, (VkDeviceSize)w * 4);
                if ((VkDeviceSize)w * 4 > g_me_peak[0]) g_me_peak[0] = (VkDeviceSize)w * 4;   // (EglantinePS5: DM_VK_MESH_EMU_DECAY's window)
            }
            // (EglantinePS5, DM_VK_MESH_EMU_RING_MB: the submission's need is what its draws took in all, the bytes before the buffer began again with them)
            if (m->cpu_used - m->draw_at > m->draw_max) m->draw_max = m->cpu_used - m->draw_at;
            if (m->draw_max > g_me_dpeak) g_me_dpeak = m->draw_max;
            const VkDeviceSize need = m->cpu_sum + m->cpu_used;
            if (need > m->cpu.size) memu_grow(1, need);
            if (need > g_me_peak[1]) g_me_peak[1] = need;
            m->busy = 0; memu_idle_used();
        } else if (!m->busy && (m->gpu.buf || m->cpu.buf) && g_me_subs - m->last > idle) { memu_free(&m->gpu); memu_free(&m->cpu); }
    }
    memu_decay();
    for (int b = 0; b < NSLOT; b++) {   // (EglantinePS5, DM_VK_MESH_EMU_DECAY: a block not in use gives back buffers over twice the size now wanted)
        typeof(g_me[0]) *m = &g_me[b];
        if (m->busy) continue;
        if (m->gpu.ref && *m->gpu.ref > 1) memu_free(&m->gpu);   // (EglantinePS5, DM_VK_MESH_EMU_SHARE)
        if (m->cpu.ref && *m->cpu.ref > 1) memu_free(&m->cpu);
        if (memu_oversized(&m->gpu, 0)) { g_me_given += m->gpu.size; memu_free(&m->gpu); }
        if (memu_oversized(&m->cpu, 1)) { g_me_given += m->cpu.size; memu_free(&m->cpu); }
    }
    g_me_cur[s] = 0;
}
// The submission's block at its first emulated draw: a free one (made again where smaller than wanted: nothing uses it), its counter at 0
static int memu_ready(void) {
    if (g_me_cur[g_slot]) return 1;
    if (!g_me_cnt.buf) {
        if (!vka_static((VkDeviceSize)NSLOT * V.sb_align, V.sb_align, &g_me_cnt)) return 0;
        memset(g_me_cnt.ptr, 0, (size_t)NSLOT * V.sb_align);
    }
    int pick = -1;
    for (int b = 0; b < NSLOT; b++) if (!g_me[b].busy && (pick < 0 || (g_me[b].gpu.buf && !g_me[pick].gpu.buf))) pick = b;
    if (pick < 0) return 0;   // (a block per slot: one is free)
    typeof(g_me[0]) *m = &g_me[pick];
    m->join = memu_share();
    for (int k = 0; k < 2 && m->join; k++) {   // (EglantinePS5, DM_VK_MESH_EMU_SHARE)
        memu_buf *const own = k ? &m->cpu : &m->gpu, *best = NULL; uint64_t at = 0;
        for (int b = 0; b < NSLOT; b++) {
            memu_buf *o = k ? &g_me[b].cpu : &g_me[b].gpu;
            if (!o->buf || !o->ref || o->size < memu_want(k) || memu_oversized(o, k)) continue;
            if (!best || *o->ref > *best->ref || (*o->ref == *best->ref && g_me[b].last > at)) { best = o; at = g_me[b].last; }
        }
        if (best && best->buf != own->buf) { const memu_buf t = *best; ++*t.ref; memu_free(own); *own = t; }
    }
    for (int k = 0; k < 2; k++) { memu_buf *b = k ? &m->cpu : &m->gpu; if (b->size < memu_want(k) || memu_oversized(b, k)) { memu_free(b); memu_make(b, memu_want(k)); } }   // (EglantinePS5: oversized ones made again smaller, DM_VK_MESH_EMU_DECAY)
    memset(g_me_cnt.ptr + (size_t)pick * V.sb_align, 0, 4);
    m->busy = 1; m->owner = g_slot; m->task = 0; m->cpu_used = 0; m->last = g_me_subs;
    m->draw_at = 0; m->draw_max = 0; m->cpu_sum = 0; m->wraps = 0;
    g_me_cur[g_slot] = pick + 1;
    return 1;
}
// EglantinePS5 (DM_VK_MESH_EMU_RING_MB, above memu_grow): a new emulated draw begins (memu_compute, no pass open). 1: its bytes start at 0 of the block's cpu
// buffer again, and the caller's full barrier comes before its first pass. The draw before is counted (the most one draw took, in this submission and
// in DM_VK_MESH_EMU_DECAY's windows); the next is taken to need as much as the largest of them
static int memu_wrap(void) {
    typeof(g_me[0]) *m = &g_me[g_me_cur[g_slot] - 1];
    const int join = m->join; m->join = 0;   // (EglantinePS5, DM_VK_MESH_EMU_SHARE: the submission's first draw: after those of the submissions before, whose buffers these are)
    const VkDeviceSize took = m->cpu_used - m->draw_at;
    if (took > m->draw_max) m->draw_max = took;
    if (took > g_me_dpeak) g_me_dpeak = took;
    m->draw_at = m->cpu_used;
    if (!memu_ring() || !m->cpu.buf || !m->cpu_used) return join;
    if (m->cpu_used + memu_draw_est() <= m->cpu.size) return join;
    m->cpu_sum += m->cpu_used; m->cpu_used = m->draw_at = 0; m->wraps++; g_me_wraps++;
    return 1;
}
// n bytes the draw's passes write and read, from the block's cpu buffer (or scratch memory when it is full: the blocks grow for the submissions after)
static int memu_cpu(VkDeviceSize n, VkDescriptorBufferInfo *out) {
    typeof(g_me[0]) *m = &g_me[g_me_cur[g_slot] - 1]; const VkDeviceSize al = V.sb_align ? V.sb_align : 16;
    if (!n) n = 16;
    VkDeviceSize at = (m->cpu_used + al - 1) / al * al;
    m->cpu_used = at + n;
    if (m->cpu.buf && at + n <= m->cpu.size) { *out = (VkDescriptorBufferInfo){m->cpu.buf, at, n}; return 1; }
    vka_span sp; if (!vka_scratch(n, al, &sp)) return 0;
    *out = (VkDescriptorBufferInfo){sp.buf, sp.off, n};
    return 1;
}
// The helper passes (vk_nvn_direct_shaders.cpp MeshHelper): 0 the distribution (payload, offsets, arguments, arena counter), 1 the same with the task count of an indirect
// draw (its arguments pass's output), 2 an indirect draw's arguments pass (records, output). EglantinePS5: 3 indirect draws of quads and line loops (vka_indx_spv.h; ix_compute)
static struct { VkDescriptorSetLayout dsl; VkPipelineLayout layout; VkPipeline pipe; int failed; } g_mh[4];
int vka_mesh_helper_spirv(uint32_t which, uint32_t **words, size_t *count);   // vka_dev.c
static const uint32_t g_mh_nb[4] = {4, 5, 2, 5}, g_mh_pc[4] = {24, 24, 12, 40};
static int mh_pipeline(int w) {
    if (g_mh[w].pipe || g_mh[w].failed) return g_mh[w].pipe != VK_NULL_HANDLE;
    g_mh[w].failed = 1;
    VkDescriptorSetLayoutBinding b[5];
    for (uint32_t i = 0; i < g_mh_nb[w]; i++) b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = V.push_desc ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0, .bindingCount = g_mh_nb[w], .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, g_mh_pc[w]};
    uint32_t *words = NULL; size_t n = 0;
    if (w == 3 && (words = malloc(sizeof vka_indx_comp))) { memcpy(words, vka_indx_comp, sizeof vka_indx_comp); n = sizeof vka_indx_comp / 4; }
    VkResult r = (w == 3 ? words != NULL : vka_mesh_helper_spirv((uint32_t)w, &words, &n)) ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
    VkShaderModule m = VK_NULL_HANDLE;
    if (!r) r = vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &g_mh[w].dsl);
    VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &g_mh[w].dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (!r) r = vk.vkCreatePipelineLayout(V.dev, &pi, NULL, &g_mh[w].layout);
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n * 4, .pCode = words};
    if (!r) r = vk.vkCreateShaderModule(V.dev, &mi, NULL, &m);
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = g_mh[w].layout};
    if (!r) { const vka_ostep os = vka_o_begin(VKA_A_HELPER); r = vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &g_mh[w].pipe); vka_o_end(VKA_A_HELPER, os); }   // (EglantinePS5: "other" by part)
    if (m) vk.vkDestroyShaderModule(V.dev, m, NULL);
    free(words);
    if (r) { VRED("%s: helper pass %d not made (%d): the draws that need it are skipped", w == 3 ? "indirect draws of quads and line loops" : "mesh emulation", w, r); g_mh[w].pipe = VK_NULL_HANDLE; return 0; }
    g_mh[w].failed = 0;
    return 1;
}
static int mh_run_n(int w, const VkDescriptorBufferInfo *bi, const void *pc, uint32_t groups, VkBuffer ib, VkDeviceSize io) {   // (ib: the workgroups' count at ib + io instead)
    if (!mh_pipeline(w)) return 0;
    VkWriteDescriptorSet wr[5];
    for (uint32_t i = 0; i < g_mh_nb[w]; i++)
        wr[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[i]};
    vk.vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_mh[w].pipe);
    if (V.push_desc) vk.vkCmdPushDescriptorSetKHR(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_mh[w].layout, 0, g_mh_nb[w], wr);
    else {
        VkDescriptorSet st = set_alloc(g_mh[w].dsl); if (!st) return 0;
        for (uint32_t i = 0; i < g_mh_nb[w]; i++) wr[i].dstSet = st;
        vk.vkUpdateDescriptorSets(V.dev, g_mh_nb[w], wr, 0, NULL);
        vk.vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_mh[w].layout, 0, 1, &st, 0, NULL);
    }
    vk.vkCmdPushConstants(g_cb, g_mh[w].layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, g_mh_pc[w], pc);
    if (ib) vk.vkCmdDispatchIndirect(g_cb, ib, io); else vk.vkCmdDispatch(g_cb, groups, 1, 1);
    vka_barrier(g_cb);
    vka_dyn_invalidate();   // (another layout's set 0 and push constants: the replay's own are pushed again)
    return 1;
}
static int mh_run(int w, const VkDescriptorBufferInfo *bi, const void *pc) { return mh_run_n(w, bi, pc, 1, VK_NULL_HANDLE, 0); }
// ---------- Indirect draws of quads and line loops ----------
// EglantinePS5 (a creature game; DM_VK_IND_EXPAND, live, default 1; 0 = skipped, as before). Vulkan has neither primitive: a direct draw of them gets indices the CPU makes (vka_draw, "expand"), an indirect one's count is
// the GPU's and it was skipped: a creature game draws with them from the first frame of its world on (run 453, 236.4 s). A compute pass (vka_indx_spv.h, helper 3 of mh_pipeline) now makes the record
// {count, instances, first, base instance} (or the indexed one) into an indexed record over 32-bit indices, with the direct draw's order (0 1 2, 0 2 3 of each quad: same winding, same provoking vertices;
// a loop's vertices and the first again):
// - quads without indices: over one pattern of indices, made once an instance (24 bytes a quad), base vertex = the record's first vertex. One dispatch for all records of a multi-draw, whose count stays the GPU's;
// - quads with indices, and line loops: the indices are written by a second, indirect dispatch into scratch memory, the game's read where they lie (written by the GPU too). A multi-draw's count is read by the CPU
//   at replay for these, as on a device without drawIndirectCount (red line there).
// Outside the render pass, which ends, with a full barrier before (the record and the indices may be written earlier in the frame) and after each dispatch, as the mesh emulation's passes.
// Limits: DM_VK_IND_EXPAND_MAX (read once, default 262144) vertices a draw for the pattern (1.5 MiB), DM_VK_IND_EXPAND_COPY_MAX (live, default 65536) for the written indices (up to 384 KiB of scratch a draw).
// A record over its limit is drawn up to it, and the GPU leaves the count it wanted in a word the CPU looks at in the next such draw or submission: a red line. Primitive restart inside quads or loops is not
// applied, as in the direct draws (a red line as well)
static vka_span g_ixp, g_ixo; static uint32_t g_ixp_max, g_ixo_told[2]; static uint64_t g_ix_n[2];   // the pattern and its vertices; the counts over a limit: [0] the limit, [1] the indices past their memory
static struct { int on; VkBuffer ab, ib; VkDeviceSize ao, io; } g_ix;   // the draw in progress (vka_draw)
static const char *g_ix_why;
static int ind_expand_on(void) { return VKA_ENV("DM_VK_IND_EXPAND", 1) != 0; }
static uint32_t ix_copy_max(void) { const int v = VKA_ENV("DM_VK_IND_EXPAND_COPY_MAX", 65536); return (uint32_t)(v < 4 ? 4 : v > 1 << 21 ? 1 << 21 : v) & ~3u; }   // (2^21: the dispatch's 65535 workgroups)
static void ix_tell(void) {
    if (!g_ixo.ptr) return;
    for (int k = 0; k < 2; k++) {
        const uint32_t v = __atomic_load_n((const uint32_t *)(const void *)g_ixo.ptr + k, __ATOMIC_RELAXED);
        if (v <= g_ixo_told[k]) continue;
        g_ixo_told[k] = v;
        if (!k) VRED("indirect draws of quads or line loops: one of %u vertices, over the limit (%u without indices, %u with them or a loop): drawn up to it (DM_VK_IND_EXPAND_MAX, DM_VK_IND_EXPAND_COPY_MAX)", v, g_ixp_max, ix_copy_max());
        else VRED("indirect draws of quads or line loops: one's last %u indices lie past the placed memory of its index buffer: not drawn", v);
    }
}
static int ix_pattern(void) {
    if (g_ixp.buf) return 1;
    int v = VKA_ENV("DM_VK_IND_EXPAND_MAX", 262144); v = v < 4 ? 4 : v > 1 << 24 ? 1 << 24 : v;
    const uint32_t nq = (uint32_t)v / 4;
    if (!vka_static((VkDeviceSize)nq * 24, V.sb_align > 16 ? V.sb_align : 16, &g_ixp)) { g_ixp.buf = VK_NULL_HANDLE; return 0; }
    uint32_t *o = (uint32_t *)g_ixp.ptr;
    for (uint32_t q = 0; q < nq; q++) { const uint32_t b = 4 * q, t[6] = {b, b + 1, b + 2, b, b + 2, b + 3}; memcpy(o + 6 * (size_t)q, t, 24); }
    g_ixp_max = nq * 4;
    return 1;
}
// The passes of indirect draw dw / di (expand: 1 quads, 2 a line loop), before its render pass opens; records: how many of its multi-draw, their count at cnt (0: one record). 1 with g_ix set, 0: g_ix_why
static int ix_compute(const p_draw *dw, const p_draw_idx *di, int expand, uint32_t records, uint64_t cnt) {
    g_ix.on = 0; g_ix_why = "";
    const uint64_t ind = dw ? dw->ind : di->ind; const uint32_t rec = dw ? 16 : 20, st = records > 1 ? (uint32_t)(dw ? dw->mdi_stride : di->mdi_stride) : rec;
    const VkDeviceSize al = V.sb_align > 16 ? V.sb_align : 16; const int copy = di || expand == 2;
    VkBuffer rb; VkDeviceSize ro; vka_span as;
    if (st < rec || (st & 3)) { g_ix_why = "its records' stride"; return 0; }
    if (!vka_addr_np(ind, (uint64_t)(records - 1) * st + rec, &rb, &ro, VKA_NP_IND) || (ro & 3)) { g_ix_why = "its records are not in one placed segment"; return 0; }
    if (!g_ixo.buf) { if (!vka_static(8, al, &g_ixo)) { g_ixo.buf = VK_NULL_HANDLE; g_ixo.ptr = NULL; g_ix_why = "no memory"; return 0; } memset(g_ixo.ptr, 0, 8); }
    if (!copy && !ix_pattern()) { g_ix_why = "no memory for the pattern"; return 0; }
    if (!mh_pipeline(3)) { g_ix_why = "no pipeline for its pass"; return 0; }
    ix_tell();
    const VkDeviceSize an = copy ? 40 : (VkDeviceSize)records * 20;
    if (!vka_scratch(an, al, &as)) { g_ix_why = "no scratch memory"; return 0; }
    const VkDeviceSize rbase = ro / al * al;
    struct { uint32_t mode, rword, rstride, n, cap, cword, sbyte, isz, sn, loop; } pc = {copy ? 1 : 0, (uint32_t)((ro - rbase) / 4), st / 4, records, copy ? ix_copy_max() : g_ixp_max, ~0u, 0, 0, 0, expand == 2};
    _Static_assert(sizeof pc == 40, "g_mh_pc[3]");
    const VkDescriptorBufferInfo ab = {as.buf, as.off, an};
    VkDescriptorBufferInfo bi[5] = {{rb, rbase, ro - rbase + (VkDeviceSize)(records - 1) * st + rec}, ab, {g_ixo.buf, g_ixo.off, 8}, ab, ab};
    if (cnt) {   // (the records past the multi-draw's count hold anything: not looked at)
        VkBuffer cb; VkDeviceSize co;
        if (!vka_addr_np(cnt, 4, &cb, &co, VKA_NP_IND) || (co & 3)) { g_ix_why = "its count is not in placed memory"; return 0; }
        const VkDeviceSize cbase = co / al * al; bi[3] = (VkDescriptorBufferInfo){cb, cbase, co - cbase + 4}; pc.cword = (uint32_t)((co - cbase) / 4);
    }
    if (di) {   // the game's indices, as far as their placed segment goes (the record's first index and count are the GPU's)
        const uint32_t isz = di->itype == 0 ? 1 : di->itype == 1 ? 2 : 4; VkBuffer sb; VkDeviceSize so;
        const uint64_t run = addr_run_np(di->ibuf, isz, 256u << 20, &sb, &so, VKA_NP_IDX);
        if (run < isz || so % isz) { vka_addr_missing(di->ibuf, isz, VKA_NP_IDX, 0); g_ix_why = "its indices are not in placed memory"; return 0; }
        const VkDeviceSize sbase = so / al * al; bi[3] = (VkDescriptorBufferInfo){sb, sbase, so - sbase + run};
        pc.sbyte = (uint32_t)(so - sbase); pc.isz = isz; pc.sn = (uint32_t)(run / isz);
    }
    vka_span is = {0};
    if (copy && !vka_scratch(expand == 2 ? 4 * ((VkDeviceSize)pc.cap + 1) : (VkDeviceSize)pc.cap * 6, al, &is)) { g_ix_why = "no scratch memory"; return 0; }
    vka_rp_end(); vka_barrier(g_cb);
    if (!mh_run_n(3, bi, &pc, (records + 63) / 64, VK_NULL_HANDLE, 0)) { g_ix_why = "its pass was not recorded"; return 0; }
    if (copy) {
        bi[4] = (VkDescriptorBufferInfo){is.buf, is.off, expand == 2 ? 4 * ((VkDeviceSize)pc.cap + 1) : (VkDeviceSize)pc.cap * 6};
        pc.mode = 2;
        if (!mh_run_n(3, bi, &pc, 0, as.buf, as.off + 20)) { g_ix_why = "its pass was not recorded"; return 0; }
    }
    g_ix.ab = as.buf; g_ix.ao = as.off; g_ix.ib = copy ? is.buf : g_ixp.buf; g_ix.io = copy ? is.off : g_ixp.off; g_ix.on = 1;
    const uint64_t n = ++g_ix_n[copy];
    if (!(n & (n - 1)) && (n <= 2 || n >= 256)) VLOG("indirect draws of quads and line loops: %llu over the pattern (%u vertices at most), %llu with their indices written (%u at most) by this instance; now %s%s, %u record%s (DM_VK_IND_EXPAND)", (unsigned long long)g_ix_n[0], g_ixp_max,
                                                     (unsigned long long)g_ix_n[1], ix_copy_max(), expand == 2 ? "a line loop" : "quads", di ? " with indices" : "", records, records == 1 ? "" : "s at most");
    return 1;
}
// EglantinePS5: the layouts of recent shader sets, direct-mapped by the stages' pointers (64; this instance's own, so each recording thread has its memo). Layouts and
// shaders live as long as the device (vka_pso.c vka_pso_destroy, vka_shader.c vka_shader_destroy), so a hit skips vka_layout_of's table lock and key hash; a failure is not kept
static struct { vka_shader *sh[VKA_NSTAGE]; int compute, ok; vka_layout lay; } g_lmemo[64];
// EglantinePS5 (DM_VK_LAYOUT_MEMO_WAYS, read once, default 1; 0: g_lmemo's 64 entries as before): four ways a set (256 entries), so the race's few hundred shader
// sets a frame stay: a miss takes vka_layout_of (the pipeline tables' lock, shared with every DM_VK_PAR worker, and its key compare). A way is found and kept as
// g_lmemo's entry is
// EglantinePS5 (DM_VK_LAYOUT_MEMO_SETS, read once, default 256; 64: as before): the sets. An adventure game's village still missed them:
// vka_layout_of and its key compare were 0.6 % of the replay thread's samples, each miss the key's hash, the pipeline tables' lock and
// the compare. 155 KiB an instance, was 39
static struct { vka_shader *sh[VKA_NSTAGE]; int compute, ok; vka_layout lay; } g_lmw[256 * 4];
static uint8_t g_lmw_rr[256]; static uint64_t g_lmw_miss;
static uint64_t pl_lmw_miss(void) { return g_lmw_miss; }
static int lmw_shift(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_LAYOUT_MEMO_SETS", 256) >= 256 ? 56 : 58; return v; }
static int lmw_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_LAYOUT_MEMO_WAYS", 1) != 0; return v; }
static int layout_get_(vka_shader *const sh[VKA_NSTAGE], int compute, vka_layout *out);
static int layout_get(vka_shader *const sh[VKA_NSTAGE], int compute, vka_layout *out) {   // (EglantinePS5, DM_VK_PROG_LAST: the last one first, vka_draw_pl.h)
    if (pl_layout(sh, compute, out)) return 1;
    if (!layout_get_(sh, compute, out)) return 0;
    pl_layout_keep(sh, compute, out); return 1;
}
static int layout_get_(vka_shader *const sh[VKA_NSTAGE], int compute, vka_layout *out) {
    uint64_t h = (uint64_t)(compute != 0);
    for (int st = 0; st < VKA_NSTAGE; st++) h = (h ^ (uint64_t)(uintptr_t)sh[st]) * 0x9E3779B97F4A7C15ull;
    if (lmw_on()) {
        const unsigned set = (unsigned)(h >> lmw_shift()); typeof(g_lmw[0]) *w = &g_lmw[set * 4];
        for (int i = 0; i < 4; i++) if (w[i].ok && w[i].compute == (compute != 0) && !memcmp(w[i].sh, sh, sizeof w[i].sh)) { *out = w[i].lay; return 1; }
        g_lmw_miss++; if (!vka_layout_of(sh, compute, out)) return 0;
        int k = -1; for (int i = 0; i < 4 && k < 0; i++) if (!w[i].ok) k = i;
        if (k < 0) { k = g_lmw_rr[set] % 4; g_lmw_rr[set] = (uint8_t)(k + 1); }
        memcpy(w[k].sh, sh, sizeof w[k].sh); w[k].compute = compute != 0; w[k].lay = *out; w[k].ok = 1;
        return 1;
    }
    typeof(g_lmemo[0]) *e = &g_lmemo[h >> 58];
    if (e->ok && e->compute == (compute != 0) && !memcmp(e->sh, sh, sizeof e->sh)) { *out = e->lay; return 1; }
    if (!vka_layout_of(sh, compute, out)) return 0;
    memcpy(e->sh, sh, sizeof e->sh); e->compute = compute != 0; e->lay = *out; e->ok = 1;
    return 1;
}
// EglantinePS5 (measurement): a step of an emulated draw that took 20 ms or more is logged with its name (the title's attract races stopped the replay
// 0.3 to 0.9 s a frame inside mesh emulation with its thread mostly blocked; DM_VK_MESH_EMU_SLOW_MS, default 20, 0 = off)
static uint64_t memu_t0(void) { static int ms = -1; if (ms < 0) ms = VKA_ENV("DM_VK_MESH_EMU_SLOW_MS", 20); return ms > 0 ? now_ns() : 0; }
static void memu_t1(uint64_t t0, const char *what) {
    if (!t0) return;
    const uint64_t dt = now_ns() - t0; static int ms = -1; if (ms < 0) ms = VKA_ENV("DM_VK_MESH_EMU_SLOW_MS", 20);
    static _Atomic int n; if (dt >= (uint64_t)ms * 1000000u && atomic_fetch_add(&n, 1) < 200) VLOG("mesh emulation: %s took %.1f ms", what, dt / 1e6);
}
// A task or mesh program's compute shader dispatched as NVN stage st (its resources are that stage's): groups workgroups, or the arguments at ib + io
static const char *g_me_why;
// EglantinePS5 (DM_VK_MESH_CS_ASYNC, vka_pso.c cs_obtain): g_me_skip_ok, this emulated draw may be skipped while a compute program's pipeline is made off the frame path
// (its targets were drawn in the frames before: the pass's R.again, as a graphics pipeline's draws); g_me_pending, it was skipped for that (not a failure)
static int g_me_skip_ok, g_me_pending;
static int memu_stage(const vka_dstate *d, vka_shader *cs, int st, VkBuffer ib, VkDeviceSize io, uint32_t groups) {
    vka_shader *c5[VKA_NSTAGE] = {0}, *w[VKA_NSTAGE] = {0}; c5[5] = cs; w[st] = cs;
    uint64_t t = memu_t0();
    vka_layout lay; if (!layout_get(c5, 1, &lay)) { g_me_why = "no pipeline layout"; return 0; }
    memu_t1(t, "a program's layout"); t = memu_t0();
    int pend = 0;
    const int pa = vka_act_set(VKA_A_CS_PIPE); VkPipeline p = vka_cs_pipeline_skip(cs, &lay, g_me_skip_ok, &pend); vka_act_back(pa);   // (EglantinePS5: tagged)
    if (!p) { g_me_why = pend ? "its compute pipeline is being made off the frame path (DM_VK_MESH_CS_ASYNC)" : "no compute pipeline"; g_me_pending |= pend; return 0; }
    memu_t1(t, "a program's compute pipeline"); t = memu_t0();
    walk_all(d, w);
    memu_t1(t, "a program's resources walk"); t = memu_t0();
    make_images(d, w, 0);
    memu_t1(t, "a program's images"); t = memu_t0();
    c0_at c0 = {0};
    if (!bind_sets(d, w, &lay, VK_PIPELINE_BIND_POINT_COMPUTE, &c0)) { g_me_why = "descriptors not bound"; return 0; }
    memu_t1(t, "a program's descriptor sets"); t = memu_t0();
    vk.vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    if (ib) vk.vkCmdDispatchIndirect(g_cb, ib, io); else vk.vkCmdDispatch(g_cb, groups, 1, 1);
    vka_barrier(g_cb);
    memu_t1(t, "a program's dispatch and barrier");
    return 1;
}
// One record of an emulated draw: its compute passes recorded (no pass open), what its draw binds and draws
typedef struct { VkDescriptorBufferInfo bi[4]; VkBuffer ab; VkDeviceSize ao; uint32_t vertices; } memu_rec;
enum { MEMU_RECS = 32 };
static struct { int n; uint32_t topo; memu_rec r[MEMU_RECS]; } g_md;   // the emulated draw in progress (vka_draw)
// groups: a direct draw's workgroups (task workgroups with a task program); rb: an indirect draw's record (its count at word rword of the buffer bound from rbase)
static int memu_record(const vka_dstate *d, const vka_mesh_emu *me, uint32_t groups, VkBuffer rb, VkDeviceSize rbase, uint32_t rword, memu_rec *out) {
    memset(out, 0, sizeof *out); memset(g_memu_bi, 0, sizeof g_memu_bi);
    const VkDeviceSize bw = (VkDeviceSize)me->block_words * 4;
    const uint32_t maxg = V.props.limits.maxComputeWorkGroupCount[0];
    VkDescriptorBufferInfo ia = {0};
    if (rb) {   // the record's count (at most cap), as the dispatch's arguments and, without a task program, the draw's
        uint32_t cap = (uint32_t)VKA_ENV("DM_VK_MESH_EMU_IND", 2048); if (cap > maxg) cap = maxg; if (!cap) cap = 1;
        if (!me->ts && (VkDeviceSize)cap * bw > memu_max()) cap = (uint32_t)(memu_max() / bw);
        if (!cap || !memu_cpu(4 * 8, &ia)) { g_me_why = "no room for its arguments"; return 0; }
        const VkDescriptorBufferInfo b[2] = {{rb, rbase, (VkDeviceSize)rword * 4 + 4}, ia};
        const uint32_t pc[3] = {rword, cap, me->ts ? 0 : me->group_vertices};
        if (!mh_run(2, b, pc)) { g_me_why = "no arguments pass"; return 0; }
        groups = cap;
    }
    if (!groups) return 1;   // (nothing drawn)
    if (groups > maxg) { g_me_why = "more workgroups than a dispatch takes"; return 0; }
    if (!me->ts) {
        if ((VkDeviceSize)groups * bw > memu_max() || !memu_cpu((VkDeviceSize)groups * bw, &g_memu_bi[NVN_DIRECT_MESH_EMU_OUTPUT])) { g_me_why = "no room for its output"; return 0; }
        if (!memu_stage(d, me->ms, 7, rb ? ia.buffer : VK_NULL_HANDLE, ia.offset, groups)) return 0;
        out->bi[NVN_DIRECT_MESH_EMU_OUTPUT] = g_memu_bi[NVN_DIRECT_MESH_EMU_OUTPUT];
        if (rb) { out->ab = ia.buffer; out->ao = ia.offset + 16; } else out->vertices = groups * me->group_vertices;
        return 1;
    }
    typeof(g_me[0]) *m = &g_me[g_me_cur[g_slot] - 1];
    if (!m->gpu.buf) { g_me_why = "no output arena"; return 0; }
    VkDescriptorBufferInfo *b = g_memu_bi;
    b[NVN_DIRECT_MESH_EMU_OUTPUT] = (VkDescriptorBufferInfo){m->gpu.buf, 0, m->gpu.size};
    const uint64_t tc = memu_t0();
    if (!memu_cpu((VkDeviceSize)groups * me->payload_stride * 4, &b[NVN_DIRECT_MESH_EMU_PAYLOAD]) || !memu_cpu((VkDeviceSize)groups * 4, &b[NVN_DIRECT_MESH_EMU_OFFSETS]) ||
        !memu_cpu(64, &b[NVN_DIRECT_MESH_EMU_ARGS])) { g_me_why = "no room for its task buffers"; return 0; }
    memu_t1(tc, "its task buffers (memu_cpu)");
    m->task = 1; g_me_task++;
    // 1. The task workgroups write their payloads (the mesh workgroups each asks for at word 1)
    if (!memu_stage(d, me->ts, 6, rb ? ia.buffer : VK_NULL_HANDLE, ia.offset, groups)) return 0;
    // 2. The distribution: each task's first mesh workgroup, the draw's place in the arena, the mesh dispatch's and the draw's arguments
    // (Shader::Backend::SPIRV::MeshEmulationDistributionConstants: tasks, payload words, arena words, block words, vertices a workgroup, the dispatch's limit)
    const uint32_t pc[6] = {groups, me->payload_stride, (uint32_t)(m->gpu.size / 4 < UINT32_MAX ? m->gpu.size / 4 : UINT32_MAX), me->block_words, me->group_vertices, maxg};
    const VkDescriptorBufferInfo db[5] = {b[NVN_DIRECT_MESH_EMU_PAYLOAD], b[NVN_DIRECT_MESH_EMU_OFFSETS], b[NVN_DIRECT_MESH_EMU_ARGS], {g_me_cnt.buf, g_me_cnt.off + (VkDeviceSize)(g_me_cur[g_slot] - 1) * V.sb_align, 4}, ia};
    const VkDescriptorBufferInfo keep[4] = {b[0], b[1], b[2], b[3]};
    uint64_t t = memu_t0();
    if (!mh_run(rb ? 1 : 0, db, pc)) { g_me_why = "no distribution pass"; return 0; }
    memu_t1(t, "the distribution pass");
    memcpy(g_memu_bi, keep, sizeof keep);
    // 3. The mesh workgroups the tasks asked for (as many as fit in the arena), each finding its task
    if (!memu_stage(d, me->ms, 7, b[NVN_DIRECT_MESH_EMU_ARGS].buffer, b[NVN_DIRECT_MESH_EMU_ARGS].offset, 0)) return 0;
    memcpy(out->bi, g_memu_bi, sizeof out->bi);
    out->ab = b[NVN_DIRECT_MESH_EMU_ARGS].buffer; out->ao = b[NVN_DIRECT_MESH_EMU_ARGS].offset + 16;
    return 1;
}
// The compute passes of emulated mesh draw dw (vka_draw, before its pass opens): 1 with g_md set, 0 = skip the draw (g_me_why says why)
static int memu_compute(const vka_dstate *d, const vka_mesh_emu *me, const p_draw *dw) {
    g_md.n = 0; g_me_why = "";
    g_md.topo = me->topology == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : me->topology == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    uint64_t t = memu_t0();
    if (!memu_ready()) { g_me_why = "no buffers"; return 0; }
    memu_t1(t, "its buffers (memu_ready)"); t = memu_t0();
    const int was = R.on; vka_rp_end();
    const int wrapped = memu_wrap();   // (EglantinePS5, DM_VK_MESH_EMU_RING_MB: the per-draw buffer from 0 again: the draws before are done with it first)
    if (!was || wrapped) vka_barrier(g_cb);   // (what the game's passes wrote that the programs read: culled lists, the records)
    memu_t1(t, "the pass end before it");
    int ok = 1;
    if (!dw->ind) { ok = memu_record(d, me, (uint32_t)dw->count, VK_NULL_HANDLE, 0, 0, &g_md.r[0]); g_md.n = ok; }
    else {
        uint32_t n = dw->mdi_max > 0 ? (uint32_t)dw->mdi_max : 1; const uint32_t st = dw->mdi_stride > 0 ? (uint32_t)dw->mdi_stride : 8;
        if (dw->mdi_cnt) { uint32_t c = 0; if (!cpu_read(dw->mdi_cnt, &c, 4)) { g_me_why = "its count is not readable"; ok = 0; } else if (c < n) n = c;
                           VRED_ONCE("mesh emulation: indirect-count mesh draws read their count on the CPU at replay"); }
        if (ok && n > MEMU_RECS) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 4) VRED("mesh emulation: a multi-draw of %u records: the first %d drawn", n, MEMU_RECS); n = MEMU_RECS; }
        for (uint32_t i = 0; ok && i < n; i++) {
            VkBuffer rb; VkDeviceSize ro;
            if (!vka_addr_np(dw->ind + (uint64_t)i * st, 4, &rb, &ro, VKA_NP_IND) || (ro & 3)) { g_me_why = "a record not in placed guest memory"; ok = 0; break; }
            const VkDeviceSize al = V.sb_align ? V.sb_align : 16, rbase = ro / al * al;
            if ((ok = memu_record(d, me, 0, rb, rbase, (uint32_t)((ro - rbase) / 4), &g_md.r[g_md.n]))) g_md.n++;
        }
        g_me_recs += g_md.n;
    }
    vka_dyn_invalidate();   // (the compute pipelines' sets and push constants: the draw's are bound again in full)
    if (!ok) { g_md.n = 0; g_me_fail++; return 0; }
    if (++g_me_draws % 8192 == 0) {
        VkDeviceSize held = 0; int nb = 0; for (int b = 0; b < NSLOT; b++) if (g_me[b].gpu.buf || g_me[b].cpu.buf) { held += g_me[b].gpu.size / (VkDeviceSize)(g_me[b].gpu.ref ? *g_me[b].gpu.ref : 1) + g_me[b].cpu.size / (VkDeviceSize)(g_me[b].cpu.ref ? *g_me[b].cpu.ref : 1); nb++; }   // (EglantinePS5: DM_VK_MESH_EMU_DECAY)
        VLOG("mesh emulation: %llu draws (%llu with a task program, %llu indirect records), %llu not drawn; this instance's buffers %.0f MiB in %d blocks (made at %.0f + %.0f MiB; %llu size cuts, %.0f MiB given back: DM_VK_MESH_EMU_DECAY); ring %s: the per-draw buffer began again %llu times, %.2f a submission, the largest draw of late %.1f MiB, a submission's draws in all %.0f MiB (DM_VK_MESH_EMU_RING_MB)",
             (unsigned long long)g_me_draws, (unsigned long long)g_me_task, (unsigned long long)g_me_recs, (unsigned long long)g_me_fail, held / 1048576.0, nb, memu_want(0) / 1048576.0, memu_want(1) / 1048576.0,
             (unsigned long long)g_me_decays, g_me_given / 1048576.0, memu_ring() ? "on" : "off", (unsigned long long)g_me_wraps, g_me_subs ? (double)g_me_wraps / (double)g_me_subs : 0.0, memu_draw_est() / 1048576.0, g_me_want[1] / 1048576.0);
    }
    return 1;
}
static void memu_destroy(void) {
    for (int s = 0; s < NSLOT; s++) { memu_free(&g_me[s].gpu); memu_free(&g_me[s].cpu); g_me[s].busy = 0; g_me_cur[s] = 0; }
    for (int w = 0; w < 4; w++) {
        if (g_mh[w].pipe) vk.vkDestroyPipeline(V.dev, g_mh[w].pipe, NULL);
        if (g_mh[w].layout) vk.vkDestroyPipelineLayout(V.dev, g_mh[w].layout, NULL);
        if (g_mh[w].dsl) vk.vkDestroyDescriptorSetLayout(V.dev, g_mh[w].dsl, NULL);
    }
    memset(&g_ixp, 0, sizeof g_ixp); memset(&g_ixo, 0, sizeof g_ixo); memset(g_ixo_told, 0, sizeof g_ixo_told); g_ixp_max = 0;   // (EglantinePS5: static memory too)
    memset(g_mh, 0, sizeof g_mh); memset(&g_me_cnt, 0, sizeof g_me_cnt);   // (the counters' static memory goes with vka_shader_destroy)
}
#ifdef VKA_NO_ENC   // (EglantinePS5: this instance's own last-key memo: it records on a worker thread)
static struct vka_pipe_memo *g_pmemo;
VkPipeline vka_gfx_pipeline_m(struct vka_pipe_memo **, vka_shader *const[VKA_NSTAGE], const vka_layout *, const vka_gkey *, int);
VkPipeline vka_gfx_pipeline_last_m(struct vka_pipe_memo **, int);
#define DT_PIPE_LOOKUP(sh, lay, k, wait) vka_gfx_pipeline_m(&g_pmemo, sh, lay, k, wait)
#define DT_PIPE_LAST(wait) vka_gfx_pipeline_last_m(&g_pmemo, wait)
#else   // (EglantinePS5: the replay thread's lookups tagged, vka.h VKA_A_PIPE)
#define DT_PIPE_LOOKUP(sh, lay, k, wait) ({ const int pa_ = vka_act_set(VKA_A_PIPE); const VkPipeline p_ = vka_gfx_pipeline(sh, lay, k, wait); vka_act_back(pa_); p_; })
#define DT_PIPE_LAST(wait) ({ const int pa_ = vka_act_set(VKA_A_PIPE); const VkPipeline p_ = vka_gfx_pipeline_last(wait); vka_act_back(pa_); p_; })
#endif
static void fr_ubo(uint64_t key, const vka_res *r, int n) {   // (DM_VK_FRAME_REC) the first 496 bytes of a stage's uniform buffers as the CPU wrote them: an exposure or a light handed over wrong
    for (int i = 0; i < n; i++) { if (r[i].what != VKA_R_BUF || r[i].desc != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || !r[i].addr) continue;
        uint8_t b[496]; const uint32_t m = r[i].size && r[i].size < sizeof b ? (uint32_t)r[i].size & ~3u : (uint32_t)sizeof b; if (!m || !cpu_read(r[i].addr, b, m)) continue;
        for (uint32_t k = 0; k * 124 < m; k++) vka_fr_val(b + k * 124, m - k * 124, key, r[i].binding, k); }
}
#ifndef VKA_NO_ENC
static void pd_ubo(const char *stage, const vka_res *r, int n) {   // the first 128 bytes of a stage's first three uniform buffers, as floats
    for (int i = 0, k = 0; i < n && k < 3; i++) {
        if (r[i].what != VKA_R_BUF || r[i].desc != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || !r[i].addr) continue;
        float f[32] = {0}; const size_t m = r[i].size && r[i].size < sizeof f ? (size_t)r[i].size & ~(size_t)3 : sizeof f; const int ok = cpu_read(r[i].addr, f, m); k++;
        char b[600]; size_t o = 0; b[0] = 0;
        for (size_t j = 0; j < m / 4 && o < sizeof b; j++) o += (size_t)snprintf(b + o, sizeof b - o, "%s%.5g", j % 4 ? " " : " | ", f[j]);
        vka_pd_log("pass dump:     %s uniform buffer %u at %#llx, %llu bytes%s:%s", stage, r[i].binding, (unsigned long long)r[i].addr, (unsigned long long)r[i].size, ok ? "" : " (NOT READABLE)", b);
    }
}
static void pd_draw(const vka_dstate *d, vka_shader *const sh[VKA_NSTAGE], const p_draw *dw, const p_draw_idx *di, const p_scissor *sc) {   // (EglantinePS5: DM_VK_PASS_DUMP; a draw with its bindings walked)
    const uint64_t vs = sh[0] ? sh[0]->key : sh[7] ? sh[7]->key : 0, fs = sh[1] ? sh[1]->key : 0;
    PD.draws++; if (sh[1]) pd_tids(g_wk.r[1], g_wk.n[1]);
    uint32_t ki = 0; while (ki < PD.nkey && !(PD.key[ki][0] == vs && PD.key[ki][1] == fs)) ki++;
    if (ki == PD.nkey) { if (ki < 64) { PD.key[ki][0] = vs; PD.key[PD.nkey++][1] = fs; } else if (!vka_pd_all) return; }
    else if (!vka_pd_all) return;
    char b[1200] = " vertex"; if (sh[0]) vka_pd_tex(g_wk.r[0], g_wk.n[0], b, sizeof b);
    size_t o = strlen(b); snprintf(b + o, sizeof b - o, ", pixel"); if (sh[1]) vka_pd_tex(g_wk.r[1], g_wk.n[1], b, sizeof b);
    const blend_st *l = &d->blend[0]; const ds_st *z = &d->ds;
    vka_pd_log("pass dump:   draw %u: vs %016llx fs %016llx, %d vertices%s; blend %#x (%u %u eq %u, alpha %u %u eq %u, advanced %u) mask %#x, depth test %u write %u func %u, stencil %u func %u/%u ref %#x, alpha test %u ref %g, discard %d, viewport %g %g %g %g;%s%s", PD.draws - 1,
         (unsigned long long)vs, (unsigned long long)fs, dw ? dw->count : di ? di->count : 0, (dw && dw->ind) || (di && di->ind) ? " (indirect)" : "", d->color.blend_en, (unsigned)l->src_rgb, (unsigned)l->dst_rgb, (unsigned)l->eq_rgb,
         (unsigned)l->src_a, (unsigned)l->dst_a, (unsigned)l->eq_a, (unsigned)l->adv, d->chmask.mask, (unsigned)z->dt, (unsigned)z->dw, (unsigned)z->df, (unsigned)z->st, (unsigned)z->sf_f, (unsigned)z->sf_b, d->st_ref[0], (unsigned)d->color.alpha_func, d->alpha_ref, d->rast_discard,
         d->vp[0][0], d->vp[0][1], d->vp[0][2], d->vp[0][3], b, sh[1] && g_wk.pool[1] ? "; reads the texture pool by index" : "");
    if (!vka_pd_all) return;
    if (sc) vka_pd_log("pass dump:     scissor %d %d %d %d, %d instances, cull %u", sc->x, sc->y, sc->w, sc->h, dw ? dw->instances : di ? di->instances : 0, (unsigned)d->poly.cull);
    if (sh[0] && di && !di->ind) vka_pd_geo(d, VI.a, VI.na, g_wk.r[0], g_wk.n[0], PD.step, PD.draws - 1, vs, di->ibuf, di->itype, di->count, di->base_vertex);   // (DM_VK_PASS_DUMP_GEO)
    if (sh[0]) pd_ubo("vertex", g_wk.r[0], g_wk.n[0]);
    if (sh[1]) pd_ubo("pixel", g_wk.r[1], g_wk.n[1]);
}
static void pd_q_close(int *k) { if (*k >= 0) vka_pd_ind_end(g_cb, *k); }   // (a draw given up after its query began)
static void pd_dispatch(const vka_shader *cs, const p_dispatch *dp) {   // after the dispatch and its barrier
    const uint32_t step = vka_pd_next(); const vka_res *r = g_wk.r[5]; const int n = g_wk.n[5]; int any = 0;
    static vka_res w[32]; int nw = 0;   // (its images: g_wk is another walk's once vka_tex_id_img records)
    char b[1200] = ""; vka_pd_tex(r, n, b, sizeof b);
    uint32_t g[3] = {(uint32_t)dp->x, (uint32_t)dp->y, (uint32_t)dp->z}; if (dp->ind && !cpu_read(dp->ind, g, sizeof g)) g[0] = g[1] = g[2] = 0;
    vka_pd_log("pass dump: dispatch %u: %016llx, %u x %u x %u groups%s of %ux%ux%u;%s%s", step, (unsigned long long)cs->key, g[0], g[1], g[2], dp->ind ? " (indirect: as the CPU sees the arguments now)" : "", cs->e->local[0], cs->e->local[1], cs->e->local[2], b,
         g_wk.pool[5] ? "; reads the texture pool by index" : "");
    PD.ntid = 0; pd_tids(r, n); for (int i = 0; i < n && nw < 32; i++) if (r[i].what == VKA_R_IMG && r[i].tid > 0) w[nw++] = r[i];
    any |= pd_reads();
    for (int i = 0; i < nw; i++) {
        uint32_t lv, l0; vka_tex_id_sub(w[i].tid, &lv, &l0); vka_img *im = vka_tex_id_img(w[i].tid, g_cb);
        if (!im) { vka_pd_log("pass dump:   sample: image T%d: NO IMAGE", w[i].tid); continue; }
        char c[40]; snprintf(c, sizeof c, "written, image T%d", w[i].tid); any |= vka_img_lv(im, &lv) && vka_pd_sample(g_cb, im, lv, l0, c);
    }
    if (any) vka_barrier(g_cb);
}
#endif
// EglantinePS5 (DM_VK_KEEP_DRAWN, live, default 1; 0 = every such draw is left out, as before): a draw whose pipeline is not made yet is left out for a frame or more when
// its targets were drawn before (R.again). For something new that is a late first sight. For something already on screen it is a flicker: grass, a shadow or a whole
// object is gone for a frame when a state change (light, distance, fog) wants another pipeline; run 423a left out ~1,100 draws in play. So what was drawn in the last
// frames is remembered in two ways, its geometry in this kind of target and its pair of shaders in it, and a draw that is known by either waits for its pipeline
static inline uint64_t kd_mix(uint64_t h, uint64_t v) { h = (h ^ v) * 0x9E3779B97F4A7C15ull; return h ^ (h >> 29); }
static void kd_keys(uint64_t out[2], vka_shader *const sh[VKA_NSTAGE], const p_set_rt *rt, int has_rt, const p_draw *dw, const p_draw_idx *di) {
    const tex_t *c = has_rt ? rt->color[0] : NULL, *z = has_rt ? rt->depth : NULL;
    uint64_t t = kd_mix(1, c ? (uint64_t)(uint32_t)c->d.format << 32 | (uint32_t)c->d.width : 0); t = kd_mix(t, z ? (uint64_t)(uint32_t)z->d.format << 32 | (uint32_t)z->d.width : 0);
    out[0] = kd_mix(kd_mix(t, sh[0] ? sh[0]->key : sh[7] ? sh[7]->key : 0), sh[1] ? sh[1]->key : 1);
    // (an indirect draw or one with no index buffer has no geometry of its own to know it by: its shaders only)
    out[1] = di && !di->ind && di->ibuf ? kd_mix(kd_mix(t ^ 0x5bd1e995u, di->ibuf), (uint64_t)(uint32_t)di->count << 32 | (uint32_t)di->base_vertex) : 0;
    (void)dw;
}
static void kd_mark(const uint64_t k[2]) {
    const uint32_t f = (uint32_t)vka_job_frame();
    for (int i = 0; i < 2; i++) if (k[i]) {
        _Atomic uint64_t *e = &vka_drawn_tab[k[i] & (VKA_DRAWN_N - 1)]; const uint64_t v = (k[i] >> 32) << 32 | f;
        if (atomic_load_explicit(e, memory_order_relaxed) != v) atomic_store_explicit(e, v, memory_order_relaxed);
    }
}
static int kd_seen(const uint64_t k[2]) {
    const uint32_t f = (uint32_t)vka_job_frame();
    for (int i = 0; i < 2; i++) if (k[i]) {
        const uint64_t v = atomic_load_explicit(&vka_drawn_tab[k[i] & (VKA_DRAWN_N - 1)], memory_order_relaxed);
        if (v >> 32 == k[i] >> 32 && f - (uint32_t)v <= 4u) return 1;
    }
    return 0;
}
// EglantinePS5 (DM_VK_SKIP_TELL, live, default 1; 0: counted only): each draw left out, told when it is, as vka_skip_report comes every 1800 presents and says neither when nor
// what: a picture wrong for one frame can then be laid beside the draws its frame went without. At most 32 lines in 10 s for a draw instance, the rest as a number.
// The frame is the submission's (vka_job_frame): the "guest" number of the shots
static void skip_tell(int line, const vka_dstate *d, vka_shader *const *sh, const p_set_rt *rt, int has_rt, const p_draw *dw, const p_draw_idx *di) {
    static uint64_t t0, over; static int n;
    if (!VKA_ENV("DM_VK_SKIP_TELL", 1)) return;
    const uint64_t t = now_ns();
    if (t - t0 > 10000000000ull) { if (over) VLOG("draw left out: %llu more in the 10 s before were not told", (unsigned long long)over); t0 = t; n = 0; over = 0; }
    if (n >= 32) { over++; return; }
    n++;
    const tex_t *c = has_rt && rt ? rt->color[0] : NULL, *z = has_rt && rt ? rt->depth : NULL;
    VLOG("draw left out: frame %llu, vka_draw.c line %d (%d): vs %016llx fs %016llx ms %016llx, %s %lld%s, instances %d, index buffer %#llx, color %ux%u format %#x, depth %ux%u, depth write %d, blend %#x", (unsigned long long)vka_job_frame(), line,
         line & 2047, sh && sh[0] ? (unsigned long long)sh[0]->key : 0ull, sh && sh[1] ? (unsigned long long)sh[1]->key : 0ull, sh && sh[7] ? (unsigned long long)sh[7]->key : 0ull, di ? "indices" : "vertices",
         (long long)(dw ? dw->count : di ? di->count : 0), (dw && dw->ind) || (di && di->ind) ? " (indirect)" : "", dw ? (int)dw->instances : di ? (int)di->instances : 0, di ? (unsigned long long)di->ibuf : 0ull,
         c ? (unsigned)c->d.width : 0u, c ? (unsigned)c->d.height : 0u, c ? (unsigned)c->d.format : 0u, z ? (unsigned)z->d.width : 0u, z ? (unsigned)z->d.height : 0u, (int)d->ds.dw, (unsigned)d->color.blend_en);
}
// EglantinePS5 (DM_VK_KEEP_NEW_MS=<ms a frame>, live, default 1000 since 2026-12-24: in effect none is left out; 0 = off): a draw left out for its pipeline that DM_VK_KEEP_DRAWN does not know by geometry or shaders waits too,
// while the frame has waited less than that for such draws. What is new to the replay is not always new on the screen: another level of detail of a rock, or a full-screen
// lighting pass (no index buffer: known by its shaders only) with another permutation, takes the place of what was drawn the frame before, and leaves a hole for a frame
static uint64_t g_kn_f, g_kn_ns;
static int kn_may(void) {
    const int ms = VKA_ENV("DM_VK_KEEP_NEW_MS", 1000); if (ms <= 0) return 0;
    const uint64_t f = vka_job_frame(); if (f != g_kn_f) { g_kn_f = f; g_kn_ns = 0; }
    return g_kn_ns < (uint64_t)ms * 1000000ull;
}
static void kept_tell(uint64_t ns, int isnew, int made, vka_shader *const sh[VKA_NSTAGE]) {   // a wait of 2 ms or more, with its frame
    if (isnew) g_kn_ns += ns;
    static uint64_t t0; static int n;
    if (ns < 2000000ull || !VKA_ENV("DM_VK_SKIP_TELL", 1)) return;
    const uint64_t t = now_ns(); if (t - t0 > 10000000000ull) { t0 = t; n = 0; }
    if (n++ < 16) VLOG("draw waited for its pipeline: frame %llu, %.1f ms, vs %016llx fs %016llx, %s%s", (unsigned long long)vka_job_frame(), (double)ns / 1e6, sh[0] ? (unsigned long long)sh[0]->key : 0ull, sh[1] ? (unsigned long long)sh[1]->key : 0ull,
                       isnew ? "not drawn before (DM_VK_KEEP_NEW_MS)" : "drawn before (DM_VK_KEEP_DRAWN)", made ? "" : ": still none");
}
void vka_draw(vka_dstate *d, const p_set_rt *rt, int has_rt, const p_scissor *sc, int has_sc, const p_draw *dw, const p_draw_idx *di) {
    g_rl.p = NULL; act_begin(); pn_begin();   // (EglantinePS5: DM_VK_RESOLVE_ONCE, DM_VK_ACT_CACHE, DM_VK_PROF)
    g_gp_ntid = 0;   // (EglantinePS5: this draw's textures, DM_VK_GPUPROF_DRAWS)
    if (!g_cb || !draws_on() || !statics()) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, NULL, rt, has_rt, dw, di); return; }
    if (!d->inited) vka_dstate_reset(d);
    // EglantinePS5 (DM_VK_XFB): nvnCommandBufferDrawTransformFeedback: as many vertices as the capture its control address names left (hle_nvn.c NVN_PRIM_TF)
    p_draw tfdw; int tfd = 0; if (dw && (dw->prim & NVN_PRIM_TF)) { tfdw = *dw; tfdw.prim &= ~NVN_PRIM_TF; dw = &tfdw; tfd = tf_on_(); }
    // An NVN2 mesh draw (hle_nvn.c): a multi-draw of them is one record, drawn whole below
    int mesh = dw && (dw->prim == NVN_PRIM_MESH || dw->prim == NVN_PRIM_MESH_3D);
    const vka_mesh_emu *emu = NULL; g_md.n = 0;   // Lichii: a mesh draw emulated ("Mesh emulation"): drawn as a vertex draw (mesh 0) after its compute passes
    uint64_t mdi = mesh ? 0 : dw ? dw->mdi_cnt : di->mdi_cnt; int mdi_i = dw ? dw->mdi_i : di->mdi_i;
    // An indirect-count multi-draw (hle_nvn.c records one draw per possible record): on a device with drawIndirectCount the first record draws them all with the count the
    // GPU reads (vkCmdDraw*IndirectCount, at most mdi_max), and the other records are skipped; else each record reads the count on the CPU at replay
    int mdi_gpu = mdi && V.draw_indirect_count && (dw ? dw->mdi_max : di->mdi_max) > 0;
    if (mdi_gpu && ((di && di->prim == NVN_DRAW_PRIMITIVE_QUADS) || (dw ? dw->prim : di->prim) == NVN_DRAW_PRIMITIVE_LINE_LOOP)) mdi_gpu = 0;   // (EglantinePS5: ix_compute writes one record's indices at a time)
    if (mdi_gpu && mdi_i > 0) return;
    if (mdi && !mdi_gpu) { uint32_t cnt = 0; if (!cpu_read(mdi, &cnt, 4) || (uint32_t)mdi_i >= cnt) return;   // past the multi-draw's count (read now: a count the GPU writes in this submission is not seen)
               VRED_ONCE("indirect-count multi-draws read their count on the CPU at replay"); }
    if (__builtin_expect(vka_dl_on, 0)) vka_dl_note(d, rt, has_rt, dw, di, NULL, 0);
    d->b.base_instance = mesh ? 0 : (uint32_t)(dw ? dw->base_instance : di->base_instance);   // (a 3D mesh draw's z: hle_nvn.c)
    vka_shader *sh[VKA_NSTAGE] = {0}; unsigned bad = 0;
    { const int pa = vka_act_set(VKA_A_RC_STATE); vka_rc_draw(d, mesh ? -1 : dw ? dw->prim : di->prim); vka_act_back(pa); }   // (EglantinePS5: tagged, vka.h) Lichii: the state shaders recompiled at this draw read (nvn_recompile.c)
    PT(0);
    // An NVN2 mesh draw (nvnCommandBufferDrawMeshTasks and its indirect, 3D and multi-draw forms, hle_nvn.c): the task (optional) and mesh shaders of one program, the
    // fragment stage's shader, in a mesh pipeline (vka_pso.c pstate_fill) drawn with vkCmdDrawMeshTasks*EXT: no vertex input, primitive type or index buffer
    if (mesh && vka_mesh_emu_on()) {   // Lichii: emulated ("Mesh emulation"): the program's task and mesh programs as compute shaders, a vertex shader, the pixel shader
        const prog_t *mp = d->bst[7];
        if (d->bst[1] && d->bst[1] != mp && vka_rc_prog_stage(d->bst[1], 7, NULL) >= 0) mp = d->bst[1];
        if (dw->prim == NVN_PRIM_MESH_3D) SKIP("3D mesh draw (nvnCommandBufferDrawMeshTasks3D) with the mesh emulation: skipped");
        if (!dw->ind && dw->count <= 0) return;
        if (!(emu = vka_rc_mesh_emu(mp, !vka_depth_zero()))) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return; }   // (logged once per program: nvn_recompile.c)
        if (emu->prim || emu->pid) { if (!vka_rc_mesh_emu_fs(d->bst[1], emu, &sh[1])) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return; } }   // (logged there)
        else {
            if (!resolve(d->bst[1], 1, &sh[1], &bad)) SKIP("mesh draw skipped: a program without shaders");
            if (bad) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return; }
        }
        if (sh[1] && (sh[1]->e->flags & DMSH_VK_F_MESH_PRIM)) SKIP("pixel shader %016llx reads per-primitive mesh outputs natively, with the mesh emulation: skipped", (unsigned long long)sh[1]->key);
        if (dw->prim == NVN_PRIM_MESH && !dw->ind && dw->first) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("mesh draw with first workgroup %d (count %d): drawn from 0 (the translated task / mesh shaders read their workgroup index with no base; open)", dw->first, dw->count); }
        if (d->tf_on) VRED_ONCE("transform feedback with a mesh draw: drawn without capture");
        sh[0] = emu->vs; mesh = 0;
    } else if (mesh) {
        if (!V.mesh) SKIP("mesh draw (nvnCommandBufferDrawMeshTasks) on a device without VK_EXT_mesh_shader (or DM_VK_MESH=0): skipped");
        // The program whose task and mesh shaders run: the fragment stage's when it has a mesh shader (a program's stages are bound together), else the one bound at the
        // mesh stage bit. Task and mesh come from the same program (a program's task shader feeds its own mesh shader)
        const prog_t *mp = d->bst[7];
        { vka_shader *m = NULL; unsigned b2 = 0; if (d->bst[1] && d->bst[1] != mp && resolve(d->bst[1], 7, &m, &b2) && (m || (b2 & 1u << 7))) mp = d->bst[1]; }
        if (!resolve(mp, 6, &sh[6], &bad) || !resolve(mp, 7, &sh[7], &bad) || !resolve(d->bst[1], 1, &sh[1], &bad)) SKIP("mesh draw skipped: a program without shaders");
        if (bad) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return; }   // a refused or missing shader (logged when it was made)
        if (!sh[7]) SKIP("mesh draw with no mesh shader bound: skipped");
        if (d->bst[6] && d->bst[6] != mp) VRED_ONCE("mesh draw: a program bound at the task stage bit apart from the mesh program; drawn with the mesh program's own task shader, if any");
        // A pixel shader with per-primitive inputs reads what its mesh shader writes per primitive (Vulkan matches only equally decorated interfaces). The other way round
        // (a mesh shader with per-primitive outputs, a pixel shader without the decoration: vk_android_build.py leaves a pixel shader also drawn with vertex shaders per
        // vertex) the flags cannot tell whether it reads those locations: a red line
        if (sh[1] && (sh[1]->e->flags & DMSH_VK_F_MESH_PRIM) && !(sh[7]->e->flags & DMSH_VK_F_MESH_PRIM))
            SKIP("mesh draw: pixel shader %016llx reads per-primitive inputs that mesh shader %016llx does not write: skipped", (unsigned long long)sh[1]->key, (unsigned long long)sh[7]->key);
        if (sh[1] && !(sh[1]->e->flags & DMSH_VK_F_MESH_PRIM) && (sh[7]->e->flags & DMSH_VK_F_MESH_PRIM))
            VRED_ONCE("mesh draw: mesh shader %016llx writes per-primitive outputs and pixel shader %016llx has no per-primitive inputs: any it reads there are undefined", (unsigned long long)sh[7]->key, (unsigned long long)sh[1]->key);
        if (dw->prim == NVN_PRIM_MESH && !dw->ind && dw->first) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("mesh draw with first workgroup %d (count %d): drawn from 0 (the translated task / mesh shaders read their workgroup index with no base; open)", dw->first, dw->count); }
        if (!dw->ind && (dw->count <= 0 || (dw->prim == NVN_PRIM_MESH_3D && (dw->instances <= 0 || dw->base_instance <= 0)))) return;
        if (dw->ind && (!vk.vkCmdDrawMeshTasksIndirectEXT || !vk.vkCmdDrawMeshTasksIndirectCountEXT)) SKIP("indirect mesh draw on a device without vkCmdDrawMeshTasksIndirect(Count)EXT: skipped");
        if (d->tf_on) VRED_ONCE("transform feedback with a mesh draw: drawn without capture");
    } else {
        for (int st = pl_take(d, dw ? dw->prim : di->prim, sh); st < 5; st++) if (!resolve(d->bst[st], st, &sh[st], &bad)) {   // (DM_VK_PROG_LAST)
            if (g_sa_skip) { g_sa_skip = 0; g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return; }   // (DM_VK_SHADER_ASYNC: counted by vka_sa_line2)
            SKIP("draw skipped: a program without shaders");
        }
        if (bad) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return; }   // a refused or missing shader (logged when it was made)
        if (!sh[0]) SKIP("draw with no vertex shader bound: skipped"); pl_keep(d, dw ? dw->prim : di->prim, sh);
        if (sh[1] && (sh[1]->e->flags & DMSH_VK_F_MESH_PRIM)) SKIP("pixel shader %016llx reads per-primitive mesh outputs and is drawn with a vertex shader: skipped", (unsigned long long)sh[1]->key);
    }
    // EglantinePS5 (DM_VK_XFB): a draw between BeginTransformFeedback and End: its last stage before the rasterizer in the variant that captures its outputs, and the bound
    // buffers those go to. Without either a draw that rasterizes nothing is skipped (nothing else would come of it), another is drawn without the capture
    const nvn_direct_xfb *cap = NULL; tf_arg capa;
    if (d->tf_on && !mesh && !emu) {
        if (tf_on_()) {
            const int ls = sh[2] ? 2 : sh[4] ? 4 : 0; vka_shader *const cs = vka_rc_xfb_shader(d->bst[ls], ls, d->rast_discard, &cap);
            if (cs && tf_buffers(d, cap, cs->key, &capa)) sh[ls] = cs; else cap = NULL;
        }
        if (!cap) {
            g_tf_lost++;
            if (d->rast_discard) SKIP("transform feedback: the capture of vertex shader %016llx is not made (%s): the draw is skipped", (unsigned long long)sh[0]->key, !V.xfb ? "no VK_EXT_transform_feedback" : tf_on_() ? "a red line before says why" : "DM_VK_XFB=0");
            VRED_ONCE("transform feedback: vertex shader %016llx is drawn without its capture", (unsigned long long)sh[0]->key);
        }
    }
    // EglantinePS5 (DM_VK_DISCARD_KEY, vka_pso.c vka_discard_key): a draw that rasterizes nothing has no fragments: the pixel shader the game left bound is not part of its pipeline (1),
    // nor are the targets' formats and the blending (2, below)
    const int dkey = d->rast_discard && !mesh && !emu ? vka_discard_key() : 0;
    if (dkey) sh[1] = NULL;
    tf_ent tfe = {0};
    if (tfd) {   // (no capture of that address known: what is there cannot be a count, as the replay keeps the offsets itself)
        if (!V.xfb_draw) SKIP("DrawTransformFeedback on a device without draws of a capture's length: skipped");
        if (!tf_find(dw->ind - 16, &tfe)) SKIP("DrawTransformFeedback of %#llx, where no transform feedback ended (or 16384 others since): skipped", (unsigned long long)(dw->ind - 16));
        if (!tfe.stride) return;   // (a capture without a draw: no vertices)
    }
    if (d->poly.cull == NVN_FACE_FRONT_AND_BACK && !d->rast_discard && !cap) return;
    int prim = dw ? dw->prim : di->prim, expand = 0;
    VkPrimitiveTopology topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;   // (a mesh pipeline's: every translated mesh shader outputs triangles)
    if (emu) topo = emu->topology == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : emu->topology == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    else if (!mesh) {
        topo = topology(prim, &expand);
        if (expand < 0) SKIP("primitive type %d not on Vulkan: the draw is skipped", prim);
        if (topo == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST) {   // (Lichii: the patch size is the pipeline's)
            if (!sh[4]) SKIP("patches drawn with no tessellation evaluation shader: skipped");
            if (!sh[3]) SKIP("patches drawn with tessellation evaluation shader %016llx and no control shader: NVN's default levels (outer %g %g %g %g, inner %g %g) need a control stage on Vulkan; skipped",
                             (unsigned long long)sh[4]->key, d->tess_outer[0], d->tess_outer[1], d->tess_outer[2], d->tess_outer[3], d->tess_inner[0], d->tess_inner[1]);
            if (d->patch < 1 || d->patch > (int)V.props.limits.maxTessellationPatchSize) SKIP("patch size %d: beyond the device's %u, skipped", d->patch, V.props.limits.maxTessellationPatchSize);
        }
    }
    uint64_t ind = dw ? dw->ind : di->ind;
    if (tfd && expand) SKIP("DrawTransformFeedback of quads or a line loop: skipped");
    // A geometry shader that writes memory makes those writes in the run that claims its primitive (vka_spv_gs_claim): a zeroed word per primitive at VKA_GS_CLAIM_BINDING.
    // Primitive IDs restart with each instance and an indirect draw's count is the GPU's, so those draws take the shader as it is (each run writing)
    g_claim_words = 0;
    if (sh[2] && sh[2]->gs_fx > 0) {
        int inst_n = dw ? dw->instances : di->instances;
        if (!ind && inst_n <= 1) { int32_t c = dw ? dw->count : di->count; g_claim_words = c > 0 ? (uint32_t)c : 1; }
        else VRED_ONCE("geometry shader %016llx writes memory in an %s draw: drawn without the claim, its writes repeated by the device's runs of each primitive", (unsigned long long)sh[2]->key, ind ? "indirect" : "instanced");
    }
    // EglantinePS5 (DM_VK_GS_SKIP, diagnosis, default 0): 1 = draws with a geometry shader that writes memory are skipped, 2 = every draw with a geometry shader.
    // An older sports game (library run 2026-12-21): the PS5's GPU stopped in the first frame that drew with four new such shaders (frame 1430, submission 1470)
    // More of the same diagnosis (all default off). DM_VK_GS_ONLY=<key, hex>: of the draws whose geometry shader writes memory, only that shader's are drawn.
    // DM_VK_GS_MAX=<n>: only the first n of them in each frame. DM_VK_IND_SKIP=1: indirect draws are skipped (do they draw what such a shader wrote?).
    // DM_VK_GS_NOWRITE=1: the claim words start taken, so no run writes memory (the shader, its pipeline and what it emits as they are; needs DM_VK_GS_CLAIM on).
    // DM_VK_GS_SYNC=1: the pass ends and a full barrier follows each such draw (whatever reads its writes next waits for them)
    int gs_sync = 0;
    if (sh[2] && sh[2]->gs_fx > 0) {
        static uint64_t only; static int only_set = -1, max_n = -2; static uint64_t max_frame = ~0ull; static int max_seen;
        if (only_set < 0) { const char *e = getenv("DM_VK_GS_ONLY"); only = e && *e ? strtoull(e, NULL, 16) : 0; only_set = e && *e; }
        if (max_n == -2) { const char *e = getenv("DM_VK_GS_MAX"); max_n = e && *e ? atoi(e) : -1; }
        if (only_set && sh[2]->key != only) SKIP("geometry shader %016llx: its draws are skipped (DM_VK_GS_ONLY)", (unsigned long long)sh[2]->key);
        if (max_n >= 0) {
            const uint64_t f = vka_job_frame(); if (f != max_frame) { max_frame = f; max_seen = 0; }
            if (max_seen++ >= max_n) SKIP("geometry shader %016llx: draw %d of its frame skipped (DM_VK_GS_MAX=%d)", (unsigned long long)sh[2]->key, max_seen, max_n);
        }
        gs_sync = VKA_ENV("DM_VK_GS_SYNC", 0);
    }
    if (ind && VKA_ENV("DM_VK_IND_SKIP", 0)) SKIP("an indirect draw: skipped (DM_VK_IND_SKIP)");
    if (sh[2]) { const int gsk = VKA_ENV("DM_VK_GS_SKIP", 0); if (gsk >= 2 || (gsk == 1 && sh[2]->gs_fx > 0)) SKIP("geometry shader %016llx: its draws are skipped (DM_VK_GS_SKIP=%d)", (unsigned long long)sh[2]->key, gsk); }
    if (draw_hidden((const vka_shader *const *)sh)) return; else if (expand && ind && !ind_expand_on()) SKIP("an indirect draw of quads or a line loop: skipped (DM_VK_IND_EXPAND=0)");

    PT(1);
    const int keepd = VKA_ENV("DM_VK_KEEP_DRAWN", 1) != 0; uint64_t kdk[2] = {0, 0};   // (EglantinePS5: kd_keys; here, the shaders final, for DM_VK_DRAW_PF)
    if (keepd) { kd_keys(kdk, sh, rt, has_rt, dw, di); dpf_kd(kdk); }
    // The draw's shaders' layout from the memo (layouts live as long as the device): the layout table's lock and hash a draw otherwise
    vka_layout lay;
    if (!layout_get(sh, 0, &lay)) SKIP("draw skipped: no pipeline layout");
    // Images first used by this draw are made (cleared or uploaded) outside the render pass, then the pass opens over the bound targets
    PT(2);
    // (EglantinePS5, DM_VK_MESH_CS_ASYNC) the last pass's R.again when it was over these targets (memu_compute ends it; the draw opens it again): unknown = may not skip
    g_me_skip_ok = emu && R.again && rt_same(rt, has_rt, &R.rt, R.has_rt); g_me_pending = 0;
    int memu_pa = emu ? vka_act_set(VKA_A_MESH_EMU) : -1; const int memu_ok = !emu || memu_compute(d, emu, dw); vka_act_back(memu_pa);   // (EglantinePS5: tagged, vka.h)
    if (!memu_ok && g_me_pending) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return; }   // (its pipeline comes from the asynchronous threads: counted there, no red line)
    if (!memu_ok) {   // (Lichii: its compute passes, outside the pass)
        static uint64_t seen[64]; static int ns; int k2 = 0; for (; k2 < ns && seen[k2] != emu->key; k2++) {}
        if (k2 == ns && ns < 64) { seen[ns++] = emu->key; VRED("mesh emulation: a draw of %016llx skipped: %s", (unsigned long long)emu->key, g_me_why); }
        g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return;
    }
    if (emu && !g_md.n) return;   // (no workgroups)
    if (expand && ind && !ix_compute(dw, di, expand, mdi_gpu ? (uint32_t)(dw ? dw->mdi_max : di->mdi_max) : 1, mdi_gpu ? mdi : 0))   // (EglantinePS5: its compute passes, outside the pass)
        SKIP("an indirect draw of quads or a line loop, record at %#llx: skipped: %s", (unsigned long long)ind, g_ix_why);
    uint64_t pi0_ = g_pn ? cntvct() : 0;
    walk_all(d, sh);
    uint64_t pi1_ = g_pn ? cntvct() : 0;
    if (make_images(d, sh, 1)) { vka_rp_end(); make_images(d, sh, 0); }
    if (g_pn) { uint64_t pi2_ = cntvct(); g_pi[0] += pi1_ - pi0_; g_pi[1] += pi2_ - pi1_; }
    // EglantinePS5 (DM_VK_XFB): what a pass captured is there for the draws after it once the pass ended (its full barrier): before the first draw that does not capture (it may
    // read the buffers as vertices, indices or shader memory), and before a capture that goes on from the offsets the last draw left. Captures begun anew stay in one
    // pass (skinning is many of them in a row); one that reads another's output has the game's own barrier before it, which ends the pass (R.swrite)
    if (R.on && R.tf && (!cap || !d->tf_fresh)) vka_rp_end();
    if (R.on && R.bar_pending && bar_hazard(sh, d)) { g_bar_late++; vka_rp_end(); }   // the game barrier taken inside the pass is needed here: the pass ends (its full barrier) first
    if (vka_nan_on() >= 2 && sh[1] && !d->rast_discard && vka_nan_probe(sh[1]->key)) {   // DM_VK_NANSCAN_FS: this draw's sampled textures, scanned before it
        char why[8]; int n = vka_walk(&d->b, 1, sh[1]->e, sh[1]->b, sh[1]->lib->h->ssbo_align, 0, rd_cb, NULL, g_res, 512, NULL, why, sizeof why), m = 0;
        static vka_img *ims[64]; static int bs[64], ts[64];
        for (int i = 0; i < n && m < 64; i++) if (g_res[i].what == VKA_R_TEX && g_res[i].tid) { ims[m] = vka_tex_id_img(g_res[i].tid, g_cb); bs[m] = g_res[i].binding; ts[m++] = g_res[i].tid;
            static _Atomic int nd; if (atomic_fetch_add(&nd, 1) < 32) { char why[320]; vka_tex_id_desc(g_res[i].tid, why, sizeof why); vka_img *im = ims[m - 1];
                if (getenv("DM_VK_NANSCAN_DUMP") && im && im->d.format >= 0x79 && im->d.format <= 0x94) vka_tex_id_dump(g_res[i].tid);
                vka_tex_id_check(g_res[i].tid);
                VLOG("NaN scan: input binding %u dim %#x texture ID %d sampler %d: %s; image inited %d gpu_owned %d track %d", g_res[i].binding, g_res[i].dim, g_res[i].tid, g_res[i].sid, why, im ? im->inited : -1, im ? im->gpu_owned : -1, im ? im->track : -1); } }
        int on = R.on; vka_rp_end(); (void)on;
        vka_nan_inputs(g_cb, ims, bs, ts, m);
    }
    vka_span mrec = {0};
    if (mesh && ind && dw->prim == NVN_PRIM_MESH && !mesh_records(dw, &mrec))
        SKIP("indirect mesh draw: records at %#llx (%d, stride %d) not in one placed segment: skipped", (unsigned long long)ind, dw->mdi_max, dw->mdi_stride);
    uint64_t pi3_ = g_pn ? cntvct() : 0;
    if (!rp_begin(rt, has_rt, d)) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return; }
    if (R.nci && !d->rast_discard && VKA_ENV("DM_VK_FB_LOOP", 1) && fb_loop_able()) {   // (EglantinePS5: above rp_begin)
        const uint32_t fl = fb_loop_find(sh);
        if (__builtin_expect((fl & ~(R.floop | R.floopx)) != 0, 0)) {
            g_floop_want = R.floop | fl; vka_rp_end();
            const int ok = rp_begin(rt, has_rt, d); g_floop_want = 0;
            if (!ok) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return; }
        }
    }
    if (g_pn) g_pi[2] += cntvct() - pi3_;
    uint64_t pi4_ = g_pn ? cntvct() : 0;
    if (cap) R.swrite = R.tf = 1;
    const int dwr = cap || draw_writes(sh, d); if (dwr) R.swrite = 1;   // (a game barrier in this pass from now on ends it: vka_rp_game_barrier; EglantinePS5: asked once a draw)
    {   // (EglantinePS5: for a GPU hang's report, vka.h vka_hang_note)
        const int gsw = sh[2] && sh[2]->gs_fx > 0, near = !gsw && vka_hang_note_near();   // (EglantinePS5: asked once a draw; a geometry shader's note below makes it 1, and asks no more)
        if (gsw || (ind && near))
            vka_hang_note(gsw ? 'G' : 'I', sh[2] ? sh[2]->key : 0, sh[0] ? sh[0]->key : 0, sh[1] ? sh[1]->key : 0, dw ? dw->prim : di->prim, dw ? dw->count : di->count,
                          dw ? dw->instances : di->instances, ind, !dw, dw ? 0 : di->ibuf, R.area.extent.width, R.area.extent.height, R.layers, d->rast_discard, cpu_read);
        if (gsw) { for (int r = 0; r < 4; r++) if (d->b.ssbo[2][r].addr) vka_hang_note_mem('S', d->b.ssbo[2][r].addr, d->b.ssbo[2][r].size, (uint64_t)r, NULL, 0, cpu_read); }
        else if (ind && near) vka_hang_note_mem('A', ind, dw ? 16 : 20, 0, NULL, 0, cpu_read);
        if (near && draw_writes(sh, d)) for (int st = 0; st < VKA_NSTAGE; st++) if (sh[st]) hang_note_ssbos('W', d, st, sh[st]->key);
        if (near && draw_writes(sh, d)) {   // and what else can leave its writes out: its count, instances and scissor, and guest memory's table
            const uint32_t v[6] = {(uint32_t)(dw ? dw->instances : di->instances), has_sc ? 1u : 0u, has_sc ? (uint32_t)sc->x : 0, has_sc ? (uint32_t)sc->y : 0, has_sc ? (uint32_t)sc->w : 0, has_sc ? (uint32_t)sc->h : 0};
            vka_hang_note_mem('D', 0, (uint64_t)(dw ? dw->count : di->count), sh[0] ? sh[0]->key : 0, v, sizeof v, cpu_read);
        }
    }
    d->b.samples = R.samples;
    uint32_t vsw; memcpy(&vsw, d->vp_sw[0], 4);   // (stored XOR the identity: 0 unchanged; 0x100 alone, y negated, is a viewport flip below)
    const vka_shader *fs = d->rast_discard ? NULL : sh[1];
    // EglantinePS5 (DM_VK_DIRTY): the last draw's key, vertex input (VI) and pipeline entry again when nothing they are made from changed: the state group (VKA_DG_PIPE),
    // the shaders and their layout, the pass (a pass begun or ended forgets PM), the draw's topology class, a mesh pipeline, a geometry shader's claim, the depth mode and
    // the live switches (DM_VK_FOUT_RETYPE). The entry's pipeline is read again (vka_gfx_pipeline_last), as the key's lookup would
    const int dirty = dirty_on();
    const uint8_t ktopo = mesh ? 0 : (uint8_t)topo_class(topo), kmesh = (uint8_t)(mesh != 0), kgs = (uint8_t)(g_claim_words != 0 || (sh[2] && sh[2]->gs_fx > 0 && vka_gs_one())), kdz = (uint8_t)(vka_depth_zero() != 0);
    const uint32_t envg = atomic_load_explicit(&vka_env_gen, memory_order_relaxed);
    if (dirty) g_dt_draws++;
    const int key_again = dirty && PM.valid && PM.gen == d->dgen[VKA_DG_PIPE] && PM.layout == lay.layout && PM.topo == ktopo && PM.mesh == kmesh && PM.gs_fx == kgs && PM.dz == kdz &&
                          PM.envg == envg && !memcmp(PM.sh, sh, sizeof PM.sh);
    int kexcl, katest = 0; VkPipeline p;   // (katest, EglantinePS5: the pixel module has the alpha test, vka_shader_atest_module: its reference is pushed)
    // EglantinePS5 (DM_VK_COND_WAIT, live, default 0): 1 = a draw let through by a render condition that skipped it before (vka_dstate.cond_once) is not skipped for a pipeline
    // not made yet: it is made on the frame path, as for targets not drawn in the frames before. A game that sets a condition's word, draws under it and has the GPU
    // clear the word again (an older sports game, a team shooter) draws there once, and never repeats a draw that was skipped. Costs a compile on the frame path
    // EglantinePS5 (DM_VK_KEEP_WRITES, live, default 1; 0 = left out too, as before): nor is a draw that writes memory: what it writes is work of the GPU's that others build on,
    // not a picture that comes a frame later. An older sports game resets the records of its triangle culling with one point draw a frame (vs 588e242a52f5f7aa); a new
    // scene's targets want another pipeline of it, and with no cache to have it from it was left out: the culling then counted on from old index bytes and the indirect
    // draws after it took ~84 million indices and as many instances: the GPU hung (runs sp422, sp424a: the draw is noted, guest memory's table never made for it)
    const int kwr = cap || (VKA_ENV("DM_VK_KEEP_WRITES", 1) && dwr);   // (cap, DM_VK_XFB: a capture is such a write)
    const int may_skip = R.again && !kwr && !(d->cond_once && VKA_ENV("DM_VK_COND_WAIT", 0));
    if (key_again) {
        g_dt_key++;
        if (g_pn) g_pi[3] += cntvct() - pi4_;
        PT(3);
        PT(4);
        kexcl = PM.excl; katest = PM.atest;
        p = DT_PIPE_LAST(kwr ? 2 : !may_skip);
        if (!p && may_skip) { const int seen = keepd && kd_seen(kdk);
            if (seen || kn_may()) { const uint64_t t0 = now_ns(); p = DT_PIPE_LAST(1); const uint64_t w = now_ns() - t0; atomic_fetch_add(&vka_kept_n, 1); atomic_fetch_add(&vka_kept_ns, w); kept_tell(w, !seen, p != VK_NULL_HANDLE, sh); } }
    } else {
        PM.valid = 0;   // (VI is rebuilt below)
        vka_gkey k; memset(&k, 0, V.vin_dyn ? offsetof(vka_gkey, va) : sizeof k);   // (va, vb: only without vertex input dynamic state, vin_build; the pipeline lookup reads no further then)
        k.ncolor = (uint8_t)R.ncolor; k.samples = (uint8_t)R.samples; k.dfmt = R.df; k.sfmt = R.sf;
        k.topo = mesh ? 0 : (uint8_t)topo_class(topo);
        k.poly_mode = (uint8_t)(d->poly.mode == NVN_POLYGON_MODE_LINE && V.fill_lines ? VK_POLYGON_MODE_LINE : d->poly.mode == NVN_POLYGON_MODE_POINT && V.fill_lines ? VK_POLYGON_MODE_POINT : VK_POLYGON_MODE_FILL);
        k.depth_clamp = d->depth_clamp && V.depth_clamp; k.a2c = d->ms.a2c != 0;
        // Lichii: the sample mask, the patch size, conservative rasterization, the provoking vertex, viewport swizzles, the exclusive scissor, VRS
        k.sample_mask = (uint16_t)(d->sample_mask & ((1u << k.samples) - 1));
        if (!mesh && (sh[3] || sh[4])) k.patch = (uint8_t)d->patch;
        if (d->cons) {
            if (!V.cons) VRED_ONCE("conservative rasterization and no VK_EXT_conservative_rasterization: drawn without it");
            else { k.cons = 1; k.dilate = (uint8_t)(d->dilate * 4.0f + 0.5f); }
            if (d->cons_mode) VRED_ONCE("conservative rasterization mode %d (snapping before rasterization) has no Vulkan equivalent: drawn as mode 0", d->cons_mode);
            if (d->subpixel_bias[0] || d->subpixel_bias[1]) VRED_ONCE("subpixel precision bias %d,%d has no Vulkan equivalent: drawn without it", d->subpixel_bias[0], d->subpixel_bias[1]);
        }
        if (d->provoking == 1) { if (V.provoking_last) k.provoking_last = 1; else VRED_ONCE("the last vertex provokes and the device cannot (VK_EXT_provoking_vertex provokingVertexLast): the first does"); }
        if (vsw && vsw != 0x100) { if (V.vp_swizzle) memcpy(k.vp_sw, d->vp_sw[0], 4);
                                   else VRED_ONCE("viewport swizzle %d,%d,%d,%d and no VK_NV_viewport_swizzle: drawn unswizzled", d->vp_sw[0][0], d->vp_sw[0][1] ^ 2, d->vp_sw[0][2] ^ 4, d->vp_sw[0][3] ^ 6); }
        const int excl = d->excl_on && d->excl_n > 0 && d->excl[0][2] > 0 && d->excl[0][3] > 0;
        if (excl) { if (V.excl_scissor) k.excl = 1; else VRED_ONCE("an exclusive scissor and no VK_NV_scissor_exclusive: drawn without it"); }
        k.vrs = R.vrs > 0;
        if (d->color.logic_op != NVN_LOGIC_OP_COPY && V.logic_op) { k.logic_en = 1; k.logic_op = (uint8_t)d->color.logic_op; }
        k.gl_depth = !vka_depth_zero();
        // The pixel shader's module (android/SHADERS.md "Variants"): MOD_UINT when every target it writes is a UINT attachment, MOD_UINT_MIXED when the UINT ones are exactly its
        // uint_mask, MOD_DUAL when target 0 blends with a SRC1 factor; else the base. The alpha test is the base's specialization constant in every variant
        uint32_t umask = 0, amask = 0;
        for (uint32_t i = 0; i < R.ncolor; i++) if (R.cf[i]) { amask |= 1u << i; if (R.ckind[i] == 1) umask |= 1u << i; }
        int variant = DMSH_VK_MOD_BASE;
        if (fs) {
            uint32_t fm = fs->e->fout_mask;
            if ((umask & fm) && (umask & fm) == (amask & fm) && vka_shlib_module(fs->lib, fs->e, DMSH_VK_MOD_UINT)) variant = DMSH_VK_MOD_UINT;
            else if ((umask & fm) && fs->e->uint_mask == (umask & fm) && vka_shlib_module(fs->lib, fs->e, DMSH_VK_MOD_UINT_MIXED)) variant = DMSH_VK_MOD_UINT_MIXED;
            else if ((d->color.blend_en & 1) && V.dual_src && vka_shlib_module(fs->lib, fs->e, DMSH_VK_MOD_DUAL)) {
                blend_st b0 = adv_blend(d->blend[0]);
                if (is_src1(b0.src_rgb) || is_src1(b0.dst_rgb) || is_src1(b0.src_a) || is_src1(b0.dst_a)) variant = DMSH_VK_MOD_DUAL;
            }
            if ((fs->e->flags & DMSH_VK_F_ALPHA_TEST) && d->color.alpha_func != NVN_ALPHA_FUNC_ALWAYS) k.alpha_func = (uint8_t)d->color.alpha_func;
        }
        // No library variant for a float output into an integer attachment (the library has MOD_UINT only for outputs made of integer bits or constants): the base module
        // with those outputs retyped as the integer vectors of their bits (VKA_FS_RETYPE, vka_spv_fout_retype), which is what the hardware writes. DM_VK_FOUT_RETYPE=0: not written, as before
        // Only a module that was rewritten is used (one the rewrite refuses falls back to the base module, whose float outputs those targets then do not take: written = 0 below).
        // MOD_UINT_MIXED / MOD_DUAL pipelines keep their variant; a float output there into another integer target stays unwritten (open)
        if (fs && variant == DMSH_VK_MOD_BASE && VKA_ENV("DM_VK_FOUT_RETYPE", 1)) {
            uint32_t fu = 0, fsm = 0;
            for (uint32_t i = 0; i < R.ncolor; i++) if (R.cf[i] && (R.ckind[i] == 1 || R.ckind[i] == 2) && (fs->e->fout_mask >> i & 1) && (fs->e->fout_types >> (2 * i) & 3) == DMSH_VK_TYPE_FLOAT) { if (R.ckind[i] == 1) fu |= 1u << i; else fsm |= 1u << i; }
            if ((fu | fsm) && vka_shader_fout_retyped((vka_shader *)fs, fu, fsm)) variant = VKA_FS_RETYPE;
        }
        // EglantinePS5 (DM_VK_ALPHA_TEST, live, default 1; 0: not tested, as before): the alpha test on a shader the library has no test in (all of the run-time recompiler's):
        // written into its module (vka_shader_atest_module), its reference pushed at the draw (aref_push). Not on integer outputs, which have no alpha test
        if (fs && !(fs->e->flags & DMSH_VK_F_ALPHA_TEST) && d->color.alpha_func > 0 && d->color.alpha_func < NVN_ALPHA_FUNC_ALWAYS && (fs->e->fout_mask & 1) &&
            (variant == DMSH_VK_MOD_BASE || variant == DMSH_VK_MOD_DUAL) && VKA_ENV("DM_VK_ALPHA_TEST", 1)) { k.alpha_func = (uint8_t)d->color.alpha_func; katest = 1; }
        k.fs_variant = (uint8_t)variant; k.gs_fx = kgs;
        int src1_used = 0;
        for (uint32_t i = 0; i < R.ncolor; i++) {
            k.cfmt[i] = R.cf[i];
            if (!R.cf[i]) continue;
            uint32_t m = d->chmask.mask >> (4 * i) & 0xf;
            int written = fs && (fs->e->fout_mask >> i & 1);
            int out_cls = !fs ? 0 : variant == DMSH_VK_MOD_UINT || (variant == DMSH_VK_MOD_UINT_MIXED && (fs->e->uint_mask >> i & 1)) ? DMSH_VK_TYPE_UINT : (int)(fs->e->fout_types >> (2 * i) & 3);
            int att_cls = R.ckind[i] == 1 ? DMSH_VK_TYPE_UINT : R.ckind[i] == 2 ? DMSH_VK_TYPE_SINT : DMSH_VK_TYPE_FLOAT;
            if (variant == VKA_FS_RETYPE && out_cls == DMSH_VK_TYPE_FLOAT && att_cls != DMSH_VK_TYPE_FLOAT) out_cls = att_cls;   // (retyped in the module: vka_pso.c fout_masks)
            if (written && out_cls != att_cls) {   // Vulkan leaves a class mismatch undefined: the target is not written (SINT attachments have no variant yet)
                static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("fragment shader %016llx writes a %s output to a %s target %u: that target is not written", (unsigned long long)fs->key,
                                                                           out_cls == 0 ? "float" : out_cls == 1 ? "sint" : "uint", att_cls == 0 ? "float" : att_cls == 1 ? "sint" : "uint", i);
                written = 0;
            }
            k.att[i].mask = written ? (uint8_t)m : 0;   // outputs the shader does not write leave the target as it was (Maxwell writes only the shader's outputs)
            if (written && (d->color.blend_en >> i & 1) && att_cls == DMSH_VK_TYPE_FLOAT) {
                blend_st b = adv_blend(d->blend[i]);
                if (variant != DMSH_VK_MOD_DUAL && (is_src1(b.src_rgb) || is_src1(b.dst_rgb) || is_src1(b.src_a) || is_src1(b.dst_a))) {   // no second source: it reads as zero
                    src1_used = 1; b.src_rgb = zero_src1(b.src_rgb); b.dst_rgb = zero_src1(b.dst_rgb); b.src_a = zero_src1(b.src_a); b.dst_a = zero_src1(b.dst_a); }
                k.att[i] = (typeof(k.att[i])){1, (uint8_t)bfac(b.src_rgb), (uint8_t)bfac(b.dst_rgb), (uint8_t)bop(b.eq_rgb), (uint8_t)bfac(b.src_a), (uint8_t)bfac(b.dst_a), (uint8_t)bop(b.eq_a), (uint8_t)m};
            }
        }
        if (dkey >= 2) { k.ncolor = 0; memset(k.cfmt, 0, sizeof k.cfmt); memset(k.att, 0, sizeof k.att); k.dfmt = k.sfmt = 0; k.a2c = k.logic_en = k.logic_op = 0; }   // (EglantinePS5, DM_VK_DISCARD_KEY)
        if (src1_used) VRED_ONCE("a SRC1 blend factor with no dual-source module (MOD_DUAL; the profile's dual_want.tsv) or no dualSrcBlend: the second source reads as zero");
        if (g_pn) g_pi[3] += cntvct() - pi4_;
        PT(3);
        if (!mesh) vin_build(d, sh[0], &k);
        PT(4);
        p = DT_PIPE_LOOKUP(sh, &lay, &k, kwr ? 2 : !may_skip);
        if (!p && may_skip) { const int seen = keepd && kd_seen(kdk);
            if (seen || kn_may()) { const uint64_t t0 = now_ns(); p = DT_PIPE_LAST(1); const uint64_t w = now_ns() - t0; atomic_fetch_add(&vka_kept_n, 1); atomic_fetch_add(&vka_kept_ns, w); kept_tell(w, !seen, p != VK_NULL_HANDLE, sh); } }
        kexcl = k.excl;
        if (p && dirty) { PM.valid = 1; PM.gen = d->dgen[VKA_DG_PIPE]; memcpy(PM.sh, sh, sizeof PM.sh); PM.layout = lay.layout; PM.envg = envg;
                          PM.topo = ktopo; PM.mesh = kmesh; PM.gs_fx = kgs; PM.dz = kdz; PM.excl = (uint8_t)(k.excl != 0); PM.atest = (uint8_t)katest; }
    }
    if (!p || d->cond_once) cond_log(d, sh, rt, has_rt, p != VK_NULL_HANDLE);
#ifndef VKA_NO_ENC
    if (!p && vka_pd_live) vka_pd_log("pass dump:   draw of vs %016llx fs %016llx NOT MADE: its pipeline is not there%s", sh[0] ? (unsigned long long)sh[0]->key : 0ull, sh[1] ? (unsigned long long)sh[1]->key : 0ull, may_skip ? " (yet)" : "");
#endif
    if (!p) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return; }
    if (keepd) kd_mark(kdk);
    if (!DY.valid || !g_dyn_filter || DY.pipe != p) { vk.vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p); DY.pipe = p; g_vin_binds++;
        // (EglantinePS5, DM_VK_VIN_KEEP: the vertex input set again only at a bind to or from a mesh pipeline, which has none, and after vka_dyn_invalidate, VB.valid)
        if (!g_vin_keep || mesh || g_vin_mesh || !DY.valid) VB.vin_stale = 1; else g_vin_kept++;
        g_vin_mesh = mesh != 0; }
    if (__builtin_expect(vka_fr_live >= 2, 0)) vka_fr_fs = fs ? fs->key : 0;
    VKA_FR(FR_DRAW, (mesh ? sh[7]->key : sh[0] ? sh[0]->key : 0) ^ (fs ? fs->key * 3 : 0), 0);   // (EglantinePS5: DM_VK_FRAME_REC)
    if (vka_nan_on()) vka_nan_draw(mesh ? sh[7]->key : sh[0]->key, fs ? fs->key : 0);
    PT(5);
    if (emu) memcpy(g_memu_bi, g_md.r[0].bi, sizeof g_memu_bi);   // (Lichii: what its vertex shader reads)
    if (!bind_sets(d, sh, &lay, VK_PIPELINE_BIND_POINT_GRAPHICS, NULL)) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0), skip_tell(__LINE__, d, sh, rt, has_rt, dw, di); return; }
    if (__builtin_expect(katest, 0)) aref_push(lay.layout, d->alpha_ref);
    if (__builtin_expect(vka_fr_live, 0) && !mesh && fs && ((dw && !dw->ind && dw->count <= 6) || (di && !di->ind && di->count <= 6))) fr_ubo(fs->key, g_wk.r[1], g_wk.n[1]);   // (a full-screen step, mostly)
#ifndef VKA_NO_ENC
    if (vka_pd_live) pd_draw(d, sh, dw, di, has_sc ? sc : NULL);   // (EglantinePS5: DM_VK_PASS_DUMP)
#endif
    PT(6);
    if (!mesh) {   // (EglantinePS5, DM_VK_DIRTY: VI, the streams' buffers and the segment table as the last vin_bind read them, its bindings still held: it would bind nothing)
        if (dirty && VBM.valid && VB.valid && g_vb_filter && (!V.vin_dyn || !VB.vin_stale) && VBM.vi == g_vi_serial && VBM.gen == d->dgen[VKA_DG_VBUF] && VBM.mem == vka_mem_gen()) g_dt_vb++;
        else { const uint64_t mg = vka_mem_gen(); vin_bind(d); VBM.valid = dirty; VBM.gen = d->dgen[VKA_DG_VBUF]; VBM.mem = mg; VBM.vi = g_vi_serial; }
    }

    // EglantinePS5 (DM_VK_DIRTY): a dynamic state group whose inputs are those DM holds (its generation; the window and queue origins and the render scale; the pass and
    // the command buffer's state, which forget DM) holds its values already: its DY_SETs are skipped. The scissor, the topology, primitive restart and the exclusive
    // scissor are the draw's own: set as before
    const int oll = vka_origin_ll(), qll = vka_queue_origin_ll(); const uint32_t sup = vka_scale_up, ssh = vka_scale_shift;
    int dg_again[VKA_DG_N] = {0};
    if (dirty && DM.valid && DY.valid && g_dyn_filter && DM.oll == oll && DM.qll == qll && DM.sup == sup && DM.ssh == ssh)
        for (int g = VKA_DG_VP; g < VKA_DG_N; g++) if (DM.gen[g] == d->dgen[g]) { dg_again[g] = 1; g_dt_dyn[g]++; }
    DM.valid = 0;   // (until every group is set: an empty scissor returns before)
    // Viewport and scissor. The translator writes clip space for Metal (y up, origin upper left): Metal's viewport, flipped for a lower-left window origin as on Metal, then given
    // a negative height, maps it as Metal does (android/SHADERS.md "Depth and Y")
    if (!dg_again[VKA_DG_VP]) {
        float vx = d->has_vp ? d->vp[0][0] : 0, vy = d->has_vp ? d->vp[0][1] : 0, vw = d->has_vp ? d->vp[0][2] : (float)R.area.extent.width, vh = d->has_vp ? d->vp[0][3] : (float)R.area.extent.height;
        if (R.scaled && d->has_vp) { float f = (float)sup / (float)(1u << ssh); vx *= f; vy *= f; vw *= f; vh *= f; }   // (Lichii: the render scale)
        if (oll) { vy += vh; vh = -vh; }
        if (vsw == 0x100) { vy += vh; vh = -vh; }   // (other swizzles are the pipeline's: k.vp_sw)
        float n0 = d->dr[0] < 0 ? 0 : d->dr[0] > 1 ? 1 : d->dr[0], n1 = d->dr[1] < 0 ? 0 : d->dr[1] > 1 ? 1 : d->dr[1];
        if (!vw) vw = 1; if (!vh) vh = 1;
        VkViewport vp = {vx, vy + vh, vw, -vh, n0, n1};
        DY_SET(vp, vp, vk.vkCmdSetViewport(g_cb, 0, 1, &vp));
    }
    VkRect2D scr = R.area;
    if (has_sc && !d->rast_discard) {
        int64_t x0 = sc->x < 0 ? 0 : sc->x, y0 = sc->y < 0 ? 0 : sc->y, x1 = (int64_t)sc->x + sc->w, y1 = (int64_t)sc->y + sc->h;
        if (R.scaled) { x0 = x0 * vka_scale_up >> vka_scale_shift; y0 = y0 * vka_scale_up >> vka_scale_shift; x1 = x1 * vka_scale_up >> vka_scale_shift; y1 = y1 * vka_scale_up >> vka_scale_shift; }
        if (x1 > R.area.extent.width) x1 = R.area.extent.width; if (y1 > R.area.extent.height) y1 = R.area.extent.height;
        if (x1 <= x0 || y1 <= y0) {   // an empty scissor: nothing drawn, but the stages before the rasterizer run (EglantinePS5: empty_sc_runs)
            if (!cap && !empty_sc_runs(sh, dw ? dw->count : di->count, sc)) return;
            scr = (VkRect2D){{0, 0}, {0, 0}};
        } else
        scr = (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
    }
    { int xs = VKA_ENV("DM_VK_XP_SCISSOR", 0);   // experiment (wrong picture): every draw's scissor cut to xs x xs pixels, to split a pass's GPU time into per-pixel and per-draw work
      if (xs > 0) { if (scr.extent.width > (uint32_t)xs) scr.extent.width = (uint32_t)xs; if (scr.extent.height > (uint32_t)xs) scr.extent.height = (uint32_t)xs; } }
    DY_SET(sc, scr, vk.vkCmdSetScissor(g_cb, 0, 1, &scr));
    if (kexcl) {   // (Lichii: VK_NV_scissor_exclusive, set at every such draw: other pipelines do not keep it)
        int64_t ex[4] = {d->excl[0][0], d->excl[0][1], (int64_t)d->excl[0][0] + d->excl[0][2], (int64_t)d->excl[0][1] + d->excl[0][3]};
        if (R.scaled) for (int i = 0; i < 4; i++) ex[i] = ex[i] * vka_scale_up >> vka_scale_shift;
        for (int i = 0; i < 2; i++) if (ex[i] < 0) ex[i] = 0;
        excl_arg x = {g_cb, {{(int32_t)ex[0], (int32_t)ex[1]}, {(uint32_t)(ex[2] > ex[0] ? ex[2] - ex[0] : 0), (uint32_t)(ex[3] > ex[1] ? ex[3] - ex[1] : 0)}}};
#ifdef VKA_NO_ENC
        excl_call(&x);
#else
        if (!vka_enc_call(excl_call, &x, sizeof x)) excl_call(&x);
#endif
    }
    // Rasterizer and depth / stencil
    if (!dg_again[VKA_DG_RAST]) {
        DY_SET1(cull, (uint32_t)(d->poly.cull == NVN_FACE_FRONT ? VK_CULL_MODE_FRONT_BIT : d->poly.cull == NVN_FACE_BACK ? VK_CULL_MODE_BACK_BIT : d->poly.cull == NVN_FACE_FRONT_AND_BACK ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_NONE), vk.vkCmdSetCullMode(g_cb, DY.cull));
        DY_SET1(ff, (uint32_t)((d->poly.front == NVN_FRONT_FACE_CCW) != qll ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE), vk.vkCmdSetFrontFace(g_cb, DY.ff));   // as nvn_mtl.m's winding
    }
    // A mesh pipeline has no input assembly: the topology and primitive restart are not set for it, and set again at the next draw that has them (its pipeline bind may
    // have left them undefined)
    if (mesh) DY.topo = DY.pr = ~0u;
    else DY_SET1(topo, (uint32_t)(topo), vk.vkCmdSetPrimitiveTopology(g_cb, DY.topo));
    if (!dg_again[VKA_DG_DS]) {
        int hd = R.df != VK_FORMAT_UNDEFINED, hs = R.sf != VK_FORMAT_UNDEFINED;
        DY_SET1(dt, (uint32_t)(hd && d->ds.dt), vk.vkCmdSetDepthTestEnable(g_cb, DY.dt));
        DY_SET1(dw, (uint32_t)(hd && d->ds.dt && d->ds.dw), vk.vkCmdSetDepthWriteEnable(g_cb, DY.dw));
        // (EglantinePS5, DM_VK_DEPTH_EQUAL_LE=1, diagnosis, default 0: depth test EQUAL made LEQUAL. A surface that then appears was refused because its
        // colour pass does not give the depth its depth pass wrote)
        static int eq_le = -1; if (eq_le < 0) eq_le = VKA_ENV("DM_VK_DEPTH_EQUAL_LE", 0) > 0;
        const int df = eq_le && d->ds.df == NVN_DEPTH_FUNC_EQUAL ? NVN_DEPTH_FUNC_LEQUAL : (int)d->ds.df;
        DY_SET1(dc, (uint32_t)(df >= 1 && df <= 8 ? (VkCompareOp)(df - 1) : VK_COMPARE_OP_ALWAYS), vk.vkCmdSetDepthCompareOp(g_cb, DY.dc));
        // Depth bounds (SetDepthBounds): the test against the stored depth; the range clamped to [0, 1] (no VK_EXT_depth_range_unrestricted)
        DY_SET1(dbt, (uint32_t)(hd && V.depth_bounds && d->dbounds.on), vk.vkCmdSetDepthBoundsTestEnable(g_cb, DY.dbt));
        if (DY.dbt) { float r[2] = {d->dbounds.lo < 0 ? 0 : d->dbounds.lo > 1 ? 1 : d->dbounds.lo, d->dbounds.hi < 0 ? 0 : d->dbounds.hi > 1 ? 1 : d->dbounds.hi};
                      DY_SET(dbr, r, vk.vkCmdSetDepthBounds(g_cb, r[0], r[1])); }
        DY_SET1(stt, (uint32_t)(hs && d->ds.st), vk.vkCmdSetStencilTestEnable(g_cb, DY.stt));
        #define SOP(x) ((x) >= 1 && (x) <= 8 ? (VkStencilOp)((x) - 1) : VK_STENCIL_OP_KEEP)
        #define SCMP(x) ((x) >= 1 && (x) <= 8 ? (VkCompareOp)((x) - 1) : VK_COMPARE_OP_ALWAYS)
        { uint32_t so[8] = {SOP(d->ds.fail_f), SOP(d->ds.zpass_f), SOP(d->ds.zfail_f), SCMP(d->ds.sf_f), SOP(d->ds.fail_b), SOP(d->ds.zpass_b), SOP(d->ds.zfail_b), SCMP(d->ds.sf_b)};
          DY_SET(sop, so, (vk.vkCmdSetStencilOp(g_cb, VK_STENCIL_FACE_FRONT_BIT, so[0], so[1], so[2], so[3]), vk.vkCmdSetStencilOp(g_cb, VK_STENCIL_FACE_BACK_BIT, so[4], so[5], so[6], so[7]))); }
        #undef SOP
        #undef SCMP
    }
    if (!dg_again[VKA_DG_STENCIL]) {
        { uint32_t sm[6] = {d->st_vmask[0], d->st_vmask[1], d->st_wmask[0], d->st_wmask[1], d->st_ref[0], d->st_ref[1]};
          DY_SET(smask, sm, (vk.vkCmdSetStencilCompareMask(g_cb, VK_STENCIL_FACE_FRONT_BIT, sm[0]), vk.vkCmdSetStencilCompareMask(g_cb, VK_STENCIL_FACE_BACK_BIT, sm[1]),
                             vk.vkCmdSetStencilWriteMask(g_cb, VK_STENCIL_FACE_FRONT_BIT, sm[2]), vk.vkCmdSetStencilWriteMask(g_cb, VK_STENCIL_FACE_BACK_BIT, sm[3]),
                             vk.vkCmdSetStencilReference(g_cb, VK_STENCIL_FACE_FRONT_BIT, sm[4]), vk.vkCmdSetStencilReference(g_cb, VK_STENCIL_FACE_BACK_BIT, sm[5]))); }
    }
    if (!dg_again[VKA_DG_BIAS]) {
        int bias_bit = d->poly.mode == NVN_POLYGON_MODE_POINT ? NVN_POLYGON_OFFSET_ENABLE_POINT : d->poly.mode == NVN_POLYGON_MODE_LINE ? NVN_POLYGON_OFFSET_ENABLE_LINE : NVN_POLYGON_OFFSET_ENABLE_FILL;
        int bias = (d->poly.offset_en & bias_bit) != 0;
        DY_SET1(dbe, (uint32_t)(bias), vk.vkCmdSetDepthBiasEnable(g_cb, DY.dbe));
        { float db[3] = {bias ? d->po.units : 0, bias && V.depth_bias_clamp ? d->po.clamp : 0, bias ? d->po.factor : 0}; DY_SET(db, db, vk.vkCmdSetDepthBias(g_cb, db[0], db[1], db[2])); }
    }
    if (!dg_again[VKA_DG_RAST]) DY_SET1(rd, (uint32_t)(d->rast_discard != 0), vk.vkCmdSetRasterizerDiscardEnable(g_cb, DY.rd));
    if (!dg_again[VKA_DG_BLEND]) DY_SET(bc, d->blend_color, vk.vkCmdSetBlendConstants(g_cb, d->blend_color));
    if (!DY.valid) vk.vkCmdSetLineWidth(g_cb, 1.0f);
    int restart = di && d->restart.on;
    if (restart) { uint32_t all = di->itype == 0 ? 0xff : di->itype == 1 ? 0xffff : 0xffffffffu; if (d->restart.index != all) VRED_ONCE("primitive restart index %#x is not the all-ones index Vulkan restarts at", d->restart.index); }
    if (!mesh) DY_SET1(pr, (uint32_t)(restart), vk.vkCmdSetPrimitiveRestartEnable(g_cb, DY.pr));
    DY.valid = 1;
    if (dirty) { DM.valid = 1; memcpy(DM.gen, d->dgen, sizeof DM.gen); DM.oll = oll; DM.qll = qll; DM.sup = sup; DM.ssh = ssh; }   // (EglantinePS5: what the groups were set from)

    PT(7);
    // The draw
#ifndef VKA_NO_ENC
    int pdi __attribute__((cleanup(pd_q_close))) = -1;
    pdi = vka_pd_live && PD.open == vka_pd_live && ind && !mdi && !mesh && !emu && !expand ? vka_pd_ind(g_cb, d, PD.step, PD.draws - 1, sh[0]->key, sh[1] ? sh[1]->key : 0, ind, di ? di->ibuf : 0, di ? di->itype : 0)
        : vka_pd_all && vka_pd_live && PD.open == vka_pd_live && !ind && !mdi && !mesh && !emu && sh[0] ? vka_pd_q(g_cb, PD.step, PD.draws - 1, sh[0]->key, sh[1] ? sh[1]->key : 0) : -1;   // (EglantinePS5: DM_VK_PASS_DUMP)
#endif
    int tfo __attribute__((cleanup(tf_close))) = 0;   // (EglantinePS5, DM_VK_XFB: ended also when the draw is skipped below)
    if (cap) { tf_open(d, &capa); tfo = 1; }
    uint32_t inst = (uint32_t)((dw ? dw->instances : di->instances) > 0 ? (dw ? dw->instances : di->instances) : 1), binst = d->b.base_instance;
    if (emu) {   // Lichii: the emulation's draws (memu_compute): each record's vertices, or the arguments its passes wrote
        for (int i = 0; i < g_md.n; i++) {
            if (i) { memcpy(g_memu_bi, g_md.r[i].bi, sizeof g_memu_bi); if (!bind_sets(d, sh, &lay, VK_PIPELINE_BIND_POINT_GRAPHICS, NULL)) break; }
            if (g_md.r[i].ab) vk.vkCmdDrawIndirect(g_cb, g_md.r[i].ab, g_md.r[i].ao, 1, 16);
            else if (g_md.r[i].vertices) vk.vkCmdDraw(g_cb, g_md.r[i].vertices, 1, 0, 0);
        }
        g_md.n = 0;
    } else if (mesh && !ind) {   // count workgroups of the task shader, or of the mesh shader without one (the device's limit per dimension: maxTaskWorkGroupCount / maxMeshWorkGroupCount, 65535 on the Adreno 840)
        const int d3 = dw->prim == NVN_PRIM_MESH_3D;
        const uint32_t g[3] = {(uint32_t)dw->count, d3 ? (uint32_t)dw->instances : 1, d3 ? (uint32_t)dw->base_instance : 1}, *maxg = sh[6] ? V.task_groups : V.mesh_groups;
        static uint32_t largest; if (g[0] > largest) { largest = g[0]; static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOG("mesh draw: largest so far %u workgroups (task %016llx mesh %016llx)", largest, sh[6] ? (unsigned long long)sh[6]->key : 0ull, (unsigned long long)sh[7]->key); }
        if (g[0] > maxg[0] || g[1] > maxg[1] || g[2] > maxg[2]) SKIP("mesh draw of %ux%ux%u workgroups: more than the device's %ux%ux%u; skipped", g[0], g[1], g[2], maxg[0], maxg[1], maxg[2]);
        vk.vkCmdDrawMeshTasksEXT(g_cb, g[0], g[1], g[2]);
    } else if (mesh) {   // indirect: {x, y, z} records as they are, {count, first} ones as mesh_records made them; a count the GPU reads where the device can
        uint32_t n = dw->mdi_max > 0 ? (uint32_t)dw->mdi_max : 1, st = mrec.buf ? 12 : dw->mdi_stride > 0 ? (uint32_t)dw->mdi_stride : 12;
        VkBuffer b = mrec.buf; VkDeviceSize o = mrec.off;
        if (!b && (!vka_addr_np(ind, (uint64_t)(n - 1) * st + 12, &b, &o, VKA_NP_IND) || (o & 3) || (st & 3) || st < 12))
            SKIP("indirect mesh draw: records at %#llx (%u, stride %u) not in one placed segment or not aligned: skipped", (unsigned long long)ind, n, st);
        VkBuffer cb_; VkDeviceSize co_;
        if (dw->mdi_cnt && V.draw_indirect_count && vka_addr(dw->mdi_cnt, 4, &cb_, &co_, NULL) && !(co_ & 3)) vk.vkCmdDrawMeshTasksIndirectCountEXT(g_cb, b, o, cb_, co_, n, st);
        else {
            if (dw->mdi_cnt) { uint32_t c = 0; if (!cpu_read(dw->mdi_cnt, &c, 4)) SKIP("indirect-count mesh draw: count at %#llx not readable: skipped", (unsigned long long)dw->mdi_cnt);
                               if (c < n) n = c; VRED_ONCE("indirect-count mesh draws read their count on the CPU at replay"); }
            if (n == 1 || V.multi_draw_indirect) { if (n) vk.vkCmdDrawMeshTasksIndirectEXT(g_cb, b, o, n, st); }
            else for (uint32_t i = 0; i < n; i++) vk.vkCmdDrawMeshTasksIndirectEXT(g_cb, b, o + (VkDeviceSize)i * st, 1, 12);
        }
    } else if (expand && ind) {   // (EglantinePS5) what ix_compute made: an indexed record (or a multi-draw's, with the game's count)
        if (restart) VRED_ONCE("primitive restart in an indirect draw of quads or a line loop: not applied");
        ib_bind(g_ix.ib, g_ix.io, VK_INDEX_TYPE_UINT32);
        VkBuffer cb_; VkDeviceSize co_;
        if (!mdi_gpu) vk.vkCmdDrawIndexedIndirect(g_cb, g_ix.ab, g_ix.ao, 1, 20);
        else if (vka_addr(mdi, 4, &cb_, &co_, NULL) && !(co_ & 3)) vk.vkCmdDrawIndexedIndirectCount(g_cb, g_ix.ab, g_ix.ao, cb_, co_, (uint32_t)dw->mdi_max, 20);
        else SKIP("indirect-count multi-draw of quads: count at %#llx not in placed memory: skipped", (unsigned long long)mdi);
    } else if (expand) {   // quads or a line loop: the indices made here, 32-bit, in scratch memory
        uint32_t count = (uint32_t)(dw ? dw->count : di->count), *src = NULL;
        if (di && !(src = read_indices(di->ibuf, di->itype, count))) SKIP("indices at %#llx are not readable: the draw is skipped", (unsigned long long)di->ibuf);
        uint32_t nout = expand == 1 ? count / 4 * 6 : count + 1; vka_span s;
        if (!nout || !vka_scratch(4 * (VkDeviceSize)nout, 4, &s)) { free(src); return; }
        uint32_t *o = (uint32_t *)s.ptr, base = dw ? (uint32_t)dw->first : 0;
        #define IX(i) (src ? src[i] : base + (i))
        if (expand == 1) for (uint32_t q = 0; q < count / 4; q++) { static const uint8_t t[6] = {0, 1, 2, 0, 2, 3}; for (int j = 0; j < 6; j++) o[6 * q + j] = IX(4 * q + t[j]); }
        else { for (uint32_t i = 0; i < count; i++) o[i] = IX(i); o[count] = IX(0); }
        #undef IX
        free(src);
        ib_bind(s.buf, s.off, VK_INDEX_TYPE_UINT32);
        vk.vkCmdDrawIndexed(g_cb, nout, inst, 0, di ? di->base_vertex : 0, binst);
    } else if (tfd) {   // (EglantinePS5, DM_VK_XFB)
        tf_arg x = {.cb = g_cb, .state = g_tfs.buf, .so = (VkDeviceSize)tfe.slot * 16 + 4 * tfe.b, .stride = tfe.stride}; TF_CALL(tf_run_draw, x); g_tf_draws++;
    } else if (dw) {
        if (ind) { VkBuffer b; VkDeviceSize o; if (!vka_addr_np(ind, 16, &b, &o, VKA_NP_IND) || (o & 3)) SKIP("indirect draw arguments at %#llx are not in placed guest RAM: skipped", (unsigned long long)ind);
                   VkBuffer cb_; VkDeviceSize co_;
                   if (mdi_gpu && vka_addr(ind, (uint64_t)(dw->mdi_max - 1) * (uint32_t)dw->mdi_stride + 16, NULL, NULL, NULL) && vka_addr(mdi, 4, &cb_, &co_, NULL) && !(co_ & 3) && dw->mdi_stride >= 16 && !(dw->mdi_stride & 3))
                       vk.vkCmdDrawIndirectCount(g_cb, b, o, cb_, co_, (uint32_t)dw->mdi_max, (uint32_t)dw->mdi_stride);
                   else if (mdi_gpu) SKIP("indirect-count multi-draw: records at %#llx (%d, stride %d) or count at %#llx not in one placed segment: skipped", (unsigned long long)ind, dw->mdi_max, dw->mdi_stride, (unsigned long long)mdi);
                   else vk.vkCmdDrawIndirect(g_cb, b, o, 1, 16); }
        else vk.vkCmdDraw(g_cb, (uint32_t)dw->count, inst, (uint32_t)dw->first, binst);
    } else {
        VkBuffer ib; VkDeviceSize io; VkIndexType it = di->itype == 0 ? VK_INDEX_TYPE_UINT8 : di->itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        size_t isz = di->itype == 0 ? 1 : di->itype == 1 ? 2 : 4;
        if (it == VK_INDEX_TYPE_UINT8 && !V.idx8) {   // 8-bit indices on a device without them: widened on the CPU
            if (ind) SKIP("an indirect draw of 8-bit indices on a device without them: skipped");
            uint32_t *src = read_indices(di->ibuf, 0, (uint32_t)di->count); vka_span s;
            if (!src || !vka_scratch(2 * (VkDeviceSize)di->count + 4, 4, &s)) { free(src); SKIP("8-bit indices at %#llx not readable: skipped", (unsigned long long)di->ibuf); }
            for (int i = 0; i < di->count; i++) ((uint16_t *)s.ptr)[i] = (uint16_t)src[i];
            free(src); ib = s.buf; io = s.off; it = VK_INDEX_TYPE_UINT16;
            if (restart) VRED_ONCE("primitive restart with widened 8-bit indices");
        } else if (!addr_d(di->ibuf, ind ? isz : isz * (uint64_t)(di->count > 0 ? di->count : 1), &ib, &io, NULL) || io % isz) {
            // (EglantinePS5: the draw's indices across two placed segments: a copy of them, DM_VK_SPAN_COPY; an indirect draw's count is the GPU's: as before)
            const uint64_t il = isz * (uint64_t)(di->count > 0 ? di->count : 1); VkBuffer jb; VkDeviceSize jo; vka_span js;
            const uint64_t need = ind ? isz : il, jr0 = addr_run_np(di->ibuf, need, need, &jb, &jo, VKA_NP_IDX), jr = ind ? 0 : jr0;   // (EglantinePS5: placed now when it was not)
            if (jr0 >= need && !(jo % isz)) { ib = jb; io = jo; }
            else if (!jr0 && !ind && np_copy(di->ibuf, il, &js)) { vka_addr_missing(di->ibuf, il, VKA_NP_IDX, 1); ib = js.buf; io = js.off; }
            else if (jr && span_joined(di->ibuf, jr, il) && span_on() && span_copy(di->ibuf, il, &js)) { span_count(VKA_SPAN_IDX_COPY, 1); ib = js.buf; io = js.off; }
            else { if (jr && jr < il) span_count(VKA_SPAN_IDX_SKIP, 1); if (!jr0) vka_addr_missing(di->ibuf, need, VKA_NP_IDX, 0); SKIP("index buffer at %#llx is not in placed guest RAM: skipped", (unsigned long long)di->ibuf); }
        }
        ib_bind(ib, io, it);
        if (ind) { VkBuffer b; VkDeviceSize o; if (!vka_addr_np(ind, 20, &b, &o, VKA_NP_IND) || (o & 3)) SKIP("indirect draw arguments at %#llx are not in placed guest RAM: skipped", (unsigned long long)ind);
                   VkBuffer cb_; VkDeviceSize co_;
                   if (mdi_gpu && vka_addr(ind, (uint64_t)(di->mdi_max - 1) * (uint32_t)di->mdi_stride + 20, NULL, NULL, NULL) && vka_addr(mdi, 4, &cb_, &co_, NULL) && !(co_ & 3) && di->mdi_stride >= 20 && !(di->mdi_stride & 3))
                       vk.vkCmdDrawIndexedIndirectCount(g_cb, b, o, cb_, co_, (uint32_t)di->mdi_max, (uint32_t)di->mdi_stride);
                   else if (mdi_gpu) SKIP("indirect-count multi-draw: records at %#llx (%d, stride %d) or count at %#llx not in one placed segment: skipped", (unsigned long long)ind, di->mdi_max, di->mdi_stride, (unsigned long long)mdi);
                   else vk.vkCmdDrawIndexedIndirect(g_cb, b, o, 1, 20); }
        else vk.vkCmdDrawIndexed(g_cb, (uint32_t)di->count, inst, 0, di->base_vertex, binst);
    }
    tf_close(&tfo);
    g_draws++;
#ifndef VKA_NO_ENC
    vka_pd_ind_end(g_cb, pdi); pdi = -1;
#endif
    if (gs_sync) { vka_rp_end(); vka_barrier(g_cb); }   // (DM_VK_GS_SYNC, diagnosis)
    if (atomic_load_explicit(&vka_tas_live, memory_order_relaxed)) vka_t_draw_seq++;   // (EglantinePS5, DM_VK_TEX_ASYNC: the placeholder draws' count, vka_tex.c)
#ifndef VKA_NO_ENC
    if (g_gpi) {   // (EglantinePS5, DM_VK_GG_JUMP_N; DM_VK_GG_FACTS: the state that decides early depth tests and HiZ, vka.h VKA_ST_*)
        uint32_t st = 0;
        if (VKA_ENV("DM_VK_GG_FACTS", 1)) {
            const vka_shader *pfs = d->rast_discard ? NULL : sh[1];
            st = VKA_ST_ON | (DY.dt ? VKA_ST_DT : 0) | (DY.dw ? VKA_ST_DW : 0) | (DY.dbe ? VKA_ST_BIAS : 0) | (d->depth_clamp && V.depth_clamp ? VKA_ST_CLAMP : 0)
               | (d->cons && V.cons ? VKA_ST_CONS : 0) | ((d->poly.mode == NVN_POLYGON_MODE_LINE || d->poly.mode == NVN_POLYGON_MODE_POINT) && V.fill_lines ? VKA_ST_POLY : 0) | (d->ms.a2c ? VKA_ST_A2C : 0)
               | (pfs && pfs->e && ((pfs->e->flags & DMSH_VK_F_ALPHA_TEST) || (d->color.alpha_func && VKA_ENV("DM_VK_ALPHA_TEST", 1))) && d->color.alpha_func != NVN_ALPHA_FUNC_ALWAYS ? VKA_ST_ATEST : 0) | (R.samples > 1 ? VKA_ST_MSAA : 0)
               | (DY.dbt ? VKA_ST_DBT : 0) | (DY.stt ? VKA_ST_STENCIL : 0) | (DY.rd ? VKA_ST_RDISC : 0) | (DY.dt && DY.dc < 8 ? (uint32_t)VKA_ST_CMP0 << DY.dc : 0);
        }
        gpi_draw(g_gpi, sh, emu ? 4 : mesh ? 3 : expand ? 5 : ind ? 2 : di ? 1 : 0, (uint64_t)(dw ? dw->count : di ? di->count : 0) * inst, st);
    }
#endif
    if (__builtin_expect(vka_dl_on, 0)) vka_dl_note(d, rt, has_rt, dw, di, sh, 1);
    if (vka_gp_active && VKA_ENV("DM_VK_GPUPROF_DRAWS", 0)) {   // (EglantinePS5: each draw's GPU time in the profiled frame)
        // n: the vertices (DrawArrays) or indices (DrawElements) of one instance as the record has them (an indirect draw's are read by the GPU: "ind", n as recorded; a mesh
        // draw's: task or mesh workgroups); i: instances (0 counts as 1); f: the first vertex (DrawArrays) or the base vertex (DrawElements); bi: the base instance bound
        char b[144]; snprintf(b, sizeof b, "draw vs %016llx ps %016llx n %d i %u f %d bi %u%s%s%s", sh[0] ? (unsigned long long)sh[0]->key : 0ull, sh[1] ? (unsigned long long)sh[1]->key : 0ull,
                              dw ? dw->count : di ? di->count : 0, inst, dw ? dw->first : di ? di->base_vertex : 0, binst, ind ? " ind" : "", mdi ? " mdi" : "", mesh ? " mesh" : emu ? " mesh-emu" : expand ? " expanded" : "");
        vka_gp_draw(g_cb, b, g_gp_tid, g_gp_ntid);
    }
    PT(8);
    if (vka_nan_on() >= 2 && vka_nan_split(R.cim, R.nci)) vka_rp_end();   // DM_VK_NANSCAN=2: a scan inside the game's pass
}

#include "vka_cs_overlap.h"   // cs_collect, cs_conflict, cs_merge (DM_VK_CS_OVERLAP): which dispatches may run side by side
int dm_sdk_ounce(void);
static int g_nvn2 = -1;
void vka_set_nvn2(int on) { g_nvn2 = on != 0; }
int vka_nvn2(void) { if (g_nvn2 < 0) g_nvn2 = dm_sdk_ounce(); return g_nvn2; }   // first called at a dispatch or a capture, after the modules are loaded
static void hang_note_ssbos(int kind, const vka_dstate *d, int st, uint64_t key) {   // (EglantinePS5: a GPU hang's notes, vka.h) a stage's storage buffers, one note with address 0 for none
    int n = 0; static const uint32_t none[6];
    for (int r = 0; r < 16; r++) if (d->b.ssbo[st][r].addr) { vka_hang_note_mem(kind, d->b.ssbo[st][r].addr, d->b.ssbo[st][r].size, key, NULL, 0, cpu_read); n++; }
    if (!n) vka_hang_note_mem(kind, 0, 0, key, none, sizeof none, cpu_read);
}
// EglantinePS5 (DM_VK_CS_INTERP, vka_interp.inc) A dispatch the interpreter may run: of few workgroups the CPU knows
// (DM_VK_CS_INTERP_GROUPS, live, default 64: a large dispatch would keep the GPU longer than its compile takes)
static int ip_can(const vka_dstate *d, const p_dispatch *dp) {
    (void)d;
    return !dp->ind && dp->x > 0 && dp->y > 0 && dp->z > 0 && (uint64_t)dp->x * (uint64_t)dp->y * (uint64_t)dp->z <= (uint64_t)VKA_ENV("DM_VK_CS_INTERP_GROUPS", 64);
}
// The program's own bindings (the walk's) where the interpreter has them, and its operations beside them; the walk's records are left as they were
static int ip_bind(vka_dstate *d, vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_interp *ip, c0_at *c0) {
    static vka_res had[64]; vka_res *const r = g_wk.r[5]; const int n = g_wk.n[5]; int k = 0;
    if (n < 0 || n >= 64) return 0;
    memcpy(had, r, (size_t)n * sizeof *r);
    for (int i = 0; i < n; i++) {   // (a binding the operations never use is not in their list)
        const int uni = r[i].desc == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, m = uni ? ip->nu : ip->ns; const uint8_t *const b = uni ? ip->u : ip->s;
        int at = 0; while (at < m && b[at] != r[i].binding) at++;
        if (at == m) continue;
        if (k != i) r[k] = r[i];
        r[k].binding = uni ? 0 : 1; r[k++].elem = (uint16_t)at;
    }
    r[k++] = (vka_res){.what = VKA_R_INTERP, .desc = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .binding = 2, .addr = ip->off, .size = ip->bytes};
    g_wk.n[5] = k;
    const int ok = bind_sets(d, sh, lay, VK_PIPELINE_BIND_POINT_COMPUTE, c0);
    memcpy(r, had, (size_t)n * sizeof *r); g_wk.n[5] = n;
    return ok;
}
void vka_dispatch(vka_dstate *d, const p_dispatch *dp) {
    g_rl.p = NULL; act_begin(); g_pn = g_prof >= 2;   // (EglantinePS5: DM_VK_RESOLVE_ONCE, DM_VK_ACT_CACHE; DM_VK_PROF: pn_begin's comment)
    if (!g_cb || !draws_on() || !statics()) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0); return; }
    if (!d->inited) vka_dstate_reset(d);
    vka_rp_end(); dirty_all();   // (EglantinePS5: a compute pipeline, its descriptors and push constants)
    vka_shader *sh[VKA_NSTAGE] = {0}; unsigned bad = 0;
    d->b.dispatch[0] = (uint32_t)dp->x; d->b.dispatch[1] = (uint32_t)dp->y; d->b.dispatch[2] = (uint32_t)dp->z; d->b.nvn2 = (uint32_t)vka_nvn2();
    { const int pa = vka_act_set(VKA_A_RC_STATE); vka_rc_draw(d, -1); vka_act_back(pa); }   // (EglantinePS5: tagged, vka.h) Lichii: the state shaders recompiled at this dispatch read (nvn_recompile.c)
    if (!resolve(d->cprog, 5, &sh[5], &bad)) SKIP("dispatch skipped: a program without shaders");
    if (bad) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0); return; }
    if (!sh[5]) SKIP("dispatch with no compute shader bound: skipped");
    vka_layout lay; if (!layout_get(sh, 1, &lay)) SKIP("dispatch skipped: no pipeline layout");
    const int pa = vka_act_set(VKA_A_CS_PIPE); const vka_interp *ip = NULL;   // (EglantinePS5: tagged, vka.h; DM_VK_CS_INTERP)
    VkPipeline p = ip_can(d, dp) ? vka_cs_pipeline_ip(sh[5], &lay, &ip) : vka_cs_pipeline(sh[5], &lay);
    if (ip) p = vka_ip_pipe(ip, &lay);
    vka_act_back(pa);
    if (vka_nan_on()) vka_tex_watch_dispatch(sh[5]->key);
    if (!p) { g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0); return; }
    VkBuffer ib = VK_NULL_HANDLE; VkDeviceSize io = 0;
    if (dp->ind && (!vka_addr_np(dp->ind, 12, &ib, &io, VKA_NP_IND) || (io & 3))) SKIP("indirect dispatch arguments at %#llx are not in placed guest RAM: skipped", (unsigned long long)dp->ind);
    uint32_t sb = spill_bytes(sh[5]); uint64_t ns = 0;   // shared memory in the spill buffer: the slices this dispatch binds (spill_buf)
    if (sb) {
        if (!spill_buf(sb)) SKIP("dispatch of %016llx skipped: no shared memory spill buffer of %u bytes", (unsigned long long)sh[5]->key, sb);
        uint64_t cap = g_spill_cap / sb, total = dp->ind ? cap : (uint64_t)(dp->x > 0 ? dp->x : 0) * (uint64_t)(dp->y > 0 ? dp->y : 0) * (uint64_t)(dp->z > 0 ? dp->z : 0);
        ns = total < cap ? total : cap; if (!ns) ns = 1;
        g_spill_range = ns * sb;
        if (dp->ind) VRED_ONCE("indirect dispatch of a program with its shared memory in the spill buffer (%016llx): its %llu slices are shared by workgroups that many apart", (unsigned long long)sh[5]->key, (unsigned long long)ns);
    }
    c0_at c0 = {0};
    walk_all(d, sh);
    if (__builtin_expect(vka_tw_on(), 0) && g_wk.n[5] > 0) vka_tw_dispatch(sh[5]->key, g_wk.r[5], g_wk.n[5], dp->x, dp->y, dp->z);   // (EglantinePS5: DM_VK_TEX_WATCH)
    // EglantinePS5 (EDEN_NX2_HMMA_SPLITK=<k>, default off; vka_bind.h VKA_F_PASS_SPLIT): a program written for pass split is dispatched with z count k: k copies of
    // each workgroup, copy z doing every k-th pass of its HMMA loops (the program reads k from the dispatch; its c0 keeps the game's counts). Only a direct
    // dispatch of z count 1 whose bindings are guest memory of known extent with no written range over another (cs_collect, cs_self_conflict): any other is
    // dispatched as the plain program, which needs z count 1 a call: a z count above 1 goes out one z a call (vkCmdDispatchBase)
    uint32_t zk = 1; const int split_prog = (sh[5]->e->flags & VKA_F_PASS_SPLIT) != 0;
#ifndef VKA_NO_ENC
    if (split_prog && !dp->ind && dp->z == 1 && !sb) {
        static int k = -1; if (k < 0) { const char *e = getenv("EDEN_NX2_HMMA_SPLITK"); k = e ? atoi(e) : 3; if (k < 2) k = 1; if (k > 8) k = 8; }   // (EglantinePS5 2026-12-16: 3 by default)
        static cs_set own;
        // (EglantinePS5) DM_VK_SPLIT_KEYS=<key prefix>:<k>[,<key prefix>:<k>...]: only the programs named are split, each its own k (the others run as one copy:
        // the plain program). An adventure game (pgo-use277): every qualifying program split 3 ways 87.5% (e6be82d8 4.3 -> 2.5 ms), but 0a56002c, saturated
        // (DM_VK_DISPATCH_TWICE), went 1.9 -> 2.3 ms
        int kk = k;
        const char *keys = getenv("DM_VK_SPLIT_KEYS");
        if (!keys) keys = "e6be82d8:3";   // (EglantinePS5 2026-12-16: by default an adventure game's e6be82d8, 3 ways; set but empty: every program written for it, k each)
        if (*keys && k > 1) {
            char key[20]; snprintf(key, sizeof key, "%016llx", (unsigned long long)sh[5]->key);
            kk = 1;
            for (const char *p = keys; *p;) {
                const char *colon = strchr(p, ':'), *comma = strchr(p, ',');
                if (!comma) comma = p + strlen(p);
                if (colon && colon < comma && colon > p && !strncmp(key, p, (size_t)(colon - p))) { kk = atoi(colon + 1); if (kk < 1) kk = 1; if (kk > 8) kk = 8; break; }
                p = *comma ? comma + 1 : comma;
            }
        }
        if (kk > 1 && cs_collect(&own, 1) && !cs_self_conflict(&own)) zk = (uint32_t)kk;
    }
#endif
    if (split_prog && dp->ind) VRED_ONCE("indirect dispatch of a pass-split program (%016llx): right only if its z count is 1", (unsigned long long)sh[5]->key);
    int ov = 0;   // (DM_VK_CS_OVERLAP: this dispatch's ranges are known and its barrier may wait)
#ifndef VKA_NO_ENC
    static cs_set cur;
    const int cl = cs_level();
    ov = cl > 0 && vka_enc_mine(g_cb) && !vka_gp_active && !sb && (!dp->ind || cl > 1) && !getenv("DM_VK_DISPATCH_SKIP") && cs_collect(&cur, cl) && (!dp->ind || cs_add(&cur, dp->ind, 12, 0));
    if (vka_enc_bar_deferred(g_cb)) {   // nothing was recorded since the dispatch before: its barrier still waits
        if (ov && !cs_conflict(&g_cs_pend, &cur, cl)) vka_enc_bar_hold(1);
        else vka_enc_bar_flush();
    }
#endif
    const int bound = ip ? ip_bind(d, sh, &lay, ip, &c0) : bind_sets(d, sh, &lay, VK_PIPELINE_BIND_POINT_COMPUTE, &c0);
    if (!bound) { if (ov) vka_enc_bar_hold(0); g_skipped++, vka_skip_line[__LINE__ & 2047]++, VKA_FR(FR_SKIP, __LINE__, 0); return; }
    if (vka_hang_note_near()) hang_note_ssbos('P', d, 5, sh[5]->key);   // (EglantinePS5: a GPU hang's notes, vka.h)
    if (dp->ind && c0.buf) {   // the group counts the GPU wrote, into c0's dispatch words before the dispatch reads them (nvn_mtl.m g_c0_dim_buf); NVN2 reads them at c0 + 4 too
        VkBufferCopy c[2] = {{io, c0.off + DMSH_C0_DISPATCH, 12}, {io, c0.off + DMSH_C0_DISPATCH_NVN2, 12}};
        vk.vkCmdCopyBuffer(g_cb, ib, c0.buf, d->b.nvn2 ? 2 : 1, c);
        vka_barrier(g_cb);
    }
    // DM_VK_DISPATCH_LOG=1: one line per dispatch (its index in the submission's run of dispatches since the last log reset, key, groups, workgroup, shared memory, flags);
    // DM_VK_DISPATCH_SKIP=<from>[,<to>]: dispatches from..to (default: to the end) are recorded without their vkCmdDispatch, to find the one that writes a wrong picture
    // DM_VK_DISPATCH_LOG=2: in one frame of every DM_VK_DISPATCH_LOG_EVERY (default 300), each dispatch's line and under it what it binds (guest address, size, read or
    // written; texture IDs), and between the dispatches every full barrier the replay records (its site; vka_tex.c vka_barrier_at) and every barrier of the game
    // (vka_exec.c); no lines in the other frames
    uint64_t vka_frame(void); static unsigned long long nd; static uint64_t fr = ~0ull; static int lg;
    if (vka_frame() != fr) { fr = vka_frame(); lg = (int)VKA_ENV("DM_VK_DISPATCH_LOG", 0); nd = 0;
                             if (lg >= 2) { int ev = VKA_ENV("DM_VK_DISPATCH_LOG_EVERY", 300); if (ev < 1) ev = 1; if (fr % (uint64_t)ev) lg = 0; }
#ifndef VKA_NO_ENC
                             vka_dlog_frame = lg >= 2 ? fr : ~0ull;
#endif
    }
    unsigned long long di = nd++; const char *sk = getenv("DM_VK_DISPATCH_SKIP"); int skip = 0;
    if (sk && *sk) { char *e; unsigned long long a = strtoull(sk, &e, 10), b = *e == ',' ? strtoull(e + 1, NULL, 10) : ~0ull; skip = di >= a && di <= b; }
    if (lg) VLOG("dispatch %llu: %016llx groups %d,%d,%d%s local %u,%u,%u shared %u flags %#x%s (pass split: %s, z count %u)", di, (unsigned long long)sh[5]->key, dp->x, dp->y, dp->z, dp->ind ? " (indirect)" : "",
                 sh[5]->e->local[0], sh[5]->e->local[1], sh[5]->e->local[2], sh[5]->e->shared, sh[5]->e->flags, skip ? " SKIPPED" : "", split_prog ? "written for it" : "no", (unsigned)dp->z * zk);
    { static int ring = -1; static uint64_t rf = ~0ull; if (rf != fr) { const char *e = getenv("DM_VK_DISPATCH_RING"); rf = fr; ring = e && *e; } if (ring) for (int i = 0; i < g_wk.n[5]; i++) if (g_wk.r[5][i].what == VKA_R_BUF) ring_note(fr, sh[5]->key, di, &g_wk.r[5][i]); }   // (vka_look.h)
    if (lg >= 2) {
        static const char *const what[] = {"null", "buffer", "c1", "support", "driver segment", "texture", "image", "buffer texture", "global memory map", "global memory log", "shared memory spill", "loop guard", "mesh emulation"};
        const vka_res *r = g_wk.r[5];
        for (int i = 0; i < g_wk.n[5]; i++) {
            const char *w = r[i].what < sizeof what / sizeof what[0] ? what[r[i].what] : "?";
            if (r[i].what == VKA_R_BUF && (di < 7 || getenv("DM_VK_DISPATCH_LOOK_KEY"))) look_buffer(fr, sh[5]->key, di, &r[i]);   // (vka_look.h)
            if (r[i].what == VKA_R_BUF) VLOG("  dispatch %llu binding %u.%u: %s buffer %#llx + %llu%s", di, r[i].binding, r[i].elem, r[i].desc == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ? "storage" : "uniform",
                                             (unsigned long long)r[i].addr, (unsigned long long)r[i].size, r[i].flags & DMSH_VK_BF_RW ? " WRITTEN" : " read");
            else if (r[i].what == VKA_R_TEX || r[i].what == VKA_R_IMG || r[i].what == VKA_R_TBUF) VLOG("  dispatch %llu binding %u.%u: %s, texture ID %d%s", di, r[i].binding, r[i].elem, w, r[i].tid,
                                                                                                   r[i].what == VKA_R_IMG || (r[i].flags & DMSH_VK_BF_RW) ? " WRITTEN" : " read");
            else if (r[i].what != VKA_R_NULL) VLOG("  dispatch %llu binding %u.%u: %s", di, r[i].binding, r[i].elem, w);
        }
        if (g_wk.pool[5]) VLOG("  dispatch %llu: reads the texture pool by index", di);
        VLOG("  dispatch %llu: %s", di, !cs_level() ? "DM_VK_CS_OVERLAP off: a full barrier follows" : !ov ? "not a candidate for overlap (see its bindings): a full barrier follows"
                                         : vka_enc_bar_deferred(g_cb) ? "no barrier before it: it may run beside the dispatch before" : "its barrier waits for the next command");
    }
    if (skip) { vka_barrier(g_cb); g_dispatches++; return; }
    if (vka_gp_active) {   // Lichii: DM_VK_GPUPROF: what the dispatch is, for the step its barrier ends
        char b[96]; snprintf(b, sizeof b, "dispatch %016llx %dx%dx%d%s local %ux%ux%u shared %u%s%s", (unsigned long long)sh[5]->key, dp->x, dp->y, (int)((uint32_t)dp->z * zk), dp->ind ? " ind" : "",
                             sh[5]->e->local[0], sh[5]->e->local[1], sh[5]->e->local[2], sh[5]->e->shared, sb ? " spill" : "", zk > 1 ? " split" : "");
        vka_gp_pass(b);
    }
#ifndef VKA_NO_ENC
    static vka_res trw[48]; int ntr = 0; const uint64_t trk = (sh[5]->key & ~0xffffull) | 1ull << 63;   // (DM_VK_FRAME_REC=2, DM_VK_FRAME_REC_KEYS: all this dispatch reads, before it)
    if (__builtin_expect(vka_fr_live >= 2, 0) && vka_fr_traced(sh[5]->key)) {
        for (int i = 0; i < g_wk.n[5] && ntr < 48; i++) { const vka_res *q = &g_wk.r[5][i]; if (((q->what == VKA_R_IMG || q->what == VKA_R_TEX) && q->tid > 0) || (q->what == VKA_R_BUF && q->addr)) trw[ntr++] = *q; }
        vka_barrier(g_cb);
        for (int i = 0; i < ntr; i++) { const vka_res *q = &trw[i]; const uint64_t k = trk ^ (uint64_t)(q->binding & 0xff) << 8;
            if (q->what == VKA_R_BUF) for (uint32_t o = 0; o < 496 && (!q->size || o < q->size); o += 124) { vka_fr_tr = 1 | (q->desc == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) << 1 | (int)(o / 124) << 4; vka_fr_buf(g_cb, q->addr + o, q->size ? q->size - o : 0, k ^ o / 124);
                    uint8_t c[124]; const uint32_t cn = q->size && q->size - o < sizeof c ? (uint32_t)(q->size - o) & ~3u : (uint32_t)sizeof c; if (cn && cpu_read(q->addr + o, c, cn)) vka_fr_twin(c, cn, k ^ o / 124 ^ 0x40); }   // (and as the CPU sees it now, at the recording)
            else { uint32_t lv, l0; vka_tex_id_sub(q->tid, &lv, &l0); vka_img *im = vka_tex_id_img(q->tid, g_cb); vka_fr_tr = 1; if (im && vka_img_lv(im, &lv)) vka_fr_img(g_cb, im, lv, l0, k ^ (q->elem & 0xff)); }
        }
        vka_fr_tr = 0; vka_barrier(g_cb);
    }
#endif
    vk.vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    if (dp->ind) vk.vkCmdDispatchIndirect(g_cb, ib, io);
    else if (dp->x > 0 && dp->y > 0 && dp->z > 0) {
        if (sb && (uint64_t)dp->x * dp->y * dp->z > ns) spill_dispatch((uint32_t)dp->x, (uint32_t)dp->y, (uint32_t)dp->z, ns);
        else if (split_prog && dp->z > 1) {   // (the plain program of a pass-split translation: z count 1 a call)
            for (uint32_t z = 0; z < (uint32_t)dp->z; z++) vk.vkCmdDispatchBase(g_cb, 0, 0, z, (uint32_t)dp->x, (uint32_t)dp->y, 1);
        } else {
            vk.vkCmdDispatch(g_cb, (uint32_t)dp->x, (uint32_t)dp->y, (uint32_t)dp->z * zk);
            // EglantinePS5 (measurement): DM_VK_DISPATCH_TWICE=<key in hex, or its first digits; "all" for every dispatch>: the dispatch is recorded a second time
            // right after the first, with no barrier between, so the GPU runs both at once: twice the waves of the same work. Its step in DM_VK_GPUPROF's report then
            // says what more waves in flight would give: about the same time as one = a SIMD has room for twice the waves (the dispatch waits on latencies, not on
            // the ALUs); about twice = none. Only for a program that reads what it does not write (both copies then write the same values; an adventure game's network
            // passes each read the pass before and write a buffer of their own): anything else may come out wrong while the switch is set.
            const char *tw = getenv("DM_VK_DISPATCH_TWICE");
            if (tw && *tw) {
                char key[20]; snprintf(key, sizeof key, "%016llx", (unsigned long long)sh[5]->key);
                if (!strcmp(tw, "all") || !strncmp(key, tw, strlen(tw))) vk.vkCmdDispatch(g_cb, (uint32_t)dp->x, (uint32_t)dp->y, (uint32_t)dp->z * zk);
            }
        }
    }
#ifndef VKA_NO_ENC
    vka_enc_bar_hold(0);
    if (!vka_enc_bar_deferred(g_cb)) g_cs_pend.nw = g_cs_pend.nr = 0;   // (the barrier was recorded, at the latest by something this dispatch's binding recorded)
    if (!ov) g_cs_kept[CS_K_OWN]++;
    if (ov && cs_merge(&g_cs_pend, &cur) && (vka_enc_bar_deferred(g_cb) || vka_enc_bar_defer(g_cb))) { /* (DM_VK_CS_OVERLAP) the barrier waits for the next record */ }
    else
#endif
    vka_barrier(g_cb);   // (also frees the shared memory spill buffer for the next dispatch)
    if (__builtin_expect(vka_fr_live, 0)) fr_ubo(sh[5]->key, g_wk.r[5], g_wk.n[5]);
#ifndef VKA_NO_ENC
    if (vka_pd_live) pd_dispatch(sh[5], dp);   // (EglantinePS5: DM_VK_PASS_DUMP)
    if (__builtin_expect(vka_fr_live >= 2, 0)) {   // (DM_VK_FRAME_REC=2: what it wrote)
        static vka_res w[32]; int nw = 0, any = 0; const uint64_t ky = (sh[5]->key & ~0xffull) | 1ull << 63;
        for (int i = 0; i < g_wk.n[5] && nw < 32; i++) { const vka_res *q = &g_wk.r[5][i]; if ((q->what == VKA_R_IMG && q->tid > 0) || (q->what == VKA_R_BUF && q->desc == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && (q->flags & DMSH_VK_BF_RW))) w[nw++] = *q; }
        for (int i = 0; i < nw; i++) if (w[i].what == VKA_R_BUF) any |= vka_fr_buf(g_cb, w[i].addr, w[i].size, ky ^ (w[i].binding & 0xff));
            else { uint32_t lv, l0; vka_tex_id_sub(w[i].tid, &lv, &l0); vka_img *im = vka_tex_id_img(w[i].tid, g_cb); if (im && vka_img_lv(im, &lv)) any |= vka_fr_img(g_cb, im, lv, l0, ky ^ (w[i].binding & 0xff)); }
        for (int i = 0; i < ntr; i++) if (trw[i].what == VKA_R_BUF && trw[i].desc == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && (trw[i].flags & DMSH_VK_BF_RW))   // (and what it wrote, all of it)
            for (uint32_t o = 0; o < 496 && (!trw[i].size || o < trw[i].size); o += 124) { vka_fr_tr = 1 | 4 | (int)(o / 124) << 4; any |= vka_fr_buf(g_cb, trw[i].addr + o, trw[i].size ? trw[i].size - o : 0, trk ^ (uint64_t)(trw[i].binding & 0xff) << 8 ^ 0x80 ^ o / 124); }
        vka_fr_tr = 0;
        if (any) vka_barrier(g_cb);
    }
#endif
    VKA_FR(FR_DISP, sh[5]->key, 0); if (__builtin_expect(vka_evlog, 0)) vka_evlog_dispatch(sh[5]->key);   // (DM_VK_EVENT_LOG)
    g_dispatches++;
    if (atomic_load_explicit(&vka_tas_live, memory_order_relaxed)) vka_t_draw_seq++;   // (EglantinePS5, DM_VK_TEX_ASYNC)
}
void vka_draw_stats(uint64_t *draws, uint64_t *skipped, uint64_t *dispatches, uint64_t *pipelines) {
    if (draws) *draws = g_draws; if (skipped) *skipped = g_skipped; if (dispatches) *dispatches = g_dispatches; if (pipelines) *pipelines = 0;
}

// Lichii: the teardown (vka_dev.c vka_destroy): the descriptor pools (their sets with them), the shading-rate attachments and pipeline (the static spans go with
// vka_shader.c's blocks, the placeholders with the images)
static void memu_destroy(void);
void vka_draw_destroy(void) {
    memset(g_lmemo, 0, sizeof g_lmemo);
    memset(g_lmw, 0, sizeof g_lmw); memset(g_pmw, 0, sizeof g_pmw); g_rl.p = NULL; g_pl.valid = 0; g_pll.ok = 0;   // (EglantinePS5: DM_VK_LAYOUT_MEMO_WAYS, DM_VK_PROG_MEMO_WAYS, DM_VK_RESOLVE_ONCE)
    fsc_reset();
    tf_destroy();
    memu_destroy();
    for (size_t i = 0; i < g_ntbv; i++) vk.vkDestroyBufferView(V.dev, g_tbv[i].v, NULL);
    free(g_tbv); g_tbv = NULL; g_ntbv = g_ctbv = g_tbv_open = 0;
    for (int s = 0; s < NSLOT; s++) for (int i = 0; i < g_ndp[s]; i++) vk.vkDestroyDescriptorPool(V.dev, g_dp[s][i], NULL);
    for (int s = 0; s < NSLOT; s++) for (int i = 0; i < g_endp[s]; i++) vk.vkDestroyDescriptorPool(V.dev, g_edp[s][i], NULL);
    { VkDescriptorPool p = (VkDescriptorPool)(uintptr_t)atomic_exchange(&g_dp_res, 0); if (p) vk.vkDestroyDescriptorPool(V.dev, p, NULL); }
    for (int s = 0; s < NSLOT; s++) {
        if (g_vrs_att[s].view) vk.vkDestroyImageView(V.dev, g_vrs_att[s].view, NULL);
        if (g_vrs_att[s].img) vk.vkDestroyImage(V.dev, g_vrs_att[s].img, NULL);
        if (g_vrs_att[s].mem) vk.vkFreeMemory(V.dev, g_vrs_att[s].mem, NULL);
    }
    if (g_vrs.pipe) vk.vkDestroyPipeline(V.dev, g_vrs.pipe, NULL);
    if (g_vrs.layout) vk.vkDestroyPipelineLayout(V.dev, g_vrs.layout, NULL);
    if (g_vrs.dsl) vk.vkDestroyDescriptorSetLayout(V.dev, g_vrs.dsl, NULL);
}
#endif
