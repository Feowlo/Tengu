// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "shader_recompiler/backend/spirv/spirv_interp.h"

#include <algorithm>
#include <array>
#include <bit>
#include <queue>
#include <unordered_map>

#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp>

#include "shader_recompiler/backend/spirv/spirv_interp_ops.h"

namespace Shader::Backend::SPIRV {
namespace {

using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using Op = InterpOp;

// An operand before the registers are given out: NONE, a constant (its place in the table) or a part of a variable
constexpr u32 NONE = 0xffffffffu;
constexpr u32 CONSTANT = 0x80000000u;
constexpr u32 Part(u32 variable, u32 part) {
    return variable << 2 | part;
}

// The variables that hold the inputs, in the registers main() of the program on the GPU puts them
enum Input : u32 {
    LocalId,
    WorkgroupId = 3,
    NumWorkgroups = 6,
    LaneId = 9,
    InputCount,
    LtMask = InputCount, // (no register: made where it is read)
};

struct Type {
    spv::Op op{};
    u32 bits{};     // of a component
    u32 parts{};    // components of a value (1-4), 0: not a value
    u32 element{};  // of an array or a vector; a pointer's target; a struct's only member
    u32 length{};   // of an array: the constant's value (0: runtime)
    u32 stride{};   // of an array, in bytes
    u32 members{};
    u32 storage{};
};

// What an id stands for in the function
struct Value {
    std::array<u32, 4> part{NONE, NONE, NONE, NONE};
    u32 parts{};
    // A pointer: of what class, which buffer or variable, the index in units of the parts read there
    u32 storage{NONE};
    u32 object{};
    u32 index{NONE};
};

struct Object {  // An OpVariable
    u32 storage{NONE};
    u32 type{};
    u32 slot{};      // ubo[slot], ssbo[slot]
    u32 variable{};  // of a private one
    u32 input{NONE};
    u32 initializer{};
};

struct Variable {
    u32 parts{1};
    u32 start{~0u};
    u32 end{};
    u32 reg{NONE};
};

struct Operation {
    Op op{};
    u32 x{};
    u32 dst{NONE};
    std::array<u32, 4> src{NONE, NONE, NONE, NONE};
    u32 imm{};
    u32 to{};       // Branch: the block (index) where true, Jump: where to
    u32 to_other{}; // Branch: where false
};

struct Block {
    u32 label{};
    u32 first{};
    u32 last{};      // one past
    u32 place{};     // of its first operation in the finished list
    std::vector<u32> next;
};

struct Phi {
    u32 variable{};
    u32 parts{};
    u32 block{};
    std::vector<std::pair<u32, u32>> from; // value, its block's label
};

class Builder {
public:
    explicit Builder(std::span<const u32> code_) : code{code_} {}

    InterpProgram Run() {
        if (code.size() < 5 || code[0] != spv::MagicNumber || code[3] > 1u << 20) {
            Refuse("no module", 0);
        } else {
            const u32 bound = code[3];
            types.resize(bound);
            values.resize(bound);
            objects.resize(bound);
            constant_value.resize(bound);
            block_of.assign(bound, NONE);
            Declarations();
            if (!out.why) {
                Blocks();
            }
            if (!out.why) {
                Body();
            }
            if (!out.why) {
                Copies();
            }
            if (!out.why) {
                Registers();
            }
            if (!out.why) {
                Write();
            }
        }
        if (out.why) {
            out.words.clear();
        }
        return std::move(out);
    }

private:
    void Refuse(const char* why, u32 detail) {
        if (!out.why) {
            out.why = why;
            out.why_detail = detail;
        }
    }

    u32 Constant(u32 value) {
        const auto [it, fresh] = constant_places.try_emplace(value, static_cast<u32>(constants.size()));
        if (fresh) {
            constants.push_back(value);
        }
        return CONSTANT | it->second;
    }

    bool IsConstant(u32 operand) const {
        return operand != NONE && (operand & CONSTANT) != 0;
    }

    u32 ConstantOf(u32 operand) const {
        return constants[operand & ~CONSTANT];
    }

    u32 NewVariable(u32 parts) {
        variables.push_back({.parts = parts});
        return static_cast<u32>(variables.size() - 1);
    }

    // ---- What stands before the function: types, constants, variables, decorations ----
    void Declarations() {
        std::unordered_map<u32, u32> binding;
        std::unordered_map<u32, u32> set;
        std::unordered_map<u32, u32> builtin;
        std::unordered_map<u32, u32> stride;
        std::unordered_map<u32, u32> offset;
        variables.resize(InputCount);
        for (at = 5; at < code.size();) {
            const u32 count = code[at] >> 16;
            const auto op = static_cast<spv::Op>(code[at] & 0xffff);
            if (count == 0 || at + count > code.size()) {
                return Refuse("a broken module", static_cast<u32>(at));
            }
            const auto w = code.subspan(at, count);
            if (op == spv::OpFunction) {
                break;
            }
            switch (op) {
            case spv::OpEntryPoint:
                if (w[1] != spv::ExecutionModelGLCompute) {
                    return Refuse("not a compute program", w[1]);
                }
                break;
            case spv::OpExecutionMode:
                if (w[2] == spv::ExecutionModeLocalSize) {
                    size = {w[3], w[4], w[5]};
                }
                break;
            case spv::OpExecutionModeId:
                return Refuse("a workgroup's size by constants", 0);
            case spv::OpDecorate:
                if (count >= 4) {
                    (w[2] == spv::DecorationBinding         ? binding
                     : w[2] == spv::DecorationDescriptorSet ? set
                     : w[2] == spv::DecorationBuiltIn       ? builtin
                     : w[2] == spv::DecorationArrayStride   ? stride
                                                            : ignored)[w[1]] = w[3];
                }
                break;
            case spv::OpMemberDecorate:
                if (count == 5 && w[3] == spv::DecorationOffset && w[2] == 0) {
                    offset[w[1]] = w[4];
                }
                break;
            case spv::OpTypeBool:
                types[w[1]] = {.op = op, .bits = 32, .parts = 1};
                break;
            case spv::OpTypeInt:
            case spv::OpTypeFloat:
                types[w[1]] = {.op = op, .bits = w[2], .parts = 1};
                break;
            case spv::OpTypeVector:
                types[w[1]] = {.op = op, .bits = types[w[2]].bits, .parts = w[3], .element = w[2]};
                break;
            case spv::OpTypeArray:
                types[w[1]] = {.op = op, .element = w[2], .length = constant_value[w[3]], .stride = stride[w[1]]};
                break;
            case spv::OpTypeRuntimeArray:
                types[w[1]] = {.op = op, .element = w[2], .stride = stride[w[1]]};
                break;
            case spv::OpTypeStruct: {
                // Of two values (what a carrying addition gives) or one array or value (a buffer)
                Type type{.op = op, .members = count - 2};
                type.element = count > 2 ? w[2] : 0;
                if (count == 4 && types[w[2]].parts == 1 && types[w[3]].parts == 1) {
                    type.bits = types[w[2]].bits;
                    type.parts = 2;
                }
                if (offset.contains(w[1]) && offset[w[1]] != 0) {
                    type.members = 0;
                }
                types[w[1]] = type;
                break;
            }
            case spv::OpTypePointer:
                types[w[1]] = {.op = op, .element = w[3], .storage = w[2]};
                break;
            case spv::OpConstantTrue:
            case spv::OpConstantFalse:
                values[w[2]] = {.part = {Constant(op == spv::OpConstantTrue ? 1 : 0)}, .parts = 1};
                break;
            case spv::OpConstant:
                constant_value[w[2]] = w[3];
                if (types[w[1]].bits == 32) {
                    values[w[2]] = {.part = {Constant(w[3])}, .parts = 1};
                }
                break;
            case spv::OpConstantNull:
            case spv::OpUndef:
                Zero(w[2], w[1]);
                break;
            case spv::OpConstantComposite: {
                Value value;
                for (u32 k = 3; k < count && types[w[1]].op == spv::OpTypeVector; k++) {
                    value.part[k - 3] = values[w[k]].part[0];
                }
                value.parts = types[w[1]].parts;
                values[w[2]] = value;
                break;
            }
            case spv::OpVariable: {
                Object object{.storage = w[3], .type = types[w[1]].element,
                              .initializer = count > 4 ? w[4] : 0};
                if (w[3] == spv::StorageClassInput) {
                    object.input = InputVariable(builtin.contains(w[2]) ? builtin[w[2]] : NONE);
                }
                objects[w[2]] = object;
                variable_ids.push_back(w[2]);
                break;
            }
            case spv::OpExtInstImport:
                glsl = w[1];
                break;
            default:
                break;
            }
            at += count;
        }
        if (size[0] * size[1] * size[2] != InterpLanes) {
            return Refuse("workgroups of another size", size[0] * size[1] * size[2]);
        }
        // The buffers, numbered by their bindings: several variables may be one buffer read in other units
        for (const u32 id : variable_ids) {
            Object& object = objects[id];
            const bool uniform = object.storage == spv::StorageClassUniform;
            if ((!uniform && object.storage != spv::StorageClassStorageBuffer) || !Buffer(object)) {
                continue;
            }
            if (set[id] != 0) {
                object.storage = NONE;
                continue;
            }
            auto& list = uniform ? out.uniforms : out.storages;
            const auto found = std::ranges::find(list, binding[id]);
            object.slot = static_cast<u32>(found - list.begin());
            if (found == list.end()) {
                list.push_back(binding[id]);
            }
        }
        for (const u32 id : variable_ids) {
            if (objects[id].storage == spv::StorageClassWorkgroup && Buffer(objects[id])) {
                const Type& array = types[types[objects[id].type].element];
                out.shared_words = (std::max)(out.shared_words, array.length * array.stride / 4);
            }
        }
        if (out.uniforms.size() > InterpMaxUniforms || out.storages.size() > InterpMaxStorages) {
            Refuse("too many buffers", static_cast<u32>(out.uniforms.size() << 16 | out.storages.size()));
        }
    }

    // A struct of one array of 32-bit values or vectors of them without gaps; else its use is refused
    bool Buffer(Object& object) {
        const Type& block = types[object.type];
        const Type& array = types[block.element];
        const bool good = block.op == spv::OpTypeStruct && block.members == 1 &&
                          (array.op == spv::OpTypeArray || array.op == spv::OpTypeRuntimeArray) &&
                          types[array.element].bits == 32 && types[array.element].parts != 3 &&
                          array.stride == types[array.element].parts * 4;
        if (!good) {
            object.storage = NONE;
        }
        return good;
    }

    static u32 InputVariable(u32 builtin) {
        switch (builtin) {
        case spv::BuiltInLocalInvocationId:
            return LocalId;
        case spv::BuiltInWorkgroupId:
            return WorkgroupId;
        case spv::BuiltInNumWorkgroups:
            return NumWorkgroups;
        case spv::BuiltInSubgroupLocalInvocationId:
            return LaneId;
        case spv::BuiltInSubgroupLtMask:
            return LtMask;
        default:
            return NONE;
        }
    }

    void Zero(u32 id, u32 type) {
        Value value{.parts = types[type].parts};
        value.part.fill(Constant(0));
        if (types[type].bits == 32 && value.parts <= 4) {
            values[id] = value;
        }
    }

    // ---- The blocks and their order ----
    void Blocks() {
        u32 functions = 0;
        for (size_t k = at; k < code.size(); k += code[k] >> 16) {
            const u32 count = code[k] >> 16;
            if (count == 0 || k + count > code.size()) {
                return Refuse("a broken module", static_cast<u32>(k));
            }
            switch (static_cast<spv::Op>(code[k] & 0xffff)) {
            case spv::OpFunction:
                functions++;
                break;
            case spv::OpLabel:
                block_of[code[k + 1]] = static_cast<u32>(blocks.size());
                blocks.push_back({.label = code[k + 1]});
                break;
            default:
                break;
            }
        }
        if (functions != 1) {
            Refuse("several functions", functions);
        }
    }

    u32 BlockOf(u32 label) {
        if (label >= block_of.size() || block_of[label] == NONE) {
            Refuse("a jump to nothing", label);
            return 0;
        }
        return block_of[label];
    }

    // ---- The function's instructions ----
    u32 Scalar(u32 id, u32 part = 0) {
        const Value& value = values[id];
        if (part >= value.parts || value.part[part] == NONE) {
            Refuse("a value this does not know", id);
            return Constant(0);
        }
        return value.part[part];
    }

    void Emit(const Operation& operation) {
        operations.push_back(operation);
    }

    // An operation for each component
    void Each(Op op, std::span<const u32> w, std::initializer_list<u32> sources, bool scalar_first = false) {
        const u32 parts = types[w[1]].parts;
        if (parts == 0 || parts > 4 || types[w[1]].bits != 32) {
            return Refuse("a result this does not know", w[0] & 0xffff);
        }
        Value result{.parts = parts};
        for (u32 part = 0; part < parts; part++) {
            const u32 variable = NewVariable(1);
            Operation operation{.op = op, .dst = variable};
            u32 k = 0;
            for (const u32 id : sources) {
                operation.src[k] = Scalar(id, scalar_first && k == 0 && values[id].parts == 1 ? 0 : part);
                k++;
            }
            Emit(operation);
            result.part[part] = Part(variable, 0);
        }
        values[w[2]] = result;
    }

    u32 One(Op op, std::initializer_list<u32> sources, u32 x = 0, u32 imm = 0) {
        const u32 variable = NewVariable(1);
        Operation operation{.op = op, .x = x, .dst = variable, .imm = imm};
        std::ranges::copy(sources, operation.src.begin());
        Emit(operation);
        return Part(variable, 0);
    }

    void Body() {
        // Private variables live through the whole program
        for (const u32 id : variable_ids) {
            Private(id, 0);
        }
        u32 block = NONE;
        for (; at < code.size() && !out.why;) {
            const u32 count = code[at] >> 16;
            const auto op = static_cast<spv::Op>(code[at] & 0xffff);
            const auto w = code.subspan(at, count);
            at += count;
            if (op == spv::OpLabel) {
                block = block == NONE ? 0 : block + 1;
                blocks[block].first = static_cast<u32>(operations.size());
                if (block == 0) {
                    for (const Operation& start : starts) {
                        Emit(start);
                    }
                }
                continue;
            }
            if (block == NONE || op == spv::OpFunctionEnd) {
                continue;
            }
            Instruction(op, w, block);
            blocks[block].last = static_cast<u32>(operations.size());
        }
    }

    void Private(u32 id, u32 in_function) {
        Object& object = objects[id];
        if (object.storage != spv::StorageClassPrivate && object.storage != spv::StorageClassFunction) {
            return;
        }
        const Type& type = types[object.type];
        if (type.op == spv::OpTypeArray) {
            // One such array: what the game's program calls its local memory, a struct of a word each
            const Type& element = types[type.element];
            const bool word = element.bits == 32 && element.parts == 1;
            const bool boxed = element.op == spv::OpTypeStruct && element.members == 1 &&
                               types[element.element].bits == 32 && types[element.element].parts == 1;
            if ((!word && !boxed) || out.local_words != 0 || object.initializer != 0) {
                object.storage = NONE;
                return;
            }
            out.local_words = type.length;
            return;
        }
        if (type.bits != 32 || type.parts == 0 || type.parts > 4) {
            object.storage = NONE;
            return;
        }
        object.variable = NewVariable(type.parts);
        whole.push_back(object.variable);
        for (u32 part = 0; part < type.parts; part++) {
            const Operation start{.op = Op::Mov, .x = part, .dst = object.variable,
                                  .src = {object.initializer ? Scalar(object.initializer, part) : Constant(0)}};
            if (in_function) {
                Emit(start);
            } else {
                starts.push_back(start);
            }
        }
    }

    void Instruction(spv::Op op, std::span<const u32> w, u32 block) {
        switch (op) {
        case spv::OpNop:
        case spv::OpLine:
        case spv::OpNoLine:
            return;
        case spv::OpUndef:
            return Zero(w[2], w[1]);
        case spv::OpVariable:
            objects[w[2]] = {.storage = w[3], .type = types[w[1]].element, .initializer = w.size() > 4 ? w[4] : 0};
            return Private(w[2], 1);
        case spv::OpAccessChain:
        case spv::OpInBoundsAccessChain:
            return Chain(w);
        case spv::OpLoad:
            return Load(w);
        case spv::OpStore:
            return Store(w);
        case spv::OpCopyObject:
            values[w[2]] = values[w[3]];
            return;
        case spv::OpBitcast:
            if (types[w[1]].parts != values[w[3]].parts || types[w[1]].bits != 32 || values[w[3]].storage != NONE) {
                return Refuse("a bitcast to other parts", w[3]);
            }
            values[w[2]] = values[w[3]];
            return;
        case spv::OpCompositeConstruct: {
            Value value;
            for (size_t k = 3; k < w.size(); k++) {
                for (u32 part = 0; part < (std::max)(values[w[k]].parts, 1u); part++) {
                    if (value.parts == 4) {
                        return Refuse("a composite of more than four parts", w[2]);
                    }
                    value.part[value.parts++] = Scalar(w[k], part);
                }
            }
            values[w[2]] = value;
            return;
        }
        case spv::OpCompositeExtract:
            if (w.size() != 5) {
                return Refuse("a part of a part", w[3]);
            }
            values[w[2]] = {.part = {Scalar(w[3], w[4])}, .parts = 1};
            return;
        case spv::OpCompositeInsert: {
            if (w.size() != 6 || w[5] >= 4) {
                return Refuse("a part of a part", w[4]);
            }
            Value value = values[w[4]];
            value.part[w[5]] = Scalar(w[3]);
            values[w[2]] = value;
            return;
        }
        case spv::OpVectorShuffle: {
            Value value{.parts = static_cast<u32>(w.size() - 5)};
            for (u32 k = 0; k < value.parts && k < 4; k++) {
                const u32 pick = w[5 + k];
                const u32 left = values[w[3]].parts;
                value.part[k] = pick == NONE ? Constant(0)
                                             : pick < left ? Scalar(w[3], pick) : Scalar(w[4], pick - left);
            }
            values[w[2]] = value;
            return;
        }
        case spv::OpPhi: {
            const u32 parts = types[w[1]].parts;
            if (parts == 0 || parts > 4 || types[w[1]].bits != 32) {
                return Refuse("a phi this does not know", w[2]);
            }
            Phi phi{.variable = NewVariable(parts), .parts = parts, .block = block};
            for (size_t k = 3; k + 1 < w.size(); k += 2) {
                phi.from.emplace_back(w[k], w[k + 1]);
            }
            Value value{.parts = parts};
            for (u32 part = 0; part < parts; part++) {
                value.part[part] = Part(phi.variable, part);
            }
            values[w[2]] = value;
            phis.push_back(std::move(phi));
            return;
        }
        case spv::OpSelectionMerge:
        case spv::OpLoopMerge:
            // Where the branches meet has to lie behind them, for the lanes to meet there
            if (BlockOf(w[1]) <= block) {
                Refuse("branches that meet before they part", w[1]);
            }
            merges.push_back({block, BlockOf(w[1])});
            return;
        case spv::OpBranch: {
            const u32 to = BlockOf(w[1]);
            blocks[block].next = {to};
            return Emit({.op = Op::Jump, .to = to});
        }
        case spv::OpBranchConditional: {
            const u32 yes = BlockOf(w[2]);
            const u32 no = BlockOf(w[3]);
            blocks[block].next = {yes, no};
            return Emit({.op = Op::Branch, .src = {Scalar(w[1])}, .to = yes, .to_other = no});
        }
        case spv::OpReturn:
            return Emit({.op = Op::End});
        case spv::OpUnreachable:
            return Emit({.op = Op::End});
        case spv::OpControlBarrier:
            return Emit({.op = Op::ControlBarrier});
        case spv::OpMemoryBarrier:
            return Emit({.op = Op::MemoryBarrier});
        case spv::OpAtomicIAdd:
        case spv::OpAtomicISub:
        case spv::OpAtomicUMin:
        case spv::OpAtomicUMax:
        case spv::OpAtomicAnd:
        case spv::OpAtomicOr:
        case spv::OpAtomicXor:
        case spv::OpAtomicExchange:
        case spv::OpAtomicCompareExchange:
        case spv::OpAtomicIIncrement:
            return Atomic(op, w);
        case spv::OpIAddCarry:
            return Pair(w, Op::IAdd, Op::Carry);
        case spv::OpISubBorrow:
            return Pair(w, Op::ISub, Op::Borrow);
        case spv::OpUMulExtended:
            return Pair(w, Op::IMul, Op::UMulHigh);
        case spv::OpSMulExtended:
            return Pair(w, Op::IMul, Op::SMulHigh);
        case spv::OpSelect:
            return Each(Op::Select, w, {w[3], w[4], w[5]}, true);
        case spv::OpGroupNonUniformBallot: {
            Value value{.part = {One(Op::Ballot, {Scalar(w[4])}), Constant(0), Constant(0), Constant(0)},
                        .parts = 4};
            values[w[2]] = value;
            return;
        }
        case spv::OpGroupNonUniformShuffle:
        case spv::OpGroupNonUniformBroadcast: {
            Value value{.parts = values[w[4]].parts};
            for (u32 part = 0; part < value.parts; part++) {
                value.part[part] = One(op == spv::OpGroupNonUniformShuffle ? Op::Shuffle : Op::Broadcast,
                                       {Scalar(w[4], part), Scalar(w[5])});
            }
            values[w[2]] = value;
            return;
        }
        case spv::OpGroupNonUniformAll:
            return Each(Op::SubgroupAll, w, {w[4]});
        case spv::OpGroupNonUniformAny:
            return Each(Op::SubgroupAny, w, {w[4]});
        case spv::OpGroupNonUniformBitwiseOr:
        case spv::OpGroupNonUniformBitwiseAnd:
        case spv::OpGroupNonUniformIAdd:
            if (w[4] != spv::GroupOperationReduce) {
                return Refuse("a subgroup operation this does not know", w[4]);
            }
            return Each(op == spv::OpGroupNonUniformBitwiseOr    ? Op::SubgroupOr
                        : op == spv::OpGroupNonUniformBitwiseAnd ? Op::SubgroupAnd
                                                                 : Op::SubgroupAdd,
                        w, {w[5]});
        case spv::OpBitFieldInsert:
            return Each(Op::BitFieldInsert, w, {w[3], w[4], w[5], w[6]});
        case spv::OpExtInst:
            return Extended(w);
        // The other way round
        case spv::OpUGreaterThan:
            return Each(Op::ULess, w, {w[4], w[3]});
        case spv::OpUGreaterThanEqual:
            return Each(Op::ULessEqual, w, {w[4], w[3]});
        case spv::OpSGreaterThan:
            return Each(Op::SLess, w, {w[4], w[3]});
        case spv::OpSGreaterThanEqual:
            return Each(Op::SLessEqual, w, {w[4], w[3]});
        case spv::OpFOrdGreaterThan:
            return Each(Op::FOrdLess, w, {w[4], w[3]});
        case spv::OpFOrdGreaterThanEqual:
            return Each(Op::FOrdLessEqual, w, {w[4], w[3]});
        case spv::OpFUnordGreaterThan:
            return Each(Op::FUnordLess, w, {w[4], w[3]});
        case spv::OpFUnordGreaterThanEqual:
            return Each(Op::FUnordLessEqual, w, {w[4], w[3]});
        case spv::OpLogicalNot: {
            values[w[2]] = {.part = {One(Op::Xor, {Scalar(w[3]), Constant(1)})}, .parts = types[w[1]].parts};
            if (types[w[1]].parts != 1) {
                Refuse("a vector of booleans", w[2]);
            }
            return;
        }
        default:
            break;
        }
        struct Plain {
            spv::Op from;
            Op to;
            u32 sources;
        };
        static constexpr Plain plain[]{
            {spv::OpIAdd, Op::IAdd, 2},
            {spv::OpISub, Op::ISub, 2},
            {spv::OpIMul, Op::IMul, 2},
            {spv::OpUDiv, Op::UDiv, 2},
            {spv::OpUMod, Op::UMod, 2},
            {spv::OpSNegate, Op::Neg, 1},
            {spv::OpShiftRightLogical, Op::Shr, 2},
            {spv::OpShiftRightArithmetic, Op::Sar, 2},
            {spv::OpShiftLeftLogical, Op::Shl, 2},
            {spv::OpBitwiseAnd, Op::And, 2},
            {spv::OpBitwiseOr, Op::Or, 2},
            {spv::OpBitwiseXor, Op::Xor, 2},
            {spv::OpNot, Op::Not, 1},
            {spv::OpLogicalAnd, Op::And, 2},
            {spv::OpLogicalOr, Op::Or, 2},
            {spv::OpLogicalNotEqual, Op::Xor, 2},
            {spv::OpLogicalEqual, Op::IEqual, 2},
            {spv::OpBitFieldUExtract, Op::BitFieldU, 3},
            {spv::OpBitFieldSExtract, Op::BitFieldS, 3},
            {spv::OpBitReverse, Op::BitReverse, 1},
            {spv::OpBitCount, Op::BitCount, 1},
            {spv::OpIEqual, Op::IEqual, 2},
            {spv::OpINotEqual, Op::INotEqual, 2},
            {spv::OpULessThan, Op::ULess, 2},
            {spv::OpULessThanEqual, Op::ULessEqual, 2},
            {spv::OpSLessThan, Op::SLess, 2},
            {spv::OpSLessThanEqual, Op::SLessEqual, 2},
            {spv::OpFAdd, Op::FAdd, 2},
            {spv::OpFSub, Op::FSub, 2},
            {spv::OpFMul, Op::FMul, 2},
            {spv::OpFDiv, Op::FDiv, 2},
            {spv::OpFNegate, Op::FNeg, 1},
            {spv::OpFOrdEqual, Op::FOrdEqual, 2},
            {spv::OpFUnordEqual, Op::FUnordEqual, 2},
            {spv::OpFOrdNotEqual, Op::FOrdNotEqual, 2},
            {spv::OpFUnordNotEqual, Op::FUnordNotEqual, 2},
            {spv::OpFOrdLessThan, Op::FOrdLess, 2},
            {spv::OpFUnordLessThan, Op::FUnordLess, 2},
            {spv::OpFOrdLessThanEqual, Op::FOrdLessEqual, 2},
            {spv::OpFUnordLessThanEqual, Op::FUnordLessEqual, 2},
            {spv::OpIsNan, Op::IsNan, 1},
            {spv::OpIsInf, Op::IsInf, 1},
            {spv::OpConvertFToU, Op::FToU, 1},
            {spv::OpConvertFToS, Op::FToS, 1},
            {spv::OpConvertSToF, Op::SToF, 1},
            {spv::OpConvertUToF, Op::UToF, 1},
        };
        for (const Plain& p : plain) {
            if (p.from == op) {
                return p.sources == 1   ? Each(p.to, w, {w[3]})
                       : p.sources == 2 ? Each(p.to, w, {w[3], w[4]})
                                        : Each(p.to, w, {w[3], w[4], w[5]});
            }
        }
        Refuse("an instruction this does not know", op);
    }

    void Extended(std::span<const u32> w) {
        if (w[3] != glsl) {
            return Refuse("an extended instruction of another set", w[4]);
        }
        const auto one = [&](Op op) { Each(op, w, {w[5]}); };
        const auto two = [&](Op op) { Each(op, w, {w[5], w[6]}); };
        const auto clamp = [&](Op upper, Op lower) {
            // max with the lower bound first, then min with the upper
            Each(lower, w, {w[5], w[6]});
            Each(upper, w, {w[2], w[7]});
        };
        switch (w[4]) {
        case GLSLstd450Fma:
            return Each(Op::Fma, w, {w[5], w[6], w[7]});
        case GLSLstd450FAbs:
            return one(Op::FAbs);
        case GLSLstd450RoundEven:
            return one(Op::RoundEven);
        case GLSLstd450Trunc:
            return one(Op::Trunc);
        case GLSLstd450Floor:
            return one(Op::Floor);
        case GLSLstd450Ceil:
            return one(Op::Ceil);
        case GLSLstd450Fract:
            return one(Op::Fract);
        case GLSLstd450Sin:
            return one(Op::Sin);
        case GLSLstd450Cos:
            return one(Op::Cos);
        case GLSLstd450Exp2:
            return one(Op::Exp2);
        case GLSLstd450Log2:
            return one(Op::Log2);
        case GLSLstd450Sqrt:
            return one(Op::Sqrt);
        case GLSLstd450InverseSqrt:
            return one(Op::InverseSqrt);
        case GLSLstd450FindUMsb:
            return one(Op::FindUMsb);
        case GLSLstd450FindSMsb:
            return one(Op::FindSMsb);
        case GLSLstd450FindILsb:
            return one(Op::FindLsb);
        case GLSLstd450FMin:
        case GLSLstd450NMin:
            return two(Op::FMin);
        case GLSLstd450FMax:
        case GLSLstd450NMax:
            return two(Op::FMax);
        case GLSLstd450UMin:
            return two(Op::UMin);
        case GLSLstd450SMin:
            return two(Op::SMin);
        case GLSLstd450UMax:
            return two(Op::UMax);
        case GLSLstd450SMax:
            return two(Op::SMax);
        case GLSLstd450FClamp:
        case GLSLstd450NClamp:
            return clamp(Op::FMin, Op::FMax);
        case GLSLstd450UClamp:
            return clamp(Op::UMin, Op::UMax);
        case GLSLstd450SClamp:
            return clamp(Op::SMin, Op::SMax);
        case GLSLstd450PackHalf2x16:
            values[w[2]] = {.part = {One(Op::PackHalf, {Scalar(w[5], 0), Scalar(w[5], 1)})}, .parts = 1};
            return;
        case GLSLstd450UnpackHalf2x16: {
            const u32 variable = NewVariable(2);
            Emit({.op = Op::UnpackHalf, .dst = variable, .src = {Scalar(w[5])}});
            values[w[2]] = {.part = {Part(variable, 0), Part(variable, 1)}, .parts = 2};
            return;
        }
        default:
            return Refuse("an extended instruction this does not know", w[4]);
        }
    }

    void Pair(std::span<const u32> w, Op low, Op high) {
        const u32 a = Scalar(w[3]);
        const u32 b = Scalar(w[4]);
        if (values[w[3]].parts != 1) {
            return Refuse("a carry of vectors", w[2]);
        }
        const u32 first = One(low, {a, b});
        values[w[2]] = {.part = {first, One(high, {a, b})}, .parts = 2};
    }

    // ---- Memory ----
    void Chain(std::span<const u32> w) {
        const Object& object = objects[w[3]];
        Value value{.storage = object.storage, .object = w[3]};
        const auto is_zero = [&](u32 id) {
            const u32 operand = Scalar(id);
            return IsConstant(operand) && ConstantOf(operand) == 0;
        };
        switch (object.storage) {
        case spv::StorageClassUniform:
        case spv::StorageClassStorageBuffer:
        case spv::StorageClassWorkgroup:
            // The struct's array, its element, maybe that vector's component
            if (w.size() < 6 || w.size() > 7 || !is_zero(w[4])) {
                return Refuse("a way into a buffer this does not know", w[3]);
            }
            value.index = Scalar(w[5]);
            if (w.size() == 7) {
                const u32 parts = types[types[types[object.type].element].element].parts;
                value.index = One(Op::IAdd, {One(Op::IMul, {value.index, Constant(parts)}), Scalar(w[6])});
            }
            break;
        case spv::StorageClassPrivate:
        case spv::StorageClassFunction:
            if (types[object.type].op == spv::OpTypeArray) {
                if (w.size() > 6 || w.size() < 5 || (w.size() == 6 && !is_zero(w[5]))) {
                    return Refuse("a way into local memory this does not know", w[3]);
                }
            } else if (w.size() != 5 || !IsConstant(Scalar(w[4]))) {
                return Refuse("a way into a variable this does not know", w[3]);
            }
            value.index = Scalar(w[4]);
            break;
        case spv::StorageClassInput:
            if (w.size() != 5 || !IsConstant(Scalar(w[4])) || object.input == NONE) {
                return Refuse("an input this does not know", w[3]);
            }
            value.index = Scalar(w[4]);
            break;
        default:
            return Refuse("memory this does not know", w[3]);
        }
        values[w[2]] = value;
    }

    // index * parts + imm, a constant index in imm
    void Address(Operation& operation, u32 index, u32 parts) {
        if (IsConstant(index)) {
            operation.imm = ConstantOf(index) * parts;
            operation.src[0] = Constant(0);
        } else {
            operation.src[0] = index;
        }
    }

    void Load(std::span<const u32> w) {
        const u32 parts = types[w[1]].parts;
        if (types[w[1]].bits != 32 || parts == 0 || parts > 4) {
            return Refuse("a value read this does not know", w[3]);
        }
        const Object& direct = objects[w[3]];
        if (direct.storage != NONE) { // the variable itself
            u32 variable = direct.variable;
            u32 first = 0;
            if (direct.storage == spv::StorageClassInput && direct.input != NONE) {
                return Inputs(w[2], direct.input, parts);
            }
            if (direct.storage != spv::StorageClassPrivate && direct.storage != spv::StorageClassFunction) {
                return Refuse("a whole buffer read", w[3]);
            }
            return Copy(w[2], variable, first, parts);
        }
        const Value& from = values[w[3]];
        const Object& object = objects[from.object];
        Op op;
        switch (from.storage) {
        case spv::StorageClassInput:
            return Inputs(w[2], object.input + ConstantOf(from.index), 1);
        case spv::StorageClassPrivate:
        case spv::StorageClassFunction:
            if (types[object.type].op != spv::OpTypeArray) {
                return Copy(w[2], object.variable, ConstantOf(from.index), 1);
            }
            op = Op::LoadLocal;
            break;
        case spv::StorageClassUniform:
            op = parts == 1 ? Op::LoadUbo1 : parts == 2 ? Op::LoadUbo2 : Op::LoadUbo4;
            break;
        case spv::StorageClassStorageBuffer:
            op = parts == 1 ? Op::LoadSsbo1 : parts == 2 ? Op::LoadSsbo2 : Op::LoadSsbo4;
            break;
        case spv::StorageClassWorkgroup:
            op = parts == 1 ? Op::LoadShared1 : parts == 2 ? Op::LoadShared2 : Op::LoadShared4;
            break;
        default:
            return Refuse("memory this does not know", w[3]);
        }
        if (parts == 3 || (op == Op::LoadLocal && parts != 1)) {
            return Refuse("a vector read this does not know", w[3]);
        }
        const u32 variable = NewVariable(parts);
        Operation operation{.op = op, .x = object.slot, .dst = variable};
        Address(operation, from.index, parts);
        Emit(operation);
        Value value{.parts = parts};
        for (u32 part = 0; part < parts; part++) {
            value.part[part] = Part(variable, part);
        }
        values[w[2]] = value;
    }

    void Inputs(u32 id, u32 first, u32 parts) {
        if (first >= LtMask) {
            // The lanes before this one: a bit each, in the first word of four
            if (first != LtMask || parts == 2 || parts == 3) {
                return Refuse("an input this does not know", id);
            }
            const u32 bit = One(Op::Shl, {Constant(1), Part(LaneId, 0)});
            values[id] = {.part = {One(Op::ISub, {bit, Constant(1)}), Constant(0), Constant(0), Constant(0)}, .parts = parts};
            return;
        }
        Value value{.parts = parts};
        for (u32 part = 0; part < parts; part++) {
            value.part[part] = Part(first + part, 0);
        }
        values[id] = value;
    }

    // What a variable holds now: a copy, as it may be written before the value is used
    void Copy(u32 id, u32 variable, u32 first, u32 parts) {
        Value value{.parts = parts};
        for (u32 part = 0; part < parts; part++) {
            value.part[part] = One(Op::Mov, {Part(variable, first + part)});
        }
        values[id] = value;
    }

    void Store(std::span<const u32> w) {
        const u32 parts = values[w[2]].parts;
        if (parts == 0) {
            return Refuse("a value written this does not know", w[2]);
        }
        const Object& direct = objects[w[1]];
        const Value to = values[w[1]];
        const Object& object = direct.storage != NONE ? direct : objects[to.object];
        const u32 storage = direct.storage != NONE ? direct.storage : to.storage;
        const bool array = storage != NONE && types[object.type].op == spv::OpTypeArray;
        if ((storage == spv::StorageClassPrivate || storage == spv::StorageClassFunction) && !array) {
            const u32 first = direct.storage != NONE ? 0 : ConstantOf(to.index);
            for (u32 part = 0; part < parts; part++) {
                Emit({.op = Op::Mov, .x = first + part, .dst = object.variable, .src = {Scalar(w[2], part)}});
            }
            return;
        }
        if (direct.storage != NONE) {
            return Refuse("a whole buffer written", w[1]);
        }
        const bool shared = storage == spv::StorageClassWorkgroup;
        if (array && parts == 1) {
            Operation operation{.op = Op::StoreLocal};
            Address(operation, to.index, 1);
            operation.src[1] = Scalar(w[2]);
            return Emit(operation);
        }
        if ((!shared && storage != spv::StorageClassStorageBuffer) || parts == 3) {
            return Refuse("a write this does not know", w[1]);
        }
        // Four at once are two pairs: an operation has room for no more
        for (u32 part = 0; part < parts; part += 2) {
            Operation operation{.op = parts == 1 ? (shared ? Op::StoreShared1 : Op::StoreSsbo1)
                                                 : (shared ? Op::StoreShared2 : Op::StoreSsbo2),
                                .x = object.slot};
            Address(operation, to.index, parts);
            if (parts == 4) {
                if (IsConstant(to.index)) {
                    operation.imm += part;
                } else {
                    if (part == 0) {
                        doubled = One(Op::IAdd, {to.index, to.index});
                    }
                    operation.src[0] = doubled;
                    operation.imm = part;
                }
            }
            operation.src[1] = Scalar(w[2], part);
            if (parts != 1) {
                operation.src[2] = Scalar(w[2], part + 1);
            }
            Emit(operation);
        }
    }

    void Atomic(spv::Op op, std::span<const u32> w) {
        const Value to = values[w[3]];
        const bool shared = to.storage == spv::StorageClassWorkgroup;
        if ((!shared && to.storage != spv::StorageClassStorageBuffer) || types[w[1]].parts != 1 ||
            types[w[1]].bits != 32) {
            return Refuse("an atomic operation this does not know", op);
        }
        const auto pick = [&](Op ssbo, Op other) { return shared ? other : ssbo; };
        Operation operation{.x = objects[to.object].slot};
        Address(operation, to.index, 1);
        u32 value = op == spv::OpAtomicIIncrement ? Constant(1) : Scalar(w[6]);
        switch (op) {
        case spv::OpAtomicIAdd:
        case spv::OpAtomicIIncrement:
            operation.op = pick(Op::AtomicSsboIAdd, Op::AtomicSharedIAdd);
            break;
        case spv::OpAtomicISub:
            operation.op = pick(Op::AtomicSsboIAdd, Op::AtomicSharedIAdd);
            value = One(Op::Neg, {value});
            break;
        case spv::OpAtomicUMin:
            operation.op = pick(Op::AtomicSsboUMin, Op::AtomicSharedUMin);
            break;
        case spv::OpAtomicUMax:
            operation.op = pick(Op::AtomicSsboUMax, Op::AtomicSharedUMax);
            break;
        case spv::OpAtomicAnd:
            operation.op = pick(Op::AtomicSsboAnd, Op::AtomicSharedAnd);
            break;
        case spv::OpAtomicOr:
            operation.op = pick(Op::AtomicSsboOr, Op::AtomicSharedOr);
            break;
        case spv::OpAtomicXor:
            operation.op = pick(Op::AtomicSsboXor, Op::AtomicSharedXor);
            break;
        case spv::OpAtomicExchange:
            operation.op = pick(Op::AtomicSsboExchange, Op::AtomicSharedExchange);
            break;
        default: // OpAtomicCompareExchange: pointer, scope, equal, unequal, value, comparator
            operation.op = pick(Op::AtomicSsboCompSwap, Op::AtomicSharedCompSwap);
            value = Scalar(w[7]);
            operation.src[2] = Scalar(w[8]);
            break;
        }
        operation.src[1] = value;
        operation.dst = NewVariable(1);
        Emit(operation);
        values[w[2]] = {.part = {Part(operation.dst, 0)}, .parts = 1};
    }

    // ---- Phis become copies where their value comes from ----
    // On an edge that is one of two, the copies get a block of their own right behind the branch: in the
    // branch's block they would also run for the lanes that go the other way
    void Copies() {
        std::vector<std::vector<u32>> of(blocks.size());
        for (u32 k = 0; k < phis.size(); k++) {
            of[phis[k].block].push_back(k);
        }
        // Constructs properly nested: a jump forward never passes the place its construct ends
        for (u32 k = 0; k < blocks.size(); k++) {
            for (const u32 to : blocks[k].next) {
                for (const auto& [head, merge] : merges) {
                    if (k > head && k < merge && to > merge && !Outer(head, to)) {
                        return Refuse("a jump out of its construct", blocks[k].label);
                    }
                }
            }
        }
        std::vector<Operation> list;
        std::vector<Block> placed;
        list.reserve(operations.size() * 5 / 4);
        std::vector<u32> moved(blocks.size());
        for (u32 k = 0; k < blocks.size(); k++) {
            moved[k] = static_cast<u32>(placed.size());
            Block block = blocks[k];
            const u32 first = static_cast<u32>(list.size());
            if (block.last <= block.first) {
                return Refuse("a block without an end", block.label);
            }
            Operation jump = operations[block.last - 1];
            list.insert(list.end(), operations.begin() + block.first, operations.begin() + block.last - 1);
            if (jump.op == Op::Jump) {
                Moves(list, of[jump.to], block.label);
            }
            const u32 jump_at = static_cast<u32>(list.size());
            list.push_back(jump);
            block.first = first;
            block.last = jump_at + 1;
            placed.push_back(block);
            if (jump.op == Op::Branch) {
                for (u32 side = 0; side < 2; side++) {
                    const u32 to = side ? jump.to_other : jump.to;
                    if (of[to].empty()) {
                        continue;
                    }
                    Block edge{.first = static_cast<u32>(list.size()), .next = {to}};
                    Moves(list, of[to], block.label);
                    list.push_back({.op = Op::Jump, .to = to});
                    edge.last = static_cast<u32>(list.size());
                    // (EDGE: an index of placed already)
                    const u32 index = EDGE | static_cast<u32>(placed.size());
                    (side ? list[jump_at].to_other : list[jump_at].to) = index;
                    placed[moved[k]].next[side] = index;
                    placed.push_back(std::move(edge));
                }
            }
        }
        const auto final_index = [&](u32 to) { return (to & EDGE) != 0 ? to & ~EDGE : moved[to]; };
        for (Block& block : placed) {
            for (u32& to : block.next) {
                to = final_index(to);
            }
        }
        for (Operation& operation : list) {
            if (operation.op == Op::Jump || operation.op == Op::Branch) {
                operation.to = final_index(operation.to);
                operation.to_other = operation.op == Op::Branch ? final_index(operation.to_other) : 0;
            }
        }
        operations = std::move(list);
        blocks = std::move(placed);
    }

    // Whether the block is where a construct around the one that begins at head ends or goes on
    bool Outer(u32 head, u32 to) const {
        return std::ranges::any_of(merges, [&](const auto& m) { return m.first < head && m.second > head &&
                                                                       to <= m.second; });
    }

    // All phis of the block take their values at once: a value another one's copy overwrites is saved first
    void Moves(std::vector<Operation>& list, const std::vector<u32>& phi_list, u32 label) {
        struct Move {
            u32 variable, part, from;
        };
        std::vector<Move> moves;
        for (const u32 k : phi_list) {
            const Phi& phi = phis[k];
            const auto from = std::ranges::find(phi.from, label, &std::pair<u32, u32>::second);
            if (from == phi.from.end()) {
                return Refuse("a phi without a value", label);
            }
            for (u32 part = 0; part < phi.parts; part++) {
                const u32 value = Scalar(from->first, part);
                if (value != Part(phi.variable, part)) {
                    moves.push_back({phi.variable, part, value});
                }
            }
        }
        while (!moves.empty()) {
            const auto free = std::ranges::find_if(moves, [&](const Move& move) {
                return std::ranges::none_of(moves, [&](const Move& other) {
                    return &other != &move && other.from == Part(move.variable, move.part);
                });
            });
            if (free != moves.end()) {
                list.push_back({.op = Op::Mov, .x = free->part, .dst = free->variable, .src = {free->from}});
                moves.erase(free);
                continue;
            }
            // A ring: one of them aside
            const u32 aside = NewVariable(1);
            list.push_back({.op = Op::Mov, .dst = aside, .src = {moves.front().from}});
            moves.front().from = Part(aside, 0);
        }
    }

    // ---- Which register holds what, from where to where ----
    void Registers() {
        // The variables read in a block they were not written in before, and those written
        const size_t row = (variables.size() + 63) / 64;
        std::vector<u64> in(blocks.size() * row);
        std::vector<u64> made(blocks.size() * row);
        std::vector<u8_> parts_made(variables.size());
        const auto bit = [](u32 k) { return u64{1} << (k & 63); };
        for (size_t b = 0; b < blocks.size(); b++) {
            u64* const live = &in[b * row];
            u64* const def = &made[b * row];
            touched.clear();
            for (u32 k = blocks[b].first; k < blocks[b].last; k++) {
                const Operation& operation = operations[k];
                for (const u32 source : operation.src) {
                    if (source != NONE && !IsConstant(source)) {
                        const u32 v = source >> 2;
                        if ((def[v / 64] & bit(v)) == 0) {
                            live[v / 64] |= bit(v);
                        }
                    }
                }
                if (operation.dst != NONE) {
                    const u32 v = operation.dst;
                    // A move writes one part: only all of them make the variable new
                    const u32 all = (1u << variables[v].parts) - 1;
                    if (parts_made[v] == 0) {
                        touched.push_back(v);
                    }
                    parts_made[v] |= operation.op == Op::Mov ? 1u << operation.x : all;
                    if (parts_made[v] == all) {
                        def[v / 64] |= bit(v);
                    }
                }
            }
            for (const u32 v : touched) {
                parts_made[v] = 0;
            }
        }
        for (bool again = true; again;) {
            again = false;
            for (size_t b = blocks.size(); b-- > 0;) {
                for (const u32 to : blocks[b].next) {
                    for (size_t k = 0; k < row; k++) {
                        const u64 more = in[to * row + k] & ~made[b * row + k] & ~in[b * row + k];
                        if (more != 0) {
                            in[b * row + k] |= more;
                            again = true;
                        }
                    }
                }
            }
        }
        const auto reach = [&](u32 v, u32 place) {
            variables[v].start = (std::min)(variables[v].start, place);
            variables[v].end = (std::max)(variables[v].end, place);
        };
        // Times: an operation reads at 2k and writes at 2k + 1
        for (size_t b = 0; b < blocks.size(); b++) {
            const auto each = [&](const u64* set, u32 place) {
                for (size_t k = 0; k < row; k++) {
                    for (u64 rest = set[k]; rest != 0; rest &= rest - 1) {
                        reach(static_cast<u32>(k * 64 + std::countr_zero(rest)), place);
                    }
                }
            };
            each(&in[b * row], blocks[b].first * 2);
            for (const u32 to : blocks[b].next) {
                each(&in[to * row], blocks[b].last * 2);
            }
            for (u32 k = blocks[b].first; k < blocks[b].last; k++) {
                for (const u32 source : operations[k].src) {
                    if (source != NONE && !IsConstant(source)) {
                        reach(source >> 2, k * 2);
                    }
                }
                if (operations[k].dst != NONE) {
                    reach(operations[k].dst, k * 2 + 1);
                }
            }
        }
        for (const u32 v : whole) {
            variables[v].start = 0;
            variables[v].end = static_cast<u32>(operations.size() * 2);
        }
        std::vector<u32> order;
        for (u32 v = InputCount; v < variables.size(); v++) {
            if (variables[v].start != ~0u) {
                order.push_back(v);
            }
        }
        std::ranges::stable_sort(order, {}, [&](u32 v) { return variables[v].start; });
        std::vector<bool> taken(InterpMaxRegisters + 4);
        for (u32 k = 0; k < InputCount; k++) {
            taken[k] = true;
            variables[k].reg = k;
        }
        using Ending = std::pair<u32, u32>;
        std::priority_queue<Ending, std::vector<Ending>, std::greater<>> ending;
        out.registers = InputCount;
        for (const u32 v : order) {
            while (!ending.empty() && ending.top().first < variables[v].start) {
                const Variable& over = variables[ending.top().second];
                for (u32 part = 0; part < over.parts; part++) {
                    taken[over.reg + part] = false;
                }
                ending.pop();
            }
            u32 reg = InputCount;
            for (u32 run = 0; run < variables[v].parts;) {
                if (reg + run >= InterpMaxRegisters) {
                    return Refuse("too many registers", InterpMaxRegisters);
                }
                if (taken[reg + run]) {
                    reg += run + 1;
                    run = 0;
                } else {
                    run++;
                }
            }
            for (u32 part = 0; part < variables[v].parts; part++) {
                taken[reg + part] = true;
            }
            variables[v].reg = reg;
            ending.emplace(variables[v].end, v);
            out.registers = (std::max)(out.registers, reg + variables[v].parts);
        }
    }

    // ---- The words ----
    void Write() {
        if (constants.size() > 0x7fff) {
            return Refuse("too many constants", static_cast<u32>(constants.size()));
        }
        // A jump to what follows needs no operation, except where lanes wait: they do where two ways lead
        const auto place = [&](u32 block) { return 1 + blocks[block].first; };
        out.words.reserve((operations.size() + 1) * 4 + constants.size());
        out.words = {static_cast<u32>((operations.size() + 1) * 4), size[0] | size[1] << 10 | size[2] << 20,
                     out.registers, 0};
        const auto source = [&](u32 operand) -> u32 {
            if (operand == NONE) {
                return 0;
            }
            if (IsConstant(operand)) {
                return 0x8000u | (operand & ~CONSTANT);
            }
            return variables[operand >> 2].reg + (operand & 3);
        };
        for (Operation& operation : operations) {
            u32 x = operation.x;
            u32 dst = operation.dst == NONE ? 0 : variables[operation.dst].reg;
            if (operation.op == Op::Mov) {
                dst += x;
                x = 0;
            }
            if (operation.op == Op::Jump) {
                operation.imm = place(operation.to);
            }
            if (operation.op == Op::Branch) {
                operation.src[1] = Constant(place(operation.to));
                operation.src[2] = Constant(place(operation.to_other));
            }
            const u32 op = static_cast<u32>(operation.op);
            out.words.push_back(op | u32{InterpSources[op]} << 8 | x << 10 | dst << 16);
            out.words.push_back(source(operation.src[0]) | source(operation.src[1]) << 16);
            out.words.push_back(source(operation.src[2]) | source(operation.src[3]) << 16);
            out.words.push_back(operation.imm);
        }
        if (constants.size() > 0x7fff) {
            return Refuse("too many constants", static_cast<u32>(constants.size()));
        }
        out.words.insert(out.words.end(), constants.begin(), constants.end());
    }

    using u8_ = uint8_t;
    static constexpr u32 EDGE = 0x80000000u;

    std::span<const u32> code;
    size_t at{};
    InterpProgram out;
    std::array<u32, 3> size{};
    u32 glsl{};
    u32 doubled{NONE};
    std::vector<Type> types;
    std::vector<Value> values;
    std::vector<Object> objects;
    std::vector<u32> constant_value;
    std::vector<u32> block_of;
    std::vector<u32> variable_ids;
    std::vector<u32> whole;
    std::vector<u32> touched;
    std::vector<u32> constants;
    std::unordered_map<u32, u32> constant_places;
    std::unordered_map<u32, u32> ignored;
    std::vector<Variable> variables;
    std::vector<Operation> operations;
    std::vector<Operation> starts;
    std::vector<Block> blocks;
    std::vector<Phi> phis;
    std::vector<std::pair<u32, u32>> merges;
};

} // Anonymous namespace

InterpProgram BuildInterp(std::span<const uint32_t> code) {
    return Builder{code}.Run();
}

} // namespace Shader::Backend::SPIRV
