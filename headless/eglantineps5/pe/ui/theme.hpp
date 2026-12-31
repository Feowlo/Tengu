// EglantinePS5 - Launcher themes: colour roles, type sizes and motion, and which theme is in use.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The theme-as-data design follows ProsperoEden's launcher themes (GPL-3.0-or-later), adapted to
// this launcher's screens (THIRD_PARTY_NOTICES.md).

#pragma once

#include "pe/gfx/draw_list.hpp"
#include "pe/ui/look_style.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace pe::ui
{

using gfx::Align;
using gfx::Color;
using gfx::Rect;

// A theme is data: what the launcher's screens are painted with. The screens name roles (accent,
// panel, title), never a hue, and a theme fills every role. It does not move anything: where the
// panels, rows and lists are is the launcher's. docs/THEMES.md describes the roles.
struct Theme
{
    // ---- identity ----
    const char *id = "";      // in the settings file (/launcher/theme)
    const char *name = "";    // as Settings shows it (a name: not translated)
    const char *summary = ""; // one line about it (English; marked with TR() where it is set)

    // ---- colour: surfaces ----
    Color base;       // behind everything, where the artwork does not reach
    Color scrim;      // what dims the artwork behind screens and dialogs
    Color veil;       // the darkest dimming: over the whole screen, under overlays
    Color glass;      // panels over the artwork (home)
    Color panel;      // screens' panels and dialogs
    Color panel_edge; // their hairline
    Color row;        // a control at rest
    Color row_edge;
    Color row_focus;  // under the highlight
    Color list_row;   // a row of a long list (library, folders, languages), and key caps
    Color list_row_edge;
    Color list_row_focus;
    Color button_fill;  // a light tint: the home screen's buttons
    Color tile_fill;    // a fainter one: the recently played tiles
    Color plate_focus;  // under the highlight of buttons, tiles and the header's links
    Color inset;        // tracks and wells sunk into a panel
    Color status_panel; // the home screen's notice panel
    Color cover_top;    // a cover not loaded yet: a dark gradient
    Color cover_bottom;
    Color divider;      // the footer's line
    // ---- colour: controls ----
    Color toggle_track;
    Color toggle_end;   // the far end of a switch that is on
    Color level_track;  // a level bar's empty part
    Color scroll_track;
    Color scroll_thumb;
    Color controller;   // a connected controller's picture
    // ---- colour: high contrast (Settings > Accessibility) ----
    Color hc_panel;
    Color hc_panel_edge;
    Color hc_row;
    Color hc_row_edge;
    Color hc_focus;
    Color hc_focus_edge;
    // ---- colour: the accent (one meaning a screen: where you are) ----
    Color accent;
    Color accent_deep; // the far end of its gradients
    Color accent_pale; // values, kickers, the focus ring
    Color on_accent;   // ink on an accent_pale fill (the folder's arrow)
    Color highlight;   // light in the artwork
    // ---- colour: text, from the brightest to the faintest ----
    Color text;
    Color title;
    Color value;
    Color body;
    Color copy;
    Color meta;
    Color label;
    Color muted;
    Color faint;
    Color warning; // what needs the player (always with a mark, never the colour alone)
    Color rule;    // dividing lines
    Color note;       // a dialog's line under its title
    Color row_name;   // a row's name in a list
    Color folder;     // a folder's icon
    Color kicker;     // the home screen's small capital headings
    Color caption;    // the home screen's version and status line
    Color clock;
    Color detail;     // the lines under the game to continue
    Color nav;        // the header's links at rest
    Color tile_title; // a recently played game's name at rest

    // ---- type: one family, sizes in virtual pixels (the screen is 1920 by 1080) ----
    float size_display = 48.0f; // a screen's title
    float size_lead = 40.0f;
    float size_brand = 36.0f;
    float size_heading = 32.0f;
    float size_clock = 28.0f;
    float size_text = 24.0f;  // rows, actions
    float size_small = 22.0f; // values, hints, captions: the least any text is drawn at

    // ---- motion (springs in rad/s, times in seconds) ----
    // One motion for every highlight: a fill fading in (focus), an outline gliding from item to
    // item (cursor) and a list scrolling under it (scroll) all settle together, in about 0.15 s.
    float focus_spring = 30.0f;
    float cursor_spring = 20.0f;
    float scroll_spring = 20.0f;
    float screen_seconds = 0.20f;
    float launch_seconds = 0.95f;
};

// An accent colour preset: a named set of the accent roles a theme can swap.
struct AccentPreset
{
    const char *id;   // in the settings file (/launcher/accent)
    const char *name; // shown in Settings (a name: not translated)
    Color accent;
    Color accent_deep;
    Color accent_pale;
    Color on_accent;
    Color highlight;
};

// The theme in use. Read where things are drawn, so a change of theme shows in the next frame.
const Theme &th();
// Every theme this build has, the first being the one a new install uses (Slate).
std::span<const Theme> themes();
// The place of the one in use in themes().
int theme_index();
// Puts a theme in use by its id (its own accent); false when this build has none of that id
// (the one in use stays).
bool use_theme(std::string_view id);
// The accent presets of the theme in use; the first is the theme's own colours.
std::span<const AccentPreset> accent_presets();
// Which accent preset is in use (0: the theme's own colours).
int accent_index();
// Lays an accent preset of the theme in use over it by id; "", the first preset's id or an id the
// theme has not restores the theme's own colours. An accent of a theme this build no longer has
// shows as the nearest one.
void use_accent(std::string_view id);

// ---- the looks: docs/DESIGN-LANGUAGE.md ----
// Settings > Appearance > Theme: one for each character (look_style.cpp), all drawn alike: `shaped`. The others are no
// player's choice any more: `classic` is what is there before one is put in use, the rest were painted.
enum class Surfaces : std::uint8_t
{
    classic,
    strokes, // (no look has it any more: wide coats of a brush)
    ink,     // Ink and splats: cut shapes in ink, slabs and splashes in the accent
    ribbon,  // One stroke: a dab for each row, one stroke from the chosen one to its game
    shaped,  // a character's: flat shapes, all of it data (look_style())
};
struct LookChoice
{
    const char *id;      // in the settings file (/launcher/surfaces)
    const char *name;    // TR() marked
    const char *summary; // TR() marked
};
std::span<const LookChoice> looks(); // those to choose from: everyone's, and one that only the character offered has (offer_looks_of)
void offer_looks_of(std::string_view character); // (characters.hpp; use_surfaces() with such a look does it too)
// The look in the settings as one this version has: an earlier version's becomes its character's, none chosen (or one that
// is gone) that of the profile's `character`, or the first when that is not known.
std::string look_for(std::string_view id, std::string_view character);
int look_index();                    // the one in use, of these
Surfaces surfaces();
// The character's look in use; nullptr in every other one, and with high contrast (solid panels, as in every look).
const LookStyle *look_style();
// By its id, as look_for() reads it. The environment's PE_SURFACES wins.
// `darker`: a look with a light ground in its dark version (look_dark.hpp; Settings > Appearance > Darker colors). Changed
// for the look in use, its colours ease over (ease_marks).
void use_surfaces(std::string_view id, bool darker = false);
bool look_is_light(); // the look in use has a light ground, darkened or not
bool crafted(); // one of the painted looks is in use
bool painted(); // and its panels are paint (with high contrast they are solid)

// The corners of what is not paint: pictures, the focus ring, the solid panels of high contrast.
// (Classic: what the screens had.)
struct Shapes
{
    float page; // a page or dialog in high contrast, Home's card
    float row;  // a focused row, a button, a tile, a picture in a page
};
const Shapes &shapes();

// The bright paint of a look: what is chosen, a bar's fill. Bold strokes: a warm orange (or what
// stands apart from the painting); Ink: the accent; One stroke: the chosen game's own colour. The
// player's own accent, when one is set, takes the first two's place.
struct Marks
{
    Color mark;   // now, on its way to `wanted`
    Color wanted;
    Color ink;    // words on it, 4.5:1 or better
    Color frame;  // round a chosen picture
};
const Marks &marks();
void ease_marks(float dt); // and the look on its way to its dark version or back
// The colours that lead in the painting (gfx/paint.hpp Coats): from Textures, with the painting.
void use_leading(Color lists, Color details);
// The chosen game's colour (gfx/paint.hpp cover_accent); alpha 0: it has none.
void use_game_colour(Color colour);
// While one is alive, what is drawn lies on the bright paint: every ink of the theme is on its way (`on` 0..1)
// to marks().ink, what is filled is in that ink, and a row's name is as much larger as the Library's chosen one.
// Nothing outside the painted looks. (They do not nest.)
class OnMark
{
  public:
    explicit OnMark(float on);
    ~OnMark();
    OnMark(const OnMark &) = delete;
    OnMark &operator=(const OnMark &) = delete;

  private:
    const void *before_ = nullptr; // what was shown
    bool lent_ = false;
};
bool on_mark();
// While one is alive, words lie straight on the ground of a character's look, or beside a list (LookStyle::on_ground,
// on_side): the theme's inks are those. Nothing in the other looks.
enum class Lies : std::uint8_t
{
    panel,
    ground,
    side,
    open, // plates with panels' words on them, straight on the ground: the plates are as dark as panels
};
struct Inks;
class OnGround
{
  public:
    explicit OnGround(Lies where);
    explicit OnGround(const Inks &inks); // these words, whatever they lie on
    ~OnGround();
    OnGround(const OnGround &) = delete;
    OnGround &operator=(const OnGround &) = delete;

  private:
    Theme own_;
    const void *before_ = nullptr;
    Lies lay_ = Lies::panel;
};
Lies lies(); // where what is drawn now lies
// While one is alive, everything is drawn in another look (its small picture in the setup guide and Settings), with the
// painting's colours for it (Textures::look_paint) and a chosen game of `game`'s colour.
class LookScope
{
  public:
    LookScope(int look, Color leading, Color details, Color game); // `look`: of looks()
    ~LookScope();
    LookScope(const LookScope &) = delete;
    LookScope &operator=(const LookScope &) = delete;

  private:
    std::shared_ptr<void> before_;
};
// While one is alive, letters have the classic look's sizes (Home).
class PlainType
{
  public:
    PlainType();
    ~PlainType();
    PlainType(const PlainType &) = delete;
    PlainType &operator=(const PlainType &) = delete;
};
// The colour of what lies on an accent fill: `usual`, or near-black (with `usual`'s alpha) where the
// accent is light.
Color on_accent_fill(Color usual);
// The same for the words of a screen's main button (primary_plate()).
Color on_main_button(Color usual);
// Words in the accent's colour that lie on a panel.
Color accent_words();

// How the launcher is shown: Settings > Accessibility. It lies over whatever theme is in use.
struct Look
{
    bool large_text = false;    // small text is drawn larger
    bool high_contrast = false; // solid panels, brighter text, an outlined highlight
    bool reduce_motion = false; // nothing drifts, slides or zooms: screens fade
};
inline Look &look()
{
    static Look value;
    return value;
}
// 1 normally, 0 with reduced motion: every slide, zoom and drift is multiplied by it.
inline float motion()
{
    return look().reduce_motion ? 0.0f : 1.0f;
}
// The size text of `size` is drawn at. "Larger text" raises everything under 30 to between 26
// and 30 (26 is the least the console accessibility guidelines ask of text on a 1080p TV).
inline float text_size(float size)
{
    return look().large_text && size < 30.0f ? std::clamp(size * 1.3f, 26.0f, 30.0f) : size;
}

// The baseline that centres text of `size` in a line box of height `line` starting at `top`.
inline float baseline(float top, float line, float size)
{
    return top + line * 0.5f + size * 0.35f;
}

inline bool inside(const Rect &r, float x, float y)
{
    return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

} // namespace pe::ui
