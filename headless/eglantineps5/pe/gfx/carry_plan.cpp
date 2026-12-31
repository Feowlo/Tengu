// EglantinePS5 - Which way she stands with so many trophies, what is in her arms and what lies on the ground.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/gfx/carry_plan.hpp"

#include "pe/gfx/figure_math.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <utility>

namespace pe::gfx
{

namespace
{

constexpr int kArms = 22;       // up to so many are all in her arms
constexpr int kStanding = 102;  // up to so many she stands,
constexpr int kKneeling = 230;  // up to so many she is on her knees, and above that buried

// The band a count is in, by its last number: size and outline are those of the whole band.
int band(int all)
{
    for (const int last : {3, 5, 7, 9, 11, 14, 18, kArms})
        if (all <= last)
            return last;
    double last = kArms;
    while (std::lround(last) < all)
        last *= 1.15;
    return static_cast<int>(std::lround(last));
}

// The size of a trophy among so many (1: as the file has it). It changes only at a few counts.
float size_among(int all)
{
    constexpr std::pair<int, float> kSizes[] = {{5, 0.90f}, {9, 0.80f}, {14, 0.71f}, {22, 0.62f}, {220, 0.56f}, {1000, 0.46f}, {3000, 0.36f}};
    const int last = band(all);
    for (std::size_t i = 1; i < std::size(kSizes); ++i)
        if (last <= kSizes[i].first)
        {
            const auto &[from, a] = kSizes[i - 1];
            const auto &[to, b] = kSizes[i];
            const float t = std::log(static_cast<float>(last) / static_cast<float>(from)) / std::log(static_cast<float>(to) / static_cast<float>(from));
            return std::exp(std::log(a) * (1.0f - t) + std::log(b) * t);
        }
    return kSizes[std::size(kSizes) - 1].second;
}

bool buried(const Won &won)
{
    return won.complete || won.all() > kKneeling;
}

// Of a complete game with few trophies each is large.
float grave_size(const Won &won)
{
    constexpr float kMix[CarryFile::kLevels] = {0.58f, 0.25f, 0.15f, 0.02f};
    if (!won.complete || won.all() > 60)
        return size_among(std::max(won.all(), 60));
    float room = 0.0f;
    for (std::size_t level = 0; level < CarryFile::kLevels; ++level)
        room += hull_of(level) * kMix[level] * static_cast<float>(band(won.all())) / 0.46f;
    return std::min(1.2f, std::cbrt(0.125f / room));
}

// What her arms hold up out of the heap: her platinums, or the best she has.
std::array<int, CarryFile::kLevels> raised(const Won &won)
{
    std::array<int, CarryFile::kLevels> out{};
    if (won.count[3] > 0)
        out[3] = won.count[3];
    else
        for (std::size_t level = 3; level-- > 0;)
            if (won.count[level] > 0)
            {
                out[level] = 1;
                break;
            }
    return out;
}

// The armful for a count: in it is nothing that was not won. Up to 22 the fullest one, above that the one most like the
// whole; platinums never lie on the ground as long as an armful has room for them.
// `small`: more than 22 with so few of some level that no such armful is made of them: one for up to 22, standing.
const CarryFile::Armful *armful_for(const CarryFile &carry, const Won &won, bool small = false)
{
    using Kind = CarryFile::State::Kind;
    const int all = won.all();
    const bool full = small || all <= kArms;
    const Kind kind = buried(won) ? Kind::buried : full || all <= kStanding ? Kind::stands : Kind::kneels;
    const std::array<int, CarryFile::kLevels> most = kind == Kind::buried ? raised(won) : won.count;
    const float size = kind == Kind::buried ? grave_size(won) : 1.0f;
    const CarryFile::Armful *best = nullptr;
    float best_cost = 1.0e9f;
    for (const CarryFile::Armful &armful : carry.armfuls)
    {
        const CarryFile::State &state = carry.states[static_cast<std::size_t>(armful.state)];
        if (state.kind != kind || (kind == Kind::stands && full == (state.move == "state_5")))
            continue;
        const auto &count = armful.count;
        bool fits = true;
        for (std::size_t level = 0; level < count.size(); ++level)
            fits = fits && count[level] <= most[level];
        if (!fits)
            continue;
        float cost = 100.0f * static_cast<float>(won.count[3] - count[3]);
        if (kind == Kind::buried)
            cost += std::fabs(std::log(armful.size / size));
        else if (full)
            cost += static_cast<float>(all - static_cast<int>(armful.pieces));
        else
            for (std::size_t level = 0; level < 3; ++level)
                cost += std::fabs(static_cast<float>(count[level]) / static_cast<float>(armful.pieces) -
                                  static_cast<float>(won.count[level]) / static_cast<float>(all));
        if (cost < best_cost)
        {
            best_cost = cost;
            best = &armful;
        }
    }
    return best != nullptr || full || kind == Kind::buried ? best : armful_for(carry, won, true);
}

} // namespace

std::array<float, 16> piece_matrix(const CarryFile::Piece &piece, float size)
{
    const auto &[x, y, z, w] = piece.turn;
    return {(1 - 2 * (y * y + z * z)) * size, 2 * (x * y + z * w) * size,       2 * (x * z - y * w) * size,       0,
            2 * (x * y - z * w) * size,       (1 - 2 * (x * x + z * z)) * size, 2 * (y * z + x * w) * size,       0,
            2 * (x * z + y * w) * size,       2 * (y * z - x * w) * size,       (1 - 2 * (x * x + y * y)) * size, 0,
            piece.place[0],                   piece.place[1],                   piece.place[2],                   1};
}

bool can_carry(const CarryFile &carry, const Won &won)
{
    if (std::any_of(won.count.begin(), won.count.end(), [](int count) { return count < 0; }))
        return false;
    return won.all() == 0 || armful_for(carry, won) != nullptr;
}

CarryPlan plan_carry(const CarryFile &carry, const Won &won, const CarryStore &store, const std::atomic<bool> &stop)
{
    CarryPlan out;
    out.won = won;
    const int all = won.all();
    if (all == 0)
    {
        out.whole = true;
        return out;
    }
    const CarryFile::Armful *armful = can_carry(carry, won) ? armful_for(carry, won) : nullptr;
    if (armful == nullptr)
        return out;
    out.state = static_cast<std::size_t>(armful->state);
    out.held = carry.held(*armful);
    out.size = armful->size;
    if (out.held.pieces.empty())
        return out;
    HeapWish wish;
    int left = 0;
    for (std::size_t level = 0; level < wish.count.size(); ++level)
        left += wish.count[level] = won.count[level] - armful->count[level];
    if (left > 0)
    {
        const CarryFile::State &state = carry.states[out.state];
        wish.size = armful->size;
        wish.whole_game = won.complete && all <= 60;
        // (With platinums on top fewer of the others are in her arms: more room below.)
        wish.room = state.kind == CarryFile::State::Kind::buried ? band(all) : all <= kArms ? left : std::max(left, band(all) - (won.count[3] > 0 ? 16 : kArms));
        if (state.kind == CarryFile::State::Kind::kneels) // (standing, her arms are far above any heap)
        {
            const figure_math::Mat4 load{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, state.load[0], state.load[1], state.load[2], 1};
            for (const CarryFile::Piece &piece : out.held.pieces)
                wish.held.push_back({piece.level, figure_math::multiply(load.data(), piece_matrix(piece, out.size).data())});
        }
        out.kept = store.read(wish, &out.heap);
        if (!out.kept)
            out.heap = lay_heap(carry, state, wish, stop);
        if (out.heap.pieces.empty())
            return out;
        if (!out.kept)
            store.write(wish, out.heap);
    }
    out.whole = true;
    return out;
}

} // namespace pe::gfx
