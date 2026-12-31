// SPDX-License-Identifier: GPL-3.0-or-later
// Is there room for a game before it starts? The console gives the app one pool of 12,224 MiB. A fresh app has 12,080 to
// 12,184 of it free, and 11,570 to 11,650 after one game in the same process: both are enough. With much less a large game packs
// and swaps from its first scenes, and stops hours later instead of saying so now. main.cpp's session loop asks
// Short() before a game: it gives back what the launcher and the game before still hold and only then, if it is still
// too little, the launcher says so (pe/ui/start_memory.cpp) and the player may start all the same.
//   EDEN_START_MEM_MIB=<n>: that much is wanted, for every game; 0: no check.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace Eden::StartMemory {
struct Pool {
    std::size_t free = 0;     // all that is free, in however many holes (bytes), the pool reserve too
    std::size_t largest = 0;  // the largest hole
    unsigned regions = 0;     // blocks taken
    bool known = false;
};
// The pool now, by a walk of its blocks (one kernel call each: some ms after a game).
Pool Read();

// What a game wants free (MiB). Second-generation titles are those of IDs from 0x0400...: a title's starts with 0x0100.
constexpr long kSwitch2Mib = 11264;
constexpr long kSwitchMib = 8192;
constexpr long Wanted(std::uint64_t title_id, const char* setting) {
    if (setting != nullptr && setting[0] >= '0' && setting[0] <= '9') {
        long value = 0;
        for (const char* at = setting; *at >= '0' && *at <= '9' && value < 100000; ++at) value = value * 10 + (*at - '0');
        return value;
    }
    return (title_id >> 56) == 0x04 ? kSwitch2Mib : kSwitchMib;
}
constexpr bool Enough(const Pool& pool, long wanted_mib) {
    return !pool.known || wanted_mib <= 0 || static_cast<long>(pool.free >> 20) >= wanted_mib;
}

struct Need {
    long free_mib = 0, wanted_mib = 0;
};
// Whether the game would start short of memory, once what can be given back has been. *need: the figures for the launcher.
bool Short(std::uint64_t title_id, Need* need);
} // namespace Eden::StartMemory
