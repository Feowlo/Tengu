// SPDX-License-Identifier: GPL-3.0-or-later
// The launcher's thread for the marketplace of trophy packs (headless/achievements/market.h): one piece of work at a time, given by
// a page and picked up by it when it is done. Nothing here draws, and nothing waits for the network on the thread that does.
#pragma once
#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <pthread.h>

#include "../achievements/market.h"

namespace Eden {

class AchievementMarket {
public:
    using Work = std::function<void(const Achievements::Market::Client&)>;

    AchievementMarket() = default;
    ~AchievementMarket(); // stops what runs (a request ends within a moment) and waits for it
    AchievementMarket(const AchievementMarket&) = delete;
    AchievementMarket& operator=(const AchievementMarket&) = delete;

    static bool There(); // a server is built in, and the app may use its folders

    // Starts this work on a thread of its own. False: other work still runs, or there is no marketplace. What the work fills in
    // has to outlive it (a shared_ptr in its captures); the page reads it once Busy() says no.
    bool Start(Work work);
    bool Busy() const { return busy_.load(std::memory_order_acquire); }
    void Cancel() { stop_ = true; } // the player left the page

private:
    void Join();
    Work work_;
    std::optional<pthread_t> thread_;
    std::atomic<bool> busy_{false}, stop_{false};
};

// The daily look after the packs that were taken, on the thread of AchievementSharing, after its own round. For the log.
std::string MarketRound(bool share, const std::function<bool()>& go_on, const std::atomic<bool>& stop);

} // namespace Eden
