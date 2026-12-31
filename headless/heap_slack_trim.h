// SPDX-License-Identifier: GPL-3.0-or-later
// What the heap holds and does not use goes back to the pool while the pool is not short yet.
//
// The heap was trimmed only while the caches were told that memory is short. A racing game's cold start made
// 5,000 pipelines in two minutes with 5 GiB free: the heap grew to 2.3 GiB for 0.9 in use and kept it. In the race
// after it the free memory counted in pieces was over the mark, so nothing was trimmed for two minutes, with 1.1 GiB
// held for nothing and 54 MiB in the pool's largest free block.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdlib>

extern "C" void eden_heap_usage(std::size_t* held, std::size_t* in_use, std::size_t* returned) __attribute__((weak));
extern "C" std::size_t eden_heap_session_trim(std::size_t out[6], int other_threads, long keep) __attribute__((weak));

namespace Eden {
/// Whether to trim now: `largest`, the pool's largest free block, is under EDEN_HEAP_SLACK_POOL_MIB (default 3072)
/// and the heap holds EDEN_HEAP_SLACK_TRIM_MIB (default 256; 0: never) more than its blocks use. Every 10 s at most.
inline bool HeapSlackDue(long long now_ns, std::size_t largest) {
    static const auto number = [](const char* name, std::size_t fallback) {
        const char* const value = std::getenv(name);
        return (value && *value ? static_cast<std::size_t>(std::strtoull(value, nullptr, 10)) : fallback) << 20;
    };
    static const std::size_t slack = number("EDEN_HEAP_SLACK_TRIM_MIB", 256);
    static const std::size_t pool = number("EDEN_HEAP_SLACK_POOL_MIB", 3072);
    static std::atomic<long long> last{0};
    long long before = last.load(std::memory_order_relaxed);
    if (slack == 0 || largest >= pool || now_ns - before < 10'000'000'000 || !eden_heap_usage) return false;
    if (!last.compare_exchange_strong(before, now_ns, std::memory_order_relaxed)) return false;
    std::size_t held = 0, used = 0, returned = 0;
    eden_heap_usage(&held, &used, &returned);
    return held > used + slack;
}
/// After the shaders' preparation: the freed blocks its threads keep (at their next 64 allocations), the compilers'
/// empty arenas and every free run. The bytes that went back at once.
inline std::size_t HeapAfterPreparation() {
    const char* const value = std::getenv("EDEN_HEAP_SLACK_TRIM_MIB");
    if (!eden_heap_session_trim || (value && *value && std::strtoull(value, nullptr, 10) == 0)) return 0;
    std::size_t parts[6] = {};
    return eden_heap_session_trim(parts, 1, -1);
}
} // namespace Eden
