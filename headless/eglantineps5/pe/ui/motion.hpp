// EglantinePS5 - The launcher's motion: the focus snap and the transitions, with their timings.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Every move that answers a press is on one clock: kMoveSeconds, an ease-out, already seen in the first frame. A list's
// scroll, Home's row and what changes beside them keep that time; pages and columns take a little longer, on the same curve.
//
// Every highlight (lists, grids, rows, card choosers, Home's tiles) moves with FocusMotion, in the
// focus style chosen in Settings > Accessibility > Focus motion (FocusStyle): how the highlight
// travels (a spring, a curve, or a jump to the new item), how a list's scroll follows it, and what
// the highlight does as it arrives (grows in, bounces, pulses, leaves a fading ghost on the item it
// left, lifts with a shadow). The effects are drawn by plate_focus() and focus_ring() (widgets.cpp)
// on one clock started by every focus move (motion_spec::focus_moved()). A list's scroll moves on
// the same clock as its highlight, so rows and highlight land together.
// Only the one focused item is marked, and with restraint (as the PS5's own screens): a crisp white
// ring, a soft shadow under it, a small rise. Nothing else glows: not the item it left, not a chosen
// item, not the tiles. At rest it stays still (FocusRest::still, the default); FocusRest::breathe
// lets the ring's brightness breathe very slowly.
// The focus glint (Lift's moment; a style opts in with FocusStyleSpec::glint; Settings > Appearance
// > Focus glint, FocusGlint): on focused art only (Home's card, a game's tile), a ring a few px
// outside it whose gradient turns slowly, growing out and fading in as the focus arrives, and (Ring
// and light) a soft band of light crossing it every 7 s from the focus. Ported from PS5 recreations
// (tokens.hpp kHalo.., kShine..). Off: the plain white ring.
// Reduce motion (Settings > Accessibility): every move is instant and nothing pops, pulses or turns.

#pragma once

#include "pe/core/tween.hpp"
#include "pe/gfx/draw_list.hpp"
#include "pe/ui/tokens.hpp"

#include <cstdint>
#include <span>
#include <string_view>

namespace pe::ui
{

// ---- the focus styles ----
enum class FocusStyle : std::uint8_t
{
    glide,      // PS5-like: the highlight travels on a short spring with a little overshoot
    lift,       // tvOS / Android TV: no travel; the new item grows in place with a shadow
    pulse,      // Switch: jumps at once, bounces, then breathes at rest
    fluent,     // Xbox: 167 ms fast-out-slow-in travel, a glowing double border
    emphasized, // Material 3: a longer 250-400 ms emphasized-decelerate glide
    snap,       // the earlier ease-out-quint 120-160 ms snap (reference)
    count,
};
constexpr int kFocusStyles = static_cast<int>(FocusStyle::count);

// How one kind of coordinate moves to its new place.
struct Travel
{
    enum class Kind : std::uint8_t
    {
        jump,   // at once
        curve,  // over short..long seconds (by distance) on `curve`
        spring, // a damped spring: omega rad/s, zeta (under 1 overshoots)
    };
    Kind kind = Kind::curve;
    float short_s = 0.12f;
    float long_s = 0.16f;
    float (*curve)(float) = nullptr;
    float omega = 30.0f;
    float zeta = 1.0f;
};

struct FocusStyleSpec
{
    const char *id;      // stored in the preferences (launcher/focus_motion)
    const char *name;    // TR() marked
    const char *summary; // TR() marked: one line in the chooser
    Travel highlight;    // the highlight's rectangle (a list's cursor in its window)
    Travel scroll;       // a list scrolling under it
    // The highlight arriving (time since the move): it starts `grow_from` px larger (+) or
    // smaller (-) than its item and springs to it (grow_omega, grow_zeta), fading in over fade_in s.
    float grow_from = 0.0f;
    float grow_omega = 30.0f;
    float grow_zeta = 1.0f;
    float fade_in = 0.0f;
    // The item it left: its highlight fades out where it was over `ghost` s, shrinking ghost_shrink px.
    float ghost = 0.0f;
    float ghost_shrink = 0.0f;
    // At rest: the ring breathes (its glow and brightness) by `breathe` (0..1) every breathe_period s.
    float breathe = 0.0f;
    float breathe_period = 1.0f;
    float ring = 1.0f;        // the ring's thickness (x 3 px)
    bool inner_line = false;  // a thin dark line inside the ring (Fluent's double border)
    float glow = 0.0f;        // a soft halo in the accent round the ring (0..1)
    float shadow = 0.0f;      // a lift shadow under the highlight (0..1)
    // The focused item takes the lighter focus fill and its text brightens. false (Lift): it keeps
    // exactly its own colours; focus is its rise, the shadow and the white ring (plate_fill() draws
    // nothing, focus_tint() is 0). High contrast keeps its own dark fill and outline.
    bool fill = true;
    // Focused art (Home's card, a tile) takes the focus glint's ring (FocusGlint) for its own.
    bool glint = false;
    // Home's buttons and tiles: how much the focused one grows (scale - 1) and the spring of each
    // item's focus (its fill, its growth).
    float lift = 0.035f;
    float item_omega = 20.0f;
    float item_zeta = 1.0f;
};

// The focused item while it keeps the focus (timings in tokens.hpp, kRest..).
enum class FocusRest : std::uint8_t
{
    still,   // nothing moves: the ring, the shadow, the rise (the default)
    breathe, // the ring's brightness breathes very slowly
};

namespace motion_spec
{
std::span<const FocusStyleSpec> styles();
// The style in use (the first, glide, unless set).
const FocusStyleSpec &style();
FocusStyle style_index();
void set_style(FocusStyle style);
// By its id; "" or an unknown id: the default (default_style()). False for an unknown non-empty id.
bool set_style(std::string_view id);
// The style a new install moves in (Lift).
FocusStyle default_style();

// How long a focus move of `distance` px takes on `travel`'s curve (0 for a jump or a spring).
float travel_seconds(const Travel &travel, float distance);
// The highlight's: how long a focus move of `distance` px takes, and its curve.
float snap_seconds(float distance);
float snap_curve(float t);
// For the PC preview's before/after: the highlight moves on the old critically damped spring
// (theme cursor_spring) instead of the style. Never set on the console.
bool &legacy_spring();
// For the PC preview's before/after: focused items change colour (the focus fill) in every style,
// as Lift did before it lost its fill. Never set on the console.
bool &legacy_fill();
// What the focused item does at rest (FocusRest::still unless set).
FocusRest &rest();
// Settings > Appearance > Focus glint: the focused art's frame where the style has one
// (FocusStyleSpec::glint) and high contrast is off (glint_shown()).
enum class FocusGlint : std::uint8_t
{
    ring_light, // the turning ring and the band of light every 7 s (the default)
    ring,       // the turning ring only
    off,        // the plain white ring
    count,
};
FocusGlint &focus_glint();
bool glint_shown();
// The focused art changed (Home's row slid to another game): its ring arrives again and its clock
// starts again (focus_moved() does it too).
void art_refocused();

// The focus moved (a list, a highlight going to another item): starts the arrival effects, and
// the highlight drawn last frame becomes the ghost that fades where it was.
void focus_moved();
// Once a frame, before the screens draw.
void tick(float dt);

// What the highlight drawn this frame looks like (widgets.cpp draws it).
struct FocusFx
{
    float inflate = 0.0f;     // px beyond its item (negative: inside)
    float alpha = 1.0f;       // the fill's and the ring's opacity
    float ring = 1.0f;        // ring thickness (x 3 px)
    float ring_alpha = 1.0f;  // the ring's brightness (breathing)
    bool inner_line = false;
    float glow = 0.0f;
    float shadow = 0.0f;
    bool ghost = false;       // the item it left, fading
    gfx::Rect ghost_rect{};
    float ghost_radius = 0.0f;
    float ghost_alpha = 0.0f;
    float ghost_inflate = 0.0f;
    float focus_age = 0.0f;   // s since the focused item got the focus (the glint's clock)
    float age = 10.0f;        // s since the focus went to another item (Home's row sliding under it does not count)
    bool glint_moves = false; // the glint moves (motion on): else its ring shows at rest
};
FocusFx fx();
// The painted looks' highlight is one mark of bright paint, and it travels (Lift: kMoveSeconds on an ease-out; the other
// styles as they do in Classic). What lies on it takes the ink by how much of it the mark covers in this frame, so words
// and mark can never be apart. paint_in_place(): the other way it could move, to compare on the PC (PE_PAINT_MOVE=place):
// the mark is brushed on where it goes, and gone at once where it was.
float paint_ink(const gfx::Rect &item);
float paint_laid(); // 0..1: how much of the mark is brushed on (1 while it travels)
bool &paint_in_place();
// ---- the one clock: a move that answers a press takes this long, everywhere, and is on its way in the first frame ----
inline constexpr float kMoveSeconds = 0.15f;
inline constexpr float kFrame = 1.0f / 60.0f;
// Whatever goes along with the highlight (a list's scroll, a picture changing): the style's scroll.
float follow_seconds(float distance);
float follow_curve(float t);
// Words and pictures that change with what is chosen: never gone, only a little faint for the length of the move.
float swap_in(float age);
// Whether a focused item's colour changes (its fill, its text): the style's `fill`, or high contrast.
bool focus_colours();
// `focus` (0..1) for mixing a focused item's colours: 0 when focus_colours() is false.
float focus_tint(float focus);
// The highlight was drawn at r this frame (the next move's ghost).
void drawn(const gfx::Rect &r, float radius);
// Focused art with the glint was drawn this frame (an item not drawn the frame before arrives
// again: a screen coming back opens on the ring's arrival, not in the middle of a cycle).
void glint_drawn();
// How much of `item` the ring at `ring` is on, 0..1: 1 once it has arrived. What an item's own
// border gives way by: a focused item has one border, the ring.
float ring_share(const gfx::Rect &ring, const gfx::Rect &item);
// The same for the highlight as last drawn (0 when none was).
float ring_share(const gfx::Rect &item);

// Everything above that changes with the focus, for a scene with a highlight of its own (a small
// preview, pe/ui/preview.hpp): while a FocusScope is alive the functions here are the scene's.
struct FocusState
{
    FocusStyle style = FocusStyle::lift;
    FocusGlint glint = FocusGlint::ring_light;
    FocusRest rest = FocusRest::still;
    float since_move = 10.0f;
    float clock = 0.0f;
    bool drawn_now = false, drawn_before = false;
    gfx::Rect drawn_rect{}, drawn_before_rect{};
    float drawn_radius = 0.0f, drawn_before_radius = 0.0f;
    bool ghost = false;
    gfx::Rect ghost_rect{};
    float ghost_radius = 0.0f;
    float breathe_phase = 0.0f;
    float focus_clock = 0.0f;
    bool glint_seen = false;
};
class FocusScope
{
  public:
    explicit FocusScope(FocusState &scene);
    ~FocusScope();
    FocusScope(const FocusScope &) = delete;
    FocusScope &operator=(const FocusScope &) = delete;

  private:
    FocusState &scene_;
};
} // namespace motion_spec

// One scalar on the focus motion (a list's scroll, a highlight's coordinate).
struct FocusMotion
{
    // `scroll`: a list's scroll (moves on the style's scroll travel), else a highlight coordinate.
    explicit FocusMotion(bool scroll = false) : scroll_role_(scroll)
    {
    }
    void snap(float v);
    // Moves to v: over `seconds` on a curve style (from the distance when negative).
    void to(float v, float seconds = -1.0f);
    // The same, timed as a move of `distance` px would be (a list: both its motions on one clock).
    void to_like(float v, float distance);
    // The same move, its end moved a little: keeps its clock (tween::Snap::retarget).
    void retarget(float v);
    void update(float dt);
    float value() const;
    float target() const
    {
        return target_;
    }
    bool moving() const;

  private:
    enum class Mode : std::uint8_t
    {
        still,
        curve,
        spring,
    };
    const Travel &travel() const;
    bool scroll_role_ = false;
    Mode mode_ = Mode::still;
    float target_ = 0.0f;
    float (*curve_)(float) = nullptr;
    tween::Snap snap_;
    tween::DampedSpring spring_;
};

// A rectangle (and its corner radius) on the focus motion: where a highlight is drawn. A move
// changes position and size together on one clock, so the ring never stretches unevenly.
struct RectMotion
{
    void snap(const gfx::Rect &r, float radius);
    // Moves to r; `seconds` < 0: from the distance the centre travels.
    void to(const gfx::Rect &r, float radius, float seconds = -1.0f);
    // The item it is on, or going to, is now at r: the same move.
    void follow(const gfx::Rect &r, float radius);
    void update(float dt);
    gfx::Rect rect() const;
    float radius() const;
    bool moving() const;
    // The duration a move to r would take (for a list scrolling with it).
    float seconds_to(const gfx::Rect &r) const;

  private:
    FocusMotion x_, y_, w_, h_, radius_;
};

// A two-state transition (closed 0 .. open 1) on a fixed duration and curve: a column sliding
// away, a dialog rising, a check drawing in. Reversing midway runs back from where it is, at the
// same speed. With reduce motion, slide() is 0 and the change is a fade (fade() still runs).
struct Transition
{
    float seconds = tok::kSlide;
    tok::Ease curve = tok::kEaseSlide;

    void set(bool open);         // animates toward open (1) or closed (0)
    void jump(bool open);        // no animation
    void update(float dt);
    bool open() const
    {
        return open_;
    }
    bool running() const
    {
        return open_ ? linear_ < 1.0f : linear_ > 0.0f;
    }
    float linear() const
    {
        return linear_;
    }
    // Eased 0..1 (the curve runs forward both ways: a reverse leaves as briskly as it came).
    float value() const;
    // An offset of `distance` px scaled by value(), 0 with reduce motion.
    float slide(float distance) const;
    // 0..1 for opacity: value(), quicker with reduce motion (the whole change becomes a fade).
    float fade() const
    {
        return value();
    }

  private:
    bool open_ = false;
    float linear_ = 0.0f;
};

} // namespace pe::ui
