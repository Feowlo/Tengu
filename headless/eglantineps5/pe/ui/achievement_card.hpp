// SPDX-License-Identifier: GPL-3.0-or-later
// The pop-up's card as a picture in memory, for where there is no launcher: over a running game. In the theme,
// text sizes and marks the menu uses.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "pe/gfx/font.hpp"
#include "pe/gfx/image.hpp"

namespace pe::ui
{

struct CardText
{
    std::string head; // "Achievement earned", or the game's name
    std::string name; // the achievement's
    std::string note; // "Not confirmed yet"; empty: none
    int tier = 0;     // 0 bronze .. 3 platinum
};

struct CardImage
{
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint32_t> pixels; // rows from the top; R in the low byte, then G, B and straight alpha
};

// scale: the picture's height over 1080.
// `icons`: the character's trophies (achievement_icons.hpp TrophyIcons), empty for the medals.
CardImage draw_achievement_card(const gfx::Font &font, const CardText &text, float scale, const gfx::Image &icons = {});

} // namespace pe::ui
