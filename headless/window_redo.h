// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// (EglantinePS5) A host-code access to a guest page the 64-bit window cannot show (window_step.h says which
// and why), made through the backing without single steps: they do not work on the console ("single steps do
// not work here", every adventure game run at 418-445 s).
//
// The faulting instruction is read (from the app's own file, host_code_file.h: the code in memory is
// execute-only), and a copy of it is run in a slot of executable memory with one change: its memory operand
// is written as [register], a register the instruction does not use otherwise, which the handler sets to the
// place in the backing. Everything else is the instruction itself: any load, store, read-modify-write or
// AVX operation, its registers and its flags, and a locked one stays atomic. After it the slot reads an
// address nothing maps: that second fault ends it (Finish), the borrowed register gets its value back and
// the thread goes on behind the original. Only the instruction's length and its operand are decoded, never
// what it does.
//
// An access that may reach into the next guest page, which lies elsewhere in the backing, is made on a copy
// of the bytes on both sides, and the bytes it changed are written back (not atomic, the one such case).
// String instructions (implicit rsi, rdi) are run one element at a time, a repeated one coming back for
// each. Refused, with the reason: gathers, fs/gs and 32-bit addresses, calls and jumps through memory, the
// state savers (fxsave, xsave, fnsave), AVX-512.
//
// Costs nothing until such a fault; then two signals an access.
#include <pthread.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include "../src/fastmem.h"

namespace Eden::WindowRedo {

// ---- The instruction ----

struct Instruction {
    std::uint8_t length = 0;      // bytes, prefixes and immediate included
    std::uint8_t bytes = 0;       // the most bytes the access may touch
    bool string = false;          // movs, cmps, stos, lods, scas: the operands are rsi / rdi
    bool uses_rsi = false, uses_rdi = false;
    bool compares = false;        // cmps, scas: repeated while the flags say so
    std::uint8_t repeat = 0;      // the repeat prefix of a string instruction (0xF2, 0xF3), 0 none
    bool locked = false;
    std::uint8_t legacy = 0;      // bytes of prefixes before REX, VEX or the opcode
    std::uint8_t rex = 0;         // the REX byte, 0 none
    std::uint8_t vex = 0;         // the VEX prefix's length, 0 none
    std::uint8_t opcode_at = 0;   // the first opcode byte (behind REX or VEX)
    std::uint8_t modrm_at = 0;
    std::uint8_t immediate_at = 0;
    bool high_bytes = false;      // names ah, ch, dh or bh: may not get a REX prefix
    std::int8_t base = -1, index = -1; // the operand's registers, -1 none (the processor's numbering)
    std::uint8_t scale = 0;       // shift of the index
    std::int32_t displacement = 0;
    std::uint16_t used = 0;       // registers the instruction names besides its memory operand (bits)
};

// Decodes the instruction at `code` (`size` bytes readable). Null: done; else why it is not taken.
inline const char* Decode(const std::uint8_t* code, std::size_t size, Instruction& out) noexcept {
    out = Instruction{};
    constexpr const char* Short = "the instruction's bytes could not be read";
    std::size_t at = 0;
    const auto next = [&](std::uint8_t& byte) { return at < size && at < 15 ? (byte = code[at++], true) : false; };
    bool operand16 = false;
    std::uint8_t repeat = 0, op = 0;
    for (;;) {
        if (!next(op)) return Short;
        if (op == 0x66) operand16 = true;
        else if (op == 0xF2 || op == 0xF3) repeat = op;
        else if (op == 0xF0) out.locked = true;
        else if (op == 0x64 || op == 0x65) return "an fs or gs address";
        else if (op == 0x67) return "a 32-bit address";
        else if (op != 0x26 && op != 0x2E && op != 0x36 && op != 0x3E) break;
    }
    out.legacy = static_cast<std::uint8_t>(at - 1);
    std::uint8_t rex = 0;
    unsigned map = 1; // 1 one-byte opcodes, 2 0F, 3 0F 38, 4 0F 3A
    unsigned vector = 0; // vvvv
    bool wide = false; // VEX.L
    if (op == 0xC4 || op == 0xC5) {
        std::uint8_t first, second;
        if (!next(first)) return Short;
        if (op == 0xC5) {
            out.vex = 2;
            second = first & 0x7F;
            rex = first & 0x80 ? 0 : 4;
            map = 2;
        } else {
            if (!next(second)) return Short;
            out.vex = 3;
            rex = static_cast<std::uint8_t>(~first >> 5 & 7);
            map = (first & 0x1F) + 1u;
            if (map < 2 || map > 4) return "an unknown VEX map";
            if (second & 0x80) rex |= 8;
        }
        vector = ~second >> 3 & 15;
        wide = second & 4;
    } else if (op == 0x62) {
        return "an AVX-512 instruction";
    } else {
        if ((op & 0xF0) == 0x40) {
            out.rex = rex = op;
            if (!next(op)) return Short;
        }
        if (op == 0x0F) {
            out.opcode_at = static_cast<std::uint8_t>(at - 1);
            if (!next(op)) return Short;
            map = 2;
            if (op == 0x38 || op == 0x3A) {
                map = op == 0x38 ? 3 : 4;
                if (!next(op)) return Short;
            }
        }
    }
    if (out.vex) {
        out.opcode_at = static_cast<std::uint8_t>(at);
        if (!next(op)) return Short;
    } else if (map == 1) {
        out.opcode_at = static_cast<std::uint8_t>(at - 1);
    }

    if (map == 1 && ((op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF))) {
        out.string = true;
        out.repeat = repeat;
        out.uses_rsi = op <= 0xA7 || op == 0xAC || op == 0xAD;
        out.uses_rdi = op <= 0xA7 || op == 0xAA || op == 0xAB || op == 0xAE || op == 0xAF;
        out.compares = op == 0xA6 || op == 0xA7 || op >= 0xAE;
        out.bytes = !(op & 1) ? 1 : rex & 8 ? 8 : operand16 ? 2 : 4;
        out.length = static_cast<std::uint8_t>(at);
        return nullptr;
    }

    // Whether a ModRM byte follows, the immediate behind it, and how much memory it may touch.
    unsigned immediate = 0;
    bool immediate_by_reg = false; // F6, F7: only test (reg 0, 1) has one
    const unsigned word = operand16 ? 2 : 4;
    out.bytes = 8;
    if (out.vex) {
        out.bytes = wide ? 32 : 16;
        if (map == 2 && op == 0x77) return "no memory operand";
        if (map == 2 && ((op >= 0x70 && op <= 0x73) || op == 0xC2 || op == 0xC4 || op == 0xC5 || op == 0xC6)) immediate = 1;
        if (map == 3 && op >= 0x90 && op <= 0x93) return "a gather";
        if (map == 4) immediate = 1;
    } else if (map == 1) {
        const bool arithmetic = op < 0x40 && (op & 7) < 4;
        if (!arithmetic && op != 0x63 && op != 0x69 && op != 0x6B && !(op >= 0x80 && op <= 0x8F) && op != 0xC0 && op != 0xC1 &&
            op != 0xC6 && op != 0xC7 && !(op >= 0xD0 && op <= 0xD3) && !(op >= 0xD8 && op <= 0xDF) && op != 0xF6 && op != 0xF7 &&
            op != 0xFE && op != 0xFF)
            return "not an instruction with a memory operand it could take";
        if (op == 0x82 || op == 0x8D) return "no memory operand";
        if (op == 0x69 || op == 0x81 || op == 0xC7) immediate = word;
        if (op == 0x6B || op == 0x80 || op == 0x83 || op == 0xC0 || op == 0xC1 || op == 0xC6) immediate = 1;
        if (op == 0xF6 || op == 0xF7) immediate = op == 0xF6 ? 1 : word, immediate_by_reg = true;
    } else if (map == 2) {
        const bool plain = (op >= 0x10 && op <= 0x17) || (op >= 0x28 && op <= 0x2F) || (op >= 0x51 && op <= 0x70) ||
                           (op >= 0x74 && op <= 0x76) || (op >= 0x7C && op <= 0x7F) || op == 0xC2 || op == 0xC6 || op >= 0xD0;
        const bool general = (op >= 0x40 && op <= 0x4F) || (op >= 0x90 && op <= 0x9F) || (op >= 0xA3 && op <= 0xA5) ||
                             (op >= 0xAB && op <= 0xC1) || op == 0xC3 || op == 0xC4 || op == 0xC7;
        if (!plain && !general) return "not an instruction with a memory operand it could take";
        if (plain) out.bytes = 16;
        if (op == 0x70 || op == 0xA4 || op == 0xAC || op == 0xBA || op == 0xC2 || op == 0xC4 || op == 0xC6) immediate = 1;
    } else {
        out.bytes = map == 3 && (op == 0xF0 || op == 0xF1) ? 8 : 16;
        if (map == 4) immediate = 1;
    }

    std::uint8_t modrm;
    out.modrm_at = static_cast<std::uint8_t>(at);
    if (!next(modrm)) return Short;
    const unsigned mod = modrm >> 6, reg = modrm >> 3 & 7, rm = modrm & 7;
    if (mod == 3) return "no memory operand";
    if (!out.vex && map == 1) {
        if (op == 0xFF && reg >= 2 && reg <= 5) return "a call or a jump through memory";
        if (op == 0x8F && reg != 0) return "an XOP instruction";
        if ((op == 0xC6 || op == 0xC7) && reg != 0) return "no memory operand";
        if (op >= 0xD8 && op <= 0xDF) {
            out.bytes = 10;
            if ((op == 0xD9 || op == 0xDD) && (reg == 4 || reg == 6)) return "the x87 state";
        }
        const bool byte_register = (op < 0x40 && (op & 7) != 1 && (op & 7) != 3) || op == 0x84 || op == 0x86 || op == 0x88 || op == 0x8A;
        out.high_bytes = byte_register && !rex && reg >= 4;
    } else if (!out.vex && map == 2) {
        if (op == 0xAE && reg != 2 && reg != 3 && reg != 7) return "the vector state";
        if (op == 0xC7) {
            if (reg != 1) return "the processor's state";
            out.bytes = 16;
        }
        out.high_bytes = (op == 0xB0 || op == 0xC0) && !rex && reg >= 4;
    }
    if (immediate_by_reg && reg > 1) immediate = 0;
    out.used = static_cast<std::uint16_t>(1u << (reg | (rex & 4 ? 8 : 0)));
    if (out.vex) out.used |= static_cast<std::uint16_t>(1u << vector);

    unsigned displacement = mod == 1 ? 1 : mod == 2 ? 4 : 0;
    if (rm == 4) {
        std::uint8_t sib;
        if (!next(sib)) return Short;
        const unsigned index = (sib >> 3 & 7) | (rex & 2 ? 8 : 0), base = sib & 7;
        out.scale = sib >> 6;
        if (index != 4) out.index = static_cast<std::int8_t>(index);
        if (base == 5 && mod == 0) displacement = 4;
        else out.base = static_cast<std::int8_t>(base | (rex & 1 ? 8 : 0));
    } else if (rm == 5 && mod == 0) {
        return "an address in the app's own data";
    } else {
        out.base = static_cast<std::int8_t>(rm | (rex & 1 ? 8 : 0));
    }
    if (at + displacement + immediate > size || at + displacement + immediate > 15) return Short;
    if (displacement == 1) out.displacement = static_cast<std::int8_t>(code[at]);
    if (displacement == 4) std::memcpy(&out.displacement, code + at, 4);
    at += displacement;
    out.immediate_at = static_cast<std::uint8_t>(at);
    out.length = static_cast<std::uint8_t>(at + immediate);
    return nullptr;
}

// The register the copy's operand goes through: one the instruction does not name. r8 and up (no
// instruction uses those without naming them, and as a plain [register] none needs more than a ModRM byte);
// for one that names ah..bh, which has no way to say so beside a REX prefix, rsi.
inline unsigned Borrowed(const Instruction& in) noexcept {
    if (in.high_bytes) return 6;
    for (const unsigned reg : {8u, 9u, 10u, 11u, 14u})
        if (!(in.used >> reg & 1)) return reg;
    return 15; // (five candidates above, two registers named at most)
}

// Writes the copy: the instruction with [borrowed] as its operand (a string instruction: one element of it).
// At most 16 bytes. Returns its length.
inline std::size_t Encode(const std::uint8_t* code, const Instruction& in, unsigned borrowed, std::uint8_t* out) noexcept {
    std::size_t n = 0;
    if (in.string) {
        for (std::size_t i = 0; i < in.length; ++i)
            if (i >= in.legacy || (code[i] != 0xF2 && code[i] != 0xF3)) out[n++] = code[i];
        return n;
    }
    for (std::size_t i = 0; i < in.legacy; ++i) out[n++] = code[i];
    const bool high = borrowed >= 8;
    if (in.vex) {
        const std::uint8_t* const vex = code + in.legacy;
        out[n++] = 0xC4;
        // R as it was, no index (X is stored inverted), B by the register; the map; W, vvvv, L and pp.
        out[n++] = static_cast<std::uint8_t>((vex[1] & 0x80) | 0x40 | (high ? 0 : 0x20) | (in.vex == 2 ? 1 : vex[1] & 0x1F));
        out[n++] = in.vex == 2 ? vex[1] & 0x7F : vex[2];
    } else if (in.rex || high) {
        out[n++] = static_cast<std::uint8_t>(0x40 | (in.rex & 0x0C) | (high ? 1 : 0));
    }
    for (std::size_t i = in.opcode_at; i < in.modrm_at; ++i) out[n++] = code[i];
    out[n++] = static_cast<std::uint8_t>((code[in.modrm_at] & 0x38) | (borrowed & 7));
    for (std::size_t i = in.immediate_at; i < in.length; ++i) out[n++] = code[i];
    return n;
}

// ---- The access ----

inline constexpr std::size_t SlotBytes = 64, Slots = 64, CodeBytes = SlotBytes * Slots;
inline constexpr std::size_t GuestPage = 0x1000;
// The read behind the copy: mov al, [NowhereAddress]. Nothing maps the first page.
inline constexpr std::uint32_t NowhereAddress = 0x10;

struct Operand {
    std::uint64_t* reg;       // the register set for the copy, in the handler's context: only while it runs
    unsigned number;          // that register (the processor's numbering)
    std::uint64_t saved, set; // its value, and the one it had for the copy
    std::uintptr_t address;   // the access's window address
    unsigned bytes;           // the most it may touch
    std::uintptr_t part[2];   // where its first page and the next lie in the backing (0: not to be had)
    unsigned first;           // its bytes in the first page
    bool tracked[2];          // write-tracked pages
    bool copied;              // made on `copy`
    alignas(64) std::uint8_t copy[128], before[64];
};
struct Slot {
    std::atomic<std::uintptr_t> owner{0}; // the thread
    std::uint64_t rip;                    // the instruction's address
    unsigned length;                      // of the original
    std::size_t end;                      // of the copy, in the slot
    std::uint8_t repeat;
    bool compares;
    std::atomic<bool> touching{false};    // the handler itself is at the backing (Touching)
    unsigned operands;
    Operand operand[2];
};
inline Slot slots[Slots];
inline std::uint8_t* writable = nullptr;    // CodeBytes, and the same memory
inline std::uint64_t executable = 0;        // where it is executable; 0: off
// Reads up to `size` bytes of the app's code at `address`; how many (from a signal handler).
inline std::size_t (*read_code)(std::uint64_t address, std::uint8_t* out, std::size_t size) noexcept = nullptr;
// Counters: accesses made, made on a copy, locked ones among those, refused.
inline std::atomic<std::uint64_t> done{0}, copied{0}, copied_locked{0}, refused{0};
inline std::atomic<const char*> last_refusal{"none refused"};

inline std::uintptr_t Self() noexcept { return (std::uintptr_t)pthread_self(); }
inline Slot* Find(std::uintptr_t self) noexcept {
    for (Slot& slot : slots)
        if (slot.owner.load(std::memory_order_acquire) == self) return &slot;
    return nullptr;
}
// Whether this thread's handler is reading or writing the backing for a copy: a fault there is the guest
// memory service's to serve, although it is a fault inside a fault handler.
inline bool Touching() noexcept {
    if (!executable) return false;
    const Slot* const slot = Find(Self());
    return slot && slot->touching.load(std::memory_order_relaxed);
}

inline std::uint64_t& Register(void* context, unsigned number) noexcept {
    // fastmem.h's order: rdi rsi rdx rcx r8 r9 rax rbx rbp r10 ... r15.
    static constexpr std::uint8_t order[16] = {6, 3, 2, 7, 0, 8, 1, 0, 4, 5, 9, 10, 11, 12, 13, 14};
    return number == 4 ? Fastmem::ContextRsp(context) : Fastmem::ContextGpr(context, order[number]);
}

// Where `operand` lies in the backing, and the register for the copy. Null: done.
inline const char* Place(Slot& slot, Operand& operand, std::uintptr_t fault, bool write) noexcept {
    const auto page_of = Fastmem::window64_page.load(std::memory_order_acquire);
    if (!page_of) return "no window";
    const char* why = "";
    const std::uintptr_t page = operand.address & ~std::uintptr_t{GuestPage - 1}, next = page + GuestPage;
    operand.copied = false;
    operand.part[1] = 0;
    operand.tracked[0] = operand.tracked[1] = false;
    if (!page_of(reinterpret_cast<void*>(page), write && fault < next, &operand.part[0], &operand.tracked[0], &why)) return why;
    operand.part[0] += operand.address - page;
    operand.first = static_cast<unsigned>(next - operand.address < operand.bytes ? next - operand.address : operand.bytes);
    operand.set = operand.part[0];
    if (operand.first == operand.bytes) return nullptr;
    // (It may reach the next page: `bytes` is a bound. One that cannot be had is an error only if the fault is there.
    //  The page without the fault is asked for as a read: tracked, and written after all, it is noted.)
    if (!page_of(reinterpret_cast<void*>(next), write && fault >= next, &operand.part[1], &operand.tracked[1], &why)) {
        if (fault >= next) return why;
        operand.part[1] = 0;
    }
    if (operand.part[1] == operand.part[0] + operand.first) return nullptr;
    operand.copied = true;
    std::uint8_t* const to = operand.copy + operand.address % 64; // (an aligned access stays one)
    slot.touching.store(true, std::memory_order_relaxed);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    std::memset(operand.before, 0, sizeof(operand.before));
    std::memcpy(operand.before, reinterpret_cast<const void*>(operand.part[0]), operand.first);
    if (operand.part[1])
        std::memcpy(operand.before + operand.first, reinterpret_cast<const void*>(operand.part[1]), operand.bytes - operand.first);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    slot.touching.store(false, std::memory_order_relaxed);
    std::memcpy(to, operand.before, operand.bytes);
    operand.set = reinterpret_cast<std::uint64_t>(to);
    return nullptr;
}

// A window fault of host code that the window could not serve. True: return from the handler, the access is
// made in the slot. False: not taken (last_refusal says why), nothing changed.
inline bool Begin(void* fault, bool write, void* context) noexcept {
    if (!executable || !context) return false;
    const auto refuse = [](const char* why, Slot* slot = nullptr) {
        if (slot) slot->owner.store(0, std::memory_order_release);
        last_refusal.store(why, std::memory_order_relaxed);
        refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(fault), self = Self();
    const std::uint64_t rip = Fastmem::ContextRip(context);
    if (Find(self)) return refuse("a fault in the copy of an instruction");
    std::uint8_t code[16];
    const std::size_t size = read_code ? read_code(rip, code, sizeof(code)) : 0;
    if (size == 0) return refuse("no code at that address in the app's file (a system library?)");
    Instruction in;
    if (const char* const why = Decode(code, size, in)) return refuse(why);

    Slot* slot = nullptr;
    for (Slot& each : slots) {
        std::uintptr_t free = 0;
        if (each.owner.compare_exchange_strong(free, self, std::memory_order_acq_rel)) {
            slot = &each;
            break;
        }
    }
    if (!slot) return refuse("64 threads in such an access");
    slot->operands = 0;
    slot->rip = rip;
    slot->length = in.length;
    slot->repeat = in.repeat;
    slot->compares = in.compares;
    unsigned borrowed = 0;
    if (in.string) {
        const std::uintptr_t window = Fastmem::Window64Base();
        bool met = false;
        for (const unsigned number : {6u, 7u}) { // rsi, rdi
            if (!(number == 6 ? in.uses_rsi : in.uses_rdi)) continue;
            Operand& operand = slot->operand[slot->operands];
            operand.number = number;
            operand.saved = Register(context, number);
            operand.address = operand.saved;
            operand.bytes = in.bytes;
            const bool here = address - operand.address < in.bytes;
            met |= here;
            // (The other operand goes through the backing too when it is in the window: no second fault.)
            if (operand.address - window >= (std::uint64_t{1} << Fastmem::Window64Bits)) continue;
            if (const char* const why = Place(*slot, operand, here ? address : 0, here && write)) {
                if (here) return refuse(why, slot);
                continue;
            }
            ++slot->operands;
        }
        if (!met) return refuse("the instruction in the app's file is not at that address", slot);
    } else {
        Operand& operand = slot->operand[0];
        operand.address = static_cast<std::uintptr_t>(static_cast<std::int64_t>(in.displacement));
        if (in.base >= 0) operand.address += Register(context, static_cast<unsigned>(in.base));
        if (in.index >= 0) operand.address += Register(context, static_cast<unsigned>(in.index)) << in.scale;
        operand.bytes = in.bytes;
        // (Also what tells a file that is not this program's: the instruction it holds would be another.)
        if (address - operand.address >= in.bytes) return refuse("the instruction in the app's file is not at that address", slot);
        if (const char* const why = Place(*slot, operand, address, write)) return refuse(why, slot);
        borrowed = Borrowed(in);
        operand.number = borrowed;
        operand.saved = Register(context, borrowed);
        slot->operands = 1;
    }
    for (unsigned i = 0; i < slot->operands; ++i) {
        const Operand& operand = slot->operand[i];
        Register(context, operand.number) = operand.set;
        if (!operand.copied) continue;
        copied.fetch_add(1, std::memory_order_relaxed);
        if (in.locked) copied_locked.fetch_add(1, std::memory_order_relaxed);
    }
    const std::size_t offset = static_cast<std::size_t>(slot - slots) * SlotBytes;
    std::uint8_t* const out = writable + offset;
    std::size_t n = Encode(code, in, borrowed, out);
    slot->end = n;
    for (const std::uint8_t byte : {0x8A, 0x04, 0x25}) out[n++] = byte; // mov al, [disp32]
    std::memcpy(out + n, &NowhereAddress, 4);
    Fastmem::ContextRip(context) = executable + offset;
    return true;
}

// The slot whose copy the interrupted thread is in; null when it is in none.
inline Slot* Running(void* context) noexcept {
    const std::uint64_t offset = Fastmem::ContextRip(context) - executable;
    if (!executable || offset >= CodeBytes) return nullptr;
    Slot& slot = slots[offset / SlotBytes];
    return slot.owner.load(std::memory_order_acquire) == Self() ? &slot : nullptr;
}

// The first thing a fault handler asks: whether the fault is the end of a copy. True: return from it.
inline bool Finish(void* context) noexcept {
    Slot* const slot = Running(context);
    if (!slot || (Fastmem::ContextRip(context) - executable) % SlotBytes != slot->end) return false;
    const auto note = Fastmem::window64_note_written.load(std::memory_order_acquire);
    for (unsigned i = 0; i < slot->operands; ++i) {
        Operand& operand = slot->operand[i];
        std::uint64_t& reg = Register(context, operand.number);
        reg = slot->operand[i].saved + (reg - operand.set); // (a string's moved on; a borrowed one did not)
        const std::uintptr_t pages[2] = {operand.address, operand.address + operand.first};
        if (!operand.copied) {
            for (unsigned p = 0; p < 2; ++p)
                if (note && operand.tracked[p]) note(reinterpret_cast<void*>(pages[p]));
            continue;
        }
        const std::uint8_t* const from = operand.copy + operand.address % 64;
        bool wrote[2]{};
        slot->touching.store(true, std::memory_order_relaxed);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        for (unsigned b = 0; b < operand.bytes; ++b) {
            const unsigned p = b >= operand.first;
            if (from[b] == operand.before[b] || !operand.part[p]) continue;
            *reinterpret_cast<volatile std::uint8_t*>(operand.part[p] + (p ? b - operand.first : b)) = from[b];
            wrote[p] = true;
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
        slot->touching.store(false, std::memory_order_relaxed);
        for (unsigned p = 0; p < 2; ++p)
            if (note && operand.tracked[p] && wrote[p]) note(reinterpret_cast<void*>(pages[p]));
    }
    bool again = false;
    if (slot->repeat) {
        const bool equal = Fastmem::ContextFlags(context) & 0x40;
        again = --Register(context, 1) != 0 && (!slot->compares || equal == (slot->repeat == 0xF3));
    }
    Fastmem::ContextRip(context) = slot->rip + (again ? 0 : slot->length);
    slot->owner.store(0, std::memory_order_release);
    done.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// A fault in a copy that nobody served: the thread is put back at the original instruction, for the report.
inline void Abandon(void* context) noexcept {
    Slot* const slot = Running(context);
    if (!slot) return;
    for (unsigned i = 0; i < slot->operands; ++i) Register(context, slot->operand[i].number) = slot->operand[i].saved;
    Fastmem::ContextRip(context) = slot->rip;
    slot->owner.store(0, std::memory_order_release);
}

} // namespace Eden::WindowRedo
