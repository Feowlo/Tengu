// SPDX-License-Identifier: GPL-3.0-or-later
// The launcher's thread for the achievements that are not confirmed yet (headless/achievements/sharing.h): one round, some
// seconds after the launcher opened. It ends with the launcher, before a game starts.
#pragma once
#include <atomic>
#include <optional>
#include <pthread.h>

namespace Eden {

class AchievementSharing {
public:
    AchievementSharing(); // without a server (Sharing::kServer) there is no thread
    ~AchievementSharing();
    AchievementSharing(const AchievementSharing&) = delete;
    AchievementSharing& operator=(const AchievementSharing&) = delete;

private:
    void Run();
    std::optional<pthread_t> thread_;
    std::atomic<bool> stop_{false};
};

} // namespace Eden
