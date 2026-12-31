// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Lichii: NVN2's DLSS evaluation (OP_DLSS, hle_nvn.c nvnCommandBufferEvaluateDlss) on a host without NVIDIA's network.
// EglantinePS5: temporal (DM_VK_DLSS_TEMPORAL, live, default 1): host_shaders/temporal_upscale.frag, the filter the GPU emulation's renderer draws in
// place of a game's network: this frame's samples where the jitter put them, gathered with the last output, which is moved along the game's motion
// vectors and clipped to this frame's neighbourhood. Each network has its own last output (g_hist). It needs motion vectors of a float format that do
// not hold the jitter. Else, and with 0, spatial: the input colour's subrectangle is drawn into the output's with bilinear filtering, each output
// pixel sampled where the jitter put it: input texel k sampled the scene at k + 0.5 - jitter (the sign temporal_upscale.frag measured on a tactics game),
// so the output pixel at input position p reads the input at p + jitter, clamped to the subrectangle's texel centres. Without a
// colour attachment, a draw pipeline or push descriptors: a blit of the subrectangles, without the jitter
#if defined(__ANDROID__)
#include "vka.h"
#include "vka_present_rot.h"
#include "vka_dlss_spv.h"
#include "video_core/host_shaders/full_screen_triangle_vert_spv.h"
#include "video_core/host_shaders/temporal_upscale_frag_spv.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { NPIPE = 8 };
static struct { VkFormat f; int temporal; VkPipeline p; } g_pipe[NPIPE]; static int g_npipe;
static VkPipelineLayout g_lay; static VkDescriptorSetLayout g_dsl; static VkShaderModule g_vs, g_fs; static VkSampler g_samp;
// The temporal upscale's own: colour, motion vectors and history sampled by texel coordinates (g_tsamp), the next history stored
static VkPipelineLayout g_tlay; static VkDescriptorSetLayout g_tdsl; static VkShaderModule g_tvs, g_tfs; static VkSampler g_tsamp;
// full_screen_triangle.vert's push constants, then temporal_upscale.frag's
typedef struct {
    float tex_scale[2], tex_offset[2], jitter[2], motion_scale[2];
    float weight, kernel, clip, clip_motion, kernel_motion, steady;
    int32_t render[2], in_base[2], mv_base[2], mv_size[2], out_base[2];
} tpush;
_Static_assert(sizeof(tpush) == 96, "temporal_upscale.frag's push constants");

static int ready(void) {
    static int st; if (st) return st > 0;
    st = -1;
    if (!V.push_desc) return 0;
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 1, .pBindings = &b};
    VkPushConstantRange pc[2] = {{VK_SHADER_STAGE_VERTEX_BIT, 0, 6 * sizeof(float)}, {VK_SHADER_STAGE_FRAGMENT_BIT, 32, 4 * sizeof(float)}};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &g_dsl, .pushConstantRangeCount = 2, .pPushConstantRanges = pc};
    VkShaderModuleCreateInfo mv = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_rot_vert, .pCode = vka_rot_vert};
    VkShaderModuleCreateInfo mf = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_dlss_frag, .pCode = vka_dlss_frag};
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkResult r;
    if ((r = vk.vkCreateDescriptorSetLayout(V.dev, &dl, NULL, &g_dsl)) || (r = vk.vkCreatePipelineLayout(V.dev, &li, NULL, &g_lay)) || (r = vk.vkCreateShaderModule(V.dev, &mv, NULL, &g_vs)) ||
        (r = vk.vkCreateShaderModule(V.dev, &mf, NULL, &g_fs)) || (r = vk.vkCreateSampler(V.dev, &si, NULL, &g_samp))) { VRED("DLSS upscale: layout / shaders / sampler %d: blits instead", r); return 0; }
    st = 1; return 1;
}
static int temporal_ready(void) {
    static int st; if (st) return st > 0;
    st = -1;
    if (!V.push_desc) return 0;
    VkDescriptorSetLayoutBinding b[4];
    for (uint32_t i = 0; i < 4; i++)
        b[i] = (VkDescriptorSetLayoutBinding){i, i == 3 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 4, .pBindings = b};
    VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(tpush)};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &g_tdsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
    VkShaderModuleCreateInfo mv = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof FULL_SCREEN_TRIANGLE_VERT_SPV, .pCode = FULL_SCREEN_TRIANGLE_VERT_SPV};
    VkShaderModuleCreateInfo mf = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof TEMPORAL_UPSCALE_FRAG_SPV, .pCode = TEMPORAL_UPSCALE_FRAG_SPV};
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .unnormalizedCoordinates = VK_TRUE};
    VkResult r;
    if ((r = vk.vkCreateDescriptorSetLayout(V.dev, &dl, NULL, &g_tdsl)) || (r = vk.vkCreatePipelineLayout(V.dev, &li, NULL, &g_tlay)) || (r = vk.vkCreateShaderModule(V.dev, &mv, NULL, &g_tvs)) ||
        (r = vk.vkCreateShaderModule(V.dev, &mf, NULL, &g_tfs)) || (r = vk.vkCreateSampler(V.dev, &si, NULL, &g_tsamp))) { VRED("DLSS temporal upscale: layout / shaders / sampler %d", r); return 0; }
    st = 1; return 1;
}
static VkPipeline pipeline(VkFormat f, int temporal) {
    for (int i = 0; i < g_npipe; i++) if (g_pipe[i].f == f && g_pipe[i].temporal == temporal) return g_pipe[i].p;
    if (g_npipe == NPIPE) return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = temporal ? g_tvs : g_vs, .pName = "main"},
                                             {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = temporal ? g_tfs : g_fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo dss = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xf};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &f};
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rci, .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &dss, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = temporal ? g_tlay : g_lay};
    VkPipeline p = VK_NULL_HANDLE; VkResult r = vk.vkCreateGraphicsPipelines(V.dev, VK_NULL_HANDLE, 1, &gi, NULL, &p);
    if (r) { p = VK_NULL_HANDLE; VRED("DLSS %s upscale pipeline (format %d): %d", temporal ? "temporal" : "spatial", f, r); }   // (kept as none: not tried again)
    g_pipe[g_npipe++] = (typeof(g_pipe[0])){f, temporal, p};
    return p;
}
// A texture's level and layer (its view's) as level / layer of its image, and the format the view reads it in
static int view_of(vka_img *im, const tex_t *t, const view_t *v, int has_v, uint32_t *lv, uint32_t *layer, vka_fmt *f) {
    *lv = has_v && v->set_levels ? v->base_level : 0; *layer = has_v && v->set_layers ? v->min_layer : 0;
    return vka_img_lv(im, lv) && *layer < im->layers && vka_fmt_of(has_v && v->set_format ? v->format : t->d.format, f);
}
// ---------- EglantinePS5: the histories ----------
// A network's last output, without what the game draws into its output texture afterwards, and the image the next one is stored in: a pair at the
// output's size, in half floats (in the output's own B10G11R11 a frame's small share of the blend rounds away). Alpha: how
// lately the pixel changed, and its motion. Always in the GENERAL layout
// A network evaluated more than once in a submission has a pair for each evaluation, by its number there (nth): a split screen's views do not mix.
// Memory: 8 bytes a pixel and image, 59 MB a pair at 2560x1440, from the renderer's image memory and in its counts (vka_imgmem.c)
typedef struct { VkImage img[2]; VkImageView view[2]; vka_imem m[2]; } hpair;
typedef struct {
    uint64_t net, sub, ns;       // sub, ns: the submission and the time of its last evaluation
    uint32_t nth, w, h; int cur; // cur: the image that holds the last output
    int valid;                   // the last output is there
    hpair *p;                    // NULL: no memory for it at ns
} hist;
enum { NHIST = 4 };
#define HIST_IDLE_NS 5000000000ull    // another network's pair is let go once unused for this long
#define HIST_RETRY_NS 1000000000ull   // after a refusal, no memory is asked for before this time
#define HIST_GAP_NS 250000000ull      // evaluations further apart than this do not show one motion: a menu, a load
static hist g_hist[NHIST]; static pthread_mutex_t g_hmu = PTHREAD_MUTEX_INITIALIZER;   // (a game thread lets go of a network's, the replay thread uses them)

static void hpair_free(void *a) {
    hpair *p = a;
    for (int i = 0; i < 2; i++) {
        if (p->view[i]) vk.vkDestroyImageView(V.dev, p->view[i], NULL);
        if (p->img[i]) vk.vkDestroyImage(V.dev, p->img[i], NULL);
        vka_imem_free(&p->m[i]);
    }
    free(p);
}
static hpair *hpair_make(uint32_t w, uint32_t h, VkCommandBuffer cb) {
    hpair *p = calloc(1, sizeof *p); if (!p) return NULL;
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT};
    for (int i = 0; i < 2; i++) {
        VkMemoryRequirements mr; VkResult r = vk.vkCreateImage(V.dev, &ii, NULL, &p->img[i]);
        if (r) p->img[i] = VK_NULL_HANDLE;
        else {
            vk.vkGetImageMemoryRequirements(V.dev, p->img[i], &mr);
            const uint32_t t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
            VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = p->img[i], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ii.format,
                                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            r = t == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vka_imem_bind(p->img[i], t, &mr, &p->m[i]);
            if (!r && (r = vk.vkCreateImageView(V.dev, &vi, NULL, &p->view[i]))) p->view[i] = VK_NULL_HANDLE;
        }
        if (r) { VRED_ONCE("DLSS temporal upscale: no history of %ux%u (%d): spatial meanwhile", w, h, r); hpair_free(p); return NULL; }
    }
    for (int i = 0; i < 2; i++) vka_img_barrier(cb, p->img[i], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    return p;
}
static void hist_drop(hist *h) {   // (caller holds g_hmu) the slot empty; its images go once the GPU is done with them
    const uint64_t last = vka_fence_last();
    if (h->p) vka_after(last > h->sub ? last : h->sub, hpair_free, h->p);
    memset(h, 0, sizeof *h);
}
void vka_dlss_net_gone(uint64_t net) {
    pthread_mutex_lock(&g_hmu);
    for (hist *h = g_hist; h < g_hist + NHIST; h++) if (net && h->net == net) hist_drop(h);
    pthread_mutex_unlock(&g_hmu);
}
// (caller holds g_hmu) The history of this evaluation of the network at this output size, NULL = none
static hist *hist_get(uint64_t net, uint32_t w, uint32_t h, VkCommandBuffer cb) {
    const uint64_t now = now_ns(); hist *f = NULL, *old = NULL; uint32_t nth = 0;
    for (hist *x = g_hist; x < g_hist + NHIST; x++) {
        if (x->net == net && x->sub == vka_t_fence) nth++;
        else if (x->net && x->net != net && x->sub != vka_t_fence && now - x->ns > HIST_IDLE_NS) hist_drop(x);
    }
    for (hist *x = g_hist; x < g_hist + NHIST; x++) {
        if (x->net == net && x->nth == nth) f = x;
        if (x->sub != vka_t_fence && (!old || x->ns < old->ns)) old = x;   // (an empty slot: ns 0)
    }
    if (f && f->sub != vka_t_fence && f->w == w && f->h == h && (f->p || now - f->ns < HIST_RETRY_NS)) {
        if (!f->p) return NULL;
    } else {
        if (!f) f = old;
        if (!f) return NULL;
        hist_drop(f);
        *f = (hist){.net = net, .nth = nth, .w = w, .h = h, .p = hpair_make(w, h, cb)};
        if (!f->p) { f->ns = now; return NULL; }
    }
    if (now - f->ns > HIST_GAP_NS) f->valid = 0;
    f->sub = vka_t_fence; f->ns = now;
    return f;
}

// ---------- An evaluation ----------
#define SC(im, v) ((im)->scaled ? vka_scaled(v) : (v))
typedef struct {
    vka_img *s, *d, *m;   // input, output and motion vectors (NULL: none); their level, layer and format
    uint32_t sl, sz, dl, dz, ml, mz; vka_fmt sf, df, mf;
    VkImageView sv, dv;
    int32_t sw, sh, ix0, iy0, ix1, iy1, ox0, oy0, ox1, oy1; VkRect2D rc;   // the input level's size, the subrectangles, the output's part inside its texture
    int whole;    // both subrectangles lie inside their textures
    float js;     // the jitter in the image's pixels
} job;

static void draw(VkCommandBuffer cb, const job *j, VkPipeline p, VkPipelineLayout lay, uint32_t nw, const VkWriteDescriptorSet *w) {   // (the push constants are set)
    VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = j->dv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = j->rc, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &a};
    const VkViewport v = {(float)j->ox0, (float)j->oy0, (float)(j->ox1 - j->ox0), (float)(j->oy1 - j->oy0), 0, 1};
    vk.vkCmdBeginRendering(cb, &ri);
    vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vk.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, lay, 0, nw, w);
    vk.vkCmdSetViewport(cb, 0, 1, &v); vk.vkCmdSetScissor(cb, 0, 1, &j->rc);
    vk.vkCmdDraw(cb, 3, 1, 0, 0);
    vk.vkCmdEndRendering(cb);
    vka_dyn_invalidate();   // its pipeline, descriptors and push constants replaced the draws'
}
static int spatial(VkCommandBuffer cb, const p_dlss *c, const job *j) {
    VkPipeline p = j->sv && j->dv && ready() ? pipeline(j->df.view, 0) : VK_NULL_HANDLE; if (!p) return 0;
    VkDescriptorImageInfo ii = {g_samp, j->sv, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    // The vertex shader's texture coordinate at viewport position q (0-1): m q + t, the output's span over the input's, offset by the jitter
    const float vpc[6] = {(float)(j->ix1 - j->ix0) / j->sw, 0, 0, (float)(j->iy1 - j->iy0) / j->sh, (j->ix0 + c->jitter[0] * j->js) / j->sw, (j->iy0 + c->jitter[1] * j->js) / j->sh};
    const float fpc[4] = {(j->ix0 + 0.5f) / j->sw, (j->iy0 + 0.5f) / j->sh, (j->ix1 - 0.5f) / j->sw, (j->iy1 - 0.5f) / j->sh};
    vk.vkCmdPushConstants(cb, g_lay, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof vpc, vpc);
    vk.vkCmdPushConstants(cb, g_lay, VK_SHADER_STAGE_FRAGMENT_BIT, 32, sizeof fpc, fpc);
    draw(cb, j, p, g_lay, 1, &wr);
    return 1;
}

enum { FLAG_MV_INPUT_SIZE = 2, FLAG_MV_JITTERED = 4 };   // NGX's DLSS feature flags MVLowRes and MVJittered
// NULL = drawn; else why this evaluation is not drawn with a history
static const char *temporal(VkCommandBuffer cb, const p_dlss *c, const job *j) {
    if (!c->motion) return "no motion vectors";
    if (!j->m) return "no image of the motion vectors";
    const VkFormat f = j->mf.view;
    if (j->m->samples > 1 || (f != VK_FORMAT_R16G16_SFLOAT && f != VK_FORMAT_R32G32_SFLOAT && f != VK_FORMAT_R16G16B16A16_SFLOAT && f != VK_FORMAT_R32G32B32A32_SFLOAT))
        return "the motion vectors' format";
    if (c->flags & FLAG_MV_JITTERED) return "motion vectors that hold the jitter";
    if (!isfinite(c->mv_scale[0]) || !isfinite(c->mv_scale[1]) || !isfinite(c->jitter[0]) || !isfinite(c->jitter[1])) return "a jitter or motion scale that is no number";
    if (!j->whole) return "a subrectangle that leaves its texture";
    // The motion vectors cover the input's pixels or the output's; a texture smaller than the output holds the input's whatever the flag says
    const int32_t mw = (int32_t)(j->m->w >> j->ml ? j->m->w >> j->ml : 1), mh = (int32_t)(j->m->h >> j->ml ? j->m->h >> j->ml : 1);
    const int in = (c->flags & FLAG_MV_INPUT_SIZE) || mw < SC(j->m, c->out_size[0]) || mh < SC(j->m, c->out_size[1]);
    const int32_t *size = in ? c->in_size : c->out_size;
    tpush pc = {.tex_scale = {1, 1}, .jitter = {c->jitter[0] * j->js, c->jitter[1] * j->js}, .motion_scale = {c->mv_scale[0] / (float)size[0], c->mv_scale[1] / (float)size[1]},
                .render = {j->ix1 - j->ix0, j->iy1 - j->iy0}, .in_base = {j->ix0, j->iy0}, .mv_base = {SC(j->m, c->mv_base[0]), SC(j->m, c->mv_base[1])},
                .mv_size = {SC(j->m, size[0]), SC(j->m, size[1])}, .out_base = {j->ox0, j->oy0}};
    if (pc.mv_base[0] < 0 || pc.mv_base[1] < 0 || pc.mv_base[0] + pc.mv_size[0] > mw || pc.mv_base[1] + pc.mv_size[1] > mh) return "motion vectors that do not cover the input";
    VkImageView mv = (j->m->usage & VK_IMAGE_USAGE_SAMPLED_BIT) ? vka_view(j->m, f, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, j->ml, 1, j->mz, 1, NULL) : VK_NULL_HANDLE;
    VkPipeline p = j->sv && j->dv && mv && temporal_ready() ? pipeline(j->df.view, 1) : VK_NULL_HANDLE;
    if (!p) return "no view or no pipeline for it";
    pthread_mutex_lock(&g_hmu);
    hist *h = hist_get(c->net, (uint32_t)(j->ox1 - j->ox0), (uint32_t)(j->oy1 - j->oy0), cb);
    if (h) {
        // Weight 1: this frame alone. For still pixels, what the GPU emulation's renderer draws with (vk_texture_cache.cpp TemporalUpscale); for moving
        // ones and steady, the least error in tools/check-dlss-temporal.sh's scenes
        pc.weight = h->valid && !c->reset ? 0.1f : 1.0f; pc.kernel = 3.0f; pc.clip = 1.5f; pc.clip_motion = 1.25f; pc.kernel_motion = 2.0f; pc.steady = 0.75f;
        const VkImageView views[4] = {j->sv, mv, h->p->view[h->cur], h->p->view[h->cur ^ 1]};
        VkDescriptorImageInfo ii[4]; VkWriteDescriptorSet w[4];
        for (uint32_t i = 0; i < 4; i++) {
            ii[i] = (VkDescriptorImageInfo){i == 3 ? VK_NULL_HANDLE : g_tsamp, views[i], VK_IMAGE_LAYOUT_GENERAL};
            w[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                          .descriptorType = i == 3 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i]};
        }
        vk.vkCmdPushConstants(cb, g_tlay, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
        draw(cb, j, p, g_tlay, 4, w);   // (the full barrier at the evaluation's end is the histories' too)
        h->cur ^= 1; h->valid = 1;
    }
    pthread_mutex_unlock(&g_hmu);
    return h ? NULL : "no memory for a history";
}
static void hist_stale(uint64_t net) {   // an evaluation drawn without them: what they hold is no longer the last output
    pthread_mutex_lock(&g_hmu);
    for (hist *h = g_hist; h < g_hist + NHIST; h++) if (h->net == net) h->valid = 0;
    pthread_mutex_unlock(&g_hmu);
}
// A line for a network's first evaluation, and for a network whose path changed (at most 64)
static void say(const p_dlss *c, const job *j, const char *why) {
    static struct { uint64_t net; const char *why; } said[8]; static int n, lines;
    int k = 0; while (k < 8 && said[k].net != c->net) k++;
    if (k < 8 && said[k].why == why) return;
    if (k == 8) k = n++ % 8;
    said[k].net = c->net; said[k].why = why;
    if (lines++ >= 64) return;
    char m[96] = "no motion vectors";
    if (c->motion) snprintf(m, sizeof m, "motion vectors %dx%d format %#x", c->motion->d.width, c->motion->d.height, c->has_mv && c->mv.set_format ? c->mv.format : c->motion->d.format);
    VLOG("DLSS evaluation, network %llu, %s%s: %dx%d at %d,%d of texture serial %llu (%#x) → %dx%d at %d,%d of texture serial %llu (%#x), jitter %.3f,%.3f%s; %s at %d,%d, scale %g,%g; "
         "flags %#x, depth format %#x, pre-exposure %g", (unsigned long long)c->net, why ? "spatial, because of " : "temporal", why ? why : "",
         c->in_size[0], c->in_size[1], c->in_base[0], c->in_base[1], (unsigned long long)j->s->serial, c->color->d.format, c->out_size[0], c->out_size[1], c->out_base[0], c->out_base[1],
         (unsigned long long)j->d->serial, c->output->d.format, c->jitter[0], c->jitter[1], c->reset ? ", history reset" : "", m, c->mv_base[0], c->mv_base[1], c->mv_scale[0], c->mv_scale[1],
         c->flags, c->depth_fmt, c->pre_exposure);
}
static int blit(VkCommandBuffer cb, const p_dlss *c, const job *j) {
    vka_img *s = j->s, *d = j->d;
    VkFormatProperties sp, dp; vk.vkGetPhysicalDeviceFormatProperties(V.pd, s->f.vk, &sp); vk.vkGetPhysicalDeviceFormatProperties(V.pd, d->f.vk, &dp);
    if (!(sp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(dp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        VRED_ONCE("DLSS evaluation %#x → %#x: neither a draw nor a blit takes these formats: not evaluated", c->color->d.format, c->output->d.format); return 0; }
    const VkRect2D o = {{j->ox0, j->oy0}, {(uint32_t)(j->ox1 - j->ox0), (uint32_t)(j->oy1 - j->oy0)}};
    if (memcmp(&o, &j->rc, sizeof o)) { VRED_ONCE("DLSS evaluation %#x → %#x: no draw into the output, and its subrectangle leaves it: not evaluated", c->color->d.format, c->output->d.format); return 0; }
    VRED_ONCE("DLSS evaluation %#x → %#x: blitted, without the jitter (no draw into the output)", c->color->d.format, c->output->d.format);
    VkImageBlit r = {{VK_IMAGE_ASPECT_COLOR_BIT, j->sl, j->sz, 1}, {{j->ix0, j->iy0, 0}, {j->ix1, j->iy1, 1}}, {VK_IMAGE_ASPECT_COLOR_BIT, j->dl, j->dz, 1}, {{j->ox0, j->oy0, 0}, {j->ox1, j->oy1, 1}}};
    vk.vkCmdBlitImage(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r,
                      sp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    return 1;
}
void vka_dlss_eval(VkCommandBuffer cb, const p_dlss *c) {
    const int on = VKA_ENV("DM_VK_DLSS_TEMPORAL", 1) != 0;
    job jb = {.s = vka_tex_get(c->color, cb), .d = vka_tex_get(c->output, cb), .m = on && c->motion ? vka_tex_get(c->motion, cb) : NULL}, *j = &jb;
    vka_img *s = j->s, *d = j->d;
    if (!s || !d || !view_of(s, c->color, &c->cv, c->has_cv, &j->sl, &j->sz, &j->sf) || !view_of(d, c->output, &c->ov, c->has_ov, &j->dl, &j->dz, &j->df)) return;
    if (j->m && !view_of(j->m, c->motion, &c->mv, c->has_mv, &j->ml, &j->mz, &j->mf)) j->m = NULL;
    if (s->samples > 1 || d->samples > 1 || j->sf.kind || j->df.kind) {
        VRED_ONCE("DLSS evaluation of formats %#x → %#x or multisampled textures: not evaluated", c->color->d.format, c->output->d.format); return; }
    vka_tex_own(d, cb);
    j->sw = (int32_t)(s->w >> j->sl ? s->w >> j->sl : 1); j->sh = (int32_t)(s->h >> j->sl ? s->h >> j->sl : 1);
    const int32_t dw = (int32_t)(d->w >> j->dl ? d->w >> j->dl : 1), dh = (int32_t)(d->h >> j->dl ? d->h >> j->dl : 1);
    int32_t ix0 = SC(s, c->in_base[0]), iy0 = SC(s, c->in_base[1]), ix1 = SC(s, c->in_base[0] + c->in_size[0]), iy1 = SC(s, c->in_base[1] + c->in_size[1]);
    j->ox0 = SC(d, c->out_base[0]); j->oy0 = SC(d, c->out_base[1]); j->ox1 = SC(d, c->out_base[0] + c->out_size[0]); j->oy1 = SC(d, c->out_base[1] + c->out_size[1]);
    j->whole = ix0 >= 0 && iy0 >= 0 && ix1 <= j->sw && iy1 <= j->sh && j->ox0 >= 0 && j->oy0 >= 0 && j->ox1 <= dw && j->oy1 <= dh;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > j->sw) ix1 = j->sw;
    if (iy1 > j->sh) iy1 = j->sh;
    const int32_t cx0 = j->ox0 < 0 ? 0 : j->ox0, cy0 = j->oy0 < 0 ? 0 : j->oy0, cx1 = j->ox1 > dw ? dw : j->ox1, cy1 = j->oy1 > dh ? dh : j->oy1;
    if (ix1 <= ix0 || iy1 <= iy0 || cx1 <= cx0 || cy1 <= cy0) return;
    j->ix0 = ix0; j->iy0 = iy0; j->ix1 = ix1; j->iy1 = iy1; j->rc = (VkRect2D){{cx0, cy0}, {(uint32_t)(cx1 - cx0), (uint32_t)(cy1 - cy0)}};
    j->js = s->scaled ? (float)vka_scale_up / (float)(1u << vka_scale_shift) : 1.0f;
    j->sv = (s->usage & VK_IMAGE_USAGE_SAMPLED_BIT) ? vka_view(s, j->sf.view, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, j->sl, 1, j->sz, 1, NULL) : VK_NULL_HANDLE;
    j->dv = (d->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ? vka_view(d, j->df.view, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, j->dl, 1, j->dz, 1, NULL) : VK_NULL_HANDLE;
    const char *why = on ? temporal(cb, c, j) : "DM_VK_DLSS_TEMPORAL=0";
    say(c, j, why);
    if (why) {
        if (on) hist_stale(c->net); else vka_dlss_net_gone(c->net);
        if (!spatial(cb, c, j) && !blit(cb, c, j)) return;
    }
    vka_img_written(d);
    vka_barrier(cb);
}
#undef SC

// Lichii: the teardown (vka_dev.c vka_destroy)
void vka_dlss_destroy(void) {
    for (hist *h = g_hist; h < g_hist + NHIST; h++) if (h->p) { hpair_free(h->p); memset(h, 0, sizeof *h); }
    for (int i = 0; i < g_npipe; i++) vk.vkDestroyPipeline(V.dev, g_pipe[i].p, NULL);
    if (g_lay) vk.vkDestroyPipelineLayout(V.dev, g_lay, NULL);
    if (g_dsl) vk.vkDestroyDescriptorSetLayout(V.dev, g_dsl, NULL);
    if (g_vs) vk.vkDestroyShaderModule(V.dev, g_vs, NULL);
    if (g_fs) vk.vkDestroyShaderModule(V.dev, g_fs, NULL);
    if (g_samp) vk.vkDestroySampler(V.dev, g_samp, NULL);
    if (g_tlay) vk.vkDestroyPipelineLayout(V.dev, g_tlay, NULL);
    if (g_tdsl) vk.vkDestroyDescriptorSetLayout(V.dev, g_tdsl, NULL);
    if (g_tvs) vk.vkDestroyShaderModule(V.dev, g_tvs, NULL);
    if (g_tfs) vk.vkDestroyShaderModule(V.dev, g_tfs, NULL);
    if (g_tsamp) vk.vkDestroySampler(V.dev, g_tsamp, NULL);
}
#endif
