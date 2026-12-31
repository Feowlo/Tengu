// EglantinePS5 - Shared components: the line under a list that goes on, and a tag on a row.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/components.hpp"

#include <cmath>
#include <string_view>

namespace pe::ui
{

void draw_more(Canvas &c, bool more, float middle, float top)
{
    if (!more)
        return;
    const float cy = top + (painted() ? 15.0f : 24.0f); // (clear of a panel's stitches)
    c.list.rounded_rect({middle - 44.0f, cy - 16.0f, 88.0f, 32.0f}, look_style() != nullptr ? 6.0f : 16.0f, th().title.with_alpha(0.16f));
    c.list.note(gfx::Noted::more, {middle - 44.0f, cy - 16.0f, 88.0f, 32.0f});
    // (It nods twice, then rests for a moment.)
    const float t = std::fmod(c.time, 2.4f), nod = t < 1.2f ? 3.0f * std::fabs(std::sin(t * 5.236f)) * motion() : 0.0f;
    const float y = cy - 1.0f + nod;
    c.list.line(middle - 11.0f, y - 5.0f, middle, y + 5.0f, 4.0f, th().title);
    c.list.line(middle, y + 5.0f, middle + 11.0f, y - 5.0f, 4.0f, th().title);
}

float draw_tag(Canvas &c, std::string_view value, float right, float cy, Color ink, Color fill)
{
    const float size = th().size_small;
    const float width = text_width(c, value, size) + 2.0f * tok::kSpace3;
    const float height = text_size(size) + 12.0f;
    // (In the looks a tag is a dab of darker paint.)
    if (on_mark())
    {
        dab(c, {right - width, cy - height * 0.5f, width, height}, marks().ink);
        ink = marks().mark;
    }
    else if (painted())
        dab(c, {right - width, cy - height * 0.5f, width, height}, th().base.with_alpha(fill.a >= 1.0f ? 1.0f : 0.62f));
    else
        c.list.rounded_rect({right - width, cy - height * 0.5f, width, height}, tok::kRadiusSmall, fill);
    text(c, value, right - tok::kSpace3, cy + text_size(size) * 0.35f, size, ink, Align::right);
    return width;
}

} // namespace pe::ui
