// EglantinePS5 - Launcher building blocks: backdrop, panels, plates, lists and hints.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/widgets.hpp"

#include "pe/gfx/paint.hpp"
#include "pe/ui/paint_page.hpp"
#include "pe/ui/shaped.hpp"
#include "pe/ui/layout.hpp"
#include "pe/ui/qr_code.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace pe::ui
{

namespace
{

FitReport fit_report = nullptr;

// A text colour as shown: with high contrast, greys go most of the way to white and accents a
// little, and faded text is less faded.
Color text_ink(Color color)
{
    if (!look().high_contrast)
        return color;
    const float high = std::max({color.r, color.g, color.b});
    const float low = std::min({color.r, color.g, color.b});
    const float lift = high - low > 0.24f ? 0.25f : 0.70f;
    return {color.r + (1.0f - color.r) * lift, color.g + (1.0f - color.g) * lift,
            color.b + (1.0f - color.b) * lift, 1.0f - (1.0f - color.a) * 0.5f};
}

// Draws at exactly `drawn` on the line laid out for text of `size`.
float draw_text(Canvas &c, std::string_view value, float x, float baseline, float size, float drawn,
                Color color, Align align, float tracking, float weight = 0.0f)
{
    gfx::TextStyle style;
    // (On paint the letters carry as the Library's do.)
    style.weight = weight > 0.0f || !painted() || c.flat ? weight : drawn >= 40.0f ? 1.3f : 0.3f;
    style.size = drawn;
    style.color = text_ink(color);
    style.align = align;
    style.tracking = tracking;
    return c.list.text(*c.fonts.font, c.fonts.texture, value, x, baseline + (drawn - size) * 0.35f,
                       style);
}
const Color kWhite{1.0f, 1.0f, 1.0f, 1.0f};
const Color kBlack{0.0f, 0.0f, 0.0f, 1.0f};

} // namespace

// ---------------------------------------------------------------- text

float text(Canvas &c, std::string_view value, float x, float baseline, float size, Color color,
           Align align, float tracking)
{
    return draw_text(c, value, x, baseline, size, text_size(size), color, align, tracking);
}

float text_width(Canvas &c, std::string_view value, float size, float tracking)
{
    return c.fonts.font->measure(value, text_size(size), tracking);
}

float text_fit(Canvas &c, std::string_view value, float x, float baseline, float size, Color color,
               float max_width, Align align)
{
    const float drawn = text_size(size);
    return draw_text(c, c.fonts.font->fit(value, drawn, max_width), x, baseline, size, drawn, color,
                     align, 0.0f);
}

void set_fit_report(FitReport report)
{
    fit_report = report;
}

float text_shrink(Canvas &c, std::string_view value, float x, float baseline, float size,
                  Color color, float max_width, Align align, float tracking, float least, float weight)
{
    const gfx::Font &font = *c.fonts.font;
    const float drawn = text_size(size);
    const float width = font.measure(value, drawn, tracking);
    if (width <= max_width)
        return draw_text(c, value, x, baseline, size, drawn, color, align, tracking, weight);
    // Larger text gives its extra size back before anything is cut.
    const float scale = std::max(least * size / drawn, max_width / width);
    if (fit_report != nullptr)
        fit_report(value, scale, width * scale > max_width + 0.5f);
    return draw_text(c, font.fit(value, drawn * scale, max_width + 0.5f, tracking * scale), x,
                     baseline, size, drawn * scale, color, align, tracking * scale, weight);
}

void text_block(Canvas &c, std::string_view value, float x, float first_baseline, float size,
                float line_height, Color color, float max_width, int max_lines, float least)
{
    c.list.set_role(gfx::Role::block);
    const gfx::Font &font = *c.fonts.font;
    const float full = text_size(size);
    float drawn = full;
    std::vector<std::string> lines = font.wrap(value, drawn, max_width);
    // A step smaller at a time, until the text fits its lines or the letters are as small as
    // allowed.
    // (Larger text gives its extra size back before anything is cut.)
    const float smallest = size * least;
    while ((static_cast<int>(lines.size()) > max_lines || font.cuts_word(value, drawn, max_width)) && drawn > smallest + 0.01f)
    {
        drawn = std::max(smallest, drawn * 0.94f);
        lines = font.wrap(value, drawn, max_width);
    }
    if (fit_report != nullptr && drawn < full)
        fit_report(value, drawn / full, static_cast<int>(lines.size()) > max_lines);
    // Lines never closer than 1.4 times the letters drawn (the spacing system's least leading),
    // whatever the caller asked: with Larger text the lines open up with the letters.
    line_height = std::max(line_height, drawn * 1.4f);
    const int count = std::min(static_cast<int>(lines.size()), max_lines);
    for (int line = 0; line < count; ++line)
    {
        const bool cut = line == count - 1 && static_cast<int>(lines.size()) > max_lines;
        // The last line that fits swallows the next one, so its ellipsis shows more follows.
        const std::string content =
            !cut ? lines[line] :
            lines[line] + (gfx::joins_without_space(lines[line], lines[line + 1]) ? "" : " ") + lines[line + 1];
        draw_text(c, font.fit(content, drawn, max_width), x,
                  first_baseline + line_height * static_cast<float>(line), size, drawn, color,
                  Align::left, 0.0f);
    }
    c.list.set_role(gfx::Role::none);
}

namespace
{

// The warning mark with its left edge at x, centred on the line of text of `size` at `baseline`.
// Returns the room it takes, the gap to the text included.
float warning_mark(Canvas &c, float x, float baseline, float size, Color color, bool draw = true)
{
    const float drawn = text_size(size);
    const float radius = drawn * 0.46f;
    if (draw)
    {
        const Color ink = text_ink(color);
        const float cx = x + radius;
        const float cy = baseline - size * 0.35f;
        c.list.ring(cx, cy, radius - 0.5f, drawn * 0.085f, ink);
        c.list.line(cx, cy - radius * 0.50f, cx, cy + radius * 0.10f, drawn * 0.11f, ink);
        c.list.circle(cx, cy + radius * 0.48f, drawn * 0.065f, ink);
    }
    return radius * 2.0f + drawn * 0.42f;
}

} // namespace

float notice(Canvas &c, std::string_view value, float x, float baseline, float size, Color color,
             float max_width, bool warning, Align align)
{
    if (!warning || value.empty())
        return text_shrink(c, value, x, baseline, size, color, max_width, align);
    const float mark = warning_mark(c, x, baseline, size, color, false);
    if (align == Align::right)
    {
        const float width = text_shrink(c, value, x, baseline, size, color, max_width - mark, align);
        warning_mark(c, x - width - mark, baseline, size, color);
        return width + mark;
    }
    warning_mark(c, x, baseline, size, color);
    return mark + text_shrink(c, value, x + mark, baseline, size, color, max_width - mark, align);
}

void notice_block(Canvas &c, std::string_view value, float x, float first_baseline, float size,
                  float line_height, Color color, float max_width, int max_lines, bool warning)
{
    const float mark = warning && !value.empty() ? warning_mark(c, x, first_baseline, size, color) : 0.0f;
    text_block(c, value, x + mark, first_baseline, size, line_height, color, max_width - mark,
               max_lines, kShrink);
}

float value_column(Canvas &c, std::initializer_list<std::string_view> labels, float left,
                   float column, float size, float tracking)
{
    float widest = 0.0f;
    for (const std::string_view label : labels)
        widest = std::max(widest, text_width(c, label, size, tracking));
    return std::max(column, left + widest + 32.0f); // the system's label-value gap
}

// ---------------------------------------------------------------- surfaces

TwoLines two_lines(float top, float height, float first_size, float second_size, bool second)
{
    if (!second)
        return {baseline(top, height, first_size), 0.0f};
    const float a = text_size(first_size), b = text_size(second_size);
    const float gap = std::max(10.0f, 0.45f * std::min(a, b));
    const float pair = 0.92f * a + gap + 0.92f * b;
    const float first = top + (height - pair) * 0.5f + 0.72f * a;
    return {first, first + 0.2f * a + gap + 0.72f * b};
}

float after(float top, float pitch, float size)
{
    return top + std::max(pitch, text_size(size) * 1.45f);
}

float block_ending_at(float bottom, float size, float line_height, int lines)
{
    const float drawn = text_size(size);
    const float leading = std::max(line_height, drawn * 1.4f);
    // Larger letters are drawn a little lower on their line (draw_text keeps them centred on it).
    return bottom - 0.2f * drawn - (drawn - size) * 0.35f - leading * static_cast<float>(std::max(lines, 1) - 1);
}

namespace
{
bool within(const Rect &r, const Rect &page)
{
    return page.w > 0.0f && r.x > page.x - 1.0f && r.y > page.y - 1.0f && r.x + r.w < page.x + page.w + 1.0f &&
           r.y + r.h < page.y + page.h + 1.0f;
}

// Which stroke this is: from its size, so it is the same every frame, also of one that moves (from its place it changed its
// edges at every step of a scroll). What is small and grows (a bar, a switch) goes by its height alone.
float stroke_of(const Rect &r)
{
    const float wide = r.h < 40.0f || r.w < 40.0f ? 0.0f : std::floor(r.w / 32.0f) * 0.61f;
    return std::floor(std::fmod(wide + std::fabs(r.h) * 0.137f, 7.0f) * 3.0f);
}

// The brush's ends for a stroke this wide, and over how many px its start is round.
struct Brush
{
    int ends;
    float cap;
};
Brush brush_for(float width, float seed)
{
    namespace paint = gfx::paint;
    const auto pick = [seed](int first, int count) { return first + static_cast<int>(std::fabs(seed)) % count; };
    const float half = width * 0.5f;
    if (width < 34.0f)
        return {pick(paint::kEndsThin, paint::kEndsThinCount), 1.06f * half};
    if (width < 190.0f)
        return {pick(paint::kEndsSmall, paint::kEndsSmallCount), 1.06f * half};
    if (width < 480.0f)
        return {pick(paint::kEndsWide, paint::kEndsWideCount), 0.71f * half};
    return {pick(paint::kEndsTall, paint::kEndsTallCount), 0.24f * half};
}

// How far along the coats of a page are: each starts a little after the one before. False: this
// one is not there yet.
bool laying(Canvas &c, float *length, float *dry, float *alpha)
{
    const float turn = 0.16f * static_cast<float>(std::min(c.laid, 3));
    ++c.laid;
    if (c.sweep < 1.0f)
    {
        const float t = tween::clamp01((c.sweep - turn) / (1.0f - 0.48f));
        if (t <= 0.0f)
            return false;
        // The bristles run ahead, then the paint fills in behind them.
        const float e = tween::cubic_out(t);
        *length *= 0.08f + 0.92f * e;
        *dry = std::min(*length * 0.8f, *dry * (1.0f + 1.4f * (1.0f - e)));
        *alpha *= tween::clamp01(t * 5.0f);
    }
    if (c.drying > 0.0f)
    {
        *dry += *length * 0.6f * c.drying;
        *length *= 1.0f - 0.35f * c.drying;
        *alpha *= 1.0f - c.drying * c.drying;
    }
    return *alpha > 0.004f;
}

// A stroke that picks up the colours behind it: the app's painting, or Home's picture over it.
// While one picture gives way to another the paint does with it.
void paint_over(Canvas &c, Stroke s, int which, float seed)
{
    float alpha = 1.0f;
    if (!laying(c, &s.length, &s.dry, &alpha))
        return;
    const Brush brush = brush_for(s.width, seed);
    gfx::StrokeLook l;
    l.tilt = s.tilt;
    l.dry = s.dry;
    l.cap = brush.cap;
    l.ends = brush.ends;
    l.seed = seed;
    l.edge = s.width > 200.0f ? 0.05f : 0.09f;
    l.ridge = 0.05f;
    l.rim = 0.10f;
    l.down = s.down;
    // A whole page in the painting's own colours would run through all of them: it has one that leads.
    l.coat = which == 0 && s.width > 200.0f ? 2 : which;
    const Color flat{th().panel.r, th().panel.g, th().panel.b, 1.0f};
    const auto layer = [&](std::uint32_t picture, float strength, bool under) {
        if (picture == 0 || strength * alpha <= 0.004f)
            return;
        l.coats = picture;
        l.shadow = under ? 0.40f : 0.0f; // one shadow for them all
        c.list.stroke(s.x, s.y, s.length, s.width, flat.with_alpha(strength * alpha), l, c.still);
    };
    const bool art = c.art_now != 0 || c.art_before != 0;
    const float covered = art ? c.art_shown : 0.0f;
    if (covered < 0.999f || (c.art_before == 0 && c.art_mix < 0.999f) || c.art_now == 0)
    {
        const std::uint32_t before = c.textures.coats_before(), now = c.textures.coats();
        if (now == 0)
        {
            l.coats = 0;
            c.list.stroke(s.x, s.y, s.length, s.width, flat.with_alpha(alpha), l, c.still);
        }
        const float fade = before != 0 ? c.textures.backdrop_fade() : 1.0f;
        layer(before, fade < 1.0f ? 1.0f : 0.0f, true);
        layer(now, fade, before == 0);
    }
    if (covered > 0.0f)
    {
        layer(c.art_before, c.art_mix < 0.999f ? covered : 0.0f, false);
        layer(c.art_now, covered * c.art_mix, false);
    }
}

// A cut shape round r, its long sides rising a little to the right.
void cut_over(Canvas &c, const Rect &r, Color colour, float reach, float amp, float shadow, float seed)
{
    float length = r.w, dry = 0.0f, alpha = 1.0f;
    if (!laying(c, &length, &dry, &alpha))
        return;
    // It snaps in from the left, tilted a little too far at first.
    const float t = c.sweep < 1.0f ? length / std::max(1.0f, r.w) : 1.0f;
    const float over = (1.0f - t) * 0.03f * r.w * motion(), dx = -(1.0f - t) * 60.0f * motion();
    const float up = std::min(reach, r.w * 0.012f + 2.0f), side = std::min(reach * 0.8f, r.h * 0.16f);
    const gfx::Point corners[4] = {{r.x - reach * 0.7f + dx, r.y - reach * 0.35f + up * 0.6f + over},
                                   {r.x + r.w + reach * 0.4f + dx, r.y - reach * 0.55f - up * 0.4f - over},
                                   {r.x + r.w + reach * 0.4f + side + dx, r.y + r.h + reach * 0.35f - up * 0.4f - over},
                                   {r.x - reach * 0.7f - side * 0.5f + dx, r.y + r.h + reach * 0.55f + up * 0.6f + over}};
    c.list.cut(corners, colour.with_alpha(alpha), {.amp = amp, .seed = seed, .shadow = shadow}, c.still);
}

void solid_panel(Canvas &c, const Rect &r, float radius)
{
    c.list.bordered_rect(r, radius, th().hc_panel, 2.0f, th().hc_panel_edge);
}

// The stroke that covers all of r: a little higher, starting before it, dry after it.
Stroke covering(const Rect &r)
{
    const float half = r.h * 0.5f + (r.h > 200.0f ? 10.0f : 16.0f);
    const float before = r.h > 200.0f ? std::min(0.24f * half, 40.0f) + 18.0f : 34.0f;
    // As far as there is room beside it.
    const float beyond = std::clamp(1908.0f - r.x - r.w, 36.0f, r.h > 200.0f ? 150.0f : 120.0f);
    Stroke s;
    s.x = r.x - before;
    s.length = r.w + before + beyond;
    s.tilt = -std::min(0.03f, 22.0f / std::max(1.0f, s.length));
    s.width = 2.0f * (half + 0.25f * std::fabs(s.tilt) * s.length);
    s.y = r.y + r.h * 0.5f - s.tilt * s.length * 0.5f;
    s.dry = beyond * 0.85f;
    return s;
}
} // namespace

void lay(Canvas &c, const Stroke &s, int which, float seed)
{
    if (look_style() != nullptr)
        return shaped::plate(c, {s.x, s.y - s.width * 0.5f, s.length - s.dry * 0.5f, s.width}, shaped::Size::button, look_style()->panel_fill);
    paint_over(c, s, which, seed);
}

void lay(Canvas &c, const Stroke &wanted, Color own, float seed, float rim, float shadow)
{
    if (look_style() != nullptr)
        return shaped::plate(c, {wanted.x, wanted.y - wanted.width * 0.5f, wanted.length - wanted.dry * 0.5f, wanted.width}, shaped::Size::button, own);
    Stroke s = wanted;
    float alpha = 1.0f;
    if (!laying(c, &s.length, &s.dry, &alpha))
        return;
    const Brush brush = brush_for(s.width, seed);
    gfx::StrokeLook l;
    l.tilt = s.tilt;
    l.dry = s.dry;
    l.cap = brush.cap;
    l.ends = brush.ends;
    l.seed = seed;
    l.edge = s.width < 34.0f ? 0.12f : 0.085f;
    l.ridge = 0.05f;
    l.rim = rim;
    l.shadow = shadow;
    c.list.stroke(s.x, s.y, s.length, s.width, own.with_alpha(alpha), l, c.still);
}

void coat(Canvas &c, const Rect &r, int which)
{
    if (look().high_contrast)
        solid_panel(c, r, std::min(shapes().page, r.h * 0.5f));
    else if (look_style() != nullptr)
        shaped::panel(c, r);
    else if (surfaces() == Surfaces::ink)
        cut_over(c, r, Color{th().panel.r, th().panel.g, th().panel.b, 1.0f}, r.h < 200.0f ? 16.0f : 22.0f, r.h < 200.0f ? 5.0f : 6.5f,
                 0.45f, stroke_of(r));
    else
        paint_over(c, covering(r), which, stroke_of(r));
}

void page_group(Canvas &c, const Rect &page)
{
    if (!crafted())
        return;
    c.group = page;
    coat(c, page);
}

void strip(Canvas &c, const Rect &r)
{
    if (look().high_contrast)
        solid_panel(c, {r.x - 12.0f, r.y, r.w + 24.0f, r.h}, r.h * 0.5f);
    else
        coat(c, r);
}

void mark(Canvas &c, const Rect &r, float on, bool leaving)
{
    on = tween::clamp01(on);
    if (on <= 0.004f)
        return;
    const Color paint = marks().mark;
    if (look().high_contrast)
    {
        c.list.rounded_rect(r, std::min(shapes().row, r.h * 0.5f), th().accent_deep.with_alpha(on));
        return;
    }
    if (look_style() != nullptr)
    {
        // (A word's is as high as a button and no higher.)
        const float high = r.h == 74.0f ? 60.0f : r.h; // (tab_bar.cpp)
        c.list.push_opacity(leaving || motion() <= 0.0f ? on : 1.0f);
        shaped::mark(c, {r.x, r.y + (r.h - high) * 0.5f, r.w, high});
        c.list.pop_opacity();
        return;
    }
    const float seed = 5.0f;
    if (motion() <= 0.0f)
    {
        leaving = false;
        c.list.push_opacity(on);
        on = 1.0f;
    }
    else
        c.list.push_opacity(leaving ? on * on : tween::clamp01(on * 4.0f));
    // (A card's is not a taller word's: hardly steeper, and it stays clear of the next card.)
    const bool card = r.h > 90.0f;
    const float up = card ? 7.0f : r.h * 0.12f;
    if (surfaces() == Surfaces::ink)
    {
        // The slab snaps in, a little past its tilt and back.
        const float over = leaving ? 0.0f : (1.0f - on) * std::min(r.h, 90.0f) * 0.22f, dx = leaving ? 0.0f : -(1.0f - on) * std::min(r.h, 90.0f) * 0.5f;
        const float lean = card ? 9.0f : r.h * 0.13f;
        const gfx::Point corners[4] = {{r.x - lean * 0.3f + dx, r.y + up * 0.5f + over},
                                       {r.x + r.w + lean + dx, r.y - up * 0.6f - over},
                                       {r.x + r.w - lean * 0.3f + dx, r.y + r.h - up * 0.2f - over},
                                       {r.x - lean * 1.2f + dx, r.y + r.h - up * 0.2f + up * 0.7f + over}};
        c.list.cut(corners, paint, {.amp = 2.0f, .seed = seed, .shadow = 0.30f}, c.still);
    }
    else
    {
        gfx::StrokeLook l;
        const float width = r.h * 1.06f, half = width * 0.5f;
        const Brush brush = brush_for(width, seed);
        const float before = card ? 12.0f : half * 0.25f, beyond = card ? 32.0f : half * 0.75f;
        float length = r.w + before + beyond;
        l.dry = card ? 18.0f : std::min(r.w * 0.4f, half * 0.8f);
        if (leaving)
        {
            l.dry += length * 0.6f * (1.0f - on);
            length *= 0.65f + 0.35f * on;
        }
        else
        {
            length *= 0.12f + 0.88f * on;
            l.dry = std::min(length * 0.8f, l.dry * (1.0f + 1.2f * (1.0f - on)));
        }
        l.tilt = -(card ? 0.8f : 1.6f) * up / (r.w + before + beyond);
        l.cap = card ? std::min(brush.cap * 0.8f, 40.0f) : brush.cap * 0.8f;
        l.ends = brush.ends;
        l.seed = seed;
        l.edge = card ? 0.05f : 0.09f;
        l.ridge = 0.05f;
        l.rim = surfaces() == Surfaces::ribbon ? 0.13f : 0.22f; // (white words: less light between the bristles)
        l.shadow = 0.45f;
        const float middle = r.y + r.h * 0.5f + (card ? 1.0f : 0.8f) * up;
        if (surfaces() == Surfaces::ribbon)
        {
            gfx::StrokeLook edge = l; // (light, as round Home's picture: a game's colour alone may be as dark as what it lies on)
            edge.rim = edge.ridge = 0.0f;
            c.list.stroke(r.x - before - 4.0f, middle, length + 6.0f, width + 8.0f, edge_paint(), edge, c.still);
            l.shadow = 0.0f;
        }
        c.list.stroke(r.x - before, middle, length, width, paint, l, c.still);
    }
    c.list.pop_opacity();
}

Color edge_paint()
{
    return gfx::mix(th().accent_pale, kWhite, 0.35f);
}

void here_line(Canvas &c, float x, float y, float width, float alpha)
{
    if (alpha <= 0.004f || width <= 1.0f)
        return;
    if (look_style() != nullptr)
        return shaped::here_line(c, {x, y, width, 8.0f}, alpha);
    const Color paint = surfaces() == Surfaces::ribbon ? th().accent_pale : marks().mark;
    dab(c, {x - 4.0f, y, width + 8.0f, 8.0f}, paint.with_alpha(alpha));
}

void dab(Canvas &c, const Rect &r, Color colour)
{
    if (r.w <= 0.5f || colour.a <= 0.0f)
        return;
    const float seed = stroke_of(r);
    if (look().high_contrast)
        c.list.rounded_rect(r, std::min(shapes().row, r.h * 0.5f), colour);
    else if (look_style() != nullptr)
        shaped::plate(c, r, shaped::Size::button, colour);
    else if (surfaces() == Surfaces::ink)
    {
        const float lean = std::min(r.h * 0.16f, 10.0f), up = std::min(r.h * 0.05f, 3.0f);
        const gfx::Point corners[4] = {{r.x, r.y + up}, {r.x + r.w, r.y - up}, {r.x + r.w - lean * 0.6f, r.y + r.h}, {r.x + lean * 0.4f, r.y + r.h + up}};
        c.list.cut(corners, colour, {.amp = std::min(2.0f, r.h * 0.05f), .seed = seed, .shadow = 0.0f});
    }
    else
    {
        // (A card's words reach its right side: its bristles all end beyond that.)
        const bool card = r.h > 90.0f;
        const float width = r.h * 1.06f, half = width * 0.5f, before = std::min(half * 0.2f, 12.0f);
        const Brush brush = brush_for(width, seed);
        gfx::StrokeLook l;
        l.dry = card ? 16.0f : std::min(r.w * 0.3f, half * 0.9f);
        l.cap = std::min(card ? std::min(brush.cap * 0.6f, 30.0f) : brush.cap * 0.6f, r.w * 0.3f);
        l.ends = brush.ends;
        l.seed = seed;
        l.edge = card ? 0.045f : 0.08f;
        l.ridge = 0.04f;
        l.rim = 0.10f;
        l.shadow = 0.0f;
        c.list.stroke(r.x - before, r.y + r.h * 0.5f, r.w + before + (card ? 12.0f : std::min(half * 0.4f, 14.0f)), width, colour, l);
    }
}

void brush_line(Canvas &c, const Rect &r, float alpha)
{
    const bool down = r.h > r.w;
    const Rect line = down ? Rect{r.x, r.y, 2.0f, r.h} : Rect{r.x, r.y, r.w, 2.0f};
    if (look().high_contrast)
        c.list.rounded_rect(line, 0.0f, th().hc_row_edge.with_alpha(0.6f));
    else if (surfaces() == Surfaces::ink || look_style() != nullptr)
        c.list.rounded_rect(line, 0.0f, th().text.with_alpha(alpha));
    else
    {
        const float length = down ? r.h : r.w, width = std::max(3.0f, down ? r.w : r.h);
        gfx::StrokeLook l;
        l.dry = std::min(length * 0.30f, 160.0f);
        l.cap = 6.0f;
        l.seed = stroke_of(r);
        l.ends = brush_for(width, l.seed).ends;
        l.edge = 0.25f;
        l.ridge = l.rim = l.shadow = 0.0f;
        l.down = down;
        c.list.stroke(down ? r.x + r.w * 0.5f : r.x, down ? r.y : r.y + r.h * 0.5f, length, width, th().text.with_alpha(alpha), l);
    }
}

void filled_track(Canvas &c, const Rect &track, float amount, Color colour)
{
    const bool hc = look().high_contrast;
    if (look_style() != nullptr && track.w >= 100.0f)
    {
        const float high = std::clamp(track.h * 2.0f, 16.0f, 24.0f);
        return shaped::bar(c, {track.x, track.y + (track.h - high) * 0.5f, track.w, high}, tween::clamp01(amount));
    }
    dab(c, track, hc ? th().text.with_alpha(0.14f) : th().level_track);
    // (The bars' fill is the look's bright paint; one that warns keeps its own.)
    if (!hc && colour.r == th().accent.r && colour.g == th().accent.g && colour.b == th().accent.b)
        colour = (on_mark() ? marks().ink : marks().mark).with_alpha(colour.a);
    if (amount > 0.0f)
        dab(c, {track.x, track.y - 1.0f, std::max(track.h, track.w * std::min(amount, 1.0f)), track.h + 2.0f}, colour);
}

void heading_rule(Canvas &c, float x, float y, float width)
{
    if (crafted())
        brush_line(c, {x, y - 1.0f, width, 3.0f}, 0.20f);
    else
        c.list.rounded_rect({x, y, width, 1.0f}, 0.0f, th().rule.with_alpha(0.6f));
}

float rise_from(float in, float travel)
{
    const float hop = crafted() ? 4.0f * std::sin(3.14159265f * tween::clamp01(in)) : 0.0f;
    return ((1.0f - in) * travel - hop) * motion();
}

void glass(Canvas &c, const Rect &r, float radius, Color tint, Color edge, float shadow)
{
    if (crafted())
    {
        if (!within(r, c.group))
        {
            if (painted())
                page::panel_coat(c, r);
            else
                coat(c, r);
            return;
        }
        // A part of a page that is painted already: a line where it meets the next part.
        if (r.x + r.w < c.group.x + c.group.w - 1.0f)
            brush_line(c, {r.x + r.w + layout::kGutter * 0.5f - 1.5f, r.y + 20.0f, 3.0f, r.h - 40.0f});
        if (r.y + r.h < c.group.y + c.group.h - 1.0f)
            brush_line(c, {r.x + 24.0f, r.y + r.h + 0.5f, r.w - 48.0f, 3.0f});
        return;
    }
    if (shadow > 0.0f)
        c.list.shadow({r.x + 4.0f, r.y + 12.0f, r.w - 8.0f, r.h - 8.0f}, radius, 32.0f,
                      kBlack.with_alpha(0.22f * shadow));
    if (look().high_contrast)
    {
        // A solid panel with a clear edge: nothing of the art shows through the text.
        c.list.bordered_rect(r, radius, th().hc_panel, 2.0f, th().hc_panel_edge);
        return;
    }
    // A flat surface: the art does not show through, and the edge is a hairline at most.
    // (with_alpha multiplies: the tint's own alpha is replaced, so the panel is opaque.)
    c.list.bordered_rect(r, radius, Color{tint.r, tint.g, tint.b, 1.0f}, 1.0f,
                         edge.with_alpha(std::min(edge.a, 0.07f)));
}

Plate row_plate()
{
    return {15.0f,
            th().row.with_alpha(0.90f),
            th().row_edge.with_alpha(0.47f),
            th().row_focus.with_alpha(0.95f),
            th().accent.with_alpha(0.44f),
            th().accent_deep.with_alpha(0.50f),
            th().accent.with_alpha(0.63f),
            true};
}
Plate list_plate()
{
    return {13.0f,
            th().list_row.with_alpha(0.91f),
            th().list_row_edge.with_alpha(0.47f),
            th().list_row_focus.with_alpha(0.95f),
            th().accent.with_alpha(0.44f),
            th().accent_deep.with_alpha(0.50f),
            th().accent.with_alpha(0.63f),
            true};
}
Plate in_group(Plate style, float gap)
{
    if (!crafted())
        return style;
    style.gap = gap;
    style.radius = shapes().row;
    return style;
}
Plate button_plate()
{
    return {crafted() ? shapes().row : 12.0f,
            th().row,
            kWhite.with_alpha(0.0f),
            th().row_focus,
            th().accent.with_alpha(0.50f),
            th().accent_deep.with_alpha(0.44f),
            th().accent.with_alpha(0.63f)};
}
Plate primary_plate()
{
    // The accent fill stays under the highlight, a shade lighter, so the main action reads as
    // the main action focused or not. (On paint bright means "here is the focus": at rest it is as quiet as the others.)
    if (painted())
        return button_plate();
    return {crafted() ? shapes().row : 12.0f,
            th().accent,
            kWhite.with_alpha(0.0f),
            gfx::mix(th().accent, kWhite, 0.12f),
            th().accent,
            th().accent,
            th().accent};
}
Plate tile_plate()
{
    return {12.0f,
            th().list_row,
            kWhite.with_alpha(0.0f),
            th().row_focus,
            th().accent.with_alpha(0.345f),
            th().accent_deep.with_alpha(0.376f),
            th().accent.with_alpha(0.63f)};
}
Plate nav_plate()
{
    return {12.0f,
            kWhite.with_alpha(0.0f),
            kWhite.with_alpha(0.0f),
            th().plate_focus.with_alpha(0.0f),
            th().accent.with_alpha(0.31f),
            th().accent_deep.with_alpha(0.31f),
            th().accent.with_alpha(0.50f),
            false,
            0.0f,
            0.0f,
            true};
}

void plate_rest(Canvas &c, const Plate &style, const Rect &r, bool last)
{
    c.list.set_role(gfx::Role::row);
    if (style.fill.a <= 0.0f && style.edge.a <= 0.0f)
    {
        c.list.set_role(gfx::Role::none);
        return;
    }
    if (painted() && !c.flat)
    {
        if (!style.on_panel)
            dab(c, r, style.fill);
        (void)last; // (rows on a coat have nothing between them, as the Library's)
        c.list.set_role(gfx::Role::none);
        return;
    }
    if (look().high_contrast)
        c.list.bordered_rect(r, style.radius, th().hc_row, 1.5f, th().hc_row_edge);
    else if (style.edge.a <= 0.0f)
        c.list.rounded_rect(r, style.radius, style.fill); // no edge to draw: none to fringe
    else if (const float ringed = motion_spec::ring_share(r); ringed >= 0.999f)
        c.list.rounded_rect(r, style.radius, style.fill); // the ring is its border
    else
        c.list.bordered_rect(r, style.radius, style.fill, 1.0f, style.edge.with_alpha(style.edge.a * (1.0f - ringed)));
    c.list.set_role(gfx::Role::none);
}

void plate_marked(Canvas &c, const Plate &style, const Rect &r, float amount)
{
    c.list.set_role(gfx::Role::row);
    if (painted())
        dab(c, r, th().level_track.with_alpha(0.55f)); // darker: its words stay as readable
    else
        c.list.rounded_rect(r, style.radius, th().row_focus.with_alpha(amount));
    c.list.set_role(gfx::Role::none);
}

void plate_fill(Canvas &c, const Plate &style, const Rect &r, float amount)
{
    // A focus style without a fill (Lift): the item keeps its own colour (and so does the item
    // it left: no fill fading there either). High contrast keeps its dark fill.
    if (amount <= 0.001f || !motion_spec::focus_colours())
        return;
    c.list.set_role(gfx::Role::row);
    if (look().high_contrast)
    {
        // The highlight is a dark fill inside a bright outline: it does not rest on colour.
        c.list.rounded_rect(r, style.radius, th().hc_focus.with_alpha(amount));
    }
    else
    {
        // The fill under it is the plate's own focus colour (the lighter grey; the lighter accent
        // for the main action), or the lighter grey where the plate has none.
        const Color fill = style.focus_base.a > 0.0f ? style.focus_base : th().row_focus;
        c.list.rounded_rect(r, style.radius, fill.with_alpha(amount));
    }
    c.list.set_role(gfx::Role::none);
}

namespace
{

Rect grown(const Rect &r, float by)
{
    return {r.x - by, r.y - by, r.w + 2.0f * by, r.h + 2.0f * by};
}

// The ring round r: a 3 px x `thick` white line kRingGap px outside it (ring_only() draws it).
constexpr float kRingGap = 3.0f;
Rect ring_rect(const Rect &r, float thick)
{
    const float out = kRingGap + 3.0f * thick;
    return {r.x - out, r.y - out, r.w + 2.0f * out, r.h + 2.0f * out};
}

// The outline alone: `thick` x 3 px, with a thin dark line inside it for Fluent's double border.
void ring_only(Canvas &c, const Plate &style, const Rect &r, float amount, float thick = 1.0f, bool inner = false)
{
    if (amount <= 0.001f)
        return;
    c.list.set_role(gfx::Role::focus);
    if (look().high_contrast)
    {
        c.list.bordered_rect(r, style.radius, th().hc_focus_edge.with_alpha(0.0f), 3.0f,
                             th().hc_focus_edge.with_alpha(amount));
    }
    else
    {
        // A white outline with a small gap, as the console's own screens mark focus. The accent
        // shows only in a style's glow.
        const float ring_w = 3.0f * thick;
        const Rect ring = ring_rect(r, thick);
        c.list.bordered_rect(ring, style.radius + kRingGap + ring_w, th().text.with_alpha(0.0f), ring_w,
                             th().text.with_alpha(amount));
        if (inner)
        {
            const Rect line{ring.x + ring_w, ring.y + ring_w, ring.w - 2.0f * ring_w, ring.h - 2.0f * ring_w};
            c.list.bordered_rect(line, style.radius + kRingGap, kBlack.with_alpha(0.0f), 1.0f,
                                 kBlack.with_alpha(0.55f * amount));
        }
    }
    c.list.set_role(gfx::Role::none);
}

// The highlight in the focus style in use (motion.hpp), in three layers: under the item (the
// lift shadow and the glow), its fill, and the ring over it. Each grows or shrinks as it arrives,
// and the item it left fades where it was (in the fill and the ring).
enum class Layer : std::uint8_t
{
    under,
    fill,
    ring,
};

bool ghost_shown(const motion_spec::FocusFx &fx, const Rect &r)
{
    if (!fx.ghost || fx.ghost_alpha <= 0.001f)
        return false;
    const float dx = (fx.ghost_rect.x + fx.ghost_rect.w * 0.5f) - (r.x + r.w * 0.5f);
    const float dy = (fx.ghost_rect.y + fx.ghost_rect.h * 0.5f) - (r.y + r.h * 0.5f);
    return dx * dx + dy * dy > 8.0f * 8.0f;
}

// The focus glint's frame (motion_spec::FocusGlint; tokens.hpp kHalo.., kShine..), on its own clock
// from the focus (at rest, as if long focused, while nothing moves).
Color argb(std::uint32_t v)
{
    return Color::rgb(v & 0xffffffu, static_cast<float>(v >> 24) / 255.0f);
}

void glint_frame(Canvas &c, const Plate &shaped, const Rect &r, const motion_spec::FocusFx &fx)
{
    const float age = fx.glint_moves ? fx.focus_age : 1000.0f; // 1000 s: settled, between bands
    // The ring (PS5ish AnimatedCoverBrush): 3 px, growing out from the item's edge to 6 px out as
    // the focus arrives, there from the first frame, its gradient turning 0 -> 359
    // degrees every 4 s.
    const float since = fx.glint_moves ? fx.age : 1000.0f;
    const float out = tok::kHaloOut * tween::cubic_out(since / tok::kHaloGrow);
    const float fade = 0.4f + 0.6f * tween::clamp01(since / tok::kHaloFade);
    const Rect ring = grown(r, out);
    const float radius = shaped.radius + out;
    const float turn = fx.glint_moves ? std::fmod(age, tok::kHaloTurn) / tok::kHaloTurn : 0.0f;
    c.list.push_opacity(fade);
    // The light (edalgrin .ps5-shine's ::after background) over the ring and the art, crossing it
    // in the first 30 % of each 7 s cycle (background-position 100 % -> 0 %, linear), then gone.
    const float cycle = std::fmod(age, tok::kShineCycle) / tok::kShineCycle;
    if (motion_spec::focus_glint() == motion_spec::FocusGlint::ring_light && fx.glint_moves &&
        cycle < tok::kShineMove)
        c.list.shine(ring, radius, 1.0f - cycle / tok::kShineMove, tok::kShineSize, tok::kShinePeak,
                     tok::kShineStops);
    c.list.halo_ring(ring, radius, tok::kHaloWidth, 6.2831853f * (359.0f / 360.0f) * turn, argb(tok::kHaloStops[0]),
                     argb(tok::kHaloStops[1]), tok::kHaloStopMid, argb(tok::kHaloStops[2]));
    c.list.pop_opacity();
}

void styled_focus(Canvas &c, const Plate &style, const Rect &r, Layer layer, bool art = false)
{
    const motion_spec::FocusFx fx = motion_spec::fx();
    const Rect at = grown(r, fx.inflate);
    Plate shaped = style;
    shaped.radius = std::max(0.0f, style.radius + fx.inflate * 0.5f);
    Plate old = style;
    old.radius = fx.ghost_radius;
    const Rect gone = grown(fx.ghost_rect, fx.ghost_inflate);
    switch (layer)
    {
    case Layer::under:
        if (look().high_contrast)
            return;
        if (fx.shadow > 0.0f)
        {
            // Without a focus fill the item keeps its colour: its surface is not quite opaque, so
            // the shadow is only drawn below it, never through it.
            const bool below_only = !motion_spec::focus_colours();
            if (below_only)
                c.list.push_clip({at.x - 48.0f, at.y + at.h, at.w + 96.0f, 64.0f});
            c.list.shadow({at.x + 4.0f, at.y + 12.0f, at.w - 8.0f, at.h}, shaped.radius + 6.0f, 26.0f,
                          kBlack.with_alpha(0.55f * fx.shadow * fx.alpha));
            if (below_only)
                c.list.pop_clip();
        }
        if (fx.glow > 0.0f)
            c.list.shadow(grown(at, 6.0f), shaped.radius + 6.0f, 18.0f,
                          th().accent.with_alpha(0.6f * fx.glow * fx.alpha));
        return;
    case Layer::fill:
        if (ghost_shown(fx, r))
            plate_fill(c, old, gone, fx.ghost_alpha);
        plate_fill(c, shaped, at, fx.alpha);
        return;
    case Layer::ring:
    {
        motion_spec::drawn(r, style.radius);
        if (ghost_shown(fx, r))
            ring_only(c, old, gone, fx.ghost_alpha * 0.8f, fx.ring, fx.inner_line);
        // Focused art: the focus glint's frame in place of the white ring.
        if (art && motion_spec::glint_shown())
        {
            motion_spec::glint_drawn();
            glint_frame(c, shaped, r, fx);
            return;
        }
        ring_only(c, shaped, at, fx.alpha * fx.ring_alpha, fx.ring, fx.inner_line);
        return;
    }
    }
}

} // namespace

namespace
{
// What is focused is under the bright paint, not in a ring.
bool under_paint(const Canvas &c, const Plate &style)
{
    return painted() && !c.flat && !style.ring;
}
} // namespace

void focus_under(Canvas &c, const Plate &style, const Rect &r)
{
    if (under_paint(c, style))
        return;
    styled_focus(c, style, r, Layer::under);
}

void focus_fill(Canvas &c, const Plate &style, const Rect &r, float amount)
{
    if (under_paint(c, style))
    {
        if (amount <= 0.001f)
            return;
        c.list.set_role(gfx::Role::focus);
        c.list.push_opacity(amount);
        if (style.on_panel)
            page::bright_row(c, r, style.lead);
        else
            mark(c, r, motion_spec::paint_laid());
        c.list.pop_opacity();
        c.list.set_role(gfx::Role::none);
        motion_spec::drawn(r, style.radius);
        return;
    }
    if (amount >= 0.999f)
        styled_focus(c, style, r, Layer::fill);
    else
        plate_fill(c, style, r, amount);
}

void focus_ring(Canvas &c, const Plate &style, const Rect &r, float amount, bool art)
{
    if (under_paint(c, style))
        return;
    // The highlight itself (amount 1) is drawn in the focus style; an outline fading with its
    // item stays plain.
    if (amount >= 0.999f)
        styled_focus(c, style, r, Layer::ring, art);
    else
        ring_only(c, style, r, amount);
}

void plate_focus(Canvas &c, const Plate &style, const Rect &r, float amount)
{
    if (amount >= 0.999f)
        focus_under(c, style, r);
    focus_fill(c, style, r, amount);
    focus_ring(c, style, r, amount);
}

void plate(Canvas &c, const Plate &style, const Rect &r, float focus)
{
    plate_rest(c, style, r);
    plate_focus(c, style, r, focus);
}

void Glide::snap(const Rect &r, float radius)
{
    motion_.snap(r, radius);
    placed_ = true;
    seen_ = true;
}

void Glide::to(const Rect &r, float radius)
{
    if (!placed_ || motion() <= 0.0f)
    {
        snap(r, radius);
        return;
    }
    motion_.to(r, radius);
    seen_ = true;
}

void Glide::follow(const Rect &r, float radius)
{
    if (!placed_ || motion() <= 0.0f)
    {
        snap(r, radius);
        return;
    }
    motion_.follow(r, radius);
    seen_ = true;
}

void Glide::update(float dt)
{
    // Not drawn last frame: the next time it is, it starts where its item is.
    if (!seen_)
        placed_ = false;
    seen_ = false;
    motion_.update(dt);
}

void cover(Canvas &c, const std::string &path, const Rect &r, float radius, float shadow)
{
    if (shadow > 0.0f && look_style() == nullptr)
        c.list.shadow({r.x + 3.0f, r.y + 10.0f * shadow, r.w - 6.0f, r.h - 4.0f}, radius,
                      24.0f * shadow, kBlack.with_alpha(0.5f));
    if (look_style() != nullptr)
        radius = shaped::corner(r.w > 150.0f ? shaped::Size::picture : shaped::Size::thumb, r.h);
    const Cover image = c.textures.cover(path, r.w);
    const float fade = image.texture != 0 ? tween::cubic_out(image.age / 0.22f) : 0.0f;
    if (fade < 1.0f)
    {
        // A dark tile until the cover is ready; the app icon when the game has none.
        c.list.gradient_rect(r, radius, th().cover_top, th().cover_bottom);
        if (image.missing && c.textures.brand() != 0)
            c.list.rounded_image(c.textures.brand(), r, {0.0f, 0.0f, 1.0f, 1.0f}, radius,
                                 kWhite.with_alpha(0.92f));
    }
    if (image.texture != 0)
        c.list.rounded_image(image.texture, r, {0.0f, 0.0f, 1.0f, 1.0f}, radius,
                             kWhite.with_alpha(fade));
    c.list.bordered_rect(r, radius, kWhite.with_alpha(0.0f), 1.0f, kWhite.with_alpha(0.10f));
}

void controller_icon(Canvas &c, const Rect &r, float lit)
{
    const std::uint32_t picture = c.textures.controller();
    if (picture == 0)
        return;
    const float u = r.w / 72.0f; // the picture is drawn in a 72x50 box
    c.list.image(picture, r, {0.0f, 0.0f, 1.0f, 1.0f},
                 gfx::mix(th().controller.with_alpha(0.45f), th().controller, lit));
    if (lit > 0.01f)
    {
        // The light bar on either side of the touchpad.
        const Color bar = th().accent.with_alpha(lit);
        for (const float x : {26.0f, 46.0f})
            c.list.line(r.x + x * u, r.y + 10.0f * u, r.x + x * u, r.y + 19.0f * u, 1.4f * u, bar);
    }
}

float knob_reach(float position)
{
    return crafted() ? 4.0f * std::sin(3.14159265f * tween::clamp01(position)) * motion() : 0.0f;
}

void switch_paint(Canvas &c, const Rect &track, float position)
{
    dab(c, track, th().toggle_track);
    // The stroke runs from the left to the middle of the knob.
    dab(c, {track.x, track.y, (track.h * 0.5f + (track.w - track.h) * position + track.h * 0.4f) * std::min(1.0f, position * 4.0f), track.h},
        on_mark() ? marks().ink : marks().mark);
}

void toggle(Canvas &c, float right, float cy, float position)
{
    constexpr float kWidth = 64.0f;
    constexpr float kHeight = 34.0f;
    const Rect track{right - kWidth, cy - kHeight * 0.5f, kWidth, kHeight};
    if (painted())
        switch_paint(c, track, position);
    else
    {
        c.list.bordered_rect(track, kHeight * 0.5f, th().toggle_track.with_alpha(0.95f), 1.0f,
                             th().row_edge.with_alpha(0.7f));
        c.list.hgradient_rect(track, kHeight * 0.5f, th().accent.with_alpha(0.95f * position),
                              th().toggle_end.with_alpha(0.95f * position));
    }
    const float knob_x = track.x + kHeight * 0.5f + (kWidth - kHeight) * position;
    c.list.shadow({knob_x - 12.0f, cy - 10.0f, 24.0f, 24.0f}, 12.0f, 6.0f, kBlack.with_alpha(0.35f));
    const float reach = knob_reach(position);
    c.list.rounded_rect({knob_x - 12.5f - reach, cy - 12.5f, 25.0f + 2.0f * reach, 25.0f}, 12.5f,
                        gfx::mix(th().copy, on_mark() ? marks().mark : on_accent_fill(th().title), position));
}

void progress_bar(Canvas &c, const Rect &bar, float amount)
{
    if (painted())
        return filled_track(c, bar, amount, th().accent);
    c.list.rounded_rect(bar, bar.h * 0.5f, th().panel_edge.with_alpha(0.22f));
    if (amount > 0.0f)
        c.list.rounded_rect({bar.x, bar.y, std::max(bar.h, bar.w * std::clamp(amount, 0.0f, 1.0f)), bar.h},
                            bar.h * 0.5f, th().accent);
}

void level_bar(Canvas &c, float right, float cy, float width, float level, float focus)
{
    constexpr float kHeight = 8.0f;
    const Rect track{right - width, cy - kHeight * 0.5f, width, kHeight};
    const float filled = std::max(kHeight, width * std::clamp(level, 0.0f, 1.0f));
    if (painted())
        filled_track(c, {track.x, cy - 6.0f, width, 12.0f}, level, th().accent);
    else
        c.list.rounded_rect(track, kHeight * 0.5f, th().level_track.with_alpha(0.95f));
    if (level > 0.0f && !painted())
        c.list.hgradient_rect({track.x, track.y, filled, kHeight}, kHeight * 0.5f, th().accent_deep,
                              th().accent);
    if (look_style() != nullptr)
        return; // (its bar shows where it is itself)
    const float knob = 7.0f + 3.0f * focus;
    c.list.shadow({track.x + filled - knob, cy - knob + 2.0f, knob * 2.0f, knob * 2.0f}, knob, 5.0f,
                  kBlack.with_alpha(0.35f));
    c.list.circle(track.x + (level > 0.0f ? filled : 0.0f), cy, knob, th().title);
}

float chooser(Canvas &c, std::string_view value, float right, float baseline, float focus,
              Color color)
{
    const float size = painted() ? 26.0f : th().size_text;
    const float arrow = 30.0f * focus; // room the chevrons take when focused (12 clear of the value)
    const float width = text(c, value, right - arrow, baseline, size, color, Align::right);
    if (focus <= 0.01f)
        return width;
    const float cy = baseline - size * 0.35f;
    const Color ink = th().accent_pale.with_alpha(focus);
    const float rx = right - 4.0f;
    c.list.line(rx - 7.0f, cy - 8.0f, rx, cy, 2.2f, ink);
    c.list.line(rx, cy, rx - 7.0f, cy + 8.0f, 2.2f, ink);
    const float lx = right - arrow - width - 20.0f;
    c.list.line(lx + 7.0f, cy - 8.0f, lx, cy, 2.2f, ink);
    c.list.line(lx, cy, lx + 7.0f, cy + 8.0f, 2.2f, ink);
    return width + arrow + 20.0f;
}

float chooser_left(Canvas &c, std::string_view value, float x, float baseline, float focus, Color color,
                   float max_width)
{
    const float size = th().size_text;
    const float arrow = 30.0f * focus; // the chevron and its 12 to 20 of room, as chooser()'s
    const float width = text_shrink(c, value, x + arrow, baseline, size, color, max_width - 2.0f * arrow);
    if (focus <= 0.01f)
        return width;
    const float cy = baseline - size * 0.35f;
    const Color ink = th().accent_pale.with_alpha(focus);
    const float lx = x + 4.0f;
    c.list.line(lx + 7.0f, cy - 8.0f, lx, cy, 2.2f, ink);
    c.list.line(lx, cy, lx + 7.0f, cy + 8.0f, 2.2f, ink);
    const float rx = x + arrow + width + 20.0f;
    c.list.line(rx - 7.0f, cy - 8.0f, rx, cy, 2.2f, ink);
    c.list.line(rx, cy, rx - 7.0f, cy + 8.0f, 2.2f, ink);
    return width + 2.0f * arrow;
}

int nearest_item(const Rect *items, int count, int from, int dx, int dy)
{
    if (from < 0 || from >= count)
        return -1;
    const Rect &a = items[from];
    const float acx = a.x + a.w * 0.5f;
    const float acy = a.y + a.h * 0.5f;
    int best = -1;
    float best_score = 0.0f;
    for (int i = 0; i < count; ++i)
    {
        const Rect &b = items[i];
        if (i == from || b.w <= 0.0f || b.h <= 0.0f)
            continue;
        const float bcx = b.x + b.w * 0.5f;
        const float bcy = b.y + b.h * 0.5f;
        // How far apart along the way, and how far off it.
        float along = 0.0f;
        float off = 0.0f;
        if (dx != 0)
        {
            if ((bcx - acx) * static_cast<float>(dx) <= 1.0f)
                continue;
            // The same row only: their heights overlap.
            if (b.y >= a.y + a.h || b.y + b.h <= a.y)
                continue;
            along = std::max(0.0f, dx > 0 ? b.x - (a.x + a.w) : a.x - (b.x + b.w));
            off = std::fabs(bcy - acy);
        }
        else
        {
            if ((bcy - acy) * static_cast<float>(dy) <= 1.0f)
                continue;
            along = std::max(0.0f, dy > 0 ? b.y - (a.y + a.h) : a.y - (b.y + b.h));
            // In the same column (the widths overlap) it is not off the way at all; the centres
            // still decide between two that both overlap.
            const float overlap = std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x);
            off = (overlap > 0.0f ? 0.0f : -overlap * 2.0f) + std::fabs(bcx - acx) * 0.25f;
        }
        const float score = along + off;
        if (best < 0 || score < best_score)
        {
            best = i;
            best_score = score;
        }
    }
    return best;
}

// ---------------------------------------------------------------- controller hints

float pad_width(Pad button, float size)
{
    switch (button)
    {
    case Pad::none:
        return 0.0f;
    case Pad::l1:
    case Pad::r1:
    case Pad::l2:
    case Pad::r2:
        return size * 1.45f;
    case Pad::touchpad:
        return size * 1.18f;
    default:
        return size;
    }
}

void draw_pad(Canvas &c, Pad button, float x, float cy, float size, float alpha)
{
    // (A button looks as it does on the controller, whatever a look's corners are.)
    const struct Corners
    {
        gfx::DrawList &list;
        int cut = list.corners_cut();
        float grow = list.corners_grow();
        ~Corners()
        {
            list.corners(cut, grow);
        }
    } corners{c.list};
    c.list.corners(0, 1.0f);
    const float width = pad_width(button, size);
    const float cx = x + width * 0.5f;
    const float half = size * 0.5f;
    const bool bold = look().high_contrast;
    const Color ring = th().text.with_alpha((bold || painted() ? 0.85f : 0.40f) * alpha);
    const Color ink = th().text.with_alpha((bold ? 1.0f : 0.92f) * alpha);
    const Color dim = th().text.with_alpha((bold ? 0.45f : 0.30f) * alpha);
    const float stroke = size * 0.085f;
    switch (button)
    {
    case Pad::none:
        return;
    case Pad::cross:
    {
        const float d = size * 0.17f;
        c.list.ring(cx, cy, half - 0.5f, 1.6f, ring);
        c.list.line(cx - d, cy - d, cx + d, cy + d, stroke, ink);
        c.list.line(cx - d, cy + d, cx + d, cy - d, stroke, ink);
        return;
    }
    case Pad::circle:
        c.list.ring(cx, cy, half - 0.5f, 1.6f, ring);
        c.list.ring(cx, cy, size * 0.21f, stroke, ink);
        return;
    case Pad::square:
    {
        const float side = size * 0.36f;
        c.list.ring(cx, cy, half - 0.5f, 1.6f, ring);
        c.list.bordered_rect({cx - side * 0.5f, cy - side * 0.5f, side, side}, 1.5f,
                             ink.with_alpha(0.0f), stroke, ink);
        return;
    }
    case Pad::triangle:
    {
        const float w = size * 0.46f;
        const float h = size * 0.40f;
        c.list.ring(cx, cy, half - 0.5f, 1.6f, ring);
        c.list.triangle({cx - w * 0.5f, cy - h * 0.60f, w, h}, ink, stroke);
        return;
    }
    case Pad::dpad:
    case Pad::updown:
    case Pad::leftright:
    {
        const float arm = size * 0.36f;
        const float thick = size * 0.26f;
        const Color vertical = button == Pad::leftright ? dim : ink;
        const Color horizontal = button == Pad::updown ? dim : ink;
        c.list.rounded_rect({cx - arm, cy - thick * 0.5f, arm * 2.0f, thick}, thick * 0.28f,
                            horizontal);
        c.list.rounded_rect({cx - thick * 0.5f, cy - arm, thick, arm * 2.0f}, thick * 0.28f,
                            vertical);
        if (button != Pad::dpad)
        {
            // Redraw the bright arm over the crossing so it reads as one piece.
            if (button == Pad::updown)
                c.list.rounded_rect({cx - thick * 0.5f, cy - arm, thick, arm * 2.0f},
                                    thick * 0.28f, ink);
            else
                c.list.rounded_rect({cx - arm, cy - thick * 0.5f, arm * 2.0f, thick},
                                    thick * 0.28f, ink);
        }
        return;
    }
    case Pad::touchpad:
    {
        // The pad as it lies on the controller, a finger on it.
        const float w = size * 1.18f, h = size * 0.72f;
        c.list.bordered_rect({cx - w * 0.5f, cy - h * 0.5f, w, h}, h * 0.26f, ink.with_alpha(0.0f), 1.6f, ring);
        c.list.circle(cx, cy, size * 0.12f, ink);
        return;
    }
    case Pad::options:
    {
        // A small upright pill with three lines, as the button is drawn on the controller.
        const float w = size * 0.56f;
        const float h = size * 0.86f;
        c.list.bordered_rect({cx - w * 0.5f, cy - h * 0.5f, w, h}, w * 0.5f, ink.with_alpha(0.0f), 1.6f, ring);
        const float d = w * 0.24f;
        for (int i = -1; i <= 1; ++i)
            c.list.line(cx - d, cy + static_cast<float>(i) * size * 0.15f, cx + d,
                        cy + static_cast<float>(i) * size * 0.15f, stroke * 0.8f, ink);
        return;
    }
    case Pad::l1:
    case Pad::r1:
    case Pad::l2:
    case Pad::r2:
    {
        const float height = size * 0.80f;
        c.list.bordered_rect({x, cy - height * 0.5f, width, height}, height * 0.30f,
                             ink.with_alpha(0.0f), 1.6f, ring);
        const char *name = button == Pad::l1 ? "L1" : button == Pad::r1 ? "R1" : button == Pad::l2 ? "L2" : "R2";
        draw_text(c, name, cx, cy + size * 0.17f, size * 0.48f, size * 0.48f, ink, Align::center, 0.0f);
        return;
    }
    }
}

float button_hint(Canvas &c, const Hint &hint, float x, float cy, Color color, const ButtonHintStyle &style, bool draw)
{
    const float alpha = style.dim ? 0.45f : 1.0f;
    const float size = style.text > 0.0f ? style.text : th().size_small;
    float cursor = x;
    // A held button's glyph pops about its own centre (the layout does not move).
    const auto glyph = [&](Pad pad) {
        const float w = pad_width(pad, style.glyph);
        if (draw)
        {
            const float pop = 1.0f + 0.06f * tween::clamp01(style.pop) * motion();
            c.list.push_transform(pop, cursor + w * 0.5f, cy, 0.0f, 0.0f);
            draw_pad(c, pad, cursor, cy, style.glyph, alpha);
            c.list.pop_transform();
        }
        cursor += w;
    };
    glyph(hint.button);
    if (hint.second != Pad::none)
    {
        cursor += style.pair_gap;
        glyph(hint.second);
    }
    if (hint.label == nullptr || *hint.label == '\0')
        return cursor - x;
    cursor += style.gap;
    cursor += draw ? text(c, tr(hint.label), cursor, cy + size * 0.35f, size, color.with_alpha(color.a * alpha)) :
                     text_width(c, tr(hint.label), size);
    return cursor - x;
}

float button_glyphs_width(const Hint &hint, const ButtonHintStyle &style)
{
    float width = pad_width(hint.button, style.glyph);
    if (hint.second != Pad::none)
        width += style.pair_gap + pad_width(hint.second, style.glyph);
    return width;
}

float draw_hints(Canvas &c, const Hint *hints, int count, float x, float cy, Color color,
                 float max_width, const ButtonHintStyle &style)
{
    c.list.set_role(gfx::Role::hint);
    constexpr float kItemGap = 40.0f;
    // Laid out once to measure, once to draw.
    const auto run = [&](bool draw)
    {
        float cursor = x;
        for (int i = 0; i < count; ++i)
        {
            cursor += button_hint(c, hints[i], cursor, cy, color, style, draw);
            if (i + 1 < count)
                cursor += kItemGap;
        }
        return cursor - x;
    };
    const float width = run(false);
    if (max_width <= 0.0f || width <= max_width)
    {
        const float drawn = run(true);
        c.list.set_role(gfx::Role::none);
        return drawn;
    }
    const float scale = max_width / width;
    c.list.push_transform(scale, x, cy, 0.0f, 0.0f);
    run(true);
    c.list.pop_transform();
    c.list.set_role(gfx::Role::none);
    return max_width;
}

// ---------------------------------------------------------------- lists

std::string list_position(int selected, int count)
{
    return fill(tr("{0} OF {1}"), {std::to_string(selected), std::to_string(count)});
}

void ListView::follow()
{
    const int max_top = std::max(0, count - visible);
    if (selected < top_)
        top_ = selected;
    if (selected > top_ + visible - 1)
        top_ = selected - (visible - 1);
    top_ = std::clamp(top_, 0, max_top);
    const float scroll = static_cast<float>(top_) * pitch;
    // Where the highlight is in the window, not in the list: when the list scrolls a row the
    // highlight holds still at the edge and the rows slide under it.
    const float cursor = static_cast<float>(selected - top_) * pitch;
    // One duration for both, from the longer of the two moves: they leave and land together
    // (on a spring style both are one spring; on Lift and Pulse the highlight jumps and the rows
    // follow on the scroll's own motion).
    const float distance = std::max(std::fabs(scroll - scroll_.value()), std::fabs(cursor - cursor_.value()));
    scroll_.to_like(scroll, distance);
    cursor_.to_like(cursor, distance);
}

void ListView::reset(int new_count, int new_selected)
{
    count = std::max(0, new_count);
    selected = std::clamp(new_selected, 0, std::max(0, count - 1));
    // Open with the selection a few rows down when the list is long enough.
    top_ = std::max(0, selected - visible / 2);
    follow();
    scroll_.snap(scroll_.target());
    cursor_.snap(cursor_.target());
}

bool ListView::move(int delta)
{
    if (count <= 0)
        return false;
    int next = selected + delta;
    if (wrap)
        next = (next % count + count) % count;
    else
        next = std::clamp(next, 0, count - 1);
    if (next == selected)
        return false;
    motion_spec::focus_moved();
    selected = next;
    follow();
    return true;
}

bool ListView::page(int delta)
{
    if (count <= 0)
        return false;
    const int next = std::clamp(selected + delta * visible, 0, count - 1);
    if (next == selected)
        return false;
    motion_spec::focus_moved();
    selected = next;
    follow();
    return true;
}

void ListView::update(float dt)
{
    // The same clock for both, so the rows and the highlight arrive together.
    scroll_.update(dt);
    cursor_.update(dt);
}

int ListView::first_row() const
{
    return std::max(0, static_cast<int>(std::floor(scroll_.value() / pitch)));
}

int ListView::last_row() const
{
    return std::min(count - 1, static_cast<int>(std::floor(scroll_.value() / pitch)) + visible);
}

float ListView::row_alpha(int row, float row_height) const
{
    const float y = static_cast<float>(row) * pitch - scroll_.value();
    const float window = static_cast<float>(visible - 1) * pitch + row_height;
    const float above = tween::clamp01((y + row_height) / row_height);
    const float below = tween::clamp01((window - y) / row_height);
    return std::min(above, below);
}

float ListView::thumb() const
{
    const float range = static_cast<float>(std::max(1, count - visible)) * pitch;
    return tween::clamp01(scroll_.value() / range);
}

void scroll_stroke(Canvas &c, const Rect &thumb)
{
    const Rect bar{thumb.x + 1.0f, thumb.y, 8.0f, thumb.h};
    if (look().high_contrast || surfaces() == Surfaces::ink || look_style() != nullptr)
        c.list.rounded_rect(bar, surfaces() == Surfaces::ink ? 0.0f : 4.0f, th().text.with_alpha(0.6f));
    else
    {
        gfx::StrokeLook l;
        l.dry = 14.0f;
        l.cap = 6.0f;
        l.ends = brush_for(bar.w, 1.0f).ends;
        l.edge = 0.15f;
        l.ridge = l.rim = l.shadow = 0.0f;
        l.down = true;
        c.list.stroke(bar.x + bar.w * 0.5f, bar.y, bar.h, bar.w, th().text.with_alpha(0.6f), l);
    }
}

void scrollbar(Canvas &c, const ListView &view, float x, float y, float height)
{
    c.list.set_role(gfx::Role::scrollbar);
    if (view.count <= view.visible)
    {
        c.list.set_role(gfx::Role::none);
        return;
    }
    if (!painted())
        c.list.rounded_rect({x, y, 10.0f, height}, 5.0f, th().scroll_track.with_alpha(0.53f));
    const float thumb = std::max(
        64.0f, height * static_cast<float>(view.visible) / static_cast<float>(view.count));
    if (painted())
        scroll_stroke(c, {x, y + (height - thumb) * view.thumb(), 10.0f, thumb});
    else
        c.list.rounded_rect({x, y + (height - thumb) * view.thumb(), 10.0f, thumb}, 5.0f,
                        th().scroll_thumb);
    c.list.set_role(gfx::Role::none);
}

void arc(gfx::DrawList &list, float cx, float cy, float radius, float width, float start, float sweep, Color color)
{
    if (sweep <= 0.001f)
        return;
    const int steps = std::max(2, static_cast<int>(sweep / (3.14159265f / 60.0f)));
    float x = cx + radius * std::cos(start);
    float y = cy + radius * std::sin(start);
    for (int i = 1; i <= steps; ++i)
    {
        const float a = start + sweep * static_cast<float>(i) / static_cast<float>(steps);
        const float nx = cx + radius * std::cos(a);
        const float ny = cy + radius * std::sin(a);
        list.line(x, y, nx, ny, width, color);
        x = nx;
        y = ny;
    }
}

void qr_box(gfx::DrawList &list, const Rect &box, const QrCode &qr)
{
    // A QR code is dark on white in every theme: phones read it so (theme: fixed colour).
    list.rounded_rect(box, 18.0f, Color::rgb(0xffffff)); // theme: fixed
    if (qr.size <= 0)
        return;
    const int quiet = 2; // (and the box's own edge)
    const float module = std::floor((box.w - 8.0f) / static_cast<float>(qr.size + 2 * quiet));
    const float side = module * static_cast<float>(qr.size);
    // On whole pixels: no seams between the modules.
    const float x0 = std::floor(box.x + (box.w - side) * 0.5f);
    const float y0 = std::floor(box.y + (box.h - side) * 0.5f);
    const Color ink = Color::rgb(0x111111); // theme: fixed
    for (int y = 0; y < qr.size; ++y)
        for (int x = 0; x < qr.size;)
        {
            if (!qr.at(x, y))
            {
                ++x;
                continue;
            }
            // A run of dark modules as one rectangle.
            int end = x;
            while (end < qr.size && qr.at(end, y))
                ++end;
            list.rounded_rect({x0 + module * static_cast<float>(x), y0 + module * static_cast<float>(y),
                               module * static_cast<float>(end - x), module + 0.5f},
                              0.0f, ink);
            x = end;
        }
}

} // namespace pe::ui
