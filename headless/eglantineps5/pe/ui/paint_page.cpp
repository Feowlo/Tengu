// EglantinePS5 - A page of the painted looks: the Library's composition, for every page.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/paint_page.hpp"

#include "pe/ui/layout.hpp"
#include "pe/ui/shaped.hpp"

#include <algorithm>
#include <cmath>

namespace pe::ui::page
{

namespace
{

constexpr float kFlowSeconds = motion_spec::kMoveSeconds; // One stroke: a game's colour running along it
constexpr float kDegree = 3.14159265f / 180.0f;
constexpr Color kSnow{1.0f, 1.0f, 1.0f, 1.0f};

bool ink()
{
    return surfaces() == Surfaces::ink;
}
bool ribbon()
{
    return surfaces() == Surfaces::ribbon;
}
Color dark()
{
    return {th().panel.r, th().panel.g, th().panel.b, 1.0f};
}

// Ink's shapes as they come and go: they snap in from the left, a little too steep at first.
struct InkPage
{
    Canvas &c;
    float from, over;
    explicit InkPage(Canvas &canvas) : c(canvas)
    {
        const float in = c.sweep < 1.0f ? tween::cubic_out(c.sweep) : 1.0f, away = c.drying;
        from = -(1.0f - in) * 80.0f;
        over = std::sin(in * 3.14159265f) * 14.0f * (c.sweep < 1.0f ? 1.0f : 0.0f);
        c.list.push_opacity((1.0f - away * away) * tween::clamp01(c.sweep * 4.0f));
    }
    ~InkPage()
    {
        c.list.pop_opacity();
    }
    void shape(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3, Color fill, float seed)
    {
        const gfx::Point corners[4] = {{x0 + from, y0 + over}, {x1 + from, y1 - over}, {x2 + from, y2 - over}, {x3 + from, y3 + over}};
        c.list.cut(corners, fill, {.amp = 6.5f, .seed = seed, .shadow = 0.45f}, c.still);
    }
};

bool beside = false; // Beside

} // namespace

Beside::Beside(bool on)
{
    beside = on;
}
Beside::~Beside()
{
    beside = false;
}

float detail_right()
{
    if (look_style() != nullptr)
        return beside ? 1390.0f : 1800.0f;
    return ink() ? 1770.0f : 1730.0f;
}

Rect list_box()
{
    return look_style() != nullptr ? Rect{64.0f, 168.0f, 792.0f, 752.0f} : kList;
}
Rect details_box()
{
    return look_style() != nullptr ? Rect{932.0f, 170.0f, beside ? 484.0f : 904.0f, 776.0f} : kDetails;
}
float cover_x()
{
    return look_style() != nullptr ? 146.0f : kCoverX;
}
float name_x()
{
    return look_style() != nullptr ? 206.0f : kNameX;
}
float words_x()
{
    return look_style() != nullptr ? 114.0f : kWordsX;
}
float row_right()
{
    return look_style() != nullptr ? 784.0f : kRowRight;
}
float detail_x()
{
    return look_style() != nullptr ? 968.0f : kDetailX;
}
float bar_end()
{
    return look_style() != nullptr ? 1580.0f : 1800.0f;
}
bool row_bars()
{
    return ribbon();
}

Places places()
{
    if (look_style() != nullptr)
        return {238.0f, 108.0f, 884.0f};
    return ribbon() ? Places{236.0f, 112.0f, 904.0f} : Places{290.0f, 104.0f, 892.0f};
}

Rect under(const Opening &opening)
{
    const float top = opening.y + opening.width * 0.5f + 61.0f;
    return {900.0f, top, 1004.0f, 942.0f - top};
}

// ---------------------------------------------------------------- a list's choice

bool Choice::update(float dt, int selected, int count, bool shown)
{
    age += dt;
    bool moved = false;
    const float wanted = static_cast<float>(selected);
    if (!shown || row < 0 || row >= count)
    {
        row = selected;
        age = 10.0f;
        place.snap(wanted);
        flows_from = flows_to = marks().wanted;
        flow = 1.0f;
        waiting = waits ? 1.0f : 0.0f;
        picture.clear();
        before.clear();
    }
    else if (row != selected)
    {
        moved = true;
        row = selected;
        age = dt;
        place.to_like(wanted, (wanted - place.value()) * places().pitch); // (as the list's scroll is timed)
    }
    detail.snap(motion_spec::swap_in(age));
    place.update(dt);
    waiting = std::clamp(waiting + (waits ? dt : -dt) / (motion() > 0.0f ? 0.10f : 0.001f), 0.0f, 1.0f);
    // One stroke: a new colour runs along it from the row to the title.
    const Color now = marks().wanted;
    if (now.r != flows_to.r || now.g != flows_to.g || now.b != flows_to.b)
    {
        flows_from = flow < 0.5f ? flows_from : flows_to;
        flows_to = now;
        flow = motion() <= 0.0f ? 1.0f : 0.0f;
    }
    flow = std::min(1.0f, flow + dt / kFlowSeconds);
    return moved;
}

float Choice::on(int each) const
{
    return tween::clamp01(1.0f - std::fabs(static_cast<float>(each) - place.value()));
}
float Choice::ink(int each) const
{
    // (The stroke is taller than a row: halfway both names lie on it, so both have its ink then, and the turn is quick.)
    const float t = tween::clamp01((on(each) - 0.36f) / 0.10f) * tween::clamp01(motion_spec::paint_laid() * 3.0f - 0.6f);
    return t * t * (3.0f - 2.0f * t) * (ribbon() ? 1.0f : 1.0f - waiting);
}

// ---------------------------------------------------------------- the coats

void list_coat(Canvas &c, const Rect &box)
{
    if (look_style() != nullptr)
    {
        shaped::panel(c, box);
        return;
    }
    if (ink())
    {
        // How far its sides are from where the Library's are.
        const float l = box.x - kList.x, r = box.x + box.w - kList.x - kList.w, t = box.y - kList.y, f = box.y + box.h - kList.y - kList.h;
        const float lean = std::min(1.0f, box.w / kList.w);
        InkPage{c}.shape(56.0f + l, 204.0f + t, 850.0f + r, 204.0f - 38.0f * lean + t, 886.0f + r - 36.0f * (1.0f - lean), 952.0f - 22.0f * lean + f,
                         40.0f + l, 952.0f + f, dark(), 8.0f);
        return;
    }
    // (A strip of it is only as long as it is: its bristles end sooner.)
    lay(c, {box.x, box.y + box.h * 0.5f, box.w, box.h, -0.030f * std::min(1.0f, kList.w / box.w), std::min(150.0f, box.w * 0.45f)}, 0, 12.0f);
}

void details_coat(Canvas &c, const Rect &box, bool rows)
{
    if (look_style() != nullptr)
    {
        if (rows)
            shaped::panel(c, box);
        return;
    }
    if (ink())
    {
        const float l = box.x - kDetails.x, r = box.x + box.w - kDetails.x - kDetails.w, t = box.y - kDetails.y,
                    f = box.y + box.h - kDetails.y - kDetails.h;
        InkPage page{c};
        page.shape(934.0f + l, 214.0f + t, 1874.0f + r, 154.0f + t, 1866.0f + r, 940.0f + f, 908.0f + l, 958.0f + f, marks().mark, 19.0f);
        page.shape(922.0f + l, 200.0f + t, 1846.0f + r, 168.0f + t, 1858.0f + r, 924.0f + f, 894.0f + l, 942.0f + f, dark(), 10.0f);
        return;
    }
    const bool low = box.h < 600.0f;
    const float even = std::min(1.0f, kDetails.w / box.w);
    lay(c, {box.x, box.y + box.h * 0.5f, box.w, box.h, (low ? -0.028f : -0.034f) * even, low ? 150.0f : 148.0f}, 1, low ? 24.0f : 5.0f);
}

void panel_coat(Canvas &c, const Rect &r)
{
    if (look_style() != nullptr)
        return shaped::panel(c, r);
    if (!ink() || r.h < 200.0f)
    {
        coat(c, r, 1);
        return;
    }
    InkPage page{c};
    const float up = std::min(18.0f, r.w * 0.016f), right = std::min(r.x + r.w + 34.0f, 1900.0f), x1 = r.x + r.w;
    page.shape(r.x + 4.0f, r.y - 8.0f, right, r.y - 24.0f - up, right - 8.0f, r.y + r.h + 18.0f, r.x - 10.0f, r.y + r.h + 32.0f, marks().mark, 19.0f);
    page.shape(r.x - 12.0f, r.y - 6.0f + up * 0.3f, x1 + 6.0f, r.y - 8.0f - up, x1 + 16.0f, r.y + r.h + 4.0f, r.x - 26.0f, r.y + r.h + 18.0f, dark(), 10.0f);
}

void strip_coat(Canvas &c)
{
    if (look_style() != nullptr)
        return shaped::plate(c, {kStripX - 34.0f, list_box().y, 68.0f, list_box().h}, shaped::Size::button, look_style()->panel_fill);
    const int laid = c.laid;
    if (ink())
        InkPage{c}.shape(54.0f, 200.0f, 134.0f, 190.0f, 140.0f, 930.0f, 46.0f, 944.0f, dark(), 8.0f);
    else
        lay(c, {kStripX, 190.0f, 742.0f, 92.0f, 0.0f, 70.0f, true}, 0, 12.0f);
    c.laid = laid;
}

void row_dab(Canvas &c, int row, float y, float on, float tall)
{
    if (look_style() != nullptr)
        return;
    static constexpr float kStart[6] = {44.0f, 58.0f, 48.0f, 54.0f, 38.0f, 52.0f};
    static constexpr float kEnd[6] = {846.0f, 800.0f, 850.0f, 820.0f, 868.0f, 796.0f};
    if (!ribbon())
        return;
    const float bare = 1.0f - on;
    if (bare <= 0.02f)
        return;
    const std::size_t k = static_cast<std::size_t>(row % 6);
    const float length = kEnd[k] - kStart[k];
    const int laid = c.laid;
    // (It stays as it is and only gives way: a dab that shrank and grew again was a second thing moving.)
    c.list.push_opacity(tween::clamp01(bare * 1.6f));
    lay(c, {kStart[k], y + 7.0f, length, tall, -14.0f / length, 120.0f}, 0, static_cast<float>(row % 6) + 1.0f);
    c.list.pop_opacity();
    c.laid = laid; // (one after another would keep the last one waiting)
}

void caption_dab(Canvas &c, float y)
{
    if (!ribbon())
        return;
    const int laid = c.laid;
    lay(c, {62.0f, y + 3.0f, 330.0f, 48.0f, -0.018f, 60.0f}, 0, 3.0f);
    c.laid = laid;
}

void note_dab(Canvas &c, float right, float baseline)
{
    if (ribbon())
        lay(c, {right - 134.0f, baseline - 6.0f, 234.0f, 54.0f, -0.025f, 76.0f}, 0, 9.0f);
}

void top_bar(Canvas &c)
{
    if (look_style() != nullptr)
        return; // (it is part of the ground: Backdrop)
    if (!ink())
    {
        lay(c, {38.0f, 85.0f, 1852.0f, 112.0f, -0.0162f, 158.0f}, 0, 4.0f);
        return;
    }
    const gfx::Point corners[4] = {{44.0f, 32.0f}, {1836.0f, 6.0f}, {1872.0f, 116.0f}, {58.0f, 140.0f}};
    c.list.cut(corners, dark(), {.amp = 5.0f, .seed = 3.0f, .shadow = 0.45f});
}

void corner_splash(Canvas &c, float on)
{
    if (ink() && on > 0.01f)
        c.list.splat(1, 868.0f, 196.0f, 400.0f * (0.8f + 0.2f * on), 0.0f, marks().mark.with_alpha(tween::clamp01(on * 2.0f)));
}

void list_page(Canvas &c, const ListView &view, const Choice &choice, int count, const Opening &opening)
{
    // (The splash behind the list is drawn with the page bar, under it: launcher.cpp.)
    if (!ribbon())
    {
        if (!row_bars())
            list_coat(c, list_box());
        details_coat(c);
        return;
    }
    // Each row is a dab of its own; it gives way where the one stroke lies, and is painted
    // again as that leaves it.
    if (count > 0)
        rows(c, view, [&](int row, float y) { row_dab(c, row, y, choice.on(row)); });
    ++c.laid;
    details_coat(c, under(opening));
    note_dab(c, row_right(), places().count);
}

void no_rows(Canvas &c, std::string_view why)
{
    const float y = places().first;
    if (ribbon())
        lay(c, {44.0f, y + 7.0f, 802.0f, 100.0f, -0.017f, 120.0f}, 0, 1.0f);
    else if (look_style() != nullptr)
        row_dab(c, 0, y, 0.0f, 84.0f);
    words(c, why, words_x(), y + 10.0f, 30.0f, th().title, 0.3f, 580.0f);
}

// ---------------------------------------------------------------- the bright paint

namespace
{
// The Library's row: from x = 4, 876 long, 127 wide.
constexpr float kRowStroke = 876.0f;

// A slab of the accent: `t` 0..1 of the way in, or drying.
void slab(Canvas &c, float x, float cy, float length, float k, float t, bool leaving)
{
    const float e = tween::cubic_out(t), m = motion();
    // It comes in from the left a little too steep, and settles.
    const float over = leaving ? 0.0f : std::sin(t * 3.14159265f) * (1.0f - t) * 26.0f * m * k;
    const float dx = leaving ? 0.0f : -(1.0f - e) * 90.0f * m;
    const float thin = leaving ? (1.0f - t) * 26.0f * k : 0.0f;
    const gfx::Point corners[4] = {{x + 16.0f * k + dx, cy - 46.0f * k + over + thin},
                                   {x + length + 26.0f * k + dx, cy - 74.0f * k - over + thin},
                                   {x + length + 2.0f * k + dx, cy + 58.0f * k - over - thin},
                                   {x + 36.0f * k + dx, cy + 66.0f * k + over - thin}};
    c.list.cut(corners, marks().mark.with_alpha(leaving ? t : tween::clamp01(t * 6.0f)), {.amp = 4.0f, .seed = 1.0f, .shadow = 0.55f});
}
} // namespace

void bright_stroke(Canvas &c, float x, float y, float length, float tall, float t, bool leaving, bool drops)
{
    if (t <= 0.004f)
        return;
    gfx::DrawList &list = c.list;
    const bool page = c.sweep < 1.0f || c.drying > 0.0f;
    const Color paint = marks().mark;
    const float k = tall / kRowTall;
    if (ink())
    {
        list.push_opacity(page ? tween::clamp01(c.sweep * 3.0f - 0.8f) * (1.0f - c.drying) : 1.0f);
        if (!leaving)
            list.splat(0, x + 62.0f * k, y + 2.0f, 367.0f * k * (0.7f + 0.3f * tween::cubic_out(t)), 0.0f, paint.with_alpha(tween::clamp01(t * 4.0f)));
        slab(c, x, y, length, k, t, leaving);
        list.pop_opacity();
        return;
    }
    Stroke s{x, y + 14.0f * k, length, tall, -0.031f * k * (kRowStroke / length), std::min(142.0f, 142.0f * k + 6.0f)};
    const float e = tween::cubic_out(t);
    Color colour = paint;
    if (leaving)
    {
        s.dry += s.length * 0.55f * (1.0f - t);
        s.length *= 0.7f + 0.3f * t;
        colour.a = t;
    }
    else if (t < 1.0f)
    {
        // The dry bristles run ahead; the paint fills in behind them.
        s.length *= 0.10f + 0.90f * e;
        s.dry = std::min(s.length * 0.75f, s.dry * (1.0f + 1.5f * (1.0f - e)));
        colour.a = tween::clamp01(t * 6.0f);
    }
    if (ribbon())
    {
        // Its colour is a game's, and may be as dark as the coat under it: a light edge, as round Home's picture.
        Stroke edge = s;
        edge.x -= 5.0f * k;
        edge.width += 9.0f * k;
        edge.length = std::max(edge.length * 0.5f, edge.length - 0.8f * edge.dry); // (not behind the bristles: words may lie there)
        edge.dry *= 0.5f;
        lay(c, edge, edge_paint().with_alpha(colour.a), 63.0f, 0.0f);
    }
    lay(c, s, colour, 63.0f, ribbon() ? 0.13f : 0.26f); // (white words: less light between the bristles)
    if (drops && !leaving && t >= 1.0f && !page)
    {
        // What the brush threw at the end of it.
        static constexpr float kDrops[5][3] = {{0.0f, -34.0f, 5.5f}, {13.0f, -30.0f, 3.0f}, {5.0f, -23.0f, 2.6f}, {17.0f, -39.0f, 1.8f}, {-1.0f, -15.0f, 3.4f}};
        for (const auto &d : kDrops)
            list.circle(x + length + d[0], y + d[1], d[2], paint);
    }
}

void bright_row(Canvas &c, const Rect &r, float lead)
{
    if (look_style() != nullptr)
    {
        // (A dialog's reaches a little out of its panel, as a list's.)
        const float out = lead > 100.0f ? layout::kDialogPad + 20.0f : 20.0f, right = std::min(r.x + r.w + out, 1872.0f);
        const float more = r.h < 80.0f ? 3.0f : 0.0f; // (a low row's words need air; with its edge and side it stays clear of the next row, 14 px on)
        shaped::mark(c, {r.x - out, r.y - more, right - r.x + out, r.h + 2.0f * more});
        return;
    }
    // It starts before the words and ends beyond them, its dry end clear of what stands at the right. (r is where the
    // highlight is now: the mark goes along with it.)
    const float tall = r.h * 1.20f, k = tall / kRowTall, beyond = ink() ? 6.0f : 120.0f * k;
    bright_stroke(c, r.x - lead, r.y + r.h * 0.5f, std::min(r.w + lead + beyond, 1912.0f - r.x + lead), tall, motion_spec::paint_laid(), false);
}

void lay_choice(Canvas &c, const Choice &choice, float cursor, float tall, float right)
{
    if (look_style() != nullptr)
    {
        // (The mark is a little higher than its row and reaches out of the panel at both sides.)
        const float high = tall == kRowTall ? 94.0f : tall * 0.80f;
        const Rect r{44.0f, cursor - high * 0.5f, (right > 0.0f ? right : row_right() + 56.0f) + 24.0f - 44.0f, high};
        if (choice.waiting < 1.0f)
        {
            c.list.push_opacity(1.0f - choice.waiting);
            shaped::mark(c, r);
            c.list.pop_opacity();
        }
        return;
    }
    if (choice.waiting < 1.0f)
    {
        c.list.push_opacity(1.0f - choice.waiting);
        bright_stroke(c, 4.0f, cursor, kRowStroke, tall, motion_spec::paint_laid(), false, true);
        c.list.pop_opacity();
    }
    // (With the focus up on the page bar the row it comes back to is only larger than the others.)
}

void one_stroke(Canvas &c, const Choice &choice, float cursor, const Opening &opening)
{
    // The one stroke: from the row, over the gap, and it opens up behind the title.
    gfx::StrokeLook s;
    s.ribbon = true;
    s.rise = opening.y - cursor;
    if (opening.width != gfx::kRibbonWidth)
        s.neck = gfx::kRibbonNeck * gfx::kRibbonWidth / opening.width; // as wide as a row
    s.dry = 1.0f;
    s.cap = 60.0f;
    s.ends = 2;
    s.seed = 66.0f;
    s.edge = 0.035f;
    s.ridge = 0.06f;
    s.rim = 0.28f;
    s.shadow = 0.70f;
    Color colour = gfx::mix(choice.flows_to, dark(), 0.45f * choice.waiting);
    if (choice.flow < 1.0f)
    {
        s.before = choice.flows_from;
        s.flow = -80.0f + 2100.0f * tween::cubic_out(choice.flow);
    }
    float length = 1994.0f;
    if (c.sweep < 1.0f)
    {
        const float e = tween::cubic_out(tween::clamp01(c.sweep * 1.15f - 0.15f));
        length *= 0.06f + 0.94f * e;
        s.dry = 60.0f + 240.0f * (1.0f - e);
        colour.a = tween::clamp01(c.sweep * 5.0f);
    }
    colour.a *= 1.0f - c.drying;
    c.list.stroke(16.0f, cursor, length, opening.width, colour, s, c.still);
}

// ---------------------------------------------------------------- what stands on it

float words(Canvas &c, std::string_view value, float x, float baseline, float size, Color color, float weight, float room, Align align)
{
    const gfx::Font &font = *c.fonts.font;
    float drawn = text_size(size);
    std::string cut;
    if (room > 0.0f)
        if (const float wide = font.measure(value, drawn) + 2.0f * weight; wide > room)
        {
            drawn = std::max(drawn * kShrink, drawn * room / wide);
            cut = font.fit(value, drawn, room);
            value = cut;
        }
    gfx::TextStyle style;
    style.size = drawn;
    style.color = color;
    style.align = align;
    style.weight = weight;
    return c.list.text(font, c.fonts.texture, value, x, baseline + (drawn - size) * 0.35f, style);
}

float paragraph(Canvas &c, std::string_view value, float x, float baseline, float size, float leading, Color color, float room, int lines)
{
    if (value.empty())
        return baseline;
    leading = std::max(leading, text_size(size) * 1.32f);
    const int wrapped = static_cast<int>(c.fonts.font->wrap(std::string{value}, text_size(size), room).size());
    text_block(c, value, x, baseline, size, leading, color, room, lines, kShrink);
    return baseline + leading * static_cast<float>(std::clamp(wrapped, 1, lines));
}

void picture(Canvas &c, const std::string &path, float cx, float cy, float size, float corner, float turn, float border, float shadow)
{
    const Rect r{cx - size * 0.5f, cy - size * 0.5f, size, size};
    const Rect whole{0.0f, 0.0f, 1.0f, 1.0f};
    if (look_style() != nullptr)
    {
        // (Straight, with the look's corners; a large one in a dark rim.)
        const bool large = size > 150.0f;
        const shaped::Size which = large ? shaped::Size::picture : shaped::Size::thumb;
        const Cover image = c.textures.cover(path, size);
        const std::uint32_t texture = image.texture != 0 ? image.texture : image.missing ? c.textures.brand() : 0;
        const float in = image.texture != 0 ? tween::cubic_out(image.age / 0.2f) : 1.0f;
        if (large || image.texture == 0 || in < 1.0f)
            shaped::plate(c, large ? Rect{r.x - 4.0f, r.y - 4.0f, size + 8.0f, size + 8.0f} : r, which, large ? look_style()->panel_fill : look_style()->raised);
        if (texture != 0)
            shaped::picture(c, texture, r, whole, which, 0.0f, {}, kSnow.with_alpha(in));
        return;
    }
    const float radius = size * corner;
    c.list.shadow({r.x - border, r.y - border + size * 0.03f + 2.0f, size + 2.0f * border, size + 2.0f * border}, radius + border,
                  std::clamp(size * 0.05f, 5.0f, 16.0f), Color{0.0f, 0.0f, 0.0f, shadow}, turn);
    const Cover image = c.textures.cover(path, size);
    const std::uint32_t texture = image.texture != 0 ? image.texture : image.missing ? c.textures.brand() : 0;
    const float in = image.texture != 0 ? tween::cubic_out(image.age / 0.2f) : 1.0f;
    // (Under the app's mark too, which is see-through: the game before must not show in it.)
    if (image.texture == 0 || in < 1.0f)
        c.list.gradient_rect(r, radius, th().cover_top, th().cover_bottom);
    if (texture != 0)
        c.list.framed_image(texture, r, whole, radius, turn, border, marks().frame, kSnow.with_alpha(in));
}

void row_picture(Canvas &c, const std::string &path, float y, float on)
{
    if (look_style() != nullptr)
        return picture(c, path, cover_x(), y, 64.0f + 8.0f * on, 0.14f, 0.0f, 0.0f, 0.0f);
    picture(c, path, cover_x(), y, 64.0f + 22.0f * on, 0.14f, -(ink() ? 5.0f : 3.0f) * kDegree * on, 4.0f * on, 0.35f + 0.15f * on);
}

Large large_picture(const Choice &choice)
{
    (void)choice; // (it stands still: what changes is the picture)
    if (look_style() != nullptr)
        return beside ? Large{detail_x() + 92.0f, 290.0f, 184.0f, 0.0f} : Large{detail_x() + 146.0f, 352.0f, 292.0f, 0.0f};
    return {ribbon() ? 1158.0f : 1112.0f, ribbon() ? 344.0f : ink() ? 384.0f : 396.0f, ribbon() ? 296.0f : 292.0f, -(ribbon() || ink() ? 4.0f : 3.0f) * kDegree};
}

void draw_wide(Canvas &c, const std::string &wide, const std::string &cover, const Rect &r)
{
    if (look_style() == nullptr)
        return;
    shaped::plate(c, {r.x - 4.0f, r.y - 4.0f, r.w + 8.0f, r.h + 8.0f}, shaped::Size::picture, look_style()->panel_fill);
    Cover art = c.textures.background(wide);
    const bool square = art.missing; // no wide picture, or none that can be read
    if (square)
        art = c.textures.spread(cover);
    const auto cover_on_it = [&] { picture(c, cover, r.x + r.w * 0.5f, r.y + r.h * 0.5f, r.h * 0.74f, 0.07f, 0.0f, 0.0f, 0.0f); };
    if (art.texture == 0)
    {
        shaped::plate(c, r, shaped::Size::picture, look_style()->raised);
        if (art.missing)
            cover_on_it(); // (the app's mark)
        return;
    }
    const Rect whole = gfx::cover_place(r, square || art.aspect <= 0.0f ? 16.0f / 9.0f : art.aspect, {0.0f, 0.5f});
    shaped::picture(c, art.texture, r, {(r.x - whole.x) / whole.w, (r.y - whole.y) / whole.h, r.w / whole.w, r.h / whole.h}, shaped::Size::picture, 0.0f, {},
                    kSnow.with_alpha(std::clamp(art.age / 0.2f, 0.0f, 1.0f)));
    if (square)
        cover_on_it();
}

void draw_large(Canvas &c, const std::string &path, const Choice &choice, float shown)
{
    if (ink())
        c.list.splat(2, 1238.0f, 524.0f, 292.0f, 0.0f, marks().mark);
    const Large at = large_picture(choice);
    if (path != choice.picture)
    {
        choice.before = choice.picture;
        choice.picture = path;
    }
    // The new one comes in over the one before, which stays until it is read: the place is never empty.
    const auto lay_one = [&](const std::string &which) {
        picture(c, which, at.x, at.y, at.size, 0.07f, at.turn, (ribbon() ? 296.0f : 292.0f) * 0.028f, 0.5f);
    };
    const bool before = !choice.before.empty();
    const Cover image = c.textures.cover(path, at.size);
    const bool here = image.texture != 0 || image.missing;
    const float in = !here ? 0.0f : tween::cubic_out(std::min(choice.age, image.texture != 0 ? image.age : 1.0f) / motion_spec::kMoveSeconds);
    c.list.push_opacity(detail_words(c) < 1.0f ? shown : 1.0f);
    if (before && in < 1.0f)
        lay_one(choice.before);
    if (!before || in > 0.0f)
    {
        c.list.push_opacity(before ? in : 1.0f);
        lay_one(path);
        c.list.pop_opacity();
    }
    c.list.pop_opacity();
}

void row_words(Canvas &c, std::string_view name, std::string_view meta, float y, float on, float inked, Color tone, float x, float right)
{
    const Color ink_now = marks().ink;
    const float taken = meta.empty() ? 0.0f : words(c, meta, right, y + 9.0f, 24.0f, gfx::mix(tone, ink_now, inked), 0.3f, 280.0f, Align::right);
    words(c, name, x, y + 10.0f + 2.0f * on, 30.0f + (look_style() != nullptr ? 4.0f : 7.0f) * on, gfx::mix(th().title, ink_now, inked), 0.3f + 0.7f * on, right - x - taken - 28.0f);
}

float Title::x(bool alone) const
{
    if (alone)
        return ribbon() ? 1064.0f : detail_x();
    if (look_style() != nullptr)
        return beside ? detail_x() : detail_x() + 292.0f + 40.0f;
    return ribbon() ? 1364.0f : 1310.0f;
}

float Title::room(bool alone) const
{
    if (alone)
        return ribbon() ? 780.0f : detail_right() - detail_x();
    if (look_style() != nullptr)
        return detail_right() - x();
    return ribbon() ? 490.0f : 440.0f;
}

float Title::draw(Canvas &c, const std::string &name, bool alone)
{
    const float title_x = x(alone), title_room = room(alone), most = ribbon() ? 66.0f : 64.0f;
    if (of_ != name || room_ != title_room)
    {
        of_ = name;
        room_ = title_room;
        size_ = most;
        lines_ = c.fonts.font->wrap(name, size_, title_room);
        const auto fits = [&] {
            for (const std::string &line : lines_)
                if (c.fonts.font->measure(line, size_) > title_room)
                    return false;
            return lines_.size() <= (alone ? 1u : 2u) && !c.fonts.font->cuts_word(name, size_, title_room);
        };
        while (!fits() && size_ > 40.0f)
        {
            size_ -= 4.0f;
            lines_ = c.fonts.font->wrap(name, size_, title_room);
        }
    }
    const float leading = size_ * 1.16f;
    const Color bright = ribbon() ? marks().ink : th().title;
    const bool two = lines_.size() > 1;
    float line = alone ? (ribbon() ? 284.0f : 288.0f) - (two ? 34.0f : 0.0f) :
                         (ribbon() ? 300.0f : ink() ? 314.0f : look_style() != nullptr ? (beside ? 436.0f : 292.0f) : 326.0f) + (two ? 0.0f : 38.0f);
    for (std::size_t i = 0; i < std::min<std::size_t>(2, lines_.size()); ++i, line += leading)
    {
        const std::string &whole = lines_[i];
        words(c, i == 1 && lines_.size() > 2 ? whole + " " + lines_[2] : whole, title_x, line, size_, bright, 1.8f, title_room + 6.0f);
    }
    return line + (alone ? 48.0f : 60.0f) - leading;
}

void bar(Canvas &c, float x, float right, float y, float part)
{
    if (look_style() != nullptr)
        return shaped::bar(c, {x, y + 22.0f, right - x, 30.0f}, part);
    if (ink())
    {
        const auto shape = [&](float x0, float x1, float slant, Color fill, float tall) {
            const gfx::Point corners[4] = {{x - x0, y + 22.0f - tall}, {x1, y + 14.0f - tall}, {x1 - slant, y + 41.0f + tall}, {x - x0 + 4.0f, y + 48.0f + tall}};
            c.list.cut(corners, fill, {.amp = 1.5f, .seed = x0, .shadow = 0.0f});
        };
        shape(6.0f, right + 4.0f, 4.0f, th().level_track, 0.0f);
        if (part > 0.0f)
            shape(10.0f, x + 14.0f + (right - x - 10.0f) * part, 12.0f, marks().mark, 2.0f);
        return;
    }
    const int laid = c.laid;
    lay(c, {x - 6.0f, y + 32.0f, right - x + 10.0f, 22.0f, -0.002f, 40.0f}, th().inset, 1.0f, 0.04f, 0.0f);
    if (part > 0.0f)
        lay(c, {x - 6.0f, y + 32.0f, 26.0f + (right - x - 20.0f) * part, 28.0f, -0.001f, std::min(36.0f, 10.0f + 60.0f * part)}, marks().mark, 2.0f,
            0.30f, 0.0f);
    c.laid = laid;
}

void small_bar(Canvas &c, float x, float right, float y, float part)
{
    if (look_style() != nullptr)
        return shaped::bar(c, {x, y - 11.0f, right - x, 22.0f}, part);
    dab(c, {x, y - 6.0f, right - x, 12.0f}, th().level_track);
    if (part > 0.0f)
        dab(c, {x, y - 7.0f, std::max(20.0f, (right - x) * part), 14.0f}, marks().mark);
}

void progress(Canvas &c, std::string_view label, std::string_view value, float y, float part)
{
    const float right = detail_right();
    const float taken = words(c, value, right, y, 28.0f, th().accent_pale, 0.6f, 240.0f, Align::right);
    words(c, label, detail_x(), y, 28.0f, th().title, 0.4f, right - detail_x() - taken - 32.0f);
    bar(c, detail_x(), right, y, part);
}

float fact_pitch()
{
    return look_style() != nullptr ? 42.0f : ribbon() ? 48.0f : 46.0f;
}

void fact(Canvas &c, std::string_view label, std::string_view value, float y, Color tone)
{
    const float right = detail_right();
    const float size = look_style() != nullptr ? 28.0f : 26.0f;
    const float taken = words(c, label, detail_x(), y, size, th().copy, 0.0f, 300.0f);
    words(c, value, right, y, size, tone, 0.3f, right - detail_x() - taken - 32.0f, Align::right);
}

float inside_share(const Rect &r, const Rect &window)
{
    const float seen = std::min(r.y + r.h, window.y + window.h) - std::max(r.y, window.y);
    // (Half of a row at the edge shows, faint: the list goes on there.)
    return tween::clamp01((seen / std::max(1.0f, r.h) - 0.10f) / 0.85f);
}

float list_words(const Canvas &c)
{
    return c.sweep < 1.0f ? tween::clamp01(c.sweep * 3.0f - 0.9f) : 1.0f;
}
float detail_words(const Canvas &c)
{
    return c.sweep < 1.0f ? tween::clamp01(c.sweep * 3.0f - 1.6f) : 1.0f;
}

void side_note(Canvas &c, std::string_view value)
{
    if (look_style() != nullptr) // (on the bar, before what the frame has at its right)
    {
        words(c, value, bar_end(), 82.0f, 26.0f, th().title, 0.2f, 700.0f, Align::right);
        return;
    }
    const float wide = std::min(760.0f, c.fonts.font->measure(value, text_size(25.0f))), right = 1800.0f;
    strip(c, {right - wide - 24.0f, 82.0f, wide + 48.0f, 56.0f});
    words(c, value, right, 119.0f, 25.0f, th().title, 0.2f, 760.0f, Align::right);
}

void header(Canvas &c, std::string_view over, std::string_view name, const std::string *cover)
{
    const gfx::Font &font = *c.fonts.font;
    if (look_style() != nullptr)
    {
        // On the bar, where the page bar's words would be.
        const float from = cover != nullptr ? 212.0f : 120.0f, room = 1560.0f - from;
        if (cover != nullptr)
            picture(c, *cover, 156.0f, 72.0f, 72.0f, 0.12f, 0.0f, 0.0f, 0.0f);
        words(c, over, from, 57.0f, 24.0f, th().copy, 0.2f, 700.0f);
        words(c, name, from, 100.0f, 40.0f, th().title, 0.9f, room - 560.0f);
        return;
    }
    const float x = cover != nullptr ? 214.0f : words_x();
    const float wide = std::min(1500.0f, std::max(font.measure(over, text_size(24.0f)), font.measure(name, 44.0f)));
    strip(c, {76.0f, 44.0f, x - 76.0f + wide + 24.0f, 100.0f});
    if (cover != nullptr)
        picture(c, *cover, 146.0f, 94.0f, 82.0f, 0.12f, -3.0f * kDegree, 4.0f, 0.45f);
    words(c, over, x, 78.0f, 24.0f, th().copy, 0.2f, 1500.0f);
    words(c, name, x, 126.0f, 44.0f, th().title, 1.0f, 1500.0f);
}

} // namespace pe::ui::page
