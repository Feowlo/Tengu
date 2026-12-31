// SPDX-License-Identifier: GPL-3.0-or-later
// src/piece_order.h: a day of regions dropped and shown again leaves a short list, and an eviction still finds the oldest.
#include "piece_order.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

#define CHECK(x) ((x) ? void() : (std::printf("line %d: %s\n", __LINE__, #x), std::exit(1)))

int main() {
    Eden::Fastmem::PieceOrder order;
    std::map<std::uint32_t, std::uint32_t> shown; // region -> turn
    const auto now = [&](std::uint32_t region, std::uint32_t turn) {
        const auto it = shown.find(region);
        return it != shown.end() && it->second == turn;
    };
    const auto show = [&](std::uint32_t region) { shown[region] = order.Add(region, now); };
    for (std::uint32_t region = 1000; region < 1150; ++region) show(region); // these stay
    std::size_t longest = 0;
    for (unsigned i = 0; i < 2'000'000; ++i) { // the same 40 regions over and over
        shown.erase(i % 40);
        show(i % 40);
        longest = std::max(longest, order.Size());
    }
    CHECK(longest <= Eden::Fastmem::PieceOrder::Least + 1);
    std::vector<std::uint32_t> gone;
    const auto drop = [&](std::uint32_t region) { shown.erase(region), gone.push_back(region); };
    order.Oldest(64, 4096, 1003, now, drop);
    CHECK(gone.size() == 64 && gone[0] == 1000 && gone[3] == 1004 && gone.back() == 1064); // (1003 kept)
    gone.clear();
    order.Oldest(1000, 4096, 1003, now, drop);
    CHECK(shown.size() == 1 && shown.count(1003) == 1 && gone.size() == 125); // 190 in all
    order.Oldest(64, 4096, 1003, now, drop);
    CHECK(shown.size() == 1 && order.Size() == 1);
    // more live regions than the least: the passes stay rare, nothing live is lost
    for (std::uint32_t region = 5000; region < 35000; ++region) show(region);
    gone.clear();
    order.Oldest(40000, 40000, 0, now, drop);
    CHECK(gone.size() == 30001 && order.Size() == 0);
    std::printf("piece order: passed (longest list %zu after 2,000,000 shows)\n", longest);
}
