// SPDX-License-Identifier: GPL-3.0-or-later
// The regions of the 64-bit fast memory window shown in 16 KiB pieces, in the order they became so (src/host_memory.cpp): the oldest
// are dropped when the title's CPU page tables run short.
//
// An entry is stale once its region was dropped, or shown whole; if it came back in pieces it has a newer entry, with a new turn. Stale
// ones went only at an eviction: a game that write-protects the same memory again and again (a creature game: some 25 regions a second) left
// 2 million a day, and each eviction, which looked at 4,096 of them, then freed no page table and refused its region the window,
// hundreds of times over. So they go once they may be half of the list: a pass over n entries for every n / 2 added.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>

namespace Eden::Fastmem {
class PieceOrder {
public:
    static constexpr std::size_t Least = 8192; // no pass below this
    // `now(region, turn)`: whether the entry is still its region's. Returns the turn the region keeps.
    template <class Now>
    std::uint32_t Add(std::uint32_t region, Now&& now) {
        const std::uint32_t turn = ++turns;
        if (order.size() >= tidy_at) {
            std::erase_if(order, [&](const Entry& entry) { return !now(entry.region, entry.turn); });
            tidy_at = std::max(Least, order.size() * 2);
        }
        order.push_back({region, turn});
        return turn;
    }
    // Drops up to `most` of the oldest regions, looking at up to `looks` that are not stale; `keep` goes to the end instead.
    template <class Now, class Drop>
    void Oldest(unsigned most, unsigned looks, std::uint32_t keep, Now&& now, Drop&& drop) {
        for (unsigned dropped = 0, looked = 0; dropped < most && looked < looks && !order.empty();) {
            const Entry entry = order.front();
            order.pop_front();
            if (!now(entry.region, entry.turn)) continue;
            ++looked;
            if (entry.region == keep) {
                order.push_back(entry);
                continue;
            }
            drop(entry.region);
            ++dropped;
        }
    }
    std::size_t Size() const { return order.size(); }

private:
    struct Entry {
        std::uint32_t region, turn;
    };
    std::deque<Entry> order;
    std::uint32_t turns = 0;
    std::size_t tidy_at = Least;
};
} // namespace Eden::Fastmem
