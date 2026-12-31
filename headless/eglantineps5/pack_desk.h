// SPDX-License-Identifier: GPL-3.0-or-later
// The marketplace of trophy packs for the launcher's pages (pe/ui/packs.cpp): each question becomes a piece of work for the thread of
// AchievementMarket, and its answer a new PackState. What the work does is headless/achievements/market_desk.h.
#pragma once
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "../achievements/market_desk.h"
#include "achievement_market.h"
#include "pe/ui/pack_data.hpp"

namespace Eden {

class PackDesk final : public pe::ui::PackServices {
public:
    // changed: a pack was taken or removed, the game's lists are other ones now. For any thread.
    explicit PackDesk(std::function<void()> changed) : changed_(std::move(changed)) {}

    const pe::ui::PackState& state() override;
    bool agreed() override;
    pe::ui::PackNotice notice() override;
    void refresh_notice() override;
    bool agree(int version) override;
    void list(pe::ui::PackShelf shelf, const std::string& what, int page) override;
    void list_game(std::uint64_t title_id) override;
    void look(const pe::ui::Pack& pack) override;
    void take() override;
    void remove(const std::string& code) override;
    void report(const std::string& code, int reason) override;
    void read_drafts() override;
    void publish(const std::string& file, const std::string& name, const std::string& code, int statement) override;
    void erase(const std::string& code) override;
    void cancel() override;
    std::string folder() override;
    std::string address() override;
    std::optional<std::string> ask(bool name, const std::string& now, const std::atomic<bool>& stop) override;

private:
    using Client = Achievements::Market::Client;
    using Result = Achievements::Market::Result;
    // What the threads share. It outlives a piece of work.
    struct Shared {
        std::mutex lock;
        pe::ui::PackState state;
        Achievements::Market::Offer offer; // of the pack looked at
        Achievements::Market::Notice notice;
        unsigned asked = 0; // the last question: an older one's answer is thrown away
    };
    // work fills in a copy of what is shown, which takes its place when it is done.
    void Start(pe::ui::PackWork what, std::function<Result(const Client&, pe::ui::PackState&, Shared&)> work);

    std::function<void()> changed_;
    std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
    pe::ui::PackState shown_;
    AchievementMarket::Work next_; // waits for the one that runs
    int agreed_ = -1;
    AchievementMarket market_; // (last: its thread ends first)
};

} // namespace Eden
