// EglantinePS5 - A theme of the menus as data: its colours. The shapes are the same in all of them.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Every character has one (look_style.cpp). All pages are drawn with the same parts (paint_page.hpp, widgets.hpp, shaped.hpp,
// ground.hpp), as the logo and the characters are: flat colours, an ink outline, one hard darker side below.

#pragma once

#include "pe/gfx/draw_list.hpp"

#include <array>
#include <cstdint>
#include <span>

namespace pe::ui
{

// What a bar is drawn in, by what it lies on: what is won, and what is not.
struct BarColours
{
    gfx::Color full, rest;
};
// Words and their quiet kind.
struct Inks
{
    gfx::Color words, quiet;
};

struct LookStyle
{
    // ---- identity ----
    const char *id;             // in the settings file (/launcher/surfaces)
    const char *name, *summary; // TR() marked
    const char *character;      // whose it is (characters.hpp)
    bool everyone;              // offered to every profile; else only to one with that character

    // ---- colours ----
    gfx::Color panel_fill, raised, sunk;  // panels; what stands on them; tracks
    gfx::Color mark, mark_ink, mark_edge; // what is chosen, the words on it; the label of the page shown, a chosen picture's rim
    gfx::Color here;                      // the line under what is shown without the focus
    gfx::Color accent;                    // under white words
    gfx::Color warning;                   // on panels
    Inks on_panel, on_ground, on_side;    // words on panels, on the ground, and beside a list
    gfx::Color ground_warning;
    std::array<gfx::Color, 2> cloth;      // the ground, and the shapes on it
    BarColours bar, bar_on_mark, bar_on_side;
};

// All of them, in the order Settings shows them.
std::span<const LookStyle> look_styles();

} // namespace pe::ui
