// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include "dynarmic/interface/optimization_flags.h"

namespace Dynarmic {
class ExclusiveMonitor;
}  // namespace Dynarmic

namespace Dynarmic {
namespace A64 {

using VAddr = std::uint64_t;

using Vector = std::array<std::uint64_t, 2>;
static_assert(sizeof(Vector) == sizeof(std::uint64_t) * 2, "Vector must be 128 bits in size");

enum class Exception {
    /// An UndefinedFault occured due to executing instruction with an unallocated encoding
    UnallocatedEncoding,
    /// An UndefinedFault occured due to executing instruction containing a reserved value
    ReservedValue,
    /// An unpredictable instruction is to be executed. Implementation-defined behaviour should now happen.
    /// This behaviour is up to the user of this library to define.
    /// Note: Constraints on unpredictable behaviour are specified in the ARMv8 ARM.
    UnpredictableInstruction,
    /// A WFI instruction was executed. You may now enter a low-power state. (Hint instruction.)
    WaitForInterrupt,
    /// A WFE instruction was executed. You may now enter a low-power state if the event register is clear. (Hint instruction.)
    WaitForEvent,
    /// A SEV instruction was executed. The event register of all PEs should be set. (Hint instruction.)
    SendEvent,
    /// A SEVL instruction was executed. The event register of the current PE should be set. (Hint instruction.)
    SendEventLocal,
    /// A YIELD instruction was executed. (Hint instruction.)
    Yield,
    /// A BRK instruction was executed. (Hint instruction.)
    Breakpoint,
    /// Attempted to execute a code block at an address for which MemoryReadCode returned std::nullopt.
    /// (Intended to be used to emulate memory protection faults.)
    NoExecuteFault,
};

enum class DataCacheOperation {
    /// DC CISW
    CleanAndInvalidateBySetWay,
    /// DC CIVAC
    CleanAndInvalidateByVAToPoC,
    /// DC CSW
    CleanBySetWay,
    /// DC CVAC
    CleanByVAToPoC,
    /// DC CVAU
    CleanByVAToPoU,
    /// DC CVAP
    CleanByVAToPoP,
    /// DC ISW
    InvalidateBySetWay,
    /// DC IVAC
    InvalidateByVAToPoC,
    /// DC ZVA
    ZeroByVA,
};

enum class InstructionCacheOperation {
    /// IC IVAU
    InvalidateByVAToPoU,
    /// IC IALLU
    InvalidateAllToPoU,
    /// IC IALLUIS
    InvalidateAllToPoUInnerSharable,
    /// Not an instruction: a block UserConfig::block_entry_hook named started (value: its PC)
    BlockEntryHook
};

/// What UserConfig::block_entry_hook asks for a block's start address.
enum class BlockEntryHook : std::uint8_t {
    None,
    /// Raise InstructionCacheOperationRaised(BlockEntryHook, pc), then branch to X16 without
    /// reading any guest code: the address is a synthetic one the callback stands behind (it sets
    /// X16 to where execution goes on). X16 (IP0) is free to clobber on a call to a function by
    /// the AArch64 procedure call standard.
    Thunk,
    /// EglantinePS5: answered in the block itself, with no callback: X0 = W1 | W2 << 20 (zero-
    /// extended; nvnDeviceGetTextureHandle), then return to X30.
    TextureHandle,
    /// EglantinePS5: X0 = W1 sign-extended (nvnDeviceGetImageHandle), then return to X30.
    ImageHandle,
    /// EglantinePS5: nvnChannelMaskStateSetChannelMask(state X0, target W1, r W2, g W3, b W4,
    /// a W5): the 32-bit mask at X0 gets 4 bits (r 1, g 2, b 4, a 8: the low byte of each
    /// argument non-zero) at target * 4 (target & 7), then return to X30.
    ChannelMask,
    /// EglantinePS5: nvnCommandBufferBindTexture / BindUniformBuffer written by the JIT itself (NvnRecordLayout):
    /// the check block (the function's own stub) goes on to the store block (stub + region) when the command buffer
    /// records with room in the game's memory, else to the callback (stub + 2 regions).
    BindTex1Check,
    BindTex1Store,
    BindUboCheck,
    BindUboStore,
    /// nvnCommandBufferCallCommands / CopyCommands(c X0, count W1, handles X2) with one handle: a 16-byte OP_CALL record.
    CallCheck,
    CallStore,
    /// A record described by the stub's template (nvn_templates): its check block, then its store block (stub + region) or the callback (stub + 2 regions).
    RecordCheck,
    RecordStore,
    /// Bit fields of the word at X0 described by the stub's template, then return to X30.
    Fields,
};

/// EglantinePS5: the NVN front end's command buffer (cmd_t) and record layout, set once before such stubs are translated.
struct NvnRecordLayout {
    std::uint64_t arena = 0;       ///< host address of guest address 0 (cmd_t's pointers are host addresses)
    std::uint64_t guest_size = 0;  ///< guest addresses below this map at arena + address
    std::uint64_t region = 0;      ///< bytes between a stub and its store block, and between that and its callback
    std::uint64_t base = 0;        ///< the first stub's address (a stub's slot: (pc - base) / 4 modulo region / 4)
    std::uint32_t off_recording = 0, off_cur = 0, off_end = 0, off_used = 0, off_bases = 0;
    std::uint32_t op_tex1 = 0, op_ubo_small = 0, tex1_nobase = 0, reserve = 0, op_call = 0;
};
inline NvnRecordLayout nvn_record_layout;

/// EglantinePS5: a call the JIT answers from a description (the NVN front end's nvn_direct_template, copied): by the stub's slot.
struct NvnTemplateField {
    std::uint8_t kind = 0;   ///< 0 register, 1 register through host_addr, 2 memory at register + src, 3 immediate, 4 register | immediate, 5 a float register's low 32 bits
    std::uint8_t reg = 0, bytes = 0;
    std::uint16_t dst = 0;   ///< byte offset in the record, its header included
    std::uint32_t src = 0;
    std::uint64_t imm = 0;
};
struct NvnTemplate {
    std::uint8_t type = 0;   ///< 0 a record, 1 bit fields of the word at X0, 3 one bit of it chosen by a register
    std::uint32_t op = 0, bytes = 0;
    std::uint8_t nfield = 0;
    NvnTemplateField field[8];
    std::uint8_t ncheck = 0;
    struct { std::uint8_t reg; bool wide; std::uint64_t below; } check[3];   ///< the register's low 32 bits (wide: 64) below `below`, else the callback
    std::uint8_t guest_reg = 0xff;   ///< a register that must hold an address in the game's memory (0 < r < guest_size)
    bool no_bases = false;
    std::uint8_t word_bytes = 0, nbit = 0;
    struct { std::uint8_t reg, off, width; } bit[6];
    bool word_set = false;         ///< type 1: the word starts as word_value
    std::uint64_t word_value = 0;
    std::uint8_t idx_reg = 0, idx_limit = 0, idx_off = 0, val_reg = 0;   ///< type 3: bit idx_off + idx_reg (below idx_limit, else no change) = val_reg's low byte != 0
};
inline const NvnTemplate* nvn_templates[4096]{};

struct UserCallbacks {
    virtual ~UserCallbacks() = default;

    // All reads through this callback are 4-byte aligned.
    // Memory must be interpreted as little endian.
    virtual std::optional<std::uint32_t> MemoryReadCode(VAddr vaddr) {
        return std::uint32_t(MemoryRead(vaddr, sizeof(std::uint32_t)));
    }

    // Reads through these callbacks may not be aligned.
    virtual std::uint64_t MemoryRead(VAddr vaddr, std::size_t size) = 0;
    virtual Vector MemoryRead128(VAddr vaddr) = 0;

    // Writes through these callbacks may not be aligned.
    virtual void MemoryWrite(VAddr vaddr, std::uint64_t value, std::size_t size) = 0;
    virtual void MemoryWrite128(VAddr vaddr, Vector value) = 0;

    // Writes through these callbacks may not be aligned.
    virtual bool MemoryWriteExclusive8(VAddr /*vaddr*/, std::uint8_t /*value*/, std::uint8_t /*expected*/) { return false; }
    virtual bool MemoryWriteExclusive16(VAddr /*vaddr*/, std::uint16_t /*value*/, std::uint16_t /*expected*/) { return false; }
    virtual bool MemoryWriteExclusive32(VAddr /*vaddr*/, std::uint32_t /*value*/, std::uint32_t /*expected*/) { return false; }
    virtual bool MemoryWriteExclusive64(VAddr /*vaddr*/, std::uint64_t /*value*/, std::uint64_t /*expected*/) { return false; }
    virtual bool MemoryWriteExclusive128(VAddr /*vaddr*/, Vector /*value*/, Vector /*expected*/) { return false; }

    // If this callback returns true, the JIT will assume MemoryRead* callbacks will always
    // return the same value at any point in time for this vaddr. The JIT may use this information
    // in optimizations.
    // A conservative implementation that always returns false is safe.
    virtual bool IsReadOnlyMemory(VAddr /*vaddr*/) { return false; }

    // This callback is called whenever a SVC instruction is executed.
    virtual void CallSVC(std::uint32_t swi) = 0;

    virtual void ExceptionRaised(VAddr pc, Exception exception) = 0;
    virtual void DataCacheOperationRaised(DataCacheOperation /*op*/, VAddr /*value*/) {}
    virtual void InstructionCacheOperationRaised(InstructionCacheOperation /*op*/, VAddr /*value*/) {}
    virtual void InstructionSynchronizationBarrierRaised() {}

    // Timing-related callbacks
    // ticks ticks have passed
    virtual void AddTicks(std::uint64_t ticks) = 0;
    // How many more ticks am I allowed to execute?
    virtual std::uint64_t GetTicksRemaining() = 0;
    // Get value in the emulated counter-timer physical count register.
    virtual std::uint64_t GetCNTPCT() = 0;
};

struct UserConfig {
    /// Fastmem Pointer
    /// This should point to the beginning of a 2^page_table_address_space_bits bytes
    /// address space which is in arranged just like what you wish for emulated memory to
    /// be. If the host page faults on an address, the JIT will fallback to calling the
    /// MemoryRead*/MemoryWrite* callbacks.
    std::optional<std::uintptr_t> fastmem_pointer = std::nullopt;

    UserCallbacks* callbacks;

    ExclusiveMonitor* global_monitor = nullptr;

    /// Pointer to where TPIDRRO_EL0 is stored. This pointer will be inserted into
    /// emitted code.
    const std::uint64_t* tpidrro_el0 = nullptr;

    /// Pointer to where TPIDR_EL0 is stored. This pointer will be inserted into
    /// emitted code.
    std::uint64_t* tpidr_el0 = nullptr;

    /// Pointer to the page table which we can use for direct page table access.
    /// If an entry in page_table is null, the relevant memory callback will be called.
    /// If page_table is nullptr, all memory accesses hit the memory callbacks.
    void** page_table = nullptr;

    /// This selects other optimizations than can't otherwise be disabled by setting other
    /// configuration options. This includes:
    /// - IR optimizations
    /// - Block linking optimizations
    /// - RSB optimizations
    /// This is intended to be used for debugging.
    OptimizationFlag optimizations = all_safe_optimizations;

    /// Declares how many valid address bits are there in virtual addresses.
    /// Determines the size of page_table. Valid values are between 12 and 64 inclusive.
    /// This is only used if page_table is not nullptr.
    std::uint32_t page_table_address_space_bits = 36;

    /// Applies a bit mask to the bits in host pointers from the page table.
    /// The intention behind this is to allow users of Dynarmic to pack attributes in the
    /// same integer and update the pointer attribute pair atomically.
    /// If the configured value is ~(0b111ULL), all pointers will be forcefully aligned to 8 bytes.
    std::uint64_t page_table_pointer_mask = 0;

    /// Log2 of the size per page entry, value should be either 3 or 4
    std::uint32_t page_table_log2_stride = 3;

    /// Setting this value has Dynarmic check the specified bit of the page pointer provided by page table.
    /// If the bit is set to 1, Dynarmic will treat it as unmapped.
    /// This bit should be included as part of `page_table_pointer_mask`.
    std::optional<std::uint8_t> page_table_marked_bit = std::nullopt;

    /// If this value is set, Dynarmic will sign extend the page table pointer by this bit.
    /// Useful for compacting bits into the page table and should be used as part of `page_table_pointer_mask`.
    std::optional<std::uint8_t> page_table_sign_extension = std::nullopt;

    /// Counter-timer frequency register. The value of the register is not interpreted by
    /// dynarmic.
    std::uint32_t cntfrq_el0 = 600000000;

    /// CTR_EL0<27:24> is log2 of the cache writeback granule in words.
    /// CTR_EL0<23:20> is log2 of the exclusives reservation granule in words.
    /// CTR_EL0<19:16> is log2 of the smallest data/unified cacheline in words.
    /// CTR_EL0<15:14> is the level 1 instruction cache policy.
    /// CTR_EL0<3:0> is log2 of the smallest instruction cacheline in words.
    std::uint32_t ctr_el0 = 0x8444c004;

    /// DCZID_EL0<3:0> is log2 of the block size in words
    /// DCZID_EL0<4> is 0 if the DC ZVA instruction is permitted.
    std::uint32_t dczid_el0 = 4;

    /// Declares how many valid address bits are there in virtual addresses.
    /// Determines the size of fastmem arena. Valid values are between 12 and 64 inclusive.
    /// This is only used if fastmem_pointer is set.
    std::uint32_t fastmem_address_space_bits = 36;

    // Minimum size is about 8MiB. Maximum size is about 128MiB (arm64 host) or 2GiB (x64 host).
    // Maximum size is limited by the maximum length of a x86_64 / arm64 jump.
    std::uint32_t code_cache_size = 128 * 1024 * 1024;  // bytes

    /// Diagnostics: when set, the x64 backend counts here the dispatcher's C++ block lookups,
    /// the blocks it compiles and full code cache clears. The thread that runs the JIT writes
    /// them (a clear asked for while it is idle runs on the asking thread); JITs that run on the
    /// same host thread may share one.
    struct Counters {
        std::uint64_t block_lookups = 0;
        std::uint64_t blocks_compiled = 0;
        std::uint64_t cache_clears = 0;
    };
    Counters* counters = nullptr;

    /// Determines if we should detect memory accesses via page_table that straddle are
    /// misaligned. Accesses that straddle page boundaries will fallback to the relevant
    /// memory callback.
    /// This value should be the required access sizes this applies to ORed together.
    /// To detect any access, use: 8 | 16 | 32 | 64 | 128.
    std::uint8_t detect_misaligned_access_via_page_table = 0;

    /// Processor ID
    std::uint8_t processor_id = 0;

    /// Asked for each block's start address when the block is translated (see BlockEntryHook).
    /// Null: no hooks.
    BlockEntryHook (*block_entry_hook)(std::uint64_t pc) = nullptr;

    /// This enables unsafe optimizations that reduce emulation accuracy in favour of speed.
    /// For safety, in order to enable unsafe optimizations you have to set BOTH this flag
    /// AND the appropriate flag bits above.
    /// The prefered and tested mode for this library is with unsafe optimizations disabled.
    bool unsafe_optimizations = false;

    /// When set to true, UserCallbacks::DataCacheOperationRaised will be called when any
    /// data cache instruction is executed. Notably DC ZVA will not implicitly do anything.
    /// When set to false, UserCallbacks::DataCacheOperationRaised will never be called.
    /// Executing DC ZVA in this mode will result in zeros being written to memory.
    bool hook_data_cache_operations = false;

    /// When set to true, UserCallbacks::InstructionSynchronizationBarrierRaised will be
    /// called when an ISB instruction is executed.
    /// When set to false, ISB will be treated as a NOP instruction.
    bool hook_isb = false;

    /// When set to true, UserCallbacks::ExceptionRaised will be called when any hint
    /// instruction is executed.
    bool hook_hint_instructions = false;

    /// Determines what happens if the guest accesses an entry that is off the end of the
    /// page table. If true, Dynarmic will silently mirror page_table's address space. If
    /// false, accessing memory outside of page_table bounds will result in a call to the
    /// relevant memory callback.
    /// This is only used if page_table is not nullptr.
    bool silently_mirror_page_table = true;

    /// Determines if the pointer in the page_table shall be offseted locally or globally.
    /// 'false' will access page_table[addr >> bits][addr & mask]
    /// 'true'  will access page_table[addr >> bits][addr]
    /// Note: page_table[addr >> bits] will still be checked to verify active pages.
    ///       So there might be wrongly faulted pages which maps to nullptr.
    ///       This can be avoided by carefully allocating the memory region.
    bool absolute_offset_page_table = false;

    /// Determines if the above option only triggers when the misalignment straddles a
    /// page boundary.
    bool only_detect_misalignment_via_page_table_on_page_boundary = false;

    /// Determines if instructions that pagefault should cause recompilation of that block
    /// with fastmem disabled.
    /// Recompiled code will use the page_table if this is available, otherwise memory
    /// accesses will hit the memory callbacks.
    bool recompile_on_fastmem_failure = true;

    /// Determines what happens if the guest accesses an entry that is off the end of the
    /// fastmem arena. If true, Dynarmic will silently mirror fastmem's address space. If
    /// false, accessing memory outside of fastmem bounds will result in a call to the
    /// relevant memory callback.
    /// This is only used if fastmem_pointer is set.
    bool silently_mirror_fastmem = true;

    /// Determines if we should use the above fastmem_pointer for exclusive reads and
    /// writes. On x64, dynarmic currently relies on x64 cmpxchg semantics which may not
    /// provide fully accurate emulation.
    bool fastmem_exclusive_access = false;
    /// Determines if exclusive access instructions that pagefault should cause
    /// recompilation of that block with fastmem disabled. Recompiled code will use memory
    /// callbacks.
    bool recompile_on_exclusive_fastmem_failure = true;

    /// x64 only. The register allocator moves a value it must evict into a free callee-saved
    /// GPR when there is one, instead of spilling it to the stack.
    bool spill_to_free_gpr = false;

    /// x64 only. When an instruction overwrites an operand that is still needed later, the
    /// register allocator writes into a copy in a free register instead of evicting the original.
    bool scratch_copy_to_free_reg = false;

    /// x64 only, with unchecked 64-bit fastmem. A base + immediate address whose only use is one
    /// load or store is folded into that access's addressing mode instead of computed with LEA.
    bool fold_address_offsets = false;

    /// x64 only. Scalar floating-point loads and stores (S and D) move between memory and an XMM
    /// register directly instead of through a GPR (from Lichii #3756).
    /// (EglantinePS5) Also: S and D registers are read and written as the whole vector register they are part of, so
    /// that a value the block has in a host register is used again whatever the width of the next access to it.
    bool fp_memory_in_xmm = false;

    /// x64 only, with reuse_host_flags. A conditional branch right after FCMP/FCMPE branches on the host's compare, and FCSEL/CSEL
    /// after one select with it, instead of on the guest NZCV read back from the guest state; the NZCV is still written, unless
    /// the block writes it again before anything could read it (from Lichii #3675, #3679 and #3682, which adapt Headchii's).
    bool fp_compare_flags = false;

    /// (EglantinePS5) x64 only, with FMA and Unsafe_InaccurateNaN. FMADD, FMLA and their kind are the host's instruction alone: no
    /// check for a NaN result (its payload may differ), nor, with FPCR.FZ, for one that rounds up to the smallest normal number
    /// (the guest flushes it to zero before rounding, the host keeps it).
    bool plain_fma = false;

    /// x64 only. A 32-bit value known to be zero-extended in its host register (written by a
    /// 32-bit instruction) is not zero-extended again by SetW / ZeroExtendWordToLong.
    bool elide_redundant_zext = false;

    /// x64 only. Blocks do not save and set up %rbp as a frame pointer (nothing in the JIT
    /// reads it; Windows unwinding does not use it).
    bool omit_block_frame = false;

    /// x64 only, without cycle counting. Links to a higher guest PC skip the halt check; links
    /// to the same or a lower PC and indirect branches (RSB/fast dispatch) check it instead, so
    /// every loop still sees a halt request.
    bool halt_check_on_back_edges = false;

    /// x64 only. Return stack buffer entries used (power of two, 8 to 32).
    std::uint32_t rsb_size = 8;

    /// x64 only. Unlinked block exits jump to one shared stub per target (PC store + dispatcher
    /// return) instead of an inline stub, so patch sites are 5/6 bytes instead of 22/23.
    bool compact_block_exits = false;

    /// x64 only. Cold code (memory-access fault and abort paths, atomic fallbacks, exit stubs) is
    /// emitted into a separate region at the end of the code cache, away from the hot blocks.
    bool far_code = false;

    /// (EglantinePS5) x64 only, with far_code and a code space that has a writable alias: the cold code goes
    /// into 2 MiB pieces taken from the region as it fills, so nothing past the filled part is committed
    /// (far_code alone does nothing on the PS5). The stubs of unlinked block links are cold code too.
    bool far_code_pieces = false;

    /// (EglantinePS5) As far_code_pieces, which it needs: all deferred code goes there, also the fallbacks of
    /// floating-point operations (300 to 500 bytes each), which otherwise follow their block.
    bool far_code_all = false;

    /// (EglantinePS5) x64 only, with superblock_max_exits. A guest register's value that a later instruction of the block
    /// replaces, kept only because the block may leave between the two, is stored on the way out of that side exit
    /// (in its cold code) and not in the block.
    bool store_at_side_exits = false;

    /// (EglantinePS5) x64 only, without cycle counting. A block's conditional exit to a higher PC is the
    /// linked jump itself (jcc to the next block) instead of a jcc to a jmp, and CBZ/CBNZ/TBZ/TBNZ at a block's
    /// end branch on the test of the register without making a 0/1 value of it.
    bool direct_conditional_exits = false;

    /// (EglantinePS5) x64 only. ADD/SUB with an immediate take it as the instruction's own, and an operand
    /// that is used again is not copied before an LEA.
    bool short_add_sub = false;

    /// (EglantinePS5) x64 only, with a page table and a checked fastmem window of 32 to 63 bits: r14 holds the
    /// window's size, which every load and store compares its address with (3 bytes instead of 7, and no load),
    /// and the page table's address, which only the slow paths need, is read from the JIT state.
    bool fastmem_limit_register = false;

    /// (EglantinePS5) x64 only. r15 points into the JIT state's registers instead of at its start, so that X2 to
    /// X30, SP, the PC and the NZCV are within a one-byte displacement (4-byte instructions instead of 7).
    bool centered_state_pointer = false;

    /// (EglantinePS5) At least window_guard_low bytes below the fastmem window and window_guard_high above it are
    /// reserved and never mapped: an access there faults like one inside the window that shows nothing.
    bool fastmem_window_guarded = false;
    static constexpr std::uint64_t window_guard_low = std::uint64_t(32) << 20, window_guard_high = std::uint64_t(64) << 20;

    /// (EglantinePS5) x64 only, with fastmem_limit_register and fastmem_window_guarded. A load or store checks the
    /// base of its address, and its displacement (under 16 MiB) is the instruction's own: the sum is in the window or a guard.
    bool fold_window_offsets = false;

    /// (EglantinePS5) As fold_window_offsets. The accesses of a block at displacements from one base share one check.
    bool share_window_checks = false;

    /// x64 only. log2 of the number of fast dispatch table entries (0 = default 20) and whether
    /// the table is 4-way set associative (the four ways of a set share one cache line).
    std::uint32_t fast_dispatch_table_bits = 0;
    bool fast_dispatch_set_associative = false;

    /// x64 only, with FastDispatch and without cycle counting. log2 of the slots of the
    /// indirect branch cache (0 = off). BR and BLR then end in their own lookup: one slot of a
    /// per-core table, named by the branch site, holds the entry of the block the site went to
    /// last; the 8 bytes before a block's entry hold its location descriptor, so one compare
    /// tells whether the slot still answers, and the site's own indirect jump follows (the
    /// host predicts it per site). A miss takes the fast dispatch table and refills the slot.
    /// Guest-visible behaviour is unchanged. Every JIT that shares blocks must use one value.
    std::uint32_t indirect_branch_cache_bits = 0;
    /// Counts the cache's hits and the shared dispatcher's lookups too (two more instructions on
    /// those paths; misses and sites are always counted).
    bool indirect_branch_cache_stats = false;

    /// (EglantinePS5) Superblocks: a block goes on past a conditional branch (B.cond, CBZ/CBNZ,
    /// TBZ/TBNZ) with the next instruction, the branch's taken side becoming a side exit linked
    /// like a block's terminal, until the block has superblock_max_exits side exits or has run
    /// superblock_max_insns instructions (0 exits: every conditional branch ends its block). The
    /// guest range a block covers stays contiguous. x64 backend only.
    std::uint32_t superblock_max_exits = 0;
    std::uint32_t superblock_max_insns = 64;

    /// x64 only, without cycle counting. Conditional branches, CSEL and CBZ/TBZ use the host
    /// flags directly when the flag-setting instruction was emitted right before them, instead
    /// of reloading NZCV from the guest state (the state is still written).
    bool reuse_host_flags = false;

    /// x64 only, without cycle counting and with omit_block_frame. BL and BLR become a host
    /// `call` and RET a host `ret` once the guest return address matches the one the call
    /// pushed (else the fast dispatcher runs), so the host's return predictor predicts guest
    /// returns. Spills and the check bit move into the JIT state; the host stack holds one frame
    /// per guest call.
    bool host_call_return = false;

    /// This option relates to translation. Generally when we run into an unpredictable
    /// instruction the ExceptionRaised callback is called. If this is true, we define
    /// definite behaviour for some unpredictable instructions.
    bool define_unpredictable_behaviour = false;

    /// HACK:
    /// This tells the translator a wall clock will be used, thus allowing it
    /// to avoid writting certain unnecessary code only needed for cycle timers.
    bool wall_clock_cntpct = false;

    /// This allows accurately emulating protection fault handlers. If true, we check
    /// for exit after every data memory access by the emulated program.
    bool check_halt_on_memory_access = false;

    /// This option allows you to disable cycle counting. If this is set to false,
    /// AddTicks and GetTicksRemaining are never called, and no cycle counting is done.
    bool enable_cycle_counting = true;

    /// Internal use only
    bool very_verbose_debugging_output = false;

    inline bool HasOptimization(OptimizationFlag f) const {
        if (!unsafe_optimizations) {
            f &= all_safe_optimizations;
        }
        return (f & optimizations) != no_optimizations;
    }
};

}  // namespace A64
}  // namespace Dynarmic
