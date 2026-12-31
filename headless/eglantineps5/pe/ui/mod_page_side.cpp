// EglantinePS5 - Launcher: a mod's page: its pictures and its whole description, at the left of the panel with its files
// (mods_browser.cpp). The focus goes there with Left or Triangle, and comes back with Circle, or Right after the last picture.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"
#include "pe/ui/layout.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace pe::ui
{

using audio::Cue;

namespace
{
constexpr float kLine = 36.0f;
} // namespace

bool Launcher::press_mod_side(Key key)
{
    const bool mine = install_.mod == page_.id && page_.id != 0;
    const bool asked = mine && (install_.stage == ModInstall::Stage::confirm || install_.stage == ModInstall::Stage::choose);
    if (asked)
        mod_side_ = ModSide::panel; // (a question stands in the panel)
    const auto go = [this](ModSide to, Cue sound) {
        mod_side_ = to;
        if (to == ModSide::text)
            text_line_ = 0;
        cue(sound);
        return true;
    };
    if (key == Key::triangle && !asked && !page_.text.empty())
        return mod_side_ == ModSide::text ? go(ModSide::panel, Cue::back) : go(ModSide::text, Cue::open);
    if (mod_side_ == ModSide::panel)
    {
        const bool two = asked || (mine && (install_.pausable || install_.reopenable)); // (its two buttons are side by side)
        return !two && key == Key::left && page_.pictures > 0 && go(ModSide::pictures, Cue::focus);
    }
    if (key == Key::circle)
        return go(ModSide::panel, Cue::back);
    const int step = mod_side_ == ModSide::text ? (key == Key::down ? 3 : key == Key::up ? -3 : key == Key::r1 ? 14 : key == Key::l1 ? -14 : 0) :
                     key == Key::right ? 1 : key == Key::left ? -1 : 0;
    if (step == 0)
        return true;
    if (mod_side_ == ModSide::pictures && shot_ + step >= page_.pictures)
        return go(ModSide::panel, Cue::focus); // (the panel is what stands at the right of them)
    int &at = mod_side_ == ModSide::text ? text_line_ : shot_;
    const int next = std::clamp(at + step, 0, mod_side_ == ModSide::text ? text_most_ : page_.pictures - 1);
    if (next != at)
        cue(Cue::focus);
    at = next;
    return true;
}

// A card's picture. While it is on its way a plain tile: the app's mark stands for a mod that has none.
void Launcher::draw_mod_thumbnail(Canvas &c, std::uint64_t mod, bool near, const Rect &r)
{
    bool waits = !near;
    const std::string file = near ? services_.browse_thumbnail(mod, &waits) : std::string{};
    if (file.empty() && waits)
        c.list.gradient_rect(r, tok::kRadiusCard, th().cover_top, th().cover_bottom);
    else
        cover(c, file, r, tok::kRadiusCard);
}

std::span<const Hint> Launcher::mod_side_hints() const
{
    static constexpr Hint kPictures[] = {{Pad::leftright, TR("Pictures")}, {Pad::triangle, TR("Full description")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kText[] = {{Pad::updown, TR("Scroll")}, {Pad::circle, TR("Back")}};
    return mod_side_ == ModSide::text ? std::span<const Hint>{kText} : std::span<const Hint>{kPictures};
}

// The whole description where the pictures are, or the frame round the picture the focus is on.
void Launcher::draw_mod_side(Canvas &c, const Rect &picture, const Rect &whole)
{
    if (mod_side_ == ModSide::pictures)
        return c.list.bordered_rect({picture.x - 6.0f, picture.y - 6.0f, picture.w + 12.0f, picture.h + 12.0f}, tok::kRadiusCard + 6.0f,
                                    Color{0.0f, 0.0f, 0.0f, 0.0f}, 5.0f, th().title);
    if (mod_side_ != ModSide::text)
        return;
    glass(c, whole, tok::kRadiusCard, th().panel.with_alpha(1.0f), th().panel_edge.with_alpha(0.55f));
    const float pad = 40.0f, size = th().size_small, top = whole.y + pad, high = whole.h - 2.0f * pad;
    const std::vector<std::string> lines = c.fonts.font->wrap(page_.text, text_size(size), whole.w - 2.0f * pad - 24.0f);
    const float pitch = std::max(kLine, text_size(size) * 1.45f);
    const int fit = static_cast<int>(high / pitch), count = static_cast<int>(lines.size());
    text_most_ = std::max(0, count - fit);
    text_line_ = std::clamp(text_line_, 0, text_most_);
    for (int i = 0; i < fit && text_line_ + i < count; ++i)
        text(c, lines[static_cast<std::size_t>(text_line_ + i)], whole.x + pad, baseline(top + pitch * static_cast<float>(i), pitch, size), size, th().body);
    if (text_most_ > 0)
    {
        const float x = whole.x + whole.w - pad, thumb = std::max(48.0f, high * static_cast<float>(fit) / static_cast<float>(count));
        c.list.rounded_rect({x, top, 8.0f, high}, 4.0f, th().title.with_alpha(0.14f));
        c.list.rounded_rect({x, top + (high - thumb) * static_cast<float>(text_line_) / static_cast<float>(text_most_), 8.0f, thumb}, 4.0f, th().title.with_alpha(0.75f));
    }
}

} // namespace pe::ui
