// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5: where a block's first compilation spends its time (EDEN_JIT_COMPILE_STATS=1, default off).
//
// Each stage of a compilation is timed with the time stamp counter (two RDTSC a stage: ~15 ns each, against
// ~15 us a block) and summed over every core; a line is printed every 8192 compiled blocks and holds the
// averages since the previous line:
//
//   EDEN_JIT_COMPILE_STATS blocks=<n> guest_insts=<per block> ir_insts=<per block> bytes=<per block>
//       total=<us per block> translate=.. polyfill=.. ... register=..  (us per block, each stage)
//
// "fastmem" (the port's fastmem site handling: ShouldFastmem and the site's patch record) is part of
// "emit_insts" (and of "emit_setup" for folded addresses); "total" is translation to emission with what lies
// between the stages; "register" (publishing the block in its group, a guest core's compilations only) follows it.
// With the switch off a stage costs one predictable branch.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#if defined(__x86_64__) || defined(_M_X64)
#    include <x86intrin.h>
#    define EDEN_COMPILE_STATS_TSC() __rdtsc()
#else
#    define EDEN_COMPILE_STATS_TSC() 0ULL
#endif

namespace Dynarmic::EdenCompileStats {

enum Slot : unsigned {
    Total,
    Translate,
    Polyfill,
    CallbackConfig,
    Naming,
    GetSetElimination,
    Dce1,
    ConstProp,
    Dce2,
    IdentityRemoval,
    PageReuse,
    Verification,
    EmitSetup,
    EmitInsts,
    EmitTerminal,
    EmitTail,
    Register,
    Fastmem,
    SlotCount,
};

inline constexpr std::array<const char*, SlotCount> slot_names{
    "total", "translate", "polyfill", "callback_config", "naming", "getset", "dce1", "constprop", "dce2",
    "identity", "page_reuse", "verification", "emit_setup", "emit_insts", "emit_terminal", "emit_tail",
    "register", "fastmem",
};

inline bool Enabled() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_JIT_COMPILE_STATS");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}

struct Counters {
    std::array<std::atomic<unsigned long long>, SlotCount> ticks{};
    std::atomic<unsigned long long> blocks{0}, guest_insts{0}, ir_insts{0}, bytes{0};
};
inline Counters counters;

// Times one stage: constructed where it starts, destroyed where it ends.
class Scope {
public:
    explicit Scope(Slot slot_) noexcept : slot(slot_), on(Enabled()), start(on ? EDEN_COMPILE_STATS_TSC() : 0) {}
    ~Scope() {
        if (on)
            counters.ticks[slot].fetch_add(EDEN_COMPILE_STATS_TSC() - start, std::memory_order_relaxed);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    const Slot slot;
    const bool on;
    const unsigned long long start;
};

// The averages since the last line, printed (by one thread at a time). `first_ns` and `first_tsc`: the clocks at the
// first block, for the length of a tick.
inline void Print(long long first_ns, unsigned long long first_tsc) {
    static std::atomic<bool> printing{false};
    if (printing.exchange(true, std::memory_order_acquire))
        return;
    const long long now_ns = static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    const unsigned long long tsc = EDEN_COMPILE_STATS_TSC() - first_tsc;
    const double us_per_tick = tsc != 0 ? double(now_ns - first_ns) / 1000.0 / double(tsc) : 0.0;
    static std::array<unsigned long long, SlotCount> last_ticks{};
    static unsigned long long last_blocks = 0, last_guest = 0, last_ir = 0, last_bytes = 0;
    const unsigned long long blocks = counters.blocks.load(std::memory_order_relaxed);
    const unsigned long long guest = counters.guest_insts.load(std::memory_order_relaxed);
    const unsigned long long ir = counters.ir_insts.load(std::memory_order_relaxed);
    const unsigned long long emitted = counters.bytes.load(std::memory_order_relaxed);
    if (blocks != last_blocks) {
        const double count = double(blocks - last_blocks);
        char line[1024];
        int at = std::snprintf(line, sizeof(line), "EDEN_JIT_COMPILE_STATS blocks=%llu guest_insts=%.1f ir_insts=%.1f bytes=%.0f", blocks,
                               double(guest - last_guest) / count, double(ir - last_ir) / count, double(emitted - last_bytes) / count);
        for (unsigned i = 0; i < SlotCount && at < int(sizeof(line)) - 40; ++i) {
            const unsigned long long ticks = counters.ticks[i].load(std::memory_order_relaxed);
            at += std::snprintf(line + at, sizeof(line) - at, " %s=%.3f", slot_names[i], double(ticks - last_ticks[i]) * us_per_tick / count);
            last_ticks[i] = ticks;
        }
        last_blocks = blocks;
        last_guest = guest;
        last_ir = ir;
        last_bytes = emitted;
        std::puts(line);
        std::fflush(stdout);
    }
    printing.store(false, std::memory_order_release);
}

// After a block is emitted. `flush` (no block): prints what has not been printed yet.
inline void BlockDone(unsigned long long guest_insts, unsigned long long ir_insts, unsigned long long bytes, bool flush = false) {
    if (!Enabled())
        return;
    static std::atomic<unsigned long long> first_tsc{0};
    static std::atomic<long long> first_ns{0};
    if (flush) {
        if (first_tsc.load(std::memory_order_relaxed) != 0)
            Print(first_ns.load(std::memory_order_relaxed), first_tsc.load(std::memory_order_relaxed));
        return;
    }
    counters.guest_insts.fetch_add(guest_insts, std::memory_order_relaxed);
    counters.ir_insts.fetch_add(ir_insts, std::memory_order_relaxed);
    counters.bytes.fetch_add(bytes, std::memory_order_relaxed);
    const unsigned long long n = counters.blocks.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1) {
        first_ns.store(static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now().time_since_epoch()).count()), std::memory_order_relaxed);
        first_tsc.store(EDEN_COMPILE_STATS_TSC(), std::memory_order_relaxed);
    }
    if (n % 8192 == 0)
        Print(first_ns.load(std::memory_order_relaxed), first_tsc.load(std::memory_order_relaxed));
}

}  // namespace Dynarmic::EdenCompileStats
