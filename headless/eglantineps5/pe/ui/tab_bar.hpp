// EglantinePS5 - The one tab bar.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Every row of tabs in the launcher is a TabBar: the page bar at the top of the screen, a settings
// category's tabs and the Mods and cheats page's. It owns their layout, how the names look, the
// pill and its glide, the two shoulder glyphs (popping while held, dim at an end: a bar does not
// wrap), the sound and the keys. A screen gives it the names and which one shows; a new look is
// drawn here and nowhere else.
//
// Which pair of shoulder buttons moves a bar is chosen where the bar is made (TabButtons), and the
// glyphs, their held state, the hint and the keys all follow from that. L1 / R1 for the bar at the
// top of a screen, L2 / R2 for tabs inside a page under such a bar (docs/DESIGN-LANGUAGE.md).
// Never let two bars with the same pair take keys on one screen: one press would move both.

#pragma once

#include "pe/ui/motion.hpp"
#include "pe/ui/services.hpp"
#include "pe/ui/tokens.hpp"
#include "pe/ui/widgets.hpp"

#include <array>
#include <span>
#include <string_view>

namespace pe::ui
{

// ---------------------------------------------------------------- TabBar
enum class TabSize : std::uint8_t
{
    page_bar, // at the top of the screen
    in_page,  // tabs inside a page
};
enum class TabButtons : std::uint8_t
{
    l1_r1,
    l2_r2,
};

class TabBar
{
  public:
    static constexpr int kMax = 8;
    static constexpr float kHeight = 64.0f; // the bar's row; its names centre on it
    static constexpr tok::Interaction kMoved = tok::Interaction::page; // the sound of a move

    TabBar(TabSize size, TabButtons buttons) : size_(size), buttons_(buttons) {}

    // The shoulder buttons held down now (a bar's glyph pops while its button is). Every key press
    // and release is told here; other keys are ignored.
    static bool hold(Key key, bool down); // true: it was held down before (a press that repeats)
    static void release_all();

    // -1 or 1: `key` is this bar's button to the tab before or after. 0: not its button.
    int direction(Key key) const;
    // The hint's two glyphs.
    Pad prev_pad() const;
    Pad next_pad() const;
    // Where the names are, their left edges and widths, for a bar whose first glyph starts at x.
    // Returns the bar's whole width, glyphs included.
    // `gap`: from a name to the next, as laid out.
    float layout(const Fonts &fonts, std::span<const std::string_view> names, float x, float *left = nullptr,
                 float *width = nullptr, float *gap = nullptr) const;
    // The whole bar stays within `room` px: the names come closer, then get smaller (0: no limit).
    void within(float room)
    {
        room_ = room;
    }
    // Where its right button ended as it was last drawn.
    float end() const
    {
        return end_;
    }
    // The names shown change (another category, another page): nothing glides or fades from before.
    void reset();
    void update(float dt, int shown);
    struct State
    {
        int shown = 0;   // the tab whose page shows: its name in white
        int marked = -1; // the tab under the pill (it has the focus or the buttons), -1: no pill
        bool dim = false; // the buttons do nothing now
        float lift = 0.0f; // 0..1: the other names brighter (over a picture)
    };
    void draw(Canvas &c, std::span<const std::string_view> names, float x, float cy, const State &state);
    // How lit name i is, 0..1.
    float lit(int i) const;

  private:
    struct Metrics
    {
        ButtonHintStyle glyph;
        float text;    // the names' size
        float between; // from a name to the next
        float pad;     // the pill's, beyond its name
        float least;   // `between` where the names are long
        float room;    // the bar's width it gets less for
    };
    Metrics metrics() const;
    Pad pad(int side) const; // 0 before, 1 after
    Key key(int side) const;

    TabSize size_;
    TabButtons buttons_;
    bool placed_ = false;
    float room_ = 0.0f;
    float end_ = 0.0f;
    std::array<tween::Spring, kMax> lit_{};
    std::array<tween::Spring, 2> held_{};
    Glide mark_;
    Glide line_; // on paint: under the tab shown
};

} // namespace pe::ui
