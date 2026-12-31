// SPDX-License-Identifier: GPL-3.0-or-later
#include "achievement_reading.h"
#include "achievement_request.h"

#include <chrono>
#include <cstdio>
#include <exception>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../achievements/places.h"
#include "../achievements/saves.h"
#include "../game_versions.h"
#include "../settings_store.h"
#include "version.h"

namespace Eden {
namespace Lists = Achievements::ListSources;
namespace {
std::string NameOf(std::uint64_t title) {
    char name[17];
    std::snprintf(name, sizeof(name), "%016llX", static_cast<unsigned long long>(title & ~0xFFFull));
    return name;
}
} // namespace

AchievementReading::AchievementReading() {
    if (!Achievements::Enabled() || !FilesystemAccess()) return;
    pthread_attr_t attributes;
    pthread_t thread{};
    if (pthread_attr_init(&attributes) != 0) return;
    // 2 MiB of stack, as a game session's (achievements.cpp).
    if (pthread_attr_setstacksize(&attributes, 2u << 20) == 0 &&
        pthread_create(&thread, &attributes, [](void* self) -> void* {
            static_cast<AchievementReading*>(self)->Run();
            return nullptr;
        }, this) == 0)
        thread_ = thread;
    pthread_attr_destroy(&attributes);
}

AchievementReading::~AchievementReading() {
    stop_ = true;
    if (thread_) pthread_join(*thread_, nullptr);
}

void AchievementReading::Games(const std::vector<std::uint64_t>& titles) {
    std::set<std::string> games;
    for (const std::uint64_t title : titles) {
        if (title != 0) games.insert(NameOf(title));
    }
    const std::lock_guard lock(games_lock_);
    games_new_ = games_new_ || games != games_;
    games_ = std::move(games);
}

bool AchievementReading::Coming(std::uint64_t title) {
    const std::lock_guard lock(games_lock_);
    return coming_.contains(NameOf(title));
}

namespace {
constexpr int kMinute = 600; // of the steps of a tenth of a second below
}

void AchievementReading::Run() try {
    RunBelowAll();
    const auto step = [this] { return std::this_thread::sleep_for(std::chrono::milliseconds(100)), !stop_; };
    // The menu's first pictures come before it.
    for (int i = 0; i < 20; ++i)
        if (!step()) return;
    if (!LoadPreferences().achievements) return;
    ReadSaves();
    sources_ = Lists::kFetchLists ? Lists::ReadSources(Achievements::Sharing::ReadUpTo(AppFile("achievements/sources.json"), 4u << 20)) : std::vector<Lists::Source>{};
    // (A player who only passes through the menu asks nothing of the network.) Games that come while it is open are seen at once; what did
    // not come is asked for again after a while.
    for (int wait = 80; step(); --wait) {
        if (again_.exchange(false)) ReadSaves();
        if (wait > 0 && wait <= 80) continue;
        std::vector<std::string> titles;
        {
            const std::lock_guard lock(games_lock_);
            if (std::exchange(games_new_, false)) wait = 0;
            if (wait == 0) titles.assign(games_.begin(), games_.end());
        }
        if (wait != 0 || sources_.empty()) continue;
        // Those with something earned first, also where the game itself is gone: it is still shown.
        for (const std::uint64_t title : Achievements::RecordedTitles(Achievements::AppPlaces().state)) {
            const std::string name = NameOf(title);
            std::erase(titles, name);
            titles.insert(titles.begin(), name);
        }
        wait = FetchLists(titles);
    }
} catch (const std::exception& error) { // (out of memory: it is tried again when the launcher opens next)
    std::fprintf(stderr, "EDEN_ACHIEVEMENTS reading saves: %s\n", error.what());
}

void AchievementReading::ReadSaves() {
    using Clock = std::chrono::steady_clock;
    const auto began = Clock::now();
    auto said = began;
    const int count = Achievements::LookAwayAtAll(
        Achievements::AppPlaces(), UserDir() + "/nand/user/save", kAppVersion,
        [](std::uint64_t title) {
            std::vector<std::string> saves;
            for (const GameVersions::Version& version : GameVersions::Load(title).versions) saves.push_back(GameVersions::SaveSuffix(version));
            return saves;
        },
        // (The menu reads its lists again each time it is told: not more often than once a second.)
        stop_, [&] {
            if (Clock::now() - said >= std::chrono::seconds(1)) said = Clock::now(), ++changed_;
        });
    if (count != 0) ++changed_;
    std::fprintf(stderr, "EDEN_ACHIEVEMENTS saves changed while no game ran: %d, looked for %lld ms%s\n", count,
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count()),
                 stop_ ? ", stopped" : "");
}

// Returns how long to wait until the next time.
int AchievementReading::FetchLists(const std::vector<std::string>& titles) {
    const std::string state = Achievements::AppPlaces().state;
    const auto tell = [&] {
        auto missing = Lists::Missing(state, sources_, titles);
        const std::lock_guard lock(games_lock_);
        return coming_ = std::move(missing), !coming_.empty();
    };
    tell();
    const auto came = Lists::Fetch(state, sources_, titles, [this] { return !stop_.load(); }, [this](const std::string& url) {
        return Ask({.most = Lists::kMostList, .no_redirect = true}, url, nullptr, stop_);
    });
    if (!came.said.empty() && !stop_) std::fprintf(stderr, "EDEN_ACHIEVEMENTS lists: %s\n", came.said.c_str());
    const bool more = tell();
    if (came.files) {
        ++changed_;
        ReadSaves();
    }
    // (Some at a time, and an offline console is left alone for a while. One that is refused is not asked for again today.)
    return came.cut_off ? 15 * kMinute : more && came.files ? kMinute / 2 : 24 * 60 * kMinute;
}

} // namespace Eden
