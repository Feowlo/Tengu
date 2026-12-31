// EglantinePS5 - The small live previews of options; see preview.hpp.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/preview.hpp"
#include "pe/ui/achievement_icons.hpp"
#include "pe/ui/shaped.hpp"

#include "pe/ui/home_layout.hpp"

#include <algorithm>
#include <cmath>

namespace pe::ui
{

using gfx::Color;
using gfx::Rect;

namespace
{

constexpr int kTiles = 5;
constexpr float kStep = 0.95f;     // s the highlight rests on a tile
constexpr float kArtTurn = 2.6f;   // s without, then with, background art
const Color kWhite{1.0f, 1.0f, 1.0f, 1.0f};
const Color kChosenGame{0.10f, 0.46f, 0.66f, 1.0f}; // (One stroke takes the chosen game's colour: a game's here)

// The middle square of a 16:9 sample, for a cover.
constexpr Rect kSquareUv{0.21875f, 0.0f, 0.5625f, 1.0f};
constexpr Rect kWholeUv{0.0f, 0.0f, 1.0f, 1.0f};

Rect scaled(const Rect &r, float s)
{
    return {r.x + r.w * 0.5f * (1.0f - s), r.y + r.h * 0.5f * (1.0f - s), r.w * s, r.h * s};
}

} // namespace

void OptionPreview::reset()
{
    const Stander kept = stander;
    *this = OptionPreview{};
    stander = kept;
}

void OptionPreview::show(PreviewKind kind, int choice)
{
    if (kind == kind_ && choice == choice_)
        return;
    if (kind != kind_)
        reset();
    kind_ = kind;
    choice_ = choice;
    age_ = 0.0f;
    // Another motion or glint: seen from its first move at once.
    wait_ = 0.25f;
    if (kind == PreviewKind::look)
        list_.row = -1; // (its mark starts in this look's colour)
    if (kind == PreviewKind::focus_motion)
        focus_.style = static_cast<FocusStyle>(std::clamp(choice, 0, static_cast<int>(FocusStyle::count) - 1));
    if (kind == PreviewKind::focus_glint)
    {
        focus_.style = FocusStyle::lift;
        focus_.glint = static_cast<motion_spec::FocusGlint>(
            std::clamp(choice, 0, static_cast<int>(motion_spec::FocusGlint::count) - 1));
        focus_.focus_clock = 0.0f;
    }
}

void OptionPreview::update(float dt)
{
    if (kind_ == PreviewKind::none)
        return;
    age_ += dt;
    const bool still = motion() <= 0.0f;
    if (kind_ == PreviewKind::focus_motion || kind_ == PreviewKind::focus_glint)
    {
        const motion_spec::FocusScope scene(focus_);
        motion_spec::tick(dt);
        wait_ -= dt;
        // Along the row and back (one jump over two tiles at each end shows a longer move). With
        // reduce motion it stays where it is.
        if (kind_ == PreviewKind::focus_motion && wait_ <= 0.0f && !still)
        {
            wait_ += kStep;
            if (at_ + way_ < 0 || at_ + way_ >= kTiles)
                way_ = -way_;
            at_ += way_;
            motion_spec::focus_moved();
        }
        highlight_.update(dt);
        for (int i = 0; i < static_cast<int>(rise_.size()); ++i)
        {
            tween::DampedSpring &rise = rise_[static_cast<std::size_t>(i)];
            rise.target = i == at_ ? 1.0f : 0.0f;
            if (still || fresh_)
                rise.snap(rise.target);
            else
                rise.update(dt, motion_spec::style().item_omega, motion_spec::style().item_zeta);
        }
        return;
    }
    if (kind_ == PreviewKind::look)
    {
        wait_ -= dt;
        if (wait_ <= 0.0f && !still)
        {
            wait_ += kStep;
            if (at_ + way_ < 0 || at_ + way_ > 3)
                way_ = -way_;
            at_ += way_;
        }
        const LookScope scope(std::clamp(choice_, 0, static_cast<int>(looks().size()) - 1), Color{}, Color{}, kChosenGame);
        list_.update(dt, at_ + 1, 6);
        return;
    }
    if (kind_ == PreviewKind::video_preset)
    {
        level_[0].target = static_cast<float>(choice_ + 1) / 4.0f;
        level_[1].target = 1.0f - 0.22f * static_cast<float>(choice_);
    }
    else if (kind_ == PreviewKind::background_art)
        // Off and on in turn, whatever the switch says: the point is the difference.
        level_[0].target = still || std::fmod(age_, 2.0f * kArtTurn) >= kArtTurn ? 1.0f : 0.0f;
    else
        level_[0].target = static_cast<float>(choice_);
    for (tween::DampedSpring &level : level_)
        if (still || fresh_)
            level.snap(level.target);
        else
            level.update(dt, 11.0f, 1.0f);
}

void OptionPreview::draw(Canvas &c, const Rect &area, PreviewKind kind, int choice)
{
    show(kind, std::max(0, choice));
    if (kind_ == PreviewKind::none)
        return;
    if (fresh_)
    {
        update(0.0f);
        fresh_ = false;
    }
    // (It shows how the focus moves on art and buttons: as on Home.)
    const bool flat = c.flat;
    c.flat = true;
    switch (kind_)
    {
    case PreviewKind::none:
        break;
    case PreviewKind::focus_motion:
        draw_tiles(c, area);
        break;
    case PreviewKind::focus_glint:
        draw_card(c, area);
        break;
    case PreviewKind::home_pictures:
        draw_home(c, area, level_[0].value > 0.5f, 1.0f, 0.0f);
        break;
    case PreviewKind::background_art:
    {
        const float caption = 36.0f;
        draw_home(c, {area.x, area.y, area.w, area.h - caption}, true, level_[0].value, 0.0f);
        const float y = baseline(area.y + area.h - caption + 6.0f, caption - 6.0f, th().size_small);
        const float on = tween::clamp01(level_[0].value);
        text_shrink(c, tr("Without"), area.x + area.w * 0.5f, y, th().size_small, th().muted.with_alpha(tween::clamp01(1.0f - 2.0f * on)),
                    area.w, Align::center);
        text_shrink(c, tr("With background art"), area.x + area.w * 0.5f, y, th().size_small,
                    th().title.with_alpha(tween::clamp01(2.0f * on - 1.0f)), area.w, Align::center);
        break;
    }
    case PreviewKind::video_preset:
        draw_bars(c, area);
        break;
    case PreviewKind::look:
        draw_look(c, area);
        break;
    case PreviewKind::home_name:
        draw_names(c, area);
        break;
    case PreviewKind::home_character:
        draw_home(c, area, true, 1.0f, 1.0f - tween::clamp01(level_[0].value));
        break;
    }
    c.flat = flat;
}

void OptionPreview::draw_tiles(Canvas &c, const Rect &area)
{
    const motion_spec::FocusScope scene(focus_);
    const float gap = 28.0f;
    const float side = std::min(148.0f, area.h - 56.0f);
    const float left = area.x + (area.w - side * kTiles - gap * (kTiles - 1)) * 0.5f;
    const float top = area.y + (area.h - side) * 0.5f;
    const auto tile = [&](int i)
    {
        const Rect r{left + static_cast<float>(i) * (side + gap), top, side, side};
        return scaled(r, 1.0f + motion_spec::style().lift * rise_[static_cast<std::size_t>(i)].value * motion());
    };
    const Plate style = tile_plate();
    highlight_.to(tile(at_), style.radius, at_);
    highlight_.draw_fill(c, style);
    for (int i = 0; i < kTiles; ++i)
        c.list.rounded_image(c.textures.sample(i), tile(i), kSquareUv, style.radius, kWhite);
    highlight_.draw_ring(c, style);
}

void OptionPreview::draw_card(Canvas &c, const Rect &area)
{
    const motion_spec::FocusScope scene(focus_);
    const float h = area.h - 40.0f;
    const Rect card{area.x + (area.w - h * 16.0f / 9.0f) * 0.5f, area.y + 20.0f, h * 16.0f / 9.0f, h};
    Plate style = tile_plate();
    style.radius = tok::kRadiusCard;
    highlight_.to(card, style.radius, 0);
    highlight_.draw_fill(c, style);
    c.list.rounded_image(c.textures.sample(0), card, kWholeUv, style.radius, kWhite);
    highlight_.draw_ring(c, style, 1.0f, true);
}

// The Library in a look at a fraction of its size, made of what the Library is made of (paint_page.hpp), with bars where the
// words are: the panels, and the mark going from game to game as it does there.
void OptionPreview::draw_look(Canvas &c, const Rect &area)
{
    using namespace page;
    const int look_shown = std::clamp(choice_, 0, static_cast<int>(looks().size()) - 1);
    gfx::DrawList &list = c.list;
    const float scale = std::min(area.w / 1920.0f, area.h / 1080.0f);
    const Rect screen{0.0f, 0.0f, 1920.0f, 1080.0f};
    const Rect box{area.x + (area.w - 1920.0f * scale) * 0.5f, area.y + (area.h - 1080.0f * scale) * 0.5f, 1920.0f * scale, 1080.0f * scale};
    const LookScope scope(look_shown, Color{}, Color{}, kChosenGame);
    const auto bar = [&](float x, float y, float w, float h, Color colour) { list.rounded_rect({x, y - h * 0.5f, w, h}, h * 0.5f, colour); };
    static constexpr float kNames[6] = {300.0f, 390.0f, 250.0f, 340.0f, 280.0f, 360.0f};

    const std::uint32_t before = c.art_before, now = c.art_now;
    const float mix = c.art_mix, shown = c.art_shown;
    const int laid = c.laid;
    const bool flat = c.flat;
    c.flat = false;
    c.art_before = 0;
    c.art_now = 0;
    c.art_mix = c.art_shown = 0.0f;
    list.push_clip(box);
    list.push_transform(scale, 0.0f, 0.0f, box.x, box.y);
    if (look_style() != nullptr)
    {
        shaped::ground(list);
    }
    else if (const std::uint32_t picture = c.textures.background_card(c.textures.app_background()); picture != 0)
        list.image(picture, screen, kWholeUv, kWhite);
    else
        list.rounded_rect(screen, 0.0f, th().base);
    if (!painted())
    {
        list.rounded_rect(screen, 0.0f, th().scrim.with_alpha(0.62f));
        const Rect left{96.0f, 176.0f, 800.0f, 740.0f}, right{920.0f, 176.0f, 904.0f, 740.0f};
        glass(c, left, 26.0f, th().panel, th().panel_edge);
        glass(c, right, 26.0f, th().panel, th().panel_edge);
        for (int i = 0; i < 5; ++i)
            bar(300.0f + 230.0f * static_cast<float>(i), 86.0f, 150.0f, 24.0f, th().text.with_alpha(i == 1 ? 0.90f : 0.40f));
        for (int i = 0; i < 6; ++i)
        {
            const Rect r{124.0f, 204.0f + 116.0f * static_cast<float>(i), 744.0f, 100.0f};
            list.rounded_rect(r, 18.0f, th().list_row);
            list.rounded_image(c.textures.sample(i), {r.x + 14.0f, r.y + 14.0f, 72.0f, 72.0f}, kSquareUv, 12.0f, kWhite);
            bar(r.x + 116.0f, r.y + 50.0f, kNames[i], 24.0f, th().row_name.with_alpha(0.85f));
            if (i == list_.row)
                list.bordered_rect({r.x - 10.0f, r.y - 10.0f, r.w + 20.0f, r.h + 20.0f}, 26.0f, kWhite.with_alpha(0.0f), 8.0f, th().text);
        }
        list.rounded_image(c.textures.sample(list_.row), {968.0f, 224.0f, 292.0f, 292.0f}, kSquareUv, 20.0f, kWhite);
        bar(1300.0f, 330.0f, 440.0f, 44.0f, th().title.with_alpha(0.9f));
        bar(1300.0f, 400.0f, 260.0f, 22.0f, th().muted.with_alpha(0.8f));
    }
    else
    {
        c.laid = 0;
        if (surfaces() == Surfaces::ink)
            corner_splash(c, 1.0f);
        top_bar(c);
        for (int i = 0; i < 5; ++i)
            bar(190.0f + 240.0f * static_cast<float>(i), 86.0f, 160.0f, 24.0f, th().title.with_alpha(i == 1 ? 1.0f : 0.75f));
        here_line(c, 430.0f, 112.0f, 160.0f);
        const Places at = places();
        const auto row_y = [&](int row) { return at.first + static_cast<float>(row) * at.pitch; };
        const bool ribbon = surfaces() == Surfaces::ribbon;
        if (row_bars())
            for (int i = 0; i < 6; ++i)
                row_dab(c, i, row_y(i), list_.on(i), ribbon ? 100.0f : 84.0f);
        else
            list_coat(c, list_box());
        details_coat(c, ribbon ? under(kOpening) : details_box());
        list_choice(c, list_, row_y, at.first, row_y(5));
        for (int i = 0; i < 6; ++i)
        {
            const float on = list_.on(i), side = 64.0f + 22.0f * on, y = row_y(i);
            list.framed_image(c.textures.sample(i), {cover_x() - side * 0.5f, y - side * 0.5f, side, side}, kSquareUv, side * 0.14f, -0.06f * on,
                              4.0f * on, marks().frame, kWhite);
            bar(name_x(), y, kNames[i] * (1.0f + 0.12f * on), 24.0f + 6.0f * on, gfx::mix(th().title, marks().ink, list_.ink(i)));
        }
        const Large large = large_picture(list_);
        if (const LookStyle *l = look_style(); l != nullptr)
        {
            const Rect wide{detail_x(), 206.0f, 600.0f, 281.0f};
            shaped::plate(c, {wide.x - 4.0f, wide.y - 4.0f, wide.w + 8.0f, wide.h + 8.0f}, shaped::Size::picture, l->panel_fill);
            shaped::picture(c, c.textures.sample(list_.row), wide, {0.0f, 0.1f, 1.0f, 0.8f}, shaped::Size::picture, 0.0f, {}, kWhite);
            shaped::plate(c, {1588.0f, 202.0f, 216.0f, 289.0f}, shaped::Size::picture, l->panel_fill);
            for (int i = 0; i < 4; ++i)
            {
                achievement_mark(list, i, 1636.0f, 244.0f + 68.0f * static_cast<float>(i), 52.0f, i < 3);
                bar(1690.0f, 244.0f + 68.0f * static_cast<float>(i), 92.0f, 20.0f, th().title.with_alpha(0.85f));
            }
        }
        else
        list.framed_image(c.textures.sample(list_.row), {large.x - large.size * 0.5f, large.y - large.size * 0.5f, large.size, large.size}, kSquareUv,
                          20.0f, large.turn, 8.0f, marks().frame, kWhite);
        const float x = ribbon ? 1364.0f : 1310.0f;
        if (look_style() != nullptr)
        {
            const OnGround beside(Lies::side);
            bar(detail_x(), 548.0f, 460.0f, 46.0f, th().title);
            shaped::bar(c, {detail_x(), 604.0f, detail_right() - detail_x(), 30.0f}, 0.56f);
        }
        else
        {
            bar(x, 330.0f, 400.0f, 46.0f, ribbon ? marks().ink : th().title);
            bar(x, 400.0f, 250.0f, 22.0f, (ribbon ? marks().ink : th().title).with_alpha(0.8f));
        }
    }
    for (int i = 0; i < 4; ++i)
    {
        const float y = (look_style() != nullptr ? 690.0f : 640.0f) + 66.0f * static_cast<float>(i);
        bar(968.0f, y, 200.0f + 40.0f * static_cast<float>(i % 2), 20.0f, th().title.with_alpha(0.65f));
        bar(1560.0f, y, 160.0f, 20.0f, th().title.with_alpha(0.85f));
    }
    list.pop_transform();
    list.pop_clip();
    c.art_before = before;
    c.art_now = now;
    c.art_mix = mix;
    c.art_shown = shown;
    c.laid = laid;
    c.flat = flat;
}

// Plain words and two bars: a picture of a game at each preset would be made up.
void OptionPreview::draw_bars(Canvas &c, const Rect &area)
{
    const float width = std::min(760.0f, area.w);
    const float pitch = 64.0f;
    const Rect box{area.x + (area.w - width) * 0.5f, area.y + std::max(0.0f, (area.h - 2.0f * pitch - 32.0f) * 0.5f), width,
                   2.0f * pitch + 32.0f};
    c.list.rounded_rect(box, tok::kRadiusCard, th().text.with_alpha(0.05f));
    const char *const names[2] = {tr("Sharpness"), tr("Speed")};
    for (int i = 0; i < 2; ++i)
    {
        const float top = box.y + 16.0f + pitch * static_cast<float>(i);
        text_shrink(c, names[i], box.x + tok::kSpace6, baseline(top, pitch, th().size_text), th().size_text, th().body, 220.0f);
        const Rect track{box.x + 284.0f, top + pitch * 0.5f - 6.0f, width - 284.0f - tok::kSpace6, 12.0f};
        c.list.rounded_rect(track, 6.0f, th().text.with_alpha(0.14f));
        const float filled = track.w * tween::clamp01(level_[static_cast<std::size_t>(i)].value);
        c.list.rounded_rect({track.x, track.y, std::max(12.0f, filled), track.h}, 6.0f, th().accent);
    }
}

} // namespace pe::ui
