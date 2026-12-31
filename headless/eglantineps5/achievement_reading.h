// SPDX-License-Identifier: GPL-3.0-or-later
// The launcher's thread that reads the saves that are not as they were left (headless/achievements/saves.h): swapped, put
// back, or of a game that ended badly; just after the launcher opened. Saves are only read. Then it fetches the lists of other
// projects that the player's games have and the console has not (headless/achievements/list_sources.h), some at a time, and reads the saves
// with them. It ends with the launcher, before a game starts.
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <set>
#include <string>
#include <vector>

#include "../achievements/list_sources.h"

namespace Eden {

class AchievementReading {
public:
    AchievementReading();
    ~AchievementReading();
    AchievementReading(const AchievementReading&) = delete;
    AchievementReading& operator=(const AchievementReading&) = delete;
    // Another number when something was read since.
    unsigned Changed() const { return changed_.load(std::memory_order_relaxed); }

    // The games that are on the console now (title IDs, 0 for none), each time the library was read. From any thread.
    void Games(const std::vector<std::uint64_t>& titles);
    // The player took a pack or removed one: the saves are read with it at once. From any thread.
    void Again() { again_ = true, ++changed_; }
    // This game has a list that has not come yet.
    bool Coming(std::uint64_t title);

private:
    void Run();
    void ReadSaves();
    int FetchLists(const std::vector<std::string>& titles);
    std::vector<Achievements::ListSources::Source> sources_; // the thread's
    std::optional<pthread_t> thread_;
    std::atomic<bool> stop_{false}, again_{false};
    std::atomic<unsigned> changed_{0};
    std::mutex games_lock_; // these three
    std::set<std::string> games_, coming_;
    bool games_new_ = false;
};

} // namespace Eden
