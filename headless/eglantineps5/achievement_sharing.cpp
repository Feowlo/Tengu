// SPDX-License-Identifier: GPL-3.0-or-later
#include "achievement_sharing.h"
#include "achievement_request.h"
#include "achievement_market.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <exception>
#include <thread>

#include "../achievements/places.h"
#include "../achievements/sharing.h"
#include "../settings_store.h"

namespace Eden {
namespace {
namespace Sharing = Achievements::Sharing;

Sharing::Answer Request(const std::string& url, const std::string* post, const std::atomic<bool>& stop) {
    return Ask({.most = Sharing::kMaxList}, url, post, stop);
}
} // namespace

AchievementSharing::AchievementSharing() {
    if (Sharing::kServer.empty() || !FilesystemAccess()) return;
    pthread_attr_t attributes;
    pthread_t thread{};
    if (pthread_attr_init(&attributes) != 0) return;
    // 2 MiB of stack, as the other downloads' (the console's default is small).
    if (pthread_attr_setstacksize(&attributes, 2u << 20) == 0 &&
        pthread_create(&thread, &attributes, [](void* self) -> void* {
            static_cast<AchievementSharing*>(self)->Run();
            return nullptr;
        }, this) == 0)
        thread_ = thread;
    pthread_attr_destroy(&attributes);
}

AchievementSharing::~AchievementSharing() {
    stop_ = true;
    if (thread_) pthread_join(*thread_, nullptr);
}

void AchievementSharing::Run() try {
    RunBelowAll();
    // The launcher opens first, and a player who only passes through it asks nothing of the network.
    for (int i = 0; i < 200; ++i) {
        if (stop_) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const Achievements::Places places = Achievements::AppPlaces();
    const std::string said = Sharing::Round({
        places.state, places.confirmed, std::string{Sharing::kServer}, std::string{Sharing::kMirror},
        [] { return static_cast<std::int64_t>(std::time(nullptr)); },
        [] {
            const Preferences now = LoadPreferences();
            return now.achievements && now.achievement_sharing;
        },
        // Not before the player has been told of it: the setup guide's step for it was shown.
        [this] {
            const Preferences now = LoadPreferences();
            return !stop_ && std::find(now.introduced.begin(), now.introduced.end(), "achievement-sharing") != now.introduced.end();
        },
        [this](const std::string& url, const std::string* post) { return Request(url, post, stop_); },
        Sharing::kCanSend,
    });
    if (!said.empty() && !stop_) std::fprintf(stderr, "EDEN_ACHIEVEMENTS sharing: %s\n", said.c_str());
    // The packs the player took from the marketplace, when there is one.
    const Preferences wanted = LoadPreferences();
    const std::string packs = wanted.achievements ? MarketRound(wanted.achievement_sharing, [this] { return !stop_.load(); }, stop_) : std::string{};
    if (!packs.empty() && !stop_) std::fprintf(stderr, "EDEN_ACHIEVEMENTS market: %s\n", packs.c_str());
} catch (const std::exception& error) { // (out of memory: it is tried again when the launcher opens next)
    std::fprintf(stderr, "EDEN_ACHIEVEMENTS sharing: %s\n", error.what());
}

} // namespace Eden
