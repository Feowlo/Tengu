// Tengu - Launcher home: the shown game's name, its trophies beside the buttons, and what is dark behind the words.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/achievement_icons.hpp"
#include "pe/ui/home_layout.hpp"
#include "pe/ui/launcher.hpp"
#include "pe/ui/shaped.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace pe::ui
{

namespace home
{

float top_light(const std::string &path)
{
    static std::string of;
    static float light = 0.0f;
    if (path == of)
        return light;
    of = path, light = 0.0f;
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
        return light;
    std::array<unsigned char, 18> head{};
    if (std::fread(head.data(), 1, head.size(), file) == head.size() && head[2] == 2 && head[16] == 24)
    {
        // The rows behind the page bar, every fourth one and every fourth point of it.
        const long w = head[12] | head[13] << 8, h = head[14] | head[15] << 8, start = 18 + head[0];
        const bool from_top = (head[17] & 0x20) != 0;
        std::vector<unsigned char> line(static_cast<std::size_t>(w) * 3);
        double sum = 0.0;
        long points = 0;
        for (long y = 0; y < h / 10; y += 4)
        {
            if (std::fseek(file, start + (from_top ? y : h - 1 - y) * w * 3, SEEK_SET) != 0 || std::fread(line.data(), 1, line.size(), file) != line.size())
                break;
            for (std::size_t x = 0; x + 2 < line.size(); x += 12, ++points)
                sum += 0.114 * line[x] + 0.587 * line[x + 1] + 0.299 * line[x + 2];
        }
        light = points > 0 ? static_cast<float>(sum / static_cast<double>(points) / 255.0) : 0.0f;
    }
    std::fclose(file);
    return light;
}

void corner_veil(gfx::DrawList &list, gfx::Color under, float amount)
{
    constexpr int kRows = 93; // (whole points each, or their edges show as lines)
    for (int i = 0; i < kRows; ++i)
    {
        const float t = (static_cast<float>(i) + 0.5f) / kRows, eased = t * t * (3.0f - 2.0f * t);
        list.hgradient_rect({0.0f, 522.0f + 6.0f * static_cast<float>(i), 1860.0f, 6.0f}, 0.0f,
                            under.with_alpha(std::min(1.0f, eased * 3.4f) * 0.93f * amount), under.with_alpha(0.0f));
    }
}

// As the logo's letters: one body with one outline round all of it, no line between its face and its side, which is at the
// lower right.
void game_name(Canvas &c, const std::string &name, float x, float y, float width, int side_of)
{
    const LookStyle *const styled = look_style();
    const auto letters = [&](float dx, float dy, Color colour)
    { text_shrink(c, name, x + dx, y + dy, styled != nullptr ? 64.0f : 60.0f, colour, width, Align::left, 2.5f, 0.6f, 1.9f); };
    if (styled == nullptr)
        return letters(0.0f, 0.0f, th().title);
    c.list.set_role(gfx::Role::outline);
    constexpr float kDeep = 5.0f, kOutline = 3.2f, kTurn = 2.0f * 3.14159265f;
    constexpr int kRound = 12;
    constexpr Color kCreamSide{0.60f, 0.51f, 0.40f, 1.0f}; // (the cream in shade)
    for (const float deep : {0.0f, 0.5f * kDeep, kDeep})
        for (int i = 0; i < kRound; ++i)
        {
            const float angle = kTurn * static_cast<float>(i) / kRound;
            letters(deep + kOutline * std::cos(angle), deep + kOutline * std::sin(angle), shaped::kInk);
        }
    const Color side = side_of == 0 ? gfx::mix(styled->mark_edge, shaped::kInk, 0.22f) : kCreamSide;
    for (float deep = kDeep; deep > 0.0f; deep -= 1.0f)
        letters(deep, deep, side);
    c.list.set_role(gfx::Role::none);
    letters(0.0f, 0.0f, shaped::kCream);
}

} // namespace home

void Launcher::draw_home_name(Canvas &c, const std::string &name, float x, float y, float width)
{
    home::game_name(c, name, x, y, width, prefs_.home_name_side);
}

// ---------------------------------------------------------------- the trophies beside the buttons

namespace
{
constexpr float kInside = 24.0f, kCoinPitch = 66.0f, kAfterCoins = 14.0f, kManySize = 27.0f;

std::string how_many(const achievement_view::Tally &tally)
{
    return fill(tr("{0} of {1}"), {std::to_string(tally.earned), std::to_string(tally.total)});
}
} // namespace

const achievement_view::Tally *Launcher::home_tally() const
{
    const Game *game = home_focused_game();
    if (game == nullptr || game->remote || !has_achievements(game->title_id))
        return nullptr;
    return &achievement_summary(game->title_id)->counts.headline();
}

float Launcher::home_trophies_width() const
{
    const achievement_view::Tally *tally = home_tally();
    if (tally == nullptr)
        return 0.0f;
    const float words = fonts_.font != nullptr ? fonts_.font->measure(how_many(*tally), text_size(kManySize)) : 0.0f;
    return 2.0f * kInside + 4.0f * kCoinPitch + kAfterCoins + std::max(120.0f, words + 4.0f);
}

// First its box (`plate`), under the highlight; then what is on it.
void Launcher::draw_home_trophies(Canvas &c, const Rect &r, bool plate)
{
    const achievement_view::Tally *tally = home_tally();
    if (tally == nullptr)
        return;
    gfx::DrawList &list = c.list;
    const LookStyle *const styled = look_style();
    if (plate || styled == nullptr)
    {
        if (styled != nullptr)
            return shaped::drawn(list, {r.x, r.y, r.w, r.h - 6.0f}, 20.0f, shaped::kCream, 5.0f, 5.0f, 4.0f, 3);
        plate_rest(c, button_plate(), r);
    }
    // All four kinds, the best first, with their number on a round tag; beside them how far.
    const bool on = styled != nullptr && motion_spec::paint_ink({r.x - 4.0f, r.y, r.w - 8.0f, r.h}) > 0.5f;
    const Color ground = styled == nullptr ? th().row : on ? styled->mark : shaped::kCream;
    const Color words = styled == nullptr ? th().text : shaped::kInk;
    const Color tag = styled == nullptr ? th().accent : on ? shaped::kCream : styled->mark_edge;
    const float middle = r.y + (styled != nullptr ? (r.h - 6.0f) * 0.5f : r.h * 0.5f);
    for (int k = 0; k < achievement_view::kTiers; ++k)
    {
        const int tier = achievement_view::kTiers - 1 - k;
        const int earned = tally->tier_earned[static_cast<std::size_t>(tier)];
        const float x = r.x + kInside + 28.0f + kCoinPitch * static_cast<float>(k), y = middle - 2.0f;
        list.circle(x, y, 27.0f, earned > 0 ? shaped::kInk : gfx::mix(ground, shaped::kInk, 0.30f));
        achievement_mark(list, tier, x, y, 38.0f, true, earned > 0 ? 1.0f : 0.45f);
        if (earned <= 0)
            continue;
        const std::string value = std::to_string(earned);
        const float w = std::max(26.0f, text_width(c, value, 21.0f) + 14.0f), left = x + 27.0f - w * 0.62f;
        list.rounded_rect({left - 2.0f, y + 9.0f, w + 4.0f, 28.0f}, 14.0f, shaped::kInk);
        list.rounded_rect({left, y + 11.0f, w, 24.0f}, 12.0f, tag);
        text(c, value, left + w * 0.5f, y + 30.5f, 21.0f, shaped::words_on(tag), Align::center);
    }
    const float x = r.x + kInside + 4.0f * kCoinPitch + kAfterCoins, wide = r.x + r.w - kInside - x;
    text_shrink(c, how_many(*tally), x, middle + 1.0f, kManySize, words, wide);
    list.rounded_rect({x, middle + 13.0f, wide, 10.0f}, 5.0f, gfx::mix(ground, words, 0.28f));
    if (tally->earned > 0)
        list.rounded_rect({x, middle + 13.0f, std::max(10.0f, wide * static_cast<float>(tally->earned) / static_cast<float>(std::max(1, tally->total))), 10.0f}, 5.0f,
                          styled == nullptr ? th().accent_pale : on ? shaped::kInk : gfx::mix(styled->mark_edge, shaped::kInk, 0.12f));
}

} // namespace pe::ui
