// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef LICHII_NVN_DIRECT

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>

#include "common/div_ceil.h"
#include "common/big_stack_thread.h"
#include "common/logging.h"
#include "common/thread.h"
#include "video_core/host_shaders/astc_decoder_comp_spv.h"
#include "video_core/host_shaders/astc_decoder_shared_comp_spv.h"
#include "video_core/host_shaders/astc_bc7_transcode_comp_spv.h"
#include "video_core/host_shaders/astc_decoder_batch_comp_spv.h"
#include "video_core/host_shaders/astc_decoder_shared_batch_comp_spv.h"
#include "video_core/host_shaders/astc_decoder_texel_comp_spv.h"
#include "video_core/host_shaders/bc7_encoder_batch_comp_spv.h"
#include "video_core/host_shaders/bc7_encoder_comp_spv.h"
#include "video_core/host_shaders/bc7_encoder_direct_comp_spv.h"
#include "video_core/host_shaders/bc_encoder_batch_comp_spv.h"
#include "video_core/host_shaders/bc_encoder_comp_spv.h"
#include "video_core/host_shaders/bc_encoder_direct_comp_spv.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include <cstdlib>
#include <cstring>
#include <future>
#include <span>
#include <string>
#include <thread>

#include <fmt/format.h>

#include "video_core/renderer_vulkan/vk_nvn_direct_astc.h"
#include "video_core/textures/astc.h"
#include "video_core/textures/astc_luts.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {
namespace {

// A GOB is 64 bytes (4 ASTC blocks) wide and 8 block rows high (astc_decoder.comp's
// GOB_SIZE_*_SHIFT); a block of GOBs is 1 << block_height_log2 GOBs high.
constexpr u32 GobBlocksX = 4;
constexpr u32 GobRows = 8;
constexpr u32 GobShift = 9;

/// Both shaders take one storage buffer and one storage image (push descriptors).
struct TileDescriptors {
    VkDescriptorBufferInfo buffer;
    VkDescriptorImageInfo image;
};

/// astc_decoder_texel.comp: the input buffer, the output image and its tables.
struct TexelDescriptors {
    VkDescriptorBufferInfo buffer;
    VkDescriptorImageInfo image;
    VkDescriptorBufferInfo luts;
};

/// astc_decoder_texel.comp's push constants: astc_decoder.comp's, then its own.
struct TexelPushConstants {
    AstcPushConstants astc;
    std::array<u32, 2> texel_end;
    u32 partition_base;
};

/// EglantinePS5 (DM_VK_ASTC_BATCH): the batch decoder's (astc_decoder_texel.comp with ASTC_BATCH): the input buffer, every
/// slot, the tables and the batch's table (binding 3); and the batch encoders': every slot, the BC buffer, the table.
struct BatchDecodeDescriptors {
    VkDescriptorBufferInfo buffer;
    VkDescriptorImageInfo image;
    VkDescriptorBufferInfo luts;
    VkDescriptorBufferInfo table;
};
struct BatchEncodeDescriptors {
    VkDescriptorImageInfo image;
    VkDescriptorBufferInfo buffer;
    VkDescriptorBufferInfo table;
};
/// Their push constants (astc_batch.glsl): the dispatch's entries, its row and its workgroups.
struct BatchPushConstants {
    u32 first;
    u32 count;
    u32 row;
    u32 groups;
};
/// DM_VK_ASTC_BATCH (default 1): small levels decoded, encoded and copied at the flush, a dispatch for all the levels of
/// a program (vk_nvn_direct_astc.h); 0: a decode and an encode dispatch a level, as before.
bool BatchWanted() {
    const char* const value = std::getenv("DM_VK_ASTC_BATCH");
    return value == nullptr || value[0] != '0';
}
/// EglantinePS5 (DM_VK_ASTC_DIRECT_WRITE): the direct encoders' (bc_encoder.comp, bc7_encoder.comp with ASTC_BATCH and
/// ASTC_DIRECT): the batch encoders' bindings, then the dispatch's block views at binding 4.
struct DirectEncodeDescriptors {
    VkDescriptorImageInfo image;
    VkDescriptorBufferInfo buffer;
    VkDescriptorBufferInfo table;
    std::array<VkDescriptorImageInfo, AstcBatch::DirectViews> views;
};
/// DM_VK_ASTC_DIRECT_WRITE (default 2: the replay asks it for every level, vka_tex.c; 1: power-of-two levels; 0: every batched level copied):
/// the host makes the direct encoders and says so (DM_VK_ASTC_HOST bit 3), and the replay makes its ASTC textures' BC
/// images for block-texel views and gives a level's view with it (bit 10 of bc3).
bool DirectWanted() {
    const char* const value = std::getenv("DM_VK_ASTC_DIRECT_WRITE");
    return value == nullptr || value[0] != '0';
}

/// astc_decoder_texel.comp's ASTC_TRANSCODE variant: the input buffer, the BC blocks and the tables.
struct TranscodeDescriptors {
    VkDescriptorBufferInfo buffer;
    VkDescriptorBufferInfo blocks;
    VkDescriptorBufferInfo luts;
};

/// ASTC's 2D block sizes (textures/astc_luts.cpp has a partition table for each).
constexpr std::array<std::array<u32, 2>, 14> TexelBlockSizes{{
    {4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8},
    {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12},
}};

/// nvn_direct_astc_level::bc3 (vk_nvn_direct_astc.h): the target, and how its blocks are written.
constexpr u32 TargetBc1 = 0;
constexpr u32 TargetBc3 = 1;
constexpr u32 TargetBc4 = 3;
constexpr u32 TargetLast = 4;
constexpr u32 TargetBc7 = 2;
constexpr u32 LevelTranscode = 0x200;
constexpr u32 LevelDirect = 0x400;
/// EglantinePS5 (DM_VK_ASTC_VIEW_ASYNC, vka_tex.c): with LevelDirect, tile_context is the slot (a 64-bit handle) the replay's
/// vk-bview thread writes the level's block view into, now or later: read when the batch's levels are encoded (LaterView).
constexpr u32 LevelViewLater = 0x800;
/// A view slot's value (written by the replay's vk-bview thread with a release store)
u64 LoadSlot(const u64* slot) {
#if defined(__GNUC__) || defined(__clang__)
    return __atomic_load_n(slot, __ATOMIC_ACQUIRE); // (the console's libc++ has no std::atomic_ref)
#else
    return std::atomic_ref<u64>(*const_cast<u64*>(slot)).load(std::memory_order_acquire);
#endif
}
u32 TargetOf(const nvn_direct_astc_level& level) {
    return static_cast<u32>(level.bc3) & 0xFFU;
}
/// A block's bytes.
u32 TargetBytes(u32 target) {
    return target == TargetBc1 || target == TargetBc4 ? 8U : 16U;
}

/// The replay's switches (vka_tex.c): the targets and the path this run may ask for.
bool EnvIs(const char* name, const char* wanted) {
    const char* const value = std::getenv(name);
    return value != nullptr && std::strcmp(value, wanted) == 0;
}
bool TranscodeWanted() {
    return EnvIs("DM_VK_ASTC_TRANSCODE", "1");
}
/// EglantinePS5 (boot time): with no driver cache (the first launch, a cold one) the ~20 programs made here took 1.85 s
/// on the PS5 before the game could start (warm: ~20 ms). EDEN_NX2_ASTC_PAR_MAKE (default 1; 0 = one after another, as
/// before): the programs made before the replay starts that do not depend on each other are made at once on threads of
/// their own (decoder, BC1 / BC3 and BC7 encoders; the batch's two encoders; the direct write's two).
bool ParallelMake() {
    static const bool on = [] {
        const char* const value = std::getenv("EDEN_NX2_ASTC_PAR_MAKE");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}
/// EglantinePS5 (boot time), EDEN_NX2_ASTC_AHEAD_LATER (default 1; 0 = in the constructor, as before): the pipelines
/// made ahead of their first texture for the common block sizes (the texel decoder's, the batch's decoders,
/// the transcoder's where asked) are made after the constructor on a thread of its own (vk-astcahead), holding the
/// lock Record and Flush take: the game's first ASTC texture comes seconds later (a racing game: ~5 s after its code starts), and
/// one that came sooner would wait for them as it waited for the constructor. Each is the one its first texture would
/// make (the same "tried" flags), so nothing else changes.
bool AheadLater() {
    static const bool on = [] {
        const char* const value = std::getenv("EDEN_NX2_ASTC_AHEAD_LATER");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}
/// EglantinePS5 (first-draw stalls), EDEN_NX2_ASTC_AHEAD_ALL (default 1; 0 = the common block sizes only, as before): the same
/// thread then makes the decoders of the other block sizes too, outside the lock. Each was compiled by the replay thread at
/// the size's first texture (a digging game's 47 s frame spent ~570 ms recording 1645 levels in every run, against
/// ~0.001 ms a level elsewhere). A size its first texture meets sooner is made there, as before: nothing waits for this.
bool AheadAll() {
    static const bool on = [] {
        const char* const value = std::getenv("EDEN_NX2_ASTC_AHEAD_ALL");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}
/// The blocks of an ASTC_SHARED workgroup: one from 36 texels a block, 2 x 2 below
constexpr u32 SharedBlocks(u32 block_width, u32 block_height) {
    return block_width * block_height >= 36 ? 1U : 4U;
}
constexpr std::array<std::array<u32, 2>, 4> CommonBlockSizes{{{4, 4}, {5, 5}, {6, 6}, {8, 8}}};
/// make(), run on a thread of its own (2 MiB stack: the console's default one is too small for the driver's compiler)
/// when ParallelMake and one starts, else by get() (as before: in order). get() gives its result or throws its
/// exception; the destructor waits for a started one (it may use what the caller's frame holds).
template <typename R>
class Later {
public:
    template <typename F>
    explicit Later(F&& make)
        : task{std::make_shared<std::packaged_task<R()>>(std::forward<F>(make))}, result{task->get_future()} {
        if (ParallelMake()) {
            started = Common::StartDetachedThread([task = task] { (*task)(); });
        }
    }
    Later(Later&&) = default;
    Later& operator=(Later&&) = delete;
    Later(const Later&) = delete;
    Later& operator=(const Later&) = delete;
    ~Later() {
        if (started && result.valid()) {
            result.wait();
        }
    }
    R get() {
        if (!started) {
            started = true;
            (*task)();
        }
        return result.get();
    }

private:
    std::shared_ptr<std::packaged_task<R()>> task;
    std::future<R> result;
    bool started = false;
};
template <typename F>
auto MakeLater(F&& make) {
    return Later<decltype(make())>(std::forward<F>(make));
}
void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value != nullptr ? value : "");
#else
    if (value != nullptr) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

/// EDEN_NX2_ASTC_DECODER: 0 astc_decoder.comp, 1 astc_decoder_texel.comp, 2 (default since pgo-use140) its ASTC_SHARED variant for
/// blocks of 36 texels and more, 3 for every block size.
u32 DecoderMode() {
    const char* const value = std::getenv("EDEN_NX2_ASTC_DECODER");
    return value == nullptr ? 2U : static_cast<u32>(std::clamp(std::atoi(value), 0, 3));
}
bool TexelDecoderWanted() {
    return DecoderMode() != 0;
}

/// EDEN_PS5_ASTC_STATS=1: the driver's statistics of a program (registers, spills, scratch, waves), where the device
/// gives them (the pipeline made with VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR).
void LogStatistics(const Device& device, VkPipeline pipeline, const std::string& name) {
    if (!device.IsKhrPipelineExecutablePropertiesEnabled() || pipeline == VK_NULL_HANDLE) {
        return;
    }
    try {
        const vk::Device& dev = device.GetLogical();
        const auto executables = dev.GetPipelineExecutablePropertiesKHR(pipeline);
        for (u32 e = 0; e < static_cast<u32>(executables.size()); ++e) {
            std::string line;
            for (const auto& s : dev.GetPipelineExecutableStatisticsKHR(pipeline, e)) {
                u64 v = 0;
                switch (s.format) {
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR: v = s.value.b32; break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR: v = static_cast<u64>(s.value.i64); break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR: v = s.value.u64; break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR: v = static_cast<u64>(s.value.f64); break;
                default: break;
                }
                line += std::string(s.name) + "=" + std::to_string(v) + " ";
            }
            LOG_INFO(Render_Vulkan, "NVN2 direct ASTC program {} statistics: {}", name, line);
        }
    } catch (const std::exception& exception) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct ASTC program {} statistics: {}", name, exception.what());
    }
}
VkPipelineCreateFlags StatisticsFlags(const Device& device) {
    return device.IsKhrPipelineExecutablePropertiesEnabled()
               ? VkPipelineCreateFlags{VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR}
               : VkPipelineCreateFlags{};
}

struct ComputeProgram {
    vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout layout;
    vk::DescriptorUpdateTemplate update_template;
    vk::ShaderModule module;
    vk::Pipeline pipeline;
};

ComputeProgram MakeProgram(const Device& device, u32 buffer_binding, u32 image_binding,
                           u32 push_size, std::span<const u32> code, u32 measure_mode = 0) {
    const vk::Device& dev = device.GetLogical();
    const std::array<VkDescriptorSetLayoutBinding, 2> bindings{{
        {buffer_binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
         nullptr},
        {image_binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT,
         nullptr},
    }};
    ComputeProgram program;
    program.set_layout = dev.CreateDescriptorSetLayout({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    });
    const VkPushConstantRange push_range{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size};
    program.layout = dev.CreatePipelineLayout({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = program.set_layout.address(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    });
    const std::array<VkDescriptorUpdateTemplateEntry, 2> entries{{
        {buffer_binding, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         offsetof(TileDescriptors, buffer), sizeof(TileDescriptors)},
        {image_binding, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, offsetof(TileDescriptors, image),
         sizeof(TileDescriptors)},
    }};
    program.update_template = dev.CreateDescriptorUpdateTemplate({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .descriptorUpdateEntryCount = static_cast<u32>(entries.size()),
        .pDescriptorUpdateEntries = entries.data(),
        .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR,
        .descriptorSetLayout = *program.set_layout,
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE,
        .pipelineLayout = *program.layout,
        .set = 0,
    });
    program.module = dev.CreateShaderModule({
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .codeSize = code.size_bytes(),
        .pCode = code.data(),
    });
    const bool stats = device.IsKhrPipelineExecutablePropertiesEnabled();
    // EglantinePS5: astc_decoder.comp's MEASURE_MODE (constant 0), EDEN_NX2_ASTC_MEASURE: measurement only
    const VkSpecializationMapEntry measure_entry{0, 0, sizeof(u32)};
    const VkSpecializationInfo measure_info{1, &measure_entry, sizeof(u32), &measure_mode};
    program.pipeline = dev.CreateComputePipeline(
        {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = stats ? VkPipelineCreateFlags{VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR} : 0,
            .stage{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = *program.module,
                .pName = "main",
                .pSpecializationInfo = measure_mode != 0 ? &measure_info : nullptr,
            },
            .layout = *program.layout,
            .basePipelineHandle = {},
            .basePipelineIndex = 0,
        },
        device.StaticPipelineCache());
    // EglantinePS5 (EDEN_PS5_ASTC_STATS=1): the driver's statistics of the program (registers, spills, scratch, waves)
    if (stats) {
        try {
            const auto executables = dev.GetPipelineExecutablePropertiesKHR(*program.pipeline);
            for (u32 e = 0; e < static_cast<u32>(executables.size()); ++e) {
                std::string line;
                for (const auto& s : dev.GetPipelineExecutableStatisticsKHR(*program.pipeline, e)) {
                    u64 v = 0;
                    switch (s.format) {
                    case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR: v = s.value.b32; break;
                    case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR: v = static_cast<u64>(s.value.i64); break;
                    case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR: v = s.value.u64; break;
                    case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR: v = static_cast<u64>(s.value.f64); break;
                    default: break;
                    }
                    line += std::string(s.name) + "=" + std::to_string(v) + " ";
                }
                LOG_INFO(Render_Vulkan, "NVN2 direct ASTC program ({} bytes of SPIR-V) statistics: {}", code.size_bytes(), line);
            }
        } catch (const std::exception& exception) {
            LOG_ERROR(Render_Vulkan, "NVN2 direct ASTC program statistics: {}", exception.what());
        }
    }
    return program;
}

// EglantinePS5 (measurement only, wrong pictures): EDEN_NX2_ASTC_SKIP=1 records no BC encodes, =2 no ASTC decodes, to split
// the GPU time of upload batches (DM_VK_UPLOAD_GPU_TIME) between the two
u32 SkipMode() {
    static const u32 mode = [] {
        const char* value = std::getenv("EDEN_NX2_ASTC_SKIP");
        return value != nullptr ? static_cast<u32>(std::atoi(value)) : 0U;
    }();
    return mode;
}

void MemoryBarrier(const vk::CommandBuffer& cmdbuf, VkPipelineStageFlags src,
                   VkAccessFlags src_access, VkPipelineStageFlags dst, VkAccessFlags dst_access) {
    cmdbuf.PipelineBarrier(src, dst, 0,
                           VkMemoryBarrier{
                               .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .pNext = nullptr,
                               .srcAccessMask = src_access,
                               .dstAccessMask = dst_access,
                           });
}

} // Anonymous namespace

NvnDirectAstc::NvnDirectAstc(const Device& device_, MemoryAllocator& memory_allocator_)
    : device{device_}, memory_allocator{memory_allocator_} {
    // astc_decoder.comp: input buffer at binding 0, output image at 1 (BINDING_*); bc_encoder.comp:
    // source image at 0, output buffer at 1.
    // (EglantinePS5, EDEN_NX2_ASTC_PAR_MAKE: the encoders on threads of their own while the decoder is made here)
    auto encode_later = MakeLater([this] {
        return MakeProgram(device, 1, 0, sizeof(BcEncoderPushConstants), BC_ENCODER_COMP_SPV);
    });
    auto encode7_later = MakeLater([this] {
        return MakeProgram(device, 1, 0, sizeof(BcEncoderPushConstants), BC7_ENCODER_COMP_SPV);
    });
    ComputeProgram decode = MakeProgram(device, 0, 1, sizeof(AstcPushConstants),
                                        ASTC_DECODER_COMP_SPV);
    if (const char* const measure = std::getenv("EDEN_NX2_ASTC_MEASURE"); measure != nullptr && std::atoi(measure) > 0) {
        ComputeProgram measured = MakeProgram(device, 0, 1, sizeof(AstcPushConstants), ASTC_DECODER_COMP_SPV,
                                              static_cast<u32>(std::atoi(measure)));
        decode_measure_pipeline = std::move(measured.pipeline);
    }
    ComputeProgram encode = encode_later.get();
    decode_set_layout = std::move(decode.set_layout);
    decode_layout = std::move(decode.layout);
    decode_template = std::move(decode.update_template);
    decode_module = std::move(decode.module);
    decode_pipeline = std::move(decode.pipeline);
    // (decode_measure_pipeline's layout and module are the same as decode's: same SPIR-V, same bindings)
    encode_set_layout = std::move(encode.set_layout);
    encode_layout = std::move(encode.layout);
    encode_template = std::move(encode.update_template);
    encode_module = std::move(encode.module);
    encode_pipeline = std::move(encode.pipeline);
    MakeTexelDecoder();
    // EglantinePS5: bc7_encoder.comp (BC7, BC4, BC5) and the transcoder; DM_VK_ASTC_HOST tells the
    // replay what this host records (bit 0 those targets, bit 2 the transcoder), so it only
    // makes images it can fill and only asks for the paths there are
    try {
        ComputeProgram encode7 = encode7_later.get();
        encode7_set_layout = std::move(encode7.set_layout);
        encode7_layout = std::move(encode7.layout);
        encode7_template = std::move(encode7.update_template);
        encode7_module = std::move(encode7.module);
        encode7_pipeline = std::move(encode7.pipeline);
    } catch (const std::exception& exception) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: bc7_encoder.comp not made ({}): ASTC stays BC1 / BC3", exception.what());
        encode7_pipeline = {};
    }
    MakeTranscode();
    MakeBatch();
    // (bit 3: the direct write, DM_VK_ASTC_DIRECT_WRITE: of every target, BC1 and BC3 too; EglantinePS5, bit 4: its views
    // may come as slots read at the flush, LevelViewLater, DM_VK_ASTC_VIEW_ASYNC)
    SetEnv("DM_VK_ASTC_HOST",
           std::to_string((encode7_pipeline ? 1U | (transcode ? 4U : 0U) : 0U) | (direct ? 8U | 16U : 0U))
               .c_str());
    // EglantinePS5 (boot time, EDEN_NX2_ASTC_AHEAD_LATER): the pipelines made ahead of their first texture, from here on,
    // on a thread with a 2 MiB stack (the console's default one is too small for the driver's compiler; made here if
    // none starts). The thread touches nothing of this object after it says it is done.
    if (!ahead.empty()) {
        auto done = std::make_shared<std::promise<void>>();
        ahead_done = done->get_future();
        const auto run = [this] {
            const auto start = std::chrono::steady_clock::now();
            {
                std::scoped_lock lock{mutex};
                try {
                    for (const auto step : ahead) {
                        (this->*step)();
                    }
                } catch (const std::exception& exception) {
                    LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC pipelines made ahead: {} (the rest at their first "
                                             "texture)", exception.what());
                }
            }
            LOG_INFO(Render_Vulkan, "NVN2 direct mode: ASTC pipelines for the common block sizes made after the replay's "
                                    "setup in {:.0f} ms on a thread of their own (EDEN_NX2_ASTC_AHEAD_LATER)",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        };
        if (!Common::StartDetachedThread([this, run, done] {
                Common::SetCurrentThreadName("vk-astcahead");
                run();
                if (AheadAll()) {
                    MakeOthersAhead();
                }
                done->set_value();
            })) {
            run();
            done->set_value();
        }
    }
}

NvnDirectAstc::~NvnDirectAstc() {
    // (the pipelines made ahead use this object: their thread is done first)
    if (ahead_done.valid()) {
        ahead_stop.store(true, std::memory_order_relaxed);
        ahead_done.wait();
    }
}

void NvnDirectAstc::MakeTexelAhead() {
    for (const auto& size : CommonBlockSizes) {
        u32 partition_base = 0;
        u32 group_side = 0;
        TexelPipeline(size[0], size[1], partition_base, group_side);
    }
}

void NvnDirectAstc::MakeTranscodeAhead() {
    TranscodePipeline();
}

void NvnDirectAstc::MakeBatchAhead() {
    for (const auto& size : CommonBlockSizes) {
        u32 key = 0;
        u32 partition_base = 0;
        u32 group_side = 0;
        BatchPipeline(size[0], size[1], key, partition_base, group_side);
    }
}

void NvnDirectAstc::Ahead(void (NvnDirectAstc::*step)()) {
    if (AheadLater()) {
        ahead.push_back(step);
    } else {
        (this->*step)();
    }
}

void NvnDirectAstc::MakeTexelDecoder() {
    if (!TexelDecoderWanted()) {
        LOG_INFO(Render_Vulkan, "NVN2 direct mode: ASTC decoded by astc_decoder.comp (EDEN_NX2_ASTC_DECODER=0)");
        return;
    }
    // Nothing here may stop the replay's ASTC textures: without it astc_decoder.comp decodes them.
    try {
        const vk::Device& dev = device.GetLogical();
        const std::array<VkDescriptorSetLayoutBinding, 3> bindings{{
            {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        }};
        texel_set_layout = dev.CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
        const VkPushConstantRange push_range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(TexelPushConstants)};
        texel_layout = dev.CreatePipelineLayout({
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .setLayoutCount = 1,
            .pSetLayouts = texel_set_layout.address(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push_range,
        });
        const std::array<VkDescriptorUpdateTemplateEntry, 3> entries{{
            {0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(TexelDescriptors, buffer),
             sizeof(TexelDescriptors)},
            {1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, offsetof(TexelDescriptors, image),
             sizeof(TexelDescriptors)},
            {2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(TexelDescriptors, luts),
             sizeof(TexelDescriptors)},
        }};
        texel_template = dev.CreateDescriptorUpdateTemplate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .descriptorUpdateEntryCount = static_cast<u32>(entries.size()),
            .pDescriptorUpdateEntries = entries.data(),
            .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR,
            .descriptorSetLayout = *texel_set_layout,
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE,
            .pipelineLayout = *texel_layout,
            .set = 0,
        });
        const std::span<const u32> code{ASTC_DECODER_TEXEL_COMP_SPV};
        texel_module = dev.CreateShaderModule({
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .codeSize = code.size_bytes(),
            .pCode = code.data(),
        });
        // EglantinePS5 (EDEN_NX2_ASTC_DECODER=2 or 3): the ASTC_SHARED variant's module; without it the texel decoder
        decoder_mode = DecoderMode();
        if (decoder_mode >= 2) {
            try {
                const std::span<const u32> shared_code{ASTC_DECODER_SHARED_COMP_SPV};
                shared_module = dev.CreateShaderModule({
                    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .codeSize = shared_code.size_bytes(),
                    .pCode = shared_code.data(),
                });
            } catch (const std::exception& exception) {
                LOG_ERROR(Render_Vulkan, "NVN2 direct mode: shared-memory ASTC decoder not made ({}): the texel decoder",
                          exception.what());
                decoder_mode = 1;
            }
        }
        const std::vector<u32> luts = Tegra::Texture::ASTC::MakeDecoderLuts();
        const std::size_t lut_bytes = luts.size() * sizeof(u32);
        texel_luts = memory_allocator.TryCreateBuffer(
            {
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .size = lut_bytes,
                .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
            },
            MemoryUsage::Upload);
        if (!texel_luts || texel_luts.Mapped().size() < lut_bytes) {
            LOG_ERROR(Render_Vulkan, "NVN2 direct mode: no buffer for the ASTC texel decoder's tables: astc_decoder.comp decodes");
            texel_luts = {};
            return;
        }
        std::memcpy(texel_luts.Mapped().data(), luts.data(), lut_bytes);
        texel_decoder = true;
        // The common block sizes' pipelines now (EglantinePS5: or just after the setup, EDEN_NX2_ASTC_AHEAD_LATER), not
        // at their first texture
        Ahead(&NvnDirectAstc::MakeTexelAhead);
        LOG_INFO(Render_Vulkan, "NVN2 direct mode: ASTC decoded by astc_decoder_texel.comp, a thread per texel "
                                "(EDEN_NX2_ASTC_DECODER={}; 0: astc_decoder.comp, 2 / 3: a block's weights and endpoints "
                                "read once a block, for blocks of 36 texels and more / every size)", decoder_mode);
    } catch (const std::exception& exception) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC texel decoder not made ({}): astc_decoder.comp decodes",
                  exception.what());
        texel_decoder = false;
    }
}

void NvnDirectAstc::MakeBatch() {
    // (not under the measurement modes: EDEN_NX2_ASTC_SKIP leaves out one of the two passes level by level)
    if (!BatchWanted() || !texel_decoder || SkipMode() != 0) {
        LOG_INFO(Render_Vulkan, "NVN2 direct mode: small ASTC levels decoded and encoded a dispatch each "
                                "(DM_VK_ASTC_BATCH=0, the measurement modes or no texel decoder)");
        return;
    }
    // Nothing here may stop the replay's ASTC textures: without it every level takes its own dispatches.
    try {
        const vk::Device& dev = device.GetLogical();
        const vk::DeviceDispatch& dld = device.GetDispatchLoader();
        cmd_update_buffer = reinterpret_cast<PFN_vkCmdUpdateBuffer>(dld.vkGetDeviceProcAddr(*dev, "vkCmdUpdateBuffer"));
        if (cmd_update_buffer == nullptr) {
            LOG_ERROR(Render_Vulkan, "NVN2 direct mode: no vkCmdUpdateBuffer: small ASTC levels a dispatch each");
            return;
        }
        const VkPushConstantRange push_range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(BatchPushConstants)};
        const auto make_layout = [&](std::span<const VkDescriptorSetLayoutBinding> bindings,
                                     std::span<const VkDescriptorUpdateTemplateEntry> entries,
                                     vk::DescriptorSetLayout& set_layout, vk::PipelineLayout& layout,
                                     vk::DescriptorUpdateTemplate& update_template) {
            set_layout = dev.CreateDescriptorSetLayout({
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                .pNext = nullptr,
                .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                .bindingCount = static_cast<u32>(bindings.size()),
                .pBindings = bindings.data(),
            });
            layout = dev.CreatePipelineLayout({
                .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .setLayoutCount = 1,
                .pSetLayouts = set_layout.address(),
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &push_range,
            });
            update_template = dev.CreateDescriptorUpdateTemplate({
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .descriptorUpdateEntryCount = static_cast<u32>(entries.size()),
                .pDescriptorUpdateEntries = entries.data(),
                .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR,
                .descriptorSetLayout = *set_layout,
                .pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE,
                .pipelineLayout = *layout,
                .set = 0,
            });
        };
        const auto make_module = [&](std::span<const u32> code) {
            return dev.CreateShaderModule({
                .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .codeSize = code.size_bytes(),
                .pCode = code.data(),
            });
        };
        // The decoder: the input buffer, the slots, the tables, the batch's table
        const std::array<VkDescriptorSetLayoutBinding, 4> decode_bindings{{
            {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        }};
        const std::array<VkDescriptorUpdateTemplateEntry, 4> decode_entries{{
            {0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(BatchDecodeDescriptors, buffer), sizeof(BatchDecodeDescriptors)},
            {1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, offsetof(BatchDecodeDescriptors, image), sizeof(BatchDecodeDescriptors)},
            {2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(BatchDecodeDescriptors, luts), sizeof(BatchDecodeDescriptors)},
            {3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(BatchDecodeDescriptors, table), sizeof(BatchDecodeDescriptors)},
        }};
        make_layout(decode_bindings, decode_entries, batch_decode_set_layout, batch_decode_layout, batch_decode_template);
        batch_texel_module = make_module(ASTC_DECODER_BATCH_COMP_SPV);
        if (shared_module) {
            batch_shared_module = make_module(ASTC_DECODER_SHARED_BATCH_COMP_SPV);
        }
        // The encoders (bc_encoder.comp's bindings: the slots at 0, the BC buffer at 1), the batch's table
        const std::array<VkDescriptorSetLayoutBinding, 3> encode_bindings{{
            {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        }};
        const std::array<VkDescriptorUpdateTemplateEntry, 3> encode_entries{{
            {0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, offsetof(BatchEncodeDescriptors, image), sizeof(BatchEncodeDescriptors)},
            {1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(BatchEncodeDescriptors, buffer), sizeof(BatchEncodeDescriptors)},
            {3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(BatchEncodeDescriptors, table), sizeof(BatchEncodeDescriptors)},
        }};
        make_layout(encode_bindings, encode_entries, batch_encode_set_layout, batch_encode_layout, batch_encode_template);
        const auto make_pipeline = [&](const vk::ShaderModule& module) {
            return dev.CreateComputePipeline(
                {
                    .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = StatisticsFlags(device),
                    .stage{
                        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                        .pNext = nullptr,
                        .flags = 0,
                        .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                        .module = *module,
                        .pName = "main",
                        .pSpecializationInfo = nullptr,
                    },
                    .layout = *batch_encode_layout,
                    .basePipelineHandle = {},
                    .basePipelineIndex = 0,
                },
                device.StaticPipelineCache());
        };
        batch_encode_module = make_module(BC_ENCODER_BATCH_COMP_SPV);
        if (encode7_pipeline) {
            batch_encode7_module = make_module(BC7_ENCODER_BATCH_COMP_SPV);
        }
        // (EglantinePS5, EDEN_NX2_ASTC_PAR_MAKE: the BC7 one on a thread of its own meanwhile)
        auto encode7_made = MakeLater([&] {
            return encode7_pipeline ? make_pipeline(batch_encode7_module) : vk::Pipeline{};
        });
        batch_encode_pipeline = make_pipeline(batch_encode_module);
        LogStatistics(device, *batch_encode_pipeline, "bc_encoder.comp ASTC_BATCH");
        batch_encode7_pipeline = encode7_made.get();
        if (batch_encode7_pipeline) {
            LogStatistics(device, *batch_encode7_pipeline, "bc7_encoder.comp ASTC_BATCH");
        }
        // The table: a decode and an encode entry for each slot, in each of two halves (a flush writes one)
        const VkDeviceSize alignment = std::max<VkDeviceSize>(device.GetStorageBufferAlignment(), 16);
        table_stride = (VkDeviceSize{SmallSlots} * (AstcBatch::DecodeWords + AstcBatch::EncodeWords) * sizeof(u32) +
                        alignment - 1) / alignment * alignment;
        batch_table = memory_allocator.TryCreateBuffer(
            {
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .size = 2 * table_stride,
                .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
            },
            MemoryUsage::DeviceLocal);
        if (!batch_table) {
            LOG_ERROR(Render_Vulkan, "NVN2 direct mode: no buffer for the ASTC batch table: small levels a dispatch each");
            return;
        }
        const VkPhysicalDeviceProperties properties = device.GetPhysical().GetProperties();
        batch_max_row = std::max(1U, std::min(properties.limits.maxComputeWorkGroupCount[0], 65535U));
        batch_levels.reserve(SmallSlots);
        batch_copies.reserve(SmallSlots);
        batch = true;
        // The common block sizes' pipelines now, as the texel decoder's (EglantinePS5: or just after the setup)
        Ahead(&NvnDirectAstc::MakeBatchAhead);
        LOG_INFO(Render_Vulkan, "NVN2 direct mode: small ASTC levels decoded, encoded and copied at the flush, a dispatch "
                                "for all the levels of a program (DM_VK_ASTC_BATCH=1; 0: a dispatch a level)");
        MakeDirect();
    } catch (const std::exception& exception) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC batch programs not made ({}): small levels a dispatch each",
                  exception.what());
        batch = false;
    }
}

void NvnDirectAstc::MakeDirect() {
    // What the direct write needs of the device: block views written without a format, an array of them indexed by a
    // workgroup's level, the batch encoders' three descriptors and DirectViews views pushed at once, and storage use of
    // the views' formats (the replay checks each BC image's block-texel and storage use where it makes one: vka_tex.c)
    const VkPhysicalDeviceFeatures features = device.GetPhysical().GetFeatures();
    const auto storage = [&](VkFormat format) {
        return (device.GetPhysical().GetFormatProperties(format).optimalTilingFeatures &
                VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    };
    const bool without_format = features.shaderStorageImageWriteWithoutFormat == VK_TRUE;
    const bool indexing = features.shaderStorageImageArrayDynamicIndexing == VK_TRUE;
    const u32 pushable = device.MaxPushDescriptors();
    const bool wide = storage(VK_FORMAT_R32G32B32A32_UINT);
    const bool narrow = storage(VK_FORMAT_R32G32_UINT);
    const bool wanted = DirectWanted();
    const bool supported = without_format && indexing && pushable >= AstcBatch::DirectViews + 3 && wide && narrow;
    LOG_INFO(Render_Vulkan, "NVN2 direct mode: ASTC direct write (DM_VK_ASTC_DIRECT_WRITE): {}; the device: storage "
                            "writes without a format {}, storage image arrays indexed {}, push descriptors {} (needs {}), "
                            "R32G32B32A32_UINT storage {}, R32G32_UINT storage {}",
             !wanted ? "off (=0): small levels copied" : supported ? "small levels written into their images" : "not supported: copied",
             without_format, indexing, pushable, AstcBatch::DirectViews + 3, wide, narrow);
    if (!wanted || !supported) {
        return;
    }
    try {
        const vk::Device& dev = device.GetLogical();
        const std::array<VkDescriptorSetLayoutBinding, 4> bindings{{
            {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, AstcBatch::DirectViews, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        }};
        direct_set_layout = dev.CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
        const VkPushConstantRange push_range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(BatchPushConstants)};
        direct_layout = dev.CreatePipelineLayout({
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .setLayoutCount = 1,
            .pSetLayouts = direct_set_layout.address(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push_range,
        });
        const std::array<VkDescriptorUpdateTemplateEntry, 4> entries{{
            {0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, offsetof(DirectEncodeDescriptors, image), sizeof(DirectEncodeDescriptors)},
            {1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(DirectEncodeDescriptors, buffer), sizeof(DirectEncodeDescriptors)},
            {3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(DirectEncodeDescriptors, table), sizeof(DirectEncodeDescriptors)},
            {4, 0, AstcBatch::DirectViews, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, offsetof(DirectEncodeDescriptors, views),
             sizeof(VkDescriptorImageInfo)},
        }};
        direct_template = dev.CreateDescriptorUpdateTemplate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .descriptorUpdateEntryCount = static_cast<u32>(entries.size()),
            .pDescriptorUpdateEntries = entries.data(),
            .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR,
            .descriptorSetLayout = *direct_set_layout,
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE,
            .pipelineLayout = *direct_layout,
            .set = 0,
        });
        const auto make = [&](std::span<const u32> code, vk::ShaderModule& module, const char* name) {
            module = dev.CreateShaderModule({
                .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .codeSize = code.size_bytes(),
                .pCode = code.data(),
            });
            vk::Pipeline pipeline = dev.CreateComputePipeline(
                {
                    .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = StatisticsFlags(device),
                    .stage{
                        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                        .pNext = nullptr,
                        .flags = 0,
                        .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                        .module = *module,
                        .pName = "main",
                        .pSpecializationInfo = nullptr,
                    },
                    .layout = *direct_layout,
                    .basePipelineHandle = {},
                    .basePipelineIndex = 0,
                },
                device.StaticPipelineCache());
            LogStatistics(device, *pipeline, name);
            return pipeline;
        };
        // (EglantinePS5, EDEN_NX2_ASTC_PAR_MAKE: the BC7 one on a thread of its own meanwhile)
        auto direct7_made = MakeLater([&] {
            return batch_encode7_pipeline ? make(BC7_ENCODER_DIRECT_COMP_SPV, direct7_module, "bc7_encoder.comp ASTC_DIRECT")
                                          : vk::Pipeline{};
        });
        direct_pipeline = make(BC_ENCODER_DIRECT_COMP_SPV, direct_module, "bc_encoder.comp ASTC_DIRECT");
        direct7_pipeline = direct7_made.get();
        direct = true;
    } catch (const std::exception& exception) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC direct encoders not made ({}): small levels copied",
                  exception.what());
        direct = false;
    }
}

bool NvnDirectAstc::WantsShared(u32 block_width, u32 block_height) const {
    return shared_module && (decoder_mode >= 3 || block_width * block_height >= 36);
}

vk::Pipeline NvnDirectAstc::CompileBatch(std::size_t index, bool shared) const {
    const auto [block_width, block_height] = TexelBlockSizes[index];
    const vk::ShaderModule& module = shared ? batch_shared_module : batch_texel_module;
    // (TexelPipeline's: ASTC_SHARED's local size z is the blocks of a group, 1 or 4; the texel decoder's is 4)
    const std::array<u32, 3> local_size{block_width, block_height, !shared || block_width * block_height < 36 ? 4U : 1U};
    const std::array<VkSpecializationMapEntry, 3> map{{
        {0, 0, sizeof(u32)},
        {1, sizeof(u32), sizeof(u32)},
        {2, 2 * sizeof(u32), sizeof(u32)},
    }};
    const VkSpecializationInfo specialization{shared ? 3U : 2U, map.data(),
                                              (shared ? 3U : 2U) * sizeof(u32), local_size.data()};
    vk::Pipeline pipeline = device.GetLogical().CreateComputePipeline(
        {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = StatisticsFlags(device),
            .stage{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = *module,
                .pName = "main",
                .pSpecializationInfo = &specialization,
            },
            .layout = *batch_decode_layout,
            .basePipelineHandle = {},
            .basePipelineIndex = 0,
        },
        device.StaticPipelineCache());
    LogStatistics(device, *pipeline,
                  fmt::format("astc_decoder_texel.comp{} ASTC_BATCH {}x{}", shared ? " ASTC_SHARED" : "",
                              block_width, block_height));
    return pipeline;
}

vk::Pipeline NvnDirectAstc::CompileShared(std::size_t index) const {
    const auto [block_width, block_height] = TexelBlockSizes[index];
    const u32 blocks = SharedBlocks(block_width, block_height);
    const VkPhysicalDeviceProperties properties = device.GetPhysical().GetProperties();
    const auto& limits = properties.limits;
    if (limits.maxComputeWorkGroupInvocations < block_width * block_height * blocks ||
        limits.maxComputeWorkGroupSize[0] < block_width || limits.maxComputeWorkGroupSize[1] < block_height ||
        limits.maxComputeWorkGroupSize[2] < blocks || limits.maxComputeSharedMemorySize < 2048) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: workgroups of {}x{}x{} with 2 KiB shared are beyond the "
                                 "device: the texel decoder decodes ASTC {}x{}", block_width, block_height,
                  blocks, block_width, block_height);
        return {};
    }
    const std::array<u32, 3> local_size{block_width, block_height, blocks};
    const std::array<VkSpecializationMapEntry, 3> map{{
        {0, 0, sizeof(u32)},
        {1, sizeof(u32), sizeof(u32)},
        {2, 2 * sizeof(u32), sizeof(u32)},
    }};
    const VkSpecializationInfo specialization{static_cast<u32>(map.size()), map.data(),
                                              sizeof(local_size), local_size.data()};
    vk::Pipeline pipeline = device.GetLogical().CreateComputePipeline(
        {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = StatisticsFlags(device),
            .stage{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = *shared_module,
                .pName = "main",
                .pSpecializationInfo = &specialization,
            },
            .layout = *texel_layout,
            .basePipelineHandle = {},
            .basePipelineIndex = 0,
        },
        device.StaticPipelineCache());
    LogStatistics(device, *pipeline,
                  fmt::format("astc_decoder_texel.comp ASTC_SHARED {}x{}x{}", block_width, block_height, blocks));
    return pipeline;
}

vk::Pipeline NvnDirectAstc::CompileTexel(std::size_t index) const {
    const auto [block_width, block_height] = TexelBlockSizes[index];
    // A workgroup is 2 x 2 blocks: the block's width x its height x 4 invocations
    const VkPhysicalDeviceProperties properties = device.GetPhysical().GetProperties();
    const auto& limits = properties.limits;
    if (limits.maxComputeWorkGroupInvocations < block_width * block_height * 4 ||
        limits.maxComputeWorkGroupSize[0] < block_width ||
        limits.maxComputeWorkGroupSize[1] < block_height || limits.maxComputeWorkGroupSize[2] < 4) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: workgroups of {}x{}x4 are beyond the device: astc_decoder.comp "
                                 "decodes ASTC {}x{}", block_width, block_height, block_width, block_height);
        return {};
    }
    const std::array<u32, 2> local_size{block_width, block_height};
    const std::array<VkSpecializationMapEntry, 2> map{{
        {0, 0, sizeof(u32)},
        {1, sizeof(u32), sizeof(u32)},
    }};
    const VkSpecializationInfo specialization{static_cast<u32>(map.size()), map.data(),
                                              sizeof(local_size), local_size.data()};
    vk::Pipeline pipeline = device.GetLogical().CreateComputePipeline(
        {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = StatisticsFlags(device),
            .stage{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = *texel_module,
                .pName = "main",
                .pSpecializationInfo = &specialization,
            },
            .layout = *texel_layout,
            .basePipelineHandle = {},
            .basePipelineIndex = 0,
        },
        device.StaticPipelineCache());
    LogStatistics(device, *pipeline,
                  fmt::format("astc_decoder_texel.comp {}x{}x4", block_width, block_height));
    return pipeline;
}

// EglantinePS5 (EDEN_NX2_ASTC_AHEAD_ALL): the block sizes the common ones leave out, on vk-astcahead: what TexelPipeline and
// BatchPipeline would make at each one's first texture, compiled outside the lock (the members read are the constructor's)
// and put in place under it, unless that texture came first
void NvnDirectAstc::MakeOthersAhead() {
    const auto start = std::chrono::steady_clock::now();
    u32 made = 0;
    const auto put = [this, &made](vk::Pipeline&& pipeline, vk::Pipeline& slot, bool& tried) {
        if (!pipeline) {
            return;
        }
        std::scoped_lock lock{mutex};
        if (!tried) {
            tried = true;
            slot = std::move(pipeline);
            ++made;
        }
    };
    const auto wanted = [this](const vk::Pipeline& slot, const bool& tried) {
        std::scoped_lock lock{mutex};
        return !slot && !tried && !ahead_stop.load(std::memory_order_relaxed);
    };
    for (std::size_t i = 0; i < TexelBlockSizes.size() && texel_decoder; ++i) {
        const auto [block_width, block_height] = TexelBlockSizes[i];
        if (std::ranges::find(CommonBlockSizes, TexelBlockSizes[i]) != CommonBlockSizes.end() ||
            Tegra::Texture::ASTC::DecoderPartitionBase(block_width, block_height) == 0) {
            continue;
        }
        try {
            const bool shared = WantsShared(block_width, block_height);
            if (shared && wanted(shared_pipelines[i], shared_pipelines_tried[i])) {
                put(CompileShared(i), shared_pipelines[i], shared_pipelines_tried[i]);
            }
            if (!shared && wanted(texel_pipelines[i], texel_pipelines_tried[i])) {
                put(CompileTexel(i), texel_pipelines[i], texel_pipelines_tried[i]);
            }
            const std::size_t key = 2 * i + (shared ? 1 : 0);
            if (batch && (shared ? batch_shared_module : batch_texel_module) &&
                wanted(batch_pipelines[key], batch_pipelines_tried[key])) {
                put(CompileBatch(i, shared), batch_pipelines[key], batch_pipelines_tried[key]);
            }
        } catch (const std::exception& exception) {
            LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC pipelines of {}x{} blocks made ahead: {} (at their first texture "
                                     "then)", block_width, block_height, exception.what());
        }
    }
    LOG_INFO(Render_Vulkan, "NVN2 direct mode: {} ASTC pipelines for the other block sizes made in {:.0f} ms beside the game "
                            "(EDEN_NX2_ASTC_AHEAD_ALL)", made,
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

VkPipeline NvnDirectAstc::BatchPipeline(u32 block_width, u32 block_height, u32& key, u32& partition_base,
                                        u32& group_side) {
    if (!batch) {
        return VK_NULL_HANDLE;
    }
    // The program the level's own dispatch would take: the batch's is the same program compiled with ASTC_BATCH, with the
    // same constants
    const VkPipeline single = TexelPipeline(block_width, block_height, partition_base, group_side);
    if (single == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }
    for (std::size_t i = 0; i < TexelBlockSizes.size(); ++i) {
        if (TexelBlockSizes[i][0] != block_width || TexelBlockSizes[i][1] != block_height) {
            continue;
        }
        const bool shared = shared_pipelines[i] && single == *shared_pipelines[i];
        key = static_cast<u32>(2 * i + (shared ? 1 : 0));
        if (!batch_pipelines[key] && !batch_pipelines_tried[key]) {
            batch_pipelines_tried[key] = true;
            if (!(shared ? batch_shared_module : batch_texel_module)) {
                return VK_NULL_HANDLE;
            }
            try {
                const u64 start = nvn_direct_now_ns();
                batch_pipelines[key] = CompileBatch(i, shared);
                Count(12);
                Count(13, nvn_direct_now_ns() - start);
            } catch (const std::exception& exception) {
                LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC batch decoder for {}x{} blocks: {}: a dispatch a level",
                          block_width, block_height, exception.what());
            }
        }
        return batch_pipelines[key] ? *batch_pipelines[key] : VkPipeline{VK_NULL_HANDLE};
    }
    return VK_NULL_HANDLE;
}

VkPipeline NvnDirectAstc::TexelPipeline(u32 block_width, u32 block_height, u32& partition_base, u32& group_side) {
    group_side = 2;
    if (!texel_decoder) {
        return VK_NULL_HANDLE;
    }
    for (std::size_t i = 0; i < TexelBlockSizes.size(); ++i) {
        if (TexelBlockSizes[i][0] != block_width || TexelBlockSizes[i][1] != block_height) {
            continue;
        }
        partition_base = Tegra::Texture::ASTC::DecoderPartitionBase(block_width, block_height);
        // EglantinePS5 (EDEN_NX2_ASTC_DECODER=2 or 3): the ASTC_SHARED variant where it is asked for and made: a
        // workgroup of one block (constant 2: local size z 1) from 36 texels a block, of 2 x 2 blocks (z 4) below
        if (WantsShared(block_width, block_height)) {
            const u32 blocks = SharedBlocks(block_width, block_height);
            if (!shared_pipelines[i] && !shared_pipelines_tried[i]) {
                shared_pipelines_tried[i] = true;
                try {
                    const u64 start = nvn_direct_now_ns();
                    shared_pipelines[i] = CompileShared(i);
                    Count(12);
                    Count(13, nvn_direct_now_ns() - start);
                } catch (const std::exception& exception) {
                    LOG_ERROR(Render_Vulkan, "NVN2 direct mode: shared-memory ASTC decoder for {}x{} blocks: {}: the "
                                             "texel decoder", block_width, block_height, exception.what());
                }
            }
            if (shared_pipelines[i] && partition_base != 0) {
                group_side = blocks == 4 ? 2 : 1;
                return *shared_pipelines[i];
            }
        }
        if (!texel_pipelines[i] && !texel_pipelines_tried[i]) {
            texel_pipelines_tried[i] = true;
            try {
                const u64 start = nvn_direct_now_ns();
                texel_pipelines[i] = CompileTexel(i);
                Count(12);
                Count(13, nvn_direct_now_ns() - start);
            } catch (const std::exception& exception) {
                LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC texel decoder for {}x{} blocks: {}", block_width,
                          block_height, exception.what());
            }
        }
        partition_base = Tegra::Texture::ASTC::DecoderPartitionBase(block_width, block_height);
        return texel_pipelines[i] && partition_base != 0 ? *texel_pipelines[i] : VkPipeline{VK_NULL_HANDLE};
    }
    return VK_NULL_HANDLE;
}

void NvnDirectAstc::RecordDecode(VkCommandBuffer raw_cmdbuf, const nvn_direct_astc_level& level,
                                 VkDeviceSize source_offset, VkDeviceSize source_size, VkImageView view,
                                 u32 width, u32 height) {
    const vk::CommandBuffer cmdbuf{raw_cmdbuf, device.GetDispatchLoader()};
    const u32 bw = level.block_width;
    const u32 bh = level.block_height;
    const u32 height_log2 = level.block_height_log2;
    const u32 x_shift = GobShift + height_log2;
    const AstcPushConstants decode_constants{
        .blocks_dims = {bw, bh},
        .layer_stride = 0,
        .block_size = static_cast<u32>(u64{level.gobs_x} << x_shift),
        .x_shift = x_shift,
        .block_height = height_log2,
        .block_height_mask = (1U << height_log2) - 1,
        .native_tiling = level.switch2_gobs ? 1U : 0U,
    };
    const u32 blocks_x = Common::DivCeil(width, bw);
    const u32 blocks_y = Common::DivCeil(height, bh);
    u32 partition_base = 0;
    u32 group_side = 2;
    if (const VkPipeline pipeline = TexelPipeline(bw, bh, partition_base, group_side); pipeline != VK_NULL_HANDLE) {
        const TexelDescriptors descriptors{
            .buffer = {level.source, source_offset, source_size},
            .image = {VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL},
            .luts = {*texel_luts, 0, VK_WHOLE_SIZE},
        };
        const TexelPushConstants constants{
            .astc = decode_constants,
            .texel_end = {width, height},
            .partition_base = partition_base,
        };
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        cmdbuf.PushDescriptorSetWithTemplateKHR(*texel_template, *texel_layout, 0, &descriptors);
        cmdbuf.PushConstants(*texel_layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
        if (SkipMode() != 2) {
            Count(4);
            cmdbuf.Dispatch(Common::DivCeil(blocks_x, group_side), Common::DivCeil(blocks_y, group_side), 1);
        }
        return;
    }
    const TileDescriptors decode_descriptors{
        .buffer = {level.source, source_offset, source_size},
        .image = {VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL},
    };
    cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, DecodePipeline());
    cmdbuf.PushDescriptorSetWithTemplateKHR(*decode_template, *decode_layout, 0, &decode_descriptors);
    cmdbuf.PushConstants(*decode_layout, VK_SHADER_STAGE_COMPUTE_BIT, decode_constants);
    if (SkipMode() != 2) {
        Count(4);
        cmdbuf.Dispatch(Common::DivCeil(blocks_x, 8U), Common::DivCeil(blocks_y, 8U), 1);
    }
}

VkPipeline NvnDirectAstc::DecodePipeline() const {
    if (decode_measure_pipeline) {
        static const long after = [] {
            const char* const value = std::getenv("EDEN_NX2_ASTC_MEASURE_AFTER");
            return value != nullptr ? std::atol(value) : 70L;
        }();
        if (std::chrono::steady_clock::now() - created_at > std::chrono::seconds(after)) {
            return *decode_measure_pipeline;
        }
    }
    return *decode_pipeline;
}

int NvnDirectAstc::Record(void* context, VkCommandBuffer cmdbuf,
                          const nvn_direct_astc_level* level) {
    auto* const self = static_cast<NvnDirectAstc*>(context);
    std::scoped_lock lock{self->mutex};
    // EglantinePS5: the time in here and the levels, for the replay's hitch line (Stats). Read from the replay's clock
    // (nvn_direct_now_ns: the TSC), not std::chrono::steady_clock: that is clock_gettime, which enters the kernel on the
    // PS5 (~0.9 us a call, the log's "clock:" line), and a burst of new textures records ~12,000 levels, two calls each:
    // ~21 ms of a 2P course load's 127 ms new-texture frame were these two clock reads
    const u64 start = nvn_direct_now_ns();
    const int recorded = self->RecordAny(cmdbuf, level);
    self->Count(0, nvn_direct_now_ns() - start);
    self->Count(1);
    return recorded;
}

int NvnDirectAstc::RecordAny(VkCommandBuffer cmdbuf, const nvn_direct_astc_level* level) {
    NvnDirectAstc* const self = this;
    // Called from the replay's C code: nothing may throw through it.
    try {
        const u32 target = TargetOf(*level);
        if (target > TargetLast || (target > TargetBc3 && !self->encode7_pipeline)) {
            return 0;
        }
        const u32 flags = static_cast<u32>(level->bc3);
        if ((flags & LevelDirect) != 0 && level->tile_bound == nullptr) {
            // (tile_context is the level's block view here, not a tile_bound context: for the
            // batch's direct write (bit 10, DM_VK_ASTC_DIRECT_WRITE))
            nvn_direct_astc_level plain = *level;
            plain.tile_context = nullptr;
            const auto handle = reinterpret_cast<uintptr_t>(level->tile_context);
            VkImageView blocks{};
            const u64* later = nullptr;
            if ((flags & LevelViewLater) != 0) {
                // (EglantinePS5, DM_VK_ASTC_VIEW_ASYNC: the view's slot; a view made already is taken now, else a
                // placeholder that stands for it until the flush reads the slot)
                later = static_cast<const u64*>(level->tile_context);
                const u64 now = later != nullptr ? LoadSlot(later) : 0;
                if (now != 0) {
                    blocks = std::bit_cast<VkImageView>(now);
                    later = nullptr;
                } else if (later != nullptr) {
                    blocks = std::bit_cast<VkImageView>(u64{1});
                }
            } else {
                std::memcpy(&blocks, &handle, (std::min)(sizeof(blocks), sizeof(handle)));
            }
            if (self->RecordSmall(cmdbuf, plain, blocks, later)) {
                return 1;
            }
            return self->RecordLevel(cmdbuf, plain) ? 1 : 0;
        }
        if (level->tile_bound == nullptr && self->RecordSmall(cmdbuf, *level)) {
            return 1;
        }
        return self->RecordLevel(cmdbuf, *level) ? 1 : 0;
    } catch (const std::exception& exception) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC decode not recorded: {}",
                  exception.what());
        return 0;
    }
}

void NvnDirectAstc::Flush(void* context, VkCommandBuffer cmdbuf) {
    auto* const self = static_cast<NvnDirectAstc*>(context);
    std::scoped_lock lock{self->mutex};
    const u64 start = nvn_direct_now_ns(); // (EglantinePS5: the replay's clock, as Record's)
    try {
        self->FlushSmall(cmdbuf);
    } catch (const std::exception& exception) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC levels not flushed: {}", exception.what());
        self->pending.clear();
    }
    // EglantinePS5: the flushes' writes into the images (DM_VK_ASTC_DIRECT_WRITE, and the copies), before
    // what reads them (the draws after this batch); and the flushes'
    // work with the slots, the BC buffer and the table, before the next batch's: one barrier
    if (self->batch_cmdbuf == cmdbuf) {
        self->slots_busy = true;
        self->SlotsDone(cmdbuf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                            VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    self->batch_cmdbuf = VK_NULL_HANDLE;
    self->Count(0, nvn_direct_now_ns() - start);
}

void NvnDirectAstc::Stats(void* context, uint64_t out[14]) {
    const auto* const self = static_cast<const NvnDirectAstc*>(context);
    for (std::size_t i = 0; i < self->stats.size(); ++i) {
        out[i] = self->stats[i].load(std::memory_order_relaxed);
    }
}

VkPipeline NvnDirectAstc::EncodePipeline(u32 target) const {
    return target > TargetBc3 ? *encode7_pipeline : *encode_pipeline;
}

void NvnDirectAstc::MakeTranscode() {
    if (!texel_decoder || !encode7_pipeline) {
        return;
    }
    // Nothing here may stop the replay's ASTC textures: without it the two-pass path converts them.
    try {
        const vk::Device& dev = device.GetLogical();
        const std::array<VkDescriptorSetLayoutBinding, 3> bindings{{
            {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        }};
        transcode_set_layout = dev.CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
        const VkPushConstantRange push_range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(TexelPushConstants)};
        transcode_layout = dev.CreatePipelineLayout({
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .setLayoutCount = 1,
            .pSetLayouts = transcode_set_layout.address(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push_range,
        });
        const std::array<VkDescriptorUpdateTemplateEntry, 3> entries{{
            {0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(TranscodeDescriptors, buffer),
             sizeof(TranscodeDescriptors)},
            {1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(TranscodeDescriptors, blocks),
             sizeof(TranscodeDescriptors)},
            {2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(TranscodeDescriptors, luts),
             sizeof(TranscodeDescriptors)},
        }};
        transcode_template = dev.CreateDescriptorUpdateTemplate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .descriptorUpdateEntryCount = static_cast<u32>(entries.size()),
            .pDescriptorUpdateEntries = entries.data(),
            .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR,
            .descriptorSetLayout = *transcode_set_layout,
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE,
            .pipelineLayout = *transcode_layout,
            .set = 0,
        });
        const std::span<const u32> code{ASTC_BC7_TRANSCODE_COMP_SPV};
        transcode_module = dev.CreateShaderModule({
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .codeSize = code.size_bytes(),
            .pCode = code.data(),
        });
        transcode = true;
        if (TranscodeWanted()) {
            // The pipeline now (EglantinePS5: or just after the setup), not at its first texture
            Ahead(&NvnDirectAstc::MakeTranscodeAhead);
            LOG_INFO(Render_Vulkan, "NVN2 direct mode: ASTC 4x4 and 8x8 blocks transcoded to BC7 where the replay asks "
                                    "(DM_VK_ASTC_TRANSCODE=1)");
        }
    } catch (const std::exception& exception) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC to BC7 transcoder not made ({}): two passes", exception.what());
        transcode = false;
    }
}

VkPipeline NvnDirectAstc::TranscodePipeline() {
    if (!transcode) {
        return VK_NULL_HANDLE;
    }
    if (!transcode_pipeline && !transcode_pipeline_tried) {
        transcode_pipeline_tried = true;
        try {
            // (a workgroup is 8 x 8 ASTC blocks, a thread each)
            transcode_pipeline = device.GetLogical().CreateComputePipeline(
                {
                    .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = StatisticsFlags(device),
                    .stage{
                        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                        .pNext = nullptr,
                        .flags = 0,
                        .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                        .module = *transcode_module,
                        .pName = "main",
                        .pSpecializationInfo = nullptr,
                    },
                    .layout = *transcode_layout,
                    .basePipelineHandle = {},
                    .basePipelineIndex = 0,
                },
                device.StaticPipelineCache());
            LogStatistics(device, *transcode_pipeline, "astc_decoder_texel.comp ASTC_TRANSCODE");
        } catch (const std::exception& exception) {
            LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC to BC7 transcoder: {}: two passes", exception.what());
        }
    }
    return transcode_pipeline ? *transcode_pipeline : VkPipeline{VK_NULL_HANDLE};
}

bool NvnDirectAstc::Transcodes(const nvn_direct_astc_level& level) {
    // (blocks of 4 or 8 texels a side: an ASTC block is then whole BC7 blocks, and the grid weights of a BC7 block's
    // texels fit the transcoder's 4 x 4 window)
    return (static_cast<u32>(level.bc3) & LevelTranscode) != 0 && TargetOf(level) == TargetBc7 &&
           level.block_width == level.block_height && (level.block_width == 4 || level.block_width == 8) &&
           SkipMode() == 0 &&
           Tegra::Texture::ASTC::DecoderPartitionBase(level.block_width, level.block_height) != 0 &&
           TranscodePipeline() != VK_NULL_HANDLE;
}

void NvnDirectAstc::RecordTranscode(VkCommandBuffer raw_cmdbuf, const nvn_direct_astc_level& level,
                                    VkDeviceSize source_offset, VkDeviceSize source_size, VkBuffer blocks,
                                    VkDeviceSize blocks_offset, VkDeviceSize blocks_size, u32 width, u32 height) {
    const vk::CommandBuffer cmdbuf{raw_cmdbuf, device.GetDispatchLoader()};
    const u32 height_log2 = level.block_height_log2;
    const u32 x_shift = GobShift + height_log2;
    // (RecordDecode's: the same block-linear bytes, read the same way)
    const TexelPushConstants constants{
        .astc{
            .blocks_dims = {level.block_width, level.block_height},
            .layer_stride = 0,
            .block_size = static_cast<u32>(u64{level.gobs_x} << x_shift),
            .x_shift = x_shift,
            .block_height = height_log2,
            .block_height_mask = (1U << height_log2) - 1,
            .native_tiling = level.switch2_gobs ? 1U : 0U,
        },
        .texel_end = {width, height},
        .partition_base = Tegra::Texture::ASTC::DecoderPartitionBase(level.block_width, level.block_height),
    };
    const TranscodeDescriptors descriptors{
        .buffer = {level.source, source_offset, source_size},
        .blocks = {blocks, blocks_offset, blocks_size},
        .luts = {*texel_luts, 0, VK_WHOLE_SIZE},
    };
    cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, TranscodePipeline());
    cmdbuf.PushDescriptorSetWithTemplateKHR(*transcode_template, *transcode_layout, 0, &descriptors);
    cmdbuf.PushConstants(*transcode_layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
    // (a thread an ASTC block)
    Count(4);
    cmdbuf.Dispatch(Common::DivCeil(Common::DivCeil(width, level.block_width), 8U),
                    Common::DivCeil(Common::DivCeil(height, level.block_height), 8U), 1);
}

bool NvnDirectAstc::MakeSmallResources() {
    if (small_resources_tried) {
        return static_cast<bool>(small_blocks);
    }
    small_resources_tried = true;
    small_image = memory_allocator.TryCreateImage({
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {SmallTile, SmallTile, 1},
        .mipLevels = 1,
        .arrayLayers = SmallSlots,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
    if (!small_image) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: no memory for the ASTC small-level slots");
        return false;
    }
    try {
        for (u32 slot = 0; slot < SmallSlots; ++slot) {
            small_views[slot] = device.GetLogical().CreateImageView({
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .image = *small_image,
                .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                .format = VK_FORMAT_R8G8B8A8_UNORM,
                .components{},
                .subresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, slot, 1},
            });
        }
        // EglantinePS5 (DM_VK_ASTC_BATCH): every slot in one view, for the batch's dispatches (a level's slot is its layer)
        if (batch) {
            small_array_view = device.GetLogical().CreateImageView({
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .image = *small_image,
                .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                .format = VK_FORMAT_R8G8B8A8_UNORM,
                .components{},
                .subresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, SmallSlots},
            });
        }
        small_blocks = memory_allocator.TryCreateBuffer(
            {
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .size = VkDeviceSize{SmallTile} * SmallTile * SmallSlots,
                .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
            },
            MemoryUsage::DeviceLocal);
    } catch (const vk::Exception& exception) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC small-level slots: {}", exception.what());
    }
    // Ready only with the whole set: small_blocks stays empty otherwise.
    if (!small_blocks) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: no ASTC small-level slots");
        small_array_view = {};
        small_views = {};
        small_image = {};
        return false;
    }
    return true;
}

u64 NvnDirectAstc::LaterView(const u64* slot) {
    u64 view = LoadSlot(slot);
    Count(9);
    if (view != 0) {
        return view;
    }
    static const u64 wait_ns = [] {
        const char* const value = std::getenv("DM_VK_ASTC_VIEW_WAIT_US");
        return (value != nullptr ? std::strtoull(value, nullptr, 10) : 2000ULL) * 1000ULL;
    }();
    const u64 start = nvn_direct_now_ns();
    while ((view = LoadSlot(slot)) == 0 && nvn_direct_now_ns() - start < wait_ns) {
        std::this_thread::yield();
    }
    Count(10, nvn_direct_now_ns() - start);
    if (view == 0) {
        Count(11);
    }
    return view;
}

bool NvnDirectAstc::RecordSmall(VkCommandBuffer raw_cmdbuf, const nvn_direct_astc_level& level, VkImageView blocks,
                                const u64* blocks_later) {
    const u32 bw = level.block_width;
    const u32 bh = level.block_height;
    const u32 height_log2 = level.block_height_log2;
    if (bw == 0 || bh == 0 || level.width == 0 || level.height == 0 || level.width > SmallTile ||
        level.height > SmallTile || GobBlocksX * bw > SmallTile || GobRows * bh > SmallTile ||
        (level.source_offset % device.GetStorageBufferAlignment()) != 0) {
        return false;
    }
    // One tile from the level's start, as RecordLevel would cut it with SmallTile-sized tiles.
    const u32 gob_rows_per_block = 1U << height_log2;
    const u32 gob_columns = Common::DivCeil(Common::DivCeil(level.width, bw), GobBlocksX);
    const u32 gob_rows = Common::DivCeil(Common::DivCeil(level.height, bh), GobRows);
    const u32 tile_columns = std::max(1U, SmallTile / (GobBlocksX * bw));
    const u32 tile_rows = std::max(1U, SmallTile / (GobRows * bh));
    const u32 first_rows = tile_rows < gob_rows_per_block ? tile_rows
                                                          : tile_rows / gob_rows_per_block * gob_rows_per_block;
    if (gob_columns > tile_columns || gob_rows > first_rows || !MakeSmallResources()) {
        return false;
    }
    const vk::CommandBuffer cmdbuf{raw_cmdbuf, device.GetDispatchLoader()};
    if (!pending.empty() && pending_cmdbuf != raw_cmdbuf) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: {} ASTC levels left pending in an ended upload batch",
                  pending.size());
        pending.clear();
    }
    if (pending.size() == SmallSlots) {
        FlushSmall(raw_cmdbuf);
    }
    if (!small_image_initialized) {
        small_image_initialized = true;
        Count(7);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                               VkImageMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_NONE,
                                   .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                   .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = *small_image,
                                   .subresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, SmallSlots},
                               });
    }
    const u32 slot = static_cast<u32>(pending.size());
    // EglantinePS5 (DM_VK_ASTC_TRANSCODE): the slot's BC7 blocks now, from the ASTC blocks: nothing to encode at the flush
    const bool transcoded = Transcodes(level);
    const bool batched = !transcoded && batch && small_array_view && level.source_offset % 16 == 0;
    if (u32 key = 0, partition_base = 0, group_side = 0;
        batched && BatchPipeline(level.block_width, level.block_height, key, partition_base, group_side) != VK_NULL_HANDLE) {
        // EglantinePS5 (DM_VK_ASTC_BATCH): decoded at the flush, with the other levels of its program; DM_VK_ASTC_DIRECT_WRITE:
        // encoded straight into its image through its view there (the whole level only: a part of one is copied)
        const bool into = direct && blocks != VK_NULL_HANDLE && level.row_end == 0 && level.source_skip == 0;
        pending.push_back({slot, level, false, true, key, group_side, partition_base, into ? blocks : VkImageView{},
                           into ? blocks_later : nullptr});
        pending_cmdbuf = raw_cmdbuf;
        Count(2);
        return true;
    }
    // (the slot and its region of the BC buffer written now: the last flush's work with them first)
    SlotsDone(raw_cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    if (transcoded) {
        constexpr VkDeviceSize region = VkDeviceSize{SmallTile} * SmallTile;
        RecordTranscode(raw_cmdbuf, level, level.source_offset, level.source_size, *small_blocks, region * slot, region,
                        level.width, level.height);
    } else {
        RecordDecode(raw_cmdbuf, level, level.source_offset, level.source_size, *small_views[slot], level.width,
                     level.height);
    }
    pending.push_back({slot, level, transcoded});
    pending_cmdbuf = raw_cmdbuf;
    return true;
}

void NvnDirectAstc::FlushSmall(VkCommandBuffer raw_cmdbuf) {
    if (pending.empty()) {
        return;
    }
    if (pending_cmdbuf != raw_cmdbuf) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: {} ASTC levels pending in another command buffer",
                  pending.size());
        pending.clear();
        return;
    }
    Count(3);
    if (batch && small_array_view) {
        FlushBatch(raw_cmdbuf);
        return;
    }
    const vk::CommandBuffer cmdbuf{raw_cmdbuf, device.GetDispatchLoader()};
    // (the decodes, before the encodes that read them: none when every level was transcoded)
    if (std::any_of(pending.begin(), pending.end(), [](const PendingSmall& item) { return !item.transcoded; })) {
        Count(7);
        MemoryBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    constexpr VkDeviceSize region = VkDeviceSize{SmallTile} * SmallTile;
    VkPipeline bound = VK_NULL_HANDLE;
    for (const PendingSmall& item : pending) {
        if (item.transcoded) {
            continue;
        }
        const u32 bc_x = Common::DivCeil(item.level.width, 4U);
        const u32 bc_y = Common::DivCeil(item.level.height, 4U);
        const TileDescriptors encode_descriptors{
            .buffer = {*small_blocks, region * item.slot, region},
            .image = {VK_NULL_HANDLE, *small_views[item.slot], VK_IMAGE_LAYOUT_GENERAL},
        };
        // (bc_encoder.comp's bc3 is 0 or 1; bc7_encoder.comp's target 2, 3 or 4)
        const u32 target = TargetOf(item.level);
        const bool seven = target > TargetBc3;
        const BcEncoderPushConstants encode_constants{
            .blocks_x = bc_x,
            .blocks_y = bc_y,
            .width = item.level.width,
            .height = item.level.height,
            .bc3 = target,
            .out_offset = 0,
        };
        if (const VkPipeline pipeline = EncodePipeline(target); pipeline != bound) {
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            bound = pipeline;
        }
        cmdbuf.PushDescriptorSetWithTemplateKHR(seven ? *encode7_template : *encode_template,
                                                seven ? *encode7_layout : *encode_layout, 0, &encode_descriptors);
        cmdbuf.PushConstants(seven ? *encode7_layout : *encode_layout, VK_SHADER_STAGE_COMPUTE_BIT, encode_constants);
        if (SkipMode() != 1) {
            Count(4);
            cmdbuf.Dispatch(Common::DivCeil(bc_x, 8U), Common::DivCeil(bc_y, 8U), 1);
        }
    }
    Count(7);
    MemoryBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    // EglantinePS5 (DM_VK_UPLOAD_COPY_BATCH, default 1; 0: a call per level, as before): the levels of one image that lie side by side in the pending list (a texture's
    // small levels, recorded one after the other) go in one call, a region each. RADV brackets every copy call with its meta state save and restore (radv_meta_begin /
    // radv_meta_end), which a texture of ten small levels paid ten times; the regions are copied as before, in the same order
    static const bool batch_copies = [] {
        const char* const value = std::getenv("DM_VK_UPLOAD_COPY_BATCH");
        return value == nullptr || value[0] != '0';
    }();
    std::array<VkBufferImageCopy, SmallSlots> copies;
    for (std::size_t i = 0; i < pending.size();) {
        const VkImage image = pending[i].level.image;
        std::size_t count = 0;
        do {
            const PendingSmall& item = pending[i++];
            const u32 bc_x = Common::DivCeil(item.level.width, 4U);
            const u32 bc_y = Common::DivCeil(item.level.height, 4U);
            copies[count++] = VkBufferImageCopy{
                .bufferOffset = region * item.slot,
                .bufferRowLength = bc_x * 4,
                .bufferImageHeight = bc_y * 4,
                .imageSubresource{VK_IMAGE_ASPECT_COLOR_BIT, item.level.level, item.level.layer, 1},
                .imageOffset{0, 0, 0},
                .imageExtent{item.level.width, item.level.height, 1},
            };
        } while (batch_copies && i < pending.size() && count < copies.size() && pending[i].level.image == image &&
                 std::none_of(copies.begin(), copies.begin() + count, [&](const VkBufferImageCopy& c) {
                     // (one call's regions must not overlap: the same level and layer again starts a new call)
                     return c.imageSubresource.mipLevel == pending[i].level.level && c.imageSubresource.baseArrayLayer == pending[i].level.layer;
                 }));
        Count(5);
        Count(6, count);
        cmdbuf.CopyBufferToImage(*small_blocks, image, VK_IMAGE_LAYOUT_GENERAL, vk::Span<VkBufferImageCopy>(copies.data(), count));
    }
    // The next round's decodes and encodes reuse the slots.
    Count(7);
    MemoryBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    pending.clear();
}

void NvnDirectAstc::SlotsDone(VkCommandBuffer raw_cmdbuf, VkPipelineStageFlags dst, VkAccessFlags dst_access) {
    if (!slots_busy) {
        return;
    }
    slots_busy = false;
    const vk::CommandBuffer cmdbuf{raw_cmdbuf, device.GetDispatchLoader()};
    Count(7);
    MemoryBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, dst, dst_access);
}

void NvnDirectAstc::FlushBatch(VkCommandBuffer raw_cmdbuf) {
    const vk::CommandBuffer cmdbuf{raw_cmdbuf, device.GetDispatchLoader()};
    constexpr VkDeviceSize region = VkDeviceSize{SmallTile} * SmallTile;
    static const bool batch_copies_wanted = [] {
        const char* const value = std::getenv("DM_VK_UPLOAD_COPY_BATCH");
        return value == nullptr || value[0] != '0';
    }();
    // The plan (vk_nvn_direct_astc_batch.h): the levels' entries, the dispatches, where their blocks go, the copies (of the
    // levels not written through their views, DM_VK_ASTC_DIRECT_WRITE)
    batch_levels.clear();
    // (EglantinePS5, DM_VK_ASTC_VIEW_HELP: a slot still empty here: the views the replay's vk-bview has not taken yet are
    // made on this thread first, so LaterView waits at most for the one it is making)
    if (nvn_direct_astc_view_help != nullptr) {
        for (const PendingSmall& item : pending) {
            if (item.view_later != nullptr && LoadSlot(item.view_later) == 0) {
                nvn_direct_astc_view_help();
                break;
            }
        }
    }
    for (const PendingSmall& item : pending) {
        const nvn_direct_astc_level& level = item.level;
        const u32 target = TargetOf(level);
        // (a program's key: the decoder's BatchPipeline key; the encoders' 0 bc_encoder.comp, 1 bc7_encoder.comp)
        batch_levels.push_back(AstcBatch::Level{
            .decode = item.batched,
            .encode = !item.transcoded,
            .decoder = item.batch_key,
            .group_side = item.group_side,
            .source = std::bit_cast<uint64_t>(level.source),
            .source_offset = level.source_offset,
            .source_size = level.source_size,
            .width = level.width,
            .height = level.height,
            .block_width = level.block_width,
            .block_height = level.block_height,
            .block_height_log2 = level.block_height_log2,
            .gobs_x = level.gobs_x,
            .native_tiling = level.switch2_gobs ? 1U : 0U,
            .partition_base = item.partition_base,
            .encoder = target > TargetBc3 ? 1U : 0U,
            .target = target,
            .target_bytes = TargetBytes(target),
            .slot = item.slot,
            .image = std::bit_cast<uint64_t>(level.image),
            .level = level.level,
            .layer = level.layer,
            .view = item.view_later != nullptr ? LaterView(item.view_later) : std::bit_cast<uint64_t>(item.view),
        });
    }
    AstcBatch::MakePlan(batch_levels, region, batch_max_row, batch_copies_wanted, SmallSlots, batch_plan,
                        direct ? AstcBatch::DirectViews : 0U);
    const AstcBatch::Plan& plan = batch_plan;
    // The table, into the half the last flush did not read (the flush before it did, and the last flush's start barrier
    // waited for that); then the flush's start barrier: the table for the dispatches, and the last flush's work with the
    // slots, the BC buffer and the table's other half done (which had a barrier of its own at that flush's end)
    VkDeviceSize table_offset = 0;
    if (!plan.table.empty()) {
        table_offset = table_stride * table_half;
        table_half ^= 1U;
        cmd_update_buffer(raw_cmdbuf, *batch_table, table_offset, plan.table.size() * sizeof(u32), plan.table.data());
        slots_busy = true;
        SlotsDone(raw_cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    const VkDescriptorBufferInfo table{*batch_table, table_offset, table_stride};
    const VkDescriptorImageInfo slots{VK_NULL_HANDLE, *small_array_view, VK_IMAGE_LAYOUT_GENERAL};
    // The decodes: a dispatch for each program and input buffer
    for (const AstcBatch::Dispatch& dispatch : plan.decodes) {
        const BatchDecodeDescriptors descriptors{
            .buffer = {std::bit_cast<VkBuffer>(dispatch.source), 0, VK_WHOLE_SIZE},
            .image = slots,
            .luts = {*texel_luts, 0, VK_WHOLE_SIZE},
            .table = table,
        };
        const BatchPushConstants constants{dispatch.first, dispatch.count, dispatch.row, dispatch.groups};
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *batch_pipelines[dispatch.program]);
        cmdbuf.PushDescriptorSetWithTemplateKHR(*batch_decode_template, *batch_decode_layout, 0, &descriptors);
        cmdbuf.PushConstants(*batch_decode_layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
        Count(4);
        cmdbuf.Dispatch(dispatch.row, dispatch.rows, 1);
    }
    // (the decodes, before the encodes that read them: none when every level was transcoded)
    if (std::any_of(pending.begin(), pending.end(), [](const PendingSmall& item) { return !item.transcoded; })) {
        Count(7);
        MemoryBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    // The encodes: a dispatch for each encoder; DM_VK_ASTC_DIRECT_WRITE: for each DirectViews levels written through their
    // views, which it binds (the array's rest repeats its first view: never read)
    DirectEncodeDescriptors direct_descriptors{
        .image = slots,
        .buffer = {*small_blocks, 0, VK_WHOLE_SIZE},
        .table = table,
        .views = {},
    };
    for (const AstcBatch::Dispatch& dispatch : plan.encodes) {
        const BatchPushConstants constants{dispatch.first, dispatch.count, dispatch.row, dispatch.groups};
        if (dispatch.views_count != 0) {
            for (u32 v = 0; v < AstcBatch::DirectViews; ++v) {
                const u64 view = plan.views[dispatch.views_first + (v < dispatch.views_count ? v : 0U)];
                direct_descriptors.views[v] = {VK_NULL_HANDLE, std::bit_cast<VkImageView>(view), VK_IMAGE_LAYOUT_GENERAL};
            }
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, dispatch.program != 0 ? *direct7_pipeline : *direct_pipeline);
            cmdbuf.PushDescriptorSetWithTemplateKHR(*direct_template, *direct_layout, 0, &direct_descriptors);
            cmdbuf.PushConstants(*direct_layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
        } else {
            const BatchEncodeDescriptors descriptors{
                .image = slots,
                .buffer = {*small_blocks, 0, VK_WHOLE_SIZE},
                .table = table,
            };
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE,
                                dispatch.program != 0 ? *batch_encode7_pipeline : *batch_encode_pipeline);
            cmdbuf.PushDescriptorSetWithTemplateKHR(*batch_encode_template, *batch_encode_layout, 0, &descriptors);
            cmdbuf.PushConstants(*batch_encode_layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
        }
        Count(4);
        cmdbuf.Dispatch(dispatch.row, dispatch.rows, 1);
    }
    Count(8, plan.direct_levels);
    // The copies of the levels not written through a view: a call for each run of an image's levels in the list
    // (DM_VK_UPLOAD_COPY_BATCH, as FlushSmall's), the layers of a level that follow each other one region
    if (!plan.copies.empty()) {
        Count(7);
        MemoryBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    }
    for (const AstcBatch::Copy& copy : plan.copies) {
        batch_copies.clear();
        for (u32 r = copy.first; r < copy.first + copy.count; ++r) {
            const AstcBatch::Region& part = plan.regions[r];
            batch_copies.push_back(VkBufferImageCopy{
                .bufferOffset = part.offset,
                .bufferRowLength = part.row_length,
                .bufferImageHeight = part.image_height,
                .imageSubresource{VK_IMAGE_ASPECT_COLOR_BIT, part.level, part.layer, part.layers},
                .imageOffset{0, 0, 0},
                .imageExtent{part.width, part.height, 1},
            });
        }
        Count(5);
        Count(6, copy.count);
        cmdbuf.CopyBufferToImage(*small_blocks, std::bit_cast<VkImage>(copy.image),
                                 VK_IMAGE_LAYOUT_GENERAL, vk::Span<VkBufferImageCopy>(batch_copies.data(), batch_copies.size()));
    }
    // The next round's decodes, encodes and table reuse the slots, the BC buffer and the table: the next flush's start
    // barrier waits for this one's work, or SlotsDone where something else comes first (a level decoded into its slot
    // when it comes, the batch's end, which also has the images' writes before what reads them)
    slots_busy = true;
    batch_cmdbuf = raw_cmdbuf;
    pending.clear();
}

int NvnDirectAstc::IsOpaque(const void* blocks, size_t size) {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_ASTC_BC1");
        return value == nullptr || value[0] != '0';
    }();
    return enabled && Tegra::Texture::ASTC::IsOpaque(
                          std::span<const u8>{static_cast<const u8*>(blocks), size})
               ? 1
               : 0;
}

bool NvnDirectAstc::MakeTileResources() {
    if (tile_resources_tried) {
        return static_cast<bool>(tile_blocks);
    }
    tile_resources_tried = true;
    // The decoder writes rgba8 and the encoder reads it as rgba8 (layout(rgba8)): the storage
    // view must be R8G8B8A8_UNORM, sRGB textures included (their BC views decode sRGB).
    tile_image = memory_allocator.TryCreateImage({
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {TileWidth, TileHeight, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
    if (!tile_image) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: no memory for the ASTC decode image");
        return false;
    }
    try {
        tile_view = device.GetLogical().CreateImageView({
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .image = *tile_image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .components{},
            .subresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        });
        // BC3 takes one byte a texel, BC1 half of it.
        tile_blocks = memory_allocator.TryCreateBuffer(
            {
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .size = VkDeviceSize{TileWidth} * TileHeight,
                .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
            },
            MemoryUsage::DeviceLocal);
    } catch (const vk::Exception& exception) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: ASTC decode tile: {}", exception.what());
    }
    // Ready only with the whole set: tile_blocks stays empty otherwise.
    if (!tile_blocks) {
        LOG_ERROR(Render_Vulkan, "NVN2 direct mode: no ASTC decode tile");
        tile_view = {};
        tile_image = {};
        return false;
    }
    return true;
}

bool NvnDirectAstc::RecordLevel(VkCommandBuffer raw_cmdbuf, const nvn_direct_astc_level& level) {
    const u32 bw = level.block_width;
    const u32 bh = level.block_height;
    const u32 height_log2 = level.block_height_log2;
    const u64 alignment = device.GetStorageBufferAlignment();
    if (bw == 0 || bh == 0 || level.width == 0 || level.height == 0 ||
        GobBlocksX * bw > TileWidth || GobRows * bh > TileHeight ||
        (level.source_offset % alignment) != 0 || !MakeTileResources()) {
        return false;
    }
    const vk::CommandBuffer cmdbuf{raw_cmdbuf, device.GetDispatchLoader()};
    // The decode reads the level's block-linear bytes as Lichii's swizzle parameters describe
    // them (MakeBlockLinearSwizzle2DParams), but with the stride the NVN layout gives (gobs_x:
    // a sparse texture's tiled levels pad their rows to whole 64 KiB tiles).
    const u32 x_shift = GobShift + height_log2;
    const u64 block_size = u64{level.gobs_x} << x_shift;
    const u32 gob_rows_per_block = 1U << height_log2;
    const u32 blocks_x = Common::DivCeil(level.width, bw);
    const u32 blocks_y = Common::DivCeil(level.height, bh);
    const u32 gob_columns = Common::DivCeil(blocks_x, GobBlocksX);
    const u32 gob_rows = Common::DivCeil(blocks_y, GobRows);
    // A tile is whole GOBs: up to TileWidth texels of GOB columns and TileHeight of GOB rows.
    // Its rows are whole blocks of GOBs from a block's start, or GOB rows within one block
    // (the decoder finds a block row's start from the tile's first GOB row).
    const u32 tile_columns = std::max(1U, TileWidth / (GobBlocksX * bw));
    const u32 tile_rows = std::max(1U, TileHeight / (GobRows * bh));
    // EglantinePS5 (DM_VK_ASTC_TRANSCODE): each tile's BC7 blocks straight from its ASTC blocks, in the encode's place
    const bool transcoded = Transcodes(level);
    if (!tile_image_initialized) {
        tile_image_initialized = true;
        Count(7);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                               VkImageMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_NONE,
                                   .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                   .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = *tile_image,
                                   .subresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                               });
    }
    // A part of the level (row_end): its GOB rows, from a block row's start
    const u32 row_first = level.row_end != 0 ? level.row_begin / (GobRows * bh) : 0;
    const u32 row_last =
        level.row_end != 0 ? std::min(gob_rows, Common::DivCeil(level.row_end, GobRows * bh)) : gob_rows;
    if (row_first % gob_rows_per_block != 0) {
        return false;
    }
    for (u32 row = row_first; row < row_last;) {
        const u32 in_block = row % gob_rows_per_block;
        u32 rows = in_block != 0 || tile_rows < gob_rows_per_block
                       ? std::min(tile_rows, gob_rows_per_block - in_block)
                       : tile_rows / gob_rows_per_block * gob_rows_per_block;
        rows = std::min(rows, row_last - row);
        for (u32 column = 0; column < gob_columns; column += tile_columns) {
            const u32 columns = std::min(tile_columns, gob_columns - column);
            const u32 x = column * GobBlocksX * bw;
            const u32 y = row * GobRows * bh;
            const u32 width = std::min(columns * GobBlocksX * bw, level.width - x);
            const u32 height = std::min(rows * GobRows * bh, level.height - y);
            // A residency image's level: the piece's tiles, and whether any of them is bound
            u32 tx0 = 0, tx1 = 0, ty0 = 0, ty1 = 0;
            if (level.tile_bound != nullptr) {
                tx0 = x / level.tile_width;
                tx1 = (x + width - 1) / level.tile_width;
                ty0 = y / level.tile_height;
                ty1 = (y + height - 1) / level.tile_height;
                bool any = false;
                for (u32 ty = ty0; ty <= ty1 && !any; ++ty) {
                    for (u32 tx = tx0; tx <= tx1 && !any; ++tx) {
                        any = level.tile_bound(level.tile_context, tx, ty) != 0;
                    }
                }
                if (!any) {
                    continue;
                }
            }
            const u64 at = u64{row / gob_rows_per_block} * block_size +
                           (u64{in_block} << GobShift) + (u64{column} << x_shift);
            if (at < level.source_skip || at - level.source_skip >= level.source_size) {
                return false;
            }
            const u64 offset = at - level.source_skip;
            // The previous tile's encode and copy are done with the image and the buffer.
            Count(7);
            MemoryBarrier(cmdbuf,
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                              VK_ACCESS_TRANSFER_READ_BIT,
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            const u32 bc_x = Common::DivCeil(width, 4U);
            const u32 bc_y = Common::DivCeil(height, 4U);
            if (transcoded) {
                RecordTranscode(raw_cmdbuf, level, level.source_offset + offset, level.source_size - offset,
                                *tile_blocks, 0, VK_WHOLE_SIZE, width, height);
            } else {
                RecordDecode(raw_cmdbuf, level, level.source_offset + offset, level.source_size - offset, *tile_view,
                             width, height);
                Count(7);
                MemoryBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              VK_ACCESS_SHADER_READ_BIT);
                const TileDescriptors encode_descriptors{
                    .buffer = {*tile_blocks, 0, VK_WHOLE_SIZE},
                    .image = {VK_NULL_HANDLE, *tile_view, VK_IMAGE_LAYOUT_GENERAL},
                };
                const u32 target = TargetOf(level);
                const bool seven = target > TargetBc3;
                const BcEncoderPushConstants encode_constants{
                    .blocks_x = bc_x,
                    .blocks_y = bc_y,
                    .width = width,
                    .height = height,
                    .bc3 = target,
                    .out_offset = 0,
                };
                cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, EncodePipeline(target));
                cmdbuf.PushDescriptorSetWithTemplateKHR(seven ? *encode7_template : *encode_template,
                                                        seven ? *encode7_layout : *encode_layout, 0,
                                                        &encode_descriptors);
                cmdbuf.PushConstants(seven ? *encode7_layout : *encode_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                                     encode_constants);
                if (SkipMode() != 1) {
                    Count(4);
                    cmdbuf.Dispatch(Common::DivCeil(bc_x, 8U), Common::DivCeil(bc_y, 8U), 1);
                }
            }
            Count(7);
            MemoryBarrier(cmdbuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT);
            if (level.tile_bound != nullptr) {
                // Only the bound tiles' rectangles, a copy per run of them in a row of tiles
                const u64 bc_bytes = TargetBytes(TargetOf(level));
                for (u32 ty = ty0; ty <= ty1; ++ty) {
                    const u32 ry0 = std::max(y, ty * level.tile_height);
                    const u32 ry1 = std::min(y + height, (ty + 1) * level.tile_height);
                    for (u32 tx = tx0, t1; tx <= tx1; tx = t1 + 1) {
                        for (t1 = tx; t1 <= tx1 && level.tile_bound(level.tile_context, t1, ty); ++t1) {
                        }
                        if (t1 == tx) {
                            continue;
                        }
                        const u32 rx0 = std::max(x, tx * level.tile_width);
                        const u32 rx1 = std::min(x + width, t1 * level.tile_width);
                        const VkBufferImageCopy part{
                            .bufferOffset = (u64{(ry0 - y) / 4} * bc_x + (rx0 - x) / 4) * bc_bytes,
                            .bufferRowLength = bc_x * 4,
                            .bufferImageHeight = bc_y * 4,
                            .imageSubresource{VK_IMAGE_ASPECT_COLOR_BIT, level.level, level.layer, 1},
                            .imageOffset{static_cast<s32>(rx0), static_cast<s32>(ry0), 0},
                            .imageExtent{rx1 - rx0, ry1 - ry0, 1},
                        };
                        Count(5);
                        Count(6);
                        cmdbuf.CopyBufferToImage(*tile_blocks, level.image, VK_IMAGE_LAYOUT_GENERAL, part);
                    }
                }
                continue;
            }
            const VkBufferImageCopy copy{
                .bufferOffset = 0,
                .bufferRowLength = bc_x * 4,
                .bufferImageHeight = bc_y * 4,
                .imageSubresource{VK_IMAGE_ASPECT_COLOR_BIT, level.level, level.layer, 1},
                .imageOffset{static_cast<s32>(x), static_cast<s32>(y), 0},
                .imageExtent{width, height, 1},
            };
            Count(5);
            Count(6);
            cmdbuf.CopyBufferToImage(*tile_blocks, level.image, VK_IMAGE_LAYOUT_GENERAL, copy);
        }
        row += rows;
    }
    return true;
}

} // namespace Vulkan

#endif
