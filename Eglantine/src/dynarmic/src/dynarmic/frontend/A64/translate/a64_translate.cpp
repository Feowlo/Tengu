// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/frontend/A64/translate/a64_translate.h"

#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/decoder/a64.h"
#include "dynarmic/frontend/A64/translate/impl/impl.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::A64 {

void Translate(IR::Block& block, LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code, TranslationOptions options) {
    const bool single_step = descriptor.SingleStepping();
    const BlockEntryHook hook =
        options.block_entry_hook != nullptr ? options.block_entry_hook(descriptor.PC()) : BlockEntryHook::None;
    TranslatorVisitor visitor{block, descriptor, std::move(options)};
    if (hook == BlockEntryHook::Thunk) {
        visitor.ir.InstructionCacheOperationRaised(InstructionCacheOperation::BlockEntryHook, visitor.ir.Imm64(descriptor.PC()));
        visitor.ir.SetPC(visitor.X(64, Reg::R16));
        // EglantinePS5: the call's return (X16 is its X30 unless the callback sends it elsewhere): the return stack the BLR pushed predicts it
        visitor.ir.SetTerm(IR::Term::PopRSBHint{});
        block.CycleCount()++;
        block.SetEndLocation(descriptor.AdvancePC(4));
        return;
    }
    if (hook == BlockEntryHook::BindTex1Check || hook == BlockEntryHook::BindUboCheck || hook == BlockEntryHook::CallCheck ||
        hook == BlockEntryHook::BindTex1Store || hook == BlockEntryHook::BindUboStore || hook == BlockEntryHook::CallStore) {
        // EglantinePS5: hle_nvn.c's rec() for nvnCommandBufferBindTexture(c X0, stage W1, slot W2, handle X3) with both pool bases 0, and for
        // nvnCommandBufferBindUniformBuffer(c X0, stage W1, index W2, address X3, size X4) as OP_BIND_UBO_SMALL: a 24-byte record at cmd_t's cur.
        auto& ir = visitor.ir;
        const NvnRecordLayout& L = nvn_record_layout;
        const bool tex = hook == BlockEntryHook::BindTex1Check || hook == BlockEntryHook::BindTex1Store;
        // and nvnCommandBufferCallCommands / CopyCommands(c X0, count W1, handles X2) with one handle: OP_CALL with the handle as hle_nvn.c sees it
        // (nvn_dispatch.c host_addr: a guest address is moved into the arena, anything else stays), 16 bytes
        const bool call = hook == BlockEntryHook::CallCheck || hook == BlockEntryHook::CallStore;
        const u64 RecordBytes = call ? 16 : 24;
        const IR::U64 c = visitor.X(64, Reg::R0);
        const auto field = [&](u32 off) { return IR::U64{ir.Add(c, ir.Imm64(off))}; };
        const auto sign = [&](const IR::U64& v) { return IR::U64{ir.LogicalShiftRight(v, ir.Imm8(63))}; };
        if (hook == BlockEntryHook::BindTex1Check || hook == BlockEntryHook::BindUboCheck || hook == BlockEntryHook::CallCheck) {
            const IR::U64 recording = ir.ZeroExtendWordToLong(ir.ReadMemory32(field(L.off_recording), IR::AccType::NORMAL));
            const IR::U64 cur = ir.ReadMemory64(field(L.off_cur), IR::AccType::NORMAL);
            const IR::U64 end = ir.ReadMemory64(field(L.off_end), IR::AccType::NORMAL);
            const IR::U64 g = IR::U64{ir.Sub(cur, ir.Imm64(L.arena))};
            // Any non-zero term sends the call to the front end: not recording its first record already (1), no room for the record and the reserve
            // (cur, end and the arena are below 2^47, so the signs are exact), cur outside the game's memory (a host-lent segment or none)
            IR::U64 bad = IR::U64{ir.Eor(recording, ir.Imm64(1))};
            bad = IR::U64{ir.Or(bad, sign(IR::U64{ir.Sub(end, ir.Add(cur, ir.Imm64(RecordBytes + L.reserve)))}))};
            bad = IR::U64{ir.Or(bad, sign(g))};
            bad = IR::U64{ir.Or(bad, ir.Eor(sign(IR::U64{ir.Sub(g, ir.Imm64(L.guest_size))}), ir.Imm64(1)))};
            if (call) {
                const IR::U64 handles = IR::U64{visitor.X(64, Reg::R2)};
                bad = IR::U64{ir.Or(bad, ir.Eor(ir.ZeroExtendWordToLong(IR::U32{visitor.X(32, Reg::R1)}), ir.Imm64(1)))};   // one handle
                // the handle array in the game's memory: 0 < handles < guest_size
                bad = IR::U64{ir.Or(bad, ir.Eor(sign(IR::U64{ir.Sub(handles, ir.Imm64(L.guest_size))}), ir.Imm64(1)))};
                bad = IR::U64{ir.Or(bad, ir.Eor(sign(IR::U64{ir.Sub(ir.Imm64(0), handles)}), ir.Imm64(1)))};
            } else if (tex) {
                bad = IR::U64{ir.Or(bad, ir.ReadMemory64(field(L.off_bases), IR::AccType::NORMAL))};   // tex_base and samp_base
            } else {
                const IR::U64 stage = ir.ZeroExtendWordToLong(IR::U32{visitor.X(32, Reg::R1)});
                const IR::U64 index = ir.ZeroExtendWordToLong(IR::U32{visitor.X(32, Reg::R2)});
                bad = IR::U64{ir.Or(bad, ir.Eor(sign(IR::U64{ir.Sub(stage, ir.Imm64(6))}), ir.Imm64(1)))};
                bad = IR::U64{ir.Or(bad, ir.Eor(sign(IR::U64{ir.Sub(index, ir.Imm64(16))}), ir.Imm64(1)))};
                bad = IR::U64{ir.Or(bad, ir.LogicalShiftRight(IR::U64{visitor.X(64, Reg::R4)}, ir.Imm8(32)))};
            }
            ir.SetNZCV(ir.NZCVFrom(bad));
            ir.SetTerm(IR::Term::If{IR::Cond::EQ, IR::Term::LinkBlock{descriptor.SetPC(descriptor.PC() + L.region)},
                                    IR::Term::LinkBlock{descriptor.SetPC(descriptor.PC() + 2 * L.region)}});
        } else {
            const IR::U64 cur = ir.ReadMemory64(field(L.off_cur), IR::AccType::NORMAL);
            const IR::U64 g = IR::U64{ir.Sub(cur, ir.Imm64(L.arena))};
            const auto at = [&](u64 off) { return IR::U64{ir.Add(g, ir.Imm64(off))}; };
            const IR::U32 w1 = IR::U32{visitor.X(32, Reg::R1)}, w2 = IR::U32{visitor.X(32, Reg::R2)};
            ir.WriteMemory32(at(0), ir.Imm32(call ? L.op_call : tex ? L.op_tex1 : L.op_ubo_small), IR::AccType::NORMAL);
            ir.WriteMemory32(at(4), ir.Imm32(static_cast<u32>(RecordBytes)), IR::AccType::NORMAL);
            // nvn_dispatch.c host_addr: in the arena when 0 < a < guest_size, else as is (host pointers are below 2^47: the signs are exact)
            const auto host_addr = [&](const IR::U64& a) {
                const IR::U64 inside = IR::U64{ir.And(sign(IR::U64{ir.Sub(a, ir.Imm64(L.guest_size))}), sign(IR::U64{ir.Sub(ir.Imm64(0), a)}))};
                return IR::U64{ir.Add(a, ir.And(ir.Imm64(L.arena), ir.Sub(ir.Imm64(0), inside)))};
            };
            if (call) {
                ir.WriteMemory64(at(8), host_addr(ir.ReadMemory64(IR::U64{visitor.X(64, Reg::R2)}, IR::AccType::NORMAL)), IR::AccType::NORMAL);
            } else if (tex) {
                ir.WriteMemory32(at(8), IR::U32{ir.Or(w1, ir.Imm32(L.tex1_nobase))}, IR::AccType::NORMAL);   // stage | BIND_TEX1_NOBASE
                ir.WriteMemory32(at(12), w2, IR::AccType::NORMAL);                                            // slot
            } else {
                ir.WriteMemory32(at(8), IR::U32{ir.Or(ir.And(w1, ir.Imm32(0xffff)), ir.LogicalShiftLeft(ir.And(w2, ir.Imm32(0xffff)), ir.Imm8(16)))},
                                 IR::AccType::NORMAL);                                                          // stage, index (16 bits each)
                ir.WriteMemory32(at(12), IR::U32{visitor.X(32, Reg::R4)}, IR::AccType::NORMAL);               // size
            }
            if (tex) {
                ir.WriteMemory64(at(16), IR::U64{visitor.X(64, Reg::R3)}, IR::AccType::NORMAL);               // the handle, as is
            } else if (!call) {
                ir.WriteMemory64(at(16), host_addr(IR::U64{visitor.X(64, Reg::R3)}), IR::AccType::NORMAL);   // the buffer address (the dispatch's host_addr)
            }
            ir.WriteMemory64(field(L.off_cur), IR::U64{ir.Add(cur, ir.Imm64(RecordBytes))}, IR::AccType::NORMAL);
            ir.WriteMemory64(field(L.off_used), IR::U64{ir.Add(ir.ReadMemory64(field(L.off_used), IR::AccType::NORMAL), ir.Imm64(RecordBytes))},
                             IR::AccType::NORMAL);
            ir.SetPC(visitor.X(64, Reg::R30));
            ir.SetTerm(IR::Term::PopRSBHint{});
        }
        block.CycleCount()++;
        block.SetEndLocation(descriptor.AdvancePC(4));
        return;
    }
    if (hook == BlockEntryHook::RecordCheck || hook == BlockEntryHook::RecordStore || hook == BlockEntryHook::Fields) {
        // EglantinePS5: a call described by its stub's template (NvnTemplate, from the NVN front end): see the binds above for the record's check and store
        auto& ir = visitor.ir;
        const NvnRecordLayout& L = nvn_record_layout;
        const u64 slot = ((descriptor.PC() - L.base) / 4) % (L.region / 4);
        const NvnTemplate& T = *nvn_templates[slot];
        const auto sign = [&](const IR::U64& v) { return IR::U64{ir.LogicalShiftRight(v, ir.Imm8(63))}; };
        const auto reg64 = [&](u8 r) { return IR::U64{visitor.X(64, static_cast<Reg>(r))}; };
        const auto reg32 = [&](u8 r) { return IR::U32{visitor.X(32, static_cast<Reg>(r))}; };
        const auto host_addr = [&](const IR::U64& a) {
            const IR::U64 inside = IR::U64{ir.And(sign(IR::U64{ir.Sub(a, ir.Imm64(L.guest_size))}), sign(IR::U64{ir.Sub(ir.Imm64(0), a)}))};
            return IR::U64{ir.Add(a, ir.And(ir.Imm64(L.arena), ir.Sub(ir.Imm64(0), inside)))};
        };
        const IR::U64 c = reg64(0);
        const auto field_at = [&](u32 off) { return IR::U64{ir.Add(c, ir.Imm64(off))}; };
        if (hook == BlockEntryHook::Fields) {
            IR::U64 word = T.word_set ? ir.Imm64(T.word_value)
                         : T.word_bytes == 8 ? ir.ReadMemory64(c, IR::AccType::NORMAL) : ir.ZeroExtendWordToLong(ir.ReadMemory32(c, IR::AccType::NORMAL));
            if (T.type == 3) {
                // one bit, chosen by a register below idx_limit (else no change): set when the value register's low byte is non-zero
                const IR::U64 idx = ir.ZeroExtendWordToLong(reg32(T.idx_reg));
                const IR::U64 valid = IR::U64{ir.Sub(ir.Imm64(0), sign(IR::U64{ir.Sub(idx, ir.Imm64(T.idx_limit))}))};   // all ones when idx < limit
                const IR::U64 bit = IR::U64{ir.And(ir.LogicalShiftLeft(ir.Imm64(1), ir.LeastSignificantByte(ir.Add(ir.And(idx, ir.Imm64(63)), ir.Imm64(T.idx_off)))), valid)};
                const IR::U64 on = IR::U64{ir.LogicalShiftRight(ir.Add(ir.And(ir.ZeroExtendWordToLong(reg32(T.val_reg)), ir.Imm64(0xff)), ir.Imm64(0xff)), ir.Imm8(8))};
                word = IR::U64{ir.Or(ir.AndNot(word, bit), ir.And(bit, ir.Sub(ir.Imm64(0), on)))};
            }
            for (u8 i = 0; i < T.nbit; i++) {
                const u64 mask = (u64{1} << T.bit[i].width) - 1;
                const IR::U64 v = IR::U64{ir.And(ir.ZeroExtendWordToLong(reg32(T.bit[i].reg)), ir.Imm64(mask))};
                word = IR::U64{ir.Or(ir.And(word, ir.Imm64(~(mask << T.bit[i].off))), ir.LogicalShiftLeft(v, ir.Imm8(T.bit[i].off)))};
            }
            if (T.word_bytes == 8) ir.WriteMemory64(c, word, IR::AccType::NORMAL);
            else ir.WriteMemory32(c, ir.LeastSignificantWord(word), IR::AccType::NORMAL);
            ir.SetPC(reg64(30));
            ir.SetTerm(IR::Term::PopRSBHint{});
        } else if (hook == BlockEntryHook::RecordCheck) {
            const IR::U64 recording = ir.ZeroExtendWordToLong(ir.ReadMemory32(field_at(L.off_recording), IR::AccType::NORMAL));
            const IR::U64 cur = ir.ReadMemory64(field_at(L.off_cur), IR::AccType::NORMAL);
            const IR::U64 end = ir.ReadMemory64(field_at(L.off_end), IR::AccType::NORMAL);
            const IR::U64 g = IR::U64{ir.Sub(cur, ir.Imm64(L.arena))};
            IR::U64 bad = IR::U64{ir.Eor(recording, ir.Imm64(1))};
            bad = IR::U64{ir.Or(bad, sign(IR::U64{ir.Sub(end, ir.Add(cur, ir.Imm64(u64{T.bytes} + L.reserve)))}))};
            bad = IR::U64{ir.Or(bad, sign(g))};
            bad = IR::U64{ir.Or(bad, ir.Eor(sign(IR::U64{ir.Sub(g, ir.Imm64(L.guest_size))}), ir.Imm64(1)))};
            if (T.no_bases) bad = IR::U64{ir.Or(bad, ir.ReadMemory64(field_at(L.off_bases), IR::AccType::NORMAL))};
            for (u8 i = 0; i < T.ncheck; i++) {
                const IR::U64 r = T.check[i].wide ? reg64(T.check[i].reg) : ir.ZeroExtendWordToLong(reg32(T.check[i].reg));
                if (T.check[i].wide) {   // (a 64-bit value: below 2^63 too, or the sign test below misreads it)
                    bad = IR::U64{ir.Or(bad, sign(r))};
                }
                bad = IR::U64{ir.Or(bad, ir.Eor(sign(IR::U64{ir.Sub(r, ir.Imm64(T.check[i].below))}), ir.Imm64(1)))};
            }
            if (T.guest_reg != 0xff) {
                const IR::U64 a = reg64(T.guest_reg);
                bad = IR::U64{ir.Or(bad, ir.Eor(sign(IR::U64{ir.Sub(a, ir.Imm64(L.guest_size))}), ir.Imm64(1)))};
                bad = IR::U64{ir.Or(bad, ir.Eor(sign(IR::U64{ir.Sub(ir.Imm64(0), a)}), ir.Imm64(1)))};
            }
            ir.SetNZCV(ir.NZCVFrom(bad));
            ir.SetTerm(IR::Term::If{IR::Cond::EQ, IR::Term::LinkBlock{descriptor.SetPC(descriptor.PC() + L.region)},
                                    IR::Term::LinkBlock{descriptor.SetPC(descriptor.PC() + 2 * L.region)}});
        } else {
            const IR::U64 cur = ir.ReadMemory64(field_at(L.off_cur), IR::AccType::NORMAL);
            const IR::U64 g = IR::U64{ir.Sub(cur, ir.Imm64(L.arena))};
            const auto at = [&](u64 off) { return IR::U64{ir.Add(g, ir.Imm64(off))}; };
            ir.WriteMemory32(at(0), ir.Imm32(T.op), IR::AccType::NORMAL);
            ir.WriteMemory32(at(4), ir.Imm32(T.bytes), IR::AccType::NORMAL);
            for (u32 o = 8; o < T.bytes; o += 8) ir.WriteMemory64(at(o), ir.Imm64(0), IR::AccType::NORMAL);   // (rec() clears the payload first)
            for (u8 i = 0; i < T.nfield; i++) {
                const NvnTemplateField& f = T.field[i];
                const IR::U64 v = [&]() -> IR::U64 {
                    switch (f.kind) {
                    case 0: return reg64(f.reg);
                    case 1: return host_addr(reg64(f.reg));
                    case 2: {
                        const IR::U64 a = IR::U64{ir.Add(reg64(f.reg), ir.Imm64(f.src))};
                        if (f.bytes == 8) return ir.ReadMemory64(a, IR::AccType::NORMAL);
                        if (f.bytes == 4) return ir.ZeroExtendWordToLong(ir.ReadMemory32(a, IR::AccType::NORMAL));
                        if (f.bytes == 2) return IR::U64{ir.ZeroExtendToLong(ir.ReadMemory16(a, IR::AccType::NORMAL))};
                        return IR::U64{ir.ZeroExtendToLong(ir.ReadMemory8(a, IR::AccType::NORMAL))};
                    }
                    case 3: return ir.Imm64(f.imm);
                    case 5: return ir.ZeroExtendWordToLong(IR::U32{ir.VectorGetElement(32, visitor.V(128, static_cast<Vec>(f.reg)), 0)});
                    default: return IR::U64{ir.Or(reg64(f.reg), ir.Imm64(f.imm))};
                    }
                }();
                if (f.bytes == 8) ir.WriteMemory64(at(f.dst), v, IR::AccType::NORMAL);
                else if (f.bytes == 4) ir.WriteMemory32(at(f.dst), ir.LeastSignificantWord(v), IR::AccType::NORMAL);
                else if (f.bytes == 2) ir.WriteMemory16(at(f.dst), ir.LeastSignificantHalf(v), IR::AccType::NORMAL);
                else ir.WriteMemory8(at(f.dst), ir.LeastSignificantByte(v), IR::AccType::NORMAL);
            }
            ir.WriteMemory64(field_at(L.off_cur), IR::U64{ir.Add(cur, ir.Imm64(T.bytes))}, IR::AccType::NORMAL);
            ir.WriteMemory64(field_at(L.off_used), IR::U64{ir.Add(ir.ReadMemory64(field_at(L.off_used), IR::AccType::NORMAL), ir.Imm64(T.bytes))},
                             IR::AccType::NORMAL);
            ir.SetPC(reg64(30));
            ir.SetTerm(IR::Term::PopRSBHint{});
        }
        block.CycleCount()++;
        block.SetEndLocation(descriptor.AdvancePC(4));
        return;
    }
    if (hook == BlockEntryHook::ChannelMask) {
        auto& ir = visitor.ir;
        // (x & 0xff) != 0 as 0 / 1: (x & 0xff) + 0xff carries into bit 8 exactly when the byte is non-zero
        const auto nz = [&](Reg r) -> IR::U32 {
            return IR::U32{ir.LogicalShiftRight(ir.Add(ir.And(IR::U32{visitor.X(32, r)}, ir.Imm32(0xff)), ir.Imm32(0xff)), ir.Imm8(8))};
        };
        IR::U32 m = nz(Reg::R2);
        m = IR::U32{ir.Or(m, ir.LogicalShiftLeft(nz(Reg::R3), ir.Imm8(1)))};
        m = IR::U32{ir.Or(m, ir.LogicalShiftLeft(nz(Reg::R4), ir.Imm8(2)))};
        m = IR::U32{ir.Or(m, ir.LogicalShiftLeft(nz(Reg::R5), ir.Imm8(3)))};
        const IR::U8 shift = ir.LeastSignificantByte(ir.LogicalShiftLeft(ir.And(IR::U32{visitor.X(32, Reg::R1)}, ir.Imm32(7)), ir.Imm8(2)));
        const IR::U64 address = visitor.X(64, Reg::R0);
        const IR::U32 old = ir.ReadMemory32(address, IR::AccType::NORMAL);
        const IR::U32 cleared = IR::U32{ir.AndNot(old, ir.LogicalShiftLeft(ir.Imm32(0xf), shift))};
        ir.WriteMemory32(address, IR::U32{ir.Or(cleared, ir.LogicalShiftLeft(m, shift))}, IR::AccType::NORMAL);
        ir.SetPC(visitor.X(64, Reg::R30));
        ir.SetTerm(IR::Term::PopRSBHint{});
        block.CycleCount()++;
        block.SetEndLocation(descriptor.AdvancePC(4));
        return;
    }
    if (hook == BlockEntryHook::TextureHandle || hook == BlockEntryHook::ImageHandle) {
        const IR::U32 w1 = visitor.X(32, Reg::R1);
        if (hook == BlockEntryHook::TextureHandle) {
            const IR::U64 tex = visitor.ir.ZeroExtendWordToLong(w1);
            const IR::U64 samp = visitor.ir.ZeroExtendWordToLong(visitor.X(32, Reg::R2));
            visitor.X(64, Reg::R0, visitor.ir.Or(tex, visitor.ir.LogicalShiftLeft(samp, visitor.ir.Imm8(20))));
        } else {
            visitor.X(64, Reg::R0, visitor.ir.SignExtendWordToLong(w1));
        }
        visitor.ir.SetPC(visitor.X(64, Reg::R30));
        visitor.ir.SetTerm(IR::Term::PopRSBHint{});
        block.CycleCount()++;
        block.SetEndLocation(descriptor.AdvancePC(4));
        return;
    }

    bool should_continue = true;
    do {
        const u64 pc = visitor.ir.current_location->PC();
        if (const auto instruction = memory_read_code(pc)) {
            if (auto decoder = Decode<TranslatorVisitor, bool>(visitor, *instruction)) {
                should_continue = *decoder;
            } else {
                should_continue = visitor.RaiseException(Exception::UnallocatedEncoding);
            }
        } else {
            should_continue = visitor.RaiseException(Exception::NoExecuteFault);
        }
        visitor.ir.current_location = visitor.ir.current_location->AdvancePC(4);
        block.CycleCount()++;
    } while (should_continue && !single_step);

    if (single_step && should_continue) {
        visitor.ir.SetTerm(IR::Term::LinkBlock{*visitor.ir.current_location});
    }
    ASSERT(block.HasTerminal() && "Terminal has not been set");
    block.SetEndLocation(*visitor.ir.current_location);
}

bool TranslateSingleInstruction(IR::Block& block, LocationDescriptor descriptor, u32 instruction) {
    TranslatorVisitor visitor{block, descriptor, {}};

    bool should_continue = false;
    if (auto const decoder = Decode<TranslatorVisitor, bool>(visitor, instruction))
        should_continue = *decoder;

    visitor.ir.current_location = visitor.ir.current_location->AdvancePC(4);
    block.CycleCount()++;
    block.SetEndLocation(*visitor.ir.current_location);
    return should_continue;
}

}  // namespace Dynarmic::A64

// ls -l | awk '{print "#include \"dynarmic/frontend/A64/translate/impl/" $9 "\""}'
#include "dynarmic/frontend/A64/translate/impl/a64_branch.cpp"
#include "dynarmic/frontend/A64/translate/impl/a64_exception_generating.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_addsub.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_bitfield.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_conditional_compare.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_conditional_select.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_crc32.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_logical.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_multiply.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_pcrel.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/data_processing_shift.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_compare.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_conditional_compare.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_conditional_select.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_conversion_fixed_point.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_conversion_integer.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_data_processing_one_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_data_processing_three_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/floating_point_data_processing_two_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/impl.cpp"
#include "dynarmic/frontend/A64/translate/impl/impl.h"
#include "dynarmic/frontend/A64/translate/impl/load_store_exclusive.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_atomic.cpp"
#include "dynarmic/frontend/A64/translate/impl/memory_tagging.cpp"
#include "dynarmic/frontend/A64/translate/impl/pointer_authentication.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_load_literal.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_multiple_structures.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_no_allocate_pair.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_register_immediate.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_register_pair.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_register_register_offset.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_register_unprivileged.cpp"
#include "dynarmic/frontend/A64/translate/impl/load_store_single_structure.cpp"
#include "dynarmic/frontend/A64/translate/impl/move_wide.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_across_lanes.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_aes.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_copy.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_crypto_four_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_crypto_three_register.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_extract.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_modified_immediate.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_permute.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_scalar_pairwise.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_scalar_shift_by_immediate.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_scalar_three_same.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_scalar_two_register_misc.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_scalar_x_indexed_element.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_sha512.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_sha.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_shift_by_immediate.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_table_lookup.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_three_different.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_three_same.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_three_same_extra.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_two_register_misc.cpp"
#include "dynarmic/frontend/A64/translate/impl/simd_vector_x_indexed_element.cpp"
#include "dynarmic/frontend/A64/translate/impl/sys_dc.cpp"
#include "dynarmic/frontend/A64/translate/impl/sys_ic.cpp"
#include "dynarmic/frontend/A64/translate/impl/system.cpp"
#include "dynarmic/frontend/A64/translate/impl/system_flag_format.cpp"
#include "dynarmic/frontend/A64/translate/impl/system_flag_manipulation.cpp"
