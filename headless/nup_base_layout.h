// SPDX-License-Identifier: GPL-3.0-or-later
// How the base game's program file is put together again from a joined .nup file (nup_join.h), byte for byte. An update is
// a patch on that file's own layout, not on the game's files: with this kept, an update that comes out after the
// originals are gone can still be joined.
//
// The file as it is kept is the decrypted view the core makes of it (core/file_sys/decrypted_nca.h: no keys in it, and the
// core takes it as the base of an update). Nearly all of it is the game's files, which are in the .nup already. Two
// notes beside the base's exefs/ and romfs/ hold the rest:
//   base.layout  kMagic, the size of the whole, the number of places, and for each file of exefs/, then romfs/ (not the
//                empty ones; in the order of NupJoin::Walk), where its content lies in the whole
//   base.rest    everything between those: headers, hashes, tables of names, padding; in order
// All numbers are 64 bits, little-endian.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Eden::NupBase {

inline constexpr const char* kLayoutName = "base.layout";
inline constexpr const char* kRestName = "base.rest";
inline constexpr char kMagic[8] = "baselay";
// A base whose files are not found in it as they are (a compressed one) would leave nearly all of itself over.
constexpr std::uint64_t RestAtMost(std::uint64_t size) { return (64ull << 20) + size / 50; }

struct Place {
    std::uint64_t offset = 0, size = 0;
};
// A stretch of the whole: of a file, or of what is left over.
struct Piece {
    static constexpr std::uint32_t kRest = 0xFFFFFFFF;
    std::uint64_t at = 0, size = 0;
    std::uint32_t file = kRest; // which place
    std::uint64_t from = 0;     // where in that file, or in the rest
};

// All of it in order; empty: the places do not fit in it. Files may share a place.
inline std::vector<Piece> Pieces(std::uint64_t size, const std::vector<Place>& places) {
    std::vector<std::uint32_t> order(places.size());
    for (std::uint32_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
        return std::pair{places[a].offset, a} < std::pair{places[b].offset, b};
    });
    std::vector<Piece> pieces;
    std::uint64_t at = 0, rest = 0;
    const auto fill = [&](std::uint64_t to) {
        if (to <= at) return;
        pieces.push_back({at, to - at, Piece::kRest, rest});
        rest += to - at;
        at = to;
    };
    for (const std::uint32_t i : order) {
        const Place& place = places[i];
        if (place.size > size || place.offset > size - place.size) return {};
        const std::uint64_t end = place.offset + place.size;
        if (end <= at) continue;
        fill(place.offset);
        pieces.push_back({at, end - at, i, at - place.offset});
        at = end;
    }
    fill(size);
    return pieces;
}
inline std::uint64_t RestSize(const std::vector<Piece>& pieces) {
    std::uint64_t size = 0;
    for (const Piece& piece : pieces)
        if (piece.file == Piece::kRest) size += piece.size;
    return size;
}

inline std::string Write(std::uint64_t size, const std::vector<Place>& places) {
    std::string out(kMagic, sizeof(kMagic));
    const auto put = [&](std::uint64_t value) { out.append(reinterpret_cast<const char*>(&value), sizeof(value)); };
    put(size);
    put(places.size());
    for (const Place& place : places) put(place.offset);
    return out;
}
// sizes: of the files, in the same order.
inline std::optional<std::pair<std::uint64_t, std::vector<Place>>> Read(const std::string& text, const std::vector<std::uint64_t>& sizes) {
    const auto number = [&](std::size_t index) {
        std::uint64_t value = 0;
        std::memcpy(&value, text.data() + sizeof(kMagic) + index * sizeof(value), sizeof(value));
        return value;
    };
    if (text.size() != sizeof(kMagic) + (2 + sizes.size()) * sizeof(std::uint64_t) || std::memcmp(text.data(), kMagic, sizeof(kMagic)) != 0 ||
        number(1) != sizes.size())
        return std::nullopt;
    std::vector<Place> places(sizes.size());
    for (std::size_t i = 0; i < places.size(); ++i) places[i] = {number(2 + i), sizes[i]};
    return std::pair{number(0), std::move(places)};
}

} // namespace Eden::NupBase
