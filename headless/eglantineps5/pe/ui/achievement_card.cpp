// SPDX-License-Identifier: GPL-3.0-or-later
#include "pe/ui/achievement_card.hpp"

#include "pe/gfx/image.hpp"
#include "pe/gfx/paint.hpp"
#include "pe/gfx/draw_list.hpp"

#include "pe/ui/achievement_icons.hpp"
#include "pe/ui/card_paint.hpp"
#include "pe/ui/theme.hpp"

#include <algorithm>
#include <cmath>

namespace pe::ui
{
namespace
{

using gfx::Color;
using Paint = CardPaint;

// ---- the painted looks' strokes and cut shapes, as the menu's shader draws them (gl_batch.cpp) ----
float smooth(float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
// The sheet of what is uneven (paint.hpp), channel `c` of `row` at x (in sheets), 0..1.
float uneven(float x, int row, int c)
{
    static const gfx::Image sheet = gfx::paint::sheet();
    const float at = (x - std::floor(x)) * static_cast<float>(sheet.width) - 0.5f, low = std::floor(at), part = at - low;
    const auto texel = [&](int i) {
        i = (i + sheet.width) % sheet.width;
        return static_cast<float>(sheet.rgba[(static_cast<std::size_t>(row) * static_cast<std::size_t>(sheet.width) + static_cast<std::size_t>(i)) * 4 +
                                             static_cast<std::size_t>(c)]) / 255.0f;
    };
    return texel(static_cast<int>(low)) * (1.0f - part) + texel(static_cast<int>(low) + 1) * part;
}

struct Brushed
{
    float x, y, length, width; // the middle of its start; all at 1080p
    float tilt, dry, cap;
    int ends;
    float edge, rim, shadow;
};
void stroke(Paint &p, const Brushed &b, Color colour)
{
    const float half = b.width * 0.5f, brush = std::min(half, 140.0f), px = 1.0f / p.scale;
    for (int iy = 0; iy < p.height; ++iy)
        for (int ix = 0; ix < p.width; ++ix)
        {
            const float along = (static_cast<float>(ix) + 0.5f) * px - b.x, across = (static_cast<float>(iy) + 0.5f) * px - b.y - b.tilt * along;
            if (std::fabs(across) > half + 24.0f || along < -16.0f || along > b.length + 16.0f)
                continue;
            const float at = along / brush / 41.0f;
            const float reach = half - 0.1f * brush * std::clamp(along / b.length, 0.0f, 1.0f);
            const float edge = reach + b.edge * brush * (uneven(at, gfx::paint::kSides + 1, across < 0.0f ? 0 : 1) * 2.0f - 1.0f);
            const float s = 0.5f + std::clamp(across / edge, -1.25f, 1.25f) / 2.6f;
            const float right = (b.length - uneven(s, b.ends, 0) * 1.5f * b.dry - along) * 0.6f, left = (along - uneven(s, b.ends, 2) * b.cap) * 0.9f;
            const float d = std::min({edge - std::fabs(across), left, right});
            const float cover = std::clamp(d / px + 0.5f, 0.0f, 1.0f);
            if (cover < 1.0f && b.shadow > 0.0f)
            {
                const float low = across - 5.0f, t = 0.5f + std::clamp(low / edge, -1.25f, 1.25f) / 2.6f;
                const float e = std::min({edge - std::fabs(low), b.length - uneven(t, b.ends, 1) * 1.5f * b.dry - along, along - uneven(t, b.ends, 2) * b.cap});
                p.put(ix, iy, Color{0.03f, 0.02f, 0.03f, b.shadow * smooth((e + 9.0f) / 18.0f)}, 1.0f);
            }
            if (cover <= 0.0f)
                continue;
            const float hair = uneven(across / 512.0f, gfx::paint::kRidges, 0) * 2.0f - 1.0f;
            const float up = left < edge - std::fabs(across) ? 0.0f : across < 0.0f ? 1.0f : -1.0f;
            const float lit = std::exp(-(d - 3.0f) * (d - 3.0f) / 6.8f) * std::max(up, 0.0f) * b.rim, dim = std::exp(-(d - 2.5f) * (d - 2.5f) / 12.0f) * std::max(-up, 0.0f) * b.rim;
            const auto shade = [&](float v) {
                v *= 1.0f + 0.05f * hair;
                v += (1.0f - v) * lit;
                return std::clamp(v * (1.0f - 1.1f * dim), 0.0f, 1.0f);
            };
            p.put(ix, iy, Color{shade(colour.r), shade(colour.g), shade(colour.b), colour.a}, cover);
        }
}

// Four corners cut by hand, clockwise from the top left.
void cut(Paint &p, const gfx::Point (&at)[4], Color colour, float amp, float seed, float shadow)
{
    const int row = gfx::paint::kCuts + static_cast<int>(seed) % gfx::paint::kCutsCount;
    const float px = 1.0f / p.scale;
    const auto inside = [&](float x, float y) {
        const float flat = (x - at[0].x) / 2048.0f + seed * 0.137f, tall = (y - at[0].y) / 2048.0f + seed * 0.271f;
        float d = 1e6f;
        for (int k = 0; k < 4; ++k)
        {
            const gfx::Point a = at[k], b = at[(k + 1) % 4];
            const float wx = b.x - a.x, wy = b.y - a.y;
            const float off = (uneven(k % 2 == 0 ? flat : tall, row, k == 0 ? 0 : k == 2 ? 1 : k == 1 ? 2 : 3) * 4.0f - 2.0f) * amp;
            d = std::min(d, (wx * (y - a.y) - wy * (x - a.x)) / std::max(1.0f, std::hypot(wx, wy)) + off);
        }
        return d;
    };
    for (int iy = 0; iy < p.height; ++iy)
        for (int ix = 0; ix < p.width; ++ix)
        {
            const float x = (static_cast<float>(ix) + 0.5f) * px, y = (static_cast<float>(iy) + 0.5f) * px;
            const float cover = std::clamp(inside(x, y) / px + 0.5f, 0.0f, 1.0f);
            if (cover < 1.0f && shadow > 0.0f)
                p.put(ix, iy, Color{0.03f, 0.02f, 0.03f, shadow * smooth((inside(x, y - 6.0f) + 9.0f) / 18.0f)}, 1.0f);
            p.put(ix, iy, colour, cover);
        }
}

// A box with a character's look's corners: cut, or round.
void corner_box(Paint &p, const gfx::Rect &r, float size, int cut, Color colour)
{
    if (cut == 0)
        return p.rounded_rect(r, size, colour);
    const float w = r.w * p.scale * 0.5f, h = r.h * p.scale * 0.5f, cx = r.x * p.scale + w, cy = r.y * p.scale + h, off = size * p.scale;
    p.fill(cx - w, cy - h, cx + w, cy + h, colour, [=](float x, float y) {
        const float dx = std::fabs(x - cx) - w, dy = std::fabs(y - cy) - h;
        const int here = y < cy ? (x < cx ? gfx::kCutUpperLeft : gfx::kCutUpperRight) : (x < cx ? gfx::kCutLowerLeft : gfx::kCutLowerRight);
        const float d = std::max(dx, dy);
        return (cut & here) != 0 ? std::max(d, (dx + dy + off) * 0.7071f) : d;
    });
}

// The won icon of a tier from the character's picture, `size` px a side about (cx, cy).
void trophy(Paint &p, const gfx::Image &icons, int tier, float cx, float cy, float size)
{
    const float side = size * p.scale;
    const int band = TrophyIcons::band(side), wide = TrophyIcons::kSize[band];
    const int left = std::clamp(tier, 0, 3) * 2 * wide, top = TrophyIcons::kTop[band];
    const float x0 = std::round(cx * p.scale - side * 0.5f), y0 = std::round(cy * p.scale - side * 0.5f), step = static_cast<float>(wide) / side;
    const auto texel = [&](int x, int y) {
        const std::size_t at = (static_cast<std::size_t>(top + std::clamp(y, 0, wide - 1)) * static_cast<std::size_t>(icons.width) + static_cast<std::size_t>(left + std::clamp(x, 0, wide - 1))) * 4;
        const float a = static_cast<float>(icons.rgba[at + 3]) / 255.0f;
        return Color{static_cast<float>(icons.rgba[at]) / 255.0f * a, static_cast<float>(icons.rgba[at + 1]) / 255.0f * a, static_cast<float>(icons.rgba[at + 2]) / 255.0f * a, a};
    };
    for (int y = 0; y < static_cast<int>(side); ++y)
        for (int x = 0; x < static_cast<int>(side); ++x)
        {
            const float u = (static_cast<float>(x) + 0.5f) * step - 0.5f, v = (static_cast<float>(y) + 0.5f) * step - 0.5f;
            const int iu = static_cast<int>(std::floor(u)), iv = static_cast<int>(std::floor(v));
            const float fu = u - static_cast<float>(iu), fv = v - static_cast<float>(iv);
            const Color c = gfx::mix(gfx::mix(texel(iu, iv), texel(iu + 1, iv), fu), gfx::mix(texel(iu, iv + 1), texel(iu + 1, iv + 1), fu), fv);
            if (c.a > 0.003f)
                p.put(static_cast<int>(x0) + x, static_cast<int>(y0) + y, {c.r / c.a, c.g / c.a, c.b / c.a, c.a}, 1.0f);
        }
}

} // namespace

CardImage draw_achievement_card(const gfx::Font &font, const CardText &words, float scale, const gfx::Image &icons)
{
    const bool drawn = icons.width == TrophyIcons::kWide && icons.height == TrophyIcons::kHigh; // (else the medals)
    const LookStyle *const styled = look_style();
    const auto mark_at = [&](Paint &p, float cx, float cy, float size) {
        if (drawn)
            trophy(p, icons, words.tier, cx, cy, size);
        else
            achievement_mark(p, words.tier, cx, cy, size, true);
    };
    scale = std::clamp(scale, 0.5f, 2.0f);
    const float head = text_size(th().size_small), name = text_size(30.0f);
    const bool paint = painted();
    const float left = paint ? 146.0f : 112.0f;
    // As wide as its longest line, within limits.
    const float longest = std::max({font.measure(words.head, head), font.measure(words.name, name),
                                    font.measure(words.note, head)});
    // (On paint it goes on until the brush runs dry.)
    const float beyond = !paint || styled != nullptr ? 0.0f : surfaces() == Surfaces::ink ? 40.0f : 120.0f;
    const float width = std::clamp(std::ceil(left + longest + 28.0f), look().large_text ? 700.0f : 640.0f, 900.0f) + beyond;
    const float room = width - left - 24.0f - beyond;
    const int lines = words.note.empty() ? 2 : 3;
    const float block = head * 1.45f * static_cast<float>(lines - 1) + name * 1.45f;
    const float height = std::max(120.0f, 32.0f + block) + (paint ? 44.0f : 0.0f);

    Paint p(static_cast<int>(std::lround(width * scale)), static_cast<int>(std::lround(height * scale)), scale);
    // A panel as the launcher's notices have it: the panel's colour, an edge in the accent.
    if (!paint)
    {
        p.rounded_rect({0.0f, 0.0f, width, height}, 20.0f, th().accent.with_alpha(0.70f));
        p.rounded_rect({2.0f, 2.0f, width - 4.0f, height - 4.0f}, 18.0f, th().panel.with_alpha(1.0f));
        mark_at(p, 60.0f, height * 0.5f, 68.0f);
    }
    else if (styled != nullptr)
    {
        // The look's panel, and what is chosen under the trophy.
        const float middle = height * 0.5f, tall = height - 24.0f;
        corner_box(p, {6.0f, 12.0f, width - 12.0f, tall}, 24.0f, 0, styled->panel_fill);
        const float side = std::min(tall - 12.0f, 104.0f);
        const gfx::Rect under{18.0f, middle - side * 0.5f, side, side};
        corner_box(p, under, 18.0f, 0, styled->mark);
        mark_at(p, under.x + side * 0.5f, middle, 72.0f);
    }
    else
    {
        // The Library's paint: a coat (or a shape in ink with its bright edge), and the bright stroke under the mark.
        const Color coat{th().panel.r, th().panel.g, th().panel.b, 1.0f}, bright = marks().wanted;
        const float middle = height * 0.5f;
        if (surfaces() == Surfaces::ink)
        {
            cut(p, {{34.0f, 20.0f}, {width - 6.0f, 8.0f}, {width - 12.0f, height - 18.0f}, {26.0f, height - 10.0f}}, bright, 2.5f, 19.0f, 0.40f);
            cut(p, {{26.0f, 18.0f}, {width - 22.0f, 14.0f}, {width - 18.0f, height - 24.0f}, {16.0f, height - 18.0f}}, coat, 2.5f, 10.0f, 0.0f);
            cut(p, {{8.0f, middle - 40.0f}, {134.0f, middle - 50.0f}, {124.0f, middle + 40.0f}, {16.0f, middle + 48.0f}}, bright, 2.0f, 1.0f, 0.35f);
        }
        else
        {
            const float half = (height - 30.0f) * 0.5f;
            stroke(p, {14.0f, middle + 5.0f, width - 18.0f, 2.0f * half, -10.0f / width, 110.0f, half, gfx::paint::kEndsSmall + 2, 0.09f, 0.12f, 0.45f}, coat);
            stroke(p, {4.0f, middle + 3.0f, 134.0f, 94.0f, -0.05f, 26.0f, 46.0f, gfx::paint::kEndsSmall + 5, 0.09f, 0.24f, 0.45f}, bright);
        }
        mark_at(p, 72.0f, middle, 72.0f);
    }

    // A line that does not fit gets smaller letters, then an ellipsis.
    const auto line = [&](const std::string &value, float size, float baseline, Color color) {
        const float wide = font.measure(value, size);
        const float used = wide > room ? std::max(size * 0.78f, size * room / wide) : size;
        p.text(font, font.fit(value, used, room), left, baseline, used, color);
    };
    float top = (height - block) * 0.5f;
    line(words.head, head, top + head * 1.08f, th().accent_pale);
    top += head * 1.45f;
    line(words.name, name, top + name * 1.04f, th().title);
    top += name * 1.45f;
    if (!words.note.empty())
        line(words.note, head, top + head * 1.04f, th().copy);

    return p.image();
}

} // namespace pe::ui
