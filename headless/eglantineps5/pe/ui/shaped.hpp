// EglantinePS5 - What the menus are drawn with, in the colours of the theme in use (look_style.hpp), as the shared parts of
// every page use them (paint_page.cpp, widgets.cpp). Only while look_style() is there.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/ui/widgets.hpp"

namespace pe::ui::shaped
{

// ---- corners ----
enum class Size : std::uint8_t
{
    panel,
    picture,
    button,
    thumb, // a small picture
};
// The corner of something `tall` high, as every draw function takes it (gfx::cut_corners).
float corner(Size size, float tall);

// ---- drawn as the logo and the characters are: flat colours, an ink outline, one hard darker side below ----
constexpr gfx::Color kInk{0.075f, 0.055f, 0.085f, 1.0f}, kCream{0.969f, 0.902f, 0.804f, 1.0f};
// Cut by hand: its sides are up to `loose` px off, by `seed` (two that stand side by side have two; one that moves keeps its own).
void drawn(gfx::DrawList &list, const Rect &r, float corner, gfx::Color fill, float depth = 5.0f, float loose = 5.0f, float rim = 4.0f, int seed = 0);
gfx::Color words_on(gfx::Color fill); // white where it can be read, else ink

// ---- what a page lies on ----
void ground(gfx::DrawList &list);

// ---- the page bar ----
void tab_label(gfx::DrawList &list, float left, float right); // behind the name of the page shown, which is there
// Whether Home's picture is a bright one behind the page bar: the words there are dark then.
bool bright_top();
void set_bright_top(bool now);
void home_veil(gfx::DrawList &list, float amount); // over Home's picture, behind the page bar and the hints
constexpr float kHintsY = 1042.5f;
void here_line(Canvas &c, const Rect &r, float alpha); // what is chosen or shown without the focus

// ---- surfaces ----
void panel(Canvas &c, const Rect &r); // a dialog's, a page's; under the rows of a list
void plate(Canvas &c, const Rect &r, Size size, Color fill);
// A picture with the look's corners, `border` px of `rim` round it.
void picture(Canvas &c, std::uint32_t texture, const Rect &r, const Rect &uv, Size size, float border, Color rim, Color tint);

// ---- what is chosen ----
void mark(Canvas &c, const Rect &r);
// Round a picture at r: `on` 0..1 of the focus (else a quiet rim).
void picture_rim(Canvas &c, const Rect &r, float on);

// ---- bars ----
// In r's height, `part` of the way, in the colours of what it lies on.
void bar(Canvas &c, const Rect &r, float part);

} // namespace pe::ui::shaped
