// Tengu - The small preview of Home: with the wide picture or squares, with the player's character or without; see preview.hpp.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/preview.hpp"
#include "pe/ui/home_layout.hpp"
#include "pe/ui/shaped.hpp"

#include <algorithm>

namespace pe::ui
{

using gfx::Color;
using gfx::Rect;

namespace
{
constexpr int kSamples = 6; // (Textures::sample)
}

void OptionPreview::draw_home(Canvas &c, const Rect &area, bool wide, float art, float on)
{
    const Color white{1.0f, 1.0f, 1.0f, 1.0f};
    const Rect whole{0.0f, 0.0f, 1.0f, 1.0f}, square{0.21875f, 0.0f, 0.5625f, 1.0f}, screen{0.0f, 0.0f, 1920.0f, 1080.0f};
    gfx::DrawList &list = c.list;
    const float scale = std::min(area.w / screen.w, area.h / screen.h);
    const Rect box{area.x + (area.w - screen.w * scale) * 0.5f, area.y + (area.h - screen.h * scale) * 0.5f, screen.w * scale, screen.h * scale};
    const LookStyle *const l = look_style(); // (none: high contrast)
    const auto bar = [&](float x, float y, float w, float h, float alpha) { list.rounded_rect({x, y - h * 0.5f, w, h}, h * 0.5f, th().title.with_alpha(alpha)); };
    list.push_clip(box);
    list.push_transform(scale, 0.0f, 0.0f, box.x, box.y);
    if (l != nullptr)
        shaped::ground(list);
    else
        list.rounded_rect(screen, 0.0f, th().base);
    list.image(c.textures.sample(0), screen, whole, white.with_alpha(tween::clamp01(art)));
    home::corner_veil(list, l != nullptr ? l->panel_fill : th().base, 0.9f * art);

    const home::HomeLayout layout = home::home_layout(wide);
    const Rect card = home::row_slot(layout, layout.card_h * (wide ? 460.0f / 215.0f : 1.0f), 0.0f);
    const auto framed = [&](std::uint32_t texture, const Rect &r, const Rect &uv, float focus, float alpha)
    {
        list.push_opacity(alpha);
        if (l != nullptr)
            shaped::picture_rim(c, r, 1.6f * focus);
        else if (focus > 0.0f)
            list.rounded_rect({r.x - 9.0f, r.y - 9.0f, r.w + 18.0f, r.h + 18.0f}, 27.0f, th().text);
        list.rounded_image(texture, r, uv, 18.0f, white);
        list.pop_opacity();
    };
    framed(c.textures.sample(0), card, wide ? Rect{0.0f, 0.084f, 1.0f, 0.832f} : square, 1.0f, 1.0f);
    for (int i = 1; i <= 12; ++i)
    {
        const Rect r = home::row_slot(layout, card.w, static_cast<float>(i));
        // (With the character the row ends before it.)
        const float seen = r.x + r.w > home::kRight + 1.0f ? 0.0f : r.x + r.w > stander.clear ? 1.0f - on : 1.0f;
        if (seen > 0.01f)
            framed(c.textures.sample(i % kSamples), r, square, 0.0f, seen);
    }
    bar(home::kLeft, layout.first_line - 10.0f, 520.0f, 46.0f, 0.95f);
    bar(home::kLeft, layout.first_line + 40.0f, 420.0f, 22.0f, 0.60f);
    const auto button = [&](const Rect &r, Color fill, int seed)
    {
        if (l != nullptr)
            shaped::drawn(list, r, 20.0f, fill, 5.0f, 5.0f, 4.0f, seed);
        else
            list.rounded_rect(r, 14.0f, fill);
    };
    const float top = layout.first_line + 146.0f;
    button({home::kLeft, top, 240.0f, 78.0f}, l != nullptr ? l->mark_edge : th().accent, 1);
    button({home::kLeft + 264.0f, top, 312.0f, 78.0f}, l != nullptr ? shaped::kCream : th().row, 2);
    for (int i = 0; i < 5; ++i)
        bar(386.0f + 200.0f * static_cast<float>(i), 72.0f, 130.0f, 24.0f, i == 0 ? 1.0f : 0.6f);
    if (stander.texture != 0 && on > 0.01f)
        list.image(stander.texture, stander.at, whole, white.with_alpha(on * stander.shown));
    list.pop_transform();
    list.pop_clip();
}

// Both at once, each under its card, as large as on Home and on a picture darkened as there.
void OptionPreview::draw_names(Canvas &c, const Rect &area)
{
    const LookStyle *const l = look_style();
    if (l == nullptr)
        return; // (high contrast: plain letters)
    const float w = (area.w - tok::kCardGap) * 0.5f, h = std::min(area.h, 200.0f);
    for (int i = 0; i < 2; ++i)
    {
        const Rect r{area.x + (w + tok::kCardGap) * static_cast<float>(i), area.y + (area.h - h) * 0.5f, w, h};
        const float part = h / w * 16.0f / 9.0f, on = tween::clamp01(level_[0].value);
        shaped::picture_rim(c, r, 1.6f * (i == 0 ? 1.0f - on : on));
        c.list.rounded_image(c.textures.sample(0), r, {0.0f, (1.0f - part) * 0.5f, 1.0f, part}, 18.0f, Color{1.0f, 1.0f, 1.0f, 1.0f});
        c.list.hgradient_rect(r, 18.0f, l->panel_fill.with_alpha(0.93f), l->panel_fill.with_alpha(0.0f));
        home::game_name(c, tr("Game name"), r.x + 40.0f, r.y + r.h * 0.5f + 22.0f, r.w - 80.0f, i);
    }
}

} // namespace pe::ui
