// EglantinePS5 - A made-up marketplace of trophy packs for the launcher preview on a PC: no network, no names of real games.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "../../achievements/market_notice.h"
#include "pe/ui/pack_data.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pe::host
{

class FakePacks final : public ui::PackServices
{
  public:
    // What the preview varies. slow: the answer comes only with finish().
    bool yes = false, slow = false;
    std::string trouble; // the next answer's `why`
    std::vector<ui::PackDraft> files;
    std::optional<std::string> typed;

    FakePacks()
    {
        const auto game = [](int index) { return ui::PackGame{0x0100A00000001000ull + static_cast<std::uint64_t>(index) * 0x10000, {}, {}}; };
        const auto add = [&](const char *code, const char *name, const char *about, int trophies, int takes, std::vector<ui::PackGame> games) -> ui::Pack & {
            ui::Pack p;
            p.code = code, p.name = name, p.about = about, p.licence = "CC0-1.0", p.trophies = trophies, p.takes = takes, p.newest = 1, p.games = std::move(games);
            return all_.emplace_back(std::move(p));
        };
        add("K7Q2", "Lantern Harbour", "Twelve goals for a second run: every lamp lit, every boat home, and the long way round the bay. It reads the save only.", 12, 312, {game(0)});
        add("B4TX", "The Long Way Round", "Trophies for those who walk.", 24, 208, {game(2), game(4)}).licence = "GPL-3.0-or-later";
        ui::Pack &update = add("Z9N3", "Night Market Regulars", "Small things to find after dark.", 18, 95, {game(6)});
        update.here = 1, update.newest = 2;
        add("H5WD", "Everything There Is, and a Little More Than That for the Patient", "All of it.", 64, 41, {game(9), game(1), game(5), game(7)}).credits = "Harbour Notes";
        add("Q2MR", "Lantern Harbor Plus", "More lamps.", 15, 12, {game(0)}).likes = "K7Q2";
        add("V8CK", "First Steps", "", 3, 1, {{0x0100BEEF00001000ull, "", {}}});
        add("R3GP", "Quiet Hours", "Play without a sound.", 9, 0, {game(4)}).ours = true;
        files = {{"harbour.json", "Harbour at Dawn", {}, 14, 1, 0}, {"my list.json", {}, {}, 22, 1, 3}, {"notes.json", {}, "pack: not JSON", 0, 0, 0}};
    }

    void finish()
    {
        if (pending_)
            answer();
    }
    const ui::PackState &state() override
    {
        if (!slow)
            finish();
        return state_;
    }
    bool agreed() override
    {
        return yes;
    }
    ui::PackNotice notice() override
    {
        namespace market = Eden::Achievements::Market;
        return {market::kNoticeVersion, market::kStatementVersion, std::string{market::kNotice}, std::string{market::kStatement}, std::string{market::kAnonymous}};
    }
    void refresh_notice() override
    {
        begin(ui::PackWork::notice, [] {});
    }
    bool agree(int) override
    {
        return yes = true;
    }
    void list(ui::PackShelf shelf, const std::string &what, int) override
    {
        begin(ui::PackWork::list, [this, shelf, what] {
            std::string words = what;
            std::erase(words, '#');
            for (char &c : words)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            for (const ui::Pack &pack : all_)
            {
                std::string has = pack.name + " " + pack.code;
                for (char &c : has)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if ((shelf == ui::PackShelf::installed && pack.here == 0) || (shelf == ui::PackShelf::mine && !pack.mine) ||
                    (shelf == ui::PackShelf::search && has.find(words) == std::string::npos))
                    continue;
                state_.list.push_back(pack);
            }
            if (shelf == ui::PackShelf::fresh)
                std::reverse(state_.list.begin(), state_.list.end());
        }, [this] { state_.list.clear(); });
    }
    void list_game(std::uint64_t title) override
    {
        begin(ui::PackWork::list, [this, title] {
            for (const ui::Pack &pack : all_)
                if (std::any_of(pack.games.begin(), pack.games.end(), [title](const ui::PackGame &g) { return g.title_id == title; }))
                    state_.list.push_back(pack);
        }, [this] { state_.list.clear(); });
    }
    void look(const ui::Pack &pack) override
    {
        begin(ui::PackWork::look, [this, code = pack.code] {
            static constexpr const char *kNames[] = {"First Light", "Every Lamp", "The Boats Are Home", "Pocket Money", "A Friend at the Pier", "The Long Way Round"};
            static constexpr const char *kTexts[] = {"Light the first lamp of the harbour.", "Light all forty lamps, also the two that can only be reached at low tide.",
                                                     "Bring every boat home before the festival begins.", "Have 1,000 shells at once.",
                                                     "Talk to the keeper on seven evenings.", "Walk from the pier to the lighthouse without the ferry, by day and by night."};
            static constexpr const char *kTiers[] = {"bronze", "gold", "silver", "bronze", "bronze", "silver"};
            state_.pack = *of(code);
            state_.changes = {};
            if (state_.pack.update())
                state_.changes = {{"Low Tide", "The Last Stall"}, {"Old Prices"}, {"Every Lamp"}};
            for (std::size_t g = 0; g < state_.pack.games.size(); ++g)
                for (int i = 0; i < std::max(3, state_.pack.trophies / static_cast<int>(state_.pack.games.size())); ++i)
                    state_.pack.games[g].trophies.push_back({i < 6 ? kNames[i] : std::string{kNames[i % 6]} + " " + std::to_string(i / 6 + 1), kTexts[i % 6], kTiers[i % 6], i == 4});
        });
    }
    void take() override
    {
        begin(ui::PackWork::take, [this] { of(state_.pack.code)->here = state_.pack.here = state_.pack.newest; });
    }
    void remove(const std::string &code) override
    {
        begin(ui::PackWork::remove, [this, code] { of(code)->here = state_.pack.here = 0; });
    }
    void report(const std::string &, int) override
    {
        begin(ui::PackWork::report, [] {});
    }
    void read_drafts() override
    {
        begin(ui::PackWork::drafts, [this] { state_.drafts = files; }, [this] { state_.drafts.clear(); });
    }
    void publish(const std::string &, const std::string &name, const std::string &code, int) override
    {
        begin(ui::PackWork::publish, [this, name, code] {
            state_.published = code.empty() ? "D6JT" : code, state_.edit_code = code.empty() ? "K7Q2-9DXM-4TRB-H2WN-CV83" : "", state_.published_version = code.empty() ? 1 : 2;
            if (!code.empty())
                return;
            ui::Pack p;
            p.code = "D6JT", p.name = name.empty() ? "Harbour at Dawn" : name, p.licence = "CC0-1.0", p.trophies = 14, p.takes = 0, p.newest = 1, p.mine = true;
            p.games = {{0x0100A00000001000ull, {}, {}}};
            all_.push_back(std::move(p));
        });
    }
    void erase(const std::string &code) override
    {
        begin(ui::PackWork::erase, [this, code] { std::erase_if(all_, [&](const ui::Pack &p) { return p.code == code; }), state_.list.clear(); });
    }
    void cancel() override
    {
        pending_ = nullptr;
        state_.busy = false, ++state_.revision;
    }
    std::string folder() override
    {
        return "/data/Tengu/my-packs";
    }
    std::string address() override
    {
        return std::string{Eden::Achievements::Market::kServer};
    }
    std::optional<std::string> ask(bool, const std::string &, const std::atomic<bool> &) override
    {
        return typed;
    }
    ui::Pack *of(const std::string &code)
    {
        return &*std::find_if(all_.begin(), all_.end(), [&](const ui::Pack &p) { return p.code == code; });
    }

  private:
    void begin(ui::PackWork what, std::function<void()> work, std::function<void()> now = {})
    {
        state_.work = what, state_.busy = true, state_.why.clear(), state_.text.clear(), ++state_.revision;
        if (now)
            now();
        pending_ = std::move(work);
    }
    void answer()
    {
        const std::function<void()> work = std::exchange(pending_, nullptr);
        state_.why = std::exchange(trouble, {});
        state_.text = state_.why == "name" ? "This name is too much like \"Lantern Harbour\" #K7Q2. Choose another one." : "";
        if (state_.why.empty())
            work();
        state_.busy = false, ++state_.revision;
    }
    std::vector<ui::Pack> all_;
    ui::PackState state_;
    std::function<void()> pending_;
};

} // namespace pe::host
