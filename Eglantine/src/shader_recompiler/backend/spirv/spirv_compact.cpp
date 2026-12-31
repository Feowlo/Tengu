// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <utility>

#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/spirv_compact.h"
#include "shader_recompiler/scratch_arena.h"

namespace Shader::Backend::SPIRV {
namespace {
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using spv::Op;

constexpr u32 NONE = ~0u;
constexpr u32 HEADER_WORDS = 5;

/// Where the words of an instruction name values, and what may be done with it
struct OpInfo {
    enum : u8 {
        KNOWN = 1,       ///< may stand in a function
        RESULT = 2,      ///< words 1 and 2 are its type and its result
        PURE = 4,        ///< its value depends on its words alone: merged, and removed without a use
        REMOVABLE = 8,   ///< removed without a use
        COMMUTATIVE = 16 ///< its two operands may change places (integers and conditions only)
    };
    u8 flags{};
    u8 first{};     ///< the first word that names a value
    u8 last{0xff};  ///< the last such word, 0xff: up to the end
    u8 literal{};   ///< a word in between that names none (an image operand mask, a group operation)
};

constexpr std::array<OpInfo, 400> MakeOpTable() {
    std::array<OpInfo, 400> t{};
    constexpr u8 K = OpInfo::KNOWN, R = OpInfo::KNOWN | OpInfo::RESULT;
    constexpr u8 P = R | OpInfo::PURE | OpInfo::REMOVABLE, C = P | OpInfo::COMMUTATIVE;
    const auto set{[&](Op first, Op last, OpInfo info) {
        for (u32 op = static_cast<u32>(first); op <= static_cast<u32>(last); ++op) {
            t[op] = info;
        }
    }};
    const auto one{[&](Op op, OpInfo info) { t[static_cast<u32>(op)] = info; }};
    // Memory. A load is looked at apart (LoadIsConstant)
    one(Op::OpVariable, {R, 4});
    one(Op::OpLoad, {R | OpInfo::REMOVABLE, 3, 3});
    one(Op::OpStore, {K, 1, 2});
    one(Op::OpAccessChain, {P, 3});
    one(Op::OpInBoundsAccessChain, {P, 3});
    one(Op::OpImageTexelPointer, {R, 3});
    // Composites
    one(Op::OpUndef, {R | OpInfo::REMOVABLE, 3});
    one(Op::OpVectorExtractDynamic, {P, 3});
    one(Op::OpVectorInsertDynamic, {P, 3});
    one(Op::OpVectorShuffle, {P, 3, 4});
    one(Op::OpCompositeConstruct, {P, 3});
    one(Op::OpCompositeExtract, {P, 3, 3});
    one(Op::OpCompositeInsert, {P, 3, 4});
    one(Op::OpCopyObject, {P, 3});
    // Images. The result of OpSampledImage has to be used in the block that makes it
    one(Op::OpSampledImage, {R | OpInfo::REMOVABLE, 3});
    one(Op::OpImageSampleImplicitLod, {R, 3, 0xff, 5});
    one(Op::OpImageSampleExplicitLod, {R, 3, 0xff, 5});
    one(Op::OpImageSampleDrefImplicitLod, {R, 3, 0xff, 6});
    one(Op::OpImageSampleDrefExplicitLod, {R, 3, 0xff, 6});
    one(Op::OpImageFetch, {R, 3, 0xff, 5});
    one(Op::OpImageGather, {R, 3, 0xff, 6});
    one(Op::OpImageDrefGather, {R, 3, 0xff, 6});
    one(Op::OpImageRead, {R, 3, 0xff, 5});
    one(Op::OpImageWrite, {K, 1, 0xff, 4});
    one(Op::OpImage, {R | OpInfo::REMOVABLE, 3});
    set(Op::OpImageQuerySizeLod, Op::OpImageQuerySamples, {R | OpInfo::REMOVABLE, 3});
    one(Op::OpImageSparseSampleImplicitLod, {R, 3, 0xff, 5});
    one(Op::OpImageSparseSampleExplicitLod, {R, 3, 0xff, 5});
    one(Op::OpImageSparseSampleDrefImplicitLod, {R, 3, 0xff, 6});
    one(Op::OpImageSparseSampleDrefExplicitLod, {R, 3, 0xff, 6});
    one(Op::OpImageSparseFetch, {R, 3, 0xff, 5});
    one(Op::OpImageSparseGather, {R, 3, 0xff, 6});
    one(Op::OpImageSparseDrefGather, {R, 3, 0xff, 6});
    one(Op::OpImageSparseTexelsResident, {R, 3});
    // Conversions, arithmetic, logic and bits
    set(Op::OpConvertFToU, Op::OpQuantizeToF16, {P, 3});
    one(Op::OpBitcast, {P, 3});
    set(Op::OpSNegate, Op::OpMatrixTimesScalar, {P, 3});
    set(Op::OpDot, Op::OpSMulExtended, {P, 3});
    set(Op::OpAny, Op::OpIsInf, {P, 3});
    set(Op::OpLogicalEqual, Op::OpFUnordGreaterThanEqual, {P, 3});
    set(Op::OpShiftRightLogical, Op::OpBitCount, {P, 3});
    for (const Op op : {Op::OpIAdd, Op::OpIMul, Op::OpIAddCarry, Op::OpUMulExtended, Op::OpSMulExtended,
                        Op::OpLogicalEqual, Op::OpLogicalNotEqual, Op::OpLogicalOr, Op::OpLogicalAnd,
                        Op::OpIEqual, Op::OpINotEqual, Op::OpBitwiseOr, Op::OpBitwiseXor,
                        Op::OpBitwiseAnd}) {
        one(op, {C, 3});
    }
    one(Op::OpExtInst, {R, 5}); // (ExtendedIsPure)
    set(Op::OpDPdx, Op::OpFwidthCoarse, {R, 3});
    // Memory order, atomics, primitives
    one(Op::OpEmitVertex, {K, 1});
    one(Op::OpEndPrimitive, {K, 1});
    one(Op::OpEmitStreamVertex, {K, 1});
    one(Op::OpEndStreamPrimitive, {K, 1});
    one(Op::OpControlBarrier, {K, 1});
    one(Op::OpMemoryBarrier, {K, 1});
    one(Op::OpAtomicLoad, {R, 3});
    one(Op::OpAtomicStore, {K, 1});
    set(Op::OpAtomicExchange, Op::OpAtomicCompareExchange, {R, 3});
    set(Op::OpAtomicIIncrement, Op::OpAtomicXor, {R, 3});
    // Control flow. Labels are named by phis, merges and jumps, never by the words counted here
    one(Op::OpPhi, {R | OpInfo::REMOVABLE, 3});
    one(Op::OpLoopMerge, {K, 0xff});
    one(Op::OpSelectionMerge, {K, 0xff});
    one(Op::OpNop, {K, 1}); // (the rest of an instruction made shorter here)
    one(Op::OpLabel, {K, 0xff});
    one(Op::OpBranch, {K, 0xff});
    one(Op::OpBranchConditional, {K, 1, 1});
    one(Op::OpSwitch, {K, 1, 1});
    one(Op::OpKill, {K, 1});
    one(Op::OpReturn, {K, 1});
    one(Op::OpReturnValue, {K, 1});
    one(Op::OpUnreachable, {K, 1});
    one(Op::OpFunction, {R, 0xff});
    one(Op::OpFunctionParameter, {R, 0xff});
    one(Op::OpFunctionEnd, {K, 1});
    one(Op::OpFunctionCall, {R, 4});
    // Subgroups: never merged, as the lanes that run may differ
    set(Op::OpGroupNonUniformElect, Op::OpGroupNonUniformInverseBallot, {R | OpInfo::REMOVABLE, 3});
    one(Op::OpGroupNonUniformBallotBitExtract, {R | OpInfo::REMOVABLE, 3});
    one(Op::OpGroupNonUniformBallotBitCount, {R | OpInfo::REMOVABLE, 3, 0xff, 4});
    set(Op::OpGroupNonUniformBallotFindLSB, Op::OpGroupNonUniformShuffleDown, {R | OpInfo::REMOVABLE, 3});
    set(Op::OpGroupNonUniformIAdd, Op::OpGroupNonUniformLogicalXor, {R | OpInfo::REMOVABLE, 3, 0xff, 4});
    set(Op::OpGroupNonUniformQuadBroadcast, Op::OpGroupNonUniformQuadSwap, {R | OpInfo::REMOVABLE, 3});
    return t;
}

OpInfo InfoOf(u32 op) {
    static constexpr std::array<OpInfo, 400> TABLE{MakeOpTable()};
    if (op < TABLE.size()) {
        return TABLE[op];
    }
    switch (static_cast<Op>(op)) {
    case Op::OpDemoteToHelperInvocation:
    case Op::OpEmitMeshTasksEXT:
    case Op::OpSetMeshOutputsEXT:
        return {OpInfo::KNOWN, 1};
    default:
        return {};
    }
}

/// The GLSL.std.450 instructions whose value depends on their operands alone: all up to the matrix
/// ones but the two that write through a pointer, and the packing, bit and NaN-aware ones
bool ExtendedIsPure(u32 number) {
    constexpr u32 Modf = 35, Frexp = 51, FindUMsb = 75, NMin = 79, NClamp = 81;
    return number != Modf && number != Frexp &&
           ((number >= 1 && number <= FindUMsb) || (number >= NMin && number <= NClamp));
}

struct Block {
    u32 label;
    u32 begin;      ///< its first word after the label
    u32 end;        ///< one past its terminator
    u32 terminator; ///< the terminator's first word
    u32 successor_begin, successor_count;
    u32 predecessors;
    u32 idom;
    u32 order;             ///< in reverse post order, NONE: not reached
    u32 tree_in, tree_out; ///< its numbers in the dominator tree
    u32 joined;            ///< the block that joined it at its end
    bool merge;            ///< ends with a merge instruction before the terminator
    bool target;           ///< a merge or continue target
    bool absorbed;         ///< joined to another
};

class Compactor {
public:
    explicit Compactor(std::vector<u32>& code_, bool narrow_subgroups_)
        : code{code_}, narrow_subgroups{narrow_subgroups_} {}

    CompactStats Run() {
        CompactStats stats{};
        stats.words_before = static_cast<u32>(code.size());
        if (code.size() <= HEADER_WORDS || !ReadGlobals()) {
            return stats;
        }
        size_t entry_capacity{1024};
        while (entry_capacity < instructions * 2) {
            entry_capacity *= 2;
        }
        heads.assign(entry_capacity, NONE);
        entries.reserve(instructions);
        for (size_t offset = functions; offset < code.size();) {
            const size_t end{ReadFunction(offset)};
            if (end == 0) {
                return stats;
            }
            FindDominators();
            NumberValues();
            JoinBlocks();
            function_ranges.push_back({static_cast<u32>(first_block), static_cast<u32>(blocks.size())});
            offset = end;
        }
        MarkLive();
        Write();
        stats = counts;
        stats.words_before = static_cast<u32>(code.size());
        stats.words_after = static_cast<u32>(out.size());
        code = std::move(out);
        return stats;
    }

private:
    static u32 Words(u32 word) {
        return word >> 16;
    }
    static u32 Opcode(u32 word) {
        return word & 0xffff;
    }
    static u32 Join(Op op, u32 words) {
        return words << 16 | static_cast<u32>(op);
    }

    /// Reads the module up to its first function, and checks that every instruction from there on is known
    bool ReadGlobals() {
        const size_t bound{code[3]};
        if (bound > code.size()) { // (every name stands in a word)
            return false;
        }
        type.assign(bound, 0);
        definition.assign(bound, 0);
        decoration.assign(bound, 0);
        size_t offset{HEADER_WORDS};
        for (; offset < code.size(); offset += Words(code[offset])) {
            const u32* const w{&code[offset]};
            const u32 count{Words(w[0])};
            if (count == 0 || offset + count > code.size()) {
                return false;
            }
            const Op op{static_cast<Op>(Opcode(w[0]))};
            if (op == Op::OpFunction) {
                break;
            }
            switch (op) {
            case Op::OpDecorate: {
                const auto kind{static_cast<spv::Decoration>(w[2])};
                if (kind == spv::Decoration::NoContraction) {
                    decoration[w[1]] |= NO_CONTRACTION;
                } else {
                    decoration[w[1]] |= OTHER;
                    if (kind == spv::Decoration::ArrayStride) {
                        strides[w[1]] = w[3];
                    } else if (kind == spv::Decoration::Binding && w[3] < 1u << 24) {
                        places[w[1]] |= w[3] + 1;
                    } else if (kind == spv::Decoration::DescriptorSet && w[3] < 256) {
                        places[w[1]] |= uint64_t{w[3]} << 24;
                    }
                    if (kind == spv::Decoration::Volatile || kind == spv::Decoration::BufferBlock ||
                        (kind == spv::Decoration::BuiltIn &&
                         static_cast<spv::BuiltIn>(w[3]) == spv::BuiltIn::HelperInvocation)) {
                        decoration[w[1]] |= CHANGES;
                    }
                }
                break;
            }
            case Op::OpDecorateId:
            case Op::OpDecorateString:
                decoration[w[1]] |= OTHER;
                break;
            case Op::OpDecorationGroup:
            case Op::OpGroupDecorate:
            case Op::OpGroupMemberDecorate:
                return false;
            case Op::OpExtInstImport:
                // "GLSL.std.450"
                if (count == 6 && w[2] == 0x4c534c47 && w[3] == 0x6474732e && w[4] == 0x3035342e) {
                    glsl = w[1];
                }
                break;
            case Op::OpTypeInt:
                definition[w[1]] = static_cast<u32>(offset);
                if (w[2] == 32 && w[3] == 0) {
                    u32_type = w[1];
                }
                break;
            case Op::OpTypeBool:
            case Op::OpTypeFloat:
            case Op::OpTypeVector:
            case Op::OpTypePointer:
            case Op::OpTypeArray:
            case Op::OpTypeRuntimeArray:
            case Op::OpTypeStruct:
                definition[w[1]] = static_cast<u32>(offset);
                break;
            case Op::OpConstantTrue:
            case Op::OpConstantFalse:
            case Op::OpConstant:
            case Op::OpConstantComposite:
            case Op::OpConstantNull:
            case Op::OpUndef:
            case Op::OpVariable:
            case Op::OpSpecConstant:
            case Op::OpSpecConstantTrue:
            case Op::OpSpecConstantFalse:
            case Op::OpSpecConstantComposite:
            case Op::OpSpecConstantOp:
                type[w[2]] = w[1];
                definition[w[2]] = static_cast<u32>(offset);
                if (op == Op::OpConstantTrue) {
                    true_value = w[2];
                } else if (op == Op::OpConstantFalse) {
                    false_value = w[2];
                }
                if (op == Op::OpConstant && w[1] == u32_type && count == 4) {
                    constants.try_emplace(w[3], w[2]);
                }
                break;
            default:
                break;
            }
        }
        functions = offset;
        if (offset >= code.size()) {
            return false;
        }
        for (; offset < code.size(); offset += Words(code[offset])) {
            const u32 count{Words(code[offset])};
            const OpInfo info{InfoOf(Opcode(code[offset]))};
            if (count == 0 || offset + count > code.size() || !(info.flags & OpInfo::KNOWN)) {
                return false;
            }
            if (info.flags & OpInfo::RESULT) {
                type[code[offset + 2]] = code[offset + 1];
                definition[code[offset + 2]] = static_cast<u32>(offset);
            }
            ++instructions;
        }
        canon.resize(bound);
        for (u32 id = 0; id < bound; ++id) {
            canon[id] = id;
        }
        block_of.assign(bound, NONE);
        return true;
    }

    template <typename Func>
    void ForEachValue(u32* w, Func&& func) {
        const OpInfo info{InfoOf(Opcode(w[0]))};
        if (Opcode(w[0]) == static_cast<u32>(Op::OpPhi)) {
            for (u32 i = 3; i + 1 < Words(w[0]); i += 2) {
                func(w[i]);
            }
            return;
        }
        const u32 end{(std::min)(Words(w[0]), info.last == 0xff ? NONE : info.last + 1u)};
        for (u32 i = info.first; i < end; ++i) {
            if (i != info.literal) {
                func(w[i]);
            }
        }
    }

    /// The blocks of the function at offset and their jumps; returns its end, zero: not understood
    size_t ReadFunction(size_t offset) {
        first_block = blocks.size();
        successors.clear();
        bool open{};
        for (; offset < code.size(); offset += Words(code[offset])) {
            const u32* const w{&code[offset]};
            switch (static_cast<Op>(Opcode(w[0]))) {
            case Op::OpLabel:
                if (open) {
                    return 0;
                }
                open = true;
                block_of[w[1]] = static_cast<u32>(blocks.size());
                blocks.push_back({.label = w[1],
                                  .begin = static_cast<u32>(offset + 2),
                                  .idom = NONE,
                                  .order = NONE,
                                  .joined = NONE});
                break;
            case Op::OpSelectionMerge:
            case Op::OpLoopMerge:
                blocks.back().merge = true;
                break;
            case Op::OpBranch:
            case Op::OpBranchConditional:
            case Op::OpSwitch:
            case Op::OpKill:
            case Op::OpReturn:
            case Op::OpReturnValue:
            case Op::OpUnreachable:
            case Op::OpEmitMeshTasksEXT:
                if (!open) {
                    return 0;
                }
                open = false;
                blocks.back().terminator = static_cast<u32>(offset);
                blocks.back().end = static_cast<u32>(offset + Words(w[0]));
                break;
            case Op::OpFunctionEnd:
                if (open) {
                    return 0;
                }
                for (size_t index = first_block; index < blocks.size(); ++index) {
                    if (!ReadJumps(index)) {
                        return 0;
                    }
                }
                return offset + 1;
            default:
                break;
            }
        }
        return 0;
    }

    bool ReadJumps(size_t index) {
        const u32* const w{&code[blocks[index].terminator]};
        blocks[index].successor_begin = static_cast<u32>(successors.size());
        const auto jump{[&](u32 label) {
            const u32 target{block_of[label]};
            if (target == NONE) {
                return false;
            }
            successors.push_back(target);
            ++blocks[target].predecessors;
            return true;
        }};
        bool good{true};
        switch (static_cast<Op>(Opcode(w[0]))) {
        case Op::OpBranch:
            good = jump(w[1]);
            break;
        case Op::OpBranchConditional:
            good = jump(w[2]) && jump(w[3]);
            break;
        case Op::OpSwitch: {
            const u32 selector{definition[type[w[1]]]};
            if (code[selector] != Join(Op::OpTypeInt, 4) || code[selector + 2] != 32) {
                return false; // (literals of one word each)
            }
            good = jump(w[2]);
            for (u32 i = 4; i < Words(w[0]) && good; i += 2) {
                good = jump(w[i]);
            }
            break;
        }
        default:
            break;
        }
        blocks[index].successor_count =
            static_cast<u32>(successors.size()) - blocks[index].successor_begin;
        if (good && blocks[index].merge) {
            // The merge instruction stands right before the terminator
            const u32* const loop{w - 4};
            const u32* const selection{w - 3};
            const auto target{[&](u32 label) {
                if (block_of[label] == NONE) {
                    return false;
                }
                return blocks[block_of[label]].target = true;
            }};
            if (selection[0] == Join(Op::OpSelectionMerge, 3)) {
                good = target(selection[1]);
            } else if (loop[0] == Join(Op::OpLoopMerge, 4)) {
                good = target(loop[1]) && target(loop[2]);
            } else {
                good = false;
            }
        }
        return good;
    }

    /// Cooper, Harvey, Kennedy: A Simple, Fast Dominance Algorithm
    void FindDominators() {
        const size_t count{blocks.size() - first_block};
        post_order.clear();
        if (count == 0) {
            return;
        }
        stack.clear();
        const u32 entry{static_cast<u32>(first_block)};
        blocks[entry].order = 0;
        stack.push_back({entry, 0});
        while (!stack.empty()) {
            auto& [index, next]{stack.back()};
            const Block& block{blocks[index]};
            if (next < block.successor_count) {
                const u32 successor{successors[block.successor_begin + next++]};
                if (blocks[successor].order == NONE) {
                    blocks[successor].order = 0;
                    stack.push_back({successor, 0});
                }
            } else {
                post_order.push_back(index);
                stack.pop_back();
            }
        }
        const u32 reached{static_cast<u32>(post_order.size())};
        for (u32 i = 0; i < reached; ++i) {
            blocks[post_order[i]].order = reached - 1 - i;
        }
        blocks[entry].idom = entry;
        const auto intersect{[&](u32 a, u32 b) {
            while (a != b) {
                while (blocks[a].order > blocks[b].order) {
                    a = blocks[a].idom;
                }
                while (blocks[b].order > blocks[a].order) {
                    b = blocks[b].idom;
                }
            }
            return a;
        }};
        // Pushed from a block to its successors, for which its own dominator has to be known: true of
        // one in reverse post order at least; the others are met again in the next round
        for (bool changed{true}; changed;) {
            changed = false;
            for (u32 i = reached; i-- > 0;) {
                const u32 index{post_order[i]};
                const Block& block{blocks[index]};
                for (u32 s = 0; s < block.successor_count; ++s) {
                    const u32 successor{successors[block.successor_begin + s]};
                    if (successor == entry) {
                        continue;
                    }
                    const u32 old{blocks[successor].idom};
                    const u32 idom{old == NONE ? index : intersect(old, index)};
                    if (idom != old) {
                        blocks[successor].idom = idom;
                        changed = true;
                    }
                }
            }
        }
        // The numbers of a walk of the tree. A block's dominator comes before it in reverse post
        // order: sizes summed from the back give every block its range without another walk
        for (u32 i = 0; i < reached; ++i) {
            Block& block{blocks[post_order[i]]};
            block.tree_out += 1;
            if (post_order[i] != entry) {
                blocks[block.idom].tree_out += block.tree_out;
            }
        }
        // tree_out: the size so far. tree_in of a block: the next free number of its dominator
        next_number.assign(count, 0);
        for (u32 i = reached; i-- > 0;) {
            const u32 index{post_order[i]};
            Block& block{blocks[index]};
            if (index != entry) {
                u32& next{next_number[block.idom - first_block]};
                block.tree_in = next;
                next += block.tree_out;
            }
            next_number[index - first_block] = block.tree_in + 1;
            block.tree_out += block.tree_in;
        }
    }

    bool Dominates(u32 a, u32 b) const {
        if (a == b) {
            return true;
        }
        if (a < first_block) { // (of a function before)
            return false;
        }
        const Block& x{blocks[a]};
        const Block& y{blocks[b]};
        return x.order != NONE && y.order != NONE && x.tree_in <= y.tree_in && y.tree_in < x.tree_out;
    }

    u32 Canon(u32 id) {
        while (id < canon.size() && canon[id] != id) { // (past its end: a constant made here)
            if (canon[id] < canon.size()) {
                canon[id] = canon[canon[id]];
            }
            id = canon[id];
        }
        return id;
    }

    /// The instruction that makes a value, null: not one known here
    const u32* Definition(u32 id) const {
        if (id >= definition.size()) {
            return made[id - definition.size()].words.data();
        }
        const u32 offset{definition[id]};
        return offset != 0 ? &code[offset] : nullptr;
    }

    const u32* DefinedBy(u32 id, Op op) const {
        const u32* const w{Definition(id)};
        return w && Opcode(w[0]) == static_cast<u32>(op) ? w : nullptr;
    }

    /// The value of a constant of 32 bits, an integer
    bool Value(u32 id, u32& value) const {
        const u32* const w{Definition(id)};
        if (!w || w[0] != Join(Op::OpConstant, 4)) {
            return false;
        }
        const u32* const t{Definition(w[1])};
        if (!t || t[0] != Join(Op::OpTypeInt, 4) || t[2] != 32) {
            return false;
        }
        value = w[3];
        return true;
    }

    u32 TypeOf(u32 id) const {
        return id < type.size() ? type[id] : u32_type;
    }

    u32 Constant(u32 value) {
        const auto [it, added]{
            constants.try_emplace(value, static_cast<u32>(definition.size() + made.size()))};
        if (added) {
            made.push_back({.words = {Join(Op::OpConstant, 4), u32_type, it->second, value}});
        }
        return it->second;
    }

    /// A new operation on two values of type u32, made right after the instruction whose result is
    /// after (not a phi), which both of them dominate
    u32 MakeAfter(u32 after, Op op, u32 a, u32 b) {
        const auto [it, added]{made_after.try_emplace(after, NONE)};
        u32* link{&it->second};
        for (; *link != NONE; link = &made[*link].next) {
            const auto& words{made[*link].words};
            if (Opcode(words[0]) == static_cast<u32>(op) && words[3] == a && words[4] == b) {
                return words[2];
            }
        }
        *link = static_cast<u32>(made.size());
        const u32 id{static_cast<u32>(definition.size()) + *link};
        made.push_back({.words = {Join(op, 5), u32_type, id, a, b}, .after = after});
        return id;
    }

    /// The bits of all lanes put together, after another instruction
    u32 MakeReductionAfter(u32 after, u32 scope, u32 value) {
        const u32 id{MakeAfter(after, Op::OpGroupNonUniformBitwiseOr, scope,
                               static_cast<u32>(spv::GroupOperation::Reduce))};
        auto& words{made[id - definition.size()].words};
        words[0] = Join(Op::OpGroupNonUniformBitwiseOr, 6);
        words[5] = value;
        return id;
    }

    /// The operand of an operation of two whose other one is a constant with this value, zero: it is not
    u32 WithConstant(u32 id, Op op, u32 value) const {
        const u32* const w{DefinedBy(id, op)};
        u32 found{};
        return w && Value(w[4], found) && found == value ? w[3] : 0;
    }

    /// The value whose lower half (high: whose upper half) this is, zero: not one
    u32 HalfOf(u32 id, bool high) const {
        if (const u32* const w{DefinedBy(id, Op::OpBitFieldUExtract)}) {
            u32 offset{}, bits{};
            return Value(w[4], offset) && Value(w[5], bits) && offset == (high ? 16 : 0) && bits == 16
                       ? w[3] : 0;
        }
        return high ? WithConstant(id, Op::OpShiftRightLogical, 16)
                    : WithConstant(id, Op::OpBitwiseAnd, 0xffff);
    }

    /// The operands of an operation of two
    bool Operands(u32 id, Op op, u32& a, u32& b) const {
        const u32* const w{DefinedBy(id, op)};
        if (!w || Words(w[0]) != 5) {
            return false;
        }
        a = w[3];
        b = w[4];
        return true;
    }

    /// The operand of an operation of one, zero: another instruction
    u32 Operand(u32 id, Op op) const {
        const u32* const w{DefinedBy(id, op)};
        return w && Words(w[0]) == 4 ? w[3] : 0;
    }

    /// The other operand of an operation of two whose operands may change places, zero: value is neither
    u32 Other(u32 id, Op op, u32 value) const {
        u32 a{}, b{};
        if (!Operands(id, op, a, b)) {
            return 0;
        }
        return a == value ? b : b == value ? a : 0;
    }

    /// A GLSL.std.450 instruction: its words, null: another
    const u32* Extended(u32 id, u32 number) const {
        const u32* const w{DefinedBy(id, Op::OpExtInst)};
        return w && w[3] == glsl && w[4] == number ? w : nullptr;
    }

    /// The bits of a constant of 32 bits of any type
    bool Bits(u32 id, u32 bits) const {
        const u32* const w{Definition(id)};
        return w && w[0] == Join(Op::OpConstant, 4) && w[3] == bits;
    }

    /// A product of 32 bits put together from those of the halves of its factors, as the game's
    /// compiler writes it for a multiplier of 16 bits:
    ///     rest + lo(a) * lo(b) + ((lo(a) * hi(b) + hi(a) * lo(b)) << 16)
    /// is rest + a * b, as is the same without hi(a) for an a of 16 bits. Returns the product, and
    /// the rest in rest (zero: none), or zero
    u32 JoinProduct(const u32* w, u32& rest) {
        for (u32 order = 0; order < 2; ++order) {
            const u32 high{w[4 - order]};
            const u32 shifted{WithConstant(high, Op::OpShiftLeftLogical, 16)};
            if (shifted == 0 || TypeOf(high) != u32_type) {
                continue;
            }
            // One product of halves above the shift, or the sum of two
            std::array<u32, 2> cross{shifted, 0};
            u32 x{}, y{};
            if (Operands(shifted, Op::OpIAdd, x, y)) {
                cross = {x, y};
            }
            const u32 low{w[3 + order]};
            std::array<std::pair<u32, u32>, 3> sums{{{low, 0}, {0, 0}, {0, 0}}};
            if (Operands(low, Op::OpIAdd, x, y)) {
                sums[1] = {x, y};
                sums[2] = {y, x};
            }
            for (const auto& [product, left] : sums) {
                u32 p{}, q{};
                if (product == 0 || !Operands(product, Op::OpIMul, p, q)) {
                    continue;
                }
                for (u32 turn = 0; turn < 2; ++turn, std::swap(p, q)) {
                    // q is the lower half of b, p that of a, or a itself
                    const u32 b{HalfOf(q, false)};
                    if (b == 0 || !IsU32(b) || !IsU32(p) || (left != 0 && !IsU32(left))) {
                        continue;
                    }
                    u32 a{};
                    if (cross[1] == 0) {
                        const u32 upper{Other(cross[0], Op::OpIMul, p)};
                        if (upper == 0 || HalfOf(upper, true) != b) {
                            continue;
                        }
                        a = p;
                    } else {
                        for (u32 k = 0; k < 2 && a == 0; ++k) {
                            const u32 upper_b{Other(cross[k], Op::OpIMul, p)};
                            const u32 upper_a{Other(cross[1 - k], Op::OpIMul, q)};
                            u32 c{}, d{};
                            if (upper_a == 0 || upper_b == 0 || HalfOf(upper_b, true) != b) {
                                continue;
                            }
                            if (Value(p, c) && Value(upper_a, d)) {
                                a = Constant(c + (d << 16));
                            } else if (const u32 whole{HalfOf(p, false)};
                                       whole != 0 && IsU32(whole) && HalfOf(upper_a, true) == whole) {
                                a = whole;
                            }
                        }
                        if (a == 0) {
                            continue;
                        }
                    }
                    rest = left;
                    return MakeAfter(high, Op::OpIMul, b, a);
                }
            }
        }
        return 0;
    }

    /// value & mask, also as simplified for a value that is a masked one
    bool IsMasked(u32 id, u32 value, u32 mask) const {
        if (WithConstant(id, Op::OpBitwiseAnd, mask) == value) {
            return true;
        }
        u32 inner{}, constant{}, own{};
        if (!Operands(value, Op::OpBitwiseAnd, inner, constant) || !Value(constant, own)) {
            return false;
        }
        return (own & mask) == own ? id == value
                                   : WithConstant(id, Op::OpBitwiseAnd, own & mask) == inner;
    }

    /// The integer an unsigned conversion to a float was made from that rounds towards zero, as this
    /// recompiler writes it (ConvertUnsigned32ToFloatRZ), zero: another value
    u32 FromTruncatingToFloat(u32 id) const {
        constexpr u32 UMax = 41, FindUMsb = 75;
        const u32* const pick{DefinedBy(id, Op::OpSelect)};
        u32 top{}, limit{};
        if (!pick || !Operands(pick[3], Op::OpUGreaterThan, top, limit) || !Bits(limit, 23)) {
            return 0;
        }
        const u32* const bit{DefinedBy(top, Op::OpSelect)};
        u32 value{}, zero{};
        if (!bit || !Bits(bit[5], 0) || !Operands(bit[3], Op::OpINotEqual, value, zero) || !Bits(zero, 0)) {
            return 0;
        }
        const u32* const msb{Extended(bit[4], FindUMsb)};
        if (!msb || msb[5] != value || !IsMasked(Operand(pick[5], Op::OpConvertUToF), value, 0xffffff)) {
            return 0;
        }
        u32 mantissa{}, exponent{};
        if (!Operands(Operand(pick[4], Op::OpBitcast), Op::OpBitwiseOr, mantissa, exponent)) {
            return 0;
        }
        for (u32 order = 0; order < 2; ++order, std::swap(mantissa, exponent)) {
            if (WithConstant(WithConstant(exponent, Op::OpShiftLeftLogical, 23), Op::OpIAdd, 127) != top) {
                continue;
            }
            u32 source{}, distance{};
            if (!Operands(WithConstant(mantissa, Op::OpBitwiseAnd, 0x7fffff), Op::OpShiftRightLogical,
                          source, distance) || source != value) {
                continue;
            }
            const u32* const most{Extended(WithConstant(distance, Op::OpIAdd, 0u - 23), UMax)};
            if (most && ((most[5] == top && Bits(most[6], 23)) || (most[6] == top && Bits(most[5], 23)))) {
                return value;
            }
        }
        return 0;
    }

    /// The float a saturating conversion to an unsigned integer was made from (NaN: zero), as this
    /// recompiler writes it, zero: another value
    u32 FromSaturatingToInteger(u32 id) const {
        constexpr u32 Trunc = 3, NMin = 79, NMax = 80;
        constexpr u32 TWO_32 = 0x4f800000, BELOW = 0x4f7fffff;
        u32 converted{}, over{};
        if (!Operands(id, Op::OpBitwiseOr, converted, over)) {
            return 0;
        }
        for (u32 order = 0; order < 2; ++order, std::swap(converted, over)) {
            const u32* const all{DefinedBy(over, Op::OpSelect)};
            const u32* const last{Extended(Operand(converted, Op::OpConvertFToU), NMin)};
            if (!all || !last || !Bits(all[4], NONE) || !Bits(all[5], 0) || !Bits(last[6], TWO_32)) {
                continue;
            }
            const u32* const least{Extended(last[5], NMax)};
            const u32* const whole{least && Bits(least[6], 0) ? Extended(least[5], Trunc) : nullptr};
            const u32* const first{whole ? Extended(whole[5], NMin) : nullptr};
            u32 source{}, limit{};
            if (!first || !Bits(first[6], BELOW) ||
                !Operands(all[3], Op::OpFOrdGreaterThanEqual, source, limit) || source != first[5] ||
                !Bits(limit, TWO_32)) {
                continue;
            }
            u32 mask{}, bits{};
            if (!Operands(Operand(source, Op::OpBitcast), Op::OpBitwiseAnd, mask, bits)) {
                continue;
            }
            for (u32 turn = 0; turn < 2; ++turn, std::swap(mask, bits)) {
                const u32* const known{DefinedBy(mask, Op::OpSelect)};
                const u32 value{Operand(bits, Op::OpBitcast)};
                if (known && value != 0 && Bits(known[4], 0) && Bits(known[5], NONE) &&
                    Operand(known[3], Op::OpIsNan) == value) {
                    return value;
                }
            }
        }
        return 0;
    }

    /// What a step of the division below divides, by the divisor in divisor: zero: not such a step
    u32 QuotientStep(u32 id, u32& divisor) const {
        u32 inverse{}, number{};
        if (!Operands(FromSaturatingToInteger(id), Op::OpFMul, inverse, number)) {
            return 0;
        }
        for (u32 order = 0; order < 2; ++order, std::swap(inverse, number)) {
            const u32 value{FromTruncatingToFloat(number)};
            u32 one{}, converted{};
            if (value != 0 &&
                Operands(Operand(WithConstant(Operand(inverse, Op::OpBitcast), Op::OpIAdd, 0u - 2),
                                 Op::OpBitcast),
                         Op::OpFDiv, one, converted) &&
                Bits(one, 0x3f800000) && Operand(converted, Op::OpConvertUToF) != 0) {
                divisor = Operand(converted, Op::OpConvertUToF);
                return value;
            }
        }
        return 0;
    }

    /// value is number - divisor * quotient
    bool IsRemainder(u32 value, u32 number, u32 divisor, u32 quotient) const {
        const u32 product{Other(value, Op::OpIAdd, number)};
        const u32 negated{product != 0 ? Other(product, Op::OpIMul, quotient) : 0};
        return negated != 0 && Operand(negated, Op::OpSNegate) == divisor;
    }

    /// A quotient of integers of 32 bits, or (negative) zero minus one, as the game's compiler
    /// writes the division it has no instruction for: with inverse a float a little below 1 / d,
    ///     q1 = n * inverse; q2 = (n - q1 * d) * inverse; q = q1 + q2; q + (n - q * d >= d ? 1 : 0)
    /// which is n / d for every n and every d but zero, as long as inverse is not above 1 / d. The
    /// game rounds d up for that, and this recompiler rounds that conversion to nearest: written out,
    /// about one division in 60 million of random numbers came out wrong here (24 for 8), and no longer does.
    bool IsQuotient(u32 id, u32 divisor, bool& negative, u32& number) const {
        u32 a{}, b{};
        if (Operands(id, Op::OpISub, a, b)) {
            negative = true;
        } else if (Operands(id, Op::OpIAdd, a, b)) {
            negative = false;
            if (!DefinedBy(a, Op::OpSelect)) {
                std::swap(a, b);
            }
        } else {
            return false;
        }
        const u32* const correction{DefinedBy(a, Op::OpSelect)};
        u32 remainder{}, limit{}, first{}, second{};
        if (!correction || !Bits(correction[4], negative ? NONE : 1) || !Bits(correction[5], 0) ||
            !Operands(correction[3], Op::OpUGreaterThanEqual, remainder, limit) || limit != divisor ||
            !Operands(b, Op::OpIAdd, first, second)) {
            return false;
        }
        for (u32 order = 0; order < 2; ++order, std::swap(first, second)) {
            u32 d1{}, d2{};
            number = QuotientStep(first, d1);
            if (number == 0 || d1 != divisor || !IsRemainder(remainder, number, divisor, b)) {
                continue;
            }
            const u32 left{QuotientStep(second, d2)};
            if (left != 0 && d2 == divisor && IsRemainder(left, number, divisor, first)) {
                return IsU32(number) && IsU32(divisor);
            }
        }
        return false;
    }

    /// The quotient or the remainder of a division written out, in the arm of a choice taken when
    /// the divisor is not zero: one instruction in its place. Zero: none there
    u32 Division(u32 id, u32 divisor) {
        bool negative{};
        u32 number{}, a{}, b{};
        if (IsQuotient(id, divisor, negative, number) && !negative) {
            return MakeAfter(id, Op::OpUDiv, number, divisor);
        }
        if (Operands(id, Op::OpIAdd, a, b)) {
            for (u32 order = 0; order < 2; ++order, std::swap(a, b)) {
                const u32 quotient{Other(b, Op::OpIMul, divisor)};
                if (quotient != 0 && IsQuotient(quotient, divisor, negative, number) && negative &&
                    number == a) {
                    return MakeAfter(id, Op::OpUMod, number, divisor);
                }
            }
        }
        return 0;
    }

    /// The block an instruction of this function stands in
    u32 BlockOfWord(u32 offset) const {
        const auto it{std::upper_bound(blocks.begin() + static_cast<std::ptrdiff_t>(first_block),
                                       blocks.end(), offset, [](u32 word, const Block& block) {
                                           return word < block.begin;
                                       })};
        return static_cast<u32>(it - blocks.begin()) - 1;
    }

    /// One lane's part of the sum below: the lane, NONE: not one. value, scope and ballot are the
    /// same for every lane; zero: not known yet
    u32 LanePart(u32 id, u32 block, u32& value, u32& scope, u32& ballot) const {
        u32 a{}, b{};
        if (!Operands(id, Op::OpBitwiseAnd, a, b)) {
            return NONE;
        }
        for (u32 order = 0; order < 2; ++order, std::swap(a, b)) {
            const u32* const lane{DefinedBy(b, Op::OpGroupNonUniformBroadcast)};
            u32 number{}, shift{};
            if (!lane || !Value(lane[5], number) || number > 31 || !IsU32(lane[4])) {
                continue;
            }
            u32 mask{WithConstant(Operand(a, Op::OpSNegate), Op::OpBitwiseAnd, 1)};
            if (mask == 0) {
                continue;
            }
            u32 source{}, distance{};
            if (number != 0) {
                if (!Operands(mask, Op::OpShiftRightLogical, source, distance) ||
                    !Value(distance, shift) || shift != number) {
                    continue;
                }
                mask = source;
            }
            if ((value != 0 && value != lane[4]) || (scope != 0 && scope != lane[3]) ||
                (ballot != 0 && ballot != mask) || BlockOfWord(definition[b]) != block) {
                continue;
            }
            value = lane[4];
            scope = lane[3];
            ballot = mask;
            return number;
        }
        return NONE;
    }

    /// The bits of all lanes put together, written as 32 broadcasts of one value, each kept when the
    /// ballot of the same block has its lane: one reduction. Zero: not that
    u32 Reduction(const u32* w, u32 block) {
        u32 value{}, scope{}, ballot{}, seen{}, rest{};
        u32 first{LanePart(w[3], block, value, scope, ballot)};
        rest = w[4];
        if (first != 31) {
            value = scope = ballot = 0;
            first = LanePart(w[4], block, value, scope, ballot);
            rest = w[3];
        }
        if (first != 31) { // (the last one added, so that a sum is looked at once)
            return 0;
        }
        const u32 last{rest};
        seen = 1u << 31;
        for (u32 step = 0; step < 31; ++step) {
            u32 a{}, b{};
            u32 lane{};
            if (step == 30) {
                lane = LanePart(rest, block, value, scope, ballot);
            } else {
                if (!Operands(rest, Op::OpBitwiseOr, a, b)) {
                    return 0;
                }
                lane = LanePart(a, block, value, scope, ballot);
                rest = b;
                if (lane == NONE) {
                    lane = LanePart(b, block, value, scope, ballot);
                    rest = a;
                }
            }
            if (lane == NONE || (seen >> lane & 1)) {
                return 0;
            }
            seen |= 1u << lane;
        }
        const u32* const word{DefinedBy(ballot, Op::OpCompositeExtract)};
        const u32* const lanes{
            word && Words(word[0]) == 5 && word[4] == 0 ? DefinedBy(word[3], Op::OpGroupNonUniformBallot)
                                                        : nullptr};
        if (!lanes || lanes[3] != scope || !DefinedBy(lanes[4], Op::OpConstantTrue) ||
            BlockOfWord(definition[lanes[2]]) != block || BlockOfWord(definition[last]) != block) {
            return 0;
        }
        reduces = true;
        return MakeReductionAfter(last, scope, value);
    }

    bool IsU32(u32 id) const {
        return TypeOf(id) == u32_type;
    }

    u32 Condition(bool value) const {
        return value ? true_value : false_value;
    }

    /// The buffer and the word in it a load of a constant buffer reads: the views of one buffer as
    /// words, pairs and fours have it in common. Zero: not known. component: of a vector
    uint64_t BufferWord(const u32* load, u32 component) const {
        const u32* const chain{DefinedBy(load[3], Op::OpAccessChain)};
        u32 member{}, element{};
        if (!chain || Words(chain[0]) != 6 || !Value(chain[4], member) || member != 0 ||
            !Value(chain[5], element)) {
            return 0;
        }
        const u32* const variable{DefinedBy(chain[3], Op::OpVariable)};
        if (!variable || static_cast<spv::StorageClass>(variable[3]) != spv::StorageClass::Uniform) {
            return 0;
        }
        const u32* const block{DefinedBy(Definition(variable[1])[3], Op::OpTypeStruct)};
        const u32* const array{block ? Definition(block[2]) : nullptr};
        const auto place{places.find(variable[2])};
        if (!array || Opcode(array[0]) != static_cast<u32>(Op::OpTypeArray) || place == places.end() ||
            (place->second & 0xffffff) == 0) {
            return 0;
        }
        const u32* const vector{DefinedBy(array[2], Op::OpTypeVector)};
        const u32 components{vector ? vector[3] : 1};
        const auto stride{strides.find(array[1])};
        if (stride == strides.end() || stride->second != components * 4 || load[1] != array[2] ||
            element >= 1u << 20 || component >= components) {
            return 0;
        }
        return uint64_t{1} << 63 | place->second << 24 | (element * components + component);
    }

    /// The word of a constant buffer this makes, as an instruction before it that dominates it did
    u32 FindBufferWord(const u32* w, u32 block) {
        uint64_t word{};
        if (Opcode(w[0]) == static_cast<u32>(Op::OpLoad)) {
            word = IsU32(w[2]) ? BufferWord(w, 0) : 0;
        } else if (Opcode(w[0]) == static_cast<u32>(Op::OpCompositeExtract) && Words(w[0]) == 5 &&
                   IsU32(w[2])) {
            const u32* const load{DefinedBy(w[3], Op::OpLoad)};
            word = load && LoadIsConstant(load) ? BufferWord(load, w[4]) : 0;
        }
        if (word == 0) {
            return 0;
        }
        auto& found{buffer_words[word]};
        for (const auto& [id, other] : found) {
            if (Dominates(other, block)) {
                return id;
            }
        }
        if (found.size() < 32) {
            found.push_back({w[2], block});
        }
        return 0;
    }

    /// The value of the instruction at w is another one's: that one, zero: it has to be made.
    /// May turn the instruction into a shorter or simpler one
    u32 Simplify(u32* w) {
        const u32 count{Words(w[0])};
        Op op{static_cast<Op>(Opcode(w[0]))};
        const auto same{[&](u32 id) { return TypeOf(id) == w[1] ? id : 0; }};
        const auto constant{[&](u32 value) { return w[1] == u32_type ? Constant(value) : 0; }};
        u32 a{}, b{}, c{};
        const auto become{[&](Op other, u32 x, u32 y) {
            w[0] = Join(other, 5);
            w[3] = x;
            w[4] = y;
            ++counts.simplified;
        }};
        switch (op) {
        case Op::OpPhi: {
            u32 only{};
            for (u32 i = 3; i < count; i += 2) {
                // (a value defined later may still turn out to be another: then the phi stays)
                const u32 value{Canon(w[i])};
                if (value == w[2]) {
                    continue;
                }
                if (only != 0 && only != value) {
                    return 0;
                }
                only = value;
            }
            // It stands for the phi only where it dominates it, as one through a single jump, or one
            // that comes in from every side, does. Undefined values stay with their phi
            return only != 0 && !DefinedBy(only, Op::OpUndef) ? same(only) : 0;
        }
        case Op::OpCopyObject:
            return same(w[3]);
        case Op::OpBitcast: {
            const u32* inner{DefinedBy(w[3], Op::OpBitcast)};
            if (inner && w[3] < decoration.size() && !(decoration[w[3]] & OTHER)) {
                const u32 source{inner[3]};
                w[3] = source;
                ++counts.simplified;
            }
            return same(w[3]);
        }
        case Op::OpCompositeExtract: {
            const u32* const from{Definition(w[3])};
            if (!from || count != 5) {
                return 0;
            }
            if (Opcode(from[0]) == static_cast<u32>(Op::OpCompositeConstruct) ||
                Opcode(from[0]) == static_cast<u32>(Op::OpConstantComposite)) {
                // Every constituent one component: as many as the vector (or structure) has
                const u32* const t{Definition(from[1])};
                const u32 parts{Words(from[0]) - 3};
                if (!t || Opcode(t[0]) != static_cast<u32>(Op::OpTypeVector) || t[3] != parts ||
                    w[4] >= parts) {
                    return 0;
                }
                return same(Canon(from[3 + w[4]]));
            }
            if (Opcode(from[0]) == static_cast<u32>(Op::OpVectorShuffle)) {
                const u32* const first{Definition(TypeOf(from[3]))};
                if (!first || Opcode(first[0]) != static_cast<u32>(Op::OpTypeVector)) {
                    return 0;
                }
                const u32 component{from[5 + w[4]]};
                if (component < first[3]) {
                    w[3] = from[3];
                    w[4] = component;
                } else if (component != NONE) {
                    w[3] = from[4];
                    w[4] = component - first[3];
                } else {
                    return 0;
                }
                ++counts.simplified;
            }
            return 0;
        }
        case Op::OpCompositeConstruct: {
            // Every component of one vector, in order: that vector
            u32 whole{};
            for (u32 i = 3; i < count; ++i) {
                const u32* const part{DefinedBy(w[i], Op::OpCompositeExtract)};
                if (!part || Words(part[0]) != 5 || part[4] != i - 3 || (whole != 0 && part[3] != whole)) {
                    return 0;
                }
                whole = part[3];
            }
            return whole != 0 ? same(whole) : 0;
        }
        case Op::OpSelect:
            if (const u32* const inner{DefinedBy(w[3], Op::OpLogicalNot)}) {
                w[3] = inner[3];
                std::swap(w[4], w[5]);
                ++counts.simplified;
            }
            if (w[4] == w[5]) {
                return same(w[4]);
            }
            if (w[1] == u32_type) {
                for (const Op test : {Op::OpIEqual, Op::OpINotEqual}) {
                    const u32 divisor{WithConstant(w[3], test, 0)};
                    u32& arm{w[test == Op::OpIEqual ? 5 : 4]};
                    if (const u32 value{divisor != 0 ? Division(arm, divisor) : 0}; value != 0) {
                        arm = value;
                        ++counts.simplified;
                    }
                }
            }
            if (DefinedBy(w[3], Op::OpConstantTrue)) {
                return same(w[4]);
            }
            if (DefinedBy(w[3], Op::OpConstantFalse)) {
                return same(w[5]);
            }
            return 0;
        case Op::OpLogicalNot:
            if (const u32* const inner{DefinedBy(w[3], Op::OpLogicalNot)}) {
                return same(inner[3]);
            }
            return 0;
        case Op::OpLogicalAnd:
        case Op::OpLogicalOr: {
            const Op neutral{op == Op::OpLogicalAnd ? Op::OpConstantTrue : Op::OpConstantFalse};
            const Op final{op == Op::OpLogicalAnd ? Op::OpConstantFalse : Op::OpConstantTrue};
            if (w[3] == w[4] || DefinedBy(w[4], neutral) || DefinedBy(w[3], final)) {
                return same(w[3]);
            }
            if (DefinedBy(w[3], neutral) || DefinedBy(w[4], final)) {
                return same(w[4]);
            }
            return 0;
        }
        case Op::OpIEqual:
        case Op::OpINotEqual: {
            // A condition made a number and compared with another
            const bool first{Value(w[3], c)};
            if (first && Value(w[4], b)) {
                return Condition((b == c) == (op == Op::OpIEqual));
            }
            if (!first && !Value(w[4], c)) {
                return 0;
            }
            const u32* const choice{DefinedBy(w[first ? 4 : 3], Op::OpSelect)};
            if (!choice || !Value(choice[4], a) || !Value(choice[5], b)) {
                return 0;
            }
            const bool if_true{(a == c) == (op == Op::OpIEqual)};
            const bool if_false{(b == c) == (op == Op::OpIEqual)};
            if (if_true && !if_false) {
                return same(choice[3]);
            }
            if (!if_true && if_false && TypeOf(choice[3]) == w[1]) {
                w[0] = Join(Op::OpLogicalNot, 4);
                w[3] = choice[3];
                w[4] = Join(Op::OpNop, 1);
                ++counts.simplified;
            }
            return 0;
        }
        case Op::OpUGreaterThan:
        case Op::OpSGreaterThan:
        case Op::OpUGreaterThanEqual:
        case Op::OpSGreaterThanEqual:
        case Op::OpULessThan:
        case Op::OpSLessThan:
        case Op::OpULessThanEqual:
        case Op::OpSLessThanEqual: {
            if (!Value(w[3], a) || !Value(w[4], b)) {
                return 0;
            }
            const auto x{static_cast<int32_t>(a)};
            const auto y{static_cast<int32_t>(b)};
            switch (op) {
            case Op::OpUGreaterThan:
                return Condition(a > b);
            case Op::OpSGreaterThan:
                return Condition(x > y);
            case Op::OpUGreaterThanEqual:
                return Condition(a >= b);
            case Op::OpSGreaterThanEqual:
                return Condition(x >= y);
            case Op::OpULessThan:
                return Condition(a < b);
            case Op::OpSLessThan:
                return Condition(x < y);
            case Op::OpULessThanEqual:
                return Condition(a <= b);
            default:
                return Condition(x <= y);
            }
        }
        case Op::OpNot:
            return Value(w[3], a) ? constant(~a) : 0;
        case Op::OpSNegate:
            return Value(w[3], a) ? constant(0u - a) : 0;
        case Op::OpBitFieldUExtract:
            if (!Value(w[4], b) || !Value(w[5], c) || b > 31 || c > 32 || b + c > 32) {
                return 0;
            }
            if (c == 32) {
                return same(w[3]);
            }
            if (Value(w[3], a)) {
                return constant(c == 0 ? 0 : a >> b & ((1u << c) - 1));
            }
            return 0;
        case Op::OpIAdd:
        case Op::OpISub:
        case Op::OpIMul:
        case Op::OpBitwiseAnd:
        case Op::OpBitwiseOr:
        case Op::OpBitwiseXor:
        case Op::OpShiftLeftLogical:
        case Op::OpShiftRightLogical:
        case Op::OpShiftRightArithmetic:
            break;
        default:
            return 0;
        }
        // Integers of 32 bits with two operands
        const u32* const t{Definition(w[1])};
        if (!t || t[0] != Join(Op::OpTypeInt, 4) || t[2] != 32) {
            return 0;
        }
        bool left{Value(w[3], a)};
        bool right{Value(w[4], b)};
        const bool shift{op == Op::OpShiftLeftLogical || op == Op::OpShiftRightLogical ||
                         op == Op::OpShiftRightArithmetic};
        if (shift && right && b > 31) {
            return 0;
        }
        if (left && right) {
            switch (op) {
            case Op::OpIAdd:
                return constant(a + b);
            case Op::OpISub:
                return constant(a - b);
            case Op::OpIMul:
                return constant(a * b);
            case Op::OpBitwiseAnd:
                return constant(a & b);
            case Op::OpBitwiseOr:
                return constant(a | b);
            case Op::OpBitwiseXor:
                return constant(a ^ b);
            case Op::OpShiftLeftLogical:
                return constant(a << b);
            case Op::OpShiftRightLogical:
                return constant(a >> b);
            default:
                return constant(static_cast<u32>(static_cast<int32_t>(a) >> b));
            }
        }
        if (left && !shift && op != Op::OpISub) { // the constant second
            std::swap(w[3], w[4]);
            std::swap(a, b);
            std::swap(left, right);
        }
        if (!right) {
            if (w[3] == w[4]) {
                switch (op) {
                case Op::OpBitwiseAnd:
                case Op::OpBitwiseOr:
                    return same(w[3]);
                case Op::OpBitwiseXor:
                case Op::OpISub:
                    return constant(0);
                default:
                    break;
                }
            }
            if (w[1] != u32_type) {
                return 0;
            }
            if (op == Op::OpISub) {
                // A distance to the value itself with its low bits off (an address and the start of
                // the buffer bound for it): value + rest - (value & mask) is rest + (value & ~mask),
                // and the last does not change from one access to the next
                const u32* const start{DefinedBy(w[4], Op::OpBitwiseAnd)};
                if (!start || !Value(start[4], b) || !IsU32(start[3])) {
                    return 0;
                }
                const u32 value{start[3]};
                if (w[3] == value) {
                    become(Op::OpBitwiseAnd, value, Constant(~b));
                    return 0;
                }
                const u32* const sum{DefinedBy(w[3], Op::OpIAdd)};
                if (sum && (sum[3] == value || sum[4] == value)) {
                    const u32 rest{sum[3] == value ? sum[4] : sum[3]};
                    if (IsU32(rest)) {
                        become(Op::OpIAdd, rest,
                               MakeAfter(w[4], Op::OpBitwiseAnd, value, Constant(~b)));
                    }
                }
                return 0;
            }
            if (op == Op::OpIAdd) {
                u32 rest{};
                if (const u32 product{JoinProduct(w, rest)}; product != 0) {
                    if (rest == 0) {
                        return product;
                    }
                    become(op, rest, product);
                } else if (const u32* const negated{DefinedBy(w[4], Op::OpSNegate)}) {
                    become(Op::OpISub, w[3], negated[3]);
                } else if (const u32* const first{DefinedBy(w[3], Op::OpSNegate)}) {
                    become(Op::OpISub, w[4], first[3]);
                }
            }
            return 0;
        }
        if (b == 0) {
            return op == Op::OpBitwiseAnd || op == Op::OpIMul ? constant(0) : same(w[3]);
        }
        if (op == Op::OpIMul && b == 1) {
            return same(w[3]);
        }
        if (op == Op::OpBitwiseAnd && b == NONE) {
            return same(w[3]);
        }
        if (op == Op::OpBitwiseOr && b == NONE) {
            return constant(NONE);
        }
        if (op == Op::OpISub && w[1] == u32_type && IsU32(w[3])) {
            become(Op::OpIAdd, w[3], Constant(0u - b));
            b = 0u - b;
            op = Op::OpIAdd;
        }
        // An operation with a constant on the result of the same with another; a mask whose bits a
        // shift throws away
        const u32* const inner{Definition(w[3])};
        if (!inner || Words(inner[0]) != 5 || !IsU32(w[3]) || !IsU32(inner[3]) || w[1] != u32_type ||
            !Value(inner[4], c)) {
            return 0;
        }
        const Op inner_op{static_cast<Op>(Opcode(inner[0]))};
        if (op == Op::OpIMul && inner_op == op) {
            become(op, inner[3], Constant(b * c));
            return 0;
        }
        if (op == inner_op && (op == Op::OpShiftLeftLogical || op == Op::OpShiftRightLogical) &&
            b + c < 32) {
            become(op, inner[3], Constant(b + c));
            return 0;
        }
        if (op == Op::OpBitwiseAnd && inner_op == op) {
            become(op, inner[3], Constant(b & c));
            return (b & c) == 0 ? constant(0) : 0;
        }
        if (op == Op::OpIAdd && inner_op == op) {
            if (b + c == 0) {
                return same(inner[3]);
            }
            become(op, inner[3], Constant(b + c));
            return 0;
        }
        if (inner_op == Op::OpBitwiseAnd) {
            if ((op == Op::OpShiftRightLogical && (c >> b) == NONE >> b) ||
                (op == Op::OpShiftLeftLogical && (c << b) == NONE << b)) {
                become(op, inner[3], w[4]);
            }
        }
        return 0;
    }

    /// Nothing can write the memory this load reads while the program runs
    bool LoadIsConstant(const u32* w) const {
        if (Words(w[0]) > 4) { // (memory operands: volatile, or for other memory)
            return false;
        }
        u32 root{w[3]};
        for (u32 depth = 0; depth < 8; ++depth) {
            const u32* const d{Definition(root)};
            if (!d) {
                return false;
            }
            const Op op{static_cast<Op>(Opcode(d[0]))};
            if (op == Op::OpAccessChain || op == Op::OpInBoundsAccessChain) {
                root = d[3];
                continue;
            }
            if (op != Op::OpVariable || (decoration[root] & CHANGES)) {
                return false;
            }
            switch (static_cast<spv::StorageClass>(d[3])) {
            case spv::StorageClass::Uniform: {
                // (a buffer block is storage memory in the dress of a constant buffer)
                u32 pointee{Definition(d[1])[3]};
                for (const u32* p{Definition(pointee)};
                     p && (Opcode(p[0]) == static_cast<u32>(Op::OpTypeArray) ||
                           Opcode(p[0]) == static_cast<u32>(Op::OpTypeRuntimeArray));
                     p = Definition(pointee)) {
                    pointee = p[2];
                }
                return !(decoration[pointee] & CHANGES);
            }
            case spv::StorageClass::UniformConstant:
            case spv::StorageClass::Input:
            case spv::StorageClass::PushConstant:
                return true;
            default:
                return false;
            }
        }
        return false;
    }

    struct Entry {
        u32 offset;
        u32 block;
        u32 hash;
        u32 next;
    };

    /// An instruction with the same value that dominates this one; otherwise this one is noted
    u32 Find(const u32* w, u32 block) {
        const u32 count{Words(w[0])};
        const bool phi{Opcode(w[0]) == static_cast<u32>(Op::OpPhi)};
        const u8 contraction{static_cast<u8>(decoration[w[2]] & NO_CONTRACTION)};
        uint64_t hash{(uint64_t{w[0]} << 32 | w[1]) * 0x9E3779B97F4A7C15ull + contraction +
                      (phi ? uint64_t{block} << 8 : 0)};
        for (u32 i = 3; i < count; ++i) {
            hash = (hash ^ w[i]) * 0xff51afd7ed558ccdull;
            hash ^= hash >> 32;
        }
        const u32 low{static_cast<u32>(hash)};
        u32& head{heads[low & (heads.size() - 1)]};
        // (a value made again and again in blocks beside each other leaves a chain of them)
        u32 steps{};
        for (u32 at = head; at != NONE && steps < 32; at = entries[at].next, ++steps) {
            const Entry& entry{entries[at]};
            if (entry.hash != low) {
                continue;
            }
            const u32* const other{&code[entry.offset]};
            if (other[0] == w[0] && other[1] == w[1] && std::equal(w + 3, w + count, other + 3) &&
                (decoration[other[2]] & NO_CONTRACTION) == contraction &&
                (phi ? entry.block == block : Dominates(entry.block, block))) {
                return other[2];
            }
        }
        entries.push_back({static_cast<u32>(w - code.data()), block, low, head});
        head = static_cast<u32>(entries.size() - 1);
        return 0;
    }

    void NumberValues() {
        for (u32 index = static_cast<u32>(first_block); index < blocks.size(); ++index) {
            for (u32 offset = blocks[index].begin; offset < blocks[index].end;
                 offset += Words(code[offset])) {
                u32* const w{&code[offset]};
                const u32 op{Opcode(w[0])};
                const OpInfo info{InfoOf(op)};
                const bool phi{op == static_cast<u32>(Op::OpPhi)};
                if (!phi) { // (a phi's values come from later blocks too: renamed when it is written)
                    ForEachValue(w, [&](u32& id) { id = Canon(id); });
                }
                if (op == static_cast<u32>(Op::OpBranchConditional) && Words(w[0]) == 4) {
                    if (const u32* const inner{DefinedBy(w[1], Op::OpLogicalNot)}) {
                        w[1] = inner[3];
                        std::swap(w[2], w[3]);
                    }
                }
                if (!(info.flags & OpInfo::RESULT) || (decoration[w[2]] & OTHER)) {
                    continue;
                }
                const bool pure{(info.flags & OpInfo::PURE) ||
                                (op == static_cast<u32>(Op::OpExtInst) && w[3] == glsl &&
                                 ExtendedIsPure(w[4])) ||
                                (op == static_cast<u32>(Op::OpLoad) && LoadIsConstant(w))};
                if (!pure && !phi) {
                    continue;
                }
                if (const u32 value{Simplify(w)}; value != 0 && value != w[2]) {
                    canon[w[2]] = value;
                    ++counts.simplified;
                    continue;
                }
                if (phi) { // the same choice made twice in one block
                    ForEachValue(w, [&](u32& id) { id = Canon(id); });
                    if (const u32 value{Find(w, index)}; value != 0) {
                        canon[w[2]] = value;
                        ++counts.merged;
                    }
                    continue;
                }
                if (InfoOf(Opcode(w[0])).flags & OpInfo::COMMUTATIVE) {
                    // One order for both of its places: a constant second, else the later one first
                    u32 value{};
                    const bool first{Value(w[3], value)};
                    const bool second{Value(w[4], value)};
                    if (first != second ? first : w[3] < w[4]) {
                        std::swap(w[3], w[4]);
                    }
                }
                u32 value{};
                if (narrow_subgroups && Opcode(w[0]) == static_cast<u32>(Op::OpBitwiseOr) &&
                    w[1] == u32_type) {
                    value = Reduction(w, index);
                }
                if (value == 0) {
                    value = FindBufferWord(w, index);
                }
                if (value == 0) {
                    value = Find(w, index);
                }
                if (value != 0) {
                    canon[w[2]] = value;
                    ++counts.merged;
                }
            }
        }
    }

    void JoinBlocks() {
        for (size_t index = first_block; index < blocks.size(); ++index) {
            Block& block{blocks[index]};
            if (block.merge || code[block.terminator] != Join(Op::OpBranch, 2)) {
                continue;
            }
            const u32 next{block_of[code[block.terminator + 1]]};
            Block& other{blocks[next]};
            // A block no jump reaches keeps its own; the first block has no jump to it
            if (other.predecessors != 1 || other.target || next == index || block.order == NONE ||
                next == first_block) {
                continue;
            }
            // A phi that stayed (of an undefined value) has to begin its block
            bool phis{};
            for (u32 offset = other.begin; Opcode(code[offset]) == static_cast<u32>(Op::OpPhi);
                 offset += Words(code[offset])) {
                phis |= canon[code[offset + 2]] == code[offset + 2];
            }
            if (phis) {
                continue;
            }
            block.joined = next;
            other.absorbed = true;
            ++counts.blocks;
        }
    }

    /// The block whose jumps are those of the one with this label, once blocks are joined
    u32 LabelOf(u32 label) {
        const u32 index{block_of[label]};
        return index == NONE ? label : renamed_label[index];
    }

    void MarkLive() {
        live.assign(canon.size() + made.size(), 0);
        work.clear();
        const auto use{[&](u32& id) {
            const u32 value{Canon(id)};
            if (value < live.size() && !live[value]) {
                live[value] = 1;
                if (value >= definition.size() ? made[value - definition.size()].after != 0
                                               : definition[value] >= functions) {
                    work.push_back(value);
                }
            }
        }};
        for (const Block& block : blocks) {
            for (u32 offset = block.begin; offset < block.end; offset += Words(code[offset])) {
                u32* const w{&code[offset]};
                if (!CanRemove(w)) {
                    ForEachValue(w, use);
                }
            }
        }
        while (!work.empty()) {
            const u32 id{work.back()};
            work.pop_back();
            if (id >= definition.size()) {
                ForEachValue(made[id - definition.size()].words.data(), use);
                continue;
            }
            u32* const w{&code[definition[id]]};
            if (CanRemove(w)) { // (the others were seen above)
                ForEachValue(w, use);
            }
        }
    }

    bool CanRemove(const u32* w) const {
        const u32 op{Opcode(w[0])};
        if (InfoOf(op).flags & OpInfo::REMOVABLE) {
            return op != static_cast<u32>(Op::OpLoad) || Words(w[0]) == 4;
        }
        return op == static_cast<u32>(Op::OpExtInst) && w[3] == glsl && ExtendedIsPure(w[4]);
    }

    bool Removed(const u32* w) const {
        return canon[w[2]] != w[2] || (!live[w[2]] && CanRemove(w));
    }

    void WriteMadeAfter(u32 id) {
        const auto it{made_after.find(id)};
        if (it == made_after.end()) {
            return;
        }
        for (u32 at = it->second; at != NONE; at = made[at].next) {
            auto& words{made[at].words};
            if (live[words[2]]) {
                ForEachValue(words.data(), [&](u32& value) { value = Canon(value); });
                out.insert(out.end(), words.begin(), words.begin() + Words(words[0]));
            }
            WriteMadeAfter(words[2]);
        }
    }

    void WriteBlock(u32 index) {
        const Block& block{blocks[index]};
        for (u32 offset = block.begin; offset < block.end; offset += Words(code[offset])) {
            u32* const w{&code[offset]};
            const u32 op{Opcode(w[0])};
            if (op == static_cast<u32>(Op::OpNop)) {
                continue;
            }
            const bool result{(InfoOf(op).flags & OpInfo::RESULT) != 0};
            if (result && Removed(w)) {
                if (canon[w[2]] == w[2]) {
                    ++counts.dead;
                }
                WriteMadeAfter(w[2]);
                continue;
            }
            if (offset == block.terminator && block.joined != NONE) {
                return;
            }
            const size_t at{out.size()};
            out.insert(out.end(), w, w + Words(w[0]));
            ForEachValue(&out[at], [&](u32& id) { id = Canon(id); });
            if (op == static_cast<u32>(Op::OpPhi)) {
                for (u32 i = 4; i < Words(w[0]); i += 2) {
                    out[at + i] = LabelOf(w[i]);
                }
            }
            if (result) {
                WriteMadeAfter(w[2]);
            }
        }
    }

    void Write() {
        // A joined block's jumps come from the block it joined
        renamed_label.resize(blocks.size());
        for (size_t index = 0; index < blocks.size(); ++index) {
            if (blocks[index].absorbed) {
                continue;
            }
            for (u32 part = static_cast<u32>(index); part != NONE; part = blocks[part].joined) {
                renamed_label[part] = blocks[index].label;
            }
        }
        out.reserve(code.size() + made.size() * 5);
        out.insert(out.end(), code.begin(), code.begin() + HEADER_WORDS);
        out[3] = static_cast<u32>(definition.size() + made.size());
        if (reduces) {
            // (a second declaration of a capability is allowed)
            out.insert(out.end(), {Join(Op::OpCapability, 2),
                                   static_cast<u32>(spv::Capability::GroupNonUniformArithmetic)});
        }
        for (size_t offset = HEADER_WORDS; offset < functions; offset += Words(code[offset])) {
            const u32* const w{&code[offset]};
            const Op op{static_cast<Op>(Opcode(w[0]))};
            if (op == Op::OpDecorate || op == Op::OpDecorateId || op == Op::OpDecorateString ||
                op == Op::OpName) {
                const u32 made{definition[w[1]]};
                if (made >= functions && (InfoOf(Opcode(code[made])).flags & OpInfo::RESULT) &&
                    Removed(&code[made])) {
                    continue;
                }
                if (op == Op::OpName && block_of[w[1]] != NONE && blocks[block_of[w[1]]].absorbed) {
                    continue;
                }
            }
            out.insert(out.end(), w, w + Words(w[0]));
        }
        for (const Made& value : made) {
            if (value.after == 0 && live[value.words[2]]) {
                out.insert(out.end(), value.words.begin(), value.words.begin() + 4);
            }
        }
        size_t offset{functions};
        for (const auto& [begin, end] : function_ranges) {
            // The function's head up to its first label, or up to its end when it has no body
            while (Opcode(code[offset]) == static_cast<u32>(Op::OpFunction) ||
                   Opcode(code[offset]) == static_cast<u32>(Op::OpFunctionParameter)) {
                const u32 words{Words(code[offset])};
                out.insert(out.end(), &code[offset], &code[offset] + words);
                offset += words;
            }
            for (u32 index = begin; index < end; ++index) {
                offset = blocks[index].end;
                if (blocks[index].absorbed) {
                    continue;
                }
                out.push_back(Join(Op::OpLabel, 2));
                out.push_back(blocks[index].label);
                for (u32 part = index; part != NONE; part = blocks[part].joined) {
                    WriteBlock(part);
                }
            }
            out.push_back(Join(Op::OpFunctionEnd, 1));
            ++offset;
        }
    }

    /// An instruction this adds: a constant of type u32 (after: zero), or an operation on such values
    struct Made {
        std::array<u32, 6> words{};
        u32 after{};
        u32 next{NONE}; ///< the one after it that follows the same instruction
    };

    static constexpr u8 NO_CONTRACTION = 1;
    static constexpr u8 OTHER = 2;
    static constexpr u8 CHANGES = 4; ///< memory that may change while the program runs

    std::vector<u32>& code;
    bool narrow_subgroups;
    std::vector<u32> out;
    size_t functions{};    ///< where the first function begins
    size_t instructions{}; ///< in functions
    u32 glsl{};
    u32 u32_type{};
    // By ID
    ScratchVector<u32> type;
    ScratchVector<u32> definition; ///< the word its instruction begins at, zero: none noted
    ScratchVector<u8> decoration;
    ScratchVector<u32> canon;
    ScratchVector<u32> block_of; ///< of a label
    ScratchVector<u8> live;

    ScratchUnorderedMap<u32, u32> constants; ///< of type u32
    ScratchUnorderedMap<u32, u32> strides;     ///< of array types, in bytes
    ScratchUnorderedMap<u32, uint64_t> places; ///< of variables: their set and binding
    /// The IDs that have a word of a constant buffer, and their blocks
    ScratchUnorderedMap<uint64_t, ScratchVector<std::pair<u32, u32>>> buffer_words;
    u32 true_value{};
    u32 false_value{};
    bool reduces{}; ///< a subgroup reduction was made
    ScratchDeque<Made> made; ///< the values past the module's own IDs
    ScratchUnorderedMap<u32, u32> made_after; ///< by the ID they follow, the first of them
    ScratchVector<Block> blocks;
    ScratchVector<std::pair<u32, u32>> function_ranges;
    size_t first_block{}; ///< of the function at hand
    ScratchVector<u32> successors;
    ScratchVector<u32> post_order;
    ScratchVector<u32> next_number;
    ScratchVector<std::pair<u32, u32>> stack;
    ScratchVector<u32> renamed_label;
    ScratchVector<u32> work;
    ScratchVector<u32> heads;
    ScratchVector<Entry> entries;
    CompactStats counts{};
};
} // Anonymous namespace

CompactStats CompactSpirv(std::vector<uint32_t>& code, bool narrow_subgroups) {
    return Compactor{code, narrow_subgroups}.Run();
}

} // namespace Shader::Backend::SPIRV
