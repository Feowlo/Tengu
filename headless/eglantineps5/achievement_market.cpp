// SPDX-License-Identifier: GPL-3.0-or-later
#include "achievement_market.h"
#include "achievement_request.h"

#include <algorithm>
#include <ctime>
#include <exception>

#include "../achievements/places.h"

namespace Eden {
namespace {
namespace Market = Achievements::Market;

Achievements::Sharing::Answer Request(const std::string& url, const std::string* post, const std::atomic<bool>& stop) {
    return Ask({.most = Market::kMostAnswer, .content_type = "text/plain", .no_redirect = true, .timeout_ms = post ? 20000 : 10000}, url, post, stop);
}

Market::Client ClientOf(std::function<bool()> go_on, const std::atomic<bool>& stop) {
    static const auto on_mirror = std::make_shared<std::atomic<std::int64_t>>(0);
    static const auto extras = std::make_shared<Market::Extras>();
    return {Achievements::AppPlaces().state, std::string{Market::kServer}, [] { return static_cast<std::int64_t>(std::time(nullptr)); },
            std::move(go_on), [&stop](const std::string& url, const std::string* post) { return Request(url, post, stop); },
            std::string{Market::kMirror}, on_mirror, extras, Achievements::Sharing::kCanSend};
}
} // namespace

bool AchievementMarket::There() { return !Market::kServer.empty() && FilesystemAccess(); }

AchievementMarket::~AchievementMarket() {
    stop_ = true;
    Join();
}

void AchievementMarket::Join() {
    if (thread_) pthread_join(*thread_, nullptr);
    thread_.reset();
}

bool AchievementMarket::Start(Work work) {
    if (!There() || Busy()) return false;
    Join(); // (the one before has ended)
    work_ = std::move(work);
    stop_ = false;
    pthread_attr_t attributes;
    pthread_t thread{};
    if (pthread_attr_init(&attributes) != 0) return false;
    busy_ = true;
    // 2 MiB of stack, as the other downloads' (the console's default is small).
    const bool ok = pthread_attr_setstacksize(&attributes, 2u << 20) == 0 && pthread_create(&thread, &attributes, [](void* me) -> void* {
        auto* const self = static_cast<AchievementMarket*>(me);
        RunBelowAll();
        try {
            self->work_(ClientOf([self] { return !self->stop_.load(); }, self->stop_));
        } catch (const std::exception& error) { // (out of memory)
            std::fprintf(stderr, "EDEN_ACHIEVEMENTS market: %s\n", error.what());
        }
        self->busy_.store(false, std::memory_order_release);
        return nullptr;
    }, this) == 0;
    pthread_attr_destroy(&attributes);
    if (ok) thread_ = thread;
    else busy_ = false;
    return ok;
}

std::string MarketRound(bool share, const std::function<bool()>& go_on, const std::atomic<bool>& stop) {
    return AchievementMarket::There() ? Market::Round(ClientOf(go_on, stop), share) : std::string{};
}

} // namespace Eden
