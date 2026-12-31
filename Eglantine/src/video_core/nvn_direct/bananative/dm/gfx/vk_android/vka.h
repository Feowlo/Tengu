// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// Internal interface of the NVN → Vulkan replay (dm/gfx/vk_android): the device (vka_dev.c), placed guest memory and pools (vka_mem.c), textures and descriptor tables (vka_tex.c),
// the command replay (vka_exec.c) and the present (vka_present.c). They stand in for nvn_mtl.m behind the mtl_* interface hle_nvn.c calls (nvn_mtl.h, nvn_obj.h).
// Vulkan comes from the headers in dm/third_party (newer than the NDK's 1.3.275: VK_EXT_map_memory_placed, VK_KHR_present_wait2); every entry point is loaded through vkGetInstanceProcAddr
#pragma once
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan_core.h>
#include <android/native_window.h>
#include <vulkan/vulkan_android.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include "../nvn/nvn_obj.h"
#include "../../host/dm.h"
#include "nvn_direct.h"   // Lichii: NVN_DIRECT_MAX_QUEUES

#define VLOG(...) LOG("[vk] " __VA_ARGS__)
#define VRED(...) LOG("[RED] vk: " __VA_ARGS__)
// EglantinePS5: a counter line for stderr from the replay's threads, in place of fprintf(stderr, ...): printed by the log's writer thread, not the caller (stderr is a
// file on the console; a print while its buffer is being written out waits for the storage: nvn_direct_log.cpp)
void nvn_direct_stderr_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define vka_errf(...) nvn_direct_stderr_printf(__VA_ARGS__)
#define VRED_ONCE(...) do { static _Atomic int once_; if (!atomic_exchange(&once_, 1)) VRED(__VA_ARGS__); } while (0)

#define VKA_GLOBAL_FNS(X) X(vkCreateInstance) X(vkEnumerateInstanceExtensionProperties) X(vkEnumerateInstanceLayerProperties) X(vkEnumerateInstanceVersion)
#define VKA_INSTANCE_FNS(X) \
    X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceFeatures) X(vkGetPhysicalDeviceFeatures2) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceFormatProperties) X(vkGetPhysicalDeviceImageFormatProperties) X(vkGetPhysicalDeviceSparseImageFormatProperties) \
    X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) \
    X(vkCreateAndroidSurfaceKHR) X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkGetPhysicalDeviceSurfacePresentModesKHR)
#define VKA_DEVICE_FNS(X) \
    X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkQueueBindSparse) X(vkGetImageSparseMemoryRequirements) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkMapMemory2KHR) X(vkUnmapMemory2KHR) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkGetBufferDeviceAddress) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkGetImageMemoryRequirements2) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandBuffer) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
    X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkWaitSemaphores) X(vkGetSemaphoreCounterValue) X(vkSignalSemaphore) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) \
    X(vkCmdPipelineBarrier) X(vkCmdCopyBuffer) X(vkCmdUpdateBuffer) X(vkCmdFillBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) \
    X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkCmdResolveImage) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdClearAttachments) \
    X(vkCmdBeginRendering) X(vkCmdEndRendering) \
    X(vkCreateDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) \
    X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) \
    X(vkGetRefreshCycleDurationGOOGLE) X(vkGetPastPresentationTimingGOOGLE) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkDestroyPipeline) X(vkCreatePipelineCache) X(vkGetPipelineCacheData) \
    X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkResetDescriptorPool) X(vkCreateBufferView) X(vkDestroyBufferView) \
    X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers2) X(vkCmdBindIndexBuffer) \
    X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDrawIndirect) X(vkCmdDrawIndexedIndirect) X(vkCmdDispatch) X(vkCmdDispatchIndirect) X(vkCmdDispatchBase) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetPrimitiveTopology) \
    X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) X(vkCmdSetDepthBoundsTestEnable) X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) \
    X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetStencilReference) X(vkCmdSetDepthBias) X(vkCmdSetDepthBiasEnable) \
    X(vkCmdSetRasterizerDiscardEnable) X(vkCmdSetPrimitiveRestartEnable) X(vkCmdSetBlendConstants) X(vkCmdSetLineWidth) \
    X(vkCmdPushDescriptorSetKHR) X(vkCmdSetVertexInputEXT) X(vkCmdPushConstants) X(vkCmdDrawMeshTasksEXT) \
    X(vkCmdDrawMeshTasksIndirectEXT) X(vkCmdDrawMeshTasksIndirectCountEXT) \
    X(vkCmdDrawIndirectCount) X(vkCmdDrawIndexedIndirectCount) X(vkCmdSetDepthBounds) \
    X(vkGetMemoryHostPointerPropertiesEXT) X(vkGetMemoryFdPropertiesKHR)   /* Lichii: pools imported from guest memory (vka_mem.c) */ \
    X(vkDestroyCommandPool)   /* Lichii: a frame capture copy's pool, once the GPU finished it late (vka_capture.c vcap_late_reap) */ \
    X(vkCreateDescriptorUpdateTemplate) X(vkDestroyDescriptorUpdateTemplate) X(vkUpdateDescriptorSetWithTemplate)   /* EglantinePS5: the draws' update templates (vka_pso.c dtmpl_get) */ \
    X(vkCmdPushDescriptorSetWithTemplateKHR)   /* (EglantinePS5: never hooked by the encoder: the driver's own, called on the thread that records, vka_draw.c bind_tail_t) */ \
    X(vkDestroyDescriptorSetLayout) X(vkDestroyDescriptorPool) X(vkDestroyPipelineCache)   /* Lichii: the teardown (vka_dev.c vka_destroy) */
#define VKA_DECL(f) PFN_##f f;
typedef struct { PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr; VKA_GLOBAL_FNS(VKA_DECL) VKA_INSTANCE_FNS(VKA_DECL) VKA_DEVICE_FNS(VKA_DECL) } vka_fns;
extern vka_fns vk;   // a missing optional entry point is NULL

// ---------- Switches read again while the game runs (vka_ctl.c) ----------
// VKA_ENV("DM_VK_<NAME>", def) is a DM_VK_* switch's value as a number (strtod; unset or empty = def), cached per call site: one relaxed load and a compare while nothing changed.
// A live "env KEY=VALUE" control line (android/TESTING.md "Live control") bumps vka_env_gen at a frame boundary and every call site reads its switch again on its next call.
// Read switches through it, not getenv: a switch that cannot change while running (it sizes a device object, a cache) goes into vka_ctl.c's restart-only table
// A call site can run on two threads at once (the game's and the replay worker's): v is atomic (no torn read), and only one thread at a time refreshes a cache, and only to a
// newer generation (vka_env_slow), so a thread that read the value before a change cannot store it over a newer one while gen says current
typedef struct { _Atomic uint32_t gen; _Atomic double v; } vka_envc;
extern _Atomic uint32_t vka_env_gen;
double vka_env_slow(vka_envc *c, const char *key, double def);
static inline double vka_env_c(vka_envc *c, const char *key, double def) {
    return atomic_load_explicit(&c->gen, memory_order_acquire) == atomic_load_explicit(&vka_env_gen, memory_order_relaxed) ? atomic_load_explicit(&c->v, memory_order_relaxed)
                                                                                                                         : vka_env_slow(c, key, def);
}
#define VKA_ENVF(key, def) ({ static vka_envc c_; vka_env_c(&c_, key, def); })
#define VKA_ENV(key, def) ((int)VKA_ENVF(key, def))
// EglantinePS5: the list an OP_CALL record calls (a: its payload), for every walk of command lists; a null handle: an empty list (vka_exec.c vka_null_call)
const uint8_t *vka_null_call(const void *a);
static inline const uint8_t *vka_call_list(const void *a) {
    uint64_t t; memcpy(&t, a, 8);
    return __builtin_expect(t != 0, 1) ? (const uint8_t *)(uintptr_t)t : vka_null_call(a);
}
int vka_env_str(const char *key, char *out, size_t n);   // a string switch as live control sees it (1 = set); not cached: for switches read rarely
void vka_floor_span(uint64_t frame, uint64_t ns);   // vka_exec.c: a submission of frame ended ns after the frame began (the adaptive floor)
void vka_floor_stats(char *b, size_t n);
void vka_floor_commit(int counted);   // DM_VK_GPU_FLOOR_AUTO=2: a submission counted by vka_floor_tail_add handed to the queue / done
void vka_floor_done(int counted);
void vka_gpu_floor(void);               // mtl_sub_begin: DM_VK_GPU_FLOOR's GPU clock floor on the queue (vka_dev.c)
void vka_ctl_sub(void);                 // mtl_sub_begin: live switches queued since the last frame are applied
void vka_ctl_frame(uint64_t f);         // mtl_set_frame: per-frame counters for "capture" and "stats"
void vka_exec_counts(uint64_t *ops, uint64_t *subs, uint64_t *rec_ns);   // vka_exec.c: clears / copies, submissions, recording time so far

// ---------- The hitch report (vka_perf.c vka_hitch_present, DM_VK_HITCH_MS) ----------
// EglantinePS5 (measurement): the steps a long replay frame may spend its time in, timed where they run (any thread), cumulative; the replay worker's present
// (vka_worker.c) diffs them and logs a line for a frame over DM_VK_HITCH_MS. A step costs two now_ns() and a few relaxed atomic adds while the report is on, one
// relaxed load while it is off. Steps nest (an image's creation holds its memory allocation, which holds the memory service's recovery): the replay thread's time
// in the outermost ones (depth 0 there) is summed apart, so the line's "other" is its busy time outside every step
enum { VKA_H_TRANSLATE,   // vka_draw.c resolve: a program's shaders looked up past the draw memo (translated or made from a kept translation; nvn_recompile.c)
       VKA_H_IMAGE,       // vka_tex.c img_create: an image made (with its memory)
       VKA_H_TEXNEW,      // vka_tex.c vka_tex_get: the new-texture path (the image, its first content, the upload throttle)
       VKA_H_IMGMEM,      // vka_imgmem.c alloc_t: vkAllocateMemory for images (a block, a spare block on vk-imem, a dedicated allocation)
       VKA_H_UPLOAD,      // vka_tex.c upload: an upload from guest memory (deswizzle, ASTC decode or transcode, the copy commands); bytes
       VKA_H_UPWAIT,      // vka_dev.c up_wait: a wait for an upload batch (the throttle, a batch's command buffer)
       VKA_H_EVICT,       // vka_exec.c / vka_tex.c: vka_tex_budget (eviction, block compaction, the shrink switch) and the out-of-memory eviction
       VKA_H_QUIESCE,     // vka_exec.c pw_idle: waits for the DM_VK_PAR workers' segments (vka_par_quiesce, a submission's start)
       VKA_H_SLOT,        // vka_exec.c vka_rp_sub_begin: slot_take, the wait for the slot's last submission
       VKA_H_ENC,         // vka_enc.c wait_tail: the replay thread's waits for the command encoder
       VKA_H_SCRATCH,     // vka_dev.c vka_scratch: a scratch (staging) block allocated where it was needed (not a spare made ahead on vk-scratch); bytes
       VKA_H_SCRWAIT,     // vka_dev.c vka_scratch (DM_VK_SCRATCH_WAIT_MS): a wait for a busy scratch block to retire instead of a new block while memory is tight; bytes of
                          // the requests it served (a wait that timed out still allocates, counted in VKA_H_SCRATCH)
       VKA_H_BINDREC,     // vka_imgmem.c vka_imem_bind (DM_VK_IMEM_BIND_RECOVER): an image's bind into a block refused by the driver (its granules given back), the
                          // memory service asked for memory, the bind tried again; bytes of the images bound so
       VKA_H_TIGHTEV,     // vka_tex.c vka_tex_budget (DM_VK_BUDGET_TIGHT_IDLE): images let go of past the budget by the tight mark's shorter idle time; bytes
       VKA_H_N };
typedef struct { _Atomic uint64_t ns, n, bytes, max; } vka_hitch_ctr;   // max: the longest one since the report's last present (exchanged there)
extern vka_hitch_ctr vka_hitch_c[VKA_H_N];
extern _Atomic int vka_hitch_on;              // DM_VK_HITCH_MS > 0 (set at each replayed present)
extern _Atomic uint64_t vka_hitch_rp_attr;    // the replay thread's time in outermost steps, cumulative
extern __thread int vka_hitch_depth;          // this thread's open steps
extern __thread int vka_hitch_rp;             // this thread is the replay worker (vka_worker.c worker_main)
static inline void vka_hitch_add(int k, uint64_t ns, uint64_t bytes) {
    vka_hitch_ctr *c = &vka_hitch_c[k];
    atomic_fetch_add_explicit(&c->ns, ns, memory_order_relaxed); atomic_fetch_add_explicit(&c->n, 1, memory_order_relaxed);
    if (bytes) atomic_fetch_add_explicit(&c->bytes, bytes, memory_order_relaxed);
    uint64_t m = atomic_load_explicit(&c->max, memory_order_relaxed);
    while (ns > m && !atomic_compare_exchange_weak_explicit(&c->max, &m, ns, memory_order_relaxed, memory_order_relaxed)) {}
}
// A step timed here: t0 = vka_hitch_begin() before it, vka_hitch_end(kind, t0, bytes) after (t0 0: the report was off at the begin, the end does nothing)
static inline uint64_t vka_hitch_begin(void) {
    if (!atomic_load_explicit(&vka_hitch_on, memory_order_relaxed)) return 0;
    vka_hitch_depth++; return now_ns();
}
static inline void vka_hitch_end(int k, uint64_t t0, uint64_t bytes) {
    if (!t0) return;
    const uint64_t d = now_ns() - t0;
    vka_hitch_add(k, d, bytes);
    if (!--vka_hitch_depth && vka_hitch_rp) atomic_fetch_add_explicit(&vka_hitch_rp_attr, d, memory_order_relaxed);
}
// A step its own code timed already (ns): counted as one timed here
static inline void vka_hitch_leaf(int k, uint64_t ns, uint64_t bytes) {
    if (!atomic_load_explicit(&vka_hitch_on, memory_order_relaxed)) return;
    vka_hitch_add(k, ns, bytes);
    if (!vka_hitch_depth && vka_hitch_rp) atomic_fetch_add_explicit(&vka_hitch_rp_attr, ns, memory_order_relaxed);
}
// The replay worker after each present job: frame_ns since its last present job (0: the first), the worker's busy and idle time in it, game_gap_ns the game's
// mtl_present calls' gap for this present (0: not known)
void vka_hitch_present(uint64_t ticket, uint64_t frame_ns, uint64_t busy_ns, uint64_t idle_ns, uint64_t game_gap_ns);
// EglantinePS5 (measurement): the hitch line's "other" by part, and what the replay thread is in at a moment (vka_perf.c). Cold 2P runs had single frames of 0.4-2.2 s
// that were nearly all "other" (bench-u1-2p frame 3246: busy 2196.7 ms, other 2194.4, no step named). Three things, on the replay thread only (vka_hitch_rp):
// - an activity tag (vka_rp_act, a relaxed store; VKA_A_*): the job's phase (vka_worker.c), the draw's parts (vka_draw.c), the timed parts below. The stall watchdog
//   names it when no present job came for DM_VK_STALL_DUMP_MS, and samples it every DM_VK_OTHER_SAMPLE_MS (live; default 10, 0 = off) while the replay runs a job;
//   vka_rp_op holds the command record being replayed (vka_exec.c walk)
// - timed parts (vka_o_begin / vka_o_end, two now_ns, on rare or slow paths only: a contended lock, a pool placed at its first use, a view, sampler or descriptor
//   pool made, a helper pipeline, a sparse tile block, the encoder / list syncs, the submission's texture passes): each one's time less the named steps and the
//   inner parts inside it (a partition), outside named steps only (vka_hitch_depth 0)
// - the job phases' rest (vka_phase_begin / vka_phase_end): a phase's time less the named steps and the timed parts in it (the frame-path pipelines stay in it)
// A frame whose "other" is over DM_VK_OTHER_MS (live; default 50) gets the lines "hitch:   other by part ..." and "hitch:   other, sampled ..."
enum { VKA_A_NONE,   // between jobs
       VKA_A_SUB_BEGIN, VKA_A_COMMANDS, VKA_A_COMMIT, VKA_A_PRESENT, VKA_A_FORGET, VKA_A_EVENT,   // the job's phase (vka_worker.c)
       VKA_A_RC_STATE, VKA_A_RESOLVE, VKA_A_PIPE, VKA_A_BIND, VKA_A_MESH_EMU, VKA_A_CS_PIPE,     // a draw's or dispatch's parts (vka_draw.c; tags only)
       VKA_A_LOCK, VKA_A_POOL, VKA_A_VIEW, VKA_A_SAMPLER, VKA_A_DESC, VKA_A_HELPER, VKA_A_SPARSE, VKA_A_SYNC, VKA_A_TEXPASS,   // timed parts
       VKA_A_N };
extern _Atomic uint32_t vka_rp_act, vka_rp_op;   // the replay thread's activity now (VKA_A_*), the command record's op (written by it only)
extern _Atomic uint64_t vka_rp_act_t;            // when it entered its innermost timed part or phase (now_ns)
extern __thread int vka_o_depth;                 // this thread's open timed parts
extern __thread uint64_t vka_o_sum;              // this thread's time in timed parts, cumulative (the outer parts and phases take it out of theirs)
void vka_o_note(int k, uint64_t ns, const char *file, int line);   // a timed part's own time (vka_perf.c; the replay thread)
typedef struct { uint64_t t0, a0, o0, pt; int prev; } vka_ostep;
static inline int vka_act_set(int a) {   // a tag only (no time): the one before, given back to vka_act_back (-1: not the replay thread)
    if (!vka_hitch_rp) return -1;
    const int p = (int)atomic_load_explicit(&vka_rp_act, memory_order_relaxed); atomic_store_explicit(&vka_rp_act, (uint32_t)a, memory_order_relaxed); return p;
}
static inline void vka_act_back(int p) { if (p >= 0) atomic_store_explicit(&vka_rp_act, (uint32_t)p, memory_order_relaxed); }
static inline vka_ostep vka_o_begin(int k) {
    vka_ostep s = {0, 0, 0, 0, -1};
    if (!vka_hitch_rp) return s;
    s.t0 = now_ns(); s.prev = (int)atomic_load_explicit(&vka_rp_act, memory_order_relaxed); s.pt = atomic_load_explicit(&vka_rp_act_t, memory_order_relaxed);
    atomic_store_explicit(&vka_rp_act, (uint32_t)k, memory_order_relaxed); atomic_store_explicit(&vka_rp_act_t, s.t0, memory_order_relaxed);
    s.a0 = atomic_load_explicit(&vka_hitch_rp_attr, memory_order_relaxed); s.o0 = vka_o_sum; vka_o_depth++;
    return s;
}
static inline void vka_o_end_at(int k, vka_ostep s, const char *file, int line) {
    if (s.prev < 0) return;
    vka_o_depth--;
    atomic_store_explicit(&vka_rp_act, (uint32_t)s.prev, memory_order_relaxed); atomic_store_explicit(&vka_rp_act_t, s.pt, memory_order_relaxed);
    if (vka_hitch_depth || !atomic_load_explicit(&vka_hitch_on, memory_order_relaxed)) return;   // (inside a named step: its time is the step's)
    const uint64_t d = now_ns() - s.t0, in = (atomic_load_explicit(&vka_hitch_rp_attr, memory_order_relaxed) - s.a0) + (vka_o_sum - s.o0);
    const uint64_t own = d > in ? d - in : 0;
    vka_o_sum += own; vka_o_note(k, own, file, line);
}
#define vka_o_end(k, s) vka_o_end_at((k), (s), __FILE__, __LINE__)
// The job's phases (vka_worker.c): the tag and its time for the stall watchdog, the rest of the phase's time for the hitch line
typedef struct { uint64_t t0, a0; } vka_phase;
vka_phase vka_phase_begin(int ph);
void vka_phase_end(int ph, vka_phase s);
void vka_rp_job(int on);   // a job begins (1) / ends (0) on the replay thread: the watchdog samples only inside one
// EglantinePS5 (vka_perf.c; DM_VK_BOOST, live, default 1; 0 = no raise, the waits still counted): a thread that waits for another thread's work (a shader-ahead
// job's translation, a stage library or pipeline another thread is making, a library helper) raises that thread to its own priority while it waits (a
// priority inheritance by hand: the compile threads run at the lowest priority, so a waited-for one got no CPU while the game's threads had work), and the
// wait is counted by kind for the hitch report's "waits for other threads" line (vka_wait_line). vka_boost: 0 not raised (no such thread, or not below the
// caller), 1 raised, 2 left to the thread itself (PS5: the console refused to set it from here; it takes it at its next vka_prio_poll), 3 nothing to set (it
// runs at the caller's priority already); any answer but 0 is given back to vka_unboost; tid a kernel thread ID
enum { VKA_W_SHADER, VKA_W_LIB, VKA_W_PSO, VKA_W_HELPER, VKA_W_N };
int vka_boost(int tid);
void vka_unboost(int tid, int tok);
// EglantinePS5 (vka_perf.c; DM_VK_CPU_GATE, live, default 1; 0: none): a background compile thread takes one of its CPUs' turns before it takes a job and gives it back
// after, so that no more of them run at once than have a CPU. later: 1 for work no draw waits for soon. Never called with a lock held
void vka_cpu_gate_in(int later);
void vka_cpu_gate_out(void);
// EglantinePS5 (vka_perf.c; DM_VK_STALL_WIDE, live, default 1; 0: none): the frame path needs a translation or library that is not there. For DM_VK_STALL_MS from the last of
// these on, only work the draws need gets a turn, on more CPUs. Never called with a lock held. vka_stalled: 1 in that time
void vka_stall_note(void);
int vka_stalled(void);
int vka_stalled_within(int ms);   // 1: one of these came in the last ms
void vka_prio_poll(void);   // a compile thread between steps of its work (PS5: a raise left to it; elsewhere nothing)
// EglantinePS5 (EDEN_HEAP_SCRATCH_IDLE, headless/heap_arenas.inc): a compile thread about to wait for work, not holding a lock others wait on. Its cache of the
// driver compiler's freed blocks goes back to their arenas, which a cached block kept from going back while the thread waited (cold runs: 153-217 such arenas,
// 306-434 MiB, held for 1-3 MiB from the load to the end). The PS5 heap defines it; elsewhere vka_pso.c's weak definition does nothing
void eden_heap_thread_idle(void);
void vka_wait_note(int kind, uint64_t ns, int tok);   // a wait of the frame path (or another replay thread) for another thread's work, its time, vka_boost's answer
void vka_wait_line(char *out, size_t n);   // since its last call ("" when there was none)

// ---------- Device (vka_dev.c) ----------
typedef struct {
    VkInstance inst; VkPhysicalDevice pd; VkDevice dev; VkQueue q; uint32_t qf;
    VkPhysicalDeviceProperties props; VkPhysicalDeviceMemoryProperties memp;
    int placed, placed_range, unmap_reserve, bda, uab, display_timing, has_android_surface;
    // Lichii: memory pools are guest memory imported with VK_EXT_external_memory_host (vka_mem.c import_seg), not placed maps; host_import_types: the memory types an
    // import may take (vkGetMemoryHostPointerPropertiesEXT of a guest page), placed_align then the import alignment (minImportedHostPointerAlignment)
    int host_import; uint32_t host_import_types;
    // Lichii: udmabuf: the driver refuses host-pointer imports of Lichii's shared memfd memory (amdgpu), so the pools are udmabufs of the memfd's pages
    // (udmabuf_fd: /dev/udmabuf) imported with VK_EXT_external_memory_dma_buf, at most udmabuf_max bytes each (udmabuf's size_limit_mb) (vka_mem.c vka_mem_import_choose)
    int udmabuf, udmabuf_fd; VkDeviceSize udmabuf_max;
    void *perf_hint;                                // vkQueueSetPerfHintQCOM (VK_QCOM_queue_perf_hint), NULL without it: vka_gpu_floor
    // The draw path's device facts: push descriptors (and how many a set may hold), vertex input dynamic state, robustness2's null descriptors, 8-bit indices,
    // instance-rate divisors, logic operations, dual-source blending, geometry and tessellation stages, depth clamp, fill mode lines, wide lines
    int push_desc, vin_dyn, null_desc, idx8, divisor, logic_op, dual_src, geom, tess, depth_clamp, fill_lines, depth_bias_clamp, multi_vp, a2c, depth_bounds, draw_indirect_count, multi_draw_indirect;
    // NVN2 task and mesh programs (VK_EXT_mesh_shader: mesh = meshShader, task = taskShader too; DM_VK_MESH=0 leaves it off): their shaders are refused without it (vka_shader.c refusal)
    // and their draws skipped. mesh_inv / task_inv: the largest workgroup (maxMeshWorkGroupInvocations / maxTaskWorkGroupInvocations); mesh_out_v / mesh_out_p: the most vertices /
    // primitives a mesh workgroup may output; task_payload: maxTaskPayloadSize; task_groups / mesh_groups: maxTaskWorkGroupCount / maxMeshWorkGroupCount (a draw's counts, per dimension)
    // EglantinePS5 (DM_VK_XFB): VK_EXT_transform_feedback's commands (the encoder has no records of them: vka_draw.c calls them through vka_enc_call); xfb: all there, the feature on
    int xfb; PFN_vkCmdBindTransformFeedbackBuffersEXT xfb_bind; PFN_vkCmdBeginTransformFeedbackEXT xfb_begin; PFN_vkCmdEndTransformFeedbackEXT xfb_end; PFN_vkCmdDrawIndirectByteCountEXT xfb_draw;
    int mesh, task; uint32_t mesh_inv, task_inv, mesh_out_v, mesh_out_p, task_payload, task_groups[3], mesh_groups[3];
    int gpl;                                        // graphics pipeline libraries with fast linking (VK_EXT_graphics_pipeline_library): a pipeline the cache lacks is linked from stage libraries at once, the optimized one made in the background (vka_pso.c)
    int cache_ctl;                                  // pipelineCreationCacheControl, enabled on Lichii's device (nvn_direct_device.pipeline_creation_cache_control): a pipeline may be asked for with FAIL_ON_PIPELINE_COMPILE_REQUIRED (vka_pso.c cache_probe)
    uint32_t max_push, max_vin_bindings, subgroup_size, subgroup_min, subgroup_max, subgroup_stages;   // subgroup_stages: VkShaderStageFlags with subgroup operations
    uint32_t subgroup_req_stages;                   // VkShaderStageFlags a pipeline may pin the subgroup size in (requiredSubgroupSizeStages; 0 without subgroupSizeControl)
    // The driver (VkPhysicalDeviceDriverProperties.driverID: VK_DRIVER_ID_QUALCOMM_PROPRIETARY, VK_DRIVER_ID_MESA_TURNIP, ...). A per-driver default keys on this and on
    // feature queries, never on the driver's name; each such default keeps its DM_VK_* switch (android/README.md "Custom GPU drivers")
    int driver_id;
    // Lichii: texel buffer view offsets (Vulkan 1.3's uniform / storage TexelBufferOffsetAlignmentBytes and SingleTexelAlignment: an offset of a whole texel is enough
    // where single), as GPU emulation's buffer cache aligns them (Device::GetTexelBufferOffsetAlignment)
    uint32_t tb_ualign, tb_salign; int tb_usingle, tb_ssingle;
    VkDeviceSize ub_align, sb_align, ub_range, sb_range;
    VkDeviceSize placed_align, max_alloc;
    uint32_t guest_type, local_type, upload_type;   // guest RAM (DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT|HOST_CACHED, or the nearest), images, upload arenas
    VkSemaphore tl;                                 // the timeline: value n = submission n has completed
    // NVN queues as Vulkan queues: qs[0] = q; with multi, each submission signals its queue's timeline qtl[i] and the completion thread
    // signals tl in fence order once the queue's value is reached (submissions on different queues complete in any order; tl stays in order for everything that waits on it)
    VkQueue qs[NVN_DIRECT_MAX_QUEUES]; VkSemaphore qtl[NVN_DIRECT_MAX_QUEUES]; uint64_t qseq[NVN_DIRECT_MAX_QUEUES]; int nq, multi;
    pthread_mutex_t qmu;                            // the queue is shared by the submit and present threads
    int sparse_res;                                 // sparse residency images can be made (vka_sparse.c): binding on the queue, 2D residency, standard block shape, strict non-resident reads
    uint64_t tl_queued;                             // the highest timeline value a vkQueueSubmit so far signals (under qmu): what a later submission on the queue may wait for
    // Lichii, each 0 without the device extension Lichii enabled: conservative rasterization (cons_max: maxExtraPrimitiveOverestimationSize), the last
    // vertex as the provoking one, NV viewport swizzles, NV exclusive scissors, a fragment shading rate attachment (VRS) of 16x16-pixel texels, debug utils labels
    int cons, provoking_last, vp_swizzle, excl_scissor, vrs; float cons_max;
    PFN_vkCmdSetExclusiveScissorNV set_excl_scissor;
    PFN_vkCmdBeginDebugUtilsLabelEXT label_begin; PFN_vkCmdEndDebugUtilsLabelEXT label_end; PFN_vkCmdInsertDebugUtilsLabelEXT label_insert;
} vka_dev;
extern vka_dev V;
// Custom GPU drivers (vka_driver.c): DM_VK_DRIVER=<folder with meta.json, or a .so> loads that driver through libadrenotools (restart only); unset, empty or "system" = the
// system libvulkan.so. vka_driver_open returns the libvulkan handle (NULL = use the system one); vka_driver_tag is a file-name-safe name of the custom driver in use, NULL for the system's
void *vka_driver_open(void);
const char *vka_driver_tag(void);
int vka_init(void);   // 1 = the device is up (idempotent, any thread); 0 = no Vulkan: every op logs and does nothing
int vka_ok(void);
uint32_t vka_mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid);
void vka_mem_import_choose(int dmabuf);   // Lichii: with host_import, whether pools are host-pointer imports or udmabufs (vka_mem.c); dmabuf: VK_EXT_external_memory_dma_buf is there
VkResult vka_submit_qn(int q, uint32_t ncb, const VkCommandBuffer *cbs, uint64_t signal);   // EglantinePS5 (DM_VK_SUBMIT_BATCH): ncb command buffers in one submit, in their order; signal: the fence (0 = none)
VkResult vka_submit_q(int q, VkCommandBuffer cb, uint64_t signal, uint32_t nwait, const VkSemaphore *wait, const uint64_t *wait_vals, const VkPipelineStageFlags *stages,
                      uint32_t nsig, const VkSemaphore *sig_sems, const uint64_t *sig_vals);   // on queue q, with extra timeline signals; vka_submit = queue 0
uint64_t vka_up_last(void);   // the upload timeline's last batch value (a submission on another queue waits for it)
VkSemaphore vka_up_timeline(void);
VkResult vka_submit(VkCommandBuffer cb, uint64_t signal, uint32_t nwait, const VkSemaphore *wait, const uint64_t *wait_vals, const VkPipelineStageFlags *stages, VkSemaphore bin_signal);

// The fence ledger: fence n is "done" once the GPU passed it and its CPU-side effects (events, counters) have run
uint64_t vka_fence_next(void);                      // reserve the next fence value (submit thread)
uint64_t vka_fence_last(void);                      // the last fence reserved (its submission may still be recording on another thread)
uint64_t vka_fence_queued(void);                    // the last fence handed to the queue: the most a submission (the present's) may wait for without a wait-before-signal on its own queue
int vka_fence_queue(uint64_t fence, int *q, VkSemaphore *sem, uint64_t *val);   // Lichii (V.multi): the Vulkan queue a fence's submission went to and its timeline value there; 0: none known
int vka_fence_signal(uint64_t fence, VkSemaphore *sem, uint64_t *val);   // Lichii: the timeline semaphore and value a queue submission signals on the GPU at fence; 0: none (vka_dev.c)
// The replay (vka_exec.c), entered by the replay worker (vka_worker.c) or inline by the mtl_* calls of the submitting thread
void vka_rp_sub_begin(void);
void vka_rp_sub_wait(uint64_t fence);                // Lichii, after vka_rp_sub_begin: the submission's first part waits for the submission of that fence when it went to another Vulkan queue
void vka_rp_exec(const uint8_t *handle, uint64_t fence);   // fence: the submission's, reserved before it (0 = taken at its commit)
enum { VKA_SPLIT_MAX = 8 };   // EglantinePS5 (DM_VK_SYNC_SPLIT): command-buffer fence syncs a submission may signal early
void vka_rp_sub_split(const uint64_t *fences, int n);   // after vka_rp_sub_begin: the fences reserved for its fence syncs, in walk order (vka_worker.c)
uint64_t vka_rp_sub_commit(uint64_t reserved);
// EglantinePS5 (DM_VK_RC_SUBMIT, vka_exec.c "Render conditions decided when the game submits"): a condition's decision made on the game's thread at the submit
typedef struct { const uint8_t *rec; uint64_t x, y; uint8_t known, skip; } vka_rcd;   // rec: its record; x, y: the two counters read; known: both readable; skip: 1 = not drawn
int vka_rc_submit_mode(void);                                                       // 0 off, 1 compared with the replay's, 2 taken by the replay
vka_rcd *vka_rc_submit_walk(const uint8_t *const *h, int nh, int mode, int *n);     // the game's thread: the decisions of the lists, in walk order (malloc'd; NULL: none)
void vka_rp_sub_rc(vka_rcd *d, int n, int mode);                                    // the replay thread, after vka_rp_sub_begin: owned from here
void vka_rp_queue_activate(uint64_t serial);
void vka_rp_queue_forget(uint64_t serial);
// EglantinePS5 (DM_VK_EVENT_ORDER, vka_exec.c "Queues that stop at each other's events"): 1 = the submission is replayed by the scheduler, which takes h (malloc'd)
int vka_rp_order_on(void); void vka_rp_exec_ordered(const uint8_t **h, int nh, uint64_t fence, int origin_ll, const uint64_t *wait, int nwait, int last);
int vka_first_wait(const uint8_t *const *h, int nh, volatile uint32_t **val, int *eq, uint32_t *v);   // (DM_VK_FRAME_HOLD) the event wait a submission begins with: 1 = there is one
int vka_worker_event_ahead(volatile uint32_t *val, int eq, uint32_t v, uint32_t *got);   // (vka_worker.c) a CPU signal queued behind that writes such a value: taken now. 1 = found
uint64_t vka_ord_fence(uint64_t fence, uint64_t timeout_ns);   // the fence a game's wait for fence waits for (its commands set aside: a later submission's); 0 = not known yet
extern int vka_evlog; void vka_evlog_dispatch(uint64_t key);   // (DM_VK_EVENT_LOG)
void vka_rp_event(volatile uint32_t *val, int mode, uint32_t v);   // a CPU signal, in replay order (the worker's FIFO)
void vka_rp_set_queue_origin(int on);
int vka_worker_on(void);                              // DM_VK_WORKER (default 1): submissions are replayed on the replay worker thread
uint64_t vka_present_reserve(void);
void vka_present_fill(uint64_t tk, const tex_t *t, double period_s, const int crop[4]);
uint64_t vka_present_inline(const tex_t *t, double period_s, const int crop[4]);
uint64_t vka_hang_ns(void);
int vka_par_cb(VkCommandBuffer cb);
int vka_enc_drained(uint64_t bound_ns); int vka_enc_usable(void); void vka_enc_start_async(VkCommandBuffer cb); int vka_enc_post(void (*fn)(const void *), const void *arg, size_t n); void vka_enc_detach(void);   // EglantinePS5 (DM_VK_ASYNC_COMMIT, vka_enc.c)
extern int vka_async_sub;   // EglantinePS5: the submission being recorded ends on the encoder thread (vka_exec.c)   // EglantinePS5 (DM_VK_PAR): cb is a worker part's command buffer (vka_exec.c): first contents go through the upload batches as for the replay's                         // how long a fence may make no progress before it is a hang (DM_VK_HANG_S, default 6 s)
// EglantinePS5 (DM_VK_SUBMIT_LIST, vka_exec.c): the ordered submit list the encoder thread sends the asynchronous commit's parts from
extern int vka_sub_list; extern _Atomic uint64_t vka_sl_head, vka_sl_tail;
extern _Atomic int vka_sl_own;   // EglantinePS5 (DM_VK_SUBMIT_THREAD, vka_exec.c): the list's steps are taken by the submit thread (vk-submit), none by the encoder thread
void vka_sub_sync(void);   // the replay thread: every deferred call made and every step of the list on the queue (vka_enc_sync, then the list empty)
int vka_sub_call(void (*fn)(const void *), const void *arg, size_t n);   // fn(arg copy) on the encoder thread after the list's steps before (1); 0: this submission does not use the list
int vka_sub_empty(void); int vka_sub_ready(void); void vka_sub_drain(void);   // (vka_enc.c: the shutdown; the encoder thread)
void vka_enc_flush(void); void vka_enc_kick(void);   // (vka_enc.c) the replay thread's calls handed over; the encoder woken if it sleeps (any thread)
int vka_hung(void);
void vka_hang(const char *what);                   // Lichii: the host cannot go on with the replay: declared a GPU hang (vka_dev.c)
// Lichii: the emulator shuts down (nvn_direct_stop / nvn_direct_park in nvn_shutdown.c)
void vka_up_decoded(void);                          // vka_dev.c (Lichii): an ASTC decode went into the open upload batch
void vka_heap_line(char *o, size_t n);               // vka_dev.c (Lichii): the driver's use and budget per heap, MiB
int vka_dev_ext(const char *name);                  // vka_dev.c (Lichii): the host's device has the extension enabled
int vka_async_pipelines(void);                     // vka_dev.c: Lichii's asynchronous shader building setting (nvn_direct_device.async_pipelines)
int vka_prewarm_all_pipelines(void);               // vka_dev.c: Lichii's per-game Precompile All Shaders request
int vka_host_tick_done(uint64_t tick);             // vka_dev.c: Lichii's GPU work up to its scheduler's tick is done: 1, not yet 0, not known -1 (nvn_direct_device.tick_done)
void vka_pipeline_notify(int built);                // vka_dev.c: a pipeline made off the frame path starts (0) or is done (1): the host's "building shaders"
void vka_stop(void);                                // vka_dev.c: as after a hang nothing more is submitted and every fence reads as done, silently; waits return at once
int vka_no_memory_take(void);   // nvn_shutdown.c (EglantinePS5): whether a create call of this thread was given up for want of memory since the last time asked
int vka_stopping(void);
// Lichii: every thread the replay and the front end start is joined when the game stops (nvn_shutdown.c), so the next game starts them again: vka_thread starts fn(arg)
// (0 = started); wake, while the shutdown waits for the thread to leave, wakes its waits (NULL: it leaves by itself); each thread returns once vka_leaving()
int vka_thread(void *(*fn)(void *), void *arg, void (*wake)(void));
int vka_leaving(void);
void vka_worker_wake(void);                         // vka_worker.c: the game's waits for room in the worker's queue see the stop
int vka_worker_idle(uint64_t timeout_ns);           // the worker has replayed every job queued (1), or timed out (0)
int vka_complete_stop(uint64_t timeout_ns);         // vka_dev.c (Lichii): the completion thread has run what was submitted and left (1), or timed out (0)
void vka_bindless_init(void);                       // vka_tex.c: the bindless set and its layout (every pipeline layout holds it)
void vka_pso_start(void);                           // vka_pso.c: the pipeline cache opened, the prewarm and the compute pipelines made ahead started
int vka_pso_park(uint64_t timeout_ns);              // vka_pso.c: no pipeline built from now on, the last save made; 1 = no build was in progress at the end
int vka_queue_idle(void);                           // vkQueueWaitIdle bounded by the hang time (0 = not idle: hung or timed out)                                 // 1 = a GPU hang was declared (vka_dev.c): nothing more is submitted, waits return at once
void vka_fence_post(uint64_t fence, void *ops, int n, void (*run)(void *ops, int n));   // effects run by the completion thread when fence completes
uint64_t vka_done(void);
void vka_fence_cpu(uint64_t fence, void *ops, int n, void (*run)(void *ops, int n));   // no GPU behind it (no device, a failed submit): the effects run now and fence is done
int vka_wait_done(uint64_t fence, uint64_t timeout_ns);
int vka_wait_fence(uint64_t fence, uint64_t timeout_ns);   // fence itself done (vka_dev.c): with several queues, maybe before an earlier fence of another queue
int vka_fence_times(uint64_t fence, uint64_t *queued_ns, uint64_t *done_ns);   // EglantinePS5: when fence was handed to the queue and published done (now_ns; 0 = not yet / unknown); 0 = not known
void vka_after_n(uint64_t fence, void (*fn)(void *), void *arg, const char *name);   // deferred destruction: fn(arg) once fence is done (name: fn's, for the block lines)
#define vka_after(fence, fn, arg) vka_after_n((fence), (fn), (arg), #fn)
// EglantinePS5 (vka_dev.c, measurement): what holds a fence back, for the slot wait's line (vka_exec.c slot_take, DM_VK_SLOT_WAIT_LOG_MS), the stall watchdog's
// "replay stall: elsewhere" line and the hitch report's "hitch:   elsewhere" line (vka_perf.c): fence (0: the oldest one not done) against the fences reserved,
// handed over, queued, done and the GPU's timeline, the completion thread's and the after thread's step, the queue lock's holder and waits, the command encoder's record.
// vka_block_line returns the cause's class (VKA_B_*); vka_block_sample is the watchdog's 10 ms sample, vka_block_take the samples since the last call as a line
enum { VKA_B_NONE, VKA_B_NOT_SUBMITTED, VKA_B_GPU, VKA_B_GPU_STOPPED, VKA_B_UNPUBLISHED, VKA_B_N };
int vka_block_line(uint64_t fence, char *o, size_t n);
void vka_block_sample(void);
void vka_block_take(char *o, size_t n);
void vka_enc_where(char *o, size_t n, int *stuck);    // vka_enc.c: the encoder's record now, and whether its tail stood still since the last look (*stuck: ms, 0 = moved or idle)

// Host-visible scratch memory for one submission (uploads, deswizzled texels, readbacks); valid until the submission's fence
typedef struct { VkBuffer buf; uint8_t *ptr; VkDeviceSize off; } vka_span;
int vka_scratch(VkDeviceSize n, VkDeviceSize align, vka_span *out);
// EglantinePS5 (vka_draw.c "Ranges across two placed segments", vka_mem.c vka_span_report): what the draws met of them, by every instance (atomics)
enum { VKA_SPAN_IDX_COPY, VKA_SPAN_IDX_SKIP, VKA_SPAN_VB_COPY, VKA_SPAN_VB_SHORT, VKA_SPAN_UBO_COPY, VKA_SPAN_UBO_SHORT, VKA_SPAN_SSBO_SHORT, VKA_SPAN_TEXEL_NONE, VKA_SPAN_COPY_BYTES, VKA_SPAN_N };
extern _Atomic uint64_t vka_span_n[VKA_SPAN_N];
void vka_span_report(uint64_t present);   // DM_VK_SPAN_STATS / DM_VK_SKIP_STATS on stderr (nvn_present.c, every DM_VK_SPAN_STATS_EVERY presents)
void vka_scratch_retire(uint64_t fence);            // everything handed out since the last call belongs to fence
int vka_scratch_dl(VkDeviceSize n, VkDeviceSize align, vka_span *out);   // EglantinePS5: the same in device-local, not host-cached memory (write-only on the CPU); 0 = none (DM_VK_SSBO_DL)
// Upload batches (vka_dev.c): a new image's first content recorded into a command buffer of its own, whose staging retires on its own completion. Replay thread only.
// vka_up_begin: the open batch (begun when none; NULL = none, record into the submission), and vka_scratch on this thread takes the batch's staging until vka_up_end.
// vka_up_point: in an upload's loop, cb itself, or, when cb is the batch and its staging has passed the batch budget, the batch sent and the next one (NULL: none could
// be begun, the upload stops). vka_up_cur: after such a loop, the open batch when cb was a batch. vka_up_flush: the open batch to the queue (before every part or
// submission the replay hands to the queue)
extern _Thread_local int vka_scr_up;
int vka_up_on(void);
VkCommandBuffer vka_up_begin(void);
void vka_up_end(void);
VkCommandBuffer vka_up_point(VkCommandBuffer cb);
VkCommandBuffer vka_up_cur(VkCommandBuffer cb);
int vka_up_is(VkCommandBuffer cb);   // cb is an upload batch's
void vka_up_flush(void);
int vka_up_drain(VkCommandBuffer *cb);              // EglantinePS5: *cb the open batch: sent and waited for (every batch's staging idle again), *cb the next one; 0 = not a batch, or none could be begun
extern _Thread_local uint32_t vka_scr_none;         // EglantinePS5: scratch requests of this thread that got no memory
int vka_up_room(uint64_t bytes, unsigned decodes);   // EglantinePS5 (DM_VK_TEX_PREP): the open batch takes these (sent first and another begun if need be); caller holds the batch
void vka_tex_jobs_finish(void);                     // vka_tex.c (EglantinePS5, DM_VK_UPLOAD_DEFER): every byte put off for the open batch is in its staging when this returns (any thread)
void vka_up_throttle(void);                        // waits while more than DM_VK_UPLOAD_INFLIGHT_MB of batch staging is in flight (no lock held)
void vka_up_stats(uint64_t *batches, uint64_t *waits, double *wait_ms);
VkCommandBuffer vka_rp_cb(void);                    // the replay's command buffer being recorded (vka_exec.c; NULL: none)
// One "memory" line each time the replay's own memory (placed pools, images, scratch) has taken DM_VK_MEMLOG MiB more (allocations counted, frees not) (default 512, 0: none) since the last one: where the memory
// went in a game that the system stops before its first frame (a racing game's version 1.8.0 on a 16 GB phone). Values read without the owners' locks (a log line, called under them)
void vka_mem_grew(uint64_t bytes);
uint64_t vka_scratch_bytes(uint32_t *blocks);
uint64_t vka_mem_placed_nolock(void);
uint64_t vka_tex_mem_nolock(int *n);

// Sparse residency images (vka_sparse.c): memory only behind the 64 KB tiles a sparse pool's texture has mapped
typedef struct vks_img vks_img;
int vks_on(void);                                   // the device can (V.sparse_res), on NVIDIA by default (DM_VK_SPARSE_RES=0/1 overrides)
int vks_va_take(uint64_t bytes);                    // sparse address space for an image of that virtual size: 1 = taken
void vks_va_give(uint64_t bytes);
uint64_t vks_va_free(void);                         // sparse address space free now (a texture left at a coarser level tries a finer one once more is free than when it failed)
vks_img *vks_new(VkImage img, uint32_t type, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, uint32_t tw, uint32_t th, uint32_t tiled);   // NULL: make it dense
int vks_tile(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty, int want);   // bind / unbind one tile of image level lv: 1 = bound now
int vks_tile_bound(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty);
uint32_t vks_tiled(const vks_img *s);               // image levels bound tile by tile (the later ones are bound whole)
uint64_t vks_img_bytes(vks_img *s);
VkSemaphore vks_timeline(uint64_t *last);           // the sparse timeline and the last value anything handed to the queue signals on it (Lichii)
void vks_free(vks_img *s);                          // img_destroy, before vkDestroyImage
void vka_qlock(void); void vka_qunlock(void);   // Lichii: around every submission to the replay's queues (vka_dev.c: Lichii's submit lock)
void vks_queue_locked(uint32_t *nw, VkSemaphore *ws, uint64_t *wv, VkPipelineStageFlags *wst);   // before a vkQueueSubmit of the replay or an upload batch, under V.qmu
void vks_stats(char *b, size_t n);
uint64_t vks_bytes_nolock(void);
// EglantinePS5: aliasing (vka_sparse.c): tiles of one physical memory share a slot. vks_set_aliased: the device has sparseResidencyAliased (vka_dev.c); vks_alias_on: that and
// DM_VK_SPARSE_ALIAS (default 1); vks_set_alias: the image was made with VK_IMAGE_CREATE_SPARSE_ALIASED_BIT; vks_tile_key: vks_tile with the physical memory behind the NVN tile
// (nvn_sparse_tile_phys); vks_mem: tile blocks, slots in use, tiles bound, saved by sharing (bytes)
void vks_set_aliased(int dev);
int vks_alias_on(void);
void vks_set_alias(vks_img *s, int on);
int vks_alias_first(vks_img *s);                    // 1 once for such an image: its first binds-only pass goes over every tile (vka_tex.c reup_written)
int vks_tile_key(vks_img *s, uint32_t lv, uint32_t ly, uint32_t tx, uint32_t ty, int want, uint64_t phys);
void vks_mem(uint64_t *blocks, uint64_t *used, uint64_t *tiles, uint64_t *saved);

// ---------- Guest memory (vka_mem.c) ----------
// Guest RAM is anonymous memory; each NVN memory pool becomes placed Vulkan memory at its own address when it is made (mtl_pool_add) and anonymous again when it goes (mtl_pool_del):
// the CPU and GPU see the same bytes. A placed range is a segment with one VkBuffer over it
int vka_addr(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off, VkDeviceAddress *bda);   // 1 = [addr, addr + len) lies in one placed segment
// EglantinePS5 (vka_mem.c, DM_VK_PLACE_DRAW): what a draw, dispatch or copy reads or writes at an address no placed segment holds. vka_addr_place places it now (1: the
// address is in a segment, look again); vka_np_n counts by kind: [0] placed there, [1] bound as a copy of the CPU's bytes, [2] missing (skipped, unbound or read as zeros)
enum { VKA_NP_IDX, VKA_NP_VB, VKA_NP_UBO, VKA_NP_SSBO, VKA_NP_TEXEL, VKA_NP_IND, VKA_NP_COPY, VKA_NP_N };
extern _Atomic uint64_t vka_np_n[VKA_NP_N][3];
int vka_addr_place(uint64_t addr, uint64_t len, int kind);
void vka_addr_missing(uint64_t addr, uint64_t len, int kind, int copied);   // (still not placed: counted, the first ones logged with the pool they lie in)
int vka_pool_has(uint64_t addr, uint64_t len);   // a live pool holds all of [addr, addr + len): its bytes are the CPU's to read
static inline int vka_addr_np(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off, int kind) {   // vka_addr, placed on demand
    if (vka_addr(addr, len, buf, off, NULL)) return 1;
    if (!addr) return 0;
    if (vka_addr_place(addr, len, kind) && vka_addr(addr, len, buf, off, NULL)) return 1;
    vka_addr_missing(addr, len, kind, 0);
    return 0;
}
int vka_mem_release(uintptr_t lo, uintptr_t hi);    // the host gives [lo, hi) back: segments there are given back first; 0 = the host releases the range itself
uint64_t vka_addr_run(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off);   // bytes from addr (at most len) in the segment that holds addr, 0 = none
int vka_addr_own(uint64_t addr, uint64_t len);   // EglantinePS5: [addr, addr + len) in one placed segment with memory of its own (not an alias): the CPU reads its bytes at addr
int vka_pool_bda(uint64_t addr, VkDeviceAddress *bda);   // the device address of a pool byte (the table the binding side reads)
void *vka_mem_mapped(size_t n);   // no placed maps: a mapped allocation as a segment where the driver maps it (the selftest on an emulator)
int vka_mem_chunks(uint64_t *lo, uint64_t *hi, uint64_t *bda, int max);   // the placed segments by address (guest range and device address); the count
uint64_t vka_mem_placed_bytes(uint64_t *peak);     // bytes of placed Vulkan memory now (and the peak)

// ---------- Textures (vka_tex.c) ----------
typedef struct {
    VkFormat vk;           // the image's own format (8-bit sRGB formats are stored as their UNORM twin: the present and copies move raw bytes, views add the sRGB decode)
    VkFormat view;         // the format views and clears use
    uint8_t kind;          // 0 float / unorm / snorm, 1 uint, 2 sint, 3 depth, 4 stencil, 5 depth-stencil
    uint8_t srgb;          // stored as UNORM, cleared with an sRGB-encoded colour
    uint8_t bpb, bw, bh;
    uint8_t astc_bw, astc_bh;   // an ASTC texture on a device without ASTC: the storage's block size; the image is BC3 (Lichii: BC1 when opaque and never in a texture copy, vka_tex.c astc_bc1; EglantinePS5: or the target DM_VK_ASTC_TARGET / DM_VK_ASTC_BC45 give it, vka_tex.c ak_of) filled on the GPU or by vka_astc_transcode (0: not such a texture)
    uint8_t fx;            // EglantinePS5: the image's format is wider than the texture's because the device has no image of the texture's own (vka_tex.c fmt_of_slow; 0: the same format). 1: RGB32F (12 bytes a texel) stored as RGBA32F (16, alpha 1); 2: A2B10G10R10 SNORM (4) stored as RGBA16 SNORM (8). bpb is the image's; texels are converted where guest bytes become image bytes and back (vka_tex.c fx_rows / fx_pack_rows)
} vka_fmt;
int vka_fmt_of(int nvn_format, vka_fmt *f);         // 0 = no Vulkan format (logged once per format)
struct vka_img;
// EglantinePS5 (vka_exec.c copy_bt): a buffer → texture copy into an image whose format is wider than its texture's (vka_fmt.fx): converted on the CPU; 0 = nothing copied
int vka_tex_fx_b2t(struct vka_img *im, VkCommandBuffer cb, uint64_t src, size_t stride, size_t img_stride, const VkImageSubresourceLayers *sub, VkOffset3D off, VkExtent3D ext);
// ASTC blocks (w x h x depth texels, bw x bh blocks, rows of blocks packed) transcoded to BC3 (rows of 4x4 blocks packed, 16 bytes each) on the CPU, for a device without
// ASTC: BC3 keeps an ASTC 4x4 texture's size (RGBA8 took 10.5 GiB of images for a racing game's race and ran out of device memory). A weak hook the host may supply
// (a trace replay harness does); without it ASTC textures have no image there. 0 = done
// A texture filled from storage, level lv layer ly deswizzled into lin (pitch bytes a row, n bytes): a weak hook the host may supply to replace those bytes (a trace replay
// harness stands in for GPU-made state a trace does not hold: a racing game's boot-time colour-grading LUTs)
void vka_upload_hook(const tex_t *t, uint32_t lv, uint32_t ly, uint8_t *lin, size_t pitch, size_t n) __attribute__((weak));
int vka_upload_claim(const tex_t *t) __attribute__((weak));   // 1 = the host fills this texture (vka_upload_hook): uploaded from storage even where it would start cleared
int vka_astc_transcode(const uint8_t *blocks, uint32_t w, uint32_t h, uint32_t depth, uint32_t bw, uint32_t bh, uint8_t *bc3) __attribute__((weak));
int vka_astc_gpu_on(void);   // the host decodes ASTC on the GPU (Lichii: nvn_direct_device.astc_to_bc; vka_astc_gpu records one level, vka_dev.c)
int vka_astc_opaque(const void *blocks, size_t n);   // the ASTC blocks decode without alpha (Lichii: nvn_direct_device.astc_opaque; 0 without the host's check)
int vka_up_reached(uint64_t v, uint64_t timeout_ns);   // vka_dev.c: the upload timeline reached v (1), waiting at most timeout_ns
uint64_t vka_up_batches(void);   // vka_dev.c: upload batches sent so far (the open one is number vka_up_batches() + 1)
uint64_t vka_up_next(void);      // vka_dev.c (EglantinePS5): the upload timeline's value of the open upload batch, or of the next one begun
void vka_up_astc_bytes(uint64_t n);   // vka_dev.c (EglantinePS5): n bytes of ASTC blocks decoded in the open upload batch (DM_VK_UPLOAD_GPU_TIME: GPU time per MiB)
void vka_tex_adef_line(char *o, size_t n);   // vka_tex.c (EglantinePS5, DM_VK_ASTC_ASYNC): the asynchronous ASTC decodes' counts, for the hitch report ("" when off)
// EglantinePS5 (DM_VK_TEX_ASYNC, vka_tex.c "Asynchronous first contents"): images whose first content waits (0 while the switch is off; read without a lock); the replay
// worker's idle hook (vka_worker.c: between jobs, while job() says none came, uploads waiting first contents; returns how many); the replay frame of the job being replayed
// (vka_exec.c); a thread's count of draws and dispatches recorded while some image waits (vka_draw.c: the placeholder draws' count)
extern _Atomic int vka_tas_live;
int vka_tex_async_idle(int (*job)(void));
uint64_t vka_job_frame(void);
// EglantinePS5 (DM_VK_KEEP_DRAWN, vka_draw.c keep_drawn): what was drawn in the frames before, shared by the draw instances (vka_dev.c): tag in the high half, frame in the low
#define VKA_DRAWN_N 32768u
extern _Atomic uint64_t vka_drawn_tab[VKA_DRAWN_N];
extern _Atomic uint64_t vka_kept_n, vka_kept_ns;   // draws made after a wait instead of left out, and what they waited
extern _Thread_local uint64_t vka_t_draw_seq;
extern _Thread_local int vka_up_nofall;   // vka_dev.c: set, a batch that cannot be begun gives NULL, never the replay's command buffer (DM_VK_TEX_ASYNC's idle uploads)
void vka_tex_gd_line(char *o, size_t n);   // vka_tex.c (EglantinePS5, DM_VK_GUEST_READ_DIRECT): the storage reads through the backing memory so far, for the hitch report ("" while none)
// EglantinePS5: what a GPU hang's report says of the draws around a geometry shader that writes memory (vka_dev.c): each such draw, and every indirect draw of its frame
// and the two after (their arguments are read back when the hang is declared: what the GPU was given to draw). kind 'G' or 'I'; rd: the caller's reader of guest memory
typedef int (*vka_note_read)(uint64_t addr, void *out, size_t n);
void vka_hang_note(int kind, uint64_t gs, uint64_t vs, uint64_t fs, int prim, int64_t count, int inst, uint64_t ind, int indexed, uint64_t ibuf,
                   uint32_t w, uint32_t h, uint32_t layers, int discard, vka_note_read rd);
// A memory note for the same report: 'S' a storage buffer such a draw had bound (stage 2), 'A' an indirect draw's arguments, 'U' an inline update, 'F' a fill, 'C' a
// buffer copy (aux: its source), each with the 24 bytes there as the CPU saw them when it was recorded ('U': the update's own first bytes); read again at the hang
void vka_hang_note_mem(int kind, uint64_t addr, uint64_t size, uint64_t aux, const void *bytes, size_t nbytes, vka_note_read rd);
// And what else can write a buffer or leave a write out: 'K' a buffer copy the copy condition left out (aux: its source), 'T' a texture to buffer copy, 'E' an event's or
// ReportValue's write (aux: the value; made when the submission completes), 'R' a counter report (aux: its type), 'Q' a condition's two counters (aux: 1 = skipped), 'N' a
// dispatch of the game's (size: its groups, aux: 1 = left out by the compute condition), 'P' a storage buffer of a dispatch that was recorded, 'W' one of a draw that writes
// memory from another stage (aux: the shader's key; address 0: it has none bound there, its writes go to addresses it reads), 'D' that draw itself (size: its count, aux:
// its vertex shader; bytes: instances, has a scissor, the scissor), 'M' guest memory's table made (size: segments, aux: 1 = they changed meanwhile; bytes: generations)
int vka_hang_note_near(void);      // 1: a geometry shader's memory-writing draw was noted in this frame or the two before (DM_VK_HANG_NOTES=1: always)
void vka_hang_notes_report(void);
int vka_mem_budget(uint64_t *usage, uint64_t *budget);   // the host's device-local memory use and budget (vka_dev.c; 0 = none given)
void vka_tex_budget(void);   // images let go of when the device-local use nears the budget (vka_tex.c; the replay thread, between submissions)
int vka_tex_emergency_wanted(void);   // EglantinePS5: a write of the guest's memory waits for a block (eden_pool_pressure 3; vka_tex.c "the write emergency")
void vka_tex_emergency(void);         // the budget's look then, from the replay thread while it has no job (vka_worker.c)
int vka_mem_tight(void);     // vka_tex.c (EglantinePS5): memory is tight: the host's use at or past its budget at the budget's last look, or an image allocation failed or
                             // took over 50 ms in the last 10 s (vka_tex_mem_pressure); any thread, a relaxed load
int vka_pool_critical(void); // vka_tex.c (EglantinePS5, DM_VK_POOL_CRITICAL_MIB): 1 while the pool has less than that free (the hard floor); PS5 only, any thread
int vka_pool_low(void);      // vka_tex.c (EglantinePS5, DM_VK_POOL_TARGET_MIB): 1 while the pool has less than the steady state's target free (above the floor); PS5 only, any thread
void vka_test_ballast(int leaving);   // vka_dev.c (EglantinePS5, DM_VK_TEST_BALLAST_MIB, a test switch): device memory held for nothing, a 64 MiB piece a call (vka_tex_budget); leaving: all of it back
extern _Atomic uint64_t vka_memu_bytes;   // vka_dev.c (EglantinePS5): the mesh emulation's buffers of every draw instance, bytes (vka_draw.c memu_make / memu_free; the VRAM line)
void vka_tex_pool_read(void); // vka_tex.c (EglantinePS5, DM_VK_EVICT_POOL_GUARD): a draw or dispatch reads the texture pool by index (vka_draw.c, every instance)
int vka_pool_rise(void);     // vka_tex.c (EglantinePS5, DM_VK_POOL_RISE): 1 while what the pool has free falls fast enough to be gone soon, 2 under the floor; PS5 only, any thread that does not hold vka_imgmem.c's lock
uint64_t vka_tex_dying(void);   // vka_tex.c (EglantinePS5): bytes of the images in shared blocks let go of that the GPU may still use
int vka_pool_short(void);    // vka_tex.c (EglantinePS5, DM_VK_SHRINK_POOL_MIB): 0, or 1 / 2 while the pool has less than DM_VK_SHRINK_POOL_MIB / DM_VK_SHRINK2_POOL_MIB
                             // free (an estimate kept fresh within a burst); PS5 only, any thread. New ASTC textures leave out that many levels; upload staging is capped
// An image's memory (vka_imgmem.c): space in a shared block (blk, at off, units of 256 bytes) or a dedicated allocation (blk NULL, off 0); size = its memory requirements' size
// z: zero-shared memory (vka_imem_bind_zero; dm is the shared allocation, freed with its last image)
typedef struct { VkDeviceMemory dm; uint64_t off, size; void *blk; uint32_t units; int z; } vka_imem;
VkResult vka_imem_bind(VkImage img, uint32_t type, const VkMemoryRequirements *mr, vka_imem *m);   // allocated and bound, or the error with nothing allocated
VkResult vka_imem_bind_zero(VkImage img, uint32_t type, const VkMemoryRequirements *mr, const void *key, uint32_t klen, vka_imem *m, int *fresh);   // bound to the zeroed allocation of its key (vka_zshare.h)
uint64_t vka_imem_zbytes(void); uint64_t vka_imem_zbytes_nolock(void);   // bytes of the zero-shared allocations
void vka_imem_zowned(void);   // a zero-shared image got memory of its own (vka_tex.c img_own): counted for the stats line
int vka_imem_zsole(const vka_imem *m); int vka_imem_ztake(vka_imem *m);   // (EglantinePS5, DM_VK_ZERO_KEEP) the only image on its zero-shared allocation; that made its own: 1
void vka_imem_free(vka_imem *m);   // after vkDestroyImage, once the GPU is done with the image
void vka_imem_stats(char *b, size_t n);
uint64_t vka_imem_block_free(uint64_t *block_bytes);   // Lichii: the image blocks' free space, their bytes
double vka_imem_block_use(const void *blk);            // the share of a block its images use
uint64_t vka_imem_allocations(void);   // VkDeviceMemory objects the images hold (blocks + dedicated)
typedef struct vka_img {
    uint64_t serial; const uint8_t *mem; nvn_texdesc d; nvn_texlayout L;
    VkImage img; vka_imem m; vka_fmt f; VkImageUsageFlags usage; VkImageAspectFlags aspect;
    uint32_t w, h, depth, layers, levels, samples; uint64_t bytes;
    int refs, inited, gpu_owned, cpu_dirty, live_i;   // live_i (EglantinePS5): its place in g_live + 1 (0: not in it)
    uint32_t cpl; uint8_t gw_other;   // EglantinePS5 (tex/tex_mixed.inc): image levels the GPU copied into; its other writes
    int lin_back;            // EglantinePS5: a linear texture whose last GPU write was copied back into its storage (vka_tex_writeback): the storage is its content again, the CPU's later writes included (vka_exec.c copy_lin)
    uint8_t zkeep;           // EglantinePS5 (DM_VK_ZERO_KEEP): refused memory of its own while alone on its zero-shared allocation: it stays there
    uint64_t rmk_ns;         // EglantinePS5 (DM_VK_REMAKE_WAIT_MS): no memory for making it again: not tried before this time
    int prefetched;          // EglantinePS5: made by the texture prefetch (vka_tex_prefetch) and not used by a draw yet
    int no_storage;          // remaking it with storage use was refused (img_storage_upgrade): not tried again
    int holds;               // references taken from outside the recording thread (vka_tex_acquire / vka_tex_ref: the present, frame generation, capture), which read img unlocked: the image is not remade while held (img_storage_upgrade)
    // Content from guest storage (vka_tex.c storage_mode): track = re-uploaded when the CPU writes its pages (write-protected after each upload, nvn_dirty.c),
    // stamp = the dirty-page generation taken before the last upload, span = the tracked pool range that holds the storage
    int track, wb_pending; uint64_t stamp; const void *span;
    uint64_t hash;           // DM_VK_NANSCAN: a hash of the storage at the last upload (vka_tex_id_check)
    int native;   // EglantinePS5: its pool lies over a second-generation native image (nvn_obj.h POOL_NATIVE): vka_tex.c native_say
    uint64_t gw_seen; int from_mem; uint64_t head, up_fence; uint8_t *snap;   // head, up_fence: DM_VK_NANSCAN's storage watch   // the newest GPU write into guest memory its last upload included (vka_tex.c gw_t); content from guest storage (ST_TRACK / ST_FILL)
    // In a sparse virtual pool (hle_nvn.c nvn_sparse_*): the storage is read through the pool's 4 KB page table, never at mem (unmapped pages there are inaccessible);
    // vtrack = re-uploaded when a mapping in its range or a physical page behind it changes, vgen = the page table's generation at the last upload
    const void *vpool; int vtrack; uint64_t vgen;
    int vdiscarded;          // EglantinePS5: pages behind it were released after upload (DM_VK_SPARSE_DISCARD): never made again from storage
    uint64_t vcheck;         // EglantinePS5: the budget tick + 1 at which reup_written last walked its sparse page table (once a submission)
    int vbind;               // a GPU-written sparse texture's residency image (vka_tex.c sparse_gpu): its tiles follow the mappings (sparse_bind), nothing uploaded
    // base: the texture's finer levels left out of the image (vka_tex.c sparse_base): image level 0 is the texture's level base, made only of the levels where pages are mapped.
    // Texture levels in views, render targets and copies go through vka_img_lv
    // vmin: the texture level its sampled views start at (vka_tex.c sparse_base: the finest level from which every level is wholly mapped)
    uint32_t base, vmin;
    // A sparse residency image (vka_sparse.c): memory only behind its mapped 64 KB tiles (rs_tw x rs_th texels), va bytes of the sparse address space; bfloor: the finest level it
    // may start at (levels left out to fit the address space, vka_tex.c img_create), a hint kept while vks_va_free() is less than bneed (the address space the next finer start asked for when it did not fit)
    struct vks_img *rs; uint32_t rs_tw, rs_th, bfloor; uint64_t va, bneed;
    void *views;             // the image views made of it (vka_view)
    // EglantinePS5 (vka_tex.c astc_block_view): an ASTC texture's BC image made for block-texel views (bfused), and the ones made so far, [level * layers + layer];
    // bmode, what the views are for: bit 1 the host's direct write (DM_VK_ASTC_DIRECT_WRITE), bit 2 of every level (=2)
    VkImageView *bviews; uint32_t nbviews; uint8_t bfused, bmode;
    uint8_t fwant, no_refmt; VkFormat fwf[4]; uint8_t rfn; uint64_t fw_ns;   // EglantinePS5 (DM_VK_VIEW_REMAKE, vka_tex.c img_refmt): the formats (fwant of them) views were asked in outside its list; never made again with them; not tried before this time
    uint8_t brt, no_brt;     // EglantinePS5 (DM_VK_BLOCK_RT, vka_tex.c img_block_rt): a BC image made for colour attachment views of its blocks; the driver has none at this shape
    int any_fmt;             // DM_VK_UBWC=0: MUTABLE_FORMAT without a list, views of any format
    VkFormat alt;            // the one other format its views may take (its sRGB twin; img_create's format list), or VK_FORMAT_UNDEFINED: views only in its own format
    VkFormat xfmt[8]; int nx; // further formats its format list takes: ones textures over the same memory were seen to view it in (vka_tex.c, learned view formats)
    uint8_t mode;            // its content at first use (vka_tex.c ST_ZERO / ST_FILL / ST_TRACK)
    uint8_t pool_fit;        // its memory requirements fit its storage in the pool (vka_tex_alias_stats): type, size and alignment
    // pool: the texture's pool at the image's creation, pgen its Initialize serial then (hle_nvn.c nvn_pool_live; 0: none or not live); pfin: nvn_pool_fin at the last check;
    // pdead: that pool was finalized since (vka_tex.c img_pool_dead): its storage is not read again
    const void *pool; uint64_t pgen, pfin; int pdead, going;
    uint64_t dying;          // (EglantinePS5, DM_VK_POOL_WAIT_MS) its bytes counted in vka_tex_dying: let go of, its memory not back yet
    int slots;               // (EglantinePS5, DM_VK_SLOT_NULL, vka_tex.c) 1 + the first texture pool slot whose descriptor still names img (0: none)
    uint64_t born;           // (EglantinePS5, DM_VK_POOL_DUMP) the budget's tick at which it was made
    uint8_t orphan;          // (EglantinePS5, DM_VK_REL_IDS) made for a texture ID whose texture the game had finalized (vka_tex.c write_tex): no release will come for its serial
    uint8_t dcap;            // a sparse texture's dense image whose finer levels DM_VK_SPARSE_DENSE_MB left out (vka_tex.c dense_floor)
    struct vka_img *zold;    // the zero-shared image it left while a holder had it (vka_tex.c img_own): destroyed once holds drop to 0
    // Large images (DM_VK_BIGIMG_MB, vka_tex.c "Large images"): draws that bound it for sampling, other textures found over its storage (the first serials)
    uint32_t nsamp, novl; uint64_t ovl[4];
    uint64_t lw_sum; uint8_t lw_n, lw_empty;   // EglantinePS5 (DM_VK_LATE_WATCH): its storage at its last upload, a few places of it (lw_n of them; 0: not looked at), and how many held only zeros
    uint8_t la; uint64_t la_sum;   // EglantinePS5 (DM_VK_TEX_POOL_AHEAD): made before the pool's first reader; its storage at its last upload (DM_VK_TEX_POOL_AHEAD_CHECK=1)
    uint64_t uid;            // EglantinePS5: unique per image made (img_create_), for the texture view memo's re-check
    uint32_t vepoch;         // EglantinePS5: bumped when its views go (its image swapped: rebase, reformat, own memory, unscale)
    uint64_t used;           // the budget's tick (vka_tex.c vka_tex_budget) at which a draw, copy or view last took it
    uint8_t scaled;          // Lichii: made at the render scale (vka_scale_on): w, h are the texture's scaled, d.width / d.height its own size
    uint8_t tall;            // EglantinePS5 (DM_VK_TALL_TEX, vka_tex.c tall_ok): a linear texture taller than the device's images: h is half of d.height, each image row two of its rows
    uint64_t drawn[2];       // Lichii: the last two frames (presents filled, plus 1) a pass drew into it, the newest first (vka_draw.c drawn_again)
    uint64_t ufence;         // EglantinePS5 (DM_VK_IMG_CHECK=1): the newest fence of a submission whose recording took it (vka_t_fence; img_destroy checks it is done)
    uint64_t dec_batch;      // (not used since the ASTC disk cache is gone; kept so that every field after it stays where it was in memory)
    // EglantinePS5 (DM_VK_ASTC_ASYNC, vka_tex.c "Asynchronous ASTC decodes"): a new ASTC texture whose finer levels are decoded in later frames. alv: the image level its
    // sampled views start at meanwhile (view_of; the levels from alv on were decoded at its first use), 0 = every level holds its content. ast: 0 none, 1 its whole decode
    // waits (queued), 2 recorded, in upload batch abatch or an earlier one (the views take every level once the GPU is done with it), 3 given up (the views stay at alv),
    // 4 done, its texture IDs being written again. aprio: a draw bound it since. aframe: the frame it was put off in. atail: every level from alv on was recorded at its
    // first use (its decode later is of the finer levels only)
    uint32_t alv; uint8_t ast, aprio, atail; uint64_t abatch, aframe;
    // EglantinePS5 (DM_VK_TEX_ASYNC, vka_tex.c "Asynchronous first contents"): tas 1 = a new texture's first content put off: the image holds zeros (its placeholder)
    // until its upload from storage is recorded (in the replay thread's idle time, at a frame start once it waited DM_VK_TEX_ASYNC_MAX_FRAMES, or before any use that is
    // not a sample); tframe: the replay frame it was put off in
    uint8_t tas; uint64_t tframe;
    uint8_t held;  // EglantinePS5 (DM_VK_REL_EARLY): a reference was taken from outside the recording thread once (vka_tex_acquire, vka_tex_ref, vka_tex_live_refs)
    uint8_t upok;   // EglantinePS5 (DM_VK_UPLOAD_RETRY): a whole upload from storage was recorded into it once
} vka_img;
// EglantinePS5 (DM_VK_IMG_CHECK / DM_VK_IMG_PIN / DM_VK_REL_DEFER, vka_tex.c "Image lifetime checks"; vka_exec.c): the fence the calling thread records for (the replay thread's
// submission, or a DM_VK_PAR worker's segment's), whether DM_VK_PAR worker segments are queued or recording, the replay thread's wait for them before an image is remade in place,
// and the newest fence whose recording (worker segments included) is complete
extern __thread uint64_t vka_t_fence;
int vka_par_busy(void);
int vka_par_pin_wanted(void);            // (vka_par_quiesce would wait now: the replay thread, DM_VK_IMG_PIN on, a segment queued or recording)
int vka_par_quiesce(const char *why);    // (1 = it waited)
extern _Atomic uint64_t vka_rec_done;
void vka_tex_sub_first(void);            // (vka_rp_sub_begin, before anything of the submission touches an image) DM_VK_REL_EARLY
void vka_tex_sub_last(void);             // (its commit made)
int vka_up_open(void);                   // an upload batch is being recorded (not sent yet)
uint64_t vka_rp_last_commit(void);       // the replay thread's: the last submission it committed (its worker segments may still be recording)
// Texture level lv as a level of im (a sparse texture's image starts at level im->base): 0 when the image does not hold it
static inline int vka_img_lv(const vka_img *im, uint32_t *lv) { if (*lv < im->base) return 0; *lv -= im->base; return *lv < im->levels; }
// The layers a render target view of level lv can name: a 3D texture's slices at that level (drawn into through 2D / 2D-array views, VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT), else the array layers
static inline uint32_t vka_img_slices(const vka_img *im, uint32_t lv) { return im->d.target == NVN_TEXTURE_TARGET_3D ? (im->depth >> lv ? im->depth >> lv : 1) : im->layers; }
vka_img *vka_tex_get(const tex_t *t, VkCommandBuffer cb);   // the texture's image, made (and filled from guest memory, or cleared) on first use in cb; NULL = no image
// Lichii: the render scale, Lichii's resolution setting (nvn_direct_device scale_up / scale_shift): render targets (GPU content, 2D, attachable,
// see vka_tex.c img_create_) are made scale_up / 2^scale_shift times their size; passes over them, their viewports, scissors, clears and copies follow, and recompiled
// shaders read the size through Lichii's RescalingPass (push constants, vka_draw.c). 1, 0: no scale, nothing of it runs
extern uint32_t vka_scale_up, vka_scale_shift;
static inline int vka_scale_on(void) { return vka_scale_up != 1 || vka_scale_shift; }
static inline int32_t vka_scaled(int32_t v) { return (int32_t)(((int64_t)v * vka_scale_up) >> vka_scale_shift); }   // a coordinate
static inline uint32_t vka_scaled_size(uint32_t v) { uint32_t s = (uint32_t)(((uint64_t)v * vka_scale_up) >> vka_scale_shift); return v && !s ? 1 : s; }   // a size (Settings' ScaleUp)
// A scaled image made at the texture's own size again (its content resampled into it): for uses the scale cannot follow (CPU-visible bytes, shader images, a pass with targets of the other
// kind). 0 = it stays scaled (held by a reader outside recording, or no memory). Any thread that records; no render pass may be open in cb
int vka_tex_unscale(vka_img *im, VkCommandBuffer cb, const char *why);
// EglantinePS5 (DM_VK_BLOCK_RT, live, default 1; 0: such targets are not drawn into, as before): a BC texture as a render target through a view of an uncompressed format of
// its blocks' size (the game's shader encodes the blocks, a texel of the target a block). vka_img_blk: im is seen so through format f; vka_tex_block_att: the attachment view
// of a level and layer (the image is remade for such views at the first, its content copied: no render pass may be open in cb), VK_NULL_HANDLE = none
// So is an RGB9E5 texture (DM_VK_E5_RT, live, default 1; 0: not drawn into, as before), its texels the blocks: no attachment format on this device either, and a game that
// packs its HDR colours itself draws into it through R32UI (a sports game's scene)
static inline int vka_img_e5(const vka_img *im) { return im->f.vk == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 && !(im->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT); }
static inline int vka_img_blk(const vka_img *im, const vka_fmt *f) {
    if (vka_img_e5(im)) return f->vk != im->f.vk && f->bw == 1 && f->bh == 1 && f->kind <= 2 && !f->fx && f->bpb == im->f.bpb && VKA_ENV("DM_VK_E5_RT", 1);
    return im->f.bw > 1 && !im->f.astc_bw && im->f.kind == 0 && f->bw == 1 && f->bh == 1 && f->kind <= 2 && !f->fx && f->bpb == im->f.bpb; }
VkImageView vka_tex_block_att(vka_img *im, const vka_fmt *f, uint32_t lv, uint32_t ly, VkCommandBuffer cb);
uint32_t vka_tex_map_gen(void);   // EglantinePS5: moves at every texture mapping dropped, image remade or let go (vka_exec.c, DM_VK_PAR_RT: targets found ready are checked again)
int vka_tex_rt_state(const tex_t *t);   // EglantinePS5 (DM_VK_PAR_RT): a pass over the target would only look its image up (vka_tex.c): 0 not ready, 1 no image, 2 ready, 3 ready and scaled
int vka_tex_astc_copy(vka_img *src, vka_img *dst, VkCommandBuffer cb);   // Lichii: a texture copy between ASTC textures keeps one BC block size on both sides (vka_tex.c); 0 = skip it
uint64_t vka_tex_mem(int *n, uint64_t *gpu_written);   // bytes of image memory now: n images, of which gpu_written bytes the GPU wrote (the rest copies pool storage)
void vka_tex_alias_stats(char *b, size_t n);        // image bytes by content (cleared, filled once, tracked) and how many of them could live on their pool storage
vka_img *vka_tex_acquire(uint64_t serial);          // a reference that keeps the image alive (the present thread), dropped with vka_tex_drop
void vka_tex_drop(vka_img *im);
vka_img *vka_tex_ref(vka_img *im);                  // one more reference to im (dropped with vka_tex_drop)
void vka_tex_refmt(vka_img *im, const vka_fmt *f, VkCommandBuffer cb);   // EglantinePS5 (DM_VK_VIEW_REMAKE): before a view of im in f that its format list does not have: im made again with it (vka_tex.c)
int vka_img_lists(vka_img *im, VkFormat v);         // 1 = im's format list takes views in v (a texture of another format sharing it: learned view formats)
// The GPU writes im (render target, clear, copy destination, storage image): its content is the GPU's from now on (no re-upload from storage), and a linear texture's level 0
// is copied back into its storage when the submission ends (vka_tex_writeback), where the CPU reads it as it would on the original console
void vka_img_written_at(vka_img *im, const char *file, int line);
void vka_img_copied_at(vka_img *im, uint32_t level, const char *file, int line);   // (EglantinePS5: by a copy into one level)
#define vka_img_copied(im, level) vka_img_copied_at(im, level, __FILE_NAME__, __LINE__)
#define vka_img_written(im) vka_img_written_at(im, __FILE_NAME__, __LINE__)   // (the site is logged for a large image's first write, DM_VK_BIGIMG_MB)
// Before a write is recorded into im (an attachment, a clear, a copy destination, a storage image): a zero-shared image gets memory of its own, cleared (vka_tex.c img_own).
// Call it before taking a view of im for the write. Any thread that records (takes the table lock); no render pass may be open in cb unless upload batches are on
void vka_tex_own(vka_img *im, VkCommandBuffer cb);
int vka_tex_own_w(vka_img *im, VkCommandBuffer cb);   // the same before a clear or a copy; 0: it must not be written
void vka_tex_rs_sync(vka_img *im, VkCommandBuffer cb);   // EglantinePS5: a residency image's tiles bound as the game's mappings are now (before a GPU write into it)
void vka_tex_big_stats(char *b, size_t n);           // the largest images the GPU has not written, with what sampled them and what lies over their storage (DM_VK_BIGIMG_MB)
int vka_rp_is_open(void);                            // a render pass is open in the replay's command buffer (vka_draw.c)
void vka_tex_writeback(VkCommandBuffer cb);   // mtl_sub_commit, after the last pass
VkImageView vka_view(vka_img *im, VkFormat fmt, VkImageViewType type, VkImageAspectFlags aspect, uint32_t level, uint32_t nlevels, uint32_t layer, uint32_t nlayers, const VkComponentMapping *swz);
void vka_tex_prepare(VkCommandBuffer cb);           // at submit begin: dirty CPU textures re-uploaded, registered descriptors written
void vka_tex_uploads(VkCommandBuffer cb);
VkDescriptorSet vka_bindless_set(void);
VkDescriptorSetLayout vka_bindless_layout(void);
void vka_barrier_at(VkCommandBuffer cb, const char *file, int line);   // a full memory barrier (the replay orders every transfer op after the previous one)
// EglantinePS5 (DM_VK_CS_OVERLAP, vka_enc.c): the full barrier after a compute dispatch left for the next record; DM_VK_DISPATCH_LOG=2: the frame whose
// dispatches' bindings and barriers are logged (vka_tex.c; ~0: none)
void vka_cs_stats(int say, uint64_t f, double n, uint64_t game_bars);   // (vka_cs_overlap.h) every 300 frames: the dispatches and the barriers between them
uint64_t vka_enc_overlaps(void);   // dispatches recorded so far with no barrier before them
int vka_enc_bar_defer(VkCommandBuffer cb); int vka_enc_bar_deferred(VkCommandBuffer cb); void vka_enc_bar_hold(int on); void vka_enc_bar_flush(void); void vka_enc_bar_drop(void);
extern uint64_t vka_dlog_frame;
#define vka_barrier(cb) vka_barrier_at(cb, __FILE_NAME__, __LINE__)   // the site names the step that ends there in DM_VK_GPUPROF's report (vka_gprof.c)
// DM_VK_GPUPROF (vka_gprof.c): GPU timestamps between the steps of a profiled frame
extern int vka_gp_active;
void vka_gp_mark(VkCommandBuffer cb, const char *file, int line);
void vka_gp_pass(const char *desc);
void vka_gp_part(VkCommandBuffer cb);
void vka_gp_draw(VkCommandBuffer cb, const char *desc, const int *tids, int ntid);   // (EglantinePS5: DM_VK_GPUPROF_DRAWS)
void vka_gp_sub_begin(VkCommandBuffer cb, uint64_t frame);
void vka_gp_commit(VkCommandBuffer cb, uint64_t fence);
void vka_gp_sub_frame(uint64_t f);
// EglantinePS5 (measurement): why a frame's GPU busy time doubles for the same draws (headless/cpu_seconds.cpp prints these each slow second and each 600-present window)
// - DM_VK_GPU_GROUPS (read once, default 1; 0 = off), vka_exec.c: a timestamp where the main draw instance opens and ends each pass (vka_draw.c rp_begin, vka_rp_end),
//   so the frame's busy time splits by the passes' render area (VKA_GG_*) and outside passes (dispatches, copies, clears, barriers), and by NVN queue
// - DM_VK_GPU_PROBE (live, default 1; 0 = off), vka_gprof.c: once a second a fixed ALU-bound dispatch and a 16 MiB device-local read, alone on the GPU (full barriers
//   around them, in the upload batch): their GPU times follow the shader clock and the memory bandwidth, not the game's work
// - DM_VK_MEM_TRACK (read once, default 1; 0 = off), vka_gprof.c: every vkAllocateMemory / vkFreeMemory by memory type and by what was bound into it (images,
//   buffers, imported host memory, other: sparse tile blocks, nothing bound)
enum { VKA_GG_OUT, VKA_GG_BIG, VKA_GG_FULL, VKA_GG_HALF, VKA_GG_QUARTER, VKA_GG_SMALL, VKA_GG_N };   // outside passes; pass area >= 3000 wide, >= 1600, >= 800, >= 400, smaller
enum { VKA_GQ_N = 4 };   // NVN queues told apart (the first three seen; the rest together)
// EglantinePS5 (DM_VK_GG_JUMP_N, live, default 30; 0 = none): what the passes >= 3000 wide held, for the line printed when their GPU time jumps (vka_exec.c gg_eval):
// bench-gw1-1p (one warm run of five) had that group at 3.1-16.8 ms a frame in some seconds, 0.23 ms in the others and in the other runs, the rest of the frame the same.
// vka_gg_mark gives the pass's record (NULL: not such a pass, or no room) and the main draw instance fills it: attachments (flags VKA_PA_*, load op), draws by kind,
// vertices of the direct draws (count x instances), the shaders drawn most (by draws)
enum { VKA_PA_LIST = 1, VKA_PA_ANYFMT = 2, VKA_PA_SPARSE = 4, VKA_PA_ZSHARED = 8, VKA_PA_SCALED = 16, VKA_PA_STORAGE = 32, VKA_PA_DS = 64, VKA_PA_CLEAR = 128, VKA_PA_SAMPLED = 256,
       VKA_PA_HTILE = 512, VKA_PA_NOHTILE = 1024 };   // (HTILE / NOHTILE: what the driver says of a depth attachment's compression, DM_VK_GG_FACTS; neither: not asked)
enum { VKA_PI_AT = 9, VKA_PI_TOP = 6 };
typedef struct { uint64_t serial; uint32_t w, h, layers, lv, l0, nl, fmt, samples, usage, flags; } vka_pat;
// EglantinePS5 (DM_VK_GG_FACTS, live, default 1; 0 = none): with each pass line of a jump, what decides whether its draws keep early depth tests and HiZ.
// fsf: the pixel shader's facts (VKA_FS_*, from its SPIR-V, once per shader key); st: the draw state its draws had (VKA_ST_*, or-ed over them; bits 16-23 the
// depth compare ops seen, by VkCompareOp)
enum { VKA_FS_KNOWN = 1, VKA_FS_DEPTH = 2, VKA_FS_KILL = 4, VKA_FS_MEM = 8, VKA_FS_EARLY = 16, VKA_FS_SAMPLE = 32, VKA_FS_NVN_EARLY = 64, VKA_FS_ALPHA_SPEC = 128, VKA_FS_NONE = 256 };
enum { VKA_ST_DT = 1, VKA_ST_DW = 2, VKA_ST_BIAS = 4, VKA_ST_CLAMP = 8, VKA_ST_CONS = 16, VKA_ST_POLY = 32, VKA_ST_A2C = 64, VKA_ST_ATEST = 128, VKA_ST_MSAA = 256,
       VKA_ST_DBT = 512, VKA_ST_STENCIL = 1024, VKA_ST_RDISC = 2048, VKA_ST_CMP0 = 1 << 16, VKA_ST_ON = 1 << 30 };   // (ON: the facts were gathered)
typedef struct { uint64_t pre, fs; uint32_t draws; uint64_t verts; uint32_t fsf, st; } vka_ptop;
typedef struct { uint32_t w, h, layers, nat, late, draws, idx, ind, mesh, emu, expand, other, ntop; uint64_t verts; vka_pat at[VKA_PI_AT]; vka_ptop top[VKA_PI_TOP]; } vka_pinfo;
vka_pinfo *vka_gg_mark(VkCommandBuffer cb, int group);   // vka_exec.c: the main instance opens a pass of group (or ends one: VKA_GG_OUT) in cb
static inline int vka_gg_group(uint32_t w) { return w >= 3000 ? VKA_GG_BIG : w >= 1600 ? VKA_GG_FULL : w >= 800 ? VKA_GG_HALF : w >= 400 ? VKA_GG_QUARTER : VKA_GG_SMALL; }
// Frame f's GPU detail: out[0..5] busy ms by group (VKA_GG_*), out[6..11] passes by group, out[12..15] busy ms by NVN queue (vka_gpu_queue_serial); 1 = in, 0 = not yet
int vka_gpu_detail(uint64_t f, double out[16]);
uint64_t vka_gpu_queue_serial(int i);   // the NVN queue of out[12 + i] (0: none; i = VKA_GQ_N - 1 holds every queue past the first three)
void vka_gpu_probe_tick(void);          // vka_gprof.c, at a submission's start (the replay thread): the probe, once a second
void vka_memtrack_install(void);        // vka_gprof.c: the vk table's memory calls counted (vka_dev.c init_once)
void vka_up_gpu_time(uint64_t *n, uint64_t *ns);   // vka_dev.c: upload batches timed on the GPU and their GPU time so far (DM_VK_UPLOAD_GPU_TIME, or DM_VK_GPU_GROUPS)
void vka_gpl_counts(uint64_t out[7]);   // vka_pso.c: hybrid draws, linked, optimized, optimizations failed, waiting, oldest waiting (ns), replace latency sum (ns) so far
void vka_gpu_extra_line(int who, char *out, size_t n);   // vka_gprof.c: the probe, hybrid draws, upload GPU time and memory by type since who's last call (who 0 or 1)
void vka_img_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to);
// The control line "screenshot" (vka_ctl.c): the present copies the window texture's crop into its command buffer, then hands the texels to the PNG writer once that submission is done
void vka_ctl_shot_record(VkCommandBuffer cb, vka_img *im, int cx, int cy, int cw, int ch);
void vka_ctl_shot_done(VkFence fence);

VkImageView vka_tex_id_view(int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout);   // texture ID id as a view of shape dim (DMSH_VK_DIM_*); VK_NULL_HANDLE = none fits
void vka_tex_pool_expect(void);   // EglantinePS5 (DM_VK_TEX_POOL_AHEAD): a shader that reads the texture pool by index was translated (any thread)
extern uint64_t vka_rp_other_ns, vka_tex_la_ns;   // (the replay thread's) its busy time in the last present interval without that work; that work's time in this one
int vka_tex_lazy_pending(void);   // Lichii: texture IDs whose images wait for their first use (vka_tex.c tex_lazy)
void vka_tex_lazy_make(VkCommandBuffer cb);   // their images made now, for a shader that reads the texture pool by index (outside a render pass)
void vka_tex_id_desc(int id, char *b, size_t n);   // texture ID id described for a [RED] line
void vka_tex_id_content(int id, char *b, size_t n); int vka_tex_id_one_texel(int id);   // EglantinePS5 (diagnosis: DM_VK_DRAW_TRACE_FULL, DM_VK_ONES_CYCLE)
void vka_tex_feedback(vka_img *const *ims, const uint32_t *levels, int n);   // the open pass's attachments and their levels (n 0: none), for vka_tex_id_view
int vka_tex_id_in_pass(int id);   // texture ID id's image is an attachment of the open pass (vka_tex_feedback's set)
int vka_tex_id_target(int id);                      // the NVN target texture ID id stands for (its view's), -1 = not registered
// EglantinePS5 (vka_tex.c "Null views and pass targets in the memo"): the two above on the recording thread, from the binding's memo entry (id, dim) while it holds,
// without the table lock; else as the two above
int vka_tex_id_in_pass_rec(int id, uint8_t dim);
int vka_tex_id_target_rec(int id, uint8_t dim);
// EglantinePS5: texture ID id, a 2D texture, as the 3D texture a shader's 3D slot samples (vka_tex.c: its storage as a 3D image of depth 1); VK_NULL_HANDLE when it cannot be
#define VKA_SERIAL_AS3D (1ull << 62)
VkImageView vka_tex_id_view_3d(int id, VkCommandBuffer cb, uint8_t dim, VkImageLayout *layout);
int vka_tex_int_float(void);   // EglantinePS5 (DM_VK_TEX_INT_FLOAT, tex_lookup.inc): an integer texture may be sampled through a float declaration
int vka_tex_id_info(int id, int *target, int *format); void vka_tex_id_info_counts(uint64_t c[4]);   // EglantinePS5 (guest-reads, vka_tex.c): the target and format of texture ID id at once, without the table lock when it can (1 = registered); answered without the lock, under it, the ns under it, of the first from the registration queue (claim-cost)
int vka_tex_id_reads_level(int id, const vka_img *im, uint32_t lv, uint32_t l0, uint32_t nl);   // EglantinePS5 (DM_VK_FB_LOOP): ID id samples image im from its level lv on (DM_VK_MIP_CHAIN_LOOP: or from one before it, lv among its levels), and one of the layers l0+nl
int vka_tex_id_pending(int id);                     // texture ID id is registered and its image is not made yet (its first use records commands)
VkImageView vka_tex_id_view_rec(int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout, int *scaled);   // the same on the recording thread, through a memo (DM_VK_TEX_MEMO); *scaled: its image is (vka_img.scaled)
int vka_tex_id_pending_rec(int id, uint8_t dim);
// EglantinePS5: a texture binding's memo lookup, made once a draw by its pending check (make_images) and taken by its view lookup (stage_writes); ok 0 = none
typedef struct vka_tref { const void *m, *im; uint32_t gen, fbep; int ok; } vka_tref;
int vka_tex_id_pending_rec_t(int id, uint8_t dim, vka_tref *t);
// EglantinePS5 (DM_VK_TEX_PREP, vka_tex.c): the new sampled texture IDs a draw binds (make_images, before it makes their images): the ASTC ones whose format scan and
// staging copy their first use would make (astc_pre_make) are read together on the upload helpers; each one's first use then takes its own (vka_tex_prep_end: the rest dropped)
int vka_tex_prep_on(void);
void vka_tex_prep_ids(const int *ids, int n, VkCommandBuffer cb);
void vka_tex_prep_end(void);   // vka_tex_id_pending_rec, and *t (when not NULL) the memo entry that answered it
// EglantinePS5 (DM_VK_TEX_AHEAD, vka_exec.c ta_walk; vka_tex.c): the texture IDs the rest of a walk binds, read on vk-texahead once a new texture was read from storage
// since the last look-ahead; those with no image yet have their storage touched on vk-texwarm ahead of their draws. vka_ta_n: the counts (the burst line)
int vka_tex_ahead_on(void);
void vka_tex_ahead_ids(const int *ids, int n);
enum { VKA_TA_WALKS, VKA_TA_RECS, VKA_TA_BINDS, VKA_TA_WALK_NS, VKA_TA_CUT, VKA_TA_WAITS, VKA_TA_WAIT_NS, VKA_TA_IDS, VKA_TA_QUEUED, VKA_TA_QBYTES, VKA_TA_TOUCHED, VKA_TA_TOUCH_NS,
       VKA_TA_FLT, VKA_TA_FLT_NS, VKA_TA_NEW, VKA_TA_HIT, VKA_TA_SCANNED, VKA_TA_N };   // (VKA_TA_SCANNED: DM_VK_TEX_AHEAD_SCAN, vka_tex.c)
extern _Atomic uint64_t vka_ta_n[VKA_TA_N];
VkImageView vka_tex_id_view_rec_t(const vka_tref *t, int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout, int *scaled);   // vka_tex_id_view_rec, from *t while it holds
int vka_tex_id_made(int id, int storage, const void **im);   // (DM_VK_CS_OVERLAP) the image ID id's next binding uses: 1, 0 none, -1 not known yet
int vka_tex_id_storage_pending(int id);            // texture ID id's image exists without storage use and would be remade with it at its next storage binding (a draw ends its pass first)
VkFormat vka_tex_id_buffer(int id, int storage, uint64_t *addr, uint64_t *bytes, uint32_t *texel);   // Lichii: texture ID id's storage as a texel buffer and its Vulkan format (VK_FORMAT_UNDEFINED = none)
void vka_tbuf_retire(uint64_t fence);               // Lichii: the texel buffer views made since the last call belong to fence (vka_draw.c tbuf_view)
VkSampler vka_samp_id_rec(int id);
VkSampler vka_samp_id(int id);                      // sampler ID id; VK_NULL_HANDLE = not registered
VkSampler vka_samp_default(void);                   // the sampler an unbound sampler slot reads with (nearest, clamp to edge)

// ---------- Shaders (vka_shader.c) ----------
// A shader is one library entry with its module made (Lichii: each a one-entry library its recompiler made, nvn_recompile.c); it lives as long as the process
#include "vka_cs_ref.h"
#include "vka_bind.h"
typedef struct vka_shader {
    uint64_t key; const dmsh_vk_entry *e; const dmsh_vk_bind *b;
    const vka_shlib *lib;               // the library the entry is in (its header's translator answers; its other modules)
    uint64_t cid;                       // its base module's content (mod_cid) when the library's copy of the SPIR-V was given back (cs_bare); else 0
    VkShaderModule mods[4];             // by DMSH_VK_MOD_* variant, made when a pipeline first asks (the base when the shader is made)
    struct vka_vinmod *vin;             // vertex modules with integer-fed inputs retyped, by masks (vka_shader_vin_module)
    struct vka_vinmod *fout;            // pixel modules with float outputs retyped for integer targets, by masks (vka_shader_fout_module)
    vka_span c1; VkDeviceSize c1_len;   // the c1 bytes in static memory (none when c1_len is 0)
    int bad;                            // refused: no module, an unknown binding, an NV-only capability (logged once with its key)
    int gs_fx;                          // a geometry shader's memory writes (vka_spv_gs_claim): above 0, its draws bind a claim buffer at VKA_GS_CLAIM_BINDING
    VkShaderModule gs_claim;            // its module with those writes under the per-primitive claim, made when a pipeline first asks
    const uint8_t *nvn2_control;        // Lichii: a recompiled shader's NVN2 control section (nvn_recompile.c), NULL for the library's
    vka_span loop_guard;                // Lichii: a recompiled shader's loop guard word (static memory; none when it has no loops)
    uint16_t scale_tex_binding;         // Lichii: a recompiled shader's first texture binding and that texture's bit in the render scale's push constants
    uint8_t scale_tex_bit, scale_tex_bits;   // (nvn_direct.h nvn_direct_scale_texture_bit; scale_tex_bits 0: no textures)
    uint8_t gs_in;                      // Lichii: a recompiled geometry shader's input primitive (nvn_recompile.c vka_rc_gs_input), 0 for the other stages
    uint64_t src_key;                   // a capture variant's own shader key; 0: key is
    uint8_t xfb;                        // EglantinePS5 (DM_VK_XFB): a capture variant (nvn_recompile_xfb.inc): its key is no translation's, its pipelines stay out of the prewarm list
    uint32_t *ip_words; uint32_t ip_n;  // EglantinePS5 (DM_VK_CS_INTERP): a large compute program's SPIR-V, until its pipeline is there
    uint8_t mesh_emu;                   // Lichii: a shader of the mesh emulation (nvn_recompile.c vka_rc_mesh_emu): its key is no translation's, its pipelines stay out of the prewarm list
} vka_shader;
// by NVN stage; bad: stages whose shader is refused (bit = NVN stage) or VKA_BAD_MISSING (their draws are skipped). Lichii: depth, recompiled shaders' depth mode
// (1 + gl_depth: the pre-rasterization stages are translated for one, vka_rc_shader; 0: any)
// Lichii: gs_in, a geometry shader's input primitive (vka_rc_gs_input; 0: no geometry shader); vin_types, the vertex inputs' types it was resolved for
// (vka_rc_vin_types)
typedef struct { vka_shader *sh[VKA_NSTAGE]; unsigned bad; uint64_t vin_types; uint8_t depth, gs_in; } vka_progsh;
int vka_progsh_current(const vka_progsh *ps);   // 1 = ps's shaders fit the depth mode, the draw's primitive and its vertex input types now
#define VKA_BAD_MISSING (1u << VKA_NSTAGE)   // vka_progsh.bad: a stage's shader is not in the library (its NVN stage unknown)
int vka_prog_shaders(const prog_t *p, vka_progsh *out);      // 1 = resolved (stages the program lacks are NULL); 0 = no program
void vka_prog_put(uint64_t serial, const vka_progsh *ps);   // a program made by the host itself (the selftest), by serial
vka_shader *vka_shader_make(const vka_shlib *L, uint64_t key);
vka_shader *vka_shader_by_key(uint64_t key, int gl_depth, uint32_t gs_in, uint64_t vin_types);   // the recompiled shader of key in depth mode gl_depth (vka_rc_by_key); NULL = not translated or refused
VkShaderModule vka_shader_module(vka_shader *s, int variant);
void vka_shader_cs_done(vka_shader *s);              // compute shader s has its pipeline: its module goes (DM_VK_CS_MOD_FREE)
void vka_shader_lost_buffer(const vka_shader *s, unsigned binding, uint64_t addr);   // logs where a buffer's address that names no memory came from
uint64_t vka_shader_cid(const vka_shader *s);        // mod_cid of its base module (vka_pso.c)
int vka_gs_one(void);   // EglantinePS5 (DM_VK_GS_ONE): 1: that module serves the draws without a claim too (the claim buffer's first word)
VkShaderModule vka_shader_gs_module(vka_shader *s);   // a geometry shader's module with its memory writes made once per primitive (vka_spv_gs_claim)
#define VKA_SET_FS 2   // Lichii: a graphics pipeline's pixel shader resources: their own set (vka_pso.c layout_slow; its module remapped, vka_shader.c)
#define VKA_GS_CLAIM_BINDING (DMSH_VK_STAGE_GS * DMSH_VK_STAGE_BINDINGS + DMSH_VK_STAGE_BINDINGS - 1)   // set 0: the claim words of such a shader (the stage's last binding)
#define VKA_F_RENDER_AREA 16384   // Lichii: an entry flag of recompiled shaders past the library's DMSH_VK_F_*: reads the draw's render area (vka_draw.c, nvn_direct.h NVN_DIRECT_RENDER_AREA_OFFSET)
VkShaderModule vka_shader_fout_module(vka_shader *s, uint32_t umask, uint32_t smask);
int vka_shader_fout_retyped(vka_shader *s, uint32_t umask, uint32_t smask);   // 1 when that module is a rewritten one (not the base module it falls back to)   // the base pixel module with those float outputs as uint / int vectors of their bits (vka_spv_fout_retype), made once per masks
// EglantinePS5 (DM_VK_ALPHA_TEST): the pixel module of a library variant with NVN's alpha test written in (vka_spv_alpha_test; func: vka_gkey.alpha_func;
// the reference a push constant at NVN_DIRECT_ALPHA_REF_OFFSET, vka_draw.c aref_push);
// the variant's own module, logged, when it cannot be. For the entries without DMSH_VK_F_ALPHA_TEST, which the run-time recompiler makes
VkShaderModule vka_shader_atest_module(vka_shader *s, int variant, uint32_t func);
void vka_alpha_ref_note(uint32_t ref);   // a reference pushed (float bits): the distinct ones counted, in the "alpha test:" log lines
#define VKA_FS_RETYPE 4                  // vka_gkey.fs_variant beyond the library's DMSH_VK_MOD_*: the base pixel module with its float outputs at integer attachments retyped (vka_pso.c fout_masks)
VkShaderModule vka_shader_vin_module(vka_shader *s, uint32_t umask, uint32_t smask);   // the base module with those float inputs as uvec4 / ivec4 (vka_spv_vin_retype), made once per masks   // the module of that variant (DMSH_VK_MOD_*), made on first use; VK_NULL_HANDLE = the entry has none   // the shader of key in library L (the game's, or the selftest's own); NULL = not there or refused
// Lichii's recompiler (nvn_recompile.c): control sections kept at nvnProgramSetShaders; the draw whose state translation reads; a program stage's shader (*st its NVN
// stage, -1 without a kept control section); a shader by key; a recompiled compute shader's c[0]
void vka_rc_keep(const prog_t *p);
void vka_rc_code_pool(const void *mem, uint64_t size);   // (EglantinePS5, early-translate) nvnMemoryPoolInitialize of a shader code pool (nvn_recompile_ahead.inc)
typedef struct vka_dstate vka_dstate;
void vka_rc_draw(const vka_dstate *d, int prim);   // (Lichii: prim, the draw's NVN primitive; -1 a dispatch)
uint32_t vka_rc_gs_input(void);                     // Lichii: 1 + the Shader::InputTopology a geometry shader is translated for at this draw
uint64_t vka_rc_vin_types(void);                    // the draw's vertex input types (vka_dstate.vin_types)
vka_shader *vka_rc_xfb_shader(const prog_t *p, int st, int discard, const nvn_direct_xfb **x);   // EglantinePS5 (DM_VK_XFB): stage st with its outputs captured, *x which; NULL: not made (logged)
vka_shader *vka_rc_shader(const prog_t *p, unsigned i, uint64_t key, uint32_t prim_inputs, int gl_depth, int *st);
void vka_rc_trace_guest(const prog_t *p, uint64_t key);   // (EglantinePS5: DM_VK_DRAW_TRACE_FULL) the game's own code and control section of a program's stage, logged in hex
int vka_rc_stage(uint64_t key);         // NVN stage of a kept control section, -1 none
uint32_t vka_rc_prim(uint64_t key);     // a recompiled mesh shader's generic outputs per primitive
// Lichii: NVN2 task and mesh programs without VK_EXT_mesh_shader (vka_draw.c "Mesh emulation"): the program's task program (if any) and mesh program as compute
// shaders writing the emulation's buffers, walked and bound as NVN stages 6 and 7 (ts, ms), and the vertex shader that draws their output (vs); a workgroup's block
// of output words, the vertices a workgroup draws, the primitives (0 points, 1 lines, 4 triangles), the task payload's words per workgroup, the generics the mesh
// program writes per vertex or per primitive, per primitive, and whether it writes PrimitiveId per primitive (pid)
// (EglantinePS5, DM_RC_EMU_KEEP, nvn_recompile.c: kept 1 made from an earlier run's records at a draw, 2 at boot; used: a draw took it in this run)
typedef struct vka_mesh_emu { vka_shader *ts, *ms, *vs; uint32_t block_words, group_vertices, topology, payload_stride, written, prim, pid; uint64_t key; uint8_t kept, used; } vka_mesh_emu;
unsigned vka_rc_emu_ahead(vka_shader ***out);   // (EglantinePS5, DM_RC_EMU_KEEP) every kept emulation made now; its compute shaders into *out (malloc'd): how many
void vka_rc_emu_counts(unsigned o[6]);          // (EglantinePS5) emulations translated now, kept at a draw, made ahead, ahead ones drawn; pixel shaders translated now, kept
int vka_mesh_emu_on(void);              // vka_draw.c: mesh draws are emulated (DM_VK_MESH_EMU: 1, the default, without VK_EXT_mesh_shader; 2 always; 0 never)
int vka_rc_prog_stage(const prog_t *p, int st, uint64_t *key);   // the stage index of p whose shader (*key) is of NVN stage st (a kept control section), -1 none
const vka_mesh_emu *vka_rc_mesh_emu(const prog_t *p, int gl_depth);   // p's task and mesh programs emulated (made at the first draw, with its state); NULL: not made (logged once)
int vka_rc_mesh_emu_fs(const prog_t *p, const vka_mesh_emu *m, vka_shader **out);   // p's pixel shader after m's vertex shader (per-primitive inputs flat): 0 refused, 1 *out (NULL: p has none)
vka_shader *vka_rc_by_key(uint64_t key, int gl_depth, uint32_t gs_in, uint64_t vin_types);
unsigned vka_rc_stage_keys(int st, uint64_t **out, uint64_t **vin);   // the kept translations' shader keys of NVN stage st (malloc'd); vin (EglantinePS5; may be NULL): the vertex input types each was made for
void vka_rc_counts(unsigned *made, unsigned *kept);    // shaders made this run, of them kept from earlier runs
void vka_rc_spec_void(void);            // (EglantinePS5) no saved pipeline cache was taken in: the marks of all of them dropped
size_t vka_rc_spec_pending(void);       // speculative translations whose libraries are not in a saved pipeline cache yet (vka_pso.c save_now)
void vka_rc_spec_commit(size_t n);      // the first n of them are: marked done in vk_recompiled.bin
vka_shader *vka_shader_scratch(const vka_shlib *L, uint64_t key);   // a shader for a cache-only stage library: not in the shader table, given back with vka_shader_scratch_free
void vka_shader_scratch_free(vka_shader *s);
int vka_pso_cache_ready(void);            // Lichii: the adopted device's pipeline cache is available
void nvn_direct_on_cache_open(void (*fn)(int restored, void *ctx), void *ctx);   // EglantinePS5 (DM_VK_PSO_ASYNC, vka_pso.c): fn once the pipeline cache is open
int vka_calm_width(void);   // (EglantinePS5, vka_calm.h) how many more background compiles the frames bear now
uint64_t vka_load_ended(uint64_t* len);   // (vka_calm.h)
int vka_loading(void); int vka_log_turn(_Atomic uint64_t s[2], unsigned first, unsigned per_10s);   // (vka_calm.h)
int vka_prepare_on(void);   // (EglantinePS5, nvn_recompile_prepare.inc) 1 while the game is held for its programs
int64_t vka_pool_free(void);   // (EglantinePS5, tex/tex_pick.inc) the memory pool's free bytes, an estimate; -1 not known
int vka_cs_ref_of(const vka_shader *s, vka_cs_ref *r); int vka_cs_ref_ready(const vka_shlib *L, uint64_t key);   // (EglantinePS5, vka_pso_csref.inc)
void vka_cs_ref_note(uint64_t slot, uint64_t hash, const uint8_t *z, uint32_t n, uint32_t raw);
void vka_rc_ref_loaded(uint64_t slot, uint64_t hash, uint8_t *z, uint32_t n, uint32_t raw); void vka_rc_ref_clear(void);   // (nvn_recompile_ref.inc)
int vka_cs_store_ready(void); void vka_cs_store_flush(void);   // (EglantinePS5, vka_pso_csstore.inc) its file was read; written now
int vka_cs_store_known(uint64_t key); int vka_cs_store_full(void);   // (EglantinePS5, vka_pso_csstore.inc) key's pipeline is kept packed; no room for more
int vka_cs_ahead_soon(vka_shader *s); int vka_cs_ahead_shader(vka_shader *s);   // (_soon, EglantinePS5: its dispatch is about to come, DM_VK_CS_FAST_AHEAD) Lichii: a compute program's pipeline, returns whether built with the cache
void vka_lib_ahead_shader(vka_shader *s, int part);   // a stage library (1 pre-rasterization, 2 fragment shader) in the most common state, for the caches only
void vka_lib_ahead_clamp(int on);   // EglantinePS5 (DM_VK_SPEC_AGAIN): this thread's next vka_lib_ahead_shader calls: with depth clamp
void vka_lib_ahead_shader_keep(vka_shader *s, int part);   // EglantinePS5 (generic-first): the same, kept in the library map (a speculative translation kept for its draw)
// EglantinePS5 (DM_VK_GEOM_AHEAD, vka_pso.c): the pre-rasterization library of a vertex shader (vs NULL: gs is a capturing vertex shader) and a geometry shader, both
// vka_shader_scratch ones, kept in the library map; gs_in: 1 + the input topology; claim: vka_gkey.gs_fx; link: the pipeline a draw that rasterizes nothing needs is linked too.
// *words: SPIR-V words kept. 1 made, 2 there already, 0 not made, -1 no room
int vka_lib_ahead_geom(vka_shader *vs, vka_shader *gs, uint32_t gs_in, int claim, int link);
void vka_rc_geom_wake(void);   // a draw took one: there is room for more (nvn_recompile_geom.inc)
void vka_rc_geom_met(const vka_shader *vs, const vka_shader *gs);   // a draw's pipeline with these two was made
void vka_lib_geom_counts(uint64_t c[6]);   // libraries kept, used; links kept, used; the kept unused ones' SPIR-V words; pipelines not optimized again
int vka_discard_key(void);   // DM_VK_DISCARD_KEY
void vka_lib_ahead_shader_d(vka_shader *s, int part, const struct vka_dstate *d);   // EglantinePS5: the same in draw d's state (DM_VK_LIB_AHEAD_KEEP: kept in the library map)
// EglantinePS5 (cold-pso2): what the look-ahead knows of a draw's targets (nvn_recompile_ahead.inc, from SET_RT records): set, their sample count, the colour
// targets bound (amask) and those of UINT formats (umask); vka_lib_ahead_draw: the stage library in draw d's state with them (scratch: s a vka_shader_scratch one)
typedef struct { uint8_t set, samples, amask, umask; } vka_ahead_rt;
void vka_lib_ahead_draw(vka_shader *s, int part, const struct vka_dstate *d, const vka_ahead_rt *rt, int scratch);
void vka_lib_counts(uint64_t *compiled, uint64_t *ahead);   // graphics pipeline libraries compiled outside the ahead threads (over 20 ms), made ahead
void vka_rc_cs_c0(const vka_shader *sh, const vka_bstate *s, uint8_t *d);
// EglantinePS5 (DM_VK_CS_INTERP, vka_interp.inc): a compute program run without its pipeline until that is made
// where its operations lie; the bindings of ubo[k], ssbo[k]
typedef struct vka_interp { uint32_t off, bytes, variant; uint8_t nu, ns; uint8_t u[8], s[20]; } vka_interp;
struct vka_layout_s;
VkPipeline vka_cs_pipeline_ip(vka_shader *cs, const struct vka_layout_s *lay, const vka_interp **ip);   // NULL with *ip: no pipeline yet, run it so
int vka_ip_ahead_enough(vka_shader *s); int vka_ip_on(void); int vka_opt_cs_one(void);
void vka_ip_words(vka_shader *s);   // (vka_shader_make) keeps a large program's SPIR-V until it is turned into operations or its pipeline is there
VkPipeline vka_ip_pipe(const vka_interp *ip, struct vka_layout_s *lay); VkBuffer vka_ip_buf(void);
int vka_static(VkDeviceSize n, VkDeviceSize align, vka_span *out);   // host-visible memory for the process's life (c1 bytes, the support and zero buffers)

// ---------- Pipelines (vka_pso.c) ----------
typedef struct {   // what a graphics pipeline is made from beyond its shaders and layout: zero-filled, then compared bytewise
    uint32_t cfmt[8], dfmt, sfmt;     // attachment formats (VK_FORMAT_UNDEFINED = none)
    uint8_t ncolor, samples, topo, poly_mode, depth_clamp, a2c, logic_en, logic_op, gl_depth, fs_variant, alpha_func, gs_fx;   // fs_variant: DMSH_VK_MOD_*; alpha_func: NVN_ALPHA_FUNC_* or 0; gs_fx: 1 = the geometry module with the claim (vka_shader_gs_module)
    uint32_t vin_u, vin_s;            // float vertex inputs fed UINT / SINT formats: retyped in the vertex module (vka_spvpatch.c), by location
    uint32_t zero;                    // EglantinePS5: always 0 (padding without a name before; build 382 kept the alpha test's reference here: such records are dropped, pw_rec_ok)
    uint64_t vin_types;               // the vertex shader's input types (DMSH_VK_TYPE_* by location): it is translated for them
    struct { uint8_t en, src, dst, op, srca, dsta, opa, mask; } att[8];
    // Lichii: the sample mask (of the key's samples), the patch's control points (0: no tessellation), conservative rasterization (cons: on, dilate:
    // quarter pixels), the last vertex provoking, VK_NV_viewport_swizzle's swizzles of viewport 0 (0: none), the exclusive scissor's dynamic state, a shading rate attachment
    uint16_t sample_mask; uint8_t patch, cons, dilate, provoking_last, excl, vrs; uint8_t vp_sw[4];
    uint32_t vin_static;              // no vertex input dynamic state: the attributes and bindings below are part of the pipeline
    struct { uint32_t fmt, offset; uint8_t binding, used, pad[2]; } va[32];   // by location
    struct { uint32_t stride, divisor; uint8_t used, pad[3]; } vb[33];         // by binding (stream; 32 = the zero buffer of inputs no attribute feeds)
} vka_gkey;
// EglantinePS5 (DM_VK_DESC_TMPL, vka_draw.c): a draw set layout's descriptor update template (vka_pso.c dtmpl_get). Its payload is nslot slots of 24 bytes (vka_dslot:
// a VkDescriptorBufferInfo {buffer, offset, range}, a VkDescriptorImageInfo {sampler, view, layout} or a VkBufferView in a), the layout's bindings in its order, each
// binding's descriptors in a row: binding b's element e is slot map[b].base + e (b < nb; map[b].count 0: not a binding of the layout). push: a push descriptor
// template of set 0, else one that updates a set of layout l. t is VK_NULL_HANDLE for a layout without bindings (nothing to write). dflt: the payload's state
// before a draw's writes (null descriptors, the default sampler), made by the recording thread that first takes the template (vka_draw.c tm_dflt)
typedef struct { uint64_t a, b, c; } vka_dslot;
typedef struct vka_dtmpl {
    VkDescriptorUpdateTemplate t; VkDescriptorSetLayout l; int push;
    uint32_t nslot, bytes, nb;
    struct { uint16_t base, count; uint32_t type; } *map;
    vka_dslot *dflt;
} vka_dtmpl;
enum { VKA_DTMPL_MAX = 1024 };   // the most descriptors a template's payload holds (a layout with more has none)
typedef struct vka_layout_s {
    VkPipelineLayout layout; VkDescriptorSetLayout set0; int push; uint32_t ndesc;
    // Lichii, graphics: the pixel shader's own set (VKA_SET_FS, allocated), and the independent-sets layouts its stage libraries are made with
    VkDescriptorSetLayout set_fs; uint32_t ndesc_fs; VkPipelineLayout pre_layout, fs_layout;
    vka_dtmpl *t0, *tfs;   // EglantinePS5: set0's and set_fs's update templates (NULL: none, the draws write descriptors one by one)
} vka_layout;
int vka_layout_of(vka_shader *const sh[VKA_NSTAGE], int compute, vka_layout *out);   // the set-0 layout of these stages' records with the pools' set 1
VkPipeline vka_gfx_pipeline(vka_shader *const sh[VKA_NSTAGE], const vka_layout *lay, const vka_gkey *k, int wait);   // wait: never left to the asynchronous threads (vka_pso.c)
VkPipeline vka_gfx_pipeline_last(int wait);   // EglantinePS5 (vka_draw.c DM_VK_DIRTY): what vka_gfx_pipeline returns for its last call's key again (its entry read now)
VkPipeline vka_cs_pipeline(vka_shader *cs, const vka_layout *lay);
VkPipeline vka_cs_pipeline_skip(vka_shader *cs, const vka_layout *lay, int skip_ok, int *pending);   // (EglantinePS5, DM_VK_MESH_CS_ASYNC) skip_ok: left to the asynchronous threads on a miss, *pending 1 (VK_NULL_HANDLE)
void vka_pso_save(int force);         // the VkPipelineCache and the prewarm list to the app's files (DM_TEMP): due DM_VK_PCACHE_SAVE_S after the last save, on the saver thread; force = now, on the caller's
void vka_pso_waits(uint64_t *save_ns, uint64_t *pw_wait_ns);   // cumulative: time saving the cache (saver thread), the frame path's waits for a prewarm thread making the same pipeline
double vka_gpu_span_ms(uint64_t f);   // frame f's submissions from first part's start to last part's end (vka_exec.c); -1 = not in yet

// ---------- Draws and dispatches (vka_draw.c) ----------
// The NVN state a queue keeps between submissions, as nvn_mtl.m's S (state_reset gives NVN's defaults)
// EglantinePS5: the state groups of vka_dstate.dgen (DM_VK_DIRTY): the pipeline key and vertex input layout, the vertex buffers, then the dynamic state's groups: viewport and
// depth range, cull mode / front face / rasterizer discard, depth and stencil tests, stencil masks and references, depth bias, blend constants
enum { VKA_DG_PIPE, VKA_DG_VBUF, VKA_DG_VP, VKA_DG_RAST, VKA_DG_DS, VKA_DG_STENCIL, VKA_DG_BIAS, VKA_DG_BLEND, VKA_DG_N };
typedef struct vka_dstate {   // (named: nvn_recompile.c declares it ahead)
    vka_bstate b;
    const prog_t *bst[VKA_NSTAGE], *cprog;   // the program bound per graphics stage (NVN stage bits; [5] unused, [6] / [7] NVN2's task and mesh bits), the compute program
    blend_st blend[8]; color_st color; chmask_st chmask; ms_st ms; poly_st poly; ds_st ds;
    va_st attr[32]; int nattr; uint64_t vin_types; vs_st stream[16]; int nstream; NVNbufferRange vbuf[16];   // vin_types: DMSH_VK_TYPE_* by location
    uint32_t st_vmask[2], st_wmask[2], st_ref[2];
    p_poly_offset po; float vp[16][4]; float dr[2]; int has_vp, depth_clamp; uint8_t vp_sw[16][4]; p_depth_bounds dbounds;
    float blend_color[4], alpha_ref;
    p_prim_restart restart; int rast_discard, tf_on;
    // EglantinePS5 (DM_VK_XFB, vka_draw.c "Transform feedback"): the buffers bound; tf_fresh: begun, nothing captured yet (the offsets are 0); the place of its offsets
    // (tf_slot), the first captured buffer and its stride, for DrawTransformFeedback; the control address Begin or Resume named
    struct { uint64_t addr, size; } tf_buf[4]; int tf_fresh; uint32_t tf_slot, tf_b, tf_stride; uint64_t tf_ctl;
    // Lichii: the command-buffer state of hle_nvn.c's "Command-buffer state" section
    int patch; float tess_inner[2], tess_outer[4]; uint32_t sample_mask;
    int cons, cons_mode, subpixel_bias[2], provoking; float dilate;
    int excl_on, excl_n; int32_t excl[16][4];
    p_vrs_image vrs; uint8_t vrs_pal[16][16];
    int inited;
    // EglantinePS5: generations of the driver segments' inputs (vka_draw.c drv_seg): each write of a stage's storage buffers (c0: bgen[st][0]), of its textures, samplers
    // or images (c2: bgen[st][1]), or of the push constants (pgen: graphics, compute) takes a value never given before in the process (vka_draw.c bgen_new), so states that
    // hold the same value there (copies: a worker's snapshot, a queue's saved state) hold the same inputs. Last: vka_exec.c's reuse study hashes the fields before them
    uint64_t bgen[VKA_NSTAGE][2], pgen[2];
    // EglantinePS5 (DM_VK_DIRTY, vka_draw.c "Dirty tracking"): the same kind of generation for the state groups a draw turns into Vulkan state: VKA_DG_PIPE what its pipeline
    // key and vertex input layout read, VKA_DG_VBUF its vertex buffers, the others each a group of its dynamic state. A state op that writes a field of a group gives it a new
    // value; a draw instance's memo of the last draw holds the values it was made from, and a group whose value is the memo's is not dirty (valid in copies, as bgen)
    uint64_t dgen[VKA_DG_N];
    // EglantinePS5 (DM_VK_COND_WAIT / DM_VK_COND_LOG, vka_exec.c rc_decide): the address of the render condition the draws are under when it lets them through now and did not
    // at its last decision (or has none): draws the game may make once. 0 otherwise
    uint64_t cond_once;
} vka_dstate;
// EglantinePS5 (diagnosis, DM_VK_DRAW_LOST, vka_exec.c): what became of the draws, by target and programs. kind: 0 a draw reached vka_draw, 1 it was recorded (sh: its shaders),
// 2 a render condition skipped it
extern int vka_dl_on;
void vka_dl_note(const vka_dstate *d, const p_set_rt *rt, int has_rt, const p_draw *dw, const p_draw_idx *di, vka_shader *const *sh, int kind);
void vka_dstate_reset(vka_dstate *d);
// EglantinePS5 (DM_VK_SHADER_AHEAD, nvn_recompile_ahead.inc): the shaders of a walk's later draws translated ahead on worker threads. resolve (vka_draw.c) takes a
// program's jobs before vka_prog_shaders (claim: the stages left to translate now, their slots in excl) and gives them back after (release); a claim that leaves
// stages to translate starts the look-ahead (vka_exec.c vka_exec_lookahead: scan_begin, note at each draw or dispatch with the state there, scan_end); the walk's
// end drops what no draw took (drop); line: the hitch report's
int vka_sa_on(void);
void vka_sa_met(uint64_t serial);   // EglantinePS5 (DM_VK_LIB_SCAN, nvn_recompile_met.inc): a draw resolved this program
void vka_sa_lib_miss(void);           // the frame path is about to compile a stage library: the look-ahead for the walk's other new programs' libraries
int vka_sa_claim(const prog_t *p, uint64_t *excl, int *nexcl);
void vka_sa_release(void);
void vka_sa_scan_begin(const uint64_t *excl, int nexcl);
int vka_sa_mesh_fs(void);   // EglantinePS5 (DM_VK_SHADER_AHEAD_MESH_FS): the pixel shaders of emulated mesh programs are taken ahead
int vka_sa_note(const vka_dstate *d, int prim);   // prim: the draw's NVN primitive, -1 a dispatch; 0 = no room for more jobs
void vka_sa_set_rt(const p_set_rt *rt);   // (cold-pso2) the look-ahead walked a SET_RT record (NULL: no targets bound): the targets its later draws' library jobs are made for
void vka_sa_scan_end(uint64_t ns, int draws);
void vka_sa_drop(void);
// EglantinePS5 (DM_VK_LIB_TRACE_MS, vka_pso.c lh_line): when the library this thread makes next was queued; one a draw took out of the queue before a worker began it
void vka_lib_queued(uint64_t t);
void vka_lib_left(uint64_t skey, int pixel, uint64_t tq, uint32_t ahead);
int vka_sa_waiting(void);   // jobs wait for a worker (a hint, no lock): the pipeline optimizer lets them go first (DM_VK_OPT_YIELD_MS)
void vka_sa_line(char *o, size_t n);
int vka_sa_more(int any);   // the walk's last look-ahead stopped for want of room and there is room again (any: whatever room; else half of the table): to be made again (DM_VK_SHADER_AHEAD_AGAIN)
uint64_t vka_sa_cpu_ns(void); int vka_sa_handed(void); void vka_sa_frame_time(int self, uint64_t wall_ns, uint64_t cpu_ns);   // the frame path's own translations, for the hitch report (vka_sa_line2)
void vka_sa_line2(char *o, size_t n);
void vka_sa_line3(char *o, size_t n);   // EglantinePS5 (guest-reads): the translations' and the job checks' reads by path, since its last line
int vka_exec_lookahead(const uint64_t *excl, int nexcl);   // (the replay thread, at a draw or dispatch of the walk: once a walk)
int vka_state_op(vka_dstate *d, uint32_t op, const void *a);   // 1 = a state record, taken
// EglantinePS5: whether vka_state_op takes op (its cases; vka_draw.c vka_state_op_known is the same answer out of line): a table, for the replay's per-record loops
static inline int vka_state_op_is(uint32_t op) {
    static const uint8_t t[OP_COUNT_] = {
        [OP_SET_TEX_POOL] = 1, [OP_SET_SAMP_POOL] = 1, [OP_BIND_PROGRAM] = 1, [OP_BIND_STATE] = 1, [OP_BIND_VATTR] = 1, [OP_BIND_VSTREAM] = 1, [OP_BIND_VBUF] = 1, [OP_BIND_VBUF1] = 1,
        [OP_BIND_UBO] = 1, [OP_BIND_UBO_SMALL] = 1, [OP_BIND_SSBO] = 1, [OP_BIND_TEX] = 1, [OP_BIND_TEX1] = 1, [OP_BIND_SAMP] = 1, [OP_BIND_IMG] = 1, [OP_STENCIL] = 1, [OP_POLY_OFFSET] = 1,
        [OP_VIEWPORTS] = 1, [OP_DEPTH_RANGE] = 1, [OP_DEPTH_CLAMP] = 1, [OP_DEPTH_BOUNDS] = 1, [OP_VP_SWIZZLE] = 1, [OP_BLEND_COLOR] = 1, [OP_ALPHA_REF] = 1, [OP_PUSH_CONST] = 1, [OP_TF_BIND] = 1,
        // (OP_TF_STATE is not one here, EglantinePS5 DM_VK_XFB: vka_state_op takes it, but in walk's order on the replay thread only: the captures and what they leave for a
        // later DrawTransformFeedback are the main draw instance's, so a list with one is never given to a DM_VK_PAR worker, and the look-ahead leaves it)
        [OP_PRIM_RESTART] = 1, [OP_RAST_DISCARD] = 1, [OP_PATCH_SIZE] = 1, [OP_TESS_LEVELS] = 1, [OP_SAMPLE_MASK] = 1, [OP_RASTER] = 1, [OP_EXCL_SCISSOR] = 1, [OP_VRS_IMAGE] = 1,
        [OP_VRS_PALETTE] = 1, [OP_BIND_DEFER] = 1, [OP_PUSH_DEFER] = 1,
    };
    return op < (uint32_t)OP_COUNT_ && t[op];
}
// EglantinePS5: takes the state records from p on (vka_state_op's, of size 8 or more) as vka_state_op would one by one, in one call; returns the first record it did not
// take (another op, or one of a size below 8, which the caller handles). The replay's walk hands it the runs of state records between its draws and calls
const uint8_t *vka_state_run(vka_dstate *d, const uint8_t *p);
// EglantinePS5 (DM_VK_STATE0_LAZY; vka_draw.c, the main instance's, on the replay thread): vka_state_run and vka_state_op for the state-only walk of a segment
// given to a DM_VK_PAR worker: a deferred single-handle texture bind is kept pending by its slot and left unread when the slot is bound again before the walk ends;
// vka_state_lazy_flush takes the ones left (the caller's, at the walk's end, before anything reads the state). vka_state_lazy_stats: records left unread, records
// read at a walk's end, so far
const uint8_t *vka_state_run_lazy(vka_dstate *d, const uint8_t *p);
int vka_state_op_lazy(vka_dstate *d, uint32_t op, const void *a);
void vka_state_lazy_flush(vka_dstate *d);
void vka_state_lazy_stats(uint64_t out[2]);
// The render pass the draws of a submission go into: opened at a draw, closed by anything that is not a draw or state (vka_rp_end), and by a new SET_RT
void vka_draw_sub_begin(VkCommandBuffer cb, unsigned slot);    // the slot's per-draw descriptor sets are free again (its last fence is done)
void vka_rp_end(void);
int vka_rp_split_ok(const p_set_rt *rt, int has_rt);
void vka_draw_cb_switch(VkCommandBuffer cb);
void vka_dyn_invalidate(void);                       // the draws' dynamic state is set again in full at the next draw (another pipeline was bound)
void vka_dlss_eval(VkCommandBuffer cb, const p_dlss *c);   // Lichii: OP_DLSS, an upscale in place of NVIDIA's network (vka_dlss.c)
int vka_pass_keep(void);                             // DM_VK_PASS_KEEP=0: a SET_RT ends the pass, as before
int vka_rp_open_for(const p_set_rt *rt, int has_rt);   // a pass is open over these targets
int vka_rp_game_barrier(uint32_t bits);                // a game barrier (OP_BARRIER): 1 = taken inside the open pass (DM_VK_BAR_KEEP), 0 = the caller ends the pass and records a full barrier
void vka_rp_bar_stats(char *b, size_t n, double frames);
void vka_rp_prep_clear(const p_set_rt *rt, int has_rt); // before a clear of these targets: a pass or pending clears of other targets end
// A clear of a bound target: everything the clear outside a pass needs (vka_clear_outside_cb, vka_exec.c), and the value for the attachment inside one
typedef struct { int ci; vka_img *im; VkFormat fmt; VkImageAspectFlags asp; uint32_t lv, l0, nl; VkRect2D rc; int whole; VkClearValue out, in; } vka_pclear;
void vka_clear_outside_cb(VkCommandBuffer cb, const vka_pclear *c);   // EglantinePS5 (DM_VK_PAR_PASS): the same into cb (a draw instance's own: a DM_VK_PAR worker's pending clears)
// A clear of bound target c->ci (< 0: depth / stencil) into the render pass over those targets: an open one takes it as vkCmdClearAttachments; with none open it waits for
// the next draw's pass (loadOp CLEAR), or is done outside when anything else comes first (vka_rp_end). 0 = not taken: the caller ends the pass and clears outside
int vka_rp_clear(const p_set_rt *rt, int has_rt, const vka_dstate *d, const vka_pclear *c);
void vka_draw(vka_dstate *d, const p_set_rt *rt, int has_rt, const p_scissor *sc, int has_sc, const p_draw *dw, const p_draw_idx *di);
void vka_dispatch(vka_dstate *d, const p_dispatch *dp);
// Whether the game is a second-generation one (NVN2: its compute reads the group counts at c0 + DMSH_C0_DISPATCH_NVN2): dm_sdk_ounce() unless set (the replayer sets it from the capture)
int vka_nvn2(void);
void vka_set_nvn2(int on);
void vka_draw_force(int on);   // draws on whatever the memory (the selftest, whose memory may be a mapped allocation)
// DM_VK_NANSCAN (vka_nanscan.c): NaN / infinite texels in each pass's float attachments, logged with the pass's shaders
int vka_nan_on(void);
// The command encoder thread (vka_enc.c, DM_VK_ENC): the replay thread's vkCmd* calls into its command buffer, made on a thread of their own
void vka_enc_install(void);                 // vka_dev.c: the vk table's vkCmd* entries go through the encoder
void vka_enc_start(VkCommandBuffer cb);     // after vkBeginCommandBuffer on the replay thread: its calls into cb are deferred (when DM_VK_ENC is on)
void vka_enc_stop(void);                    // before vkEndCommandBuffer / a submit / a pool use: every deferred call made, none deferred from now on
void vka_enc_sync(void);                    // every deferred call made (a direct call that must land in order follows)
int vka_enc_on(void);
int vka_enc_mine(VkCommandBuffer cb);   // EglantinePS5: cb is the encoder's now: a call into it that the encoder does not hook (vkCmdPushDescriptorSetWithTemplateKHR) would not land in order
int vka_enc_call(void (*fn)(const void *), const void *arg, size_t n);
void vka_destroy_count_install(void);
void *vka_enc_call_begin(void (*fn)(const void *), size_t n);   // EglantinePS5: a call record filled in place (NULL: encoder off); vka_enc_call_end hands it over
void vka_enc_call_end(void);
void vka_enc_real_desc(PFN_vkCmdPushDescriptorSetKHR *push, PFN_vkCmdBindDescriptorSets *bind);   // EglantinePS5 (DM_VK_PROF study): views / buffers / samplers destroyed, counted   // EglantinePS5: vkUpdateDescriptorSets on the encoder thread in order (1), or 0: the caller makes it   // fn on the encoder thread in order (1), or 0: encoder off

void vka_enc_switch(VkCommandBuffer cb);    // recording goes on in cb (queued reset / begin)
void vka_enc_stats(char *b, size_t n, double frames);   // the replay statistics' line (empty when unused)
int vka_nan_split(vka_img *const *ims, int n);
int vka_nan_probe(uint64_t fs);
void vka_nan_inputs(VkCommandBuffer cb, vka_img *const *ims, const int *binds, const int *tids, int n);
vka_img *vka_tex_id_img(int id, VkCommandBuffer cb);
void vka_tex_id_dump(int id);
void vka_tex_id_check(int id);                      // DM_VK_NANSCAN: has texture ID id's storage changed since its upload, and does the tracker know
// GPU writes into guest memory, as recorded (vka_tex.c gw_t): textures over them are uploaded with their bytes, or again once they are done
void vka_tex_gw_copy(uint64_t src, uint64_t dst, uint64_t n);
void vka_tex_gw_fill(uint64_t dst, uint64_t n, uint32_t value);
void vka_tex_gw_update(uint64_t dst, uint64_t n, const void *data);
// EglantinePS5 (DM_VK_GW_UBO): guest bytes a descriptor walk reads (vka_draw.c rd_cb), as the GPU will see them at this point of the recording: vka_tex_gw_data is non-zero
// while an inline update or fill is kept that the GPU may not have done; vka_tex_gw_patch puts those over [addr, addr + n) into out (read from memory after `done` was
// taken from vka_done) and returns 1 when it changed a byte
int vka_tex_gw_data(void);
int vka_tex_gw_patch(uint64_t addr, void *out, size_t n, uint64_t done);
void vka_tex_gw_opaque(uint64_t dst, uint64_t n);   // bytes the host does not know at recording (shader stores, texture → buffer copies)
int vka_tex_gw_pending(uint64_t lo, uint64_t hi);   // EglantinePS5 (DM_VK_SSBO_DL): a GPU write into [lo, hi) not done yet, or a raw global memory write log in flight: 1
uint64_t vka_tex_gw_gen(void);                      // EglantinePS5: changes with every GPU write kept or write log taken (a pending answer may have changed)
int vka_tex_gml_take(VkDescriptorBufferInfo *bi);  // a raw global memory write log for one draw or dispatch, read when its submission is done (0 = none free)
void vka_tex_gw_commit(uint64_t fence);
void vka_tex_watch_dispatch(uint64_t key);         // DM_VK_NANSCAN: compute shaders by submission, for the storage watch             // the writes recorded since the last commit belong to this submission
void vka_nan_draw(uint64_t vs, uint64_t fs);
void vka_nan_pass(VkCommandBuffer cb, vka_img *const *ims, const uint32_t *lvs, const uint32_t *l0s, int n);
void vka_nan_commit(uint64_t fence);
// EglantinePS5 (vka_passdump.c, DM_VK_PASS_DUMP): one frame's passes, draws, dispatches, clears and copies in order, with texels of what each wrote
void vka_pd_log(const char *f, ...) __attribute__((format(printf, 1, 2)));
extern int vka_pd_all;                  // (DM_VK_PASS_DUMP_ALL) and every draw of it is logged
extern int vka_pd_live;                 // this frame is being dumped: the number of the dump, 0 = none (the main draw instance only)
// EglantinePS5 (vka_tex.c, DM_VK_TEX_WATCH=<width>x<height>): every event of the textures of that size
int vka_tw_on(void); int vka_tw_is(const nvn_texdesc *d); uint64_t vka_tw_at(uint64_t lo, uint64_t n); void vka_tw_say(uint64_t serial, const char *fmt, ...) __attribute__((format(printf, 2, 3))); void vka_tw_dispatch(uint64_t key, const vka_res *r, int n, int x, int y, int z); void vka_tw_commit(VkCommandBuffer cb, uint64_t fence);
int vka_pd_on(void); void vka_pd_step(int draw); uint32_t vka_pd_next(void); void vka_pd_commit(uint64_t fence);
// (an indirect draw of the dumped frame: vka_pd_ind before it, vka_pd_ind_end after it with what vka_pd_ind gave; vka_pd_ind_reset before a pass, vka_pd_ind_copy after it: 1 = the caller records a barrier)
void vka_pd_ind_reset(VkCommandBuffer cb); int vka_pd_ind(VkCommandBuffer cb, const struct vka_dstate *d, uint32_t pass, uint32_t draw, uint64_t vs, uint64_t fs, uint64_t ind, uint64_t ibuf, int itype);
void vka_tex_id_state(int id, char *b, size_t n);   // (vka_tex.c) texture ID id's image: whose it is, where its content came from, its age and use
void vka_pd_target(const tex_t *t, const vka_img *im);   // (DM_VK_PASS_DUMP_RT: before a clear, copy or pass into t; im: its image where the caller has it)
int vka_pd_q(VkCommandBuffer cb, uint32_t pass, uint32_t draw, uint64_t vs, uint64_t fs);   // (DM_VK_PASS_DUMP_ALL: before a draw that is not indirect; vka_pd_ind_end after it)
void vka_pd_ind_end(VkCommandBuffer cb, int k); int vka_pd_ind_copy(VkCommandBuffer cb);
int vka_pd_sample(VkCommandBuffer cb, vka_img *im, uint32_t lv, uint32_t l0, const char *role);   // 1 = the caller records a barrier
void vka_pd_tex(const vka_res *r, int n, char *b, size_t bn);
// (DM_VK_PASS_DUMP_GEO: an indexed draw's index buffer, streams and vertex-stage buffers, before it; ..._copy after its pass: 1 = the caller records a barrier)
void vka_pd_geo(const struct vka_dstate *d, const VkVertexInputAttributeDescription2EXT *a, uint32_t na, const vka_res *r, int nr, uint32_t pass, uint32_t draw, uint64_t vs, uint64_t ibuf, int itype, int64_t count, int32_t base);
int vka_pd_geo_copy(VkCommandBuffer cb);
void vka_tex_id_bytes(int id);   // (vka_tex.c, DM_VK_PASS_DUMP_BYTES)
// EglantinePS5 (DM_VK_FRAME_REC, vka_passdump.c): what the replay does, frame by frame, for the picture that is wrong for one frame
enum { FR_DRAW, FR_DISP, FR_SKIP, FR_UNBOUND, FR_NEW, FR_SHARE, FR_REFUSED, FR_LOST, FR_REMAKE, FR_NOMAKE, FR_FREE, FR_LETGO, FR_COND, FR_SUB, FR_KINDS };
extern int vka_fr_live, vka_fr_tr, vka_fr_q; extern uint64_t vka_fr_fs; int vka_fr_traced(uint64_t key); void vka_fr_wr(const char *what, uint64_t addr, uint64_t n); void vka_fr(int kind, uint64_t key, uint32_t a); void vka_fr_sum(int kind);
#define VKA_FR(kind, key, a) ((void)(__builtin_expect(vka_fr_live, 0) && (vka_fr((kind), (key), (a)), vka_fr_sum(kind), 0)))
#define VKA_FR_SHAPE(im) ((uint64_t)((im)->d.format & 0xffff) << 48 | (uint64_t)((im)->w & 0xffff) << 32 | (uint64_t)((im)->h & 0xffff) << 16 | ((im)->layers & 0xffff))
void vka_fr_init(void); void vka_fr_present(const tex_t *t); void vka_fr_sample(VkCommandBuffer cb); void vka_fr_commit(uint64_t fence);
int vka_fr_img(VkCommandBuffer cb, vka_img *im, uint32_t lv, uint32_t ly, uint64_t key); int vka_fr_buf(VkCommandBuffer cb, uint64_t addr, uint64_t size, uint64_t key); void vka_fr_val(const void *v, uint32_t n, uint64_t key, uint32_t binding, uint32_t part); void vka_fr_twin(const void *v, uint32_t n, uint64_t key);   // (2: a step's output; 1 = the caller records a barrier)
void vka_tex_id_sub(int id, uint32_t *lv, uint32_t *l0);   // (vka_tex.c) the first level and layer of texture ID id's view
void vka_draw_stats(uint64_t *draws, uint64_t *skipped, uint64_t *dispatches, uint64_t *pipelines);

// ---------- Present (vka_present.c) ----------
int vka_origin_ll(void);
int vka_queue_origin_ll(void);   // the submitting queue's raster origin (nvnQueueBuilder flags): the winding flips with it
int vka_depth_zero(void);        // nvnDeviceSetDepthMode NEAR_IS_ZERO (else GL's near = -w)
void vka_present_init(void);
// The overlay's counts (vka_fps.c): each image the present thread handed to the swapchain (shown), the game's own or a generated one; frame generation's state
void vka_fps_note(int shown, int generated);
void vka_fps_fg(int state, int mult);
// Frame generation (vka_framegen.c; LSFG in lsfg/, GPL-3.0-or-later): for the game frame about to be presented (its window texture, crop, period and timeline value), the images
// to present before it (gen, at most VKA_FG_MAX, the present takes its own references), how long each image of this frame should stay (hold, seconds; 0 = the game's period)
// and the output period for the window's frame rate (0 = frame generation off). Present thread only
enum { VKA_FG_MAX = 3 };
int vka_fg_frame(uint64_t serial, const int *crop, double period, uint64_t fence, vka_img **gen, double *hold, double *out_period);
uint64_t vka_refresh_ns(void);   // vka_present.c: the panel's refresh period in ns from display timing, 0 when not known (present thread)

// EglantinePS5 (DM_VK_LOCKPROF=1, measurement): the vk_android files' mutex and rwlock waits, timed per call site (a lock not free at once); vka_lockprof_line logs the top
// sites as ms a frame. Off: one load and the plain call
extern int vka_lockprof_on;
int vka_mlock_t(pthread_mutex_t *m, const char *file, int line);
int vka_rdlock_t(pthread_rwlock_t *l, const char *file, int line);
int vka_wrlock_t(pthread_rwlock_t *l, const char *file, int line);
void vka_lockprof_line(uint64_t frame);   // (the game frame now: the line covers the frames since the last call)
// EglantinePS5 (the hitch line's "other" by part, vka_perf.c): on the replay thread a lock not free at once is a timed part (VKA_A_LOCK) with its call site
int vka_mlock_rp(pthread_mutex_t *m, const char *file, int line);
int vka_rdlock_rp(pthread_rwlock_t *l, const char *file, int line);
int vka_wrlock_rp(pthread_rwlock_t *l, const char *file, int line);
#ifndef VKA_LOCKPROF_IMPL
#define pthread_mutex_lock(m) (vka_lockprof_on ? vka_mlock_t((m), __FILE__, __LINE__) : vka_hitch_rp ? vka_mlock_rp((m), __FILE__, __LINE__) : (pthread_mutex_lock)(m))
#define pthread_rwlock_rdlock(l) (vka_lockprof_on ? vka_rdlock_t((l), __FILE__, __LINE__) : vka_hitch_rp ? vka_rdlock_rp((l), __FILE__, __LINE__) : (pthread_rwlock_rdlock)(l))
#define pthread_rwlock_wrlock(l) (vka_lockprof_on ? vka_wrlock_t((l), __FILE__, __LINE__) : vka_hitch_rp ? vka_wrlock_rp((l), __FILE__, __LINE__) : (pthread_rwlock_wrlock)(l))
#endif
