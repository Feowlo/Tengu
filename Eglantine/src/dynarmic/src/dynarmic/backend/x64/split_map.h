// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5: a map from locations that can grow in small steps (jit_group.h: the blocks and the sites that wait for them).
//
// A flat map grows by building itself anew at twice the size, and the group's lock is held for that: 22 to 31 ms on a PC at 430,080
// entries, for each of the two maps, and every guest core that compiles or looks a block up waits. A game reaches those sizes where it
// compiles most, in the middle of a scene change. In parts (EDEN_JIT_GROUP_SPLIT=1), each growth is of one part, a sixtieth of that.
// The parts are of unequal sizes, 3 to 6 shares of 256 each: a flat map's sizes are powers of two, and equal parts would all grow
// at about the same time.
//
// Which part an entry is in follows from its location alone, so nothing else changes: the same entries, under the same lock, and the
// same memory but for the moment of a growth, which held the old and the new map together and now does so for one part.
#pragma once

#include <array>
#include <cstddef>
#include <vector>

#include "common/common_types.h"
#include "common/container/unordered_map.h"
#include "dynarmic/ir/location_descriptor.h"

namespace Dynarmic::Backend::X64 {

template<typename Value>
class SplitMap {
public:
    using Map = ::Common::unordered_map<IR::LocationDescriptor, Value>;

    // From one part to many. Only while it is empty.
    void Split() {
        u8 part = 0;
        for (std::size_t share = 0; share < part_of.size(); ++part)
            for (std::size_t n = 3 + part % 4; n != 0 && share < part_of.size(); --n)
                part_of[share++] = part;
        parts = std::vector<Map>(part);
    }

    Map& Of(IR::LocationDescriptor location) { return parts[part_of[Share(location)]]; }
    const Map& Of(IR::LocationDescriptor location) const { return parts[part_of[Share(location)]]; }
    const Value* Find(IR::LocationDescriptor location) const {
        const Map& map = Of(location);
        const auto it = map.find(location);
        return it == map.end() ? nullptr : &it->second;
    }
    // The next new entry where `location` belongs makes that part grow (or the one after it: a block brings a few).
    bool Full(IR::LocationDescriptor location) const {
        const Map& map = Of(location);
        return map.size() + 4 > map.max_load();
    }
    void Reserve(std::size_t entries) {
        for (Map& map : parts)
            map.reserve(entries / parts.size());
    }
    void Clear() {
        for (Map& map : parts)
            map.clear();
    }
    std::size_t Size() const { return Sum([](const Map& map) { return map.size(); }); }
    std::size_t Slots() const { return Sum([](const Map& map) { return map.bucket_count(); }); }

private:
    // (Another constant than the 0x9E3779B97F4A7C15 the flat map mixes with, whose high bits choose the place within a part: with the same
    // one the entries of a part share those bits and crowd in a corner of it, and a block took three times as long to publish)
    static std::size_t Share(IR::LocationDescriptor location) {
        return static_cast<std::size_t>((location.Value() ^ location.Value() >> 29) * 0xD6E8FEB86659FD93ull >> 56);
    }
    template<typename F>
    std::size_t Sum(F&& of) const {
        std::size_t sum = 0;
        for (const Map& map : parts)
            sum += of(map);
        return sum;
    }

    std::array<u8, 256> part_of{};
    std::vector<Map> parts = std::vector<Map>(1);
};

}  // namespace Dynarmic::Backend::X64
