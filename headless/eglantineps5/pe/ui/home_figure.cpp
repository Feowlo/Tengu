// EglantinePS5 - Launcher home: the character that stands there, on Achievements too in a look of its own.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"
#include "pe/ui/home_layout.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace pe::ui
{

using namespace home;

std::string Launcher::character() const
{
    if (look_style() != nullptr)
        return playing_character_.empty() ? std::string{look_style()->character} : playing_character_;
    return prefs_.home_figure.empty() || playing_character_.empty() ? prefs_.home_figure : playing_character_;
}

bool Launcher::home_figure_here()
{
    if (const std::string who = character(); home_figure_of_ != who)
    {
        home_figure_of_ = who;
        home_figure_file_ = services_.figure_file(home_figure_of_);
        home_still_file_ = home_figure_file_.empty() ? services_.character_picture(home_figure_of_, "still") : std::string{};
    }
    return !home_figure_file_.empty();
}

// (Home follows at once, not when a game starts.)
void Launcher::look_figure_row(PageRow &row)
{
    row.toggle = [this](bool on) { return edit_prefs([&](Preferences &p) { p.home_look_figure = on; }, true); };
    row.reset = [this] { return edit_prefs([](Preferences &p) { p.home_look_figure = true; }, true); };
}

bool Launcher::home_someone_here()
{
    const bool figure = home_figure_here();
    if (look_style() == nullptr)
        return figure;
    return prefs_.home_look_figure && (figure || !home_still_file_.empty());
}

void Launcher::draw_home_figure(Canvas &c)
{
    if (modal_shown_ == Modal::profiles && user_page_.choosing_character())
        return; // (one figure at a time: the chosen one, draw_user_figure)
    const LookStyle *const l = look_style();
    const bool here = home_figure_here();
    const bool full = l != nullptr; // (the page has the screen for it, Achievements too)
    // One that has no figure yet stands there as a picture, in its own look only.
    const Textures::Still still = textures_.still(0, full && !here ? home_still_file_ : std::string{});
    if (!here && still.texture == 0)
        return;
    // (In a look they may be away from Home; Achievements keeps them.)
    const float shown = !full ? home_shown_share() : prefs_.home_look_figure ? std::max(home_shown_share(), wide_share()) : wide_share();
    if (shown <= 0.01f)
        return;
    const HomeCharacter &who = home_character(home_figure_of_);
    // (On Achievements a little smaller and further left; it walks there with the ground.)
    const float aside = full ? wide_share() : 0.0f;
    const float per_metre = full ? who.full_per_metre * (1.0f - 0.10f * aside) : who.per_metre;
    const float x = full ? who.full_x - 50.0f * aside : who.x;
    // (One that floats is high already.)
    const float foot = full ? who.full_foot - (who.full_foot > 1000.0f ? 100.0f : 20.0f) * aside : kFigureFoot;
    if (!here)
    {
        const float part = 1.0f - 0.10f * aside, w = still.width * part, h = still.height * part;
        const Rect r{std::round(who.still_x + (still.width - w) * 0.5f - 50.0f * aside), std::round(who.still_y + still.height - 100.0f * aside - h), w, h};
        return c.list.image(still.texture, r, {0.0f, 0.0f, 1.0f, 1.0f}, Color{1.0f, 1.0f, 1.0f, shown});
    }
    // (One figure at a time: on the achievements pages the one that carries is asked for. The last picture of the one before
    // stays until the other is made, so that she is not gone as she walks from page to page.)
    const bool carrying = on_achievements() && carrier_here();
    gfx::Figure::Shown figure = carrying ? gfx::Figure::Shown{} : textures_.figure(home_figure_file_, full ? who.full_per_metre : who.per_metre, motion() <= 0.0f);
    float left = 1.0f;
    if (figure.texture == 0)
    {
        std::string whose;
        figure = textures_.figure_state().before(&whose);
        if (figure.texture == 0 || (whose != home_figure_file_ && whose != carry_file_))
            return;
        left = carrying ? 1.0f - carrier_in_ : 1.0f;
    }
    const Rect r = figure_rect(per_metre, figure.tall, figure.aspect, figure.middle, figure.foot, x, foot);
    c.list.image(figure.texture, r, {0.0f, 0.0f, 1.0f, 1.0f}, Color{1.0f, 1.0f, 1.0f, shown * left * tween::cubic_out(figure.in)});
}

// Whom the setup guide asks about.
bool Launcher::character_to_ask() const
{
    const std::string who = look_style() != nullptr ? character() : playing_character_;
    return !who.empty() && (!services_.figure_file(who).empty() || !services_.character_picture(who, "still").empty());
}

OptionPreview::Stander Launcher::home_stander()
{
    OptionPreview::Stander out;
    const bool full = look_style() != nullptr;
    const std::string who = full ? character() : playing_character_;
    if (asked_of_ != who)
    {
        asked_of_ = who;
        asked_figure_ = services_.figure_file(who);
        asked_still_ = asked_figure_.empty() ? services_.character_picture(who, "still") : std::string{};
    }
    const HomeCharacter &at = home_character(who);
    out.clear = full ? at.full_clear : at.clear;
    if (asked_figure_.empty())
    {
        if (const Textures::Still still = textures_.still(0, asked_still_); still.texture != 0)
            out.texture = still.texture, out.at = {at.still_x, at.still_y, still.width, still.height}, out.shown = 1.0f;
        return out;
    }
    const float per_metre = full ? at.full_per_metre : at.per_metre;
    const gfx::Figure::Shown figure = textures_.figure(asked_figure_, per_metre, motion() <= 0.0f);
    out.texture = figure.texture;
    out.shown = tween::cubic_out(figure.in);
    out.at = figure_rect(per_metre, figure.tall, figure.aspect, figure.middle, figure.foot, full ? at.full_x : at.x, full ? at.full_foot : kFigureFoot);
    return out;
}

} // namespace pe::ui
