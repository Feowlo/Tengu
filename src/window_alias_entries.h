// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

// (EglantinePS5) A guest memory slot's alias entries (src/guest_memory_service.inc): the window regions
// (src/host_memory.cpp, Window64) that may show something of the slot, each voided whole when the slot
// changes. Kept apart so that a host test can exercise it (tools/check-window-alias-entries.cpp).
namespace Eden::Fastmem {

// The entry for `window_at` among `count` entries (`*known` set), else a free one, else (the table is
// full) one taken from another region: `void_region(its region)` shows that region nothing again first,
// its entry is cleared and `*evicted` set. A full table refused the mapping before, and a host-code
// fault in the window then ended the app (a racing game's video decoder writing a frame: bench-cs1-2p).
// The entries past `turn` (mod count) are looked at first, so evictions go round. `flags` are the
// entry's low bits that are not part of the address. Null only when `count` is 0. The slot is locked.
template <class VoidRegion>
std::uintptr_t* TakeAliasEntry(std::uintptr_t* entries, unsigned count, std::uintptr_t window_at, std::uintptr_t flags,
                               unsigned turn, bool* known, bool* evicted, VoidRegion&& void_region) noexcept {
    *known = false;
    *evicted = false;
    std::uintptr_t* free_entry = nullptr;
    for (unsigned i = 0; i < count; ++i) {
        std::uintptr_t& alias = entries[i];
        if (alias && (alias & ~flags) == window_at) {
            *known = true;
            return &alias;
        }
        if (!alias && !free_entry) free_entry = &alias;
    }
    if (free_entry || count == 0) return free_entry;
    std::uintptr_t& victim = entries[turn % count];
    void_region(victim & ~flags);
    victim = 0;
    *evicted = true;
    return &victim;
}

} // namespace Eden::Fastmem
