#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A packed slot unpacked by several threads (EDEN_CRAM_GANG, src/guest_memory/gang.inc): every unit comes back whole whatever the helpers do (some are held up
in the middle of a unit here, as by a lost CPU), nobody touches a slot's packed bytes or its view after GangUnpack is back (both are unmapped at once), and a unit
that does not unpack is told. The part's own code with a model of the unpacking; once plain, once with the thread sanitizer."""
import pathlib, subprocess, sys, tempfile
part = pathlib.Path(__file__).parents[1] / 'src/guest_memory/gang.inc'
program = r"""
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <sys/mman.h>
#include <thread>
#include <time.h>
#include <vector>
constexpr std::size_t SwapUnits = 32, SwapUnit = 64u << 10;
constexpr std::uint32_t UnitPacked = 0x80000000u, UnitIndex = 0x3FFFFFFFu;
extern "C" { void (*eden_cpu_seconds_label)(const char*) = nullptr; }
std::uint64_t SwapNow() noexcept { return std::chrono::steady_clock::now().time_since_epoch().count(); }
void WaitTurn(unsigned& turns) noexcept { ++turns; std::this_thread::yield(); }
void Report(const char* line) { std::fputs(line, stdout); }
std::atomic<unsigned> hold{0};
thread_local bool owner = false;
// "Packed": a seed. Unpacked: words made from it. Seed 0 does not unpack.
bool UnitUnzstd(void* to, const void* from, std::size_t size) noexcept {
    std::uint64_t seed = 0;
    std::memcpy(&seed, from, 8);
    if (size != 4000 || seed == 0) return false;
    if (!owner && hold.fetch_add(1) % 97 == 0) std::this_thread::sleep_for(std::chrono::microseconds(700)); // (longer than the offering thread waits)
    auto* out = static_cast<std::uint64_t*>(to);
    for (std::size_t i = 0; i < SwapUnit / 8; ++i) out[i] = seed * (i + 1);
    return true;
}
#include GANG
int main() {
    GangStart(3);
    std::atomic<int> bad{0};
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < 5; ++t) threads.emplace_back([&, t] {
        owner = true;
        std::uint64_t random = t + 1;
        for (unsigned round = 0; round < ROUNDS; ++round) {
            random = random * 6364136223846793005ull + 1442695040888963407ull;
            const std::uint32_t mask = static_cast<std::uint32_t>(random >> 32) | (round % 3 ? 0xFFFF0000u : 0u);
            const int broken = round % 50 == 7 && mask != 0 ? 31 - __builtin_clz(mask) : -1;
            const std::size_t piece_size = SwapUnits * 4096, view_size = SwapUnits * SwapUnit;
            auto* piece = static_cast<std::uint8_t*>(mmap(nullptr, piece_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            auto* view = static_cast<std::uint8_t*>(mmap(nullptr, view_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            std::uint32_t records[SwapUnits]{};
            std::uint16_t sizes[SwapUnits]{};
            for (unsigned u = 0; u < SwapUnits; ++u) if (mask >> u & 1) {
                const std::uint64_t seed = int(u) == broken ? 0 : random + u * 2 + 1 | 1;
                records[u] = UnitPacked | u * 4096;
                sizes[u] = 4000;
                std::memcpy(piece + u * 4096, &seed, 8);
            }
            const bool good = GangUnpack(records, sizes, piece, view, mask);
            if (good != (broken < 0)) ++bad;
            for (unsigned u = 0; u < SwapUnits && good; ++u) {
                const auto* out = reinterpret_cast<const std::uint64_t*>(view + u * SwapUnit);
                const std::uint64_t seed = mask >> u & 1 ? random + u * 2 + 1 | 1 : 0;
                for (std::size_t i = 0; i < SwapUnit / 8; ++i) if (out[i] != seed * (i + 1)) { ++bad; break; }
            }
            munmap(piece, piece_size);
            munmap(view, view_size);
        }
    });
    for (auto& thread : threads) thread.join();
    GangStop();
    owner = true;
    const auto helped = gang_helped.load(), back = gang_taken_back.load();
    std::printf("slots=%llu units=%llu by_helpers=%llu taken_back=%llu bad=%d\n", (unsigned long long)gang_slots.load(), (unsigned long long)gang_units.load(),
                (unsigned long long)helped, (unsigned long long)back, bad.load());
    return bad.load() != 0 || helped == 0 || back == 0;
}
"""
failed = 0
with tempfile.TemporaryDirectory() as folder:
    source = pathlib.Path(folder) / 'gang.cpp'
    source.write_text(program)
    for name, flags in (('plain', ['-O2', '-DROUNDS=1500']), ('threads', ['-O1', '-g', '-fsanitize=thread', '-DROUNDS=150'])):
        binary = pathlib.Path(folder) / name
        subprocess.run(['clang++-18', '-std=c++20', '-w', *flags, f'-DGANG="{part}"', str(source), '-o', str(binary), '-pthread'], check=True)
        run = subprocess.run(['setarch', '-R', str(binary)], capture_output=True, text=True, timeout=300)
        print(name, 'exit', run.returncode, run.stdout.strip()[-400:], run.stderr[-3000:])
        failed |= run.returncode
sys.exit(1 if failed else 0)
