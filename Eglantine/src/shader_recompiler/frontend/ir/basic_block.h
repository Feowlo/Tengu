// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bitset>
#include <cstring>
#include <initializer_list>
#include <map>
#include <span>
#include <vector>
#include <bit>
#include <numeric>
#include <boost/container/small_vector.hpp>
#include <boost/intrusive/list.hpp>

#include "common/common_types.h"
#include "shader_recompiler/frontend/ir/condition.h"
#include "shader_recompiler/frontend/ir/value.h"
#include "shader_recompiler/object_pool.h"

namespace Shader::IR {

class Block {
public:
    using InstructionList = boost::intrusive::list<Inst>;
    using size_type = InstructionList::size_type;
    using iterator = InstructionList::iterator;
    using const_iterator = InstructionList::const_iterator;
    using reverse_iterator = InstructionList::reverse_iterator;
    using const_reverse_iterator = InstructionList::const_reverse_iterator;

    explicit Block(ObjectPool<Inst>& inst_pool_);
    ~Block();

    Block(const Block&) = delete;
    Block& operator=(const Block&) = delete;

    Block(Block&&) = default;
    Block& operator=(Block&&) = default;

    /// Appends a new instruction to the end of this basic block.
    void AppendNewInst(Opcode op, std::initializer_list<Value> args);

    /// Prepends a copy of an instruction to this basic block before the insertion point.
    iterator PrependNewInst(iterator insertion_point, const Inst& base_inst);

    /// Prepends a new instruction to this basic block before the insertion point.
    iterator PrependNewInst(iterator insertion_point, Opcode op,
                            std::initializer_list<Value> args = {}, u32 flags = 0);

    /// Adds a new branch to this basic block.
    void AddBranch(Block* block);

    /// Removes a branch AddBranch added.
    void RemoveBranch(Block* block);

    /// Gets a mutable reference to the instruction list for this basic block.
    [[nodiscard]] InstructionList& Instructions() noexcept {
        return instructions;
    }
    /// Gets an immutable reference to the instruction list for this basic block.
    [[nodiscard]] const InstructionList& Instructions() const noexcept {
        return instructions;
    }

    /// Gets an immutable span to the immediate predecessors.
    [[nodiscard]] std::span<Block* const> ImmPredecessors() const noexcept {
        return {imm_predecessors.data(), imm_predecessors.size()};
    }
    /// Gets an immutable span to the immediate successors.
    [[nodiscard]] std::span<Block* const> ImmSuccessors() const noexcept {
        return {imm_successors.data(), imm_successors.size()};
    }

    /// Intrusively store the host definition of this instruction.
    template <typename DefinitionType>
    void SetDefinition(DefinitionType def) {
        definition = std::bit_cast<u32>(def);
    }

    /// Return the intrusively stored host definition of this instruction.
    template <typename DefinitionType>
    [[nodiscard]] DefinitionType Definition() const noexcept {
        return std::bit_cast<DefinitionType>(definition);
    }

    void SetSsaRegValue(IR::Reg reg, const Value& value) noexcept {
        const size_t index{RegIndex(reg)};
        std::construct_at(&ssa_reg_values.values[index], value);
        ssa_reg_set.set(index);
    }
    const Value& SsaRegValue(IR::Reg reg) const noexcept {
        const size_t index{RegIndex(reg)};
        return ssa_reg_set.test(index) ? ssa_reg_values.values[index] : empty_ssa_value;
    }

    void SetSsaPredValue(IR::Pred pred, const Value& value) noexcept {
        ssa_pred_values[PredIndex(pred)] = value;
    }
    const Value& SsaPredValue(IR::Pred pred) const noexcept {
        return ssa_pred_values[PredIndex(pred)];
    }

    /// The SSA pass's other fixed-count variables, stored in blocks like registers and predicates.
    enum class SsaVariable : u32 { ZeroFlag, SignFlag, CarryFlag, OverflowFlag, IndirectBranch };

    void SetSsaValue(SsaVariable variable, const Value& value) noexcept {
        ssa_values[static_cast<size_t>(variable)] = value;
    }
    const Value& SsaValue(SsaVariable variable) const noexcept {
        return ssa_values[static_cast<size_t>(variable)];
    }

    void SsaSeal() noexcept {
        is_ssa_sealed = true;
    }
    [[nodiscard]] bool IsSsaSealed() const noexcept {
        return is_ssa_sealed;
    }

    [[nodiscard]] bool empty() const {
        return instructions.empty();
    }
    [[nodiscard]] size_type size() const {
        return instructions.size();
    }

    [[nodiscard]] Inst& front() {
        return instructions.front();
    }
    [[nodiscard]] const Inst& front() const {
        return instructions.front();
    }

    [[nodiscard]] Inst& back() {
        return instructions.back();
    }
    [[nodiscard]] const Inst& back() const {
        return instructions.back();
    }

    [[nodiscard]] iterator begin() {
        return instructions.begin();
    }
    [[nodiscard]] const_iterator begin() const {
        return instructions.begin();
    }
    [[nodiscard]] iterator end() {
        return instructions.end();
    }
    [[nodiscard]] const_iterator end() const {
        return instructions.end();
    }

    [[nodiscard]] reverse_iterator rbegin() {
        return instructions.rbegin();
    }
    [[nodiscard]] const_reverse_iterator rbegin() const {
        return instructions.rbegin();
    }
    [[nodiscard]] reverse_iterator rend() {
        return instructions.rend();
    }
    [[nodiscard]] const_reverse_iterator rend() const {
        return instructions.rend();
    }

    [[nodiscard]] const_iterator cbegin() const {
        return instructions.cbegin();
    }
    [[nodiscard]] const_iterator cend() const {
        return instructions.cend();
    }

    [[nodiscard]] const_reverse_iterator crbegin() const {
        return instructions.crbegin();
    }
    [[nodiscard]] const_reverse_iterator crend() const {
        return instructions.crend();
    }

    // Set the order of the block, it can be set pre order, the user decides
    void SetOrder(u32 new_order) {
        order = new_order;
    }

    // Get the order of the block.
    // The higher, the closer is the block to the end.
    [[nodiscard]] u32 GetOrder() const {
        return order;
    }

private:
    /// Memory pool for instruction list
    ObjectPool<Inst>* inst_pool;

    /// List of instructions in this block
    InstructionList instructions;

    /// Block immediate predecessors (EglantinePS5: in the block itself up to four, as nearly all
    /// are; each block's two vectors were two heap blocks made and freed a translation)
    boost::container::small_vector<Block*, 4> imm_predecessors;
    /// Block immediate successors
    boost::container::small_vector<Block*, 4> imm_successors;

    /// The registers' values, left as they are when a block is made: only those whose bit in
    /// ssa_reg_set is set have one. EglantinePS5: an array of empty values was 12 KiB cleared
    /// for every block (768 registers since Ampere), most of the time making a block took, for
    /// the few registers a block defines.
    struct SsaRegValues {
        SsaRegValues() noexcept {}
        SsaRegValues(const SsaRegValues& other) noexcept {
            std::memcpy(static_cast<void*>(this), &other, sizeof(*this));
        }
        SsaRegValues& operator=(const SsaRegValues& other) noexcept {
            std::memcpy(static_cast<void*>(this), &other, sizeof(*this));
            return *this;
        }
        ~SsaRegValues() noexcept {}

        union {
            std::array<Value, NUM_REGS> values;
        };
    };
    static inline const Value empty_ssa_value{};

    /// Intrusively store the value of a register in the block.
    SsaRegValues ssa_reg_values;
    std::bitset<NUM_REGS> ssa_reg_set;
    /// Intrusively store the value of a predicate in the block.
    std::array<Value, NUM_USER_PREDS> ssa_pred_values;
    /// Intrusively store the value of the other fixed-count SSA variables in the block.
    std::array<Value, static_cast<size_t>(SsaVariable::IndirectBranch) + 1> ssa_values;
    /// Intrusively store if the block is sealed in the SSA pass.
    bool is_ssa_sealed{false};

    /// Intrusively stored host definition of this block.
    u32 definition{};

    /// Order of the block.
    u32 order{};
};

using BlockList = std::vector<Block*>;

[[nodiscard]] std::string DumpBlock(const Block& block);

[[nodiscard]] std::string DumpBlock(const Block& block,
                                    const std::map<const Block*, size_t>& block_to_index,
                                    std::map<const Inst*, size_t>& inst_to_index,
                                    size_t& inst_index);

} // namespace Shader::IR
