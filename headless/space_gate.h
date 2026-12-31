// SPDX-License-Identifier: GPL-3.0-or-later
// Which files a long job takes next, by the room there is (long_job.h). Each file is made beside the one it replaces, so
// it needs room before it gives any: with much room several are made at once; with little, one at a time and the
// largest first; where that does not fit, smaller ones first, and it again when they have freed enough. The room is
// looked at before every file, less what the files under way may still take.
#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <vector>


#include "disk_files.h"

namespace Eden::SpaceGate {

inline constexpr std::uint64_t kUnknown = std::numeric_limits<std::uint64_t>::max();

inline std::uint64_t Less(std::uint64_t bytes) { return bytes > Disk::kSpareSpace ? bytes - Disk::kSpareSpace : 0; }
// What is free where `folder` is, less the spare; kUnknown when it cannot be told (a full drive then fails the write).
inline std::uint64_t Free(const std::string& folder) {
    const std::optional<std::uint64_t> bytes = Disk::FreeBytes(folder);
    return bytes ? Less(*bytes) : kUnknown;
}

// Threads ask it for the next file; each one taken is given back with Done.
class Gate {
public:
    Gate(std::vector<std::uint64_t> needs, std::function<std::uint64_t()> free) : needs_(std::move(needs)), free_(std::move(free)) {
        for (std::size_t i = 0; i < needs_.size(); ++i) left_.insert({needs_[i], i});
    }
    // The largest that fits now. wait: until one does, or none ever will; else at once. Empty: none.
    std::optional<std::size_t> Take(bool wait, const std::function<bool()>& stop) {
        using namespace std::chrono_literals;
        std::unique_lock lock(lock_);
        for (int idle = 0;;) {
            if (left_.empty() || (stop && stop())) return std::nullopt;
            const std::uint64_t free = free_(), room = free == kUnknown ? kUnknown : free - std::min(free, taken_);
            if (auto after = left_.upper_bound({room, needs_.size()}); after != left_.begin()) {
                const auto at = std::prev(after);
                const std::size_t index = at->second;
                left_.erase(at);
                taken_ += needs_[index];
                ++active_;
                return index;
            }
            missing_ = left_.begin()->first - room;
            if (!wait) return std::nullopt;
            // (A drive may tell of a removed file's room a little later.)
            if (active_ == 0 && ++idle > 15) return std::nullopt;
            changed_.wait_for(lock, 100ms);
        }
    }
    void Done(std::size_t index) {
        const std::lock_guard lock(lock_);
        taken_ -= needs_[index];
        --active_;
        changed_.notify_all();
    }
    // Those that never fitted, and how much more the smallest of them needs.
    std::size_t left() const { const std::lock_guard lock(lock_); return left_.size(); }
    std::uint64_t missing() const { const std::lock_guard lock(lock_); return left_.empty() ? 0 : missing_; }

private:
    const std::vector<std::uint64_t> needs_;
    const std::function<std::uint64_t()> free_;
    mutable std::mutex lock_;
    std::condition_variable changed_;
    std::set<std::pair<std::uint64_t, std::size_t>> left_;
    std::uint64_t taken_ = 0, missing_ = 0;
    int active_ = 0;
};

// ---- the same thought through beforehand ----

struct Item {
    std::uint64_t need = 0;  // while it is made
    std::int64_t gives = 0;  // more free afterwards; less than 0: less
};
struct Course {
    std::size_t done = 0;       // files that would be made, one after the other
    std::uint64_t missing = 0;  // what the first one that never fits is short of
};
inline Course Try(const std::vector<Item>& items, std::uint64_t free) {
    if (free == kUnknown) return {items.size(), 0};
    std::set<std::pair<std::uint64_t, std::size_t>> left;
    for (std::size_t i = 0; i < items.size(); ++i) left.insert({items[i].need, i});
    Course out;
    while (!left.empty()) {
        const auto after = left.upper_bound({free, items.size()});
        if (after == left.begin()) return out.missing = left.begin()->first - free, out;
        const auto at = std::prev(after);
        const std::int64_t gives = items[at->second].gives;
        free = gives < 0 ? free - std::min(free, static_cast<std::uint64_t>(-gives)) : free + static_cast<std::uint64_t>(gives);
        left.erase(at);
        ++out.done;
    }
    return out;
}
// The least room with which all of them can be made.
inline std::uint64_t Needed(const std::vector<Item>& items) {
    std::uint64_t low = 0, high = 0;
    for (const Item& item : items) high += item.need;
    while (low < high) {
        const std::uint64_t middle = low + (high - low) / 2;
        if (Try(items, middle).done == items.size()) high = middle;
        else low = middle + 1;
        if (high - low < (1u << 20)) break; // (near enough, and never too little)
    }
    return high;
}

} // namespace Eden::SpaceGate
