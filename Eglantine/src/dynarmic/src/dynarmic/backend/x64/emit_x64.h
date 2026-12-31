// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <new>
#include <utility>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"
#include <boost/container/stable_vector.hpp>
#include <boost/container/small_vector.hpp>

#include "dynarmic/backend/x64/xbyak.h"
#include "dynarmic/mcl/bit.hpp"
#include "dynarmic/backend/exception_handler.h"
#include "dynarmic/backend/x64/reg_alloc.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/ir/location_descriptor.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::IR {
class Block;
class Inst;
}  // namespace Dynarmic::IR

namespace Dynarmic {
enum class OptimizationFlag : u32;
}  // namespace Dynarmic

namespace Dynarmic::Backend::X64 {

class A64EmitX64;
class BlockOfCode;

using A64FullVectorWidth = std::integral_constant<size_t, 128>;

// Array alias that always sizes itself according to the given type T
// relative to the size of a vector register. e.g. T = u32 would result
// in a std::array<u32, 4>.
template<typename T>
using VectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T>>;

template<typename T>
using HalfVectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T> / 2>;

using SharedLabel = Xbyak::Label*;
/// The labels of a block's deferred code. (EglantinePS5) A deque: its elements stay where they are as
/// the stable_vector's did, and emptying it keeps a chunk for the next block instead of allocating a
/// node for every label of every block.
using SharedLabels = std::deque<Xbyak::Label>;

/// (EglantinePS5) A block's deferred code: callables run after the block's own code is emitted. They were
/// std::function objects in a vector made for every block: one heap allocation for nearly each (a memory access's
/// fallback captures more than a std::function holds in place) and the vector's own as it grew, 2 to 3 allocations
/// for a compiled block. Here the callables are built in chunks of memory that stay from block to block.
/// emplace_back(callable) and a range-for that calls each entry, as the vector was used.
class DeferredEmits {
public:
    struct Entry {
        void* object;
        void (*invoke)(void*);
        void (*destroy)(void*);
        void operator()() const { invoke(object); }
    };

    DeferredEmits() = default;
    DeferredEmits(const DeferredEmits&) = delete;
    DeferredEmits& operator=(const DeferredEmits&) = delete;
    DeferredEmits(DeferredEmits&& other) noexcept { Swap(other); }
    DeferredEmits& operator=(DeferredEmits&& other) noexcept {
        if (this != &other) {
            clear();
            Swap(other);
        }
        return *this;
    }
    ~DeferredEmits() { clear(); }

    template<typename F>
    void emplace_back(F&& callable) {
        using T = std::decay_t<F>;
        static_assert(alignof(T) <= alignment);
        void* const object = Allocate(sizeof(T));
        new (object) T(std::forward<F>(callable));
        entries.push_back(Entry{
            object,
            [](void* o) { (*static_cast<T*>(o))(); },
            std::is_trivially_destructible_v<T> ? nullptr : +[](void* o) { static_cast<T*>(o)->~T(); },
        });
    }
    /// Destroys the callables; the chunks and the entries' storage stay.
    void clear() noexcept {
        for (const Entry& entry : entries)
            if (entry.destroy)
                entry.destroy(entry.object);
        entries.clear();
        chunk = 0;
        used = 0;
    }
    bool empty() const noexcept { return entries.empty(); }
    size_t size() const noexcept { return entries.size(); }
    auto begin() noexcept { return entries.begin(); }
    auto end() noexcept { return entries.end(); }

private:
    static constexpr size_t alignment = 16;
    static_assert(alignment <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
    static constexpr size_t chunk_size = 4096;
    struct Chunk {
        std::unique_ptr<std::byte[]> memory;
        size_t size;
    };

    void* Allocate(size_t bytes) {
        bytes = (bytes + alignment - 1) & ~(alignment - 1);
        // The current chunk, or the next one that is large enough (one is made when none is).
        for (; chunk < chunks.size(); ++chunk, used = 0) {
            if (used + bytes <= chunks[chunk].size) {
                void* const at = chunks[chunk].memory.get() + used;
                used += bytes;
                return at;
            }
        }
        const size_t size = std::max(bytes, chunk_size);
        chunks.push_back(Chunk{std::unique_ptr<std::byte[]>(new std::byte[size]), size});
        used = bytes;
        return chunks.back().memory.get();
    }
    void Swap(DeferredEmits& other) noexcept {
        entries.swap(other.entries);
        chunks.swap(other.chunks);
        std::swap(chunk, other.chunk);
        std::swap(used, other.used);
    }

    std::vector<Entry> entries;
    std::vector<Chunk> chunks;
    size_t chunk = 0;  // the chunk being filled
    size_t used = 0;   // its bytes in use
};

struct EmitContext {
    EmitContext(RegAlloc& reg_alloc, IR::Block& block, SharedLabels& shared_labels);
    virtual ~EmitContext();
    virtual FP::FPCR FPCR(bool fpcr_controlled = true) const = 0;
    virtual bool HasOptimization(OptimizationFlag flag) const = 0;

    [[nodiscard]] inline Xbyak::Label* GenSharedLabel() noexcept {
        return &shared_labels.emplace_back();
    }

    DeferredEmits deferred_emits;
    /// Cold deferred code that may go to the far region (memory fault/abort paths, atomic
    /// fallbacks). Use ColdEmits(); emitted with deferred_emits when there is no far region.
    DeferredEmits far_deferred_emits;
    RegAlloc& reg_alloc;
    IR::Block& block;
    SharedLabels& shared_labels;
};

/// True when the producer of a U32 value always writes it with a 32-bit instruction, so its
/// host register is already zero-extended to 64 bits.
bool IsZeroExtendedU32Producer(const IR::Inst* inst) noexcept;

/// (Lichii #3756) read_fallbacks / write_fallbacks key of a 32- or 64-bit access whose value is in an XMM register.
constexpr size_t FallbackXmmBits(size_t bitsize) noexcept {
    return bitsize + 1;
}

/// COMISx or UCOMISx.
void EmitFPHostCompare(BlockOfCode& code, const Xbyak::Xmm& a, const Xbyak::Xmm& b, bool wide, bool signals);
/// The guest NZCV (as x64 flags: NZCV::to_x64) of the host compare just made. RCX must be the caller's.
void EmitNZCVFromFPFlags(BlockOfCode& code, const Xbyak::Reg64& nzcv);

/// (EglantinePS5, fp_memory_in_xmm) A U64 or vector value made by `inst` is zero above its low 64 bits whenever it is in an XMM
/// register: made so there, or moved there from a GPR or a spill slot by an instruction that clears the rest.
bool IsZeroAboveLow64(const BlockOfCode& code, const IR::Inst* inst, unsigned depth = 0) noexcept;

class EmitX64 {
public:
    struct BlockDescriptor {
        CodePtr entrypoint;  // Entrypoint of emitted code
        size_t size;         // Length in bytes of emitted code
    };
    static_assert(sizeof(BlockDescriptor) == 16);

    explicit EmitX64(BlockOfCode& code);
    virtual ~EmitX64();

    /// Looks up an emitted host block in the cache.
    std::optional<BlockDescriptor> GetBasicBlock(IR::LocationDescriptor descriptor) const;

    /// Empties the entire cache.
    virtual void ClearCache();

    /// Invalidates a selection of basic blocks.
    void InvalidateBasicBlocks(const ::Common::unordered_set<IR::LocationDescriptor>& locations);

//protected:
    // Microinstruction emitters
#define OPCODE(name, type, ...) void Emit##name(EmitContext& ctx, IR::Inst* inst);
#define A32OPC(...)
#define A64OPC(...)
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    void EmitInvalid(EmitContext& ctx, IR::Inst* inst);

    // Helpers
    virtual std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const = 0;
    void EmitAddCycles(size_t cycles);
    Xbyak::Label EmitCond(IR::Cond cond);
    /// Returns the condition for EmitCondJump: `cond`, or the one that stands for it after a host FP compare.
    IR::Cond EmitCondFlags(IR::Cond cond);
    /// (fp_compare_flags) The host compare again, right after the guest's: the condition for EmitCondJump that means `cond` after
    /// it; nothing is emitted and nullopt returned where there is none, or where one jump would not do.
    std::optional<IR::Cond> EmitFPCompareForCond(IR::Cond cond);
    void EmitCondJump(IR::Cond cond, Xbyak::Label& to);
    BlockDescriptor RegisterBlock(const IR::LocationDescriptor& location_descriptor, CodePtr entrypoint, size_t size);
    void PushRSBHelper(Xbyak::Reg64 loc_desc_reg, Xbyak::Reg64 index_reg, IR::LocationDescriptor target);

#ifndef NDEBUG
    void EmitVerboseDebuggingOutput(RegAlloc& reg_alloc);
#endif
    virtual bool EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept = 0;
    virtual bool EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept = 0;

    // Patching
    enum class PatchKind : u32 { Jg, Jz, Jmp, MovRcx };
    struct PatchInformation {
        std::array<u32, 2> first{};
        std::unique_ptr<std::vector<u32>> rest;
    };
    void AddPatchLocation(const IR::LocationDescriptor& target_desc, PatchKind kind);
    void Patch(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr);
    virtual void Unpatch(const IR::LocationDescriptor& target_desc);
    virtual void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) = 0;

    // State
    BlockOfCode& code;
    ExceptionHandler exception_handler;
    ::Common::unordered_map<IR::LocationDescriptor, BlockDescriptor> block_descriptors;
    ::Common::unordered_map<IR::LocationDescriptor, PatchInformation> patch_information;

    // We need materialized protected members
    friend class A64EmitX64;
};

}  // namespace Dynarmic::Backend::X64
