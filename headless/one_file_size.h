// SPDX-License-Identifier: GPL-3.0-or-later
// How large a game and all its updates would be in one .nup file, without writing any: files with the same content are
// kept once there (by size and SHA-256), the others compressed in pieces (nup_join.h). Only files whose size another file has too are read and hashed; how well the rest compresses is
// taken from pieces spread evenly over all of it.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include <zstd.h>

#include "update_check/self_update_sha256.h"

namespace Eden::OneFile {

struct Item {
    std::uint64_t size = 0;
    unsigned package = 0; // the base game, an update, an add-on: numbered from 0, the base first
};
struct Package {
    std::uint64_t files = 0, bytes = 0; // all of it
    std::uint64_t added = 0;            // what no package before it has
};
struct Size {
    bool whole = false;        // measured to the end
    std::uint64_t shared = 0;  // equal files once, nothing compressed
    std::uint64_t packed = 0;  // and compressed, about
    std::uint64_t read = 0;    // bytes read for it
    std::vector<Package> packages;
};
struct Watcher {
    std::function<bool()> stop;
    std::function<void(std::uint64_t done, std::uint64_t total)> progress;
};
// Reads all `size` bytes at `offset` of an item, or says false.
using Read = std::function<bool(std::size_t item, unsigned char* to, std::size_t size, std::uint64_t offset)>;

constexpr std::uint64_t kRecord = 96; // a file's entry in the table of contents, with its name
constexpr std::size_t kPiece = 256u << 10, kBuffer = 1u << 20;
constexpr int kLevel = 4; // nup_join.h kLevel; a piece is its kFrame

inline Size Measure(const std::vector<Item>& items, const Read& read, const Watcher& watch) {
    Size out;
    std::unordered_map<std::uint64_t, unsigned> sizes;
    std::uint64_t every = 0, to_read = 0, done = 0;
    for (const Item& item : items) {
        ++sizes[item.size];
        every += item.size;
        if (item.package >= out.packages.size()) out.packages.resize(item.package + 1);
    }
    for (const Item& item : items)
        if (sizes[item.size] > 1) to_read += item.size;
    // About a thousand pieces.
    const std::uint64_t step = std::clamp<std::uint64_t>(every / 1024, kPiece, 16ull << 20);
    std::uint64_t next = step / 2, along = 0, pieces = 0;
    double ratios = 0;
    std::vector<unsigned char> buffer(kBuffer), small(ZSTD_compressBound(kPiece));
    std::set<std::pair<std::uint64_t, std::array<unsigned char, 32>>> known;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const Item& item = items[i];
        if (watch.stop && watch.stop()) return out;
        Package& package = out.packages[item.package];
        ++package.files;
        package.bytes += item.size;
        if (item.size == 0) continue;
        if (sizes[item.size] > 1) {
            self_update_sha256 hash;
            self_update_sha256_start(&hash);
            for (std::uint64_t at = 0; at < item.size;) {
                const std::size_t now = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), item.size - at));
                if ((watch.stop && watch.stop()) || !read(i, buffer.data(), now, at)) return out;
                self_update_sha256_add(&hash, buffer.data(), now);
                at += now;
                done += now;
                if (watch.progress) watch.progress(done, to_read);
            }
            out.read += item.size;
            std::array<unsigned char, 32> sum{};
            self_update_sha256_finish(&hash, sum.data());
            if (!known.emplace(item.size, sum).second) continue; // a package before it, or this one, has it
        }
        package.added += item.size;
        out.shared += item.size;
        for (; next < along + item.size; next += step) {
            const std::uint64_t at = (next - along) / kPiece * kPiece;
            const std::size_t size = static_cast<std::size_t>(std::min<std::uint64_t>(kPiece, item.size - at));
            if (!read(i, buffer.data(), size, at)) return out;
            out.read += size;
            const std::size_t packed = ZSTD_compress(small.data(), small.size(), buffer.data(), size, kLevel);
            ratios += ZSTD_isError(packed) || packed >= size ? 1.0 : static_cast<double>(packed) / static_cast<double>(size);
            ++pieces;
        }
        along += item.size;
    }
    const std::uint64_t table = items.size() * kRecord;
    out.packed = static_cast<std::uint64_t>(static_cast<double>(along) * (pieces ? ratios / static_cast<double>(pieces) : 1.0)) + table;
    out.shared += table;
    out.whole = true;
    return out;
}

} // namespace Eden::OneFile
