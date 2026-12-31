// SPDX-License-Identifier: GPL-3.0-or-later
// The page over a held game while its programs are made (prepare_screen.h).
#pragma once
#include "pe/gfx/font.hpp"
#include "pe/ui/achievement_card.hpp"

namespace pe::ui
{
// The whole picture, 1920 x 1080: thousandths of the work done, about how many seconds are left.
CardImage draw_prepare_picture(const gfx::Font &font, int thousandths, int seconds);
} // namespace pe::ui
