// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// (EglantinePS5) EDEN_NX2_FRAME_PATH_MS=<n> (env.txt): for every present that comes n ms or more
// after the one before, "frame path" lines with what the game's threads did in that frame, from a
// ring of the guest scheduler's last ~3 s (every thread switch, wake-up and present):
//  - the critical path, walked back from the presenting thread: each thread on it, how long it held
//    the path, how much of that on a core (and of that in SVCs, in NVN calls, in the JIT's block
//    lookups and compilations, and the hint instructions it executed: YIELD, WFE... of a spin), and who woke it (a guest thread, the timer, a service's host thread);
//  - the threads that were on a core the longest, with the same split, and how busy each core was.
// Off (unset or 0), each hook is one predictable branch.
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "common/common_types.h"
#include "common/cpu_features.h"
#include "core/hardware_properties.h"

namespace Core {
class System;
} // namespace Core

// The JIT's times so far on a core, ns and calls: its block compilations (headless/performance.cpp) and its dispatcher's
// block lookups, compilations and lock waits included (dynarmic's a64_interface.cpp).
extern "C" void eden_jit_compile_times(unsigned core, unsigned long long out[2]) __attribute__((weak));
extern "C" void eden_jit_enter_times(unsigned core, unsigned long long out[2]) __attribute__((weak));

namespace Kernel {
class KThread;
}

namespace Kernel::FramePath {

struct Record {
    s64 time;      ///< Now()
    u32 a, b;      ///< switch: from, to (0: the idle thread); wake: waker, wakee; present: thread, 0
    u8 kind, core; ///< 1 switch, 2 wake, 3 present
    u8 priority;   ///< switch: `from`'s
    u8 pad;
    /// switch: what `from` did on this core since the switch to it. Times in 10 us: in SVCs, in NVN calls, in the
    /// JIT's dispatcher (block lookups, with the compilations and lock waits), compiling blocks; the blocks
    /// compiled; the hint instructions (YIELD, WFE, ...) executed
    /// (a spinning thread: each one leaves the JIT's code for a callback) in 16s.
    /// wake: the waking host thread's name (12 characters).
    u16 svc, nvn, jit, compile, blocks, hints;
};
static_assert(sizeof(Record) == 32);

inline constexpr size_t Capacity = size_t{1} << 18;

inline Record* g_ring{};
inline std::atomic<u64> g_position{};

inline s64 ThresholdNs() {
    static const s64 ns = [] {
        const char* text = std::getenv("EDEN_NX2_FRAME_PATH_MS");
        const s64 value = text != nullptr ? std::strtoll(text, nullptr, 10) * 1'000'000 : s64{0};
        if (value > 0) {
            g_ring = new Record[Capacity]{};
        }
        return value;
    }();
    return ns;
}

inline bool Enabled() {
    return ThresholdNs() > 0;
}

inline s64 Now() {
    return Common::g_wall_clock.GetTimeNS().count();
}

inline void Add(const Record& record) {
    g_ring[g_position.fetch_add(1, std::memory_order_relaxed) & (Capacity - 1)] = record;
}

/// A guest core's time in SVCs and NVN calls since its last switch, written by its host thread only.
struct alignas(64) CoreTimes {
    s64 svc_since{}; ///< its thread entered an SVC and is still on the core in it (0: not)
    s64 svc{}, nvn{};
    u64 hints{};
    u64 jit_ns{}, compile_ns{}, compiles{}; ///< the JIT's totals at the last switch
};
inline std::array<CoreTimes, Core::Hardware::NUM_CPU_CORES> g_cores;

inline void SvcEnter(size_t core) {
    g_cores[core].svc_since = Now();
}

inline void SvcLeave(size_t core) {
    CoreTimes& times = g_cores[core];
    if (times.svc_since != 0) {
        times.svc += Now() - times.svc_since;
        times.svc_since = 0;
    }
}

/// A switch on `core`. `to_in_svc`: the thread switched to blocked inside an SVC (it goes on there).
inline void Switch(size_t core, u32 from, u32 to, u8 priority, bool to_in_svc) {
    CoreTimes& times = g_cores[core];
    const s64 now = Now();
    if (times.svc_since != 0) {
        times.svc += now - times.svc_since;
    }
    unsigned long long compile[2]{}, enter[2]{};
    if (eden_jit_compile_times != nullptr) {
        eden_jit_compile_times(static_cast<unsigned>(core), compile);
    }
    if (eden_jit_enter_times != nullptr) {
        eden_jit_enter_times(static_cast<unsigned>(core), enter);
    }
    const auto units = [](u64 ns) { return static_cast<u16>(ns >= 655'350'000 ? 65535 : ns / 10'000); };
    const auto count = [](u64 n) { return static_cast<u16>(n > 65535 ? 65535 : n); };
    Add({now, from, to, 1, static_cast<u8>(core), priority, 0, units(static_cast<u64>(times.svc)),
         units(static_cast<u64>(times.nvn)), units(enter[0] - times.jit_ns), units(compile[0] - times.compile_ns),
         count(compile[1] - times.compiles), count(times.hints / 16)});
    times.svc = times.nvn = 0;
    times.hints = 0;
    times.jit_ns = enter[0];
    times.compile_ns = compile[0];
    times.compiles = compile[1];
    times.svc_since = to_in_svc ? now : 0;
}

inline void Wake(size_t core, u32 waker, u32 wakee, const char* host) {
    Record record{Now(), waker, wakee, 2, static_cast<u8>(core), 0, 0, 0, 0, 0, 0, 0, 0};
    std::strncpy(reinterpret_cast<char*>(&record.svc), host, 12);
    Add(record);
}

/// A present by `thread`: the lines, when it came late.
void OnPresent(Core::System& system, KThread& thread);

} // namespace Kernel::FramePath
