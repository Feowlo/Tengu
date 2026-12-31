// SPDX-License-Identifier: GPL-3.0-or-later
// Drawing into a picture in memory, for the cards over a running game (achievement_card.hpp, user_page.hpp).
#pragma once
#include "pe/gfx/font.hpp"
#include "pe/gfx/image.hpp"
#include "pe/ui/achievement_card.hpp"
#include "pe/ui/theme.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace pe::ui
{

// Paints into premultiplied floats, edges smoothed over one pixel. Coordinates are the card's at 1080p.
struct CardPaint
{
    int width, height;
    float scale;
    std::vector<gfx::Color> pixels;

    CardPaint(int w, int h, float by)
        : width(w), height(h), scale(by), pixels(static_cast<std::size_t>(w * h), gfx::Color{0.0f, 0.0f, 0.0f, 0.0f})
    {
    }
    void put(int x, int y, gfx::Color color, float cover)
    {
        const float a = color.a * std::clamp(cover, 0.0f, 1.0f);
        if (a <= 0.0f || x < 0 || y < 0 || x >= width || y >= height)
            return;
        gfx::Color &to = pixels[static_cast<std::size_t>(y * width + x)];
        to = {color.r * a + to.r * (1 - a), color.g * a + to.g * (1 - a), color.b * a + to.b * (1 - a),
              a + to.a * (1 - a)};
    }
    // Every pixel in the box, covered by how far inside the shape it is (distance: negative inside, in pixels).
    template <class Distance> void fill(float x0, float y0, float x1, float y1, gfx::Color color, Distance distance)
    {
        for (int y = std::max(0, static_cast<int>(y0) - 1); y <= std::min(height - 1, static_cast<int>(y1) + 1); ++y)
            for (int x = std::max(0, static_cast<int>(x0) - 1); x <= std::min(width - 1, static_cast<int>(x1) + 1); ++x)
                put(x, y, color, 0.5f - distance(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f));
    }
    void rounded_rect(const gfx::Rect &r, float radius, gfx::Color color)
    {
        const float w = r.w * scale * 0.5f, h = r.h * scale * 0.5f;
        const float cx = r.x * scale + w, cy = r.y * scale + h;
        const float round = std::min({radius * scale, w, h});
        fill(cx - w, cy - h, cx + w, cy + h, color, [=](float x, float y) {
            const float dx = std::fabs(x - cx) - w + round, dy = std::fabs(y - cy) - h + round;
            return std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f) - round;
        });
    }
    void circle(float cx, float cy, float radius, gfx::Color color)
    {
        const float x0 = cx * scale, y0 = cy * scale, r = radius * scale;
        fill(x0 - r, y0 - r, x0 + r, y0 + r, color, [=](float x, float y) { return std::hypot(x - x0, y - y0) - r; });
    }
    void ring(float cx, float cy, float radius, float thickness, gfx::Color color)
    {
        const float x0 = cx * scale, y0 = cy * scale, r = radius * scale, t = thickness * scale;
        fill(x0 - r, y0 - r, x0 + r, y0 + r, color, [=](float x, float y) {
            return std::fabs(std::hypot(x - x0, y - y0) - (r - t * 0.5f)) - t * 0.5f;
        });
    }
    void line(float x1, float y1, float x2, float y2, float thickness, gfx::Color color)
    {
        const float ax = x1 * scale, ay = y1 * scale, bx = x2 * scale - ax, by = y2 * scale - ay,
                    half = thickness * scale * 0.5f;
        fill(std::min(ax, ax + bx) - half, std::min(ay, ay + by) - half, std::max(ax, ax + bx) + half,
             std::max(ay, ay + by) + half, color, [=](float x, float y) {
                 const float t = std::clamp(((x - ax) * bx + (y - ay) * by) / std::max(bx * bx + by * by, 1e-6f),
                                            0.0f, 1.0f);
                 return std::hypot(x - ax - bx * t, y - ay - by * t) - half;
             });
    }
    // One line of text from the font's distance field, as the launcher's shader reads it.
    void text(const gfx::Font &font, const std::string &value, float x, float baseline, float size, gfx::Color color)
    {
        std::vector<gfx::GlyphQuad> quads;
        font.layout(value, x * scale, baseline * scale, size * scale, gfx::Align::left, quads);
        const int aw = font.atlas_width(), ah = font.atlas_height();
        const std::vector<std::uint8_t> &atlas = font.atlas();
        const float range = font.sdf_range(size * scale);
        const auto sample = [&](float u, float v) {
            const float px = std::clamp(u * static_cast<float>(aw) - 0.5f, 0.0f, static_cast<float>(aw - 1));
            const float py = std::clamp(v * static_cast<float>(ah) - 0.5f, 0.0f, static_cast<float>(ah - 1));
            const int x0 = static_cast<int>(px), y0 = static_cast<int>(py);
            const int x1 = std::min(x0 + 1, aw - 1), y1 = std::min(y0 + 1, ah - 1);
            const float fx = px - static_cast<float>(x0), fy = py - static_cast<float>(y0);
            const auto at = [&](int i, int j) {
                return static_cast<float>(atlas[static_cast<std::size_t>(j * aw + i)]) / 255.0f;
            };
            return (at(x0, y0) * (1 - fx) + at(x1, y0) * fx) * (1 - fy) +
                   (at(x0, y1) * (1 - fx) + at(x1, y1) * fx) * fy;
        };
        for (const gfx::GlyphQuad &q : quads)
            for (int py = static_cast<int>(std::floor(q.y0)); py < static_cast<int>(std::ceil(q.y1)); ++py)
                for (int px = static_cast<int>(std::floor(q.x0)); px < static_cast<int>(std::ceil(q.x1)); ++px)
                {
                    const float fx = (static_cast<float>(px) + 0.5f - q.x0) / (q.x1 - q.x0);
                    const float fy = (static_cast<float>(py) + 0.5f - q.y0) / (q.y1 - q.y0);
                    if (fx < 0 || fx > 1 || fy < 0 || fy > 1)
                        continue;
                    const float field = sample(q.u0 + (q.u1 - q.u0) * fx, q.v0 + (q.v1 - q.v0) * fy);
                    put(px, py, color, (field - 0.5f) * 2.0f * range + 0.5f);
                }
    }
    // A picture filling a square with round corners, its edges smoothed; larger ones are averaged down.
    void picture(const gfx::Image &from, float x, float y, float side, float radius, float alpha = 1.0f)
    {
        const float px = side * scale;
        const gfx::Image fitted = gfx::fill_resize(from, std::max(1, static_cast<int>(std::lround(px))), std::max(1, static_cast<int>(std::lround(px))));
        const float half = px * 0.5f, cx = x * scale + half, cy = y * scale + half, round = std::min(radius * scale, half);
        for (int j = 0; j < fitted.height; ++j)
            for (int i = 0; i < fitted.width; ++i)
            {
                const std::uint8_t *at = &fitted.rgba[static_cast<std::size_t>(j * fitted.width + i) * 4];
                const int ix = static_cast<int>(std::lround(x * scale)) + i, iy = static_cast<int>(std::lround(y * scale)) + j;
                const float dx = std::fabs(static_cast<float>(ix) + 0.5f - cx) - half + round, dy = std::fabs(static_cast<float>(iy) + 0.5f - cy) - half + round;
                const float d = std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f) - round;
                put(ix, iy, {static_cast<float>(at[0]) / 255.0f, static_cast<float>(at[1]) / 255.0f, static_cast<float>(at[2]) / 255.0f, static_cast<float>(at[3]) / 255.0f * alpha}, 0.5f - d);
            }
    }
    CardImage image() const
    {
        CardImage out;
        out.width = static_cast<std::uint32_t>(width);
        out.height = static_cast<std::uint32_t>(height);
        out.pixels.reserve(pixels.size());
        for (const gfx::Color &c : pixels)
        {
            if (c.a <= 0.0f)
            {
                out.pixels.push_back(0);
                continue;
            }
            const float a = c.a, undo = a > 0.0f ? 1.0f / a : 0.0f;
            const auto byte = [](float v) {
                return static_cast<std::uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
            };
            out.pixels.push_back(byte(c.r * undo) | byte(c.g * undo) << 8 | byte(c.b * undo) << 16 | byte(a) << 24);
        }
        return out;
    }
};

} // namespace pe::ui
