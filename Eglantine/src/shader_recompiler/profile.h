// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/common_types.h"

namespace Shader {

enum class Stage : u32;

struct Profile {
    u32 supported_spirv{0x00010000};
    bool unified_descriptor_binding{};
    bool support_descriptor_aliasing{};
    bool support_int8{};
    bool support_uniform_and_storage_buffer_8bit{};
    bool support_storage_buffer_8bit{};
    bool support_int16{};
    bool support_uniform_and_storage_buffer_16bit{};
    bool support_storage_buffer_16bit{};
    bool support_int64{};
    bool support_vertex_instance_id{};
    bool support_float_controls{};
    bool support_separate_denorm_behavior{};
    bool support_separate_rounding_mode{};
    bool support_fp16_denorm_preserve{};
    /// The device converts to fp16 with round-to-nearest-even when asked (RoundingModeRTE 16).
    bool support_fp16_rounding_rte{};
    /// fp16 and fp64 float controls must be set identically (independence 32_BIT_ONLY), and the
    /// device supports the fp64 counterparts of the fp16 modes above.
    bool fp16_float_controls_shared_with_fp64{};
    /// fp16 float controls can differ from fp32 ones (neither independence is NONE).
    bool fp16_float_controls_independent_of_fp32{};
    bool support_fp64_rounding_rte{};
    bool support_fp64_denorm_preserve{};
    bool support_fp32_denorm_preserve{};
    bool support_fp16_denorm_flush{};
    bool support_fp32_denorm_flush{};
    bool support_fp16_signed_zero_nan_preserve{};
    bool support_fp32_signed_zero_nan_preserve{};
    bool support_fp64_signed_zero_nan_preserve{};
    bool support_explicit_workgroup_layout{};
    bool support_workgroup_layout_8bit_access{};
    bool support_workgroup_layout_16bit_access{};
    bool support_shader_quad_control{};
    bool support_maximal_reconvergence{};
    bool support_quad_shuffles{};
    bool support_vote{};
    bool support_shuffle_relative{};
    u32 supported_subgroup_stages{0x7F};
    bool support_viewport_index_layer_non_geometry{};
    bool support_viewport_mask{};
    bool support_typeless_image_loads{};
    bool support_demote_to_helper_invocation{};
    bool support_int64_atomics{};
    /// Native OpAtomicFAddEXT on 32-bit float storage buffer words
    bool support_float32_atomic_add{};
    bool support_shared_int64_atomics{};
    bool support_derivative_control{};
    bool support_geometry_shader_passthrough{};
    bool support_native_ndc{};
    bool support_gl_nv_gpu_shader_5{};
    bool support_gl_amd_gpu_shader_half_float{};
    bool support_gl_texture_shadow_lod{};
    bool support_gl_warp_intrinsics{};
    bool support_gl_variable_aoffi{};
    bool support_gl_sparse_textures{};
    bool support_gl_derivative_control{};
    bool support_scaled_attributes{};
    bool support_multi_viewport{};
    bool support_geometry_streams{};
    bool support_sampled_image_array_nonuniform_indexing{};
    bool support_storage_image_array_nonuniform_indexing{};
    bool support_uniform_texel_buffer_array_nonuniform_indexing{};
    bool support_storage_texel_buffer_array_nonuniform_indexing{};
    /// Routed global memory accesses pick their storage buffer with OpSelect on a NonUniform
    /// variable pointer instead of one branch per candidate buffer. NVIDIA's driver hangs on the
    /// branch chain (#619). AMD lowers the NonUniform access to a waterfall loop, which spills in
    /// vertex and mesh shaders that already use every register, so it keeps the chain.
    bool select_global_memory_buffer{};
    bool route_single_candidates{};

    bool warp_size_potentially_larger_than_guest{};

    bool lower_left_origin_mode{};
    /// Fragment outputs have to be declared even if they are not written to avoid undefined values.
    /// See Ori and the Blind Forest's main menu for reference.
    bool need_declared_frag_colors{};
    /// Prevents fast math optimizations that may cause inaccuracies
    bool need_fastmath_off{};
    /// Some GPU vendors use a different rounding precision when calculating texture pixel
    /// coordinates with the 16.8 format in the ImageGather instruction than the Maxwell
    /// architecture. Applying an offset does fix this mismatching rounding behaviour.
    bool need_gather_subpixel_offset{};

    /// OpFClamp is broken and OpFMax + OpFMin should be used instead
    bool has_broken_spirv_clamp{};
    /// The Position builtin needs to be wrapped in a struct when used as an input
    bool has_broken_spirv_position_input{};
    /// Offset image operands with an unsigned type do not work
    bool has_broken_unsigned_image_offsets{};
    /// Signed instructions with unsigned data types are misinterpreted
    bool has_broken_signed_operations{};
    /// Float controls break when fp16 is enabled
    bool has_broken_fp16_float_controls{};
    /// Shared memory limit for compute shaders in bytes (0 = unknown).
    u32 max_compute_shared_memory_size{};
    /// Declaring fp32 denorm flush to zero miscompiles on some drivers
    bool has_broken_fp32_denorm_flush{};
    /// Dynamic vec4 indexing is broken on some OpenGL drivers
    bool has_gl_component_indexing_bug{};
    /// The precise type qualifier is broken in the fragment stage of some drivers
    bool has_gl_precise_bug{};
    /// Some drivers do not properly support floatBitsToUint when used on cbufs
    bool has_gl_cbuf_ftou_bug{};
    /// Some drivers poorly optimize boolean variable references
    bool has_gl_bool_ref_bug{};
    /// Ignores SPIR-V ordered vs unordered using GLSL semantics
    bool ignore_nan_fp_comparisons{};
    /// Some drivers have broken support for OpVectorExtractDynamic on subgroup mask inputs
    bool has_broken_spirv_subgroup_mask_vector_extract_dynamic{};
    bool has_broken_spirv_subgroup_shuffle{};
    bool has_broken_spirv_fragment_shuffle{};
    /// The guest's HMMA.16816.F16 runs on a cooperative matrix, in compute shaders
    bool support_cooperative_hmma{};
    /// Without the above, HMMA runs on 16x16x16 cooperative matrices through shared memory
    bool support_cooperative_hmma_16x16x16{};
    /// Without either, HMMA runs on 8x8x8 cooperative matrices through shared memory (Apple GPUs
    /// through MoltenVK)
    bool support_cooperative_hmma_8x8x8{};
    /// The software HMMA reads its operands from shared memory instead of subgroup shuffles,
    /// where shuffles cost more (Apple GPUs through MoltenVK)
    bool software_hmma_through_shared_memory{};
    /// The software HMMA writes both K=8 groups of a K=16 call straight-line instead of a loop,
    /// so one group's operand reads overlap the other's multiply-adds (latency-bound dispatches
    /// of a few waves per SIMD, RADV)
    bool software_hmma_unrolled{};
    /// The software HMMA sums each output's K=8 group in two chains of four products, added
    /// before the group's fp16 rounding, instead of one chain of eight
    bool software_hmma_split_chains{};
    /// The software HMMA (fp16 accumulator) multiplies and adds in fp16 pairs: each lane's two
    /// columns of a row in one f16vec2 FMA, rounding at every product instead of once a K=8 group
    bool software_hmma_packed_f16{};
    /// The software HMMA (shuffle form) issues a K=8 group's 16 shuffles before its multiply-adds
    /// instead of each right before its use, so their latencies overlap (RADV: ds_bpermute)
    bool software_hmma_batched_shuffles{};
    /// The software HMMA (shuffle form) reads A's row words with quad broadcasts (a lane's row is
    /// held by its own quad of four lanes) instead of general shuffles (RADV: one v_mov_b32 with
    /// DPP each instead of a ds_bpermute through the LDS path). Needs support_quad_shuffles.
    bool software_hmma_quad_rows{};
    /// The software HMMA (shuffle form, packed fp16) pairs B's two neighbouring columns in the
    /// lanes that hold them, before the shuffles: a reader gets (column 2t, column 2t + 1) of a k
    /// ready for its packed multiply-add instead of building it from two shuffled words
    bool software_hmma_packed_columns{};
    /// The software HMMA (shuffle form) gathers A's row words where it is called, once for the
    /// calls of a block that have the same A (an adventure game: four calls an A), and the helper
    /// takes the rows as parameters and runs both K=8 groups straight-line
    bool software_hmma_shared_rows{};
    /// The software HMMA (shuffle form, packed fp16) loops once a k pair (4 or 8 passes a call)
    /// instead of once a K=8 group: a smaller body for each inlined call, more passes
    bool software_hmma_k_loop{};
    /// The software HMMA (shuffle form) puts a helper written straight-line (K=8, unrolled,
    /// shared rows) in a loop of one pass, so each inlined call is blocks of its own
    bool software_hmma_wrapped{};
    /// A compute program whose software HMMAs sit in loops may be dispatched as several times its
    /// workgroups (along z), each copy of a workgroup doing every k-th pass of those loops: the
    /// program reads the factor from the dispatch (NumWorkgroups), so one translation serves any
    /// factor, 1 included. Only programs proven to keep nothing of a pass's HMMA results but
    /// storage buffer stores (emit_spirv_tensor.cpp FindPassSplit).
    bool software_hmma_pass_split{};
    /// The software HMMA (shuffle form, packed fp16, K=16) takes four calls of a block that have
    /// the same A in one helper: A's rows are gathered once a K=8 group for the four, and the
    /// loop, its selects and the pass split's check are paid once instead of four times
    bool software_hmma_grouped_calls{};
    /// Grouped calls also take two or three calls with the same A (a helper for each size), not
    /// only four
    bool software_hmma_grouped_pairs{};
    /// Grouped calls end a group before a call whose B or C words are defined after the group's
    /// first call, and try that call as the first of the next group, instead of leaving all of
    /// the would-be group single
    bool software_hmma_grouped_prefixes{};
    /// The software HMMA (shuffle form, packed fp16) keeps the B words that are defined in
    /// another block than their calls in shared memory, as the pairs its packed columns shuffle:
    /// written once where the word is defined, read by each call (four uvec2 a K=8 group) in
    /// place of the shuffles, and no register holds the word between (an adventure game: 144)
    bool software_hmma_lds_columns{};
    /// The software HMMA's packed columns read the lane's own B word through a shuffle, so the
    /// driver cannot lift the word's halves out of the program's loop (straight-line helpers)
    bool software_hmma_pinned_columns{};
    u32 max_subgroup_size{};

    /// EglantinePS5: the finished module goes through CompactSpirv (same results, less for the driver
    /// to compile)
    bool compact_spirv{};

    u32 gl_max_compute_smem_size{};

    /// Maxwell and earlier nVidia architectures have broken robust support
    bool has_broken_robust{};
    /// NVIDIA's Pascal-and-older compiler miscompiles accesses that call the non-inlined
    /// select_global_memory_buffer search: an adventure game's terrain and objects draw black, white or
    /// with holes (#2382, #2442). Every stage searches inline there, as task and mesh programs do.
    bool has_broken_global_memory_search_call{};
    /// RADV before Mesa 26.2.5 keeps stale vertex user SGPR state when a mesh shader without the
    /// grid size or draw index is bound, and the next mesh draw hangs the GPU (Mesa MR 45092).
    /// Native mesh shaders read the grid size there so that RADV gives them that SGPR.
    bool has_broken_mesh_user_sgprs{};

    u64 min_ssbo_alignment{};
    u32 max_user_clip_distances{};

    bool SupportsSubgroupStage(Stage stage) const {
        return (supported_subgroup_stages & (1u << static_cast<u32>(stage))) != 0;
    }
};

} // namespace Shader
