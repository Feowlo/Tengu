// SPDX-License-Identifier: GPL-3.0-or-later
// The achievements' own marks: a medal for each tier (bronze one pip, silver two, gold three, platinum a four
// point star in a double ring) and one with a question mark for a hidden achievement. Plain shapes, drawn by
// whatever has circle(), ring() and line() as gfx::DrawList does: the launcher's list, and the pop-up's picture
// (headless/achievement_popup.cpp).
#pragma once
#include <cstdint>
#include <type_traits>
#include <algorithm>
#include <cmath>

#include "pe/gfx/draw_list.hpp"
#include "pe/ui/theme.hpp"

namespace pe::ui
{

inline gfx::Color tier_color(int tier)
{
    static constexpr std::uint32_t kColors[4] = {0xCD7F4A, 0xC3CCD6, 0xEBBB3C, 0x9FDCF2};
    return gfx::Color::rgb(kColors[std::clamp(tier, 0, 3)]);
}

// The looks' medal (docs/DESIGN-LANGUAGE.md): a disc laid on with a round brush in the tier's
// metal, not quite even at its edge, a lighter turn of the brush in it; a ring of the same brush
// until it is earned.
template <class Painter> void painted_disc(Painter &p, float cx, float cy, float size, gfx::Color metal)
{
    const float u = size * 0.01f;
    p.circle(cx, cy, 45.0f * u, metal);
    p.circle(cx + 3.2f * u, cy - 1.6f * u, 44.0f * u, metal);
    p.circle(cx - 2.6f * u, cy + 3.0f * u, 43.5f * u, metal);
    const gfx::Color light = gfx::mix(metal, gfx::Color{1.0f, 1.0f, 1.0f, metal.a}, 0.22f);
    const gfx::Color deep = gfx::mix(metal, gfx::Color{0.0f, 0.0f, 0.0f, metal.a}, 0.16f);
    const auto turn = [&](float radius, float from, float to, float thick, gfx::Color colour) {
        constexpr int kParts = 10;
        for (int i = 0; i < kParts; ++i)
        {
            const float a = from + (to - from) * static_cast<float>(i) / kParts, b = from + (to - from) * static_cast<float>(i + 1) / kParts;
            const float w = thick * (1.0f - 0.7f * static_cast<float>(i) / kParts);
            p.line(cx + std::cos(a) * radius, cy + std::sin(a) * radius, cx + std::cos(b) * radius, cy + std::sin(b) * radius, w, colour);
        }
    };
    turn(36.0f * u, 2.7f, 5.0f, 6.0f * u, light);
    turn(37.0f * u, -0.7f, 1.1f, 5.0f * u, deep);
}
template <class Painter> void painted_ring(Painter &p, float cx, float cy, float size, gfx::Color metal)
{
    const float u = size * 0.01f;
    constexpr int kParts = 40;
    for (int i = 0; i < kParts; ++i)
    {
        // Once round and a little over its own start, the brush giving out.
        const float a = -2.0f + 6.75f * static_cast<float>(i) / kParts, b = -2.0f + 6.75f * static_cast<float>(i + 1) / kParts;
        const float along = static_cast<float>(i) / kParts;
        const float radius = (41.5f + 2.2f * std::sin(a * 1.7f) - 2.5f * along) * u;
        p.line(cx + std::cos(a) * radius, cy + std::sin(a) * radius, cx + std::cos(b) * radius, cy + std::sin(b) * radius,
               (8.5f - 5.0f * along * along) * u, metal);
    }
}

// The icons of the chosen character's trophies (Launcher::character; art/characters/<id>/trophies.png), in place of the
// medals. One picture: a band for each size they are drawn for, in it bronze to platinum, each won and not yet won.
struct TrophyIcons
{
    static constexpr int kBands = 4, kWide = 768, kHigh = 214;
    static constexpr int kSize[kBands] = {96, 48, 36, 34}, kTop[kBands] = {0, 96, 144, 180};
    std::uint32_t texture = 0; // 0: none, the medals
    float scale = 1.0f;        // output pixels to a virtual one
    // The band for icons `wide` output pixels wide: the one of that size, or the next larger.
    static int band(float wide)
    {
        int best = 0;
        for (int i = 1; i < kBands; ++i)
            if (static_cast<float>(kSize[i]) >= wide - 2.1f)
                best = i;
        return best;
    }
};
inline TrophyIcons &trophy_icons()
{
    static TrophyIcons value;
    return value;
}

// In a square `size` wide centred on (cx, cy). earned: a filled medal with a dark mark; else its outline only.
template <class Painter>
void achievement_mark(Painter &p, int tier, float cx, float cy, float size, bool earned, float alpha = 1.0f)
{
    if constexpr (std::is_same_v<Painter, gfx::DrawList>)
        if (const TrophyIcons &icons = trophy_icons(); icons.texture != 0)
        {
            const int band = TrophyIcons::band(size * icons.scale), wide = TrophyIcons::kSize[band];
            // (As large as it was drawn when that is near enough, and on whole pixels: its lines are.)
            const float side = std::fabs(static_cast<float>(wide) - size * icons.scale) <= 2.1f ? static_cast<float>(wide) / icons.scale : size;
            const float x = std::round((cx - side * 0.5f) * icons.scale) / icons.scale, y = std::round((cy - side * 0.5f) * icons.scale) / icons.scale;
            const float u = static_cast<float>((std::clamp(tier, 0, 3) * 2 + (earned ? 0 : 1)) * wide), v = static_cast<float>(TrophyIcons::kTop[band]);
            // (One not yet won is a thin line: darker on bright paint, nearly black where that is not close to white.)
            const gfx::Color &under = marks().mark;
            const float light = earned || !on_mark() ? 1.0f : 0.3f * under.r + 0.6f * under.g + 0.1f * under.b > 0.88f ? 0.55f : 0.25f;
            return p.image(icons.texture, {x, y, side, side},
                           {u / TrophyIcons::kWide, v / TrophyIcons::kHigh, static_cast<float>(wide) / TrophyIcons::kWide, static_cast<float>(wide) / TrophyIcons::kHigh},
                           {light, light, light, alpha});
        }
    const float r = size * 0.5f;
    const gfx::Color metal = tier_color(tier).with_alpha(alpha);
    const gfx::Color ink = earned ? gfx::Color::rgb(0x1B1F1A, alpha) : metal; // theme: fixed, as the metals are
    if (crafted())
    {
        if (earned)
            painted_disc(p, cx, cy, size, metal);
        else
            painted_ring(p, cx, cy, size, metal);
    }
    else if (earned)
    {
        p.circle(cx, cy, r, metal);
        p.ring(cx, cy, r * 0.80f, std::max(1.0f, size * 0.035f), ink.with_alpha(alpha * 0.55f));
    }
    else
    {
        p.ring(cx, cy, r - size * 0.03f, std::max(1.5f, size * 0.06f), metal);
    }
    if (std::clamp(tier, 0, 3) == 3)
    {
        const float a = size * 0.30f, w = std::max(1.5f, size * 0.09f), d = size * 0.11f;
        p.line(cx, cy - a, cx, cy + a, w, ink);
        p.line(cx - a, cy, cx + a, cy, w, ink);
        p.line(cx - d, cy - d, cx + d, cy + d, w, ink);
        p.line(cx - d, cy + d, cx + d, cy - d, w, ink);
        return;
    }
    if (crafted())
    {
        // One, two or three short strokes, as a tally.
        const int strokes = std::clamp(tier, 0, 2) + 1;
        const float step = size * 0.17f, tall = size * 0.15f, lean = size * 0.03f;
        for (int i = 0; i < strokes; ++i)
        {
            const float x = cx + (static_cast<float>(i) - 0.5f * static_cast<float>(strokes - 1)) * step;
            const float up = (i == 1 ? 1.18f : 1.0f) * tall;
            p.line(x + lean, cy - up, x - lean, cy + tall, std::max(2.0f, size * 0.095f), ink);
        }
        return;
    }
    const float dot = size * 0.085f, gap = size * 0.22f;
    if (tier <= 0)
        p.circle(cx, cy, dot * 1.35f, ink);
    else if (tier == 1)
    {
        p.circle(cx - gap * 0.6f, cy, dot, ink);
        p.circle(cx + gap * 0.6f, cy, dot, ink);
    }
    else
    {
        p.circle(cx, cy - gap * 0.62f, dot, ink);
        p.circle(cx - gap * 0.72f, cy + gap * 0.52f, dot, ink);
        p.circle(cx + gap * 0.72f, cy + gap * 0.52f, dot, ink);
    }
}

template <class Painter> void hidden_mark(Painter &p, float cx, float cy, float size, float alpha = 1.0f)
{
    const gfx::Color grey = th().muted.with_alpha(alpha);
    const float w = std::max(1.5f, size * 0.07f);
    p.ring(cx, cy, size * 0.47f, w * 0.8f, grey);
    // "?": the bow, the stem and the dot.
    p.line(cx - size * 0.13f, cy - size * 0.11f, cx - size * 0.07f, cy - size * 0.20f, w, grey);
    p.line(cx - size * 0.07f, cy - size * 0.20f, cx + size * 0.07f, cy - size * 0.20f, w, grey);
    p.line(cx + size * 0.07f, cy - size * 0.20f, cx + size * 0.13f, cy - size * 0.11f, w, grey);
    p.line(cx + size * 0.13f, cy - size * 0.11f, cx, cy + size * 0.04f, w, grey);
    p.line(cx, cy + size * 0.04f, cx, cy + size * 0.09f, w, grey);
    p.circle(cx, cy + size * 0.23f, w * 0.75f, grey);
}

} // namespace pe::ui
