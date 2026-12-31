// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>

#include "core/frontend/framebuffer_layout.h"
#include "hud.h"
#include "loading_glyphs.h"
#include "vulkan_hud_shaders.h"
#include "video_core/framebuffer_config.h"
#include "video_core/host_shaders/vulkan_present_vert_spv.h"
#include "video_core/renderer_vulkan/present/layer.h"
#include "video_core/renderer_vulkan/present/present_push_constants.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/present/window_adapt_pass.h"
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {

WindowAdaptPass::WindowAdaptPass(const Device& device, VkFormat frame_format, vk::Sampler&& sampler_, vk::ShaderModule&& fragment_shader_)
    : sampler(std::move(sampler_))
    , fragment_shader(std::move(fragment_shader_))
{
    CreateDescriptorSetLayout(device);
    CreatePipelineLayout(device);
    CreateVertexShader(device);
    CreateRenderPass(device, frame_format);
    CreatePipelines(device);
}

WindowAdaptPass::~WindowAdaptPass() = default;

void WindowAdaptPass::Draw(const Device& device, MemoryAllocator& memory_allocator, RasterizerVulkan& rasterizer,
                           Scheduler& scheduler, size_t image_index, std::list<Layer>& layers,
                           std::span<const Tegra::FramebufferConfig> configs,
                           const Layout::FramebufferLayout& layout,
                           VkFramebuffer framebuffer, VkExtent2D extent,
                           const HdrPresent& output, bool draw_hud) {

    const VkFramebuffer host_framebuffer{framebuffer};
    const VkRenderPass renderpass{*render_pass};
    const VkPipelineLayout graphics_pipeline_layout{*pipeline_layout};
    const VkExtent2D render_area{extent};

    const size_t layer_count = configs.size();
    std::vector<PresentPushConstants> push_constants(layer_count);
    std::vector<VkDescriptorSet> descriptor_sets(layer_count);
    std::vector<VkPipeline> graphics_pipelines(layer_count);

    auto layer_it = layers.begin();
    for (size_t i = 0; i < layer_count; i++) {
        switch (configs[i].blending) {
        case Tegra::BlendMode::Opaque:
        default:
            graphics_pipelines[i] = *opaque_pipeline;
            break;
        case Tegra::BlendMode::Premultiplied:
            graphics_pipelines[i] = *premultiplied_pipeline;
            break;
        case Tegra::BlendMode::Coverage:
            graphics_pipelines[i] = *coverage_pipeline;
            break;
        }

        layer_it->ConfigureDraw(device, &push_constants[i], &descriptor_sets[i], rasterizer, *sampler,
                                image_index, configs[i], layout, output);
        layer_it++;
    }

    const auto hud = draw_hud ? Eden::GetVulkanHud() : Eden::HudSnapshot{};
    const auto popup = draw_hud ? Eden::GetVulkanPopup() : Eden::PopupPicture{};
    const bool popup_page = popup.place == Eden::PopupPlace::page;
    const bool popup_fits =
        popup.pixels && u64{popup.width} * popup.height <= (popup_page ? Eden::kPagePixels : Eden::kPopupPixels);
    if ((hud.width || popup_fits) && !hud_pipeline) {
        // The loading screen's lettering (loading_glyphs.h: its lines, glyph boxes and atlas),
        // which the shader reads rather than carrying it as constants (a console's shader
        // compiler is slow with those). Host visible and written once here: no copy to record.
        const VkBufferCreateInfo words_ci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = sizeof(Eden::kLoadingWords),
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        };
        hud_words = memory_allocator.CreateBuffer(words_ci, MemoryUsage::Upload);
        std::memcpy(hud_words.Mapped().data(), Eden::kLoadingWords, sizeof(Eden::kLoadingWords));
        hud_words.Flush();
        hud_set_layout = CreateWrappedDescriptorSetLayout(device, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER},
                                                          VK_SHADER_STAGE_FRAGMENT_BIT);
        hud_descriptor_pool = CreateWrappedDescriptorPool(device, 1, 1, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER});
        const std::array set_layouts{*hud_set_layout};
        hud_descriptor_sets = CreateWrappedDescriptorSets(hud_descriptor_pool, set_layouts);
        hud_set = hud_descriptor_sets[0];
        const VkDescriptorBufferInfo words_info{
            .buffer = *hud_words,
            .offset = 0,
            .range = VK_WHOLE_SIZE,
        };
        const VkWriteDescriptorSet words_write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = hud_set,
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pImageInfo = nullptr,
            .pBufferInfo = &words_info,
            .pTexelBufferView = nullptr,
        };
        device.GetLogical().UpdateDescriptorSets(std::array{words_write}, {});

        const VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(hud)};
        hud_layout = device.GetLogical().CreatePipelineLayout(VkPipelineLayoutCreateInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1,
            .pSetLayouts = hud_set_layout.address(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        });
        auto vertex = BuildShader(device, EDEN_HUD_VERT_SPV);
        auto fragment = BuildShader(device, EDEN_HUD_FRAG_SPV);
        hud_pipeline = CreateWrappedCoverageBlendingPipeline(
            device, render_pass, hud_layout, std::tie(vertex, fragment));
    }
    const auto make_pixels = [&](vk::Buffer& pixels, VkDescriptorSet set, u64 room) {
        const VkBufferCreateInfo pixels_ci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = room * sizeof(u32),
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        };
        pixels = memory_allocator.CreateBuffer(pixels_ci, MemoryUsage::Upload);
        const VkDescriptorBufferInfo pixels_info{
            .buffer = *pixels,
            .offset = 0,
            .range = VK_WHOLE_SIZE,
        };
        const VkWriteDescriptorSet pixels_write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = set,
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pImageInfo = nullptr,
            .pBufferInfo = &pixels_info,
            .pTexelBufferView = nullptr,
        };
        device.GetLogical().UpdateDescriptorSets(std::array{pixels_write}, {});
    };
    if (popup_fits && !popup_page && !popup_set) {
        popup_descriptor_pool = CreateWrappedDescriptorPool(device, 1, 1, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER});
        const std::array set_layouts{*hud_set_layout};
        popup_descriptor_sets = CreateWrappedDescriptorSets(popup_descriptor_pool, set_layouts);
        popup_set = popup_descriptor_sets[0];
        make_pixels(popup_pixels, popup_set, Eden::kPopupPixels);
    }
    if (popup_fits && popup_page && !page_set[0]) {
        page_descriptor_pool = CreateWrappedDescriptorPool(device, 2, 2, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER});
        const std::array set_layouts{*hud_set_layout, *hud_set_layout};
        page_descriptor_sets = CreateWrappedDescriptorSets(page_descriptor_pool, set_layouts);
        for (size_t i = 0; i < page_set.size(); ++i) {
            page_set[i] = page_descriptor_sets[i];
            make_pixels(page_pixels[i], page_set[i], Eden::kPagePixels);
        }
    }
    if (popup_fits && popup_page && page_serial != popup.serial) {
        // The other buffer than the frames in flight read: changes come from a person's button presses.
        auto& pixels = page_pixels[popup.serial & 1];
        std::memcpy(pixels.Mapped().data(), popup.pixels, size_t{popup.width} * popup.height * sizeof(u32));
        pixels.Flush();
        page_serial = popup.serial;
    }
    // A new picture comes only after the last one has been gone for a while (popup_slot.h), so no frame still in
    // flight reads what is written here.
    if (popup_fits && !popup_page && popup_serial != popup.serial) {
        std::memcpy(popup_pixels.Mapped().data(), popup.pixels, size_t{popup.width} * popup.height * sizeof(u32));
        popup_pixels.Flush();
        popup_serial = popup.serial;
    }
    const VkDescriptorSet popup_descriptor_set = popup_page ? page_set[popup.serial & 1] : popup_set;
    const VkPipeline hud_graphics_pipeline = *hud_pipeline;
    const VkPipelineLayout hud_pipeline_layout = *hud_layout;
    const VkDescriptorSet hud_descriptor_set = hud_set;

    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const f32 bg_red = Settings::values.bg_red.GetValue() / 255.0f;
        const f32 bg_green = Settings::values.bg_green.GetValue() / 255.0f;
        const f32 bg_blue = Settings::values.bg_blue.GetValue() / 255.0f;
        const VkClearAttachment clear_attachment{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .colorAttachment = 0,
            .clearValue =
                {
                    .color = {.float32 = {bg_red, bg_green, bg_blue, 1.0f}},
                },
        };
        const VkClearRect clear_rect{
            .rect =
                {
                    .offset = {0, 0},
                    .extent = render_area,
                },
            .baseArrayLayer = 0,
            .layerCount = 1,
        };

        BeginRenderPass(cmdbuf, renderpass, host_framebuffer, render_area);
        cmdbuf.ClearAttachments({clear_attachment}, {clear_rect});

        for (size_t i = 0; i < layer_count; i++) {
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipelines[i]);
            cmdbuf.PushConstants(graphics_pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT,
                                 push_constants[i]);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipeline_layout, 0,
                                      descriptor_sets[i], {});
            cmdbuf.Draw(4, 1, 0, 0);
        }

        // The overlay's box, against the corner and at the size the settings name, laid out for a
        // picture 1080 rows high and scaled to this one (hud.h, PlaceHud).
        const auto hud_place = Eden::PlaceHud(hud, render_area.width, render_area.height);
        if (hud.width && (hud.loading || hud_place.shown)) {
            const VkRect2D scissor = hud.loading ? VkRect2D{{0, 0}, render_area} :
                VkRect2D{{static_cast<int32_t>(hud_place.box_x), static_cast<int32_t>(hud_place.box_y)},
                         {hud_place.box_w, hud_place.box_h}};
            const VkViewport viewport{static_cast<float>(scissor.offset.x), static_cast<float>(scissor.offset.y),
                static_cast<float>(scissor.extent.width), static_cast<float>(scissor.extent.height), 0, 1};
            cmdbuf.SetViewport(0, viewport);
            cmdbuf.SetScissor(0, scissor);
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, hud_graphics_pipeline);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, hud_pipeline_layout, 0,
                                      hud_descriptor_set, {});
            auto constants = hud;
            if (hud.loading) {
                // The loading scene fills the picture: tell it how large that is.
                constants.x = render_area.width;
                constants.y = render_area.height;
            } else {
                // Where the text starts in this picture, and the rows its cells are laid out for.
                constants.x = hud_place.text_x;
                constants.y = hud_place.text_y;
                constants.width = hud_place.cell_rows;
            }
            cmdbuf.PushConstants(hud_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, constants);
            cmdbuf.Draw(4, 1, 0, 0);
        }

        const auto popup_place = Eden::PlacePopup(popup, hud.width && !hud.loading ? hud_place : Eden::HudPlacement{},
                                                  render_area.width, render_area.height);
        // For the log and the sound. (At the start of the slide nothing of it is inside yet.)
        const bool popup_drawn = popup_fits && popup_place.box_w;
        if (popup.pixels && (popup_drawn || popup.in > 0.5f))
            Eden::PopupOnScreen(popup.serial, popup_drawn, render_area.width, render_area.height);
        if (popup_drawn) {
            const VkRect2D scissor{{static_cast<int32_t>(popup_place.x), static_cast<int32_t>(popup_place.y)},
                                   {popup_place.box_w, popup_place.box_h}};
            const VkViewport viewport{static_cast<float>(scissor.offset.x), static_cast<float>(scissor.offset.y),
                static_cast<float>(scissor.extent.width), static_cast<float>(scissor.extent.height), 0, 1};
            cmdbuf.SetViewport(0, viewport);
            cmdbuf.SetScissor(0, scissor);
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, hud_graphics_pipeline);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, hud_pipeline_layout, 0,
                                      popup_descriptor_set, {});
            Eden::HudSnapshot constants{};
            constants.glyphs[0] = popup.width;
            constants.glyphs[1] = popup.height;
            constants.glyphs[2] = static_cast<u32>(popup.alpha * 255.0f + 0.5f);
            constants.x = popup_page ? render_area.width : popup_place.x;
            constants.y = popup_page ? render_area.height : popup_place.y;
            constants.loading = popup_page ? Eden::kHudPageMark : Eden::kHudPictureMark;
            cmdbuf.PushConstants(hud_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, constants);
            cmdbuf.Draw(4, 1, 0, 0);
        }

        cmdbuf.EndRenderPass();
    });
}

VkDescriptorSetLayout WindowAdaptPass::GetDescriptorSetLayout() {
    return *descriptor_set_layout;
}

VkRenderPass WindowAdaptPass::GetRenderPass() {
    return *render_pass;
}

void WindowAdaptPass::CreateDescriptorSetLayout(const Device& device) {
    descriptor_set_layout =
        CreateWrappedDescriptorSetLayout(device, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER});
}

void WindowAdaptPass::CreatePipelineLayout(const Device& device) {
    const VkPushConstantRange range{
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
        .offset = 0,
        .size = sizeof(PresentPushConstants),
    };

    pipeline_layout = device.GetLogical().CreatePipelineLayout(VkPipelineLayoutCreateInfo{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = descriptor_set_layout.address(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    });
}

void WindowAdaptPass::CreateVertexShader(const Device& device) {
    vertex_shader = BuildShader(device, VULKAN_PRESENT_VERT_SPV);
}

void WindowAdaptPass::CreateRenderPass(const Device& device, VkFormat frame_format) {
    render_pass = CreateWrappedRenderPass(device, frame_format, VK_IMAGE_LAYOUT_UNDEFINED);
}

void WindowAdaptPass::CreatePipelines(const Device& device) {
    opaque_pipeline = CreateWrappedPipeline(device, render_pass, pipeline_layout,
                                            std::tie(vertex_shader, fragment_shader));
    premultiplied_pipeline = CreateWrappedPremultipliedBlendingPipeline(
        device, render_pass, pipeline_layout, std::tie(vertex_shader, fragment_shader));
    coverage_pipeline = CreateWrappedCoverageBlendingPipeline(
        device, render_pass, pipeline_layout, std::tie(vertex_shader, fragment_shader));
}

} // namespace Vulkan
