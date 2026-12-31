// EglantinePS5 - The heap of trophies on the ground: each is let down until it touches, where it lies lowest.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/carry_heap.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <utility>

namespace pe::gfx
{

namespace
{

using Turn = std::array<std::array<float, 3>, 3>; // rows
using Vec = std::array<float, 3>;

constexpr float kDegree = 3.14159265f / 180.0f;
constexpr float kCell = 0.0066f;   // of the floor, for a trophy of size 1
constexpr float kNothing = 9.0f;   // higher than anything
constexpr int kStep = 3;           // cells between the places that are tried
constexpr Vec kViewer{-0.375f, -0.927f, 0.03f};

Turn times(const Turn &a, const Turn &b)
{
    Turn out{};
    for (std::size_t i = 0; i < 3; ++i)
        for (std::size_t j = 0; j < 3; ++j)
            for (std::size_t k = 0; k < 3; ++k)
                out[i][j] += a[i][k] * b[k][j];
    return out;
}
Turn turned(float yaw, float forward, float side)
{
    const float a = yaw * kDegree, b = -forward * kDegree, c = side * kDegree;
    const Turn z{{{std::cos(a), -std::sin(a), 0}, {std::sin(a), std::cos(a), 0}, {0, 0, 1}}};
    const Turn x{{{1, 0, 0}, {0, std::cos(b), -std::sin(b)}, {0, std::sin(b), std::cos(b)}}};
    const Turn y{{{std::cos(c), 0, std::sin(c)}, {0, 1, 0}, {-std::sin(c), 0, std::cos(c)}}};
    return times(times(z, x), y);
}

// A trophy in one lean, seen from above: its lowest and highest point in every cell it covers, the lowest first.
struct Lean
{
    struct Cell
    {
        int x, y;
        float low, high;
    };
    std::vector<Cell> cells;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0; // from..to of them
    Turn turn{};
    // The same on the floor in use, in its size: how far each cell is from the first one's place in the floor's lists.
    std::vector<std::int32_t> at;
    std::vector<float> low, high;
    float top = 0.0f, middle_x = 0.0f, middle_y = 0.0f; // (the middle in cells)
    float dislike = 0.0f;
};

// Points all over a trophy, about 4 mm apart (a cell is 6.6, and one more is added all round).
std::vector<Vec> all_over(const CarryFile::Trophy &trophy)
{
    std::vector<Vec> out;
    const auto at = [&](std::uint16_t i) -> Vec
    {
        const std::array<float, 3> &p = trophy.points[i].place;
        return {p[0], -p[2], p[1]};
    };
    for (std::size_t t = 0; t + 2 < trophy.order.size(); t += 3)
    {
        const Vec a = at(trophy.order[t]), b = at(trophy.order[t + 1]), c = at(trophy.order[t + 2]);
        float longest = 0.0f;
        for (const auto &[p, q] : {std::pair{a, b}, std::pair{b, c}, std::pair{c, a}})
            longest = std::max(longest, std::hypot(p[0] - q[0], p[1] - q[1], p[2] - q[2]));
        const int n = std::max(1, static_cast<int>(std::ceil(longest / 0.004f)));
        for (int i = 0; i <= n; ++i)
            for (int j = 0; i + j <= n; ++j)
            {
                const float u = static_cast<float>(i) / static_cast<float>(n), v = static_cast<float>(j) / static_cast<float>(n);
                Vec p{};
                for (std::size_t k = 0; k < 3; ++k)
                    p[k] = a[k] + (b[k] - a[k]) * u + (c[k] - a[k]) * v;
                out.push_back(p);
            }
    }
    return out;
}

Lean lean(const std::vector<Vec> &points, float height, const Turn &turn, float dislike)
{
    Lean out;
    out.turn = turn;
    out.dislike = dislike;
    std::vector<Vec> p(points.size());
    int x0 = 1 << 20, y0 = 1 << 20, x1 = -(1 << 20), y1 = -(1 << 20);
    const auto cell = [](float v) { return static_cast<int>(std::floor(v / kCell + 0.5f)); };
    for (std::size_t i = 0; i < points.size(); ++i)
    {
        for (std::size_t k = 0; k < 3; ++k)
            p[i][k] = turn[k][0] * points[i][0] + turn[k][1] * points[i][1] + turn[k][2] * points[i][2];
        x0 = std::min(x0, cell(p[i][0]) - 1);
        y0 = std::min(y0, cell(p[i][1]) - 1);
        x1 = std::max(x1, cell(p[i][0]) + 1);
        y1 = std::max(y1, cell(p[i][1]) + 1);
    }
    const int wide = x1 - x0 + 1, deep = y1 - y0 + 1;
    const std::size_t all = static_cast<std::size_t>(wide) * static_cast<std::size_t>(deep);
    std::vector<float> low(all, kNothing), high(all, -kNothing);
    for (const Vec &q : p) // one cell more all round: a little air between neighbours
        for (const auto &[dx, dy] : {std::pair{0, 0}, std::pair{1, 0}, std::pair{-1, 0}, std::pair{0, 1}, std::pair{0, -1}})
        {
            const std::size_t at = static_cast<std::size_t>((cell(q[0]) + dx - x0) * deep + cell(q[1]) + dy - y0);
            low[at] = std::min(low[at], q[2]);
            high[at] = std::max(high[at], q[2]);
        }
    for (int x = 0; x < wide; ++x)
        for (int y = 0; y < deep; ++y)
        {
            const std::size_t at = static_cast<std::size_t>(x * deep + y);
            if (low[at] >= kNothing)
                continue;
            out.cells.push_back({x + x0, y + y0, low[at] - 0.0012f, high[at] + 0.0012f});
            out.top = std::max(out.top, high[at] + 0.0012f);
        }
    std::sort(out.cells.begin(), out.cells.end(),
              [](const Lean::Cell &a, const Lean::Cell &b) { return std::pair{a.low, std::pair{a.x, a.y}} < std::pair{b.low, std::pair{b.x, b.y}}; });
    out.x0 = x0, out.y0 = y0, out.x1 = x1, out.y1 = y1;
    out.middle_x = turn[0][2] * height * 0.42f / kCell;
    out.middle_y = turn[1][2] * height * 0.42f / kCell;
    return out;
}

// The sixteen ways each level may lie.
std::vector<Lean> leans(const CarryFile::Trophy &trophy, int level)
{
    struct Way
    {
        float forward, side, dislike;
    };
    constexpr Way kWays[16] = {{0, 0, 0},           {12, 0, .004f},      {-12, 0, .006f},     {0, 18, .008f},    {0, -18, .008f},   {14, 34, .016f},
                               {14, -34, .016f},    {-10, 28, .018f},    {-10, -28, .018f},   {20, 0, .010f},    {28, 14, .018f},   {28, -14, .018f},
                               {-62, 20, .030f},    {-62, -20, .030f},   {8, 80, .030f},      {8, -80, .030f}};
    const std::vector<Vec> points = all_over(trophy);
    float height = 0.0f;
    for (const Vec &p : points)
        height = std::max(height, p[2]);
    std::vector<Lean> out;
    for (int i = 0; i < 16; ++i)
    {
        const Way &way = kWays[i];
        const Turn turn = turned(-22.0f + static_cast<float>((i * 37 + (level + 1) * 53) % 41 - 20), way.forward, way.side);
        // (No base plate looks at the viewer.)
        const float plate = -(turn[0][2] * kViewer[0] + turn[1][2] * kViewer[1] + turn[2][2] * kViewer[2]);
        out.push_back(lean(points, height, turn, way.dislike + 0.9f * std::max(0.0f, plate - 0.15f)));
    }
    return out;
}

// The floor in cells of the trophies' size: how high it is by now, how high a piece may be, and where one may lie.
struct Ground
{
    float x = 0.0f, y = 0.0f, cell = 0.0f;
    int wide = 0, deep = 0;
    std::vector<float> height, most, wish;    // so far; never above; the outline it should fill
    std::vector<float> over;                  // but on what is there from here on (her arms); kNothing: nowhere
    float cx = 0.0f, cy = 0.0f;               // its middle
    std::vector<std::uint8_t> middle;         // where a trophy's middle may be (no part of it: where it is as high as kNothing)

    std::size_t at(int i, int j) const
    {
        return static_cast<std::size_t>(i) * static_cast<std::size_t>(deep) + static_cast<std::size_t>(j);
    }
};

struct Found
{
    float cost = kNothing, z = 0.0f;
    int x = -1, y = -1;
    const Lean *lean = nullptr;
};

// The best place of one lean, if it is better than what was found. `some`: only in one place of nine, for a first good
// one: whatever cannot be better is then left after a look at a few cells.
void look(const Ground &g, const Lean &lean, float size, int seed, bool quarters, bool some, Found &found)
{
    const int step_of = some ? kStep * 3 : kStep;
    const float step = -0.026f / kCell; // (how far from its middle it must be held on every side)
    for (int a = seed % kStep; a < g.wide; a += step_of)
        for (int b = (seed / 7) % kStep; b < g.deep; b += step_of)
        {
            const int ca = static_cast<int>(static_cast<float>(a) + lean.middle_x), cb = static_cast<int>(static_cast<float>(b) + lean.middle_y);
            if (ca < 0 || cb < 0 || ca >= g.wide || cb >= g.deep || g.middle[g.at(ca, cb)] == 0)
                continue;
            if (quarters)
            {
                const int quarter = (g.x + static_cast<float>(ca) * g.cell > g.cx ? 2 : 0) + (g.y + static_cast<float>(cb) * g.cell > g.cy ? 1 : 0);
                if (quarter != (seed + seed / 4 + seed / 16) % 4)
                    continue;
            }
            if (a + lean.x0 < 0 || b + lean.y0 < 0 || a + lean.x1 >= g.wide || b + lean.y1 >= g.deep)
                continue;
            const float over = lean.top * size - g.wish[g.at(ca, cb)] + lean.dislike;
            const float *const height = g.height.data() + g.at(a, b);
            float z = -kNothing;
            const std::size_t cells = lean.at.size();
            for (std::size_t first = 0; first < cells && z + over <= found.cost; first += 16)
                for (std::size_t c = first; c < std::min(first + 16, cells); ++c)
                    z = std::max(z, height[lean.at[c]] - lean.low[c]);
            bool fits = z + over <= found.cost;
            // Not through her arm: under it, or on it.
            for (int round = 0; round < 4 && fits; ++round)
            {
                float up = z;
                const float *const most = g.most.data() + g.at(a, b), *const on = g.over.data() + g.at(a, b);
                for (std::size_t c = 0; c < cells; ++c)
                    if (z + lean.high[c] > most[lean.at[c]] && z + lean.low[c] < on[lean.at[c]])
                        up = std::max(up, on[lean.at[c]] - lean.low[c]);
                fits = up < 5.0f && up + over <= found.cost;
                if (up <= z)
                    break;
                z = up;
            }
            if (!fits)
                continue;
            float air = 0.0f, x0 = 99.0f, x1 = -99.0f, y0 = 99.0f, y1 = -99.0f;
            for (const Lean::Cell &c : lean.cells)
            {
                const std::size_t at = g.at(a + c.x, b + c.y);
                const float low = z + c.low * size, gap = low - (g.over[at] <= low ? std::max(g.height[at], g.over[at]) : g.height[at]);
                air += std::min(gap, 0.09f);
                if (gap < 0.009f * size + 0.003f)
                {
                    const float x = static_cast<float>(c.x) - lean.middle_x, y = static_cast<float>(c.y) - lean.middle_y;
                    x0 = std::min(x0, x);
                    x1 = std::max(x1, x);
                    y0 = std::min(y0, y);
                    y1 = std::max(y1, y);
                }
            }
            const int loose = (x0 > step ? 1 : 0) + (x1 < -step ? 1 : 0) + (y0 > step ? 1 : 0) + (y1 < -step ? 1 : 0);
            const float cost = z + over + 1.4f * air / static_cast<float>(lean.cells.size()) + 0.12f * static_cast<float>(loose) +
                               static_cast<float>((static_cast<long>(a) * 7919 + static_cast<long>(b) * 104729 + static_cast<long>(seed) * 31) % 97) * 0.00006f;
            if (cost < found.cost)
                found = {cost, z, a, b, &lean};
        }
}

Placed placed(int level, const Turn &turn, float size, const Vec &at)
{
    Placed out;
    out.level = level;
    // Columns; from z up to y up on both sides: (x, y, z) here is (x, z, -y) there.
    const Vec axes[3] = {{turn[0][0], turn[1][0], turn[2][0]}, {turn[0][2], turn[1][2], turn[2][2]}, {-turn[0][1], -turn[1][1], -turn[2][1]}};
    for (std::size_t i = 0; i < 3; ++i)
    {
        out.matrix[i * 4] = axes[i][0] * size;
        out.matrix[i * 4 + 1] = axes[i][2] * size;
        out.matrix[i * 4 + 2] = -axes[i][1] * size;
    }
    out.matrix[12] = at[0];
    out.matrix[13] = at[2];
    out.matrix[14] = -at[1];
    out.matrix[15] = 1.0f;
    return out;
}

// The floor with her on it. `wider`: how often the outline has grown because her legs took the room.
Ground ground(const CarryFile &carry, const CarryFile::State &state, const HeapWish &wish, float volume, int wider)
{
    const CarryFile::Floor &floor = state.floor;
    Ground g;
    g.x = floor.x;
    g.y = floor.y;
    g.cell = kCell * wish.size;
    g.wide = static_cast<int>(static_cast<float>(floor.wide) * floor.cell / g.cell);
    g.deep = static_cast<int>(static_cast<float>(floor.deep) * floor.cell / g.cell);
    const std::size_t all = static_cast<std::size_t>(g.wide) * static_cast<std::size_t>(g.deep);
    g.height.assign(all, 0.0f);
    g.most.assign(all, kNothing);
    g.over.assign(all, kNothing);
    g.wish.assign(all, 0.0f);
    g.middle.assign(all, 0);
    std::size_t legs = 0;
    std::vector<std::uint8_t> leg(all, 0);
    for (int i = 0; i < g.wide; ++i)
        for (int j = 0; j < g.deep; ++j)
        {
            // (Every cell of the file's floor that this one touches.)
            const float x = static_cast<float>(i) * g.cell / floor.cell, y = static_cast<float>(j) * g.cell / floor.cell, half = 0.5f * g.cell / floor.cell;
            const std::size_t at = g.at(i, j);
            for (int a = std::max(0, static_cast<int>(x - half + 0.5f)); a <= std::min(floor.wide - 1, static_cast<int>(x + half)); ++a)
                for (int b = std::max(0, static_cast<int>(y - half + 0.5f)); b <= std::min(floor.deep - 1, static_cast<int>(y + half)); ++b)
                {
                    const std::size_t from = static_cast<std::size_t>(a) * static_cast<std::size_t>(floor.deep) + static_cast<std::size_t>(b);
                    g.height[at] = std::max(g.height[at], static_cast<float>(floor.shoe[from]) * CarryFile::Floor::kShoe);
                    leg[at] = leg[at] | floor.leg[from];
                    if (floor.low[from] != 0)
                        g.most[at] = std::min(g.most[at], static_cast<float>(floor.low[from]) * CarryFile::Floor::kLow);
                }
            legs += leg[at];
        }
    for (const Placed &piece : wish.held) // (what she holds may hang a little over its edge)
        for (const CarryFile::Trophy::Point &p : carry.trophies[static_cast<std::size_t>(piece.level)].points)
        {
            const auto &m = piece.matrix;
            const auto part = [&](std::size_t k) { return m[k] * p.place[0] + m[4 + k] * p.place[1] + m[8 + k] * p.place[2] + m[12 + k]; };
            const int i = static_cast<int>((part(0) - g.x) / g.cell + 0.5f), j = static_cast<int>((-part(2) - g.y) / g.cell + 0.5f);
            for (int a = std::max(0, i - 1); a <= std::min(g.wide - 1, i + 1); ++a)
                for (int b = std::max(0, j - 1); b <= std::min(g.deep - 1, j + 1); ++b)
                    g.most[g.at(a, b)] = std::min(g.most[g.at(a, b)], part(1) - 0.002f);
        }
    const float more = static_cast<float>(wider), room = static_cast<float>(wish.room);
    const bool kneels = state.kind == CarryFile::State::Kind::kneels;
    const float cx = g.cx = kneels ? 0.09f : -0.01f, cy = g.cy = kneels ? -0.10f : -0.09f;
    const float rx = std::min(0.35f + 0.0008f * room, 0.50f) * (1.0f + 0.02f * more), ry = rx * (0.82f + 0.08f * more);
    const float area = std::max(0.365f * 3.14159265f * rx * ry - static_cast<float>(legs) * g.cell * g.cell * 0.8f, 0.05f);
    const float tall = std::clamp(volume / area, 0.10f, 0.95f * rx);
    for (int i = 0; i < g.wide; ++i)
        for (int j = 0; j < g.deep; ++j)
        {
            const std::size_t at = g.at(i, j);
            const float x = g.x + static_cast<float>(i) * g.cell, y = g.y + static_cast<float>(j) * g.cell;
            const float r = std::hypot((x - cx) / rx, (y - cy) / ry);
            g.wish[at] = tall * (1.02f - std::pow(r, 1.15f)) - 0.35f * std::clamp(y - cy - 0.12f, 0.0f, 1.0f);
            g.most[at] = std::min(g.most[at], g.wish[at] + (kneels ? 0.12f : 0.24f) + 0.03f * more);
            // The lower legs of one who kneels stay in sight at the left.
            if (kneels && x * 0.927f - y * 0.375f < state.knee[0] * 0.927f - state.knee[1] * 0.375f - 0.03f &&
                x * 0.375f + y * 0.927f < state.knee[0] * 0.375f + state.knee[1] * 0.927f + 0.30f)
                g.most[at] = std::min(g.most[at], 0.115f);
            if (leg[at] != 0)
                g.most[at] = -1.0f;
            g.middle[at] = r < 0.92f && leg[at] == 0 ? 1 : 0;
            if (r >= 1.25f)
                g.height[at] = kNothing;
        }
    return g;
}

// The whole heap she is buried in, with her arms in it. The outline first: how wide, deep and high.
struct Grave
{
    float rx, ry, tall, lift;
    std::array<float, 3> inside; // the dome's
};
Grave grave_of(const HeapWish &wish, float volume)
{
    Grave out{};
    if (wish.whole_game)
    {
        const float q = std::pow(static_cast<float>(wish.room) * wish.size * wish.size * wish.size / 40.0f, 0.25f);
        out = {0.40f * q, 0.34f * q, 0.44f * q, 0.0f, {0.02f, 0.02f, 0.02f}};
    }
    else
    {
        const float a = std::cbrt(volume / 0.085f);
        out.rx = std::min(0.47f * std::pow(a, 0.9f), 0.515f);
        out.ry = std::min(0.42f * a, 0.62f);
        out.tall = (volume + 0.03f) / (0.365f * 3.14159265f * out.rx * out.ry);
        out.inside = {0.36f * out.rx, 0.36f * out.ry, 0.45f * out.tall};
    }
    // (In a high heap her arms go up by less than it does: else the ends of her sleeves come out.)
    out.lift = (out.tall - 0.52f) * (out.tall > 0.52f ? 0.68f : 0.9f);
    return out;
}

constexpr float kDomeX = 0.08f, kDomeY = 0.05f;

Ground grave_ground(const CarryFile::State &state, const HeapWish &wish, const Grave &grave, float lift)
{
    const CarryFile::Floor &floor = state.floor;
    Ground g;
    g.cx = 0.06f;
    g.cy = -0.03f;
    g.x = g.cx - grave.rx * 1.25f;
    g.y = g.cy - grave.ry * 1.30f;
    g.cell = kCell * wish.size;
    g.wide = static_cast<int>(std::ceil(grave.rx * 2.5f / g.cell));
    g.deep = static_cast<int>(std::ceil(grave.ry * 2.55f / g.cell));
    const std::size_t all = static_cast<std::size_t>(g.wide) * static_cast<std::size_t>(g.deep);
    g.height.assign(all, 0.0f);
    g.most.assign(all, kNothing);
    g.over.assign(all, -kNothing);
    g.wish.assign(all, 0.0f);
    g.middle.assign(all, 0);
    // The middles of her hands: nothing beside or behind what they hold up.
    const float hand = state.load[1] + lift;
    for (int i = 0; i < g.wide; ++i)
        for (int j = 0; j < g.deep; ++j)
        {
            const std::size_t at = g.at(i, j);
            const float x = g.x + static_cast<float>(i) * g.cell, y = g.y + static_cast<float>(j) * g.cell;
            const float dome = std::hypot((x - kDomeX) / grave.inside[0], (y - kDomeY) / grave.inside[1]);
            if (dome < 1.0f)
                g.height[at] = grave.inside[2] * std::sqrt(1.0f - dome * dome);
            const int a = static_cast<int>((x - floor.x) / floor.cell + 0.5f), b = static_cast<int>((y - floor.y) / floor.cell + 0.5f);
            if (a > 0 && b > 0 && a < floor.wide - 1 && b < floor.deep - 1)
                for (const auto &[da, db] : {std::pair{0, 0}, std::pair{1, 0}, std::pair{-1, 0}, std::pair{0, 1}, std::pair{0, -1}})
                {
                    const std::size_t from = static_cast<std::size_t>(a + da) * static_cast<std::size_t>(floor.deep) + static_cast<std::size_t>(b + db);
                    if (floor.low[from] == 0)
                        continue;
                    g.most[at] = std::min(g.most[at], static_cast<float>(floor.low[from]) * CarryFile::Floor::kLow + lift);
                    g.over[at] = std::max(g.over[at], static_cast<float>(floor.high[from]) * CarryFile::Floor::kLow + lift);
                }
            if (g.over[at] < -1.0f)
            {
                bool near = false;
                for (const auto &[hx, hy] : state.hands)
                    near = near || std::hypot(x - hx, y - hy) < 0.13f;
                g.most[at] = hand - (near ? 0.05f : 0.07f);
                g.over[at] = kNothing;
            }
            const float r = std::hypot((x - g.cx) / grave.rx, (y - g.cy) / grave.ry);
            g.wish[at] = grave.tall * (1.02f - std::pow(r, 1.15f)) + (wish.whole_game ? 0.35f * std::clamp(g.cy - y, -0.2f, 0.2f) : 0.0f);
            g.middle[at] = r < 0.90f ? 1 : 0;
            if (r >= 1.22f)
                g.height[at] = kNothing;
        }
    return g;
}

} // namespace

std::vector<int> heap_order(const std::array<int, CarryFile::kLevels> &count)
{
    constexpr float kUsual[CarryFile::kLevels] = {0.57f, 0.24f, 0.15f, 0.03f};
    std::vector<std::pair<float, int>> all;
    for (std::size_t level = 0; level < count.size(); ++level)
        for (int i = 0; i < count[level]; ++i)
            all.emplace_back((static_cast<float>(i) + 0.35f * static_cast<float>(level + 1)) / kUsual[level], static_cast<int>(level));
    std::sort(all.begin(), all.end());
    std::vector<int> out;
    out.reserve(all.size());
    for (const auto &[when, level] : all)
        out.push_back(level);
    return out;
}

float hull_of(std::size_t level)
{
    constexpr float kHull[CarryFile::kLevels] = {0.000613f, 0.000984f, 0.001663f, 0.001663f}; // m3, of size 1
    return kHull[level];
}

Heap lay_heap(const CarryFile &carry, const CarryFile::State &state, const HeapWish &wish, const std::atomic<bool> &stop)
{
    constexpr float kMix[CarryFile::kLevels] = {0.58f, 0.25f, 0.15f, 0.02f};
    const std::vector<int> order = heap_order(wish.count);
    std::map<int, std::vector<Lean>> ways;
    for (const int level : order)
        if (!ways.contains(level))
            ways.emplace(level, leans(carry.trophies[static_cast<std::size_t>(level)], level));
    const bool buried = state.kind == CarryFile::State::Kind::buried;
    float volume = 0.0f;
    for (std::size_t level = 0; level < CarryFile::kLevels; ++level)
        volume += hull_of(level) * kMix[level] * static_cast<float>(wish.room);
    volume *= wish.size * wish.size * wish.size / (buried ? 0.43f : 0.44f);
    Heap out;
    // Her legs or her arms take room: when not all fit, a little wider and deeper.
    for (int wider = 0; wider < 10; ++wider)
    {
        Grave grave{};
        if (buried)
        {
            grave = grave_of(wish, volume);
            grave.rx *= 1.0f + 0.03f * static_cast<float>(wider);
            grave.ry *= 1.0f + 0.03f * static_cast<float>(wider);
            out.lift = grave.lift + (wish.whole_game ? 0.07f : state.left_arm ? 0.05f : 0.03f);
            out.inside = {grave.inside[0], 0, 0, 0, 0, grave.inside[2], 0, 0, 0, 0, grave.inside[1], 0, kDomeX, 0, -kDomeY, 1};
        }
        Ground g = buried ? grave_ground(state, wish, grave, out.lift) : ground(carry, state, wish, volume, wider);
        for (auto &[level, all] : ways)
            for (Lean &each : all)
            {
                each.at.clear(), each.low.clear(), each.high.clear();
                for (const Lean::Cell &c : each.cells)
                {
                    each.at.push_back(c.x * g.deep + c.y);
                    each.low.push_back(c.low * wish.size);
                    each.high.push_back(c.high * wish.size);
                }
            }
        out.pieces.clear();
        for (std::size_t n = 0; n < order.size();)
        {
            if (stop)
                return {};
            const int i = static_cast<int>(n);
            Found found;
            // Seven of the sixteen leans, others for the next piece.
            for (const bool some : {true, false})
                for (const int way : {0, 1 + i % 2, 3 + i % 2, 5 + i % 4, 9 + i % 3, 12 + i % 2, 14 + i % 2})
                    look(g, ways.at(order[n])[static_cast<std::size_t>(way)], wish.size, i, order.size() > 100, some, found);
            if (found.lean == nullptr)
            {
                if (buried || ++wider >= 10)
                    break;
                // (Round one who stands the others stay where they are.)
                Ground more = ground(carry, state, wish, volume, wider);
                for (std::size_t at = 0; at < more.height.size(); ++at)
                    if (more.height[at] < kNothing && g.height[at] < kNothing)
                        more.height[at] = std::max(more.height[at], g.height[at]);
                g = std::move(more);
                continue;
            }
            ++n;
            for (const Lean::Cell &c : found.lean->cells)
            {
                float &height = g.height[g.at(found.x + c.x, found.y + c.y)];
                height = std::max(height, found.z + c.high * wish.size);
            }
            out.pieces.push_back(placed(order[n - 1], found.lean->turn, wish.size,
                                        {g.x + static_cast<float>(found.x) * g.cell, g.y + static_cast<float>(found.y) * g.cell, found.z}));
        }
        if (out.pieces.size() == order.size())
            return out;
    }
    out.pieces.clear();
    return out;
}

} // namespace pe::gfx
