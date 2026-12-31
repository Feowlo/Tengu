// EglantinePS5 - Launcher: the saves of one game on the achievements pages. A game's versions can each have a save of their
// own (headless/game_versions.h), and each save has its own achievements. The page of all games shows them apart, or a game
// as one entry with what is earned in any of them; its own page then has a list for each, under the version's name.
// What is counted for a game, or for all games together, counts an achievement once however many saves have it.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/font.hpp"
#include "pe/ui/achievement_view.hpp"
#include "pe/ui/launcher.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pe::ui
{

using audio::Cue;
namespace view = achievement_view;

namespace
{

constexpr const char *kDot = "  \xC2\xB7  ";

const char *sort_name(view::Sort sort)
{
    static constexpr const char *kNames[view::kSorts] = {TR("Highest rank first"), TR("List order"), TR("Earned first"), TR("Closest to done")};
    return tr(kNames[static_cast<int>(sort)]);
}
const char *filter_name(view::Filter filter)
{
    static constexpr const char *kNames[view::kFilters] = {TR("All"), TR("Earned"), TR("Still to earn")};
    return tr(kNames[static_cast<int>(filter)]);
}

} // namespace

Launcher::AchievementSummary Launcher::summary_of(const Achievements &read)
{
    AchievementSummary summary;
    summary.name = read.name;
    summary.coming = read.coming;
    const bool several = read.saves.size() > 1;
    summary.counts = view::count(read.items); // (what all its saves can bring together)
    for (std::size_t i = 0; several && i < read.saves.size(); ++i)
        summary.saves[read.saves[i].save] = view::count(view::of_save(read.items, static_cast<int>(i)));
    return summary;
}

// The page's rows: the games as they were played last, the saves of a game one after another.
void Launcher::list_achievement_games()
{
    ach_games_.clear();
    ach_titles_.clear();
    ach_several_ = false;
    const std::vector<AchievementSave> all = prefs_.achievements ? services_.achievement_games() : std::vector<AchievementSave>{};
    for (const AchievementSave &first : all)
    {
        if (std::find(ach_titles_.begin(), ach_titles_.end(), first.title_id) != ach_titles_.end())
            continue;
        ach_titles_.push_back(first.title_id);
        if (ach_choosing_ != 0 && first.title_id != ach_choosing_)
            continue; // which save of one game
        const auto count = std::count_if(all.begin(), all.end(), [&](const AchievementSave &save) { return save.title_id == first.title_id; });
        ach_several_ = ach_several_ || count > 1;
        if (count > 1 && prefs_.achievement_groups && ach_choosing_ == 0)
            ach_games_.push_back({first, static_cast<int>(count)});
        else
            for (const AchievementSave &save : all)
                if (save.title_id == first.title_id)
                    ach_games_.push_back({save, 0});
    }
}

// Its name: the game's, and which save it is or how many there are.
bool Launcher::achievement_row(const AchievementRow &row, std::string *name, std::string *cover) const
{
    achievement_game(row.of.title_id, name, cover);
    const std::string version = row.together > 0 ? fill(tr("{0} saves"), {std::to_string(row.together)}) : row.of.name;
    if (name->empty() || version.empty())
        return false;
    *name = view::says_the_game(version, *name) ? version : *name + kDot + version;
    return true;
}

std::string Launcher::keep_version(const Canvas &c, const std::string &name, float size, float room)
{
    const gfx::Font &font = *c.fonts.font;
    const float drawn = text_size(size);
    const std::size_t at = name.rfind(kDot);
    if (at == std::string::npos || font.measure(name, drawn) <= room)
        return name;
    const std::string version{font.fit(std::string_view{name}.substr(at), drawn, room * 0.6f)};
    return std::string{font.fit(std::string_view{name}.substr(0, at), drawn, room - font.measure(version, drawn))} + version;
}

const view::Counts *Launcher::achievement_counts(const AchievementRow &row) const
{
    const AchievementSummary *summary = achievement_summary(row.of.title_id);
    if (summary == nullptr || row.together > 0)
        return summary != nullptr ? &summary->counts : nullptr;
    const auto save = summary->saves.find(row.of.save);
    return save != summary->saves.end() ? &save->second : &summary->counts;
}

// Square on the page of all games. The game that is chosen stays chosen.
void Launcher::group_achievement_games()
{
    if (!ach_several_ || ach_choosing_ != 0)
        return;
    const std::uint64_t chosen = ach_games_[static_cast<std::size_t>(ach_rows_.selected)].of.title_id;
    if (!edit_prefs([](Preferences &p) { p.achievement_groups = !p.achievement_groups; }, true))
        return cue(Cue::error);
    list_achievement_games();
    const auto at = std::find_if(ach_games_.begin(), ach_games_.end(), [chosen](const AchievementRow &row) { return row.of.title_id == chosen; });
    ach_rows_.reset(static_cast<int>(ach_games_.size()), at != ach_games_.end() ? static_cast<int>(at - ach_games_.begin()) : 0);
    cue(Cue::toggle);
}

// A save that changed while no game ran was read again (Services::achievements_changed). What is on screen stays there until
// the new numbers are read.
void Launcher::follow_achievement_saves()
{
    const unsigned changed = services_.achievements_changed();
    if (changed == ach_changed_ || ach_job_.valid()) // (what is being read may be from before)
        return;
    ach_changed_ = changed;
    for (auto &[title, summary] : ach_summaries_)
        summary.old = true;
    ach_again_ = ach_ready_;
    if (screen_ != Screen::achievements)
        return;
    // It may have brought a save that had none before.
    const AchievementSave chosen = ach_games_.empty() ? AchievementSave{} : ach_games_[static_cast<std::size_t>(ach_rows_.selected)].of;
    const std::size_t before = ach_games_.size();
    list_achievement_games();
    if (ach_games_.size() == before)
        return;
    const auto at = std::find_if(ach_games_.begin(), ach_games_.end(), [&](const AchievementRow &row) {
        return row.of.title_id == chosen.title_id && (row.together > 0 || row.of.save == chosen.save);
    });
    ach_rows_.reset(static_cast<int>(ach_games_.size()), at != ach_games_.end() ? static_cast<int>(at - ach_games_.begin()) : 0);
}

// ---------------------------------------------------------------- a game's page

void Launcher::take_achievement_list(Achievements read)
{
    // Read again: the one that was chosen stays chosen.
    const int item = ach_again_ ? chosen_achievement() : -1;
    const std::string id = item >= 0 ? ach_list_.items[static_cast<std::size_t>(item)].id : std::string{};
    const int save = item >= 0 ? ach_list_.items[static_cast<std::size_t>(item)].save : 0;
    const std::size_t before = ach_list_.items.size();
    ach_list_ = std::move(read);
    if (ach_save_ && ach_list_.saves.size() > 1)
    {
        const auto at = std::find_if(ach_list_.saves.begin(), ach_list_.saves.end(), [this](const AchievementSave &s) { return s.save == *ach_save_; });
        ach_list_.items = view::of_save(ach_list_.items, static_cast<int>(at - ach_list_.saves.begin()));
    }
    count_achievement_page();
    ach_ready_ = true;
    ach_again_ = false;
    if (ach_list_.items.size() != before)
        ach_revealed_.clear();
    arrange_achievements();
    for (int row = 0; item >= 0 && row < static_cast<int>(ach_entries_.size()); ++row)
        if (const int at = ach_entries_[static_cast<std::size_t>(row)].item;
            at >= 0 && ach_list_.items[static_cast<std::size_t>(at)].id == id && ach_list_.items[static_cast<std::size_t>(at)].save == save)
            ach_view_.reset(static_cast<int>(ach_entries_.size()), row);
}

// The page's numbers, and its rows as they are ordered now.
void Launcher::count_achievement_page()
{
    const int saves = achievement_saves_shown();
    ach_counts_ = view::count(ach_list_.items);
    ach_entries_ = saves == 1 && ach_filter_ == view::Filter::all ? view::earned_on_top(ach_list_.items, ach_sort_, ach_folded_) :
                                                                    view::entries(ach_list_.items, ach_sort_, ach_filter_, saves);
}

int Launcher::achievement_saves_shown() const
{
    return ach_save_ ? 1 : std::max(1, static_cast<int>(ach_list_.saves.size()));
}

// L2 and R2: the first achievement of the version before or after.
void Launcher::step_achievement_save(int step)
{
    if (!ach_ready_ || achievement_saves_shown() < 2)
        return;
    const int row = view::step_save(ach_entries_, ach_view_.selected, step);
    if (row == ach_view_.selected)
        return;
    ach_view_.reset(static_cast<int>(ach_entries_.size()), row);
    cue(Cue::page);
}

std::string Launcher::achievement_heading(int heading) const
{
    if (heading == view::kEarned)
        return tr("Earned");
    if (heading >= view::kSaves)
        return ach_list_.saves[static_cast<std::size_t>(heading - view::kSaves)].name;
    return heading == 0 ? tr("Confirmed") : heading == 1 ? tr("Not confirmed yet") : tr("Can't be earned any more");
}

std::string Launcher::achievement_heading_note(int heading) const
{
    if (heading == view::kEarned)
    {
        const auto won = std::count_if(ach_list_.items.begin(), ach_list_.items.end(), [](const Achievement &a) { return a.earned; });
        return std::to_string(won) + kDot + std::string{ach_folded_ ? tr("Right shows them") : tr("Left hides them")};
    }
    if (heading == 0)
        return {};
    if (heading < view::kSaves)
        return heading == 1 ? tr("Nobody has earned these yet, so it is not certain that they work.") : tr("You moved these here. They don't count.");
    // How far this save is.
    const view::Counts counts = view::count(view::of_save(ach_list_.items, heading - view::kSaves));
    return fill(tr("{0} of {1}"), {std::to_string(counts.headline().earned), std::to_string(counts.headline().total)});
}

// The page's order and filter, and which save the chosen one is of.
std::string Launcher::achievement_options() const
{
    constexpr const char *kApart = "     \xC2\xB7     ";
    std::string options = fill(tr("Sort: {0}"), {sort_name(ach_sort_)}) + kApart + fill(tr("Show: {0}"), {filter_name(ach_filter_)});
    if (const int item = chosen_achievement(); item >= 0 && achievement_saves_shown() > 1)
        options += kApart + ach_list_.saves[static_cast<std::size_t>(ach_list_.items[static_cast<std::size_t>(item)].save)].name;
    return options;
}

} // namespace pe::ui
