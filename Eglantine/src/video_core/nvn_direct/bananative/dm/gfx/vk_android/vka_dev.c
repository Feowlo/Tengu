// From Banana Native (github.com/hugorosario/BananaNative, Android port of github.com/seedds/nxnative by seedds), MIT: see LICENSE in src/video_core/nvn_direct/bananative.
// The Vulkan device of the replay: instance, the one queue, the timeline that fences submissions, the completion thread that runs their CPU-side effects, and scratch memory.
// Feature and extension choices follow the probe of android/spike (results/honor-pnm-n49.md): placed memory maps, buffer device addresses, update-after-bind arrays, display timing
#if defined(__ANDROID__)
#include "vka.h"
#include "../../../../nvn_direct.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

vka_fns vk;
static int g_state;   // 0 not tried, 1 up, -1 failed
static pthread_mutex_t g_init_mu = PTHREAD_MUTEX_INITIALIZER;
vka_dev V = {.qmu = PTHREAD_MUTEX_INITIALIZER};
// Lichii: the device handed over (nvn_direct_adopt_device), and the lock every submission to its queues holds (Lichii's Scheduler::submit_mutex: Lichii submits to the
// last of these queues too); V.qmu without one
static nvn_direct_device g_adopt; static int g_adopted;
static uint64_t g_uwait_ns;   // waits for upload batches; cumulative
// EglantinePS5 (measurement, DM_VK_QLOCK_TRACK, read once, default 1; 0 = off): who holds the queue lock and since when, and how long the replay's threads waited for it.
// The lock is Lichii's Scheduler::submit_mutex, which the host renderer's own submissions, presents and sparse binds take too: a wait with no replay thread named as the
// holder is a wait for the host renderer. Read by the block lines (vka_block_line): bench-m304 had upload batches wait 921-932 ms for this lock (228-229 s)
#if defined(__PROSPERO__) || defined(__linux__)
int pthread_getname_np(pthread_t thread, char *name, size_t len);
#define VKA_THR_NAMES 1
#else
#define VKA_THR_NAMES 0
#endif
static const char *thr_name(void) {   // (the calling thread's name, looked up once a thread)
    static __thread char nb[64]; static __thread int got;
    if (!got) {
        got = 1; nb[0] = 0;
#if VKA_THR_NAMES
        if (pthread_getname_np(pthread_self(), nb, sizeof nb)) nb[0] = 0;
        nb[sizeof nb - 1] = 0;
#endif
        if (!nb[0]) snprintf(nb, sizeof nb, "an unnamed thread");
    }
    return nb;
}
static int ql_track(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_QLOCK_TRACK", 1) != 0; return v; }
static _Atomic uint64_t g_ql_t, g_ql_wait_t; static _Atomic(const char *) g_ql_who; static _Atomic int g_ql_waiters;   // (the holder's time and name; the oldest wait's start)
static char g_ql_name[24];   // (the holder's name, copied in by the holder: g_ql_who points here while a replay thread holds the lock; a reader may see it half-written)
void vka_qlock(void) {
    const int tr = ql_track();
    if (tr) { const uint64_t t0 = now_ns(); if (atomic_fetch_add_explicit(&g_ql_waiters, 1, memory_order_relaxed) == 0) atomic_store_explicit(&g_ql_wait_t, t0, memory_order_relaxed); }
    if (g_adopt.queue_lock) g_adopt.queue_lock(g_adopt.queue_context); else pthread_mutex_lock(&V.qmu);
    if (!tr) return;
    const uint64_t t1 = now_ns();
    if (atomic_fetch_sub_explicit(&g_ql_waiters, 1, memory_order_relaxed) == 1) atomic_store_explicit(&g_ql_wait_t, 0, memory_order_relaxed);
    else atomic_store_explicit(&g_ql_wait_t, t1, memory_order_relaxed);   // (another still waits: from now, at the latest)
    memcpy(g_ql_name, thr_name(), sizeof g_ql_name); g_ql_name[sizeof g_ql_name - 1] = 0;
    atomic_store_explicit(&g_ql_who, g_ql_name, memory_order_relaxed); atomic_store_explicit(&g_ql_t, t1, memory_order_release);
}
void vka_qunlock(void) {
    if (ql_track()) { atomic_store_explicit(&g_ql_t, 0, memory_order_relaxed); atomic_store_explicit(&g_ql_who, NULL, memory_order_relaxed); }
    if (g_adopt.queue_unlock) g_adopt.queue_unlock(g_adopt.queue_context); else pthread_mutex_unlock(&V.qmu);
}
int vka_async_pipelines(void) { return g_adopt.async_pipelines; }
_Atomic uint64_t vka_drawn_tab[VKA_DRAWN_N], vka_kept_n, vka_kept_ns;   // (EglantinePS5, DM_VK_KEEP_DRAWN: vka.h)
int vka_prewarm_all_pipelines(void) { return g_adopt.prewarm_all_pipelines; }
int vka_host_tick_done(uint64_t tick) { return !g_adopt.tick_done || g_adopt.tick_done(g_adopt.tick_context, tick); }
uint32_t vka_scale_up = 1, vka_scale_shift;
int nvn_direct_adopt_device(const nvn_direct_device *d) {
    // (the array of extension names is the caller's, for the call: the replay keeps its own copy; the names live as long as the device)
    const char **ext = malloc((d->extension_count ? d->extension_count : 1) * sizeof *ext); if (!ext) return 0;
    if (d->extension_count) memcpy(ext, d->extensions, d->extension_count * sizeof *ext);
    pthread_mutex_lock(&g_init_mu);
    if (g_adopted || g_state) { pthread_mutex_unlock(&g_init_mu); free(ext); return 0; }
    g_adopt = *d; g_adopt.extensions = ext; g_adopted = 1;
    pthread_mutex_unlock(&g_init_mu);
    VLOG("asynchronous pipelines (draws skipped until their pipeline is made): %s (asynchronous shader building setting)", g_adopt.async_pipelines ? "on" : "off");
    if (g_adopt.scale_up && (g_adopt.scale_up != 1 || g_adopt.scale_shift)) {   // (Lichii's recompiler reads the scale)
        vka_scale_up = g_adopt.scale_up; vka_scale_shift = g_adopt.scale_shift;
        VLOG("render scale %u/%u", g_adopt.scale_up, 1u << g_adopt.scale_shift);
    }
    char h[256]; uint64_t u = 0, b = 0;
    if (g_adopt.memory_usage) { V.pd = d->physical; vka_heap_line(h, sizeof h); u = g_adopt.memory_usage(g_adopt.memory_context); VLOG("VRAM before the replay starts: host use %.0f MiB; driver %s", u / 1048576.0, h); }
    int ok = vka_init();
    if (ok && g_adopt.memory_usage) { vka_heap_line(h, sizeof h); u = g_adopt.memory_usage(g_adopt.memory_context); (void)b; VLOG("VRAM after the replay started: host use %.0f MiB; driver %s", u / 1048576.0, h); }
    if (!ok) {
        for (int i = 0; i < NVN_DIRECT_MAX_QUEUES; i++) if (V.qtl[i]) vk.vkDestroySemaphore(V.dev, V.qtl[i], NULL);
        if (V.tl) vk.vkDestroySemaphore(V.dev, V.tl, NULL);
#if !defined(_WIN32)
        if (V.udmabuf) close(V.udmabuf_fd);
#endif
        free(ext);
        g_adopt = (nvn_direct_device){0};
    }
    return ok;
}


uint32_t vka_mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid) {
    for (uint32_t i = 0; i < V.memp.memoryTypeCount; i++)
        if ((bits >> i & 1) && (V.memp.memoryTypes[i].propertyFlags & want) == want && !(V.memp.memoryTypes[i].propertyFlags & avoid)) return i;
    return UINT32_MAX;
}

int vka_dev_ext(const char *name) { for (uint32_t i = 0; i < g_adopt.extension_count; i++) if (!strcmp(g_adopt.extensions[i], name)) return 1; return 0; }   // (Lichii: the host enabled it)
static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) { for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1; return 0; }

static void *completion_main(void *arg);
static pthread_t g_complete_th; static int g_complete_up; static _Atomic int g_complete_stop, g_complete_left;   // Lichii: vka_complete_stop
static int init_once(void) {
    // Lichii: the replay runs on Lichii's Vulkan device (nvn_direct_adopt_device): its instance, physical device, device and the graphics family's queues; it makes none of
    // its own. Without a device handed over there is no replay device and submissions run their CPU-side effects only (the null backend)
    if (!g_adopted) return 0;
    vk.vkGetInstanceProcAddr = g_adopt.get_instance_proc_addr;
#define G(f) vk.f = (PFN_##f)vk.vkGetInstanceProcAddr(NULL, #f);
    VKA_GLOBAL_FNS(G)
#undef G
    V.inst = g_adopt.instance; VkResult r;
#define I(f) vk.f = (PFN_##f)vk.vkGetInstanceProcAddr(V.inst, #f);
    VKA_INSTANCE_FNS(I)
#undef I
    V.pd = g_adopt.physical;
    vk.vkGetPhysicalDeviceProperties(V.pd, &V.props); vk.vkGetPhysicalDeviceMemoryProperties(V.pd, &V.memp);
    if (V.props.apiVersion < VK_API_VERSION_1_3) { VRED("device %s is Vulkan %u.%u: the replay needs 1.3", V.props.deviceName, VK_API_VERSION_MAJOR(V.props.apiVersion), VK_API_VERSION_MINOR(V.props.apiVersion)); return 0; }
    uint32_t nq = 0; vk.vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq ? nq : 1, sizeof *qp); vk.vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, qp);
    V.qf = g_adopt.queue_family;   // Lichii: its graphics family
    { VkPhysicalDeviceFeatures pf; vk.vkGetPhysicalDeviceFeatures(V.pd, &pf); const VkPhysicalDeviceSparseProperties *sp = &V.props.sparseProperties;   // sparse residency: for sparse NVN
      VLOG("sparse: binding %d, residency buffer %d image2D %d image3D %d aliased %d, standard 2D block shape %d, non-resident strict %d, address space %llu MiB, sparse binding on queue family %u: %s; "
           "buffer / image granularity %llu",   // pools' textures (docs/reference/nvn-objects.md "Sparse texture arrays made at their full size")
           pf.sparseBinding, pf.sparseResidencyBuffer, pf.sparseResidencyImage2D, pf.sparseResidencyImage3D, pf.sparseResidencyAliased, sp->residencyStandard2DBlockShape, sp->residencyNonResidentStrict,
           (unsigned long long)(V.props.limits.sparseAddressSpaceSize >> 20), V.qf, V.qf < nq && (qp[V.qf].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) ? "yes" : "no",
           (unsigned long long)V.props.limits.bufferImageGranularity);
      // Sparse residency images (vka_sparse.c) need it all: binding on the replay's queue, 2D residency, the standard block shape (NVN's 64 KB tiles) and strict non-resident reads
      // (an unbound tile reads 0, as an unmapped NVN page). The features are enabled with every other supported one (vkGetPhysicalDeviceFeatures2 below)
      V.sparse_res = pf.sparseBinding && pf.sparseResidencyImage2D && sp->residencyStandard2DBlockShape && sp->residencyNonResidentStrict && V.qf < nq && (qp[V.qf].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT);
      vks_set_aliased(pf.sparseResidencyAliased);   // (EglantinePS5: tiles of one physical memory share a slot, vka_sparse.c; Lichii's device enables every supported feature)
#if defined(__PROSPERO__)
      // PS5 (EglantinePS5): the console's driver binds sparse images but does not promise that an unbound tile reads 0. DM_VK_SPARSE_LOOSE=1 takes sparse residency images
      // anyway (an unbound tile then reads whatever the driver gives): a dense image of a racing game's arrays filled the pool the game's memory shares
      { const char *e = getenv("DM_VK_SPARSE_LOOSE");
        // (EglantinePS5: on by default now; DM_VK_SPARSE_LOOSE=0 turns it off)
        if (!V.sparse_res && !(e && *e == '0') && pf.sparseBinding && pf.sparseResidencyImage2D && sp->residencyStandard2DBlockShape && V.qf < nq && (qp[V.qf].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT)) {
            V.sparse_res = 1; VLOG("sparse residency images: on without strict non-resident reads (DM_VK_SPARSE_LOOSE=1)"); } }
#endif
    }
    uint32_t fam_queues = g_adopt.queue_count;   // Lichii: the queues it made and handed over
    free(qp);
    if (V.qf == UINT32_MAX) { VRED("no graphics + compute queue family"); return 0; }

    // Lichii: the extensions Lichii's device enabled (it enables what the replay needs in direct mode: vulkan_device.cpp), not every one the device supports
    uint32_t nde = g_adopt.extension_count;
    VkExtensionProperties *de = calloc(nde ? nde : 1, sizeof *de); for (uint32_t i = 0; i < nde; i++) snprintf(de[i].extensionName, sizeof de[i].extensionName, "%s", g_adopt.extensions[i]);
    const char *dext[16]; uint32_t ndext = 0;
    { char q[700]; size_t qn = 0; q[0] = 0;   // the vendor's own extensions (tile properties, render pass transforms ...): what a tiler-specific path could use
      for (uint32_t i = 0; i < nde && qn < sizeof q; i++) if (strstr(de[i].extensionName, "_QCOM_")) qn += (size_t)snprintf(q + qn, sizeof q - qn, " %s", de[i].extensionName + 3);
      if (qn) VLOG("device extensions of the vendor:%s", q); }
    int swap = has_ext(de, nde, VK_KHR_SWAPCHAIN_EXTENSION_NAME), map2 = has_ext(de, nde, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME), placed = map2 && has_ext(de, nde, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME);
    V.display_timing = swap && has_ext(de, nde, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
    if (swap) dext[ndext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    if (map2) dext[ndext++] = VK_KHR_MAP_MEMORY_2_EXTENSION_NAME;
    if (placed) dext[ndext++] = VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME;
    if (V.display_timing) dext[ndext++] = VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME;
    // The draw path (vka_draw.c): each one optional, with a fallback when absent
    int x_push = has_ext(de, nde, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME), x_vin = has_ext(de, nde, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    const char *x_rob = has_ext(de, nde, VK_KHR_ROBUSTNESS_2_EXTENSION_NAME) ? VK_KHR_ROBUSTNESS_2_EXTENSION_NAME : has_ext(de, nde, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME) ? VK_EXT_ROBUSTNESS_2_EXTENSION_NAME : NULL;
    const char *x_i8 = has_ext(de, nde, VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME) ? VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME : has_ext(de, nde, VK_EXT_INDEX_TYPE_UINT8_EXTENSION_NAME) ? VK_EXT_INDEX_TYPE_UINT8_EXTENSION_NAME : NULL;
    const char *x_div = has_ext(de, nde, VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME) ? VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME : has_ext(de, nde, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME) ? VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME : NULL;
    if (x_push) dext[ndext++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    if (x_vin) dext[ndext++] = VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME;
    if (x_rob) dext[ndext++] = x_rob;
    if (x_i8) dext[ndext++] = x_i8;
    if (x_div) dext[ndext++] = x_div;
    int x_gpl = has_ext(de, nde, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) && has_ext(de, nde, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
    if (x_gpl) { dext[ndext++] = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME; dext[ndext++] = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME; }
    int mesh_ext = has_ext(de, nde, VK_EXT_MESH_SHADER_EXTENSION_NAME); const char *mesh_env = getenv("DM_VK_MESH");   // restart only: the device's extensions
#if defined(__PROSPERO__)
    // EglantinePS5: native mesh pipelines hung the console's GPU; the replay emulates task and mesh programs (vka_draw.c "Mesh emulation") unless DM_VK_MESH=1
    int x_mesh = mesh_ext && mesh_env && !strcmp(mesh_env, "1");
#else
    int x_mesh = mesh_ext && !(mesh_env && !strcmp(mesh_env, "0"));
#endif
    if (x_mesh) dext[ndext++] = VK_EXT_MESH_SHADER_EXTENSION_NAME;
    int x_ph = has_ext(de, nde, "VK_QCOM_queue_perf_hint");
    int x_host = has_ext(de, nde, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);   // Lichii: memory pools are imported guest memory (vka_mem.c import_seg)
    int x_dmabuf = has_ext(de, nde, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) && has_ext(de, nde, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);   // Lichii: or as udmabufs of it (vka_mem_import_choose)
    if (x_ph) dext[ndext++] = "VK_QCOM_queue_perf_hint";
    free(de);

    // Every feature the device has, but robustness and capture-replay (they cost and nothing needs them); the shader side takes what it needs from the same device
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT fmp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT};
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT fvin = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceRobustness2FeaturesKHR frob = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_KHR};
    VkPhysicalDeviceIndexTypeUint8Features fi8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES};
    VkPhysicalDeviceVertexAttributeDivisorFeatures fdiv = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT fgpl = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    VkPhysicalDeviceMeshShaderFeaturesEXT fmesh = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    void *chain = placed ? &fmp : NULL;
#define LINK(on, st) if (on) { (st).pNext = chain; chain = &(st); }
    struct { VkStructureType sType; void *pNext; VkBool32 queuePerfHint; } fph = {(VkStructureType)1000302001};   // VkPhysicalDeviceQueuePerfHintFeaturesQCOM (not in the NDK's headers yet)
    LINK(x_vin, fvin) LINK(x_rob, frob) LINK(x_i8, fi8) LINK(x_div, fdiv) LINK(x_ph, fph) LINK(x_gpl, fgpl) LINK(x_mesh, fmesh)
#undef LINK
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = chain};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11};
    vk.vkGetPhysicalDeviceFeatures2(V.pd, &f2);
    f2.features.robustBufferAccess = VK_FALSE; f13.robustImageAccess = VK_FALSE;
    f12.bufferDeviceAddressCaptureReplay = VK_FALSE; f12.bufferDeviceAddressMultiDevice = VK_FALSE;
    frob.robustBufferAccess2 = VK_FALSE; frob.robustImageAccess2 = VK_FALSE;   // only nullDescriptor: unbound slots read a null descriptor
    // Mesh shading: the task and mesh stages only (multiview, shading-rate and query support each need more of the device than the replay enables or uses)
    fmesh.multiviewMeshShader = VK_FALSE; fmesh.primitiveFragmentShadingRateMeshShader = VK_FALSE; fmesh.meshShaderQueries = VK_FALSE;
    if (x_mesh && !fmesh.meshShader) fmesh.taskShader = VK_FALSE;   // (task shading is of no use without mesh shading)
    V.push_desc = x_push; V.vin_dyn = x_vin && fvin.vertexInputDynamicState; V.null_desc = x_rob && frob.nullDescriptor; V.idx8 = x_i8 && fi8.indexTypeUint8;
    V.divisor = x_div && fdiv.vertexAttributeInstanceRateDivisor; V.logic_op = f2.features.logicOp; V.dual_src = f2.features.dualSrcBlend; V.geom = f2.features.geometryShader;
    V.tess = f2.features.tessellationShader; V.depth_clamp = f2.features.depthClamp; V.fill_lines = f2.features.fillModeNonSolid; V.depth_bias_clamp = f2.features.depthBiasClamp; V.depth_bounds = f2.features.depthBounds;
    V.multi_vp = f2.features.multiViewport; V.a2c = 1; V.mesh = x_mesh && fmesh.meshShader; V.task = V.mesh && fmesh.taskShader;
    if (!f12.timelineSemaphore || !f13.dynamicRendering) { VRED("the device lacks timeline semaphores (%d) or dynamic rendering (%d)", f12.timelineSemaphore, f13.dynamicRendering); return 0; }
    V.bda = f12.bufferDeviceAddress; V.uab = f12.descriptorBindingSampledImageUpdateAfterBind && f12.descriptorBindingPartiallyBound && f12.runtimeDescriptorArray;
    V.placed = placed && fmp.memoryMapPlaced; V.placed_range = placed && fmp.memoryMapRangePlaced; V.unmap_reserve = placed && fmp.memoryUnmapReserve;
    float prio = 1.f;
    // One Vulkan queue per NVN queue. Lichii: every queue of the family Lichii made, up to NVN_DIRECT_MAX_QUEUES (an adventure game keeps six NVN queues)
    V.nq = (int)(fam_queues < NVN_DIRECT_MAX_QUEUES ? fam_queues : NVN_DIRECT_MAX_QUEUES); if (V.nq < 1) V.nq = 1;
    float prios[4] = {1.f, 1.f, 1.f, 1.f}; (void)prio;
    (void)prios; (void)dext; (void)ndext;
    V.dev = g_adopt.device;   // Lichii's device (see above)
#define D(f) vk.f = (PFN_##f)vk.vkGetDeviceProcAddr(V.dev, #f);
    VKA_DEVICE_FNS(D)
#undef D
    if (!vk.vkMapMemory2KHR) vk.vkMapMemory2KHR = (PFN_vkMapMemory2KHR)vk.vkGetDeviceProcAddr(V.dev, "vkMapMemory2");   // core in 1.4
    if (!vk.vkUnmapMemory2KHR) vk.vkUnmapMemory2KHR = (PFN_vkUnmapMemory2KHR)vk.vkGetDeviceProcAddr(V.dev, "vkUnmapMemory2");
    if (!vk.vkMapMemory2KHR || !vk.vkUnmapMemory2KHR) V.placed = V.placed_range = 0;
    { void vka_census_install(void); vka_census_install(); }   // Lichii: the objects made and destroyed are counted (nvn_shutdown.c)
    {   // Lichii: the state of hle_nvn.c's "Command-buffer state" section that needs an extension, where Lichii's device enabled it (vulkan_device.cpp)
        VkPhysicalDeviceProvokingVertexFeaturesEXT fpv = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT};
        VkPhysicalDeviceExclusiveScissorFeaturesNV fex = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXCLUSIVE_SCISSOR_FEATURES_NV, .pNext = &fpv};
        VkPhysicalDeviceFragmentShadingRateFeaturesKHR ffsr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR, .pNext = &fex};
        VkPhysicalDeviceFeatures2 qf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &ffsr};
        vk.vkGetPhysicalDeviceFeatures2(V.pd, &qf);
        VkPhysicalDeviceConservativeRasterizationPropertiesEXT pcr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONSERVATIVE_RASTERIZATION_PROPERTIES_EXT};
        VkPhysicalDeviceFragmentShadingRatePropertiesKHR pfsr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR, .pNext = &pcr};
        VkPhysicalDeviceProperties2 qp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &pfsr};
        vk.vkGetPhysicalDeviceProperties2(V.pd, &qp);
        V.cons = vka_dev_ext(VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME); V.cons_max = pcr.maxExtraPrimitiveOverestimationSize;
        V.provoking_last = vka_dev_ext(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME) && fpv.provokingVertexLast;
        V.vp_swizzle = vka_dev_ext(VK_NV_VIEWPORT_SWIZZLE_EXTENSION_NAME);
        if (vka_dev_ext(VK_NV_SCISSOR_EXCLUSIVE_EXTENSION_NAME) && fex.exclusiveScissor) V.set_excl_scissor = (PFN_vkCmdSetExclusiveScissorNV)vk.vkGetDeviceProcAddr(V.dev, "vkCmdSetExclusiveScissorNV");
        V.excl_scissor = V.set_excl_scissor != NULL;
        // VRS: an attachment of NVN's 16x16-pixel tiles, written as R8_UINT storage by the pass that makes it (vka_draw.c vrs_fill)
        VkFormatProperties r8; vk.vkGetPhysicalDeviceFormatProperties(V.pd, VK_FORMAT_R8_UINT, &r8);
        const VkFormatFeatureFlags r8_need = VK_FORMAT_FEATURE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
        const VkExtent2D t0 = pfsr.minFragmentShadingRateAttachmentTexelSize, t1 = pfsr.maxFragmentShadingRateAttachmentTexelSize;
        V.vrs = vka_dev_ext(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME) && ffsr.attachmentFragmentShadingRate && (r8.optimalTilingFeatures & r8_need) == r8_need
                && t0.width <= 16 && t1.width >= 16 && t0.height <= 16 && t1.height >= 16;
        {   // EglantinePS5 (DM_VK_XFB): the build's RADV (Mesa 26.2) has it: hardware stream-out from a vertex or tessellation evaluation shader (no NGG for those), geometry
            // shaders run as compute for it (NGG on this GPU cannot). Its author ran 6,685 of Vulkan's conformance cases for it on a console: 5,818 pass, 2 fail, the others not
            // supported (PS5_Vulkan docs/RADV_GS_COMPUTE.md); a vertex shader's captures passed before that too
            VkPhysicalDeviceTransformFeedbackFeaturesEXT fx = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT}; VkPhysicalDeviceFeatures2 q2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &fx};
            VkPhysicalDeviceTransformFeedbackPropertiesEXT px = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT}; VkPhysicalDeviceProperties2 r2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &px};
            const int ext = vka_dev_ext(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME);
            if (ext) { vk.vkGetPhysicalDeviceFeatures2(V.pd, &q2); vk.vkGetPhysicalDeviceProperties2(V.pd, &r2); }
            if (ext && fx.transformFeedback) {
                V.xfb_bind = (PFN_vkCmdBindTransformFeedbackBuffersEXT)vk.vkGetDeviceProcAddr(V.dev, "vkCmdBindTransformFeedbackBuffersEXT");
                V.xfb_begin = (PFN_vkCmdBeginTransformFeedbackEXT)vk.vkGetDeviceProcAddr(V.dev, "vkCmdBeginTransformFeedbackEXT");
                V.xfb_end = (PFN_vkCmdEndTransformFeedbackEXT)vk.vkGetDeviceProcAddr(V.dev, "vkCmdEndTransformFeedbackEXT");
                if (px.transformFeedbackDraw) V.xfb_draw = (PFN_vkCmdDrawIndirectByteCountEXT)vk.vkGetDeviceProcAddr(V.dev, "vkCmdDrawIndirectByteCountEXT");
            }
            V.xfb = V.xfb_bind && V.xfb_begin && V.xfb_end && px.maxTransformFeedbackBuffers >= 4;
            VLOG("transform feedback: %s (VK_EXT_transform_feedback %s; %u buffers, stride up to %u, draws of a capture's length %s; DM_VK_XFB=0: captures skipped)", V.xfb ? "yes" : "NO: captures are skipped", ext ? "enabled" : "not enabled",
                 px.maxTransformFeedbackBuffers, px.maxTransformFeedbackBufferDataStride, V.xfb_draw ? "yes" : "no");
        }
        if (g_adopt.debug_labels) {
            V.label_begin = (PFN_vkCmdBeginDebugUtilsLabelEXT)vk.vkGetDeviceProcAddr(V.dev, "vkCmdBeginDebugUtilsLabelEXT");
            V.label_end = (PFN_vkCmdEndDebugUtilsLabelEXT)vk.vkGetDeviceProcAddr(V.dev, "vkCmdEndDebugUtilsLabelEXT");
            V.label_insert = (PFN_vkCmdInsertDebugUtilsLabelEXT)vk.vkGetDeviceProcAddr(V.dev, "vkCmdInsertDebugUtilsLabelEXT");
            if (!V.label_begin || !V.label_end || !V.label_insert) V.label_begin = NULL;
        }
        VLOG("command-buffer state: conservative rasterization %s (dilation up to %.2f), last provoking vertex %s, viewport swizzles %s, exclusive scissors %s, shading rate attachment %s "
             "(texels %ux%u-%ux%u), debug labels %s", V.cons ? "yes" : "no", V.cons_max, V.provoking_last ? "yes" : "no", V.vp_swizzle ? "yes" : "no", V.excl_scissor ? "yes" : "no",
             V.vrs ? "yes" : "no", t0.width, t0.height, t1.width, t1.height, V.label_begin ? "yes" : "no");
    }
    // Lichii: the queues it handed over; the last one is Lichii's own graphics queue, the host's here (V.q). With fewer than three everything goes to that one
    for (int i = 0; i < V.nq; i++) V.qs[i] = g_adopt.queues[fam_queues - (uint32_t)V.nq + (uint32_t)i];
    V.q = g_adopt.queues[fam_queues - 1];
    // With several, the last queue is the host's (upload batches, sparse binds, the present: V.q) and the NVN queues share the others: an upload a part waits for must not
    // sit behind another NVN queue's part that waits for an event (a racing game's first window frame deadlocked so with the uploads on the first NVN queue)
    V.multi = V.nq > 2;
    if (V.multi) V.q = V.qs[V.nq - 1]; else { V.nq = 1; V.qs[0] = V.q; }
    if (x_ph && fph.queuePerfHint) V.perf_hint = (void *)vk.vkGetDeviceProcAddr(V.dev, "vkQueueSetPerfHintQCOM");
    VLOG("GPU clock floor (VK_QCOM_queue_perf_hint): %s", V.perf_hint ? "available (DM_VK_GPU_FLOOR)" : x_ph ? "extension without the feature" : "not on this device");

    VkPhysicalDeviceMapMemoryPlacedPropertiesEXT pmp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT};
    VkPhysicalDeviceVulkan13Properties p13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES, .pNext = placed ? &pmp : NULL};
    VkPhysicalDeviceVulkan11Properties p11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES, .pNext = &p13};
    VkPhysicalDevicePushDescriptorPropertiesKHR ppd = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR, .pNext = &p11};
    VkPhysicalDeviceMaintenance3Properties pm3 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES, .pNext = V.push_desc ? (void *)&ppd : (void *)&p11};
    VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT pgpl = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT, .pNext = &pm3};
    VkPhysicalDeviceDriverProperties pdr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, .pNext = x_gpl ? (void *)&pgpl : (void *)&pm3};
    VkPhysicalDeviceMeshShaderPropertiesEXT pmesh = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT, .pNext = &pdr};
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT pemh = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT, .pNext = x_mesh ? (void *)&pmesh : (void *)&pdr};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = x_host ? (void *)&pemh : x_mesh ? (void *)&pmesh : (void *)&pdr};
    vk.vkGetPhysicalDeviceProperties2(V.pd, &p2);
    VLOG("driver: %s (%s), driver ID %d, conformance %u.%u.%u.%u, driver version %#x; %s", pdr.driverName, pdr.driverInfo, pdr.driverID, pdr.conformanceVersion.major,
         pdr.conformanceVersion.minor, pdr.conformanceVersion.subminor, pdr.conformanceVersion.patch, V.props.driverVersion, vka_driver_tag() ? "custom (DM_VK_DRIVER)" : "the system's");
    V.driver_id = (int)pdr.driverID;
    V.tb_ualign = (uint32_t)p13.uniformTexelBufferOffsetAlignmentBytes; V.tb_salign = (uint32_t)p13.storageTexelBufferOffsetAlignmentBytes;   // (Lichii)
    V.tb_usingle = p13.uniformTexelBufferOffsetSingleTexelAlignment; V.tb_ssingle = p13.storageTexelBufferOffsetSingleTexelAlignment;
    if (!V.tb_ualign || !V.tb_salign) V.tb_ualign = V.tb_salign = (uint32_t)V.props.limits.minTexelBufferOffsetAlignment, V.tb_usingle = V.tb_ssingle = 0;
    { const char *e = getenv("DM_VK_GPL"); int want = !(e && !strcmp(e, "0"));   // restart only: the libraries are made with the device's pipelines
      V.gpl = want && x_gpl && fgpl.graphicsPipelineLibrary && pgpl.graphicsPipelineLibraryFastLinking;
      VLOG("graphics pipeline libraries: %s", V.gpl ? "on (a pipeline the cache lacks is linked from stage libraries, the optimized one is made in the background; DM_VK_GPL=0 off)"
           : !x_gpl ? "not on this device" : !fgpl.graphicsPipelineLibrary ? "extension without the feature" : !pgpl.graphicsPipelineLibraryFastLinking ? "no fast linking" : "off (DM_VK_GPL=0)"); }
    V.placed_align = pmp.minPlacedMemoryMapAlignment ? pmp.minPlacedMemoryMapAlignment : 4096; V.max_alloc = pm3.maxMemoryAllocationSize;
    // Lichii: without placed maps (a desktop driver) the pools are guest memory imported as host allocations, at the import alignment
    V.host_import = !V.placed && x_host && vk.vkGetMemoryHostPointerPropertiesEXT && pemh.minImportedHostPointerAlignment;
    if (V.host_import) V.placed_align = pemh.minImportedHostPointerAlignment > 4096 ? pemh.minImportedHostPointerAlignment : 4096;
    if (V.host_import) vka_mem_import_choose(x_dmabuf);
    // Lichii: with no way to show the GPU the guest's pools nothing renders: the replay does not start, and the game runs on GPU emulation instead (Core::NvnHook::DirectFailed)
    if (!V.placed && !V.host_import) { VRED("no VK_EXT_map_memory_placed or VK_EXT_external_memory_host: the GPU sees no memory pool, so the replay does not start"); return 0; }
    V.max_push = V.push_desc ? ppd.maxPushDescriptors : 0;
    if (V.mesh && !vk.vkCmdDrawMeshTasksEXT) V.mesh = V.task = 0;
    V.draw_indirect_count = f12.drawIndirectCount && vk.vkCmdDrawIndirectCount && vk.vkCmdDrawIndexedIndirectCount;
    V.multi_draw_indirect = f2.features.multiDrawIndirect;
    if (V.mesh) { V.mesh_inv = pmesh.maxMeshWorkGroupInvocations; V.task_inv = pmesh.maxTaskWorkGroupInvocations; V.mesh_out_v = pmesh.maxMeshOutputVertices;
                  V.mesh_out_p = pmesh.maxMeshOutputPrimitives; V.task_payload = pmesh.maxTaskPayloadSize;
                  memcpy(V.task_groups, pmesh.maxTaskWorkGroupCount, sizeof V.task_groups); memcpy(V.mesh_groups, pmesh.maxMeshWorkGroupCount, sizeof V.mesh_groups); }
    VLOG("mesh shading (NVN2 task and mesh programs): %s", V.task ? "on" : V.mesh ? "mesh shaders only (no taskShader)" : !mesh_ext ? "not on this device" : !x_mesh ? "off (DM_VK_MESH=0)" : "extension without the mesh stage");
    if (V.mesh) VLOG("mesh shading limits: workgroups mesh %u / task %u invocations, mesh output %u vertices / %u primitives / %u components / %u bytes, task payload %u bytes, mesh shared %u bytes",
                     V.mesh_inv, V.task_inv, V.mesh_out_v, V.mesh_out_p, pmesh.maxMeshOutputComponents, pmesh.maxMeshOutputMemorySize, V.task_payload, pmesh.maxMeshSharedMemorySize);
    VLOG("subgroups: size %u, stages %#x (geometry %s, fragment %s, vertex %s), operations %#x, quad operations in all stages %s, required size stages %#x", p11.subgroupSize, p11.subgroupSupportedStages,
         p11.subgroupSupportedStages & VK_SHADER_STAGE_GEOMETRY_BIT ? "yes" : "NO", p11.subgroupSupportedStages & VK_SHADER_STAGE_FRAGMENT_BIT ? "yes" : "NO", p11.subgroupSupportedStages & VK_SHADER_STAGE_VERTEX_BIT ? "yes" : "NO",
         p11.subgroupSupportedOperations, p11.subgroupQuadOperationsInAllStages ? "yes" : "no", p13.requiredSubgroupSizeStages);
    V.subgroup_stages = p11.subgroupSupportedStages;
    V.cache_ctl = g_adopt.pipeline_creation_cache_control;   // Lichii: enabled on its device, not only supported (f13 above is what the device supports)
    V.subgroup_req_stages = f13.subgroupSizeControl ? p13.requiredSubgroupSizeStages : 0;
    V.subgroup_size = p11.subgroupSize; V.subgroup_min = p13.minSubgroupSize ? p13.minSubgroupSize : p11.subgroupSize; V.subgroup_max = p13.maxSubgroupSize ? p13.maxSubgroupSize : p11.subgroupSize;
    if (!vk.vkCmdPushDescriptorSetKHR) vk.vkCmdPushDescriptorSetKHR = (PFN_vkCmdPushDescriptorSetKHR)vk.vkGetDeviceProcAddr(V.dev, "vkCmdPushDescriptorSet");   // core in 1.4
    if (!vk.vkCmdPushDescriptorSetKHR) V.push_desc = 0, V.max_push = 0;
    if (!vk.vkCmdPushDescriptorSetWithTemplateKHR) vk.vkCmdPushDescriptorSetWithTemplateKHR = (PFN_vkCmdPushDescriptorSetWithTemplateKHR)vk.vkGetDeviceProcAddr(V.dev, "vkCmdPushDescriptorSetWithTemplate");   // core in 1.4
    if (!V.push_desc) vk.vkCmdPushDescriptorSetWithTemplateKHR = NULL;   // EglantinePS5: (the draws' push templates, vka_pso.c dtmpl_get)
    if (!vk.vkCmdSetVertexInputEXT) V.vin_dyn = 0;
    vka_enc_install();
    vka_destroy_count_install();   // EglantinePS5: views / buffers / samplers destroyed, counted (the fragment set cache's study)
    vka_memtrack_install();        // EglantinePS5 (DM_VK_MEM_TRACK): device memory by type and use (vka_gprof.c)
    const VkPhysicalDeviceLimits *lim = &V.props.limits;
    V.ub_align = lim->minUniformBufferOffsetAlignment ? lim->minUniformBufferOffsetAlignment : 256; V.sb_align = lim->minStorageBufferOffsetAlignment ? lim->minStorageBufferOffsetAlignment : 256;
    V.ub_range = lim->maxUniformBufferRange; V.sb_range = lim->maxStorageBufferRange; V.max_vin_bindings = lim->maxVertexInputBindings;

    VkMemoryPropertyFlags HV = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    V.guest_type = vka_mem_type(~0u, HV | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);
    if (V.guest_type == UINT32_MAX) V.guest_type = vka_mem_type(~0u, HV | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);
    if (V.guest_type == UINT32_MAX) V.guest_type = vka_mem_type(~0u, HV, 0);
    V.upload_type = V.guest_type;
    V.local_type = vka_mem_type(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);

    VkSemaphoreTypeCreateInfo st = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    if ((r = vk.vkCreateSemaphore(V.dev, &sci, NULL, &V.tl))) { VRED("timeline semaphore %d", r); return 0; }
    for (int i = 0; V.multi && i < V.nq; i++) if ((r = vk.vkCreateSemaphore(V.dev, &sci, NULL, &V.qtl[i]))) { VRED("queue timeline %d: %d: one queue", i, r); V.multi = 0; V.nq = 1; V.q = V.qs[0]; }
    {   // EglantinePS5 (DM_NOW_TSC, default 1 since pgo-use132: 0.92 -> 0.41 ms an upload in 2P): now_ns from the TSC (nvn_direct_host.c)
        void now_ns_tsc_setup(int on, uint64_t *call_ns, uint64_t *tsc_hz);
        uint64_t call = 0, hz = 0; now_ns_tsc_setup(VKA_ENV("DM_NOW_TSC", 1) != 0, &call, &hz);
        VLOG("clock: clock_gettime takes %llu ns a call; now_ns %s", (unsigned long long)call, hz ? "reads the TSC (DM_NOW_TSC=1)" : "calls clock_gettime (DM_NOW_TSC=0)");
        if (hz) VLOG("clock: TSC %.3f MHz, re-anchored to CLOCK_MONOTONIC once a second", hz / 1e6);
    }
    VLOG("queues: %d of the family's (%s)", V.nq, V.multi ? "NVN queues on all but the last, the host's work on the last; waits between them on the GPU" : "one FIFO for every NVN queue");
    if (pthread_create(&g_complete_th, NULL, completion_main, NULL)) { VRED("cannot start the completion thread"); return 0; }
    g_complete_up = 1;
    VLOG("device %s, Vulkan %u.%u.%u, driver %#x; placed maps %s (range %s, alignment %llu), host memory import %s, buffer device address %s, update-after-bind %s, display timing %s; guest memory type %u (%#x), max allocation %llu MiB, at most %u allocations",
         V.props.deviceName, VK_API_VERSION_MAJOR(V.props.apiVersion), VK_API_VERSION_MINOR(V.props.apiVersion), VK_API_VERSION_PATCH(V.props.apiVersion), V.props.driverVersion,
         V.placed ? "yes" : "no", V.placed_range ? "yes" : "no", (unsigned long long)V.placed_align, V.host_import ? "yes" : "no", V.bda ? "yes" : "no", V.uab ? "yes" : "no", V.display_timing ? "yes" : "no",
         V.guest_type, V.guest_type < 32 ? V.memp.memoryTypes[V.guest_type].propertyFlags : 0, (unsigned long long)(V.max_alloc >> 20), V.props.limits.maxMemoryAllocationCount);   // (images take one allocation each: a racing game ran out of them)
    VLOG("draw path: push descriptors %s (%u), vertex input dynamic state %s, null descriptors %s, 8-bit indices %s, instance divisors %s, logic op %s, dual source %s, geometry %s, tessellation %s; "
         "uniform alignment %llu (range %llu), storage alignment %llu, subgroups %u (%u-%u)",
         V.push_desc ? "yes" : "no", V.max_push, V.vin_dyn ? "yes" : "no", V.null_desc ? "yes" : "no", V.idx8 ? "yes" : "no", V.divisor ? "yes" : "no", V.logic_op ? "yes" : "no",
         V.dual_src ? "yes" : "no", V.geom ? "yes" : "no", V.tess ? "yes" : "no", (unsigned long long)V.ub_align, (unsigned long long)V.ub_range, (unsigned long long)V.sb_align, V.subgroup_size, V.subgroup_min, V.subgroup_max);
    if (!swap) VRED("no VK_KHR_swapchain: nothing is presented");
    vka_pso_start();   // Lichii: the pipeline cache, the prewarm and the compute pipelines made ahead from the start, not from the first pipeline
    return 1;
}
int vka_init(void) {
    if (__atomic_load_n(&g_state, __ATOMIC_ACQUIRE)) return g_state > 0;
    pthread_mutex_lock(&g_init_mu);
    if (!g_state) __atomic_store_n(&g_state, init_once() ? 1 : -1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_init_mu);
    return g_state > 0;
}
int vka_ok(void) { return __atomic_load_n(&g_state, __ATOMIC_ACQUIRE) > 0; }

// Fence n's queue and value on its timeline (multi): the completion thread waits for that, then signals V.tl = n. q < 0: no GPU work signals it (the host takes it as reached)
enum { FQ_RING = 4096 };
static struct { uint64_t fence, qv; int q; } g_fq[FQ_RING];
static uint64_t sub_ex(int q, VkCommandBuffer cb, uint64_t signal, uint32_t nwait, const VkSemaphore *wait, const uint64_t *wait_vals, const VkPipelineStageFlags *stages,
                       uint32_t nsig, const VkSemaphore *sig_sems, const uint64_t *sig_vals, VkSemaphore bin_signal, VkResult *res);
VkResult vka_submit(VkCommandBuffer cb, uint64_t signal, uint32_t nwait, const VkSemaphore *wait, const uint64_t *wait_vals, const VkPipelineStageFlags *stages, VkSemaphore bin_signal) {
    VkResult r; sub_ex(-1, cb, signal, nwait, wait, wait_vals, stages, 0, NULL, NULL, bin_signal, &r); return r;
}
VkResult vka_submit_q(int q, VkCommandBuffer cb, uint64_t signal, uint32_t nwait, const VkSemaphore *wait, const uint64_t *wait_vals, const VkPipelineStageFlags *stages,
                      uint32_t nsig, const VkSemaphore *sig_sems, const uint64_t *sig_vals) {
    VkResult r; sub_ex(q, cb, signal, nwait, wait, wait_vals, stages, nsig, sig_sems, sig_vals, VK_NULL_HANDLE, &r); return r;
}
// (EglantinePS5, DM_VK_SUBMIT_BATCH: sub_ex_n takes ncb command buffers, which the queue runs in their order as one submission; sub_ex: one, or none)
static uint64_t sub_ex_n(int q, uint32_t ncb, const VkCommandBuffer *cbs, uint64_t signal, uint32_t nwait, const VkSemaphore *wait, const uint64_t *wait_vals, const VkPipelineStageFlags *stages,
                         uint32_t nsig, const VkSemaphore *sig_sems, const uint64_t *sig_vals, VkSemaphore bin_signal, VkResult *res);
static uint64_t sub_ex(int q, VkCommandBuffer cb, uint64_t signal, uint32_t nwait, const VkSemaphore *wait, const uint64_t *wait_vals, const VkPipelineStageFlags *stages,
                       uint32_t nsig, const VkSemaphore *sig_sems, const uint64_t *sig_vals, VkSemaphore bin_signal, VkResult *res) {
    return sub_ex_n(q, cb ? 1 : 0, &cb, signal, nwait, wait, wait_vals, stages, nsig, sig_sems, sig_vals, bin_signal, res);
}
// EglantinePS5 (DM_VK_SUBMIT_BATCH, vka_exec.c): ncb parts of a submission that follow one another, with no waits and no signal but the fence, in one vkQueueSubmit
VkResult vka_submit_qn(int q, uint32_t ncb, const VkCommandBuffer *cbs, uint64_t signal) {
    VkResult r; sub_ex_n(q, ncb, cbs, signal, 0, NULL, NULL, NULL, 0, NULL, NULL, VK_NULL_HANDLE, &r); return r;
}
// (EglantinePS5) DM_VK_SUBMIT_SLOW_MS (default 5; 0: no lines): a vkQueueSubmit that took longer, logged (the first 32). It runs under the queue lock every
// submission takes: the warm 2P race intro has upload batches waiting 15-23 ms for that lock once a run, and its second texture burst 7-11 ms in their
// submissions (bench-taw0-2p 66.9 s / 75.2 s); sparse bind batches are timed apart (vka_sparse.c, DM_VK_SPARSE_SLOW_MS)
static void vka_submit_slow(const char *what, uint64_t ns, int q, uint32_t ncb, uint32_t nwait) {
    const int slow = VKA_ENV("DM_VK_SUBMIT_SLOW_MS", 5);
    if (slow <= 0 || ns <= (uint64_t)slow * 1000000ull) return;
    static _Atomic int nlog;
    if (atomic_fetch_add(&nlog, 1) < 32) VLOG("slow queue submission: %s took %.1f ms in vkQueueSubmit (queue %d, %u command buffers, %u waits)", what, ns / 1e6, q, ncb, nwait);
}
static uint64_t sub_ex_n(int q, uint32_t ncb, const VkCommandBuffer *cbs, uint64_t signal, uint32_t nwait, const VkSemaphore *wait, const uint64_t *wait_vals, const VkPipelineStageFlags *stages,
                         uint32_t nsig, const VkSemaphore *sig_sems, const uint64_t *sig_vals, VkSemaphore bin_signal, VkResult *res) {
    int host = q < 0 || !V.multi; if (q < 0 || q >= V.nq - 1 || !V.multi) q = 0;   // (host: the host queue V.q; with signal, its fences are recorded under queue 0's slot... none signal: the replay's go through queues 0..nq-2)
    VkSemaphore sig[24]; uint64_t sv[24]; uint32_t ns = 0;
    vka_qlock();
    uint64_t qv = 0;
    if (signal && !V.multi) { sig[ns] = V.tl; sv[ns++] = signal; }
    else if (signal) { qv = ++V.qseq[q]; sig[ns] = V.qtl[q]; sv[ns++] = qv; }
    if (bin_signal) { sig[ns] = bin_signal; sv[ns++] = 0; }
    for (uint32_t i = 0; i < nsig && ns < 24; i++) { sig[ns] = sig_sems[i]; sv[ns++] = sig_vals[i]; }
    // The waits, one for the upload batches on queue 0 (a submission on another queue), and one more for the sparse binds queued before it (vks_queue_locked)
    VkSemaphore ws[20]; uint64_t wv[20]; VkPipelineStageFlags wst[20];
    if (nwait > 18) { VRED_ONCE("vka_submit: %u waits, at most 18 taken: the rest are dropped", nwait); nwait = 18; }
    for (uint32_t i = 0; i < nwait; i++) { ws[i] = wait[i]; wv[i] = wait_vals[i]; wst[i] = stages[i]; }
    if (!host && vka_up_timeline() && vka_up_last()) { ws[nwait] = vka_up_timeline(); wv[nwait] = vka_up_last(); wst[nwait++] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; }
    vks_queue_locked(&nwait, ws, wv, wst);
    VkTimelineSemaphoreSubmitInfo ti = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = nwait, .pWaitSemaphoreValues = wv, .signalSemaphoreValueCount = ns, .pSignalSemaphoreValues = sv};
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &ti, .waitSemaphoreCount = nwait, .pWaitSemaphores = ws, .pWaitDstStageMask = wst,
                       .commandBufferCount = ncb, .pCommandBuffers = cbs, .signalSemaphoreCount = ns, .pSignalSemaphores = sig};
    const uint64_t s0 = now_ns();
    VkResult r = vka_hung() ? VK_ERROR_DEVICE_LOST : vk.vkQueueSubmit(host ? V.q : V.qs[q], 1, &si, VK_NULL_HANDLE);
    vka_submit_slow("a replay submission", now_ns() - s0, host ? -1 : q, ncb, nwait);
    if (signal) { if (r && V.multi) V.qseq[q]--; g_fq[signal % FQ_RING].fence = signal; g_fq[signal % FQ_RING].q = r ? -1 : q; g_fq[signal % FQ_RING].qv = qv; }   // (Lichii: one queue too, for vka_fence_signal)
    if (!r && signal > V.tl_queued) __atomic_store_n(&V.tl_queued, signal, __ATOMIC_RELEASE);
    vka_qunlock();
    *res = r;
    return qv;
}
// The queue idle, bounded by the hang time: every timeline the replay's queue work signals, up to the last value handed to a queue: submissions (the present's copies wait
// for no more), upload batches and sparse binds. Lichii: no vkQueueWaitIdle, which nothing bounds and which held the queue lock
int vka_queue_idle(void) {
    if (vka_hung()) return 0;
    vka_qlock();
    const uint64_t f = vka_fence_queued(), u = vka_up_last(); const VkSemaphore ut = vka_up_timeline(); uint64_t sp = 0; const VkSemaphore st = vks_timeline(&sp);
    vka_qunlock();
    VkSemaphore s[3]; uint64_t v[3]; uint32_t n = 0;
    if (f) { s[n] = V.tl; v[n++] = f; }
    if (u && ut) { s[n] = ut; v[n++] = u; }
    if (sp && st) { s[n] = st; v[n++] = sp; }
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = n, .pSemaphores = s, .pValues = v};
    VkResult r = n ? vk.vkWaitSemaphores(V.dev, &wi, vka_hang_ns()) : VK_SUCCESS;
    if (r) { VRED("queue idle: fence %llu, upload batch %llu and sparse bind value %llu not all reached in %.1f s (%d): not waited for", (unsigned long long)f, (unsigned long long)u,
                  (unsigned long long)sp, vka_hang_ns() / 1e9, r); return 0; }
    return 1;
}
uint64_t vka_fence_queued(void) { return __atomic_load_n(&V.tl_queued, __ATOMIC_ACQUIRE); }
// Lichii: the timeline semaphore and value the GPU signals at fence, set when its submission was handed to a queue: V.multi its queue's timeline, else V.tl at
// the fence. 0: no queue submission signals it (it ran on the CPU, or vkQueueSubmit failed and the host signals it), or it is more than FQ_RING fences ago
int vka_fence_signal(uint64_t fence, VkSemaphore *sem, uint64_t *val) {
    if (!fence) return 0;
    vka_qlock();
    const int ok = g_fq[fence % FQ_RING].fence == fence && g_fq[fence % FQ_RING].q >= 0;
    if (ok) { *sem = V.multi ? V.qtl[g_fq[fence % FQ_RING].q] : V.tl; *val = V.multi ? g_fq[fence % FQ_RING].qv : fence; }
    vka_qunlock();
    return ok;
}
int vka_fence_queue(uint64_t fence, int *q, VkSemaphore *sem, uint64_t *val) {   // (the slot holds the fence until FQ_RING later ones: an older one is not known)
    if (!V.multi || !fence) return 0;
    vka_qlock();
    const int ok = g_fq[fence % FQ_RING].fence == fence && g_fq[fence % FQ_RING].q >= 0;
    if (ok) { *q = g_fq[fence % FQ_RING].q; *sem = V.qtl[*q]; *val = g_fq[fence % FQ_RING].qv; }
    vka_qunlock();
    return ok;
}

// ---------- Fences ----------
// Fence n is reserved by the submission that signals timeline value n. The completion thread waits for the timeline, then runs that submission's CPU-side effects in order
// and only then publishes n as done: a SyncWait that returns has seen the events and counters of everything before it, as nvn_mtl.m's post_complete does
enum { POST_RING = 1024 };
typedef struct { uint64_t fence; void *ops; int n; void (*run)(void *, int); } post_rec;
static post_rec g_post[POST_RING];
typedef struct after_rec { struct after_rec *next; uint64_t fence; void (*fn)(void *); void *arg; const char *name; } after_rec;   // (EglantinePS5: name, fn's, vka_after)
static after_rec *g_after;
static int g_device_idle;
static uint64_t g_fence, g_submitted, g_done;
static uint64_t g_fdone[FQ_RING];   // with several queues: fences done, by slot (a fence past g_done may be done before the fences before it)
static pthread_mutex_t g_fmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_fcv = PTHREAD_COND_INITIALIZER, g_scv = PTHREAD_COND_INITIALIZER;
// EglantinePS5 (measurement): when each fence was handed to the queue (its submit made: vka_fence_post; a CPU fence: vka_fence_cpu) and when it was published as done
// (g_done past it), now_ns, under g_fmu: the game's blocked sync waits are split by them (vka_fence_times, nvn_dispatch.c). A fence never posted (DM_VK_SYNC_SPLIT: a
// part's fence that did not get its part) has no queue time
static struct { uint64_t fence, q, d; } g_ft[POST_RING];
static void ft_done(uint64_t from, uint64_t to, uint64_t t) {   // (under g_fmu) fences from..to published at t
    if (to >= POST_RING && from < to - POST_RING + 1) from = to - POST_RING + 1;
    for (uint64_t f = from; f && f <= to; f++) {
        if (g_ft[f % POST_RING].fence != f) { g_ft[f % POST_RING].fence = f; g_ft[f % POST_RING].q = 0; }
        if (!g_ft[f % POST_RING].d) g_ft[f % POST_RING].d = t;
    }
}
int vka_fence_times(uint64_t fence, uint64_t *queued_ns, uint64_t *done_ns) {   // 0: not known (more than POST_RING fences ago)
    pthread_mutex_lock(&g_fmu);
    const int ok = fence && g_ft[fence % POST_RING].fence == fence;
    *queued_ns = ok ? g_ft[fence % POST_RING].q : 0; *done_ns = ok ? g_ft[fence % POST_RING].d : 0;
    pthread_mutex_unlock(&g_fmu);
    return ok;
}

uint64_t vka_fence_last(void) { pthread_mutex_lock(&g_fmu); uint64_t f = g_fence; pthread_mutex_unlock(&g_fmu); return f; }
uint64_t vka_fence_next(void) { pthread_mutex_lock(&g_fmu); uint64_t f = ++g_fence; pthread_mutex_unlock(&g_fmu); return f; }
void vka_fence_post(uint64_t fence, void *ops, int n, void (*run)(void *, int)) {
    const uint64_t t = now_ns();
    pthread_mutex_lock(&g_fmu);
    while (g_post[fence % POST_RING].fence && g_post[fence % POST_RING].fence != fence) pthread_cond_wait(&g_fcv, &g_fmu);   // that slot's earlier fence has not completed yet
    g_post[fence % POST_RING] = (post_rec){fence, ops, n, run};
    if (g_ft[fence % POST_RING].fence != fence || !g_ft[fence % POST_RING].d) { g_ft[fence % POST_RING].fence = fence; g_ft[fence % POST_RING].q = t; g_ft[fence % POST_RING].d = 0; }
    if (fence > g_submitted) __atomic_store_n(&g_submitted, fence, __ATOMIC_RELEASE);   // (EglantinePS5: read without the lock by vka_fence_posted)
    pthread_cond_broadcast(&g_scv); pthread_mutex_unlock(&g_fmu);
}
void vka_fence_cpu(uint64_t fence, void *ops, int n, void (*run)(void *, int)) {
    if (run) run(ops, n); else free(ops);
    const uint64_t t = now_ns();
    pthread_mutex_lock(&g_fmu);
    if (fence > g_submitted) __atomic_store_n(&g_submitted, fence, __ATOMIC_RELEASE);   // (EglantinePS5: read without the lock by vka_fence_posted)
    g_ft[fence % POST_RING].fence = fence; g_ft[fence % POST_RING].q = t; g_ft[fence % POST_RING].d = t;
    if (V.multi && !vka_hung()) g_fdone[fence % FQ_RING] = fence;   // (g_done moves past it once the fences before it are done: completion_main)
    else if (fence > g_done) { ft_done(g_done + 1, fence - 1, t); __atomic_store_n(&g_done, fence, __ATOMIC_RELEASE); }
    pthread_cond_broadcast(&g_scv);
    pthread_cond_broadcast(&g_fcv); pthread_mutex_unlock(&g_fmu);
}
uint64_t vka_done(void) { return __atomic_load_n(&g_done, __ATOMIC_ACQUIRE); }
// EglantinePS5 (DM_VK_PIPELINE, vka_worker.c): the last fence handed over by the replay: its submission's last part is on the queue (vka_fence_post, after the
// submit) or it ran on the CPU (vka_fence_cpu). The replay hands them over in fence order (one FIFO), so every fence up to it has been recorded and submitted:
// nothing of them is read from the game's memory on the CPU any more; the GPU may still run them
uint64_t vka_fence_posted(void) { return __atomic_load_n(&g_submitted, __ATOMIC_ACQUIRE); }
// Waits until fence and every fence before it are done (in fence order: what frees memory or reuses a slot needs). vka_wait_fence: until fence itself is, which with several
// queues may be before an earlier fence of another queue (a sync the game fenced on one queue)
static int wait_fence(uint64_t fence, uint64_t timeout_ns, int own) {
    if (vka_done() >= fence || vka_stopping()) return 1;   // (Lichii: vka_stop)
    if (!timeout_ns) { if (!own) return 0; pthread_mutex_lock(&g_fmu); int d = g_fdone[fence % FQ_RING] == fence; pthread_mutex_unlock(&g_fmu); return d; }
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);
    uint64_t ns = (uint64_t)dl.tv_nsec + (timeout_ns > 3600000000000ull ? 3600000000000ull : timeout_ns);
    dl.tv_sec += (time_t)(ns / 1000000000ull); dl.tv_nsec = (long)(ns % 1000000000ull);
    pthread_mutex_lock(&g_fmu);
    while (g_done < fence && !(own && g_fdone[fence % FQ_RING] == fence) && !vka_stopping()) if (pthread_cond_timedwait(&g_fcv, &g_fmu, &dl)) break;
    int ok = g_done >= fence || (own && g_fdone[fence % FQ_RING] == fence) || vka_stopping(); pthread_mutex_unlock(&g_fmu);
    return ok;
}
int vka_wait_done(uint64_t fence, uint64_t timeout_ns) { return wait_fence(fence, timeout_ns, 0); }
int vka_wait_fence(uint64_t fence, uint64_t timeout_ns) { return wait_fence(fence, timeout_ns, 1); }
void vka_after_n(uint64_t fence, void (*fn)(void *), void *arg, const char *name) {
    pthread_mutex_lock(&g_fmu);
    if (g_device_idle || (g_done >= fence && !vka_hung())) { pthread_mutex_unlock(&g_fmu); fn(arg); return; }
    after_rec *a = malloc(sizeof *a); *a = (after_rec){g_after, fence, fn, arg, name}; g_after = a;
    pthread_mutex_unlock(&g_fmu);
}
// ---------- EglantinePS5: the completion thread's steps, and the deferred work off it (DM_VK_AFTER_THREAD) ----------
// A fence is published (g_done) by the completion thread, which then ran the deferred work of every fence published (vka_after: images destroyed and their memory given
// back, pool imports freed and their views unmapped, sparse images' tiles given back) before it looked at the GPU again: while that work ran, no later fence was published,
// so the replay thread's slot wait (vka_exec.c slot_take), the present's fence wait (nvn_present.c, "not reached in 1 s: dropped") and the game's sync waits stood still
// with the GPU idle. Those frees are driver calls that give memory back to the console's pool, which take the driver's memory locks and the kernel's map, and are slowest
// when memory is short (a racing game's menus and race start with the pool's largest free block at 2-64 MiB). DM_VK_AFTER_THREAD (read once, default 1; 0 = on the
// completion thread, as before): the deferred work goes, in the order it was found, to a thread of its own (vk-after); the completion thread goes straight back to the
// GPU's timeline. The work is the same and runs once its fence is done, as before (no caller waits for it to have run: vka_after's own callers never did); at the
// completion thread's stop (vka_complete_stop) it waits for vk-after to run what it holds and leave, so the teardown (vka_destroy) finds none of it left.
// Each step is noted (phase, since, what) for the block lines (vka_block_line); a deferred callback that takes DM_VK_AFTER_SLOW_MS (live, default 20; 0 = no lines) or more
// is logged, the first 48 a run ("deferred work: img_destroy took 412.3 ms on vk-after (fence 24890; 3 more waiting)")
enum { VKCP_IDLE, VKCP_GPU, VKCP_POST, VKCP_AFTER, VKCP_PUBLISH };
static const char *const g_cp_names[] = {"idle (nothing submitted to wait for)", "waiting for the GPU's timeline", "running a fence's CPU effects", "running deferred work", "publishing fences"};
static _Atomic uint32_t g_cp_ph; static _Atomic uint64_t g_cp_t, g_cp_fence; static _Atomic(const char *) g_cp_what;
static void cp_set(uint32_t ph, uint64_t fence, const char *what) {
    atomic_store_explicit(&g_cp_what, what, memory_order_relaxed); atomic_store_explicit(&g_cp_fence, fence, memory_order_relaxed);
    atomic_store_explicit(&g_cp_t, now_ns(), memory_order_relaxed); atomic_store_explicit(&g_cp_ph, ph, memory_order_release);
}
static int after_thread_on(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_AFTER_THREAD", 1) != 0; return v; }
static pthread_mutex_t g_af_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_af_cv = PTHREAD_COND_INITIALIZER;
static after_rec *g_af_head, **g_af_tail = &g_af_head;   // (under g_af_mu) the work handed over, in order
static int g_af_up, g_af_stop; static pthread_t g_af_th;   // g_af_up: 1 running, -1 could not start
static _Atomic uint32_t g_af_n;   // records waiting (not yet begun)
static _Atomic uint64_t g_af_t, g_af_fence; static _Atomic(const char *) g_af_what;   // the record running now (g_af_t 0: none)
static void after_run_one(after_rec *a, int on_af) {   // (the completion thread or vk-after) a deferred callback, timed
    const uint64_t t0 = now_ns();
    if (on_af) { atomic_store_explicit(&g_af_what, a->name, memory_order_relaxed); atomic_store_explicit(&g_af_fence, a->fence, memory_order_relaxed); atomic_store_explicit(&g_af_t, t0, memory_order_release); }
    else cp_set(VKCP_AFTER, a->fence, a->name);
    a->fn(a->arg);
    const uint64_t d = now_ns() - t0;
    if (on_af) atomic_store_explicit(&g_af_t, 0, memory_order_relaxed);
    const int ms = VKA_ENV("DM_VK_AFTER_SLOW_MS", 20);
    if (ms > 0 && d >= (uint64_t)ms * 1000000ull) {
        static _Atomic int nl;
        if (atomic_fetch_add(&nl, 1) < 48)
            VLOG("deferred work: %s took %.1f ms on %s (fence %llu; %u more waiting)%s", a->name ? a->name : "?", d / 1e6, on_af ? "vk-after" : "the completion thread, before it looked at the GPU again",
                 (unsigned long long)a->fence, atomic_load_explicit(&g_af_n, memory_order_relaxed), on_af ? "" : " (DM_VK_AFTER_THREAD=0)");
    }
    free(a);
}
static void *after_main(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk-after");
    pthread_mutex_lock(&g_af_mu);
    for (;;) {
        while (!g_af_head && !g_af_stop) pthread_cond_wait(&g_af_cv, &g_af_mu);
        if (!g_af_head) break;   // (stopping, and nothing left)
        after_rec *a = g_af_head; g_af_head = a->next; if (!g_af_head) g_af_tail = &g_af_head;
        atomic_fetch_sub_explicit(&g_af_n, 1, memory_order_relaxed);
        pthread_mutex_unlock(&g_af_mu);
        after_run_one(a, 1);
        pthread_mutex_lock(&g_af_mu);
    }
    pthread_mutex_unlock(&g_af_mu);
    return NULL;
}
// (the completion thread) the deferred work of the fences it published: to vk-after (in the order given), or run here when that thread is off or could not start
static void after_hand(after_rec *run) {
    if (!run) return;
    if (after_thread_on() && !g_af_up) {
        g_af_up = pthread_create(&g_af_th, NULL, after_main, NULL) ? -1 : 1;
        if (g_af_up < 0) VRED("deferred work: no vk-after thread: it runs on the completion thread (as with DM_VK_AFTER_THREAD=0)");
        else VLOG("deferred work (images and memory given back once the GPU is done with them) runs on a thread of its own, vk-after (DM_VK_AFTER_THREAD=1): the completion thread publishes fences meanwhile");
    }
    if (g_af_up > 0) {
        uint32_t n = 0; for (after_rec *a = run; a; a = a->next) n++;
        pthread_mutex_lock(&g_af_mu);
        *g_af_tail = run; while (*g_af_tail) g_af_tail = &(*g_af_tail)->next;
        atomic_fetch_add_explicit(&g_af_n, n, memory_order_relaxed);
        pthread_cond_signal(&g_af_cv); pthread_mutex_unlock(&g_af_mu);
        return;
    }
    while (run) { after_rec *a = run; run = a->next; after_run_one(a, 0); }
}
static void after_thread_stop(void) {   // (the completion thread, as it leaves) vk-after runs what it holds and leaves
    if (g_af_up <= 0) return;
    pthread_mutex_lock(&g_af_mu); g_af_stop = 1; pthread_cond_broadcast(&g_af_cv); pthread_mutex_unlock(&g_af_mu);
    pthread_join(g_af_th, NULL);
    g_af_up = 0; g_af_stop = 0;
}
// ---------- GPU hangs ----------
// A fence that makes no progress for DM_VK_HANG_S seconds (default 6) is a hang: the GPU, or the driver's queue, will not get there. Then nothing more is submitted (mtl_sub_begin
// records no command buffer, vka_submit refuses, the present drops its frames), every fence reads as done with its CPU-side effects run, pool memory the GPU may still read is
// kept instead of freed, and the host exits (dm_host_shutdown) unless DM_VK_HANG_EXIT=0. Before this, the completion thread logged the stall every 2 s and went on waiting, a pool
// given back was freed anyway after 2 s, and the present waited on the queue: on the Adreno 840 phone the system server restarted (a soft reboot) a few seconds later
static _Atomic int g_hung;
int vka_hung(void) { return atomic_load_explicit(&g_hung, memory_order_acquire); }
uint64_t vka_hang_ns(void) {
    double s = VKA_ENVF("DM_VK_HANG_S", 6.0); if (!(s > 0.5)) s = 6.0;
    return (uint64_t)(s * 1e9);
}
// Lichii: the emulator shuts down: as after a hang nothing more is submitted and every fence reads as done (the completion thread runs the effects of those
// submitted), without the hang's report or exit; waits for fences return at once, also those the replay worker has not submitted yet, so the game's threads leave their
// halted calls and the emulator's cores stop
static _Atomic int g_stopping;
int vka_stopping(void) { return atomic_load_explicit(&g_stopping, memory_order_acquire); }
void vka_stop(void) {
    if (atomic_exchange(&g_stopping, 1)) return;
    atomic_store(&g_hung, 1);
    pthread_mutex_lock(&g_fmu); pthread_cond_broadcast(&g_scv); pthread_cond_broadcast(&g_fcv); pthread_mutex_unlock(&g_fmu);
}
enum { NNOTE = 2048 };
typedef struct { uint64_t frame, gs, vs, fs, ind, ibuf; int64_t count; uint32_t seq, w, h, layers; int32_t prim, inst; uint8_t kind, indexed, discard; vka_note_read rd; uint32_t then[6]; } hang_note;
static hang_note g_note[NNOTE]; static _Atomic uint32_t g_note_n; static vka_note_read g_note_rd /* a reader a draw's note gave, for the notes that have none */; static _Atomic uint64_t g_note_gs_frame = ~0ull;
uint64_t vka_job_frame(void);
int vka_hang_note_near(void) { const uint64_t g = atomic_load_explicit(&g_note_gs_frame, memory_order_relaxed); return (g != ~0ull && vka_job_frame() - g <= 2) || VKA_ENV("DM_VK_HANG_NOTES", 0); }
void vka_hang_note(int kind, uint64_t gs, uint64_t vs, uint64_t fs, int prim, int64_t count, int inst, uint64_t ind, int indexed, uint64_t ibuf,
                   uint32_t w, uint32_t h, uint32_t layers, int discard, vka_note_read rd) {
    const uint64_t f = vka_job_frame(); const uint32_t seq = atomic_fetch_add_explicit(&g_note_n, 1, memory_order_relaxed);
    if (kind == 'G') atomic_store_explicit(&g_note_gs_frame, f, memory_order_relaxed);
    if (rd) g_note_rd = rd;
    g_note[seq % NNOTE] = (hang_note){f, gs, vs, fs, ind, ibuf, count, seq, w, h, layers, prim, inst, (uint8_t)kind, (uint8_t)indexed, (uint8_t)discard, rd};
}
void vka_hang_note_mem(int kind, uint64_t addr, uint64_t size, uint64_t aux, const void *bytes, size_t nbytes, vka_note_read rd) {
    const uint64_t f = vka_job_frame(); const uint32_t seq = atomic_fetch_add_explicit(&g_note_n, 1, memory_order_relaxed);
    if (!rd) rd = g_note_rd;
    hang_note e = {.frame = f, .ind = addr, .ibuf = aux, .count = (int64_t)size, .seq = seq, .kind = (uint8_t)kind, .rd = rd};
    if (bytes) memcpy(e.then, bytes, nbytes < sizeof e.then ? nbytes : sizeof e.then); else if (rd && !rd(addr, e.then, sizeof e.then)) e.then[0] = 0xdeadbeef;
    g_note[seq % NNOTE] = e;
}
void vka_hang_notes_report(void) {
    const uint32_t n = atomic_load(&g_note_n); if (!n) return;
    const uint32_t first = n > NNOTE ? n - NNOTE : 0; uint64_t fmax = 0;
    for (uint32_t i = first; i < n; i++) if (g_note[i % NNOTE].frame > fmax) fmax = g_note[i % NNOTE].frame;
    int lines = 0;
    for (uint32_t i = first; i < n && lines < 1600; i++) {
        const hang_note *e = &g_note[i % NNOTE]; if (e->seq != i || e->frame + 3 < fmax) continue;
        lines++;
        if (e->kind == 'D') { VRED("GPU hang: note %u frame %llu: the draw of vertex shader %016llx that writes memory: count %lld, instances %u, scissor%s %d %d %d %d", e->seq, (unsigned long long)e->frame, (unsigned long long)e->ibuf,
                                   (long long)e->count, e->then[0], e->then[1] ? "" : " (none set)", (int32_t)e->then[2], (int32_t)e->then[3], (int32_t)e->then[4], (int32_t)e->then[5]); continue; }
        if (e->kind == 'M') { VRED("GPU hang: note %u frame %llu: guest memory's table of device addresses made: %lld segments, generation %u%s", e->seq, (unsigned long long)e->frame, (long long)e->count, e->then[0],
                                   e->ibuf ? " (the segments changed while it was made)" : ""); continue; }
        if (e->kind != 'G' && e->kind != 'I') {
            uint32_t now[6] = {0}; const int okn = e->ind && e->rd && e->rd(e->ind, now, sizeof now);
            VRED("GPU hang: note %u frame %llu: %s at %#llx, %lld bytes%s%llx; %s: %08x %08x %08x %08x %08x %08x; there now%s: %08x %08x %08x %08x %08x %08x", e->seq, (unsigned long long)e->frame,
                 e->kind == 'S' ? "storage buffer bound for the geometry stage" : e->kind == 'A' ? "indirect arguments" : e->kind == 'U' ? "inline update" : e->kind == 'F' ? "fill" : e->kind == 'C' ? "buffer copy" :
                 e->kind == 'K' ? "buffer copy left out by the copy condition" : e->kind == 'T' ? "texture to buffer copy" : e->kind == 'E' ? "event or value write (at completion)" : e->kind == 'R' ? "counter report" :
                 e->kind == 'Q' ? "condition" : e->kind == 'N' ? "dispatch" : e->kind == 'P' ? "storage buffer of a recorded dispatch" : "storage buffer of a draw that writes memory",
                 (unsigned long long)e->ind, (long long)e->count, e->kind == 'C' || e->kind == 'K' ? " from " : e->kind == 'F' ? " of value " : " aux ", (unsigned long long)e->ibuf,
                 e->kind == 'U' ? "its bytes" : e->kind == 'Q' ? "its counters" : "there when recorded", e->then[0], e->then[1], e->then[2], e->then[3], e->then[4], e->then[5], okn ? "" : " (not readable)", now[0], now[1], now[2], now[3], now[4], now[5]);
            continue;
        }
        if (e->kind == 'G') { VRED("GPU hang: note %u frame %llu: draw with memory-writing geometry shader %016llx (vertex %016llx, fragment %016llx): primitive type %d, count %lld, instances %d, %s, indirect %#llx, targets %ux%u layers %u, rasterizer discard %d",
                                   e->seq, (unsigned long long)e->frame, (unsigned long long)e->gs, (unsigned long long)e->vs, (unsigned long long)e->fs, e->prim, (long long)e->count, e->inst, e->indexed ? "indexed" : "arrays",
                                   (unsigned long long)e->ind, e->w, e->h, e->layers, e->discard); continue; }
        uint32_t a[5] = {0}; const int ok = e->rd && e->rd(e->ind, a, e->indexed ? 20 : 16);
        if (e->indexed) VRED("GPU hang: note %u frame %llu: indexed indirect draw (vertex %016llx, geometry %016llx), primitive type %d, indices at %#llx, arguments at %#llx read now: %s count %u instances %u first index %u base vertex %d base instance %u",
                             e->seq, (unsigned long long)e->frame, (unsigned long long)e->vs, (unsigned long long)e->gs, e->prim, (unsigned long long)e->ibuf, (unsigned long long)e->ind, ok ? "" : "(not readable)", a[0], a[1], a[2], (int32_t)a[3], a[4]);
        else VRED("GPU hang: note %u frame %llu: indirect draw (vertex %016llx, geometry %016llx), primitive type %d, arguments at %#llx read now: %s count %u instances %u first %u base instance %u",
                  e->seq, (unsigned long long)e->frame, (unsigned long long)e->vs, (unsigned long long)e->gs, e->prim, (unsigned long long)e->ind, ok ? "" : "(not readable)", a[0], a[1], a[2], a[3]);
    }
}
static void *hang_exit_main(void *arg) { (void)arg; pthread_setname_np(pthread_self(), "vk-hang"); dm_host_shutdown("GPU hang"); return NULL; }
void vka_exec_hang_report(uint64_t fence);   // vka_exec.c: what the stuck submission held
static void hang_declare(uint64_t want, uint64_t at, double s, const char *what) {
    if (atomic_exchange(&g_hung, 1)) return;
    VRED("GPU hang: %s; fence %llu not reached in %.1f s (the timeline at %llu, %llu handed to the queue, %llu reserved): nothing more is submitted, every fence reads as done",
         what, (unsigned long long)want, s, (unsigned long long)at, (unsigned long long)vka_fence_queued(), (unsigned long long)vka_fence_last());
    vka_exec_hang_report(at + 1);
    vka_hang_notes_report();
    { void nvn_gs_watch_report(void); nvn_gs_watch_report(); }   // (hle_nvn.c: the game's side of the same draws)
    if (!VKA_ENV("DM_VK_HANG_EXIT", 1)) { VRED("GPU hang: DM_VK_HANG_EXIT=0, the game runs on without the GPU"); return; }
    VRED("GPU hang: the host exits (DM_VK_HANG_EXIT=0 runs on without the GPU)");
    pthread_t th; if (!pthread_create(&th, NULL, hang_exit_main, NULL)) pthread_detach(th);
}
// Lichii: the host cannot go on with the replay (what): as a GPU hang
void vka_hang(const char *what) { hang_declare(vka_fence_last(), vka_done(), vka_hang_ns() / 1e9, what); }

// The CPU-side effects of fence f (its slot cleared after: vka_fence_post may wait for it), outside g_fmu
static void post_run_one(uint64_t f) {
    post_rec *p = &g_post[f % POST_RING];
    if (p->fence != f) return;
    if (p->run) p->run(p->ops, p->n); else free(p->ops);
    pthread_mutex_lock(&g_fmu); p->fence = 0; pthread_cond_broadcast(&g_fcv); pthread_mutex_unlock(&g_fmu);
}
// With the NVN queues as Vulkan queues each fence completes when its own queue's timeline reaches it, and g_done follows the fences done in a row. In fence
// order, a submission that waits for an event a later submission of another queue signals held back every fence after it: a racing game waited for one of its queues'
// syncs (an acquire, a queue's FenceSync) before submitting the signal another queue's earlier submission waited for, and the GPU hang detection ended the run.
// Returns the fences that completed in this pass (*pending: the first one not done yet, 0 = none)
static int multi_pass(uint64_t done, uint64_t sub, uint64_t *pending) {
    static struct { int q; uint64_t qv; } fq[POST_RING];   // (at most POST_RING fences are pending: vka_fence_post)
    uint64_t qc[NVN_DIRECT_MAX_QUEUES] = {0}; int n = 0; *pending = 0;
    if (sub - done > POST_RING) sub = done + POST_RING;
    for (int i = 0; i < V.nq; i++) vk.vkGetSemaphoreCounterValue(V.dev, V.qtl[i], &qc[i]);
    vka_qlock();
    for (uint64_t f = done + 1; f <= sub; f++) { unsigned k = (unsigned)(f - done - 1); fq[k].q = g_fq[f % FQ_RING].fence == f ? g_fq[f % FQ_RING].q : -2; fq[k].qv = g_fq[f % FQ_RING].qv; }
    vka_qunlock();
    for (uint64_t f = done + 1; f <= sub; f++) {
        pthread_mutex_lock(&g_fmu); int d = g_fdone[f % FQ_RING] == f; pthread_mutex_unlock(&g_fmu);
        if (d) continue;
        int q = fq[f - done - 1].q; uint64_t qv = fq[f - done - 1].qv;
        if (q == -2 || (q >= 0 && qc[q] < qv)) { if (!*pending) *pending = f; continue; }   // (-2: handed to the queue but not recorded yet; -1: not on the GPU)
        post_run_one(f);
        pthread_mutex_lock(&g_fmu); g_fdone[f % FQ_RING] = f; pthread_cond_broadcast(&g_fcv); pthread_mutex_unlock(&g_fmu);
        n++;
    }
    return n;
}
static void multi_wait(void) {   // until any NVN queue's timeline moves (or 0.5 s)
    VkSemaphore sems[NVN_DIRECT_MAX_QUEUES]; uint64_t vals[NVN_DIRECT_MAX_QUEUES]; uint32_t n = 0;
    for (int i = 0; i < V.nq - 1; i++) { uint64_t c = 0; vk.vkGetSemaphoreCounterValue(V.dev, V.qtl[i], &c); if (V.qseq[i] > c) { sems[n] = V.qtl[i]; vals[n++] = c + 1; } }
    if (!n) { struct timespec ts = {0, 200000}; nanosleep(&ts, NULL); return; }   // (a fence handed to the queue but not recorded yet)
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .flags = VK_SEMAPHORE_WAIT_ANY_BIT, .semaphoreCount = n, .pSemaphores = sems, .pValues = vals};
    VkResult r = vk.vkWaitSemaphores(V.dev, &wi, 500000000ull);
    if (r && r != VK_TIMEOUT) { char w[64]; snprintf(w, sizeof w, "vkWaitSemaphores %d (the device is lost)", r); hang_declare(vka_done() + 1, vka_done(), 0, w); }
}
static void *completion_main(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk-complete"); void vka_perf_thread(int nice); vka_perf_thread(-8);   // vka_perf.c
    uint64_t stall_t0 = 0, stall_at = 0; int stall_logged = 0;
    for (;;) {
        cp_set(VKCP_IDLE, 0, NULL);
        pthread_mutex_lock(&g_fmu);
        while (g_done >= g_submitted && !atomic_load(&g_complete_stop)) pthread_cond_wait(&g_scv, &g_fmu);
        if (g_done >= g_submitted) { pthread_mutex_unlock(&g_fmu); break; }   // (Lichii: vka_complete_stop, once everything submitted is run)
        // Wait for the next fence, not the last one handed to the queue: each fence is published (and its waiters woken) when the GPU reaches it. Waiting for the last one
        // held every earlier fence back until all work queued at that moment had run: a digging game waits for its previous frame's last fence after queueing two
        // submissions of the next frame, so its wait ended only when those were done too. DM_VK_DONE_LAST=1 (live) waits for the last one, as before, for A/B runs
        uint64_t sub = g_submitted, done = g_done, want = VKA_ENV("DM_VK_DONE_LAST", 0) ? sub : done + 1; pthread_mutex_unlock(&g_fmu);
        cp_set(VKCP_GPU, want, NULL);   // (EglantinePS5: the block lines)
        uint64_t v = 0;
        if (!vka_hung() && V.multi) {
            uint64_t pending = 0; int n = multi_pass(done, sub, &pending);
            pthread_mutex_lock(&g_fmu);
            v = g_done; while (v < sub && g_fdone[(v + 1) % FQ_RING] == v + 1) v++;
            pthread_mutex_unlock(&g_fmu);
            if (v > done) { VkSemaphoreSignalInfo ss = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = V.tl, .value = v}; uint64_t cur = 0; vk.vkGetSemaphoreCounterValue(V.dev, V.tl, &cur); if (cur < v) vk.vkSignalSemaphore(V.dev, &ss); }
            uint64_t t = now_ns();
            if (n || !pending) stall_t0 = 0;
            else {   // no fence completed in this pass
                if (!stall_t0 || stall_at != pending) { stall_t0 = t; stall_at = pending; stall_logged = 0; }
                double st = (t - stall_t0) / 1e9;
                if (st >= 2 && !stall_logged) { stall_logged = 1; VRED("GPU: fence %llu not reached after %.1f s (fences done in a row up to %llu, %llu handed to the queue)", (unsigned long long)pending, st, (unsigned long long)v, (unsigned long long)vka_fence_queued());
                    void vka_exec_stall(void); vka_exec_stall(); }   // vka_exec.c: event waits nothing walked so far meets
                if (t - stall_t0 >= vka_hang_ns()) hang_declare(pending, v, st, "no progress");
                else multi_wait();
            }
        } else if (!vka_hung()) {
            VkResult r;
            VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &V.tl, .pValues = &want};
            r = vk.vkWaitSemaphores(V.dev, &wi, 500000000ull);
            vk.vkGetSemaphoreCounterValue(V.dev, V.tl, &v);
            uint64_t t = now_ns();
            if (r == VK_TIMEOUT && v <= done) {   // no progress in this wait
                if (!stall_t0 || stall_at != done) { stall_t0 = t - 500000000ull; stall_at = done; stall_logged = 0; }
                double st = (t - stall_t0) / 1e9;
                if (st >= 2 && !stall_logged) { stall_logged = 1; VRED("GPU: fence %llu not reached after %.1f s (at %llu, %llu handed to the queue)", (unsigned long long)want, st, (unsigned long long)v, (unsigned long long)vka_fence_queued()); }
                if (t - stall_t0 < vka_hang_ns()) continue;
                hang_declare(want, v, st, "no progress");
            } else if (r && r != VK_TIMEOUT) {
                char w[64]; snprintf(w, sizeof w, "vkWaitSemaphores %d (the device is lost)", r);
                hang_declare(want, v, 0, w);
            } else stall_t0 = 0;
        }
        if (vka_hung()) v = sub;   // every fence submitted so far is taken as done: its CPU-side effects run, the guest's waits return
        if (v > sub) v = sub;
        if (v > done) cp_set(VKCP_POST, done + 1, NULL);
        for (uint64_t f = done + 1; f <= v; f++) post_run_one(f);   // (with several queues: those not run at their own completion, after a hang)
        const uint64_t t_pub = v > done ? now_ns() : 0;   // (EglantinePS5: the fences' publish time, g_ft)
        if (v > done) cp_set(VKCP_PUBLISH, v, NULL);
        pthread_mutex_lock(&g_fmu);
        if (v > g_done) { ft_done(g_done + 1, v, t_pub); __atomic_store_n(&g_done, v, __ATOMIC_RELEASE); }
        after_rec *run = NULL, **pp = &g_after;
        if (!vka_hung()) {
            while (*pp) { after_rec *a = *pp; if (a->fence <= g_done) { *pp = a->next; a->next = run; run = a; } else pp = &a->next; }
        }
        pthread_cond_broadcast(&g_fcv); pthread_mutex_unlock(&g_fmu);
        after_hand(run);   // (EglantinePS5, DM_VK_AFTER_THREAD: to vk-after; 0: run here, as before)
    }
    after_thread_stop();   // (EglantinePS5: vk-after runs what it holds first, so the teardown finds none of it left)
    cp_set(VKCP_IDLE, 0, NULL);
    atomic_store(&g_complete_left, 1);
    return NULL;
}
// Lichii (nvn_direct_park, after vka_stop and the worker idle): the device and guest memory go away next, so the completion thread runs the effects and deferred work of
// what was submitted (every fence reads as done) and leaves; joined here
int vka_complete_stop(uint64_t timeout_ns) {
    if (!g_complete_up) return 1;
    pthread_mutex_lock(&g_fmu); atomic_store(&g_complete_stop, 1); pthread_cond_broadcast(&g_scv); pthread_mutex_unlock(&g_fmu);
    uint64_t t0 = now_ns();
    while (!atomic_load(&g_complete_left) && now_ns() - t0 < timeout_ns) usleep(1000);
    if (!atomic_load(&g_complete_left)) return 0;
    pthread_join(g_complete_th, NULL); g_complete_up = 0;
    return 1;
}

// ---------- EglantinePS5 (measurement): what holds a fence back (vka.h vka_block_line) ----------
// The fence against the fences reserved (the game's), handed over (vka_fence_post: its last part submitted), queued (on the queue), done (published) and the GPU's
// timeline; then the completion thread's step, vk-after's (DM_VK_AFTER_THREAD), the queue lock's holder and the longest wait for it now, and the encoder's record.
// Class: VKA_B_NOT_SUBMITTED (past the fences handed over: the encoder, the submit list, or the replay thread itself has it), VKA_B_GPU (queued, the timeline below it),
// VKA_B_GPU_STOPPED (that, with the timeline still for 50 ms or more), VKA_B_UNPUBLISHED (the timeline past it: the completion thread has not published it)
static _Atomic uint64_t g_bl_tl, g_bl_tl_t, g_bl_rd_t;   // the GPU's timeline at the last look that saw it move, and when; the last look (one 100 ms before counts as a move)
static uint64_t gpu_timeline(int *ok) {
    uint64_t v = 0; *ok = !V.multi && V.tl && !vka_hung() && !vk.vkGetSemaphoreCounterValue(V.dev, V.tl, &v);
    if (*ok) {
        const uint64_t t = now_ns(), rd = atomic_exchange_explicit(&g_bl_rd_t, t, memory_order_relaxed);
        if (atomic_load_explicit(&g_bl_tl, memory_order_relaxed) != v || !atomic_load_explicit(&g_bl_tl_t, memory_order_relaxed) || !rd || t - rd > 100000000ull) {
            atomic_store_explicit(&g_bl_tl, v, memory_order_relaxed); atomic_store_explicit(&g_bl_tl_t, t, memory_order_relaxed); }
    }
    return v;
}
static int block_class(uint64_t fence, uint64_t posted, uint64_t done, int tl_ok, uint64_t tl) {
    if (!fence || fence <= done) return VKA_B_NONE;
    if (fence > posted) return VKA_B_NOT_SUBMITTED;
    if (tl_ok && tl >= fence) return VKA_B_UNPUBLISHED;
    const uint64_t since = atomic_load_explicit(&g_bl_tl_t, memory_order_relaxed), t = now_ns();
    return tl_ok && since && t > since && t - since >= 50000000ull ? VKA_B_GPU_STOPPED : VKA_B_GPU;
}
static const char *const g_bl_cause[VKA_B_N] = {"done", "not handed to the queue yet (the command encoder, the submit list or the replay thread has it)",
    "queued, the GPU has not reached it", "queued, the GPU has not reached it and its timeline stood still", "the GPU is past it, the completion thread has not published it"};
int vka_block_line(uint64_t fence, char *o, size_t n) {
    if (!n) return VKA_B_NONE;
    pthread_mutex_lock(&g_fmu); const uint64_t res = g_fence, posted = g_submitted, done = g_done; pthread_mutex_unlock(&g_fmu);
    if (!fence) fence = done + 1;
    const uint64_t queued = vka_fence_queued(), t = now_ns();
    int tl_ok = 0; const uint64_t tl = gpu_timeline(&tl_ok);
    const int pending = fence <= res || fence <= posted;
    const int c = block_class(pending ? fence : 0, posted, done, tl_ok, tl);
    size_t k = 0;
    #define BL(...) do { if (k < n) k += (size_t)snprintf(o + k, n - k, __VA_ARGS__); } while (0)
    BL("fence %llu %s (reserved %llu, handed over %llu, queued %llu, done %llu, GPU timeline ", (unsigned long long)fence, pending ? g_bl_cause[c] : "not reserved yet (nothing pending)", (unsigned long long)res,
       (unsigned long long)posted, (unsigned long long)queued, (unsigned long long)done);
    if (tl_ok) { const uint64_t st = atomic_load_explicit(&g_bl_tl_t, memory_order_relaxed); BL("%llu, still for %.0f ms)", (unsigned long long)tl, st && t > st ? (t - st) / 1e6 : 0.0); }
    else BL("not read)");
    {   // the completion thread
        const uint32_t ph = atomic_load_explicit(&g_cp_ph, memory_order_acquire); const uint64_t pt = atomic_load_explicit(&g_cp_t, memory_order_relaxed);
        const char *w = atomic_load_explicit(&g_cp_what, memory_order_relaxed);
        BL("; vk-complete %s for %.1f ms", g_cp_names[ph < 5 ? ph : 0], pt && t > pt ? (t - pt) / 1e6 : 0.0);
        if (ph != VKCP_IDLE) BL(" (fence %llu%s%s)", (unsigned long long)atomic_load_explicit(&g_cp_fence, memory_order_relaxed), w ? ", " : "", w ? w : "");
    }
    {   // vk-after
        const uint64_t at = atomic_load_explicit(&g_af_t, memory_order_acquire); const uint32_t an = atomic_load_explicit(&g_af_n, memory_order_relaxed);
        if (at) { const char *w = atomic_load_explicit(&g_af_what, memory_order_relaxed); BL("; vk-after in %s for %.1f ms (fence %llu), %u more waiting", w ? w : "?", t > at ? (t - at) / 1e6 : 0.0,
                     (unsigned long long)atomic_load_explicit(&g_af_fence, memory_order_relaxed), an); }
        else if (an) BL("; vk-after: %u waiting", an);
    }
    {   // the queue lock
        const uint64_t ht = atomic_load_explicit(&g_ql_t, memory_order_acquire), wt = atomic_load_explicit(&g_ql_wait_t, memory_order_relaxed);
        const char *who = atomic_load_explicit(&g_ql_who, memory_order_relaxed);
        if (ht && who) BL("; queue lock held by %s for %.1f ms", who, t > ht ? (t - ht) / 1e6 : 0.0);
        if (wt && t > wt) BL("; a wait for the queue lock of %.1f ms%s", (t - wt) / 1e6, ht && who ? "" : " (held by the host renderer: no replay thread holds it)");
    }
    { char e[200]; int stuck = 0; vka_enc_where(e, sizeof e, &stuck); BL("; encoder %s", e); }
    #undef BL
    return c;
}
// The stall watchdog's sample (vka_perf.c stall_main, every DM_VK_OTHER_SAMPLE_MS while the hitch report is on): the oldest fence not done by class, and what else stood
// (the completion thread in one step 5 ms or more, vk-after in one callback 5 ms or more, a replay thread's wait for the queue lock of 5 ms or more, the encoder's tail
// still 20 ms or more with calls behind it); vka_block_take gives the samples since its last call as the hitch report's "elsewhere" line (vka_perf.c)
enum { BS_N = 0, BS_CLS, BS_CP = BS_CLS + VKA_B_N, BS_AF, BS_QL, BS_QLH, BS_ENC, BS_END };
static _Atomic uint32_t g_bs[BS_END]; static _Atomic(const char *) g_bs_cp, g_bs_af, g_bs_ql; static _Atomic int g_bs_enc_rec; static char g_bs_enc[200];
void vka_block_sample(void) {
    const uint64_t t = now_ns();
    atomic_fetch_add_explicit(&g_bs[BS_N], 1, memory_order_relaxed);
    const uint64_t posted = __atomic_load_n(&g_submitted, __ATOMIC_ACQUIRE), done = vka_done();
    int tl_ok = 0; uint64_t tl = 0;
    if (posted > done) tl = gpu_timeline(&tl_ok);
    pthread_mutex_lock(&g_fmu); const uint64_t res = g_fence; pthread_mutex_unlock(&g_fmu);
    const int c = res > done ? block_class(done + 1, posted, done, tl_ok, tl) : VKA_B_NONE;
    atomic_fetch_add_explicit(&g_bs[BS_CLS + c], 1, memory_order_relaxed);
    const uint32_t ph = atomic_load_explicit(&g_cp_ph, memory_order_acquire); const uint64_t pt = atomic_load_explicit(&g_cp_t, memory_order_relaxed);
    if (ph >= VKCP_POST && pt && t > pt && t - pt >= 5000000ull) {
        atomic_fetch_add_explicit(&g_bs[BS_CP], 1, memory_order_relaxed);
        const char *w = atomic_load_explicit(&g_cp_what, memory_order_relaxed); atomic_store_explicit(&g_bs_cp, w ? w : g_cp_names[ph < 5 ? ph : 0], memory_order_relaxed);
    }
    const uint64_t at = atomic_load_explicit(&g_af_t, memory_order_acquire);
    if (at && t > at && t - at >= 5000000ull) { atomic_fetch_add_explicit(&g_bs[BS_AF], 1, memory_order_relaxed); atomic_store_explicit(&g_bs_af, atomic_load_explicit(&g_af_what, memory_order_relaxed), memory_order_relaxed); }
    const uint64_t wt = atomic_load_explicit(&g_ql_wait_t, memory_order_relaxed);
    if (wt && t > wt && t - wt >= 5000000ull) {
        const char *who = atomic_load_explicit(&g_ql_who, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_bs[who ? BS_QL : BS_QLH], 1, memory_order_relaxed);
        if (who) atomic_store_explicit(&g_bs_ql, who, memory_order_relaxed);
    }
    char e[200]; int stuck = 0; vka_enc_where(e, sizeof e, &stuck);
    if (stuck >= 20) { atomic_fetch_add_explicit(&g_bs[BS_ENC], 1, memory_order_relaxed); if (!atomic_exchange_explicit(&g_bs_enc_rec, 1, memory_order_acq_rel)) { memcpy(g_bs_enc, e, sizeof e); atomic_store_explicit(&g_bs_enc_rec, 2, memory_order_release); } }
}
void vka_block_take(char *o, size_t n) {   // (n 0: the samples cleared only)
    uint32_t v[BS_END]; for (int i = 0; i < BS_END; i++) v[i] = atomic_exchange_explicit(&g_bs[i], 0, memory_order_relaxed);
    if (!n) { atomic_store_explicit(&g_bs_enc_rec, 0, memory_order_release); return; }
    o[0] = 0;
    uint32_t any = v[BS_CP] + v[BS_AF] + v[BS_QL] + v[BS_QLH] + v[BS_ENC]; for (int c = 1; c < VKA_B_N; c++) any += v[BS_CLS + c];
    char enc[200] = ""; if (atomic_load_explicit(&g_bs_enc_rec, memory_order_acquire) == 2) { memcpy(enc, g_bs_enc, sizeof enc); enc[sizeof enc - 1] = 0; }
    atomic_store_explicit(&g_bs_enc_rec, 0, memory_order_release);
    if (!v[BS_N] || !any) return;
    size_t k = 0;
    #define BT(...) do { if (k < n) k += (size_t)snprintf(o + k, n - k, __VA_ARGS__); } while (0)
    BT("elsewhere, sampled (%u samples): the oldest fence not done: nothing pending %u, ", v[BS_N], v[BS_CLS + VKA_B_NONE]);
    for (int c = 1; c < VKA_B_N; c++) BT("%s %u%s", g_bl_cause[c], v[BS_CLS + c], c + 1 < VKA_B_N ? ", " : "");
    const char *cp = atomic_load_explicit(&g_bs_cp, memory_order_relaxed), *af = atomic_load_explicit(&g_bs_af, memory_order_relaxed), *ql = atomic_load_explicit(&g_bs_ql, memory_order_relaxed);
    BT("; vk-complete in one step 5 ms or more %u%s%s%s", v[BS_CP], v[BS_CP] && cp ? " (last: " : "", v[BS_CP] && cp ? cp : "", v[BS_CP] && cp ? ")" : "");
    BT("; vk-after in one callback 5 ms or more %u%s%s%s", v[BS_AF], v[BS_AF] && af ? " (last: " : "", v[BS_AF] && af ? af : "", v[BS_AF] && af ? ")" : "");
    BT("; a wait for the queue lock 5 ms or more: held by a replay thread %u%s%s%s, by the host renderer %u", v[BS_QL], v[BS_QL] && ql ? " (last: " : "", v[BS_QL] && ql ? ql : "", v[BS_QL] && ql ? ")" : "", v[BS_QLH]);
    BT("; the encoder's tail still 20 ms or more %u%s%s%s", v[BS_ENC], enc[0] ? " (" : "", enc, enc[0] ? ")" : "");
    #undef BT
}

// ---------- Scratch memory ----------
// Blocks of host-visible memory handed out linearly. Two owners: the submission being recorded (class 0: the blocks retire at its fence, vka_scratch_retire) and the
// open upload batch (class 1, while vka_scr_up is set on the calling thread: the blocks retire at the batch's value on the upload timeline, vka_up_flush). A block goes
// back to use once that value is reached
// EglantinePS5: a third owner, class 2 (vka_scratch_dl): the submission being recorded as class 0, but in blocks of a device-local host-visible type that is not
// host-cached (dl), for bytes the GPU reads many times (DM_VK_SSBO_DL, vka_draw.c): a dl block serves dl requests only
typedef struct sblk { struct sblk *next; VkBuffer buf; VkDeviceMemory mem; uint8_t *ptr; VkDeviceSize size, used; uint64_t fence; int up, dl; } sblk;
static sblk *g_open[3], *g_busy;
static _Atomic uint64_t g_scratch_bytes; static _Atomic uint32_t g_scratch_n;
static pthread_mutex_t g_smu = PTHREAD_MUTEX_INITIALIZER;
_Thread_local int vka_scr_up;
static VkSemaphore g_utl;   // the upload timeline: value n = upload batch n has completed
static VkDeviceSize g_ubytes;   // staging taken by the open upload batch (under g_smu)
VkSemaphore vka_up_timeline(void) { return g_utl; }
static uint64_t g_uval_pub;   // the last upload batch value handed to queue 0 (read under V.qmu by other queues' submissions)
uint64_t vka_up_last(void) { return g_uval_pub; }
static uint64_t up_done(void) {   // the upload timeline's value (every batch counts as done after a GPU hang)
    if (vka_hung()) return UINT64_MAX;
    uint64_t v = 0; if (g_utl) vk.vkGetSemaphoreCounterValue(V.dev, g_utl, &v); return v;
}
static int sblk_idle(const sblk *b, uint64_t done, uint64_t udone) { return b->fence <= (b->up ? udone : done); }
static sblk *sblk_new_(VkDeviceSize n, int dl);
static sblk *sblk_new(VkDeviceSize n) { return sblk_new_(n, 0); }
static sblk *sblk_new_(VkDeviceSize n, int dl) {
    sblk *b = calloc(1, sizeof *b); b->size = n; b->dl = dl;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                                                    VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT};   // (Lichii: indirect mesh draws' converted records, vka_draw.c mesh_records)
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, &b->buf)) { free(b); return NULL; }
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, b->buf, &mr);
    uint32_t t = dl ? vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
                   : vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);
    if (t == UINT32_MAX && !dl) t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    if (t == UINT32_MAX && dl) { static _Atomic int nl; if (!atomic_fetch_add(&nl, 1)) VLOG("scratch: no device-local host-visible type that is not host-cached: DM_VK_SSBO_DL binds in place"); }
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t};
    void *p = NULL;
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &b->mem) || vk.vkBindBufferMemory(V.dev, b->buf, b->mem, 0) || vk.vkMapMemory(V.dev, b->mem, 0, VK_WHOLE_SIZE, 0, &p)) {
        {   // (EglantinePS5: one line a second with the count: run 375 wrote 26,084 of them)
            static _Atomic uint64_t nf, at; const uint64_t k = atomic_fetch_add(&nf, 1) + 1, t1 = now_ns(); uint64_t a = atomic_load(&at);
            if ((!a || t1 - a >= 1000000000ull) && atomic_compare_exchange_strong(&at, &a, t1)) VRED("scratch block of %llu bytes not allocated (%llu such failures so far)", (unsigned long long)n, (unsigned long long)k); }
        if (b->mem) vk.vkFreeMemory(V.dev, b->mem, NULL); vk.vkDestroyBuffer(V.dev, b->buf, NULL); free(b); return NULL; }
    b->ptr = p; atomic_fetch_add(&g_scratch_bytes, n); atomic_fetch_add(&g_scratch_n, 1); vka_mem_grew(n); return b;
}
uint64_t vka_scratch_bytes(uint32_t *blocks) { if (blocks) *blocks = atomic_load(&g_scratch_n); return atomic_load(&g_scratch_bytes); }
// EglantinePS5: the replay's memory by part for the frontend's periodic memory line (headless/performance.cpp, EDEN_MEMORY_TOP): o[0] images (bytes), o[1] their count,
// o[2] sparse tile blocks, o[3] their slots in use, o[4] tiles bound (shared ones counted each), o[5] saved by sharing, o[6] placed pools, o[7] scratch, o[8] descriptor pools.
// Read without the locks the counts are kept under, as the "memory" line does (a figure off by one image now and then)
_Atomic uint64_t vka_memu_bytes;   // (EglantinePS5: vka.h)
// EglantinePS5 (DM_VK_TEST_BALLAST_MIB, live, default 0: none; a test switch, never set for play): that much device memory held for nothing, in 64 MiB
// buffers (made and bound as the mesh emulation's: the pool has that much less for the game, the heap and the images), to run a game with a smaller pool
// than the console has: the pressure paths (the pool's mark, target and floor, the memory service's packing and swap) at work for a whole soak, and how much
// room a game has left (the largest ballast it plays with). One piece made or given back a call (vka_tex_budget's replay thread, every 64 ticks), so the value
// can be raised and lowered while the game runs; at most 16 GiB. A piece that cannot be made is tried again 5 s later ("test ballast" lines)
enum { BALLAST_PIECE_MB = 64, BALLAST_MAX = 256 };
static struct { VkBuffer buf; VkDeviceMemory mem; } g_bal[BALLAST_MAX]; static int g_nbal;
void vka_test_ballast(int leaving) {
    int64_t want = leaving ? 0 : (int64_t)VKA_ENV("DM_VK_TEST_BALLAST_MIB", 0) / BALLAST_PIECE_MB;
    if (want > BALLAST_MAX) want = BALLAST_MAX; if (want < 0) want = 0;
    if (g_nbal == want) return;
    static uint64_t retry_ns, line_ns; const uint64_t t = now_ns(); int changed = 0;
    while (g_nbal > want) {   // (given back: all at once when leaving, else a piece a call)
        g_nbal--; vk.vkDestroyBuffer(V.dev, g_bal[g_nbal].buf, NULL); vk.vkFreeMemory(V.dev, g_bal[g_nbal].mem, NULL); changed = 1;
        if (!leaving) break;
    }
    if (!changed && g_nbal < want && t >= retry_ns) {
        const VkDeviceSize size = (VkDeviceSize)BALLAST_PIECE_MB << 20;
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
        VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkMemoryRequirements mr = {0}; uint32_t ty = UINT32_MAX;
        if (!vk.vkCreateBuffer(V.dev, &bi, NULL, &buf)) { vk.vkGetBufferMemoryRequirements(V.dev, buf, &mr); ty = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0); }
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = ty};
        if (!buf || ty == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &mem) || vk.vkBindBufferMemory(V.dev, buf, mem, 0)) {
            if (buf) vk.vkDestroyBuffer(V.dev, buf, NULL);
            if (mem) vk.vkFreeMemory(V.dev, mem, NULL);
            retry_ns = t + 5000000000ull;
            VLOG("test ballast: a piece of %d MiB not made with %d MiB held of %lld wanted (DM_VK_TEST_BALLAST_MIB): tried again in 5 s", BALLAST_PIECE_MB, g_nbal * BALLAST_PIECE_MB, (long long)want * BALLAST_PIECE_MB);
            return;
        }
        g_bal[g_nbal].buf = buf; g_bal[g_nbal].mem = mem; g_nbal++; changed = 1;
    }
    if (changed && !leaving && (g_nbal == want || t - line_ns >= 1000000000ull)) { line_ns = t;
        VLOG("test ballast: %d MiB of device memory held for nothing, %lld wanted (DM_VK_TEST_BALLAST_MIB: a test switch, the pool is that much smaller for everything else)", g_nbal * BALLAST_PIECE_MB, (long long)want * BALLAST_PIECE_MB); }
}
void nvn_direct_mem_parts(unsigned long long o[9]) {
    memset(o, 0, 9 * sizeof *o);
    if (!vka_ok()) return;
    int ni = 0; uint32_t ns = 0; uint64_t bl = 0, used = 0, tiles = 0, saved = 0;
    o[0] = vka_tex_mem_nolock(&ni); o[1] = (unsigned long long)(ni > 0 ? ni : 0);
    vks_mem(&bl, &used, &tiles, &saved); o[2] = bl; o[3] = used; o[4] = tiles; o[5] = saved;
    o[6] = vka_mem_placed_nolock(); o[7] = vka_scratch_bytes(&ns);
    int vka_dpool_count(void); o[8] = (unsigned long long)vka_dpool_count();
}
// EglantinePS5: more of the same for EDEN_POOL_OWNERS (headless/performance.cpp), bytes: [0] mesh emulation buffers, [1] image blocks, [2] free in them, [3] dedicated
// images, then the texture budget's last count (every 10 s, vka_tex.c): [4] render targets, [5] images idle 120 s, [6] of them kept because shaders read the texture
// pool by index (DM_VK_EVICT_POOL_GUARD), [7] over an older image's storage
_Atomic uint64_t vka_img_detail[4];
void nvn_direct_mem_detail(unsigned long long o[8]) {
    memset(o, 0, 8 * sizeof *o);
    if (!vka_ok()) return;
    void vka_imem_sizes(unsigned long long o[3]);
    o[0] = atomic_load_explicit(&vka_memu_bytes, memory_order_relaxed); vka_imem_sizes(o + 1);
    for (int i = 0; i < 4; i++) o[4 + i] = atomic_load_explicit(&vka_img_detail[i], memory_order_relaxed);
}
// EglantinePS5: the replay's GPU progress for the frontend's alive record (headless/performance.cpp): the last fence reserved and the last one the GPU finished
// (a gap that stays open while the record goes on: the GPU stopped)
void nvn_direct_gpu_progress(unsigned long long *reserved, unsigned long long *done) {
    *reserved = *done = 0;
    if (!vka_ok()) return;
    *reserved = vka_fence_last(); *done = vka_done();
}
void vka_mem_grew(uint64_t bytes) {
    static _Atomic uint64_t acc, step = 1;
    uint64_t s = atomic_load_explicit(&step, memory_order_relaxed);
    if (s == 1) { const char *e = getenv("DM_VK_MEMLOG"); s = (e ? strtoull(e, NULL, 10) : 512) << 20; atomic_store_explicit(&step, s, memory_order_relaxed); }
    if (!s || atomic_fetch_add(&acc, bytes) + bytes < s) return;
    atomic_store(&acc, 0);
    int ni; uint32_t ns; uint64_t img = vka_tex_mem_nolock(&ni), scr = vka_scratch_bytes(&ns), pl = vka_mem_placed_nolock(), sp = vks_bytes_nolock();
    VLOG("memory: placed pools %.0f MiB, images %.0f MiB (%d), sparse tile blocks %.0f MiB, scratch %.0f MiB (%u blocks): %.0f MiB", pl / 1048576.0, img / 1048576.0, ni, sp / 1048576.0,
         scr / 1048576.0, ns, (pl + img + sp + scr) / 1048576.0);
}
// Idle blocks (their value reached) larger than the standard 16 MiB, or beyond 64 MiB of idle blocks in all, are freed (under g_smu): at every miss and at every retire.
// Kept, every block stayed for the process's life: a racing game's (1.8.0) boot uploads (levels of up to 144 MiB, each in a block of its size) left 1.4 GB of scratch
// before its first frame, and the phone's low-memory killer stopped it
// EglantinePS5 (DM_VK_SCRATCH_IDLE_TIGHT_MB, live, default 16): while the pool is short (vka_pool_short), idle blocks beyond that many MiB go (64 otherwise)
// EglantinePS5 (DM_VK_SCRATCH_UNLOCKED, read once, default 1; 0 = as before): no driver memory call under g_smu. A block made at a miss (vkAllocateMemory, which on the
// console zeroes the block and can wait for the pool) and the blocks the trim lets go of (vkFreeMemory, which gives memory back to the pool) were made and freed with the
// scratch lock held, so every other thread's scratch and every retire (the upload batch's, vka_up_flush, on the replay thread) waited for that driver call: bench-m304's
// frame 8211 (161.9 s) had its upload batches' "retire 1861.4" ms (m289: 881.9 and 638.4 ms) with the GPU idle. Now the trim takes the blocks off the list under the
// lock and frees them after it (sblk_free_list), and a miss makes its block with the lock let go of (another thread's request meanwhile finds the lists as they are)
static int scr_unlocked(void) { static int v = -1; if (v < 0) v = VKA_ENV("DM_VK_SCRATCH_UNLOCKED", 1) != 0; return v; }
static void sblk_free(sblk *b) {
    vk.vkUnmapMemory(V.dev, b->mem); vk.vkDestroyBuffer(V.dev, b->buf, NULL); vk.vkFreeMemory(V.dev, b->mem, NULL);
    atomic_fetch_sub(&g_scratch_bytes, b->size); atomic_fetch_sub(&g_scratch_n, 1); free(b);
}
static void sblk_free_list(sblk *b) { while (b) { sblk *x = b; b = b->next; sblk_free(x); } }   // (outside g_smu)
static void sblk_trim_to(uint64_t done, uint64_t udone, sblk **out) {   // (under g_smu) out: the blocks let go of, freed by the caller after the lock (NULL: freed here)
    VkDeviceSize idle = 0;
    // (EglantinePS5, DM_VK_SCRATCH_IDLE_CRIT_MB, live, default 0: under the pool's floor, vka_pool_critical, no idle block is kept: staging goes back at once)
    const VkDeviceSize keep = vka_pool_critical() ? (VkDeviceSize)VKA_ENV("DM_VK_SCRATCH_IDLE_CRIT_MB", 0) << 20
                            : vka_pool_short() ? (VkDeviceSize)VKA_ENV("DM_VK_SCRATCH_IDLE_TIGHT_MB", 16) << 20 : (VkDeviceSize)64 << 20;
    for (sblk **pp = &g_busy; *pp;) {
        sblk *b = *pp;
        int id = sblk_idle(b, done, udone);
        if (id && (b->size > (16u << 20) || idle + b->size > keep)) {
            *pp = b->next;
            if (out) { b->next = *out; *out = b; } else sblk_free(b);
        } else { if (id) idle += b->size; pp = &b->next; }
    }
}
// EglantinePS5: spare scratch blocks (DM_VK_SCRATCH_SPARE, live, default 1; 0 = off). A new block is a vkAllocateMemory, which on the PS5 also zeroes the block and
// writes it back from the CPU's caches (RADV's GTT allocations), with the scratch lock held: ~2 ms a 16 MiB block on the replay thread. A burst of new textures
// (a racing game's race start: 207 MiB of staging in one submission, "scratch 25.7 ms" in its GPU ASTC steps) took a new block every 16 MiB. When a miss leaves no idle
// standard block, a thread of its own (vk-scratch) makes the next one ahead and puts it among the idle blocks (fence 0), where the next miss finds it; at most one at a
// time, and none while an idle standard block remains. Idle blocks stay under the trim's budget as before (sblk_trim), so the spare costs no memory beyond it
static pthread_mutex_t g_sspmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_sspcv = PTHREAD_COND_INITIALIZER;
static int g_ssp_want, g_ssp_up;   // (under g_sspmu) a spare asked for; the thread started (1), or could not be (-1)
static void ssp_wake(void) { pthread_mutex_lock(&g_sspmu); pthread_cond_broadcast(&g_sspcv); pthread_mutex_unlock(&g_sspmu); }   // (the shutdown: vka_thread)
static void *ssp_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "vk-scratch");
    for (;;) {
        pthread_mutex_lock(&g_sspmu); while (!g_ssp_want && !vka_leaving()) pthread_cond_wait(&g_sspcv, &g_sspmu); g_ssp_want = 0; pthread_mutex_unlock(&g_sspmu);
        if (vka_leaving()) break;
        if (vka_hung()) continue;
        uint64_t done = vka_done(), udone = up_done(); int idle = 0;
        pthread_mutex_lock(&g_smu); for (sblk *x = g_busy; x; x = x->next) if (x->size == (16u << 20) && !x->dl && sblk_idle(x, done, udone)) idle++; pthread_mutex_unlock(&g_smu);
        if (idle) continue;
        sblk *b = sblk_new(16u << 20);   // (outside g_smu: the recording threads' scratch goes on meanwhile)
        if (!b) continue;
        pthread_mutex_lock(&g_smu); b->used = 0; b->fence = 0; b->up = 0; b->next = g_busy; g_busy = b; pthread_mutex_unlock(&g_smu);
    }
    return NULL;
}
static void ssp_ask(void) {
    if (vka_pool_critical()) return;   // (EglantinePS5: no spare block made ahead under the pool's floor)
    if (!VKA_ENV("DM_VK_SCRATCH_SPARE", 1)) return;
    pthread_mutex_lock(&g_sspmu);
    if (!g_ssp_up) { g_ssp_up = vka_thread(ssp_main, NULL, ssp_wake) ? -1 : 1; if (g_ssp_up < 0) VRED("scratch memory: no thread for spare blocks: they are allocated where they are needed"); }
    if (g_ssp_up > 0) { g_ssp_want = 1; pthread_cond_broadcast(&g_sspcv); }
    pthread_mutex_unlock(&g_sspmu);
}
// EglantinePS5: a wait for a busy scratch block instead of a new one while memory is tight (DM_VK_SCRATCH_WAIT_MS, live, default 0 = off; ms). On PS5 a new block is
// a vkAllocateMemory from the pool the game's memory comes from: with the pool empty the driver waits for the memory service to pack guest memory (eden_memory_recover),
// and a miss of 16 MiB stopped the replay for 626 ms (bench-tc1-4p frame 4107: "recover 795.4 ms (2, max 624.0)... scratch blocks 626.0 ms, 1, 16 MiB"; bench-pa-1p
// 486 ms). The blocks of earlier submissions and upload batches retire within a frame or two: while vka_mem_tight() says so, a standard-size miss with no idle block waits
// up to that long for the busy block whose value comes first (only one already handed to its queue: the replay itself may be what would hand it over), then takes it as
// an idle one; a wait that times out allocates as before. Caller holds g_smu, which the wait lets go of: 1 = waited (the caller looks at the blocks again)
static int scr_wait(VkDeviceSize n) {
    const int ms = VKA_ENV("DM_VK_SCRATCH_WAIT_MS", 0);
    if (ms <= 0 || n > (16u << 20) || vka_hung() || !vka_mem_tight()) return 0;
    const uint64_t done = vka_done(), udone = up_done(), fq = vka_fence_queued(), uq = vka_up_last();
    const sblk *w0 = NULL, *w1 = NULL;   // the first busy standard block of each timeline that its queue has
    for (const sblk *x = g_busy; x; x = x->next) if (x->size == (16u << 20) && !x->dl && !sblk_idle(x, done, udone)) {
        if (x->up) { if (x->fence <= uq && (!w1 || x->fence < w1->fence)) w1 = x; }
        else if (x->fence <= fq && (!w0 || x->fence < w0->fence)) w0 = x; }
    if (!w0 && !w1) return 0;
    const int up = !w0 || (w1 && w1->fence <= udone + 1);   // (an upload batch next in line, else the submission's fence)
    const uint64_t v = up ? w1->fence : w0->fence, t0 = now_ns(), tmo = (uint64_t)ms * 1000000ull;
    pthread_mutex_unlock(&g_smu);
    int ok;
    if (up) { VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_utl, .pValues = &v}; ok = vk.vkWaitSemaphores(V.dev, &wi, tmo) == VK_SUCCESS; }
    else ok = vka_wait_done(v, tmo);
    const uint64_t dt = now_ns() - t0;
    vka_hitch_leaf(VKA_H_SCRWAIT, dt, ok ? n : 0);
    { static _Atomic uint64_t nw, nok, ns; atomic_fetch_add(&nw, 1); if (ok) atomic_fetch_add(&nok, 1); atomic_fetch_add(&ns, dt);
      static _Atomic int nl; if (atomic_load(&nw) % 256 == 1 && atomic_fetch_add(&nl, 1) < 16)
          VLOG("scratch: a miss while memory is tight waited %.1f ms for a busy block (%s; %llu waits, %llu of them in time, %.0f ms in all: DM_VK_SCRATCH_WAIT_MS)", dt / 1e6,
               ok ? "taken" : "timed out: a new block", (unsigned long long)atomic_load(&nw), (unsigned long long)atomic_load(&nok), atomic_load(&ns) / 1e6); }
    pthread_mutex_lock(&g_smu);
    return 1;
}
// EglantinePS5 (DM_VK_SCRATCH_RETRY_MS, live, default 40; 0: as before): the submission's scratch memory refused after all of it (the driver's own recovery, the small block):
// the draws of run 424flick's frame at 470.46-470.53 s were left out so (34 graphics draws and 63 dispatches, "no room for its output" and bind_sets), with 502 MiB of scratch in
// blocks that earlier submissions held. The caller waits for the oldest of those already on their queue and tries again: what comes back is taken as it is, or freed into the pool. That long at most in
// 250 ms, all threads together, so a pool that stays empty does not stop the replay. Caller holds g_smu, which the wait lets go of: 1 = look again
static _Atomic uint64_t g_sr_n[4];   // waits, ns, requests met after one, requests refused all the same
static int scr_retry(VkDeviceSize n) {
    static uint64_t win, used;   // (under g_smu)
    const int ms = VKA_ENV("DM_VK_SCRATCH_RETRY_MS", 40); const uint64_t t0 = now_ns();
    if (ms <= 0 || vka_hung()) return 0;
    if (t0 - win > 250000000ull) { win = t0; used = 0; }
    const uint64_t most = (uint64_t)ms * 1000000ull; if (used >= most) return 0;
    const uint64_t done = vka_done(), udone = up_done(), fq = vka_fence_queued(), uq = vka_up_last();
    uint64_t f = 0, u = 0;
    for (const sblk *x = g_busy; x; x = x->next) if (!sblk_idle(x, done, udone)) {
        if (x->up) { if (x->fence <= uq && (!u || x->fence < u)) u = x->fence; }
        else if (x->fence <= fq && (!f || x->fence < f)) f = x->fence; }
    if (!f && !u) return 0;   // (nothing on its way back)
    const uint64_t tmo = most - used; used = most;   // (another thread's request meanwhile does not wait as well)
    pthread_mutex_unlock(&g_smu);
    int ok;
    if (f) ok = vka_wait_done(f, tmo);
    else { VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_utl, .pValues = &u}; ok = vk.vkWaitSemaphores(V.dev, &wi, tmo) == VK_SUCCESS; }
    const uint64_t dt = now_ns() - t0;
    vka_hitch_leaf(VKA_H_SCRWAIT, dt, ok ? n : 0);
    atomic_fetch_add(&g_sr_n[0], 1); atomic_fetch_add(&g_sr_n[1], dt);
    pthread_mutex_lock(&g_smu);
    used = most - tmo + (dt < tmo ? dt : tmo);
    return ok;
}
static void scr_retry_note(int met) {
    atomic_fetch_add(&g_sr_n[met ? 2 : 3], 1);
    static _Atomic uint64_t at; const uint64_t t = now_ns(); uint64_t a = atomic_load(&at);
    if ((!a || t - a >= 10000000000ull) && atomic_compare_exchange_strong(&at, &a, t))
        VLOG("scratch: no memory for a request: %llu waits for submissions before (%.0f ms in all), %llu requests met after them, %llu refused so far (DM_VK_SCRATCH_RETRY_MS)", (unsigned long long)atomic_load(&g_sr_n[0]),
             atomic_load(&g_sr_n[1]) / 1e6, (unsigned long long)atomic_load(&g_sr_n[2]), (unsigned long long)atomic_load(&g_sr_n[3]));
}
static int scratch_in(int c, VkDeviceSize n, VkDeviceSize align, vka_span *out);
int vka_scratch(VkDeviceSize n, VkDeviceSize align, vka_span *out) { return scratch_in(vka_scr_up ? 1 : 0, n, align, out); }
// EglantinePS5: class 2 (DM_VK_SSBO_DL): device-local host-visible memory, not host-cached (write-combined on the CPU: write it once, in order; never read it back), that
// the GPU reads through its caches like its own memory, where the guest's host-cached memory is read coherently with the CPU's caches. Standard blocks of 4 MiB; retired
// with class 0 at the submission's fence (vka_scratch_retire). 0 = no such type or no memory (the caller binds the guest's bytes in place)
int vka_scratch_dl(VkDeviceSize n, VkDeviceSize align, vka_span *out) { return scratch_in(2, n, align, out); }
// EglantinePS5 (DM_VK_SCRATCH_SMALL, live, default 1; 0: as before): a standard block (16 MiB) the driver has no memory for is asked for once more as a small one, 2 MiB
// or the request's own size when that is more, and for 100 ms after such a failure small ones are asked for first. The request then succeeds with what one piece of the
// pool gives, where it failed and its draw was left out (run 375, 471-590 s). Nothing changes while the standard blocks are allocated. Counted, one line every 10 s at most
static _Atomic uint64_t g_small_until;
static sblk *sblk_new_small(VkDeviceSize n) {
    static _Atomic uint64_t made, failed, at;
    const VkDeviceSize sz = n > (2u << 20) ? (n + 0xFFFF) & ~(VkDeviceSize)0xFFFF : 2u << 20;
    sblk *b = sblk_new_(sz, 0); atomic_fetch_add(b ? &made : &failed, 1);
    const uint64_t t = now_ns(); uint64_t a = atomic_load(&at);
    if ((!a || t - a >= 10000000000ull) && atomic_compare_exchange_strong(&at, &a, t))
        VLOG("scratch: no memory for a block of 16 MiB: small ones instead (DM_VK_SCRATCH_SMALL): %llu made so far, %llu refused too; scratch %.0f MiB in %u blocks", (unsigned long long)atomic_load(&made),
             (unsigned long long)atomic_load(&failed), atomic_load(&g_scratch_bytes) / 1048576.0, atomic_load(&g_scratch_n));
    return b;
}
_Thread_local uint32_t vka_scr_none;   // (EglantinePS5: vka.h)
static int scratch_in(int c, VkDeviceSize n, VkDeviceSize align, vka_span *out) {
    if (!align) align = 16;
    const int dl = c == 2; const VkDeviceSize std_ = dl ? 4u << 20 : 16u << 20;
    // EglantinePS5 (DM_VK_TEST_SCRATCH_MAX_KB, live, default 0: none; a test switch, never set for play): a request over that many KiB gets no memory, as when the pool is empty
    { const int64_t tm = c == 1 ? (int64_t)VKA_ENV("DM_VK_TEST_SCRATCH_MAX_KB", 0) : 0; if (tm > 0 && n > (VkDeviceSize)tm << 10) { vka_scr_none++; return 0; } }
    int spare = 0, waited = 0, retried = 0;
    pthread_mutex_lock(&g_smu);
again:;
    sblk *b = g_open[c];
    VkDeviceSize o = !b ? 0 : align & (align - 1) ? (b->used + align - 1) / align * align : (b->used + align - 1) & ~(align - 1);   // (a texel copy's bounce asks for 16 blocks of 12 bytes: not a power of two)
    if (!b || o + n > b->size) {
        // Best fit among the idle blocks (a 144 MiB block kept for a 1 KB request stays alive), then the idle ones beyond the budget freed
        uint64_t done = vka_done(), udone = up_done(); sblk **best = NULL; int idle16 = 0;   // (idle16: idle blocks of the standard size, EglantinePS5's spare)
        for (sblk **pp = &g_busy; *pp; pp = &(*pp)->next) if ((*pp)->dl == dl && sblk_idle(*pp, done, udone)) {   // (EglantinePS5: a block of the request's kind)
            if ((*pp)->size == (16u << 20) && !dl) idle16++;
            if ((*pp)->size >= n && (!best || (*pp)->size < (*best)->size)) best = pp; }
        b = NULL; if (best) { b = *best; *best = b->next; if (b->size == (16u << 20) && !dl) idle16--; }
        if (!b && !waited && !dl && scr_wait(n)) { waited = 1; goto again; }   // (EglantinePS5, DM_VK_SCRATCH_WAIT_MS: the lock was let go of, so all of it again)
        const int unl = scr_unlocked(); sblk *gone = NULL;
        sblk_trim_to(done, udone, unl ? &gone : NULL);
        if (!b) { static int dl_failed; if (dl && dl_failed) { pthread_mutex_unlock(&g_smu); sblk_free_list(gone); return 0; }   // (no dl type: tried once)
                  const uint64_t a0 = now_ns(); const VkDeviceSize sz = n > std_ ? (n + 0xFFFF) & ~(VkDeviceSize)0xFFFF : std_;
                  if (unl) { pthread_mutex_unlock(&g_smu); sblk_free_list(gone); gone = NULL; }   // (EglantinePS5, DM_VK_SCRATCH_UNLOCKED: the driver's calls without the lock)
                  const int sm = !dl && sz == std_ && VKA_ENV("DM_VK_SCRATCH_SMALL", 1);   // (EglantinePS5)
                  if (sm && a0 < atomic_load_explicit(&g_small_until, memory_order_relaxed)) b = sblk_new_small(n);
                  else { b = sblk_new_(sz, dl);
                         if (!b && sm) { atomic_store_explicit(&g_small_until, now_ns() + 100000000ull, memory_order_relaxed); b = sblk_new_small(n); } }
                  vka_hitch_leaf(VKA_H_SCRATCH, now_ns() - a0, b ? b->size : 0);   // (EglantinePS5: the hitch report)
                  if (!b && dl && vka_mem_type(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT) == UINT32_MAX) dl_failed = 1;
                  if (unl) pthread_mutex_lock(&g_smu); }
        if (gone) { pthread_mutex_unlock(&g_smu); sblk_free_list(gone); pthread_mutex_lock(&g_smu); }   // (a block found idle: the trimmed ones freed without the lock)
        if (!b && !c && scr_retry(n)) { retried = 1; goto again; }   // (EglantinePS5, DM_VK_SCRATCH_RETRY_MS: the lock was let go of, so all of it again)
        if (!b) { pthread_mutex_unlock(&g_smu); if (!dl) vka_scr_none++; if (!c) scr_retry_note(0); return 0; }
        b->used = 0; b->up = c == 1; b->next = g_open[c]; g_open[c] = b; o = 0;
        spare = !dl && n <= (16u << 20) && idle16 <= 0;   // (the next standard miss would allocate)
    }
    b->used = o + n; *out = (vka_span){b->buf, b->ptr + o, o};
    if (c == 1) g_ubytes += n;
    pthread_mutex_unlock(&g_smu);
    if (retried) scr_retry_note(1);
    if (spare) ssp_ask();
    return 1;
}
static void retire(int c, uint64_t value) {
    pthread_mutex_lock(&g_smu);
    while (g_open[c]) { sblk *b = g_open[c]; g_open[c] = b->next; b->fence = value; b->next = g_busy; g_busy = b; }
    sblk *gone = NULL;
    if (c == 1) { g_ubytes = 0; sblk_trim_to(vka_done(), up_done(), scr_unlocked() ? &gone : NULL); }   // (the submission's blocks are trimmed at a miss only: a game that takes more than 16 MiB a frame would make and free them every frame)
    pthread_mutex_unlock(&g_smu);
    sblk_free_list(gone);   // (EglantinePS5, DM_VK_SCRATCH_UNLOCKED: after the lock)
}
void vka_scratch_retire(uint64_t fence) { retire(0, fence); retire(2, fence); }   // (EglantinePS5: class 2, vka_scratch_dl, with it)

// ---------- Upload batches ----------
// The first content of an image the replay makes (its upload from guest memory, or its clear) is recorded into a command buffer of its own, an upload batch, instead of
// the submission being recorded. The batch goes to the queue when its staging passes DM_VK_UPLOAD_BATCH_MB (live, default 64) and always before the replay's next part
// or submission goes (vka_exec.c: chunk, vka_rp_sub_commit), so the queue runs it before every command that uses the image; it ends with a full barrier, whose second
// scope covers every later submission. Its staging retires when the GPU reaches the batch's value on the upload timeline, not at the fence of the submission it was made
// in: one submission that makes hundreds of images (a racing game's version 1.8.0 at boot: 29,000 images, 1.5 GB of staging in one submission) no longer holds all of it.
// When the batches in flight hold more than DM_VK_UPLOAD_INFLIGHT_MB (live, default 256) of staging, the replay thread waits for the oldest. Only a new image is safe here:
// nothing recorded earlier in the submission reads it (a re-upload of a live image stays in the submission, in order with the draws before it). DM_VK_UPLOAD_BATCH=0 (live)
// records first contents into the submission, as before
// Lichii: 128 batch slots (upstream 16). With a batch per 256 ASTC decodes, a racing game's race start made 52 batches in one
// submission (836 images, 196 MB): the replay thread waited 234 ms for slots to come free, the GPU's decodes then ran one after another behind it instead of beside
// the recording. The staging they hold stays capped by DM_VK_UPLOAD_INFLIGHT_MB (vka_up_throttle)
enum { NUP = 128 };
static struct { VkCommandBuffer cb; uint64_t val; } g_ub[NUP];
static VkCommandPool g_upool; static uint64_t g_uval; static int g_ui = -1; static unsigned g_unext;   // g_ui: the open batch's slot (-1: none); replay thread only
static uint64_t g_n_ubatch, g_n_uwait;
// EglantinePS5: the upload batches' steps, cumulative ns: 0 ASTC flush + barrier + end, 1 queue lock wait, 2 vkQueueSubmit, 3 retire, 4 begin (reset + begin), 5 count
static uint64_t g_ufl[6];
// EglantinePS5: GPU time of each upload batch (timestamps at its start and end, read once the upload timeline passes it); logged at most once a second
static struct { VkQueryPool qp; int ok; double tick; PFN_vkCmdWriteTimestamp write; PFN_vkCmdResetQueryPool reset; PFN_vkGetQueryPoolResults get; } UT;
static uint8_t g_ut_rd[128];   // a slot's timestamps written and not yet read
static uint64_t g_ut_n, g_ut_ns, g_ut_first, g_ut_last, g_ut_log;
// EglantinePS5: the GPU time of the batches that decoded ASTC, and the bytes of ASTC blocks they decoded (vka_up_astc_bytes): the conversion's GPU cost a MiB. Such a batch
// holds little else in a burst of new textures (the other first contents are copies); the decoder against the BC encoder is split by EDEN_NX2_ASTC_SKIP (measurement only)
static uint64_t g_up_abytes;   // bytes of ASTC blocks decoded in the open upload batch
static uint64_t g_ut_ab[128];  // a slot's batch's
static uint64_t g_ut_an, g_ut_ans, g_ut_abytes;
static int ut_init(void) {
    if (UT.ok) return UT.ok > 0;
    UT.ok = -1;
    UT.write = (PFN_vkCmdWriteTimestamp)vk.vkGetDeviceProcAddr(V.dev, "vkCmdWriteTimestamp"); UT.reset = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool");
    UT.get = (PFN_vkGetQueryPoolResults)vk.vkGetDeviceProcAddr(V.dev, "vkGetQueryPoolResults");
    PFN_vkCreateQueryPool create = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool");
    VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 * 128};
    if (!UT.write || !UT.reset || !UT.get || !create || create(V.dev, &ci, NULL, &UT.qp) || V.props.limits.timestampPeriod <= 0) return 0;
    UT.tick = V.props.limits.timestampPeriod; UT.ok = 1; return 1;
}
// (EglantinePS5: also with DM_VK_GPU_GROUPS, default 1, for vka_up_gpu_time; the line below only with DM_VK_UPLOAD_GPU_TIME=1)
static int ut_log(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_UPLOAD_GPU_TIME", 0) != 0; return on; }
static int ut_on(void) { static int on = -1; if (on < 0) on = ut_log() || VKA_ENV("DM_VK_GPU_GROUPS", 1) != 0; return on && ut_init(); }
static _Atomic uint64_t g_ut_tot_n, g_ut_tot_ns;   // (EglantinePS5: every batch timed so far, vka_up_gpu_time)
void vka_up_gpu_time(uint64_t *n, uint64_t *ns) { *n = atomic_load(&g_ut_tot_n); *ns = atomic_load(&g_ut_tot_ns); }
static int up_wait(uint64_t v) {   // 1 = the upload timeline reached v
    if (up_done() >= v) return 1;
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_utl, .pValues = &v};
    uint64_t t0 = now_ns(); VkResult r = vk.vkWaitSemaphores(V.dev, &wi, vka_hang_ns());
    { const uint64_t dt = now_ns() - t0; g_n_uwait++; g_uwait_ns += dt; vka_hitch_leaf(VKA_H_UPWAIT, dt, 0); }   // (EglantinePS5: the hitch report, vka.h)
    if (r && !vka_hung()) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VRED("upload batch %llu not done in %.1f s (%d)", (unsigned long long)v, vka_hang_ns() / 1e9, r); }
    return !r || vka_hung();
}
// EglantinePS5: the upload timeline reached v (1), waiting at most timeout_ns
int vka_up_reached(uint64_t v, uint64_t timeout_ns) {
    if (up_done() >= v) return 1;
    VkSemaphore s = g_utl; if (!s || !timeout_ns) return 0;
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &s, .pValues = &v};
    return vk.vkWaitSemaphores(V.dev, &wi, timeout_ns) == VK_SUCCESS || up_done() >= v;
}
int vka_up_on(void) { return VKA_ENV("DM_VK_UPLOAD_BATCH", 1) != 0; }
// EglantinePS5 (DM_VK_PAR): the batches are shared with the second draw instance's worker thread: a recursive lock held from the outermost vka_up_begin to its
// vka_up_end (t_up_depth), and by vka_up_flush (a worker flushes once it recorded a segment, before the encoder sends its part). up_begin_in: the re-open inside it (vka_up_cur, vka_up_point)
static pthread_mutex_t g_upmu; static pthread_once_t g_upmu_once = PTHREAD_ONCE_INIT;
static void upmu_init(void) { pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); pthread_mutex_init(&g_upmu, &a); pthread_mutexattr_destroy(&a); }
_Atomic uint64_t vka_upmu_wait_ns[2];   // (EglantinePS5: time waited for the lock: [0] not a worker (the replay, the encoder), [1] the DM_VK_PAR workers)
extern __thread int vka_t_par_worker;
static void upmu_lock(void) {
    pthread_once(&g_upmu_once, upmu_init);
    if (!pthread_mutex_trylock(&g_upmu)) return;
    const uint64_t a = now_ns();   // (EglantinePS5: the TSC, not clock_gettime: a system call on the PS5, ~0.9 us, twice for every contended lock)
    pthread_mutex_lock(&g_upmu);
    atomic_fetch_add_explicit(&vka_upmu_wait_ns[vka_t_par_worker ? 1 : 0], now_ns() - a, memory_order_relaxed);
}
static void upmu_unlock(void) { pthread_mutex_unlock(&g_upmu); }
static __thread int t_up_depth;
static VkCommandBuffer up_begin_in(void);
VkCommandBuffer vka_up_begin(void) {
    if (t_up_depth++ == 0) upmu_lock();
    VkCommandBuffer cb = up_begin_in();
    if (!cb && --t_up_depth == 0) upmu_unlock();   // (no batch: the caller calls no vka_up_end for it)
    return cb;
}
static VkCommandBuffer up_begin_in(void) {
    if (g_ui < 0) {
        static int failed; if (failed) return VK_NULL_HANDLE;
        if (!g_upool) {
            VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, .queueFamilyIndex = V.qf};
            VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = NUP};
            VkSemaphoreTypeCreateInfo st = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
            VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
            VkCommandBuffer cbs[NUP]; VkCommandPool p = VK_NULL_HANDLE;
            if (vk.vkCreateCommandPool(V.dev, &pi, NULL, &p) || ((ai.commandPool = p), vk.vkAllocateCommandBuffers(V.dev, &ai, cbs)) || vk.vkCreateSemaphore(V.dev, &sci, NULL, &g_utl)) {
                VRED_ONCE("upload batches not set up: first contents are recorded into the submission"); g_utl = VK_NULL_HANDLE; failed = 1; return VK_NULL_HANDLE; }
            for (int i = 0; i < NUP; i++) g_ub[i].cb = cbs[i];
            g_upool = p;
        }
        if (vka_hung()) return VK_NULL_HANDLE;
        unsigned k = g_unext % NUP;   // (the backpressure below keeps them mostly done)
        if (g_ub[k].val && !up_wait(g_ub[k].val)) return VK_NULL_HANDLE;   // (its batch still runs: the caller records into the submission)
        g_unext++;
        uint64_t b0 = now_ns();
        vk.vkResetCommandBuffer(g_ub[k].cb, 0);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VkResult br = vk.vkBeginCommandBuffer(g_ub[k].cb, &bi);
        g_ufl[4] += now_ns() - b0;
        if (!br && ut_on()) { UT.reset(g_ub[k].cb, UT.qp, 2 * k, 2); UT.write(g_ub[k].cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, UT.qp, 2 * k); }
        if (br) return VK_NULL_HANDLE;
        g_ui = (int)k;
    }
    vka_scr_up = 1;
    return g_ub[g_ui].cb;
}
void vka_up_end(void) { vka_scr_up = 0; if (t_up_depth > 0 && --t_up_depth == 0) upmu_unlock(); }
static int is_batch(VkCommandBuffer cb) { for (int i = 0; i < NUP; i++) if (cb && g_ub[i].cb == cb) return 1; return 0; }
int vka_up_is(VkCommandBuffer cb) { return is_batch(cb); }
// ASTC on a device without it, decoded on the GPU by the host (Lichii: nvn_direct_device.astc_to_bc)
int vka_astc_gpu_on(void) { return g_adopt.astc_to_bc != NULL; }
int vka_astc_gpu(VkCommandBuffer cb, const nvn_direct_astc_level *l) { return g_adopt.astc_to_bc && g_adopt.astc_to_bc(g_adopt.astc_context, cb, l); }
static void astc_gpu_flush(VkCommandBuffer cb) { if (g_adopt.astc_flush) g_adopt.astc_flush(g_adopt.astc_context, cb); }   // (the decodes it batches, before the batch ends)
// EglantinePS5: the host's ASTC work so far (nvn_direct_device.astc_stats; zeros without it)
void vka_astc_host_stats(uint64_t o[14]) { for (int i = 0; i < 14; i++) o[i] = 0; if (g_adopt.astc_stats) g_adopt.astc_stats(g_adopt.astc_context, o); }
int vka_astc_opaque(const void *blocks, size_t n) { return g_adopt.astc_opaque && g_adopt.astc_opaque(blocks, n); }   // Lichii: BC1 for opaque ASTC (vka_tex.c astc_bc1)
// Lichii's shader recompiler (nvn_direct_device.shader_translate): a program stage translated, its result given back with vka_shader_translated_free
int vka_shader_translate(const nvn_direct_shader_source *s, nvn_direct_shader *o) {
    if (g_adopt.shader_translate) return g_adopt.shader_translate(g_adopt.shader_context, s, o);
    memset(o, 0, sizeof *o); snprintf(o->error, sizeof o->error, "no shader recompiler"); return 0;
}
void vka_shader_translated_free(nvn_direct_shader *o) { if (g_adopt.shader_free) g_adopt.shader_free(g_adopt.shader_context, o); }
// Lichii: the mesh emulation's helper passes (nvn_direct_device.shader_mesh_helper; vka_draw.c "Mesh emulation")
int vka_mesh_helper_spirv(uint32_t which, uint32_t **words, size_t *count) {
    *words = NULL; *count = 0;
    return g_adopt.shader_mesh_helper && g_adopt.shader_mesh_helper(g_adopt.shader_context, which, words, count);
}
void vka_pipeline_notify(int built) {   // (Lichii: nvn_direct_device.pipeline_building / pipeline_built)
    void (*fn)(void *) = built ? g_adopt.pipeline_built : g_adopt.pipeline_building;
    if (fn) fn(g_adopt.pipeline_context);
}
// Lichii: the driver's own use and budget per heap (VK_EXT_memory_budget), MiB, for the VRAM line
void vka_heap_line(char *o, size_t n) {
    static PFN_vkGetPhysicalDeviceMemoryProperties2 get; if (!get && g_adopt.get_instance_proc_addr) get = (PFN_vkGetPhysicalDeviceMemoryProperties2)g_adopt.get_instance_proc_addr(g_adopt.instance, "vkGetPhysicalDeviceMemoryProperties2");
    if (!n) return; o[0] = 0; if (!get) return;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT}; VkPhysicalDeviceMemoryProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &b};
    get(V.pd, &p); size_t k = 0;
    for (uint32_t i = 0; i < p.memoryProperties.memoryHeapCount && k < n; i++)
        k += (size_t)snprintf(o + k, n - k, "%sheap %u%s %.0f / %.0f", i ? ", " : "", i, (p.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? " (device)" : "",
                              b.heapUsage[i] / 1048576.0, b.heapBudget[i] / 1048576.0);
}
// EglantinePS5: the fullest device-local heap's usage and budget (VK_EXT_memory_budget): 1, or 0 when not known
int vka_device_heap(uint64_t *usage, uint64_t *budget) {
    static PFN_vkGetPhysicalDeviceMemoryProperties2 get; if (!get && g_adopt.get_instance_proc_addr) get = (PFN_vkGetPhysicalDeviceMemoryProperties2)g_adopt.get_instance_proc_addr(g_adopt.instance, "vkGetPhysicalDeviceMemoryProperties2");
    if (!get) return 0;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT}; VkPhysicalDeviceMemoryProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &b};
    get(V.pd, &p); double best = -1;
    for (uint32_t i = 0; i < p.memoryProperties.memoryHeapCount; i++)
        if ((p.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && b.heapBudget[i] && (double)b.heapUsage[i] / (double)b.heapBudget[i] > best) {
            best = (double)b.heapUsage[i] / (double)b.heapBudget[i]; *usage = b.heapUsage[i]; *budget = b.heapBudget[i]; }
    return best >= 0;
}
static _Atomic uint64_t g_mb_ns, g_mb_n, g_mb_max;
int vka_mem_budget(uint64_t *usage, uint64_t *budget) {   // the host's device-local use and budget (Lichii: nvn_direct_device.memory_usage / memory_budget); 0 = no budget
    // EglantinePS5: the look timed on the replay thread (its line every 600 presents, vka_worker.c). On the console it reads the shared memory pool's free space,
    // which the port keeps looked at by a thread of its own (headless/performance.cpp, EDEN_MEMORY_REFRESH_ASYNC): before, this call made the kernel's query itself
    // (at most every 100 ms) and stood in it for 955 and 965 ms in one race minute while the console's storage was busy
    const uint64_t t0 = vka_hitch_rp ? now_ns() : 0;
    int have = 0;
    if (g_adopt.memory_budget && g_adopt.memory_usage && (*budget = g_adopt.memory_budget(g_adopt.memory_context))) { *usage = g_adopt.memory_usage(g_adopt.memory_context); have = 1; }
    if (t0) {
        const uint64_t d = now_ns() - t0;
        atomic_fetch_add_explicit(&g_mb_ns, d, memory_order_relaxed); atomic_fetch_add_explicit(&g_mb_n, 1, memory_order_relaxed);
        if (d > atomic_load_explicit(&g_mb_max, memory_order_relaxed)) atomic_store_explicit(&g_mb_max, d, memory_order_relaxed);
    }
    return have;
}
void vka_mem_budget_take(uint64_t out[3]) {   // (the replay thread's looks since the last call: their count, time and the slowest, ns)
    out[0] = atomic_exchange_explicit(&g_mb_n, 0, memory_order_relaxed); out[1] = atomic_exchange_explicit(&g_mb_ns, 0, memory_order_relaxed); out[2] = atomic_exchange_explicit(&g_mb_max, 0, memory_order_relaxed);
}
// No batch can be begun (a slot's batch still runs after the hang time): the upload goes on in the submission being recorded, with its staging (the batch before it was sent,
// so its image's first barrier and copies come before; an upload stopped half-way would leave a tracked image with part of its content for good)
// (EglantinePS5, DM_VK_TEX_ASYNC: none on the replay thread's idle uploads, vka_up_nofall, between jobs: no submission is being recorded there; NULL, as after a hang)
_Thread_local int vka_up_nofall;
static VkCommandBuffer up_fallback(void) { vka_scr_up = 0; return vka_up_nofall ? VK_NULL_HANDLE : vka_rp_cb(); }
VkCommandBuffer vka_up_cur(VkCommandBuffer cb) {   // the open batch when cb was one (vka_up_point may have sent it), else cb
    if (!is_batch(cb)) return cb;
    if (g_ui >= 0) return g_ub[g_ui].cb;
    VkCommandBuffer n = up_begin_in(); return n ? n : up_fallback();
}
// Lichii: an upload batch also goes to the queue after 256 ASTC decodes. With batches of
// thousands of small decodes (a racing game's boot: a decode, an encode and a copy per mip level, most of them tiny) the NVIDIA driver kept ~2.9 GiB of video memory
// outside every memory heap (NVML counts it, VK_EXT_memory_budget does not), and it stayed: 32 or 256 decodes a batch keep it near 0 at the same boot time;
// a submission per level does too but boots half as fast. Lichii's own texture cache runs the same shaders in small submissions and kept ~0.3 GiB
static unsigned g_up_decodes;   // ASTC decodes recorded into the open upload batch (vka_up_decoded)
void vka_up_decoded(void) { g_up_decodes++; }
void vka_up_astc_bytes(uint64_t n) { g_up_abytes += n; }   // (by the thread that records into the open batch, as vka_up_decoded)
VkCommandBuffer vka_up_point(VkCommandBuffer cb) {
    if (g_ui < 0 || cb != g_ub[g_ui].cb) return cb;
    pthread_mutex_lock(&g_smu); VkDeviceSize n = g_ubytes; pthread_mutex_unlock(&g_smu);
    double mb = VKA_ENVF("DM_VK_UPLOAD_BATCH_MB", 64.0);
    if (vka_pool_short()) { const double tm = VKA_ENVF("DM_VK_UPLOAD_BATCH_TIGHT_MB", 32.0); if (tm > 0 && tm < mb) mb = tm; }   // (EglantinePS5: the pool short, vka_up_throttle)
    // EglantinePS5: DM_VK_UPLOAD_BATCH_DECODES (live, default 256): the ASTC decodes a batch takes before it goes to the queue
    if ((double)n < mb * 1048576.0 && g_up_decodes < (unsigned)VKA_ENV("DM_VK_UPLOAD_BATCH_DECODES", 256)) return cb;
    vka_up_flush();
    VkCommandBuffer nb = up_begin_in(); return nb ? nb : up_fallback();
}
// EglantinePS5 (DM_VK_UPLOAD_RETRY, vka_tex.c up_bands): no memory for more staging: the open batch sent and every batch waited for, so that their blocks can be taken again
int vka_up_drain(VkCommandBuffer *cb) {
    if (g_ui < 0 || *cb != g_ub[g_ui].cb) return 0;
    vka_up_flush();
    const int ok = up_wait(g_uval) && !vka_hung();
    VkCommandBuffer nb = up_begin_in(); *cb = nb ? nb : up_fallback();
    return ok && nb;
}
// EglantinePS5 (DM_VK_TEX_PREP, vka_tex.c vka_tex_prep_ids): what a draw's new textures are about to put into the open batch (bytes of staging, ASTC decodes)
// fits under vka_up_point's budgets (1), with the batch sent first and the next one begun when it holds something and they would pass them: the textures
// prestaged together are then recorded into one batch (a span is read only in the batch it was taken in). 0: not even an empty batch takes them, or no batch.
// Caller holds the batch (vka_up_begin), which stays held (the open one may be another after the call)
static void up_flush_in(void);
int vka_up_room(uint64_t bytes, unsigned decodes) {
    if (g_ui < 0) return 0;
    const double mb = VKA_ENVF("DM_VK_UPLOAD_BATCH_MB", 64.0) * 1048576.0; const unsigned dmax = (unsigned)VKA_ENV("DM_VK_UPLOAD_BATCH_DECODES", 256);
    if ((double)bytes >= mb || decodes >= dmax) return 0;
    pthread_mutex_lock(&g_smu); const VkDeviceSize n = g_ubytes; pthread_mutex_unlock(&g_smu);
    if ((double)(n + bytes) < mb && g_up_decodes + decodes < dmax) return 1;
    up_flush_in();
    return up_begin_in() != VK_NULL_HANDLE;
}
void vka_up_steps(uint64_t o[6]) { for (int i = 0; i < 6; i++) o[i] = g_ufl[i]; }
static void up_flush_in(void);
void vka_up_flush(void) { upmu_lock(); up_flush_in(); upmu_unlock(); }
static void up_flush_in(void) {
    if (g_ui < 0) return;
    vka_tex_jobs_finish();   // (EglantinePS5, DM_VK_UPLOAD_DEFER: the only place a batch is ended and submitted: its staging holds every byte its copies read)
    g_up_decodes = 0;
    const uint64_t abytes = g_up_abytes; g_up_abytes = 0;
    unsigned k = (unsigned)g_ui; g_ui = -1;
    VkCommandBuffer cb = g_ub[k].cb;
    uint64_t f0 = now_ns();
    astc_gpu_flush(cb);
    vka_barrier(cb);   // everything the batch wrote, for every later submission on the queue
    if (ut_on()) { UT.write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, UT.qp, 2 * k + 1); g_ut_rd[k] = 1; g_ut_ab[k] = abytes; }
    VkResult r = vk.vkEndCommandBuffer(cb);
    uint64_t f1 = now_ns(), f2 = f1, f3 = f1; g_ufl[0] += f1 - f0; g_ufl[5]++;
    uint64_t v = ++g_uval;
    VkSemaphore ws[1]; uint64_t wv[1]; VkPipelineStageFlags wst[1]; uint32_t nw = 0;   // the sparse binds queued before it (vks_queue_locked)
    VkTimelineSemaphoreSubmitInfo ti = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &v};
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &ti, .commandBufferCount = 1, .pCommandBuffers = &cb, .signalSemaphoreCount = 1, .pSignalSemaphores = &g_utl};
    vka_qlock();
    f2 = now_ns(); g_ufl[1] += f2 - f1;
    if (!r) {
        vks_queue_locked(&nw, ws, wv, wst);
        ti.waitSemaphoreValueCount = nw; ti.pWaitSemaphoreValues = wv; si.waitSemaphoreCount = nw; si.pWaitSemaphores = ws; si.pWaitDstStageMask = wst;
        const uint64_t s0 = now_ns();
        for (int i = 0; i < 100; i++) { r = vka_hung() ? VK_ERROR_DEVICE_LOST : vk.vkQueueSubmit(V.q, 1, &si, VK_NULL_HANDLE); if (r != VK_ERROR_OUT_OF_HOST_MEMORY && r != VK_ERROR_OUT_OF_DEVICE_MEMORY) break; usleep(10000); }   // (EglantinePS5: short of memory: asked again for 1 s)
        vka_submit_slow("an upload batch", now_ns() - s0, -1, 1, nw);
        g_uval_pub = v;
    }
    vka_qunlock();
    f3 = now_ns(); g_ufl[2] += f3 - f2;
    // Nothing on the GPU will signal it: the host does, so later batches and the slot are not held; only once the batch before it is done (a host signal must be below
    // every value still pending on the queue)
    if (r && !vka_hung() && (v == 1 || up_wait(v - 1))) { VkSemaphoreSignalInfo ss = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = g_utl, .value = v}; vk.vkSignalSemaphore(V.dev, &ss); }
    if (r) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("upload batch %llu: %d (its images keep what they held)", (unsigned long long)v, r); }
    g_ub[k].val = v; g_n_ubatch++;
    retire(1, v);
    if (ut_on()) {   // the done batches' timestamps
        uint64_t d = up_done();
        for (int i = 0; i < NUP; i++) if (g_ut_rd[i] && g_ub[i].val <= d) {
            uint64_t ts[2]; g_ut_rd[i] = 0;
            if (UT.get(V.dev, UT.qp, 2 * i, 2, sizeof ts, ts, sizeof ts[0], VK_QUERY_RESULT_64_BIT)) continue;
            const uint64_t tns = (uint64_t)((ts[1] - ts[0]) * UT.tick);
            g_ut_n++; g_ut_ns += tns; atomic_fetch_add(&g_ut_tot_n, 1); atomic_fetch_add(&g_ut_tot_ns, tns);
            if (g_ut_ab[i]) { g_ut_an++; g_ut_ans += tns; g_ut_abytes += g_ut_ab[i]; }
            if (!g_ut_first || ts[0] < g_ut_first) g_ut_first = ts[0]; if (ts[1] > g_ut_last) g_ut_last = ts[1];
        }
        uint64_t now = now_ns();
        if (g_ut_n && now - g_ut_log > 1000000000ull) {
            if (ut_log()) VLOG("upload batches on the GPU: %llu done, %.1f ms of GPU time, first start to last end %.1f ms; %llu of them decoded ASTC: %.1f MiB of ASTC blocks, %.1f ms of GPU time (%.2f ms a MiB)",
                 (unsigned long long)g_ut_n, g_ut_ns / 1e6, (g_ut_last - g_ut_first) * UT.tick / 1e6, (unsigned long long)g_ut_an, g_ut_abytes / 1048576.0, g_ut_ans / 1e6,
                 g_ut_abytes ? (g_ut_ans / 1e6) / (g_ut_abytes / 1048576.0) : 0.0);
            g_ut_n = g_ut_ns = g_ut_first = g_ut_last = 0; g_ut_log = now;
            g_ut_an = g_ut_ans = g_ut_abytes = 0;
        }
    }
    g_ufl[3] += now_ns() - f3;
}
// Backpressure: the batches in flight hold at most DM_VK_UPLOAD_INFLIGHT_MB of staging (the oldest is waited for; the GPU runs them in queue order). Called where the
// replay thread holds no lock (vka_tex_get after the table lock, chunk, the commit): the present and other threads that take the image table do not wait for the GPU
// EglantinePS5 (DM_VK_UPLOAD_INFLIGHT_TIGHT_MB, live, default 64; 0: as before): while the pool is short (vka_pool_short: under DM_VK_SHRINK_POOL_MIB free), the batches
// in flight hold at most that much staging, and a batch goes to the queue at DM_VK_UPLOAD_BATCH_TIGHT_MB (32) instead of DM_VK_UPLOAD_BATCH_MB; idle scratch blocks
// beyond DM_VK_SCRATCH_IDLE_TIGHT_MB (16) are freed (sblk_trim). An adventure game's first forest village frame (run 3, 1,279 MiB uploaded in one 3.5 s frame) held
// 241 -> 426 MiB of scratch in its last half second, as the pool ran out and the system killed the process; the replay thread now waits for the GPU's decodes instead
void vka_up_throttle(void) {
    if (!g_utl) return;
    double cap = VKA_ENVF("DM_VK_UPLOAD_INFLIGHT_MB", 256.0) * 1048576.0;
    if (vka_pool_short()) { const double tc = VKA_ENVF("DM_VK_UPLOAD_INFLIGHT_TIGHT_MB", 64.0) * 1048576.0; if (tc > 0 && tc < cap) cap = tc; }
    for (;;) {
        uint64_t udone = up_done(), oldest = UINT64_MAX; VkDeviceSize fl = 0;
        pthread_mutex_lock(&g_smu);
        for (sblk *b = g_busy; b; b = b->next) if (b->up && b->fence > udone) { fl += b->size; if (b->fence < oldest) oldest = b->fence; }
        pthread_mutex_unlock(&g_smu);
        if ((double)fl <= cap || oldest == UINT64_MAX || !up_wait(oldest)) break;
    }
}
uint64_t vka_up_batches(void) { return g_n_ubatch; }
// EglantinePS5 (DM_VK_ASTC_ASYNC): the value the open batch signals on the upload timeline when it is done, or the next batch's when none is open: what a caller
// recorded into the open batch before this call is on the GPU once vka_up_reached says so of it (a batch sent in between only makes the answer later)
int vka_up_open(void) { upmu_lock(); const int o = g_ui >= 0; upmu_unlock(); return o; }   // (EglantinePS5, DM_VK_REL_EARLY)
uint64_t vka_up_next(void) { upmu_lock(); const uint64_t v = g_uval + 1; upmu_unlock(); return v; }
void vka_up_stats(uint64_t *batches, uint64_t *waits, double *wait_ms) { if (batches) *batches = g_n_ubatch; if (waits) *waits = g_n_uwait; if (wait_ms) *wait_ms = g_uwait_ns / 1e6; }

// ---------- Lichii: the teardown ----------
// nvn_direct_destroy, once every thread of the replay has left (nvn_direct_park) and the device is idle: every Vulkan object the replay made, its imports and views of
// guest memory and its host memory go, so the next game starts on a device and a process without them. The work deferred to fences (vka_after) runs first: it gives
// back images and pool memory. Each file destroys its own (the images before their memory blocks, the pipelines before their layouts and modules)
void vka_tex_destroy(void); void vka_imem_destroy(void); void vks_destroy(void); void vka_pso_destroy(void); void vka_shader_destroy(void); void vka_rc_destroy(void);
void vka_exec_destroy(void); void vka_draw_destroy(void); void vka_enc_destroy(void); void vka_mem_destroy(void); void vka_capture_destroy(void); void vka_ctl_destroy(void);
void vka_dlss_destroy(void); void vka_nan_destroy(void); void vka_gprof_destroy(void); void nvn_present_destroy(void); void vka_census_line(void);
void vka_destroy(void) {
    atomic_store(&g_hung, 0);   // (the GPU is idle: what a hang or the stop kept from being freed goes now, and what is deferred from now on runs at once)
    pthread_mutex_lock(&g_fmu); g_device_idle = 1; after_rec *run = g_after; g_after = NULL; __atomic_store_n(&g_done, g_fence, __ATOMIC_RELEASE); pthread_mutex_unlock(&g_fmu);
    while (run) { after_rec *a = run; run = a->next; a->fn(a->arg); free(a); }
    nvn_present_destroy();
    vka_capture_destroy(); vka_ctl_destroy(); vka_dlss_destroy(); vka_nan_destroy(); vka_gprof_destroy();
    vka_exec_destroy(); vka_draw_destroy(); { void vka_draw_destroy_i1(void), vka_draw_destroy_i2(void), vka_draw_destroy_i3(void), vka_draw_destroy_i4(void); vka_draw_destroy_i1(); vka_draw_destroy_i2(); vka_draw_destroy_i3(); vka_draw_destroy_i4(); } vka_enc_destroy();
    vka_pso_destroy(); vka_rc_destroy(); vka_shader_destroy();
    vka_test_ballast(1);   // (EglantinePS5: DM_VK_TEST_BALLAST_MIB's pieces)
    vka_tex_destroy(); vka_imem_destroy(); vks_destroy();
    vka_mem_destroy();
    for (sblk *l[4] = {g_open[0], g_open[1], g_open[2], g_busy}, **p = l; p < l + 4; p++)
        for (sblk *b = *p, *n; b; b = n) { n = b->next; vk.vkUnmapMemory(V.dev, b->mem); vk.vkDestroyBuffer(V.dev, b->buf, NULL); vk.vkFreeMemory(V.dev, b->mem, NULL); free(b); }
    if (g_upool) vk.vkDestroyCommandPool(V.dev, g_upool, NULL);
    if (g_utl) vk.vkDestroySemaphore(V.dev, g_utl, NULL);
    for (int i = 0; i < NVN_DIRECT_MAX_QUEUES; i++) if (V.qtl[i]) vk.vkDestroySemaphore(V.dev, V.qtl[i], NULL);
    vk.vkDestroySemaphore(V.dev, V.tl, NULL);
    vka_census_line();
    free((void *)g_adopt.extensions);
    __atomic_store_n(&g_state, -1, __ATOMIC_RELEASE);
}
#endif

#if defined(__ANDROID__)
// DM_VK_GPU_FLOOR=s (live; default 100): the queue's GPU clock floor through VK_QCOM_queue_perf_hint, s % of the highest clock (100: the highest; 0: the driver's default
// governor). The GPU's governor follows its busy time, and the replay keeps the GPU idle while it records the start of a frame, so it clocks down: the same replayed level
// frame took 21-28 ms of GPU time with the clock up and 93-99 ms after two seconds of idle GPU (Adreno 840), and in the live level the GPU finished 23-33 ms after the
// recording at the default governor, 6-10 ms with the floor at 100 (with DM_VK_CHUNK_PASS). The game's frame-rate controller measures frame start to GPU end, so that tail
// decides between its 20 and 30 fps: in one live session (CPU capped at 2.23 GHz) 85 % of the frames at 30 fps with the floor at 100, 0-16 % at 70 or with the
// driver's governor. The cost is power while a frame's GPU work runs; a lower floor or 0 gives it back
// A hint is the queue's state until changed; the kernel takes the highest of all queues' floors
// DM_VK_GPU_FLOOR_AUTO=1 (live; default 0 = the fixed floor): the floor follows what the frame needs, between 0 and DM_VK_GPU_FLOOR. Each frame's span from the start of the replay's
// recording of its first submission to the GPU end of its last (vka_exec.c, vka_floor_span: recording plus the GPU tail) is held against the period the frame aims at: the game's present period, at most
// 33.3 ms (so a game held at 20 fps by the GPU end still aims at 30). Over the last 30 frames: the 90th percentile within 2 ms of the period raises the floor a step (within
// 0.5 ms: to DM_VK_GPU_FLOOR at once); more than 5 ms below it (DM_VK_GPU_FLOOR_LO; raise: DM_VK_GPU_FLOOR_HI, 2 ms) for 60 frames since the last change lowers it a step. Steps of 25 %
enum { FSPAN = 64 };
static _Atomic uint64_t g_fspan[FSPAN], g_fspan_f[FSPAN];   // per frame (mod FSPAN): its span in ns, and which frame it is
static uint64_t g_floor_frames[5];                            // frames at each step (statistics)
static double g_p90_sum; static uint64_t g_p90_n;
extern _Atomic int64_t vka_period_ns;
void vka_floor_span(uint64_t frame, uint64_t ns) {           // the completion thread: a submission of frame ended ns after the frame began
    unsigned k = frame % FSPAN;
    if (atomic_load(&g_fspan_f[k]) != frame) { atomic_store(&g_fspan[k], 0); atomic_store(&g_fspan_f[k], frame); }
    if (ns > atomic_load(&g_fspan[k])) atomic_store(&g_fspan[k], ns);
}
uint64_t vka_floor_span_of(uint64_t frame) { unsigned k = frame % FSPAN; return atomic_load(&g_fspan_f[k]) == frame ? atomic_load(&g_fspan[k]) : 0; }   // 0 = not in (vka_perf.c DM_VK_ADPF_SPAN)
static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static int floor_auto(int top, uint64_t f) {
    static int cur = -1; static uint64_t last_f, changed_f;
    if (cur < 0 || cur > top) cur = top;
    if (f == last_f) return cur;
    last_f = f;
    uint64_t v[30]; int n = 0;
    for (uint64_t g = f > 3 ? f - 3 : 0; g > 0 && g + 34 > f && n < 30; g--) { unsigned k = g % FSPAN; if (atomic_load(&g_fspan_f[k]) == g && atomic_load(&g_fspan[k])) v[n++] = atomic_load(&g_fspan[k]); }
    if (n < 20) return cur;
    qsort(v, n, sizeof *v, cmp_u64);
    double p90 = v[n * 9 / 10] / 1e6, per = atomic_load_explicit(&vka_period_ns, memory_order_relaxed) / 1e6;
    if (per <= 0 || per > 33.4) per = 33.34;
    int was = cur;
    g_p90_sum += p90; g_p90_n++;
    double hi = VKA_ENVF("DM_VK_GPU_FLOOR_HI", 2.0), lo = VKA_ENVF("DM_VK_GPU_FLOOR_LO", 5.0);   // ms below the period: raise above per - hi, lower below per - lo
    // A step down that has to be taken back within 60 frames is not tried again for a while (300 frames, doubling up to 4,800 each time it fails again): on the Adreno
    // 840 a floor of 75 instead of 100 added 5-15 ms to the level's span at once, and the controller went up and down every few frames
    static uint64_t hold_until, backoff = 300, lowered_f;
    if (p90 > per - 0.5) cur = top;
    else if (p90 > per - hi) cur = cur + 25 > top ? top : cur + 25;
    else if (p90 < per - lo && f - changed_f >= 60 && f >= hold_until) { cur = cur - 25 < 0 ? 0 : cur - 25; lowered_f = f; }
    if (cur > was && lowered_f && f - lowered_f < 60) { hold_until = f + backoff; backoff = backoff * 2 > 4800 ? 4800 : backoff * 2; lowered_f = 0; }
    if (lowered_f && f - lowered_f > 600) { backoff = 300; lowered_f = 0; }   // a step down that held
    if (cur != was) { changed_f = f; if (VKA_ENV("DM_VK_GPU_FLOOR_LOG", 0)) VLOG("GPU clock floor %d -> %d %%: frame %llu, span p90 %.1f ms of %.1f", was, cur, (unsigned long long)f, p90, per); }
    g_floor_frames[cur / 25 < 5 ? cur / 25 : 4]++;
    return cur;
}
void vka_floor_stats(char *b, size_t n) {   // the replay statistics: frames at each floor step since the last call
    uint64_t t = 0; for (int i = 0; i < 5; i++) t += g_floor_frames[i];
    if (!t) { if (n) b[0] = 0; return; }
    snprintf(b, n, "GPU clock floor (auto): frames at 0/25/50/75/100 %%: %.0f/%.0f/%.0f/%.0f/%.0f %%; recording start to GPU end p90 %.1f ms on average", 100.0 * g_floor_frames[0] / t, 100.0 * g_floor_frames[1] / t, 100.0 * g_floor_frames[2] / t,
             100.0 * g_floor_frames[3] / t, 100.0 * g_floor_frames[4] / t, g_p90_n ? g_p90_sum / g_p90_n : 0.0);
    g_p90_sum = 0; g_p90_n = 0;
    memset(g_floor_frames, 0, sizeof g_floor_frames);
}
static _Atomic int g_tail_n;   // DM_VK_GPU_FLOOR_AUTO=2: submissions with draws counted at their commit and not yet completed
// The queue's hint (any thread: the replay's, the completion thread's). tail: the floor is s while a counted submission is pending, else 0, decided under the queue lock, so
// a commit and a completion racing cannot apply their floors in the wrong order (before 2026-11-03 a completion's 0 could land after the next commit's floor)
static void floor_set_(int s, int tail) {
    static _Atomic int cur = -1;
    if (!tail && atomic_load(&cur) == s) return;
    vka_qlock();
    if (tail) s = atomic_load(&g_tail_n) > 0 ? s : 0;
    if (atomic_load(&cur) == s) { vka_qunlock(); return; }
    struct { VkStructureType sType; void *pNext; uint32_t type, scale; } h = {(VkStructureType)1000302000, NULL, s >= 100 ? 2u : s > 0 ? 3u : 0u, s > 0 && s < 100 ? (uint32_t)s : 0u};
    VkResult r = ((VkResult (*)(VkQueue, const void *))V.perf_hint)(V.q, &h);
    int was = atomic_exchange(&cur, s);
    vka_qunlock();
    if (was < 0 || VKA_ENV("DM_VK_GPU_FLOOR_LOG", 0) > 1) VLOG("GPU clock floor: %d %% (%s): %d", s, s >= 100 ? "highest" : s ? "scaled" : "default governor", r);
}
// DM_VK_GPU_FLOOR_AUTO=2: the floor only for the tail. The driver's governor keeps the clock while the frame is recorded (its parts reach the GPU as fast as they are
// recorded, so a faster GPU only waits longer); when a submission with draws is handed to the queue the floor goes to DM_VK_GPU_FLOOR, and back to the governor once
// every such submission handed over has completed. A submission is counted when its span op is posted (vka_floor_tail_add) and the count is given back by that op on
// completion, so the two always pair: before 2026-11-03 every completed submission with draws took one off, also those committed before a live switch to mode 2 or whose
// end failed, and the floor could drop with a counted submission still on the GPU
static int floor_mode(void) { return V.perf_hint ? VKA_ENV("DM_VK_GPU_FLOOR_AUTO", 0) : -1; }
static int floor_top(void) { int s = VKA_ENV("DM_VK_GPU_FLOOR", 100); return s < 0 ? 0 : s > 100 ? 100 : s; }
int vka_floor_tail_add(void) { if (floor_mode() != 2) return 0; atomic_fetch_add(&g_tail_n, 1); return 1; }   // vka_exec.c, a submission with draws: 1 = counted
void vka_floor_commit(int counted) { if (counted) floor_set_(floor_top(), 1); }   // before that submission is handed to the queue
void vka_floor_done(int counted) {     // the completion thread, that submission done
    if (!counted) return;
    atomic_fetch_sub(&g_tail_n, 1);
    if (floor_mode() == 2) floor_set_(floor_top(), 1);
}
void vka_gpu_floor(void) {
    int mode = floor_mode(); if (mode < 0 || mode == 2) return;
    int s = VKA_ENV("DM_VK_GPU_FLOOR", 100); if (s < 0) s = 0; if (s > 100) s = 100;
    uint64_t vka_frame(void);
    if (mode == 1) s = floor_auto(s, vka_frame());
    floor_set_(s, 0);
}
#endif
