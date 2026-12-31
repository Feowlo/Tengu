// EglantinePS5 - Launcher: the character on the achievements pages, with exactly the trophies the page counts.
// (gfx/carried.hpp draws them; this is where she stands, and when the page keeps its room for the list instead.)
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include "pe/ui/achievement_icons.hpp"
#include "pe/ui/achievement_places.hpp"
#include "pe/ui/components.hpp"
#include "pe/ui/paint_page.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace pe::ui
{

namespace view = achievement_view;

namespace
{

// Where she stands: the middle between her feet, the floor, and screen pixels to a metre of her.
struct Stand
{
    float x, floor, per_metre;
};
constexpr Stand kClassic{1530.0f, 920.0f, 500.0f};
constexpr Stand kLooked{1612.0f, 926.0f, 497.0f}; // (in her own look: where she stands on Home, a little further left)
constexpr gfx::Won kNotKnown{{-1, 0, 0, 0}, false};

} // namespace

const std::string &Launcher::carrying_file()
{
    if (const std::string who = character(); who != carry_of_)
    {
        carry_of_ = who;
        // (The one character whose trophies are made.)
        carry_file_ = who == "street" ? services_.carrying_file(who) : std::string{};
        textures_.figure_heaps_in(services_.heaps_folder());
    }
    return carry_file_;
}

bool Launcher::on_achievements() const
{
    return screen_ == Screen::achievements || modal_ == Modal::achievements || modal_shown_ == Modal::achievements;
}

// What she carries now: on a game's page what was won in it, else what was won in all of them. One that several saves of a
// game have is one trophy.
gfx::Won Launcher::carried_now() const
{
    gfx::Won won;
    const auto take = [&won](const view::Tally &tally)
    {
        for (std::size_t i = 0; i < won.count.size(); ++i)
            won.count[i] += tally.tier_earned[i];
    };
    if (modal_ == Modal::achievements || modal_shown_ == Modal::achievements)
    {
        if (!ach_ready_)
            return kNotKnown;
        const view::Counts &counts = ach_counts_;
        take(counts.headline());
        won.complete = counts.headline().total > 0 && counts.headline().earned == counts.headline().total;
        return won;
    }
    for (const std::uint64_t title : ach_titles_)
    {
        const AchievementSummary *summary = achievement_summary(title);
        if (summary == nullptr)
            return kNotKnown; // (every game is read once, in poll_achievements)
        take(summary->counts.headline());
    }
    return won;
}

bool Launcher::carrier_here()
{
    if (!prefs_.achievements || !on_achievements() || carrying_file().empty())
        return false;
    const gfx::Won won = carried_now();
    return won == kNotKnown || textures_.figure_state().can_show(won);
}

void Launcher::draw_carrier(Canvas &c)
{
    if (!carrier_here())
        return;
    const gfx::Won won = carried_now();
    const Stand at = look_style() != nullptr ? kLooked : kClassic;
    const gfx::Figure::Shown figure = textures_.figure(carry_file_, at.per_metre, motion() <= 0.0f, &won);
    carrier_in_ = figure.texture != 0 ? tween::cubic_out(figure.in) : 0.0f;
    if (figure.texture == 0)
        return;
    const float h = std::round(at.per_metre * figure.tall), w = h * figure.aspect;
    const Rect r{std::round(at.x - w * figure.middle), std::round(at.floor - h * (1.0f - figure.foot)), w, h};
    // The floor under her and her heap is darker.
    const Rect under{at.x + figure.ground_left * at.per_metre - 6.0f, at.floor - 14.0f, (figure.ground_right - figure.ground_left) * at.per_metre + 12.0f, 32.0f};
    c.list.shadow(under, 16.0f, 22.0f, Color{0.0f, 0.0f, 0.0f, 0.55f * carrier_in_});
    c.list.image(figure.texture, r, {0.0f, 0.0f, 1.0f, 1.0f}, Color{1.0f, 1.0f, 1.0f, carrier_in_});
}

// Under her what she carries, in numbers.
void Launcher::draw_carried_numbers(Canvas &c)
{
    const gfx::Won won = carried_now();
    if (won == kNotKnown)
        return;
    const float right = 1920.0f - layout::kMargin, cy = 1003.0f;
    if (won.all() == 0)
    {
        text_shrink(c, tr("Nothing won here yet."), right, cy + th().size_small * 0.36f, th().size_text, th().value, 620.0f,
                    Align::right);
        return;
    }
    constexpr float kMark = 26.0f, kApart = 28.0f;
    float x = right;
    for (int tier = 0; tier < view::kTiers; ++tier) // (from the right: platinum to bronze)
    {
        const int count = won.count[static_cast<std::size_t>(tier)];
        x -= text(c, std::to_string(count), x, cy + th().size_text * 0.36f, th().size_text, th().value, Align::right) + 10.0f + kMark;
        achievement_mark(c.list, tier, x + kMark * 0.5f, cy, kMark, count > 0);
        x -= kApart;
    }
}

} // namespace pe::ui
