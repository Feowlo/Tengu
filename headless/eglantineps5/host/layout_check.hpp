// EglantinePS5 - The PC preview's layout check: overlaps and spacing, from the laid-out frame.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reads one frame of the draw list (the shapes it holds and the text boxes it recorded, all in
// the 1920x1080 virtual pixels the screens are laid out in, so the result is the same at 1080p and
// 4K output) and reports what a player would see as cramped or broken:
//
//   overlap      two visible lines of text overlap
//   cut          text left with 8% or more of its alpha is partly covered by a panel drawn
//                over it (a dialog over its screen dimmed too little)
//   outside      text runs past the surface it sits on
//   padding      text closer than 24 to the sides of a row, or 32 to the edges of a panel
//   gap          two lines on one baseline in one surface closer than 32 (a label and its value)
//   row          a row with text in it lower than 64
//   crowded      two lines one over the other in one surface with less than 8 between them (or
//                less than 40% of the smaller one's size)
//   panels       two panels on one layer closer than 24, or overlapping without one inside the other
//   arrow        a highlight on the arrow under a list that goes on
//   close        a highlight less than 8 from the words or the switch of something else, or less than 5
//                round its own
//   bands        a dialog reaching into the header (above 96) or the footer (below 984)
//
// Surfaces are the opaque shapes (alpha 0.85 and more): a panel is at least 360x160, a row at least
// 160 wide and under 160 high. A full-screen shape drawn after text is a scrim: it dims what is
// under it, and text under scrims that leave it less than 25% of its alpha counts as not visible.

#pragma once

#include "pe/gfx/draw_list.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace pe::host
{

struct LayoutIssue
{
    std::string kind;
    std::string detail;
};

namespace layout_detail
{

using gfx::Rect;

inline Rect intersect(const Rect &a, const Rect &b)
{
    const float x0 = std::max(a.x, b.x), y0 = std::max(a.y, b.y);
    const float x1 = std::min(a.x + a.w, b.x + b.w), y1 = std::min(a.y + a.h, b.y + b.h);
    return {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
}
inline bool contains(const Rect &outer, const Rect &inner, float slack = 1.0f)
{
    return inner.x >= outer.x - slack && inner.y >= outer.y - slack &&
           inner.x + inner.w <= outer.x + outer.w + slack && inner.y + inner.h <= outer.y + outer.h + slack;
}
inline std::string quote(const std::string &text)
{
    return "\"" + (text.size() > 40 ? text.substr(0, 37) + "..." : text) + "\"";
}
inline std::string where(const Rect &r)
{
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "[%.0f,%.0f %.0fx%.0f]", r.x, r.y, r.w, r.h);
    return buffer;
}

struct Surface
{
    Rect r;
    std::uint32_t index;
    bool panel;
    bool row;
};

} // namespace layout_detail

// A highlight on a list's arrow (gfx::Noted), unless a scrim lies between them. For frames in motion too.
inline std::vector<std::string> arrow_covered(const gfx::DrawList &list)
{
    std::vector<std::string> found;
    for (const gfx::Note &arrow : list.notes())
        for (const gfx::Note &mark : list.notes())
            if (arrow.what == gfx::Noted::more && mark.what == gfx::Noted::highlight && mark.instance < arrow.instance &&
                layout_detail::intersect(arrow.r, mark.r).w > 0.5f && layout_detail::intersect(arrow.r, mark.r).h > 0.5f)
                found.push_back("the highlight " + layout_detail::where(mark.r) + " on the arrow " + layout_detail::where(arrow.r));
    return found;
}

inline std::vector<LayoutIssue> check_layout(const gfx::DrawList &list)
{
    using namespace layout_detail;
    std::vector<LayoutIssue> issues;
    const auto &instances = list.instances();
    const auto &runs = list.runs();
    const auto &texts = list.text_boxes();
    const std::uint32_t first_text = texts.empty() ? 0xffffffffu : texts.front().instance;

    // ---- the opaque surfaces and the scrims, in drawing order ----
    std::vector<Surface> surfaces;
    std::vector<std::pair<std::uint32_t, float>> scrims; // index, alpha
    for (const gfx::Run &run : runs)
        for (std::uint32_t i = run.first; i < run.first + run.count; ++i)
        {
            const gfx::Instance &in = instances[i];
            const auto shape = static_cast<gfx::Shape>(static_cast<int>(in.params[3]));
            if (shape != gfx::Shape::rounded_rect && shape != gfx::Shape::rounded_rect_h &&
                shape != gfx::Shape::rounded_image && shape != gfx::Shape::image)
                continue;
            Rect r{in.rect[0], in.rect[1], in.rect[2], in.rect[3]};
            if (run.clipped)
                r = intersect(r, run.clip);
            if (r.w <= 0.0f || r.h <= 0.0f)
                continue;
            const float alpha = std::min(in.color_top[3], in.color_bottom[3]);
            const bool full = r.w >= 1900.0f && r.h >= 1060.0f;
            if (full)
            {
                if (i > first_text && alpha >= 0.3f && shape == gfx::Shape::rounded_rect)
                    scrims.push_back({i, alpha});
                continue;
            }
            if (alpha < 0.85f)
                continue;
            const bool panel = r.w >= 360.0f && r.h >= 160.0f;
            const bool row = !panel && r.w >= 160.0f && r.h < 160.0f && r.h >= 24.0f;
            surfaces.push_back({r, i, panel, row});
        }

    // ---- what of each line of text can be seen ----
    struct Seen
    {
        Rect box;
        float alpha;
        bool shown;
        int layer;    // scrims drawn before it
        bool faint;   // seen at all (8% of its alpha or more): enough to read as cut by a panel
    };
    std::vector<Seen> seen(texts.size());
    for (std::size_t t = 0; t < texts.size(); ++t)
    {
        const gfx::TextBox &text = texts[t];
        Rect box = text.box;
        if (text.clipped)
            box = intersect(box, text.clip);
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
        for (const Surface &s : surfaces)
            if (!hidden && s.index >= text.instance && contains(s.r, box, 0.5f))
                hidden = true;
        seen[t] = {box, alpha, !hidden && alpha >= 0.25f, layer, !hidden && alpha >= 0.08f};
    }

    // ---- per line: cut, container, padding, row height ----
    for (std::size_t t = 0; t < texts.size(); ++t)
    {
        if (!seen[t].faint)
            continue;
        const Rect box = seen[t].box;
        for (const Surface &s : surfaces)
            if (s.panel && s.index >= texts[t].instance && intersect(s.r, box).w > 1.0f &&
                intersect(s.r, box).h > 1.0f)
            {
                issues.push_back({"cut", quote(texts[t].text) + " under the panel " + where(s.r)});
                break;
            }
        if (!seen[t].shown)
            continue;
        // The surface it sits on: the last drawn before it under its centre, above the last scrim
        // under it (a scrim leaves the text on the dimmed screen, not on what that screen holds).
        const Surface *on = nullptr;
        const float cx = box.x + box.w * 0.5f, cy = box.y + box.h * 0.5f;
        std::uint32_t floor = 0;
        for (const auto &scrim : scrims)
            if (scrim.first < texts[t].instance)
                floor = scrim.first;
        for (const Surface &s : surfaces)
            if (s.index < texts[t].instance && s.index > floor && cx >= s.r.x && cx <= s.r.x + s.r.w &&
                cy >= s.r.y && cy <= s.r.y + s.r.h)
                on = &s;
        if (on == nullptr || !(on->panel || on->row))
            continue;
        if (!contains(on->r, box, 1.0f))
        {
            issues.push_back({"outside", quote(texts[t].text) + " " + where(box) + " past " + where(on->r)});
            continue;
        }
        const float left = box.x - on->r.x, right = on->r.x + on->r.w - (box.x + box.w);
        const float top = box.y - on->r.y, bottom = on->r.y + on->r.h - (box.y + box.h);
        if (on->row && (left < 23.5f || right < 23.5f))
            issues.push_back({"padding", quote(texts[t].text) + " " + std::to_string(int(std::min(left, right))) +
                                             " from the side of its row " + where(on->r)});
        if (on->panel && (left < 31.5f || right < 31.5f || top < 31.5f || bottom < 31.5f))
            issues.push_back({"padding", quote(texts[t].text) + " " +
                                             std::to_string(int(std::min({left, right, top, bottom}))) +
                                             " from the edge of its panel " + where(on->r)});
        if (on->row && on->r.h < 63.5f)
            issues.push_back({"row", quote(texts[t].text) + " in a row " + std::to_string(int(on->r.h)) +
                                         " high " + where(on->r)});
        // A neighbour on the same baseline in the same surface.
        for (std::size_t u = t + 1; u < texts.size(); ++u)
        {
            if (!seen[u].shown)
                continue;
            const Rect other = seen[u].box;
            if (std::fabs((other.y + other.h) - (box.y + box.h)) > 6.0f)
                continue;
            const float ux = other.x + other.w * 0.5f, uy = other.y + other.h * 0.5f;
            if (!(ux >= on->r.x && ux <= on->r.x + on->r.w && uy >= on->r.y && uy <= on->r.y + on->r.h))
                continue;
            // A button's own letters (L1, R1) and a list's numbers (1, 2) mark the line beside
            // them: they are not a label and its value.
            if (texts[t].text.size() <= 2 || texts[u].text.size() <= 2)
                continue;
            const float gap = std::max(other.x - (box.x + box.w), box.x - (other.x + other.w));
            if (gap >= 0.0f && gap < 31.5f)
                issues.push_back({"gap", quote(texts[t].text) + " and " + quote(texts[u].text) + " " +
                                             std::to_string(int(gap)) + " apart"});
        }
        // A line just under or over it in the same surface.
        for (std::size_t u = t + 1; u < texts.size(); ++u)
        {
            if (!seen[u].shown)
                continue;
            const Rect other = seen[u].box;
            const float ux = other.x + other.w * 0.5f, uy = other.y + other.h * 0.5f;
            if (!(ux >= on->r.x && ux <= on->r.x + on->r.w && uy >= on->r.y && uy <= on->r.y + on->r.h))
                continue;
            if (std::min(box.x + box.w, other.x + other.w) - std::max(box.x, other.x) <= 0.0f)
                continue;
            const float apart = std::max(other.y - (box.y + box.h), box.y - (other.y + other.h));
            const float least = std::max(8.0f, 0.4f * std::min(box.h, other.h) / 0.92f);
            if (apart >= 0.0f && apart < least - 0.5f)
                issues.push_back({"crowded", quote(texts[t].text) + " and " + quote(texts[u].text) + " " +
                                                 std::to_string(int(apart)) + " apart"});
        }
    }

    // ---- overlapping text ----
    for (std::size_t t = 0; t < texts.size(); ++t)
        for (std::size_t u = t + 1; u < texts.size(); ++u)
        {
            if (!seen[t].shown || !seen[u].shown)
                continue;
            const Rect both = intersect(seen[t].box, seen[u].box);
            if (both.w <= 2.0f || both.h <= 3.0f)
                continue;
            // An opaque surface drawn between them over the place they meet hides the first.
            bool between = false;
            for (const Surface &s : surfaces)
                if (s.index >= texts[t].instance && s.index < texts[u].instance && contains(s.r, both, 0.5f))
                    between = true;
            if (!between)
                issues.push_back({"overlap", quote(texts[t].text) + " " + where(seen[t].box) + " and " +
                                                 quote(texts[u].text) + " " + where(seen[u].box)});
        }

    // ---- panels: room between them, and dialogs clear of the header and footer ----
    const auto layer_of = [&](std::uint32_t index)
    {
        int layer = 0;
        for (const auto &scrim : scrims)
            layer += scrim.first < index ? 1 : 0;
        return layer;
    };
    for (std::size_t a = 0; a < surfaces.size(); ++a)
    {
        if (!surfaces[a].panel)
            continue;
        const Rect ra = surfaces[a].r;
        const int la = layer_of(surfaces[a].index);
        if (la > 0 && (ra.y < 96.0f || ra.y + ra.h > 984.0f))
            issues.push_back({"bands", "dialog " + where(ra) + " reaches into the header or footer"});
        for (std::size_t b = a + 1; b < surfaces.size(); ++b)
        {
            if (!surfaces[b].panel || layer_of(surfaces[b].index) != la)
                continue;
            const Rect rb = surfaces[b].r;
            if (contains(ra, rb) || contains(rb, ra))
                continue;
            const Rect both = intersect(ra, rb);
            if (both.w > 0.5f && both.h > 0.5f)
            {
                issues.push_back({"panels", where(ra) + " and " + where(rb) + " overlap"});
                continue;
            }
            const float gap_x = std::max(rb.x - (ra.x + ra.w), ra.x - (rb.x + rb.w));
            const float gap_y = std::max(rb.y - (ra.y + ra.h), ra.y - (rb.y + rb.h));
            const bool side_by_side = gap_x >= 0.0f && gap_y < 0.0f;
            const bool stacked = gap_y >= 0.0f && gap_x < 0.0f;
            if ((side_by_side && gap_x < 23.5f) || (stacked && gap_y < 23.5f))
                issues.push_back({"panels", where(ra) + " and " + where(rb) + " " +
                                                std::to_string(int(side_by_side ? gap_x : gap_y)) + " apart"});
        }
    }
    // ---- a highlight and what stands over and under it ----
    for (const gfx::Note &mark : list.notes())
    {
        if (mark.what != gfx::Noted::highlight)
            continue;
        const auto close = [&](const Rect &box, const std::string &name)
        {
            if (intersect({box.x, mark.r.y, box.w, 1.0f}, mark.r).w < 2.0f)
                return;
            const float over = mark.r.y - (box.y + box.h), under = box.y - (mark.r.y + mark.r.h);
            const float middle = box.y + box.h * 0.5f;
            const bool own = middle > mark.r.y && middle < mark.r.y + mark.r.h;
            const float room = own ? std::min(box.y - mark.r.y, mark.r.y + mark.r.h - (box.y + box.h)) : std::max(over, under);
            // (A tag on a card's edge has a ground of its own over the highlight.)
            for (const Surface &s : surfaces)
                if (s.index >= mark.instance && s.r.h < 60.0f && contains(s.r, box, 1.0f))
                    return;
            if (room < (own ? 4.5f : 7.5f))
                issues.push_back({"close", name + " " + where(box) + " " + std::to_string(int(std::floor(room))) +
                                               (own ? " inside" : " from") + " the highlight " + where(mark.r)});
        };
        for (std::size_t t = 0; t < texts.size(); ++t)
            if (seen[t].shown && layer_of(texts[t].instance) == layer_of(mark.instance))
                close(seen[t].box, quote(texts[t].text));
        for (const gfx::Note &other : list.notes())
            if (other.what == gfx::Noted::control && layer_of(other.instance) == layer_of(mark.instance))
                close(other.r, "a switch");
    }
    for (std::string &issue : arrow_covered(list))
        issues.push_back({"arrow", std::move(issue)});
    return issues;
}

} // namespace pe::host
