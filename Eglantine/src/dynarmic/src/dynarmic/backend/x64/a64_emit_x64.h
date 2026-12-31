// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <tuple>
#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"
#include <boost/container/static_vector.hpp>

#include "dynarmic/backend/block_range_information.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/jit_group.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/backend/x64/reg_alloc.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include <atomic>
#include <mutex>
#include <vector>

#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::Backend::X64 {

/// UserConfig::host_call_return in effect: it needs rsp-free blocks (no %rbp frame, no cycle
/// counter on the stack).
/// (EglantinePS5) UserConfig::fastmem_limit_register, where it applies.
inline bool LimitRegister(const A64::UserConfig& conf) {
    return conf.fastmem_limit_register && conf.page_table && conf.fastmem_pointer && !conf.silently_mirror_fastmem &&
           conf.fastmem_address_space_bits >= 32 && conf.fastmem_address_space_bits < 64;
}

/// (EglantinePS5) What r14 holds then. With the guards an address below it is in the window or the upper guard, and so is one
/// up to 16 MiB above it: enough below the guard's end, and an address that stands for "past the window" itself.
inline u64 WindowLimit(const A64::UserConfig& conf) {
    return (u64(1) << conf.fastmem_address_space_bits) + (conf.fastmem_window_guarded ? conf.window_guard_high / 2 : 0);
}

inline bool HostCallReturn(const A64::UserConfig& conf) {
    return conf.host_call_return && conf.omit_block_frame && !conf.enable_cycle_counting;
}

struct A64EmitContext final : public EmitContext {
    A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block, SharedLabels& shared_labels);

    A64::LocationDescriptor Location() const;
    bool IsSingleStep() const;
    FP::FPCR FPCR(bool fpcr_controlled = true) const override;

    bool HasOptimization(OptimizationFlag flag) const override {
        return conf.HasOptimization(flag);
    }

    const A64::UserConfig& conf;
};

class A64EmitX64 final : public EmitX64 {
public:
    A64EmitX64(BlockOfCode& code, A64::UserConfig conf, A64::Jit* jit_interface);
    ~A64EmitX64() override;

    /// Emit host machine code for a basic block with intermediate representation `block`.
    /// @note block is modified.
    BlockDescriptor Emit(IR::Block& block, bool publish = true) noexcept;

    void ClearCache() override;

    void InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges);

//protected:
    struct FastDispatchEntry {
        u64 location_descriptor = 0xFFFF'FFFF'FFFF'FFFFull;
        const void* code_ptr = nullptr;
    };
    static_assert(sizeof(FastDispatchEntry) == 0x10);
#if defined(__PROSPERO__) // PS5
    // 64 Ki entries (1 MiB) per core instead of 1 Mi (16 MiB), also where the options are not set.
    static constexpr size_t default_fast_dispatch_table_bits = 16;
#else // PS5
    static constexpr size_t default_fast_dispatch_table_bits = 20;
#endif // PS5
    /// Entries per set when conf.fast_dispatch_set_associative (one 64-byte cache line).
    static constexpr size_t fast_dispatch_ways = 4;

    void ClearFastDispatchTable();
    // Drops `location` from every way of its fast dispatch set (the lookup returns way 0 only).
    void ClearFastDispatchEntry(u64 location);
    void GenMemory128Accessors();
    void GenFastmemFallbacks();
    void GenTerminalHandlers();

    // Microinstruction emitters
    void EmitPushRSB(EmitContext& ctx, IR::Inst* inst);
#define OPCODE(...)
#define A32OPC(...)
#define A64OPC(name, type, ...) void EmitA64##name(A64EmitContext& ctx, IR::Inst* inst);
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC

    // Helpers
    std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const override;

    // Fastmem information
    using DoNotFastmemMarker = std::tuple<IR::LocationDescriptor, unsigned>;
    struct FastmemPatchInfo {
        u32 rip;
        u32 resume_rip;
        u32 callback;
        u32 inst_name : 31;
        u32 recompile : 1;
        IR::LocationDescriptor location;
    };
    std::optional<DoNotFastmemMarker> ShouldFastmem(A64EmitContext& ctx, IR::Inst* inst) const;
    void AddFastmemPatch(CodePtr location, CodePtr resume_location, void (*callback)(), const DoNotFastmemMarker& marker, bool recompile);
    FakeCall FastmemCallback(u64 rip);

    // (EglantinePS5) UserConfig::store_at_side_exits: what the last side exit stores on its way out.
    struct ExitStore {
        u64 what;  // the A64Set* opcode << 8 | the register's number
        std::optional<HostLoc> loc;  // none: imm
        u64 imm;
    };
    std::shared_ptr<std::vector<ExitStore>> exit_stores;
    void PlanExitStores(IR::Block& block);
    void EmitExitStores(const std::vector<ExitStore>& stores);

    // (EglantinePS5) UserConfig::fold_window_offsets and share_window_checks: the block's accesses whose address argument was made
    // their base (PlanWindowAccesses), in order. slot >= 0: the base is an EdenWindowBase, of that slot of the state.
    struct WindowAccess {
        const IR::Inst* inst;
        s32 disp;
        int slot;
    };
    std::vector<WindowAccess> window_accesses;
    size_t window_accesses_taken = 0;
    void PlanWindowAccesses(A64EmitContext& ctx, IR::Block& block);
    std::optional<WindowAccess> TakeWindowAccess(const IR::Inst* inst) {
        if (window_accesses_taken < window_accesses.size() && window_accesses[window_accesses_taken].inst == inst)
            return window_accesses[window_accesses_taken++];
        return std::nullopt;
    }

    // Memory access helpers
    void EmitCheckMemoryAbort(A64EmitContext& ctx, IR::Inst* inst, Xbyak::Label* end = nullptr);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryRead(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryWrite(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemoryInline(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemoryInline(A64EmitContext& ctx, IR::Inst* inst);

    // Terminal instruction emitters
    bool EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept override;
    bool EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept override;

    // Patching
    void Unpatch(const IR::LocationDescriptor& target_desc) override;
    void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) override;

//data
    const A64::UserConfig conf;
    RegAlloc reg_alloc; //reusable reg alloc
    BlockRangeInformation<u64> block_ranges;
    std::vector<FastDispatchEntry> fast_dispatch_table;
    /// Byte offset mask of a set (or entry) in fast_dispatch_table.
    u32 fast_dispatch_table_mask = 0;
    size_t fast_dispatch_set_size = 1;
    /// EmitA64SetCheckBit left the check bit in ZF for the CheckBit terminal.
    bool check_bit_in_zf = false;
    /// host_call_return: the guest return address of the block's BL/BLR, pushed as a host call
    /// frame right before the terminal.
    std::optional<IR::LocationDescriptor> call_return_target;
    void EmitHostCall(const IR::LocationDescriptor& return_target);
    /// Where the check bit lives: the JIT state with host_call_return, else the stack.
    Xbyak::Address CheckBitAddress() const;

    // Compact block exits (conf.compact_block_exits): one shared unlinked-exit stub per target
    // descriptor, created while a block that links to it is emitted, and kept until ClearCache.
    ::Common::unordered_map<u64, CodePtr> exit_stubs;
    std::vector<std::pair<u64, Xbyak::Label*>> pending_exit_stubs;
    bool emitting_block = false;
    Xbyak::Label* PendingExitStub(const IR::LocationDescriptor& target);
    void EnsureExitStub(const IR::LocationDescriptor& target);
    void FlushPendingExitStubs();
    /// Leaves the block for `target` without linking: stores the PC and returns to the dispatcher.
    void EmitUnlinkedExit(const IR::LocationDescriptor& target);
    std::vector<FastmemPatchInfo> fastmem_patch_info;  // sorted by rip
    /// (EglantinePS5) Guards fastmem_patch_info and do_not_fastmem: this emitter's compilations against the fault
    /// callbacks of the cores that run its code (EDEN_JIT_SITE_LOCKS, emit_x64_memory.cpp.inc).
    mutable std::mutex eden_patch_mutex;
    ::Common::unordered_map<std::tuple<bool, size_t, int, int>, void (*)()> read_fallbacks;
    ::Common::unordered_map<std::tuple<bool, size_t, int, int>, void (*)()> write_fallbacks;
    ::Common::unordered_map<std::tuple<bool, size_t, int, int>, void (*)()> exclusive_write_fallbacks;
    ::Common::unordered_set<DoNotFastmemMarker> do_not_fastmem;
    SharedLabels shared_labels;
    // Emit's lists of deferred code between blocks (empty, with their storage).
    DeferredEmits eden_deferred_spare;
    DeferredEmits eden_far_deferred_spare;
    const void* terminal_handler_pop_rsb_hint = nullptr;
    const void* terminal_handler_fast_dispatch_hint = nullptr;

    // Indirect branch cache (UserConfig::indirect_branch_cache_bits). A slot holds the entry of
    // a block, or ibc_empty; the 8 bytes before a block's entry hold its location descriptor.
    // Only the core's own generated code writes its slots (and a full clear, with every core
    // outside generated code); an invalidated block's header is overwritten instead
    // (JitGroup::Kill), so no slot has to be found.
    bool IbcEnabled() const {
        return conf.indirect_branch_cache_bits != 0 && conf.HasOptimization(OptimizationFlag::FastDispatch) &&
               !conf.enable_cycle_counting;
    }
    /// The header of the block emitted at `entrypoint` in the writable view (null when off).
    u64* IbcHeaderWrite(const void* entrypoint) const;
    void ClearIbcTable();
    void EmitIbcSite(const IR::LocationDescriptor& initial_location);
    void FlushPendingIbcMisses();
    std::vector<u64> ibc_table;
    u32 ibc_mask = 0;  ///< Byte offset mask of a slot.
    const void* terminal_handler_ibc_miss = nullptr;
    /// The block being emitted writes the FPCR: its indirect branch takes the shared handler,
    /// which reads the FPCR bits of the location from the state.
    bool ibc_block_writes_fpcr = false;
    std::vector<std::pair<Xbyak::Label*, u32>> pending_ibc_misses;
    /// Sites emitted so far by every JIT (a site's slot is its number, wrapped).
    static inline std::atomic<u32> ibc_sites{0};
    FastDispatchEntry& (*fast_dispatch_table_lookup)(u64) = nullptr;
    A64::Jit* jit_interface = nullptr;
    // EglantinePS5: the process's shared blocks (the JIT sets it), and the guest range and
    // unlinked branch sites of the last Emit, registered by the JIT.
    JitGroup* eden_group = nullptr;
    u64 eden_range_first = 0;
    u64 eden_range_last = 0;
    std::vector<JitGroup::PendingSite> eden_pending_sites;
    // (EglantinePS5, UserConfig::far_code_pieces and direct_conditional_exits) Links whose stub is emitted behind the block: the stub's
    // label, that of the exit for a halt (nullptr: the link checks for none), the site in eden_pending_sites, the target's PC.
    struct PendingLinkStub {
        Xbyak::Label* stub;
        Xbyak::Label* stopped;
        size_t site;
        u64 pc;
    };
    std::vector<PendingLinkStub> pending_link_stubs;
    void AddPendingLink(const IR::LocationDescriptor& next, const u8* site, JitGroup::SiteKind kind, Xbyak::Label* stub, Xbyak::Label* stopped);
    void FlushPendingLinkStubs();
    const IR::LocationDescriptor* DirectExit(const IR::Term::LeafTerminal& terminal, const IR::LocationDescriptor& initial_location, bool is_single_step) const;
    template<typename F>
    void EmitDirectExit(const IR::LocationDescriptor& next, F jump);
    /// Where EmitFusedCheckBitTest left the check bit: ZF is it, ZF is its complement, CF is it.
    enum class CheckBitDirect { None, InZero, InNotZero, InCarry };
    CheckBitDirect check_bit_direct = CheckBitDirect::None;
    IR::Inst* FusedCheckBitTest(IR::Block& block) const;
    /// (fp_compare_flags) A select on an FPCompare's flags, and whether the guest NZCV has to be written for others to read.
    struct FPSelect {
        IR::Inst* inst = nullptr;
        bool write_nzcv = true;
    };
    FPSelect FindFPSelect(IR::Block& block, IR::Inst& compare) const;
    void EmitFPSelect(A64EmitContext& ctx, IR::Inst* compare, const FPSelect& select);
    void EmitFusedCheckBitTest(A64EmitContext& ctx, IR::Inst* inst);
    // (EglantinePS5, measurement) EDEN_JIT_CODE_DUMP (perf_map.h): the block being emitted's marks
    // (near and far code), the IR opcode that asked for each deferred / cold emit, its guest words.
    std::vector<CodeDumpMark> eden_dump_near, eden_dump_far;
    std::vector<u16> eden_dump_deferred_owner, eden_dump_far_owner;
    std::vector<u32> eden_dump_words;
    void (*memory_read_128)() = nullptr;
    void (*memory_write_128)() = nullptr;
    void (*memory_exclusive_write_128)() = nullptr;
};

}  // namespace Dynarmic::Backend::X64
