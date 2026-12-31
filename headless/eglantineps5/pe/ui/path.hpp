// EglantinePS5 - An outline of straight and curved parts, for the shapes of the characters' looks.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/gfx/draw_list.hpp"

#include <vector>

namespace pe::ui::shaped
{

using gfx::Point;

// Curves become a few straight lines. A path starts with to(); what is drawn is one outline that does not cross itself.
class Path
{
  public:
    Path &to(float x, float y);
    Path &quad(float cx, float cy, float x, float y, int parts = 8);
    Path &cubic(float ax, float ay, float bx, float by, float x, float y, int parts = 12);

    void fill(gfx::DrawList &list, gfx::Color colour, float out = 0.0f) const; // `out` px larger all round
    void line(gfx::DrawList &list, float width, gfx::Color colour, bool closed = false) const; // along it, with round ends
    // Drawn narrower about x: 1 whole, 0 a line.
    Path &narrow(float about, float share);

    const std::vector<Point> &points() const
    {
        return points_;
    }

  private:
    std::vector<Point> points_;
};

} // namespace pe::ui::shaped
