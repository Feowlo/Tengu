// EglantinePS5 - Where things are on the achievements pages: alone, and beside the character.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/gfx/draw_list.hpp"
#include "pe/ui/layout.hpp"

namespace pe::ui
{

struct AchievementPlaces
{
    float wide;       // of every panel
    float right;      // a row's right column: the date or the progress
    float name;       // of a game in the list of all, at most
    float track;      // a row's bar
    float page_track; // a row's bar in a game's page
};
inline constexpr AchievementPlaces kAlone{1920.0f - 2.0f * layout::kMargin, 340.0f, 660.0f, 360.0f, 240.0f};
inline constexpr AchievementPlaces kBeside{1116.0f, 240.0f, 560.0f, 330.0f, 240.0f};

} // namespace pe::ui
