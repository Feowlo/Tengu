// EglantinePS5 - Launcher library: the game list, its details and per-game settings.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"
#include "pe/ui/achievement_icons.hpp"
#include "pe/ui/layout.hpp"

#include "pe/core/log.hpp"

#include <algorithm>
#include <deque>
#include <array>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <exception>
#include <string>

namespace pe::ui
{

using audio::Cue;

namespace
{

// The panes of layout.hpp: the games at the left, the chosen one at the right.
constexpr Rect kListPanel = layout::kListPane;
constexpr Rect kDetailPanel = layout::kDetailPane;
constexpr Rect kWindow{layout::kListLeft, layout::kListTop, layout::kListWidth, 96.0f * 5.0f + 78.0f};
constexpr float kRowHeight = 78.0f;

} // namespace

void Launcher::start_scan()
{
    if (!scan_.valid() && home_.setup_ready)
        scan_ = std::async(std::launch::async, [this] { return services_.games(); });
}

// A game's name as it is shown: with the characters a font has, the launcher's own or the
// console's. One with nothing left that says anything (a name in a script no font here has, or
// on a console whose fonts could not be read) is replaced by the name its file gives, rather than
// drawn as question marks.
static std::string shown_name(const gfx::Font *font, const std::string &name, const std::string &file)
{
    if (font == nullptr || name.empty() || font->can_draw(name))
        return name;
    std::string kept;
    for (const char c : font->drawable(name))
        if (c != ' ' || (!kept.empty() && kept.back() != ' '))
            kept += c;
    while (!kept.empty() && kept.back() == ' ')
        kept.pop_back();
    const bool says = std::any_of(kept.begin(), kept.end(), [](char c)
                                  { return std::isalnum(static_cast<unsigned char>(c)) != 0 ||
                                           static_cast<unsigned char>(c) >= 0x80; });
    if (says)
        return kept;
    const std::string stem = file.substr(0, file.find_last_of('.'));
    return stem.empty() ? name : stem;
}

void Launcher::finish_scan(bool wait)
{
    if (!scan_.valid())
        return;
    if (!wait && scan_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
    try
    {
        apply_games(scan_.get());
    }
    catch (const std::exception &error)
    {
        sys::log("game list: %s", error.what());
        games_loaded_ = true; // the list stays as it was
    }
}

void Launcher::apply_games(std::vector<Game> games)
{
    // The same games in the same order (the usual case) keep the list where it is; otherwise
    // the selection follows its game.
    bool same = games_loaded_ && games.size() == games_.size();
    for (std::size_t i = 0; same && i < games.size(); ++i)
        same = games[i].file == games_[i].file;
    const std::string selected = library_.selected < static_cast<int>(games_.size()) ?
                                     games_[static_cast<std::size_t>(library_.selected)].file :
                                     std::string{};
    games_ = std::move(games);
    home_cache_valid_ = false; // Home's row is every game
    for (Game &game : games_)
        game.name = shown_name(fonts_.font, game.name, game.file);
    games_loaded_ = true;
    for (Game &game : games_)
        if (game.title_id != 0)
            count_mods(game, services_.mods(game.title_id));
    if (!same)
    {
        int index = 0;
        for (int i = 0; i < static_cast<int>(games_.size()); ++i)
            if (games_[static_cast<std::size_t>(i)].file == selected)
                index = i;
        library_.reset(static_cast<int>(games_.size()), index);
        refresh_selected_game();
    }
    name_home_games();
}

void Launcher::take_squares(float dt)
{
    squares_age_ += dt;
    if (squares_age_ < 0.5f)
        return;
    squares_age_ = 0.0f;
    for (Game &game : games_)
    {
        if (game.remote || game.title_id == 0 || !game.cover.empty())
            continue;
        game.cover = services_.square(game.title_id);
        if (game.cover.empty())
            continue;
        for (Recent &recent : home_.recents)
            if (recent.file == game.file && recent.cover.empty())
                recent.cover = game.cover;
        home_cache_valid_ = false;
    }
}

void Launcher::name_home_games()
{
    // Games carry their own names; until one has been read the home screen names it by its file.
    for (const Game &game : games_)
    {
        if (game.file == home_.last_file)
            home_.last_title = game.name;
        for (Recent &recent : home_.recents)
            if (recent.file == game.file)
                recent.title = game.name;
    }
    home_cache_valid_ = false;
}

void Launcher::read_home()
{
    home_ = services_.home();
    home_cache_valid_ = false;
    home_.last_title = shown_name(fonts_.font, home_.last_title, home_.last_file);
    for (Recent &recent : home_.recents)
        recent.title = shown_name(fonts_.font, recent.title, recent.file);
    if (home_.last_title_id == 0)
        return;
    const std::vector<Mod> mods = services_.mods(home_.last_title_id);
    home_.last_mods = static_cast<int>(mods.size());
    // With the game's Mods switch off none of them is on.
    const bool enabled = mods.empty() || services_.mods_enabled(home_.last_title_id);
    home_.last_mods_on = !enabled ? 0 : static_cast<int>(
        std::count_if(mods.begin(), mods.end(), [](const Mod &mod) { return mod.enabled && !mod.left_out; }));
}

void Launcher::check_games_present()
{
    // The home screen: its game, or one of its recent ones, is gone. Its focus stays where it can.
    if (screen_ == Screen::home && modal_ == Modal::none)
    {
        bool gone = home_.last_exists && !services_.game_exists(home_.last_file);
        for (const Recent &recent : home_.recents)
            gone = gone || !services_.game_exists(recent.file);
        if (gone)
        {
            read_home();
            const int count = static_cast<int>(home_entries().size());
            home_pick_ = std::clamp(home_pick_, 0, std::max(0, count - 1));
            home_shown_ = home_pick_;
            home_shown_before_ = -1;
            home_summary_file_.clear();
            const std::vector<Rect> items = home_items();
            if (home_focus_ < 0 || home_focus_ >= static_cast<int>(items.size()) ||
                items[static_cast<std::size_t>(home_focus_)].w <= 0.0f)
                home_focus_ = 0;
        }
    }
    // The Library's list, whatever screen shows: a game's own dialogs stay with their game.
    if (modal_ == Modal::none)
        drop_missing_games();
}

bool Launcher::drop_missing_games()
{
    if (!games_loaded_)
        return false;
    const std::string selected =
        library_.selected < static_cast<int>(games_.size()) ? games_[static_cast<std::size_t>(library_.selected)].file :
                                                              std::string{};
    // A game on download sources has no file yet: it leaves when their lists do not have it.
    const auto gone = std::remove_if(games_.begin(), games_.end(), [this](const Game &game)
                                     { return !game.remote && !services_.game_exists(game.file); });
    if (gone == games_.end())
        return false;
    games_.erase(gone, games_.end());
    home_cache_valid_ = false;
    // The selection stays on its game, or on the one that took its place.
    int index = std::min(library_.selected, std::max(0, static_cast<int>(games_.size()) - 1));
    for (int i = 0; i < static_cast<int>(games_.size()); ++i)
        if (games_[static_cast<std::size_t>(i)].file == selected)
            index = i;
    library_.reset(static_cast<int>(games_.size()), index);
    refresh_selected_game();
    return true;
}

void Launcher::count_mods(Game &game, const std::vector<Mod> &mods)
{
    game.mods = static_cast<int>(mods.size());
    // The game's Mods switch (the Library's) comes first: off, none of its mods is used, whatever
    // their own switches say.
    game.mods_enabled = mods.empty() || services_.mods_enabled(game.title_id);
    game.mods_on = !game.mods_enabled ? 0 : static_cast<int>(
        std::count_if(mods.begin(), mods.end(), [](const Mod &mod) { return mod.enabled && !mod.left_out; }));
    // The home screen says the same of its game.
    if (game.file == home_.last_file && home_.last_title_id != 0)
    {
        home_.last_mods = game.mods;
        home_.last_mods_on = game.mods_on;
    }
}

void Launcher::read_mods(Game &game)
{
    mods_ = services_.mods(game.title_id);
    loose_mods_ = services_.loose_mods();
    count_mods(game, mods_);
    mod_list_.clear();
    cheats_any_ = false;
    const bool cheats = mods_tab_ == tab_cheats;
    const auto lower = [](std::string text) {
        for (char &c : text)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return text;
    };
    const std::string wanted = lower(cheat_search_);
    // Whether a cheat (or a mod that is one) is listed with the search and the choice of which.
    const auto listed = [&](const std::string &name, bool on, bool fits, bool downloaded) {
        if (!wanted.empty() && lower(name).find(wanted) == std::string::npos)
            return false;
        return cheat_show_ == 1 ? on : cheat_show_ == 2 ? fits : cheat_show_ == 3 ? downloaded :
               cheat_show_ == 4 ? !downloaded : true;
    };
    for (int mod = 0; mod < static_cast<int>(mods_.size()); ++mod)
    {
        const Mod &each = mods_[static_cast<std::size_t>(mod)];
        if (cheats ? !each.cheats_only && each.cheats.empty() : each.cheats_only && each.site == 0)
            continue;
        cheats_any_ |= cheats;
        std::vector<int> shown;
        for (int cheat = 0; cheats && cheat < static_cast<int>(each.cheats.size()); ++cheat)
        {
            const Cheat &one = each.cheats[static_cast<std::size_t>(cheat)];
            if (listed(one.name, one.enabled && each.enabled, one.fits, each.database))
                shown.push_back(cheat);
        }
        if (cheats && shown.empty())
        {
            const bool all = wanted.empty() && cheat_show_ == 0;
            if (each.cheats.empty() ? !listed(each.name, each.enabled, each.fit != Fit::no, each.database) : !all)
                continue;
        }
        if (cheat_sort_ == 1)
            std::stable_sort(shown.begin(), shown.end(), [&](int a, int b) {
                return lower(each.cheats[static_cast<std::size_t>(a)].name) <
                       lower(each.cheats[static_cast<std::size_t>(b)].name);
            });
        mod_list_.push_back({mod, -1, -1});
        for (const int cheat : shown)
            mod_list_.push_back({mod, cheat, -1});
    }
    cheats_over_ = services_.too_many_cheats(game.title_id);
    for (int loose = 0; !cheats && loose < static_cast<int>(loose_mods_.size()); ++loose)
        mod_list_.push_back({0, -1, loose});
    paused_ = cheats || !services_.browse_offered(game.title_id) ? std::vector<PausedDownload>{}
                                                                 : services_.paused_downloads();
    for (int paused = 0; paused < static_cast<int>(paused_.size()); ++paused)
    {
        ModRow row;
        row.paused = paused;
        mod_list_.push_back(row);
    }
    services_.check_clashes(game.title_id, mods_, game.mods_enabled);
    clash_seen_ = services_.clash_revision();
    clash_ = services_.clashes(game.title_id);
}

std::string Launcher::addons_line(const std::string &addons, int mods, int mods_on, bool brief)
{
    std::string line = addons;
    if (mods > 0)
    {
        // Mods that are switched off are still there: "1 of 2 mods on", or "1/2 mods" where there
        // is little room.
        const std::string count = std::to_string(mods);
        const char *counted = mods == 1 ? tr("{0} mod") : tr("{0} mods");
        line += (line.empty() ? "" : ", ") +
                (mods_on == mods ? fill(counted, {count}) :
                 brief ? fill(counted, {std::to_string(mods_on) + "/" + count}) :
                         fill(tr("{0} of {1} mods on"), {std::to_string(mods_on), count}));
    }
    return line.empty() ? std::string{tr("None")} : line;
}

std::string Launcher::hertz(int refresh)
{
    return fill(tr("{0} Hz"), {refresh == 1 ? "120" : "60"});
}

void Launcher::enter_library()
{
    if (games_loaded_)
    {
        // Games copied to the console since the list was read appear in a moment; games taken
        // away leave it at once.
        finish_scan(false);
        drop_missing_games();
        start_scan();
    }
    else
    {
        start_scan();
        finish_scan(true);
    }
    library_.visible = 6;
    library_.wrap = false; // Up on the first game goes to the page bar
    library_.pitch = library_pitch();
    // The list keeps its place between visits (L1 and R1 come and go): the same game, or the first.
    library_.reset(static_cast<int>(games_.size()), library_.selected);
    refresh_selected_game();
    detail_.snap(1.0f);
}

void Launcher::refresh_selected_game()
{
    const std::uint64_t id =
        games_.empty() ? 0 : games_[static_cast<std::size_t>(library_.selected)].title_id;
    selected_docked_ = id == 0 || services_.docked(id);
    // (The details change in place, a little faint for a moment: a page that went blank at every press was the restless part.)
    detail_.snap(motion() > 0.0f ? 0.6f : 1.0f);
}

void Launcher::toggle_library_mods()
{
    Game &chosen = games_[static_cast<std::size_t>(library_.selected)];
    if (chosen.title_id == 0 || chosen.mods == 0)
    {
        cue(Cue::error);
        return;
    }
    const bool saved = services_.set_mods_enabled(chosen.title_id, !chosen.mods_enabled);
    if (saved)
        count_mods(chosen, services_.mods(chosen.title_id));
    say(saved ? tr("Saved for this game. Applies on next launch.") : tr("Could not save. Please try again."), !saved);
    cue(saved ? Cue::toggle : Cue::error);
}

// The Library: the games at the left, the selected one's art and facts at the right (nothing
// there takes the focus: its console mode and mods are in its Game settings). Up and Down go
// through the games; Up on the first goes to the page bar. The buttons are Home's: Cross plays,
// Triangle opens Game settings, Square opens its achievements (a game on a download source:
// downloads it), R2 adds it to the PS5 home screen; here also L2 (mods, cheats) and Options (versions). Circle goes to Home.
void Launcher::press_library(Key key)
{
    const int count = static_cast<int>(games_.size());
    const Game *game = count > 0 ? &games_[static_cast<std::size_t>(library_.selected)] : nullptr;
    switch (key)
    {
    case Key::circle:
        return to_page_bar(key);
    case Key::up:
    case Key::down:
        if (key == Key::up && (count == 0 || library_.selected == 0))
            return to_page_bar(key);
        if (library_.move(key == Key::down ? 1 : -1))
        {
            message_.clear();
            refresh_selected_game();
            cue(Cue::focus);
        }
        return;
    case Key::square:
        if (game == nullptr)
            return;
        if (game->remote)
        {
            queue_remote(*game);
            return;
        }
        open_game_achievements(*game);
        return;
    case Key::options:
        if (game == nullptr || game->remote)
        {
            cue(Cue::error);
            return;
        }
        versions_back_ = Modal::none;
        open_versions(game->file);
        return;
    case Key::triangle:
        if (game != nullptr)
            open_game_settings();
        return;
    case Key::l2:
        return open_mods(true);
    case Key::r2:
        if (game == nullptr || game->remote || !home_tiles_.available)
        {
            cue(Cue::error);
            return;
        }
        toggle_home_tile(*game);
        return;
    case Key::cross:
        if (game == nullptr || !home_.setup_ready)
        {
            cue(Cue::error);
            return;
        }
        if (game->remote)
        {
            play_remote(*game);
            return;
        }
        launch(game->file, game->name, game->cover);
        return;
    default:
        return;
    }
}

void Launcher::draw_library(Canvas &c)
{
    if (painted())
    {
        draw_library_painted(c);
        draw_library_hints(c);
        return;
    }
    gfx::DrawList &list = c.list;
    const int count = static_cast<int>(games_.size());
    // The page's name is in the page bar (launcher.cpp).

    page_group(c, {kListPanel.x, kListPanel.y, kDetailPanel.x + kDetailPanel.w - kListPanel.x, kListPanel.h});
    // ---- the list ----
    glass(c, kListPanel, 26.0f, th().panel.with_alpha(0.80f), th().panel_edge.with_alpha(0.55f));
    if (count == 0)
    {
        // While the first read of the games is still under way the list is not empty, only not read yet.
        const bool reading = !games_loaded_ || scan_.valid();
        text(c, reading ? tr("Reading your games…") : tr("No games found."), kListPanel.x + kListPanel.w * 0.5f,
             baseline(488.0f, 38.0f, th().size_text), th().size_text, th().copy, Align::center);
    }
    else
    {
        // The window is wider than its rows so the highlight's glow is not cut at the sides.
        list.push_clip({kWindow.x - 24.0f, kWindow.y - 12.0f, kWindow.w + 48.0f, kWindow.h + 24.0f});
        const Plate style = in_group(list_plate(), library_.pitch - kRowHeight);
        const auto row_rect = [&](int row) -> Rect
        {
            return {kWindow.x,
                    kWindow.y + static_cast<float>(row) * library_.pitch - library_.scroll(),
                    kWindow.w, kRowHeight};
        };
        for (int row = library_.first_row(); row <= library_.last_row(); ++row)
        {
            list.push_opacity(library_.row_alpha(row, kRowHeight));
            plate_rest(c, style, row_rect(row), row + 1 == count);
            list.pop_opacity();
        }
        const Rect selected_row{kWindow.x, kWindow.y + library_.cursor() - library_.scroll(), kWindow.w, kRowHeight};
        if (!page_bar_focus_)
            plate_focus(c, style, selected_row, 1.0f);
        else
        {
            // The focus is on the page bar: the game stays marked, without the outline.
            plate_marked(c, style, selected_row);
        }
        for (int row = library_.first_row(); row <= library_.last_row(); ++row)
        {
            const Game &game = games_[static_cast<std::size_t>(row)];
            const Rect r = row_rect(row);
            list.push_opacity(library_.row_alpha(row, kRowHeight));
            if (game.remote)
                remote_cover(c, game.cover, {r.x + 12.0f, r.y + 11.0f, 56.0f, 56.0f}, 8.0f);
            else
                cover(c, game.cover, {r.x + 12.0f, r.y + 11.0f, 56.0f, 56.0f}, 8.0f);
            if (game.remote)
            {
                // A game on download sources: where it is or what is happening to it instead of its
                // format, and its download's progress under its name.
                Color tone = th().meta;
                const std::string state = remote_state(game, &tone);
                const float right = r.x + r.w - layout::kRowPad;
                const float taken = text_shrink(c, state, right, baseline(r.y, kRowHeight, th().size_small),
                                                th().size_small, tone, 200.0f, Align::right);
                text_fit(c, game.name, r.x + 86.0f, baseline(r.y, kRowHeight, th().size_text), th().size_text,
                         th().row_name.with_alpha(0.78f), right - (r.x + 86.0f) - taken - layout::kLabelGap);
                const Download *download = download_of(game.key);
                if (download != nullptr &&
                    (download->state == DownloadState::downloading || download->state == DownloadState::verifying) &&
                    download->total > 0)
                {
                    const float done = std::clamp(static_cast<float>(static_cast<double>(download->done) /
                                                                     static_cast<double>(download->total)),
                                                  0.0f, 1.0f);
                    const float bar = r.w - 86.0f - layout::kRowPad;
                    list.rounded_rect({r.x + 86.0f, r.y + kRowHeight - 14.0f, bar, 4.0f}, 2.0f,
                                      th().panel_edge.with_alpha(0.22f));
                    list.rounded_rect({r.x + 86.0f, r.y + kRowHeight - 14.0f, std::max(4.0f, bar * done), 4.0f},
                                      2.0f, th().accent);
                }
            }
            else
            {
                const float right = r.x + r.w - layout::kRowPad;
                // Several versions: how many, quietly before the format.
                const std::string meta =
                    game.versions >= 2 ? fill(tr("{0} versions"), {std::to_string(game.versions)}) + "  \xC2\xB7  " + game.format :
                                         game.format;
                const float format = text(c, meta, right, baseline(r.y, kRowHeight, th().size_small),
                                          th().size_small, th().meta, Align::right);
                text_fit(c, game.name, r.x + 86.0f, baseline(r.y, kRowHeight, th().size_text),
                         th().size_text, th().row_name, right - (r.x + 86.0f) - format - layout::kLabelGap);
            }
            list.pop_opacity();
        }
        list.pop_clip();
        scrollbar(c, library_, kListPanel.x + kListPanel.w - 20.0f, kWindow.y, kWindow.h);
    }
    text(c, list_position(count > 0 ? library_.selected + 1 : 0, count), kWindow.x + kWindow.w,
         baseline(844.0f, 28.0f, th().size_small), th().size_small, th().accent_pale, Align::right);

    // ---- the selected game: its art, its name, how it starts, what it is ----
    glass(c, kDetailPanel, 26.0f, th().panel.with_alpha(0.80f), th().panel_edge.with_alpha(0.55f));
    const Game *game = count > 0 ? &games_[static_cast<std::size_t>(library_.selected)] : nullptr;
    const bool remote = game != nullptr && game->remote;
    const float shown = tween::clamp01(detail_.value);
    list.push_opacity(shown);
    list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, (1.0f - shown) * 10.0f * motion());
    // The wide card art (with its logo, in its own shape) when there is one; else the cover.
    constexpr float kArtTop = kDetailPanel.y + layout::kPad;
    constexpr float kArtHeight = 272.0f;
    const Cover key_art = game != nullptr && !remote ? textures_.background(services_.card(game->title_id)) : Cover{};
    float below = kArtTop + kArtHeight;
    if (key_art.texture != 0)
    {
        const float aspect = key_art.aspect > 0.0f ? std::clamp(key_art.aspect, 1.5f, 2.0f) : 16.0f / 9.0f;
        const Rect art{layout::kDetailLeft, kArtTop, kArtHeight * aspect, kArtHeight};
        list.shadow({art.x + 6.0f, art.y + 14.0f, art.w - 12.0f, art.h - 6.0f}, 16.0f, 28.0f,
                    Color{0.0f, 0.0f, 0.0f, 0.45f});
        list.rounded_image(key_art.texture, art, {0.0f, 0.0f, 1.0f, 1.0f}, tok::kRadiusCard,
                           Color{1.0f, 1.0f, 1.0f, std::clamp(key_art.age / 0.25f, 0.0f, 1.0f)});
    }
    else
    {
        const Rect art{layout::kDetailLeft, kArtTop, kArtHeight, kArtHeight};
        if (remote)
            remote_cover(c, game->cover, art, tok::kRadiusCard, 0.9f);
        else
            cover(c, game != nullptr ? game->cover : std::string{}, art, tok::kRadiusCard, 0.9f);
    }
    // The name on its own line, under the art (never over it: the art may have its logo).
    // How many of its achievements are earned, at the right of the name's line.
    float name_width = layout::kDetailWidth;
    const AchievementSummary *earned =
        game != nullptr && prefs_.achievements ? achievement_summary(game->title_id) : nullptr;
    const bool has_list = earned != nullptr && earned->counts.headline().total > 0;
    if (has_list)
    {
        const achievement_view::Tally &tally = earned->counts.headline();
        const float line = baseline(below + tok::kSpace5, 48.0f, th().size_heading);
        const float width = text(c, fill(tr("{0} of {1}"), {std::to_string(tally.earned), std::to_string(tally.total)}),
                                 layout::kDetailRight, line, th().size_text, th().value, Align::right);
        achievement_mark(list, 2, layout::kDetailRight - width - 26.0f, line - th().size_text * 0.34f, 32.0f,
                         tally.earned > 0);
        name_width -= width + 44.0f + tok::kSpace5;
    }
    text_fit(c, game != nullptr ? game->name : std::string{tr("No game selected")}, layout::kDetailLeft,
             baseline(below + tok::kSpace5, 48.0f, th().size_heading), th().size_heading, th().title, name_width);
    below += tok::kSpace5 + 48.0f + tok::kSpace2;
    // How it starts, as Home says it: "Docked / 1x / Bilinear / 1080p / 60 Hz", and whether that
    // is Settings' or its own.
    if (game != nullptr && !remote && game->title_id != 0)
    {
        const std::string &line = home_summary(game->file, game->title_id);
        const float width = text_shrink(c, line, layout::kDetailLeft, baseline(below, 36.0f, th().size_text),
                                        th().size_text, th().value, layout::kDetailWidth - 260.0f);
        const std::string tag = home_summary_own_ > 0 ? fill(tr("Settings changed: {0}"), {std::to_string(home_summary_own_)}) :
                                                        std::string{tr("Follows Settings")};
        const float tag_width = text_width(c, tag, th().size_small) + 2.0f * tok::kSpace3;
        draw_tag(c, tag, layout::kDetailLeft + width + tok::kSpace5 + tag_width, below + 18.0f,
                 home_summary_own_ > 0 ? th().accent_pale : th().muted, th().row_focus);
    }
    else if (remote)
    {
        Color tone = th().value;
        const std::string state = remote_state(*game, &tone);
        const bool coming = download_of(game->key) != nullptr;
        text_shrink(c, coming ? state : std::string{tr("Not on the console yet. Download it to play.")}, layout::kDetailLeft,
                    baseline(below, 36.0f, th().size_text), th().size_text, coming ? tone : th().value, layout::kDetailWidth);
    }
    below += 36.0f + tok::kSpace5;
    heading_rule(c, layout::kDetailLeft, below, layout::kDetailWidth);
    below += tok::kSpace4;
    struct Field
    {
        const char *label;
        std::string value;
        Color color;
    };
    std::vector<Field> fields;
    if (game != nullptr)
    {
        // "Played 2 hours ago  /  12 h in total" (every version together), as Home says it.
        if (!remote)
            fields.push_back({tr("Play time"), played_line(game->title_id), th().value});
        fields.push_back({tr("Versions"),
                          game->versions >= 2 ? fill(tr("{0} versions"), {std::to_string(game->versions)}) :
                          !game->version.empty() ? game->version : std::string{"-"},
                          game->versions >= 2 ? th().accent_pale : th().value});
        fields.push_back({tr("Add-ons"), remote ? std::string{"-"} : addons_line(game->addons_short, game->mods, game->mods_on, true),
                          th().value});
        if (remote)
        {
            std::string sources;
            for (const std::string &name : game->sources)
                sources += (sources.empty() ? "" : ", ") + name;
            fields.push_back({game->sources.size() == 1 ? tr("Source") : tr("Sources"), sources, th().value});
        }
        else
            fields.push_back({tr("Language"), game->language,
                              !game->language_note.empty() ? th().warning : th().value});
        fields.push_back({tr("Format and size"), game->format + "  \xC2\xB7  " + game->size, th().value});
        fields.push_back({tr("File"), game->files > 1 ? game->file + "  " + fill(tr("(+{0} more)"), {std::to_string(game->files - 1)}) :
                                                        game->file,
                          th().meta});
    }
    // Six lines (a game on the console) a little closer than five, to keep the panel's margin.
    const float pitch = fields.size() > 5 ? 37.0f : 40.0f;
    for (std::size_t i = 0; i < fields.size(); ++i)
    {
        const float line = baseline(below + pitch * static_cast<float>(i), 36.0f, th().size_small);
        const float label = text_shrink(c, fields[i].label, layout::kDetailLeft, line, th().size_small, th().label, 260.0f);
        text_shrink(c, fields[i].value, layout::kDetailRight, line, th().size_small, fields[i].color,
                    layout::kDetailWidth - std::max(label, 200.0f) - layout::kLabelGap, Align::right);
    }
    list.pop_transform();
    list.pop_opacity();

    draw_library_hints(c);
}

// The hints: the same buttons as on Home.
void Launcher::draw_library_hints(Canvas &c)
{
    const Game *game = games_.empty() ? nullptr : &games_[static_cast<std::size_t>(library_.selected)];
    const bool remote = game != nullptr && game->remote;
    const AchievementSummary *earned = game != nullptr && prefs_.achievements ? achievement_summary(game->title_id) : nullptr;
    const bool has_list = earned != nullptr && earned->counts.headline().total > 0;
    const Download *download = remote ? download_of(game->key) : nullptr;
    const bool failed = download != nullptr && download->state == DownloadState::failed;
    const bool said = !message_.empty() && modal_shown_ == Modal::none;
    const std::string status = said ? message_ : failed ? download->error :
                               game != nullptr && !game->language_note.empty() ? game->language_note : std::string{};
    const bool warning = (said && message_warning_) || failed || (!said && !status.empty());
    std::vector<Hint> hints;
    if (remote)
    {
        hints = {{Pad::cross, download != nullptr ? TR("Play when downloaded") : TR("Download and play")},
                 {Pad::circle, TR("Back")},
                 {Pad::square, download != nullptr ? TR("Cancel download") : TR("Download")}};
    }
    else if (game != nullptr)
    {
        hints = {{Pad::cross, TR("Play")}, {Pad::circle, TR("Back")}, {Pad::triangle, TR("Game settings")}};
        if (has_list)
            hints.push_back({Pad::square, TR("Achievements"), Pad::none, true});
        hints.push_back({Pad::options, TR("Versions")});
        if (game->title_id != 0)
            hints.push_back({Pad::l2, TR("Find mods")});
        if (home_tiles_.available)
            hints.push_back({Pad::r2, services_.home_tile(game->file) ? TR("Remove from PS5 home screen") :
                                                                            TR("Add to PS5 home screen")});
    }
    else
        hints = {{Pad::circle, TR("Back")}};
    if (page_bar_focus_)
        hints = page_bar_hints();
    draw_hint_bar(c, hints, status, warning);
}

// ---------------------------------------------------------------- game settings

void Launcher::open_game_settings()
{
    if (games_.empty())
        return;
    const Game &game = games_[static_cast<std::size_t>(library_.selected)];
    if (game.remote)
    {
        say(tr("Download the game to change its settings."), true);
        cue(Cue::error);
        return;
    }
    if (game.title_id == 0)
    {
        say(tr("This game's settings cannot be saved (no title ID)."), true);
        cue(Cue::error);
        return;
    }
    game_settings_ = services_.game_settings(game.title_id);
    selected_docked_ = services_.docked(game.title_id);
    game_docked_ = selected_docked_;
    import_source_ = services_.save_transfer_available() ? services_.save_import_source(game.title_id) : SaveSource::none;
    import_armed_ = false;
    delete_armed_ = false;
    home_tiles_ = services_.home_tiles();
    game_home_ = services_.home_tile(game.file);
    read_mods(games_[static_cast<std::size_t>(library_.selected)]);
    // When its art needs the player (the automatic choice was not sure), its Art category shows first.
    game_art_title_ = 0;
    game_art_wait_ = 1000.0f;
    game_reports_ = reports_open();
    game_page_.reset(game_reports_ ? 16 : 15, services_.art_needs_choice(game.title_id) ? kGameArtCategory : 0);
    page_dirty_ = true;
    open_modal(Modal::game);
}

void Launcher::delete_selected_game()
{
    Game &game = games_[static_cast<std::size_t>(library_.selected)];
    // Deleting a game a download source has: its file and all of its updates and DLC go, its save
    // data and settings stay. Cross asks first, then deletes.
    if (!delete_armed_)
    {
        delete_armed_ = true;
        say(tr("Press again to delete the game, updates and DLC. Your saves stay."),
            true);
        cue(Cue::notify);
        return;
    }
    delete_armed_ = false;
    std::string result;
    if (!services_.delete_game(game, &result))
    {
        say(result.empty() ? std::string{tr("Could not delete the game.")} : result, true);
        cue(Cue::error);
        return;
    }
    // On its sources only now: so it shows until the list is read again (it keeps its place).
    game.remote = true;
    game.title_id = 0;
    game.addons.clear();
    game.addons_short.clear();
    game.mods = game.mods_on = 0;
    close_modal();
    read_home();
    refresh_selected_game();
    say(result);
    cue(Cue::saved);
}

// A game's own settings: a settings page (settings_page.hpp) over the screen it was opened from.
void Launcher::press_game(Key key)
{
    if (games_.empty())
    {
        close_modal();
        return;
    }
    if (seed_edit_.valid())
    {
        if (key == Key::circle)
            seed_edit_stop_ = true;
        return;
    }
    const std::size_t heard = cues_.size();
    const int category = game_page_.category();
    game_cache_ = game_model();
    const PageResult result = game_page_.press(key, game_cache_);
    page_dirty_ = true;
    if (cues_.size() == heard)
        play(result.what == tok::Interaction::move && result.event == PageEvent::to_bar ? tok::Interaction::none :
                                                                                          result.what, result.way);
    if (game_page_.category() != category)
    {
        message_.clear();
        import_armed_ = false;
        delete_armed_ = false;
    }
    if (result.event == PageEvent::leave)
    {
        modal_ = Modal::none;
        message_.clear();
        selected_docked_ = game_docked_;
        if (screen_ == Screen::home)
            read_home();
    }
}

void Launcher::draw_game(Canvas &c, float open)
{
    if (games_.empty())
        return;
    const Game &game = games_[static_cast<std::size_t>(library_.selected)];
    if (page_dirty_ || page_age_ > 0.5f)
    {
        game_cache_ = game_model();
        page_dirty_ = false;
        page_age_ = 0.0f;
    }
    gfx::DrawList &list = c.list;
    list.push_opacity(open);
    list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, (1.0f - open) * 24.0f * motion());
    // The header in the page bar's place: the game's cover and name, "Game settings" over it.
    if (painted())
    {
        page::corner_splash(c, 1.0f - game_page_.slide());
        page::header(c, tr("Game settings"), game.name, &game.cover);
    }
    else
    {
    if (crafted())
        strip(c, {layout::kMargin - 8.0f, 72.0f,
                  std::min(1680.0f, 112.0f + std::max(text_width(c, game.name, th().size_heading),
                                                      text_width(c, tr("Game settings"), th().size_small))), 88.0f});
    cover(c, game.cover, {layout::kMargin, 80.0f, 72.0f, 72.0f}, 12.0f);
    text_shrink(c, tr("Game settings"), layout::kMargin + 96.0f, baseline(78.0f, 32.0f, th().size_small), th().size_small,
                th().caption, 1200.0f);
    text_shrink(c, game.name, layout::kMargin + 96.0f, baseline(108.0f, 48.0f, th().size_heading), th().size_heading,
                th().title, 1400.0f);
    }
    game_page_.draw(c, layout::kPageArea, game_cache_, modal_ == Modal::game);
    draw_hint_bar(c, game_page_.hints(game_cache_), message_, message_warning_);
    list.pop_transform();
    list.pop_opacity();
}

// ---------------------------------------------------------------- a game's mods

namespace
{
constexpr const char *kSeparatorDot = "  ·  ";
} // namespace

// The clash of one item: the mod itself (cheat empty), or one of its cheats.
const ModClash *Launcher::clash_of(const std::string &mod, const std::string &cheat) const
{
    for (const ModClash &clash : clash_.found)
        if (clash.mod == mod && clash.cheat == cheat)
            return &clash;
    return nullptr;
}

// Turning on an item that certainly can't be on together with something that is: asked first.
bool Launcher::ask_clash(const Mod &mod, const Cheat *cheat)
{
    std::vector<std::pair<std::string, std::string>> off;
    const ModClash *first = nullptr;
    for (const ModClash &clash : clash_.found)
    {
        if (!clash.certain || clash.mod != mod.name)
            continue;
        // The mod's own, and those of the cheats that would run with it.
        bool runs = clash.cheat.empty();
        if (cheat)
            runs |= clash.cheat == cheat->name;
        else
            for (const Cheat &one : mod.cheats)
                runs |= one.enabled && clash.cheat == one.name;
        if (!runs)
            continue;
        if (!first)
            first = &clash;
        for (const auto &other : clash.off)
            if (std::find(off.begin(), off.end(), other) == off.end())
                off.push_back(other);
    }
    if (!first || off.empty())
        return false;
    clash_mod_ = mod.name;
    clash_cheat_ = cheat ? cheat->name : std::string{};
    const std::string name = cheat ? cheat->name : mod.name;
    const std::string with =
        off.size() == 1 ? first->with :
                          fill(tr("{0} and {1} more"), {first->with, std::to_string(off.size() - 1)});
    clash_title_ = fill(tr("{0} can't be on together with {1}"), {name, with});
    clash_why_ = first->why;
    clash_yes_ = fill(tr("Switch off {0} and turn this on"), {with});
    clash_off_ = std::move(off);
    clash_open_ = clash_dialog_ = true;
    order_dialog_.open(2, 0);
    cue(Cue::open);
    return true;
}

std::vector<DialogRow> Launcher::clash_rows() const
{
    std::vector<DialogRow> rows(2);
    rows[0].title = clash_yes_;
    rows[1].title = tr("Cancel");
    return rows;
}

void Launcher::press_clash(Key key)
{
    if (key == Key::up || key == Key::down)
    {
        play(order_dialog_.move(key == Key::down ? 1 : -1));
        return;
    }
    if (key != Key::cross && key != Key::circle)
        return;
    const bool yes = key == Key::cross && order_dialog_.selected() == 0;
    if (key == Key::cross)
        play(order_dialog_.choose(clash_rows()));
    play(order_dialog_.close());
    clash_open_ = false;
    if (!yes)
        return;
    Game &game = games_[static_cast<std::size_t>(library_.selected)];
    bool saved = true;
    for (const auto &[mod, cheat] : clash_off_)
        saved &= cheat.empty() ? services_.set_mod_enabled(game.title_id, mod, false) :
                                 services_.set_cheat_enabled(game.title_id, mod, cheat, false);
    read_mods(game);
    if (!saved)
    {
        say(tr("Could not save. Please try again."), true);
        cue(Cue::error);
        return;
    }
    // Then the press that was asked about, on the same item.
    for (std::size_t i = 0; i < mod_list_.size(); ++i)
    {
        const ModRow &at = mod_list_[i];
        if (at.loose >= 0 || at.paused >= 0 || mods_[static_cast<std::size_t>(at.mod)].name != clash_mod_)
            continue;
        const std::string cheat =
            at.cheat < 0 ? std::string{} :
                           mods_[static_cast<std::size_t>(at.mod)].cheats[static_cast<std::size_t>(at.cheat)].name;
        if (cheat != clash_cheat_)
            continue;
        mod_rows_.reset(static_cast<int>(mod_list_.size()), static_cast<int>(i));
        clash_.found.clear(); // (answered anew; not asked twice)
        press_mods(Key::cross);
        return;
    }
    mod_rows_.reset(static_cast<int>(mod_list_.size()), 0);
}

void Launcher::press_mods(Key key)
{
    Game &game = games_[static_cast<std::size_t>(library_.selected)];
    if (mod_page_)
        return press_mod_page(key);
    if (clash_open_)
        return press_clash(key);
    if (const int delta = mods_bar_.direction(key); delta != 0)
    {
        if (filters_open_ || order_open_)
            return;
        const std::vector<int> tabs = mods_tabs();
        const auto here = std::find(tabs.begin(), tabs.end(), mods_tab_);
        const int next = static_cast<int>(here - tabs.begin()) + delta;
        if (next >= 0 && next < static_cast<int>(tabs.size()))
        {
            show_mods_tab(tabs[static_cast<std::size_t>(next)]);
            play(TabBar::kMoved);
        }
        return;
    }
    if (mods_tab_ == tab_mods && filters_open_)
        return press_filters(key);
    if (mods_tab_ == tab_mods && (key != Key::circle || order_open_))
        return press_browse(key);
    if (mods_tab_ == tab_cheats && press_cheat_bar(key))
        return;
    // Nothing to list: the page's one button.
    if (key == Key::cross && mods_empty())
    {
        page_hl_.press();
        if (mods_tab_ == tab_installed)
        {
            if (services_.browse_offered(game.title_id))
            {
                show_mods_tab(tab_mods);
                cue(Cue::open);
                return;
            }
            const bool made = services_.make_mods_folder(game.title_id);
            say(made ? fill(tr("Created {0}. Copy each mod's folder into it."), {services_.mods_folder(game.title_id)})
                     : tr("Could not create the folder. Check that the game files folder can be written to."),
                !made);
            cue(made ? Cue::saved : Cue::error);
            return;
        }
        if (cheats_any_)
        {
            cheat_search_.clear();
            cheat_show_ = 0;
            read_mods(game);
            mod_rows_.reset(static_cast<int>(mod_list_.size()), 0);
            cue(Cue::toggle);
            return;
        }
        return;
    }
    if (key != Key::square)
        removing_.clear();
    // A paused download: Square removes what there is of it. Nothing else is done with the row.
    if (!mod_list_.empty() && mod_list_[static_cast<std::size_t>(mod_rows_.selected)].paused >= 0 &&
        (key == Key::square || key == Key::cross || key == Key::triangle || key == Key::options))
    {
        if (key != Key::square)
            return;
        const int row = mod_rows_.selected;
        const ModRow at = mod_list_[static_cast<std::size_t>(row)];
        const bool gone = services_.delete_paused_download(paused_[static_cast<std::size_t>(at.paused)].id);
        read_mods(game);
        mod_rows_.reset(static_cast<int>(mod_list_.size()),
                        std::clamp(row, 0, std::max(0, static_cast<int>(mod_list_.size()) - 1)));
        if (!gone)
            say(tr("Could not remove it. Please try again."), true);
        cue(gone ? Cue::toggle : Cue::error);
        return;
    }
    switch (key)
    {
    case Key::options:
    {
        // A mod from GameBanana: its page, where a newer file is installed.
        if (mod_list_.empty())
            return;
        const ModRow at = mod_list_[static_cast<std::size_t>(mod_rows_.selected)];
        if (at.loose >= 0 || mods_[static_cast<std::size_t>(at.mod)].site == 0 ||
            !services_.browse_offered(game.title_id))
            return;
        const std::uint64_t site = mods_[static_cast<std::size_t>(at.mod)].site;
        show_mods_tab(tab_mods);
        open_mod_page(site);
        cue(Cue::open);
        return;
    }
    case Key::circle:
        services_.browse_close();
        leave_mods();
        return;
    case Key::up:
    case Key::down:
        if (mod_rows_.move(key == Key::down ? 1 : -1))
        {
            message_.clear();
            cue(Cue::focus);
        }
        return;
    case Key::square:
    {
        // A mod without a game that the player gave this one: taken back.
        if (!mod_list_.empty())
        {
            const ModRow at = mod_list_[static_cast<std::size_t>(mod_rows_.selected)];
            // One installed from GameBanana is removed, asked first. The player's own never are.
            if (at.loose < 0 && at.cheat < 0 && !mods_.empty() &&
                mods_[static_cast<std::size_t>(at.mod)].site != 0)
            {
                const std::string name = mods_[static_cast<std::size_t>(at.mod)].name;
                if (removing_ != name)
                {
                    removing_ = name;
                    say(fill(tr("Remove {0}? Press Square again."), {name}), true);
                    cue(Cue::notify);
                    return;
                }
                removing_.clear();
                const bool removed = services_.remove_mod(game.title_id, name);
                read_mods(game);
                mod_rows_.reset(static_cast<int>(mod_list_.size()), 0);
                say(removed ? fill(tr("{0} was removed."), {name}) : tr("Could not remove it. Please try again."),
                    !removed);
                cue(removed ? Cue::toggle : Cue::error);
                return;
            }
            if (at.loose < 0 && at.cheat < 0 && !mods_.empty() &&
                mods_[static_cast<std::size_t>(at.mod)].given)
            {
                const std::string name = mods_[static_cast<std::size_t>(at.mod)].name;
                const bool saved = services_.give_mod(game.title_id, name, false);
                read_mods(game);
                mod_rows_.reset(static_cast<int>(mod_list_.size()), 0);
                say(saved ? fill(tr("{0} is no longer this game's."), {name}) : tr("Could not save. Please try again."),
                    !saved);
                cue(saved ? Cue::toggle : Cue::error);
                return;
            }
        }
        // With no mods yet: the folder they go in, named after the game's ID, is made on request.
        if (!mods_.empty())
            return;
        const bool made = services_.make_mods_folder(game.title_id);
        say(made ? fill(tr("Created {0}. Copy each mod's folder into it."),
                        {services_.mods_folder(game.title_id)}) :
                   tr("Could not create the folder. Check that the game files folder can be written to."),
            !made);
        cue(made ? Cue::saved : Cue::error);
        return;
    }
    case Key::triangle:
    {
        // Works with: which of the game's updates a mod that names no build of the game is for
        // (headless/content_compat.h). Not set, any version, each installed update, no update.
        if (mod_list_.empty())
            return;
        const ModRow at = mod_list_[static_cast<std::size_t>(mod_rows_.selected)];
        if (at.loose >= 0 || at.paused >= 0)
            return;
        const Mod &mod = mods_[static_cast<std::size_t>(at.mod)];
        if (mod.detected)
        {
            say(fill(tr("{0}. The mod says so itself, so it can't be changed."), {mod.note}));
            cue(Cue::notify);
            return;
        }
        const std::vector<VersionUpdate> updates = services_.game_versions(game.file).updates;
        std::vector<WorksWith> choices(1);
        choices.emplace_back().any = true;
        for (const VersionUpdate &update : updates)
            choices.emplace_back().updates = {update.version};
        choices.emplace_back().updates = {0};
        std::size_t now = 0;
        for (std::size_t i = 1; i < choices.size(); ++i)
            if (choices[i].any == mod.works_with.any && choices[i].updates == mod.works_with.updates)
                now = i;
        const WorksWith next = choices[(now + 1) % choices.size()];
        const std::string name = mod.name;
        if (!services_.set_mod_works_with(game.title_id, name, next))
        {
            say(tr("Could not save. Please try again."), true);
            cue(Cue::error);
            return;
        }
        read_mods(game);
        std::string shown = tr("Version not set");
        if (next.any)
            shown = tr("Works with any version");
        else if (!next.updates.empty())
            for (const VersionUpdate &update : updates)
                if (update.version == next.updates.front())
                    shown = fill(tr("Works with {0}"), {update.label});
        if (!next.any && next.updates == std::vector<std::uint32_t>{0})
            shown = fill(tr("Works with {0}"), {tr("No update")});
        say(fill(tr("{0}: {1}"), {name, shown}));
        cue(Cue::toggle);
        return;
    }
    case Key::cross:
    {
        // Switches change with Cross (Left and Right only move, and here there is nowhere to go).
        if (mod_list_.empty())
            return;
        const ModRow at = mod_list_[static_cast<std::size_t>(mod_rows_.selected)];
        if (at.loose >= 0)
        {
            // A mod that names no game: given to this one, it joins its list.
            const std::string name = loose_mods_[static_cast<std::size_t>(at.loose)].name;
            const bool saved = services_.give_mod(game.title_id, name, true);
            read_mods(game);
            int row = 0;
            for (int i = 0; i < static_cast<int>(mod_list_.size()); ++i)
                if (mod_list_[static_cast<std::size_t>(i)].loose < 0 && mod_list_[static_cast<std::size_t>(i)].cheat < 0 &&
                    mods_[static_cast<std::size_t>(mod_list_[static_cast<std::size_t>(i)].mod)].name == name)
                    row = i;
            mod_rows_.reset(static_cast<int>(mod_list_.size()), row);
            say(saved ? fill(tr("{0} is now this game's. Applies on next launch."), {name}) :
                        tr("Could not save. Please try again."),
                !saved);
            cue(saved ? Cue::saved : Cue::error);
            return;
        }
        Mod &mod = mods_[static_cast<std::size_t>(at.mod)];
        // Downloaded cheats with none for this version: that is all there is to say.
        if (at.cheat < 0 && mod.database && mod.fit == Fit::no && !mod.cheats_note.empty())
        {
            say(mod.cheats_note, true);
            cue(Cue::error);
            return;
        }
        // A mod that does not fit the update the game starts with is not turned on: its reason,
        // and for one the player set, where to change that.
        if (at.cheat < 0 && mod.fit == Fit::no && !mod.elsewhere && (!mod.enabled || !game.mods_enabled))
        {
            say(mod.detected ? fill(tr("{0}: {1}"), {mod.name, mod.note}) :
                               fill(tr("{0}: {1}. Triangle changes what it works with."), {mod.name, mod.note}),
                true);
            cue(Cue::error);
            return;
        }
        // With the game's Mods switch off (the Library's), choosing a mod turns the switch on and
        // that mod with it: nobody switches a mod in a list that is switched off.
        const bool revive = !game.mods_enabled;
        if (at.cheat >= 0)
        {
            // One of the mod's cheats. Choosing it turns on what it runs behind: its mod, and the
            // game's Mods switch. One of a group (two frame rates) takes the other's place, so
            // the list is read again.
            const Cheat &cheat = mod.cheats[static_cast<std::size_t>(at.cheat)];
            const bool enabled = revive || !mod.enabled || !cheat.enabled;
            if (enabled && ask_clash(mod, &cheat))
                return;
            const bool saved =
                (!revive || services_.set_mods_enabled(game.title_id, true)) &&
                (mod.enabled || services_.set_mod_enabled(game.title_id, mod.name, true)) &&
                services_.set_cheat_enabled(game.title_id, mod.name, cheat.name, enabled);
            read_mods(game);
            if (mod_rows_.count != static_cast<int>(mod_list_.size()))
                mod_rows_.reset(static_cast<int>(mod_list_.size()), 0);
            say(!saved       ? tr("Could not save. Please try again.") :
                cheats_over_ ? tr("Too many cheats on: none will run.") :
                               tr("Saved for this game. Applies on next launch."),
                !saved || cheats_over_);
            cue(saved ? Cue::toggle : Cue::error, enabled ? 1 : -1);
            return;
        }
        const bool enabled = revive || !mod.enabled;
        if (enabled && ask_clash(mod, nullptr))
            return;
        const bool saved = (!revive || services_.set_mods_enabled(game.title_id, true)) &&
                           services_.set_mod_enabled(game.title_id, mod.name, enabled);
        if (saved)
            mod.enabled = enabled;
        count_mods(game, mods_);
        services_.check_clashes(game.title_id, mods_, game.mods_enabled);
        clash_ = services_.clashes(game.title_id);
        cheats_over_ = services_.too_many_cheats(game.title_id);
        say(!saved       ? tr("Could not save. Please try again.") :
            cheats_over_ ? tr("Too many cheats on: none will run.") :
            enabled && mod.fit == Fit::no ? fill(tr("On. {0}: it is used when you start that version."), {mod.note}) :
                           tr("Saved for this game. Applies on next launch."),
            !saved || cheats_over_);
        cue(saved ? Cue::toggle : Cue::error, enabled ? 1 : -1);
        return;
    }
    default:
        return;
    }
}

void Launcher::draw_mods(Canvas &c, float open)
{
    if (mod_page_)
        return draw_mod_page(c, open);
    if (mods_tab_ == tab_mods)
        return draw_browse(c, open);
    const Game *game = games_.empty() ? nullptr : &games_[static_cast<std::size_t>(library_.selected)];
    // With the game's Mods switch off (the Library's) no mod is used: their own switches keep
    // their state, drawn faint.
    const bool live = game == nullptr || game->mods_enabled;
    std::deque<std::string> kept; // the rows' words (a deque: what was added stays where it is)
    const auto keep = [&kept](std::string value) -> std::string_view { return kept.emplace_back(std::move(value)); };
    std::vector<DialogRow> rows;
    for (const ModRow &at : mod_list_)
    {
        DialogRow row;
        if (at.loose >= 0)
        {
            // A mod in mods/ that names no game (headless/mods.h): Cross gives it to this one.
            const LooseMod &loose = loose_mods_[static_cast<std::size_t>(at.loose)];
            row.title = loose.name;
            row.dim = true;
            row.detail = keep(loose.kind + kSeparatorDot + tr("Without a game: Cross adds it to this one"));
            row.detail_tone = Tone::accent;
            rows.push_back(row);
            continue;
        }
        if (at.paused >= 0)
        {
            const PausedDownload &job = paused_[static_cast<std::size_t>(at.paused)];
            row.title = job.name;
            row.dim = true;
            row.detail = keep(fill(tr("Paused download: {0} of {1} MB from {2}. To continue, open the mod's page."),
                                   {std::to_string(job.done >> 20), std::to_string((job.size + (1u << 20) - 1) >> 20),
                                    job.host}));
            rows.push_back(row);
            continue;
        }
        const Mod &mod = mods_[static_cast<std::size_t>(at.mod)];
        const ModClash *clash = clash_of(
            mod.name, at.cheat >= 0 ? mod.cheats[static_cast<std::size_t>(at.cheat)].name : std::string{});
        // (the chosen row says why as well)
        const auto clash_line = [&] {
            std::string line = fill(clash->certain ? tr("Can't be on together with {0}") : tr("May clash with {0}"),
                                    {clash->with});
            if (static_cast<int>(rows.size()) == mod_rows_.selected && cheat_bar_ < 0)
                line += ". " + clash->why;
            return keep(std::move(line));
        };
        if (at.cheat >= 0)
        {
            // One of the mod's cheats, set in under it, with its own switch: faint while its
            // mod is off.
            const Cheat &cheat = mod.cheats[static_cast<std::size_t>(at.cheat)];
            const bool used = live && mod.enabled;
            row.title = cheat.name;
            row.indent = true;
            row.dim = !(cheat.enabled && used);
            row.toggle = cheat.enabled ? 1.0f : 0.0f;
            row.toggle_faint = !used;
            if (clash)
            {
                row.detail = clash_line();
                row.detail_tone = clash->certain ? Tone::warning : Tone::accent;
            }
            rows.push_back(row);
            continue;
        }
        // Its name as the player's folder has it, what it changes under it (with how many of
        // its cheats are chosen when it lists several), its switch.
        std::string kind = mod.kind;
        if (!mod.where.empty())
            kind += kSeparatorDot + mod.where;
        if (!mod.cheats.empty())
            kind += ", " + fill(tr("{0} of {1} on"),
                                {std::to_string(std::count_if(mod.cheats.begin(), mod.cheats.end(),
                                                              [](const Cheat &cheat) { return cheat.enabled; })),
                                 std::to_string(mod.cheats.size())});
        // How it goes with the update the game starts with (headless/content_compat.h): a mod
        // that does not fit, or that the game's versions leave out, is drawn faint with why.
        // The same decision as the version editor's and the start's (item_state): the game's
        // Mods settings stay the player's to set (other versions may use the mod), so the switch
        // still works, but a mod the start leaves out is drawn faint with why.
        ItemCheck check;
        check.fit = mod.fit;
        check.used = mod.enabled && !mod.left_out;
        check.left_out = mod.enabled && mod.left_out;
        check.detected = mod.detected;
        check.note = mod.note;
        const ItemState state = item_state(check);
        row.title = mod.name;
        row.dim = !(state.on && live);
        row.detail = keep(std::move(kind));
        row.detail_after = keep(state.reason.empty() ? std::string{mod.note} : std::string{state.reason});
        row.after_tone = !state.usable || check.left_out ? Tone::warning : Tone::normal;
        if (mod.database && !mod.cheats_note.empty())
        {
            row.detail_after = mod.cheats_note;
            row.after_tone = Tone::warning;
        }
        if (mod.newer)
        {
            row.detail_after = tr("Newer version available");
            row.after_tone = Tone::warning;
        }
        if (clash)
        {
            row.detail_after = clash_line();
            row.after_tone = clash->certain ? Tone::warning : Tone::accent;
        }
        row.toggle = mod.enabled ? 1.0f : 0.0f;
        row.toggle_faint = !(live && state.usable);
        rows.push_back(row);
    }

    DialogContent content;
    content.rows = rows;
    // Nothing to list: title is the line, subtitle the button, text where a folder goes.
    if (mods_empty() && game != nullptr)
    {
        const std::string folder = services_.mods_folder(game->title_id);
        if (mods_tab_ == tab_installed)
        {
            content.title = tr("No mods for this game yet.");
            content.subtitle = services_.browse_offered(game->title_id) ? tr("Find mods") : tr("Create the folder");
            content.text = keep(fill(tr("You can also copy each mod's folder to {0}, next to roms/."), {folder}));
        }
        else
        {
            content.title = cheats_any_ ? tr("No cheats match.") : tr("No cheats for this game yet.");
            if (cheats_any_)
                content.subtitle = tr("Show all cheats");
            else
                content.text = keep(fill(tr("Copy a cheat file to {0}. The file needs exactly this name."),
                                         {services_.cheats_file(game->title_id)}));
        }
    }
    if (cheats_over_)
        content.warning = tr("Too many cheats on: together they are over 1024 code words, so none will run. "
                             "Switch some off.");
    // Whether anything was found. Never "they work together".
    if (!mods_empty() && !mod_list_.empty())
    {
        const bool any_on = std::any_of(mods_.begin(), mods_.end(), [](const Mod &mod) { return mod.enabled; });
        const std::string checked = clash_.busy                                     ? tr("Checking for clashes...") :
                                    clash_.checked && clash_.found.empty() && any_on ? tr("No clash found") :
                                                                                       std::string{};
        if (!checked.empty())
            content.footnote = keep(content.footnote.empty() ? checked :
                                                               checked + kSeparatorDot + std::string{content.footnote});
    }
    content.message = message_;
    content.message_warning = message_warning_;
    static constexpr Hint kEmpty[] = {{Pad::square, TR("Create the folder")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kLoose[] = {
        {Pad::updown, TR("Select")}, {Pad::cross, TR("Add to this game")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kGiven[] = {{Pad::updown, TR("Select")},
                                      {Pad::cross, TR("Turn on or off")},
                                      {Pad::square, TR("Not this game's")},
                                      {Pad::circle, TR("Back")}};
    static constexpr Hint kHints[] = {{Pad::updown, TR("Select")},
                                      {Pad::cross, TR("Turn on or off")},
                                      {Pad::triangle, TR("Works with")},
                                      {Pad::circle, TR("Back")}};
    static constexpr Hint kSite[] = {{Pad::updown, TR("Select")},
                                     {Pad::cross, TR("Turn on or off")},
                                     {Pad::square, TR("Remove")},
                                     {Pad::options, TR("Mod page")},
                                     {Pad::circle, TR("Back")}};
    static constexpr Hint kBack[] = {{Pad::circle, TR("Back")}};
    content.hints = kHints;
    if (mod_list_.empty())
    {
        content.hints = kBack;
        if (mods_.empty())
            content.hints = kEmpty;
    }
    else if (const ModRow &at = mod_list_[static_cast<std::size_t>(
                 std::min(mod_rows_.selected, static_cast<int>(mod_list_.size()) - 1))];
             at.paused >= 0)
    {
        static constexpr Hint kPaused[] = {
            {Pad::updown, TR("Select")}, {Pad::square, TR("Remove")}, {Pad::circle, TR("Back")}};
        content.hints = kPaused;
    }
    else if (at.loose >= 0)
        content.hints = kLoose;
    else if (at.cheat < 0 && !mods_.empty() && mods_[static_cast<std::size_t>(at.mod)].given)
        content.hints = kGiven;
    else if (at.cheat < 0 && !mods_.empty() && mods_[static_cast<std::size_t>(at.mod)].site != 0)
        content.hints = kSite;
    // The empty page's one button; and on the cheats, Square and Triangle as on the Mods.
    static constexpr Hint kFind[] = {
        {Pad::cross, TR("Choose")}, {Pad::square, TR("Create the folder")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kChoose[] = {{Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kCheats[] = {{Pad::cross, TR("Turn on or off")},
                                       {Pad::square, TR("Search")},
                                       {Pad::triangle, TR("Show")},
                                       {Pad::circle, TR("Back")}};
    static constexpr Hint kBar[] = {{Pad::cross, TR("Choose")},
                                    {Pad::square, TR("Search")},
                                    {Pad::triangle, TR("Show")},
                                    {Pad::circle, TR("Back")}};
    if (mods_empty())
        content.hints = content.subtitle.empty() ? std::span<const Hint>{kBack}
                        : mods_tab_ == tab_installed ? std::span<const Hint>{kFind}
                                                     : std::span<const Hint>{kChoose};
    else if (mods_tab_ == tab_cheats && cheats_any_)
    {
        content.hints = cheat_bar_ >= 0 ? std::span<const Hint>{kBar}
                                        : std::span<const Hint>{kCheats};
    }
    draw_mods_list(c, content, open);
}

} // namespace pe::ui
