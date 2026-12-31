// EglantinePS5 - Launcher: achievements. A game's own page (from its settings, and R2 in the Library), the page of
// all games in the page bar, and the "12 of 38" of the Library's details. The lists come from the services, which
// read a few small files per game: that is done one game at a time on a thread beside the menu, and only for what
// is on screen.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include "pe/ui/achievement_icons.hpp"
#include "pe/ui/achievement_places.hpp"
#include "pe/ui/components.hpp"
#include "pe/ui/layout.hpp"
#include "pe/ui/shaped.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <exception>

namespace pe::ui
{

using audio::Cue;
namespace view = achievement_view;

namespace
{

// The list of all games.
constexpr Rect kAllPanel{layout::kMargin, 188.0f, 1920.0f - 2.0f * layout::kMargin, 720.0f};
constexpr float kAllTop = kAllPanel.y + 24.0f;
constexpr float kAllPitch = 112.0f;
constexpr float kAllRow = 96.0f;
constexpr page::Places kWide{242.0f, 124.0f, 0.0f}; // in a character's look, whose rows have the trophies in them
constexpr int kAllShown = 6;

// A game's page: the header, the line of the order and filter, the list.
constexpr Rect kHead{layout::kMargin, 40.0f, 1920.0f - 2.0f * layout::kMargin, 232.0f};
constexpr float kOptionsTop = 280.0f;
constexpr Rect kListPanel{layout::kMargin, 328.0f, 1920.0f - 2.0f * layout::kMargin, 608.0f};
constexpr float kListTop = kListPanel.y + 28.0f;
constexpr float kPitch = 112.0f;
constexpr float kRow = 100.0f;
constexpr int kShown = 5;

std::uint64_t base_title(std::uint64_t title)
{
    return title & ~0xFFFull;
}

std::string of_total(int earned, int total)
{
    return fill(tr("{0} of {1}"), {std::to_string(earned), std::to_string(total)});
}

std::string number(double value)
{
    char text[32];
    std::snprintf(text, sizeof(text), std::fabs(value - std::floor(value)) < 0.05 ? "%.0f" : "%.1f", value);
    return text;
}

// How far it is: "37 / 100"; of time in minutes or hours, "43 / 60 min", "0.7 / 10 h".
std::string progress_of(const Achievement &a)
{
    const double all = a.target * a.unit_seconds, unit = all <= 0.0 ? 1.0 : (all < 7200.0 ? 60.0 : 3600.0) / a.unit_seconds;
    const double value = std::clamp(a.value, 0.0, a.target) / unit;
    // (Rounded down: it says all of it only when it is.)
    const std::string done = number(all > 0.0 && all < 7200.0 ? std::floor(value + 1e-6) : std::floor(value * 10.0 + 1e-6) / 10.0);
    return fill(all <= 0.0 ? tr("{0} / {1}") : all < 7200.0 ? tr("{0} / {1} min") : tr("{0} / {1} h"), {done, number(a.target / unit)});
}

std::string date_of(std::int64_t time)
{
    static constexpr const char *kMonths[] = {TR("Jan"), TR("Feb"), TR("Mar"), TR("Apr"), TR("May"), TR("Jun"),
                                              TR("Jul"), TR("Aug"), TR("Sep"), TR("Oct"), TR("Nov"), TR("Dec")};
    const std::time_t when = static_cast<std::time_t>(time);
    const std::tm *local = time > 0 ? std::localtime(&when) : nullptr;
    if (local == nullptr)
        return {};
    return fill(tr("{0} {1} {2}"), {std::to_string(local->tm_mday), tr(kMonths[std::clamp(local->tm_mon, 0, 11)]),
                                    std::to_string(local->tm_year + 1900)});
}

void track(Canvas &c, const Rect &bar, float amount)
{
    if (painted())
        return filled_track(c, {bar.x, bar.y - 1.0f, bar.w, bar.h + 2.0f}, amount, th().accent);
    c.list.rounded_rect(bar, bar.h * 0.5f, th().panel_edge.with_alpha(0.30f));
    if (amount > 0.0f)
        c.list.rounded_rect({bar.x, bar.y, std::max(bar.h, bar.w * std::min(amount, 1.0f)), bar.h}, bar.h * 0.5f,
                            th().accent);
}

const char *no_list_words(bool coming)
{
    return coming ? tr("This game's list is fetched when the console is online. It is not here yet.") : tr("This game has no achievements list.");
}

float share(const view::Tally &tally)
{
    return tally.total > 0 ? static_cast<float>(tally.earned) / static_cast<float>(tally.total) : 0.0f;
}

// The tiers' marks with their counts, from x.
void tier_counts(Canvas &c, const view::Tally &tally, float x, float cy, float mark)
{
    for (int tier = view::kTiers - 1; tier >= 0; --tier)
    {
        const auto i = static_cast<std::size_t>(tier);
        if (tally.tier_total[i] == 0)
            continue;
        achievement_mark(c.list, tier, x + mark * 0.5f, cy, mark, tally.tier_earned[i] > 0);
        x += mark + 10.0f;
        x += text(c, of_total(tally.tier_earned[i], tally.tier_total[i]), x, cy + th().size_small * 0.36f,
                  th().size_small, th().value);
        x += 32.0f;
    }
}

} // namespace

// ---------------------------------------------------------------- reading beside the menu

void Launcher::want_achievements(std::uint64_t title_id)
{
    const std::uint64_t title = base_title(title_id);
    const auto known = ach_summaries_.find(title);
    if (title == 0 || (known != ach_summaries_.end() && !known->second.old) || (ach_job_.valid() && ach_job_title_ == title) ||
        std::find(ach_wanted_.begin(), ach_wanted_.end(), title) != ach_wanted_.end())
        return;
    ach_wanted_.push_back(title);
}

const Launcher::AchievementSummary *Launcher::achievement_summary(std::uint64_t title_id) const
{
    const auto found = ach_summaries_.find(base_title(title_id));
    return found != ach_summaries_.end() ? &found->second : nullptr;
}

bool Launcher::has_achievements(std::uint64_t title_id) const
{
    const AchievementSummary *summary = prefs_.achievements ? achievement_summary(title_id) : nullptr;
    return summary != nullptr && summary->counts.headline().total > 0;
}

void Launcher::open_game_achievements(const Game &game)
{
    if (!has_achievements(game.title_id))
    {
        cue(Cue::error);
        return;
    }
    open_achievements(game.title_id, game.name, game.cover, Modal::none);
}

// The job under way is taken (it is a few small files), so that the services can be asked things.
void Launcher::settle_achievements()
{
    if (!ach_job_.valid())
        return;
    try
    {
        ach_summaries_[ach_job_title_] = summary_of(ach_job_.get());
    }
    catch (const std::exception &)
    {
        ach_summaries_[ach_job_title_] = {};
    }
}

void Launcher::poll_achievements()
{
    // Another player has other achievements.
    if (ach_player_ != playing_)
    {
        settle_achievements();
        ach_summaries_.clear();
        ach_player_ = playing_;
    }
    follow_achievement_saves();
    // Only what is on screen now is asked for.
    ach_wanted_.clear();
    const bool page = modal_ == Modal::achievements;
    if (prefs_.achievements)
    {
        if (screen_ == Screen::achievements)
            for (int row = ach_rows_.first_row(); row <= ach_rows_.last_row(); ++row)
                if (row >= 0 && row < static_cast<int>(ach_games_.size()))
                    want_achievements(ach_games_[static_cast<std::size_t>(row)].of.title_id);
        // (And then all the others: what was won in every game is counted at the foot, and carried.)
        if (screen_ == Screen::achievements && !page)
            for (const std::uint64_t title : ach_titles_)
                want_achievements(title);
        if ((screen_ == Screen::library || modal_ == Modal::game) && library_.selected >= 0 &&
            library_.selected < static_cast<int>(games_.size()))
            want_achievements(games_[static_cast<std::size_t>(library_.selected)].title_id);
        if (screen_ == Screen::home)
            if (const Game *game = home_focused_game(); game != nullptr && !game->remote)
                want_achievements(game->title_id);
    }
    if (ach_job_.valid() && ach_job_.wait_for(std::chrono::seconds{0}) == std::future_status::ready)
    {
        const std::uint64_t title = ach_job_title_;
        Achievements read;
        try
        {
            read = ach_job_.get();
        }
        catch (const std::exception &)
        {
        }
        ach_summaries_[title] = summary_of(read);
        if (page && (!ach_ready_ || (ach_again_ && ach_asking_ < 0)) && title == ach_title_)
            take_achievement_list(std::move(read));
        page_dirty_ = true;
    }
    if (ach_job_.valid())
        return;
    std::uint64_t next = 0;
    if (page && (!ach_ready_ || (ach_again_ && ach_asking_ < 0)) && prefs_.achievements)
        next = ach_title_;
    else if (!ach_wanted_.empty())
        next = ach_wanted_.front();
    if (next == 0)
        return;
    services_.achievements_prepare();
    ach_job_title_ = next;
    try
    {
        ach_job_ = std::async(std::launch::async, [this, next] { return services_.achievements(next); });
    }
    catch (const std::exception &)
    {
        ach_summaries_[next] = {};
    }
}

// ---------------------------------------------------------------- all games

void Launcher::enter_achievements()
{
    prefs_ = services_.preferences();
    settle_achievements();
    // What is shown is read again: a game may have been played since.
    ach_summaries_.clear();
    ach_choosing_ = 0;
    list_achievement_games();
    ach_rows_.visible = painted() ? page::kRows : kAllShown;
    ach_rows_.pitch = look_style() != nullptr ? kWide.pitch : painted() ? page::places().pitch : kAllPitch;
    ach_rows_.reset(static_cast<int>(ach_games_.size()), 0);
}

// The game's name and cover: the Library's while it is installed, else the name its list has.
void Launcher::achievement_game(std::uint64_t title_id, std::string *name, std::string *cover) const
{
    for (const Game &game : games_)
        if (game.title_id != 0 && base_title(game.title_id) == base_title(title_id))
        {
            *name = game.name;
            *cover = game.cover;
            return;
        }
    const AchievementSummary *summary = achievement_summary(title_id);
    *name = summary != nullptr ? summary->name : std::string{};
    cover->clear();
}

// The saves of one game, each a row as when they are shown apart (0: all games again).
void Launcher::choose_achievement_save(std::uint64_t title_id)
{
    const std::uint64_t from = title_id != 0 ? title_id : ach_choosing_;
    ach_choosing_ = title_id;
    list_achievement_games();
    const auto at = std::find_if(ach_games_.begin(), ach_games_.end(), [from](const AchievementRow &row) { return row.of.title_id == from; });
    ach_rows_.reset(static_cast<int>(ach_games_.size()), at != ach_games_.end() ? static_cast<int>(at - ach_games_.begin()) : 0);
    cue(title_id != 0 ? Cue::open : Cue::back);
}

void Launcher::press_achievements(Key key)
{
    const int count = static_cast<int>(ach_games_.size());
    switch (key)
    {
    case Key::circle:
        if (ach_choosing_ != 0) // back to all games, on the one it was
            return choose_achievement_save(0);
        return to_page_bar(key);
    case Key::up:
    case Key::down:
        if (key == Key::up && (count == 0 || ach_rows_.selected == 0))
            return to_page_bar(key);
        if (ach_rows_.move(key == Key::down ? 1 : -1))
            cue(Cue::focus);
        return;
    case Key::cross:
    {
        if (count == 0)
        {
            cue(Cue::error);
            return;
        }
        const AchievementRow &row = ach_games_[static_cast<std::size_t>(ach_rows_.selected)];
        std::string name, art;
        achievement_row(row, &name, &art);
        if (row.together > 0) // first which of its saves
            return choose_achievement_save(row.of.title_id);
        open_achievements(row.of.title_id, name, art, Modal::none, &row.of.save);
        return;
    }
    case Key::square:
        return group_achievement_games();
    case Key::options:
        return open_packs(0);
    default:
        return;
    }
}

void Launcher::draw_achievements_screen(Canvas &c)
{
    gfx::DrawList &list = c.list;
    const int count = static_cast<int>(ach_games_.size());
    if (painted())
    {
        draw_achievements_painted(c);
        draw_achievements_hints(c);
        return;
    }
    const bool beside = carrier_here();
    const AchievementPlaces &at = beside ? kBeside : kAlone;
    const Rect panel{kAllPanel.x, kAllPanel.y, at.wide, kAllPanel.h};
    glass(c, panel, 26.0f, th().panel.with_alpha(0.80f), th().panel_edge.with_alpha(0.55f));
    const float left = kAllPanel.x + layout::kPad;
    const float width = panel.w - 2.0f * layout::kPad;
    if (count == 0)
    {
        text_shrink(c,
                    prefs_.achievements ? tr("Achievements show here once you have played a game that has a list.") :
                                          tr("Achievements are turned off. Turn them on in Settings."),
                    panel.x + panel.w * 0.5f, baseline(kAllPanel.y + 300.0f, 40.0f, th().size_text), th().size_text, th().copy, width,
                    Align::center);
    }
    else
    {
        list.push_clip({kAllPanel.x + 4.0f, kAllTop - 12.0f, panel.w - 8.0f, kAllPitch * kAllShown + 8.0f});
        const Plate style = in_group(list_plate(), kAllPitch - kAllRow);
        const auto row_rect = [&](int row) -> Rect {
            return {left, kAllTop + static_cast<float>(row) * kAllPitch - ach_rows_.scroll(), width, kAllRow};
        };
        for (int row = ach_rows_.first_row(); row <= ach_rows_.last_row(); ++row)
            plate_rest(c, style, row_rect(row), row + 1 == count);
        const Rect chosen{left, kAllTop + ach_rows_.cursor() - ach_rows_.scroll(), width, kAllRow};
        if (!page_bar_focus_)
            plate_focus(c, style, chosen, 1.0f);
        for (int row = ach_rows_.first_row(); row <= ach_rows_.last_row(); ++row)
        {
            const AchievementRow &game = ach_games_[static_cast<std::size_t>(row)];
            const Rect r = row_rect(row);
            list.push_opacity(ach_rows_.row_alpha(row, kAllRow));
            std::string name, art;
            const bool version = achievement_row(game, &name, &art);
            cover(c, art, {r.x + 12.0f, r.y + 12.0f, 72.0f, 72.0f}, 10.0f);
            const view::Counts *counts = achievement_counts(game);
            const TwoLines lines = two_lines(r.y, r.h, th().size_text, th().size_small);
            const float x = r.x + 104.0f;
            const float room = version && !beside ? 1180.0f : at.name;
            text_fit(c, name.empty() ? std::string{tr("Reading…")} : keep_version(c, name, th().size_text, room), x, lines.first, th().size_text,
                     th().row_name, room);
            if (counts != nullptr)
            {
                const view::Tally &tally = counts->headline();
                if (tally.total == 0)
                    text_shrink(c, no_list_words(achievement_summary(game.of.title_id)->coming), x, lines.second, th().size_small,
                                th().meta, at.name);
                else
                {
                    tier_counts(c, tally, x, lines.second - th().size_small * 0.36f, 26.0f);
                    const float right = r.x + r.w - layout::kRowPad;
                    const float told = text(c, of_total(tally.earned, tally.total), right, lines.first, th().size_text, th().value, Align::right);
                    track(c, {right - at.track, lines.second - 14.0f, at.track, 10.0f}, share(tally));
                    if (!counts->headline_confirmed())
                        text_shrink(c, tr("Not confirmed yet"), beside ? right - told - 28.0f : right - 390.0f, beside ? lines.first : lines.second,
                                    th().size_small, th().meta, beside ? 220.0f : 300.0f, Align::right);
                }
            }
            list.pop_opacity();
        }
        list.pop_clip();
        scrollbar(c, ach_rows_, kAllPanel.x + panel.w - 20.0f, kAllTop, kAllPitch * kAllShown - 16.0f);
    }
    if (beside && modal_shown_ != Modal::achievements) // (a game's page that opens over this one has her)
    {
        draw_carrier(c);
        draw_carried_numbers(c);
    }
    draw_achievements_hints(c);
}

// The page in the painted looks: the games on the list's coat, the chosen one's count beside it.
void Launcher::draw_achievements_painted(Canvas &c)
{
    if (look_style() != nullptr)
        return draw_achievements_wide(c);
    gfx::DrawList &list = c.list;
    const page::Choice &choice = ach_choice_;
    const page::Places at = page::places();
    const int count = static_cast<int>(ach_games_.size());
    const bool ribbon = surfaces() == Surfaces::ribbon;
    page::list_page(c, ach_rows_, choice, count);
    if (count > 0)
        page::list_choice(c, choice, [&](int row) { return at.first + static_cast<float>(row) * at.pitch - ach_rows_.scroll(); }, at.first,
                          at.first + 5.0f * at.pitch);
    list.push_opacity(page::list_words(c));
    if (count == 0)
    {
        page::no_rows(c, prefs_.achievements ? tr("No games found.") : tr("Achievements"));
        list.pop_opacity();
        list.push_opacity(page::detail_words(c));
        page::paragraph(c,
                        prefs_.achievements ? tr("Achievements show here once you have played a game that has a list.") :
                                              tr("Achievements are turned off. Turn them on in Settings."),
                        page::detail_x(), ribbon ? 660.0f : 290.0f, 30.0f, 42.0f, th().title, page::detail_right() - page::detail_x(), 4);
        list.pop_opacity();
        return;
    }
    page::rows(c, ach_rows_, [&](int row, float y) {
        const AchievementRow &game = ach_games_[static_cast<std::size_t>(row)];
        std::string name, art;
        achievement_row(game, &name, &art);
        const float on = choice.on(row);
        page::row_picture(c, art, y, on);
        const view::Counts *counts = achievement_counts(game);
        std::string meta;
        if (counts != nullptr && counts->headline().total > 0)
            meta = of_total(counts->headline().earned, counts->headline().total);
        name = keep_version(c, name, 37.0f, page::row_right() - page::name_x() - 190.0f);
        page::row_words(c, name.empty() ? std::string{tr("Reading…")} : name, meta, y, on, choice.ink(row) * page::list_words(c), th().copy);
    });
    page::words(c, fill(tr("{0} of {1}"), {std::to_string(ach_rows_.selected + 1), std::to_string(count)}), page::row_right(), at.count, 24.0f,
                th().copy, 0.0f, 0.0f, Align::right);
    list.pop_opacity();

    // ---- the chosen game ----
    const AchievementRow &game = ach_games_[static_cast<std::size_t>(ach_rows_.selected)];
    const std::uint64_t title = game.of.title_id;
    std::string name, art;
    achievement_row(game, &name, &art);
    const float shown = tween::clamp01(choice.detail.value) * page::detail_words(c);
    page::draw_large(c, art, choice, shown);
    list.push_opacity(shown);
    const float line = ach_title_words_.draw(c, name.empty() ? std::string{tr("Reading…")} : name);
    const float x = ach_title_words_.x(), room = ach_title_words_.room();
    const view::Counts *counts = achievement_counts(game);
    float y = ribbon ? 638.0f : 640.0f;
    if (counts != nullptr && counts->headline().total == 0)
        page::paragraph(c, no_list_words(achievement_summary(title)->coming), page::detail_x(), y, 28.0f, 38.0f, th().title,
                        page::detail_right() - page::detail_x(), 2);
    else if (counts != nullptr)
    {
        const view::Tally &tally = counts->headline();
        page::words(c, counts->headline_confirmed() ? played_line(title).substr(0, played_line(title).find("  /  ")) :
                                                              std::string{tr("Not confirmed yet")},
                    x, line, 26.0f, ribbon ? marks().ink : th().value, 0.3f, room);
        page::progress(c, tr("Achievements"), of_total(tally.earned, tally.total), y, share(tally));
        y += 104.0f;
        // Its tiers: each mark, and how many of it.
        for (int tier = view::kTiers - 1; tier >= 0; --tier)
        {
            const auto i = static_cast<std::size_t>(tier);
            if (tally.tier_total[i] == 0)
                continue;
            achievement_mark(list, tier, page::detail_x() + 17.0f, y - 9.0f, 36.0f, tally.tier_earned[i] > 0);
            page::small_bar(c, page::detail_x() + 60.0f, page::detail_right() - 150.0f, y - 9.0f,
                            static_cast<float>(tally.tier_earned[i]) / static_cast<float>(tally.tier_total[i]));
            page::words(c, of_total(tally.tier_earned[i], tally.tier_total[i]), page::detail_right(), y, 26.0f, th().title, 0.3f, 0.0f,
                        Align::right);
            y += page::fact_pitch();
        }
    }
    list.pop_opacity();
}

// And in a character's look: a wide list, each game with all of its trophies, beside the character; at the foot what was won
// in all of them.
void Launcher::draw_achievements_wide(Canvas &c)
{
    using page::words;
    gfx::DrawList &list = c.list;
    const page::Choice &choice = ach_choice_;
    const int count = static_cast<int>(ach_games_.size());
    const Rect box{64.0f, 166.0f, 1128.0f, 772.0f};
    constexpr float kWordsEnd = 1120.0f; // where a row's words end
    c.foot_right = 1360.0f;
    shaped::panel(c, box);
    if (count == 0)
    {
        page::paragraph(c,
                        prefs_.achievements ? tr("Achievements show here once you have played a game that has a list.") :
                                              tr("Achievements are turned off. Turn them on in Settings."),
                        120.0f, 520.0f, 32.0f, 46.0f, th().title, kWordsEnd - 120.0f, 4);
        return;
    }
    page::list_choice(c, choice, [&](int row) { return kWide.first + static_cast<float>(row) * kWide.pitch - ach_rows_.scroll(); }, kWide.first,
                      kWide.first + 5.0f * kWide.pitch, page::kOpening, 142.5f, kWordsEnd + 56.0f);
    list.push_opacity(page::list_words(c));
    std::array<int, view::kTiers> won{};
    for (const std::uint64_t title : ach_titles_) // (one that several saves have is one)
        if (const AchievementSummary *summary = achievement_summary(title))
            for (std::size_t i = 0; i < won.size(); ++i)
                won[i] += summary->counts.headline().tier_earned[i];
    page::rows(c, ach_rows_, [&](int row, float y) {
        const AchievementRow &game = ach_games_[static_cast<std::size_t>(row)];
        std::string name, art;
        achievement_row(game, &name, &art);
        const float on = choice.on(row);
        page::picture(c, art, 154.0f, y, 76.0f, 0.14f, 0.0f, 0.0f, 0.0f);
        const OnMark ink(choice.ink(row) * page::list_words(c));
        const view::Counts *counts = achievement_counts(game);
        const view::Tally *tally = counts != nullptr && counts->headline().total > 0 ? &counts->headline() : nullptr;
        float room = kWordsEnd - 220.0f;
        if (tally != nullptr)
        {
            room -= words(c, of_total(tally->earned, tally->total), kWordsEnd, y - 9.0f, 28.0f, th().title, 0.2f + 0.6f * on, 0.0f, Align::right) + 28.0f;
            if (!counts->headline_confirmed())
                room -= words(c, tr("Not confirmed yet"), 220.0f + room, y - 9.0f, 24.0f, th().copy, 0.0f, 300.0f, Align::right) + 28.0f;
        }
        name = keep_version(c, name, 32.0f, room - 4.0f);
        words(c, name.empty() ? std::string{tr("Reading…")} : name, 220.0f, y - 9.0f, 30.0f + 2.0f * on, th().title, 0.3f + 0.8f * on, room);
        if (tally != nullptr)
        {
            float x = 218.0f;
            for (int tier = view::kTiers - 1; tier >= 0; --tier)
            {
                const auto i = static_cast<std::size_t>(tier);
                if (tally->tier_total[i] == 0)
                    continue;
                achievement_mark(list, tier, x + 18.0f, y + 21.0f, 34.0f, tally->tier_earned[i] > 0);
                words(c, of_total(tally->tier_earned[i], tally->tier_total[i]), x + 42.0f, y + 31.0f, 24.0f, th().title, 0.0f, 104.0f);
                x += 150.0f;
            }
            shaped::bar(c, {810.0f, y + 9.0f, 310.0f, 24.0f}, share(*tally));
        }
        else if (counts != nullptr)
            words(c, no_list_words(achievement_summary(game.of.title_id)->coming), 220.0f, y + 31.0f, 24.0f, th().copy, 0.0f, kWordsEnd - 220.0f);
    }, kWide);
    list.pop_opacity();
    if (modal_shown_ != Modal::achievements)
        draw_carrier(c);
    // ---- all that was won ----
    for (int tier = view::kTiers - 1; tier >= 0; --tier)
    {
        const float x = 1424.0f + 102.0f * static_cast<float>(view::kTiers - 1 - tier);
        achievement_mark(list, tier, x + 18.0f, 1002.0f, 34.0f, won[static_cast<std::size_t>(tier)] > 0);
        words(c, std::to_string(won[static_cast<std::size_t>(tier)]), x + 42.0f, 1012.0f, 28.0f, th().title, 0.0f, 58.0f);
    }
}

void Launcher::draw_achievements_hints(Canvas &c)
{
    std::vector<Hint> hints{{Pad::circle, TR("Back")}};
    if (!ach_games_.empty())
        hints.push_back({Pad::cross, TR("Open")});
    if (ach_several_ && ach_choosing_ == 0)
        hints.push_back({Pad::square, prefs_.achievement_groups ? TR("Show versions apart") : TR("Group versions")});
    if (prefs_.achievements && services_.packs() != nullptr)
    {
        if (painted())
            hints.push_back({Pad::options, TR("Get packs")});
        else
            draw_packs_way_in(c);
    }
    if (page_bar_focus_)
        hints = page_bar_hints();
    draw_hint_bar(c, hints);
}

// ---------------------------------------------------------------- a game's page

void Launcher::open_achievements(std::uint64_t title_id, const std::string &name, const std::string &cover, Modal back,
                                 const std::string *save)
{
    settle_achievements();
    ach_title_ = base_title(title_id);
    ach_name_ = name;
    ach_cover_ = cover;
    ach_back_ = back;
    ach_save_ = save != nullptr ? std::optional<std::string>{*save} : std::nullopt;
    ach_list_ = {};
    ach_counts_ = {};
    ach_ready_ = ach_again_ = false;
    ach_revealed_.clear();
    ach_entries_.clear();
    ach_asking_ = -1;
    ach_view_.visible = painted() ? page::kRows : kShown;
    ach_view_.pitch = painted() ? page::places().pitch : kPitch;
    ach_item_choice_.row = -1;
    ach_view_.wrap = false;
    ach_view_.reset(0, 0);
    modal_ = modal_shown_ = Modal::achievements;
    message_.clear();
    cue(Cue::open);
}

// The rows again (read, or another order or filter): the first item is chosen.
void Launcher::arrange_achievements()
{
    ach_entries_ = achievement_saves_shown() == 1 && ach_filter_ == view::Filter::all ?
                       view::earned_on_top(ach_list_.items, ach_sort_, ach_folded_) :
                       view::entries(ach_list_.items, ach_sort_, ach_filter_, achievement_saves_shown());
    // (The first rows are headings: the item under them, with the headings still in the window.)
    ach_view_.reset(static_cast<int>(ach_entries_.size()), view::step_item(ach_entries_, 0, 1, false));
}

void Launcher::press_achievement_page(Key key)
{
    if (ach_asking_ >= 0)
    {
        switch (key)
        {
        case Key::up:
        case Key::down:
            play(ach_reveal_.move(key == Key::down ? 1 : -1));
            return;
        case Key::cross:
            if (!still_hidden(ach_asking_))
                answer_aside();
            else
            {
                if (ach_reveal_.selected() == 1)
                    ach_revealed_.push_back(ach_asking_);
                cue(ach_reveal_.selected() == 1 ? Cue::select : Cue::back);
            }
            ach_reveal_.close();
            ach_asking_ = -1;
            return;
        case Key::circle:
            cue(Cue::modal_close);
            ach_reveal_.close();
            ach_asking_ = -1;
            return;
        default:
            return;
        }
    }
    const int count = static_cast<int>(ach_entries_.size());
    switch (key)
    {
    case Key::circle:
        if (ach_back_ == Modal::game)
        {
            modal_ = modal_shown_ = Modal::game;
            page_dirty_ = true;
            cue(Cue::back);
        }
        else
            close_modal();
        return;
    case Key::up:
    case Key::down:
    case Key::l1:
    case Key::r1:
    {
        if (count == 0)
            return;
        const bool paged = key == Key::l1 || key == Key::r1;
        const int step = key == Key::down || key == Key::r1 ? 1 : -1;
        int row = ach_view_.selected;
        for (int i = 0; i < (paged ? ach_view_.visible - 1 : 1); ++i)
            row = view::step_item(ach_entries_, row, step, !paged);
        if (row == ach_view_.selected)
            return;
        ach_view_.move(row - ach_view_.selected);
        // On the first item of a group at the window's top, its headings come into view with it.
        int headings = 0;
        while (headings < row && ach_entries_[static_cast<std::size_t>(row - headings - 1)].item < 0)
            ++headings;
        if (headings > 0)
        {
            ach_view_.move(-headings);
            ach_view_.move(headings);
        }
        cue(paged ? Cue::page : Cue::focus);
        return;
    }
    case Key::left:
    case Key::right:
    {
        // The earned ones put away, or shown again.
        const bool fold = key == Key::left;
        if (!ach_ready_ || fold == ach_folded_ || ach_entries_.empty() || ach_entries_.front().heading != view::kEarned)
            return;
        ach_folded_ = fold;
        arrange_achievements();
        cue(Cue::toggle);
        return;
    }
    case Key::options:
        return open_packs(ach_title_);
    case Key::l2:
    case Key::r2:
        return step_achievement_save(key == Key::r2 ? 1 : -1);
    case Key::square:
        if (!ach_ready_ || ach_list_.items.empty())
            return;
        ach_sort_ = static_cast<view::Sort>((static_cast<int>(ach_sort_) + 1) % view::kSorts);
        arrange_achievements();
        cue(Cue::toggle);
        return;
    case Key::triangle:
        if (!ach_ready_ || ach_list_.items.empty())
            return;
        ach_filter_ = static_cast<view::Filter>((static_cast<int>(ach_filter_) + 1) % view::kFilters);
        arrange_achievements();
        cue(Cue::toggle);
        return;
    case Key::cross:
    {
        const int item = chosen_achievement();
        if (item < 0 || (!still_hidden(item) && !can_set_aside(item)))
            return;
        ach_asking_ = item;
        ach_reveals_ = still_hidden(item);
        ach_reveal_.open(2, 0);
        cue(Cue::modal_open);
        return;
    }
    default:
        return;
    }
}

int Launcher::chosen_achievement() const
{
    const int row = ach_view_.selected;
    return row >= 0 && row < static_cast<int>(ach_entries_.size()) ? ach_entries_[static_cast<std::size_t>(row)].item : -1;
}

bool Launcher::still_hidden(int item) const
{
    const Achievement &a = ach_list_.items[static_cast<std::size_t>(item)];
    return a.hidden && !a.earned && std::find(ach_revealed_.begin(), ach_revealed_.end(), item) == ach_revealed_.end();
}

void Launcher::draw_achievement_row(Canvas &c, int item, const Rect &r)
{
    const float column = (carrier_here() ? kBeside : kAlone).right;
    const Achievement &a = ach_list_.items[static_cast<std::size_t>(item)];
    const bool hidden = still_hidden(item);
    const bool unavailable = !a.earned && !a.unavailable.empty();
    c.list.push_opacity(unavailable ? 0.45f : 1.0f);
    const float cx = r.x + 56.0f;
    const float cy = r.y + r.h * 0.5f;
    if (hidden)
        hidden_mark(c.list, cx, cy, 60.0f);
    else
        achievement_mark(c.list, view::tier_of(a.tier), cx, cy, 60.0f, a.earned);
    const float x = r.x + 112.0f;
    const float width = r.w - 112.0f - column - 2.0f * layout::kRowPad;
    const TwoLines lines = two_lines(r.y, r.h, th().size_text, th().size_small);
    text_fit(c, hidden ? std::string{tr("Hidden achievement")} : a.name, x, lines.first, th().size_text,
             a.earned ? th().title : th().row_name, width);
    std::string detail = hidden ? std::string{tr("Its description is shown once you earn it.")} : a.description;
    if (unavailable)
        detail = tr(view::plain_reason(a.unavailable));
    text_shrink(c, detail, x, lines.second, th().size_small, th().copy, width);
    const float right = r.x + r.w - layout::kRowPad;
    const float tag_cy = lines.first - th().size_text * 0.34f;
    float taken = 0.0f;
    if (a.after_cheats)
        taken = draw_tag(c, tr("with cheats"), right, tag_cy, th().muted, th().row_focus) + 16.0f;
    if (a.earned)
    {
        // What was already true when EglantinePS5 first looked was earned before that day.
        const std::string when = a.time <= 0  ? std::string{tr("Earned")} :
                                 a.existing   ? fill(tr("Found {0}"), {date_of(a.time)}) :
                                                date_of(a.time);
        text_shrink(c, when, right, lines.second, th().size_small, th().accent_pale, column, Align::right);
        draw_icon(c, Icon::check, {right - taken - 28.0f, tag_cy - 14.0f, 28.0f, 28.0f}, th().accent);
    }
    else if (a.target > 0 && !unavailable)
    {
        const double value = std::clamp(a.value, 0.0, a.target);
        text_shrink(c, progress_of(a), right, lines.second - 10.0f, th().size_small, th().value, column, Align::right);
        track(c, {right - 240.0f, lines.second, 240.0f, 6.0f}, static_cast<float>(value / a.target));
    }
    c.list.pop_opacity();
}

void Launcher::draw_achievement_page(Canvas &c, float open)
{
    gfx::DrawList &list = c.list;
    list.push_opacity(open);
    list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, (1.0f - open) * 16.0f * motion());

    const bool empty = ach_ready_ && ach_list_.items.empty();
    if (painted())
    {
        draw_achievement_page_painted(c);
        if (look_style() != nullptr)
            draw_carrier(c);
        draw_achievement_page_end(c, empty);
        return;
    }
    const bool beside = carrier_here();
    const float wide = (beside ? kBeside : kAlone).wide;
    const Rect head_box{kHead.x, kHead.y, wide, kHead.h}, list_box{kListPanel.x, kListPanel.y, wide, kListPanel.h};
    page_group(c, {kHead.x, kHead.y, wide, kListPanel.y + kListPanel.h - kHead.y});
    // ---- the header: the game, how far it is ----
    glass(c, head_box, 26.0f, th().panel.with_alpha(0.92f), th().panel_edge.with_alpha(0.55f));
    cover(c, ach_cover_, {kHead.x + 32.0f, kHead.y + 32.0f, 168.0f, 168.0f}, tok::kRadiusCard, 0.9f);
    const float x = kHead.x + 232.0f;
    const float right = kHead.x + wide - 40.0f;
    const view::Counts &counts = ach_counts_;
    const view::Tally &head = counts.headline();
    text_fit(c, ach_name_.empty() ? ach_list_.name : keep_version(c, ach_name_, th().size_heading, beside ? 600.0f : 900.0f), x, baseline(kHead.y + 30.0f, 48.0f, th().size_heading),
             th().size_heading, th().title, beside ? 600.0f : 900.0f);
    if (ach_ready_ && !ach_list_.items.empty())
    {
        text(c, of_total(head.earned, head.total), right, baseline(kHead.y + 30.0f, 56.0f, th().size_display),
             th().size_display, th().title, Align::right);
        track(c, {x, kHead.y + 100.0f, right - x, 12.0f}, share(head));
        tier_counts(c, head, x, kHead.y + 156.0f, 36.0f);
        std::string note;
        if (!counts.headline_confirmed())
            note = tr("Not confirmed yet");
        else if (counts.unconfirmed.total > 0)
            note = fill(tr("Not confirmed yet: {0}"),
                        {of_total(counts.unconfirmed.earned, counts.unconfirmed.total)});
        if (!note.empty())
            text_shrink(c, note, right, baseline(kHead.y + (beside ? 174.0f : 140.0f), 32.0f, th().size_small), th().size_small, th().meta,
                        beside ? 400.0f : 520.0f, Align::right);
    }

    if (crafted()) // a line under the order and the filter too
        glass(c, {kHead.x, kHead.y + kHead.h + 4.0f, wide, kListPanel.y - kHead.y - kHead.h - 8.0f}, 0.0f, th().panel,
              th().panel_edge);
    if (ach_ready_ && !empty)
    {
        text_shrink(c, achievement_options(), kListPanel.x + 32.0f, baseline(kOptionsTop, 40.0f, th().size_small), th().size_small,
                    th().copy, beside ? 900.0f : 1200.0f);
        int position = 0, total = 0;
        for (int row = 0; row < static_cast<int>(ach_entries_.size()); ++row)
            if (ach_entries_[static_cast<std::size_t>(row)].item >= 0)
            {
                ++total;
                if (row <= ach_view_.selected)
                    ++position;
            }
        if (total > 0)
            text(c, list_position(position, total), kListPanel.x + wide - 32.0f,
                 baseline(kOptionsTop, 40.0f, th().size_small), th().size_small, th().accent_pale, Align::right);
    }

    // ---- the list ----
    glass(c, list_box, 26.0f, th().panel.with_alpha(0.86f), th().panel_edge.with_alpha(0.55f));
    const float left = kListPanel.x + layout::kPad;
    const float width = wide - 2.0f * layout::kPad;
    const auto middle = [&](const std::string &line) {
        text_shrink(c, line, kListPanel.x + wide * 0.5f, baseline(kListPanel.y + 260.0f, 40.0f, th().size_text), th().size_text, th().copy,
                    width, Align::center);
    };
    if (!prefs_.achievements)
        middle(tr("Achievements are turned off. Turn them on in Settings."));
    else if (!ach_ready_)
        middle(tr("Reading…"));
    else if (empty)
        middle(no_list_words(ach_list_.coming));
    else if (ach_entries_.empty())
        middle(ach_filter_ == view::Filter::earned ? tr("Nothing earned yet.") : tr("Nothing left to earn."));
    else
    {
        list.push_clip({kListPanel.x + 4.0f, kListTop - 10.0f, wide - 8.0f, kPitch * kShown + 4.0f});
        const auto row_rect = [&](int row) -> Rect {
            return {left, kListTop + static_cast<float>(row) * kPitch - ach_view_.scroll(), width, kRow};
        };
        const Plate style = in_group(list_plate(), kPitch - kRow);
        const auto item_at = [&](int row) {
            return row >= 0 && row < static_cast<int>(ach_entries_.size()) &&
                   ach_entries_[static_cast<std::size_t>(row)].item >= 0;
        };
        for (int row = ach_view_.first_row(); row <= ach_view_.last_row(); ++row)
            if (item_at(row))
                plate_rest(c, style, row_rect(row), !item_at(row + 1));
        const Rect chosen{left, kListTop + ach_view_.cursor() - ach_view_.scroll(), width, kRow};
        plate_focus(c, style, chosen, 1.0f);
        for (int row = ach_view_.first_row(); row <= ach_view_.last_row(); ++row)
        {
            const view::Entry &entry = ach_entries_[static_cast<std::size_t>(row)];
            const Rect r = row_rect(row);
            list.push_opacity(ach_view_.row_alpha(row, kRow));
            if (entry.item >= 0)
                draw_achievement_row(c, entry.item, r);
            else
            {
                const std::string note = achievement_heading_note(entry.heading);
                const bool alone = note.empty();
                if (entry.under >= 0)
                {
                    // A version: marked, with how far it is; and close under it what its first group is.
                    list.rounded_rect({r.x + 8.0f, r.y + 12.0f, 6.0f, 34.0f}, 3.0f, th().accent);
                    const float line = baseline(r.y + 10.0f, 38.0f, th().size_heading);
                    const float told = text(c, note, r.x + r.w - layout::kRowPad, line, th().size_text, th().accent_pale, Align::right);
                    text_shrink(c, achievement_heading(entry.heading), r.x + 30.0f, line, th().size_heading, th().accent_pale, width - told - 90.0f,
                                Align::left, 0.0f, kShrink, 0.6f);
                    text_shrink(c, achievement_heading(entry.under), r.x + 30.0f, baseline(r.y + 62.0f, 30.0f, th().size_small), th().size_small,
                                th().copy, width - 60.0f);
                    list.pop_opacity();
                    continue;
                }
                const TwoLines lines =
                    // (Low in its place: a heading belongs to what is under it.)
                two_lines(r.y + (alone ? 40.0f : 16.0f), r.h - (alone ? 40.0f : 16.0f), th().size_heading,
                          th().size_small, !alone);
                text_shrink(c, achievement_heading(entry.heading), r.x + 8.0f, lines.first,
                            th().size_heading, th().title, width);
                if (!alone)
                    text_shrink(c, note, r.x + 8.0f, lines.second,
                                th().size_small, th().copy, width);
            }
            list.pop_opacity();
        }
        list.pop_clip();
        scrollbar(c, ach_view_, kListPanel.x + wide - 20.0f, kListTop, kPitch * kShown - 12.0f);
    }
    if (beside)
    {
        draw_carrier(c);
        draw_carried_numbers(c);
    }
    draw_achievement_page_end(c, empty);
}

// A game's list in the painted looks: its achievements on the list's coat, the chosen one beside it.
void Launcher::draw_achievement_page_painted(Canvas &c)
{
    gfx::DrawList &list = c.list;
    const bool there = look_style() != nullptr && carrier_here();
    const page::Beside narrow(there);
    const page::Choice &choice = ach_item_choice_;
    const page::Places at = page::places();
    const int count = static_cast<int>(ach_entries_.size());
    const bool ribbon = surfaces() == Surfaces::ribbon, rows_there = prefs_.achievements && ach_ready_ && count > 0;
    const float right = page::detail_right();
    page::corner_splash(c, 1.0f);
    page::header(c, tr("Achievements"), ach_name_.empty() ? ach_list_.name : keep_version(c, ach_name_, 40.0f, 860.0f));
    if (ach_ready_ && !ach_list_.items.empty())
        page::side_note(c, achievement_options());
    page::list_page(c, ach_view_, choice, rows_there ? count : 0);
    if (rows_there)
        page::list_choice(c, choice, [&](int row) { return at.first + static_cast<float>(row) * at.pitch - ach_view_.scroll(); }, at.first,
                          at.first + 5.0f * at.pitch);
    list.push_opacity(page::list_words(c));
    if (!rows_there)
        page::no_rows(c, !prefs_.achievements ? tr("Achievements are turned off. Turn them on in Settings.") :
                         !ach_ready_          ? tr("Reading…") :
                         ach_list_.items.empty() ? no_list_words(ach_list_.coming) :
                         ach_filter_ == view::Filter::earned ? tr("Nothing earned yet.") : tr("Nothing left to earn."));
    else
    {
        page::rows(c, ach_view_, [&](int row, float y) {
            const view::Entry &entry = ach_entries_[static_cast<std::size_t>(row)];
            if (entry.item < 0)
            {
                // (Low in its place: a heading belongs to what is under it.)
                const std::string note = achievement_heading_note(entry.heading);
                if (entry.under >= 0)
                {
                    // A version: marked, with how far it is; and close under it what its first group is.
                    const float x = page::words_x() + 24.0f;
                    list.rounded_rect({page::words_x(), y - 32.0f, 7.0f, 38.0f}, 3.0f, th().accent);
                    const float told = page::words(c, note, page::row_right(), y - 2.0f, 26.0f, th().title, 0.3f, 0.0f, Align::right);
                    page::words(c, achievement_heading(entry.heading), x, y, 38.0f, th().title, 1.2f, page::row_right() - x - told - 28.0f);
                    page::words(c, achievement_heading(entry.under), x, y + 36.0f, 24.0f, th().accent_pale, 0.3f, page::row_right() - x);
                    return;
                }
                page::words(c, achievement_heading(entry.heading), page::words_x(), y + (note.empty() ? 16.0f : 0.0f), 34.0f,
                            th().accent_pale, 0.9f, page::row_right() - page::words_x());
                if (!note.empty())
                    page::words(c, note, page::words_x(), y + 32.0f, 22.0f, th().copy, 0.0f,
                                page::row_right() - page::words_x());
                return;
            }
            const Achievement &a = ach_list_.items[static_cast<std::size_t>(entry.item)];
            const bool hidden = still_hidden(entry.item), unavailable = !a.earned && !a.unavailable.empty();
            const float on = choice.on(row), inked = choice.ink(row) * page::list_words(c), size = 60.0f + 12.0f * on;
            list.push_opacity(unavailable ? 0.45f + 0.55f * on : 1.0f);
            // (On the bright paint the metal lies on a dark round, or bronze would not show.)
            if (on > 0.0f && look_style() == nullptr)
                list.circle(page::cover_x(), y, size * 0.62f, Color{th().base.r, th().base.g, th().base.b, on});
            {
                const OnMark bright(look_style() != nullptr && on > 0.5f);
                if (hidden)
                    hidden_mark(list, page::cover_x(), y, size);
                else
                    achievement_mark(list, view::tier_of(a.tier), page::cover_x(), y, size, a.earned);
            }
            std::string meta;
            if (!a.earned && a.target > 0 && !unavailable)
                meta = progress_of(a);
            // Its name, and what there is to do for it.
            const float end = page::row_right() - (a.earned ? 46.0f : 0.0f);
            page::row_words(c, hidden ? std::string{tr("Hidden achievement")} : a.name, meta, y - 17.0f, on, inked, th().copy, page::name_x(), end);
            const std::string about = unavailable ? std::string{tr(view::plain_reason(a.unavailable))} :
                                      hidden      ? std::string{tr("Its description is shown once you earn it.")} : a.description;
            text_fit(c, about, page::name_x(), y + 27.0f, 22.0f, gfx::mix(th().copy, marks().ink, inked), end - page::name_x());
            if (a.earned)
                draw_icon(c, Icon::check, {page::row_right() - 32.0f, y - 16.0f, 32.0f, 32.0f}, gfx::mix(th().accent_pale, marks().ink, inked), 3.4f);
            list.pop_opacity();
        });
        int position = 0, total = 0;
        for (int row = 0; row < count; ++row)
            if (ach_entries_[static_cast<std::size_t>(row)].item >= 0)
            {
                ++total;
                position += row <= ach_view_.selected ? 1 : 0;
            }
        page::words(c, fill(tr("{0} of {1}"), {std::to_string(position), std::to_string(total)}), page::row_right(), at.count, 24.0f, th().copy, 0.0f,
                    0.0f, Align::right);
    }
    list.pop_opacity();

    // ---- the chosen one, and how far the game is ----
    const OnGround beside(Lies::side);
    const int item = rows_there ? chosen_achievement() : -1;
    const float shown = tween::clamp01(choice.detail.value) * page::detail_words(c);
    page::draw_large(c, ach_cover_, choice, page::detail_words(c));
    const bool ink = surfaces() == Surfaces::ink; // (its splash lies under the picture: the words start below that)
    float y = ribbon ? 632.0f : ink ? 700.0f : there ? 590.0f : 624.0f;
    if (item >= 0)
    {
        const Achievement &a = ach_list_.items[static_cast<std::size_t>(item)];
        const bool hidden = still_hidden(item), unavailable = !a.earned && !a.unavailable.empty();
        list.push_opacity(shown);
        const float line = ach_title_words_.draw(c, hidden ? std::string{tr("Hidden achievement")} : a.name);
        const float x = ach_title_words_.x(), room = ach_title_words_.room();
        std::string state;
        if (a.earned)
            state = a.time <= 0 ? std::string{tr("Earned")} : a.existing ? fill(tr("Found {0}"), {date_of(a.time)}) : date_of(a.time);
        else if (a.target > 0 && !unavailable)
            state = progress_of(a);
        if (a.after_cheats)
            state += (state.empty() ? "" : "  \xC2\xB7  ") + std::string{tr("with cheats")};
        page::words(c, state, x, line, 26.0f, ribbon ? marks().ink : th().value, 0.3f, room);
        int lines = ink ? 2 : 3;
        if (const std::string note = playing_note(item); !note.empty())
        {
            const float at = line + (state.empty() ? 0.0f : 40.0f);
            page::paragraph(c, note, x, at, 22.0f, 30.0f, th().copy, room, there ? 3 : 4);
            // (Beside her both stand in one column: what there is to do comes under the note.)
            if (there)
                y = std::max(y, at + 3.0f * 30.0f + 16.0f), lines = std::clamp(static_cast<int>((710.0f - y) / 38.0f) + 1, 1, 3);
        }
        page::paragraph(c, unavailable ? std::string{tr(view::plain_reason(a.unavailable))} :
                           hidden      ? std::string{tr("Its description is shown once you earn it.")} : a.description,
                        page::detail_x(), y, 28.0f, 38.0f, th().title, right - page::detail_x(), lines);
        list.pop_opacity();
    }
    if (!ach_ready_ || ach_list_.items.empty())
        return;
    list.push_opacity(page::detail_words(c));
    const view::Counts &counts = ach_counts_;
    const view::Tally &head = counts.headline();
    y = ink ? 784.0f : there ? 734.0f : 758.0f;
    page::progress(c, tr("Achievements"), of_total(head.earned, head.total), y, share(head));
    float x = page::detail_x();
    y += ink ? 86.0f : 92.0f;
    for (int tier = view::kTiers - 1; tier >= 0; --tier)
    {
        const auto i = static_cast<std::size_t>(tier);
        if (head.tier_total[i] == 0)
            continue;
        achievement_mark(list, tier, x + 17.0f, y - 9.0f, 34.0f, head.tier_earned[i] > 0);
        x += 44.0f;
        x += page::words(c, of_total(head.tier_earned[i], head.tier_total[i]), x, y, 26.0f, th().title, 0.3f) + 40.0f;
        if (there && tier == 2) // (two and two: there is less room)
            x = page::detail_x(), y += 44.0f;
        else if (there)
            x = page::detail_x() + 200.0f;
    }
    const std::string note = !counts.headline_confirmed() ? std::string{tr("Not confirmed yet")} :
                             counts.unconfirmed.total > 0 ? fill(tr("Not confirmed yet: {0}"),
                                                                 {of_total(counts.unconfirmed.earned, counts.unconfirmed.total)}) : std::string{};
    if (!note.empty())
        page::words(c, note, page::detail_x(), y + (ink ? 36.0f : 42.0f), 24.0f, th().copy, 0.0f, right - page::detail_x());
    list.pop_opacity();
}

void Launcher::draw_achievement_page_end(Canvas &c, bool empty)
{
    gfx::DrawList &list = c.list;
    std::vector<Hint> hints{{Pad::circle, TR("Back")}};
    if (ach_ready_ && !empty)
    {
        hints.push_back({Pad::square, TR("Sort")});
        hints.push_back({Pad::triangle, TR("Filter")});
        hints.push_back({Pad::l1, TR("Page"), Pad::r1});
        if (!ach_entries_.empty() && ach_entries_.front().heading == view::kEarned)
            hints.push_back({Pad::leftright, ach_folded_ ? TR("Show earned") : TR("Hide earned")});
        if (achievement_saves_shown() > 1)
            hints.push_back({Pad::l2, TR("Version"), Pad::r2});
        const int item = chosen_achievement();
        if (item >= 0 && still_hidden(item))
            hints.push_back({Pad::cross, TR("Reveal")});
        else if (can_set_aside(item))
            hints.push_back({Pad::cross, ach_list_.items[static_cast<std::size_t>(item)].aside ? TR("Move back") : TR("Can't earn it")});
    }
    if (prefs_.achievements && services_.packs() != nullptr)
        hints.push_back({Pad::options, TR("Get packs")});
    draw_hint_bar(c, hints, painted() || chosen_achievement() < 0 ? std::string{} : playing_note(chosen_achievement()));
    list.pop_transform();
    list.pop_opacity();

    if (ach_reveal_.shown() && !ach_reveals_)
        draw_aside_question(c);
    else if (ach_reveal_.shown())
    {
        std::vector<DialogRow> rows(2);
        rows[0].title = tr("Keep it hidden");
        rows[1].title = tr("Show it");
        static constexpr Hint kHints[] = {{Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
        ach_reveal_.draw(c, tr("Show this hidden achievement?"), tr("It may spoil part of the game."), rows,
                         kHints);
    }
}

} // namespace pe::ui
