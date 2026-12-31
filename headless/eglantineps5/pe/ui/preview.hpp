// EglantinePS5 - What a choice looks like, small and live: under the choices of the setup guide and
// of Settings > Appearance. It follows the highlighted choice (Cross still chooses) and is drawn
// with the launcher's own highlight, focus styles and Home layout, over drawn landscapes.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/ui/components.hpp"

#include <array>
#include "pe/ui/paint_page.hpp"
#include "pe/ui/textures.hpp"

#include <cstdint>

namespace pe::ui
{

enum class PreviewKind : std::uint8_t
{
    none,
    focus_motion,   // a row of tiles the highlight goes along; choice: FocusStyle
    focus_glint,    // a game's card resting under the highlight; choice: motion_spec::FocusGlint
    home_pictures,  // Home, small; choice: 0 square pictures, 1 the wide banner
    background_art, // Home, small, without and with it in turn; choice: 1 while it is on
    video_preset,   // how sharp and how fast, as bars; choice: the preset
    look,           // the Library, small, in a look, its mark going from row to row; choice: Surfaces
    home_name,      // the chosen game's name as on Home, on a picture under each card; choice: Preferences::home_name_side
    home_character, // Home, small, with the player's character and without; choice: 1 without (`stander` is set first)
};

class OptionPreview
{
  public:
    static constexpr float kHeight = 232.0f;
    void reset();
    // The character as it stands on Home, in the screen's own points.
    struct Stander
    {
        std::uint32_t texture = 0;
        gfx::Rect at{};
        float shown = 0.0f; // 0..1
        float clear = 1824.0f; // the row of games ends before this
    };
    Stander stander;
    void update(float dt);
    // In `area`, centred.
    void draw(Canvas &c, const gfx::Rect &area, PreviewKind kind, int choice);

  private:
    void show(PreviewKind kind, int choice);
    void draw_tiles(Canvas &c, const gfx::Rect &area);
    void draw_card(Canvas &c, const gfx::Rect &area);
    // Home, small: with the wide picture or the squares, `art` 0..1 of its pictures there, `on` 0..1 of the character.
    void draw_home(Canvas &c, const gfx::Rect &area, bool wide, float art, float on);
    void draw_names(Canvas &c, const gfx::Rect &area);
    void draw_bars(Canvas &c, const gfx::Rect &area);
    void draw_look(Canvas &c, const gfx::Rect &area);

    PreviewKind kind_ = PreviewKind::none;
    int choice_ = -1;
    float age_ = 0.0f; // s since the choice shown changed
    float wait_ = 0.0f; // s until the highlight goes on
    int at_ = 0;        // the tile the highlight is on
    int way_ = 1;
    bool fresh_ = true; // nothing drawn yet: values start where they belong
    motion_spec::FocusState focus_; // the preview's own highlight
    FocusHighlight highlight_;
    page::Choice list_; // look: its list's
    std::array<tween::DampedSpring, 6> rise_{};
    std::array<tween::DampedSpring, 2> level_{}; // home_pictures, background_art: 0..1; video_preset: the bars
};

} // namespace pe::ui
