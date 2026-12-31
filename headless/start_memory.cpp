// SPDX-License-Identifier: GPL-3.0-or-later
#include "start_memory.h"

#include <cstdio>

#include "diagnostics.h"
#include "memory_counters.h"
#include "performance.h"

namespace Eden::StartMemory {
// A second-generation title and a first-generation one; a pool as it is after one game (enough), and one an app too many has left (not).
static_assert(Wanted(std::uint64_t{4} << 56, nullptr) == kSwitch2Mib && Wanted(std::uint64_t{1} << 56, "") == kSwitchMib);
static_assert(Wanted(std::uint64_t{4} << 56, "0") == 0 && Wanted(std::uint64_t{1} << 56, "9000") == 9000);
static_assert(Enough({.free = std::size_t{11578} << 20, .known = true}, kSwitch2Mib));
static_assert(!Enough({.free = std::size_t{9830} << 20, .known = true}, kSwitch2Mib));
static_assert(Enough({.known = true}, 0) && Enough({}, kSwitch2Mib));

Pool Read() {
    Pool pool;
#ifdef PS5_NATIVE
    const std::int64_t total = sceKernelGetDirectMemorySize();
    std::int64_t at = 0;
    pool.known = total > 0;
    while (pool.known && at < total) {
        DirectMemoryRegion region{};
        const bool found = sceKernelDirectMemoryQuery(at, 1, &region, sizeof region) == 0 && region.end > at;
        const std::int64_t next = found ? region.start : total;
        if (next > at) {
            const auto hole = static_cast<std::size_t>(next - at);
            pool.free += hole;
            if (hole > pool.largest) pool.largest = hole;
        }
        if (!found) break;
        at = region.end;
        if (++pool.regions >= 65536) pool.known = false; // (never seen: a walk that does not end is no answer)
    }
    if (eden_pool_reserve_held) pool.free += eden_pool_reserve_held();
#endif
    return pool;
}

bool Short(std::uint64_t title_id, Need* need) {
    const long wanted = Wanted(title_id, std::getenv("EDEN_START_MEM_MIB"));
    if (wanted <= 0) return false;
    const Pool before = Read();
    if (Enough(before, wanted)) return false;
    // The pass that a game's end puts off for ten seconds is made now, with what the launcher held.
    Performance::CancelSessionCleanupLater();
    (void)Performance::SessionCleanup("before a game, short of memory", true);
    const Pool after = Read();
    const bool is_short = !Enough(after, wanted);
    char text[200];
    std::snprintf(text, sizeof text, "%zu MiB free (largest hole %zu), %ld wanted; %zu after giving back: %s", before.free >> 20,
                  before.largest >> 20, wanted, after.free >> 20, is_short ? "the player is asked" : "enough");
    Eden::Report("start memory", text);
    *need = {static_cast<long>(after.free >> 20), wanted};
    return is_short;
}
} // namespace Eden::StartMemory
