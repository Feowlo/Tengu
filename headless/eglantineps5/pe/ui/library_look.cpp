// EglantinePS5 - The Library in the painted looks: Bold strokes, Ink and splats, One stroke.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The same page as library.cpp's, with the same keys and hints. How it is drawn and moves is
// paint_page.hpp's, as on every other page; here is what stands where.

#include "pe/ui/achievement_icons.hpp"
#include "pe/ui/achievement_view.hpp"
#include "pe/ui/launcher.hpp"
#include "pe/ui/shaped.hpp"

#include <algorithm>
#include <string>
#include <string_view>

namespace pe::ui
{
using audio::Cue;

float Launcher::library_pitch()
{
    return painted() ? page::places().pitch : 96.0f;
}

void Launcher::update_painted_pages(float dt)
{
    ease_marks(dt);
    if (!crafted())
        return;
    const int count = static_cast<int>(games_.size());
    const bool list = screen_ == Screen::achievements && !ach_games_.empty();
    // The colour of the game that is chosen (it comes with its cover; until then the one before stays).
    if (surfaces() == Surfaces::ribbon && (count > 0 || list))
    {
        std::string name, cover;
        if (modal_shown_ == Modal::achievements)
            cover = ach_cover_;
        else if (list)
            achievement_game(ach_games_[static_cast<std::size_t>(ach_rows_.selected)].of.title_id, &name, &cover);
        else if (screen_ == Screen::home && modal_shown_ == Modal::none && !home_entries().empty())
            cover = home_entries()[static_cast<std::size_t>(std::clamp(home_shown_, 0, static_cast<int>(home_entries().size()) - 1))].cover;
        else if (count > 0)
            cover = games_[static_cast<std::size_t>(library_.selected)].cover;
        const Cover image = textures_.cover(cover, 296.0f);
        if (image.texture != 0 || image.missing)
            use_game_colour(image.colour);
    }
    const auto on = [this](Screen screen) { return screen_ == screen && !transition_.running; };
    for (page::Choice *choice : {&library_choice_, &ach_choice_, &files_choice_, &language_choice_})
        choice->waits = page_bar_focus_;
    library_choice_.update(dt, library_.selected, count, on(Screen::library));
    ach_choice_.update(dt, ach_rows_.selected, static_cast<int>(ach_games_.size()), on(Screen::achievements));
    ach_item_choice_.update(dt, ach_view_.selected, static_cast<int>(ach_entries_.size()), modal_shown_ == Modal::achievements);
    files_choice_.update(dt, files_.selected, static_cast<int>(browse_entries_.size()), on(Screen::files));
    language_choice_.update(dt, language_.selected, language_.count, on(Screen::language));
}

void Launcher::draw_library_painted(Canvas &c)
{
    using page::words;
    gfx::DrawList &list = c.list;
    const page::Choice &choice = library_choice_;
    const Surfaces look_now = surfaces();
    const bool ink = look_now == Surfaces::ink, ribbon = look_now == Surfaces::ribbon;
    const page::Places at = page::places();
    const int count = static_cast<int>(games_.size());
    const Marks &paint = marks();
    const auto row_y = [&](int row) { return at.first + static_cast<float>(row) * at.pitch - library_.scroll(); };
    const Game *game = count > 0 ? &games_[static_cast<std::size_t>(library_.selected)] : nullptr;
    const bool remote = game != nullptr && game->remote;

    page::list_page(c, library_, choice, count);
    // While the list scrolls the stroke holds still at its end and the rows come under it.
    float cursor = at.first;
    if (count > 0)
        cursor = page::list_choice(c, choice, row_y, at.first, at.first + 5.0f * at.pitch);

    // A page that opens: the words come once their coat is under them.
    const float list_words = page::list_words(c), detail_words = page::detail_words(c);

    // ---- the rows ----
    list.push_opacity(list_words);
    if (count == 0)
        page::no_rows(c, !games_loaded_ || scan_.valid() ? tr("Reading your games…") : tr("No games found."));
    else
    {
        page::rows(c, library_, [&](int row, float y) {
            const Game &each = games_[static_cast<std::size_t>(row)];
            const float on = choice.on(row), inked = choice.ink(row) * list_words;
            const float size = 64.0f + 22.0f * on;
            if (each.remote)
                remote_cover(c, each.cover, {page::cover_x() - size * 0.5f, y - size * 0.5f, size, size}, size * 0.14f);
            else
                page::row_picture(c, each.cover, y, on);
            Color tone = th().copy;
            std::string meta;
            if (each.remote)
                meta = remote_state(each, &tone);
            else
                meta = each.versions >= 2 ? fill(tr("{0} versions"), {std::to_string(each.versions)}) + "  \xC2\xB7  " + each.format : each.format;
            page::row_words(c, each.name, meta, y, on, inked, tone);
            const Download *download = each.remote ? download_of(each.key) : nullptr;
            if (download != nullptr && download->total > 0 &&
                (download->state == DownloadState::downloading || download->state == DownloadState::verifying))
                filled_track(c, {page::name_x(), y + 26.0f, page::row_right() - page::name_x(), 8.0f},
                             static_cast<float>(static_cast<double>(download->done) / static_cast<double>(download->total)), th().accent);
        });
        words(c, fill(tr("{0} of {1}"), {std::to_string(library_.selected + 1), std::to_string(count)}), page::row_right(), at.count, 24.0f, th().copy,
              0.0f, 0.0f, Align::right);
    }
    list.pop_opacity();

    // ---- the chosen game ----
    if (game == nullptr)
        return;
    const float shown = tween::clamp01(detail_.value) * detail_words;
    if (look_style() != nullptr)
        return draw_library_details(c, *game, shown);
    if (remote)
    {
        const page::Large large = page::large_picture(choice);
        const float side = ribbon ? 296.0f : 292.0f;
        if (ink)
            list.splat(2, 1238.0f, 524.0f, 292.0f, 0.0f, paint.mark);
        list.push_opacity(0.25f + 0.75f * shown);
        remote_cover(c, game->cover, {large.x - side * 0.5f, large.y - side * 0.5f, side, side}, side * 0.07f, 0.9f);
        list.pop_opacity();
    }
    else
        page::draw_large(c, game->cover, choice, shown);

    list.push_opacity(shown);
    const float line = library_title_.draw(c, game->name);
    const float title_x = library_title_.x(), title_room = library_title_.room();
    if (remote)
    {
        Color tone = th().value;
        const std::string state = remote_state(*game, &tone);
        words(c, state, title_x, line, 26.0f, ribbon ? paint.ink : tone, 0.3f, title_room);
    }
    else
    {
        // "Played 2 hours ago  /  12 h in total": a line for each half (One stroke: the first).
        const std::string played = played_line(game->title_id);
        const std::size_t parted = played.find("  /  ");
        words(c, std::string_view{played}.substr(0, parted), title_x, line, 26.0f, ribbon ? paint.ink : th().value, 0.3f, title_room);
        if (parted != std::string::npos && !ribbon)
            words(c, std::string_view{played}.substr(parted + 5), title_x, line + 38.0f, 26.0f, th().value, 0.0f, title_room);
    }

    // ---- its achievements, and what it is ----
    float y = ribbon ? 638.0f : ink ? 642.0f : 640.0f;
    const AchievementSummary *earned = !remote && prefs_.achievements ? achievement_summary(game->title_id) : nullptr;
    if (earned != nullptr && earned->counts.headline().total > 0)
    {
        const achievement_view::Tally &tally = earned->counts.headline();
        page::progress(c, tr("Achievements"), fill(tr("{0} of {1}"), {std::to_string(tally.earned), std::to_string(tally.total)}), y,
                       static_cast<float>(tally.earned) / static_cast<float>(tally.total));
        y += 100.0f;
    }
    else
        y += 24.0f; // no list for it: what it is moves up
    const auto fact = [&](const char *label, std::string_view value, Color tone) {
        page::fact(c, label, value, y, tone);
        y += page::fact_pitch();
    };
    if (game->versions >= 2)
        fact(tr("Versions"), fill(tr("{0} versions"), {std::to_string(game->versions)}), th().title);
    else
        fact(tr("Version"), game->version.empty() ? std::string{"-"} : game->version, th().title);
    if (remote)
    {
        std::string sources;
        for (const std::string &name : game->sources)
            sources += (sources.empty() ? "" : ", ") + name;
        fact(game->sources.size() == 1 ? tr("Source") : tr("Sources"), sources, th().title);
    }
    else
    {
        fact(tr("Mods"), game->mods == 0 ? std::string{tr("None")} :
                                           fill(tr("{0} of {1} on"), {std::to_string(game->mods_on), std::to_string(game->mods)}), th().title);
        fact(tr("Language"), game->language, !game->language_note.empty() ? th().warning : th().title);
    }
    fact(tr("Size"), game->size, th().title);
    list.pop_opacity();

    // Cross: a splash bursts on the slab as the game starts.
    if (ink && !selected_game_.empty() && motion() > 0.0f)
    {
        const float t = launch_.progress() * th().launch_seconds / 0.16f;
        list.splat(3, 742.0f, cursor - 4.0f, 460.0f * tween::back_out(tween::clamp01(t)), 0.4f, paint.mark.with_alpha(tween::clamp01(t * 5.0f)));
    }
}

// Beside the list in a character's look: the game's wide picture, what was won of it, its name, and what it is.
void Launcher::draw_library_details(Canvas &c, const Game &game, float shown)
{
    using page::words;
    gfx::DrawList &list = c.list;
    const LookStyle &styled = *look_style();
    const OnGround beside(Lies::side);
    const float x = page::detail_x(), right = page::detail_right(), room = right - x;
    const Rect wide{x, 206.0f, 600.0f, 281.0f};
    list.push_opacity(0.25f + 0.75f * shown);
    if (game.remote)
    {
        shaped::plate(c, {wide.x - 4.0f, wide.y - 4.0f, wide.w + 8.0f, wide.h + 8.0f}, shaped::Size::picture, styled.raised);
        remote_cover(c, game.cover, {wide.x + (wide.w - 220.0f) * 0.5f, wide.y + 30.0f, 220.0f, 220.0f}, 16.0f, 0.9f);
    }
    else
        page::draw_wide(c, services_.card(game.title_id), game.cover, wide);
    list.pop_opacity();

    // ---- its trophies, one under the other ----
    const AchievementSummary *earned = !game.remote && prefs_.achievements ? achievement_summary(game.title_id) : nullptr;
    const achievement_view::Tally *tally = earned != nullptr && earned->counts.headline().total > 0 ? &earned->counts.headline() : nullptr;
    if (tally != nullptr)
    {
        const Rect plate{wide.x + wide.w + 24.0f, wide.y, right - wide.x - wide.w - 24.0f, wide.h};
        const OnGround on(Lies::panel);
        shaped::plate(c, {plate.x - 4.0f, plate.y - 4.0f, plate.w + 8.0f, plate.h + 8.0f}, shaped::Size::picture, styled.panel_fill);
        list.push_opacity(shown);
        for (int tier = 0; tier < achievement_view::kTiers; ++tier)
        {
            const auto i = static_cast<std::size_t>(tier);
            const float middle = plate.y + 34.0f + 68.0f * static_cast<float>(tier) + 4.0f;
            achievement_mark(list, tier, plate.x + 44.0f, middle, 52.0f, tally->tier_earned[i] > 0, tally->tier_total[i] > 0 ? 1.0f : 0.35f);
            words(c, fill(tr("{0} of {1}"), {std::to_string(tally->tier_earned[i]), std::to_string(tally->tier_total[i])}),
                  right - 18.0f, middle + 10.0f, 28.0f, th().title, 0.2f, plate.w - 92.0f, Align::right);
        }
        list.pop_opacity();
    }

    list.push_opacity(shown);
    words(c, game.name, x, 564.0f, 54.0f, th().title, 1.5f, room);
    if (game.remote)
    {
        Color tone = th().copy;
        const std::string state = remote_state(game, &tone);
        words(c, state, x, 612.0f, 28.0f, tone, 0.2f, room);
    }
    else
        words(c, played_line(game.title_id), x, 612.0f, 28.0f, th().copy, 0.0f, room);
    float y = 682.0f;
    if (tally != nullptr)
    {
        page::progress(c, tr("Achievements"), fill(tr("{0} of {1}"), {std::to_string(tally->earned), std::to_string(tally->total)}), y,
                       static_cast<float>(tally->earned) / static_cast<float>(tally->total));
        y = 792.0f;
    }
    const auto fact = [&](const char *label, std::string_view value, Color tone) {
        page::fact(c, label, value, y, tone);
        y += page::fact_pitch();
    };
    if (game.versions >= 2)
        fact(tr("Versions"), fill(tr("{0} versions"), {std::to_string(game.versions)}), th().title);
    else
        fact(tr("Version"), !game.addons.empty() ? game.addons : game.version.empty() ? std::string{"-"} : game.version, th().title);
    if (game.remote)
    {
        std::string sources;
        for (const std::string &name : game.sources)
            sources += (sources.empty() ? "" : ", ") + name;
        fact(game.sources.size() == 1 ? tr("Source") : tr("Sources"), sources, th().title);
    }
    else
    {
        fact(tr("Mods"), game.mods == 0 ? std::string{tr("None")} :
                                          fill(tr("{0} of {1} on"), {std::to_string(game.mods_on), std::to_string(game.mods)}), th().title);
        fact(tr("Language"), game.language, !game.language_note.empty() ? th().warning : th().title);
    }
    if (!game.remote)
    {
        const std::string mode = home_summary(game.file, game.title_id);
        fact(tr("Game settings"), mode + (mode.empty() ? "" : "  /  ") +
                                      (home_summary_own_ > 0 ? fill(tr("Settings changed: {0}"), {std::to_string(home_summary_own_)}) :
                                                               std::string{tr("Follows Settings")}), th().title);
    }
    fact(tr("Size"), game.format.empty() ? game.size : game.format + "  /  " + game.size, th().title);
    list.pop_opacity();
}

// "Mods and cheats" of the selected game: from its settings on what is installed, from the Library (L2) on what can be found.
void Launcher::open_mods(bool from_library)
{
    if (games_.empty() || games_[static_cast<std::size_t>(library_.selected)].remote ||
        games_[static_cast<std::size_t>(library_.selected)].title_id == 0)
    {
        cue(Cue::error);
        return;
    }
    Game &chosen = games_[static_cast<std::size_t>(library_.selected)];
    mods_from_library_ = from_library;
    browse_asked_ = false;
    services_.check_mod_updates(chosen.title_id);
    mod_rows_.visible = 4;
    mod_rows_.pitch = 96.0f;
    read_mods(chosen);
    show_mods_tab(from_library && services_.browse_offered(chosen.title_id) ? tab_mods : tab_installed);
    if (from_library)
        return open_modal(Modal::mods);
    modal_ = modal_shown_ = Modal::mods;
    message_.clear();
}

const char *Launcher::mods_name()
{
    return TR("Mods and cheats");
}

// Back to where it was opened: the Library, or the game's settings on its Mods row.
void Launcher::leave_mods()
{
    if (mods_from_library_)
    {
        close_modal();
        refresh_selected_game();
        return;
    }
    modal_ = modal_shown_ = Modal::game;
    message_.clear();
    cue(Cue::back);
}

} // namespace pe::ui
