// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <cstddef>
#include <string>
#include <fmt/format.h>

#include "dynarmic/backend/x64/perf_map.h"
#include "common/common_types.h"
#include "dynarmic/ir/opcodes.h"
// (EglantinePS5) also on the console: PERF_BUILDID_DIR=/data/Tengu/logs (env.txt) maps the
// JIT's blocks to guest addresses for the sampling profiler (tools: symbolize-samples).
#if (defined(__linux__) && !defined(__ANDROID__)) || defined(__PROSPERO__)
#    include <cstdio>
#    include <cstdlib>
#    include <cstring>
#    include <ctime>
#    include <mutex>
#    include <sys/types.h>
#    include <unistd.h>

namespace Dynarmic::Backend::X64 {

namespace {
std::mutex mutex;
std::FILE* file = nullptr;
#if defined(__PROSPERO__)
// (EglantinePS5) The map's cap (headless/log_caps.h): one run's map was 33 MB, and a long session
// would add a line per block without end. Blocks compiled past it are not mapped.
constexpr std::size_t map_cap = std::size_t{64} << 20;
std::size_t map_bytes = 0;
#endif

void OpenFile() {
    const char* perf_dir = std::getenv("PERF_BUILDID_DIR");
    if (!perf_dir) {
        file = nullptr;
        return;
    }

    const pid_t pid = getpid();
    const std::string filename = fmt::format("{:s}/perf-{:d}.map", perf_dir, pid);

    file = std::fopen(filename.c_str(), "w");
    if (!file) {
        return;
    }

#if defined(__PROSPERO__)
    map_bytes = 0;
    // (EglantinePS5) Buffered, flushed every 256 blocks: one write per block, each under the JIT's
    // lock, held a game's boot on the console's storage for minutes (thousands of blocks).
    std::setvbuf(file, nullptr, _IOFBF, 1 << 20);
#else
    std::setvbuf(file, nullptr, _IONBF, 0);
#endif
}
}  // anonymous namespace

namespace detail {
void PerfMapRegister(const void* start, const void* end, std::string_view friendly_name) {
    if (start == end) {
        // Nothing to register
        return;
    }

    std::lock_guard guard{mutex};

    // Without PERF_BUILDID_DIR, decided once: every compiled block passes here.
    static bool disabled = false;
    if (!file) {
        if (disabled) {
            return;
        }
        OpenFile();
        if (!file) {
            disabled = true;
            return;
        }
    }

    const std::string line = fmt::format("{:016x} {:016x} {:s}\n", reinterpret_cast<u64>(start), reinterpret_cast<u64>(end) - reinterpret_cast<u64>(start), friendly_name);
#if defined(__PROSPERO__)
    if (map_bytes >= map_cap) {
        return;
    }
    map_bytes += line.size();
    if (map_bytes >= map_cap) {
        std::fprintf(stderr, "[log] perf map reached its cap of %zu MiB: later JIT blocks are not mapped\n", map_cap >> 20);
    }
#endif
    std::fwrite(line.data(), sizeof *line.data(), line.size(), file);
#if defined(__PROSPERO__)
    static unsigned written = 0;
    if (++written % 256 == 0) {
        std::fflush(file);
    }
#endif
}
}  // namespace detail

// ---- (EglantinePS5, measurement) EDEN_JIT_CODE_DUMP=1: the emitted code of every A64 block ----
// File format (little-endian), read by scratchpad/jit_insn_tops.py:
//   "EJCD" u32 version (1) u32 opcode count, then per opcode: u16 length, its IR name
//   per block: u32 'BLK1' (0x314B4C42) u32 record bytes (with this header) u64 CLOCK_MONOTONIC us (the
//     sampler's clock: a sample is matched to the last block emitted at its rip before it)
//     u64 guest pc, u64 guest end pc, u64 near address, u32 near bytes, u32 near marks,
//     u64 far address, u32 far bytes, u32 far marks, u32 guest words, u32 0,
//     near bytes, far bytes, near marks (u32 offset, u16 kind), far marks, guest words (u32)
// Bytes are as emitted: links patched later (JitGroup) still show their unlinked jump.
namespace {
std::mutex dump_mutex;
std::FILE* dump_file = nullptr;
std::size_t dump_bytes = 0, dump_cap = 0;
bool dump_full = false;

bool CodeDumpOpen() {
    const char* dir = std::getenv("EDEN_JIT_CODE_DUMP_DIR");
    if (!dir || !*dir) dir = std::getenv("PERF_BUILDID_DIR");
#if defined(__PROSPERO__)
    if (!dir || !*dir) dir = "/data/Tengu/logs";
#else
    if (!dir || !*dir) dir = "/tmp";
#endif
    const char* const cap = std::getenv("EDEN_JIT_CODE_DUMP_MIB");
    const long mib = cap && *cap ? std::atol(cap) : 1024;
    dump_cap = std::size_t(mib > 0 ? mib : 1024) << 20;
    const std::string filename = fmt::format("{:s}/jitcode-{:d}.bin", dir, getpid());
    dump_file = std::fopen(filename.c_str(), "wb");
    if (!dump_file) {
        std::fprintf(stderr, "[jit] EDEN_JIT_CODE_DUMP: cannot open %s\n", filename.c_str());
        return false;
    }
    // Large buffer: blocks are written under the dump's lock, during compilation.
    std::setvbuf(dump_file, nullptr, _IOFBF, 4 << 20);
    const u32 version = 1, count = u32(IR::OpcodeCount);
    std::fwrite("EJCD", 1, 4, dump_file);
    std::fwrite(&version, sizeof version, 1, dump_file);
    std::fwrite(&count, sizeof count, 1, dump_file);
    dump_bytes = 12;
    for (std::size_t i = 0; i < IR::OpcodeCount; ++i) {
        const std::string_view name = IR::GetNameOf(static_cast<IR::Opcode>(i));
        const u16 length = u16(name.size());
        std::fwrite(&length, sizeof length, 1, dump_file);
        std::fwrite(name.data(), 1, name.size(), dump_file);
        dump_bytes += 2 + name.size();
    }
    std::fprintf(stderr, "[jit] EDEN_JIT_CODE_DUMP: %s (cap %ld MiB)\n", filename.c_str(), long(dump_cap >> 20));
    return true;
}
}  // anonymous namespace

bool CodeDumpActive() noexcept {
    static const bool active = [] {
        const char* const value = std::getenv("EDEN_JIT_CODE_DUMP");
        return value != nullptr && value[0] == '1';
    }();
    return active;
}

void CodeDumpWrite(const CodeDumpBlock& b) {
    if (!CodeDumpActive()) return;
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const u64 time_us = u64(now.tv_sec) * 1000000u + u64(now.tv_nsec) / 1000u;
    constexpr std::size_t header = 4 + 4 + 8 + 8 + 8 + 8 + 4 + 4 + 8 + 4 + 4 + 4 + 4;
    constexpr std::size_t mark_bytes = 6;
    const std::size_t total = header + b.near_size + b.far_size + (b.near_mark_count + b.far_mark_count) * mark_bytes +
                              b.guest_word_count * 4;
    std::lock_guard guard{dump_mutex};
    static bool tried = false;
    if (!dump_file) {
        if (tried) return;
        tried = true;
        if (!CodeDumpOpen()) return;
    }
    if (dump_full) return;
    if (dump_bytes + total > dump_cap) {
        dump_full = true;
        std::fflush(dump_file);
        std::fprintf(stderr, "[jit] EDEN_JIT_CODE_DUMP reached its cap of %zu MiB: later blocks are not dumped\n", dump_cap >> 20);
        return;
    }
    dump_bytes += total;
    const auto put = [](const void* data, std::size_t size) { if (size) std::fwrite(data, 1, size, dump_file); };
    const auto put32 = [&](u32 v) { put(&v, 4); };
    const auto put64 = [&](u64 v) { put(&v, 8); };
    put32(0x314B4C42u);
    put32(u32(total));
    put64(time_us);
    put64(b.guest_pc);
    put64(b.guest_end_pc);
    put64(reinterpret_cast<u64>(b.near_code));
    put32(u32(b.near_size));
    put32(u32(b.near_mark_count));
    put64(reinterpret_cast<u64>(b.far_code));
    put32(u32(b.far_size));
    put32(u32(b.far_mark_count));
    put32(u32(b.guest_word_count));
    put32(0);
    put(b.near_bytes ? b.near_bytes : b.near_code, b.near_size);
    put(b.far_bytes ? b.far_bytes : b.far_code, b.far_size);
    for (std::size_t i = 0; i < b.near_mark_count; ++i) {
        put(&b.near_marks[i].offset, 4);
        put(&b.near_marks[i].kind, 2);
    }
    for (std::size_t i = 0; i < b.far_mark_count; ++i) {
        put(&b.far_marks[i].offset, 4);
        put(&b.far_marks[i].kind, 2);
    }
    put(b.guest_words, b.guest_word_count * 4);
    // Flushed every 64 blocks: a run that ends in a crash keeps nearly all of it.
    static unsigned written = 0;
    if (++written % 64 == 0) std::fflush(dump_file);
}

bool PerfMapActive() {
    static const bool active = std::getenv("PERF_BUILDID_DIR") != nullptr;
    return active;
}

void PerfMapClear() {
    std::lock_guard guard{mutex};

    if (!file) {
        return;
    }

    std::fclose(file);
    file = nullptr;
    OpenFile();
}

}  // namespace Dynarmic::Backend::X64

#endif
