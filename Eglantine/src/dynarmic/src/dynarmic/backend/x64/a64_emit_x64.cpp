#include <cstring>
extern "C" bool eden_checkbit_flags;  // fast_paths.cmake
extern "C" bool eden_jit_frame_once;  // fast_paths.cmake, read before any JIT exists
extern "C" unsigned long long eden_checkbit_fused;
static thread_local const unsigned char* eden_checkbit_mark = nullptr;
extern "C" bool eden_light_dmb;  // fast_paths.cmake
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/a64_emit_x64.h"

#include <algorithm>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include "common/assert.h"
#include "common/common_types.h"
#include "dynarmic/ir/terminal.h"
#include "dynarmic/mcl/integer_of_size.hpp"
#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/nzcv_util.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/backend/x64/stack_layout.h"
#include "dynarmic/frontend/A64/a64_ir_emitter.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/common/eden_compile_stats.h"

// TODO: Have ARM flags in host flags and not have them use up GPR registers unless necessary.
// TODO: Actually implement that proper instruction selector you've always wanted to sweetheart.

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

A64EmitContext::A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block, SharedLabels& shared_labels)
    : EmitContext(reg_alloc, block, shared_labels)
    , conf(conf)
{}

A64::LocationDescriptor A64EmitContext::Location() const {
    return A64::LocationDescriptor{block.Location()};
}

bool A64EmitContext::IsSingleStep() const {
    return Location().SingleStepping();
}

FP::FPCR A64EmitContext::FPCR(bool fpcr_controlled) const {
    return fpcr_controlled ? Location().FPCR() : Location().FPCR().ASIMDStandardValue();
}

A64EmitX64::A64EmitX64(BlockOfCode& code, A64::UserConfig conf, A64::Jit* jit_interface)
        : EmitX64(code), conf(conf), jit_interface{jit_interface} {
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        size_t bits = conf.fast_dispatch_table_bits != 0 ? conf.fast_dispatch_table_bits : default_fast_dispatch_table_bits;
        bits = std::clamp<size_t>(bits, 8, 24);
        fast_dispatch_set_size = conf.fast_dispatch_set_associative ? fast_dispatch_ways : 1;
        fast_dispatch_table.resize(size_t(1) << bits);
        fast_dispatch_table_mask = u32(((size_t(1) << bits) - 1) * sizeof(FastDispatchEntry)) & ~u32(fast_dispatch_set_size * sizeof(FastDispatchEntry) - 1);
    }
    if (IbcEnabled()) {
        const size_t bits = std::clamp<size_t>(this->conf.indirect_branch_cache_bits, 8, 22);
        ibc_table.resize(size_t(1) << bits);
        ibc_mask = u32(((size_t(1) << bits) - 1) * sizeof(u64));
        ClearIbcTable();
    }
    code.elide_redundant_zext = conf.elide_redundant_zext;
    code.fp_memory_in_xmm = conf.fp_memory_in_xmm;
    code.fp_compare_flags = conf.fp_compare_flags && conf.reuse_host_flags && !conf.enable_cycle_counting;
    code.plain_fma = conf.plain_fma;
    code.short_add_sub = conf.short_add_sub;
    if (LimitRegister(conf))
        code.page_table_state_offset = offsetof(A64JitState, eden_page_table);
    if (conf.far_code && conf.far_code_pieces) {
        code.EnableFarPieces();
    } else if (conf.far_code) {
        code.EnableFarCode(conf.code_cache_size / 4);
    }
    GenMemory128Accessors();
    GenFastmemFallbacks();
    GenTerminalHandlers();
    code.PreludeComplete();
    ClearFastDispatchTable();

    if (conf.fastmem_pointer.has_value()) {
        exception_handler.SetFastmemCallback([this](u64 rip_) {
            return FastmemCallback(rip_);
        });
    }
}

A64EmitX64::~A64EmitX64() = default;

A64EmitX64::BlockDescriptor A64EmitX64::Emit(IR::Block& block, bool publish) noexcept {
    if (conf.very_verbose_debugging_output) [[unlikely]] {
        std::puts(IR::DumpBlock(block).c_str());
    }

    std::optional<EdenCompileStats::Scope> eden_stage{std::in_place, EdenCompileStats::EmitSetup};
    code.EnableWriting();
    // (EglantinePS5) An IR instruction's cold code (a memory access's fallback, an exclusive's, a link's stub) is under 200 bytes;
    // a floating-point operation's, with far_code_all, about 500.
    size_t most_cold = block.instructions.size() * 256 + 8192;
    if (conf.far_code_all) {
        for (const auto& inst : block.instructions) {
            if (inst.GetOpcode() >= IR::Opcode::FPAbs16 && inst.GetOpcode() <= IR::Opcode::FPVectorToUnsignedFixed64)
                most_cold += 1024;
        }
    }
    code.PrepareFarCode(most_cold);
    this->reg_alloc.Reset([this] {
        std::bitset<32> gprs = any_gpr;
        if (conf.fastmem_pointer)
            gprs.reset(size_t(HostLoc::R13));
        if (conf.page_table)
            gprs.reset(size_t(HostLoc::R14));
        return gprs;
    }(), any_xmm, conf.spill_to_free_gpr, conf.scratch_copy_to_free_reg,
       HostCallReturn(conf) ? std::optional<s32>{s32(offsetof(A64JitState, spill))} : std::nullopt);

    A64EmitContext ctx{conf, reg_alloc, block, shared_labels};
    // (EglantinePS5) The lists of deferred code keep their storage from block to block.
    ctx.deferred_emits = std::move(eden_deferred_spare);
    ctx.far_deferred_emits = std::move(eden_far_deferred_spare);

    // Fold Add64(base, disp) into the [r13 + base + disp] address of the fastmem access that is its
    // only use (unchecked 64-bit fastmem only: the sum then wraps exactly like the guest's).
    code.folded_address_adds.clear();
    if (conf.fold_address_offsets && conf.fastmem_address_space_bits == 64) {
        for (auto& inst : block.instructions) {
            switch (inst.GetOpcode()) {
            case IR::Opcode::A64ReadMemory8:
            case IR::Opcode::A64ReadMemory16:
            case IR::Opcode::A64ReadMemory32:
            case IR::Opcode::A64ReadMemory64:
            case IR::Opcode::A64WriteMemory8:
            case IR::Opcode::A64WriteMemory16:
            case IR::Opcode::A64WriteMemory32:
            case IR::Opcode::A64WriteMemory64:
                break;
            default:
                continue;
            }
            const IR::Value vaddr = inst.GetArg(1);
            if (vaddr.IsImmediate()) {
                continue;
            }
            IR::Inst* const add = vaddr.GetInst();
            if (add->GetOpcode() != IR::Opcode::Add64 || add->UseCount() != 1) {
                continue;
            }
            const IR::Value base = add->GetArg(0);
            const IR::Value offset = add->GetArg(1);
            const IR::Value carry = add->GetArg(2);
            if (base.IsImmediate() || !offset.IsImmediate() || !carry.IsImmediate() || carry.GetU1()) {
                continue;
            }
            const s64 disp = static_cast<s64>(offset.GetImmediateAsU64());
            if (disp < -0x7FFF'FFFF || disp > 0x7FFF'FFFF || !ShouldFastmem(ctx, &inst)) {
                continue;
            }
            code.folded_address_adds.emplace_back(add, static_cast<s32>(disp));
        }
    }

    PlanExitStores(block);
    PlanWindowAccesses(ctx, block);

    // Start emitting.
    pending_ibc_misses.clear();
    ibc_block_writes_fpcr = false;
    if (IbcEnabled()) {
        // The block's location descriptor in the 8 bytes before its 16-byte aligned entry: what
        // an indirect branch cache slot is checked against (EmitIbcSite).
        if (const size_t pad = (8 - reinterpret_cast<std::uintptr_t>(code.getCurr())) & 15)
            code.nop(pad);
        code.dq(block.Location().Value());
        for (const auto& inst : block.instructions) {
            if (inst.GetOpcode() == IR::Opcode::A64SetFPCR) {
                ibc_block_writes_fpcr = true;
                break;
            }
        }
    } else {
        code.align();
    }
    const auto* const entrypoint = code.getCurr();
    // (EglantinePS5, measurement) EDEN_JIT_CODE_DUMP (perf_map.h): which IR instruction each
    // stretch of the code came from, for the block's record in the dump.
    const bool dump = CodeDumpActive();
    const u8* dump_far_begin = nullptr;
    const auto dump_mark = [&](u16 kind, bool far = false) {
        auto& marks = far ? eden_dump_far : eden_dump_near;
        const u32 offset = u32(code.getCurr() - (far ? dump_far_begin : entrypoint));
        // A mark at the offset of the one before: that one emitted no code (pseudo-operations, identities).
        if (!marks.empty() && marks.back().offset == offset)
            marks.back().kind = kind;
        else
            marks.push_back({offset, kind});
    };
    if (dump) [[unlikely]] {
        eden_dump_near.clear();
        eden_dump_far.clear();
        eden_dump_deferred_owner.clear();
        eden_dump_far_owner.clear();
        dump_mark(CodeDumpPrologue);
    }
    eden_checkbit_mark = nullptr;
    code.nzcv_flags_pos = nullptr;
    code.nzcv_live_pos = nullptr;
    code.fp_compare_pos = nullptr;
    check_bit_in_zf = false;
    check_bit_direct = CheckBitDirect::None;
    call_return_target.reset();
    emitting_block = true;
    pending_link_stubs.clear();
    // (EglantinePS5, direct_conditional_exits) A block that ends in CBZ/CBNZ/TBZ/TBNZ: the test and SetCheckBit after it, emitted as one test.
    IR::Inst* const fused_test = FusedCheckBitTest(block);
    pending_exit_stubs.clear();
    // EglantinePS5's frame_once sets %rbp once in the dispatcher prologue (block_of_code.cpp);
    // upstream's omit_block_frame leaves it out altogether. Either keeps it out of the blocks.
    if (!eden_jit_frame_once && !conf.omit_block_frame) {
        code.mov(code.qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer)], rbp);
        code.lea(rbp, code.ptr[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer) - 8]);
    }

    DEBUG_ASSERT(block.GetCondition() == IR::Cond::AL);
    typedef void (EmitX64::*EmitHandlerFn)(EmitContext& context, IR::Inst* inst);
    constexpr EmitHandlerFn opcode_handlers[] = {
#define OPCODE(name, type, ...) &EmitX64::Emit##name,
#define A32OPC(name, type, ...)
#define A64OPC(name, type, ...)
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    };
    typedef void (A64EmitX64::*A64EmitHandlerFn)(A64EmitContext& context, IR::Inst* inst);
    constexpr A64EmitHandlerFn a64_handlers[] = {
#define OPCODE(...)
#define A32OPC(...)
#define A64OPC(name, type, ...) &A64EmitX64::EmitA64##name,
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    };

    eden_stage.emplace(EdenCompileStats::EmitInsts);
    IR::Inst* compare = nullptr;  // (fp_compare_flags) The FPCompare that is made together with the select after it.
    FPSelect select{};
    for (auto& inst : block.instructions) {
        auto const opcode = inst.GetOpcode();
        if (dump) [[unlikely]]
            dump_mark(u16(opcode));
        if (fused_test != nullptr) [[unlikely]] {
            if (check_bit_direct != CheckBitDirect::None)
                break;  // (the SetCheckBit after it, the block's last instruction: its bit is in the host flags)
            if (&inst == fused_test) {
                EmitFusedCheckBitTest(ctx, &inst);
                ctx.reg_alloc.EndOfAllocScope();
                continue;
            }
        }
        if (compare != nullptr) [[unlikely]] {
            if (&inst == select.inst) {
                EmitFPSelect(ctx, compare, select);
                compare = nullptr;
                goto finish_this_inst;
            }
            if (opcode == IR::Opcode::A64SetNZCV)
                continue;  // (the compare's: EmitFPSelect writes it where anything can read it)
        } else if (code.fp_compare_flags && (opcode == IR::Opcode::FPCompare32 || opcode == IR::Opcode::FPCompare64)) {
            select = FindFPSelect(block, inst);
            if (select.inst != nullptr) {
                compare = &inst;  // (its operands stay in use until then)
                continue;
            }
        }
        // Call the relevant Emit* member function.
        switch (opcode) {
#define OPCODE(name, type, ...) case IR::Opcode::name: goto opcode_branch;
#define A32OPC(name, type, ...)
#define A64OPC(name, type, ...) case IR::Opcode::A64##name: goto a64_branch;
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
        default:
            UNREACHABLE();
        }
opcode_branch:
        if (opcode == IR::Opcode::PushRSB)
            A64EmitX64::EmitPushRSB(ctx, &inst);
        else
            (this->*opcode_handlers[size_t(opcode)])(ctx, &inst);
        goto finish_this_inst;
a64_branch:
        (this->*a64_handlers[size_t(opcode) - std::size(opcode_handlers)])(ctx, &inst);
finish_this_inst:
        ctx.reg_alloc.EndOfAllocScope();
        if (dump) [[unlikely]] {
            // The deferred code this instruction asked for is its own (resize only appends).
            eden_dump_deferred_owner.resize(ctx.deferred_emits.size(), u16(opcode));
            eden_dump_far_owner.resize(ctx.far_deferred_emits.size(), u16(opcode));
        }
#ifndef NDEBUG
        if (conf.very_verbose_debugging_output)
            EmitVerboseDebuggingOutput(reg_alloc);
#endif
    }

    reg_alloc.AssertNoMoreUses();
    eden_stage.emplace(EdenCompileStats::EmitTerminal);
    if (dump) [[unlikely]]
        dump_mark(conf.enable_cycle_counting ? CodeDumpCycles : CodeDumpTerminal);
    if (conf.enable_cycle_counting) {
        EmitAddCycles(block.CycleCount());
        code.nzcv_live_pos = nullptr;
    }
    if (!eden_jit_frame_once && !conf.omit_block_frame) {
        // mov leaves the flags alone.
        const bool flags_live = code.nzcv_live_pos == code.getCurr();
        code.mov(rbp, code.qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer)]);
        if (flags_live)
            code.nzcv_live_pos = code.getCurr();
    }
    if (call_return_target && !ctx.IsSingleStep()) {
        if (dump) [[unlikely]]
            dump_mark(CodeDumpHostCall);
        EmitHostCall(*call_return_target);
    }
    call_return_target.reset();
    if (dump) [[unlikely]]
        dump_mark(CodeDumpTerminal);
    EmitTerminal(block.terminal, ctx.Location().SetSingleStepping(false), ctx.IsSingleStep());
    code.folded_address_adds.clear();
    code.nzcv_flags_pos = nullptr;
    code.nzcv_live_pos = nullptr;
    check_bit_in_zf = false;
    check_bit_direct = CheckBitDirect::None;
    code.int3();
    eden_stage.emplace(EdenCompileStats::EmitTail);
    const bool far_code = code.HasFarCode();
    if (far_code) {
        code.SwitchToFarCode();
    }
    const u8* const far_begin = code.getCurr();
    if (dump) [[unlikely]] {
        dump_far_begin = far_begin;
        dump_mark(CodeDumpTail, far_code);
    }
    FlushPendingExitStubs();
    FlushPendingIbcMisses();
    FlushPendingLinkStubs();
    emitting_block = false;
    if (dump) [[unlikely]] {
        size_t i = 0;
        for (auto& deferred_emit : ctx.far_deferred_emits) {
            dump_mark(u16(CodeDumpDeferred | (i < eden_dump_far_owner.size() ? eden_dump_far_owner[i] : 0x7FFF)), far_code);
            ++i;
            deferred_emit();
        }
    } else {
        for (auto& deferred_emit : ctx.far_deferred_emits)
            deferred_emit();
    }
    const bool all_far = far_code && conf.far_code_pieces && conf.far_code_all;
    if (all_far) {
        size_t i = 0;
        for (auto& deferred_emit : ctx.deferred_emits) {
            if (dump) [[unlikely]]
                dump_mark(u16(CodeDumpDeferred | (i < eden_dump_deferred_owner.size() ? eden_dump_deferred_owner[i] : 0x7FFF)), true);
            ++i;
            deferred_emit();
        }
        ctx.deferred_emits.clear();
    }
    const u8* const far_end = code.getCurr();
    if (far_code) {
        code.SwitchToNearCode();
    }
    if (dump) [[unlikely]] {
        size_t i = 0;
        for (auto& deferred_emit : ctx.deferred_emits) {
            dump_mark(u16(CodeDumpDeferred | (i < eden_dump_deferred_owner.size() ? eden_dump_deferred_owner[i] : 0x7FFF)));
            ++i;
            deferred_emit();
        }
        dump_mark(CodeDumpTail);
    } else {
        for (auto& deferred_emit : ctx.deferred_emits)
            deferred_emit();
    }
    code.int3();

    const size_t size = size_t(code.getCurr() - entrypoint);

    const A64::LocationDescriptor descriptor{block.Location()};
    const A64::LocationDescriptor end_location{block.EndLocation()};

    // EglantinePS5: the JIT publishes the block in its JitGroup (a64_interface.cpp).
    eden_range_first = descriptor.PC();
    eden_range_last = end_location.PC() - 1;
    const BlockDescriptor bdesc{entrypoint, size};
    // (EglantinePS5) Blocks are published by the JitGroup, not RegisterBlock: name them here for
    // the perf map (only with PERF_BUILDID_DIR; a cached flag check otherwise). Near code only.
    if (PerfMapActive()) {
        PerfMapRegister(entrypoint, entrypoint + size, fmt::format("a64_{:016x}", descriptor.PC()));
        if (far_code && far_end != far_begin)
            PerfMapRegister(far_begin, far_end, fmt::format("a64far_{:016x}", descriptor.PC()));
    }
    if (dump) [[unlikely]] {
        eden_dump_words.clear();
        for (u64 pc = descriptor.PC(); pc < end_location.PC() && eden_dump_words.size() < 1024; pc += 4) {
            const std::optional<u32> word = conf.callbacks->MemoryReadCode(pc);
            eden_dump_words.push_back(word ? *word : 0);
        }
        CodeDumpBlock record;
        record.guest_pc = descriptor.PC();
        record.guest_end_pc = end_location.PC();
        record.near_code = entrypoint;
        record.near_size = size;
        record.near_bytes = code.writableAddress(entrypoint);
        if (far_code) {
            record.far_code = far_begin;
            record.far_size = size_t(far_end - far_begin);
            record.far_bytes = code.writableAddress(far_begin);
        }
        record.near_marks = eden_dump_near.data();
        record.near_mark_count = eden_dump_near.size();
        record.far_marks = eden_dump_far.data();
        record.far_mark_count = far_code ? eden_dump_far.size() : 0;
        record.guest_words = eden_dump_words.data();
        record.guest_word_count = eden_dump_words.size();
        CodeDumpWrite(record);
    }
    if (publish) code.DisableWriting();
    shared_labels.clear();
    ctx.deferred_emits.clear();
    ctx.far_deferred_emits.clear();
    eden_deferred_spare = std::move(ctx.deferred_emits);
    eden_far_deferred_spare = std::move(ctx.far_deferred_emits);
    return bdesc;
}

void A64EmitX64::ClearCache() {
    EmitX64::ClearCache();
    exit_stubs.clear();
    pending_exit_stubs.clear();
    block_ranges.ClearCache();
    ClearFastDispatchTable();
    ClearIbcTable();
    fastmem_patch_info.clear();
}

void A64EmitX64::InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges) {
    InvalidateBasicBlocks(block_ranges.InvalidateRanges(ranges));
}

void A64EmitX64::ClearFastDispatchTable() {
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        std::fill(fast_dispatch_table.begin(), fast_dispatch_table.end(), FastDispatchEntry{});
    }
}

namespace {
// What an empty indirect branch cache slot points at: an "entry" whose header no location matches.
alignas(16) constinit u64 ibc_empty[2] = {JitGroup::dead_header, 0};
}  // namespace

void A64EmitX64::ClearIbcTable() {
    std::fill(ibc_table.begin(), ibc_table.end(), reinterpret_cast<u64>(&ibc_empty[1]));
}

u64* A64EmitX64::IbcHeaderWrite(const void* entrypoint) const {
    if (!IbcEnabled())
        return nullptr;
    return reinterpret_cast<u64*>(code.writableAddress(static_cast<const u8*>(entrypoint) - sizeof(u64)));
}

// The end of a block whose branch target is in the guest state's PC (BR, BLR): the site's slot
// names the block it went to last. Its header is compared with the location wanted (the PC
// masked as LocationDescriptor does, plus the block's FPCR bits, which such a block leaves
// alone), and the site's own indirect jump enters it. Like the shared handler it stands in for,
// the site checks for a halt first (halt_check_on_back_edges counts on it) and leaves the guest
// call frames alone.
void A64EmitX64::EmitIbcSite(const IR::LocationDescriptor& initial_location) {
    const u32 slot = u32(ibc_sites.fetch_add(1, std::memory_order_relaxed) * sizeof(u64)) & ibc_mask;
    Xbyak::Label* const miss = &shared_labels.emplace_back();
    code.cmp(dword[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
    code.jne(code.GetForceReturnFromRunCodeAddress());
    code.mov(rbx, qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)]);
    static_assert(A64::LocationDescriptor::pc_mask == (u64(1) << 56) - 1);
    code.shl(rbx, 8);
    code.shr(rbx, 8);
    const u64 fpcr_bits = A64::LocationDescriptor{initial_location}.SetPC(0).UniqueHash();
    if (fpcr_bits != 0) {
        code.mov(rcx, fpcr_bits);
        code.or_(rbx, rcx);
    }
    code.mov(rax, qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_ibc)]);
    code.mov(rax, qword[rax + slot]);
    code.cmp(rbx, qword[rax - sizeof(u64)]);
    code.jne(*miss, code.T_NEAR);
    if (conf.indirect_branch_cache_stats) {
        code.add(qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_ibc_hits)], 1);
    }
    code.jmp(rax);
    pending_ibc_misses.emplace_back(miss, slot);
}

// After the block (in far code where there is any): a site's miss names its slot to the handler.
void A64EmitX64::FlushPendingIbcMisses() {
    for (const auto& [label, slot] : pending_ibc_misses) {
        code.L(*label);
        code.mov(r9d, slot);
        code.jmp(terminal_handler_ibc_miss);
    }
    pending_ibc_misses.clear();
}

void A64EmitX64::GenTerminalHandlers() {
    // PC ends up in rcx, location_descriptor ends up in rbx
    //static_assert(ABI_ALL_CALLEE_SAVE.test(size_t(HostLoc::R12)));
    const auto calculate_location_descriptor = [this] {
        // This calculation has to match up with A64::LocationDescriptor::UniqueHash
        // TODO: Optimization is available here based on known state of fpcr.
        code.mov(rdi, qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)]);
        code.mov(rcx, A64::LocationDescriptor::pc_mask);
        code.and_(rcx, rdi);
        code.mov(ebx, dword[code.ABI_JIT_PTR + offsetof(A64JitState, fpcr)]);
        code.and_(ebx, A64::LocationDescriptor::fpcr_mask);
        code.shl(rbx, A64::LocationDescriptor::fpcr_shift);
        code.or_(rbx, rcx);
    };

    // With halt_check_on_back_edges forward links skip the halt check, so indirect branches
    // (the PC is already stored) take it.
    const auto check_halt = [this] {
        if (conf.halt_check_on_back_edges && !conf.enable_cycle_counting) {
            code.cmp(dword[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
            code.jne(code.GetForceReturnFromRunCodeAddress());
        }
    };

    Xbyak::Label fast_dispatch_cache_miss;
    Xbyak::Label rsb_cache_miss;

    code.align();
    terminal_handler_pop_rsb_hint = code.getCurr<const void*>();
    check_halt();
    calculate_location_descriptor();
    code.mov(eax, dword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)]);
    code.sub(eax, 1);
    code.and_(eax, u32(code.GetJitStateInfo().rsb_ptr_mask));
    code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)], eax);
    code.cmp(rbx, qword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_location_descriptors) + rax * sizeof(u64)]);
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.jne(rsb_cache_miss, code.T_NEAR);
    } else {
        code.jne(code.GetReturnFromRunCodeAddress());
    }
    code.mov(rax, qword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_codeptrs) + rax * sizeof(u64)]);
    code.jmp(rax);
    PerfMapRegister(terminal_handler_pop_rsb_hint, code.getCurr(), "a64_terminal_handler_pop_rsb_hint");

    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.align();
        terminal_handler_fast_dispatch_hint = code.getCurr<const void*>();
        check_halt();
        calculate_location_descriptor();
        code.L(rsb_cache_miss);
        if (IbcEnabled() && conf.indirect_branch_cache_stats) {
            code.add(qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_ibc_shared)], 1);
        }
        code.mov(r8, qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_fast_dispatch)]);
        //code.mov(r12, qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)]);
        code.mov(r12, rbx);
        if (code.HasHostFeature(HostFeature::SSE42)) {
            code.crc32(r12, r8);
        }
        code.and_(r12d, fast_dispatch_table_mask);
        code.lea(r12, ptr[r8 + r12]);
        for (size_t way = 0; way < fast_dispatch_set_size; ++way) {
            const size_t entry = way * sizeof(FastDispatchEntry);
            Xbyak::Label next_way;
            code.cmp(rbx, qword[r12 + entry + offsetof(FastDispatchEntry, location_descriptor)]);
            code.jne(way + 1 < fast_dispatch_set_size ? next_way : fast_dispatch_cache_miss, code.T_NEAR);
            code.jmp(ptr[r12 + entry + offsetof(FastDispatchEntry, code_ptr)]);
            code.L(next_way);
        }
        code.L(fast_dispatch_cache_miss);
        // Insert at way 0: the older ways move down one and the last one is dropped.
        for (size_t way = fast_dispatch_set_size - 1; way > 0; --way) {
            const size_t to = way * sizeof(FastDispatchEntry);
            const size_t from = to - sizeof(FastDispatchEntry);
            code.mov(rax, qword[r12 + from + offsetof(FastDispatchEntry, location_descriptor)]);
            code.mov(rcx, qword[r12 + from + offsetof(FastDispatchEntry, code_ptr)]);
            code.mov(qword[r12 + to + offsetof(FastDispatchEntry, location_descriptor)], rax);
            code.mov(qword[r12 + to + offsetof(FastDispatchEntry, code_ptr)], rcx);
        }
        code.mov(qword[r12 + offsetof(FastDispatchEntry, location_descriptor)], rbx);
        if (HostCallReturn(conf)) {
            // Compiling can clear the whole code cache, and the guest call frames hold return
            // addresses into it: drop them first (as the dispatcher does).
            code.mov(rsp, qword[code.ABI_JIT_PTR + offsetof(A64JitState, host_stack_base)]);
        }
        code.LookupBlock();
        code.mov(ptr[r12 + offsetof(FastDispatchEntry, code_ptr)], rax);
        code.jmp(rax);
        PerfMapRegister(terminal_handler_fast_dispatch_hint, code.getCurr(), "a64_terminal_handler_fast_dispatch_hint");

        if (IbcEnabled()) {
            // An indirect branch cache site missed: rbx is the location wanted, r9 the site's slot
            // offset; the site has checked for a halt. The fast dispatch table's lookup (and
            // the dispatcher's behind it) as above, then the slot takes the entry found when its
            // header says it is the block of that location: an entry from a table not flushed
            // yet may be an invalidated block's (entered once more, as before, but not kept),
            // and nothing without a header can match.
            Xbyak::Label found, table_miss, enter;
            code.align();
            terminal_handler_ibc_miss = code.getCurr<const void*>();
            code.add(qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_ibc_misses)], 1);
            code.mov(r8, qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_fast_dispatch)]);
            code.mov(r12, rbx);
            if (code.HasHostFeature(HostFeature::SSE42)) {
                code.crc32(r12, r8);
            }
            code.and_(r12d, fast_dispatch_table_mask);
            code.lea(r12, ptr[r8 + r12]);
            for (size_t way = 0; way < fast_dispatch_set_size; ++way) {
                const size_t entry = way * sizeof(FastDispatchEntry);
                Xbyak::Label next_way;
                code.cmp(rbx, qword[r12 + entry + offsetof(FastDispatchEntry, location_descriptor)]);
                code.jne(way + 1 < fast_dispatch_set_size ? next_way : table_miss, code.T_NEAR);
                code.mov(rax, qword[r12 + entry + offsetof(FastDispatchEntry, code_ptr)]);
                code.jmp(found, code.T_NEAR);
                code.L(next_way);
            }
            code.L(table_miss);
            // (The slot offset waits in the state across the call; rbx and r12 are callee-saved.)
            code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_ibc_slot)], r9);
            for (size_t way = fast_dispatch_set_size - 1; way > 0; --way) {
                const size_t to = way * sizeof(FastDispatchEntry);
                const size_t from = to - sizeof(FastDispatchEntry);
                code.mov(rax, qword[r12 + from + offsetof(FastDispatchEntry, location_descriptor)]);
                code.mov(rcx, qword[r12 + from + offsetof(FastDispatchEntry, code_ptr)]);
                code.mov(qword[r12 + to + offsetof(FastDispatchEntry, location_descriptor)], rax);
                code.mov(qword[r12 + to + offsetof(FastDispatchEntry, code_ptr)], rcx);
            }
            code.mov(qword[r12 + offsetof(FastDispatchEntry, location_descriptor)], rbx);
            if (HostCallReturn(conf)) {
                code.mov(rsp, qword[code.ABI_JIT_PTR + offsetof(A64JitState, host_stack_base)]);
            }
            code.LookupBlock();
            code.mov(ptr[r12 + offsetof(FastDispatchEntry, code_ptr)], rax);
            code.mov(r9, qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_ibc_slot)]);
            code.L(found);
            code.cmp(rbx, qword[rax - sizeof(u64)]);
            code.jne(enter);
            code.mov(r8, qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_ibc)]);
            code.mov(qword[r8 + r9], rax);
            code.L(enter);
            code.jmp(rax);
            PerfMapRegister(terminal_handler_ibc_miss, code.getCurr(), "a64_terminal_handler_ibc_miss");
        }

        code.align();
        fast_dispatch_table_lookup = code.getCurr<FastDispatchEntry& (*)(u64)>();
        code.mov(code.ABI_PARAM2, u64(fast_dispatch_table.data()));
        if (code.HasHostFeature(HostFeature::SSE42)) {
            code.crc32(code.ABI_PARAM1, code.ABI_PARAM2);
        }
        code.and_(code.ABI_PARAM1.cvt32(), fast_dispatch_table_mask);
        code.lea(code.ABI_RETURN, code.ptr[code.ABI_PARAM2 + code.ABI_PARAM1]);
        code.ret();
        PerfMapRegister(fast_dispatch_table_lookup, code.getCurr(), "a64_fast_dispatch_table_lookup");
    }
}

void A64EmitX64::EmitPushRSB(EmitContext& ctx, IR::Inst* inst) {
    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
        return;
    }
    if (HostCallReturn(conf)) {
        call_return_target = IR::LocationDescriptor{inst->GetArg(0).GetU64()};
        return;
    }

    // EglantinePS5: EmitX64::PushRSBHelper with the return target linked through the JitGroup
    // (jit_group.h): `mov rcx, imm64` with the immediate 8-byte aligned, relinked atomically.
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate());
    const IR::LocationDescriptor target{args[0].GetImmediateU64()};

    ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
    const Xbyak::Reg64 loc_desc_reg = ctx.reg_alloc.ScratchGpr(code);
    const Xbyak::Reg64 index_reg = ctx.reg_alloc.ScratchGpr(code);

    code.mov(index_reg.cvt32(), dword[code.ABI_JIT_PTR + code.GetJitStateInfo().offsetof_rsb_ptr]);
    code.mov(loc_desc_reg, target.Value());
    const std::size_t misalignment = (reinterpret_cast<std::uintptr_t>(code.getCurr()) + 2) & 7;
    if (misalignment)
        code.nop(8 - misalignment);
    {
        // Emitted unlinked; linked when the block is registered (JitGroup::Register).
        const auto* site = code.getCurr<const u8*>();
        const auto* unlinked = static_cast<const u8*>(code.GetReturnFromRunCodeAddress());
        code.db(0x48);  // mov rcx, imm64
        code.db(0xB9);
        code.dq(reinterpret_cast<u64>(unlinked));
        eden_pending_sites.push_back({target, {site, code.writableAddress(site), unlinked, JitGroup::SiteKind::Imm64At2}});
    }
    code.mov(qword[code.ABI_JIT_PTR + index_reg * 8 + code.GetJitStateInfo().offsetof_rsb_location_descriptors], loc_desc_reg);
    code.mov(qword[code.ABI_JIT_PTR + index_reg * 8 + code.GetJitStateInfo().offsetof_rsb_codeptrs], rcx);
    // Byte size hack
    DEBUG_ASSERT(code.GetJitStateInfo().rsb_ptr_mask <= 0xFF);
    code.add(index_reg.cvt32(), 1); //flags trashed, 1 single byte, haswell doesn't care
    code.and_(index_reg.cvt32(), u32(code.GetJitStateInfo().rsb_ptr_mask)); //trashes flags
    // Results ready and sort by least needed: give OOO some break
    code.mov(dword[code.ABI_JIT_PTR + code.GetJitStateInfo().offsetof_rsb_ptr], index_reg.cvt32());
}


void A64EmitX64::EmitA64SetCheckBit(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg8 to_store = ctx.reg_alloc.UseGpr(code, args[0]).cvt8();
    // Last instruction of a CheckBit block: only flag-neutral code (the %rbp restore) follows
    // before the terminal, so the bit can travel in ZF instead of the stack slot.
    if (conf.reuse_host_flags && !conf.enable_cycle_counting && &*ctx.block.instructions.rbegin() == inst &&
        std::holds_alternative<IR::Term::CheckBit>(ctx.block.GetTerminal())) {
        code.test(to_store, to_store);
        check_bit_in_zf = true;
        return;
    }
    code.mov(CheckBitAddress(), to_store);
    eden_checkbit_mark = nullptr;
    if (__atomic_load_n(&eden_checkbit_flags, __ATOMIC_RELAXED)) {
        // fast_paths.cmake: ZF for the CheckBit terminal, if nothing else follows.
        code.test(to_store, to_store);
        eden_checkbit_mark = code.getCurr();
    }
}

// EglantinePS5 block links (defined with the terminals below, in the same unnamed namespace).
enum class EdenLinkCheck { None, Halt, Cycles };
namespace {
void EdenEmitLink(A64EmitX64& e, IR::LocationDescriptor next, EdenLinkCheck check);
}  // namespace

Xbyak::Address A64EmitX64::CheckBitAddress() const {
    if (HostCallReturn(conf)) {
        return code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, check_bit)];
    }
    return code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)];
}

// Guest call frame (host_call_return), from the caller's rsp R down:
//   [R - 8]                   host return address: the landing code after the `call`
//   [R - 16]                  location descriptor of the guest return address
//   [R - 16 - shadow, R - 16) shadow space for the host calls the callee makes
// so the callee runs with rsp = R - HostCallFrameSize, 16-byte aligned like R.
void A64EmitX64::EmitHostCall(const IR::LocationDescriptor& return_target) {
    static_assert(HostCallFrameSize == 16 + ABI_SHADOW_SPACE);
    // Too deep (or frames left by returns that did not match): start again from no frames.
    code.cmp(rsp, qword[code.ABI_JIT_PTR + offsetof(A64JitState, host_stack_limit)]);
    code.cmovb(rsp, qword[code.ABI_JIT_PTR + offsetof(A64JitState, host_stack_base)]);
    Xbyak::Label frame;
    code.mov(rax, return_target.Value());
    code.call(frame);
    // Landing: a RET to the return address popped the frame, rsp is R again. EglantinePS5 links
    // it through the JitGroup like every other link (EdenEmitLink).
    EdenEmitLink(*this, return_target, EdenLinkCheck::None);
    code.L(frame);
    code.lea(rsp, ptr[rsp - (HostCallFrameSize - 8)]);
    code.mov(qword[rsp + ABI_SHADOW_SPACE], rax);
    // The terminal (the link to the callee) follows.
}

void A64EmitX64::EmitA64GetCFlag(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)]);
    code.shr(result, NZCV::x64_c_flag_bit);
    code.and_(result, 1);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.ScratchGpr(code).cvt32();

    code.mov(nzcv_raw, dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)]);

    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr(code).cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pext(nzcv_raw, nzcv_raw, tmp);
        code.shl(nzcv_raw, 28);
    } else {
        code.and_(nzcv_raw, NZCV::x64_mask);
        code.imul(nzcv_raw, nzcv_raw, NZCV::from_x64_multiplier);
        code.and_(nzcv_raw, NZCV::arm_mask);
    }

    ctx.reg_alloc.DefineValue(code, inst, nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.UseScratchGpr(code, args[0]).cvt32();

    code.shr(nzcv_raw, 28);
    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr(code).cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pdep(nzcv_raw, nzcv_raw, tmp);
    } else {
        code.imul(nzcv_raw, nzcv_raw, NZCV::to_x64_multiplier);
        code.and_(nzcv_raw, NZCV::x64_mask);
    }
    code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)], nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCV(A64EmitContext& ctx, IR::Inst* inst) {
    // Stored right after the Add/Sub that set it (nothing emitted in between): the host flags
    // stay equal to the stored NZCV until the next flag-changing instruction.
    const bool flags_live = conf.reuse_host_flags && code.nzcv_flags_pos != nullptr && code.nzcv_flags_pos == code.getCurr() &&
                            !inst->GetArg(0).IsImmediate() && code.nzcv_flags_inst == static_cast<const void*>(inst->GetArg(0).GetInst());
    // (fp_compare_flags) The same for the operands of the FPCompare before it: what follows is moves between GPRs and memory.
    const bool compared = code.fp_compare_pos != nullptr && code.fp_compare_pos == code.getCurr() && !inst->GetArg(0).IsImmediate() &&
                          code.fp_compare_inst == static_cast<const void*>(inst->GetArg(0).GetInst());
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 to_store = ctx.reg_alloc.UseScratchGpr(code, args[0]).cvt32();
    code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)], to_store);
    code.nzcv_live_pos = flags_live ? code.getCurr() : nullptr;
    code.fp_compare_pos = compared ? code.getCurr() : nullptr;
}

void A64EmitX64::EmitA64GetW(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();

    code.mov(result, dword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetX(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);

    code.mov(result, qword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetS(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movd(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetD(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movq(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetQ(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movaps(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetSP(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    code.mov(result, qword[code.ABI_JIT_PTR + offsetof(A64JitState, sp)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, dword[code.ABI_JIT_PTR + offsetof(A64JitState, fpcr)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

static u32 GetFPSRImpl(A64JitState* jit_state) {
    return jit_state->GetFpsr();
}

void A64EmitX64::EmitA64GetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, inst);
    code.LoadStatePointer(code.ABI_PARAM1);
    code.stmxcsr(code.dword[code.ABI_JIT_PTR + offsetof(A64JitState, guest_MXCSR)]);
    code.CallFunction(GetFPSRImpl);
}

void A64EmitX64::EmitA64SetW(A64EmitContext& ctx, IR::Inst* inst) {
    // Only movs below: live host flags stay live.
    const bool flags_live = code.nzcv_live_pos != nullptr && code.nzcv_live_pos == code.getCurr();
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else if (conf.elide_redundant_zext && !args[1].IsImmediate() && IsZeroExtendedU32Producer(args[1].GetInst())) {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[1]);
        code.mov(addr, to_store);
    } else {
        // TODO: zext tracking, xmm variant
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseScratchGpr(code, args[1]);
        code.mov(to_store.cvt32(), to_store.cvt32());
        code.mov(addr, to_store);
    }
    if (flags_live)
        code.nzcv_live_pos = code.getCurr();
}

void A64EmitX64::EmitA64SetX(A64EmitContext& ctx, IR::Inst* inst) {
    const bool flags_live = code.nzcv_live_pos != nullptr && code.nzcv_live_pos == code.getCurr();
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else if (args[1].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[1]);
        code.mov(addr, to_store);
    }
    if (flags_live)
        code.nzcv_live_pos = code.getCurr();
}

void A64EmitX64::EmitA64SetS(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
    const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm(code);
    // TODO: Optimize
    code.pxor(tmp, tmp);
    code.movss(tmp, to_store);
    code.movaps(addr, tmp);
}

void A64EmitX64::EmitA64SetD(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseScratchXmm(code, args[1]);
    code.movq(to_store, to_store);  // TODO: Remove when able
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetQ(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetSP(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, sp)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[0]);
        code.mov(addr, to_store);
    }
}

static void SetFPCRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpcr(value);
}

void A64EmitX64::EmitA64SetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0]);
    code.LoadStatePointer(code.ABI_PARAM1);
    code.CallFunction(SetFPCRImpl);
    code.ldmxcsr(code.dword[code.ABI_JIT_PTR + offsetof(A64JitState, guest_MXCSR)]);
}

static void SetFPSRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpsr(value);
}

void A64EmitX64::EmitA64SetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0]);
    code.LoadStatePointer(code.ABI_PARAM1);
    code.CallFunction(SetFPSRImpl);
    code.ldmxcsr(code.dword[code.ABI_JIT_PTR + offsetof(A64JitState, guest_MXCSR)]);
}

void A64EmitX64::EmitA64SetPC(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[0]);
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64CallSupervisor(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate());
    const u32 imm = args[0].GetImmediateU32();
    Devirtualize<&A64::UserCallbacks::CallSVC>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], imm);
    });
    // The kernel would have to execute ERET to get here, which would clear exclusive state.
    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExceptionRaised(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate() && args[1].IsImmediate());
    const u64 pc = args[0].GetImmediateU64();
    const u64 exception = args[1].GetImmediateU64();
    Devirtualize<&A64::UserCallbacks::ExceptionRaised>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], pc);
        code.mov(param[1], exception);
    });
}

void A64EmitX64::EmitA64DataCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[1], args[2]);
    Devirtualize<&A64::UserCallbacks::DataCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64InstructionCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0], args[1]);
    Devirtualize<&A64::UserCallbacks::InstructionCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64DataSynchronizationBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
    code.lfence();
}

void A64EmitX64::EmitA64DataMemoryBarrier(A64EmitContext&, IR::Inst*) {
    // fast_paths.cmake: a locked RMW of the block's own spill slot is a full fence.
    if (__atomic_load_n(&eden_light_dmb, __ATOMIC_RELAXED)) {
        code.lock();
        code.or_(code.dword[rsp], 0);
    } else {
        code.mfence();
    }
}

void A64EmitX64::EmitA64InstructionSynchronizationBarrier(A64EmitContext& ctx, IR::Inst*) {
    if (!conf.hook_isb) {
        return;
    }

    ctx.reg_alloc.HostCall(code, nullptr);
    Devirtualize<&A64::UserCallbacks::InstructionSynchronizationBarrierRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCNTFRQ(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.cntfrq_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetCNTPCT(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, inst);
    if (!conf.wall_clock_cntpct) {
        code.UpdateTicks();
    }
    Devirtualize<&A64::UserCallbacks::GetCNTPCT>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCTR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.ctr_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetDCZID(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.dczid_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidr_el0) {
        code.mov(result, qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_tpidr_el0)]);
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetTPIDRRO(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidrro_el0) {
        code.mov(result, qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_tpidrro_el0)]);
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64SetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(code, args[0]);
    const Xbyak::Reg64 addr = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidr_el0) {
        code.mov(addr, qword[code.ABI_JIT_PTR + offsetof(A64JitState, eden_tpidr_el0)]);
        code.mov(qword[addr], value);
    }
}

std::string A64EmitX64::LocationDescriptorToFriendlyName(const IR::LocationDescriptor& ir_descriptor) const {
    const A64::LocationDescriptor descriptor{ir_descriptor};
    return fmt::format("a64_{:016X}_fpcr{:08X}",
                       descriptor.PC(),
                       descriptor.FPCR().Value());
}

namespace {
bool EmitTerminalImpl(A64EmitX64& e, IR::Term::ReturnToDispatch, IR::LocationDescriptor, bool) {
    e.code.ReturnFromRunCode();
    return true;
}

// EglantinePS5: direct branches between blocks go through the process's JitGroup (jit_group.h).
// The branch's 32-bit displacement is 4-byte aligned, so linking it when `next` gets compiled
// (by any core) and unlinking it when `next` is invalidated are single atomic stores; while
// unlinked it jumps to a stub that stores next's PC and returns to the dispatcher. Sites are
// emitted unlinked and resolved when the block is registered.
void EdenEmitLink(A64EmitX64& e, IR::LocationDescriptor next, EdenLinkCheck check) {
    BlockOfCode& code = e.code;
    const u64 next_pc = A64::LocationDescriptor{next}.PC();
    if (check == EdenLinkCheck::Halt)
        code.cmp(dword[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
    else if (check == EdenLinkCheck::Cycles)
        code.cmp(qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, cycles_remaining)], 0);
    const std::size_t opcode = check == EdenLinkCheck::None ? 1 : 2;
    const std::size_t misalignment = (reinterpret_cast<std::uintptr_t>(code.getCurr()) + opcode) & 3;
    if (misalignment)
        code.nop(4 - misalignment);
    const auto* site = code.getCurr<const u8*>();
    if (e.emitting_block && code.HasFarCode() && e.conf.far_code_pieces) {
        // (EglantinePS5, far_code_pieces) The stubs are cold code: FlushPendingLinkStubs.
        Xbyak::Label* const cold = &e.shared_labels.emplace_back();
        if (check == EdenLinkCheck::Halt)
            code.jz(*cold, code.T_NEAR);
        else if (check == EdenLinkCheck::Cycles)
            code.jg(*cold, code.T_NEAR);
        else
            code.jmp(*cold, code.T_NEAR);
        Xbyak::Label* stopped = nullptr;
        if (check != EdenLinkCheck::None) {
            stopped = &e.shared_labels.emplace_back();
            code.jmp(*stopped, code.T_NEAR);
        }
        e.AddPendingLink(next, site, check == EdenLinkCheck::None ? JitGroup::SiteKind::Rel32At1 : JitGroup::SiteKind::Rel32At2, cold, stopped);
        return;
    }
    Xbyak::Label stub;
    if (check == EdenLinkCheck::Halt)
        code.jz(stub, code.T_NEAR);
    else if (check == EdenLinkCheck::Cycles)
        code.jg(stub, code.T_NEAR);
    else
        code.jmp(stub, code.T_NEAR);
    if (check != EdenLinkCheck::None) {
        // Halted, or out of cycles: leave the JIT with next's PC.
        code.mov(rax, next_pc);
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.ForceReturnFromRunCode();
    }
    code.L(stub);
    code.mov(rax, next_pc);
    code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
    code.ReturnFromRunCode();
    // Linked when the block is registered (JitGroup::Register), under the group's lock.
    e.eden_pending_sites.push_back({next, {site, code.writableAddress(site), stub.getAddress(),
                                           check == EdenLinkCheck::None ? JitGroup::SiteKind::Rel32At1 : JitGroup::SiteKind::Rel32At2}});
}

// A link to a higher guest PC cannot close a loop on its own: every cycle of blocks contains a
// link to the same or a lower start PC, or an indirect branch, and those check for a halt.
bool IsForwardLink(const A64EmitX64& e, const IR::LocationDescriptor& next, const IR::LocationDescriptor& initial_location) {
    return e.conf.halt_check_on_back_edges && !e.conf.enable_cycle_counting &&
           A64::LocationDescriptor{next}.PC() > A64::LocationDescriptor{initial_location}.PC();
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::LinkBlock terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    // Used for patches and linking
    if (e.conf.HasOptimization(OptimizationFlag::BlockLinking) && !is_single_step) {
        EdenEmitLink(e, terminal.next,
                     e.conf.enable_cycle_counting                          ? EdenLinkCheck::Cycles
                     : IsForwardLink(e, terminal.next, initial_location) ? EdenLinkCheck::None
                                                                           : EdenLinkCheck::Halt);
    } else {
        e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        e.code.mov(qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::LinkBlockFast terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    if (e.conf.HasOptimization(OptimizationFlag::BlockLinking) && !is_single_step) {
        // Unchecked before; with halt_check_on_back_edges a back edge checks for a halt.
        EdenEmitLink(e, terminal.next,
                     e.conf.halt_check_on_back_edges && !e.conf.enable_cycle_counting &&
                             !IsForwardLink(e, terminal.next, initial_location)
                         ? EdenLinkCheck::Halt
                         : EdenLinkCheck::None);
    } else {
        e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        e.code.mov(qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::PopRSBHint, IR::LocationDescriptor initial_location, bool is_single_step) {
    if (HostCallReturn(e.conf) && e.conf.HasOptimization(OptimizationFlag::ReturnStackBuffer) && !is_single_step) {
        // Host `ret` when the guest returns to the address the innermost frame's call pushed:
        // its location descriptor is the PC masked to pc_mask plus this block's FPCR bits (an
        // RET does not change the FPCR). Else the frame stays and the fast dispatcher runs.
        e.code.cmp(dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
        e.code.jne(e.code.GetForceReturnFromRunCodeAddress());
        e.code.mov(rax, qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)]);
        static_assert(A64::LocationDescriptor::pc_mask == (u64(1) << 56) - 1);
        e.code.shl(rax, 8);
        e.code.shr(rax, 8);
        const u64 fpcr_bits = A64::LocationDescriptor{initial_location}.SetPC(0).UniqueHash();
        if (fpcr_bits != 0) {
            e.code.mov(rcx, fpcr_bits);
            e.code.or_(rax, rcx);
        }
        e.code.cmp(rax, qword[rsp + ABI_SHADOW_SPACE]);
        if (e.conf.HasOptimization(OptimizationFlag::FastDispatch)) {
            e.code.jne(e.terminal_handler_fast_dispatch_hint);
        } else {
            e.code.jne(e.code.GetReturnFromRunCodeAddress());
        }
        e.code.lea(rsp, ptr[rsp + (HostCallFrameSize - 8)]);
        e.code.ret();
        return true;
    }
    if (e.conf.HasOptimization(OptimizationFlag::ReturnStackBuffer) && !is_single_step) {
        e.code.jmp(e.terminal_handler_pop_rsb_hint);
    } else {
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::FastDispatchHint, IR::LocationDescriptor initial_location, bool is_single_step) {
    if (!e.conf.HasOptimization(OptimizationFlag::FastDispatch) || is_single_step) {
        e.code.ReturnFromRunCode();
    } else if (e.terminal_handler_ibc_miss && !e.ibc_block_writes_fpcr) {
        e.EmitIbcSite(initial_location);
    } else {
        e.code.jmp(e.terminal_handler_fast_dispatch_hint);
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    switch (terminal.if_) {
    case IR::Cond::AL:
    case IR::Cond::NV:
        e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
        break;
    default:
        // (EglantinePS5, direct_conditional_exits) The exit to a higher PC is the jcc itself; the other one follows it.
        if (const auto* const then_ = e.DirectExit(terminal.then_, initial_location, is_single_step)) {
            const IR::Cond cond = terminal.if_;
            const IR::Cond jump = e.EmitCondFlags(cond);
            e.EmitDirectExit(*then_, [&](Xbyak::Label& to) { e.EmitCondJump(jump, to); });
            e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
            break;
        }
        if (const auto* const else_ = e.DirectExit(terminal.else_, initial_location, is_single_step)) {
            const IR::Cond cond = static_cast<IR::Cond>(size_t(terminal.if_) ^ 1);
            const IR::Cond jump = e.EmitCondFlags(cond);
            e.EmitDirectExit(*else_, [&](Xbyak::Label& to) { e.EmitCondJump(jump, to); });
            e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
            break;
        }
        Xbyak::Label pass = e.EmitCond(terminal.if_);
        e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
        e.code.L(pass);
        e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
        break;
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    Xbyak::Label fail;
    // fast_paths.cmake: the setter's test still holds when the only code since is
    // Emit's frame-pointer restore, mov rbp, [rsp + 0x418].
    static constexpr unsigned char restore_rbp[] = {0x48, 0x8B, 0xAC, 0x24, 0x18, 0x04, 0x00, 0x00};
    constexpr bool restore_layout = ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer) == 0x418;
    const unsigned char* const mark = eden_checkbit_mark;
    eden_checkbit_mark = nullptr;
    // With the frame pointer set once per entry (jit_frame_once) nothing follows the setter at all.
    const auto direct = e.check_bit_direct;
    e.check_bit_direct = A64EmitX64::CheckBitDirect::None;
    if (direct != A64EmitX64::CheckBitDirect::None) {
        // EmitFusedCheckBitTest left the bit in ZF or CF.
    } else if (e.check_bit_in_zf) {
        // EmitA64SetCheckBit left `test bit, bit`: ZF set means the bit is clear.
        e.check_bit_in_zf = false;
    } else if ((mark && eden_jit_frame_once && e.code.getCurr() == mark) ||
        (restore_layout && mark && e.code.getCurr() == mark + sizeof(restore_rbp) &&
         std::memcmp(mark, restore_rbp, sizeof(restore_rbp)) == 0)) {
        __atomic_fetch_add(&eden_checkbit_fused, 1, __ATOMIC_RELAXED);
    } else {
        e.code.cmp(e.CheckBitAddress(), u8(0));
    }
    // To `to` when the bit is `set`.
    const auto jump = [&](bool set, Xbyak::Label& to) {
        if (direct == A64EmitX64::CheckBitDirect::InCarry)
            set ? e.code.jc(to, e.code.T_NEAR) : e.code.jnc(to, e.code.T_NEAR);
        else if ((direct == A64EmitX64::CheckBitDirect::InZero) == set)
            e.code.jz(to, e.code.T_NEAR);
        else
            e.code.jnz(to, e.code.T_NEAR);
    };
    if (const auto* const then_ = e.DirectExit(terminal.then_, initial_location, is_single_step)) {
        e.EmitDirectExit(*then_, [&](Xbyak::Label& to) { jump(true, to); });
        e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
        return true;
    }
    if (const auto* const else_ = e.DirectExit(terminal.else_, initial_location, is_single_step)) {
        e.EmitDirectExit(*else_, [&](Xbyak::Label& to) { jump(false, to); });
        e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
        return true;
    }
    jump(false, fail);
    e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
    e.code.L(fail);
    e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    e.code.cmp(dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
    e.code.jne(e.code.GetForceReturnFromRunCodeAddress());
    e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
    return true;
}

}

bool A64EmitX64::EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept {
    if (auto const x = std::get_if<IR::Term::ReturnToDispatch>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::LinkBlock>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::LinkBlockFast>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::PopRSBHint>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::FastDispatchHint>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    UNREACHABLE();
}

bool A64EmitX64::EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept {
    if (auto const x = std::get_if<IR::Term::LeafTerminal>(&terminal))
        return EmitLeafTerminal(*x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::If>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::CheckBit>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::CheckHalt>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    UNREACHABLE();
}

// (EglantinePS5, direct_conditional_exits) The target of `terminal` when its link needs no check (EdenLinkCheck::None: a higher PC), so
// that a jcc can be the link; else nullptr.
const IR::LocationDescriptor* A64EmitX64::DirectExit(const IR::Term::LeafTerminal& terminal, const IR::LocationDescriptor& initial_location, bool is_single_step) const {
    if (!conf.direct_conditional_exits || conf.enable_cycle_counting || is_single_step || !conf.HasOptimization(OptimizationFlag::BlockLinking))
        return nullptr;
    const IR::LocationDescriptor* next = nullptr;
    if (const auto* const link = std::get_if<IR::Term::LinkBlock>(&terminal))
        next = &link->next;
    else if (const auto* const fast = std::get_if<IR::Term::LinkBlockFast>(&terminal))
        next = &fast->next;
    return next != nullptr && IsForwardLink(*this, *next, initial_location) ? next : nullptr;
}

// `jump` emits the jcc (0F 8x rel32) to the label it is given, the flags being set. The displacement is 4-byte aligned, as EdenEmitLink's.
template<typename F>
void A64EmitX64::EmitDirectExit(const IR::LocationDescriptor& next, F jump) {
    const std::size_t misalignment = (reinterpret_cast<std::uintptr_t>(code.getCurr()) + 2) & 3;
    if (misalignment)
        code.nop(4 - misalignment);  // (the flags stay)
    const auto* const site = code.getCurr<const u8*>();
    Xbyak::Label* const stub = &shared_labels.emplace_back();
    jump(*stub);
    ASSERT(code.getCurr<const u8*>() == site + 6);
    AddPendingLink(next, site, JitGroup::SiteKind::Rel32At2, stub, nullptr);
}

void A64EmitX64::AddPendingLink(const IR::LocationDescriptor& next, const u8* site, JitGroup::SiteKind kind, Xbyak::Label* stub, Xbyak::Label* stopped) {
    ASSERT(emitting_block);
    pending_link_stubs.push_back({stub, stopped, eden_pending_sites.size(), A64::LocationDescriptor{next}.PC()});
    eden_pending_sites.push_back({next, {site, code.writableAddress(site), nullptr, kind}});  // (its stub: FlushPendingLinkStubs)
}

void A64EmitX64::FlushPendingLinkStubs() {
    for (const auto& link : pending_link_stubs) {
        if (link.stopped != nullptr) {
            // Halted, or out of cycles: leave the JIT with the target's PC.
            code.L(*link.stopped);
            code.mov(rax, link.pc);
            code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
            code.ForceReturnFromRunCode();
        }
        code.L(*link.stub);
        eden_pending_sites[link.site].site.unlinked = code.getCurr<const u8*>();
        code.mov(rax, link.pc);
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.ReturnFromRunCode();
    }
    pending_link_stubs.clear();
}

// (EglantinePS5, direct_conditional_exits) The IsZero or TestBit whose only use is the SetCheckBit after it, the block's last instruction,
// for a block that ends in a CheckBit terminal; else nullptr. Only where nothing is emitted between them and the terminal.
IR::Inst* A64EmitX64::FusedCheckBitTest(IR::Block& block) const {
    if (!conf.direct_conditional_exits || !conf.reuse_host_flags || conf.enable_cycle_counting || !conf.omit_block_frame ||
        !std::holds_alternative<IR::Term::CheckBit>(block.GetTerminal()) || block.instructions.size() < 2)
        return nullptr;
    auto at = block.instructions.rbegin();
    const IR::Inst& set = *at;
    if (set.GetOpcode() != IR::Opcode::A64SetCheckBit || set.GetArg(0).IsImmediate())
        return nullptr;
    IR::Inst& test = *++at;
    const bool known = test.GetOpcode() == IR::Opcode::IsZero32 || test.GetOpcode() == IR::Opcode::IsZero64 || test.GetOpcode() == IR::Opcode::TestBit;
    return known && set.GetArg(0).GetInst() == &test && test.UseCount() == 1 && !test.GetArg(0).IsImmediate() ? &test : nullptr;
}

void A64EmitX64::EmitFusedCheckBitTest(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(code, args[0]);
    switch (inst->GetOpcode()) {
    case IR::Opcode::IsZero32:
        code.test(value.cvt32(), value.cvt32());
        check_bit_direct = CheckBitDirect::InZero;
        break;
    case IR::Opcode::IsZero64:
        code.test(value, value);
        check_bit_direct = CheckBitDirect::InZero;
        break;
    default: {
        const u8 bit = args[1].GetImmediateU8();
        if (bit < 32) {
            code.test(value.cvt32(), u32(1) << bit);
            check_bit_direct = CheckBitDirect::InNotZero;
        } else {
            code.bt(value, bit);
            check_bit_direct = CheckBitDirect::InCarry;
        }
        break;
    }
    }
    code.nzcv_live_pos = nullptr;
}

// (fp_compare_flags; from Lichii #3679 and #3682, which adapt Headchii's floating-point comparison change) The select that takes
// the flags of `compare`, an FPCompare, with only register reads between them, which can neither fault nor leave the block.
A64EmitX64::FPSelect A64EmitX64::FindFPSelect(IR::Block& block, IR::Inst& compare) const {
    using enum IR::Opcode;
    auto it = IR::Block::iterator{compare};
    const auto end = block.instructions.end();
    if (compare.UseCount() != 1 || ++it == end || it->GetOpcode() != A64SetNZCV || it->GetArg(0).IsImmediate() || it->GetArg(0).GetInst() != &compare)
        return {};
    const auto reads = [](IR::Opcode op) {
        return op == A64GetW || op == A64GetX || op == A64GetS || op == A64GetD || op == A64GetQ || op == LeastSignificantWord ||
               op == VectorGetElement32 || op == VectorGetElement64 || op == VectorZeroUpper;
    };
    while (++it != end && reads(it->GetOpcode())) {
    }
    if (it == end || (it->GetOpcode() != ConditionalSelect32 && it->GetOpcode() != ConditionalSelect64) ||
        it->GetArg(0).GetCond() == IR::Cond::AL || it->GetArg(0).GetCond() == IR::Cond::NV || it->GetArg(1).IsImmediate() || it->GetArg(2).IsImmediate())
        return {};
    FPSelect found{&*it, true};
    // The guest's flags need not be written when the block writes them again before anything reads them, faults or leaves.
    while (++it != end) {
        switch (it->GetOpcode()) {
        case A64SetNZCV:
            found.write_nzcv = false;
            return found;
        case A64SetW: case A64SetX: case A64SetS: case A64SetD: case A64SetQ:
        case ZeroExtendWordToLong: case ZeroExtendLongToQuad:
        case FPCompare32: case FPCompare64:
        case FPAdd32: case FPAdd64: case FPSub32: case FPSub64: case FPMul32: case FPMul64: case FPNeg32: case FPNeg64: case FPAbs32: case FPAbs64:
        case Sub32: case Sub64: case Add32: case Add64: case GetNZCVFromOp:
            break;
        default:
            if (!reads(it->GetOpcode()))
                return found;
        }
    }
    return found;
}

void A64EmitX64::EmitFPSelect(A64EmitContext& ctx, IR::Inst* compare, const FPSelect& select) {
    using enum IR::Cond;
    auto cmp = ctx.reg_alloc.GetArgumentInfo(compare);
    auto args = ctx.reg_alloc.GetArgumentInfo(select.inst);
    const bool wide = compare->GetOpcode() == IR::Opcode::FPCompare64, signals = cmp[2].GetImmediateU1();
    const int bits = select.inst->GetOpcode() == IR::Opcode::ConditionalSelect32 ? 32 : 64;
    const IR::Cond cond = args[0].GetImmediateCond();
    const bool vectors = code.HasHostFeature(HostFeature::AVX) && args[1].IsInXmm(ctx.reg_alloc) && args[2].IsInXmm(ctx.reg_alloc) && (bits == 64) == wide;

    std::optional<Xbyak::Reg64> nzcv;
    if (select.write_nzcv) {
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RCX);
        nzcv = ctx.reg_alloc.ScratchGpr(code);
    }
    const Xbyak::Xmm a = ctx.reg_alloc.UseXmm(code, cmp[0]), b = ctx.reg_alloc.UseXmm(code, cmp[1]);
    const auto write_nzcv = [&] {
        if (!nzcv)
            return;
        EmitFPHostCompare(code, a, b, wide, signals);
        EmitNZCVFromFPFlags(code, *nzcv);
        code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)], nzcv->cvt32());
    };

    if (vectors) {
        const Xbyak::Xmm then_ = ctx.reg_alloc.UseXmm(code, args[1]), else_ = ctx.reg_alloc.UseXmm(code, args[2]);
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
        write_nzcv();
        // The quiet VCMP predicates in ARM condition order. Bit 4 makes one signal, as FCMPE does, with the same results.
        //                                  EQ    NE    CS    CC    MI    PL    VS    VC    HI    LS    GE    LT    GT    LE
        static constexpr u8 predicates[]{0x00, 0x04, 0x15, 0x11, 0x11, 0x15, 0x03, 0x07, 0x16, 0x12, 0x1d, 0x19, 0x1e, 0x1a};
        const u8 predicate = u8(predicates[size_t(cond)] ^ (signals ? 0x10 : 0));
        if (wide) {
            code.vcmpsd(result, a, b, predicate);
            code.vblendvpd(result, else_, then_, result);
        } else {
            code.vcmpss(result, a, b, predicate);
            code.vblendvps(result, else_, then_, result);
        }
        ctx.reg_alloc.DefineValue(code, select.inst, result);
    } else {
        // EQ is made as "not (NE)", so that one CMOV on PF takes the unordered case.
        const bool inverse = cond == EQ;
        const Xbyak::Reg then_ = ctx.reg_alloc.UseGpr(code, args[inverse ? 2 : 1]).changeBit(bits);
        const Xbyak::Reg result = ctx.reg_alloc.UseScratchGpr(code, args[inverse ? 1 : 2]).changeBit(bits);
        write_nzcv();
        const bool swap = cond == MI || cond == PL || cond == CC || cond == CS || cond == HI || cond == LS;  // (as EmitFPCompareForCond)
        EmitFPHostCompare(code, swap ? b : a, swap ? a : b, wide, signals);
        switch (cond) {
        case EQ: case NE: code.cmovne(result, then_); code.cmovp(result, then_); break;
        case VS: code.cmovp(result, then_); break;
        case VC: code.cmovnp(result, then_); break;
        case MI: case CC: case GT: code.cmova(result, then_); break;
        case PL: case CS: case LE: code.cmovbe(result, then_); break;
        case HI: case LT: code.cmovb(result, then_); break;
        case LS: case GE: code.cmovae(result, then_); break;
        default: UNREACHABLE();
        }
        ctx.reg_alloc.DefineValue(code, select.inst, result);
    }
    code.nzcv_live_pos = nullptr;
    code.NoteFPCompare(nullptr, a, b, wide, signals);
    if (!select.write_nzcv)
        code.fp_compare_pos = nullptr;
}

Xbyak::Label* A64EmitX64::PendingExitStub(const IR::LocationDescriptor& target) {
    for (const auto& [value, label] : pending_exit_stubs) {
        if (value == target.Value()) {
            return label;
        }
    }
    Xbyak::Label* const label = &shared_labels.emplace_back();
    pending_exit_stubs.emplace_back(target.Value(), label);
    return label;
}

void A64EmitX64::EnsureExitStub(const IR::LocationDescriptor& target) {
    if (!exit_stubs.contains(target.Value())) {
        PendingExitStub(target);
    }
}

void A64EmitX64::FlushPendingExitStubs() {
    for (const auto& [value, label] : pending_exit_stubs) {
        code.L(*label);
        exit_stubs[value] = code.getCurr<CodePtr>();
        code.mov(rax, A64::LocationDescriptor{IR::LocationDescriptor{value}}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.ReturnFromRunCode();
    }
    pending_exit_stubs.clear();
}

void A64EmitX64::EmitUnlinkedExit(const IR::LocationDescriptor& target) {
    if (conf.compact_block_exits) {
        // The stub returns through the dispatcher, which also returns when a halt is pending.
        if (const auto it = exit_stubs.find(target.Value()); it != exit_stubs.end()) {
            code.jmp(it->second, code.T_NEAR);
        } else {
            ASSERT(emitting_block);
            code.jmp(*PendingExitStub(target), code.T_NEAR);
        }
        return;
    }
    code.mov(rax, A64::LocationDescriptor{target}.PC());
    code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
    code.ForceReturnFromRunCode();
}

// Compact exits: a 5/6-byte rel32 jump to the target block, or to the target's shared exit stub
// while unlinked. Every site gets its stub at first emission, so Unpatch always finds one.
#define COMPACT_PATCH(JCC, SIZE)                                                                    \
    if (conf.compact_block_exits) {                                                                 \
        if (emitting_block) {                                                                       \
            EnsureExitStub(target_desc);                                                            \
        }                                                                                           \
        if (target_code_ptr) {                                                                      \
            code.JCC(target_code_ptr);                                                              \
        } else if (const auto it = exit_stubs.find(target_desc.Value()); it != exit_stubs.end()) { \
            code.JCC(it->second);                                                                   \
        } else {                                                                                    \
            ASSERT(emitting_block);                                                                 \
            code.JCC(*PendingExitStub(target_desc), code.T_NEAR);                                   \
        }                                                                                           \
        code.EnsurePatchLocationSize(patch_location, SIZE);                                         \
        return;                                                                                     \
    }

void A64EmitX64::EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    COMPACT_PATCH(jg, 6)
    if (target_code_ptr) {
        code.jg(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.jg(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 23);
}

void A64EmitX64::EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    COMPACT_PATCH(jz, 6)
    if (target_code_ptr) {
        code.jz(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.jz(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 23);
}

void A64EmitX64::EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    COMPACT_PATCH(jmp, 5)
    if (target_code_ptr) {
        code.jmp(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.jmp(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 22);
}

#undef COMPACT_PATCH

void A64EmitX64::EmitPatchMovRcx(CodePtr target_code_ptr) {
    if (!target_code_ptr) {
        target_code_ptr = code.GetReturnFromRunCodeAddress();
    }
    const CodePtr patch_location = code.getCurr();
    code.mov(code.rcx, u64(target_code_ptr));
    code.EnsurePatchLocationSize(patch_location, 10);
}

void A64EmitX64::ClearFastDispatchEntry(u64 location) {
    if (!fast_dispatch_table_lookup)
        return;
    FastDispatchEntry* const set = &(*fast_dispatch_table_lookup)(location);
    for (size_t way = 0; way < fast_dispatch_set_size; ++way) {
        if (set[way].location_descriptor == location) {
            set[way] = {};
        }
    }
}

void A64EmitX64::Unpatch(const IR::LocationDescriptor& location) {
    EmitX64::Unpatch(location);
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        // Prelude occupies separate RX pages throughout guest-code patching.
        FastDispatchEntry* const set = &(*fast_dispatch_table_lookup)(location.Value());
        for (size_t way = 0; way < fast_dispatch_set_size; ++way) {
            if (set[way].location_descriptor == location.Value()) {
                set[way] = {};
            }
        }
    }
}

// (EglantinePS5) UserConfig::store_at_side_exits. A64GetSetElimination leaves a Set that a later one of the block replaces when
// a side exit lies between them. Such a Set goes, and each of those exits gets an A64EdenExitStore of its value right after it.
// Nothing else may see the register between the two: a Get left there (of another width) or an instruction that hands the guest
// state to the emulator keeps the Set where it is.
void A64EmitX64::PlanExitStores(IR::Block& block) {
    using Iterator = IR::Block::iterator;
    exit_stores.reset();
    if (!conf.store_at_side_exits)
        return;
    struct Pending {
        std::optional<Iterator> set;
        size_t exits_before = 0;
    };
    std::array<Pending, 31 + 32 + 1> pending;
    boost::container::small_vector<IR::Inst*, 16> exits;
    const auto index_of = [](const IR::Inst& inst) -> std::optional<size_t> {
        switch (inst.GetOpcode()) {
        case IR::Opcode::A64GetW:
        case IR::Opcode::A64GetX:
        case IR::Opcode::A64SetW:
        case IR::Opcode::A64SetX: return A64::RegNumber(inst.GetArg(0).GetA64RegRef());
        case IR::Opcode::A64GetS:
        case IR::Opcode::A64GetD:
        case IR::Opcode::A64GetQ:
        case IR::Opcode::A64SetS:
        case IR::Opcode::A64SetD:
        case IR::Opcode::A64SetQ: return 31 + A64::VecNumber(inst.GetArg(0).GetA64VecRef());
        case IR::Opcode::A64GetSP:
        case IR::Opcode::A64SetSP: return 63;
        default: return std::nullopt;
        }
    };
    for (auto it = block.instructions.begin(); it != block.instructions.end();) {
        const Iterator at = it++;
        IR::Inst& inst = *at;
        const IR::Opcode op = inst.GetOpcode();
        if (op == IR::Opcode::A64SideExit) {
            exits.push_back(&inst);
            continue;
        }
        const auto index = index_of(inst);
        if (!index) {
            if (IR::CausesCPUException(op) || op == IR::Opcode::CallHostFunction || op == IR::Opcode::A64SetPC
                || op == IR::Opcode::A64DataCacheOperationRaised || op == IR::Opcode::A64InstructionCacheOperationRaised)
                pending = {};
            continue;
        }
        Pending& last = pending[*index];
        if (!IR::WritesToCoreRegister(op)) {
            last = {};
            continue;
        }
        if (last.set) {
            IR::Inst& old = **last.set;
            const u64 what = (u64(old.GetOpcode()) << 8) | *index;
            const IR::Value value = old.GetArg(old.GetOpcode() == IR::Opcode::A64SetSP ? 0 : 1);
            for (size_t i = last.exits_before; i < exits.size(); ++i) {
                exits[i]->SetArg(1, IR::Value{exits[i]->GetArg(1).GetU64() | A64::SideExitInfo::StoresFollow});
                block.PrependNewInst(std::next(Iterator(*exits[i])), IR::Opcode::A64EdenExitStore, {IR::Value{what}, value});
            }
            old.Invalidate();
            block.instructions.erase(*last.set);
        }
        last = {at, exits.size()};
    }
}

// Right after its side exit: no code came since the exit's jump, so the value is where it was at the jump.
void A64EmitX64::EmitA64EdenExitStore(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const IR::Value value = inst->GetArg(1);
    ASSERT(exit_stores);
    if (value.IsImmediate())
        exit_stores->push_back({args[0].GetImmediateU64(), std::nullopt, value.GetImmediateAsU64()});
    else
        exit_stores->push_back({args[0].GetImmediateU64(), *ctx.reg_alloc.LocationOf(value.GetInst()), 0});
}

// In a side exit's cold code. Every value is stored from its register before a spilled one goes through rax or xmm0.
void A64EmitX64::EmitExitStores(const std::vector<ExitStore>& stores) {
    for (const bool spilled : {false, true}) {
        for (const ExitStore& store : stores) {
            if ((store.loc && HostLocIsSpill(*store.loc)) != spilled)
                continue;
            const auto op = static_cast<IR::Opcode>(store.what >> 8);
            const size_t index = store.what & 0xFF;
            const size_t offset = index == 63 ? offsetof(A64JitState, sp)
                                : index >= 31 ? offsetof(A64JitState, vec) + (index - 31) * 16
                                              : offsetof(A64JitState, reg) + index * 8;
            const Xbyak::RegExp to = code.ABI_JIT_PTR + offset;
            if (!store.loc) {
                ASSERT(index < 31 || index == 63);
                const u64 imm = op == IR::Opcode::A64SetW ? u64(u32(store.imm)) : store.imm;
                code.mov(dword[to], u32(imm));
                code.mov(dword[to + 4], u32(imm >> 32));
                continue;
            }
            HostLoc loc = *store.loc;
            if (spilled) {
                const auto from = reg_alloc.SpillAddress(code, loc);
                if (index >= 31 && index != 63) {
                    code.movaps(xmm0, xword[from]);
                    loc = HostLoc::XMM0;
                } else {
                    code.mov(rax, qword[from]);
                    loc = HostLoc::RAX;
                }
            }
            const bool xmm = HostLocIsXMM(loc);
            switch (op) {
            case IR::Opcode::A64SetW:
            case IR::Opcode::A64SetS:
                if (xmm)
                    code.movd(dword[to], HostLocToXmm(loc));
                else
                    code.mov(dword[to], HostLocToReg64(loc).cvt32());
                code.mov(dword[to + 4], 0);
                break;
            case IR::Opcode::A64SetX:
            case IR::Opcode::A64SetD:
            case IR::Opcode::A64SetSP:
                if (xmm)
                    code.movq(qword[to], HostLocToXmm(loc));
                else
                    code.mov(qword[to], HostLocToReg64(loc));
                break;
            case IR::Opcode::A64SetQ:
                ASSERT(xmm);
                code.movaps(xword[to], HostLocToXmm(loc));
                break;
            default:
                UNREACHABLE();
            }
            if (op == IR::Opcode::A64SetS || op == IR::Opcode::A64SetD)
                code.mov(qword[to + 8], 0);
        }
    }
}

// (EglantinePS5, EDEN_JIT_SUPERBLOCK) A conditional branch inside a block (frontend: a64_branch.cpp).
// Taken: a jump to cold code that leaves the block exactly as the If/CheckBit terminal's taken side
// would (EmitTerminalImpl for a LinkBlock: linked through the JitGroup, the same halt or cycle
// check). Every SetX/SetNZCV... before this point is emitted in place and none was removed by a later
// one (A64GetSetElimination), or its value is stored in that cold code (PlanExitStores), and the host
// registers' values die with the exit. Not taken: the block goes on; the host flags are left as
// they were when they held the guest NZCV.
void A64EmitX64::EmitA64SideExit(A64EmitContext& ctx, IR::Inst* inst) {
    using Info = A64::SideExitInfo;
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u64 info = args[1].GetImmediateU64();
    const IR::LocationDescriptor target{args[2].GetImmediateU64()};
    const Info::Kind kind = Info::KindOf(info);
    const bool is64 = Info::Is64(info);
    const unsigned bit = Info::BitOf(info);
    Xbyak::Label* const exit = ctx.GenSharedLabel();
    // (EglantinePS5, direct_conditional_exits) Its jcc is the link to a higher PC itself (not for a value known here: a jmp).
    const IR::Term::LeafTerminal leaf{IR::Term::LinkBlock{target}};
    // (Not with stores to make on the way, PlanExitStores.)
    exit_stores.reset();
    if ((info & Info::StoresFollow) != 0)
        exit_stores = std::make_shared<std::vector<ExitStore>>();
    const bool direct = !exit_stores && (kind == Info::OnCond || !args[0].IsImmediate()) &&
                        DirectExit(leaf, ctx.Location().SetSingleStepping(false), ctx.IsSingleStep()) != nullptr;
    const u8* site = nullptr;
    const auto align_site = [&] {
        if (!direct)
            return;
        if (const std::size_t misalignment = (reinterpret_cast<std::uintptr_t>(code.getCurr()) + 2) & 3)
            code.nop(4 - misalignment);  // (the flags stay)
        site = code.getCurr<const u8*>();
    };

    if (kind == Info::OnCond) {
        auto cond = static_cast<IR::Cond>(Info::CondOf(info));
        bool flags_live = code.nzcv_live_pos != nullptr && code.nzcv_live_pos == code.getCurr();
        bool complemented = false;
        const auto compared = EmitFPCompareForCond(cond);
        if (compared) {
            cond = *compared;
            flags_live = false;
        } else if (flags_live) {
            // The host flags hold the guest NZCV with CF in ARM polarity (as after sahf).
            if (cond == IR::Cond::HI || cond == IR::Cond::LS) {
                code.cmc();
                complemented = true;
            }
        } else {
            ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
            code.mov(eax, dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)]);
            code.LoadRequiredFlagsForCondFromRax(cond);
        }
        align_site();
        switch (cond) {
        case IR::Cond::EQ: code.jz(*exit, code.T_NEAR); break;
        case IR::Cond::NE: code.jnz(*exit, code.T_NEAR); break;
        case IR::Cond::CS: code.jc(*exit, code.T_NEAR); break;
        case IR::Cond::CC: code.jnc(*exit, code.T_NEAR); break;
        case IR::Cond::MI: code.js(*exit, code.T_NEAR); break;
        case IR::Cond::PL: code.jns(*exit, code.T_NEAR); break;
        case IR::Cond::VS: code.jo(*exit, code.T_NEAR); break;
        case IR::Cond::VC: code.jno(*exit, code.T_NEAR); break;
        case IR::Cond::HI: code.ja(*exit, code.T_NEAR); break;
        case IR::Cond::LS: code.jna(*exit, code.T_NEAR); break;
        case IR::Cond::GE: code.jge(*exit, code.T_NEAR); break;
        case IR::Cond::LT: code.jl(*exit, code.T_NEAR); break;
        case IR::Cond::GT: code.jg(*exit, code.T_NEAR); break;
        case IR::Cond::LE: code.jle(*exit, code.T_NEAR); break;
        default: UNREACHABLE();
        }
        if (flags_live && complemented)
            code.cmc();  // (back to ARM polarity: the flags still hold the guest NZCV)
        code.nzcv_live_pos = flags_live ? code.getCurr() : nullptr;
        code.fp_compare_pos = compared ? code.getCurr() : nullptr;  // (for another branch on the same compare)
    } else if (args[0].IsImmediate()) {
        const u64 value = args[0].GetImmediateU64() & (is64 ? ~u64(0) : u64(0xFFFF'FFFF));
        bool taken = false;
        switch (kind) {
        case Info::Zero: taken = value == 0; break;
        case Info::NonZero: taken = value != 0; break;
        case Info::BitSet: taken = ((value >> bit) & 1) != 0; break;
        case Info::BitClear: taken = ((value >> bit) & 1) == 0; break;
        default: UNREACHABLE();
        }
        // (not taken: nothing is emitted, and live host flags stay live)
        if (taken)
            code.jmp(*exit, code.T_NEAR);
    } else {
        const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(code, args[0]);
        switch (kind) {
        case Info::Zero:
        case Info::NonZero:
            if (is64)
                code.test(value, value);
            else
                code.test(value.cvt32(), value.cvt32());
            align_site();
            if (kind == Info::Zero)
                code.jz(*exit, code.T_NEAR);
            else
                code.jnz(*exit, code.T_NEAR);
            break;
        case Info::BitSet:
        case Info::BitClear:
            // (a 32-bit value's bit is below 32)
            if (bit < 32) {
                code.test(value.cvt32(), u32(1) << bit);
                align_site();
                if (kind == Info::BitSet)
                    code.jnz(*exit, code.T_NEAR);
                else
                    code.jz(*exit, code.T_NEAR);
            } else {
                code.bt(value, bit);
                align_site();
                if (kind == Info::BitSet)
                    code.jc(*exit, code.T_NEAR);
                else
                    code.jnc(*exit, code.T_NEAR);
            }
            break;
        default:
            UNREACHABLE();
        }
        code.nzcv_live_pos = nullptr;
    }

    if (direct) {
        AddPendingLink(target, site, JitGroup::SiteKind::Rel32At2, exit, nullptr);
        return;
    }

    const IR::LocationDescriptor initial_location = ctx.Location().SetSingleStepping(false);
    const bool is_single_step = ctx.IsSingleStep();
    const size_t executed = static_cast<size_t>(Info::ExecutedOf(info));
    (code.HasFarCode() ? ctx.far_deferred_emits : ctx.deferred_emits).emplace_back([this, exit, target, initial_location, is_single_step, executed, stores = exit_stores] {
        code.L(*exit);
        if (stores)
            EmitExitStores(*stores);
        if (conf.enable_cycle_counting)
            EmitAddCycles(executed);
        if (!eden_jit_frame_once && !conf.omit_block_frame)
            code.mov(rbp, code.qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer)]);
        EmitTerminalImpl(*this, IR::Term::LinkBlock{target}, initial_location, is_single_step);
    });
}

}  // namespace Dynarmic::Backend::X64
