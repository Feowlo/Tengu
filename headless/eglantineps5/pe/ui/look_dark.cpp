// EglantinePS5 - The dark version of a look with a light ground (look_dark.hpp).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// As a menu's dark mode is made, not a veil over it: in OKLab, where equal steps look equal. The cloths become deep tones
// of their own hue; what lies on them is made as light as it needs; panels are dark already and stay the darkest.

#include "pe/ui/look_dark.hpp"

#include "pe/gfx/paint.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace pe::ui
{

namespace
{

namespace paint = gfx::paint;
using gfx::Color;

constexpr float kLight = 0.18f;      // of this luminance on, black words read better than white ones
constexpr float kGround = 0.375f;    // OKLab lightness of a light cloth's dark version
constexpr float kOther = 0.41f;      // the most a cloth has that was no light one
constexpr float kChosen = 0.92f;     // the most what is chosen has: white glares in the dark
constexpr float kWords = 4.6f;       // contrast of words (4.5:1 is asked)
constexpr float kMarks = 3.05f;      // of marks, rims and bars (3:1)
constexpr float kPanel = 1.55f;      // of a panel and what it lies on

bool light(Color c)
{
    return paint::light_of(c) > kLight;
}
Color at_lightness(Color c, float lightness, float chroma)
{
    Color out = paint::from_lch(lightness, chroma, paint::hue_of(c));
    out.a = c.a;
    return out;
}
// A cloth's dark version. (A pale one has little colour: it needs more of it in the dark not to be grey.)
Color deep(Color c)
{
    const float chroma = paint::chroma_of(c), l = paint::to_lab(c).l;
    if (light(c))
        return at_lightness(c, kGround, std::clamp(chroma * 1.4f, 0.028f, 0.060f));
    return l <= kOther ? c : at_lightness(c, kOther, chroma * 0.80f);
}
bool same(Color a, Color b)
{
    return a.r == b.r && a.g == b.g && a.b == b.b;
}
// As light as it takes to stand `ratio` to each of them.
Color lifted(Color c, std::initializer_list<Color> under, float ratio)
{
    for (const Color &each : under)
        c = paint::against(c, each, ratio);
    return c;
}

// An edge made lighter so: with a little less colour, or it glows.
Color lifted_edge(Color c, std::initializer_list<Color> under)
{
    const Color out = lifted(c, under, kMarks);
    return same(out, c) ? c : lifted(at_lightness(out, paint::to_lab(out).l, paint::chroma_of(out) * 0.86f), under, kMarks);
}

// What is faint on a cloth keeps its step from it, but on the lighter side.
Color faint(Color c, Color was, Color is)
{
    const float step = std::fabs(paint::to_lab(c).l - paint::to_lab(was).l);
    return at_lightness(c, paint::to_lab(is).l + std::clamp(step, 0.09f, 0.22f), std::min(paint::chroma_of(c), 0.05f));
}
// Words on a cloth that was light, and the quiet ones: with a breath of its hue.
Inks light_words(const LookStyle &l, Color cloth)
{
    return {l.on_panel.words, lifted(at_lightness(cloth, 0.84f, 0.022f), {cloth}, kWords)};
}

template <class Use> void each_colour(LookStyle &a, const LookStyle &b, Use use)
{
    for (Color LookStyle::*const one : {&LookStyle::panel_fill, &LookStyle::raised, &LookStyle::sunk, &LookStyle::mark, &LookStyle::mark_ink,
                                        &LookStyle::mark_edge, &LookStyle::here, &LookStyle::accent,
                                        &LookStyle::warning, &LookStyle::ground_warning})
        use(a.*one, b.*one);
    for (Inks LookStyle::*const one : {&LookStyle::on_panel, &LookStyle::on_ground, &LookStyle::on_side})
        use((a.*one).words, (b.*one).words), use((a.*one).quiet, (b.*one).quiet);
    for (BarColours LookStyle::*const one : {&LookStyle::bar, &LookStyle::bar_on_mark, &LookStyle::bar_on_side})
        for (Color BarColours::*const part : {&BarColours::full, &BarColours::rest})
            use((a.*one).*part, (b.*one).*part);
    for (std::size_t i = 0; i < a.cloth.size(); ++i)
        use(a.cloth[i], b.cloth[i]);
}

} // namespace

bool light_ground(const LookStyle &look)
{
    return light(look.cloth[0]) || light(look.cloth[1]);
}

LookStyle darker_look(const LookStyle &look)
{
    LookStyle d = look;
    d.cloth = {deep(look.cloth[0]), deep(look.cloth[1])};
    const Color ground = d.cloth[0], side = d.cloth[1];

    // ---- panels stay the darkest: as far from the cloths as they were, or far enough ----
    const auto apart = [&](std::size_t i) {
        return paint::contrast(d.panel_fill, d.cloth[i]) >= std::min(kPanel, paint::contrast(look.panel_fill, look.cloth[i]) - 0.01f);
    };
    for (int i = 0; i < 20 && !(apart(0) && apart(1)); ++i)
        d.panel_fill = at_lightness(d.panel_fill, paint::to_lab(d.panel_fill).l - 0.01f, paint::chroma_of(d.panel_fill));

    // ---- words ----
    if (light(look.cloth[0]))
        d.on_ground = light_words(look, ground);
    if (light(look.cloth[1]))
        d.on_side = light_words(look, side);
    if (paint::contrast(d.ground_warning, ground) < kWords)
        d.ground_warning = lifted(d.warning, {ground}, kWords);

    // ---- what is chosen, edges ----
    if (const float l = paint::to_lab(d.mark).l; l > kChosen)
        d.mark = at_lightness(d.mark, kChosen, std::max(paint::chroma_of(d.mark), 0.012f));
    d.mark_edge = lifted_edge(d.mark_edge, {d.panel_fill, ground});

    // ---- bars: beside a list they lie on the second cloth ----
    BarColours &bar = d.bar_on_side;
    if (light(look.cloth[1]))
    {
        bar = d.bar;
        bar.full = lifted(bar.full, {side}, kMarks);
    }
    bar.rest = faint(look.bar_on_side.rest, look.cloth[1], side);
    return d;
}

LookStyle between_looks(const LookStyle &a, const LookStyle &b, float t)
{
    LookStyle out = a;
    each_colour(out, b, [t](Color &one, const Color &other) { one = gfx::mix(one, other, t); });
    return out;
}

} // namespace pe::ui
