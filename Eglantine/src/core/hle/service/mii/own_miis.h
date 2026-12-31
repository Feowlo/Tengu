// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <vector>

#include "common/uuid.h"

namespace Service::Mii {

/// The players' own Miis in the database (headless/profile_miis.h puts them there), for the Mii editor
/// a game opens: there is no editor to draw one with, so a player who makes a Mii gets their own. Each
/// is given out once in a session; a game that asks again gets one made at random, as before.
class OwnMiis {
public:
    /// A session starts; its player's Mii, or none.
    static void Begin(std::optional<Common::UUID> create_id) {
        const std::scoped_lock lock{mutex};
        waiting.clear();
        seen.clear();
        if (create_id) {
            waiting.push_back(*create_id);
            seen.push_back(*create_id);
        }
    }
    /// Another player was chosen in the game: theirs is given out next.
    static void Joined(const Common::UUID& create_id) {
        const std::scoped_lock lock{mutex};
        if (const auto at = std::ranges::find(waiting, create_id); at != waiting.end()) {
            std::rotate(waiting.begin(), at, at + 1);
        } else if (std::ranges::find(seen, create_id) == seen.end()) {
            waiting.insert(waiting.begin(), create_id);
            seen.push_back(create_id);
        }
    }
    static std::optional<Common::UUID> Take() {
        const std::scoped_lock lock{mutex};
        if (waiting.empty()) {
            return std::nullopt;
        }
        const auto next = waiting.front();
        waiting.erase(waiting.begin());
        return next;
    }

    /// The database's file was changed beside the service, which then reads it again before its next answer.
    static void FileChanged() {
        changed.store(true, std::memory_order_release);
    }
    static bool TakeFileChanged() {
        return changed.load(std::memory_order_relaxed) && changed.exchange(false, std::memory_order_acquire);
    }

private:
    static inline std::atomic<bool> changed{false};
    static inline std::mutex mutex;
    static inline std::vector<Common::UUID> waiting, seen;
};

} // namespace Service::Mii
