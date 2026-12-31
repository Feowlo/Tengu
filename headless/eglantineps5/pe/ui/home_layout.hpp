// EglantinePS5 - Where Home's row and lines go: Home itself (home.cpp) and its small preview in the
// setup guide and Settings (preview.cpp).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/core/strings.hpp"
#include "pe/gfx/draw_list.hpp"
#include "pe/ui/widgets.hpp"

#include <cmath>
#include <string>
#include <string_view>

namespace pe::ui::home
{

using gfx::Rect;

constexpr float kLeft = 120.0f;
constexpr float kRight = 1800.0f;

// The characters who can stand on Home (Preferences::home_figure), each by what it wears or has (never by a name), and
// where each stands. All stand at the right with their lowest point on kFigureFoot; a character's numbers are all here.
struct HomeCharacter
{
    const char *id;
    const char *label; // through tr()
    float per_metre;   // screen pixels to a metre of its figure
    float x;           // where across the screen it stands (between its feet)
    // Appearance > Last game in the row, off: the row ends before this, so that no square lies over its body. What it
    // spreads further may pass behind the squares.
    float clear;
    // In a character's look, whose Home has the whole screen for it: larger, before the frame, its headphones or face where
    // the ground's rings have their middle; and where the row ends.
    float full_per_metre;
    float full_x;
    float full_foot;
    float full_clear;
    // One that has no figure yet: where its picture (still.png) has its upper left corner there.
    float still_x = 0.0f, still_y = 0.0f;
};
inline constexpr HomeCharacter kHomeCharacters[] = {
    {"street", TR("Streetwear"), 477.0f, 1637.0f, 1545.0f, 552.0f, 1662.0f, 1050.0f, 1520.0f},
    // Further left: her habit raises a shadow beside her, which must stay on the screen.
    {"emo", TR("Emo"), 477.0f, 1478.0f, 1385.0f, 552.0f, 1660.0f, 1050.0f, 1520.0f},
    // Smaller: she is taller and her blades spread about as wide as she is high; all of it right of the card and under
    // the clock.
    {"vesper", TR("Blades"), 300.0f, 1637.0f, 1490.0f, 270.0f, 1626.0f, 818.0f, 1400.0f},
    {"jacket", TR("Jacket"), 477.0f, 1637.0f, 1500.0f, 552.0f, 1662.0f, 1050.0f, 1520.0f},
    {"hoodie", TR("Hoodie"), 477.0f, 1637.0f, 1500.0f, 528.0f, 1662.0f, 1032.0f, 1400.0f, 1398.0f, 132.0f},
    {"punk", TR("Punk"), 477.0f, 1637.0f, 1500.0f, 552.0f, 1662.0f, 1050.0f, 1520.0f, 1528.0f, 122.0f},
    {"coat", TR("White coat"), 477.0f, 1637.0f, 1500.0f, 520.0f, 1640.0f, 1040.0f, 1338.0f, 1338.0f, 160.0f},
};
constexpr float kFigureFoot = 950.0f;
// The numbers for an id (one set by hand that is not listed: as the first).
inline const HomeCharacter &home_character(std::string_view id)
{
    for (const HomeCharacter &who : kHomeCharacters)
        if (id == who.id)
            return who;
    return kHomeCharacters[0];
}

// Where a figure's picture goes: `middle` and `foot` are its picture's (gfx::Figure::Shown), x and `floor` where it stands.
inline gfx::Rect figure_rect(float per_metre, float tall, float aspect, float middle, float foot, float x, float floor)
{
    const float h = std::round(per_metre * tall), w = h * aspect;
    // (On whole points: its picture is shown as it was drawn.)
    return {std::round(x - w * middle), std::round(floor - h * (1.0f - foot)), w, h};
}

struct HomeLayout
{
    float card_top;   // the card's top, and the squares'
    float card_h;     // the card's height; it is a square, or as wide as the wide picture's shape
    float tile;       // a square's side
    float gap;        // between squares
    float after;      // the card to the first square
    float first_line; // the first line's baseline
};
// `wide`: the game on the card is its wide picture (Settings > Appearance > Game pictures on Home), else a larger square.
inline HomeLayout home_layout(bool wide)
{
    const float high = wide ? 340.0f : 176.0f, tile = wide ? 124.0f : 112.0f;
    // (High contrast has no labels in the page bar and no rims: a little higher, and closer.)
    return look_style() != nullptr ? HomeLayout{172.0f, high, tile, 16.0f, 40.0f, 728.0f} : HomeLayout{150.0f, high, tile, 16.0f, 28.0f, 744.0f};
}

// How bright a kept picture (24-bit TGA) is behind the page bar, 0..1; 0 when it cannot be read.
float top_light(const std::string &path);
// Dark in the lower left corner, where the words are.
void corner_veil(gfx::DrawList &list, gfx::Color under, float amount);
// The chosen game's name in raised letters (home_parts.cpp), its left end and baseline at x, y; side_of: Preferences::home_name_side.
void game_name(Canvas &c, const std::string &name, float x, float y, float width, int side_of);

// Where the row's place `k` is (0 the card; 1, 2.. the squares after it; -1.. gone at the left),
// for any fraction between them (the rectangles in between are mixed). `card_w`: the card's width.
inline Rect row_slot(const HomeLayout &layout, float card_w, float k)
{
    const float pitch = layout.tile + layout.gap;
    const auto at = [&](int place) -> Rect
    {
        if (place == 0)
            return {kLeft, layout.card_top, card_w, layout.card_h};
        if (place > 0)
            return {kLeft + card_w + layout.after + static_cast<float>(place - 1) * pitch, layout.card_top,
                    layout.tile, layout.tile};
        return {kLeft - layout.after - layout.tile + static_cast<float>(place + 1) * pitch, layout.card_top,
                layout.tile, layout.tile};
    };
    const float base = std::floor(k);
    const float t = k - base;
    const Rect a = at(static_cast<int>(base));
    if (t <= 0.0f)
        return a;
    const Rect b = at(static_cast<int>(base) + 1);
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.w + (b.w - a.w) * t, a.h + (b.h - a.h) * t};
}

} // namespace pe::ui::home
