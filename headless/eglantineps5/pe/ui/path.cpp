// EglantinePS5 - An outline of straight and curved parts.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/path.hpp"

#include <algorithm>
#include <cmath>

namespace pe::ui::shaped
{

Path &Path::to(float x, float y)
{
    if (points_.empty() || std::fabs(points_.back().x - x) + std::fabs(points_.back().y - y) > 0.01f)
        points_.push_back({x, y});
    return *this;
}

Path &Path::quad(float cx, float cy, float x, float y, int parts)
{
    const Point from = points_.back();
    for (int i = 1; i <= parts; ++i)
    {
        const float t = static_cast<float>(i) / static_cast<float>(parts), s = 1.0f - t;
        to(s * s * from.x + 2.0f * s * t * cx + t * t * x, s * s * from.y + 2.0f * s * t * cy + t * t * y);
    }
    return *this;
}

Path &Path::cubic(float ax, float ay, float bx, float by, float x, float y, int parts)
{
    const Point from = points_.back();
    for (int i = 1; i <= parts; ++i)
    {
        const float t = static_cast<float>(i) / static_cast<float>(parts), s = 1.0f - t;
        const float a = s * s * s, b = 3.0f * s * s * t, c = 3.0f * s * t * t, d = t * t * t;
        to(a * from.x + b * ax + c * bx + d * x, a * from.y + b * ay + c * by + d * y);
    }
    return *this;
}

Path &Path::narrow(float about, float share)
{
    for (Point &p : points_)
        p.x = about + (p.x - about) * share;
    return *this;
}

void Path::fill(gfx::DrawList &list, gfx::Color colour, float out) const
{
    std::vector<Point> p = points_;
    while (p.size() > 1 && std::fabs(p.front().x - p.back().x) + std::fabs(p.front().y - p.back().y) < 0.01f)
        p.pop_back();
    const std::size_t n = p.size();
    if (n < 3)
        return;
    if (out != 0.0f)
    {
        float area = 0.0f;
        for (std::size_t i = 0; i < n; ++i)
            area += p[i].x * p[(i + 1) % n].y - p[(i + 1) % n].x * p[i].y;
        const float by = area >= 0.0f ? out : -out;
        std::vector<Point> larger;
        for (std::size_t i = 0; i < n; ++i)
        {
            const Point &a = p[(i + n - 1) % n], &b = p[i], &c = p[(i + 1) % n];
            const float la = std::max(1e-3f, std::hypot(b.x - a.x, b.y - a.y)), lc = std::max(1e-3f, std::hypot(c.x - b.x, c.y - b.y));
            const Point m{(b.y - a.y) / la, -(b.x - a.x) / la}, k{(c.y - b.y) / lc, -(c.x - b.x) / lc};
            const float open = 1.0f + m.x * k.x + m.y * k.y; // (a sharp corner goes three times as far at most)
            const float far = by / std::max(open, 0.22f);
            larger.push_back({b.x + (m.x + k.x) * far, b.y + (m.y + k.y) * far});
        }
        p = std::move(larger);
    }
    list.polygon(p, colour);
}

void Path::line(gfx::DrawList &list, float width, gfx::Color colour, bool closed) const
{
    const std::size_t n = points_.size();
    for (std::size_t i = 0; i + 1 < n + (closed ? 1 : 0); ++i)
    {
        const Point &a = points_[i], &b = points_[(i + 1) % n];
        list.line(a.x, a.y, b.x, b.y, width, colour);
    }
}

} // namespace pe::ui::shaped
