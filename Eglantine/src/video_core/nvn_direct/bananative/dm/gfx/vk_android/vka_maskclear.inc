// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// vka_maskclear.inc, a part of vka_exec.c: a colour clear that writes only some channels. Vulkan's clears write all of them, so it is a draw, as the masked
// stencil clear is: a triangle over the whole level, a pixel shader that gives the clear value, and the mask as the pipeline's write mask. These clears were
// left out. One pipeline per format, sample count and mask; g_mc_mu: the replay thread and the recording workers.
// The three pixel shaders (glslangValidator -V --target-env vulkan1.1 -g0), T = vec4, uvec4, ivec4:
//   #version 450
//   layout(push_constant) uniform P { layout(offset = 32) T c; } p;
//   layout(location = 0) out T o;
//   void main() { o = p.c; }
static const uint32_t k_mc_float[] = {
    0x7230203, 0x10300, 0x8000b, 0x12, 0x0, 0x20011, 0x1, 0x6000b, 0x1, 0x4c534c47, 0x6474732e, 0x3035342e, 0x0, 0x3000e, 0x0, 0x1, 0x6000f, 0x4, 0x4,
    0x6e69616d, 0x0, 0x9, 0x30010, 0x4, 0x7, 0x40047, 0x9, 0x1e, 0x0, 0x30047, 0xa, 0x2, 0x50048, 0xa, 0x0, 0x23, 0x20, 0x20013, 0x2, 0x30021, 0x3,
    0x2, 0x30016, 0x6, 0x20, 0x40017, 0x7, 0x6, 0x4, 0x40020, 0x8, 0x3, 0x7, 0x4003b, 0x8, 0x9, 0x3, 0x3001e, 0xa, 0x7, 0x40020, 0xb, 0x9, 0xa,
    0x4003b, 0xb, 0xc, 0x9, 0x40015, 0xd, 0x20, 0x1, 0x4002b, 0xd, 0xe, 0x0, 0x40020, 0xf, 0x9, 0x7, 0x50036, 0x2, 0x4, 0x0, 0x3, 0x200f8, 0x5,
    0x50041, 0xf, 0x10, 0xc, 0xe, 0x4003d, 0x7, 0x11, 0x10, 0x3003e, 0x9, 0x11, 0x100fd, 0x10038,
};
static const uint32_t k_mc_uint[] = {
    0x7230203, 0x10300, 0x8000b, 0x12, 0x0, 0x20011, 0x1, 0x6000b, 0x1, 0x4c534c47, 0x6474732e, 0x3035342e, 0x0, 0x3000e, 0x0, 0x1, 0x6000f, 0x4, 0x4,
    0x6e69616d, 0x0, 0x9, 0x30010, 0x4, 0x7, 0x40047, 0x9, 0x1e, 0x0, 0x30047, 0xa, 0x2, 0x50048, 0xa, 0x0, 0x23, 0x20, 0x20013, 0x2, 0x30021, 0x3,
    0x2, 0x40015, 0x6, 0x20, 0x0, 0x40017, 0x7, 0x6, 0x4, 0x40020, 0x8, 0x3, 0x7, 0x4003b, 0x8, 0x9, 0x3, 0x3001e, 0xa, 0x7, 0x40020, 0xb, 0x9, 0xa,
    0x4003b, 0xb, 0xc, 0x9, 0x40015, 0xd, 0x20, 0x1, 0x4002b, 0xd, 0xe, 0x0, 0x40020, 0xf, 0x9, 0x7, 0x50036, 0x2, 0x4, 0x0, 0x3, 0x200f8, 0x5,
    0x50041, 0xf, 0x10, 0xc, 0xe, 0x4003d, 0x7, 0x11, 0x10, 0x3003e, 0x9, 0x11, 0x100fd, 0x10038,
};
static const uint32_t k_mc_int[] = {
    0x7230203, 0x10300, 0x8000b, 0x11, 0x0, 0x20011, 0x1, 0x6000b, 0x1, 0x4c534c47, 0x6474732e, 0x3035342e, 0x0, 0x3000e, 0x0, 0x1, 0x6000f, 0x4, 0x4,
    0x6e69616d, 0x0, 0x9, 0x30010, 0x4, 0x7, 0x40047, 0x9, 0x1e, 0x0, 0x30047, 0xa, 0x2, 0x50048, 0xa, 0x0, 0x23, 0x20, 0x20013, 0x2, 0x30021, 0x3,
    0x2, 0x40015, 0x6, 0x20, 0x1, 0x40017, 0x7, 0x6, 0x4, 0x40020, 0x8, 0x3, 0x7, 0x4003b, 0x8, 0x9, 0x3, 0x3001e, 0xa, 0x7, 0x40020, 0xb, 0x9, 0xa,
    0x4003b, 0xb, 0xc, 0x9, 0x4002b, 0x6, 0xd, 0x0, 0x40020, 0xe, 0x9, 0x7, 0x50036, 0x2, 0x4, 0x0, 0x3, 0x200f8, 0x5, 0x50041, 0xe, 0xf, 0xc, 0xd,
    0x4003d, 0x7, 0x10, 0xf, 0x3003e, 0x9, 0x10, 0x100fd, 0x10038,
};
static struct { VkFormat f; uint32_t samples, mask; VkPipeline p; } g_mc[64]; static int g_nmc;
static VkPipelineLayout g_mc_lay; static VkShaderModule g_mc_vs, g_mc_fs[3]; static pthread_mutex_t g_mc_mu = PTHREAD_MUTEX_INITIALIZER;
static int mc_parts(void) {   // what every pipeline shares; caller holds g_mc_mu
    static const struct { const uint32_t *code; size_t size; } fs[3] = {{k_mc_float, sizeof k_mc_float}, {k_mc_uint, sizeof k_mc_uint}, {k_mc_int, sizeof k_mc_int}};
    const VkPushConstantRange pc[2] = {{VK_SHADER_STAGE_VERTEX_BIT, 0, 6 * sizeof(float)}, {VK_SHADER_STAGE_FRAGMENT_BIT, 32, 16}};
    const VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 2, .pPushConstantRanges = pc};
    const VkShaderModuleCreateInfo mv = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vka_rot_vert, .pCode = vka_rot_vert};
    if (!g_mc_vs && vk.vkCreateShaderModule(V.dev, &mv, NULL, &g_mc_vs)) { g_mc_vs = VK_NULL_HANDLE; return 0; }
    for (int i = 0; i < 3; i++) {
        const VkShaderModuleCreateInfo mf = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = fs[i].size, .pCode = fs[i].code};
        if (!g_mc_fs[i] && vk.vkCreateShaderModule(V.dev, &mf, NULL, &g_mc_fs[i])) { g_mc_fs[i] = VK_NULL_HANDLE; return 0; }
    }
    if (!g_mc_lay && vk.vkCreatePipelineLayout(V.dev, &li, NULL, &g_mc_lay)) { g_mc_lay = VK_NULL_HANDLE; return 0; }
    return 1;
}
static VkPipeline mc_make(VkFormat fmt, int kind, uint32_t samples, uint32_t mask) {   // caller holds g_mc_mu
    if (!mc_parts()) return VK_NULL_HANDLE;
    const VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = g_mc_vs, .pName = "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = g_mc_fs[kind], .pName = "main"}};
    const VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    const VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
                                                       .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = (VkSampleCountFlagBits)samples};
    const VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = mask};   // (NVN's channel bits are Vulkan's: r 1, g 2, b 4, a 8)
    const VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba};
    const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    const VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
    const VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rci, .stageCount = 2, .pStages = st, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = g_mc_lay};
    VkPipeline p = VK_NULL_HANDLE;
    const vka_ostep os = vka_o_begin(VKA_A_HELPER); const VkResult r = vk.vkCreateGraphicsPipelines(V.dev, VK_NULL_HANDLE, 1, &gi, NULL, &p); vka_o_end(VKA_A_HELPER, os);
    if (r) { VRED_ONCE("masked colour clear pipeline (format %d, mask %#x): %d", fmt, mask, r); return VK_NULL_HANDLE; }
    return p;
}
static VkPipeline mc_pipeline(VkFormat fmt, int kind, uint32_t samples, uint32_t mask) {
    VkPipeline p = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_mc_mu);
    for (int i = 0; i < g_nmc && !p; i++) if (g_mc[i].f == fmt && g_mc[i].samples == samples && g_mc[i].mask == mask) p = g_mc[i].p;
    if (!p && g_nmc < 64 && (p = mc_make(fmt, kind, samples, mask))) g_mc[g_nmc++] = (typeof(g_mc[0])){fmt, samples, mask, p};
    pthread_mutex_unlock(&g_mc_mu);
    return p;
}
// No pass is open on cb. The caller has its draws set their dynamic state again after it
static void color_masked(VkCommandBuffer cb, vka_img *im, const vka_fmt *f, uint32_t lv, uint32_t l0, uint32_t nl, VkRect2D rc, uint32_t mask, const VkClearColorValue *val) {
    if (!(im->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || f->kind > 2) { VRED_ONCE("masked colour clear of format %#x: it cannot be drawn into: skipped", im->d.format); return; }
    const VkPipeline p = mc_pipeline(f->vk, f->kind, im->samples, mask); if (!p) return;
    uint32_t w, h; level_size(im, lv, &w, &h);
    for (uint32_t l = l0; l < l0 + nl; l++) {   // a layer at a time: the vertex shader writes no layer
        const VkImageView view = vka_view(im, f->vk, VK_IMAGE_VIEW_TYPE_2D, im->aspect, lv, 1, l, 1, NULL); if (!view) return;
        const VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                             .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        const VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &a};
        const float pc[6] = {0}; const VkViewport v = {0, 0, (float)w, (float)h, 0, 1};
        vk.vkCmdBeginRendering(cb, &ri);
        vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        vk.vkCmdPushConstants(cb, g_mc_lay, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, pc);
        vk.vkCmdPushConstants(cb, g_mc_lay, VK_SHADER_STAGE_FRAGMENT_BIT, 32, 16, val);
        vk.vkCmdSetViewport(cb, 0, 1, &v); vk.vkCmdSetScissor(cb, 0, 1, &rc);
        vk.vkCmdDraw(cb, 3, 1, 0, 0);
        vk.vkCmdEndRendering(cb);
    }
}
