// Standalone test of a guest memory slot's window alias entries (src/window_alias_entries.h); no console
// required. g++ -std=c++20 -Isrc tools/check-window-alias-entries.cpp && ./a.out
#include "window_alias_entries.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <vector>

using Eden::Fastmem::TakeAliasEntry;

namespace {
constexpr std::uintptr_t Region = 0x200000, ReadOnly = 1, Small = 2, Flags = ReadOnly | Small;
constexpr std::uintptr_t Base = 0xa000000000ull;
std::uintptr_t At(unsigned region) { return Base + region * Region; }
}

int main() {
    constexpr unsigned Count = 4;
    std::uintptr_t entries[Count]{};
    std::vector<std::uintptr_t> voided;
    const auto take = [&](std::uintptr_t window_at, unsigned turn, bool* known, bool* evicted) {
        return TakeAliasEntry(entries, Count, window_at, Flags, turn, known, evicted,
                              [&](std::uintptr_t region) noexcept { voided.push_back(region); });
    };
    bool known = true, evicted = true;

    // Free entries are taken first, in order; nothing is voided.
    for (unsigned i = 0; i < Count; ++i) {
        std::uintptr_t* entry = take(At(i), 0, &known, &evicted);
        assert(entry == &entries[i] && !known && !evicted);
        *entry = At(i) | (i % 2 ? Small : ReadOnly);
    }
    assert(voided.empty());

    // A region already shown is found whatever its flags, and nothing is voided.
    for (unsigned i = 0; i < Count; ++i) {
        assert(take(At(i), 7, &known, &evicted) == &entries[i] && known && !evicted);
    }
    assert(voided.empty());

    // A full table gives up the entry at `turn` (mod Count): its region is voided first (without flags) and the
    // entry comes back cleared. It used to be refused (bench-cs1-2p: a host-code write in the window ended the app).
    std::uintptr_t* entry = take(At(10), 5, &known, &evicted);
    assert(entry == &entries[1] && !known && evicted && *entry == 0);
    assert(voided.size() == 1 && voided[0] == At(1));
    *entry = At(10) | Small;
    // The evicted region is no longer known; the new one is.
    assert(take(At(10), 0, &known, &evicted) == &entries[1] && known && !evicted);
    entry = take(At(1), 2, &known, &evicted);
    assert(!known && evicted && entry == &entries[2] && voided.back() == At(2));
    *entry = At(1);

    // Evictions go round with the turn.
    for (unsigned turn = 0; turn < 2 * Count; ++turn) {
        const std::size_t before = voided.size();
        entry = take(At(100 + turn), turn, &known, &evicted);
        assert(entry == &entries[turn % Count] && evicted && voided.size() == before + 1);
        *entry = At(100 + turn);
    }

    // A freed entry is reused before any eviction.
    entries[3] = 0;
    const std::size_t before = voided.size();
    assert(take(At(200), 1, &known, &evicted) == &entries[3] && !evicted && voided.size() == before);

    // No entries: null, nothing voided.
    assert(TakeAliasEntry(entries, 0, At(0), Flags, 0, &known, &evicted, [](std::uintptr_t) noexcept { assert(false); }) ==
           nullptr);

    std::cout << "window alias entries PASS\n";
    return 0;
}
