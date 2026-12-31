// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <optional>
#include <utility>

#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/ir/value.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/scratch_arena.h"

// Large compute programs are written with predicated instructions, and each one is an If of its own here: a
// block of one or two instructions and a phi for what it writes. A deferred material program of 60 KiB has
// about 1,000 of them, nearly all under a few predicates, so
//  - the driver compiles 2,000 to 3,000 blocks (most of its passes go by the block), and
//  - the address of a predicated memory access is a phi of the pointer the predicate computed and whatever
//    the register held before. The buffer it comes from is no longer to be told, and the access is sent
//    through a search among all the bound buffers, pasted into the program at each of up to 120 places.
// Two rules, in one walk over the program:
//  - Under a known condition, a phi or a select of that same condition is its one possible value. Within
//    If(P), and on the edges into a phi, an operand is replaced by that value where the value is visible.
//  - An If whose body is a few instructions without effects becomes plain code: the body always runs, and
//    each phi after it becomes a select. (The driver does this with the same limit, but only after
//    the first round of its passes, and too late for the addresses.)
namespace Shader::Optimization {
namespace {
/// The most instructions a body may have to always run (the driver's own limit, RADV's nir_opt_peephole_select)
constexpr u32 MAX_BODY = 8;
constexpr u32 NONE = ~0U;

constexpr bool InRange(IR::Opcode op, IR::Opcode first, IR::Opcode last) {
    return op >= first && op <= last;
}

/// An instruction that may run where the program would have skipped it: no effect, no undefined
/// behaviour whatever its operands, and the same result in whichever block it is. The ranges are of opcodes.inc
bool CanAlwaysRun(const IR::Inst& inst) {
    using IR::Opcode;
    const Opcode op{inst.GetOpcode()};
    switch (op) {
    case Opcode::Identity:
    case Opcode::Void:
    case Opcode::ConditionRef:
        return true;
    case Opcode::GetCbufU32:
    case Opcode::GetCbufF32:
    case Opcode::GetCbufU32x2:
        // (a constant place in a constant buffer: a bounded read)
        return inst.Arg(0).IsImmediate() && inst.Arg(1).IsImmediate();
    case Opcode::SDiv32:
    case Opcode::UDiv32:
        return false;
    default:
        return InRange(op, Opcode::UndefU1, Opcode::UndefU64) ||
               InRange(op, Opcode::CompositeConstructU32x2, Opcode::GetOverflowFromOp) ||
               InRange(op, Opcode::FPAbs16, Opcode::UGreaterThanEqual) ||
               InRange(op, Opcode::LogicalOr, Opcode::ConvertS32S16);
    }
}

/// A condition without its negations: (value, false) is its opposite. No instruction: a constant
using Literal = std::pair<const IR::Inst*, bool>;

Literal LiteralOf(IR::Value value) {
    bool positive{true};
    for (;;) {
        value = value.Resolve();
        if (value.IsImmediate()) {
            return {nullptr, positive};
        }
        const IR::Inst* const inst{value.InstRecursive()};
        if (inst->GetOpcode() == IR::Opcode::LogicalNot) {
            positive = !positive;
        } else if (inst->GetOpcode() != IR::Opcode::ConditionRef) {
            return {inst, positive};
        }
        value = inst->Arg(0);
    }
}

class Pass {
public:
    explicit Pass(IR::Program& program_) : program{program_} {}

    PredicateSelectStats Run() {
        scopes.push_back({});
        auto& list{program.syntax_list};
        for (u32 at = 0; at < list.size(); ++at) {
            const IR::AbstractSyntaxNode node{list[at]};
            switch (node.type) {
            case IR::AbstractSyntaxNode::Type::Block:
                VisitBlock(*node.data.block);
                break;
            case IR::AbstractSyntaxNode::Type::If:
                BeginIf(node, at);
                break;
            case IR::AbstractSyntaxNode::Type::EndIf:
                EndIf(node, at);
                break;
            case IR::AbstractSyntaxNode::Type::Loop:
                KeepOpenIfs();
                scopes.push_back({.parent = scope});
                scope = static_cast<u32>(scopes.size() - 1);
                open.push_back({.scope = scope});
                break;
            case IR::AbstractSyntaxNode::Type::Repeat:
                KeepOpenIfs();
                scope = scopes[scope].parent;
                open.pop_back();
                break;
            default:
                KeepOpenIfs();
                break;
            }
        }
        if (!dropped.empty()) {
            size_t kept{};
            for (u32 at = 0, next = 0; at < list.size(); ++at) {
                if (next < dropped.size() && dropped[next] == at) {
                    ++next;
                } else {
                    list[kept++] = list[at];
                }
            }
            list.resize(kept);
        }
        return stats;
    }

private:
    struct Scope {
        u32 parent{NONE};
        Literal condition{};  ///< holds in the scope
        bool dissolved{};     ///< its If is gone: its values are the parent's
    };
    struct Open {
        u32 scope{};
        u32 node{NONE};       ///< its If (NONE: a loop)
        IR::Block* header{};
        u32 instructions{};
        bool keep{};          ///< the body has control flow or effects, or is too long
    };
    struct Choice {
        Literal condition{};
        IR::Value taken{};
        IR::Value skipped{};
    };

    static void MarkVisible(IR::Inst& inst, u32 in_scope) {
        inst.SetDefinition<u32>(in_scope + 1);  // (the emission clears the definitions first)
    }

    u32 Visible(u32 index) const {
        while (scopes[index].dissolved) {
            index = scopes[index].parent;
        }
        return index;
    }

    /// Whether a value made earlier in the walk is made on every path to the end of what was walked in a scope
    bool IsVisible(const IR::Value& value, u32 from) const {
        if (value.IsImmediate()) {
            return true;
        }
        const u32 definition{value.InstRecursive()->Definition<u32>()};
        if (definition == 0) {
            return false;
        }
        const u32 made{Visible(definition - 1)};
        for (u32 at = Visible(from);; at = Visible(scopes[at].parent)) {
            if (at == made) {
                return true;
            }
            if (at == 0) {
                return false;
            }
        }
    }

    /// Whether the condition is known in a scope, and how it stands
    std::optional<bool> Known(const Literal& condition, u32 in_scope, const Literal& also) const {
        if (condition.first == nullptr) {
            return std::nullopt;
        }
        if (also.first == condition.first) {
            return also.second == condition.second;
        }
        for (u32 at = in_scope; at != NONE; at = scopes[at].parent) {
            if (scopes[at].condition.first == condition.first) {
                return scopes[at].condition.second == condition.second;
            }
        }
        return std::nullopt;
    }

    /// The value where the conditions of a scope (and one more) hold: the furthest visible one of its choices
    IR::Value Simplify(const IR::Value& value, u32 in_scope, const Literal& also = {}) {
        IR::Value best{value};
        IR::Value at{value.Resolve()};
        for (u32 steps = 0; steps < 256 && !at.IsImmediate(); ++steps) {
            const IR::Inst* const inst{at.InstRecursive()};
            std::optional<bool> taken;
            IR::Value next[2];
            if (inst->GetOpcode() == IR::Opcode::SelectU1 ||
                inst->GetOpcode() == IR::Opcode::SelectU32) {
                taken = Known(LiteralOf(inst->Arg(0)), in_scope, also);
                next[0] = inst->Arg(2);
                next[1] = inst->Arg(1);
            } else if (inst->GetOpcode() == IR::Opcode::Phi) {
                const auto it{choices.find(inst)};
                if (it == choices.end()) {
                    break;
                }
                taken = Known(it->second.condition, in_scope, also);
                next[0] = it->second.skipped;
                next[1] = it->second.taken;
            }
            if (!taken) {
                break;
            }
            at = next[*taken ? 1 : 0].Resolve();
            if (IsVisible(at, in_scope)) {
                best = at;
            }
        }
        return best;
    }

    static bool IsChoice(const IR::Value& value) {
        if (value.IsImmediate()) {
            return false;
        }
        const IR::Opcode op{value.InstRecursive()->GetOpcode()};
        return op == IR::Opcode::Phi || op == IR::Opcode::SelectU1 || op == IR::Opcode::SelectU32;
    }

    void SimplifyArg(IR::Inst& inst, size_t index, u32 in_scope, const Literal& also = {}) {
        const IR::Value value{inst.Arg(index)};
        if (!IsChoice(value)) {
            return;
        }
        const IR::Value simple{Simplify(value, in_scope, also)};
        if (simple.IsImmediate() || simple.InstRecursive() != value.InstRecursive()) {
            inst.SetArg(index, simple);
            ++stats.simplified;
        }
    }

    /// Nothing around what comes now may become plain code
    void KeepOpenIfs() {
        if (!open.empty()) {
            open.back().keep = true;
        }
    }

    void VisitBlock(IR::Block& block) {
        previous = &block;
        block_scopes.insert_or_assign(&block, scope);
        Open* const body{!open.empty() && open.back().node != NONE ? &open.back() : nullptr};
        for (IR::Inst& inst : block.Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::Phi) {
                // (the phis after an If: their inputs were seen to at its end)
                if (body != nullptr && !choices.contains(&inst)) {
                    body->keep = true;
                }
            } else if (!inst.IsPseudoInstruction() && inst.GetOpcode() != IR::Opcode::Identity) {
                // (an identity is another name of its value, used in blocks this one's condition does not hold in)
                for (size_t arg = 0; arg < inst.NumArgs(); ++arg) {
                    SimplifyArg(inst, arg, scope);
                }
            }
            MarkVisible(inst, scope);
            if (body != nullptr && inst.GetOpcode() != IR::Opcode::Identity &&
                inst.GetOpcode() != IR::Opcode::Void) {
                ++body->instructions;
                body->keep |= !CanAlwaysRun(inst);
            }
        }
    }

    void BeginIf(const IR::AbstractSyntaxNode& node, u32 at) {
        ++stats.ifs;
        scopes.push_back({.parent = scope, .condition = LiteralOf(node.data.if_node.cond)});
        scope = static_cast<u32>(scopes.size() - 1);
        open.push_back({.scope = scope, .node = at, .header = previous});
    }

    /// The phis after an If have two inputs, from its header and from the end of its body
    bool HasPlainPhis(const IR::Block& merge, const Open& body) const {
        const auto from{merge.ImmPredecessors()};
        if (from.size() != 2 || std::ranges::find(from, body.header) == from.end() ||
            std::ranges::find(from, previous) == from.end()) {
            return false;
        }
        for (const IR::Inst& inst : merge.Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::Phi) {
                break;
            }
            const IR::Type type{inst.Type()};
            if (inst.NumArgs() != 2 || (type != IR::Type::U1 && type != IR::Type::U32)) {
                return false;
            }
            const size_t header{inst.PhiBlock(0) == body.header ? 0U : 1U};
            if (inst.PhiBlock(header) != body.header || inst.PhiBlock(1 - header) != previous) {
                return false;
            }
        }
        return true;
    }

    void EndIf(const IR::AbstractSyntaxNode& node, u32 at) {
        const Open body{open.back()};
        open.pop_back();
        IR::Block& merge{*node.data.end_if.merge};
        const IR::AbstractSyntaxNode if_node{program.syntax_list[body.node]};
        const Literal condition{scopes[body.scope].condition};
        const Literal opposite{condition.first, !condition.second};
        const u32 parent{scopes[body.scope].parent};
        const bool plain{condition.first != nullptr && body.header != nullptr &&
                         body.header != previous && HasPlainPhis(merge, body)};
        const bool select{plain && !body.keep && body.instructions <= MAX_BODY};
        scopes[body.scope].dissolved = select;
        for (auto it = merge.begin(); it != merge.end() && it->GetOpcode() == IR::Opcode::Phi; ++it) {
            IR::Inst& phi{*it};
            if (!plain) {
                for (size_t arg = 0; arg < phi.NumArgs(); ++arg) {
                    const IR::Block* const from{phi.PhiBlock(arg)};
                    if (const auto known{block_scopes.find(from)}; known != block_scopes.end()) {
                        SimplifyArg(phi, arg, known->second, from == body.header ? opposite : Literal{});
                    }
                }
                continue;
            }
            const size_t header{phi.PhiBlock(0) == body.header ? 0U : 1U};
            SimplifyArg(phi, header, parent, opposite);
            SimplifyArg(phi, 1 - header, body.scope);
            const Choice choice{condition, phi.Arg(1 - header), phi.Arg(header)};
            if (!select) {
                choices.emplace(&phi, choice);
                continue;
            }
            const bool is_bool{phi.Type() == IR::Type::U1};
            const auto made{merge.PrependNewInst(
                it, is_bool ? IR::Opcode::SelectU1 : IR::Opcode::SelectU32,
                {IR::Value{if_node.data.if_node.cond}, choice.taken, choice.skipped})};
            MarkVisible(*made, parent);
            phi.ReplaceUsesWith(IR::Value{&*made});
        }
        scope = parent;
        Open* const outer{!open.empty() && open.back().node != NONE ? &open.back() : nullptr};
        if (!select) {
            if (outer != nullptr) {
                outer->keep = true;
            }
            return;
        }
        ++stats.selected;
        body.header->RemoveBranch(&merge);
        dropped.insert(std::ranges::upper_bound(dropped, body.node), body.node);
        dropped.push_back(at);
        if (outer != nullptr) {
            outer->instructions += body.instructions;
        }
    }

    IR::Program& program;
    PredicateSelectStats stats;
    ScratchVector<Scope> scopes;
    ScratchVector<Open> open;
    ScratchVector<u32> dropped;  ///< places in the syntax list, in order
    ScratchUnorderedMap<const IR::Inst*, Choice> choices;
    ScratchUnorderedMap<const IR::Block*, u32> block_scopes;
    IR::Block* previous{};
    u32 scope{};
};
} // Anonymous namespace

PredicateSelectStats PredicateSelectPass(IR::Program& program, u32 min_ifs) {
    if (min_ifs == 0 || program.stage != Stage::Compute) {
        return {};
    }
    const auto ifs{std::ranges::count_if(program.syntax_list, [](const IR::AbstractSyntaxNode& node) {
        return node.type == IR::AbstractSyntaxNode::Type::If;
    })};
    if (static_cast<size_t>(ifs) < min_ifs) {
        return {};
    }
    // (the SSA pass leaves the register writes, and instructions nothing uses would count in a body)
    DeadCodeEliminationPass(program);
    return Pass{program}.Run();
}

} // namespace Shader::Optimization
