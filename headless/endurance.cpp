// SPDX-License-Identifier: GPL-3.0-or-later
#include "endurance.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include <fmt/format.h>

#include "common/logging.h"
#include "core/core.h"
#include "memory_counters.h"
#include "start_memory.h"

namespace Eden::Endurance {
namespace {
constexpr double kSettle = 60.0; // the first line: a game's start is not its slope
constexpr double kTick = 30.0;   // how often Tick comes, about

double Period() {
    static const double seconds = [] {
        const char* value = std::getenv("EDEN_ENDURANCE_S");
        return value != nullptr && value[0] != 0 ? std::clamp(std::atof(value), 0.0, 86400.0) : 600.0;
    }();
    return seconds;
}
} // namespace

void Tick(double seconds, int threads, int fds, int vm_entries) {
    static double next = 0, last = 0;                 // (one thread calls)
    static std::uint64_t last_game = 0, last_frame = 0;
    if (Period() <= 0) return;
    if (seconds < last) next = last = 0;              // another game in the same process
    const std::uint64_t game = Core::g_nx2_game_time_ns.load(std::memory_order_relaxed);
    const std::uint64_t frame = vka_frame ? vka_frame() : 0;
    if (last == 0) {
        last = std::max(seconds, 0.001);
        last_game = game;
        last_frame = frame;
        next = seconds + kSettle;
        return;
    }
    if (seconds + kTick / 2 < next) return;
    const auto mib = [](unsigned long long bytes) { return bytes >> 20; };
    std::size_t held = 0, in_use = 0, returned = 0, arenas = 0, cached = 0;
    unsigned holders = 0, arena_count = 0;
    unsigned long long own[6] = {}, parts[9] = {}, swap[5] = {};
    std::uint64_t linked[7] = {};
    if (eden_heap_usage) eden_heap_usage(&held, &in_use, &returned);
    if (eden_heap_slack) eden_heap_slack(&cached, &arenas, &holders, &arena_count);
    if (eden_memory_parts) eden_memory_parts(own);
    if (nvn_direct_mem_parts) nvn_direct_mem_parts(parts);
    if (eden_swap_numbers) eden_swap_numbers(swap);
    if (vka_gpl_counts) vka_gpl_counts(linked);
    unsigned long long driver = 0;
    int cpu_tables = -1, cpu_free = -1, gpu_tables = -1, gpu_free = -1;
    std::size_t flexible = 0;
#ifdef PS5_NATIVE
    if (&eden_radv_private_radv_ps5_allocated_bytes != nullptr)
        driver = __atomic_load_n(&eden_radv_private_radv_ps5_allocated_bytes, __ATOMIC_RELAXED);
    if (&sceKernelGetPageTableStats != nullptr) sceKernelGetPageTableStats(&cpu_tables, &cpu_free, &gpu_tables, &gpu_free);
    sceKernelAvailableFlexibleMemorySize(&flexible);
#endif
    const StartMemory::Pool pool = StartMemory::Read();
    const double since = seconds - last;
    const std::string line = fmt::format(
             "endurance: t={:.0f} speed={:.1f} fps={:.2f} pool_free={} pool_largest={} pool_regions={} guest={} store={} jit={} tables={} "
             "driver={} images={} images_n={} scratch={} dpools={} heap_held={} heap_use={} heap_arenas={} pipelines_linked={} "
             "pipelines_optimized={} pt_cpu_free={} pt_gpu_free={} flex_free={} vm_entries={} threads={} fds={} swap={} swap_written={}",
             seconds, static_cast<double>(game - last_game) / 1e7 / since, static_cast<double>(frame - last_frame) / since,
             mib(pool.free), mib(pool.largest), pool.regions, mib(own[0]), mib(own[4]), mib(own[2]), mib(own[1]), mib(driver), mib(parts[0]),
             parts[1], mib(parts[7]), parts[8], mib(held), mib(in_use), mib(arenas), linked[1], linked[2], cpu_free, gpu_free, mib(flexible),
             vm_entries, threads, fds, swap[0], swap[2]);
    LOG_INFO(Service, "{}", line);
    std::fprintf(stderr, "%s\n", line.c_str()); // eden_log.txt keeps its newest 16 to 32 MiB: about an hour of a busy game
    last = seconds;
    last_game = game;
    last_frame = frame;
    next = seconds + Period();
}
} // namespace Eden::Endurance
