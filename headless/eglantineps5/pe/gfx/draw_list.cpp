// EglantinePS5 - 2D draw list: instanced shapes, glyphs and images.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/draw_list.hpp"

#include <algorithm>
#include <cmath>

namespace pe::gfx
{

namespace
{

bool same_clip(const Run &run, bool clipped, const Rect &clip)
{
    if (run.clipped != clipped)
        return false;
    return !clipped || (run.clip.x == clip.x && run.clip.y == clip.y && run.clip.w == clip.w &&
                        run.clip.h == clip.h);
}

void set4(float *out, float a, float b, float c, float d)
{
    out[0] = a;
    out[1] = b;
    out[2] = c;
    out[3] = d;
}

} // namespace

Rect common_part(const Rect &a, const Rect &b)
{
    const float x0 = std::max(a.x, b.x);
    const float y0 = std::max(a.y, b.y);
    const float x1 = std::min(a.x + a.w, b.x + b.w);
    const float y1 = std::min(a.y + a.h, b.y + b.h);
    return {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
}

Rect instance_reach(const Instance &i, const Run &run, float scale)
{
    // (Shapes with room of their own are not grown by the shader: a softness of theirs, 0, does no harm here.)
    const float pixel = 1.0f / scale, pad = std::max(0.0f, i.params[2]) + 2.0f * pixel;
    const auto shape = static_cast<Shape>(static_cast<int>(i.params[3] + 0.5f));
    const float turn = shape == Shape::rounded_image || shape == Shape::splat ? i.params[1] : shape == Shape::shadow ? i.extra[0] : 0.0f;
    Rect r{i.rect[0] - pad, i.rect[1] - pad, i.rect[2] + 2.0f * pad, i.rect[3] + 2.0f * pad};
    if (turn != 0.0f)
    {
        const float across = std::fabs(std::cos(turn)), down = std::fabs(std::sin(turn));
        const float w = across * r.w + down * r.h, h = down * r.w + across * r.h;
        r = {r.x + 0.5f * (r.w - w), r.y + 0.5f * (r.h - h), w, h};
    }
    if (!run.clipped)
        return r;
    // (A clip ends on whole pixels, outwards.)
    return common_part(r, {run.clip.x - pixel, run.clip.y - pixel, run.clip.w + 2.0f * pixel, run.clip.h + 2.0f * pixel});
}

void DrawList::clear()
{
    instances_.clear();
    runs_.clear();
    text_boxes_.clear();
    role_spans_.clear();
    notes_.clear();
    role_ = Role::none;
    group_ = 0;
    clips_.clear();
    transforms_.clear();
    opacities_.clear();
    transform_ = Transform{};
    opacity_ = 1.0f;
    brushed_ = false;
    corners_cut_ = 0;
    corners_grow_ = 1.0f;
}

Instance &DrawList::append(std::uint32_t texture, std::uint32_t second)
{
    const bool clipped = !clips_.empty();
    const Rect clip = clipped ? clips_.back() : Rect{};
    if (runs_.empty() ||
        (runs_.back().texture != texture && texture != 0 && runs_.back().texture != 0) ||
        (runs_.back().second != second && second != 0 && runs_.back().second != 0) ||
        !same_clip(runs_.back(), clipped, clip))
    {
        Run run;
        run.first = static_cast<std::uint32_t>(instances_.size());
        run.texture = texture;
        run.clipped = clipped;
        run.clip = clip;
        runs_.push_back(run);
    }
    Run &run = runs_.back();
    if (texture != 0)
        run.texture = texture; // untextured instances can share a textured run
    if (second != 0)
        run.second = second;
    ++run.count;
    instances_.push_back(Instance{});
    return instances_.back();
}

Rect DrawList::apply(const Rect &r) const
{
    return {apply_x(r.x), apply_y(r.y), r.w * transform_.scale, r.h * transform_.scale};
}

void DrawList::set_color(float *out, Color c) const
{
    set4(out, c.r, c.g, c.b, c.a * opacity_);
}

float DrawList::corner(float radius, const Rect &r) const
{
    if (radius <= -kFourCorners)
    {
        if (transform_.scale == 1.0f)
            return radius;
        float packed = -radius - kFourCorners, size[4];
        for (int i = 3; i >= 0; --i)
        {
            const float rest = std::floor(packed / 32.0f);
            size[i] = (packed - rest * 32.0f) * kCornerStep * transform_.scale;
            packed = rest;
        }
        return four_corners(static_cast<CornerKind>(static_cast<int>(packed)), size[0], size[1], size[2], size[3]);
    }
    if (radius < 0.0f)
    {
        const float which = std::floor(-radius / 1024.0f);
        return -(which * 1024.0f + (-radius - which * 1024.0f) * transform_.scale);
    }
    const float half = std::min(r.w, r.h) * 0.5f;
    if (radius < 1.0f || radius >= half - 0.51f || (corners_cut_ == 0 && corners_grow_ == 1.0f))
        return radius * transform_.scale;
    if (corners_cut_ != 0)
        return cut_corners(std::min(radius * corners_grow_, half) * transform_.scale, corners_cut_);
    return std::min(radius * corners_grow_, half) * transform_.scale;
}

Instance &DrawList::box(Shape shape, const Rect &r, float radius, Color first, Color second)
{
    Instance &i = append(0);
    const Rect t = apply(r);
    set4(i.rect, t.x, t.y, t.w, t.h);
    set_color(i.color_top, first);
    set_color(i.color_bottom, second);
    set4(i.params, corner(radius, r), 0.0f, 0.0f, static_cast<float>(shape));
    return i;
}

// A triangle whose sides are outer ones (bit 0: a to b, 1: b to c, 2: c to a) or shared with the next.
void DrawList::facet(const Point &a, const Point &b, const Point &c, int outer, Color fill)
{
    const float ax = apply_x(a.x), ay = apply_y(a.y), bx = apply_x(b.x), by = apply_y(b.y), cx = apply_x(c.x), cy = apply_y(c.y);
    const float x0 = std::min({ax, bx, cx}) - 1.0f, y0 = std::min({ay, by, cy}) - 1.0f;
    if (x0 > 1920.0f || y0 > 1080.0f || std::max({ax, bx, cx}) < -1.0f || std::max({ay, by, cy}) < -1.0f)
        return;
    Instance &i = append(0);
    set4(i.rect, x0, y0, std::max({ax, bx, cx}) + 1.0f - x0, std::max({ay, by, cy}) + 1.0f - y0);
    set_color(i.color_top, fill);
    set_color(i.color_bottom, fill);
    set4(i.border_color, cx, cy, static_cast<float>(outer), 0.0f);
    set4(i.extra, ax, ay, bx, by);
    set4(i.params, 0.0f, 0.0f, 0.0f, static_cast<float>(Shape::facet));
}

void DrawList::splash(float x, float y, float radius, int fingers, float seed, Color fill)
{
    if (radius < 1.0f || fingers < 2)
        return;
    Instance &i = append(0);
    const Rect t = apply({x - radius * 1.2f - 2.0f, y - radius * 1.2f - 2.0f, radius * 2.4f + 4.0f, radius * 2.4f + 4.0f}); // (its furthest finger)
    set4(i.rect, t.x, t.y, t.w, t.h);
    set_color(i.color_top, fill);
    set_color(i.color_bottom, fill);
    set4(i.extra, radius * transform_.scale, seed, static_cast<float>(fingers), 0.0f);
    set4(i.params, 0.0f, 0.0f, 0.0f, static_cast<float>(Shape::splash));
}

void DrawList::fan(float x, float y, float radius, float from, float to, int ribs, Color first, Color second)
{
    if (radius < 1.0f || ribs < 1)
        return;
    Instance &i = append(0);
    const Rect t = apply({x - radius - 1.0f, y - radius - 1.0f, 2.0f * radius + 2.0f, 2.0f * radius + 2.0f});
    set4(i.rect, t.x, t.y, t.w, t.h);
    set_color(i.color_top, first);
    set_color(i.color_bottom, second);
    set4(i.extra, radius * transform_.scale, from, to, static_cast<float>(ribs));
    set4(i.params, 0.0f, 0.0f, 0.0f, static_cast<float>(Shape::fan));
}

void DrawList::polygon(std::span<const Point> p, Color fill)
{
    const int count = static_cast<int>(p.size());
    if (count < 3 || fill.a <= 0.0f)
        return;
    const auto turn = [](const Point &a, const Point &b, const Point &c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); };
    float area = 0.0f;
    for (int i = 0; i < count; ++i)
        area += p[static_cast<std::size_t>(i)].x * p[static_cast<std::size_t>((i + 1) % count)].y - p[static_cast<std::size_t>((i + 1) % count)].x * p[static_cast<std::size_t>(i)].y;
    // Clockwise as seen on the screen; one corner after the other is cut off.
    left_.clear();
    for (int i = 0; i < count; ++i)
        left_.push_back(area >= 0.0f ? i : count - 1 - i);
    const auto at = [&](int i) -> const Point & { return p[static_cast<std::size_t>(i)]; };
    const auto beside = [&](int a, int b) { return (a + 1) % count == b || (b + 1) % count == a; };
    std::size_t k = 0;
    int missed = 0;
    while (left_.size() >= 3)
    {
        const std::size_t n = left_.size();
        const int a = left_[k % n], b = left_[(k + 1) % n], c = left_[(k + 2) % n];
        const float whole = turn(at(a), at(b), at(c));
        bool ear = whole > 1e-4f || n == 3;
        for (std::size_t j = 3; ear && j < n; ++j)
        {
            const Point &q = at(left_[(k + j) % n]);
            ear = !(turn(at(a), at(b), q) >= 0.0f && turn(at(b), at(c), q) >= 0.0f && turn(at(c), at(a), q) >= 0.0f);
        }
        const bool flat = !ear && std::fabs(whole) <= 1e-4f;
        if (!ear && !flat && ++missed <= static_cast<int>(n))
        {
            k = (k + 1) % n;
            continue;
        }
        if (whole > 1e-4f)
            facet(at(a), at(b), at(c), (beside(a, b) ? 1 : 0) | (beside(b, c) ? 2 : 0) | (beside(c, a) ? 4 : 0), fill);
        missed = 0;
        left_.erase(left_.begin() + static_cast<std::ptrdiff_t>((k + 1) % n));
        k = (k % n) + 1 == n ? n - 2 : k % n; // (still at a)
    }
}

void DrawList::thorn(float x, float y, const ThornLook &look, Color fill)
{
    if (look.height < 1.0f || look.half < 0.5f)
        return;
    const float s = transform_.scale, px = apply_x(x), py = apply_y(y), half = look.half * s, tall = look.height * s;
    Instance &i = append(0);
    // (A pixel round it, and two before its foot: it lies over the edge it stands on.)
    if (look.up)
        set4(i.rect, px - half - 1.5f, py - tall - 1.5f, 2.0f * half + 3.0f, tall + 3.5f);
    else
        set4(i.rect, px - 2.0f, py - half - 1.5f, tall + 3.5f, 2.0f * half + 3.0f);
    set_color(i.color_top, fill);
    set_color(i.color_bottom, fill);
    set4(i.border_color, px, py, look.up ? 1.0f : 0.0f, 0.0f);
    set4(i.extra, half, tall, look.waist * s, look.rise * s);
    set4(i.params, 0.0f, 0.0f, 0.0f, static_cast<float>(Shape::thorn));
}

void DrawList::zip(const Rect &r, float part, const ZipLook &look)
{
    if (r.w < 4.0f || r.h < 2.0f)
        return;
    const Rect t = apply(r);
    // (The slider reaches past both ends.)
    const float out = 16.0f * t.h / 24.0f;
    Instance &i = append(0);
    set4(i.rect, t.x - out, t.y - 1.0f, t.w + 2.0f * out, t.h + 2.0f);
    set_color(i.color_top, look.closed);
    set_color(i.color_bottom, look.tooth);
    set_color(i.border_color, look.open);
    set4(i.extra, look.slider.r, look.slider.g, look.slider.b, std::clamp(part, 0.0f, 1.0f));
    set4(i.params, t.h, out, 0.0f, static_cast<float>(Shape::zip));
}

void DrawList::beats(const Rect &r, float part, Color on, Color off)
{
    if (r.w < 4.0f || r.h < 2.0f)
        return;
    const Rect t = apply(r);
    const float s = transform_.scale, wide = std::clamp(r.h / 3.0f, 3.0f, 8.0f) * s;
    Instance &i = append(0);
    set4(i.rect, t.x - 1.0f, t.y - 1.0f, t.w + 2.0f, t.h + 2.0f);
    set_color(i.color_top, on);
    set_color(i.color_bottom, off);
    set4(i.extra, std::max(1.0f, std::floor(t.w / (2.0f * wide))), wide, std::clamp(part, 0.0f, 1.0f), 0.0f);
    set4(i.params, 0.0f, 0.0f, 0.0f, static_cast<float>(Shape::beats));
}

void DrawList::stitch(const Rect &r, float radius, float thick, float dash, float gap, Color color)
{
    Instance &i = box(Shape::stitch, r, radius, color, color);
    set4(i.extra, dash * transform_.scale, (dash + gap) * transform_.scale, 0.0f, 0.0f);
    i.params[1] = thick * transform_.scale;
}

void DrawList::rounded_rect(const Rect &r, float radius, Color fill)
{
    box(Shape::rounded_rect, r, radius, fill, fill);
}

void DrawList::gradient_rect(const Rect &r, float radius, Color top, Color bottom)
{
    box(Shape::rounded_rect, r, radius, top, bottom);
}

void DrawList::hgradient_rect(const Rect &r, float radius, Color left, Color right, float border,
                              Color border_color)
{
    Instance &i = box(Shape::rounded_rect_h, r, radius, left, right);
    set_color(i.border_color, border_color);
    i.params[1] = border * transform_.scale;
}

void DrawList::bordered_rect(const Rect &r, float radius, Color fill, float border,
                             Color border_color)
{
    Instance &i = box(Shape::rounded_rect, r, radius, fill, fill);
    set_color(i.border_color, border_color);
    i.params[1] = border * transform_.scale;
}

namespace
{
// Three shares (0..1) in one number a float keeps exactly.
float packed(float a, float b, float c)
{
    const auto byte = [](float v) { return std::floor(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return byte(a) * 65536.0f + byte(b) * 256.0f + byte(c);
}
float smooth(float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
} // namespace

void DrawList::stroke(float x, float y, float length, float width, Color paint, const StrokeLook &look, bool still)
{
    if (length < 2.0f || width < 1.0f)
        return;
    const Transform kept = transform_;
    const float faded = opacity_;
    if (still)
    {
        transform_ = Transform{};
        opacity_ = 1.0f;
    }
    const float s = transform_.scale, half = width * 0.5f * s, long_px = length * s;
    const float x0 = apply_x(x), y0 = apply_y(y), rise = look.ribbon ? look.rise * s : 0.0f;
    // Around it: how far its sides may waver, the shadow, a pixel.
    const float out = look.edge * std::min(half, 140.0f) + (look.shadow > 0.0f ? 20.0f : 2.0f);
    const auto piece = [&](float from, float to, float top, float foot) {
        Instance &i = append(look.coats);
        set4(i.rect, from, top, to - from, foot - top);
        set_color(i.color_top, paint);
        set4(i.color_bottom, look.before.a > 0.0f ? packed(look.before.r, look.before.g, look.before.b) : -1.0f, look.flow * s,
             rise, look.coats != 0 ? static_cast<float>(look.coat) : -1.0f);
        set4(i.border_color, x0, y0, long_px, half);
        set4(i.params, look.edge, packed(look.ridge * 4.0f, look.rim * 2.0f, look.shadow), look.ribbon ? look.neck : 0.0f, static_cast<float>(Shape::stroke));
        // The ends' row, the sides' row and where along the sheets it starts.
        const float seed = std::fabs(look.seed);
        const float start = std::floor(std::fmod(seed * 17.0f, 64.0f)), sides = std::floor(std::fmod(seed, 4.0f));
        set4(i.extra, look.tilt, std::max(look.dry * s, 0.5f), look.cap * s,
             static_cast<float>(look.ends) + 32.0f * sides + 128.0f * start + (look.ribbon ? 8192.0f : 0.0f) + (look.down ? 16384.0f : 0.0f));
    };
    if (look.down)
        piece(x0 - half - out, x0 + half + out, y0 - 12.0f, y0 + long_px + 12.0f);
    else if (!look.ribbon)
    {
        const float end = y0 + look.tilt * long_px;
        piece(x0 - 12.0f, x0 + long_px + 12.0f, std::min(y0, end) - half - out, std::max(y0, end) + half + out);
    }
    else
    {
        // Four quads along the bend, so that hardly any of them is empty.
        const float unit = look.neck > 0.0f ? s : width * s / kRibbonWidth, neck = look.neck > 0.0f ? look.neck : kRibbonNeck;
        const auto middle = [&](float u) { return y0 + rise * smooth((u / unit - kRibbonBend) / kRibbonBendLength); };
        const auto wide = [&](float u) { return half * (neck + (1.0f - neck) * smooth((u / unit - kRibbonOpen) / kRibbonOpenLength)); };
        const float bend = kRibbonBend * unit, step = kRibbonBendLength * unit / 2.0f, open = (kRibbonOpen + kRibbonOpenLength) * unit;
        const float at[6] = {-12.0f, bend, bend + step, bend + 2.0f * step, open, long_px + 12.0f};
        for (int k = 0; k < 5; ++k)
        {
            const float a = std::min(at[k], long_px + 12.0f), b = std::min(at[k + 1], long_px + 12.0f);
            if (b - a < 0.5f)
                continue;
            // (On the slope it is higher than it is wide: the shader's measure.)
            const float steep = k == 1 || k == 2 ? 1.5f * rise / (kRibbonBendLength * unit) : 0.0f;
            const float w = std::max(wide(a), wide(b)) * std::pow(1.0f + steep * steep, 0.36f) + out * (1.0f + std::fabs(steep));
            // Whole pixels between them: no seam and no pixel twice.
            piece(k == 0 ? x0 + a : std::floor(x0 + a), k == 4 ? x0 + b : std::floor(x0 + b), std::min(middle(a), middle(b)) - w,
                  std::max(middle(a), middle(b)) + w);
        }
    }
    transform_ = kept;
    opacity_ = faded;
    brushed_ = true;
}

void DrawList::cut(const Point (&corners)[4], Color fill, const CutLook &look, bool still)
{
    const Transform kept = transform_;
    const float faded = opacity_;
    if (still)
    {
        transform_ = Transform{};
        opacity_ = 1.0f;
    }
    const float s = transform_.scale, out = look.amp * s + (look.shadow > 0.0f ? 22.0f : 2.0f);
    float at[8], left = 1e9f, right = -1e9f, top = 1e9f, foot = -1e9f;
    for (int k = 0; k < 4; ++k)
    {
        const float px = apply_x(corners[k].x), py = apply_y(corners[k].y);
        at[k * 2] = px;
        at[k * 2 + 1] = py;
        left = std::min(left, px), right = std::max(right, px);
        top = std::min(top, py), foot = std::max(foot, py);
    }
    Instance &i = append(0);
    set4(i.rect, left - out, top - out, right - left + 2.0f * out, foot - top + 2.0f * out);
    set_color(i.color_top, fill);
    set4(i.color_bottom, look.shadow, 0.0f, 0.0f, 0.0f);
    set4(i.border_color, at[0], at[1], at[2], at[3]);
    set4(i.extra, at[4], at[5], at[6], at[7]);
    set4(i.params, look.seed, look.amp * s, 0.0f, static_cast<float>(Shape::cut));
    transform_ = kept;
    opacity_ = faded;
    brushed_ = true;
}

Rect cover_place(const Rect &box, float aspect, Point focus)
{
    const float shape = box.w / std::max(1.0f, box.h);
    Rect out = box;
    if (aspect <= 0.0f)
        return out;
    if (aspect > shape)
        out.w = box.h * aspect;
    else
        out.h = box.w / aspect;
    out.x -= (out.w - box.w) * focus.x;
    out.y -= (out.h - box.h) * focus.y;
    return out;
}

void DrawList::painted_stroke(float x, float y, float length, float width, Color rim, const StrokeLook &look,
                              const PictureLook &picture)
{
    if (length < 2.0f || width < 1.0f || picture.art == 0)
        return;
    const float s = transform_.scale, half = width * 0.5f * s, long_px = length * s;
    const float x0 = apply_x(x), y0 = apply_y(y), end = y0 + look.tilt * long_px;
    const float out = look.edge * std::min(half, 140.0f) + (look.shadow > 0.0f ? 20.0f : 2.0f);
    const Rect place = apply(picture.place);
    Instance &i = append(picture.art, picture.soft > 0.0f ? picture.blur : 0);
    set4(i.rect, x0 - 12.0f, std::min(y0, end) - half - out, long_px + 24.0f, std::fabs(end - y0) + 2.0f * (half + out));
    set_color(i.color_top, rim);
    set4(i.color_bottom, place.x, place.y, place.w, place.h);
    set4(i.border_color, x0, y0, long_px, half);
    set4(i.params, look.edge, packed(look.ridge * 4.0f, look.rim * 2.0f, look.shadow),
         packed(picture.rim * s / 64.0f, picture.blur != 0 ? picture.soft : 0.0f, picture.rake * s / 400.0f),
         static_cast<float>(Shape::painted_stroke));
    const float seed = std::fabs(look.seed);
    const float start = std::floor(std::fmod(seed * 17.0f, 64.0f)), sides = std::floor(std::fmod(seed, 4.0f));
    set4(i.extra, look.tilt, std::max(look.dry * s, 0.5f), look.cap * s, static_cast<float>(look.ends) + 32.0f * sides + 128.0f * start);
    brushed_ = true;
}

void DrawList::painted_cut(const Point (&corners)[4], Color rim, const CutLook &look, const PictureLook &picture)
{
    if (picture.art == 0)
        return;
    float at[8], left = 1e9f, right = -1e9f, top = 1e9f, foot = -1e9f;
    for (int k = 0; k < 4; ++k)
    {
        const float px = at[k * 2] = apply_x(corners[k].x), py = at[k * 2 + 1] = apply_y(corners[k].y);
        left = std::min(left, px), right = std::max(right, px);
        top = std::min(top, py), foot = std::max(foot, py);
    }
    // The splash it bursts into at its upper right (the shader's place and size for it).
    const float s = transform_.scale, out = look.amp * s + (look.shadow > 0.0f ? 22.0f : 2.0f), size = kSplash * (at[5] - at[3]);
    const float cx = at[2] + (at[4] - at[2]) * kSplashDown, cy = at[3] + (at[5] - at[3]) * kSplashDown;
    left -= out, foot += out;
    top = std::min(top - out, cy - size * 0.5f), right = std::max(right + out, cx + size * 0.5f);
    const Rect place = apply(picture.place);
    Instance &i = append(picture.art, picture.soft > 0.0f ? picture.blur : 0);
    set4(i.rect, left, top, right - left, foot - top);
    set_color(i.color_top, rim);
    set4(i.color_bottom, place.x, place.y, place.w, place.h);
    set4(i.border_color, at[0], at[1], at[2], at[3]);
    set4(i.extra, at[4], at[5], at[6], at[7]);
    set4(i.params, look.seed, look.amp * s, packed(picture.rim * s / 64.0f, picture.blur != 0 ? picture.soft : 0.0f, look.shadow),
         static_cast<float>(Shape::painted_cut));
    brushed_ = true;
}

void DrawList::splat(int which, float cx, float cy, float size, float turn, Color paint)
{
    if (size < 1.0f || paint.a * opacity_ <= 0.004f)
        return;
    Instance &i = box(Shape::splat, {cx - size * 0.5f, cy - size * 0.5f, size, size}, 0.0f, paint, paint);
    i.params[0] = static_cast<float>(which);
    i.params[1] = turn;
    set4(i.extra, 0.0f, 0.0f, 1.0f, 1.0f);
    brushed_ = true;
}

void DrawList::shadow(const Rect &r, float radius, float softness, Color color, float turn)
{
    Instance &i = box(Shape::shadow, r, radius, color, color);
    i.extra[0] = turn;
    i.params[2] = std::max(0.5f, softness * transform_.scale);
}

void DrawList::halo(const Rect &r, float radius, float softness, Color color)
{
    Instance &i = box(Shape::shadow, r, radius, color, color);
    i.params[1] = 1.0f;
    i.params[2] = std::max(0.5f, softness * transform_.scale);
}

void DrawList::shine(const Rect &r, float radius, float position, float size, float peak, const float stops[3])
{
    const Color white{1.0f, 1.0f, 1.0f, 1.0f};
    Instance &i = box(Shape::shine, r, radius, white, white);
    set4(i.extra, position, size, peak, 0.0f);
    set4(i.border_color, stops[0], stops[1], stops[2], 0.0f);
}

void DrawList::halo_ring(const Rect &r, float radius, float width, float angle, Color first, Color middle, float at,
                         Color last)
{
    Instance &i = box(Shape::halo_ring, r, radius, first, middle);
    set_color(i.border_color, last);
    i.params[1] = width * transform_.scale;
    set4(i.extra, angle, at, 0.0f, 0.0f);
}

void DrawList::circle(float cx, float cy, float radius, Color fill)
{
    rounded_rect({cx - radius, cy - radius, radius * 2.0f, radius * 2.0f}, radius, fill);
}

void DrawList::ring(float cx, float cy, float radius, float thickness, Color color)
{
    bordered_rect({cx - radius, cy - radius, radius * 2.0f, radius * 2.0f}, radius,
                  Color{color.r, color.g, color.b, 0.0f}, thickness, color);
}

void DrawList::line(float x1, float y1, float x2, float y2, float thickness, Color color)
{
    Instance &i = append(0);
    const float half = thickness * 0.5f;
    const Rect bounds{std::min(x1, x2) - half, std::min(y1, y2) - half,
                      std::fabs(x2 - x1) + thickness, std::fabs(y2 - y1) + thickness};
    const Rect t = apply(bounds);
    set4(i.rect, t.x, t.y, t.w, t.h);
    set_color(i.color_top, color);
    set_color(i.color_bottom, color);
    set4(i.params, 0.0f, thickness * transform_.scale, 0.0f, static_cast<float>(Shape::capsule));
    set4(i.extra, apply_x(x1), apply_y(y1), apply_x(x2), apply_y(y2));
}

void DrawList::triangle(const Rect &r, Color fill, float outline)
{
    Instance &i = box(Shape::triangle, r, 0.0f, fill, fill);
    i.params[1] = outline * transform_.scale;
}

void DrawList::image(std::uint32_t texture, const Rect &r, const Rect &uv, Color tint)
{
    Instance &i = append(texture);
    const Rect t = apply(r);
    set4(i.rect, t.x, t.y, t.w, t.h);
    set_color(i.color_top, tint);
    set_color(i.color_bottom, tint);
    set4(i.params, 0.0f, 0.0f, 0.0f, static_cast<float>(Shape::image));
    set4(i.extra, uv.x, uv.y, uv.x + uv.w, uv.y + uv.h);
}

void DrawList::rounded_image(std::uint32_t texture, const Rect &r, const Rect &uv, float radius,
                             Color tint)
{
    Instance &i = append(texture);
    const Rect t = apply(r);
    set4(i.rect, t.x, t.y, t.w, t.h);
    set_color(i.color_top, tint);
    set_color(i.color_bottom, tint);
    set4(i.params, corner(radius, r), 0.0f, 0.0f,
         static_cast<float>(Shape::rounded_image));
    set4(i.extra, uv.x, uv.y, uv.x + uv.w, uv.y + uv.h);
}

void DrawList::framed_image(std::uint32_t texture, const Rect &r, const Rect &uv, float radius, float turn, float border,
                            Color frame, Color tint)
{
    rounded_image(texture, r, uv, radius, tint);
    Instance &i = instances_.back();
    i.params[1] = turn;
    i.params[2] = border * transform_.scale;
    set_color(i.border_color, frame);
}

float DrawList::text(const Font &font, std::uint32_t font_texture, std::string_view text, float x,
                     float baseline, const TextStyle &style)
{
    glyph_scratch_.clear();
    const float width =
        font.layout(text, x, baseline, style.size, style.align, glyph_scratch_, style.tracking);
    const float range = font.sdf_range(style.size) * transform_.scale;
    if (record_text_ && !text.empty())
    {
        const float start = style.align == Align::center ? x - width * 0.5f :
                            style.align == Align::right  ? x - width :
                                                           x;
        TextBox record;
        record.box = apply({start, baseline - 0.72f * style.size, width, 0.92f * style.size});
        record.alpha = style.color.a * opacity_;
        record.instance = static_cast<std::uint32_t>(instances_.size());
        record.clipped = !clips_.empty();
        if (record.clipped)
            record.clip = clips_.back();
        record.text = std::string(text);
        record.size = style.size * transform_.scale;
        record.baseline = apply_y(baseline);
        record.role = role_;
        record.group = group_;
        text_boxes_.push_back(std::move(record));
    }
    for (const GlyphQuad &q : glyph_scratch_)
    {
        Instance &i = append(font_texture);
        const Rect t = apply({q.x0, q.y0, q.x1 - q.x0, q.y1 - q.y0});
        set4(i.rect, t.x, t.y, t.w, t.h);
        set_color(i.color_top, style.color);
        set_color(i.color_bottom, style.color);
        set4(i.params, range, style.weight * transform_.scale, 0.0f,
             static_cast<float>(Shape::glyph));
        set4(i.extra, q.u0, q.v0, q.u1, q.v1);
    }
    return width;
}

float DrawList::text(const Font &font, std::uint32_t font_texture, std::string_view text, float x,
                     float baseline, float size, Color color, Align align)
{
    TextStyle style;
    style.size = size;
    style.color = color;
    style.align = align;
    return this->text(font, font_texture, text, x, baseline, style);
}

void DrawList::set_role(Role role)
{
    if (!record_text_)
        return;
    const auto here = static_cast<std::uint32_t>(instances_.size());
    if (role_ != Role::none && here > role_first_)
        role_spans_.push_back({role_first_, here, role_});
    role_ = role;
    role_first_ = here;
    if (role == Role::block)
        ++group_;
}

void DrawList::note(Noted what, const Rect &r)
{
    if (!record_text_ || opacity_ < 0.08f)
        return;
    const Rect at = clips_.empty() ? apply(r) : common_part(clips_.back(), apply(r));
    if (at.w > 0.0f && at.h > 0.0f)
        notes_.push_back({what, at, static_cast<std::uint32_t>(instances_.size())});
}

void DrawList::push_clip(const Rect &r)
{
    const Rect transformed = apply(r);
    clips_.push_back(clips_.empty() ? transformed : common_part(clips_.back(), transformed));
}

void DrawList::pop_clip()
{
    if (!clips_.empty())
        clips_.pop_back();
}

void DrawList::push_transform(float scale, float origin_x, float origin_y, float dx, float dy)
{
    transforms_.push_back(transform_);
    // New local mapping: p -> origin + (p - origin) * scale + d, then the parent.
    const float local_dx = origin_x - origin_x * scale + dx;
    const float local_dy = origin_y - origin_y * scale + dy;
    Transform next;
    next.scale = transform_.scale * scale;
    next.dx = transform_.dx + transform_.scale * local_dx;
    next.dy = transform_.dy + transform_.scale * local_dy;
    transform_ = next;
}

void DrawList::pop_transform()
{
    if (!transforms_.empty())
    {
        transform_ = transforms_.back();
        transforms_.pop_back();
    }
}

void DrawList::push_opacity(float opacity)
{
    opacities_.push_back(opacity_);
    opacity_ *= std::clamp(opacity, 0.0f, 1.0f);
}

void DrawList::pop_opacity()
{
    if (!opacities_.empty())
    {
        opacity_ = opacities_.back();
        opacities_.pop_back();
    }
}

Viewport fit_viewport(int surface_width, int surface_height, float virtual_width,
                      float virtual_height)
{
    Viewport viewport;
    const float sx = static_cast<float>(surface_width) / virtual_width;
    const float sy = static_cast<float>(surface_height) / virtual_height;
    viewport.scale = std::min(sx, sy);
    viewport.offset_x = (static_cast<float>(surface_width) - virtual_width * viewport.scale) * 0.5f;
    viewport.offset_y =
        (static_cast<float>(surface_height) - virtual_height * viewport.scale) * 0.5f;
    return viewport;
}

} // namespace pe::gfx
