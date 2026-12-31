// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/frontend/A64/translate/impl/impl.h"

namespace Dynarmic::A64 {

// (EglantinePS5, EDEN_JIT_SUPERBLOCK) Superblocks along the not-taken side of conditional branches.
// The block goes on past a conditional branch with the next instruction, the branch becoming a
// side exit that leaves for its target like the If/CheckBit terminal's taken side would (linked,
// with the same halt or cycle check). What the block covers stays one contiguous guest range
// (start to end location), so invalidation, the code dump and the JitGroup's ranges are as
// before. Not when single-stepping, not before an address the block entry hook claims (such an
// address must start a block), and only while the block has run fewer than superblock_max_insns
// instructions and has fewer than superblock_max_exits side exits. Halts: the block still only
// runs forward; a side exit to a PC at or below the block's start checks for a halt (IsForwardLink).
bool TranslatorVisitor::EdenSideExit(const IR::Value& value, u64 info, u64 target_pc) {
    if (options.superblock_max_exits == 0 || eden_side_exits >= options.superblock_max_exits)
        return false;
    const LocationDescriptor here = *ir.current_location;
    if (here.SingleStepping())
        return false;
    // (the branch counts: Translate adds it to the cycle count after this returns)
    const u64 executed = u64(ir.block.CycleCount()) + 1;
    if (executed >= options.superblock_max_insns)
        return false;
    if (options.block_entry_hook != nullptr && options.block_entry_hook(here.PC() + 4) != BlockEntryHook::None)
        return false;
    ++eden_side_exits;
    ir.SideExit(value, info | (executed << 32), here.SetPC(target_pc));
    return true;
}

bool TranslatorVisitor::B_cond(Imm<19> imm19, Cond cond) {
    const s64 offset = concatenate(imm19, Imm<2>{0}).SignExtend<s64>();
    const u64 target = ir.PC() + offset;

    if (cond != Cond::AL && cond != Cond::NV &&
        EdenSideExit(ir.Imm64(0), SideExitInfo::Make(SideExitInfo::OnCond, unsigned(cond), 0, false, 0), target)) {
        return true;
    }

    const auto cond_pass = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    const auto cond_fail = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    ir.SetTerm(IR::Term::If{cond, cond_pass, cond_fail});
    return false;
}

bool TranslatorVisitor::B_uncond(Imm<26> imm26) {
    const s64 offset = concatenate(imm26, Imm<2>{0}).SignExtend<s64>();
    const u64 target = ir.PC() + offset;
    // Pattern to halt execution (B .)
    if (target == ir.PC()) {
        ir.SetTerm(IR::Term::LinkBlock{ir.current_location->SetPC(target)});
        return false;
    }
    ir.SetTerm(IR::Term::LinkBlockFast{ir.current_location->SetPC(target)});
    return false;
}

bool TranslatorVisitor::BL(Imm<26> imm26) {
    const s64 offset = concatenate(imm26, Imm<2>{0}).SignExtend<s64>();

    X(64, Reg::R30, ir.Imm64(ir.PC() + 4));
    ir.PushRSB(ir.current_location->AdvancePC(4));

    const u64 target = ir.PC() + offset;
    ir.SetTerm(IR::Term::LinkBlockFast{ir.current_location->SetPC(target)});
    return false;
}

bool TranslatorVisitor::BLR(Reg Rn) {
    const auto target = X(64, Rn);

    X(64, Reg::R30, ir.Imm64(ir.PC() + 4));
    ir.PushRSB(ir.current_location->AdvancePC(4));

    ir.SetPC(target);
    ir.SetTerm(IR::Term::FastDispatchHint{});
    return false;
}

bool TranslatorVisitor::BR(Reg Rn) {
    const auto target = X(64, Rn);

    ir.SetPC(target);
    ir.SetTerm(IR::Term::FastDispatchHint{});
    return false;
}

bool TranslatorVisitor::RET(Reg Rn) {
    const auto target = X(64, Rn);

    ir.SetPC(target);
    ir.SetTerm(IR::Term::PopRSBHint{});
    return false;
}

bool TranslatorVisitor::CBZ(bool sf, Imm<19> imm19, Reg Rt) {
    const size_t datasize = sf ? 64 : 32;
    const s64 offset = concatenate(imm19, Imm<2>{0}).SignExtend<s64>();

    const IR::U32U64 operand1 = X(datasize, Rt);

    if (EdenSideExit(operand1, SideExitInfo::Make(SideExitInfo::Zero, 0, 0, sf, 0), ir.PC() + offset)) {
        return true;
    }

    ir.SetCheckBit(ir.IsZero(operand1));

    const u64 target = ir.PC() + offset;
    const auto cond_pass = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    const auto cond_fail = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    ir.SetTerm(IR::Term::CheckBit{cond_pass, cond_fail});
    return false;
}

bool TranslatorVisitor::CBNZ(bool sf, Imm<19> imm19, Reg Rt) {
    const size_t datasize = sf ? 64 : 32;
    const s64 offset = concatenate(imm19, Imm<2>{0}).SignExtend<s64>();

    const IR::U32U64 operand1 = X(datasize, Rt);

    if (EdenSideExit(operand1, SideExitInfo::Make(SideExitInfo::NonZero, 0, 0, sf, 0), ir.PC() + offset)) {
        return true;
    }

    ir.SetCheckBit(ir.IsZero(operand1));

    const u64 target = ir.PC() + offset;
    const auto cond_pass = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    const auto cond_fail = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    ir.SetTerm(IR::Term::CheckBit{cond_pass, cond_fail});
    return false;
}

bool TranslatorVisitor::TBZ(Imm<1> b5, Imm<5> b40, Imm<14> imm14, Reg Rt) {
    const size_t datasize = b5 == 1 ? 64 : 32;
    const u8 bit_pos = concatenate(b5, b40).ZeroExtend<u8>();
    const s64 offset = concatenate(imm14, Imm<2>{0}).SignExtend<s64>();

    const auto operand = X(datasize, Rt);

    if (EdenSideExit(operand, SideExitInfo::Make(SideExitInfo::BitClear, 0, bit_pos, datasize == 64, 0), ir.PC() + offset)) {
        return true;
    }

    ir.SetCheckBit(ir.TestBit(operand, ir.Imm8(bit_pos)));

    const u64 target = ir.PC() + offset;
    const auto cond_1 = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    const auto cond_0 = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    ir.SetTerm(IR::Term::CheckBit{cond_1, cond_0});
    return false;
}

bool TranslatorVisitor::TBNZ(Imm<1> b5, Imm<5> b40, Imm<14> imm14, Reg Rt) {
    const size_t datasize = b5 == 1 ? 64 : 32;
    const u8 bit_pos = concatenate(b5, b40).ZeroExtend<u8>();
    const s64 offset = concatenate(imm14, Imm<2>{0}).SignExtend<s64>();

    const auto operand = X(datasize, Rt);

    if (EdenSideExit(operand, SideExitInfo::Make(SideExitInfo::BitSet, 0, bit_pos, datasize == 64, 0), ir.PC() + offset)) {
        return true;
    }

    ir.SetCheckBit(ir.TestBit(operand, ir.Imm8(bit_pos)));

    const u64 target = ir.PC() + offset;
    const auto cond_1 = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    const auto cond_0 = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    ir.SetTerm(IR::Term::CheckBit{cond_1, cond_0});
    return false;
}

}  // namespace Dynarmic::A64
