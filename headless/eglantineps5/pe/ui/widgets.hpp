// EglantinePS5 - Launcher building blocks: backdrop, panels, plates, lists and hints.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/core/strings.hpp"
#include "pe/core/tween.hpp"
#include "pe/ui/motion.hpp"
#include "pe/ui/textures.hpp"
#include "pe/ui/theme.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

namespace pe::ui
{

struct Fonts
{
    const gfx::Font *font = nullptr;
    std::uint32_t texture = 0;
};

// The background: the chosen painting, blurred and darkened (Textures::set_app_background), still.
// Panels are flat over it. In the painted looks the pages show the painting as it is.
class Backdrop
{
  public:
    void update(float dt);
    // dim darkens it further (0 as it is). `scene` 0..1: how much of it is the painting as it is,
    // for the painted looks, whose words all lie on paint.
    void draw(gfx::DrawList &list, const Textures &textures, float dim, float scene = 0.0f) const;
  private:
    float time_ = 0.0f;
};

// What every draw function receives.
struct Canvas
{
    gfx::DrawList &list;
    const Fonts &fonts;
    Textures &textures;
    const Backdrop &backdrop;
    float time = 0.0f; // seconds since the launcher appeared
    gfx::Rect group{}; // the page painted in one go (page_group), empty for none
    // How far what is painted now has been painted (0..1), from which side, and how far it has dried
    // away again: a page coming and going. `still`: its paint does not slide or fade with its words.
    float sweep = 1.0f;
    float drying = 0.0f;
    bool still = false;
    int laid = 0;       // the coats of a page laid so far: each a little after the one before
    bool flat = false;  // no paint for what can be focused (Home, which has a look of its own to come)
    // Home's wide picture under what is drawn, for paint over it (Textures::background): the one
    // before and the one shown (their colours as paint), how far the second has come in, and how
    // much of either covers the app's background.
    std::uint32_t art_before = 0;
    std::uint32_t art_now = 0;
    float art_mix = 1.0f;
    float art_shown = 0.0f;
    float foot_right = 1800.0f; // a character's look: where the hints' line ends (before who stands there)
};

// What lies behind a dialog, in place of the page under it: the background again, a little darker.
inline constexpr float kDialogDim = 0.25f;
// What is painted after it is painted in with it (or dries away: `closing`).
void dialog_backdrop(Canvas &c, float in, bool closing = false);

// ---- text ----
// Sizes are the design's: text is drawn at text_size(size), staying centred on its line.
float text(Canvas &c, std::string_view value, float x, float baseline, float size, Color color,
           Align align = Align::left, float tracking = 0.0f);
// How wide text() draws value.
float text_width(Canvas &c, std::string_view value, float size, float tracking = 0.0f);
// One line, ending in an ellipsis when it would pass max_width.
float text_fit(Canvas &c, std::string_view value, float x, float baseline, float size, Color color,
               float max_width, Align align = Align::left);
// How far the letters of translated text may shrink to fit their place.
constexpr float kShrink = 0.78f;
// One line of the launcher's own text: a translation longer than max_width gets smaller letters
// (down to `least` of size) before an ellipsis cuts it. `weight`: px the letters are grown by.
float text_shrink(Canvas &c, std::string_view value, float x, float baseline, float size,
                  Color color, float max_width, Align align = Align::left, float tracking = 0.0f,
                  float least = kShrink, float weight = 0.0f);
// Up to max_lines wrapped lines; the last one ends in an ellipsis when text remains. With `least`
// under 1 the letters shrink that far first (pass kShrink for the launcher's own text).
void text_block(Canvas &c, std::string_view value, float x, float first_baseline, float size,
                float line_height, Color color, float max_width, int max_lines, float least = 1.0f);
// Where the values of a group of labelled lines start: `column`, or further right when one of
// the labels (drawn from `left`) is longer than the English one.
float value_column(Canvas &c, std::initializer_list<std::string_view> labels, float left,
                   float column, float size, float tracking = 0.0f);

// A warning is marked, not only coloured: a "!" in a ring before the text.
// One line that may be a warning; fitted like text_shrink (the mark's room comes out of max_width).
float notice(Canvas &c, std::string_view value, float x, float baseline, float size, Color color,
             float max_width, bool warning, Align align = Align::left);
// The same for wrapped text (see text_block).
void notice_block(Canvas &c, std::string_view value, float x, float first_baseline, float size,
                  float line_height, Color color, float max_width, int max_lines, bool warning);

// For the PC preview: told of every line of the launcher's own text that had to shrink (scale
// under 1) or was cut short, so a translation that does not fit its place shows up.
using FitReport = void (*)(std::string_view text, float scale, bool cut);
void set_fit_report(FitReport report);

// Baselines of a row's two lines (a name over its detail), centred in a row `height` high from
// `top` at the text size in use: the pair keeps 45% of the smaller size (10 at least) between them,
// so Larger text moves them apart instead of together.
struct TwoLines
{
    float first;
    float second;
};
// `second` false: the row has no second line, so its first is centred alone (second is 0) and no
// room is left for a line that is not there.
TwoLines two_lines(float top, float height, float first_size, float second_size, bool second = true);
// The top of the line after one at `top`: `pitch` further down, or more when its text, drawn at
// `size` (Larger text), needs it (1.45 times the size drawn).
float after(float top, float pitch, float size);
// The first baseline of a block of `lines` lines of `size` text whose last line ends `bottom`
// (descenders included), at the leading text_block uses.
float block_ending_at(float bottom, float size, float line_height, int lines);

// ---- surfaces ----
// A panel: a flat surface in `tint` (made nearly opaque) with at most a hairline edge and a faint
// shadow. (Named for the frosted glass it once was.)
void glass(Canvas &c, const Rect &r, float radius, Color tint, Color edge, float shadow = 1.0f);

// ---- paint: the looks of docs/DESIGN-LANGUAGE.md (nothing of it in the classic look) ----
// Every page is made of these; a look is drawn here and nowhere else. What lies on paint: words in
// the theme's inks (4.5:1 on any painting); on a mark, marks().ink.
//
// A coat over r that words lie on: a wide brush (Bold strokes, One stroke) or a cut shape (Ink).
// It covers all of r and runs out beyond its right side. `which` 0: the lists' colours, 1: the
// details'.
void coat(Canvas &c, const Rect &r, int which = 0);
// The parts of one page are one coat: the whole of `page` is painted here, and panels drawn
// after this inside it are only parted by a thin line of the brush. Until the next dialog_backdrop().
void page_group(Canvas &c, const Rect &page);
// A long single stroke that words lie on straight over the picture: the page bar, the hints.
void strip(Canvas &c, const Rect &r);
// A coat as it is laid (Canvas::sweep, drying), for a page that places its own strokes; with One
// stroke's or Bold strokes' colours, or `own`. Not in high contrast.
struct Stroke
{
    float x, y;          // the middle of its start
    float length, width;
    float tilt = 0.0f;   // px down for each px along
    float dry = 120.0f;
    bool down = false;   // from top to bottom (x: its middle)
};
void lay(Canvas &c, const Stroke &s, int which, float seed);
void lay(Canvas &c, const Stroke &s, Color own, float seed, float rim = 0.25f, float shadow = 0.55f);
// The bright mark behind a word or a row that is chosen, over r and a little more: painted in as
// `on` goes 0..1 (or, `leaving`, drying as it goes 1..0).
void mark(Canvas &c, const Rect &r, float on, bool leaving = false);
// A small stroke in one colour over r: a chip, a filled bar.
void dab(Canvas &c, const Rect &r, Color colour);
// One stroke's light edge round what has the focus.
Color edge_paint();
// On paint the mark says where the focus is, and nothing else is bright. What is chosen or shown without it (the page's
// tab, a chosen card, the row a list waits on) has this line of the same paint under it.
void here_line(Canvas &c, float x, float y, float width, float alpha = 1.0f);
// A thin line of the brush, lighter than what it lies on: along r's longer side.
void brush_line(Canvas &c, const Rect &r, float alpha = 0.16f);
// A track with a stroke that fills it `amount` (0..1) of the way.
void filled_track(Canvas &c, const Rect &track, float amount, Color colour);
// The rule under a heading: a line of the brush in the looks, else the hairline it was.
void heading_rule(Canvas &c, float x, float y, float width);
// How far below its place something that rises is drawn, `in` (0..1, eased) of the way there: from
// `travel` px, in the looks with a small hop past it.
float rise_from(float in, float travel = 32.0f);

// How a focusable surface looks at rest and under the highlight.
struct Plate
{
    float radius;
    Color fill;
    Color edge;
    Color focus_base;  // opaque-ish layer under the gradient (alpha 0: none)
    Color focus_left;  // the highlight gradient
    Color focus_right;
    Color focus_edge;
    bool on_panel = false; // a row on a panel: in the looks nothing of its own, the paint is its ground
    float gap = 0.0f;      // to the row under it (in_group): where the line between them goes
    float lead = 78.0f;    // the bright paint of a row of a panel starts this far before it: outside the panel
    bool ring = false;     // focused, it keeps the ring in the painted looks too (the page bar)
};
// The plate as a row of a list whose rows are `gap` apart: in the looks a thin line of the brush
// lies between them; unchanged otherwise.
Plate in_group(Plate style, float gap);
// Each in the theme in use (theme.hpp), so they are made where they are drawn.
Plate row_plate();    // settings and dialog rows
Plate list_plate();   // library, folder and language rows
Plate button_plate(); // home hero buttons
Plate primary_plate(); // the screen's main action: filled with the accent
Plate tile_plate();   // recently played tiles
Plate nav_plate();    // header navigation
// The surface at rest, with `focus` (0..1) of the highlight blended over it.
void plate(Canvas &c, const Plate &style, const Rect &r, float focus);
// The surface at rest only (lists draw one gliding highlight over their rows).
void plate_rest(Canvas &c, const Plate &style, const Rect &r, bool last = true);
// The item chosen where the focus is not (a quiet plate, no outline).
void plate_marked(Canvas &c, const Plate &style, const Rect &r, float amount = 1.0f);
// The highlight alone: its fill and its outline.
void plate_focus(Canvas &c, const Plate &style, const Rect &r, float amount);
// Its two parts, for surfaces whose fill stays with the item while one outline glides between
// them (Home): the fill under the highlight, and the outline round r.
void plate_fill(Canvas &c, const Plate &style, const Rect &r, float amount);
// At amount 1 the highlight is drawn in the focus style in use (motion.hpp): growing in, a ghost
// on the item it left, breathing. plate_focus() draws all three layers; a highlight drawn in
// layers draws focus_under() before its item (the lift shadow, the glow), then focus_fill() and
// focus_ring(). `art`: the item is a game's art (Home's card, a tile, a cover card): the only
// kind of item that takes the focus glint's frame (motion.hpp, FocusGlint) in place of the ring.
void focus_under(Canvas &c, const Plate &style, const Rect &r);
void focus_fill(Canvas &c, const Plate &style, const Rect &r, float amount);
void focus_ring(Canvas &c, const Plate &style, const Rect &r, float amount, bool art = false);

// One highlight moving between items: its rectangle snaps from the item it was on to the one it
// is going to (position and size) on the focus motion every highlight uses (motion.hpp: a fixed
// 0.12-0.16 s ease-out), and a press while it moves turns it at once toward the new item.
// to() is called where the highlight is drawn, update() once a frame; a highlight that was not
// drawn the frame before appears in place instead of flying in from where it last was.
struct Glide
{
    void to(const Rect &r, float radius = 0.0f);
    void snap(const Rect &r, float radius = 0.0f);
    void follow(const Rect &r, float radius = 0.0f); // the same item, now at r
    void update(float dt);
    // The next to() puts it in place (a new page of items, nothing to glide from).
    void reset()
    {
        placed_ = false;
    }
    bool moving() const
    {
        return motion_.moving();
    }
    Rect rect() const
    {
        return motion_.rect();
    }
    float radius() const
    {
        return motion_.radius();
    }

  private:
    RectMotion motion_;
    bool placed_ = false;
    bool seen_ = false;
};

// A cover (or the app icon while it loads or when there is none), with rounded corners.
void cover(Canvas &c, const std::string &path, const Rect &r, float radius, float shadow = 0.0f);
// An arc from `start` (radians, 0 at the right, clockwise on screen) over `sweep`: a ring that
// fills, or a part of one that turns while something works.
void arc(gfx::DrawList &list, float cx, float cy, float radius, float width, float start, float sweep, Color color);

// A QR code (qr_code.hpp) on white in `box`, with the quiet zone it needs: what a phone scans to
// open an address (Save sync's pairing, Game settings > Art's upload page).
struct QrCode;
void qr_box(gfx::DrawList &list, const Rect &box, const QrCode &qr);

// A controller r.w wide (r.h is 25/36 of that): a faint outline at lit 0, white with its light
// bar glowing at lit 1.
void controller_icon(Canvas &c, const Rect &r, float lit);
// A switch: knob at `position` (0 off .. 1 on).
void toggle(Canvas &c, float right, float cy, float position);
// How far a switch's knob stretches each way while it crosses (the looks; 0 at both ends).
float knob_reach(float position);
// A switch's track and the stroke that fills it (the looks).
void switch_paint(Canvas &c, const Rect &track, float position);
// A bar filled `amount` (0..1) of the way: a download, a reading.
void progress_bar(Canvas &c, const Rect &bar, float amount);
// A level bar ending at `right`: `level` 0..1.
void level_bar(Canvas &c, float right, float cy, float width, float level, float focus);
// "< value >" for an option row; the chevrons appear with focus. Returns the width it took.
float chooser(Canvas &c, std::string_view value, float right, float baseline, float focus,
              Color color);
// The same with the value at the left, from x (a name that Left and Right change), fitted to
// max_width with its chevrons.
float chooser_left(Canvas &c, std::string_view value, float x, float baseline, float focus, Color color,
                   float max_width);

// ---- moving the focus ----
// How the D-pad moves the focus, on every screen and in every dialog:
//  - Up, Down, Left and Right go to the nearest focusable item in that direction, by where the
//    items are drawn, never by their order in a list. Left and Right look only along the same
//    row (items whose heights overlap); Up and Down take an item in the same column (widths
//    overlap) before one beside it. The nearest wins, so nothing is skipped; at an edge the focus
//    stays where it is.
//  - A list of one column (ListView) wraps from its last row to its first and back. Nothing else
//    wraps: not a row of tiles, not two panes, not the page bar.
//  - Left and Right change a value only on a focused control that shows it is one: a level bar,
//    a chooser with its < > chevrons, or a choice of two side by side (Docked | Handheld). There
//    they never move the focus (Up, Down or Circle leave it). Switches change with Cross. On
//    every other item Left and Right only move the focus, or do nothing.
//  - L1 and R1 go to the page before or after in the page bar (Home, Library, Settings, About)
//    wherever it shows. In dialogs, on the pages under Settings and while the keyboard is open
//    they keep their own meaning there (a page of a long list) or do nothing.
//  - Circle goes back: out of a dialog, from a page's right pane to its list, from a page to Home.
//
// The item nearest to items[from] in the direction (dx, dy) (one of them -1 or 1, the other 0);
// items with no width are not focusable. -1 when there is none.
int nearest_item(const Rect *items, int count, int from, int dx, int dy);

// ---- controller hints ----
enum class Pad : std::uint8_t
{
    none,
    cross,
    circle,
    square,
    triangle,
    dpad,
    updown,
    leftright,
    l1,
    r1,
    l2,
    r2,
    touchpad,
    options, // the Options button: three short lines, as printed on the controller
};
struct Hint
{
    Pad button = Pad::none;
    const char *label = ""; // English, marked with TR(): draw_hints translates it
    Pad second = Pad::none; // a pair such as L1 R1
    bool after_triangle = false; // a bar orders by button; this one stands after Triangle's (a game's achievements)
};
float pad_width(Pad button, float size);
void draw_pad(Canvas &c, Pad button, float x, float cy, float size, float alpha = 1.0f);
// The one element that names a button anywhere in the launcher (hint bars, dialogs, a row's
// "Square Reset", the tabs' L1/R1): its glyph (draw_pad, or a pair such as L1 R1), the gap after
// it, and its label in `color`, centred on cy from x. `dim` draws it as not usable now. Restyle
// it here (the glyphs' art is draw_pad's) and every place follows. Returns its width; with
// `draw` false it only measures.
// Its sizes come only from the variants below (one per place it is used), so a new glyph set or
// spacing is a change here and in draw_pad, never at a screen.
struct ButtonHintStyle
{
    float glyph = 28.0f;    // the glyph's size
    float gap = 12.0f;      // glyph to label
    float pair_gap = 8.0f;  // between the two glyphs of a pair
    float text = 0.0f;      // the label's size; 0: the theme's small size
    bool dim = false;       // faded: not usable now
    float pop = 0.0f;       // 0..1: the glyph pops a little while its button is held (no box round it)

    // The hint bar's in the painted looks: larger, as all of their words.
    static constexpr ButtonHintStyle painted_hints()
    {
        ButtonHintStyle style;
        style.glyph = 32.0f;
        style.text = 25.0f;
        return style;
    }
    // The hint bar's and dialogs' hints (draw_hints).
    static constexpr ButtonHintStyle hints()
    {
        return {};
    }
    // The glyphs beside the page bar's names (tab_bar.cpp).
    static constexpr ButtonHintStyle page_bar(float held = 0.0f)
    {
        ButtonHintStyle style;
        style.glyph = 24.0f;
        style.gap = 16.0f;
        style.pop = held;
        return style;
    }
    // The glyphs beside the tabs inside a page (tab_bar.cpp).
    static constexpr ButtonHintStyle tabs(bool dim = false)
    {
        ButtonHintStyle style;
        style.glyph = 26.0f;
        style.gap = 24.0f;
        style.dim = dim;
        return style;
    }
};
float button_hint(Canvas &c, const Hint &hint, float x, float cy, Color color, const ButtonHintStyle &style = {},
                  bool draw = true);
// The width of its glyphs alone (no label), for laying out round them without a Canvas.
float button_glyphs_width(const Hint &hint, const ButtonHintStyle &style);
// Hints left to right from x with their icons centred on cy; returns the width used. They are
// drawn smaller when they would pass max_width (0: no limit).
float draw_hints(Canvas &c, const Hint *hints, int count, float x, float cy, Color color,
                 float max_width = 0.0f, const ButtonHintStyle &style = ButtonHintStyle::hints());

// "3 OF 12" under a list.
std::string list_position(int selected, int count);

// ---- lists ----
// A scrolling list of equal rows: the selection keeps inside the window, the scroll and the
// highlight follow it on the focus motion (motion.hpp), one clock for both, so the rows and the
// highlight land on the same frame.
struct ListView
{
    int count = 0;
    int selected = 0;
    int visible = 7;
    float pitch = 88.0f; // row to row
    bool wrap = true;

    void reset(int new_count, int new_selected);
    // Moves by one row (wrapping) or by a page (stopping at the ends); true when it moved.
    bool move(int delta);
    bool page(int delta);
    void update(float dt);
    // Scroll offset and highlight position in pixels from the first row. The highlight moves in
    // the window (cursor() - scroll() is where it is drawn): it eases from row to row there, and
    // when the list scrolls it stays at the window's edge while the rows move under it, so it never
    // runs ahead of the list or past the edge and back.
    float scroll() const
    {
        return scroll_.value();
    }
    float cursor() const
    {
        return scroll_.value() + cursor_.value();
    }
    // The range of rows that can be seen this frame.
    int first_row() const;
    int last_row() const;
    // 0..1: how far a row is inside the window (rows fade at its edges).
    float row_alpha(int row, float row_height) const;
    // 0..1 position and size of the scroll thumb.
    float thumb() const;

  private:
    void follow();
    int top_ = 0;
    FocusMotion scroll_{true};
    FocusMotion cursor_; // in the window: 0 at its first row
};
// The scroll bar of a list at (x, y) with the window's height.
// A scroll bar's thumb as a thin stroke (the looks).
void scroll_stroke(Canvas &c, const Rect &thumb);
void scrollbar(Canvas &c, const ListView &view, float x, float y, float height);

} // namespace pe::ui
