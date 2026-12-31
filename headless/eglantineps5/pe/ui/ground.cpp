// EglantinePS5 - What a page lies on, and the label of the page shown.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/shaped.hpp"

#include <algorithm>
#include <array>

namespace pe::ui::shaped
{

namespace
{

constexpr Rect kScreen{0.0f, 0.0f, 1920.0f, 1080.0f};
} // namespace

void ground(gfx::DrawList &list)
{
    const LookStyle *l = look_style();
    if (l == nullptr)
        return;
    // Two large shapes, cut by hand, a tone lighter: the same in every theme.
    list.rounded_rect(kScreen, 0.0f, l->cloth[0]);
    list.polygon(std::array<gfx::Point, 4>{{{1210.0f, -20.0f}, {1940.0f, -20.0f}, {1940.0f, 1100.0f}, {1050.0f, 1100.0f}}}, gfx::mix(l->cloth[0], l->cloth[1], 0.55f));
    list.polygon(std::array<gfx::Point, 4>{{{1640.0f, -20.0f}, {1940.0f, -20.0f}, {1940.0f, 1100.0f}, {1330.0f, 1100.0f}}}, l->cloth[1]);
}

// ---------------------------------------------------------------- the page bar's label and what is behind its words

namespace
{
bool bright = false;
} // namespace

bool bright_top()
{
    return bright;
}
void set_bright_top(bool now)
{
    bright = now;
}

void tab_label(gfx::DrawList &list, float left, float right)
{
    // (No bar: the name of the page shown is on a label, little more than the word.)
    drawn(list, {left - 15.0f, 48.0f, right - left + 30.0f, 46.0f}, 14.0f, look_style()->mark_edge, 2.0f, 2.5f, 2.5f);
}

void home_veil(gfx::DrawList &list, float amount)
{
    // Strong behind the words, gone soon below them. A bright picture gets a light veil, and dark words.
    const Color dark = gfx::mix(look_style()->panel_fill, kInk, 0.5f), top = bright ? Color{1.0f, 0.985f, 0.95f, 1.0f} : dark;
    const float full = (bright ? 0.62f : 0.705f) * amount;
    list.gradient_rect({0.0f, 0.0f, 1920.0f, 96.0f}, 0.0f, top.with_alpha(full), top.with_alpha(0.72f * full));
    list.gradient_rect({0.0f, 96.0f, 1920.0f, 104.0f}, 0.0f, top.with_alpha(0.72f * full), top.with_alpha(0.0f));
    list.gradient_rect({0.0f, 900.0f, 1920.0f, 180.0f}, 0.0f, dark.with_alpha(0.0f), dark.with_alpha(0.86f * amount));
}

} // namespace pe::ui::shaped
