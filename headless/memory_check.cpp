// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <span>
#include <optional>
#include <map>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <source_location>
#include <type_traits>
#include <atomic>
#include <thread>
#include <vector>
#include <sys/mman.h>
#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "common/host_memory.h"
#include "common/sparse_large_vector.h"
#include "common/page_table.h"
#include "../src/fastmem.h"
#include <csignal>
#include <sys/wait.h>
namespace Common {
void SparseUsage(std::size_t* reserved, std::size_t* committed) noexcept;
}
#define EDEN_JIT_LIST_FORMAT_ONLY
#include "jit_list.h"
#include <unistd.h>

// The JIT's native-sample hook (headless/mkw_native_sample.inc) lives in the app; the check
// links the same dynarmic without it.
extern "C" __attribute__((weak)) void mkw_native_block(unsigned long long, const void*, unsigned long long) {}

static void require(bool value, std::source_location at = std::source_location::current()) {
    if (!value) { std::fprintf(stderr, "Memory check failed at line %u\n", at.line()); std::abort(); }
}
using namespace Dynarmic;
constexpr uint64_t pointer_mask = 0x00fffffffffff000ULL;

template<bool a32>
struct Memory : std::conditional_t<a32, A32::UserCallbacks, A64::UserCallbacks> {
    using Address = std::conditional_t<a32, uint32_t, uint64_t>;
    using Exception = std::conditional_t<a32, A32::Exception, A64::Exception>;
    using Jit = std::conditional_t<a32, A32::Jit, A64::Jit>;
    Jit* jit{};
    uint32_t instruction{};
    uint32_t second_instruction{};
    Address address{};
    unsigned reads{}, writes{};
    A64::Vector value{0xfedcba9876543210ULL, 0x123456789abcdef0ULL};
    std::optional<uint32_t> MemoryReadCode(Address pc) {
        require(pc == 0x1000 || pc == 0x1004 || (second_instruction && pc == 0x1008));
        return pc == 0x1000 ? instruction : pc == 0x1004 && second_instruction ? second_instruction :
            a32 ? 0xef000000u : 0xd4000001u;
    }
    size_t Offset(Address at) const {
        const bool split = a32 && (instruction & ~0x00100000u) == 0xed800b00u;
        require(at == address || (split && at == address + 4));
        return at - address;
    }
    template<class T> T Read(Address at) {
        const auto offset = Offset(at); ++reads;
        T result; std::memcpy(&result, reinterpret_cast<const uint8_t*>(value.data()) + offset, sizeof result); return result;
    }
    template<class T> void Write(Address at, T result) {
        const auto offset = Offset(at);
        require(std::memcmp(&result, reinterpret_cast<const uint8_t*>(value.data()) + offset, sizeof result) == 0);
        ++writes;
    }
    // The JIT's callback takes the size; the checks below keep one function per size.
    uint64_t MemoryRead(Address at, std::size_t size) override {
        switch (size) {
        case 1: return MemoryRead8(at);
        case 2: return MemoryRead16(at);
        case 4: return MemoryRead32(at);
        case 8: return MemoryRead64(at);
        default: std::abort();
        }
    }
    void MemoryWrite(Address at, uint64_t v, std::size_t size) override {
        switch (size) {
        case 1: return MemoryWrite8(at, static_cast<uint8_t>(v));
        case 2: return MemoryWrite16(at, static_cast<uint16_t>(v));
        case 4: return MemoryWrite32(at, static_cast<uint32_t>(v));
        case 8: return MemoryWrite64(at, v);
        default: std::abort();
        }
    }
    virtual uint8_t MemoryRead8(Address at) { return Read<uint8_t>(at); }
    virtual uint16_t MemoryRead16(Address at) { return Read<uint16_t>(at); }
    virtual uint32_t MemoryRead32(Address at) { return Read<uint32_t>(at); }
    virtual uint64_t MemoryRead64(Address at) { return Read<uint64_t>(at); }
    A64::Vector MemoryRead128(Address at) { return Read<A64::Vector>(at); }
    virtual void MemoryWrite8(Address at, uint8_t v) { Write(at, v); }
    virtual void MemoryWrite16(Address at, uint16_t v) { Write(at, v); }
    virtual void MemoryWrite32(Address at, uint32_t v) { Write(at, v); }
    virtual void MemoryWrite64(Address at, uint64_t v) { Write(at, v); }
    void MemoryWrite128(Address at, A64::Vector v) { Write(at, v); }
    template<class T> bool ExclusiveWrite(Address at, T v, T expected) {
        require(std::memcmp(&expected, value.data(), sizeof expected) == 0);
        Write(at, v); return true;
    }
    bool MemoryWriteExclusive8(Address a, uint8_t v, uint8_t e) { return ExclusiveWrite(a, v, e); }
    bool MemoryWriteExclusive16(Address a, uint16_t v, uint16_t e) { return ExclusiveWrite(a, v, e); }
    bool MemoryWriteExclusive32(Address a, uint32_t v, uint32_t e) { return ExclusiveWrite(a, v, e); }
    bool MemoryWriteExclusive64(Address a, uint64_t v, uint64_t e) { return ExclusiveWrite(a, v, e); }
    bool MemoryWriteExclusive128(Address a, A64::Vector v, A64::Vector e) { return ExclusiveWrite(a, v, e); }
    void CallSVC(uint32_t n) { require(n == 0); jit->HaltExecution(); }
    void ExceptionRaised(Address, Exception) { std::abort(); }
    void AddTicks(uint64_t) { std::abort(); }
    uint64_t GetTicksRemaining() { std::abort(); }
    uint64_t GetCNTPCT() { std::abort(); }
};

template<bool a32>
unsigned Check(uint8_t* backing) {
    unsigned cases = 0;
    for (unsigned stride : {3u, 4u})
    for (unsigned format : {0u, 1u, 2u})
    for (bool absolute : {false, true}) {
        Memory<a32> memory;
        std::vector<void*> pages((a32 ? 1u << 20 : 1u << 12) << (stride - 3));
        std::conditional_t<a32, A32::UserConfig, A64::UserConfig> config{};
        config.callbacks = &memory;
        config.enable_cycle_counting = false;
        config.code_cache_size = 16 * 1024 * 1024;
        if constexpr (a32) {
            config.page_table = reinterpret_cast<decltype(config.page_table)>(pages.data());
        } else {
            config.page_table = pages.data();
            config.page_table_address_space_bits = 24;
            config.silently_mirror_page_table = false;
        }
        config.page_table_log2_stride = stride;
        config.absolute_offset_page_table = absolute;
        config.page_table_pointer_mask = format == 0 ? pointer_mask : format == 1 ? 0 : ~uint64_t(4095);
        if (format == 0) config.page_table_sign_extension = 8;
        config.page_table_marked_bit = 0;
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;
        typename Memory<a32>::Jit jit{config}; memory.jit = &jit;
        for (uint64_t base : {0x100000u, 0x400000u})
        for (unsigned size : {1u, 2u, 4u, 8u, 16u})
        for (bool scalar_simd : {false, true}) {
            if (scalar_simd && size != 4 && size != 8) continue;
            if constexpr (a32) { if (size > 4 && !scalar_simd) continue; }
            const unsigned index = std::countr_zero(size);
            constexpr uint32_t loads64[]{0x39400001, 0x79400001, 0xb9400001, 0xf9400001, 0x3dc00001};
            constexpr uint32_t loads32[]{0xe5d01000, 0xe1d010b0, 0xe5901000};
            for (bool write : {false, true}) {
                memory.instruction = scalar_simd
                    ? (a32 ? (size == 4 ? 0xed900a00u : 0xed900b00u)
                           : (size == 4 ? 0xbd400001u : 0xfd400001u))
                    : (a32 ? loads32[index] : loads64[index]);
                if (write) memory.instruction -= a32 ? 0x00100000 : 0x00400000;
                for (unsigned path = 0; path < (a32 ? 5u : 6u); ++path) {
                    // Ordinary, unaligned, crossing, marked, unmapped, out of range.
                    const unsigned offset = path == 1 ? 1 : path == 2 ? 4096 - size / 2 : 0;
                    memory.address = path == 5 ? 0x1000000 : base + offset;
                    const auto raw = reinterpret_cast<uintptr_t>(backing) - (absolute ? base : 0);
                    uint64_t entry = format == 0 ? (raw & pointer_mask) | 0xab00000000000ffeULL : raw;
                    if (path == 3) entry |= 1;
                    if (path == 4) entry = format == 0 ? 0xab00000000000ffeULL : 0;
                    pages[(base >> 12) << (stride - 3)] = reinterpret_cast<uint8_t*>(entry);
                    const bool callback = path >= 3 || (path == 2 && size > 1);
                    // A byte at offset4096 belongs to the next, unmapped page.
                    const bool expected_callback = callback || (path == 2 && size == 1);
                    memory.reads = memory.writes = 0;
                    std::memcpy(backing + offset, memory.value.data(), size);
                    if (write && !expected_callback) std::memset(backing + offset, 0, size);
                    jit.Reset(); jit.ClearHalt(~HaltReason{});
                    if (path == 0) jit.ClearCache(); // Reset also clears the invalidation halt bit.
                    if constexpr (a32) {
                        jit.Regs()[0] = memory.address; jit.Regs()[1] = write ? memory.value[0] : 0;
                        jit.Regs()[15] = 0x1000;
                        std::memset(jit.ExtRegs().data(), 0xcc, sizeof(jit.ExtRegs()));
                        if (write) std::memcpy(jit.ExtRegs().data(), memory.value.data(), size);
                    } else {
                        jit.SetPC(0x1000); jit.SetRegister(0, memory.address);
                        jit.SetRegister(1, write ? memory.value[0] : 0);
                        jit.SetVector(1, write ? memory.value : A64::Vector{~0ULL, ~0ULL});
                    }
                    require(jit.Run() == HaltReason::UserDefined1);
                    // A32 VLDR/VSTR D expands to two 32-bit accesses; at a page
                    // boundary only the second half takes the callback.
                    const unsigned callbacks = !expected_callback ? 0 :
                        a32 && scalar_simd && size == 8 && path >= 3 ? 2 : 1;
                    require(memory.reads == (write ? 0 : callbacks));
                    require(memory.writes == (write ? callbacks : 0));
                    if (write) {
                        if (!expected_callback) require(std::memcmp(backing + offset, memory.value.data(), size) == 0);
                    } else {
                        A64::Vector result{};
                        if constexpr (a32) {
                            if (scalar_simd) {
                                std::memcpy(result.data(), jit.ExtRegs().data(), size);
                                require(jit.ExtRegs()[size / 4] == 0xccccccccu);
                            } else result[0] = jit.Regs()[1];
                        } else {
                            result = size == 16 || scalar_simd ? jit.GetVector(1) : A64::Vector{jit.GetRegister(1), 0};
                            if (scalar_simd) {
                                require(result[1] == 0);
                                if (size == 4) require(result[0] >> 32 == 0);
                            }
                        }
                        require(std::memcmp(result.data(), memory.value.data(), size) == 0);
                    }
                    ++cases;
                }
            }
        }
    }
    return cases;
}


struct ProgramMemory : Memory<false> {
    std::vector<uint32_t> program;
    std::optional<uint32_t> MemoryReadCode(uint64_t pc) override {
        require(pc >= 0x1000 && (pc - 0x1000) % 4 == 0);
        return program.at((pc - 0x1000) / 4);
    }
};

static A64::UserConfig TableConfig(Memory<false>& memory, void** pages, unsigned bits = 24) {
    A64::UserConfig config{};
    config.callbacks = &memory;
    config.enable_cycle_counting = false;
    config.code_cache_size = 16 * 1024 * 1024;
    config.page_table = pages;
    config.page_table_address_space_bits = bits;
    config.silently_mirror_page_table = false;
    config.absolute_offset_page_table = true;
    config.page_table_pointer_mask = pointer_mask;
    config.page_table_sign_extension = 8;
    config.page_table_marked_bit = 0;
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    return config;
}

static unsigned CheckTableExclusives(uint8_t* backing) {
    unsigned cases = 0;
    std::vector<void*> pages(1 << 12);
    for (uint64_t base : {0x100000u, 0x400000u})
    for (unsigned size : {1u, 2u, 4u, 8u, 16u}) {
        ProgramMemory memory;
        ExclusiveMonitor monitor{2};
        auto config = TableConfig(memory, pages.data());
        config.global_monitor = &monitor;
        config.fastmem_exclusive_access = true;
        const unsigned index = std::countr_zero(size);
        const uint32_t load = size == 16 ? 0xc87f0c01u : 0x085f7c01u | (index << 30);
        const uint32_t store = size == 16 ? 0xc8220c01u : 0x08027c01u | (index << 30);
        const uintptr_t entry = ((uintptr_t(backing) - base) & pointer_mask) | 0xab00000000000ffeULL;
        A64::Jit jit{config}; memory.jit = &jit;
        auto start = [&](bool clear = false) {
            memory.reads = memory.writes = 0;
            jit.Reset(); jit.ClearHalt(~HaltReason{});
            if (clear) jit.ClearCache();
            jit.SetPC(0x1000); jit.SetRegister(0, memory.address);
            jit.SetRegister(4, memory.address + 16);
        };
        memory.program = {load, store, 0xd4000001u};
        for (unsigned path = 0; path < 5; ++path) {
            if (path == 4 && size == 1) continue;
            memory.address = path == 3 ? 1 << 24 : base + (path == 4);
            pages[base >> 12] = reinterpret_cast<void*>(path == 2 ? 0 : entry | (path == 1));
            std::memcpy(backing, memory.value.data(), size);
            start(); require(jit.Run() == HaltReason::UserDefined1);
            require(jit.GetRegister(2) == 0);
            require(memory.reads == unsigned(path != 0) && memory.writes == unsigned(path != 0));
            const A64::Vector value = size == 16 ? A64::Vector{jit.GetRegister(1), jit.GetRegister(3)} :
                A64::Vector{jit.GetRegister(1), 0};
            require(std::memcmp(value.data(), memory.value.data(), size) == 0);
            require(std::memcmp(backing, memory.value.data(), size) == 0);
            ++cases;
        }
        pages[base >> 12] = reinterpret_cast<void*>(entry);
        memory.address = base;
        for (bool mismatch : {false, true}) {
            memory.program = mismatch ? std::vector<uint32_t>{load, store | (4u << 5), 0xd4000001u} :
                                        std::vector<uint32_t>{store, 0xd4000001u};
            start(true); require(jit.Run() == HaltReason::UserDefined1);
            require(jit.GetRegister(2) == 1 && memory.reads == 0 && memory.writes == 0);
            ++cases;
        }
        memory.program = {load, 0xd4000001u, store, 0xd4000001u};
        for (bool other_core : {false, true}) {
            std::memcpy(backing, memory.value.data(), size);
            start(true); require(jit.Run() == HaltReason::UserDefined1);
            if (other_core) {
                monitor.ReadAndMark<uint8_t>(1, base, [&] { return backing[0]; });
                require(monitor.DoExclusiveOperation<uint8_t>(1, base, [&](uint8_t v) { return v == backing[0]; }));
            } else {
                backing[0] ^= 1; // Reservation survives, but compare/exchange must fail.
            }
            jit.ClearHalt(~HaltReason{}); jit.SetPC(0x1008);
            require(jit.Run() == HaltReason::UserDefined1);
            require(jit.GetRegister(2) == 1 && memory.reads == 0 && memory.writes == 0);
            require(backing[0] == (reinterpret_cast<uint8_t*>(memory.value.data())[0] ^ !other_core));
            ++cases;
        }
    }
    return cases;
}

static void CheckAtomicLoop(uint8_t* backing, bool timing) {
    struct AtomicMemory : ProgramMemory {
        uint64_t* counter{};
        uint64_t MemoryRead64(uint64_t at) override {
            require(at == 0x100000); ++reads;
            return std::atomic_ref(*counter).load();
        }
        bool MemoryWriteExclusive64(uint64_t at, uint64_t value, uint64_t expected) override {
            require(at == 0x100000); ++writes;
            return std::atomic_ref(*counter).compare_exchange_strong(expected, value);
        }
    };
    std::vector<void*> pages(1 << 12);
    pages[0x100000 >> 12] = reinterpret_cast<void*>(((uintptr_t(backing) - 0x100000) & pointer_mask) | 0xab00000000000ffeULL);
    auto* counter = reinterpret_cast<uint64_t*>(backing);
    for (bool auto_accuracy : {false, true})
    for (bool inline_access : {false, true})
    for (unsigned workers : {1u, 2u}) {
        ExclusiveMonitor monitor{workers};
        std::vector<AtomicMemory> memories(workers);
        std::vector<std::unique_ptr<A64::Jit>> jits;
        for (unsigned core = 0; core < workers; ++core) {
            auto& memory = memories[core]; memory.counter = counter;
            memory.program = {0xc85f7c01u, 0x91000421u, 0xc8027c01u,
                0x35000002u | ((-3u & 0x7ffff) << 5), 0xf1000463u,
                0x54000001u | ((-5u & 0x7ffff) << 5), 0xd4000001u};
            auto config = TableConfig(memory, pages.data());
            config.global_monitor = &monitor; config.processor_id = core;
            config.fastmem_exclusive_access = inline_access;
            if (auto_accuracy) {
                // Match upstream Auto, also used by the Windows comparison.
                config.unsafe_optimizations = true;
                config.optimizations |= OptimizationFlag::Unsafe_UnfuseFMA |
                                        OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
                config.fastmem_address_space_bits = 64;
            }
            jits.push_back(std::make_unique<A64::Jit>(config)); memory.jit = jits.back().get();
        }
        for (unsigned trial = 0; trial < (timing ? 4u : 1u); ++trial) {
            *counter = 0;
            const uint64_t iterations = trial ? 100000 : 1000;
            for (auto& jit : jits) {
                jit->Reset(); jit->ClearHalt(~HaltReason{});
                jit->SetPC(0x1000); jit->SetRegister(0, 0x100000); jit->SetRegister(3, iterations);
            }
            std::atomic<unsigned> ready{};
            const auto start = std::chrono::steady_clock::now();
            std::vector<std::thread> threads;
            for (unsigned core = 0; core < workers; ++core) threads.emplace_back([&, core] {
                ready.fetch_add(1);
                while (ready.load() != workers) std::this_thread::yield();
                require(jits[core]->Run() == HaltReason::UserDefined1);
            });
            for (auto& thread : threads) thread.join();
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            require(*counter == iterations * workers);
            if (inline_access) for (auto& memory : memories) require(memory.reads == 0 && memory.writes == 0);
            if (trial) std::printf("ATOMIC_PRESSURE auto=%u inline=%u workers=%u trial=%u seconds=%.9f\n", unsigned(auto_accuracy), unsigned(inline_access), workers, trial, seconds);
        }
    }
}

// A32 LDREX/STREX increment loops (32-bit guests): the callback
// path under the global monitor versus the page-table inline path, 1-4 cores.
static void CheckAtomicLoopA32(uint8_t* backing, bool timing) {
    struct AtomicMemory32 : Memory<true> {
        std::vector<uint32_t> program;
        uint32_t* counter{};
        std::optional<uint32_t> MemoryReadCode(uint32_t pc) override {
            require(pc >= 0x1000 && (pc - 0x1000) % 4 == 0);
            return program.at((pc - 0x1000) / 4);
        }
        uint32_t MemoryRead32(uint32_t at) override {
            require(at == 0x100000); ++reads;
            return std::atomic_ref(*counter).load();
        }
        bool MemoryWriteExclusive32(uint32_t at, uint32_t value, uint32_t expected) override {
            require(at == 0x100000); ++writes;
            return std::atomic_ref(*counter).compare_exchange_strong(expected, value);
        }
    };
    std::vector<void*> pages(1u << 20);
    pages[0x100000 >> 12] = reinterpret_cast<void*>(((uintptr_t(backing) - 0x100000) & pointer_mask) | 0xab00000000000ffeULL);
    auto* counter = reinterpret_cast<uint32_t*>(backing);
    for (bool auto_accuracy : {false, true})
    for (bool inline_access : {false, true})
    for (unsigned workers : {1u, 2u, 4u}) {
        ExclusiveMonitor monitor{workers};
        std::vector<AtomicMemory32> memories(workers);
        std::vector<std::unique_ptr<A32::Jit>> jits;
        for (unsigned core = 0; core < workers; ++core) {
            auto& memory = memories[core]; memory.counter = counter;
            // loop: ldrex r1,[r0]; add r1,r1,#1; strex r2,r1,[r0]; cmp r2,#0; bne loop;
            //       subs r3,r3,#1; bne loop; svc #0
            memory.program = {0xe1901f9fu, 0xe2811001u, 0xe1802f91u, 0xe3520000u, 0x1afffffau,
                              0xe2533001u, 0x1afffff8u, 0xef000000u};
            A32::UserConfig config{};
            config.callbacks = &memory;
            config.enable_cycle_counting = false;
            config.code_cache_size = 16 * 1024 * 1024;
            config.page_table = reinterpret_cast<decltype(config.page_table)>(pages.data());
            config.absolute_offset_page_table = true;
            config.page_table_pointer_mask = pointer_mask;
            config.page_table_sign_extension = 8;
            config.page_table_marked_bit = 0;
            config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
            config.only_detect_misalignment_via_page_table_on_page_boundary = true;
            config.global_monitor = &monitor; config.processor_id = core;
            config.fastmem_exclusive_access = inline_access;
            if (auto_accuracy) {
                // The port's Auto accuracy (arm_dynarmic_32.cpp).
                config.unsafe_optimizations = true;
                config.optimizations |= OptimizationFlag::Unsafe_UnfuseFMA |
                                        OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
            }
            jits.push_back(std::make_unique<A32::Jit>(config)); memory.jit = jits.back().get();
        }
        for (unsigned trial = 0; trial < (timing ? 4u : 1u); ++trial) {
            *counter = 0;
            const uint32_t iterations = trial ? 100000 : 1000;
            for (auto& jit : jits) {
                jit->Reset(); jit->ClearHalt(~HaltReason{});
                jit->Regs()[0] = 0x100000; jit->Regs()[3] = iterations; jit->Regs()[15] = 0x1000;
            }
            std::atomic<unsigned> ready{};
            const auto start = std::chrono::steady_clock::now();
            std::vector<std::thread> threads;
            for (unsigned core = 0; core < workers; ++core) threads.emplace_back([&, core] {
                ready.fetch_add(1);
                while (ready.load() != workers) std::this_thread::yield();
                require(jits[core]->Run() == HaltReason::UserDefined1);
            });
            for (auto& thread : threads) thread.join();
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            require(*counter == iterations * workers);
            if (inline_access) for (auto& memory : memories) require(memory.reads == 0 && memory.writes == 0);
            if (trial) std::printf("ATOMIC32_PRESSURE auto=%u inline=%u workers=%u trial=%u seconds=%.9f\n", unsigned(auto_accuracy), unsigned(inline_access), workers, trial, seconds);
        }
    }
}

static void CheckPressure(uint8_t* backing, bool timing) {
    ProgramMemory memory;
    constexpr size_t table_bytes = (size_t{1} << 27) * sizeof(void*);
    auto** pages = static_cast<void**>(mmap(nullptr, table_bytes, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    require(pages != MAP_FAILED);
    pages[0x100000 >> 12] = reinterpret_cast<void*>(((uintptr_t(backing) - 0x100000) & pointer_mask) |
                                                  0xab00000000000ffeULL);
    auto config = TableConfig(memory, pages, 39);
    for (unsigned live : {4u, 8u, 12u, 20u}) {
        memory.program.clear();
        for (unsigned r = 1; r <= live; ++r) {
            const uint64_t value = r;
            std::memcpy(backing + (r - 1) * 8, &value, 8);
            memory.program.push_back(0xf9400000u | ((r - 1) << 10) | r); // LDR Xr,[X0,#offset]
        }
        for (unsigned r = 1; r <= live; ++r)
            memory.program.push_back(0x8b000000u | (r << 16) | (21u << 5) | 21); // ADD X21,X21,Xr
        memory.program.push_back(0xf1000400u | (22u << 5) | 22); // SUBS X22,X22,#1
        memory.program.push_back(0x54000001u | ((-uint32_t(memory.program.size()) & 0x7ffff) << 5)); // B.NE loop
        memory.program.push_back(0xd4000001u); // SVC 0
        A64::Jit jit{config}; memory.jit = &jit;
        for (unsigned trial = 0; trial < (timing ? 6u : 1u); ++trial) {
            const uint64_t iterations = trial ? 10000000 : 7; // Compile before timing.
            jit.Reset(); jit.ClearHalt(~HaltReason{});
            jit.SetPC(0x1000); jit.SetRegister(0, 0x100000); jit.SetRegister(22, iterations);
            const auto start = std::chrono::steady_clock::now();
            require(jit.Run() == HaltReason::UserDefined1);
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            require(jit.GetRegister(21) == iterations * live * (live + 1) / 2);
            for (unsigned r = 1; r <= live; ++r) require(jit.GetRegister(r) == r);
            require(memory.reads == 0 && memory.writes == 0);
            if (trial) std::printf("MEMORY_PRESSURE live=%u trial=%u seconds=%.9f\n", live, trial, seconds);
        }
        if (std::getenv("EDEN_DUMP_PRESSURE")) {
            jit.SetPC(0x1000);
            std::printf("MEMORY_PRESSURE_ASM live=%u\n%s\n", live, jit.Disassemble().c_str());
        }
    }
    require(munmap(pages, table_bytes) == 0);
}

static void CheckSimdPressure(uint8_t* backing) {
    ProgramMemory memory;
    memory.address = 0x110000;
    memory.value = {std::bit_cast<uint32_t>(1.0f), 0};
    std::vector<void*> pages(1u << 12);
    pages[0x100000 >> 12] = reinterpret_cast<void*>((uintptr_t(backing) - 0x100000) & pointer_mask);
    auto config = TableConfig(memory, pages.data(), 24);
    for (unsigned live : {4u, 8u, 12u, 20u}) {
        memory.program.clear();
        for (unsigned r = 1; r <= live; ++r) {
            const float value = float(r);
            std::memcpy(backing + (r - 1) * 4, &value, 4);
            // S4 takes the callback; the rest use checked direct loads.
            memory.program.push_back(r == 4 ? 0xbd400024u : 0xbd400000u | ((r - 1) << 10) | r);
        }
        memory.program.push_back(0xbd000024u); // STR S4,[X1]: callback with all values live.
        for (unsigned r = 1; r <= live; ++r)
            memory.program.push_back(0x1e202800u | (r << 16) | (21u << 5) | 21); // FADD S21,S21,Sr
        memory.program.push_back(0xf1000400u | (22u << 5) | 22);
        memory.program.push_back(0x54000001u | ((-uint32_t(memory.program.size()) & 0x7ffff) << 5));
        memory.program.push_back(0xd4000001u);
        A64::Jit jit{config}; memory.jit = &jit;
        // Reuse IR/code storage as well as exercising XMM spills and mixed callbacks.
        for (unsigned repeat = 0; repeat < 3; ++repeat) {
            jit.Reset(); jit.ClearHalt(~HaltReason{}); jit.ClearCache();
            jit.SetPC(0x1000); jit.SetRegister(0, 0x100000);
            jit.SetRegister(1, memory.address); jit.SetRegister(22, 7);
            memory.reads = memory.writes = 0;
            require(jit.Run() == HaltReason::UserDefined1);
            require(memory.reads == 7 && memory.writes == 7);
            require(jit.GetVector(21) == A64::Vector{std::bit_cast<uint32_t>(float(7 * (live * (live + 1) / 2 - 3))), 0});
            for (unsigned r = 1; r <= live; ++r)
                require(jit.GetVector(r) == A64::Vector{std::bit_cast<uint32_t>(float(r == 4 ? 1 : r)), 0});
        }
    }
    std::puts("Scalar SIMD pressure PASS: 4/8/12/20 live values, read/write callbacks, spills and reuse");
}

static void CheckColdCompilation(bool chains = false) {
    const unsigned blocks = chains ? 262144 : 8192;
    constexpr unsigned instructions = 17;
    const unsigned chain_length = chains ? 128 : 1;
    ProgramMemory memory;
    for (unsigned block = 0; block < blocks; ++block) {
        for (unsigned immediate = 1; immediate <= 16; ++immediate)
            memory.program.push_back(0x91000000u | (immediate << 10)); // ADD X0,X0,#imm
        memory.program.push_back((block + 1) % chain_length ? 0x14000001u : 0xd4000001u); // B next / SVC 0
    }
    for (unsigned trial = 0; trial < 3; ++trial) {
        A64::UserConfig config{};
        config.callbacks = &memory;
        config.enable_cycle_counting = false;
        config.code_cache_size = (chains ? 16 : 64) * 1024 * 1024;
        A64::Jit jit{config}; memory.jit = &jit;
        const auto start = std::chrono::steady_clock::now();
        for (unsigned block = 0; block < blocks; block += chain_length) {
            jit.ClearHalt(~HaltReason{});
            jit.SetPC(0x1000 + block * instructions * 4);
            jit.SetRegister(0, block);
            require(jit.Run() == HaltReason::UserDefined1);
            require(jit.GetRegister(0) == block + 136 * chain_length);
        }
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::printf("COLD_COMPILE trial=%u blocks=%u chain=%u seconds=%.9f\n", trial, blocks, chain_length, seconds);
        if (chains) {
            // An already linked target must observe precise invalidation and relinking.
            const unsigned patched = 16 * instructions;
            memory.program[patched] = 0x91004000u; // ADD X0,X0,#16 instead of #1
            jit.ClearHalt(~HaltReason{});
            jit.InvalidateCacheRange(0x1000 + patched * 4, 4);
            jit.SetPC(0x1000); jit.SetRegister(0, 0);
            require(jit.Run() == HaltReason::UserDefined1);
            require(jit.GetRegister(0) == 136 * chain_length + 15);
            jit.ClearHalt(~HaltReason{}); jit.ClearCache();
            jit.SetPC(0x1000); jit.SetRegister(0, 0);
            jit.Step();
            require(jit.GetPC() == 0x1004 && jit.GetRegister(0) == 1);
            memory.program[patched] = 0x91000400u;
        }
    }
    if (chains) {
        struct FaultMemory : ProgramMemory {
            unsigned faults = 0;
            std::optional<uint32_t> MemoryReadCode(uint64_t pc) override {
                return pc >= 0x1000 && pc < 0x1000 + program.size() * 4 ? ProgramMemory::MemoryReadCode(pc) : std::nullopt;
            }
            void ExceptionRaised(uint64_t pc, A64::Exception exception) override {
                require(pc == 0x2000 && exception == A64::Exception::NoExecuteFault);
                require(jit->GetRegister(0) == 1); // Root executed before the target fault.
                ++faults; jit->HaltExecution();
            }
        } fault;
        fault.program = {0x91000400u, 0x140003ffu}; // ADD #1; B 0x2000
        A64::UserConfig config{}; config.callbacks = &fault;
        config.enable_cycle_counting = false; config.code_cache_size = 16 * 1024 * 1024;
        A64::Jit jit{config}; fault.jit = &jit; jit.SetPC(0x1000);
        require(jit.Run() == HaltReason::UserDefined1 && fault.faults == 1);
        fault.program = {0xb4000041u, 0x140003ffu, 0xd4000001u}; // CBZ X1,+8; B unmapped; SVC
        jit.ClearHalt(~HaltReason{}); jit.ClearCache();
        jit.SetPC(0x1000); jit.SetRegister(0, 0); jit.SetRegister(1, 0);
        require(jit.Run() == HaltReason::UserDefined1 && fault.faults == 1);
        require(jit.GetRegister(0) == 0); // Unselected faulting target cannot execute.
        jit.ClearHalt(~HaltReason{}); jit.SetPC(0x1000);
        jit.SetRegister(0, 1); jit.SetRegister(1, 1);
        require(jit.Run() == HaltReason::UserDefined1 && fault.faults == 2);
    }
}

// A32 checked fastmem through the port's HostMemory window: aliased, 4 KiB out-of-phase,
// read-only, partially unmapped and GPU-tracked pages, and accesses crossing into a
// blocked page. Blocked pages take the page-table path, so no case may fault.
struct FastmemRegion { uint32_t address, offset, bytes; };
struct WindowMemory32 : Memory<true> {
    std::vector<uint32_t> program;
    std::vector<FastmemRegion> regions;
    uint8_t* backing{};
    unsigned callbacks{};
    uint8_t* Host(uint32_t at) {
        for (const auto& region : regions)
            if (at >= region.address && at - region.address < region.bytes)
                return backing + region.offset + (at - region.address);
        std::abort();
    }
    std::optional<uint32_t> MemoryReadCode(uint32_t pc) override {
        require(pc >= 0x1000 && (pc - 0x1000) / 4 < program.size());
        return program[(pc - 0x1000) / 4];
    }
    uint32_t MemoryRead32(uint32_t at) override {
        ++callbacks; uint32_t value;
        for (unsigned i = 0; i < 4; ++i) reinterpret_cast<uint8_t*>(&value)[i] = *Host(at + i);
        return value;
    }
    void MemoryWrite32(uint32_t at, uint32_t value) override {
        ++callbacks;
        for (unsigned i = 0; i < 4; ++i) *Host(at + i) = reinterpret_cast<uint8_t*>(&value)[i];
    }
    bool MemoryWriteExclusive32(uint32_t at, uint32_t value, uint32_t expected) override {
        ++callbacks;
        return std::atomic_ref(*reinterpret_cast<uint32_t*>(Host(at))).compare_exchange_strong(expected, value);
    }
    uint64_t MemoryRead64(uint32_t at) override {
        ++callbacks; uint64_t value;
        for (unsigned i = 0; i < 8; ++i) reinterpret_cast<uint8_t*>(&value)[i] = *Host(at + i);
        return value;
    }
    void MemoryWrite64(uint32_t at, uint64_t value) override {
        ++callbacks;
        for (unsigned i = 0; i < 8; ++i) *Host(at + i) = reinterpret_cast<uint8_t*>(&value)[i];
    }
};

struct FastmemFixture {
    Common::HostMemory host{64u << 20, uint64_t{1} << 39};
    uint8_t* backing = host.BackingBasePointer();
    std::vector<void*> pages = std::vector<void*>(1u << 20, reinterpret_cast<void*>(0xab00000000000ffeULL));
    std::vector<FastmemRegion> regions;
    void Map(FastmemRegion region) {
        host.Map(region.address, region.offset, region.bytes, Common::MemoryPermission::ReadWrite, false);
        for (uint32_t at = 0; at < region.bytes; at += 4096) Entry(region.address + at, region.offset + at, false);
        regions.push_back(region);
    }
    void Entry(uint32_t address, uint32_t offset, bool marked) {
        pages[address >> 12] = reinterpret_cast<void*>(
            ((uintptr_t(backing + offset) - address) & pointer_mask) | 0xab00000000000ffeULL | (marked ? 1 : 0));
    }
    A32::UserConfig Config(WindowMemory32& memory, ExclusiveMonitor& monitor, bool fastmem) {
        A32::UserConfig config{};
        config.callbacks = &memory;
        config.enable_cycle_counting = false;
        config.code_cache_size = 16 * 1024 * 1024;
        config.page_table = reinterpret_cast<decltype(config.page_table)>(pages.data());
        config.absolute_offset_page_table = true;
        config.page_table_pointer_mask = pointer_mask;
        config.page_table_sign_extension = 8;
        config.page_table_marked_bit = 0;
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;
        if (fastmem) config.fastmem_pointer = reinterpret_cast<uintptr_t>(host.VirtualBasePointer());
        config.fastmem_exclusive_access = true;
        config.global_monitor = &monitor;
        return config;
    }
};

static void CheckFastmemA32() {
    using Common::MemoryPermission;
    Eden::Fastmem::Request(true);
    FastmemFixture fixture;
    Eden::Fastmem::Request(false);
    require(fixture.host.VirtualBasePointer() != nullptr);
    auto& host = fixture.host;
    fixture.Map({0x100000, 0x10000, 0x10000}); // four aliased chunks
    fixture.Map({0x200000, 0x21000, 0x8000});  // backing 4 KiB out of phase: never aliased
    fixture.Map({0x300000, 0x40000, 0x4000});  // aliased, then read-only
    host.Protect(0x300000, 0x4000, MemoryPermission::Read);
    fixture.Map({0x400000, 0x50000, 0x4000});  // aliased, then one page unmapped
    host.Unmap(0x403000, 0x1000, false);
    fixture.pages[0x403] = reinterpret_cast<void*>(0xab00000000000ffeULL);
    fixture.Map({0x500000, 0x60000, 0x8000});  // aliased; page 0x501000 GPU-tracked below
    host.Protect(0x501000, 0x1000, MemoryPermission{});
    fixture.Entry(0x501000, 0x61000, true);
    host.Map(uint64_t{1} << 32, 0x70000, 0x4000, MemoryPermission::ReadWrite, false); // clipped away
    auto stats = Eden::Fastmem::WindowStats();
    require(stats.aliased_chunks == 4 + 1 + 2 && stats.failures == 0);
    require(stats.mapped_pages == 16 + 8 + 4 + 3 + 8);
    // Direct reads: A (16), C (4), E (8) minus the tracked page and its predecessor.
    require(stats.direct_reads == 16 - 1 + 4 - 1 + 8 - 2 - 1);

    unsigned cases = 0;
    const auto run = [&](const std::vector<uint32_t>& program, uint32_t address, uint32_t count, uint32_t iterations,
                         unsigned callbacks, const std::function<bool(uint32_t)>& expect, uint64_t expected_faults = 0) {
        WindowMemory32 memory;
        memory.program = program;
        memory.regions = fixture.regions;
        memory.backing = fixture.backing;
        ExclusiveMonitor monitor{1};
        A32::Jit jit{fixture.Config(memory, monitor, true)};
        memory.jit = &jit;
        const auto before = Eden::Fastmem::Faults();
        for (uint32_t pass = 0; pass < 2; ++pass) {
            jit.Regs()[0] = address; jit.Regs()[1] = count; jit.Regs()[2] = 1; jit.Regs()[3] = iterations;
            jit.Regs()[15] = 0x1000;
            jit.ClearHalt(~HaltReason{});
            require(jit.Run() == HaltReason::UserDefined1);
        }
        const auto faults = Eden::Fastmem::Faults() - before;
        if (faults != expected_faults || memory.callbacks != callbacks || !expect(jit.Regs()[3]))
            std::fprintf(stderr, "fastmem case %u address=%x faults=%llu callbacks=%u r3=%x\n", cases, address,
                         static_cast<unsigned long long>(faults), memory.callbacks, jit.Regs()[3]);
        require(faults == expected_faults && memory.callbacks == callbacks && expect(jit.Regs()[3]));
        ++cases;
    };
    const auto host_at = [&](uint32_t at) -> uint8_t* {
        for (const auto& region : fixture.regions)
            if (at >= region.address && at - region.address < region.bytes)
                return fixture.backing + region.offset + (at - region.address);
        std::abort();
    };
    const auto fill = [&](uint32_t address, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) std::memcpy(host_at(address + 4 * i), &i, 4);
    };
    const auto incremented = [&](uint32_t address, uint32_t count) {
        return [&, address, count](uint32_t) {
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t value; std::memcpy(&value, host_at(address + 4 * i), 4);
                if (value != i + 2) return false;
            }
            return true;
        };
    };
    // ldr r3,[r0]; add r3,r3,r2; str r3,[r0],#4; subs r1,r1,#1; bne loop; svc #0
    const std::vector<uint32_t> increment{0xe5903000u, 0xe0833002u, 0xe4803004u, 0xe2511001u, 0x1afffffau, 0xef000000u};
    const struct { uint32_t address, words; unsigned callbacks; } increments[]{
        {0x100000, 0x4000, 0},       // aliased: direct
        {0x200000, 0x2000, 0},       // unaliased: page table
        {0x300000, 0x1000, 0},       // read-only: direct loads, page-table stores
        {0x400000, 0xc00, 0},        // partially unmapped chunk: page table
        {0x500000, 0x2000, 2 * 2048}, // tracked page: callbacks for its 1024 words, both passes
    };
    for (const auto& c : increments) {
        fill(c.address, c.words);
        run(increment, c.address, c.words, 0, c.callbacks, incremented(c.address, c.words));
    }
    // Unaligned word loads ending two bytes into the next page: direct only when both
    // pages allow it, otherwise the page-table path's crossing check calls back.
    // ldr r3,[r0]; subs r1,r1,#1; bne loop; svc #0
    const std::vector<uint32_t> straddle{0xe5903000u, 0xe2511001u, 0x1afffffcu, 0xef000000u};
    const uint32_t word = 0x04030201u;
    std::memcpy(fixture.backing + 0x10000 + 0x1ffe, &word, 4);
    run(straddle, 0x101ffe, 100, 0, 0, [&](uint32_t r3) { return r3 == word; });
    std::memcpy(fixture.backing + 0x60000 + 0xffe, &word, 4);
    run(straddle, 0x500ffe, 100, 0, 2 * 100, [&](uint32_t r3) { return r3 == word; });
    // FP scalar copies (VLDR/VSTR), straight between the window and XMM registers.
    const auto copy = [&](bool doubles, uint32_t source, uint32_t destination, uint32_t count, unsigned callbacks,
                          uint64_t expected_faults = 0) {
        WindowMemory32 memory;
        // vldr s0/d0,[r0]; vstr s0/d0,[r1]; add r0,r0,#4/8; add r1,r1,#4/8; subs r2,r2,#1; bne loop; svc #0
        memory.program = doubles
            ? std::vector<uint32_t>{0xed900b00u, 0xed810b00u, 0xe2800008u, 0xe2811008u, 0xe2522001u, 0x1afffff9u, 0xef000000u}
            : std::vector<uint32_t>{0xed900a00u, 0xed810a00u, 0xe2800004u, 0xe2811004u, 0xe2522001u, 0x1afffff9u, 0xef000000u};
        memory.regions = fixture.regions;
        memory.backing = fixture.backing;
        ExclusiveMonitor monitor{1};
        A32::Jit jit{fixture.Config(memory, monitor, true)};
        memory.jit = &jit;
        const uint32_t bytes = count * (doubles ? 8 : 4);
        for (uint32_t i = 0; i < bytes; ++i) *host_at(source + i) = uint8_t(i * 7 + count);
        const auto before = Eden::Fastmem::Faults();
        jit.Regs()[0] = source; jit.Regs()[1] = destination; jit.Regs()[2] = count; jit.Regs()[15] = 0x1000;
        require(jit.Run() == HaltReason::UserDefined1);
        const auto faults = Eden::Fastmem::Faults() - before;
        bool same = true;
        for (uint32_t i = 0; i < bytes; ++i) same = same && *host_at(destination + i) == uint8_t(i * 7 + count);
        if (faults != expected_faults || memory.callbacks != callbacks || !same)
            std::fprintf(stderr, "fastmem copy case %u faults=%llu callbacks=%u same=%d\n", cases,
                         static_cast<unsigned long long>(faults), memory.callbacks, int(same));
        require(faults == expected_faults && memory.callbacks == callbacks && same);
        ++cases;
    };
    copy(false, 0x100000, 0x502000, 1024, 0);    // direct both ways
    copy(false, 0x200000, 0x501000, 1024, 1024); // page-table load, tracked store calls back
    copy(true, 0x100000, 0x300000, 512, 0);      // direct load, read-only chunk stores via table
    copy(true, 0x103ffc, 0x506000, 1, 0);        // crossing between two aliased chunks: direct
    copy(true, 0x500ffc, 0x506000, 1, 1);        // crossing into the tracked page: calls back
    // A mapping change racing a direct access: the access byte still allows it, but the
    // chunk behind it is gone. Each direct site faults once, completes through its
    // fallback with the right value, and recompiles onto the page table.
    fixture.Map({0x600000, 0x70000, 0x4000});
    auto* chunk = fixture.host.VirtualBasePointer() + 0x600000;
    require(mmap(chunk, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == chunk);
    copy(false, 0x100000, 0x600000, 1, 1, 1);    // VSTR s0: fault entry moves the value first
    copy(true, 0x100000, 0x600008, 1, 2, 2);     // VSTR d0: A32 stores its two words separately
    copy(false, 0x600000, 0x502000, 1, 1, 1);    // VLDR s0: fallback result lands in s0
    copy(true, 0x600008, 0x502008, 1, 2, 2);     // VLDR d0: two word loads
    fill(0x600100, 1);
    run(increment, 0x600100, 1, 0, 2, [&](uint32_t) {
        uint32_t value; std::memcpy(&value, host_at(0x600100), 4); return value == 2;
    }, 2);                                       // LDR and STR each fault once
    // ldrex r1,[r0]; add r1,r1,#1; strex r2,r1,[r0]; cmp r2,#0; bne loop; subs r3,r3,#1; bne loop; svc #0
    const std::vector<uint32_t> atomic{0xe1901f9fu, 0xe2811001u, 0xe1802f91u, 0xe3520000u, 0x1afffffau,
                                       0xe2533001u, 0x1afffff8u, 0xef000000u};
    for (uint32_t address : {0x100000u, 0x200000u}) {
        std::memset(host_at(address), 0, 4);
        run(atomic, address, 1, 1000, 0, [](uint32_t r3) { return r3 == 0; });
        uint32_t value; std::memcpy(&value, host_at(address), 4);
        require(value == 2000);
    }
    // Unmapping drops the aliases; mapping again restores them with full access.
    host.Unmap(0x100000, 0x10000, false);
    host.Map(0x300000, 0x40000, 0x4000, MemoryPermission::ReadWrite, false);
    stats = Eden::Fastmem::WindowStats();
    require(stats.aliased_chunks == 1 + 2 + 1 && stats.failures == 0); // C, E and the race chunk remain
    std::printf("Fastmem A32 PASS: %u cases, %llu faults, %llu kernel calls\n", cases,
                static_cast<unsigned long long>(Eden::Fastmem::Faults()),
                static_cast<unsigned long long>(stats.kernel_calls));
}

// Checked fastmem under concurrency: three JIT workers increment their own slices of an
// aliased region while a mutator flips GPU-style tracking (access byte + marked PTE) on
// random pages and a reader runs over a region that is repeatedly unmapped and mapped.
// Every access path writes the same backing, so the slices must end exact.
static void StressFastmemA32() {
    using Common::MemoryPermission;
    Eden::Fastmem::Request(true);
    FastmemFixture fixture;
    Eden::Fastmem::Request(false);
    require(fixture.host.VirtualBasePointer() != nullptr);
    constexpr uint32_t hot = 0x100000, hot_bytes = 0x30000, slice = 0x10000;
    constexpr uint32_t cold = 0x800000, cold_bytes = 0x10000;
    fixture.Map({hot, 0x100000, hot_bytes});
    fixture.Map({cold, 0x200000, cold_bytes});
    std::memset(fixture.backing + 0x100000, 0, hot_bytes);
    const std::vector<uint32_t> increment{0xe5903000u, 0xe0833002u, 0xe4803004u, 0xe2511001u, 0x1afffffau, 0xef000000u};
    // ldr r3,[r0],#4; subs r1,r1,#1; bne loop; svc #0
    const std::vector<uint32_t> scan{0xe4903004u, 0xe2511001u, 0x1afffffcu, 0xef000000u};
    constexpr unsigned passes = 300;
    std::atomic<unsigned> running{4};
    std::atomic<unsigned long long> callbacks{0};
    const auto worker = [&](std::vector<uint32_t> program, uint32_t address, uint32_t words, unsigned count) {
        WindowMemory32 memory;
        memory.program = std::move(program);
        memory.regions = fixture.regions;
        memory.backing = fixture.backing;
        ExclusiveMonitor monitor{1};
        A32::Jit jit{fixture.Config(memory, monitor, true)};
        memory.jit = &jit;
        for (unsigned pass = 0; pass < count; ++pass) {
            jit.Regs()[0] = address; jit.Regs()[1] = words; jit.Regs()[2] = 1; jit.Regs()[15] = 0x1000;
            jit.ClearHalt(~HaltReason{});
            require(jit.Run() == HaltReason::UserDefined1);
        }
        callbacks += memory.callbacks;
        running.fetch_sub(1);
    };
    const auto before = Eden::Fastmem::Faults();
    std::vector<std::thread> threads;
    for (uint32_t i = 0; i < 3; ++i) threads.emplace_back(worker, increment, hot + i * slice, slice / 4, passes);
    threads.emplace_back(worker, scan, cold, cold_bytes / 4, passes * 4);
    unsigned flips = 0, remaps = 0;
    uint32_t seed = 1;
    while (running.load()) {
        seed = seed * 1103515245u + 12345u;
        const uint32_t page = hot + ((seed >> 8) % (hot_bytes / 4096)) * 4096;
        fixture.host.Protect(page, 4096, MemoryPermission{});
        fixture.Entry(page, 0x100000 + (page - hot), true);
        std::this_thread::sleep_for(std::chrono::microseconds(20));
        fixture.host.Protect(page, 4096, MemoryPermission::ReadWrite);
        fixture.Entry(page, 0x100000 + (page - hot), false);
        if (++flips % 16 == 0) {
            fixture.host.Unmap(cold, cold_bytes, false);
            for (uint32_t at = 0; at < cold_bytes; at += 4096)
                fixture.pages[(cold + at) >> 12] = reinterpret_cast<void*>(0xab00000000000ffeULL);
            std::this_thread::sleep_for(std::chrono::microseconds(20));
            fixture.host.Map(cold, 0x200000, cold_bytes, MemoryPermission::ReadWrite, false);
            for (uint32_t at = 0; at < cold_bytes; at += 4096) fixture.Entry(cold + at, 0x200000 + at, false);
            ++remaps;
        }
    }
    for (auto& thread : threads) thread.join();
    for (uint32_t at = 0; at < hot_bytes; at += 4) {
        uint32_t value; std::memcpy(&value, fixture.backing + 0x100000 + at, 4);
        require(value == passes);
    }
    std::printf("Fastmem A32 stress PASS: %u flips, %u remaps, %llu callbacks, %llu faults\n", flips, remaps,
                callbacks.load(), static_cast<unsigned long long>(Eden::Fastmem::Faults() - before));
}

// Page-table versus checked direct access on the same aliased memory (host Zen 2).
static void BenchFastmemA32() {
    Eden::Fastmem::Request(true);
    FastmemFixture fixture;
    Eden::Fastmem::Request(false);
    require(fixture.host.VirtualBasePointer() != nullptr);
    constexpr uint32_t base = 0x1000000, bytes = 0x400000; // 4 MiB, aliased
    fixture.Map({base, 0, bytes});
    struct Kind { const char* name; std::vector<uint32_t> program; uint32_t count; };
    const Kind kinds[]{
        // ldr r2,[r0],#4; add r4,r4,r2; str r4,[r0,#-4]; subs r1,r1,#1; bne loop; svc #0
        {"stream", {0xe4902004u, 0xe0844002u, 0xe5004004u, 0xe2511001u, 0x1afffffau, 0xef000000u}, bytes / 4},
        // ldr r0,[r0]; subs r1,r1,#1; bne loop; svc #0
        {"chase", {0xe5900000u, 0xe2511001u, 0x1afffffcu, 0xef000000u}, bytes / 64},
        // 8 x ldr r0,[r0]; subs r1,r1,#1; bne loop; svc #0 -- over a 16 KiB random cycle
        {"chase8-l1", {0xe5900000u, 0xe5900000u, 0xe5900000u, 0xe5900000u, 0xe5900000u, 0xe5900000u,
                       0xe5900000u, 0xe5900000u, 0xe2511001u, 0x1afffff5u, 0xef000000u}, 1u << 16},
        // 4 x (ldr r2,[r0,#4]; add r2,r2,#1; str r2,[r0,#4]; ldr r0,[r0]) per iteration: a record walk
        {"walk4-l1", {0xe5902004u, 0xe2822001u, 0xe5802004u, 0xe5900000u,
                      0xe5902004u, 0xe2822001u, 0xe5802004u, 0xe5900000u,
                      0xe5902004u, 0xe2822001u, 0xe5802004u, 0xe5900000u,
                      0xe5902004u, 0xe2822001u, 0xe5802004u, 0xe5900000u,
                      0xe2511001u, 0x1affffedu, 0xef000000u}, 1u << 16},
    };
    for (const auto& kind : kinds) {
        for (bool fastmem : {false, true}) {
            // Pointer chain with a 64-byte stride through the region (the stream rewrites it);
            // the -l1 kinds walk a random cycle over the first 16 KiB instead.
            const bool l1 = std::strstr(kind.name, "-l1") != nullptr;
            const uint32_t span = l1 ? 0x4000 : bytes;
            std::vector<uint32_t> order(span / 64);
            for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
            if (l1) {
                uint32_t seed = 12345;
                for (uint32_t i = order.size() - 1; i > 0; --i) {
                    seed = seed * 1103515245u + 12345u;
                    std::swap(order[i], order[(seed >> 8) % (i + 1)]);
                }
            }
            for (uint32_t i = 0; i < order.size(); ++i) {
                const uint32_t next = base + order[(i + 1) % order.size()] * 64;
                std::memcpy(fixture.backing + order[i] * 64, &next, 4);
            }
            WindowMemory32 memory;
            memory.program = kind.program;
            memory.regions = fixture.regions;
            memory.backing = fixture.backing;
            ExclusiveMonitor monitor{1};
            A32::Jit jit{fixture.Config(memory, monitor, fastmem)};
            memory.jit = &jit;
            double best = 1e9;
            for (unsigned trial = 0; trial < 12; ++trial) {
                jit.Regs()[0] = base + order[0] * 64; jit.Regs()[1] = kind.count; jit.Regs()[4] = 0; jit.Regs()[15] = 0x1000;
                jit.ClearHalt(~HaltReason{});
                const auto start = std::chrono::steady_clock::now();
                require(jit.Run() == HaltReason::UserDefined1);
                const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
                if (trial) best = std::min(best, ns / kind.count);
            }
            require(memory.callbacks == 0);
            std::printf("FASTMEM_BENCH kind=%s mode=%s ns_per_iteration=%.3f\n", kind.name,
                        fastmem ? "checked" : "table", best);
        }
    }
}

// Shared compiled code (headless/dynarmic/jit_group.h): four guest cores run one branchy program
// through one page table, so they share one JIT group. Small code caches force whole-group clears
// while the cores run, and another thread invalidates random code ranges and clears the caches;
// every core must still end with the checksum of its own path through the program.
extern "C" bool eden_jit_shared;
extern "C" void eden_jit_path_counters(unsigned core, unsigned long long* out);
static std::atomic<unsigned long long> shared_check_compiles{0};
extern "C" void eden_jit_compile(unsigned, unsigned long long) {
    shared_check_compiles.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void* eden_jit_list_open();
extern "C" void eden_jit_list_close(void* handle);
extern "C" int eden_jit_precompile(void* handle, unsigned long long location);
extern "C" std::size_t eden_jit_history(void* handle, unsigned long long* out, std::size_t capacity);
// same_path: every core starts at the same block, so the cores need the same blocks at once.
// precompile: a fifth thread compiles the program's blocks into the cores' regions meanwhile
// (jit_impl.inc, EdenPrecompile), as a saved block list does at a game's start.
static void CheckSharedJit(unsigned rounds, bool shared, unsigned disturb, bool same_path, bool precompile = false) {
    struct SharedProgram : Memory<false> {
        const std::vector<uint32_t>* program{};
        std::optional<uint32_t> MemoryReadCode(uint64_t pc) override {
            require(pc >= 0x1000 && (pc - 0x1000) % 4 == 0 && (pc - 0x1000) / 4 < program->size());
            return (*program)[(pc - 0x1000) / 4];
        }
    };
    constexpr unsigned blocks = 16384, functions = 64, cores = 4;
    constexpr uint64_t base = 0x1000, end = base + blocks * 32, function_base = end + 4;
    const auto next = [](unsigned i) { return (i * 7919u + 13u) % blocks; };
    const auto slot = [](unsigned i) { return base + uint64_t(i) * 32; };
    const auto branch = [](uint32_t opcode, uint64_t from, uint64_t to) {
        return opcode | uint32_t(((to - from) / 4) & 0x3ffffff);
    };
    std::vector<uint32_t> program;
    for (unsigned i = 0; i < blocks; ++i) {
        const uint64_t pc = slot(i);
        const unsigned function = (i / 8) % functions;
        program.push_back(i % 8 == 0 ? branch(0x94000000u, pc, function_base + function * 8) : 0xd503201fu);  // BL f / NOP
        program.push_back(0x91000021u | ((i & 0xfffu) << 10));                                    // ADD X1, X1, #i
        program.push_back(0xf1000442u);                                                           // SUBS X2, X2, #1
        program.push_back(0x54000000u | uint32_t((((end - (pc + 12)) / 4) & 0x7ffff) << 5));      // B.EQ end
        program.push_back(branch(0x14000000u, pc + 16, slot(next(i))));                           // B next
        for (unsigned pad = 0; pad < 3; ++pad) program.push_back(0xd503201fu);
    }
    program.push_back(0xd4000001u);  // end: SVC #0
    for (unsigned function = 0; function < functions; ++function) {
        program.push_back(0x91000021u | ((function + 1) << 10));  // ADD X1, X1, #function+1
        program.push_back(0xd65f03c0u);                           // RET
    }
    const auto expected = [&](unsigned i, uint64_t steps) {
        uint64_t sum = 0;
        for (;; i = next(i)) {
            if (i % 8 == 0) sum += (i / 8) % functions + 1;
            sum += i & 0xfff;
            if (--steps == 0) return sum;
        }
    };
    const bool previous = eden_jit_shared;
    eden_jit_shared = shared;
    std::vector<void*> pages(1 << 12);
    ExclusiveMonitor monitor{cores};
    std::vector<SharedProgram> memories(cores);
    std::vector<std::unique_ptr<A64::Jit>> jits;
    for (unsigned core = 0; core < cores; ++core) {
        memories[core].program = &program;
        auto config = TableConfig(memories[core], pages.data());
        config.global_monitor = &monitor;
        config.processor_id = core;
        config.code_cache_size = 16 * 1024 * 1024;
        jits.push_back(std::make_unique<A64::Jit>(config));
        memories[core].jit = jits.back().get();
    }
    eden_jit_shared = previous;
    uint64_t invalidations = 0, clears = 0;
    std::atomic<unsigned long long> precompiled{0};
    const auto first_block = [&](unsigned core, unsigned round) {
        return ((same_path ? 0 : core * 4099) + round * 31) % blocks;
    };
    shared_check_compiles = 0;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned round = 0; round < rounds; ++round) {
        const uint64_t steps = (disturb > 1 ? 400000 : 200000) + round * 50000;
        for (unsigned core = 0; core < cores; ++core) {
            auto& jit = *jits[core];
            jit.Reset(); jit.ClearHalt(~HaltReason{});
            jit.SetPC(slot(first_block(core, round)));
            jit.SetRegister(1, 0);
            jit.SetRegister(2, steps);
        }
        std::atomic<unsigned> running{cores};
        std::thread disturber([&] {
            uint64_t seed = 0x9e3779b97f4a7c15ULL + round;
            unsigned tick = 0;
            while (disturb && running.load() != 0) {
                seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
                const uint64_t from = base + (seed >> 33) % (end - base);
                const size_t length = 4 + (seed >> 20) % 512;
                for (auto& jit : jits) jit->InvalidateCacheRange(from, length);
                ++invalidations;
                if (disturb > 1 && tick++ % 32 == 0) {
                    for (auto& jit : jits) jit->ClearCache();
                    ++clears;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        std::thread precompiler([&] {
            if (!precompile) return;
            // With the floating-point modes at zero a block's location is its address. A busy
            // answer (2) is tried again, as the block list does.
            void* const list = eden_jit_list_open();
            require(list != nullptr);
            for (unsigned i = round * 977; running.load() != 0;) {
                const int result = eden_jit_precompile(list, slot(i % blocks));
                if (result == 1) precompiled.fetch_add(1);
                if (result == 2) std::this_thread::yield(); else ++i;
            }
            eden_jit_list_close(list);
        });
        std::vector<std::thread> threads;
        for (unsigned core = 0; core < cores; ++core) threads.emplace_back([&, core] {
            while (!Has(jits[core]->Run(), HaltReason::UserDefined1)) {}
            running.fetch_sub(1);
        });
        for (auto& thread : threads) thread.join();
        disturber.join();
        precompiler.join();
        for (unsigned core = 0; core < cores; ++core)
            require(jits[core]->GetRegister(1) == expected(first_block(core, round), steps));
        for (unsigned core = 0; core < cores; ++core) {
            unsigned long long path[8]{};
            eden_jit_path_counters(core, path);
            std::printf("SHARED_JIT_PATH round=%u core=%u runs=%llu thunks=%llu lookups=%llu hits=%llu contended=%llu far=%llu\n",
                        round, core, path[0], path[1], path[2], path[3], path[4], path[7]);
        }
        std::printf("SHARED_JIT_ROUND shared=%u disturb=%u same=%u round=%u seconds=%.3f compiles=%llu\n", unsigned(shared),
                    disturb, unsigned(same_path), round,
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
                    static_cast<unsigned long long>(shared_check_compiles.load()));
        std::fflush(stdout);
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (disturb > 1)
        require(clears > 0);
    if (precompile)
        require(shared && precompiled.load() > 0);
    std::printf("Shared JIT %s disturb=%u same=%u PASS: %u rounds x %u cores, %llu compilations, %llu invalidations, "
                "%llu clears, %llu precompiled, %.3f s\n", shared ? "shared" : "per-core", disturb, unsigned(same_path),
                rounds, cores, static_cast<unsigned long long>(shared_check_compiles.load()),
                static_cast<unsigned long long>(invalidations), static_cast<unsigned long long>(clears),
                precompiled.load(), seconds);
}

// The indirect branch cache (UserConfig::indirect_branch_cache_bits; EDEN_JIT_IBC on the console): four
// cores sharing one group run chains of BR and BLR (to one callee, and to one of 64 chosen by a
// generator), some of them after an FPCR write, with host call/return on or off, while another
// thread invalidates code ranges and clears the caches. Every core must end with its checksum,
// with the cache on (4096 and 256 slots: sites share slots) as with it off.
extern "C" void eden_jit_ibc_counters(unsigned long long out[4]);
static void CheckIndirectBranchCache(unsigned bits, unsigned disturb, bool host_call) {
    struct Program : A64::UserCallbacks {
        A64::Jit* jit{};
        const std::vector<uint32_t>* program{};
        std::optional<uint32_t> MemoryReadCode(uint64_t pc) override {
            require(pc >= 0x1000 && (pc - 0x1000) % 4 == 0 && (pc - 0x1000) / 4 < program->size());
            return (*program)[(pc - 0x1000) / 4];
        }
        uint64_t MemoryRead(uint64_t, std::size_t) override { std::abort(); }
        A64::Vector MemoryRead128(uint64_t) override { std::abort(); }
        void MemoryWrite(uint64_t, uint64_t, std::size_t) override { std::abort(); }
        void MemoryWrite128(uint64_t, A64::Vector) override { std::abort(); }
        void CallSVC(uint32_t n) override { require(n == 0); jit->HaltExecution(); }
        void ExceptionRaised(uint64_t, A64::Exception) override { std::abort(); }
        void AddTicks(uint64_t) override { std::abort(); }
        uint64_t GetTicksRemaining() override { std::abort(); }
        uint64_t GetCNTPCT() override { std::abort(); }
    };
    constexpr unsigned blocks = 8192, functions = 64, cores = 4, rounds = 2;
    constexpr uint64_t base = 0x1000, end = base + blocks * 48, function_base = end + 4;
    constexpr uint64_t multiplier = 6364136223846793005ULL, increment = 1442695040888963407ULL;
    const auto next = [](unsigned i) { return (i * 7921u + 13u) % blocks; };
    const auto slot = [](unsigned i) { return base + uint64_t(i) * 48; };
    std::vector<uint32_t> program;
    const auto here = [&] { return base + program.size() * 4; };
    for (unsigned i = 0; i < blocks; ++i) {
        const uint64_t to = slot(next(i));
        program.push_back(0x91000021u | ((i & 0xfffu) << 10));                                  // ADD X1, X1, #i
        program.push_back(0xf1000442u);                                                         // SUBS X2, X2, #1
        program.push_back(0x54000000u | uint32_t((((end - here()) / 4) & 0x7ffff) << 5));       // B.EQ end
        program.push_back(0x9b092908u);                                                         // MADD X8, X8, X9, X10
        program.push_back(0xd368b504u);                                                         // UBFX X4, X8, #40, #6
        program.push_back(0x8b040ca4u);                                                         // ADD X4, X5, X4, LSL #3
        program.push_back(i % 4 == 0 ? 0xd63f0080u : i % 4 == 2 ? 0xd63f00c0u : 0xd503201fu);   // BLR X4 / BLR X6 / NOP
        program.push_back(0xd2800003u | uint32_t((to & 0xffff) << 5));                          // MOVZ X3, #low
        program.push_back(0xf2a00003u | uint32_t(((to >> 16) & 0xffff) << 5));                  // MOVK X3, #high, LSL #16
        if (i % 3 == 0) program.push_back(0x14000000u | uint32_t(((to - here()) / 4) & 0x3ffffff));  // B next
        else if (i % 7 == 1) program.push_back(0xd51b4407u);                                    // MSR FPCR, X7 (ends its block)
        else program.push_back(0xd61f0060u);                                                    // BR X3
        program.push_back(0xd61f0060u);                                                         // BR X3
        program.push_back(0xd503201fu);
    }
    program.push_back(0xd4000001u);  // end: SVC #0
    for (unsigned function = 0; function < functions; ++function) {
        program.push_back(0x91000021u | ((function + 1) << 10));  // ADD X1, X1, #function+1
        program.push_back(0xd65f03c0u);                           // RET
    }
    const auto expected = [&](unsigned i, uint64_t steps) {
        uint64_t sum = 0, generator = 1;
        for (;; i = next(i)) {
            sum += i & 0xfff;
            if (--steps == 0) return sum;
            generator = generator * multiplier + increment;
            if (i % 4 == 0) sum += ((generator >> 40) & 63) + 1;
            if (i % 4 == 2) sum += 7 + 1;
        }
    };
    std::vector<void*> pages(1 << 12);
    ExclusiveMonitor monitor{cores};
    std::vector<Program> memories(cores);
    std::vector<std::unique_ptr<A64::Jit>> jits;
    for (unsigned core = 0; core < cores; ++core) {
        memories[core].program = &program;
        A64::UserConfig config{};
        config.callbacks = &memories[core];
        config.enable_cycle_counting = false;
        config.code_cache_size = 16 * 1024 * 1024;
        config.page_table = pages.data();
        config.page_table_address_space_bits = 24;
        config.absolute_offset_page_table = true;
        config.global_monitor = &monitor;
        config.processor_id = core;
        config.omit_block_frame = true;
        config.fast_dispatch_table_bits = 16;
        config.fast_dispatch_set_associative = true;
        config.rsb_size = 32;
        config.reuse_host_flags = true;
        config.halt_check_on_back_edges = true;
        config.host_call_return = host_call;
        config.indirect_branch_cache_bits = bits;
        config.indirect_branch_cache_stats = true;
        config.far_code = config.far_code_pieces = config.far_code_all = config.store_at_side_exits = config.direct_conditional_exits = config.short_add_sub = config.centered_state_pointer = true;
        jits.push_back(std::make_unique<A64::Jit>(config));
        memories[core].jit = jits.back().get();
    }
    unsigned long long before[4]{}, after[4]{};
    eden_jit_ibc_counters(before);
    uint64_t invalidations = 0, clears = 0;
    for (unsigned round = 0; round < rounds; ++round) {
        const uint64_t steps = 1000000 + round * 50001;
        for (unsigned core = 0; core < cores; ++core) {
            auto& jit = *jits[core];
            jit.Reset(); jit.ClearHalt(~HaltReason{});
            jit.SetPC(slot((core * 4099 + round * 31) % blocks));
            jit.SetRegister(1, 0); jit.SetRegister(2, steps);
            jit.SetRegister(5, function_base); jit.SetRegister(6, function_base + 7 * 8);
            jit.SetRegister(7, (round & 1) ? 0x00400000 : 0);  // the FPCR the MSRs write: a rounding mode is part of a location
            jit.SetRegister(8, 1); jit.SetRegister(9, multiplier); jit.SetRegister(10, increment);
        }
        std::atomic<unsigned> running{cores};
        std::thread disturber([&] {
            uint64_t seed = 0x9e3779b97f4a7c15ULL + round;
            unsigned tick = 0;
            while (disturb && running.load() != 0) {
                seed = seed * multiplier + increment;
                const uint64_t from = base + (seed >> 33) % (end + 8 * functions - base);
                const size_t length = 4 + (seed >> 20) % 512;
                for (auto& jit : jits) jit->InvalidateCacheRange(from, length);
                ++invalidations;
                if (disturb > 1 && tick++ % 64 == 0) {
                    for (auto& jit : jits) jit->ClearCache();
                    ++clears;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        });
        std::vector<std::thread> threads;
        for (unsigned core = 0; core < cores; ++core) threads.emplace_back([&, core] {
            while (!Has(jits[core]->Run(), HaltReason::UserDefined1)) {}
            running.fetch_sub(1);
        });
        for (auto& thread : threads) thread.join();
        disturber.join();
        for (unsigned core = 0; core < cores; ++core)
            require(jits[core]->GetRegister(1) == expected((core * 4099 + round * 31) % blocks, steps));
    }
    eden_jit_ibc_counters(after);
    // On: the sites got slots, some answered and some missed. Off: no site.
    require(bits != 0 ? after[0] > before[0] && after[1] > 0 && after[2] > 0 : after[0] == before[0]);
    std::printf("Indirect branch cache bits=%u disturb=%u host_call=%u PASS: sites=%llu misses=%llu hits=%llu shared=%llu, "
                "%llu invalidations, %llu clears\n", bits, disturb, unsigned(host_call), after[0] - before[0], after[1],
                after[2], after[3], static_cast<unsigned long long>(invalidations), static_cast<unsigned long long>(clears));
}

// The shape of the generated code (far_code_pieces, far_code_all, direct_conditional_exits, short_add_sub, fastmem_limit_register,
// centered_state_pointer, fold_window_offsets, share_window_checks; on the console EDEN_JIT_COLD_PIECES, EDEN_JIT_COLD_ALL, EDEN_JIT_DIRECT_JCC, EDEN_JIT_SHORT_ALU,
// EDEN_JIT_LIMIT_REG, EDEN_JIT_STATE_BIAS, EDEN_JIT_WINDOW_FOLD, EDEN_JIT_WINDOW_ONCE): generated programs of ALU, compare, select, load, store,
// exclusive, call, scalar and vector floating point, vector integer and every kind of conditional branch, forward and backward, must leave the same registers, flags and memory
// with each combination of them as with none, while another thread halts the core and (disturb) invalidates code.
static uint64_t code_shape_base;
static void CheckCodeShape(unsigned programs, unsigned disturb) {
    static constexpr uint64_t arena_size = 1 << 20, window_bits = 33, unmapped = 1ull << 32, outside = 1ull << window_bits;
    static constexpr uint64_t guard_low = A64::UserConfig::window_guard_low, guard_high = A64::UserConfig::window_guard_high;
    // Every address names a byte of the arena (its low 20 bits): below 1 MiB the window shows it, 64 KiB from `unmapped` are in
    // the page table alone, and all others are the slow path's. The accesses' bases, X20 on: the arena, past the window, not shown,
    // both edges of the window, the upper guard's middle (the JIT's limit) and end, a tag byte, just below 0, far past the window.
    static constexpr std::array<uint64_t, 10> bases = {0, outside, unmapped, outside - 264, outside + 256, outside + guard_high / 2 - 264,
                                                       outside + guard_high - 264, 0x5a00000000000100ull, ~uint64_t(255), 0x7000000100ull};
    uint64_t& base = code_shape_base;  // (the program's address: new for each, as a site the window refused stays off it)
    struct Program : A64::UserCallbacks {
        A64::Jit* jit{};
        const std::vector<uint32_t>* program{};
        uint8_t* arena{};  // (a view of its own, always there)
        std::atomic<bool> done{false};
        uint64_t fallbacks = 0;
        std::optional<uint32_t> MemoryReadCode(uint64_t pc) override {
            const uint64_t at = (pc - code_shape_base) / 4;
            return pc >= code_shape_base && at < program->size() ? (*program)[at] : 0xd4000001u;
        }
        uint8_t* At(uint64_t address) { ++fallbacks; return arena + (address & (arena_size - 1)); }
        uint64_t MemoryRead(uint64_t address, std::size_t bytes) override { uint64_t v = 0; std::memcpy(&v, At(address), bytes); return v; }
        A64::Vector MemoryRead128(uint64_t address) override { A64::Vector v; std::memcpy(&v, At(address), 16); return v; }
        void MemoryWrite(uint64_t address, uint64_t value, std::size_t bytes) override { std::memcpy(At(address), &value, bytes); }
        void MemoryWrite128(uint64_t address, A64::Vector value) override { std::memcpy(At(address), &value, 16); }
        bool MemoryWriteExclusive64(uint64_t address, uint64_t value, uint64_t) override { std::memcpy(At(address), &value, 8); return true; }
        void CallSVC(uint32_t) override { done = true; jit->HaltExecution(); }
        void ExceptionRaised(uint64_t pc, A64::Exception exception) override {
            std::fprintf(stderr, "Code shape: exception %d at %llx: %08x\n", int(exception), (unsigned long long)pc, *MemoryReadCode(pc));
            std::abort();
        }
        void AddTicks(uint64_t) override { std::abort(); }
        uint64_t GetTicksRemaining() override { std::abort(); }
        uint64_t GetCNTPCT() override { std::abort(); }
    };
    uint64_t seed = 0x1234567 + disturb;
    const auto random = [&](unsigned n) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        return uint32_t((seed >> 33) % n);
    };
    // X0-X15, V0-V15: values. X19: steps left. X20 to X29: `bases`.
    // X18: an address computed from one of them.
    const auto generate = [&] {
        const unsigned size = 300 + random(500);
        std::vector<uint32_t> p;
        // Every loop runs its SUB of X19: a forward branch into the CBZ and branch behind one goes to the SUB.
        std::vector<std::pair<unsigned, unsigned>> forward;  // (branch, its target)
        std::vector<unsigned> loops;                         // (the SUBs)
        const auto distance = [&](int64_t to, unsigned bits) { return uint32_t(to - int64_t(p.size())) & ((1u << bits) - 1); };
        while (p.size() < size) {
            const uint32_t d = random(16), n = random(16), m = random(16), sf = random(2) << 31;
            const uint32_t type = random(2) << 22;  // (single or double)
            const auto pick = [&]() -> uint32_t { return random(3) == 0 ? 18 : random(5) == 0 ? 20 + random(10) : 20; };
            switch (random(29)) {
            case 0: case 1: p.push_back(0x11000000u | sf | random(4) << 29 | random(2) << 22 | (random(2) ? random(4) : random(4096)) << 10 | n << 5 | d); break; // ADD/SUB(S) #
            case 2: p.push_back(0x0b000000u | sf | random(4) << 29 | m << 16 | n << 5 | d); break;                       // ADD/SUB(S)
            case 3: p.push_back(0x0a000000u | sf | random(4) << 29 | m << 16 | n << 5 | d); break;                       // AND/ORR/EOR/ANDS
            case 4: p.push_back(0x7100001fu | sf | random(4) << 10 | n << 5); break;                                      // CMP #
            case 5: p.push_back(0x6b00001fu | sf | m << 16 | n << 5); break;                                              // CMP
            case 6: p.push_back(0x1a800000u | sf | random(2) << 30 | m << 16 | random(14) << 12 | random(2) << 10 | n << 5 | d); break; // CSEL...
            case 7: p.push_back(0x12000000u | random(3) << 10 | n << 5 | d); break;                                       // AND Wd, Wn, #1..7
            case 8: p.push_back(0x1a000000u | sf | random(4) << 29 | m << 16 | n << 5 | d); break;                       // ADC/SBC(S)
            case 9: p.push_back(0x7a400800u | sf | random(2) << 30 | random(32) << 16 | random(14) << 12 | n << 5 | random(16)); break; // CCMP/CCMN #
            case 10: case 11: {                                                                                           // LDR/STR
                const uint32_t at = pick();
                p.push_back((random(2) ? 0xf9400000u : random(2) ? 0xf9000000u : random(2) ? 0xb9400000u : 0xb9000000u) | random(64) << 10 | at << 5 | d);
                break;
            }
            case 12: {                                                                                                    // LDAXR, ADD, STLXR
                const uint32_t at = 20 + (random(4) == 0);  // (not X22: a store-exclusive that faults may fail)
                p.push_back(0xc85ffc00u | at << 5 | 16); p.push_back(0x91000400u | 16 << 5 | 16); p.push_back(0xc800fc00u | 17 << 16 | at << 5 | 16);
                break;
            }
            case 13: p.push_back(0x94000000u | distance(size + 2 + random(4) * 3, 26)); break;                            // BL
            case 14: {                                                                                                    // LDR/STR Q, D, S, LDP/STP X, Q
                static constexpr uint32_t kinds[] = {0x3dc00000, 0x3d800000, 0xfd400000, 0xfd000000, 0xbd400000, 0xbd000000};
                static constexpr uint32_t pairs[] = {0xa9400000, 0xa9000000, 0xad400000, 0xad000000};
                const uint32_t at = pick();
                if (random(2)) p.push_back(kinds[random(6)] | random(64) << 10 | at << 5 | d);
                else p.push_back(pairs[random(4)] | random(128) << 15 | (d ^ 1) << 10 | at << 5 | d);
                break;
            }
            case 15: p.push_back(0x1e200800 | type | m << 16 | random(9) << 12 | n << 5 | d); break;                      // FMUL...FNMUL
            case 16: p.push_back(0x1f000000 | type | random(2) << 21 | m << 16 | random(2) << 15 | random(16) << 10 | n << 5 | d); break;  // FMADD...
            case 17: p.push_back(0x1e202000 | type | m << 16 | n << 5); break;                                            // FCMP
            case 18: p.push_back(0x1e200c00 | type | m << 16 | random(14) << 12 | n << 5 | d); break;                     // FCSEL
            case 19: { static constexpr uint32_t kinds[] = {0x1e220000, 0x1e230000, 0x1e380000, 0x1e390000};              // SCVTF, UCVTF, FCVTZS, FCVTZU
                const uint32_t kind = random(4);
                p.push_back(kinds[kind] | sf | type | n << 5 | d); break; }
            case 20: p.push_back((random(2) ? 0x9e670000 : 0x9e660000) | n << 5 | d); break;                              // FMOV D, X / X, D
            case 21: { static constexpr uint32_t kinds[] = {0x4e20d400, 0x4ea0d400, 0x6e20dc00, 0x6e20fc00, 0x4e20cc00, 0x4e20f400};  // FADD...FMLA, FMAX .4S/.2D
                p.push_back(kinds[random(6)] | type | m << 16 | n << 5 | d); break; }
            case 22: { static constexpr uint32_t kinds[] = {0x4e208400, 0x6e208400, 0x6e208c00, 0x4e203400, 0x4e200c00};  // ADD, SUB, CMEQ, CMGT, SQADD
                p.push_back(kinds[random(5)] | random(4) << 22 | m << 16 | n << 5 | d); break; }
            case 23: { static constexpr uint32_t kinds[] = {0x4e201c00, 0x4ea01c00, 0x6e201c00, 0x6e601c00};              // AND, ORR, EOR, BSL
                p.push_back(kinds[random(4)] | m << 16 | n << 5 | d); break; }
            case 24: {                                                                                                    // X18 = a base, changed
                const uint32_t at = pick();
                switch (random(6)) {
                case 0: p.push_back(0x8b000000 | m << 16 | at << 5 | 18); break;                                          // ADD X18, at, Xm: anywhere
                case 1: p.push_back((random(2) ? 0x91400000 : 0xd1400000) | random(4096) << 10 | at << 5 | 18); break;    // ADD/SUB #, LSL #12: to 16 MiB
                default: p.push_back((random(2) ? 0x91000000 : 0xd1000000) | random(random(2) ? 64 : 4096) << 10 | at << 5 | 18); break;
                }
                break;
            }
            case 25: {                                                                                                    // LDUR/STUR, pre- and post-index
                static constexpr uint32_t kinds[] = {0xf8400000, 0xf8000000, 0x38400000, 0x78000000, 0x3cc00000, 0x3c800000};
                const uint32_t mode = random(4);  // (0, 2: no write-back)
                p.push_back(kinds[random(6)] | random(512) << 12 | (mode == 1 ? 1u << 10 : mode == 3 ? 3u << 10 : 0) | (mode & 1 ? 18 : pick()) << 5 | d);
                break;
            }
            case 26: for (unsigned i = 0, at = pick(); i < 2 + random(5); ++i)                                            // several from one base
                         p.push_back((random(2) ? 0xf9400000u : 0xf9000000u) | random(64) << 10 | at << 5 | random(16));
                     break;
            default: {
                const bool back = random(4) == 0 && p.size() > 50;
                if (back) {
                    loops.push_back(unsigned(p.size()));
                    p.push_back(0xd1000673u);                                              // SUB X19, X19, #1
                    p.push_back(0xb4000013u | distance(size, 19) << 5);                    // CBZ X19, end
                }
                const int64_t to = back ? int64_t(p.size()) - 2 - random(40) : std::min<int64_t>(size, p.size() + 1 + random(random(3) ? 6 : 60));
                if (!back) forward.emplace_back(unsigned(p.size()), unsigned(to));
                switch (random(5)) {
                case 0: case 1: p.push_back(0x54000000u | distance(to, 19) << 5 | random(14)); break;                                     // B.cond
                case 2: p.push_back(0x34000000u | sf | random(2) << 24 | distance(to, 19) << 5 | n); break;                          // CBZ/CBNZ
                case 3: { const uint32_t bit = random(2) ? random(3) : random(64);
                    p.push_back(0x36000000u | (bit >> 5) << 31 | random(2) << 24 | (bit & 31) << 19 | distance(to, 14) << 5 | n); break; } // TBZ/TBNZ
                default: p.push_back(0x14000000u | distance(to, 26)); break;                                          // B
                }
            }
            }
        }
        for (const auto [at, to] : forward)
            for (const unsigned loop : loops)
                if (to == loop + 1 || to == loop + 2) p[at] -= (to - loop) << ((p[at] & 0x7c000000u) == 0x14000000u ? 0 : 5);
        p.resize(size);
        p.push_back(0xd4000001u); p.push_back(0xd4000001u);  // end: SVC
        for (unsigned f = 0; f < 4; ++f) {  // functions
            p.push_back(0x91000400u | f << 5 | (f + 1)); p.push_back(0xf100001fu | f << 10 | (f + 1) << 5); p.push_back(0xd65f03c0u);
        }
        return p;
    };
    struct State {
        std::array<uint64_t, 31> regs;
        uint64_t pc;
        uint32_t flags;
        uint32_t fpsr;
        std::array<A64::Vector, 32> vectors;
        std::vector<uint8_t> memory;
        bool operator==(const State&) const = default;
    };
    // The window between its guards, all without access but the arena; the slow path has a view of its own (and a page past its end).
    const int file = memfd_create("eden-code-shape", MFD_CLOEXEC);
    require(file >= 0 && ftruncate(file, arena_size + 4096) == 0);
    auto* const view = static_cast<uint8_t*>(mmap(nullptr, arena_size + 4096, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0));
    auto* const reserved = static_cast<uint8_t*>(mmap(nullptr, guard_low + outside + guard_high, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    require(view != MAP_FAILED && reserved != MAP_FAILED);
    auto* const arena = reserved + guard_low;
    require(mmap(arena, arena_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, file, 0) == arena);
    constexpr uint64_t table_size = (outside >> 12) * sizeof(void*);
    std::vector<void**> tables;
    std::vector<uint32_t> program;
    // (stores at side exits, the cold pieces, the exits and ADD, r14 and r15, folding, one check, both, all; at most some 60 JITs at a time: callback.cpp)
    static constexpr unsigned choices[8] = {256, 1 + 128, 2 + 4 + 256, 8 + 16, 8 + 32, 8 + 64, 1 + 8 + 32 + 64 + 256, 511};
    constexpr unsigned variants = 1 + 8 * 3;
    std::vector<std::unique_ptr<ExclusiveMonitor>> monitors;
    std::vector<std::unique_ptr<Program>> memories;
    std::vector<std::unique_ptr<A64::Jit>> jits;
    for (unsigned variant = 0; variant < variants; ++variant) {
        monitors.push_back(std::make_unique<ExclusiveMonitor>(1));
        memories.push_back(std::make_unique<Program>());
        memories.back()->program = &program;
        memories.back()->arena = view;
        A64::UserConfig config{};
        config.callbacks = memories.back().get();
        config.enable_cycle_counting = false;
        config.code_cache_size = 16 * 1024 * 1024;
        config.global_monitor = monitors.back().get();
        config.processor_id = 0;
        config.fastmem_pointer = reinterpret_cast<uintptr_t>(arena);
        config.fastmem_address_space_bits = window_bits;
        config.recompile_on_fastmem_failure = true;
        // (each its own table: cores with one table share their blocks)
        auto* const table = static_cast<void**>(mmap(nullptr, table_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
        require(table != MAP_FAILED);
        tables.push_back(table);
        for (uint64_t page = 0; page < 16; ++page)
            table[(unmapped >> 12) + page] = view - unmapped;
        config.page_table = table;
        config.page_table_address_space_bits = window_bits;
        config.silently_mirror_page_table = false;
        config.absolute_offset_page_table = true;
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;
        config.silently_mirror_fastmem = false;
        config.fastmem_exclusive_access = true;
        if (variant != 0) {  // (as arm_dynarmic_64.cpp; variant 0 is dynarmic's defaults)
            const unsigned options = choices[(variant - 1) % 8], level = (variant - 1) / 8;
            config.spill_to_free_gpr = config.scratch_copy_to_free_reg = config.elide_redundant_zext = true;
            config.fold_address_offsets = config.omit_block_frame = config.far_code = config.reuse_host_flags = true;
            config.fast_dispatch_table_bits = 16;
            config.fast_dispatch_set_associative = true;
            config.rsb_size = 32;
            config.halt_check_on_back_edges = config.host_call_return = true;
            config.indirect_branch_cache_bits = level != 0 ? 12 : 0;
            config.superblock_max_exits = level * 4;
            config.superblock_max_insns = 64;
            config.far_code_pieces = (options & 1) != 0;
            config.far_code_all = (options & 128) != 0;
            config.store_at_side_exits = (options & 256) != 0;
            config.fp_memory_in_xmm = config.fp_compare_flags = (options & (32 + 128)) != 0;
            config.direct_conditional_exits = (options & 2) != 0;
            config.short_add_sub = (options & 4) != 0;
            config.fastmem_limit_register = (options & 8) != 0;
            config.centered_state_pointer = (options & 16) != 0;
            config.fastmem_window_guarded = (options & (32 + 64)) != 0;
            config.fold_window_offsets = (options & 32) != 0;
            config.share_window_checks = (options & 64) != 0;
        }
        jits.push_back(std::make_unique<A64::Jit>(config));
        memories.back()->jit = jits.back().get();
    }
    uint64_t halts = 0, runs = 0;
    for (unsigned number = 0; number < programs; ++number) {
        program = generate();
        std::array<uint64_t, 16> start;
        for (auto& value : start) value = random(3) == 0 ? random(4) : random(2) ? ~uint64_t(random(4)) : uint64_t(random(1u << 31)) << random(34);
        std::array<A64::Vector, 32> vectors{};
        for (unsigned i = 0; i < 16; ++i)
            for (auto& half : vectors[i])
                half = random(3) == 0 ? std::bit_cast<uint64_t>(double(int(random(2000)) - 1000) / 8)
                     : random(2) ? uint64_t(std::bit_cast<uint32_t>(float(random(1000)) - 500)) << 32 | std::bit_cast<uint32_t>(float(random(1000)) / 3)
                                 : uint64_t(random(1u << 31)) << random(33);
        State expected{};
        for (unsigned variant = 0; variant < variants; ++variant) {
            auto& jit = *jits[variant];
            auto& memory = *memories[variant];
            // (With the bytes behind the arena: an access of its last byte reaches them on the slow path, and what a run stored there
            // was read by the next one. Program 756: STURH W4, [X20, #-1], then LDR X10 of the window's last byte.)
            for (unsigned i = 0; i < arena_size + 16; ++i) view[i] = uint8_t(i * 7 + number + (i >> 9));
            base = 0x10000 + (uint64_t(number) * variants + variant) * 0x4000;
            jit.Reset(); jit.ClearHalt(~HaltReason{});
            jit.InvalidateCacheRange(base, 0x4000);  // (after Reset, which drops the halt that asks for it)
            for (unsigned i = 0; i < 31; ++i) jit.SetRegister(i, i < 16 ? start[i] : 0);
            jit.SetRegister(19, 3000); for (unsigned i = 0; i < bases.size(); ++i) jit.SetRegister(20 + i, bases[i]);
            jit.SetVectors(vectors);
            jit.SetPC(base);
            memory.done = false;
            std::thread disturber;
            if (disturb) disturber = std::thread([&, at = seed]() mutable {
                while (!memory.done) {
                    at = at * 6364136223846793005ULL + 1442695040888963407ULL;
                    if (disturb > 1) jit.InvalidateCacheRange(base + (at >> 40) % 3000, 4 + (at >> 20) % 64);
                    jit.HaltExecution(HaltReason::UserDefined2);
                    std::this_thread::sleep_for(std::chrono::microseconds(20));
                }
            });
            while (!memory.done) {
                const auto reason = jit.Run();
                if (Has(reason, HaltReason::UserDefined2)) { ++halts; jit.ClearHalt(HaltReason::UserDefined2); }
                ++runs;
            }
            if (disturber.joinable()) disturber.join();
            State state{};
            state.regs = jit.GetRegisters(); state.pc = jit.GetPC() - base; state.regs[30] -= state.regs[30] ? base : 0; state.flags = jit.GetPstate() & 0xf0000000u;
            state.fpsr = jit.GetFpsr() & ~0x10u;  // (not the inexact bit: the JIT's own work between blocks can set it)
            state.vectors = jit.GetVectors();
            state.memory.assign(view, view + arena_size + 16);
            if (variant == 0) { expected = state; continue; }
            if (!(state == expected)) {
                std::fprintf(stderr, "Code shape: program %u variant %u differs: pc %llx/%llx flags %x/%x left %llu/%llu\n", number, variant,
                             (unsigned long long)state.pc, (unsigned long long)expected.pc, state.flags, expected.flags,
                             (unsigned long long)state.regs[19], (unsigned long long)expected.regs[19]);
                for (unsigned i = 0; i < 31; ++i) if (state.regs[i] != expected.regs[i])
                    std::fprintf(stderr, " X%u %llx/%llx\n", i, (unsigned long long)state.regs[i], (unsigned long long)expected.regs[i]);
                for (unsigned i = 0; i < 32; ++i) if (state.vectors[i] != expected.vectors[i])
                    std::fprintf(stderr, " V%u %016llx%016llx/%016llx%016llx\n", i, (unsigned long long)state.vectors[i][1], (unsigned long long)state.vectors[i][0],
                                 (unsigned long long)expected.vectors[i][1], (unsigned long long)expected.vectors[i][0]);
                for (unsigned i = 0; i < state.memory.size(); i += 8) if (std::memcmp(&state.memory[i], &expected.memory[i], 8) != 0) {
                    uint64_t got, want;
                    std::memcpy(&got, &state.memory[i], 8); std::memcpy(&want, &expected.memory[i], 8);
                    std::fprintf(stderr, " [%x] %016llx/%016llx\n", i, (unsigned long long)got, (unsigned long long)want);
                }
                std::fprintf(stderr, " FPSR %x/%x, memory %s\n", state.fpsr, expected.fpsr, state.memory == expected.memory ? "same" : "differs");
                require(false);
            }
        }
    }
    uint64_t fallbacks = 0;
    for (auto& memory : memories) fallbacks += memory->fallbacks;
    require(fallbacks > 0 && (disturb == 0 || halts > 0));
    jits.clear();
    require(munmap(reserved, guard_low + outside + guard_high) == 0 && munmap(view, arena_size + 4096) == 0 && close(file) == 0);
    for (void** const table : tables) require(munmap(table, table_size) == 0);
    std::printf("Code shape PASS: disturb=%u, %u programs, %u variants, %llu runs, %llu halts, %llu slow accesses\n", disturb, programs, variants,
                (unsigned long long)runs, (unsigned long long)halts, (unsigned long long)fallbacks);
}

// The code of scalar and vector floating point (fp_memory_in_xmm, fp_compare_flags, plain_fma; on the console EDEN_JIT_FP_XMM,
// EDEN_JIT_FCMP_FLAGS, EDEN_JIT_FMA_PLAIN): generated programs of loads and stores of every width in the window, where it faults and past
// it, arithmetic, compares with the branches and selects on them, and moves between the register files, on NaNs, infinities,
// denormals and zeros of both signs, must leave the same registers, flags, FPSR and memory with each combination of the first two
// as with none, for every FPCR (flush to zero, default NaN, the rounding modes) and with exact and inexact NaNs. plain_fma may only
// change what its description says: tried alone, on fused multiply-adds, and with the others on ordinary numbers.
static void CheckFloatCode(unsigned programs) {
    static constexpr uint64_t base = 0x10000, mapped = 1 << 20, window_bits = 33, window = 1ull << window_bits, unmapped = 1 << 22, outside = window * 2;
    struct Program : A64::UserCallbacks {
        A64::Jit* jit{};
        const std::vector<uint32_t>* program{};
        uint8_t* arena{};
        bool done = false;
        uint64_t slow = 0;
        std::optional<uint32_t> MemoryReadCode(uint64_t pc) override {
            const uint64_t at = (pc - base) / 4;
            return pc >= base && at < program->size() ? (*program)[at] : 0xd4000001u;
        }
        uint8_t* At(uint64_t address) { ++slow; require((address & (unmapped - 1)) < mapped - 16); return arena + (address & (unmapped - 1)); }
        uint64_t MemoryRead(uint64_t address, std::size_t size) override { uint64_t v = 0; std::memcpy(&v, At(address), size); return v; }
        A64::Vector MemoryRead128(uint64_t address) override { A64::Vector v; std::memcpy(&v, At(address), 16); return v; }
        void MemoryWrite(uint64_t address, uint64_t value, std::size_t size) override { std::memcpy(At(address), &value, size); }
        void MemoryWrite128(uint64_t address, A64::Vector value) override { std::memcpy(At(address), &value, 16); }
        void CallSVC(uint32_t) override { done = true; jit->HaltExecution(); }
        void ExceptionRaised(uint64_t pc, A64::Exception what) override { std::fprintf(stderr, "Float code: exception %d at %08x\n", int(what), (*program)[(pc - base) / 4]); std::abort(); }
        void AddTicks(uint64_t) override { std::abort(); }
        uint64_t GetTicksRemaining() override { std::abort(); }
        uint64_t GetCNTPCT() override { std::abort(); }
    };
    uint64_t seed = 0x7654321;
    const auto random = [&](unsigned n) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        return uint32_t((seed >> 33) % n);
    };
    const auto single = [&](bool ordinary) -> uint32_t {
        static constexpr uint32_t special[] = {0, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc12345, 0x7f800001, 0xffa00000, 0x00800000, 0x80800000, 1, 0x807fffff, 0x7f7fffff};
        return !ordinary && random(3) == 0 ? special[random(std::size(special))] : std::bit_cast<uint32_t>((float(random(4000)) - 2000) / float(1 << random(8)));
    };
    const auto twice = [&](bool ordinary) -> uint64_t {
        static constexpr uint64_t special[] = {0, 1ull << 63, 0x7ffull << 52, 0xfffull << 52, 0x7ff8ull << 48, 0xfff8123400000001, 0x7ff0000000000001, 0xfff4000000000000, 1ull << 52, 1, 0x800fffffffffffff, 0x7fefffffffffffff};
        return !ordinary && random(3) == 0 ? special[random(std::size(special))] : std::bit_cast<uint64_t>((double(random(4000)) - 2000) / double(1 << random(8)));
    };
    // X0-X11: values. X19: steps left. X20: the arena, X21: the same where the window faults, X22: past the window.
    const auto generate = [&](bool ordinary) {
        const unsigned size = 60 + random(240);
        std::vector<uint32_t> p;
        std::vector<std::pair<unsigned, unsigned>> forward;
        std::vector<unsigned> loops;
        const auto distance = [&](int64_t to, unsigned bits) { return uint32_t(to - int64_t(p.size())) & ((1u << bits) - 1); };
        const auto branch = [&](bool on_flags) {
            const bool back = random(6) == 0 && p.size() > 30 && !on_flags;
            if (back) {
                loops.push_back(unsigned(p.size()));
                p.push_back(0xd1000673u);                            // SUB X19, X19, #1
                p.push_back(0xb4000013u | distance(size, 19) << 5);  // CBZ X19, end
            }
            const int64_t to = back ? int64_t(p.size()) - 2 - random(25) : std::min<int64_t>(size, p.size() + 1 + random(8));
            if (!back) forward.emplace_back(unsigned(p.size()), unsigned(to));
            p.push_back(0x54000000u | distance(to, 19) << 5 | random(14));  // B.cond
        };
        while (p.size() < size) {
            const uint32_t d = random(12), n = random(12), m = random(12), a = random(12), wide = random(2), type = wide << 22, at = 20 + (random(6) ? 0 : 1 + random(2));
            switch (random(ordinary ? 17 : 20)) {
            case 0: case 1: {  // LDR/STR S, D, Q, H, B
                static constexpr uint32_t kinds[] = {0xbd400000, 0xbd000000, 0xfd400000, 0xfd000000, 0x3dc00000, 0x3d800000, 0x7d400000, 0x7d000000};
                p.push_back(kinds[random(ordinary ? 4 : 8) & (ordinary ? ~2u | wide << 1 : ~0u)] | random(32) << 10 | at << 5 | d);
                break;
            }
            case 2: case 3: {  // LDP/STP S, D, Q
                const uint32_t opc = ordinary ? 0 : random(3);
                if (random(2)) p.push_back(0x2d400000u | opc << 30 | random(32) << 15 | ((d + 1 + random(10)) % 12) << 10 | at << 5 | d);
                else p.push_back(0x2d000000u | opc << 30 | random(32) << 15 | m << 10 | at << 5 | d);
                break;
            }
            case 4: case 5: case 6: p.push_back(0x1e200800u | type | m << 16 | (ordinary ? (random(2) ? 2 + random(2) : 4 + random(4)) : random(9)) << 12 | n << 5 | d); break;  // FMUL...FNMUL
            case 7: if (!ordinary) p.push_back(0x1f000000u | type | random(2) << 21 | m << 16 | random(2) << 15 | a << 10 | n << 5 | d); break;                                 // FMADD...
            case 8: case 9: case 10: {  // FCMP, FCMPE, with a register or 0, and what reads it
                p.push_back(0x1e202000u | type | (random(3) ? m << 16 : 8) | random(2) << 4 | n << 5);
                for (unsigned i = random(3); i != 0; --i)
                    p.push_back(random(2) ? 0x1e204000u | type | n << 5 | 12 : 0x91000000u | n << 5 | 12);  // (FMOV V12, ADD X12: reads between them)
                const uint32_t cond = random(14) << 12;
                switch (random(6)) {
                case 0: case 1: branch(true); if (random(2)) branch(true); break;
                case 2: case 3: p.push_back(0x1e200c00u | (random(5) ? type : type ^ 1 << 22) | a << 16 | cond | m << 5 | d); break;                 // FCSEL
                case 4: p.push_back(0x1a800000u | random(2) << 31 | random(2) << 30 | a << 16 | cond | random(2) << 10 | m << 5 | d); break;        // CSEL...
                default: p.push_back(0x1e200400u | type | m << 16 | cond | n << 5 | random(2) << 4 | random(16)); break;                           // FCCMP
                }
                if (random(2)) p.push_back(0x1e202000u | type | d << 16 | a << 5);
                break;
            }
            case 11: p.push_back(0x1e204000u | type | random(3) << 15 | n << 5 | d); break;  // FMOV, FABS, FNEG
            case 12: p.push_back((random(2) ? 0x1e270000u : 0x1e260000u) | (ordinary ? 0 : wide * 0x80400000u) | n << 5 | d); break;  // FMOV between the files
            case 13: { static constexpr uint32_t kinds[] = {0x4e20d400, 0x0e20d400, 0x6e20dc00, 0x2e20dc00, 0x0ea0d400, 0x4e60d400, 0x6e60dc00};  // FADD, FMUL, FSUB: 4S, 2S, 2D
                p.push_back(kinds[random(ordinary ? 5 : 7)] | m << 16 | n << 5 | d); break; }
            case 14: branch(false); break;
            case 15: p.push_back(0x4e040400u | random(4) << 19 | n << 5 | d); break;  // DUP Vd.4S, Vn.S[i]
            case 16: p.push_back(0x91000000u | random(64) << 10 | n << 5 | d); break;  // ADD
            case 17: { static constexpr uint32_t kinds[] = {0x4e20cc00, 0x0e20cc00, 0x4e60cc00, 0x4ea0cc00, 0x4e20e400, 0x6e20e400, 0x6ea0e400, 0x0e20e400};  // FMLA, FMLS, FCMEQ, FCMGE, FCMGT
                p.push_back(kinds[random(8)] | m << 16 | n << 5 | d); break; }
            case 18: { static constexpr uint32_t kinds[] = {0x1e22c000, 0x1e624000, 0x1e220000, 0x9e620000, 0x1e380000, 0x9e780000, 0x1e21c000, 0x1e61c000};  // FCVT, SCVTF, FCVTZS, FSQRT
                p.push_back(kinds[random(8)] | n << 5 | d); break; }
            default: { static constexpr uint32_t kinds[] = {0x4e201c00, 0x0ea01c00, 0x2e201c00, 0x6e004000, 0x0e003800, 0x7e30d800, 0x6e20d400};  // AND, ORR .8B, EOR .8B, EXT, ZIP1, FADDP
                const unsigned kind = random(7);
                p.push_back(kinds[kind] | (kind == 5 ? 0 : m << 16) | n << 5 | d); break; }
            }
        }
        for (const auto [from, to] : forward)
            for (const unsigned loop : loops)
                if (to == loop + 1 || to == loop + 2) p[from] -= (to - loop) << 5;
        p.resize(size);
        p.push_back(0xd4000001u); p.push_back(0xd4000001u);
        return p;
    };
    struct State {
        std::array<uint64_t, 31> regs;
        std::array<A64::Vector, 32> vectors;
        uint64_t pc;
        uint32_t flags, fpsr;
        std::array<uint8_t, 2048> memory;
        bool operator==(const State&) const = default;
    };
    // The arena, then nothing: an access there faults and takes the slow path, which has the arena's memory for it.
    constexpr uint64_t guard_low = A64::UserConfig::window_guard_low, reserve = guard_low + window + A64::UserConfig::window_guard_high;
    auto* const reserved = static_cast<uint8_t*>(mmap(nullptr, reserve, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    require(reserved != MAP_FAILED);
    auto* const arena = reserved + guard_low;
    require(mprotect(arena, mapped, PROT_READ | PROT_WRITE) == 0);
    // (every page's entry empty: an access that no longer uses the window takes the slow path from the table)
    constexpr size_t table_size = (window >> 12) * sizeof(void*);
    auto* const table = static_cast<void**>(mmap(nullptr, table_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    require(table != MAP_FAILED);
    std::vector<uint32_t> program;
    // Two references (exact and inexact NaNs) and, for each, the four combinations at three shapes of block; then plain_fma with them.
    constexpr unsigned per = 1 + 4 * 3, variants = 2 * per + 2;
    std::vector<std::unique_ptr<ExclusiveMonitor>> monitors;
    std::vector<std::unique_ptr<Program>> memories;
    std::vector<std::unique_ptr<A64::Jit>> jits;
    for (unsigned variant = 0; variant < variants; ++variant) {
        monitors.push_back(std::make_unique<ExclusiveMonitor>(1));
        memories.push_back(std::make_unique<Program>());
        memories.back()->program = &program;
        memories.back()->arena = arena;
        const bool fma = variant >= 2 * per, inexact = fma || variant >= per;
        const unsigned number = fma ? 4 + (variant - 2 * per) * 4 : variant % per;
        A64::UserConfig config{};
        config.callbacks = memories.back().get();
        config.enable_cycle_counting = false;
        config.code_cache_size = 16 * 1024 * 1024;
        config.global_monitor = monitors.back().get();
        config.processor_id = 0;
        config.fastmem_pointer = reinterpret_cast<uintptr_t>(arena);
        config.fastmem_address_space_bits = window_bits;
        config.page_table = table;
        config.page_table_address_space_bits = window_bits;
        config.silently_mirror_page_table = false;
        config.absolute_offset_page_table = true;
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;
        config.silently_mirror_fastmem = false;
        if (inexact) {
            config.unsafe_optimizations = true;
            config.optimizations |= OptimizationFlag::Unsafe_InaccurateNaN;
        }
        config.reuse_host_flags = config.omit_block_frame = config.elide_redundant_zext = config.spill_to_free_gpr = config.scratch_copy_to_free_reg = true;
        config.far_code = true;
        if (number != 0) {
            const unsigned options = (number - 1) % 4, level = (number - 1) / 4;
            config.fp_memory_in_xmm = (options & 1) != 0;
            config.fp_compare_flags = (options & 2) != 0;
            config.halt_check_on_back_edges = config.host_call_return = config.direct_conditional_exits = config.short_add_sub = level != 0;
            config.superblock_max_exits = level * 3;
            config.superblock_max_insns = 64;
            // (with what else changes loads, stores, side exits and the fallbacks of floating-point operations)
            config.far_code_pieces = config.far_code_all = config.store_at_side_exits = level != 0;
            config.fastmem_limit_register = config.centered_state_pointer = config.fastmem_window_guarded = level != 0;
            config.fold_window_offsets = config.share_window_checks = level != 0;
        }
        config.plain_fma = fma;
        jits.push_back(std::make_unique<A64::Jit>(config));
        memories.back()->jit = jits.back().get();
    }
    static constexpr uint32_t modes[] = {0, 1u << 24, 1u << 25, 3u << 24, 1u << 24, 1u << 22, 2u << 22, 1u << 24 | 3u << 22};
    uint64_t runs = 0;
    for (unsigned number = 0; number < programs; ++number) {
        const bool ordinary = number % 4 == 3;
        program = generate(ordinary);
        const uint32_t fpcr = modes[random(std::size(modes))];
        std::array<uint64_t, 12> start;
        for (auto& value : start) value = random(2) ? twice(ordinary) : uint64_t(single(ordinary)) << 32 | single(ordinary);
        std::array<A64::Vector, 32> vectors{};
        for (unsigned i = 0; i < 12; ++i)
            for (auto& half : vectors[i]) half = !ordinary && random(2) ? twice(false) : uint64_t(single(ordinary)) << 32 | single(ordinary);
        std::array<uint32_t, 512> words;
        for (auto& word : words) word = single(ordinary);
        const auto run = [&](unsigned variant) {
            auto& jit = *jits[variant];
            auto& memory = *memories[variant];
            std::memcpy(arena, words.data(), sizeof words);
            jit.Reset(); jit.ClearHalt(~HaltReason{});
            jit.InvalidateCacheRange(base, 0x10000);
            for (unsigned i = 0; i < 31; ++i) jit.SetRegister(i, i < 12 ? start[i] : 0);
            jit.SetRegister(19, 60); jit.SetRegister(20, 0); jit.SetRegister(21, unmapped); jit.SetRegister(22, outside);
            jit.SetVectors(vectors);
            jit.SetFpcr(fpcr); jit.SetFpsr(0);
            jit.SetPC(base);
            memory.done = false;
            while (!memory.done) { jit.Run(); ++runs; }
            State state{};
            state.regs = jit.GetRegisters(); state.vectors = jit.GetVectors(); state.pc = jit.GetPC();
            state.flags = jit.GetPstate() & 0xf0000000u; state.fpsr = jit.GetFpsr() & ~0x10u;  // (not "inexact": the JIT looks blocks up with the guest's MXCSR, and a table that grows then sets it)
            std::memcpy(state.memory.data(), arena, state.memory.size());
            return state;
        };
        State expected{};
        for (unsigned variant = 0; variant < variants; ++variant) {
            const bool fma = variant >= 2 * per;
            if (fma && !ordinary) continue;
            State state = run(variant);
            if (variant == 0 || variant == per) { expected = state; continue; }
            if (state == expected) continue;
            // Leave out every instruction that the difference does not need.
            for (bool shorter = true; shorter;) {
                shorter = false;
                for (unsigned i = 0; i + 2 < program.size(); ++i) {
                    const uint32_t word = std::exchange(program[i], 0xd503201fu);
                    if (word == 0xd503201fu) continue;
                    if (word == 0xd1000673u || (word & 0x7f00001fu) == 0x34000013u ||  // (the steps left)
                        run(variant) == run(variant < per ? 0 : per)) program[i] = word;
                    else shorter = true;
                }
            }
            expected = run(variant < per ? 0 : per);
            state = run(variant);
            std::fprintf(stderr, "Float code: program %u variant %u fpcr %x differs: pc %llx/%llx flags %x/%x fpsr %x/%x memory %s\n", number, variant, fpcr, (unsigned long long)state.pc,
                         (unsigned long long)expected.pc, state.flags, expected.flags, state.fpsr, expected.fpsr, state.memory == expected.memory ? "same" : "differs");
            for (unsigned i = 0; i < 31; ++i) if (state.regs[i] != expected.regs[i])
                std::fprintf(stderr, " X%u %llx/%llx\n", i, (unsigned long long)state.regs[i], (unsigned long long)expected.regs[i]);
            for (unsigned i = 0; i < 32; ++i) if (state.vectors[i] != expected.vectors[i])
                std::fprintf(stderr, " V%u %016llx%016llx/%016llx%016llx\n", i, (unsigned long long)state.vectors[i][1], (unsigned long long)state.vectors[i][0],
                             (unsigned long long)expected.vectors[i][1], (unsigned long long)expected.vectors[i][0]);
            for (unsigned i = 0; i < state.memory.size(); ++i) if (state.memory[i] != expected.memory[i]) std::fprintf(stderr, " [%x] %02x/%02x", i, state.memory[i], expected.memory[i]);
            for (const uint32_t word : program) std::fprintf(stderr, "%08x ", word);
            std::fprintf(stderr, "\n");
            require(false);
        }
    }
    uint64_t slow = 0;
    for (auto& memory : memories) slow += memory->slow;
    require(slow > 0);
    // Fused multiply-adds alone: the reference is the exact one.
    uint64_t same = 0, nans = 0, smallest = 0;
    for (unsigned number = 0; number < programs * 20; ++number) {
        const unsigned kind = random(8);
        const bool vector = kind >= 4, wide = random(2) != 0;
        const uint32_t fpcr = modes[random(std::size(modes))];
        program = {vector ? (kind & 1 ? 0x4ea2cc20u : 0x4e22cc20u) | uint32_t(wide) << 22 : 0x1f020020u | uint32_t(wide) << 22 | (kind & 1) << 21 | (kind & 2) << 14, 0xd4000001u};
        std::array<A64::Vector, 32> vectors{};
        for (unsigned i = 0; i < 3; ++i)
            for (auto& half : vectors[i]) {
                half = wide ? twice(false) : uint64_t(single(false)) << 32 | single(false);
                if (random(4) == 0 && i != 0)  // (products next to the smallest normal number)
                    half = wide ? uint64_t(0x1ff + random(3)) << 52 | (random(2) ? (1ull << 52) - 1 - random(3) : random(3)) : (0x20000000u + (random(3) << 23)) | (random(2) ? 0x7fffffu - random(3) : random(3));
            }
        if (random(3) == 0) vectors[0] = {};
        if (!vector) vectors[0] = {vectors[0][0], 0};
        std::array<A64::Vector, 2> result{};
        for (unsigned i = 0; i < 2; ++i) {
            const unsigned variant = i == 0 ? 0 : 2 * per;
            auto& jit = *jits[variant];
            jit.Reset(); jit.ClearHalt(~HaltReason{});
            jit.InvalidateCacheRange(base, 0x1000);
            jit.SetVectors(vectors);
            jit.SetFpcr(fpcr); jit.SetPC(base);
            memories[variant]->done = false;
            while (!memories[variant]->done) jit.Run();
            result[i] = jit.GetVectors()[0];
        }
        if (!vector && (kind & 2)) { /* (FMSUB, FNMSUB: the addend is V0 too) */ }
        const unsigned lanes = wide ? 2 : 4;
        for (unsigned lane = 0; lane < lanes; ++lane) {
            const auto get = [&](const A64::Vector& v) { return wide ? v[lane] : (v[lane / 2] >> (lane % 2 * 32)) & 0xffffffffu; };
            const uint64_t exact = get(result[0]), plain = get(result[1]), sign = wide ? 1ull << 63 : 1ull << 31, infinity = wide ? 0x7ffull << 52 : 0x7f800000, tiny = wide ? 1ull << 52 : 0x00800000;
            if (exact == plain) ++same;
            else if ((exact & ~sign) > infinity && (plain & ~sign) > infinity && (fpcr >> 25 & 1) == 0) ++nans;
            else if ((fpcr >> 24 & 1) != 0 && (plain & ~sign) == tiny && (exact & ~sign) == 0 && (plain & sign) == (exact & sign)) ++smallest;
            else {
                std::fprintf(stderr, "Float code: %08x fpcr %x lane %u: %llx, exactly %llx\n", program[0], fpcr, lane, (unsigned long long)plain, (unsigned long long)exact);
                require(false);
            }
        }
    }
    require(nans > 0 && smallest > 0);
    jits.clear();
    require(munmap(reserved, reserve) == 0 && munmap(table, table_size) == 0);
    std::printf("Float code PASS: %u programs, %u variants, %llu runs, %llu slow accesses; fused multiply-adds alone: %llu results the same, %llu NaNs of another kind, "
                "%llu smallest normal numbers for zero\n", programs, variants, (unsigned long long)runs, (unsigned long long)slow, (unsigned long long)same,
                (unsigned long long)nans, (unsigned long long)smallest);
}

// A saved block list: the locations one session published, compiled before the next session's
// cores start, leave those cores (almost) nothing to compile, and the same results.
static void CheckBlockList() {
    struct ListProgram : Memory<false> {
        const std::vector<uint32_t>* program{};
        std::optional<uint32_t> MemoryReadCode(uint64_t pc) override {
            if (pc < 0x1000 || (pc - 0x1000) % 4 != 0 || (pc - 0x1000) / 4 >= program->size()) return std::nullopt;
            return (*program)[(pc - 0x1000) / 4];
        }
    };
    constexpr unsigned blocks = 4096, cores = 4;
    constexpr uint64_t base = 0x1000, end = base + blocks * 16, steps = 60000;
    const auto next = [](unsigned i) { return (i * 3571u + 7u) % blocks; };
    std::vector<uint32_t> program;
    for (unsigned i = 0; i < blocks; ++i) {
        const uint64_t pc = base + uint64_t(i) * 16;
        program.push_back(0x91000021u | ((i & 0xfffu) << 10));                                // ADD X1, X1, #i
        program.push_back(0xf1000442u);                                                       // SUBS X2, X2, #1
        program.push_back(0x54000000u | uint32_t((((end - (pc + 8)) / 4) & 0x7ffff) << 5));   // B.EQ end
        program.push_back(0x14000000u | uint32_t((((base + uint64_t(next(i)) * 16) - (pc + 12)) / 4) & 0x3ffffff));
    }
    program.push_back(0xd4000001u);  // end: SVC #0
    const auto expected = [&](unsigned i) {
        uint64_t sum = 0;
        for (uint64_t left = steps;; i = next(i)) {
            sum += i & 0xfff;
            if (--left == 0) return sum;
        }
    };
    const bool previous = eden_jit_shared;
    std::vector<unsigned long long> list;
    unsigned long long cold = 0, warm = 0, ahead = 0;
    for (unsigned session = 0; session < 2; ++session) {
        eden_jit_shared = true;
        std::vector<void*> pages(1 << 12);
        ExclusiveMonitor monitor{cores};
        std::vector<ListProgram> memories(cores);
        std::vector<std::unique_ptr<A64::Jit>> jits;
        for (unsigned core = 0; core < cores; ++core) {
            memories[core].program = &program;
            auto config = TableConfig(memories[core], pages.data());
            config.global_monitor = &monitor;
            config.processor_id = core;
            config.code_cache_size = 16 * 1024 * 1024;
            jits.push_back(std::make_unique<A64::Jit>(config));
            memories[core].jit = jits.back().get();
        }
        eden_jit_shared = previous;
        void* const handle = eden_jit_list_open();
        require(handle != nullptr);
        if (session == 1) {
            // What the first session saved, compiled before any core runs; an address without code
            // and a second request for the same block are harmless.
            for (const unsigned long long location : list)
                if (eden_jit_precompile(handle, location) == 1) ++ahead;
            require(ahead == list.size());
            require(eden_jit_precompile(handle, list.front()) == 0);
            require(eden_jit_precompile(handle, 0x10) >= 0);
        }
        shared_check_compiles = 0;
        for (unsigned core = 0; core < cores; ++core) {
            auto& jit = *jits[core];
            jit.Reset(); jit.ClearHalt(~HaltReason{});
            jit.SetPC(base + uint64_t((core * 1021) % blocks) * 16);
            jit.SetRegister(1, 0);
            jit.SetRegister(2, steps);
        }
        std::vector<std::thread> threads;
        for (unsigned core = 0; core < cores; ++core) threads.emplace_back([&, core] {
            while (!Has(jits[core]->Run(), HaltReason::UserDefined1)) {}
        });
        for (auto& thread : threads) thread.join();
        for (unsigned core = 0; core < cores; ++core)
            require(jits[core]->GetRegister(1) == expected((core * 1021) % blocks));
        (session == 0 ? cold : warm) = shared_check_compiles.load();
        if (session == 0) {
            list.resize(eden_jit_history(handle, nullptr, 0));
            require(!list.empty() && eden_jit_history(handle, list.data(), list.size()) == list.size());
        }
        // The handle outlives the JITs: with them gone, precompiling says stop.
        jits.clear();
        require(eden_jit_precompile(handle, base) == -1);
        eden_jit_list_close(handle);
    }
    require(cold >= blocks && warm * 20 < cold);
    std::printf("Block list PASS: %zu locations saved, %llu compiled ahead, the cores compiled %llu blocks instead of "
                "%llu\n", list.size(), ahead, warm, cold);
}

// The block list's file: offsets from where the code starts, only inside the game's own modules,
// the session's blocks before earlier ones, one build per list, nothing from a damaged file.
static void CheckBlockListFile() {
    using namespace Eden::JitList;
    const Value start = 0x8055c000, image = 0x100000, mode = Value{0x21} << 56;
    const std::vector<Value> session{
        mode | (start + 0x40), start + 0x80, start + 0x40,  // the same address in two modes is two blocks
        mode | (start + 0x40),                              // a repeat
        kSingleStep | (start + 0xc0),                       // single-step blocks are not kept
        start - 4, start + image, start + image + 0x1000,   // outside the game's own modules
    };
    const std::vector<Value> earlier{mode | 0x40, 0x200, image + 8};  // a repeat, a new one, one outside
    const std::vector<Value> entries = Encode(session, start, image, earlier);
    require((entries == std::vector<Value>{mode | 0x40, 0x80, 0x40, 0x200}));
    // The next session's code is somewhere else.
    const Value moved = 0x80550000;
    require(Decode(entries[0], moved) == (mode | (moved + 0x40)) && Decode(entries[3], moved) == moved + 0x200);
    char folder[] = "/tmp/eden-block-list-XXXXXX";
    require(mkdtemp(folder) != nullptr);
    const std::string path = std::string(folder) + "/0100000000000000.blocks";
    BuildId build{}, other{};
    build[0] = 7;
    other[0] = 8;
    require(Load(path, build).empty());
    require(Save(path, build, entries) && Load(path, build) == entries);
    require(Load(path, other).empty());
    require(truncate(path.c_str(), 4 + 32 + 8 + 8 * 3) == 0 && Load(path, build).empty());
    require(Save(path, build, entries) && Load(path, build) == entries);  // replaced whole
    std::remove(path.c_str());
    rmdir(folder);
    std::puts("Block list file PASS: offsets, own modules only, session first, one build, damaged file ignored");
}

// The burst list's choice (EDEN_JIT_LIST_BURST): which part of the history is kept, and when it is saved.
static void CheckBurstRanges() {
    using Eden::JitList::BurstRanges;
    const auto is = [](const BurstRanges& ranges, std::vector<std::pair<std::size_t, std::size_t>> want) {
        require(ranges.Ranges().size() == want.size());
        for (std::size_t i = 0; i < want.size(); ++i)
            require(ranges.Ranges()[i].first == want[i].first && ranges.Ranges()[i].last == want[i].second);
    };
    BurstRanges ranges(8000, 100000);
    require(!ranges.Step(500000));  // what was there before is no burst
    require(!ranges.Step(501999));  // 1,999 in a step: under a fourth of the rate
    is(ranges, {});
    require(!ranges.Step(530000));  // a burst, with the step before it
    require(!ranges.Step(530100));  // a quiet step within it
    require(!ranges.Step(563000));
    is(ranges, {{500000, 563000}});
    for (unsigned i = 0; i < 11; ++i) require(!ranges.Step(563000));
    require(ranges.Unsaved() && ranges.Step(563010) && !ranges.Unsaved());  // 3 s later, once
    for (unsigned i = 0; i < 40; ++i) require(!ranges.Step(563010));
    require(!ranges.Step(613010));  // a second burst: the oldest blocks beyond the most kept go
    is(ranges, {{513000, 563000}, {563010, 613010}});
    require(!ranges.Step(613010) && !ranges.Step(613010) && !ranges.Step(733010));
    is(ranges, {{633010, 733010}});
    std::puts("Burst list PASS: bursts found with the step before them, saved once 3 s later, the newest blocks kept");
}

// Dispatcher lookups of three hot loops (100k iterations each) once their blocks exist: a
// conditional branch to itself (block link), a call and return (return stack buffer) and an
// indirect branch (fast dispatch). Linked code needs only a handful of lookups per loop.
static void CheckLinks() {
    struct LoopProgram : Memory<false> {
        std::map<uint64_t, uint32_t> code;
        std::optional<uint32_t> MemoryReadCode(uint64_t pc) override {
            const auto it = code.find(pc);
            require(it != code.end());
            return it->second;
        }
    };
    const std::map<uint64_t, uint32_t> programs[] = {
        {{0x1000, 0xf1000442u}, {0x1004, 0x54ffffe1u}, {0x1008, 0xd4000001u}},             // SUBS; B.NE; SVC
        {{0x1000, 0x94000400u}, {0x1004, 0xf1000442u}, {0x1008, 0x54ffffc1u},               // BL f; SUBS; B.NE
         {0x100c, 0xd4000001u}, {0x2000, 0xd65f03c0u}},                                    // SVC; f: RET
        {{0x1000, 0xf1000442u}, {0x1004, 0x54000060u}, {0x1008, 0xd2820003u},               // SUBS; B.EQ end; MOVZ X3
         {0x100c, 0xd61f0060u}, {0x1010, 0xd4000001u}},                                    // BR X3; end: SVC
    };
    const char* names[] = {"block link", "call/return", "indirect branch"};
    std::vector<void*> pages(1 << 12);
    for (unsigned k = 0; k < 3; ++k) {
        LoopProgram memory;
        memory.code = programs[k];
        auto config = TableConfig(memory, pages.data());
        config.processor_id = 0;
        A64::Jit jit{config};
        memory.jit = &jit;
        unsigned long long before[8]{}, after[8]{};
        eden_jit_path_counters(0, before);
        jit.SetPC(0x1000);
        jit.SetRegister(2, 100000);
        while (!Has(jit.Run(), HaltReason::UserDefined1)) {}
        require(jit.GetRegister(2) == 0);
        eden_jit_path_counters(0, after);
        std::printf("LINK_CHECK %s: runs=%llu thunks=%llu lookups=%llu hits=%llu\n", names[k], after[0] - before[0],
                    after[1] - before[1], after[2] - before[2], after[3] - before[3]);
        require(after[1] - before[1] < 16);  // a lookup per iteration means an unlinked path
    }
    std::puts("Linked loops PASS: block link, call/return and indirect branch without per-iteration lookups");
}

// Eden's large tables (src/memory_pages.cpp): zero wherever nothing was written, memory only for
// the 2 MiB slots that were, and a fault for a write that was not announced.
static void CheckSparseTables() {
    constexpr std::size_t slot = std::size_t{2} << 20;
    std::size_t span0 = 0, held0 = 0, span = 0, held = 0;
    Common::SparseUsage(&span0, &held0);
    {
        // A 39-bit address space in 4 KiB pages: 1 GiB of 8-byte entries.
        constexpr std::size_t entries = std::size_t{1} << 27;
        Common::SparseLargeVector<std::uint64_t> table(entries);
        Common::SparseUsage(&span, &held);
        require(span - span0 == entries * 8 && held == held0);
        // Reads anywhere see zero and take nothing: the JIT reads the table for any guest address.
        std::uint64_t seen = 0;
        for (std::size_t index = 0; index < entries; index += 509) seen |= table.data()[index];
        require(seen == 0 && table[0] == 0 && table[entries - 1] == 0);
        Common::SparseUsage(&span, &held);
        require(held == held0);
        // A write that was not announced must fault, as it would on the console.
        const pid_t child = fork();
        require(child >= 0);
        if (child == 0) {
            table.GetUnchecked(entries / 4) = 1;
            _exit(0);
        }
        int status = 0;
        require(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
        // A written entry reads back, its slot is the only memory taken, its neighbours stay zero.
        table.Set(entries / 2 + 5, 0x1122334455667788ull);
        require(table[entries / 2 + 5] == 0x1122334455667788ull && table[entries / 2 + 4] == 0 &&
                table[entries / 2 - 1] == 0);
        Common::SparseUsage(&span, &held);
        require(held - held0 == slot);
        // A region across a slot boundary takes both slots; announcing it again takes nothing.
        const std::size_t boundary = slot / 8 * 7;
        for (int pass = 0; pass < 2; ++pass) {
            table.CommitRegion(boundary - 10, boundary + 10);
            for (std::size_t index = boundary - 10; index < boundary + 10; ++index) table.GetUnchecked(index) = index;
        }
        Common::SparseUsage(&span, &held);
        require(held - held0 == 3 * slot);
        for (std::size_t index = boundary - 10; index < boundary + 10; ++index) require(table[index] == index);
        // Threads announcing and writing pages of the same few slots at once.
        std::vector<std::thread> threads;
        const std::size_t shared = slot / 8 * 20;
        for (unsigned thread = 0; thread < 6; ++thread)
            threads.emplace_back([&table, shared, thread] {
                for (std::size_t i = 0; i < 40000; ++i) {
                    const std::size_t index = shared + i * 13 + thread;
                    if (index % 6 == thread) table.GetAndFault(index) = index * 3 + 1;
                }
            });
        for (auto& thread : threads) thread.join();
        for (unsigned thread = 0; thread < 6; ++thread)
            for (std::size_t i = 0; i < 40000; ++i) {
                const std::size_t index = shared + i * 13 + thread;
                if (index % 6 == thread) require(table[index] == index * 3 + 1);
            }
        Common::SparseUsage(&span, &held);
        require(held - held0 == 5 * slot); // entries [shared, shared + 520006): two more slots
        // An unmap zeroes what was written and nothing else. Upstream decides by the page of entry
        // start / 8: here that page is written and the range itself never was (it must not be
        // touched), then the other way round (it must be zeroed from its first entry).
        table.ZeroRegion(boundary * 8 + 3, boundary * 8 + 100);
        Common::SparseUsage(&span, &held);
        require(held - held0 == 5 * slot && table[boundary * 8 + 3] == 0);
        table.ZeroRegion(boundary - 7, boundary + 5);
        require(table[boundary - 8] == boundary - 8 && table[boundary + 5] == boundary + 5);
        for (std::size_t index = boundary - 7; index < boundary + 5; ++index) require(table[index] == 0);
        // The same vector emptied and taken again starts from zero.
        table.ResizeAndClear(entries / 2);
        require(table[boundary] == 0 && table[shared + 13] == 0);
        Common::SparseUsage(&span, &held);
        require(span - span0 == entries * 4 && held == held0);
    }
    Common::SparseUsage(&span, &held);
    require(span == span0 && held == held0);
    std::puts("Sparse tables PASS: zero until written, 2 MiB per slot written, a fault for an unannounced write, "
              "six threads on shared slots, an unmap that touches only what was written");
}

// A JIT code cache that takes its memory as it fills (src/memory_pages.cpp, "A range that
// fills"): address space alone when it is made, then memory behind both views for what the JIT
// asks for and no more than a step over it (2 MiB; 16 MiB with EDEN_JIT_LAZY_CACHE=0), the same
// bytes through the view that is written and the one that runs, a fault past the memory and for
// a write to the view that runs, and all of it given back.
namespace Common {
void* ReserveCodeRange(std::size_t, void** executable) noexcept;
bool CommitCodeRange(const void* executable, std::size_t bytes) noexcept;
bool FreeCodeRange(void* executable) noexcept;
void CodeRangeUsage(std::size_t* reserved, std::size_t* committed) noexcept;
}
static void CheckCodeRanges() {
    const char* const lazy = std::getenv("EDEN_JIT_LAZY_CACHE");
    constexpr std::size_t MiB = std::size_t{1} << 20, size = 320 * MiB;
    const std::size_t step = (lazy != nullptr && lazy[0] == '0' ? 16 : 2) * MiB;
    std::size_t span0 = 0, held0 = 0, span = 0, held = 0;
    Common::CodeRangeUsage(&span0, &held0);
    const auto faults = [](std::uint8_t* at) {
        const pid_t child = fork();
        require(child >= 0);
        if (child == 0) {
            *static_cast<volatile std::uint8_t*>(at) = 1;
            _exit(0);
        }
        int status = 0;
        return waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV;
    };
    // A cache below 32 MiB, or one that is no whole number of steps, is left to be taken whole.
    void* executable = nullptr;
    require(Common::ReserveCodeRange(16 * MiB, &executable) == nullptr &&
            Common::ReserveCodeRange(33 * MiB, &executable) == nullptr);
    // Two caches the size of a second-generation title's take no memory when they are made.
    void* executables[2]{};
    std::uint8_t* writables[2]{};
    for (int i = 0; i < 2; ++i) {
        writables[i] = static_cast<std::uint8_t*>(Common::ReserveCodeRange(size, &executables[i]));
        require(writables[i] != nullptr && executables[i] != nullptr && writables[i] != executables[i]);
    }
    Common::CodeRangeUsage(&span, &held);
    require(span - span0 == 2 * size && held == held0);
    std::uint8_t* const writable = writables[0];
    auto* const code = static_cast<std::uint8_t*>(executables[0]);
    require(faults(writable));
    // The first byte asked for brings one step, and asking again brings nothing.
    for (int pass = 0; pass < 2; ++pass) require(Common::CommitCodeRange(code, 1));
    Common::CodeRangeUsage(&span, &held);
    require(held - held0 == step);
    // What is written through one view runs from the other, which cannot be written.
    writable[64] = 0xc3; // ret
    require(code[64] == 0xc3 && faults(code + 64));
    reinterpret_cast<void (*)()>(code + 64)();
    // The JIT asks before every block for 1 MiB past where it writes: the memory follows it.
    for (std::size_t at = 0; at < 40 * MiB; at += 300 * 1024) {
        require(Common::CommitCodeRange(code, at + MiB));
        writable[at + MiB - 1] = static_cast<std::uint8_t>(at >> 12);
        require(code[at + MiB - 1] == static_cast<std::uint8_t>(at >> 12));
        Common::CodeRangeUsage(&span, &held);
        require(held - held0 == (at + MiB + step - 1) / step * step);
    }
    require(faults(writable + (held - held0)) && code[64] == 0xc3);
    // The other cache has only what it asked for, and a range that is no cache has nothing to do.
    require(Common::CommitCodeRange(executables[1], step + 1) && faults(writables[1] + 2 * step));
    writables[1][step] = 7;
    require(static_cast<const std::uint8_t*>(executables[1])[step] == 7);
    require(Common::CommitCodeRange(&span, 1) && !Common::FreeCodeRange(&span));
    // More than the cache is all of it.
    require(Common::CommitCodeRange(code, size + MiB));
    Common::CodeRangeUsage(&span, &held);
    require(held - held0 == size + 2 * step);
    writable[size - 1] = 9;
    require(code[size - 1] == 9);
    for (void* const view : executables) require(Common::FreeCodeRange(view) && !Common::FreeCodeRange(view));
    Common::CodeRangeUsage(&span, &held);
    require(span == span0 && held == held0);
    std::printf("Code ranges PASS: two caches of 320 MiB, memory in %zu MiB steps as the JIT asks, one memory behind "
                "both views, faults past it and for a write where code runs, all given back\n", step / MiB);
}

// The JIT's direct page table (headless/jit-page-table.cmake). Every PageEntryData write keeps a
// page's direct value equal to the entry's pointer, 0 when marked or empty; a first write in an
// untouched part of the table commits the mirror too (the mirror store would fault otherwise);
// an A64 JIT given the direct table loads and stores through it and calls back for a page that
// is marked, cleared or out of range.
static void CheckDirectPageTable(uint8_t* backing) {
    using Common::PageType;
    Common::PageTable table;
    table.Resize(39, 12);
    require(Common::PageTable::DirectTables() && table.DirectTable() != nullptr);
    const auto* direct = static_cast<const volatile uint64_t*>(table.DirectTable());
    const std::size_t mirror = table.entries.mirror_index;
    unsigned cases = 0;
    const uint64_t near = 0x100000, far = (uint64_t{1} << 38) + 0x5000;
    const auto pointer = [&](uint64_t vaddr) { return reinterpret_cast<uintptr_t>(backing) - vaddr; };
    for (uint64_t vaddr : {near, far}) {
        const std::size_t page = vaddr >> 12;
        table.entries.CommitRegion(page, page + 1);
        auto& entry = table.entries.GetUnchecked(page);
        entry.Store(false, PageType::Memory, 5, pointer(vaddr));
        require(entry.Pointer() == pointer(vaddr) && direct[page] == pointer(vaddr));
        entry.MarkRasterizerCached();
        require(entry.Pointer() == 0 && direct[page] == 0);
        entry.Store(false, PageType::Memory, 5, entry.Pointer(true));
        require(direct[page] == pointer(vaddr));
        entry.MarkDebug(pointer(vaddr), 5);
        require(direct[page] == 0);
        entry.Store(false, PageType::Unmapped, 5, 0);
        require(direct[page] == 0 && direct[page - 1] == 0 && direct[page + 1] == 0);
        entry.Store(false, PageType::Memory, 5, pointer(vaddr));
        cases += 5;
    }
    // An unmap (core/memory.cpp) zeroes the direct values, then the entries.
    table.entries.ZeroRegion((near >> 12) + mirror, (near >> 12) + 1 + mirror);
    table.entries.ZeroRegion(near >> 12, (near >> 12) + 1);
    require(direct[near >> 12] == 0 && table.entries[near >> 12].Pointer() == 0 && direct[far >> 12] == pointer(far));
    table.entries.GetUnchecked(near >> 12).Store(false, PageType::Memory, 5, pointer(near));
    ++cases;

    Memory<false> memory;
    A64::UserConfig config{};
    config.callbacks = &memory;
    config.enable_cycle_counting = false;
    config.code_cache_size = 16 * 1024 * 1024;
    config.page_table = static_cast<void**>(table.DirectTable());
    config.page_table_address_space_bits = 39;
    config.silently_mirror_page_table = false;
    config.absolute_offset_page_table = true;
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    A64::Jit jit{config};
    memory.jit = &jit;
    const auto run = [&](bool write, uint64_t vaddr) {
        memory.instruction = write ? 0xf9000001u : 0xf9400001u; // str/ldr x1, [x0]
        memory.address = vaddr;
        memory.reads = memory.writes = 0;
        jit.Reset(); jit.ClearHalt(~HaltReason{}); jit.ClearCache();
        jit.SetPC(0x1000); jit.SetRegister(0, vaddr); jit.SetRegister(1, write ? memory.value[0] : 0);
        require(jit.Run() == HaltReason::UserDefined1);
        ++cases;
        return jit.GetRegister(1);
    };
    for (uint64_t vaddr : {near, far}) {
        auto& entry = table.entries.GetUnchecked(vaddr >> 12);
        const uint64_t stored = 0x0123456789abcdefULL ^ vaddr;
        std::memcpy(backing, &stored, 8);
        require(run(false, vaddr) == stored && memory.reads == 0);
        std::memset(backing, 0, 8);
        run(true, vaddr);
        require(memory.writes == 0 && std::memcmp(backing, &memory.value[0], 8) == 0);
        entry.MarkRasterizerCached();
        require(run(false, vaddr) == memory.value[0] && memory.reads == 1);
        run(true, vaddr);
        require(memory.writes == 1);
        entry.Store(false, PageType::Memory, 5, entry.Pointer(true));
        std::memcpy(backing, &stored, 8);
        require(run(false, vaddr) == stored && memory.reads == 0);
    }
    require(run(false, uint64_t{1} << 39) == memory.value[0] && memory.reads == 1); // out of range
    require(run(false, 0x200000) == memory.value[0] && memory.reads == 1);          // never mapped
    std::memset(backing, 0, 8);
    std::printf("Direct page table PASS: %u cases\n", cases);
}

extern "C" bool eden_page_reuse;  // headless/dynarmic/page_reuse_pass.inc
extern "C" unsigned long long eden_page_reuse_groups, eden_page_reuse_accesses;

// Grouped A64 accesses (headless/dynarmic/page-reuse.cmake) give the same results as one lookup
// per access, with and without the grouping: groups within a page, straddling into a page
// whose host memory is elsewhere, on pages that must take the callback path, and a base
// register advanced by post-indexing. Guest pages map to scattered host pages.
struct ReuseMemory : A64::UserCallbacks {
    static constexpr uint32_t program[] = {
        0xa9400c02u, // ldp x2, x3, [x0]
        0xf9400804u, // ldr x4, [x0, #16]
        0xb9401805u, // ldr w5, [x0, #24]
        0x39407006u, // ldrb w6, [x0, #28]
        0x79403c07u, // ldrh w7, [x0, #30]
        0x3dc00800u, // ldr q0, [x0, #32]
        0xbd403001u, // ldr s1, [x0, #48]
        0xfd401c02u, // ldr d2, [x0, #56]
        0xf9000422u, // str x2, [x1, #8]
        0xf9000823u, // str x3, [x1, #16]
        0xa9019424u, // stp x4, x5, [x1, #24]
        0x3900a026u, // strb w6, [x1, #40]
        0x79005427u, // strh w7, [x1, #42]
        0x3d800c20u, // str q0, [x1, #48]
        0xbd004021u, // str s1, [x1, #64]
        0xfd002422u, // str d2, [x1, #72]
        0xf8408408u, // ldr x8, [x0], #8
        0xf9400409u, // ldr x9, [x0, #8]
        0x9102002au, // add x10, x1, #128
        0xf9000148u, // str x8, [x10]
        0xf9000549u, // str x9, [x10, #8]
        0xd4000001u, // svc #0
    };
    A64::Jit* jit{};
    uint8_t* host{};                 // guest page i lives at host + Slot(i) * 4096
    unsigned reads{}, writes{};
    static uint64_t Slot(uint64_t page) { return (page * 5) % 16; }
    uint8_t* Byte(uint64_t vaddr) const { return host + Slot(vaddr >> 12) * 4096 + (vaddr & 0xfff); }
    template<class T> T Read(uint64_t vaddr) {
        ++reads; T value; uint8_t bytes[sizeof value];
        for (size_t i = 0; i < sizeof value; ++i) bytes[i] = *Byte(vaddr + i);
        std::memcpy(&value, bytes, sizeof value); return value;
    }
    template<class T> void Write(uint64_t vaddr, T value) {
        ++writes; uint8_t bytes[sizeof value]; std::memcpy(bytes, &value, sizeof value);
        for (size_t i = 0; i < sizeof value; ++i) *Byte(vaddr + i) = bytes[i];
    }
    const std::vector<uint32_t>* program_override{};
    std::optional<uint32_t> MemoryReadCode(uint64_t pc) {
        if (program_override) {
            require(pc >= 0x400000 && pc < 0x400000 + 4 * program_override->size() && pc % 4 == 0);
            return (*program_override)[(pc - 0x400000) / 4];
        }
        require(pc >= 0x400000 && pc < 0x400000 + sizeof program && pc % 4 == 0);
        return program[(pc - 0x400000) / 4];
    }
    uint64_t MemoryRead(uint64_t a, std::size_t size) override {
        switch (size) {
        case 1: return Read<uint8_t>(a);
        case 2: return Read<uint16_t>(a);
        case 4: return Read<uint32_t>(a);
        case 8: return Read<uint64_t>(a);
        }
        std::abort();
    }
    A64::Vector MemoryRead128(uint64_t a) { return Read<A64::Vector>(a); }
    void MemoryWrite(uint64_t a, uint64_t v, std::size_t size) override {
        switch (size) {
        case 1: return Write(a, static_cast<uint8_t>(v));
        case 2: return Write(a, static_cast<uint16_t>(v));
        case 4: return Write(a, static_cast<uint32_t>(v));
        case 8: return Write(a, v);
        }
        std::abort();
    }
    void MemoryWrite128(uint64_t a, A64::Vector v) { Write(a, v); }
    bool MemoryWriteExclusive8(uint64_t, uint8_t, uint8_t) { std::abort(); }
    bool MemoryWriteExclusive16(uint64_t, uint16_t, uint16_t) { std::abort(); }
    bool MemoryWriteExclusive32(uint64_t, uint32_t, uint32_t) { std::abort(); }
    bool MemoryWriteExclusive64(uint64_t, uint64_t, uint64_t) { std::abort(); }
    bool MemoryWriteExclusive128(uint64_t, A64::Vector, A64::Vector) { std::abort(); }
    void CallSVC(uint32_t n) { require(n == 0); jit->HaltExecution(); }
    void ExceptionRaised(uint64_t, A64::Exception) { std::abort(); }
    void AddTicks(uint64_t) { std::abort(); }
    uint64_t GetTicksRemaining() { std::abort(); }
    uint64_t GetCNTPCT() { std::abort(); }
};

static void CheckPageReuse() {
    auto* host = static_cast<uint8_t*>(mmap(nullptr, 16 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    require(host != MAP_FAILED);
    std::vector<uint64_t> table(4096);  // 24-bit guest addresses; direct values as in jit-page-table.cmake
    ReuseMemory memory;
    memory.host = host;
    A64::UserConfig config{};
    config.callbacks = &memory;
    config.enable_cycle_counting = false;
    config.code_cache_size = 16 * 1024 * 1024;
    config.page_table = reinterpret_cast<void**>(table.data());
    config.page_table_address_space_bits = 24;
    config.silently_mirror_page_table = false;
    config.absolute_offset_page_table = true;
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    A64::Jit jit{config};
    memory.jit = &jit;
    const auto map = [&](uint64_t page, bool direct) {
        table[page] = direct ? reinterpret_cast<uintptr_t>(memory.Byte(page << 12)) - (page << 12) : 0;
    };
    // The program's effect on dst, computed from src.
    const auto expected = [](const uint8_t* src, uint8_t* dst) {
        std::memcpy(dst + 8, src, 24);
        std::memcpy(dst + 32, src + 24, 4); std::memset(dst + 36, 0, 4);
        dst[40] = src[28];
        std::memcpy(dst + 42, src + 30, 2);
        std::memcpy(dst + 48, src + 32, 16);
        std::memcpy(dst + 64, src + 48, 4);
        std::memcpy(dst + 72, src + 56, 8);
        std::memcpy(dst + 128, src, 8);
        std::memcpy(dst + 136, src + 16, 8);
    };
    unsigned cases = 0;
    const uint64_t groups_before = eden_page_reuse_groups;
    struct Case { uint64_t src, dst; bool src_direct, dst_direct; };
    const Case all[] = {
        {0x2100, 0x4200, true, true},     // within pages
        {0x2fd8, 0x4200, true, true},     // source group straddles into page 3
        {0x2100, 0x4f90, true, true},     // destination group straddles into page 5
        {0x2ffc, 0x4ff4, true, true},     // single accesses cross page boundaries
        {0x2100, 0x4200, false, true},    // source pages take the callback path
        {0x2100, 0x4200, true, false},    // destination pages take the callback path
        {0x2fd8, 0x4f90, false, false},
    };
    for (const Case& c : all) {
        for (bool reuse : {true, false}) {
            for (uint64_t page = 0; page < 16; ++page) map(page, true);
            if (!c.src_direct) { map(c.src >> 12, false); map((c.src >> 12) + 1, false); }
            if (!c.dst_direct) { map(c.dst >> 12, false); map((c.dst >> 12) + 1, false); }
            uint8_t src[64], dst[144], want[144];
            for (unsigned i = 0; i < 64; ++i) src[i] = static_cast<uint8_t>(i * 37 + c.src + (reuse ? 1 : 3));
            for (unsigned i = 0; i < 144; ++i) dst[i] = want[i] = static_cast<uint8_t>(0xa5 ^ i);
            for (unsigned i = 0; i < 64; ++i) *memory.Byte(c.src + i) = src[i];
            for (unsigned i = 0; i < 144; ++i) *memory.Byte(c.dst + i) = dst[i];
            expected(src, want);
            eden_page_reuse = reuse;
            memory.reads = memory.writes = 0;
            jit.Reset(); jit.ClearHalt(~HaltReason{}); jit.ClearCache();
            jit.SetPC(0x400000); jit.SetRegister(0, c.src); jit.SetRegister(1, c.dst);
            require(jit.Run() == HaltReason::UserDefined1);
            for (unsigned i = 0; i < 144; ++i) require(*memory.Byte(c.dst + i) == want[i]);
            require(jit.GetRegister(0) == c.src + 8);
            if (c.src_direct && c.dst_direct && (c.src & 0xfff) <= 0x1000 - 64 && (c.dst & 0xfff) <= 0x1000 - 144)
                require(memory.reads == 0 && memory.writes == 0);
            if (!c.src_direct) require(memory.reads >= 10);
            if (!c.dst_direct) require(memory.writes >= 10);
            ++cases;
        }
    }
    // Random blocks: loads and stores of every size from two bases and a derived one, scaled,
    // unscaled and post-indexed, near page boundaries. Grouped, ungrouped and all-callback runs
    // (the reference) must leave the same memory and registers.
    std::vector<uint32_t> random_program;
    uint64_t seed = 0x9e3779b97f4a7c15ULL;
    const auto next = [&](uint64_t bound) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed % bound; };
    const auto program_memory = [&] { std::vector<uint8_t> all(16 * 4096); std::memcpy(all.data(), host, all.size()); return all; };
    for (unsigned round = 0; round < 300; ++round) {
        random_program.clear();
        for (unsigned i = 0, count = 8 + unsigned(next(40)); i < count; ++i) {
            const uint32_t base = next(3) == 2 ? 10 : uint32_t(next(2));  // x0, x1 or x10
            const uint32_t rt = 2 + uint32_t(next(6));                     // x2-x7 or q2-q7
            const bool store = next(2);
            switch (next(8)) {
            case 0: random_program.push_back((store ? 0xf9000000u : 0xf9400000u) | uint32_t(next(48)) << 10 | base << 5 | rt); break;
            case 1: random_program.push_back((store ? 0xb9000000u : 0xb9400000u) | uint32_t(next(96)) << 10 | base << 5 | rt); break;
            case 2: random_program.push_back((store ? 0x79000000u : 0x79400000u) | uint32_t(next(192)) << 10 | base << 5 | rt); break;
            case 3: random_program.push_back((store ? 0x39000000u : 0x39400000u) | uint32_t(next(384)) << 10 | base << 5 | rt); break;
            case 4: random_program.push_back((store ? 0x3d800000u : 0x3dc00000u) | uint32_t(next(24)) << 10 | base << 5 | rt); break;
            case 5: random_program.push_back((store ? 0xf8000000u : 0xf8400000u) | (uint32_t(next(512)) & 0x1ff) << 12 | base << 5 | rt); break;
            case 6: if (!store && base != 10) random_program.push_back(0xf8400400u | uint32_t(next(64)) << 12 | base << 5 | rt); break;
            default: random_program.push_back(0x91000000u | uint32_t(next(256)) << 10 | (base == 10 ? 1u : base) << 5 | 10u); break;
            }
        }
        random_program.push_back(0xd4000001u);
        const uint64_t x0 = 0x2000 + next(10) * 0x1000 + (next(2) ? 0x1000 - next(320) : next(4096)) - 256;
        const uint64_t x1 = 0x2000 + next(10) * 0x1000 + (next(2) ? 0x1000 - next(320) : next(4096)) - 256;
        std::vector<uint8_t> results[3];
        std::array<uint64_t, 11> registers[3];
        std::array<A64::Vector, 8> vectors[3];
        for (unsigned mode = 0; mode < 3; ++mode) {  // 0: grouped, 1: ungrouped, 2: callbacks only
            for (uint64_t page = 0; page < 16; ++page) map(page, mode != 2);
            for (unsigned i = 0; i < 16 * 4096; ++i) host[i] = static_cast<uint8_t>(i * 131 + round);
            eden_page_reuse = mode == 0;
            memory.program_override = &random_program;
            jit.Reset(); jit.ClearHalt(~HaltReason{}); jit.ClearCache();
            jit.SetPC(0x400000); jit.SetRegister(0, x0); jit.SetRegister(1, x1);
            for (unsigned r = 2; r < 11; ++r) jit.SetRegister(r, 0x1111111111111111ULL * r);
            for (unsigned v = 0; v < 8; ++v) jit.SetVector(v, {0x0101010101010101ULL * v, 0x2020202020202020ULL * v});
            require(jit.Run() == HaltReason::UserDefined1);
            results[mode] = program_memory();
            for (unsigned r = 0; r < 11; ++r) registers[mode][r] = jit.GetRegister(r);
            for (unsigned v = 0; v < 8; ++v) vectors[mode][v] = jit.GetVector(v);
        }
        require(results[0] == results[2] && results[1] == results[2]);
        require(registers[0] == registers[2] && registers[1] == registers[2]);
        require(vectors[0] == vectors[2] && vectors[1] == vectors[2]);
        cases += 3;
    }
    memory.program_override = nullptr;
    eden_page_reuse = true;
    require(eden_page_reuse_groups > groups_before);
    require(munmap(host, 16 * 4096) == 0);
    std::printf("Page reuse PASS: %u cases, %llu groups of %llu accesses\n", cases,
                eden_page_reuse_groups - groups_before, eden_page_reuse_accesses);
}

extern "C" bool eden_fcmp_adc, eden_light_dmb, eden_checkbit_flags;  // headless/dynarmic/fast_paths.cmake
extern "C" unsigned long long eden_dmb_dropped, eden_checkbit_fused;

// FCMP flags, DMB variants and CBZ/CBNZ/TBZ/TBNZ with each fast path on and off (fast_paths.cmake).
static void CheckFastPaths() {
    struct Program : Memory<false> {
        std::map<uint64_t, uint32_t> code;
        std::optional<uint32_t> MemoryReadCode(uint64_t pc) override {
            const auto it = code.find(pc);
            require(it != code.end());
            return it->second;
        }
    };
    const auto run = [](const std::map<uint64_t, uint32_t>& code, const auto& setup) {
        Program memory;
        memory.code = code;
        A64::UserConfig config{};
        config.callbacks = &memory;
        config.enable_cycle_counting = false;
        config.code_cache_size = 16 * 1024 * 1024;
        A64::Jit jit{config};
        memory.jit = &jit;
        setup(jit);
        jit.SetPC(0x1000);
        require(jit.Run() == HaltReason::UserDefined1);
        return std::pair{jit.GetPstate() & 0xF0000000u, jit.GetRegister(1)};
    };
    unsigned cases = 0;
    struct Compare { uint64_t a, b; uint32_t nzcv; };
    const Compare singles[] = {{0x40000000, 0x3f800000, 0x20000000}, {0x3f800000, 0x40000000, 0x80000000},
                               {0x3f800000, 0x3f800000, 0x60000000}, {0x7fc00000, 0x3f800000, 0x30000000},
                               {0x80000000, 0x00000000, 0x60000000}};
    const Compare doubles[] = {{0x4000000000000000, 0x3ff0000000000000, 0x20000000},
                               {0x3ff0000000000000, 0x4000000000000000, 0x80000000},
                               {0x3ff0000000000000, 0x3ff0000000000000, 0x60000000},
                               {0x3ff0000000000000, 0x7ff8000000000000, 0x30000000}};
    for (const bool on : {true, false}) {
        eden_fcmp_adc = on;
        for (const bool is_double : {false, true}) {
            for (const auto& c : is_double ? std::span<const Compare>(doubles) : std::span<const Compare>(singles)) {
                const auto [nzcv, x1] = run({{0x1000, is_double ? 0x1e612000u : 0x1e212000u}, {0x1004, 0xd4000001u}},
                                            [&](A64::Jit& jit) {  // FCMP S0,S1 / FCMP D0,D1; SVC
                                                jit.SetVector(0, {c.a, 0});
                                                jit.SetVector(1, {c.b, 0});
                                                jit.SetPstate(0);
                                            });
                require(nzcv == c.nzcv);
                ++cases;
            }
        }
    }
    eden_fcmp_adc = true;
    // ADD X1,X1,#1 around DMB ISHLD, ISHST, ISH; SVC.
    for (const bool on : {true, false}) {
        eden_light_dmb = on;
        const auto dropped = eden_dmb_dropped;
        const auto [nzcv, x1] = run({{0x1000, 0x91000421u}, {0x1004, 0xd50339bfu}, {0x1008, 0x91000421u},
                                     {0x100c, 0xd5033abfu}, {0x1010, 0x91000421u}, {0x1014, 0xd5033bbfu},
                                     {0x1018, 0x91000421u}, {0x101c, 0xd4000001u}},
                                    [](A64::Jit& jit) { jit.SetRegister(1, 5); });
        require(x1 == 9);
        require(eden_dmb_dropped - dropped == (on ? 2u : 0u));
        ++cases;
    }
    eden_light_dmb = true;
    // CBZ/CBNZ/TBZ/TBNZ X0 to 0x100c; X1 = 2 when taken, 1 otherwise.
    struct Branch { uint32_t word; bool (*taken)(uint64_t); };
    const Branch branches[] = {{0xb4000060u, [](uint64_t x) { return x == 0; }},
                               {0xb5000060u, [](uint64_t x) { return x != 0; }},
                               {0x36180060u, [](uint64_t x) { return !(x & 8); }},
                               {0x37180060u, [](uint64_t x) { return (x & 8) != 0; }}};
    for (const bool on : {true, false}) {
        eden_checkbit_flags = on;
        const auto fused = eden_checkbit_fused;
        for (const auto& branch : branches) {
            for (const uint64_t x0 : {0ULL, 8ULL, 1ULL, 0xfffffffffffffff7ULL}) {
                const auto [nzcv, x1] = run({{0x1000, branch.word}, {0x1004, 0xd2800021u}, {0x1008, 0xd4000001u},
                                             {0x100c, 0xd2800041u}, {0x1010, 0xd4000001u}},
                                            [&](A64::Jit& jit) { jit.SetRegister(0, x0); });
                require(x1 == (branch.taken(x0) ? 2u : 1u));
                ++cases;
            }
        }
        require(on ? eden_checkbit_fused - fused >= 16 : eden_checkbit_fused == fused);
    }
    eden_checkbit_flags = true;
    std::printf("Fast paths PASS: %u cases (FCMP flags, DMB variants, CBZ/TBZ terminals)\n", cases);
}

// The 64-bit fastmem window (src/host_memory.cpp, Window64) on the host. The host's guest memory is
// private, so the window never shows it: every access through the window faults, the window refuses
// it (Window64Fault, asked by the fault handler) and dynarmic's fallback reaches the callbacks; the
// site then moves onto the callback path. An address past 2^38 never touches the window. The window
// tracks maps, protections and unmaps across region boundaries and ignores what lies past it.
static void CheckWindow64() {
    using Common::MemoryPermission;
    Eden::Fastmem::RequestA64(true);
    {
        Common::HostMemory host{64u << 20, uint64_t{1} << 39};
        Eden::Fastmem::RequestA64(false);
        require(host.VirtualBasePointer() != nullptr &&
                reinterpret_cast<uint64_t>(host.VirtualBasePointer()) == Eden::Fastmem::Window64Base());
        host.Map(0x1ff000, 0x10000, 0x3000, MemoryPermission::ReadWrite, false);  // two regions
        host.Protect(0x200000, 0x1000, MemoryPermission::Read);
        host.Map(0x400000, 0x200000, 0x200000, MemoryPermission::ReadWrite, false); // a whole region
        host.Unmap(0x1ff000, 0x1000, false);
        host.Map(uint64_t{1} << 38, 0, 0x1000, MemoryPermission::ReadWrite, false); // past the window
        unsigned cases = 0, invalidations = 0;
        for (const uint64_t vaddr : {uint64_t{0x200000}, uint64_t{0x201008}, uint64_t{0x400010}, uint64_t{0x7000000},
                                     (uint64_t{1} << 38) + 0x10}) {
            for (const bool write : {false, true}) {
                Memory<false> memory;
                memory.instruction = write ? 0xf9000001u : 0xf9400001u; // str/ldr x1, [x0]
                memory.address = vaddr;
                A64::UserConfig config{};
                config.callbacks = &memory;
                config.enable_cycle_counting = false;
                config.code_cache_size = 16 * 1024 * 1024;
                config.fastmem_pointer = reinterpret_cast<uintptr_t>(host.VirtualBasePointer());
                config.fastmem_address_space_bits = Eden::Fastmem::Window64Bits;
                config.recompile_on_fastmem_failure = true;
                A64::Jit jit{config};
                memory.jit = &jit;
                // Twice: the fault and fallback, then the site on the callback path.
                for (unsigned run = 1; run <= 2; ++run) {
                    jit.Reset();
                    jit.ClearHalt(~HaltReason{});
                    jit.SetPC(0x1000);
                    jit.SetRegister(0, vaddr);
                    jit.SetRegister(1, write ? memory.value[0] : 0);
                    // A fault asks for the site's block to be invalidated (fastmem-callback.cmake), and the
                    // run also stops for that. Demotions are process-wide: the same site in a later JIT
                    // (the same code at 0x1000) is compiled onto the callback path at once.
                    const HaltReason halt = jit.Run();
                    require(Has(halt, HaltReason::UserDefined1));
                    invalidations += Has(halt, HaltReason::CacheInvalidation);
                    if (write) require(memory.writes == run && memory.reads == 0);
                    else require(memory.reads == run && jit.GetRegister(1) == memory.value[0]);
                    ++cases;
                }
            }
        }
        // Host code (not the JIT) at a page the window does not show: the access is made through the
        // backing in a single step (headless/window_step.h; the console's case: a piece out of step).
        {
            auto* const word = reinterpret_cast<volatile uint32_t*>(host.VirtualBasePointer() + 0x201010);
            *word = 0x5a17edu;
            uint32_t value = 0;
            std::memcpy(&value, host.BackingBasePointer() + 0x12010, sizeof(value));
            require(value == 0x5a17edu && *word == 0x5a17edu);
        }
        char report[2048];
        Eden::Fastmem::Window64Report(report, sizeof(report));
        std::printf("%s\n", report);
        require(invalidations >= 2);  // the first read and the first write faulted
        std::printf("Fastmem window 64 PASS: %u cases, %u fault invalidations (host: every window access falls back)\n",
                    cases, invalidations);
    }
    require(Eden::Fastmem::Window64Base() == 0 && Eden::Fastmem::window64_fault.load() == nullptr);
}

// The swap store's own parts (src/guest_memory_service.inc, "Swap"): a slot there and back, its
// units found again without a write in the same session and in the next, units of zeroes and twins,
// scattered new units in one write, a changed byte in the store, the budget and its refill, the
// store's limit and the storage's, an index ahead of its store, and a store that starts over:
// nearly full only, once a day at most, and never without its time on the storage. Its steps are
// numbered in eden_swap_check.
extern "C" int eden_swap_check(const char* folder) noexcept;
extern "C" int LZ4_versionNumber(void); // (a reference that links LZ4 in: the port's own are weak)
extern "C" unsigned ZSTD_versionNumber(void); // (and zstd, for the slots in units)
static void CheckSwapFile() {
    require(LZ4_versionNumber() > 0);
    require(ZSTD_versionNumber() > 0);
    const char* const parent = std::getenv("TMPDIR");
    char folder[512];
    require(std::snprintf(folder, sizeof(folder), "%s/eden-swap-check-XXXXXX", parent != nullptr && *parent ? parent : "/tmp") <
            static_cast<int>(sizeof(folder)));
    require(mkdtemp(folder) != nullptr);
    const int failed = eden_swap_check(folder);
    if (failed != 0) std::fprintf(stderr, "Swap store: step %d failed\n", failed);
    require(failed == 0);
    require(rmdir(folder) == 0); // (the check removes its store)
    std::printf("Swap store PASS: 92 steps\n");
}

int main(int argc, char** argv) {
    // The checks run with the defaults: direct table, page reuse and fast paths on.
    CheckSparseTables();
    CheckCodeRanges();
    if (argc == 2 && std::strcmp(argv[1], "--link-check") == 0) {
        CheckLinks();
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--shared-jit") == 0) {
        for (bool same_path : {false, true})
        for (unsigned disturb : {0u, 1u, 2u}) {
            CheckSharedJit(4, false, disturb, same_path);
            CheckSharedJit(4, true, disturb, same_path);
            CheckSharedJit(4, true, disturb, same_path, true);
        }
        CheckBlockList();
        CheckBlockListFile();
    CheckBurstRanges();
        for (bool host_call : {true, false})
        for (unsigned disturb : {0u, 1u, 2u})
        for (unsigned bits : {0u, 12u, 8u})
            CheckIndirectBranchCache(bits, disturb, host_call);
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--code-shape") == 0) {
        for (unsigned disturb : {0u, 1u, 2u}) CheckCodeShape(disturb ? 200 : 1000, disturb);
        CheckFloatCode(3000);
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--compile-chains") == 0) {
        CheckColdCompilation(true);
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--fastmem") == 0) {
        CheckFastmemA32();
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--fastmem-bench") == 0) {
        BenchFastmemA32();
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--fastmem-stress") == 0) {
        StressFastmemA32();
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--cold-compile") == 0) {
        CheckColdCompilation();
        return 0;
    }
    // Low mapping makes one absolute offset positive and the other negative.
    auto* backing = static_cast<uint8_t*>(mmap(reinterpret_cast<void*>(0x200000), 8192,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    require(backing != MAP_FAILED && uintptr_t(backing) > 0x100000 && uintptr_t(backing) < 0x400000);
    if (argc == 2 && std::strcmp(argv[1], "--pressure") == 0) {
        CheckPressure(backing, true);
        require(munmap(backing, 8192) == 0);
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--exclusive-pressure") == 0) {
        CheckAtomicLoop(backing, true);
        require(munmap(backing, 8192) == 0);
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--exclusive32-pressure") == 0) {
        CheckAtomicLoopA32(backing, true);
        require(munmap(backing, 8192) == 0);
        return 0;
    }
    require(argc == 1);
    const auto a64 = Check<false>(backing), a32 = Check<true>(backing);
    CheckPressure(backing, false);
    CheckSimdPressure(backing);
    std::printf("Page-table exclusives PASS: %u cases\n", CheckTableExclusives(backing));
    CheckDirectPageTable(backing);
    CheckPageReuse();
    CheckFastPaths();
    CheckWindow64();
    CheckSwapFile();
    CheckAtomicLoop(backing, false);
    CheckAtomicLoopA32(backing, false);
    CheckSharedJit(2, true, 2, true);
    CheckSharedJit(2, true, 2, false, true);
    for (unsigned bits : {0u, 12u}) CheckIndirectBranchCache(bits, 2, true);
    for (unsigned disturb : {0u, 1u, 2u}) CheckCodeShape(disturb ? 20 : 100, disturb);
    CheckFloatCode(300);
    CheckBlockList();
    CheckBlockListFile();
    CheckBurstRanges();
    CheckLinks();
    CheckFastmemA32();
    StressFastmemA32();
    require(munmap(backing, 8192) == 0);
    std::printf("Page-table JIT PASS: A64=%u A32=%u checked loads/stores\n", a64, a32);
}
