// SPDX-License-Identifier: GPL-3.0-or-later
// The counters of what holds the console's memory: the kernel's calls for the pool, and what this app's
// allocators, the graphics driver and the direct renderer say they hold. Weak where a build may be without them.
#pragma once
#include <cstddef>
#include <cstdint>

// The heap (src/aligned_alloc.c and the files beside it).
extern "C" std::size_t eden_heap_large_held(unsigned* blocks) __attribute__((weak));
extern "C" void eden_heap_usage(std::size_t* held, std::size_t* in_use, std::size_t* returned) __attribute__((weak));
extern "C" void eden_heap_slack(std::size_t*, std::size_t*, unsigned*, unsigned*) __attribute__((weak));
// What the pool has free in 2 MiB pieces, counted by the guest memory service's keeper (0: not counted lately).
extern "C" std::size_t eden_pool_free_pieces(void) __attribute__((weak));
// What the pool reserve holds, bytes (src/direct_memory.c).
extern "C" std::size_t eden_pool_reserve_held(void) __attribute__((weak));
// Bytes: the guest's slots, the tables, the JIT's code, dense blocks, the packed store, the slabs' free units (src/memory_pages.cpp).
extern "C" void eden_memory_parts(unsigned long long out[6]) __attribute__((weak));
// The swap store: MiB in it, its cap, MiB written so far, refused for the rate, times full (src/guest_memory/requests.inc).
extern "C" int eden_swap_numbers(unsigned long long numbers[5]) __attribute__((weak));
// The driver's own buffer bytes (RADV's PS5 winsys counter, renamed by tools/isolate-radv.py).
extern "C" unsigned long long eden_radv_private_radv_ps5_allocated_bytes __attribute__((weak));
// The direct renderer's memory by part (vka_dev.c nvn_direct_mem_parts: images, their count, sparse tile blocks, slots in use, tiles bound,
// saved by sharing, placed pools, scratch, descriptor pools); absent without the direct renderer.
extern "C" void nvn_direct_mem_parts(unsigned long long o[9]) __attribute__((weak));
// vka_pso.c: draws with a fast-linked pipeline, pipelines linked, optimized, failed, waiting, the oldest one's age, optimizing time.
extern "C" void vka_gpl_counts(std::uint64_t out[7]) __attribute__((weak));
extern "C" std::uint64_t vka_frame(void) __attribute__((weak));

#ifdef PS5_NATIVE
extern "C" std::int64_t sceKernelGetDirectMemorySize();
extern "C" int sceKernelAvailableFlexibleMemorySize(std::size_t* size);
extern "C" int sceKernelConfiguredFlexibleMemorySize(std::size_t* size);
extern "C" std::int32_t sceKernelAvailableDirectMemorySize(std::int64_t, std::int64_t, std::size_t, std::int64_t*, std::size_t*);
extern "C" int sceKernelGetPageTableStats(int*, int*, int*, int*) __attribute__((weak));
// The allocated region at or after an offset (flag 1: find the next one).
struct DirectMemoryRegion { std::int64_t start; std::int64_t end; std::int32_t type; };
extern "C" std::int32_t sceKernelDirectMemoryQuery(std::int64_t, int, DirectMemoryRegion*, std::size_t);
#endif
