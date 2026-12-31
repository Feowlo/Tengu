// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include <bit>

namespace Dynarmic::Backend::X64 {

// (EglantinePS5) also on the console: PERF_BUILDID_DIR=/data/Tengu/logs (env.txt) maps the
// JIT's blocks to guest addresses for the sampling profiler (tools: symbolize-samples).

// (EglantinePS5, measurement) EDEN_JIT_CODE_DUMP=1: every A64 block's emitted code as it was
// emitted (its bytes, near and far), the guest instructions it was translated from, and which IR
// instruction each stretch of the x64 code came from, appended to <dir>/jitcode-<pid>.bin (dir:
// EDEN_JIT_CODE_DUMP_DIR, else PERF_BUILDID_DIR, else the console's logs folder) up to
// EDEN_JIT_CODE_DUMP_MIB (default 1024) MiB. With a sampling profile (EDEN_PS5_SAMPLE) the samples'
// rip then names an x64 instruction and an IR opcode (scratchpad tool jit_insn_tops.py). Off (the
// default): one cached flag check per block.
struct CodeDumpMark {
    std::uint32_t offset;  ///< from the start of the near (or far) code
    std::uint16_t kind;    ///< CodeDumpKind, or an IR opcode (| CodeDumpDeferred: its deferred code)
};
enum CodeDumpKind : std::uint16_t {
    CodeDumpDeferred = 0x8000,   ///< | opcode: deferred or cold code an IR instruction asked for
    CodeDumpPrologue = 0xFF00,   ///< before the first IR instruction
    CodeDumpCycles = 0xFF01,     ///< the block's cycle count (enable_cycle_counting)
    CodeDumpHostCall = 0xFF02,   ///< BL as a host call (host_call_return) and the frame restore
    CodeDumpTerminal = 0xFF03,   ///< the block's terminal (links, dispatch, halt checks)
    CodeDumpTail = 0xFF04,       ///< exit stubs, IBC misses, padding
};
struct CodeDumpBlock {
    std::uint64_t guest_pc = 0, guest_end_pc = 0;
    const void* near_code = nullptr;
    std::size_t near_size = 0;
    const void* far_code = nullptr;
    std::size_t far_size = 0;
    /// Where the bytes are read (the writable view of the code), when not at near_code / far_code.
    const void* near_bytes = nullptr;
    const void* far_bytes = nullptr;
    const CodeDumpMark* near_marks = nullptr;
    std::size_t near_mark_count = 0;
    const CodeDumpMark* far_marks = nullptr;
    std::size_t far_mark_count = 0;
    const std::uint32_t* guest_words = nullptr;
    std::size_t guest_word_count = 0;
};

#if (defined(__linux__) && !defined(__ANDROID__)) || defined(__PROSPERO__)
/// Whether EDEN_JIT_CODE_DUMP=1 asks for the code dump (read once).
bool CodeDumpActive() noexcept;
void CodeDumpWrite(const CodeDumpBlock& block);
namespace detail {
void PerfMapRegister(const void* start, const void* end, std::string_view friendly_name);
}  // namespace detail
template<typename T>
void PerfMapRegister(T start, const void* end, std::string_view friendly_name) noexcept {
    detail::PerfMapRegister(std::bit_cast<const void*>(start), end, friendly_name);
}
void PerfMapClear();
/// Whether PERF_BUILDID_DIR asks for a map (read once).
bool PerfMapActive();
#else
// Resolve to no-op (compiler thinks fmt has side effects)
template<typename T> inline void PerfMapRegister(T, const void*, std::string_view) noexcept {}
inline void PerfMapClear() noexcept {}
inline bool PerfMapActive() noexcept { return false; }
inline bool CodeDumpActive() noexcept { return false; }
inline void CodeDumpWrite(const CodeDumpBlock&) {}
#endif

}  // namespace Dynarmic::Backend::X64
