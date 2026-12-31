// EglantinePS5 - The PC preview's spacing check: the minimums a designer's eye asks for.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A second, stricter pass over a frame than layout_check.hpp, from the roles the widgets give
// what they draw (gfx::Role) and from the pixels of the picture itself. In virtual pixels of a
// 1080p frame:
//
//   row-gap   rows of one list closer than 12 (16 is the system's)
//   ring      a highlight's outline, 2 wider, closer than 6 to a row or a line of text outside it
//   heading   a title (32 or more: Larger text stops at 30) closer than 12 to the line under or over it
//   text-row  a line of text outside the rows closer than 24 to the row above or under it
//   hints     button hints closer than 32 to the text above them
//   scroll    a scroll bar closer than 12 to its rows
//   dialog    text or rows closer than 40 to the edge of a dialog (a panel over a scrim)
//   leading   lines of one block closer than 1.4 times their size, baseline to baseline
//   pixels    another high-contrast pixel (text, an outline, an edge) within 8 of a line of text
//   behind    a line of text of the screen under a dialog or overlay that can be told apart
//             (more than 3% of luminance across it)

#pragma once

#include "pe/gfx/draw_list.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "layout_check.hpp"

namespace pe::host
{

namespace spacing_detail
{

using gfx::Rect;
using layout_detail::contains;
using layout_detail::intersect;
using layout_detail::quote;
using layout_detail::where;

inline Rect grow(const Rect &r, float by)
{
    return {r.x - by, r.y - by, r.w + 2.0f * by, r.h + 2.0f * by};
}
// The distance between two rectangles (0 when they touch or overlap).
inline float apart(const Rect &a, const Rect &b)
{
    const float dx = std::max({0.0f, b.x - (a.x + a.w), a.x - (b.x + b.w)});
    const float dy = std::max({0.0f, b.y - (a.y + a.h), a.y - (b.y + b.h)});
    return std::sqrt(dx * dx + dy * dy);
}
inline float overlap_x(const Rect &a, const Rect &b)
{
    return std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x);
}
inline float overlap_y(const Rect &a, const Rect &b)
{
    return std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y);
}

struct Shape
{
    Rect r;
    std::uint32_t index;
    int layer;
};

} // namespace spacing_detail

// `pixels`: the frame as glReadPixels gave it (RGBA, bottom row first), `width` x `height`; none
// (nullptr) leaves out the two pixel rules.
inline std::vector<LayoutIssue> check_spacing(const gfx::DrawList &list, const unsigned char *pixels, int width,
                                              int height)
{
    using namespace spacing_detail;
    std::vector<LayoutIssue> issues;
    const auto &instances = list.instances();
    const auto &texts = list.text_boxes();
    const auto &spans = list.role_spans();
    const std::uint32_t first_text = texts.empty() ? 0xffffffffu : texts.front().instance;
    const auto role_of = [&](std::uint32_t i)
    {
        for (const gfx::RoleSpan &span : spans)
            if (i >= span.first && i < span.end)
                return span.role;
        return gfx::Role::none;
    };
    std::vector<Rect> clip_of(instances.size());
    std::vector<bool> clipped(instances.size(), false);
    for (const gfx::Run &run : list.runs())
        for (std::uint32_t i = run.first; i < run.first + run.count; ++i)
            if (run.clipped)
            {
                clip_of[i] = run.clip;
                clipped[i] = true;
            }

    // ---- scrims, surfaces, rows, outlines, scroll bars ----
    std::vector<std::pair<std::uint32_t, float>> scrims;
    std::vector<Shape> opaque, rows, rings, bars, panels;
    for (std::uint32_t i = 0; i < instances.size(); ++i)
    {
        const gfx::Instance &in = instances[i];
        const auto shape = static_cast<gfx::Shape>(static_cast<int>(in.params[3]));
        if (shape != gfx::Shape::rounded_rect && shape != gfx::Shape::rounded_rect_h &&
            shape != gfx::Shape::rounded_image && shape != gfx::Shape::image)
            continue;
        Rect r{in.rect[0], in.rect[1], in.rect[2], in.rect[3]};
        const bool full = r.w >= 1900.0f && r.h >= 1060.0f;
        const float alpha = std::min(in.color_top[3], in.color_bottom[3]);
        if (full)
        {
            if (i > first_text && alpha >= 0.3f && shape == gfx::Shape::rounded_rect)
                scrims.push_back({i, alpha});
            continue;
        }
        if (clipped[i])
            r = intersect(r, clip_of[i]);
        if (r.w <= 0.5f || r.h <= 0.5f)
            continue;
        const gfx::Role role = role_of(i);
        int layer = 0;
        for (const auto &scrim : scrims)
            layer += scrim.first < i ? 1 : 0;
        if (role == gfx::Role::focus && in.params[1] > 0.0f && in.border_color[3] >= 0.5f)
            rings.push_back({r, i, layer});
        if (alpha < 0.5f)
            continue;
        if (role == gfx::Role::row)
        {
            bool known = false;
            for (const Shape &s : rows)
                known = known || (std::fabs(s.r.x - r.x) < 1.0f && std::fabs(s.r.y - r.y) < 1.0f &&
                                  std::fabs(s.r.w - r.w) < 1.0f && std::fabs(s.r.h - r.h) < 1.0f);
            if (!known)
                rows.push_back({r, i, layer});
        }
        if (role == gfx::Role::scrollbar)
            bars.push_back({r, i, layer});
        if (alpha >= 0.85f)
        {
            opaque.push_back({r, i, layer});
            if (r.w >= 360.0f && r.h >= 160.0f)
                panels.push_back({r, i, layer});
        }
    }
    const int top_layer = static_cast<int>(scrims.size());

    // ---- the lines of text, as seen ----
    struct Line
    {
        Rect box;
        float alpha;
        int layer;
        bool hidden;
        bool shown;
        bool in_row;
    };
    std::vector<Line> lines(texts.size());
    for (std::size_t t = 0; t < texts.size(); ++t)
    {
        const gfx::TextBox &text = texts[t];
        Rect box = text.clipped ? intersect(text.box, text.clip) : text.box;
        float alpha = text.alpha;
        int layer = 0;
        for (const auto &[index, scrim] : scrims)
        {
            if (index > text.instance)
                alpha *= 1.0f - scrim;
            else
                ++layer;
        }
        bool hidden = box.w < 2.0f || box.h < 2.0f || text.role == gfx::Role::outline;
        for (const Shape &s : opaque)
            if (!hidden && s.index >= text.instance && contains(s.r, box, 0.5f))
                hidden = true;
        bool in_row = false;
        for (const Shape &row : rows)
            in_row = in_row || (row.index < text.instance && row.layer == layer && contains(row.r, box, 1.0f));
        lines[t] = {box, alpha, layer, hidden, !hidden && alpha >= 0.25f, in_row};
    }

    // ---- rows: gaps, outlines, scroll bars ----
    for (std::size_t a = 0; a < rows.size(); ++a)
        for (std::size_t b = a + 1; b < rows.size(); ++b)
        {
            const Rect ra = rows[a].r, rb = rows[b].r;
            if (rows[a].layer != rows[b].layer || contains(ra, rb) || contains(rb, ra))
                continue;
            if (overlap_x(ra, rb) < 0.5f * std::min(ra.w, rb.w) || overlap_y(ra, rb) > 0.5f * std::min(ra.h, rb.h))
                continue;
            const float gap = std::max(rb.y - (ra.y + ra.h), ra.y - (rb.y + rb.h));
            if (gap < 11.5f)
                issues.push_back({"row-gap", where(ra) + " and " + where(rb) + " " + std::to_string(int(std::floor(gap))) +
                                                 " apart"});
        }
    for (const Shape &ring : rings)
    {
        // An outline under a scrim is not seen; one inside a row (a two-way switch's) has that row
        // round it, not beside it.
        if (ring.layer < top_layer)
            continue;
        const Rect outer = grow(ring.r, 2.0f);
        for (const Shape &row : rows)
        {
            if (row.layer != ring.layer || contains(ring.r, row.r, 1.0f) || contains(row.r, ring.r, 1.0f) ||
                intersect(row.r, ring.r).w * intersect(row.r, ring.r).h > 0.5f * row.r.w * row.r.h)
                continue;
            const float gap = apart(outer, row.r);
            if (gap < 5.5f)
                issues.push_back({"ring", "outline " + where(ring.r) + " " + std::to_string(int(gap)) + " from the row " +
                                              where(row.r)});
        }
        for (std::size_t t = 0; t < texts.size(); ++t)
        {
            if (!lines[t].shown || lines[t].layer != ring.layer || contains(ring.r, lines[t].box, 1.0f))
                continue;
            const float gap = apart(outer, lines[t].box);
            if (gap < 5.5f)
                issues.push_back({"ring", "outline " + where(ring.r) + " " + std::to_string(int(gap)) + " from " +
                                              quote(texts[t].text)});
        }
    }
    for (const Shape &bar : bars)
        for (const Shape &row : rows)
        {
            if (row.layer != bar.layer || overlap_y(bar.r, row.r) <= 0.0f)
                continue;
            const float gap = std::max(bar.r.x - (row.r.x + row.r.w), row.r.x - (bar.r.x + bar.r.w));
            if (gap < 11.5f)
            {
                issues.push_back({"scroll", "scroll bar " + where(bar.r) + " " + std::to_string(int(gap)) +
                                                " from the rows " + where(row.r)});
                break;
            }
        }

    // ---- lines of text: headings, rows, hints, leading ----
    for (std::size_t t = 0; t < texts.size(); ++t)
    {
        if (!lines[t].shown)
            continue;
        const Rect box = lines[t].box;
        const gfx::TextBox &text = texts[t];
        for (std::size_t u = 0; u < texts.size(); ++u)
        {
            if (u == t || !lines[u].shown || lines[u].layer != lines[t].layer)
                continue;
            const Rect other = lines[u].box;
            if (overlap_x(box, other) <= 0.0f)
                continue;
            const float gap = other.y - (box.y + box.h); // other under this one
            if (gap < 0.0f || gap > 60.0f)
                continue;
            const bool same_block = text.role == gfx::Role::block && texts[u].role == gfx::Role::block &&
                                    text.group == texts[u].group;
            if (!same_block && (text.size >= 31.5f || texts[u].size >= 31.5f) && gap < 11.5f &&
                !lines[t].in_row && !lines[u].in_row)
                issues.push_back({"heading", quote(text.text) + " and " + quote(texts[u].text) + " " +
                                                 std::to_string(int(gap)) + " apart"});
            if (texts[u].role == gfx::Role::hint && text.role != gfx::Role::hint && gap < 31.5f)
                issues.push_back({"hints", quote(text.text) + " " + std::to_string(int(gap)) + " over the hints"});
        }
        if (text.role == gfx::Role::block)
            for (std::size_t u = t + 1; u < texts.size(); ++u)
                if (texts[u].role == gfx::Role::block && texts[u].group == text.group)
                {
                    if (texts[u].baseline - text.baseline < 1.4f * text.size - 0.5f)
                        issues.push_back({"leading", quote(text.text) + ": " +
                                                         std::to_string(int(texts[u].baseline - text.baseline)) +
                                                         " to the next line at size " + std::to_string(int(text.size))});
                    break;
                }
        if (!lines[t].in_row)
        {
            // The nearest row over and under it, among those it stands beside.
            float above = 1e9f, below = 1e9f;
            for (const Shape &row : rows)
            {
                if (row.layer != lines[t].layer || overlap_x(row.r, box) < 0.3f * box.w)
                    continue;
                if (row.r.y + row.r.h <= box.y + 1.0f)
                    above = std::min(above, box.y - (row.r.y + row.r.h));
                if (row.r.y >= box.y + box.h - 1.0f)
                    below = std::min(below, row.r.y - (box.y + box.h));
            }
            const float least = std::min(above, below);
            if (least < 23.5f)
                issues.push_back({"text-row", quote(text.text) + " " + std::to_string(int(least)) + " from a row"});
        }
        for (const Shape &panel : panels)
        {
            if (panel.layer == 0 || panel.layer != lines[t].layer || panel.index > text.instance ||
                !contains(panel.r, box, 1.0f))
                continue;
            const float edge = std::min({box.x - panel.r.x, panel.r.x + panel.r.w - (box.x + box.w), box.y - panel.r.y,
                                         panel.r.y + panel.r.h - (box.y + box.h)});
            if (edge < 39.5f)
                issues.push_back({"dialog", quote(text.text) + " " + std::to_string(int(edge)) + " from the dialog's edge"});
        }
    }
    for (const Shape &row : rows)
        for (const Shape &panel : panels)
            if (panel.layer > 0 && panel.layer == row.layer && panel.index < row.index && contains(panel.r, row.r, 1.0f))
            {
                const float edge = std::min({row.r.x - panel.r.x, panel.r.x + panel.r.w - (row.r.x + row.r.w),
                                             row.r.y - panel.r.y, panel.r.y + panel.r.h - (row.r.y + row.r.h)});
                if (edge < 39.5f)
                    issues.push_back({"dialog", "row " + where(row.r) + " " + std::to_string(int(edge)) +
                                                    " from the dialog's edge"});
            }

    // ---- from the picture: crowding round each line, and the screen under a dialog ----
    if (pixels != nullptr && width > 0 && height > 0)
    {
        const float scale = static_cast<float>(width) / 1920.0f;
        const auto luminance = [&](int x, int y)
        {
            const unsigned char *p = pixels + (static_cast<std::size_t>(height - 1 - y) * width + x) * 4;
            return (0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2]) / 255.0f;
        };
        for (std::size_t t = 0; t < texts.size(); ++t)
        {
            const Line &line = lines[t];
            if (line.hidden)
                continue;
            const Rect box = line.box;
            if (line.layer < top_layer)
            {
                // Under a dialog or an overlay: nothing of it may read. Only where nothing drawn
                // later lies over it.
                bool covered = false;
                for (const Shape &s : opaque)
                    covered = covered || (s.index > texts[t].instance && intersect(s.r, box).w > 0.0f &&
                                          intersect(s.r, box).h > 0.0f);
                for (std::size_t u = t + 1; u < texts.size() && !covered; ++u)
                    covered = lines[u].layer == top_layer && intersect(lines[u].box, box).w > 0.0f &&
                              intersect(lines[u].box, box).h > 0.0f;
                if (covered)
                    continue;
                const int x0 = std::max(0, int(box.x * scale)), x1 = std::min(width - 1, int((box.x + box.w) * scale));
                const int y0 = std::max(0, int(box.y * scale)), y1 = std::min(height - 1, int((box.y + box.h) * scale));
                float lo = 1.0f, hi = 0.0f;
                for (int y = y0; y <= y1; ++y)
                    for (int x = x0; x <= x1; ++x)
                    {
                        const float l = luminance(x, y);
                        lo = std::min(lo, l);
                        hi = std::max(hi, l);
                    }
                if (x1 > x0 && y1 > y0 && hi - lo > 0.03f)
                    issues.push_back({"behind", quote(texts[t].text) + " still reads under the dialog (" +
                                                    std::to_string(int((hi - lo) * 100.0f + 0.5f)) + "%)"});
                continue;
            }
            // Letters with an outline of their own: that is what is close round them.
            if (t > 0 && texts[t - 1].role == gfx::Role::outline && texts[t - 1].text == texts[t].text)
                continue;
            // A button icon's own letters (L1, R1) sit inside its outline.
            if (!line.shown || (texts[t].role == gfx::Role::hint && texts[t].text.size() <= 2))
                continue;
            // The ring from 2 to 8 round the line (a little more over it for accents and ascenders).
            const float size = std::max(texts[t].size, 1.0f);
            const Rect inner{box.x - 2.0f, box.y - 2.0f - 0.1f * size, box.w + 4.0f, box.h + 4.0f + 0.1f * size};
            const Rect outer = grow(box, 8.0f);
            std::vector<float> zone;
            std::vector<std::pair<int, int>> where_px;
            const int x0 = std::max(0, int(outer.x * scale)), x1 = std::min(width - 1, int((outer.x + outer.w) * scale));
            const int y0 = std::max(0, int(outer.y * scale)), y1 = std::min(height - 1, int((outer.y + outer.h) * scale));
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x)
                {
                    const float vx = (static_cast<float>(x) + 0.5f) / scale, vy = (static_cast<float>(y) + 0.5f) / scale;
                    if (vx >= inner.x && vx <= inner.x + inner.w && vy >= inner.y && vy <= inner.y + inner.h)
                        continue;
                    zone.push_back(luminance(x, y));
                }
            if (zone.size() < 8)
                continue;
            std::vector<float> sorted = zone;
            std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
            const float ground = sorted[sorted.size() / 2];
            int loud = 0;
            for (float l : zone)
                loud += std::fabs(l - ground) >= 0.30f ? 1 : 0;
            if (loud >= static_cast<int>(std::ceil(4.0f * scale * scale)))
                issues.push_back({"pixels", quote(texts[t].text) + " " + where(box) + ": " + std::to_string(loud) +
                                                " high-contrast pixels within 8"});
        }
    }
    return issues;
}

} // namespace pe::host
