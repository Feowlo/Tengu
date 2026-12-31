// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "common/common_types.h"
#include "common/logging.h"
#include "shader_recompiler/frontend/ir/program.h"

namespace Shader::Backend::SPIRV {
namespace {

constexpr u32 GUEST_WARP_LANES = 32;
constexpr u32 LayoutRowMajor = 0;
constexpr u32 LayoutColumnMajor = 1;

// A cooperative matrix needs its whole subgroup: every row of the workgroup fills whole warps and
// the pipeline is created with full subgroups. Cooperative matrices also need the Vulkan memory
// model, which has no Coherent decoration, so a program that needs coherent memory keeps the
// emulation.
bool SupportsCooperativeHmma(const IR::Program& program) {
    return program.stage == Stage::Compute && program.workgroup_size[0] != 0 &&
           program.workgroup_size[0] % GUEST_WARP_LANES == 0 &&
           !program.info.requires_coherent_global_memory &&
           !program.info.requires_coherent_image_memory;
}

// Sirit lacks the cooperative matrix instructions. They are emitted as instructions with the same
// word layout, and PatchCooperativeHmma replaces the opcodes after assembly: OpTypeStruct for the
// types, OpSelect for the multiply-add, an OpLoad of a matrix for a load and a 7-word OpStore of a
// multiply-add result for a store. The type operands are constants that no real structure has as
// members. B and the accumulator are 16 rows by the given columns.
void DeclareCooperativeMatrices(Sirit::Module& module, u32 spirv_version) {
    module.AddExtension("SPV_KHR_cooperative_matrix");
    module.AddCapability(spv::Capability::CooperativeMatrixKHR);
    module.AddCapability(spv::Capability::Float16);
    if (spirv_version < 0x00010500) {
        module.AddExtension("SPV_KHR_vulkan_memory_model");
    }
    module.AddCapability(spv::Capability::VulkanMemoryModel);
    module.AddCapability(spv::Capability::VulkanMemoryModelDeviceScope);
    module.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::Vulkan);
}

Id DefineMatrixType(Sirit::Module& module, Id u32_type, Id component, u32 rows, u32 cols,
                    spv::CooperativeMatrixUse use) {
    const auto constant{[&](u32 value) { return module.Constant(u32_type, value); }};
    return module.TypeStruct(component, constant(static_cast<u32>(spv::Scope::Subgroup)),
                             constant(rows), constant(cols), constant(static_cast<u32>(use)));
}

CooperativeHmmaTypes DefineCooperativeHmmaTypes(Sirit::Module& module, Id u32_type, u32 columns,
                                                u32 spirv_version) {
    DeclareCooperativeMatrices(module, spirv_version);
    const Id float16{module.TypeFloat(16)};
    const auto matrix{[&](u32 cols, spv::CooperativeMatrixUse use) {
        return DefineMatrixType(module, u32_type, float16, 16, cols, use);
    }};
    const Id matrix_c{matrix(columns, spv::CooperativeMatrixUse::MatrixAccumulatorKHR)};
    return CooperativeHmmaTypes{
        .float16 = float16,
        .float16x2 = module.TypeVector(float16, 2),
        .matrix_a = matrix(16, spv::CooperativeMatrixUse::MatrixAKHR),
        .matrix_b = matrix(columns, spv::CooperativeMatrixUse::MatrixBKHR),
        .matrix_c = matrix_c,
        .product = matrix_c,
    };
}

// 8x8 tiles for hosts whose only shape is 8x8x8 (Apple GPUs' simdgroup matrices through
// MoltenVK): fp16 A, B and C/D tiles, and an fp32 accumulator for the multiply-add.
CooperativeHmmaTypes DefineCooperativeHmmaTileTypes(Sirit::Module& module, Id u32_type,
                                                    u32 spirv_version) {
    DeclareCooperativeMatrices(module, spirv_version);
    const Id float16{module.TypeFloat(16)};
    const Id float32{module.TypeFloat(32)};
    const Id matrix_f32{DefineMatrixType(module, u32_type, float32, 8, 8,
                                         spv::CooperativeMatrixUse::MatrixAccumulatorKHR)};
    return CooperativeHmmaTypes{
        .float16 = float16,
        .float16x2 = module.TypeVector(float16, 2),
        .matrix_a =
            DefineMatrixType(module, u32_type, float16, 8, 8, spv::CooperativeMatrixUse::MatrixAKHR),
        .matrix_b =
            DefineMatrixType(module, u32_type, float16, 8, 8, spv::CooperativeMatrixUse::MatrixBKHR),
        .matrix_c = DefineMatrixType(module, u32_type, float16, 8, 8,
                                     spv::CooperativeMatrixUse::MatrixAccumulatorKHR),
        .matrix_f32 = matrix_f32,
        .product = matrix_f32,
    };
}

// HMMA.16816.F16 on a cooperative matrix. Each lane already holds its share of the matrices in
// registers, so no data moves between lanes or through memory: the lane's halves become the
// matrix's local elements. Vulkan leaves their order to the driver; NVIDIA's is the guest's except
// that A's middle registers swap (see the self-test in vk_cooperative_hmma_test.cpp).
Id EmitCooperativeHmma(Sirit::Module& module, const CooperativeHmmaTypes& types, Id u32_type,
                       Id u32x2_type, Id a, Id b, Id c) {
    const auto insert_word{[&](Id matrix_type, Id matrix, Id vector, u32 word, u32 slot) {
        const Id halves{module.OpBitcast(types.float16x2,
                                         module.OpCompositeExtract(u32_type, vector, word))};
        for (u32 half = 0; half < 2; ++half) {
            matrix = module.OpCompositeInsert(
                matrix_type, module.OpCompositeExtract(types.float16, halves, half), matrix,
                slot * 2 + half);
        }
        return matrix;
    }};
    constexpr std::array<u32, 4> a_words{0, 2, 1, 3};
    Id matrix_a{module.OpUndef(types.matrix_a)};
    for (u32 slot = 0; slot < a_words.size(); ++slot) {
        matrix_a = insert_word(types.matrix_a, matrix_a, a, a_words[slot], slot);
    }
    Id matrix_b{module.OpUndef(types.matrix_b)};
    Id matrix_c{module.OpUndef(types.matrix_c)};
    for (u32 slot = 0; slot < 2; ++slot) {
        matrix_b = insert_word(types.matrix_b, matrix_b, b, slot, slot);
        matrix_c = insert_word(types.matrix_c, matrix_c, c, slot, slot);
    }
    // OpCooperativeMatrixMulAddKHR after PatchCooperativeHmma.
    const Id matrix_d{module.OpSelect(types.matrix_c, matrix_a, matrix_b, matrix_c)};
    const auto extract_word{[&](u32 word) {
        return module.OpBitcast(
            u32_type,
            module.OpCompositeConstruct(
                types.float16x2, module.OpCompositeExtract(types.float16, matrix_d, word * 2),
                module.OpCompositeExtract(types.float16, matrix_d, word * 2 + 1)));
    }};
    return module.OpCompositeConstruct(u32x2_type, extract_word(0), extract_word(1));
}

Id SharedWord(EmitContext& ctx, Id index) {
    if (ctx.uses_explicit_workgroup_layout) {
        return ctx.OpAccessChain(ctx.shared_u32, ctx.shared_memory_u32, ctx.u32_zero_value, index);
    }
    return ctx.OpAccessChain(ctx.shared_u32, ctx.shared_memory_u32, index);
}

void SubgroupBarrier(EmitContext& ctx) {
    const Id scope{ctx.Const(static_cast<u32>(spv::Scope::Subgroup))};
    ctx.OpControlBarrier(scope, scope,
                         ctx.BarrierSemantics(spv::MemorySemanticsMask::AcquireRelease |
                                              spv::MemorySemanticsMask::WorkgroupMemory));
}

// One HMMA.16816.F16 (or .1688 with zero upper halves) of a 32-lane warp on 16x16x16 matrices: the
// NVIDIA fragments go to row-major A, column-major B (columns 8-15 zero) and row-major C tiles in
// shared memory, one cooperative-matrix multiply-add replaces the per-lane emulation, and each lane
// reads its two D words back from where it wrote C.
Id EmitCooperativeTensorMulAdd(EmitContext& ctx, const CooperativeHmmaTypes& types,
                               u32 scratch_word, Id a, Id b, Id c) {
    const Id u32ty = ctx.U32[1];
    const auto imm = [&](u32 value) { return ctx.Const(value); };
    const auto add = [&](Id lhs, Id rhs) { return ctx.OpIAdd(u32ty, lhs, rhs); };
    const Id lane = ctx.OpBitwiseAnd(u32ty, ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id),
                                     imm(31));
    const Id subgroup = ctx.OpLoad(u32ty, ctx.tensor_subgroup_id);
    const Id base = add(imm(scratch_word), ctx.OpIMul(u32ty, subgroup, imm(384)));
    const Id tile_a = base;
    const Id tile_b = add(base, imm(128));
    const Id tile_c = add(base, imm(256));
    const Id g = ctx.OpShiftRightLogical(u32ty, lane, imm(2));
    const Id t = ctx.OpBitwiseAnd(u32ty, lane, imm(3));
    // Word of (row, first column pair) in a 16x16 fp16 tile with 8 words a row/column.
    const Id row_lo = add(ctx.OpShiftLeftLogical(u32ty, g, imm(3)), t);  // row g,   cols 2t
    const Id row_hi = add(row_lo, imm(64));                                // row g+8, cols 2t
    const auto store = [&](Id tile, Id word, Id value) {
        ctx.StoreShared(SharedWord(ctx, add(tile, word)), value);
    };
    store(tile_a, row_lo, ctx.OpCompositeExtract(u32ty, a, 0));
    store(tile_a, row_hi, ctx.OpCompositeExtract(u32ty, a, 1));
    store(tile_a, add(row_lo, imm(4)), ctx.OpCompositeExtract(u32ty, a, 2));
    store(tile_a, add(row_hi, imm(4)), ctx.OpCompositeExtract(u32ty, a, 3));
    // B column g holds k pairs t (b0) and t+4 (b1); columns 8-15 (words 64-127) are zero.
    store(tile_b, row_lo, ctx.OpCompositeExtract(u32ty, b, 0));
    store(tile_b, add(row_lo, imm(4)), ctx.OpCompositeExtract(u32ty, b, 1));
    store(tile_b, add(lane, imm(64)), ctx.u32_zero_value);
    store(tile_b, add(lane, imm(96)), ctx.u32_zero_value);
    store(tile_c, row_lo, ctx.OpCompositeExtract(u32ty, c, 0));
    store(tile_c, row_hi, ctx.OpCompositeExtract(u32ty, c, 1));
    SubgroupBarrier(ctx);
    const Id stride = imm(8);
    const auto visible = ctx.SharedMemoryAccess(spv::MemoryAccessMask::MakePointerVisible);
    const auto available = ctx.SharedMemoryAccess(spv::MemoryAccessMask::MakePointerAvailable);
    // OpCooperativeMatrixLoadKHR %type %pointer %layout %stride %memory_operands after
    // PatchCooperativeHmma.
    const auto load = [&](Id type, Id tile, u32 layout) {
        const std::array<Sirit::MemoryAccessLiteral, 4> operands{imm(layout).value, stride.value,
                                                                 visible[0], visible[1]};
        return ctx.OpLoad(type, SharedWord(ctx, tile),
                          std::span<const Sirit::MemoryAccessLiteral>(operands));
    };
    const Id matrix_a = load(types.matrix_a, tile_a, LayoutRowMajor);
    const Id matrix_b = load(types.matrix_b, tile_b, LayoutColumnMajor);
    const Id matrix_c = load(types.matrix_c, tile_c, LayoutRowMajor);
    // OpCooperativeMatrixMulAddKHR and OpCooperativeMatrixStoreKHR %pointer %object %layout
    // %stride %memory_operands after PatchCooperativeHmma.
    const Id matrix_d = ctx.OpSelect(types.matrix_c, matrix_a, matrix_b, matrix_c);
    const std::array<Sirit::MemoryAccessLiteral, 4> store_operands{
        imm(LayoutRowMajor).value, stride.value, available[0], available[1]};
    ctx.OpStore(SharedWord(ctx, tile_c), matrix_d,
                std::span<const Sirit::MemoryAccessLiteral>(store_operands));
    SubgroupBarrier(ctx);
    const Id d0 = ctx.LoadShared(u32ty, SharedWord(ctx, add(tile_c, row_lo)));
    const Id d1 = ctx.LoadShared(u32ty, SharedWord(ctx, add(tile_c, row_hi)));
    return ctx.OpCompositeConstruct(ctx.U32[2], d0, d1);
}

constexpr u32 TileScratchWords = 256;

// The warp's scratch for the 8x8 tile lowering, which always runs under the Vulkan memory model.
struct TileScratch {
    Id u32_type;
    Id u32x2_type;
    Id lane; ///< The lane in its warp
    Id base; ///< The warp's first scratch word
    std::function<Id(Id)> word_pointer;
};

// One HMMA.16816.F16 (or .1688 with zero upper halves) of a 32-lane warp on 8x8x8 matrices. The
// fragments go to shared memory as for 16x16x16 (A row-major 16x16 at word 0, B column-major 16x8
// at 128, C row-major 16x8 at 192), and each 8-row half of D is two multiply-adds of 8x8 tiles.
// HMMA.F16 adds the 8 products of a K=8 group to C and rounds once to fp16, k 0-7 then k 8-15,
// where an fp16 tile's multiply-add rounds after every product (Apple's simdgroup_half8x8). So each
// group accumulates in fp32, rounded to fp16 between the two.
Id EmitCooperativeTileMulAdd(Sirit::Module& module, const CooperativeHmmaTypes& types,
                             const TileScratch& scratch, Id a, Id b, Id c) {
    const Id u32ty = scratch.u32_type;
    const auto imm = [&](u32 value) { return module.Constant(u32ty, value); };
    const auto add = [&](Id lhs, Id rhs) { return module.OpIAdd(u32ty, lhs, rhs); };
    const Id workgroup = imm(static_cast<u32>(spv::Scope::Workgroup));
    const Id subgroup = imm(static_cast<u32>(spv::Scope::Subgroup));
    const auto access = [&](spv::MemoryAccessMask availability) {
        return std::array<Sirit::MemoryAccessLiteral, 2>{
            availability | spv::MemoryAccessMask::NonPrivatePointer, workgroup.value};
    };
    const auto visible = access(spv::MemoryAccessMask::MakePointerVisible);
    const auto available = access(spv::MemoryAccessMask::MakePointerAvailable);
    const auto barrier = [&] {
        module.OpControlBarrier(
            subgroup, subgroup,
            imm(static_cast<u32>(spv::MemorySemanticsMask::AcquireRelease |
                                 spv::MemorySemanticsMask::WorkgroupMemory |
                                 spv::MemorySemanticsMask::MakeAvailable |
                                 spv::MemorySemanticsMask::MakeVisible)));
    };
    const Id tile_a = scratch.base;
    const Id tile_b = add(scratch.base, imm(128));
    const Id tile_c = add(scratch.base, imm(192));
    const Id g = module.OpShiftRightLogical(u32ty, scratch.lane, imm(2));
    const Id t = module.OpBitwiseAnd(u32ty, scratch.lane, imm(3));
    // Row g, columns 2t and 2t+1, in rows of 8 words (A, and B's columns) and of 4 words (C).
    const Id row = add(module.OpShiftLeftLogical(u32ty, g, imm(3)), t);
    const Id row_c = add(module.OpShiftLeftLogical(u32ty, g, imm(2)), t);
    const auto store = [&](Id tile, Id word, Id value) {
        module.OpStore(scratch.word_pointer(add(tile, word)), value,
                       std::span<const Sirit::MemoryAccessLiteral>(available));
    };
    const auto word = [&](Id vector, u32 index) {
        return module.OpCompositeExtract(u32ty, vector, index);
    };
    store(tile_a, row, word(a, 0));
    store(tile_a, add(row, imm(64)), word(a, 1));
    store(tile_a, add(row, imm(4)), word(a, 2));
    store(tile_a, add(row, imm(68)), word(a, 3));
    store(tile_b, row, word(b, 0));
    store(tile_b, add(row, imm(4)), word(b, 1));
    store(tile_c, row_c, word(c, 0));
    store(tile_c, add(row_c, imm(32)), word(c, 1));
    barrier();
    // OpCooperativeMatrixLoadKHR %type %pointer %layout %stride %memory_operands and
    // OpCooperativeMatrixStoreKHR %pointer %object %layout %stride %memory_operands after
    // PatchCooperativeHmma. Strides count words.
    const auto load = [&](Id type, Id tile, u32 offset, u32 layout, u32 stride) {
        const std::array<Sirit::MemoryAccessLiteral, 4> operands{
            imm(layout).value, imm(stride).value, visible[0], visible[1]};
        return module.OpLoad(type, scratch.word_pointer(add(tile, imm(offset))),
                             std::span<const Sirit::MemoryAccessLiteral>(operands));
    };
    std::array<Id, 2> matrix_b;
    for (u32 group = 0; group < 2; ++group) {
        matrix_b[group] = load(types.matrix_b, tile_b, group * 4, LayoutColumnMajor, 8);
    }
    for (u32 half = 0; half < 2; ++half) {
        const Id c_tile = load(types.matrix_c, tile_c, half * 32, LayoutRowMajor, 4);
        Id accumulator = module.OpFConvert(types.matrix_f32, c_tile);
        for (u32 group = 0; group < 2; ++group) {
            const Id a_tile =
                load(types.matrix_a, tile_a, half * 64 + group * 4, LayoutRowMajor, 8);
            if (group == 1) {
                accumulator = module.OpFConvert(types.matrix_f32,
                                                module.OpFConvert(types.matrix_c, accumulator));
            }
            // OpCooperativeMatrixMulAddKHR after PatchCooperativeHmma.
            accumulator = module.OpSelect(types.product, a_tile, matrix_b[group], accumulator);
        }
        const Id d_tile = module.OpFConvert(types.matrix_c, accumulator);
        const std::array<Sirit::MemoryAccessLiteral, 4> operands{
            imm(LayoutRowMajor).value, imm(4).value, available[0], available[1]};
        module.OpStore(scratch.word_pointer(add(tile_c, imm(half * 32))), d_tile,
                       std::span<const Sirit::MemoryAccessLiteral>(operands));
    }
    barrier();
    const auto read = [&](Id word_index) {
        return module.OpLoad(u32ty, scratch.word_pointer(add(tile_c, word_index)),
                             std::span<const Sirit::MemoryAccessLiteral>(visible));
    };
    return module.OpCompositeConstruct(scratch.u32x2_type, read(row_c),
                                       read(add(row_c, imm(32))));
}
} // Anonymous namespace

bool UsesCooperativeHmma(const Profile& profile, const IR::Program& program) {
    if (!profile.support_cooperative_hmma || !SupportsCooperativeHmma(program)) {
        return false;
    }
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::TensorMulAdd && inst.Flags<u32>() == 16) {
                return true;
            }
        }
    }
    return false;
}

namespace {
bool HasUniformMatrixCalls(const IR::Program& program);
} // Anonymous namespace

std::optional<u32> ReserveCooperativeHmmaScratch(const Profile& profile, IR::Program& program) {
    const bool tiles = profile.support_cooperative_hmma_8x8x8;
    if ((!profile.support_cooperative_hmma_16x16x16 && !tiles) ||
        !SupportsCooperativeHmma(program)) {
        return std::nullopt;
    }
    bool has_hmma{};
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            has_hmma |= inst.GetOpcode() == IR::Opcode::TensorMulAdd;
        }
    }
    // Metal's simdgroup matrices need the whole SIMD-group in uniform control flow: keep HMMAs
    // inside an If or after a loop on the emulation, as the staged software helper does.
    if (!has_hmma || (tiles && !HasUniformMatrixCalls(program))) {
        return std::nullopt;
    }
    const u32 invocations = program.workgroup_size[0] * program.workgroup_size[1] *
                            program.workgroup_size[2];
    const u32 subgroups = invocations / GUEST_WARP_LANES;
    const u32 scratch_offset = (program.shared_memory_size + 15U) & ~15U;
    const u32 total = scratch_offset + subgroups * (tiles ? TileScratchWords : 384U) * 4U;
    // Past the device limit the pipeline would fail to build: keep the emulation.
    if (profile.max_compute_shared_memory_size != 0 &&
        total > profile.max_compute_shared_memory_size) {
        return std::nullopt;
    }
    program.shared_memory_size = total;
    return scratch_offset / 4U;
}

namespace {
// Whether the entry point can request fp16 round-to-nearest-even and denorm preserve, so that an
// fp32 -> fp16 -> fp32 conversion rounds like the software rounding below. The two agree for
// every non-NaN fp32 input; a NaN stays a NaN.
bool CanRoundHalfNatively(const Profile& profile, const Info& info) {
    if (!profile.support_float_controls || profile.has_broken_fp16_float_controls ||
        !profile.support_fp16_rounding_rte || !profile.support_fp16_denorm_preserve ||
        !profile.fp16_float_controls_independent_of_fp32 || info.uses_fp16_denorms_flush) {
        return false;
    }
    if (profile.support_separate_denorm_behavior && profile.support_separate_rounding_mode) {
        return true;
    }
    // fp64 has to take the same modes, which match how the guest treats fp64 by default.
    return profile.fp16_float_controls_shared_with_fp64 && profile.support_fp64_rounding_rte &&
           profile.support_fp64_denorm_preserve;
}

// uvec4 a 32-lane subgroup in the software helpers' staging array: A's 16 rows and B's 8
// columns of 8 words, 2 uvec4 each.
constexpr u32 StagedVectorsPerWarp = 48;
constexpr u32 StagedColumnsVector = 32;

// Whether every HMMA sits at the top level of the structured program, so that every lane of a warp
// reaches the subgroup barriers of the staged helper. Calls inside an If, or after a loop, keep
// the shuffles. From Eglantine PR 758 (EDEN_NX2_HMMA_SHARED_B, unmerged).
bool HasUniformMatrixCalls(const IR::Program& program) {
    const IR::AbstractSyntaxNode* last_call{};
    for (const auto& node : program.syntax_list) {
        if (node.type != IR::AbstractSyntaxNode::Type::Block) {
            continue;
        }
        for (const auto& inst : node.data.block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::TensorMulAdd) {
                last_call = &node;
            }
        }
    }
    if (!last_call) {
        return false;
    }
    u32 nesting{};
    for (const auto& node : program.syntax_list) {
        switch (node.type) {
        case IR::AbstractSyntaxNode::Type::Block:
            if (nesting) {
                for (const auto& inst : node.data.block->Instructions()) {
                    if (inst.GetOpcode() == IR::Opcode::TensorMulAdd) {
                        return false;
                    }
                }
            }
            if (&node == last_call) {
                return nesting == 0;
            }
            break;
        case IR::AbstractSyntaxNode::Type::If:
            ++nesting;
            break;
        case IR::AbstractSyntaxNode::Type::EndIf:
            if (nesting == 0) {
                return false;
            }
            --nesting;
            break;
        default:
            return false;
        }
    }
    return false;
}

// Whether the software helpers read their operands from a staging array in shared memory: each
// lane stores its six fragment words and reads the rows and columns it multiplies as four uvec4 a
// K=8 group, where 32 subgroup shuffles a call cost more (Apple GPUs: an adventure game's output network
// takes 47 ms through shuffles, 8 ms staged). Each warp must be one 32-lane subgroup. With explicit
// workgroup layout (RADV) the array is a Block of its own past the program's shared memory
// (DefineSoftwareHmmaStage).
bool UsesStagedSoftwareHmma(const EmitContext& ctx, const IR::Program& program) {
    if (!ctx.profile.software_hmma_through_shared_memory || program.stage != Stage::Compute ||
        ctx.profile.max_subgroup_size != GUEST_WARP_LANES ||
        program.workgroup_size[0] == 0 || program.workgroup_size[0] % GUEST_WARP_LANES != 0) {
        return false;
    }
    const u32 invocations = program.workgroup_size[0] * program.workgroup_size[1] *
                            program.workgroup_size[2];
    const u32 stage_bytes = invocations / GUEST_WARP_LANES * StagedVectorsPerWarp * 16;
    if (ctx.profile.max_compute_shared_memory_size != 0 &&
        (program.shared_memory_size + 15U) / 16U * 16U + stage_bytes >
            ctx.profile.max_compute_shared_memory_size) {
        return false;
    }
    return HasUniformMatrixCalls(program);
}

void DefineSoftwareHmmaStage(EmitContext& ctx, const IR::Program& program) {
    const u32 invocations = program.workgroup_size[0] * program.workgroup_size[1] *
                            program.workgroup_size[2];
    u32 vectors = invocations / GUEST_WARP_LANES * StagedVectorsPerWarp;
    if (ctx.uses_explicit_workgroup_layout) {
        // Every Workgroup variable of such a module is a Block, and Blocks alias: the array goes
        // past the program's shared memory (its uvec4 view ends at the size rounded up to 16).
        // A struct of the same array type as that view would be the same type with another
        // member offset, so the array is one vector longer then.
        const u32 offset = (program.shared_memory_size + 15U) / 16U * 16U;
        if (program.shared_memory_size != 0 && vectors == offset / 16U) {
            ++vectors;
        }
        const Id array = ctx.TypeArray(ctx.U32[4], ctx.Const(vectors));
        ctx.Decorate(array, spv::Decoration::ArrayStride, 16U);
        const Id block = ctx.TypeStruct(array);
        ctx.MemberDecorate(block, 0U, spv::Decoration::Offset, offset);
        ctx.Decorate(block, spv::Decoration::Block);
        ctx.software_hmma_stage = ctx.AddGlobalVariable(
            ctx.TypePointer(spv::StorageClass::Workgroup, block), spv::StorageClass::Workgroup);
        ctx.Decorate(ctx.software_hmma_stage, spv::Decoration::Aliased);
        ctx.software_hmma_stage_block = true;
    } else {
        const Id array = ctx.TypeArray(ctx.U32[4], ctx.Const(vectors));
        ctx.software_hmma_stage = ctx.AddGlobalVariable(
            ctx.TypePointer(spv::StorageClass::Workgroup, array), spv::StorageClass::Workgroup);
    }
    ctx.Name(ctx.software_hmma_stage, "hmma_stage");
    if (ctx.profile.supported_spirv >= 0x00010400) {
        ctx.interfaces.push_back(ctx.software_hmma_stage);
    }
    const Id input_u32 = ctx.TypePointer(spv::StorageClass::Input, ctx.U32[1]);
    ctx.tensor_subgroup_id = ctx.AddGlobalVariable(input_u32, spv::StorageClass::Input);
    ctx.Decorate(ctx.tensor_subgroup_id, spv::Decoration::BuiltIn, spv::BuiltIn::SubgroupId);
    ctx.interfaces.push_back(ctx.tensor_subgroup_id);
}

// A's word of a row for a k pair: the word (a0 or a2 for row g, a1 or a3 for row g + 8) of the
// lane's quad whose lane is the k pair. A quad broadcast where the profile asks for it (RADV:
// one v_mov_b32 with DPP), else the general shuffle (RADV: a ds_bpermute).
Id GatherRowWord(EmitContext& ctx, bool quad, Id word, u32 component) {
    const Id u32ty = ctx.U32[1];
    const Id scope = ctx.Const(static_cast<u32>(spv::Scope::Subgroup));
    if (quad) {
        return ctx.OpGroupNonUniformQuadBroadcast(u32ty, scope, word, ctx.Const(component));
    }
    const Id lane = ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id);
    const Id quad_base = ctx.OpBitwiseAnd(u32ty, lane, ctx.Const(~3U));
    return ctx.OpGroupNonUniformShuffle(u32ty, scope, word,
                                        ctx.OpIAdd(u32ty, quad_base, ctx.Const(component)));
}

// Shared rows: each HMMA call's leader, the first call of its block with the same A words and
// depth. Within a block the leader's gathered rows dominate the later calls, and the same SSA
// words give the same rows. A call whose A is not a plain composite of words leads itself.
void FindSharedRowLeaders(EmitContext& ctx, const IR::Program& program) {
    struct Seen {
        std::array<IR::Value, 4> words;
        u32 depth;
        const IR::Inst* leader;
    };
    std::vector<Seen> seen;
    for (const auto* block : program.blocks) {
        seen.clear();
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::TensorMulAdd || inst.Flags<u32>() == 0) {
                continue;
            }
            const IR::Inst* leader = &inst;
            const IR::Value matrix = inst.Arg(0).Resolve();
            if (!matrix.IsImmediate() &&
                matrix.Inst()->GetOpcode() == IR::Opcode::CompositeConstructU32x4) {
                Seen entry{.words = {}, .depth = inst.Flags<u32>(), .leader = &inst};
                for (u32 i = 0; i < 4; ++i) {
                    entry.words[i] = matrix.Inst()->Arg(i).Resolve();
                }
                const auto it = std::ranges::find_if(seen, [&](const Seen& other) {
                    return other.depth == entry.depth && other.words == entry.words;
                });
                if (it != seen.end()) {
                    leader = it->leader;
                } else {
                    seen.push_back(entry);
                }
            }
            ctx.software_hmma_row_leaders.insert_or_assign(&inst, leader);
        }
    }
}

// Shared rows: the row vectors a call passes to its helper, gathered at the block's first call
// with this A. Vector group * 2 + row holds, in component k pair, A's word of row g (row 0) or
// g + 8 (row 1) for that k pair of the K=8 group; depth 8 has the lower group only.
std::array<Id, 4> SharedRows(EmitContext& ctx, const IR::Inst* inst, Id a, u32 depth) {
    const auto leader_it = ctx.software_hmma_row_leaders.find(inst);
    const IR::Inst* const leader = leader_it != ctx.software_hmma_row_leaders.end()
                                       ? leader_it->second
                                       : inst;
    if (const auto it = ctx.software_hmma_rows.find(leader); it != ctx.software_hmma_rows.end()) {
        return it->second;
    }
    const Id u32ty = ctx.U32[1];
    std::array<Id, 4> rows{};
    for (u32 group = 0; group < (depth == 16 ? 2U : 1U); ++group) {
        for (u32 row = 0; row < 2; ++row) {
            const Id word = ctx.OpCompositeExtract(u32ty, a, row + group * 2);
            std::array<Id, 4> words;
            for (u32 component = 0; component < 4; ++component) {
                words[component] = GatherRowWord(ctx, ctx.software_hmma_quad_rows, word, component);
            }
            rows[group * 2 + row] =
                ctx.OpCompositeConstruct(ctx.U32[4], words[0], words[1], words[2], words[3]);
        }
    }
    // A call that is not its block's first with this A (the leader was not emitted: cannot
    // happen in block order) would cache under the leader all the same: same words, same rows.
    ctx.software_hmma_rows.insert_or_assign(leader, rows);
    return rows;
}

// LDS columns: bytes of a staged B word, 16 uvec2 (one for each lane of an even column).
constexpr u32 ColumnWordPairs = 16;
constexpr u32 ColumnWordBytes = ColumnWordPairs * 8;

// LDS columns: which B words go to shared memory where they are defined, and which calls read
// them there. A word is taken when it is defined in another block than the call (it is kept in
// a register from there to the call: an adventure game's networks define 144 before their loop and
// keep them through it), a call when every word it multiplies is taken. Nothing is taken when
// the words of all warps do not fit the device's shared memory after the program's own.
void FindStagedColumns(EmitContext& ctx, const IR::Program& program) {
    if (!ctx.profile.software_hmma_lds_columns || !ctx.profile.software_hmma_packed_f16 ||
        !CanRoundHalfNatively(ctx.profile, program.info) || program.stage != Stage::Compute ||
        ctx.profile.max_subgroup_size != GUEST_WARP_LANES || program.workgroup_size[0] == 0 ||
        program.workgroup_size[0] % GUEST_WARP_LANES != 0) {
        return;
    }
    // (the guest's uvec2 view of a 128-byte shared memory would be the stage's inner array type)
    if (ctx.uses_explicit_workgroup_layout && program.shared_memory_size / 8U == ColumnWordPairs) {
        return;
    }
    std::unordered_map<const IR::Inst*, const IR::Block*> blocks;
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            blocks.emplace(&inst, block);
        }
    }
    u32 words{};
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::TensorMulAdd) continue;
            const u32 depth = inst.Flags<u32>();
            if ((depth != 8 && depth != 16) || (depth == 16 && ctx.cooperative_hmma)) continue;
            const IR::Value matrix = inst.Arg(1).Resolve();
            if (matrix.IsImmediate() ||
                matrix.Inst()->GetOpcode() != IR::Opcode::CompositeConstructU32x2) {
                continue;
            }
            std::array<const IR::Inst*, 2> defs{};
            bool taken{true};
            for (u32 i = 0; i < (depth == 16 ? 2U : 1U) && taken; ++i) {
                const IR::Value word = matrix.Inst()->Arg(i).Resolve();
                if (word.IsImmediate()) {
                    taken = false;
                    break;
                }
                defs[i] = word.Inst();
                const auto it = blocks.find(defs[i]);
                taken = it != blocks.end() && it->second != block;
            }
            if (!taken) continue;
            std::array<u32, 2> slots{};
            for (u32 i = 0; i < (depth == 16 ? 2U : 1U); ++i) {
                const auto [it, added] = ctx.software_hmma_column_slots.try_emplace(defs[i], words);
                words += added ? 1U : 0U;
                slots[i] = it->second;
            }
            ctx.software_hmma_column_calls.insert_or_assign(&inst, slots);
        }
    }
    const u32 warps = program.workgroup_size[0] * program.workgroup_size[1] *
                      program.workgroup_size[2] / GUEST_WARP_LANES;
    const u64 total = (program.shared_memory_size + 15ULL) / 16U * 16U +
                      u64{warps} * words * ColumnWordBytes;
    if (words == 0 || (ctx.profile.max_compute_shared_memory_size != 0 &&
                       total > ctx.profile.max_compute_shared_memory_size)) {
        ctx.software_hmma_column_slots.clear();
        ctx.software_hmma_column_calls.clear();
        return;
    }
    ctx.software_hmma_column_words = words;
    ctx.software_hmma_column_warps = warps;
}

// LDS columns: the stage, uvec2 [warp][word][lane of an even column], past the program's shared
// memory (a Block of its own under explicit workgroup layout, as the staged helper's array).
void DefineHmmaColumnStage(EmitContext& ctx, const IR::Program& program) {
    const Id inner = ctx.TypeArray(ctx.U32[2], ctx.Const(ColumnWordPairs));
    const Id middle = ctx.TypeArray(inner, ctx.Const(ctx.software_hmma_column_words));
    const Id outer = ctx.TypeArray(middle, ctx.Const(ctx.software_hmma_column_warps));
    if (ctx.uses_explicit_workgroup_layout) {
        ctx.Decorate(inner, spv::Decoration::ArrayStride, 8U);
        ctx.Decorate(middle, spv::Decoration::ArrayStride, ColumnWordBytes);
        ctx.Decorate(outer, spv::Decoration::ArrayStride,
                     ColumnWordBytes * ctx.software_hmma_column_words);
        const Id block = ctx.TypeStruct(outer);
        ctx.MemberDecorate(block, 0U, spv::Decoration::Offset,
                           (program.shared_memory_size + 15U) / 16U * 16U);
        ctx.Decorate(block, spv::Decoration::Block);
        ctx.software_hmma_column_stage = ctx.AddGlobalVariable(
            ctx.TypePointer(spv::StorageClass::Workgroup, block), spv::StorageClass::Workgroup);
        ctx.Decorate(ctx.software_hmma_column_stage, spv::Decoration::Aliased);
        ctx.software_hmma_column_stage_block = true;
    } else {
        ctx.software_hmma_column_stage = ctx.AddGlobalVariable(
            ctx.TypePointer(spv::StorageClass::Workgroup, outer), spv::StorageClass::Workgroup);
    }
    ctx.Name(ctx.software_hmma_column_stage, "hmma_columns");
    if (ctx.profile.supported_spirv >= 0x00010400) {
        ctx.interfaces.push_back(ctx.software_hmma_column_stage);
    }
    const Id input_u32 = ctx.TypePointer(spv::StorageClass::Input, ctx.U32[1]);
    ctx.tensor_subgroup_id = ctx.AddGlobalVariable(input_u32, spv::StorageClass::Input);
    ctx.Decorate(ctx.tensor_subgroup_id, spv::Decoration::BuiltIn, spv::BuiltIn::SubgroupId);
    ctx.interfaces.push_back(ctx.tensor_subgroup_id);
}

// LDS columns: the pointer to a staged word's pair of this warp. `pair` is t * 4 + k pair of the
// even column 2t's lane.
Id ColumnPairPointer(EmitContext& ctx, Id slot, Id pair) {
    const Id u32ty = ctx.U32[1];
    // One region per 32 invocations, as the staged helper: the ceiling keeps narrower host
    // subgroups inside the array.
    const Id warp = ctx.OpUMin(u32ty, ctx.OpLoad(u32ty, ctx.tensor_subgroup_id),
                               ctx.Const(ctx.software_hmma_column_warps - 1));
    const Id pointer = ctx.TypePointer(spv::StorageClass::Workgroup, ctx.U32[2]);
    return ctx.software_hmma_column_stage_block
               ? ctx.OpAccessChain(pointer, ctx.software_hmma_column_stage, ctx.u32_zero_value,
                                   warp, slot, pair)
               : ctx.OpAccessChain(pointer, ctx.software_hmma_column_stage, warp, slot, pair);
}

// Pass split: whether the program may be dispatched as k copies of each workgroup, copy z doing
// the passes p % k == z of the loops its HMMAs are in (the outermost loop around each), and which
// blocks those loops are. A copy runs the whole program; in a pass that is not its own the HMMA
// helpers return their C and the loops' storage buffer stores are left out. That gives the
// unsplit program's results when, as checked here:
// - every HMMA is in a loop, and what depends on an HMMA's result (followed through every
//   instruction and phi) is, within the same pass of that loop, only arithmetic, other HMMAs and
//   the value of a storage buffer store: no branch, loop-carried phi, address, shared or local
//   memory store, load or use after the loop sees it. So a pass that is left out changes nothing
//   a later pass or the code after the loop reads, and every copy takes the same path;
// - the program writes memory only by 32-, 64- and 128-bit storage buffer stores to constant
//   bindings it never loads from (no atomics, image stores or raw global memory), so a pass
//   reads nothing another pass, or another copy, stored. (That two bindings are not the same
//   memory is the dispatch's to check: vka_draw.c.)
// Stores outside the loops are made by every copy, with the same values.
bool FindPassSplit(EmitContext& ctx, const IR::Program& program) {
    if (!ctx.profile.software_hmma_pass_split || program.stage != Stage::Compute ||
        ctx.runtime_info.mesh_as_compute) {
        return false;
    }
    // (why a program is not taken, once a translation: "check N" names the line below)
    static constexpr std::array<std::string_view, 13> reasons{
        "a Repeat without its Loop",
        "a Loop without its Repeat",
        "a loop without a header",
        "an HMMA outside every loop",
        "an atomic, an image store, raw global memory or a geometry output",
        "a storage buffer store of 8 or 16 bits",
        "a storage buffer binding that is not a constant",
        "no HMMA in a loop",
        "a storage buffer both loaded and stored",
        "an HMMA result used after its loop",
        "an HMMA result kept for a later pass (loop header phi)",
        "an HMMA result in an address, a load, a shared or local store or another effect",
        "a branch on an HMMA result",
    };
    const auto no = [&](size_t why) {
        LOG_INFO(Shader_SPIRV, "HMMA pass split: program not taken: {}", reasons[why]);
        return false;
    };
    using Node = IR::AbstractSyntaxNode::Type;
    // The outermost loop of each block inside one, and those loops' headers
    std::unordered_map<const IR::Block*, u32> block_loop;
    std::vector<const IR::Block*> headers;
    u32 depth{}, outer{};
    for (const auto& node : program.syntax_list) {
        if (node.type == Node::Loop) {
            if (depth++ == 0) {
                outer = static_cast<u32>(headers.size());
                headers.push_back(nullptr);
            }
        } else if (node.type == Node::Repeat) {
            if (depth == 0) return no(0);
            if (--depth == 0) headers[outer] = node.data.repeat.loop_header;
        } else if (node.type == Node::Block && depth != 0) {
            block_loop.emplace(node.data.block, outer);
        }
    }
    if (depth != 0) return no(1);
    for (u32 loop = 0; loop < headers.size(); ++loop) {
        if (!headers[loop]) return no(2);
        block_loop.emplace(headers[loop], loop); // (the header comes before its Loop node)
    }
    const auto arg_inst = [](const IR::Inst& inst, size_t index) -> const IR::Inst* {
        const IR::Value value = inst.Arg(index).Resolve();
        return value.IsImmediate() ? nullptr : value.Inst();
    };
    std::unordered_set<u32> split_loops, loaded, stored;
    std::unordered_set<const IR::Inst*> tainted;
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            const IR::Opcode op = inst.GetOpcode();
            const std::string_view name = IR::NameOf(op);
            if (op == IR::Opcode::TensorMulAdd) {
                const auto it = block_loop.find(block);
                if (it == block_loop.end()) return no(3);
                split_loops.insert(it->second);
                tainted.insert(&inst);
                continue;
            }
            if (name.find("Atomic") != name.npos || name.find("ImageWrite") != name.npos ||
                name.find("Global") != name.npos || name.starts_with("IsbeWrite") ||
                name.starts_with("EmitVertex") || name.starts_with("EndPrimitive")) {
                return no(4);
            }
            if (name.starts_with("WriteStorage") || name.starts_with("LoadStorage")) {
                const bool store = name.starts_with("Write");
                if (store && op != IR::Opcode::WriteStorage32 && op != IR::Opcode::WriteStorage64 &&
                    op != IR::Opcode::WriteStorage128) {
                    return no(5);
                }
                const IR::Value binding = inst.Arg(0).Resolve();
                if (!binding.IsImmediate()) return no(6);
                (store ? stored : loaded).insert(binding.U32());
            }
        }
    }
    if (split_loops.empty()) return no(7);
    for (const u32 binding : stored) {
        if (loaded.contains(binding)) return no(8);
    }
    // What depends on an HMMA's result
    for (bool more = true; more;) {
        more = false;
        for (const auto* block : program.blocks) {
            for (const auto& inst : block->Instructions()) {
                if (tainted.contains(&inst)) continue;
                for (size_t i = 0; i < inst.NumArgs(); ++i) {
                    const IR::Inst* const arg = arg_inst(inst, i);
                    if (arg && tainted.contains(arg)) {
                        tainted.insert(&inst);
                        more = true;
                        break;
                    }
                }
            }
        }
    }
    const auto is_header = [&](const IR::Block* block) {
        return std::ranges::find(headers, block) != headers.end();
    };
    for (const auto* block : program.blocks) {
        const auto loop_it = block_loop.find(block);
        const bool in_split = loop_it != block_loop.end() && split_loops.contains(loop_it->second);
        for (const auto& inst : block->Instructions()) {
            const IR::Opcode op = inst.GetOpcode();
            const bool is_store = op == IR::Opcode::WriteStorage32 ||
                                  op == IR::Opcode::WriteStorage64 ||
                                  op == IR::Opcode::WriteStorage128;
            for (size_t i = 0; i < inst.NumArgs(); ++i) {
                const IR::Inst* const arg = arg_inst(inst, i);
                if (!arg || !tainted.contains(arg)) continue;
                if (!in_split) return no(9);                           // used after the loop
                if (op == IR::Opcode::Phi && is_header(block)) return no(10); // kept for a later pass
                if (op == IR::Opcode::TensorMulAdd || op == IR::Opcode::Phi) continue;
                if (is_store && i == 2) continue;                      // a stored value
                const std::string_view name = IR::NameOf(op);
                // (the flags of an operation are values like its result; a Reference only keeps
                // its value)
                if (name.ends_with("FromOp") || op == IR::Opcode::Reference) continue;
                if (is_store || inst.MayHaveSideEffects() || name.starts_with("Load") ||
                    name.starts_with("Get") || name.starts_with("Read") ||
                    name.find("Image") != name.npos || name.starts_with("Bindless") ||
                    name.starts_with("Bound") || name.find("Shared") != name.npos) {
                    return no(11);
                }
            }
        }
    }
    const auto cond_tainted = [&](const IR::U1& cond) {
        const IR::Value value = cond.Resolve();
        return !value.IsImmediate() && tainted.contains(value.Inst());
    };
    for (const auto& node : program.syntax_list) {
        if ((node.type == Node::If && cond_tainted(node.data.if_node.cond)) ||
            (node.type == Node::Repeat && cond_tainted(node.data.repeat.cond)) ||
            (node.type == Node::Break && cond_tainted(node.data.break_node.cond))) {
            return no(12);
        }
    }
    for (const auto& [block, loop] : block_loop) {
        if (split_loops.contains(loop)) ctx.pass_split_blocks.insert(block);
    }
    for (const u32 loop : split_loops) {
        ctx.pass_split_headers.insert(headers[loop]);
    }
    // The guarded stores: every element size of every binding the program stores to
    const Id u32ty = ctx.U32[1];
    const auto private_word = [&](const char* name) {
        const Id variable = ctx.AddGlobalVariable(
            ctx.TypePointer(spv::StorageClass::Private, u32ty), spv::StorageClass::Private,
            ctx.u32_zero_value);
        ctx.Name(variable, name);
        if (ctx.profile.supported_spirv >= 0x00010400) ctx.interfaces.push_back(variable);
        return variable;
    };
    // (nvn_recompile.c finds a pass-split program by this name: rc_spirv_pass_split)
    ctx.pass_split_skip = private_word("hmma_pass_skip");
    ctx.pass_split_pass = private_word("hmma_pass");
    const Id input_u32x3 = ctx.TypePointer(spv::StorageClass::Input, ctx.U32[3]);
    ctx.pass_split_num_workgroups = ctx.AddGlobalVariable(input_u32x3, spv::StorageClass::Input);
    ctx.Decorate(ctx.pass_split_num_workgroups, spv::Decoration::BuiltIn,
                 spv::BuiltIn::NumWorkgroups);
    ctx.interfaces.push_back(ctx.pass_split_num_workgroups);
    if (!Sirit::ValidId(ctx.workgroup_id)) {
        ctx.workgroup_id = ctx.AddGlobalVariable(input_u32x3, spv::StorageClass::Input);
        ctx.Decorate(ctx.workgroup_id, spv::Decoration::BuiltIn, spv::BuiltIn::WorkgroupId);
        ctx.interfaces.push_back(ctx.workgroup_id);
    }
    struct View {
        u32 size;
        Id value_type;
        Id StorageDefinitions::*member;
        Id element;
    };
    const std::array<View, 3> views{{
        {4, ctx.U32[1], &StorageDefinitions::U32, ctx.storage_types.U32.element},
        {8, ctx.U32[2], &StorageDefinitions::U32x2, ctx.storage_types.U32x2.element},
        {16, ctx.U32[4], &StorageDefinitions::U32x4, ctx.storage_types.U32x4.element},
    }};
    for (const u32 binding : stored) {
        if (binding >= ctx.ssbos.size()) continue;
        for (const View& view : views) {
            const Id ssbo = ctx.ssbos[binding].*view.member;
            if (!Sirit::ValidId(ssbo) || !Sirit::ValidId(view.element)) continue;
            const Id type = ctx.TypeFunction(ctx.void_id, u32ty, view.value_type);
            const Id fn = ctx.OpFunction(ctx.void_id, spv::FunctionControlMask::MaskNone, type);
            const Id index = ctx.OpFunctionParameter(u32ty);
            const Id value = ctx.OpFunctionParameter(view.value_type);
            ctx.AddLabel();
            const Id store_label = ctx.OpLabel(), end_label = ctx.OpLabel();
            const Id skip = ctx.OpINotEqual(ctx.U1, ctx.OpLoad(u32ty, ctx.pass_split_skip),
                                            ctx.u32_zero_value);
            ctx.OpSelectionMerge(end_label, spv::SelectionControlMask::MaskNone);
            ctx.OpBranchConditional(skip, end_label, store_label);
            ctx.AddLabel(store_label);
            ctx.OpStore(ctx.OpAccessChain(view.element, ssbo, ctx.u32_zero_value, index), value);
            ctx.OpBranch(end_label);
            ctx.AddLabel(end_label);
            ctx.OpReturn();
            ctx.OpFunctionEnd();
            ctx.pass_split_store_functions.insert_or_assign({binding, view.size}, fn);
        }
    }
    ctx.pass_split = true;
    LOG_INFO(Shader_SPIRV, "HMMA pass split: program taken: {} loops, {} blocks, {} stored bindings",
             split_loops.size(), ctx.pass_split_blocks.size(), stored.size());
    return true;
}

// Pass split: the dispatch's factor k (NumWorkgroups.z: the guest's z count is 1 where the
// replay splits, and a dispatch it does not split has z count 1 a call) and this copy's number.
struct PassSplitIds {
    Id factor;
    Id copy;
    Id workgroup;
};
PassSplitIds PassSplitFactor(EmitContext& ctx) {
    const Id u32ty = ctx.U32[1];
    const Id count = ctx.OpCompositeExtract(
        u32ty, ctx.OpLoad(ctx.U32[3], ctx.pass_split_num_workgroups), 2U);
    const Id factor = ctx.OpUMax(u32ty, count, ctx.Const(1U));
    const Id workgroup = ctx.OpLoad(ctx.U32[3], ctx.workgroup_id);
    const Id z = ctx.OpCompositeExtract(u32ty, workgroup, 2U);
    return {factor, ctx.OpUMod(u32ty, z, factor), workgroup};
}
void StorePassSplitSkip(EmitContext& ctx, Id pass) {
    const Id u32ty = ctx.U32[1];
    const PassSplitIds ids = PassSplitFactor(ctx);
    const Id other = ctx.OpINotEqual(ctx.U1, ctx.OpUMod(u32ty, pass, ids.factor), ids.copy);
    ctx.OpStore(ctx.pass_split_skip,
                ctx.OpSelect(u32ty, other, ctx.Const(1U), ctx.u32_zero_value));
}

// Grouped calls: the K=16 calls of a block with the same A words, four at a time in block order,
// when every B and C word of the four is defined before the first of them (in another block, or
// earlier in this one): the first call can then be given all of them. An adventure game's networks
// multiply each A by four B (the four chunks of eight output channels), with the C of each from
// the group before.
bool FindCallGroups(EmitContext& ctx, const IR::Program& program) {
    struct Call {
        const IR::Inst* inst;
        u32 position;
    };
    struct Seen {
        std::array<IR::Value, 4> words;
        std::vector<Call> calls;
    };
    std::vector<Seen> seen;
    std::unordered_map<const IR::Inst*, u32> positions;
    // The smallest group taken: four, or two (groups of two and three too) where the profile
    // asks. What becomes of the program's calls is logged, once a translation.
    const u32 smallest = ctx.profile.software_hmma_grouped_pairs ? 2U : 4U;
    std::array<u32, 5> groups_of{};
    u32 calls{}, other_depth{}, odd_matrix{}, too_few{}, not_at_hand{};
    for (const auto* block : program.blocks) {
        seen.clear();
        positions.clear();
        u32 position{};
        for (const auto& inst : block->Instructions()) {
            positions.emplace(&inst, position++);
            if (inst.GetOpcode() != IR::Opcode::TensorMulAdd || inst.Flags<u32>() == 0) {
                continue;
            }
            ++calls;
            if (inst.Flags<u32>() != 16 || ctx.software_hmma_column_calls.contains(&inst)) {
                ++other_depth;
                continue;
            }
            const IR::Value matrix = inst.Arg(0).Resolve();
            if (matrix.IsImmediate() ||
                matrix.Inst()->GetOpcode() != IR::Opcode::CompositeConstructU32x4) {
                ++odd_matrix;
                continue;
            }
            std::array<IR::Value, 4> words;
            for (u32 i = 0; i < 4; ++i) {
                words[i] = matrix.Inst()->Arg(i).Resolve();
            }
            auto it = std::ranges::find_if(seen, [&](const Seen& s) { return s.words == words; });
            if (it == seen.end()) {
                seen.push_back(Seen{.words = words, .calls = {}});
                it = seen.end() - 1;
            }
            it->calls.push_back(Call{&inst, position - 1});
        }
        // A word is at hand at the first call: an immediate, or defined in another block (which
        // then dominates this one, as this block uses it), or earlier in this block.
        const auto at_hand = [&](const IR::Value& operand, u32 first) {
            const IR::Value pair = operand.Resolve();
            if (pair.IsImmediate() ||
                pair.Inst()->GetOpcode() != IR::Opcode::CompositeConstructU32x2) {
                return false;
            }
            for (u32 i = 0; i < 2; ++i) {
                const IR::Value word = pair.Inst()->Arg(i).Resolve();
                if (word.IsImmediate()) continue;
                const auto it = positions.find(word.Inst());
                if (it != positions.end() && it->second >= first) return false;
            }
            return true;
        };
        for (const Seen& s : seen) {
            for (size_t base = 0; base < s.calls.size();) {
                const u32 most = static_cast<u32>((std::min<size_t>)(4, s.calls.size() - base));
                if (most < smallest) {
                    too_few += most;
                    break;
                }
                // The calls from this one on whose operands are at hand at it, up to four. Where
                // the profile takes shorter groups (retry), a call whose operands come later
                // ends the group before it and may start the next (an adventure game's d15370a3:
                // eight calls an A, two at a time, the C of each two loaded after the two
                // before); else four or none, as the first grouped calls were.
                const u32 first = s.calls[base].position;
                u32 count{};
                while (count < most) {
                    const IR::Inst& call = *s.calls[base + count].inst;
                    if (!at_hand(call.Arg(1), first) || !at_hand(call.Arg(2), first)) break;
                    ++count;
                }
                const bool retry = ctx.profile.software_hmma_grouped_prefixes;
                const bool ok = retry ? count >= smallest : count == most;
                if (!ok) {
                    // (retry: this call stays single and the next one is tried as a first)
                    const u32 single = retry ? 1U : most;
                    not_at_hand += single;
                    base += single;
                    continue;
                }
                if (!retry) count = most;
                if (ok) {
                    const u32 group = static_cast<u32>(ctx.software_hmma_groups.size());
                    std::array<const IR::Inst*, 4> members{};
                    for (u32 n = 0; n < count; ++n) {
                        members[n] = s.calls[base + n].inst;
                        ctx.software_hmma_call_groups.insert_or_assign(
                            members[n], std::pair<u32, u32>{group, n});
                    }
                    ctx.software_hmma_groups.push_back(members);
                    ctx.software_hmma_group_sizes.push_back(count);
                    ++groups_of[count];
                }
                base += count;
            }
        }
    }
    LOG_INFO(Shader_SPIRV,
             "HMMA groups: program local {}x{}x{} shared {}: {} calls: {} in {} groups of four, {} in {} of three, {} in {} of two; "
             "single: {} with fewer than {} calls of their A in the block, {} with a B or C word "
             "defined after the group's first call, {} whose A is not four words, {} not K=16",
             program.workgroup_size[0], program.workgroup_size[1], program.workgroup_size[2],
             program.shared_memory_size, calls, groups_of[4] * 4, groups_of[4], groups_of[3] * 3, groups_of[3],
             groups_of[2] * 2, groups_of[2], too_few, smallest, not_at_hand, odd_matrix,
             other_depth);
    return !ctx.software_hmma_groups.empty();
}

// Grouped calls: HMMA.16816.F16 of one A with four B and C, packed fp16 in the shuffle form. Each
// D is what the single helper computes for it: the same multiply-adds on the same operands in
// the same order of k. Once a K=8 group for the four: the selects of A's words, the gathers of
// A's rows, the loop; once a B: its pairs (or words), eight shuffles and sixteen multiply-adds.
void DefineSoftwareMatrixGroupFunction(EmitContext& ctx, u32 count) {
    ctx.AddCapability(spv::Capability::GroupNonUniform);
    ctx.AddCapability(spv::Capability::GroupNonUniformShuffle);
    ctx.AddCapability(spv::Capability::Float16);
    const bool packed_columns = ctx.profile.software_hmma_packed_columns;
    if (packed_columns && ctx.profile.support_shuffle_relative) {
        ctx.AddCapability(spv::Capability::GroupNonUniformShuffleRelative);
    }
    const Id u32ty = ctx.U32[1];
    const Id f16x2 = ctx.TypeVector(ctx.TypeFloat(16), 2);
    const auto imm = [&](u32 v) { return ctx.Const(v); };
    const auto add = [&](Id a, Id b) { return ctx.OpIAdd(u32ty, a, b); };
    const Id private_pair = ctx.TypePointer(spv::StorageClass::Private, ctx.U32[2]);
    for (Id& out : ctx.software_hmma_group_out) {
        if (Sirit::ValidId(out)) continue; // (the helper of another size made them)
        out = ctx.AddGlobalVariable(private_pair, spv::StorageClass::Private);
        if (ctx.profile.supported_spirv >= 0x00010400) ctx.interfaces.push_back(out);
    }
    // A, then the B of each call, then the C of each
    const Id pair = ctx.U32[2];
    const Id quad = ctx.U32[4];
    const Id type =
        count == 2   ? ctx.TypeFunction(ctx.void_id, quad, pair, pair, pair, pair)
        : count == 3 ? ctx.TypeFunction(ctx.void_id, quad, pair, pair, pair, pair, pair, pair)
                     : ctx.TypeFunction(ctx.void_id, quad, pair, pair, pair, pair, pair, pair,
                                        pair, pair);
    const Id fn = ctx.OpFunction(ctx.void_id, spv::FunctionControlMask::DontInline, type);
    ctx.software_matrix_group_functions[count] = fn;
    const Id matrix_a = ctx.OpFunctionParameter(ctx.U32[4]);
    std::array<Id, 4> matrix_b{}, matrix_c{};
    for (u32 n = 0; n < count; ++n) matrix_b[n] = ctx.OpFunctionParameter(pair);
    for (u32 n = 0; n < count; ++n) matrix_c[n] = ctx.OpFunctionParameter(pair);
    ctx.AddLabel();
    if (ctx.pass_split) {
        // Pass split: the pass is another copy's: every D = its C (FindPassSplit)
        const Id skip_label = ctx.OpLabel(), run_label = ctx.OpLabel();
        const Id skip = ctx.OpINotEqual(ctx.U1, ctx.OpLoad(u32ty, ctx.pass_split_skip),
                                        ctx.u32_zero_value);
        ctx.OpSelectionMerge(run_label, spv::SelectionControlMask::MaskNone);
        ctx.OpBranchConditional(skip, skip_label, run_label);
        ctx.AddLabel(skip_label);
        for (u32 n = 0; n < count; ++n) ctx.OpStore(ctx.software_hmma_group_out[n], matrix_c[n]);
        ctx.OpReturn();
        ctx.AddLabel(run_label);
    }
    const Id counter = ctx.AddLocalVariable(ctx.TypePointer(spv::StorageClass::Function, u32ty),
                                            spv::StorageClass::Function);
    // A lane's outputs of a call: (row g, columns 2t and 2t + 1) and (row g + 8, the same)
    std::array<std::array<Id, 2>, 4> sums{};
    for (u32 n = 0; n < count; ++n)
        for (Id& sum : sums[n])
            sum = ctx.AddLocalVariable(ctx.TypePointer(spv::StorageClass::Function, f16x2),
                                       spv::StorageClass::Function);
    for (u32 n = 0; n < count; ++n)
        for (u32 row = 0; row < 2; ++row)
            ctx.OpStore(sums[n][row], ctx.OpBitcast(f16x2, ctx.OpCompositeExtract(
                                                               u32ty, matrix_c[n], row)));
    ctx.OpStore(counter, imm(0));
    const Id lane = ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id);
    const Id a_base = ctx.OpBitwiseAnd(u32ty, lane, imm(~3U));
    const Id b_base = add(ctx.OpBitwiseAnd(u32ty, lane, imm(~31U)),
                          ctx.OpShiftLeftLogical(u32ty, ctx.OpBitwiseAnd(u32ty, lane, imm(3)),
                                                 imm(3)));
    const auto shuffle = [&](Id value, Id index) {
        return ctx.OpGroupNonUniformShuffle(u32ty, imm(3), value, index);
    };
    const auto lane_xor_4 = [&](Id value) {
        return ctx.profile.support_shuffle_relative
                   ? ctx.OpGroupNonUniformShuffleXor(u32ty, imm(3), value, imm(4))
                   : shuffle(value, ctx.OpBitwiseXor(u32ty, lane, imm(4)));
    };
    const Id header = ctx.OpLabel(), body = ctx.OpLabel(), next = ctx.OpLabel(),
             end = ctx.OpLabel();
    ctx.OpBranch(header);
    ctx.AddLabel(header);
    const Id group = ctx.OpLoad(u32ty, counter);
    const Id more = ctx.OpULessThan(ctx.U1, group, imm(2));
    ctx.OpLoopMerge(end, next, spv::LoopControlMask::DontUnroll);
    ctx.OpBranchConditional(more, body, end);
    ctx.AddLabel(body);
    const Id upper = ctx.OpIEqual(ctx.U1, group, imm(1));
    const auto pick = [&](Id vector, u32 low, u32 high) {
        return ctx.OpSelect(u32ty, upper, ctx.OpCompositeExtract(u32ty, vector, high),
                            ctx.OpCompositeExtract(u32ty, vector, low));
    };
    // A's rows g and g + 8 for the group's four k pairs, from the lane's quad
    std::array<std::array<Id, 2>, 4> a_words;
    for (u32 row = 0; row < 2; ++row) {
        const Id asrc = pick(matrix_a, row, row + 2);
        for (u32 component = 0; component < 4; ++component)
            a_words[component][row] = ctx.OpBitcast(
                f16x2, ctx.software_hmma_quad_rows
                           ? GatherRowWord(ctx, true, asrc, component)
                           : shuffle(asrc, add(a_base, imm(component))));
    }
    for (u32 n = 0; n < count; ++n) {
        // (columns 2t and 2t + 1) at k and at k + 1 of each k pair: all the B's shuffles first
        const Id bsrc = pick(matrix_b[n], 0, 1);
        std::array<Id, 4> bk, bk1;
        if (packed_columns) {
            const Id neighbour = lane_xor_4(bsrc);
            const Id own = ctx.OpBitcast(
                f16x2, ctx.profile.software_hmma_pinned_columns ? lane_xor_4(neighbour) : bsrc);
            const Id other = ctx.OpBitcast(f16x2, neighbour);
            const Id at_k = ctx.OpBitcast(u32ty, ctx.OpVectorShuffle(f16x2, own, other, 0, 2));
            const Id at_k1 = ctx.OpBitcast(u32ty, ctx.OpVectorShuffle(f16x2, own, other, 1, 3));
            for (u32 component = 0; component < 4; ++component) {
                const Id from = add(b_base, imm(component));
                bk[component] = ctx.OpBitcast(f16x2, shuffle(at_k, from));
                bk1[component] = ctx.OpBitcast(f16x2, shuffle(at_k1, from));
            }
        } else {
            for (u32 component = 0; component < 4; ++component) {
                const Id bw0 = ctx.OpBitcast(f16x2, shuffle(bsrc, add(b_base, imm(component))));
                const Id bw1 =
                    ctx.OpBitcast(f16x2, shuffle(bsrc, add(b_base, imm(component + 4))));
                bk[component] = ctx.OpVectorShuffle(f16x2, bw0, bw1, 0, 2);
                bk1[component] = ctx.OpVectorShuffle(f16x2, bw0, bw1, 1, 3);
            }
        }
        for (u32 component = 0; component < 4; ++component) {
            for (u32 row = 0; row < 2; ++row) {
                const Id aw = a_words[component][row];
                Id v = ctx.OpLoad(f16x2, sums[n][row]);
                v = ctx.OpFma(f16x2, ctx.OpVectorShuffle(f16x2, aw, aw, 0, 0), bk[component], v);
                v = ctx.OpFma(f16x2, ctx.OpVectorShuffle(f16x2, aw, aw, 1, 1), bk1[component], v);
                ctx.OpStore(sums[n][row], v);
            }
        }
    }
    ctx.OpBranch(next);
    ctx.AddLabel(next);
    ctx.OpStore(counter, add(group, imm(1)));
    ctx.OpBranch(header);
    ctx.AddLabel(end);
    for (u32 n = 0; n < count; ++n) {
        ctx.OpStore(ctx.software_hmma_group_out[n],
                    ctx.OpCompositeConstruct(
                        pair, ctx.OpBitcast(u32ty, ctx.OpLoad(f16x2, sums[n][0])),
                        ctx.OpBitcast(u32ty, ctx.OpLoad(f16x2, sums[n][1]))));
    }
    ctx.OpReturn();
    ctx.OpFunctionEnd();
}

// Grouped calls: a call's D. The first of its four to be emitted calls the helper with the B and
// C of all four, made from their words (the calls' own composites come later in the block).
Id EmitGroupedTensorMulAdd(EmitContext& ctx, const IR::Inst* inst, Id a) {
    if (const auto it = ctx.software_hmma_group_results.find(inst);
        it != ctx.software_hmma_group_results.end()) {
        return it->second;
    }
    const u32 group = ctx.software_hmma_call_groups.at(inst).first;
    const auto& members = ctx.software_hmma_groups[group];
    const u32 count = ctx.software_hmma_group_sizes[group];
    const auto operand = [&](const IR::Inst* call, size_t index) {
        const IR::Inst* const words = call->Arg(index).Resolve().Inst();
        return ctx.OpCompositeConstruct(ctx.U32[2], ctx.Def(words->Arg(0)),
                                        ctx.Def(words->Arg(1)));
    };
    std::array<Id, 4> b{}, c{};
    for (u32 n = 0; n < count; ++n) {
        b[n] = operand(members[n], 1);
        c[n] = operand(members[n], 2);
    }
    const Id fn = ctx.software_matrix_group_functions[count];
    if (count == 2) {
        ctx.OpFunctionCall(ctx.void_id, fn, a, b[0], b[1], c[0], c[1]);
    } else if (count == 3) {
        ctx.OpFunctionCall(ctx.void_id, fn, a, b[0], b[1], b[2], c[0], c[1], c[2]);
    } else {
        ctx.OpFunctionCall(ctx.void_id, fn, a, b[0], b[1], b[2], b[3], c[0], c[1], c[2], c[3]);
    }
    for (u32 n = 0; n < count; ++n) {
        ctx.software_hmma_group_results.insert_or_assign(
            members[n], ctx.OpLoad(ctx.U32[2], ctx.software_hmma_group_out[n]));
    }
    return ctx.software_hmma_group_results.at(inst);
}
} // Anonymous namespace

void EmitPassSplitEntry(EmitContext& ctx) {
    StorePassSplitSkip(ctx, ctx.u32_zero_value);
}

void EmitPassSplitNextPass(EmitContext& ctx) {
    const Id u32ty = ctx.U32[1];
    const Id pass = ctx.OpIAdd(u32ty, ctx.OpLoad(u32ty, ctx.pass_split_pass), ctx.Const(1U));
    ctx.OpStore(ctx.pass_split_pass, pass);
    StorePassSplitSkip(ctx, pass);
}

Id EmitPassSplitWorkgroupId(EmitContext& ctx) {
    // The guest's workgroup: the copies of one share x and y, and its z (0 where the replay
    // splits; a dispatch it does not split comes one z a call, with its base).
    const Id u32ty = ctx.U32[1];
    const PassSplitIds ids = PassSplitFactor(ctx);
    return ctx.OpCompositeConstruct(
        ctx.U32[3], ctx.OpCompositeExtract(u32ty, ids.workgroup, 0U),
        ctx.OpCompositeExtract(u32ty, ids.workgroup, 1U),
        ctx.OpUDiv(u32ty, ctx.OpCompositeExtract(u32ty, ids.workgroup, 2U), ids.factor));
}

void StageHmmaColumnWord(EmitContext& ctx, IR::Inst* inst) {
    const auto it = ctx.software_hmma_column_slots.find(inst);
    if (it == ctx.software_hmma_column_slots.end()) {
        return;
    }
    // What a reader of the packed columns shuffles from the even column's lane, written by that
    // lane and, the same value to the same place, by the odd column's (lane ^ 4): (k, k) and
    // (k + 1, k + 1) of columns (even, odd).
    const Id u32ty = ctx.U32[1];
    const auto imm = [&](u32 value) { return ctx.Const(value); };
    const Id scope = imm(static_cast<u32>(spv::Scope::Subgroup));
    const Id word = inst->Definition<Id>();
    if (!Sirit::ValidId(word)) {
        throw LogicError("A staged HMMA column word has no definition where it is defined");
    }
    const Id lane = ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id);
    const Id neighbour =
        ctx.profile.support_shuffle_relative
            ? ctx.OpGroupNonUniformShuffleXor(u32ty, scope, word, imm(4))
            : ctx.OpGroupNonUniformShuffle(u32ty, scope, word,
                                           ctx.OpBitwiseXor(u32ty, lane, imm(4)));
    const Id is_odd = ctx.OpINotEqual(ctx.U1, ctx.OpBitwiseAnd(u32ty, lane, imm(4)), imm(0));
    const Id even = ctx.OpSelect(u32ty, is_odd, neighbour, word);
    const Id odd = ctx.OpSelect(u32ty, is_odd, word, neighbour);
    const Id at_k = ctx.OpBitwiseOr(u32ty, ctx.OpBitwiseAnd(u32ty, even, imm(0xffffU)),
                                    ctx.OpShiftLeftLogical(u32ty, odd, imm(16)));
    const Id at_k1 = ctx.OpBitwiseOr(u32ty, ctx.OpShiftRightLogical(u32ty, even, imm(16)),
                                     ctx.OpBitwiseAnd(u32ty, odd, imm(0xffff0000U)));
    // Lane (column g, k pair c) of column pair t = g / 2: pair t * 4 + c.
    const Id pair = ctx.OpBitwiseOr(
        u32ty,
        ctx.OpShiftLeftLogical(
            u32ty, ctx.OpBitwiseAnd(u32ty, ctx.OpShiftRightLogical(u32ty, lane, imm(3)), imm(3)),
            imm(2)),
        ctx.OpBitwiseAnd(u32ty, lane, imm(3)));
    ctx.StoreShared(ColumnPairPointer(ctx, imm(it->second), pair),
                    ctx.OpCompositeConstruct(ctx.U32[2], at_k, at_k1));
}

void DefineSoftwareMatrixFunctions(EmitContext& ctx, const IR::Program& program) {
    if (ctx.tensor_scratch_word) {
        ctx.cooperative_hmma =
            ctx.profile.support_cooperative_hmma_8x8x8
                ? DefineCooperativeHmmaTileTypes(ctx, ctx.U32[1], ctx.profile.supported_spirv)
                : DefineCooperativeHmmaTypes(ctx, ctx.U32[1], 16, ctx.profile.supported_spirv);
        ctx.tensor_scratch_warps = program.workgroup_size[0] * program.workgroup_size[1] *
                                   program.workgroup_size[2] / GUEST_WARP_LANES;
        ctx.AddCapability(spv::Capability::GroupNonUniform);
        const Id input_u32 = ctx.TypePointer(spv::StorageClass::Input, ctx.U32[1]);
        ctx.tensor_subgroup_id = ctx.AddGlobalVariable(input_u32, spv::StorageClass::Input);
        ctx.Decorate(ctx.tensor_subgroup_id, spv::Decoration::BuiltIn, spv::BuiltIn::SubgroupId);
        ctx.interfaces.push_back(ctx.tensor_subgroup_id);
        return;
    }
    if (UsesCooperativeHmma(ctx.profile, program)) {
        ctx.cooperative_hmma =
            DefineCooperativeHmmaTypes(ctx, ctx.U32[1], 8, ctx.profile.supported_spirv);
    }
    std::array<bool, 2> needed{};
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::TensorMulAdd || inst.Flags<u32>() == 0) continue;
            const u32 depth = inst.Flags<u32>();
            if (depth != 8 && depth != 16) throw LogicError("Invalid software HMMA depth");
            if (depth == 16 && ctx.cooperative_hmma) continue;
            needed[depth == 16] = true;
        }
    }
    const bool staged = (needed[0] || needed[1]) && UsesStagedSoftwareHmma(ctx, program);
    if (staged) {
        DefineSoftwareHmmaStage(ctx, program);
    }
    if (needed[0] || needed[1]) {
        FindPassSplit(ctx, program);
    }
    // LDS columns: the calls whose B words are read from shared memory get helpers of their own
    // (mode 1), which take the words' slots where the others take the words.
    std::array<std::array<bool, 2>, 2> needed_mode{needed, {}};
    if (!staged && (needed[0] || needed[1])) {
        FindStagedColumns(ctx, program);
    }
    if (!ctx.software_hmma_column_calls.empty()) {
        DefineHmmaColumnStage(ctx, program);
        needed_mode = {};
        for (const auto* block : program.blocks) {
            for (const auto& inst : block->Instructions()) {
                if (inst.GetOpcode() != IR::Opcode::TensorMulAdd || inst.Flags<u32>() == 0) continue;
                const u32 depth = inst.Flags<u32>();
                if (depth == 16 && ctx.cooperative_hmma) continue;
                needed_mode[ctx.software_hmma_column_calls.contains(&inst)][depth == 16] = true;
            }
        }
    }
    // The shuffle form's cheaper operand reads (profile.h); the staged form has its own.
    const bool any_helper = needed[0] || needed[1];
    const bool shared_rows = any_helper && !staged && ctx.profile.software_hmma_shared_rows;
    const bool quad_rows = any_helper && !staged && ctx.profile.software_hmma_quad_rows &&
                           ctx.profile.support_quad_shuffles;
    ctx.software_hmma_shared_rows = shared_rows;
    ctx.software_hmma_quad_rows = quad_rows;
    if (quad_rows) {
        ctx.AddCapability(spv::Capability::GroupNonUniformQuad);
    }
    if (shared_rows) {
        FindSharedRowLeaders(ctx, program);
    }
    // Grouped calls: four K=16 calls with the same A in one helper (profile.h)
    if (needed[1] && !staged && !shared_rows && ctx.software_hmma_column_calls.empty() &&
        ctx.profile.software_hmma_grouped_calls && !ctx.profile.software_hmma_k_loop &&
        ctx.profile.software_hmma_packed_f16 &&
        CanRoundHalfNatively(ctx.profile, program.info) && ctx.SupportsSubgroups() &&
        !ctx.profile.has_broken_spirv_subgroup_shuffle && FindCallGroups(ctx, program)) {
        for (u32 count = 2; count <= 4; ++count) {
            if (std::ranges::find(ctx.software_hmma_group_sizes, count) !=
                ctx.software_hmma_group_sizes.end()) {
                DefineSoftwareMatrixGroupFunction(ctx, count);
            }
        }
    }
    for (u32 function = 0; function < 4; ++function) {
        const u32 variant = function & 1;
        const bool lds_columns = function >= 2;
        if (!needed_mode[lds_columns][variant]) continue;
        ctx.AddCapability(spv::Capability::GroupNonUniform);
        if (!staged) {
            ctx.AddCapability(spv::Capability::GroupNonUniformShuffle);
            if (!ctx.SupportsSubgroups() || ctx.profile.has_broken_spirv_subgroup_shuffle)
                throw NotImplementedException("Software HMMA requires subgroup shuffle support");
        } else if (!ctx.SupportsSubgroups()) {
            throw NotImplementedException("Software HMMA requires subgroup support");
        }
        const Id u32ty = ctx.U32[1], f32ty = ctx.F32[1];
        ctx.native_half_rounding = CanRoundHalfNatively(ctx.profile, program.info);
        const Id f16ty = ctx.native_half_rounding ? ctx.TypeFloat(16) : Id{};
        if (ctx.native_half_rounding) {
            ctx.AddCapability(spv::Capability::Float16);
        }
        const auto imm = [&](u32 v) { return ctx.Const(v); };
        const auto add = [&](Id a, Id b) { return ctx.OpIAdd(u32ty, a, b); };
        const auto and_ = [&](Id a, u32 b) { return ctx.OpBitwiseAnd(u32ty, a, imm(b)); };
        const auto unpack = [&](Id v) { return ctx.OpUnpackHalf2x16(ctx.F32[2], v); };
        const auto round_half = [&](Id value) {
            if (ctx.native_half_rounding) {
                // Without NoContraction, RADV folds the conversion pair away and nothing rounds.
                const Id half = ctx.OpFConvert(f16ty, value);
                ctx.Decorate(half, spv::Decoration::NoContraction);
                const Id widened = ctx.OpFConvert(f32ty, half);
                ctx.Decorate(widened, spv::Decoration::NoContraction);
                return widened;
            }
            // Do not express the intermediate rounding as unpack(pack(value)): drivers may
            // eliminate that round trip. Round normal significands explicitly, ties to even;
            // half subnormals lie on the exactly representable 2^-24 grid.
            const Id bits = ctx.OpBitcast(u32ty, value);
            const Id magnitude = and_(bits, 0x7fffffffU);
            const Id tie = and_(ctx.OpShiftRightLogical(u32ty, magnitude, imm(13)), 1);
            const Id rounded = and_(add(add(magnitude, imm(0xfff)), tie), ~0x1fffU);
            const Id normal = ctx.OpSelect(u32ty,
                ctx.OpUGreaterThanEqual(ctx.U1, rounded, imm(0x47800000)), imm(0x7f800000), rounded);
            const Id scaled = ctx.OpFMul(f32ty, ctx.OpBitcast(f32ty, magnitude), ctx.Const(16777216.0f));
            const Id subnormal = ctx.OpBitcast(u32ty,
                ctx.OpFMul(f32ty, ctx.OpRoundEven(f32ty, scaled), ctx.Const(0x1p-24f)));
            const Id finite = ctx.OpSelect(u32ty,
                ctx.OpUGreaterThanEqual(ctx.U1, magnitude, imm(0x38800000)), normal, subnormal);
            const Id result = ctx.OpSelect(u32ty,
                ctx.OpUGreaterThanEqual(ctx.U1, magnitude, imm(0x7f800000)), magnitude, finite);
            return ctx.OpBitcast(f32ty, ctx.OpBitwiseOr(u32ty, result, and_(bits, 0x80000000)));
        };
        // Shared rows: A comes gathered, two row vectors a K=8 group (SharedRows).
        const Id type =
            !shared_rows ? ctx.TypeFunction(ctx.U32[2], ctx.U32[4], ctx.U32[2], ctx.U32[2])
            : variant == 0
                ? ctx.TypeFunction(ctx.U32[2], ctx.U32[4], ctx.U32[4], ctx.U32[2], ctx.U32[2])
                : ctx.TypeFunction(ctx.U32[2], ctx.U32[4], ctx.U32[4], ctx.U32[4], ctx.U32[4],
                                   ctx.U32[2], ctx.U32[2]);
        const Id fn = ctx.OpFunction(ctx.U32[2], spv::FunctionControlMask::DontInline, type);
        (lds_columns ? ctx.software_matrix_lds_functions : ctx.software_matrix_functions)[variant] =
            fn;
        std::array<Id, 4> row_params{};
        Id matrix_a{};
        if (shared_rows) {
            for (u32 i = 0; i < (variant == 0 ? 2U : 4U); ++i) {
                row_params[i] = ctx.OpFunctionParameter(ctx.U32[4]);
            }
        } else {
            matrix_a = ctx.OpFunctionParameter(ctx.U32[4]);
        }
        const Id matrix_b = ctx.OpFunctionParameter(ctx.U32[2]);
        const Id matrix_c = ctx.OpFunctionParameter(ctx.U32[2]);
        ctx.AddLabel();
        if (ctx.pass_split) {
            // Pass split: the pass is another copy's: D = C, which only stores that are left out
            // read (FindPassSplit).
            const Id skip_label = ctx.OpLabel(), run_label = ctx.OpLabel();
            const Id skip = ctx.OpINotEqual(ctx.U1, ctx.OpLoad(u32ty, ctx.pass_split_skip),
                                            ctx.u32_zero_value);
            ctx.OpSelectionMerge(run_label, spv::SelectionControlMask::MaskNone);
            ctx.OpBranchConditional(skip, skip_label, run_label);
            ctx.AddLabel(skip_label);
            ctx.OpReturnValue(matrix_c);
            ctx.AddLabel(run_label);
        }
        const Id counter = ctx.AddLocalVariable(ctx.TypePointer(spv::StorageClass::Function, u32ty),
                                           spv::StorageClass::Function);
        std::array<Id, 4> accumulators;
        for (auto& acc : accumulators)
            acc = ctx.AddLocalVariable(ctx.TypePointer(spv::StorageClass::Function, f32ty),
                                 spv::StorageClass::Function);
        // Split chains: k pairs 2 and 3 of a group go to a second sum, started by a product,
        // and added to the first before the group rounds (the products are exact in fp32).
        const bool split = ctx.profile.software_hmma_split_chains && !ctx.profile.software_hmma_packed_f16;
        std::array<Id, 4> partials{};
        if (split) {
            for (auto& partial : partials)
                partial = ctx.AddLocalVariable(
                    ctx.TypePointer(spv::StorageClass::Function, f32ty), spv::StorageClass::Function);
        }
        // Packed fp16: a lane's outputs are (row g, columns 2t and 2t + 1) and (row g + 8, the
        // same columns), as its C words hold them; each k multiplies a row's A half, splatted,
        // by the two columns' B halves and adds to the pair in one f16vec2 FMA (v_pk_fma_f16):
        // half the multiply-adds, no conversions, but a rounding at every product.
        const bool pk16 = ctx.profile.software_hmma_packed_f16 && ctx.native_half_rounding;
        const Id f16x2 = pk16 ? ctx.TypeVector(f16ty, 2) : Id{};
        // Packed columns: the lanes of columns 2t and 2t + 1 are 4 apart (lane ^ 4), so each
        // lane pairs its B word with that neighbour's, low halves (k) and high halves (k + 1),
        // and a reader shuffles the two pairs from the even column's lane: the same two shuffles
        // a k pair as before, without the two packs after them. The same values in the same
        // multiply-adds: results do not change.
        // (LDS columns: the pairs are read from shared memory, where StageHmmaColumnWord wrote
        // them when the word was defined; the helper's B parameter holds the words' slots.)
        if (lds_columns && !pk16) throw LogicError("LDS columns without packed fp16");
        const bool packed_columns =
            lds_columns || (pk16 && !staged && ctx.profile.software_hmma_packed_columns);
        if (packed_columns && ctx.profile.support_shuffle_relative) {
            ctx.AddCapability(spv::Capability::GroupNonUniformShuffleRelative);
        }
        std::array<Id, 2> pairs{};
        if (pk16) {
            for (auto& pair : pairs)
                pair = ctx.AddLocalVariable(ctx.TypePointer(spv::StorageClass::Function, f16x2),
                                            spv::StorageClass::Function);
        }
        std::array<Id, 8> inputs{};
        for (u32 i = 0; i < 4 && !shared_rows; ++i)
            inputs[i] = ctx.OpCompositeExtract(u32ty, matrix_a, i);
        for (u32 i = 0; i < 2; ++i) {
            inputs[4 + i] = ctx.OpCompositeExtract(u32ty, matrix_b, i);
            inputs[6 + i] = ctx.OpCompositeExtract(u32ty, matrix_c, i);
        }
        for (u32 row = 0; row < 2; ++row) {
            if (pk16) {
                ctx.OpStore(pairs[row], ctx.OpBitcast(f16x2, inputs[6 + row]));
                continue;
            }
            const Id c = unpack(inputs[6 + row]);
            for (u32 col = 0; col < 2; ++col)
                ctx.OpStore(accumulators[row * 2 + col], ctx.OpCompositeExtract(f32ty, c, col));
        }
        ctx.OpStore(counter, imm(0));
        const Id lane = ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id);
        const Id warp_base = and_(lane, ~31U);
        const Id row_base = and_(lane, 28);
        const Id col_base = ctx.OpShiftLeftLogical(u32ty, and_(lane, 3), imm(3));
        const Id a_base = add(warp_base, row_base);
        const Id b_base = add(warp_base, col_base);
        // LDS columns: the first pair of this lane's column pair in a staged word (t * 4).
        const Id column_pair_base = ctx.OpShiftLeftLogical(u32ty, and_(lane, 3), imm(2));
        // Staged: the first uvec4 of the rows this lane multiplies (g and g + 8) and of its
        // columns (2t and 2t + 1); the second holds the upper K=8 group.
        std::array<Id, 2> stage_rows{}, stage_columns{};
        const Id stage_u32 = staged ? ctx.TypePointer(spv::StorageClass::Workgroup, u32ty) : Id{};
        const Id stage_u32x4 =
            staged ? ctx.TypePointer(spv::StorageClass::Workgroup, ctx.U32[4]) : Id{};
        if (staged) {
            const Id g = ctx.OpShiftRightLogical(u32ty, row_base, imm(2));
            const Id t = and_(lane, 3);
            // The array holds one region per 32 invocations. A host running subgroups narrower
            // than 32 lanes would have more subgroups than regions, and SubgroupId would index past
            // the array; the ceiling turns that into wrong values in one pass instead of an
            // out-of-bounds workgroup access.
            const u32 warps = program.workgroup_size[0] * program.workgroup_size[1] *
                              program.workgroup_size[2] / GUEST_WARP_LANES;
            const Id warp = ctx.OpUMin(u32ty, ctx.OpLoad(u32ty, ctx.tensor_subgroup_id),
                                       imm(warps - 1));
            const Id base = ctx.OpIMul(u32ty, warp, imm(StagedVectorsPerWarp));
            stage_rows[0] = add(base, ctx.OpShiftLeftLogical(u32ty, g, imm(1)));
            stage_rows[1] = add(stage_rows[0], imm(16));
            stage_columns[0] = add(add(base, imm(StagedColumnsVector)),
                                   ctx.OpShiftLeftLogical(u32ty, t, imm(2)));
            stage_columns[1] = add(stage_columns[0], imm(2));
            // Lane (g, t) holds word t of A rows g and g + 8 for k 0-7 and 8-15, and of B column g.
            const Id own_column = add(stage_rows[0], imm(StagedColumnsVector));
            const std::array<std::pair<Id, Id>, 6> stores{{
                {stage_rows[0], inputs[0]},
                {stage_rows[1], inputs[1]},
                {add(stage_rows[0], imm(1)), inputs[2]},
                {add(stage_rows[1], imm(1)), inputs[3]},
                {own_column, inputs[4]},
                {add(own_column, imm(1)), inputs[5]},
            }};
            for (const auto& [vector, value] : stores) {
                ctx.StoreShared(ctx.software_hmma_stage_block
                                    ? ctx.OpAccessChain(stage_u32, ctx.software_hmma_stage,
                                                        ctx.u32_zero_value, vector, t)
                                    : ctx.OpAccessChain(stage_u32, ctx.software_hmma_stage, vector, t),
                                value);
            }
            SubgroupBarrier(ctx);
        }
        // Unrolling a K=8 group lets its shuffles overlap, which latency-bound small dispatches
        // need; unrolling all of K=16 raises register pressure and slows large dispatches, unless
        // the profile asks for it (software_hmma_unrolled).
        // Packed columns: a lane's B word paired with the next column's (lane ^ 4): (k, k) and
        // (k + 1, k + 1) of columns (g, g ^ 1), as two words. Readers take even columns' lanes.
        // Pinned: the lane's own word comes back through a second shuffle of the neighbour's
        // (the same word). Read directly, the word's split into halves is loop-invariant where
        // the word is and the helper is straight-line, and the driver lifts it out of the
        // program's loop (nir_opt_licm): one more register a B word for the whole loop
        // (an adventure game's e6be82d8 with shared rows: 398 registers wanted of 256, the rest spilled).
        // A shuffle is not lifted.
        const auto lane_xor_4 = [&](Id value) {
            return ctx.profile.support_shuffle_relative
                       ? ctx.OpGroupNonUniformShuffleXor(u32ty, imm(3), value, imm(4))
                       : ctx.OpGroupNonUniformShuffle(u32ty, imm(3), value,
                                                      ctx.OpBitwiseXor(u32ty, lane, imm(4)));
        };
        const auto make_column_pairs = [&](Id bsrc) {
            const Id neighbour = lane_xor_4(bsrc);
            const Id own = ctx.OpBitcast(
                f16x2, ctx.profile.software_hmma_pinned_columns ? lane_xor_4(neighbour) : bsrc);
            const Id other = ctx.OpBitcast(f16x2, neighbour);
            return std::array<Id, 2>{
                ctx.OpBitcast(u32ty, ctx.OpVectorShuffle(f16x2, own, other, 0, 2)),
                ctx.OpBitcast(u32ty, ctx.OpVectorShuffle(f16x2, own, other, 1, 3)),
            };
        };
        // static_group: the K=8 group where the groups are written straight-line (shared rows
        // read their parameters by it).
        const auto emit_group = [&](auto pick, Id group, u32 static_group) {
            std::array<Id, 2> rows{}, columns{};
            if (staged) {
                const auto load = [&](Id vector) {
                    const Id index = add(vector, group);
                    return ctx.LoadShared(
                        ctx.U32[4],
                        ctx.software_hmma_stage_block
                            ? ctx.OpAccessChain(stage_u32x4, ctx.software_hmma_stage,
                                                ctx.u32_zero_value, index)
                            : ctx.OpAccessChain(stage_u32x4, ctx.software_hmma_stage, index));
                };
                for (u32 i = 0; i < 2; ++i) {
                    rows[i] = load(stage_rows[i]);
                    columns[i] = load(stage_columns[i]);
                }
            }
            // Batched: the group's 16 shuffles first (B's eight, which RADV runs as ds_bpermute
            // through the LDS path, then A's eight quad broadcasts, plain moves that fill the
            // wait), the multiply-adds after. In the order of use, two B shuffles came right
            // before the products that read them and the wave waited for the LDS four times a
            // group; issued together, the eight are in flight at once and it waits once. The
            // same instructions on the same operands: results do not change.
            const bool batched = ctx.profile.software_hmma_batched_shuffles && !staged;
            // A's word of a row for a k pair, from the lane's quad.
            const auto gather_a = [&](Id asrc, u32 component) {
                if (quad_rows) return GatherRowWord(ctx, true, asrc, component);
                return ctx.OpGroupNonUniformShuffle(u32ty, imm(3), asrc,
                                                    add(a_base, imm(component)));
            };
            std::array<Id, 2> column_pairs{};
            std::array<Id, 4> staged_pairs{};
            if (lds_columns) {
                // The group's word's four uvec2 of this lane's column pair, one a k pair.
                const Id slot = pick(inputs[4], inputs[5]);
                for (u32 component = 0; component < 4; ++component)
                    staged_pairs[component] = ctx.LoadShared(
                        ctx.U32[2],
                        ColumnPairPointer(ctx, slot, add(column_pair_base, imm(component))));
            } else if (packed_columns) {
                column_pairs = make_column_pairs(pick(inputs[4], inputs[5]));
            }
            // (columns 2t and 2t + 1) at k (half 0) or k + 1 (half 1) of a k pair, as a word.
            const auto gather_pair = [&](u32 component, u32 half) {
                if (lds_columns)
                    return ctx.OpCompositeExtract(u32ty, staged_pairs[component], half);
                return ctx.OpGroupNonUniformShuffle(u32ty, imm(3), column_pairs[half],
                                                    add(b_base, imm(component)));
            };
            std::array<std::array<Id, 2>, 4> b_words{}, a_words{};
            if (batched) {
                if (packed_columns) {
                    for (u32 component = 0; component < 4; ++component)
                        for (u32 half = 0; half < 2; ++half)
                            b_words[component][half] = gather_pair(component, half);
                } else {
                    const Id bsrc = pick(inputs[4], inputs[5]);
                    for (u32 component = 0; component < 4; ++component)
                        for (u32 col = 0; col < 2; ++col)
                            b_words[component][col] = ctx.OpGroupNonUniformShuffle(
                                u32ty, imm(3), bsrc, add(b_base, imm(component + col * 4)));
                }
                for (u32 row = 0; row < 2 && !shared_rows; ++row) {
                    const Id asrc = pick(inputs[row], inputs[row + 2]);
                    for (u32 component = 0; component < 4; ++component)
                        a_words[component][row] = gather_a(asrc, component);
                }
            }
            // A lane's B word of a column and A word of a row for a k pair (component).
            const auto b_word = [&](Id bsrc, u32 component, u32 col) {
                if (staged) return ctx.OpCompositeExtract(u32ty, columns[col], component);
                if (batched) return b_words[component][col];
                return ctx.OpGroupNonUniformShuffle(u32ty, imm(3), bsrc,
                                                    add(b_base, imm(component + col * 4)));
            };
            const auto a_word = [&](u32 component, u32 row) {
                if (staged) return ctx.OpCompositeExtract(u32ty, rows[row], component);
                if (shared_rows)
                    return ctx.OpCompositeExtract(u32ty, row_params[static_group * 2 + row],
                                                  component);
                if (batched) return a_words[component][row];
                return gather_a(pick(inputs[row], inputs[row + 2]), component);
            };
            for (u32 component = 0; component < 4; ++component) {
                if (pk16) {
                    // (columns 2t and 2t + 1) at k and at k + 1
                    Id bk{}, bk1{};
                    if (packed_columns) {
                        bk = ctx.OpBitcast(f16x2, batched ? b_words[component][0]
                                                          : gather_pair(component, 0));
                        bk1 = ctx.OpBitcast(f16x2, batched ? b_words[component][1]
                                                           : gather_pair(component, 1));
                    } else {
                        const Id bsrc = staged || batched ? Id{} : pick(inputs[4], inputs[5]);
                        std::array<Id, 2> bw;
                        for (u32 col = 0; col < 2; ++col)
                            bw[col] = ctx.OpBitcast(f16x2, b_word(bsrc, component, col));
                        bk = ctx.OpVectorShuffle(f16x2, bw[0], bw[1], 0, 2);
                        bk1 = ctx.OpVectorShuffle(f16x2, bw[0], bw[1], 1, 3);
                    }
                    for (u32 row = 0; row < 2; ++row) {
                        const Id aw = ctx.OpBitcast(f16x2, a_word(component, row));
                        Id v = ctx.OpLoad(f16x2, pairs[row]);
                        v = ctx.OpFma(f16x2, ctx.OpVectorShuffle(f16x2, aw, aw, 0, 0), bk, v);
                        v = ctx.OpFma(f16x2, ctx.OpVectorShuffle(f16x2, aw, aw, 1, 1), bk1, v);
                        ctx.OpStore(pairs[row], v);
                    }
                    continue;
                }
                const Id b = staged || batched ? Id{} : pick(inputs[4], inputs[5]);
                std::array<Id, 2> bs;
                for (u32 col = 0; col < 2; ++col)
                    bs[col] = unpack(b_word(b, component, col));
                for (u32 row = 0; row < 2; ++row) {
                    const Id as = unpack(a_word(component, row));
                    for (u32 col = 0; col < 2; ++col) {
                        const bool second = split && component >= 2;
                        const Id target =
                            second ? partials[row * 2 + col] : accumulators[row * 2 + col];
                        bool first = second && component == 2;
                        Id value = first ? Id{} : ctx.OpLoad(f32ty, target);
                        for (u32 half = 0; half < 2; ++half) {
                            const Id a_half = ctx.OpCompositeExtract(f32ty, as, half);
                            const Id b_half = ctx.OpCompositeExtract(f32ty, bs[col], half);
                            value = first ? ctx.OpFMul(f32ty, a_half, b_half)
                                          : ctx.OpFma(f32ty, a_half, b_half, value);
                            ctx.Decorate(value, spv::Decoration::NoContraction);
                            first = false;
                        }
                        ctx.OpStore(target, value);
                    }
                }
            }
            if (split) {
                for (u32 i = 0; i < 4; ++i) {
                    const Id sum = ctx.OpFAdd(f32ty, ctx.OpLoad(f32ty, accumulators[i]),
                                              ctx.OpLoad(f32ty, partials[i]));
                    ctx.Decorate(sum, spv::Decoration::NoContraction);
                    ctx.OpStore(accumulators[i], sum);
                }
            }
            // HMMA.F16 rounds after each K=8 group, including the midpoint of K=16 (packed: at
            // every product already).
            if (!pk16) {
                for (const Id accumulator : accumulators)
                    ctx.OpStore(accumulator, round_half(ctx.OpLoad(f32ty, accumulator)));
            }
        };
        // A loop of `passes` passes around what `body` writes; body takes the pass number.
        const auto counted_loop = [&](u32 passes, auto body_writer) {
            const Id header = ctx.OpLabel(), body = ctx.OpLabel(), next = ctx.OpLabel(),
                     end = ctx.OpLabel();
            ctx.OpBranch(header);
            ctx.AddLabel(header);
            const Id pass = ctx.OpLoad(u32ty, counter);
            const Id more = ctx.OpULessThan(ctx.U1, pass, imm(passes));
            ctx.OpLoopMerge(end, next, spv::LoopControlMask::DontUnroll);
            ctx.OpBranchConditional(more, body, end);
            ctx.AddLabel(body);
            body_writer(pass);
            ctx.OpBranch(next);
            ctx.AddLabel(next);
            ctx.OpStore(counter, add(pass, imm(1)));
            ctx.OpBranch(header);
            ctx.AddLabel(end);
        };
        // K loop (measurement of what the size of the code costs: RADV inlines every call of
        // this helper, 576 in an adventure game's e6be82d8): one loop pass a k pair, 4 or 8 a call,
        // instead of one a K=8 group. The pass's body is a quarter of a group's (2 or 4 shuffles
        // for B, 2 for A, 4 multiply-adds, the selects of the pass's group), so a call's code is
        // about 40% smaller and it executes about twice the instructions. The same values in
        // the same order of k: results do not change.
        const bool k_loop =
            pk16 && !staged && !shared_rows && ctx.profile.software_hmma_k_loop;
        // Wrapped (measurement): a helper written straight-line (K=8, unrolled, shared rows)
        // goes into a loop of one pass, so that each inlined call is blocks of its own as the
        // two-pass loop's calls are, and not one block with every other call of its If arm.
        const bool wrapped = !staged && !k_loop && ctx.profile.software_hmma_wrapped;
        if (k_loop) {
            const u32 groups = variant == 0 ? 1U : 2U;
            std::array<std::array<Id, 2>, 2> group_pairs{};
            if (packed_columns && !lds_columns) {
                for (u32 group = 0; group < groups; ++group)
                    group_pairs[group] = make_column_pairs(inputs[4 + group]);
            }
            counted_loop(groups * 4, [&](Id pass) {
                const Id component = and_(pass, 3);
                const Id upper = ctx.OpUGreaterThanEqual(ctx.U1, pass, imm(4));
                const auto pick = [&](Id low, Id high) {
                    return groups == 1 ? low : ctx.OpSelect(u32ty, upper, high, low);
                };
                const auto shuffle = [&](Id value, Id index) {
                    return ctx.OpBitcast(
                        f16x2, ctx.OpGroupNonUniformShuffle(u32ty, imm(3), value, index));
                };
                // (columns 2t and 2t + 1) at k and at k + 1
                const Id b_lane = add(b_base, component);
                Id bk{}, bk1{};
                if (lds_columns) {
                    const Id staged_pair = ctx.LoadShared(
                        ctx.U32[2], ColumnPairPointer(ctx, pick(inputs[4], inputs[5]),
                                                      add(column_pair_base, component)));
                    bk = ctx.OpBitcast(f16x2, ctx.OpCompositeExtract(u32ty, staged_pair, 0));
                    bk1 = ctx.OpBitcast(f16x2, ctx.OpCompositeExtract(u32ty, staged_pair, 1));
                } else if (packed_columns) {
                    bk = shuffle(pick(group_pairs[0][0], group_pairs[1][0]), b_lane);
                    bk1 = shuffle(pick(group_pairs[0][1], group_pairs[1][1]), b_lane);
                } else {
                    const Id bsrc = pick(inputs[4], inputs[5]);
                    const Id bw0 = shuffle(bsrc, b_lane);
                    const Id bw1 = shuffle(bsrc, add(b_lane, imm(4)));
                    bk = ctx.OpVectorShuffle(f16x2, bw0, bw1, 0, 2);
                    bk1 = ctx.OpVectorShuffle(f16x2, bw0, bw1, 1, 3);
                }
                const Id a_lane = add(a_base, component);
                for (u32 row = 0; row < 2; ++row) {
                    const Id aw = shuffle(pick(inputs[row], inputs[row + 2]), a_lane);
                    Id v = ctx.OpLoad(f16x2, pairs[row]);
                    v = ctx.OpFma(f16x2, ctx.OpVectorShuffle(f16x2, aw, aw, 0, 0), bk, v);
                    v = ctx.OpFma(f16x2, ctx.OpVectorShuffle(f16x2, aw, aw, 1, 1), bk1, v);
                    ctx.OpStore(pairs[row], v);
                }
            });
        } else if (variant == 0 || ctx.profile.software_hmma_unrolled || shared_rows) {
            // (shared rows: the rows of both groups are parameters; a loop would have to select
            // eight words a pass where the straight line selects none)
            const auto straight = [&](Id) {
                emit_group([](Id low, Id) { return low; }, imm(0), 0);
                if (variant != 0) {
                    emit_group([](Id, Id high) { return high; }, imm(1), 1);
                }
            };
            if (wrapped) {
                counted_loop(1, straight);
            } else {
                straight(Id{});
            }
        } else {
            const Id header = ctx.OpLabel(), body = ctx.OpLabel(), next = ctx.OpLabel(),
                     end = ctx.OpLabel();
            ctx.OpBranch(header);
            ctx.AddLabel(header);
            const Id group = ctx.OpLoad(u32ty, counter);
            const Id more = ctx.OpULessThan(ctx.U1, group, imm(2));
            ctx.OpLoopMerge(end, next, spv::LoopControlMask::DontUnroll);
            ctx.OpBranchConditional(more, body, end);
            ctx.AddLabel(body);
            const Id upper = ctx.OpIEqual(ctx.U1, group, imm(1));
            emit_group([&](Id low, Id high) { return ctx.OpSelect(u32ty, upper, high, low); },
                       group, 0);
            ctx.OpBranch(next);
            ctx.AddLabel(next);
            ctx.OpStore(counter, add(group, imm(1)));
            ctx.OpBranch(header);
            ctx.AddLabel(end);
        }
        if (staged) {
            // The next call's stores must not overtake this call's loads.
            SubgroupBarrier(ctx);
        }
        std::array<Id, 2> packed;
        for (u32 row = 0; row < 2; ++row)
            packed[row] = pk16 ? ctx.OpBitcast(u32ty, ctx.OpLoad(f16x2, pairs[row])) :
                          ctx.OpPackHalf2x16(u32ty, ctx.OpCompositeConstruct(ctx.F32[2],
                ctx.OpLoad(f32ty, accumulators[row * 2]), ctx.OpLoad(f32ty, accumulators[row * 2 + 1])));
        ctx.OpReturnValue(ctx.OpCompositeConstruct(ctx.U32[2], packed[0], packed[1]));
        ctx.OpFunctionEnd();
    }
}

Id EmitTensorMulAdd(EmitContext& ctx, IR::Inst* inst, Id a, Id b, Id c) {
    const u32 depth = inst->Flags<u32>();
    if (depth != 8 && depth != 16) {
        throw NotImplementedException("Unsupported matrix multiply depth");
    }
    if (ctx.tensor_scratch_word && ctx.cooperative_hmma->matrix_f32.value != 0) {
        const Id u32ty = ctx.U32[1];
        const Id lane = ctx.OpBitwiseAnd(u32ty, ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id),
                                         ctx.Const(31U));
        // One region per 32 invocations: subgroups narrower than that would index past the
        // scratch, and the ceiling turns that into wrong values instead (as the staged helper).
        const Id warp = ctx.OpUMin(u32ty, ctx.OpLoad(u32ty, ctx.tensor_subgroup_id),
                                   ctx.Const(ctx.tensor_scratch_warps - 1));
        const Id base = ctx.OpIAdd(u32ty, ctx.Const(*ctx.tensor_scratch_word),
                                   ctx.OpIMul(u32ty, warp, ctx.Const(TileScratchWords)));
        const TileScratch scratch{
            .u32_type = u32ty,
            .u32x2_type = ctx.U32[2],
            .lane = lane,
            .base = base,
            .word_pointer = [&](Id index) { return SharedWord(ctx, index); },
        };
        return EmitCooperativeTileMulAdd(ctx, *ctx.cooperative_hmma, scratch, a, b, c);
    }
    if (ctx.tensor_scratch_word) {
        return EmitCooperativeTensorMulAdd(ctx, *ctx.cooperative_hmma, *ctx.tensor_scratch_word, a,
                                           b, c);
    }
    if (depth == 16 && ctx.cooperative_hmma) {
        return EmitCooperativeHmma(ctx, *ctx.cooperative_hmma, ctx.U32[1], ctx.U32[2], a, b, c);
    }
    if (ctx.software_hmma_call_groups.contains(inst)) {
        return EmitGroupedTensorMulAdd(ctx, inst, a);
    }
    Id helper = ctx.software_matrix_functions[depth == 16];
    if (const auto it = ctx.software_hmma_column_calls.find(inst);
        it != ctx.software_hmma_column_calls.end()) {
        // LDS columns: the helper reads B's pairs from shared memory by the words' slots.
        helper = ctx.software_matrix_lds_functions[depth == 16];
        b = ctx.OpCompositeConstruct(ctx.U32[2], ctx.Const(it->second[0]),
                                     ctx.Const(it->second[1]));
    }
    if (ctx.software_hmma_shared_rows) {
        const std::array<Id, 4> rows = SharedRows(ctx, inst, a, depth);
        if (depth == 16) {
            return ctx.OpFunctionCall(ctx.U32[2], helper, rows[0], rows[1], rows[2], rows[3], b, c);
        }
        return ctx.OpFunctionCall(ctx.U32[2], helper, rows[0], rows[1], b, c);
    }
    return ctx.OpFunctionCall(ctx.U32[2], helper, a, b, c);
}

void PatchCooperativeHmma(std::vector<u32>& code, const CooperativeHmmaTypes& types) {
    const auto is_matrix{[&](u32 id) {
        return id == types.matrix_a.value || id == types.matrix_b.value ||
               id == types.matrix_c.value ||
               (types.matrix_f32.value != 0 && id == types.matrix_f32.value);
    }};
    // Matrices a cooperative store may take: multiply-add results and conversions.
    std::vector<u32> products;
    for (size_t offset = 5; offset < code.size();) {
        const u32 word_count{code[offset] >> 16};
        if (word_count == 0) {
            return;
        }
        const auto opcode{static_cast<spv::Op>(code[offset] & 0xFFFFu)};
        std::optional<spv::Op> replacement;
        if (opcode == spv::Op::OpTypeStruct && is_matrix(code[offset + 1])) {
            replacement = spv::Op::OpTypeCooperativeMatrixKHR;
        } else if (opcode == spv::Op::OpSelect && code[offset + 1] == types.product.value) {
            replacement = spv::Op::OpCooperativeMatrixMulAddKHR;
            products.push_back(code[offset + 2]);
        } else if (opcode == spv::Op::OpFConvert && is_matrix(code[offset + 1])) {
            products.push_back(code[offset + 2]);
        } else if (opcode == spv::Op::OpLoad && is_matrix(code[offset + 1])) {
            replacement = spv::Op::OpCooperativeMatrixLoadKHR;
        } else if (opcode == spv::Op::OpStore && word_count == 7 &&
                   std::ranges::find(products, code[offset + 2]) != products.end()) {
            replacement = spv::Op::OpCooperativeMatrixStoreKHR;
        }
        if (replacement) {
            code[offset] = (code[offset] & 0xFFFF0000u) | static_cast<u32>(*replacement);
        }
        offset += word_count;
    }
}

std::vector<u32> EmitCooperativeHmmaTest(u32 spirv_version) {
    Sirit::Module module{spirv_version};
    module.AddCapability(spv::Capability::Shader);
    module.AddCapability(spv::Capability::GroupNonUniform);

    const Id void_type{module.TypeVoid()};
    const Id u32_type{module.TypeUInt(32)};
    const Id u32x2_type{module.TypeVector(u32_type, 2)};
    const Id u32x4_type{module.TypeVector(u32_type, 4)};
    const CooperativeHmmaTypes types{
        DefineCooperativeHmmaTypes(module, u32_type, 8, spirv_version)};

    const Id words_type{module.TypeRuntimeArray(u32_type)};
    module.Decorate(words_type, spv::Decoration::ArrayStride, 4U);
    const Id block_type{module.TypeStruct(words_type)};
    module.Decorate(block_type, spv::Decoration::Block);
    module.MemberDecorate(block_type, 0U, spv::Decoration::Offset, 0U);
    const Id buffer{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::StorageBuffer, block_type),
        spv::StorageClass::StorageBuffer)};
    module.Decorate(buffer, spv::Decoration::DescriptorSet, 0U);
    module.Decorate(buffer, spv::Decoration::Binding, 0U);
    const Id lane_variable{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Input, u32_type), spv::StorageClass::Input)};
    module.Decorate(lane_variable, spv::Decoration::BuiltIn,
                    spv::BuiltIn::SubgroupLocalInvocationId);
    const Id word_pointer{module.TypePointer(spv::StorageClass::StorageBuffer, u32_type)};
    const Id zero{module.Constant(u32_type, 0U)};

    const Id main{module.OpFunction(void_type, spv::FunctionControlMask::MaskNone,
                                    module.TypeFunction(void_type))};
    module.AddLabel();
    const Id base{module.OpIMul(u32_type, module.OpLoad(u32_type, lane_variable),
                                module.Constant(u32_type, COOPERATIVE_HMMA_TEST_LANE_WORDS))};
    const auto word_at{[&](u32 index) {
        return module.OpAccessChain(word_pointer, buffer, zero,
                                    module.OpIAdd(u32_type, base,
                                                  module.Constant(u32_type, index)));
    }};
    const auto load{[&](u32 index) { return module.OpLoad(u32_type, word_at(index)); }};
    const Id a{module.OpCompositeConstruct(u32x4_type, load(0), load(1), load(2), load(3))};
    const Id b{module.OpCompositeConstruct(u32x2_type, load(4), load(5))};
    const Id c{module.OpCompositeConstruct(u32x2_type, load(6), load(7))};
    const Id d{EmitCooperativeHmma(module, types, u32_type, u32x2_type, a, b, c)};
    module.OpStore(word_at(8), module.OpCompositeExtract(u32_type, d, 0U));
    module.OpStore(word_at(9), module.OpCompositeExtract(u32_type, d, 1U));
    module.OpReturn();
    module.OpFunctionEnd();

    // Since SPIR-V 1.4 the interface lists every global the entry point uses.
    std::vector<Id> interfaces{lane_variable};
    if (spirv_version >= 0x00010400U) {
        interfaces.push_back(buffer);
    }
    module.AddEntryPoint(spv::ExecutionModel::GLCompute, main, "main", interfaces);
    module.AddExecutionMode(main, spv::ExecutionMode::LocalSize, GUEST_WARP_LANES, 1U, 1U);

    std::vector<u32> code{module.Assemble()};
    PatchCooperativeHmma(code, types);
    return code;
}

std::vector<u32> EmitCooperativeHmmaTileTest(u32 spirv_version) {
    Sirit::Module module{spirv_version};
    module.AddCapability(spv::Capability::Shader);
    module.AddCapability(spv::Capability::GroupNonUniform);

    const Id void_type{module.TypeVoid()};
    const Id u32_type{module.TypeUInt(32)};
    const Id u32x2_type{module.TypeVector(u32_type, 2)};
    const Id u32x3_type{module.TypeVector(u32_type, 3)};
    const Id u32x4_type{module.TypeVector(u32_type, 4)};
    const CooperativeHmmaTypes types{DefineCooperativeHmmaTileTypes(module, u32_type,
                                                                    spirv_version)};

    const Id words_type{module.TypeRuntimeArray(u32_type)};
    module.Decorate(words_type, spv::Decoration::ArrayStride, 4U);
    const Id block_type{module.TypeStruct(words_type)};
    module.Decorate(block_type, spv::Decoration::Block);
    module.MemberDecorate(block_type, 0U, spv::Decoration::Offset, 0U);
    const Id buffer{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::StorageBuffer, block_type),
        spv::StorageClass::StorageBuffer)};
    module.Decorate(buffer, spv::Decoration::DescriptorSet, 0U);
    module.Decorate(buffer, spv::Decoration::Binding, 0U);
    const Id scratch_type{
        module.TypeArray(u32_type, module.Constant(u32_type, TileScratchWords))};
    const Id scratch_variable{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Workgroup, scratch_type),
        spv::StorageClass::Workgroup)};
    const Id lane_variable{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Input, u32_type), spv::StorageClass::Input)};
    module.Decorate(lane_variable, spv::Decoration::BuiltIn,
                    spv::BuiltIn::SubgroupLocalInvocationId);
    const Id workgroup_variable{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Input, u32x3_type), spv::StorageClass::Input)};
    module.Decorate(workgroup_variable, spv::Decoration::BuiltIn, spv::BuiltIn::WorkgroupId);
    const Id word_pointer{module.TypePointer(spv::StorageClass::StorageBuffer, u32_type)};
    const Id scratch_pointer{module.TypePointer(spv::StorageClass::Workgroup, u32_type)};
    const Id zero{module.Constant(u32_type, 0U)};

    const Id main{module.OpFunction(void_type, spv::FunctionControlMask::MaskNone,
                                    module.TypeFunction(void_type))};
    module.AddLabel();
    const Id lane{module.OpLoad(u32_type, lane_variable)};
    const Id warp{
        module.OpCompositeExtract(u32_type, module.OpLoad(u32x3_type, workgroup_variable), 0U)};
    const Id base{module.OpIMul(
        u32_type,
        module.OpIAdd(u32_type, module.OpIMul(u32_type, warp, module.Constant(u32_type, 32U)),
                      lane),
        module.Constant(u32_type, COOPERATIVE_HMMA_TEST_LANE_WORDS))};
    const auto word_at{[&](u32 index) {
        return module.OpAccessChain(word_pointer, buffer, zero,
                                    module.OpIAdd(u32_type, base,
                                                  module.Constant(u32_type, index)));
    }};
    const auto load{[&](u32 index) { return module.OpLoad(u32_type, word_at(index)); }};
    const Id a{module.OpCompositeConstruct(u32x4_type, load(0), load(1), load(2), load(3))};
    const Id b{module.OpCompositeConstruct(u32x2_type, load(4), load(5))};
    const Id c{module.OpCompositeConstruct(u32x2_type, load(6), load(7))};
    const TileScratch scratch{
        .u32_type = u32_type,
        .u32x2_type = u32x2_type,
        .lane = lane,
        .base = zero,
        .word_pointer =
            [&](Id index) { return module.OpAccessChain(scratch_pointer, scratch_variable, index); },
    };
    const Id d{EmitCooperativeTileMulAdd(module, types, scratch, a, b, c)};
    module.OpStore(word_at(8), module.OpCompositeExtract(u32_type, d, 0U));
    module.OpStore(word_at(9), module.OpCompositeExtract(u32_type, d, 1U));
    module.OpReturn();
    module.OpFunctionEnd();

    std::vector<Id> interfaces{lane_variable, workgroup_variable};
    if (spirv_version >= 0x00010400U) {
        interfaces.push_back(buffer);
        interfaces.push_back(scratch_variable);
    }
    module.AddEntryPoint(spv::ExecutionModel::GLCompute, main, "main", interfaces);
    module.AddExecutionMode(main, spv::ExecutionMode::LocalSize, GUEST_WARP_LANES, 1U, 1U);

    std::vector<u32> code{module.Assemble()};
    PatchCooperativeHmma(code, types);
    return code;
}

} // namespace Shader::Backend::SPIRV
