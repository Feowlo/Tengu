// SPDX-License-Identifier: GPL-3.0-or-later
// EDEN_JIT_GROUP_SPLIT (dynarmic backend/x64/split_map.h): a group whose maps are in parts answers as one with whole maps. The same random run of blocks
// published, ranges and single blocks invalidated and full clears goes to both; after it every block found, its entry and where every branch site
// points have to be the same. And the parts do what they are for: no growth holds more than a thirtieth of the entries, and they do not crowd.
#include <chrono>
#include <cstdio>
#include <memory>
#include <random>
#include "dynarmic/backend/x64/jit_group.h"

using namespace Dynarmic;
using namespace Dynarmic::Backend::X64;

struct Twin {
    std::unique_ptr<JitGroup> group = std::make_unique<JitGroup>();
    std::vector<std::array<u8, 16>> sites = std::vector<std::array<u8, 16>>(400'000);  // (a branch's bytes: an address at + 2)
    std::size_t used = 0;
};
constexpr unsigned kPlaces = 60'000;
static u8 code[kPlaces], unlinked;
static IR::LocationDescriptor At(unsigned place) { return IR::LocationDescriptor{0x80004000ull + u64{place} * 20 | u64{place % 3} << 57}; }

int main() {
    Twin whole, split;
    split.group->Split();
    std::mt19937_64 random{7};
    unsigned bad = 0;
    for (unsigned step = 0; step < 150'000; ++step) {
        const unsigned place = random() % kPlaces, what = random() % 1000;
        const std::array<unsigned, 2> to{(place + 1) % kPlaces, static_cast<unsigned>(random() % kPlaces)};
        const u64 first = At(place).Value() & 0xFFFFFFFFFFull;
        std::array<bool, 2> made{};
        std::array<std::vector<u64>, 2> gone;
        for (unsigned g = 0; g < 2; ++g) {
            Twin& twin = g == 0 ? whole : split;
            if (what == 0 && step % 40 == 0) {
                twin.group->Clear();
            } else if (what < 10) {
                gone[g] = twin.group->Invalidate(boost::icl::interval_set<u64>{boost::icl::discrete_interval<u64>::closed(first, first + 400)});
            } else if (what < 30) {
                gone[g] = twin.group->InvalidateLocation(At(place));
            } else {
                std::vector<JitGroup::PendingSite> own;
                for (const unsigned target : to) {
                    u8* const site = twin.sites[twin.used++].data();
                    own.push_back({At(target), {site, site, &unlinked, JitGroup::SiteKind::Imm64At2}});
                    JitGroup::Link(own.back().site, nullptr);
                }
                JitGroup::Block result{};
                made[g] = twin.group->Register(At(place), {code + place, 20, nullptr}, first, first + 19, own, result);
            }
        }
        std::ranges::sort(gone[0]);
        std::ranges::sort(gone[1]);
        bad += made[0] != made[1] || gone[0] != gone[1];
    }
    for (unsigned place = 0; place < kPlaces; ++place) {
        const auto *a = whole.group->Find(At(place)), *b = split.group->Find(At(place));
        bad += (a == nullptr) != (b == nullptr) || (a && a->entrypoint != b->entrypoint);
    }
    for (std::size_t i = 0; i < whole.used; ++i) bad += whole.sites[i] != split.sites[i];

    // A big one: how the entries spread, and the largest part.
    SplitMap<unsigned> map;
    map.Split();
    std::size_t largest = 0, entries = 400'000;
    for (unsigned i = 0; i < entries; ++i) map.Of(At(i))[At(i)] = i;
    for (unsigned i = 0; i < entries; i += 101) largest = std::max(largest, map.Of(At(i)).size());
    const auto time = [&](auto&& of) {
        const auto start = std::chrono::steady_clock::now();
        std::size_t sum = 0;
        for (unsigned i = 0; i < entries; ++i) sum += *of(i);
        return std::pair{std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / entries, sum};
    };
    ::Common::unordered_map<IR::LocationDescriptor, unsigned> one;
    for (unsigned i = 0; i < entries; ++i) one[At(i)] = i;
    const auto [split_ns, x] = time([&](unsigned i) { return map.Find(At(i)); });
    const auto [one_ns, y] = time([&](unsigned i) { return &one.find(At(i))->second; });
    std::printf("bad=%u entries=%zu largest part=%zu; a lookup %.0f ns, in one map %.0f ns\n", bad, map.Size(), largest, split_ns, one_ns);
    return bad != 0 || map.Size() != entries || x != y || largest * 30 > entries;
}
