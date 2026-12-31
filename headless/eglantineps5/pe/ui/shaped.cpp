// EglantinePS5 - The menus' drawn style: surfaces, what is chosen, bars (the ground and the page bar's label: ground.cpp).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/shaped.hpp"

#include "pe/ui/path.hpp"
#include "pe/gfx/paint.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace pe::ui::shaped
{

namespace
{

const LookStyle &style()
{
    return *look_style();
}
Rect grown(const Rect &r, float by)
{
    return {r.x - by, r.y - by, r.w + 2.0f * by, r.h + 2.0f * by};
}

} // namespace

float corner(Size size, float tall)
{
    return std::min(size == Size::panel ? 24.0f : 18.0f, tall * 0.5f);
}

void drawn(gfx::DrawList &list, const Rect &r, float corner, Color fill, float depth, float loose, float rim, int seed)
{
    std::uint32_t dice = static_cast<std::uint32_t>(seed + 1) * 2654435761u;
    const bool out = r.h > 100.0f; // (a large one: never into what it holds)
    const auto off = [&]
    {
        dice ^= dice << 13, dice ^= dice >> 17, dice ^= dice << 5;
        const float v = static_cast<float>(dice % 1000u) / 999.0f;
        return loose * (out ? -v : 1.0f - 2.0f * v);
    };
    std::array<float, 8> o{};
    for (float &each : o)
        each = off();
    const std::array<Point, 4> at{{{r.x + o[0], r.y + o[1]}, {r.x + r.w - o[2], r.y + o[3]}, {r.x + r.w - o[4], r.y + r.h - o[5]}, {r.x + o[6], r.y + r.h - o[7]}}};
    const float k = std::min(corner, r.h * 0.46f);
    const auto cut = [&](float down)
    {
        Path p;
        const auto toward = [&](Point a, Point b, float by)
        {
            const float d = std::max(1.0f, std::hypot(b.x - a.x, b.y - a.y));
            return Point{a.x + (b.x - a.x) * by / d, a.y + (b.y - a.y) * by / d + down};
        };
        for (std::size_t i = 0; i < 4; ++i)
        {
            const Point here = at[i], from = at[(i + 3) % 4], to = at[(i + 1) % 4];
            const Point a = toward(here, from, k), b = toward(here, to, k), c1 = toward(here, from, k * 0.4477f), c2 = toward(here, to, k * 0.4477f);
            p.to(a.x, a.y).cubic(c1.x, c1.y, c2.x, c2.y, b.x, b.y, 8);
        }
        return p;
    };
    const Path top = cut(0.0f), below = cut(depth);
    if (depth > 0.0f)
        below.fill(list, kInk, rim);
    top.fill(list, kInk, rim);
    if (depth > 0.0f)
        below.fill(list, gfx::mix(fill, kInk, 0.42f));
    top.fill(list, fill);
}

Color words_on(Color fill)
{
    constexpr Color white{1.0f, 1.0f, 1.0f, 1.0f};
    return gfx::paint::contrast(white, fill) >= 3.2f ? white : kInk;
}

void here_line(Canvas &c, const Rect &r, float alpha)
{
    c.list.rounded_rect({r.x, r.y + 2.0f, r.w, 4.0f}, 0.0f, style().here.with_alpha(alpha));
}

// ---------------------------------------------------------------- surfaces

void plate(Canvas &c, const Rect &r, Size size, Color fill)
{
    if (size == Size::picture)
        return picture_rim(c, grown(r, -4.0f), 0.0f);
    c.list.rounded_rect(r, corner(size, std::min(r.w, r.h)), fill);
}

void panel(Canvas &c, const Rect &r)
{
    const bool low = r.h < 150.0f;
    drawn(c.list, r, low ? 18.0f : 26.0f, style().panel_fill, low ? 4.0f : 6.0f, 4.0f);
}

void picture(Canvas &c, std::uint32_t texture, const Rect &r, const Rect &uv, Size size, float border, Color rim, Color tint)
{
    const float round = corner(size, std::min(r.w, r.h));
    if (border > 0.0f)
        c.list.rounded_rect(grown(r, border), round + border, rim.with_alpha(tint.a));
    c.list.rounded_image(texture, r, uv, round, tint);
}

// ---------------------------------------------------------------- what is chosen

void mark(Canvas &c, const Rect &r)
{
    const bool low = r.h < 60.0f;
    c.list.note(gfx::Noted::highlight, {r.x - 4.0f, r.y - 4.0f, r.w + 8.0f, r.h + 12.0f});
    drawn(c.list, r, low ? 14.0f : 18.0f, style().mark, low ? 3.0f : 5.0f, low ? 2.0f : 3.0f, low ? 3.0f : 4.0f);
}

void picture_rim(Canvas &c, const Rect &r, float on)
{
    // (True arcs about the same middle as the picture's own corners.)
    constexpr float kLine = 4.0f;
    const float arc = corner(Size::picture, r.h), wide = 6.0f * on;
    c.list.rounded_rect(grown(r, wide + kLine), arc + wide + kLine, kInk);
    if (on > 0.01f)
        c.list.rounded_rect(grown(r, wide), arc + wide, style().mark_edge.with_alpha(on));
}

// ---------------------------------------------------------------- bars

void bar(Canvas &c, const Rect &r, float part)
{
    const LookStyle &l = style();
    const BarColours &ink = on_mark() ? l.bar_on_mark : lies() == Lies::side ? l.bar_on_side : l.bar;
    const float tall = std::min(r.h, 14.0f), y = r.y + (r.h - tall) * 0.5f;
    c.list.rounded_rect({r.x, y, r.w, tall}, tall * 0.5f, ink.rest);
    if (part > 0.0f)
        c.list.rounded_rect({r.x, y, std::max(tall, r.w * std::min(1.0f, part)), tall}, tall * 0.5f, ink.full);
}

} // namespace pe::ui::shaped
