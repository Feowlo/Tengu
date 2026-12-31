// EglantinePS5 - Paint: what the painted looks' strokes, cut shapes and splats are made of.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Two parts, both made by code and always the same (docs/DESIGN-LANGUAGE.md):
//  - the sheets the shader reads (gl_batch.cpp): what is uneven about a brush and a pair of
//    scissors, as rows of one small picture, and four splats as distance fields;
//  - the colour rule: which colours a painting (or a game's art or cover) lends to the paint, held
//    so dark that white and grey words on it are always readable.

#pragma once

#include "pe/gfx/draw_list.hpp"
#include "pe/gfx/image.hpp"

#include <cstdint>

namespace pe::gfx::paint
{

// ---- the sheets ----
// One row is one line across the sheet's width (it repeats); the shader reads the middle of a row.
// Keep the rows in step with kFragment in gl_batch.cpp.
inline constexpr int kSheetWidth = 1024;
inline constexpr int kSheetRows = 32;
// How a brush's ends look across it, at s = -1.3 .. 1.3 of its half width. r: how early each
// bristle runs dry, of 1.5 times the dry length; g: the same without its fine parts (the shadow);
// b: how late the paint starts at the left, of the cap; a: the slope of r, -40 .. 40.
inline constexpr int kEndsSmall = 0, kEndsSmallCount = 8; // one row of a list, a bar
inline constexpr int kEndsWide = 8, kEndsWideCount = 4;   // a panel up to some 480 px
inline constexpr int kEndsTall = 12, kEndsTallCount = 4;  // a page: three passes of the brush
inline constexpr int kEndsThin = 16, kEndsThinCount = 4;  // a progress bar
// Along the stroke, 41 of the brush's half widths. r, g: how the two long sides waver; b, a:
// slower and quicker changes in it.
inline constexpr int kSides = 20, kSidesCount = 4;
// Across it, half a px a texel. r: the ridges of the bristles with the light on them; a: the
// finer ones that come and go; g, b: how each bristle pulls the colour along and across.
inline constexpr int kRidges = 24;
// Two px a texel: the outline of a shape cut by hand; r, g its top and foot, b, a its sides
// (0.5 +- a quarter of the amplitude).
inline constexpr int kCuts = 25, kCutsCount = 4;
Image sheet();

// Four splats, one in each channel: 0.5 at the edge, kSplatRange of the picture's width to 0 or 1.
// Thrown to the lower left, to the upper right, down, and one all round.
inline constexpr int kSplats = 4;
inline constexpr float kSplatRange = 0.06f;
Image splats();

// ---- colours ----
struct Lab // OKLab
{
    float l = 0.0f, a = 0.0f, b = 0.0f;
};
Lab to_lab(Color c);
Color from_lab(Lab c); // what a screen cannot show loses chroma, not hue
Color from_lch(float lightness, float chroma, float degrees);
float hue_of(Color c); // degrees, 0 .. 360
float chroma_of(Color c);
float light_of(Color c); // relative luminance (WCAG)
float contrast(Color a, Color b);
// c, darker (under light ink) or lighter until it stands `ratio` to `ink`; it keeps its hue.
Color against(Color c, Color ink, float ratio);

// ---- the colour rule ----
// The most light paint has where words lie, and what its ridges can add to that.
inline constexpr float kPaintLight = 0.085f;
inline constexpr float kRidgeLight = 1.18f;

enum class Rule : std::uint8_t
{
    led,   // one leading colour for the lists, another for the details (Bold strokes)
    local, // the painting's own colours where they are; the details led by one (One stroke)
};
struct Coats
{
    Image picture;          // the lists' coat, the details', a whole page's: each the whole screen, 160 x 90
    Color leading, details; // the colours that lead
};
// The colours of `picture` (seen filling the screen) as paint.
Coats coats(const Image &picture, Rule rule);
// What a game that has only a square cover is painted with (Home): `wide`, a backdrop made of the cover's colours,
// strong but dark enough for white words on its ridges; two that lead, for the coats behind the page: `deep` and `bright`.
struct Spread
{
    Image wide; // 160 x 90
    Color deep, second, bright;
};
Spread spread(const Image &cover);
// The accent of the bold strokes: a warm orange, or what is not in the painting when it leads with
// that itself.
Color bold_accent(Color leading, Color details);
// The colour a game is known by, from its cover, as strong as it may be with white words on it;
// alpha 0 when the cover is grey.
Color cover_accent(const Image &cover);

} // namespace pe::gfx::paint
