// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifdef LICHII_NVN_DIRECT

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <mutex>
#include <vector>

#include "video_core/nvn_direct/nvn_direct.h"
#include "video_core/renderer_vulkan/vk_nvn_direct_astc_batch.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class MemoryAllocator;

/// NVN2 direct mode: the replay's ASTC textures on a device without ASTC,
/// decoded by Lichii's astc_decoder.comp and re-compressed by its bc_encoder.comp, the same
/// shaders and push constants as ASTCDecoderPass::AssembleInto and BcEncoderPass::Encode.
/// EglantinePS5: nvn_direct_astc_level::bc3 is the level's target here: its low byte 0 BC1, 1 BC3
/// (bc_encoder.comp), 2 BC7, 3 BC4 (the red channel), 4 BC5 (red and alpha) (bc7_encoder.comp);
/// bit 9 (DM_VK_ASTC_TRANSCODE): a BC7 level of 4x4 or 8x8 blocks goes through RecordTranscode where
/// it would be decoded and encoded; bit 10 (DM_VK_ASTC_DIRECT_WRITE): tile_bound is null and
/// tile_context is a VkImageView of the level and layer with a texel a block (R32G32B32A32_UINT, or R32G32_UINT for the
/// 8-byte targets), for the batch's encoder to write the level's blocks through (no copy). Bit 8 is free.
/// Recorded straight into the replay's command buffer, not through a Scheduler: Lichii's
/// Scheduler has one owner (the GPU thread), and running the decode there could deadlock with
/// AccelerateDisplay, which waits on that thread for the replay's present fence.
///
/// EglantinePS5 (DM_VK_ASTC_BATCH, default 1; 0: as below): a small level's decode is not recorded when the replay
/// asks for it, only noted in its slot; at the flush one decode dispatch for each decode program (block size) and
/// input buffer, one encode dispatch for each encoder and one copy call for each image cover all the waiting levels,
/// each level's values in a table (vk_nvn_direct_astc_batch.h) written into the command buffer, with four barriers for
/// the lot. Each level had a decode and an encode dispatch of its own, with their descriptors and push constants.
///
/// EglantinePS5 (DM_VK_ASTC_DIRECT_WRITE, default 2: every level, vka_tex.c; 1: power-of-two levels; 0: copied): a batched level whose image the replay made for
/// block-texel views (bit 10 of bc3) is written by the batch's encoder straight into the image through that view: its
/// blocks never go through the BC buffer, and no copy call is recorded for it (RADV makes each copy region a meta
/// dispatch of its own, with an image view, its descriptors and its state saved and restored). A flush has a barrier
/// at its start (its table, and the last flush's work done with the slots, the BC buffer and the table's other half),
/// one between its decodes and encodes, one before its copies when it has any, and the batch's end (Flush) one for
/// what the batch wrote: it had four, and the copies' own.
///
/// A level goes in tiles of at most TileWidth x TileHeight texels through one decode image and
/// one BC buffer of their own, which bounds the memory a burst of level loads takes. The replay
/// records every decode into its upload batches, which all go to one queue, so each tile only
/// needs barriers against the tile before it.
///
/// A level that fits one SmallTile x SmallTile tile (most mip levels and array layers) is decoded
/// into a slot of its own instead: up to SmallSlots of them are decoded back to
/// back, then encoded and copied, with three barriers for the lot, at Flush (the replay's upload
/// batch end) or when the slots run out. One tile at a time, with a decode, an encode and a copy
/// each behind a barrier, a racing game's race start (about 12,800 levels) kept the GPU in
/// its barriers for ~200 ms while the replay waited for its upload batches.
class NvnDirectAstc {
public:
    explicit NvnDirectAstc(const Device& device, MemoryAllocator& memory_allocator);
    ~NvnDirectAstc();

    /// nvn_direct_device::astc_to_bc.
    static int Record(void* context, VkCommandBuffer cmdbuf, const nvn_direct_astc_level* level);
    /// nvn_direct_device::astc_flush.
    static void Flush(void* context, VkCommandBuffer cmdbuf);
    /// EglantinePS5: nvn_direct_device::astc_stats: the host's ASTC work so far (cumulative), for the replay's hitch
    /// line: [0] ns in Record and Flush, [1] levels, [2] of them batched, [3] flushes of the slots, [4] dispatches,
    /// [5] copy calls, [6] copy regions, [7] barriers, [8] levels written straight into their images (DM_VK_ASTC_DIRECT_WRITE),
    /// [9] block views taken from their slots at a flush (DM_VK_ASTC_VIEW_ASYNC), [10] ns waited for them, [11] not made in time,
    /// [12] decoder pipelines made at a level of their block size (or for the common sizes ahead), [13] ns making them.
    static void Stats(void* context, uint64_t out[14]);

    /// nvn_direct_device::astc_opaque: ASTC::IsOpaque, as the texture cache's BC1 choice
    /// (EDEN_NX2_ASTC_BC1=0 keeps every image BC3).
    static int IsOpaque(const void* blocks, size_t size);

private:
    static constexpr u32 TileWidth = 2048;
    static constexpr u32 TileHeight = 2048;

    // EglantinePS5: 512 x 512 slots (was 256): A racing game's race start still spent most of the decodes' GPU time in
    // its levels of 512 and up going one tile at a time (60 MiB of slots: 48 x 512 x 512 RGBA8 + their BC)
    static constexpr u32 SmallTile = 512;
    static constexpr u32 SmallSlots = 48;

    /// A small level decoded into its slot, waiting for its encode and copy.
    struct PendingSmall {
        u32 slot;
        nvn_direct_astc_level level;
        bool transcoded; ///< its slot's blocks are written already (RecordTranscode): no encode
        /// EglantinePS5 (DM_VK_ASTC_BATCH): its decode is the flush's (not recorded yet): the program (BatchPipeline's
        /// key), its blocks a workgroup side and its partition table
        bool batched = false;
        u32 batch_key = 0;
        u32 group_side = 0;
        u32 partition_base = 0;
        /// EglantinePS5 (DM_VK_ASTC_DIRECT_WRITE): its level and layer with a texel a block, its encode's target
        VkImageView view = VK_NULL_HANDLE;
        /// EglantinePS5 (DM_VK_ASTC_VIEW_ASYNC): that view's slot, written by the replay's vk-bview thread: read at the
        /// flush (LaterView; view is a placeholder until then). nullptr: view is the view
        const u64* view_later = nullptr;
    };

    /// Record's work (under the lock)
    int RecordAny(VkCommandBuffer cmdbuf, const nvn_direct_astc_level* level);
    bool RecordLevel(VkCommandBuffer cmdbuf, const nvn_direct_astc_level& level);
    /// The decode of width x height texels of a level from the block-linear bytes at
    /// [source_offset, source_offset + source_size) of its buffer into view's first texels.
    void RecordDecode(VkCommandBuffer cmdbuf, const nvn_direct_astc_level& level,
                      VkDeviceSize source_offset, VkDeviceSize source_size, VkImageView view,
                      u32 width, u32 height);
    void MakeTexelDecoder();
    /// astc_decoder_texel.comp for a block size, where its tables hold the size's partitions and
    /// how many blocks a side its workgroup is (2, or 1 for the ASTC_SHARED variant's one-block
    /// groups); null: astc_decoder.comp decodes the size.
    VkPipeline TexelPipeline(u32 block_width, u32 block_height, u32& partition_base, u32& group_side);
    /// Whether a block size takes the ASTC_SHARED variant, and the pipelines of TexelBlockSizes[index]: they read only what
    /// the constructor made, so no lock is needed; an empty one: beyond the device. They throw what the driver refuses.
    bool WantsShared(u32 block_width, u32 block_height) const;
    vk::Pipeline CompileTexel(std::size_t index) const;
    vk::Pipeline CompileShared(std::size_t index) const;
    vk::Pipeline CompileBatch(std::size_t index, bool shared) const;
    /// blocks: the level's block view (DM_VK_ASTC_DIRECT_WRITE), or null.
    bool RecordSmall(VkCommandBuffer cmdbuf, const nvn_direct_astc_level& level, VkImageView blocks = VK_NULL_HANDLE,
                     const u64* blocks_later = nullptr);
    /// EglantinePS5 (DM_VK_ASTC_VIEW_ASYNC): a view from its slot at the flush, waiting at most DM_VK_ASTC_VIEW_WAIT_US for
    /// one not made yet (0 then: the level is copied)
    u64 LaterView(const u64* slot);
    /// EglantinePS5 (DM_VK_ASTC_TRANSCODE): whether a level's tiles go through RecordTranscode: the
    /// replay asks (bit 9 of bc3), BC7, blocks of 4x4 or 8x8 texels, the program made.
    bool Transcodes(const nvn_direct_astc_level& level);
    /// The BC7 blocks of width x height texels of a level, from the block-linear bytes at
    /// [source_offset, source_offset + source_size) of its buffer straight into blocks from
    /// blocks_offset on (rows of DivCeil(width, 4) blocks), in one dispatch: no decode image.
    void RecordTranscode(VkCommandBuffer cmdbuf, const nvn_direct_astc_level& level,
                         VkDeviceSize source_offset, VkDeviceSize source_size, VkBuffer blocks,
                         VkDeviceSize blocks_offset, VkDeviceSize blocks_size, u32 width, u32 height);
    void MakeTranscode();
    VkPipeline TranscodePipeline();
    /// The encoder of a target (TargetOf(level)) and whether it takes bc7_encoder.comp's.
    VkPipeline EncodePipeline(u32 target) const;
    void FlushSmall(VkCommandBuffer cmdbuf);
    /// EglantinePS5 (DM_VK_ASTC_BATCH): the batch's programs, made at the start (batch stays false without them)
    void MakeBatch();
    /// The batch decoder of a block size (the program TexelPipeline gives, compiled with ASTC_BATCH), its key in
    /// batch_pipelines and the values TexelPipeline gives; null: the level is decoded as before.
    VkPipeline BatchPipeline(u32 block_width, u32 block_height, u32& key, u32& partition_base, u32& group_side);
    /// FlushSmall with the batch's programs: every pending level decoded (those not yet), encoded and copied (or
    /// written straight into its image)
    void FlushBatch(VkCommandBuffer cmdbuf);
    /// EglantinePS5 (DM_VK_ASTC_DIRECT_WRITE): the direct encoders, made after the batch's (direct stays false without them)
    void MakeDirect();
    /// The barrier the slots, the BC buffer and the table wait on after a flush, where the next flush's own does not
    /// come first (a level decoded or transcoded into its slot when it comes, Flush)
    void SlotsDone(VkCommandBuffer cmdbuf, VkPipelineStageFlags dst, VkAccessFlags dst_access);
    bool MakeTileResources();
    bool MakeSmallResources();

    const Device& device;
    MemoryAllocator& memory_allocator;
    std::mutex mutex;

    vk::DescriptorSetLayout decode_set_layout;
    vk::PipelineLayout decode_layout;
    vk::DescriptorUpdateTemplate decode_template;
    vk::ShaderModule decode_module;
    vk::Pipeline decode_pipeline;
    /// EglantinePS5 (EDEN_NX2_ASTC_MEASURE, measurement only): the decoder with MEASURE_MODE, used once
    /// EDEN_NX2_ASTC_MEASURE_AFTER seconds (default 70) have passed since start; empty otherwise.
    vk::Pipeline decode_measure_pipeline;
    std::chrono::steady_clock::time_point created_at = std::chrono::steady_clock::now();
    VkPipeline DecodePipeline() const;
    /// EglantinePS5 (EDEN_NX2_ASTC_DECODER, default 1; 0: astc_decoder.comp for everything):
    /// astc_decoder_texel.comp, a thread per texel in workgroups of 2 x 2 blocks, its local size
    /// the block's (a pipeline per block size, made at the size's first level or ahead for the
    /// common ones) and its tables in one buffer (textures/astc_luts.cpp).
    static constexpr std::size_t BlockSizes = 14;
    bool texel_decoder = false;
    vk::DescriptorSetLayout texel_set_layout;
    vk::PipelineLayout texel_layout;
    vk::DescriptorUpdateTemplate texel_template;
    vk::ShaderModule texel_module;
    std::array<vk::Pipeline, BlockSizes> texel_pipelines;
    std::array<bool, BlockSizes> texel_pipelines_tried{};
    vk::Buffer texel_luts;
    /// EglantinePS5 (EDEN_NX2_ASTC_DECODER=2 or 3): astc_decoder_texel.comp's ASTC_SHARED variant,
    /// which reads a block's weights and endpoints once a block into the workgroup's shared memory:
    /// the same layout, tables and texels. 2: for blocks of 36 texels and more (a workgroup is one
    /// block: 8x8 is one wave of 64), 3: for every size (2 x 2 blocks a group below 36 texels).
    /// A size whose pipeline is not made keeps the texel decoder's.
    u32 decoder_mode = 1;
    vk::ShaderModule shared_module;
    std::array<vk::Pipeline, BlockSizes> shared_pipelines;
    std::array<bool, BlockSizes> shared_pipelines_tried{};
    vk::DescriptorSetLayout encode_set_layout;
    vk::PipelineLayout encode_layout;
    vk::DescriptorUpdateTemplate encode_template;
    vk::ShaderModule encode_module;
    vk::Pipeline encode_pipeline;
    /// EglantinePS5 (DM_VK_ASTC_TARGET=bc7, DM_VK_ASTC_BC45=1): bc7_encoder.comp, for the targets
    /// past BC1 and BC3 (nvn_direct_astc_level::bc3 2 BC7, 3 BC4, 4 BC5); bc_encoder.comp's bindings
    /// and push constants. Empty: not made (those levels are then not recorded).
    vk::DescriptorSetLayout encode7_set_layout;
    vk::PipelineLayout encode7_layout;
    vk::DescriptorUpdateTemplate encode7_template;
    vk::ShaderModule encode7_module;
    vk::Pipeline encode7_pipeline;
    /// EglantinePS5 (DM_VK_ASTC_TRANSCODE): astc_decoder_texel.comp's ASTC_TRANSCODE variant, ASTC
    /// blocks of 4x4 or 8x8 texels to BC7 blocks with a thread an ASTC block: the decoder's input and
    /// tables, the BC buffer where its image is; one pipeline (the block's size is a push constant),
    /// made at its first level, or at the start under DM_VK_ASTC_TRANSCODE=1.
    bool transcode = false;
    bool transcode_pipeline_tried = false;
    vk::DescriptorSetLayout transcode_set_layout;
    vk::PipelineLayout transcode_layout;
    vk::DescriptorUpdateTemplate transcode_template;
    vk::ShaderModule transcode_module;
    vk::Pipeline transcode_pipeline;

    bool tile_resources_tried = false;
    bool tile_image_initialized = false;
    vk::Image tile_image;
    vk::ImageView tile_view;
    vk::Buffer tile_blocks;

    bool small_resources_tried = false;
    bool small_image_initialized = false;
    vk::Image small_image; ///< SmallSlots layers of SmallTile x SmallTile
    std::array<vk::ImageView, SmallSlots> small_views;
    vk::Buffer small_blocks; ///< SmallSlots regions of SmallTile x SmallTile bytes
    std::vector<PendingSmall> pending;
    VkCommandBuffer pending_cmdbuf = VK_NULL_HANDLE;

    /// EglantinePS5 (DM_VK_ASTC_BATCH): the batch decoders (astc_decoder_texel.comp with ASTC_BATCH: its two programs,
    /// a pipeline per block size and program, key 2 x the size's index + 1 for ASTC_SHARED), the batch encoders
    /// (bc_encoder.comp, bc7_encoder.comp), the table (written into the command buffer at each flush), a view of all
    /// the slots, and vkCmdUpdateBuffer (not in the device's dispatch table).
    bool batch = false;
    u32 batch_max_row = 65535;
    vk::DescriptorSetLayout batch_decode_set_layout;
    vk::PipelineLayout batch_decode_layout;
    vk::DescriptorUpdateTemplate batch_decode_template;
    vk::ShaderModule batch_texel_module;
    vk::ShaderModule batch_shared_module;
    std::array<vk::Pipeline, 2 * BlockSizes> batch_pipelines;
    std::array<bool, 2 * BlockSizes> batch_pipelines_tried{};
    vk::DescriptorSetLayout batch_encode_set_layout;
    vk::PipelineLayout batch_encode_layout;
    vk::DescriptorUpdateTemplate batch_encode_template;
    vk::ShaderModule batch_encode_module;
    vk::ShaderModule batch_encode7_module;
    vk::Pipeline batch_encode_pipeline;
    vk::Pipeline batch_encode7_pipeline;
    vk::Buffer batch_table;
    vk::ImageView small_array_view; ///< every slot (made with the slots under DM_VK_ASTC_BATCH)
    PFN_vkCmdUpdateBuffer cmd_update_buffer = nullptr;
    std::vector<AstcBatch::Level> batch_levels;
    AstcBatch::Plan batch_plan;
    std::vector<VkBufferImageCopy> batch_copies;
    /// The table's two halves (a flush writes the one the flush before last read: the last flush's start barrier is
    /// between them), each table_stride bytes; the half the next flush writes
    VkDeviceSize table_stride = 0;
    u32 table_half = 0;
    /// A flush's work with the slots, the BC buffer and the table that no barrier has waited on yet (SlotsDone)
    bool slots_busy = false;
    /// The command buffer a flush wrote images in since its last Flush (their writes are behind a barrier from there)
    VkCommandBuffer batch_cmdbuf = VK_NULL_HANDLE;

    /// EglantinePS5 (DM_VK_ASTC_DIRECT_WRITE): bc_encoder.comp and bc7_encoder.comp with ASTC_BATCH and ASTC_DIRECT: the
    /// batch encoders' bindings and binding 4, AstcBatch::DirectViews block views (push descriptors)
    bool direct = false;
    vk::DescriptorSetLayout direct_set_layout;
    vk::PipelineLayout direct_layout;
    vk::DescriptorUpdateTemplate direct_template;
    vk::ShaderModule direct_module;
    vk::ShaderModule direct7_module;
    vk::Pipeline direct_pipeline;
    vk::Pipeline direct7_pipeline;

    /// Stats' counters (the replay thread adds, the hitch line reads)
    std::array<std::atomic<u64>, 14> stats{};
    void Count(std::size_t which, u64 n = 1) {
        stats[which].fetch_add(n, std::memory_order_relaxed);
    }

    /// EglantinePS5 (boot time, EDEN_NX2_ASTC_AHEAD_LATER): the pipelines made ahead of their first texture, for the
    /// common block sizes: run now, or noted for the thread the constructor starts at its end (under the lock)
    void Ahead(void (NvnDirectAstc::*step)());
    void MakeTexelAhead();
    void MakeTranscodeAhead();
    void MakeBatchAhead();
    /// EDEN_NX2_ASTC_AHEAD_ALL: the other block sizes', compiled outside the lock after those
    void MakeOthersAhead();
    std::atomic<bool> ahead_stop{}; ///< the destructor waits: no further one is begun
    std::vector<void (NvnDirectAstc::*)()> ahead;
    /// Ready once they are made (the destructor waits for it before anything goes)
    std::future<void> ahead_done;
};

} // namespace Vulkan

#endif
