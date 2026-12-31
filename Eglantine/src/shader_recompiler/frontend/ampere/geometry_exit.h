// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string_view>
#include <set>
#include <vector>
#include "common/common_types.h"

namespace Shader::Ampere {

struct GeometryExitEnvelope {
    struct Exit {
        u32 offset;
        u32 predicate;
    };
    std::vector<Exit> exits;
    u32 handler{};
    bool has_returns{};
    u32 error_offset{};
    std::string_view error;

    explicit operator bool() const { return error.empty(); }
};

inline constexpr u32 GeometryExitSetupInstructions = 5;

template <typename Code>
GeometryExitEnvelope AnalyzeGeometryExit(const Code& code) {
    constexpr u32 ModeMask = 0xc00001ffU;
    constexpr size_t Setup = GeometryExitSetupInstructions;
    GeometryExitEnvelope result;
    const auto fail = [&](size_t index, std::string_view reason) {
        result.exits.clear();
        result.handler = 0;
        result.has_returns = false;
        result.error_offset = static_cast<u32>(index * 16);
        result.error = reason;
        return result;
    };
    const auto bits = [&](size_t index, u32 offset, u32 count) {
        const auto& words = code[index].words;
        u64 value = words[offset / 32];
        if (offset / 32 + 1 < 4) value |= u64{words[offset / 32 + 1]} << 32;
        return static_cast<u32>((value >> (offset % 32)) & ((u64{1} << count) - 1));
    };
    const auto is = [&](size_t index, u32 word0, u32 word1, u32 word2) {
        const auto& words = code[index].words;
        return words[0] == word0 && words[1] == word1 && words[2] == word2 &&
               (words[3] & ModeMask) == 0;
    };
    const auto is_exit = [&](size_t index) {
        const auto& words = code[index].words;
        return (words[0] & ~0xf000U) == 0x94d && words[1] == 0 && words[2] == 0x03800000 &&
               (words[3] & ModeMask) == 0 && bits(index, 12, 4) != 15;
    };
    const auto is_return = [&](size_t index) {
        const auto& words = code[index].words;
        const u64 raw = words[1] | (u64{words[2] & 0x3ffff} << 32);
        const s64 relative = static_cast<s64>(raw << 14) >> 14;
        return (words[0] & 0x00ffffffU) == 0x00007950 && bits(index, 24, 8) < 249 &&
               (words[2] & ~0x3ffffU) == 0x03c00000 && (words[3] & ModeMask) == 0 &&
               static_cast<s64>(index + 1) * 16 + relative == 0;
    };

    const size_t count = code.size();
    if (count < Setup + 4) return fail(count, "native exit envelope truncated");
    const u32 target = code[1].words[1];
    if (!is(0, 0x734e, 0, 0) || !is(1, 0x37802, target, 0xf00) || !is(2, 0x7210, 3, 0x07f1e0ff) ||
        !(is(3, 0x01017210, 0xff, 0x007fe4ff) || is(3, 0xff017224, 0xff, 0x000e0401)) ||
        !is(4, 0x7357, 0, 0))
        return fail(0, "native exit handler installation");
    const size_t handler = target / 16;
    if (target % 16 || handler <= Setup + 1 || handler + 3 != count)
        return fail(1, "native exit handler location");
    if (!is(handler, 0x00ff7324, 0xff, 0) || !is(handler + 1, 0x7957, 0, 0) ||
        !is(handler + 2, 0x794d, 0, 0x03800000))
        return fail(handler, "native exit handler body");
    if (!(is_exit(handler - 1) && bits(handler - 1, 12, 4) == 7) && !is_return(handler - 1))
        return fail(handler - 1, "native exit handler reached by fallthrough");

    // Where a branch (0x947), a call or the convergence point of a BSSY (0x945) leads, in bytes.
    const auto destination_of = [&](size_t index) -> s64 {
        const auto& words = code[index].words;
        const u32 opcode = bits(index, 0, 12);
        const u64 raw = (words[1] & (opcode == 0x947 ? ~3U : ~0U)) |
                        (u64{words[2] & 0x3ffff} << 32);
        const s64 relative = opcode == 0x945 ? s64{static_cast<s32>(words[1])}
                                             : static_cast<s64>(raw << 14) >> 14;
        return static_cast<s64>(index) * 16 + 16 + relative;
    };
    for (size_t index = Setup; index < handler; ++index) {
        const u32 opcode = bits(index, 0, 12), family = opcode & 0x1ff;
        if (family == 0x14e || (family >= 0x154 && family <= 0x157))
            return fail(index, "native exit handler state access in body");
        if (opcode == 0x94d) {
            if (!is_exit(index)) return fail(index, "native body EXIT mode");
            result.exits.push_back({static_cast<u32>(index * 16), bits(index, 12, 4)});
            continue;
        }
        if (is_return(index)) {
            result.has_returns = true;
            continue;
        }
        if (family < 0x140 || family >= 0x160 || opcode == 0x941 || opcode == 0x942 ||
            opcode == 0x948)
            continue;
        const auto& words = code[index].words;
        const bool noinc_call = opcode == 0x944 && (words[2] & 0x400000) != 0;
        if (opcode != 0x945 && opcode != 0x947 && !noinc_call)
            return fail(index, "native control flow in exit envelope body");
        if (opcode == 0x947 && bits(index, 32, 2) == 2)
            continue;
        const s64 destination = destination_of(index);
        if (destination % 16 || destination < static_cast<s64>(Setup * 16) ||
            destination >= static_cast<s64>(handler * 16))
            return fail(index, "native branch leaves exit envelope body");
    }

    // The setup's results still live before each instruction (registers in the low half,
    // predicates in the high), along every path of the body: a branch goes on at both ends, a
    // BSYNC at every BSSY's convergence point. A path ends where none is live. Lowest index first.
    std::vector<u64> live_before(handler, 0);
    std::set<size_t> pending;
    const auto reach = [&](size_t index, u64 live) {
        if (live == 0 || index >= handler || (live_before[index] | live) == live_before[index]) return;
        live_before[index] |= live;
        pending.insert(index);
    };
    reach(Setup, 0b1011 | (u64{0b1} << 32));
    while (!pending.empty()) {
        const size_t index = *pending.begin();
        pending.erase(pending.begin());
        u32 live_registers = static_cast<u32>(live_before[index]);
        u32 live_predicates = static_cast<u32>(live_before[index] >> 32);
        const u32 opcode = bits(index, 0, 12), family = opcode & 0x1ff;
        const u32 form = (opcode >> 9) & 7, guard = bits(index, 12, 4);
        u32 reads = 0, read_predicates = 0, writes = 0, write_predicates = 0;
        const auto read_register = [&](u32 reg) { if (reg < 32) reads |= 1U << reg; };
        const auto write_register = [&](u32 reg) { if (reg < 32) writes |= 1U << reg; };
        const auto read_predicate = [&](u32 pred) { if (pred < 7) read_predicates |= 1U << pred; };
        const auto write_predicate = [&](u32 pred) { if (pred < 7) write_predicates |= 1U << pred; };
        const auto read_sources = [&](bool has_c) {
            read_register(bits(index, 24, 8));
            if (form == 1) read_register(bits(index, 32, 8));
            if (form == 2 || form == 3 || form == 7) read_register(bits(index, 64, 8));
            if (has_c && (form == 1 || form == 4 || form == 5 || form == 6)) read_register(bits(index, 64, 8));
        };
        read_predicate(guard & 7);
        if (is_exit(index)) {
            // The handler finalizes the output through R0; the rest of the setup state may stay
            // live when the body ends without reading it.
            if ((live_registers & 1) || (read_predicates & live_predicates))
                return fail(index, "native exit handler reads exit setup state");
            if (guard != 7) // (the lanes its predicate leaves out go on)
                reach(index + 1, live_registers | (u64{live_predicates} << 32));
            continue;
        }
        if (opcode == 0x919 || opcode == 0x923) {
            if (opcode == 0x923) read_register(bits(index, 24, 8));
            write_register(bits(index, 16, 8));
        } else if (opcode == 0x805 || opcode == 0xab9 || opcode == 0x945 || opcode == 0x941 ||
                   opcode == 0x942) {
        } else if (opcode == 0x947) {
            const s64 destination = destination_of(index);
            if (destination % 16 || destination < static_cast<s64>(Setup * 16) ||
                destination >= static_cast<s64>(handler * 16))
                return fail(index, "native branch leaves exit envelope body");
            read_predicate(bits(index, 87, 3));
        } else if (opcode == 0x944) {
            // CALL.REL.NOINC (where it leads is checked above): on in the function; after the call
            // from the returns (below), and at once where its predicate leaves lanes out.
        } else if (is_return(index)) {
            // RET.REL.NODEC: what follows the calls is reached from them.
            read_register(bits(index, 24, 8));
            read_register(bits(index, 24, 8) + 1);
        } else if ((family == 0x020 || family == 0x021 || family == 0x023) && form != 0) {
            // FMUL, FADD, FFMA.
            read_sources(family == 0x023);
            write_register(bits(index, 16, 8));
        } else if (family == 0x00b && form != 0) {
            // FSETP, as ISETP below.
            read_sources(false);
            read_predicate(bits(index, 87, 3));
            write_predicate(bits(index, 81, 3));
            write_predicate(bits(index, 84, 3));
        } else if (opcode == 0x381 || opcode == 0x981) {
            const u32 address = bits(index, 24, 8), size = bits(index, 73, 3);
            if (opcode == 0x381) read_predicate(7 - bits(index, 64, 3));
            if (address != 255) {
                read_register(address);
                read_register(address + 1);
            }
            const u32 results = size < 5 ? 1 : size == 5 ? 2 : size == 6 ? 4 : 0;
            for (u32 i = 0; i < results; ++i) write_register(bits(index, 16, 8) + i);
        } else if (family == 0x002 && (form == 1 || form == 4 || form == 5 || form == 6)) {
            if (form == 1) read_register(bits(index, 32, 8));
            write_register(bits(index, 16, 8));
        } else if ((family == 0x024 || family == 0x016) && form != 0) {
            read_sources(true);
            if (family == 0x024 && bits(index, 74, 1)) read_predicate(bits(index, 87, 3));
            write_register(bits(index, 16, 8));
        } else if (family == 0x105 && (form == 1 || form == 5 || form == 6)) {
            // F2I: register, constant buffer or uniform source in operand b; a is unused.
            if (form == 1) read_register(bits(index, 32, 8));
            write_register(bits(index, 16, 8));
        } else if (family == 0x011 && form != 0) {
            // LEA (.X reads the carry predicate), optional carry out.
            read_sources(true);
            if (bits(index, 74, 1)) read_predicate(bits(index, 87, 3));
            write_register(bits(index, 16, 8));
            write_predicate(bits(index, 81, 3));
        } else if (opcode == 0xb82) {
            // LDC with a register index; a 64-bit load writes a pair.
            if (bits(index, 24, 8) != 255) read_register(bits(index, 24, 8));
            write_register(bits(index, 16, 8));
            if (bits(index, 73, 3) == 5) write_register(bits(index, 16, 8) + 1);
        } else if (family == 0x012 && form != 0) {
            // LOP3.LUT with an optional predicate result.
            read_sources(true);
            write_register(bits(index, 16, 8));
            write_predicate(bits(index, 81, 3));
        } else if (opcode == 0x321) {
            // ALD: loads 1-4 components into Rd.. from the vertex in b, indexed by a unless RZ.
            read_register(bits(index, 24, 8));
            read_register(bits(index, 32, 8));
            for (u32 i = 0; i <= bits(index, 74, 2); ++i) write_register(bits(index, 16, 8) + i);
        } else if (opcode == 0x324 || opcode == 0x924) {
            // OUT.EMIT/CUT: reads the output handle in a (and a register stream in b), writes the
            // next handle to Rd.
            read_sources(false);
            write_register(bits(index, 16, 8));
        } else if (opcode == 0x322) {
            // AST: stores 1-4 components from operand b for the vertex in c; writes nothing.
            const u32 value = bits(index, 32, 8), components = bits(index, 74, 2) + 1;
            if (value != 255)
                for (u32 i = 0; i < components; ++i) read_register(value + i);
            read_register(bits(index, 64, 8));
        } else if (family == 0x019 && form != 0) {
            // SHF: the shifted pair in a and c, the count in b.
            read_sources(true);
            write_register(bits(index, 16, 8));
        } else if (family == 0x010 && form != 0) {
            // IADD3: .X takes two carries in; two carries out.
            read_sources(true);
            if (bits(index, 74, 1)) {
                read_predicate(bits(index, 87, 3));
                read_predicate(bits(index, 77, 3));
            }
            write_register(bits(index, 16, 8));
            write_predicate(bits(index, 81, 3));
            write_predicate(bits(index, 84, 3));
        } else if (family >= 0x007 && family <= 0x00a && form != 0) {
            // SEL, FSEL, FMNMX, FSET: a, b and the predicate that chooses or combines.
            read_sources(false);
            read_predicate(bits(index, 87, 3));
            write_register(bits(index, 16, 8));
        } else if (family == 0x017 && form != 0) {
            // IMNMX, as FMNMX.
            read_sources(false);
            read_predicate(bits(index, 87, 3));
            write_register(bits(index, 16, 8));
        } else if ((family == 0x025 || family == 0x027) && form != 0) {
            // IMAD.WIDE, IMAD.HI: a 64-bit addend; .WIDE writes a pair.
            read_sources(true);
            const u32 addend = bits(index, form == 2 || form == 3 || form == 7 ? 32 : 64, 8);
            if (form != 2 && form != 3 && form != 7 && addend != 255) read_register(addend + 1);
            read_predicate(bits(index, 87, 3));
            write_register(bits(index, 16, 8));
            if (family == 0x025 && bits(index, 16, 8) != 255) write_register(bits(index, 16, 8) + 1);
        } else if ((family == 0x100 || family == 0x101 || family == 0x104 || family == 0x106 || family == 0x107 ||
                    family == 0x108 || family == 0x109 || family == 0x045) &&
                   (form == 1 || form == 4 || form == 5 || form == 6)) {
            // FLO, BREV, F2F, I2F, FRND, MUFU, POPC, I2FP: one source in b, taken as a pair where it can be.
            const u32 source = bits(index, 32, 8);
            if (form == 1) {
                read_register(source);
                if ((family == 0x104 || family == 0x106 || family == 0x107) && source != 255) read_register(source + 1);
            }
            write_register(bits(index, 16, 8));
        } else if ((family == 0x013 || family == 0x022 || family == 0x026 || family == 0x030 ||
                    family == 0x031 || family == 0x032 || family == 0x033 || family == 0x03e ||
                    family == 0x040) &&
                   form != 0) {
            // IABS, FSWZADD, IDP, HADD2, HFMA2, HMUL2, HSET2, F2FP, HMNMX2: up to three single
            // registers (a field unused is taken as read); HSET2 and HMNMX2 read a predicate.
            read_sources(true);
            if (family == 0x033 || family == 0x040) read_predicate(bits(index, 87, 3));
            write_register(bits(index, 16, 8));
        } else if (family == 0x034 && form != 0) {
            // HSETP2, as FSETP.
            read_sources(true);
            read_predicate(bits(index, 87, 3));
            write_predicate(bits(index, 81, 3));
            write_predicate(bits(index, 84, 3));
        } else if (opcode == 0x806) {
            // VOTE: a predicate over the lanes, into a register and a predicate.
            read_predicate(bits(index, 87, 3));
            write_register(bits(index, 16, 8));
            write_predicate(bits(index, 81, 3));
        } else if (opcode == 0x3c2) {
            // R2UR: a into a uniform register.
            read_register(bits(index, 24, 8));
        } else if (opcode == 0x387 || opcode == 0x388 || opcode == 0x987 || opcode == 0x988 ||
                   opcode == 0x983 || opcode == 0x984) {
            // STL, STS (the last digit even: shared), LDL, LDS: the address in a, 1-4 registers of data.
            const bool load = opcode == 0x983 || opcode == 0x984;
            const u32 size = bits(index, 73, 3), data = bits(index, load ? 16 : 32, 8);
            read_register(bits(index, 24, 8));
            for (u32 i = 0; i < (size == 6 ? 4U : size == 5 ? 2U : 1U) && data != 255; ++i)
                load ? write_register(data + i) : read_register(data + i);
        } else if (opcode == 0x81c) {
            // PLOP3: three predicates in, two out.
            read_predicate(bits(index, 87, 3));
            read_predicate(bits(index, 77, 3));
            read_predicate(bits(index, 68, 3));
            write_predicate(bits(index, 81, 3));
            write_predicate(bits(index, 84, 3));
        } else if (opcode == 0x918 || opcode == 0x882 || opcode == 0xc82 || opcode == 0xabb ||
                   opcode == 0x899 || opcode == 0x299 || opcode == 0x499 || opcode == 0x290 ||
                   opcode == 0x890 || opcode == 0x291 || opcode == 0x891 || opcode == 0x292 ||
                   opcode == 0x892 || opcode == 0x28c || opcode == 0x88c || opcode == 0x2a4 ||
                   opcode == 0x4a4 || opcode == 0x8a4 || opcode == 0x883 || opcode == 0x287 ||
                   opcode == 0x887 || opcode == 0x89c || opcode == 0x2a5 || opcode == 0x2bd ||
                   opcode == 0x2be || opcode == 0x2bf || opcode == 0x91a || opcode == 0x9c3) {
            // NOP; UMOV, ULDC with an index, USHF, UIADD3, ULEA, ULOP3, UISETP, UIMAD, UP2UR, USEL,
            // UPLOP3, UFLO, UBREV, UPOPC, DEPBAR, S2UR: uniform registers and predicates only.
        } else if (family == 0x00c && form != 0 && !bits(index, 72, 1)) {
            read_sources(false);
            read_predicate(bits(index, 87, 3));
            write_predicate(bits(index, 81, 3));
            write_predicate(bits(index, 84, 3));
        } else if (opcode == 0x803) {
            // P2R: the masked predicates into one byte of a.
            read_register(bits(index, 24, 8));
            for (u32 pred = 0; pred < 7; ++pred)
                if (bits(index, 32 + pred, 1)) read_predicate(pred);
            write_register(bits(index, 16, 8));
        } else if (opcode == 0x804) {
            // R2P: the masked predicates out of one byte of a.
            read_register(bits(index, 24, 8));
            for (u32 pred = 0; pred < 7; ++pred)
                if (bits(index, 32 + pred, 1)) write_predicate(pred);
        } else {
            // Any other instruction: taken to write nothing and to read up to four registers from
            // each operand field (immediates among them). It is refused where that could be one of
            // the setup's, where a predicate is still live, or where it can lead elsewhere.
            if (live_predicates || (family >= 0x140 && family < 0x160))
                return fail(index, "native instruction before exit setup state is dead");
            for (const u32 field : {24U, 32U, 64U})
                for (u32 i = 0; i < 4 && bits(index, field, 8) != 255; ++i)
                    read_register(bits(index, field, 8) + i);
            if (reads & live_registers)
                return fail(index, "native instruction before exit setup state is dead");
        }
        if ((reads & live_registers) || (read_predicates & live_predicates))
            return fail(index, "native body reads exit setup state");
        if (guard == 7) {
            live_registers &= ~writes;
            live_predicates &= ~write_predicates;
        }
        const u64 live = live_registers | (u64{live_predicates} << 32);
        const bool falls_through =
            !is_return(index) && !(opcode == 0x944 && guard == 7) &&
            (opcode != 0x947 || guard != 7 || bits(index, 87, 4) != 7 || bits(index, 32, 2) != 0);
        if (falls_through) reach(index + 1, live);
        if (opcode == 0x947 || opcode == 0x944) reach(static_cast<size_t>(destination_of(index)) / 16, live);
        if (is_return(index)) // (to every call: which one it was is not followed)
            for (size_t other = Setup; other < handler; ++other)
                if (bits(other, 0, 12) == 0x944) reach(other + 1, live);
        if (opcode == 0x941)
            for (size_t other = Setup; other < handler; ++other)
                if (bits(other, 0, 12) == 0x945)
                    reach(static_cast<size_t>(destination_of(other)) / 16, live);
    }
    result.handler = target;
    return result;
}

} // namespace Shader::Ampere
