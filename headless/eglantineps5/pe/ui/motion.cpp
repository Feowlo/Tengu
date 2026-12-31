// EglantinePS5 - The launcher's motion: the focus snap and the transitions, with their timings.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/motion.hpp"

#include "pe/core/strings.hpp"
#include "pe/ui/theme.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace pe::ui
{

namespace motion_spec
{

namespace
{

float quint(float t)
{
    return tween::quint_out(t);
}
float cubic(float t)
{
    return tween::cubic_out(t);
}
// Fluent's "fast out, slow in" (entering): cubic-bezier(0, 0, 0, 1).
float fluent_curve(float t)
{
    return tween::cubic_bezier(0.0f, 0.0f, 0.0f, 1.0f, t);
}
// Material 3's emphasized decelerate: cubic-bezier(0.05, 0.7, 0.1, 1).
float emphasized_curve(float t)
{
    return tween::cubic_bezier(0.05f, 0.7f, 0.1f, 1.0f, t);
}

using K = Travel::Kind;

FocusStyleSpec make_glide()
{
    FocusStyleSpec s{};
    s.id = "glide";
    s.name = TR("Glide");
    s.summary = TR("Springs to the next item with a small bounce, as on PS5.");
    // About 1 % overshoot: a give, not a wobble (a list scrolls on it too).
    s.highlight = {K::spring, 0.0f, 0.0f, nullptr, 34.0f, 0.82f};
    s.scroll = s.highlight; // one spring for both: rows and highlight land together
    s.glow = 0.35f;
    s.shadow = 0.45f;
    s.lift = 0.06f;
    s.item_omega = 26.0f;
    s.item_zeta = 0.7f;
    return s;
}
FocusStyleSpec make_lift()
{
    FocusStyleSpec s{};
    s.id = "lift";
    s.name = TR("Lift");
    s.summary = TR("The item you move to rises in place with a shadow (Apple TV).");
    s.highlight = {K::jump};
    s.scroll = {K::curve, kMoveSeconds, kMoveSeconds, cubic};
    s.grow_from = -8.0f; // (it rises and stays: a bounce at every step was restless)
    s.grow_omega = 36.0f;
    s.grow_zeta = 1.0f;
    s.fade_in = 0.06f;
    // No ghost: the item it left shows nothing as it goes (only the focused item is marked).
    s.shadow = 0.75f;
    s.fill = false; // no lighter plate: the item keeps its colours (the user's choice on the TV)
    s.glint = true; // its moment: focused art takes the turning ring (and the light), as on PS5
    s.lift = 0.04f;
    s.item_omega = 30.0f;
    s.item_zeta = 1.0f;
    return s;
}
FocusStyleSpec make_pulse()
{
    FocusStyleSpec s{};
    s.id = "pulse";
    s.name = TR("Pulse");
    s.summary = TR("Jumps at once, bounces, then gently pulses.");
    s.highlight = {K::jump};
    s.scroll = {K::curve, 0.10f, 0.14f, cubic};
    s.grow_from = 9.0f;
    s.grow_omega = 42.0f;
    s.grow_zeta = 0.3f;
    s.breathe = 0.6f;
    s.breathe_period = 1.0f; // 0.5 s each way
    s.ring = 1.5f;
    s.glow = 0.5f;
    s.lift = 0.0f;
    s.item_omega = 30.0f;
    return s;
}
FocusStyleSpec make_fluent()
{
    FocusStyleSpec s{};
    s.id = "fluent";
    s.name = TR("Fluent");
    s.summary = TR("A quick 167 ms glide with a glowing double border (Xbox).");
    s.highlight = {K::curve, 0.15f, 0.20f, fluent_curve};
    s.scroll = s.highlight;
    s.ring = 0.67f; // 2 px, with a 1 px line inside
    s.inner_line = true;
    s.glow = 0.55f;
    s.breathe = 0.25f;
    s.breathe_period = 2.0f;
    s.lift = 0.04f;
    s.item_omega = 28.0f;
    return s;
}
FocusStyleSpec make_emphasized()
{
    FocusStyleSpec s{};
    s.id = "emphasized";
    s.name = TR("Emphasized");
    s.summary = TR("A longer glide that slows softly into place (Material).");
    s.highlight = {K::curve, 0.25f, 0.40f, emphasized_curve};
    s.scroll = s.highlight;
    s.glow = 0.2f;
    s.shadow = 0.3f;
    s.lift = 0.08f;
    s.item_omega = 26.5f;
    s.item_zeta = 0.9f;
    return s;
}
FocusStyleSpec make_snap()
{
    FocusStyleSpec s{};
    s.id = "snap";
    s.name = TR("Snap");
    s.summary = TR("A short, crisp move without a bounce.");
    s.highlight = {K::curve, tok::kSnapShort, tok::kSnapLong, quint};
    s.scroll = s.highlight;
    s.lift = 0.035f;
    s.item_omega = 20.0f;
    return s;
}

const std::array<FocusStyleSpec, kFocusStyles> &table()
{
    static const std::array<FocusStyleSpec, kFocusStyles> value{make_glide(),  make_lift(),       make_pulse(),
                                                                make_fluent(), make_emphasized(), make_snap()};
    return value;
}

FocusStyle current = FocusStyle::lift; // the default (the user chose Lift on the TV, 2026-12-18)

// The arrival clock and the ghost.
float since_move = 10.0f;
float clock = 0.0f;
bool drawn_now = false, drawn_before = false;
gfx::Rect drawn_rect{}, drawn_before_rect{};
float drawn_radius = 0.0f, drawn_before_radius = 0.0f;
bool ghost = false;
gfx::Rect ghost_rect{};
float ghost_radius = 0.0f;

// The focus at rest (FocusRest::breathe), restarted by every move: the breath's phase (0..1,
// negative while it waits for kRestDelay).
FocusRest rest_now = FocusRest::still;
float breathe_phase = 0.0f;

// The focus glint: its clock (s since the focused art got the focus), the setting, and whether
// focused art was drawn last frame.
float focus_clock = 0.0f;
FocusGlint glint_now = FocusGlint::ring_light;
bool glint_seen_now = false;

constexpr float kTau = 6.2831853f;

bool rest_moves()
{
    return rest_now == FocusRest::breathe && motion() > 0.0f && !legacy_spring() && !look().high_contrast;
}

// 1 at the breath's peak (as the focus arrives), 0 at its low.
float breath()
{
    return 0.5f + 0.5f * std::cos(kTau * std::max(0.0f, breathe_phase));
}

} // namespace

float ring_share(const gfx::Rect &ring, const gfx::Rect &item)
{
    const float w = std::min(ring.x + ring.w, item.x + item.w) - std::max(ring.x, item.x);
    const float h = std::min(ring.y + ring.h, item.y + item.h) - std::max(ring.y, item.y);
    if (w <= 0.0f || h <= 0.0f)
        return 0.0f;
    const float part = w * h / std::max(1.0f, std::max(ring.w * ring.h, item.w * item.h));
    const float t = tween::clamp01((part - 0.4f) / 0.5f);
    return t * t * (3.0f - 2.0f * t);
}

float ring_share(const gfx::Rect &item)
{
    return drawn_before ? ring_share(drawn_before_rect, item) : 0.0f;
}

namespace
{
void exchange(FocusState &s)
{
    std::swap(s.style, current);
    std::swap(s.glint, glint_now);
    std::swap(s.rest, rest_now);
    std::swap(s.since_move, since_move);
    std::swap(s.clock, clock);
    std::swap(s.drawn_now, drawn_now);
    std::swap(s.drawn_before, drawn_before);
    std::swap(s.drawn_rect, drawn_rect);
    std::swap(s.drawn_before_rect, drawn_before_rect);
    std::swap(s.drawn_radius, drawn_radius);
    std::swap(s.drawn_before_radius, drawn_before_radius);
    std::swap(s.ghost, ghost);
    std::swap(s.ghost_rect, ghost_rect);
    std::swap(s.ghost_radius, ghost_radius);
    std::swap(s.breathe_phase, breathe_phase);
    std::swap(s.focus_clock, focus_clock);
    std::swap(s.glint_seen, glint_seen_now);
}
} // namespace

FocusScope::FocusScope(FocusState &scene) : scene_(scene)
{
    exchange(scene_);
}

FocusScope::~FocusScope()
{
    exchange(scene_);
}

std::span<const FocusStyleSpec> styles()
{
    return table();
}

const FocusStyleSpec &style()
{
    // The painted looks: their mark is one thing, so it goes to the next item instead of appearing there.
    if (current == FocusStyle::lift && crafted())
    {
        const auto made = [](bool travels) {
            FocusStyleSpec s = make_lift();
            s.highlight = travels ? s.scroll : Travel{K::jump};
            s.grow_from = 0.0f;
            s.fade_in = 0.0f;
            return s;
        };
        static const FocusStyleSpec there = made(true), in_place = made(false);
        return paint_in_place() ? in_place : there;
    }
    return table()[static_cast<std::size_t>(current)];
}

FocusStyle style_index()
{
    return current;
}

void set_style(FocusStyle style)
{
    if (style < FocusStyle::count)
        current = style;
}

bool set_style(std::string_view id)
{
    for (int i = 0; i < kFocusStyles; ++i)
        if (id == table()[static_cast<std::size_t>(i)].id)
        {
            current = static_cast<FocusStyle>(i);
            return true;
        }
    current = default_style();
    return id.empty();
}

FocusStyle default_style()
{
    return FocusStyle::lift; // the user chose Lift on the TV, 2026-12-18
}

float travel_seconds(const Travel &travel, float distance)
{
    if (travel.kind != Travel::Kind::curve)
        return 0.0f;
    const float t = tween::clamp01(std::fabs(distance) / tok::kSnapFar);
    return tween::lerp(travel.short_s, travel.long_s, t);
}

float snap_seconds(float distance)
{
    return travel_seconds(style().highlight, distance);
}

float snap_curve(float t)
{
    const Travel &travel = style().highlight;
    return travel.curve != nullptr ? travel.curve(t) : tok::ease(tok::kEaseSnap, t);
}

bool &legacy_spring()
{
    static bool value = false;
    return value;
}

void focus_moved()
{
    if (since_move <= 0.0f)
        return; // moved again in the same frame: the ghost is already taken
    since_move = 0.0f;
    ghost = drawn_before;
    ghost_rect = drawn_before_rect;
    ghost_radius = drawn_before_radius;
    breathe_phase = -tok::kRestDelay / tok::kBreathePeriod;
    art_refocused();
}

void art_refocused()
{
    focus_clock = 0.0f;
}

FocusGlint &focus_glint()
{
    return glint_now;
}

bool glint_shown()
{
    return style().glint && glint_now != FocusGlint::off && !legacy_spring() && !look().high_contrast;
}

void glint_drawn()
{
    glint_seen_now = true;
}

void tick(float dt)
{
    since_move = std::min(since_move + dt, 10.0f);
    clock += dt;
    if (clock > 3600.0f)
        clock = 0.0f;
    breathe_phase += dt / tok::kBreathePeriod;
    if (breathe_phase >= 1.0f)
        breathe_phase -= 1.0f;
    // The glint's clock, from the focus; it starts again when focused art shows again. 2800 s: a
    // whole number of its 7 s and 4 s cycles.
    focus_clock += dt;
    if (focus_clock >= 2800.0f)
        focus_clock -= 2800.0f;
    if (!glint_seen_now)
        focus_clock = 0.0f;
    glint_seen_now = false;
    drawn_before = drawn_now;
    drawn_before_rect = drawn_rect;
    drawn_before_radius = drawn_radius;
    drawn_now = false;
}

void drawn(const gfx::Rect &r, float radius)
{
    drawn_now = true;
    drawn_rect = r;
    drawn_radius = radius;
}

bool &legacy_fill()
{
    static bool value = false;
    return value;
}

FocusRest &rest()
{
    return rest_now;
}

float paint_ink(const gfx::Rect &item)
{
    if (!painted())
        return 0.0f;
    if (!drawn_now && !drawn_before)
        return 0.0f;
    const gfx::Rect &mark = drawn_now ? drawn_rect : drawn_before_rect;
    const float w = std::min(mark.x + mark.w, item.x + item.w) - std::max(mark.x, item.x);
    const float h = std::min(mark.y + mark.h, item.y + item.h) - std::max(mark.y, item.y);
    if (w <= 0.0f || h <= 0.0f || item.w <= 0.0f || item.h <= 0.0f)
        return 0.0f;
    const float t = tween::clamp01((w * h / (item.w * item.h) - 0.36f) / 0.10f); // (once it is behind the words, and quickly)
    return t * t * (3.0f - 2.0f * t) * tween::clamp01(paint_laid() * 3.0f - 0.6f);
}

float paint_laid()
{
    if (motion() <= 0.0f || !paint_in_place())
        return 1.0f;
    return 0.30f + 0.70f * tween::cubic_out((since_move + kFrame) / 0.13f);
}

bool &paint_in_place()
{
    static bool value = [] {
        const char *const wanted = std::getenv("PE_PAINT_MOVE");
        return wanted != nullptr && std::string_view{wanted} == "place";
    }();
    return value;
}

float follow_seconds(float distance)
{
    const float t = travel_seconds(style().scroll, distance);
    return t > 0.0f ? t : kMoveSeconds;
}

float follow_curve(float t)
{
    const Travel &travel = style().scroll;
    return travel.curve != nullptr ? travel.curve(t) : cubic(t);
}

float swap_in(float age)
{
    return motion() > 0.0f ? 0.6f + 0.4f * tween::cubic_out(age / kMoveSeconds) : 1.0f;
}

bool focus_colours()
{
    return style().fill || look().high_contrast || legacy_fill();
}

float focus_tint(float focus)
{
    return focus_colours() ? focus : 0.0f;
}

FocusFx fx()
{
    const FocusStyleSpec &s = style();
    FocusFx out;
    out.ring = s.ring;
    out.inner_line = s.inner_line;
    out.glow = s.glow;
    out.shadow = s.shadow;
    if (motion() <= 0.0f || legacy_spring())
        return out; // the look stays; nothing moves
    const float t = since_move;
    if (s.grow_from != 0.0f)
        out.inflate = s.grow_from * (1.0f - tween::spring_step(s.grow_omega, s.grow_zeta, t));
    if (s.fade_in > 0.0f)
        out.alpha = 0.45f + 0.55f * tween::cubic_out(t / s.fade_in); // seen from the first frame
    if (s.breathe > 0.0f)
    {
        // 1 at the move, then a slow swell: brightness and glow together.
        const float wave = 0.5f + 0.5f * std::cos(6.2831853f * clock / s.breathe_period);
        const float settle = tween::clamp01((t - 0.15f) / 0.3f);
        out.ring_alpha = 1.0f - 0.45f * s.breathe * wave * settle;
        out.glow = s.glow * (1.0f - 0.6f * s.breathe * wave * settle);
    }
    if (s.ghost > 0.0f && ghost && t < s.ghost)
    {
        const float p = t / s.ghost;
        out.ghost = true;
        out.ghost_rect = ghost_rect;
        out.ghost_radius = ghost_radius;
        out.ghost_alpha = 0.7f * (1.0f - tween::cubic_out(p)); // already giving way on the first frame
        out.ghost_inflate = -s.ghost_shrink * tween::cubic_out(p);
    }
    if (rest_moves())
    {
        // At rest: the ring dims a little, slowly, and comes back.
        out.ring_alpha *= 1.0f - tok::kBreatheRing * (1.0f - breath());
    }
    out.focus_age = focus_clock;
    out.age = since_move;
    out.glint_moves = true;
    return out;
}

} // namespace motion_spec

// ---------------------------------------------------------------- FocusMotion

const Travel &FocusMotion::travel() const
{
    static Travel legacy;
    if (motion_spec::legacy_spring())
    {
        legacy = {Travel::Kind::spring, 0.0f, 0.0f, nullptr, th().cursor_spring, 1.0f};
        return legacy;
    }
    return scroll_role_ ? motion_spec::style().scroll : motion_spec::style().highlight;
}

void FocusMotion::snap(float v)
{
    target_ = v;
    mode_ = Mode::still;
    snap_.snap(v);
    spring_.snap(v);
}

void FocusMotion::to_like(float v, float distance)
{
    to(v, motion_spec::travel_seconds(travel(), distance));
}

void FocusMotion::to(float v, float seconds)
{
    const Travel &how = travel();
    if (motion() <= 0.0f || how.kind == Travel::Kind::jump)
    {
        snap(v);
        return;
    }
    if (v == target_ && moving())
        return;
    const float now = value();
    target_ = v;
    if (how.kind == Travel::Kind::spring)
    {
        if (mode_ != Mode::spring)
        {
            spring_.value = now;
            spring_.velocity = 0.0f;
        }
        spring_.target = v;
        mode_ = Mode::spring;
        return;
    }
    if (seconds < 0.0f)
        seconds = motion_spec::travel_seconds(how, v - now);
    snap_.snap(now);
    curve_ = how.curve != nullptr ? how.curve : motion_spec::snap_curve;
    snap_.to(v, seconds);
    mode_ = snap_.moving() ? Mode::curve : Mode::still;
    if (mode_ == Mode::still)
        snap(v);
}

void FocusMotion::retarget(float v)
{
    if (motion() <= 0.0f)
    {
        snap(v);
        return;
    }
    switch (mode_)
    {
    case Mode::spring:
        target_ = v;
        spring_.target = v;
        return;
    case Mode::curve:
        target_ = v;
        snap_.retarget(v, curve_(snap_.progress()));
        return;
    default:
        snap(v);
        return;
    }
}

void FocusMotion::update(float dt)
{
    switch (mode_)
    {
    case Mode::spring:
    {
        const Travel &how = travel();
        spring_.update(dt, how.kind == Travel::Kind::spring ? how.omega : 30.0f,
                       how.kind == Travel::Kind::spring ? how.zeta : 1.0f);
        if (spring_.settled())
            snap(target_);
        return;
    }
    case Mode::curve:
        snap_.update(dt, curve_);
        if (!snap_.moving())
            snap(target_);
        return;
    default:
        return;
    }
}

float FocusMotion::value() const
{
    switch (mode_)
    {
    case Mode::spring:
        return spring_.value;
    case Mode::curve:
        return snap_.value;
    default:
        return target_;
    }
}

bool FocusMotion::moving() const
{
    return mode_ != Mode::still;
}

// ---------------------------------------------------------------- RectMotion

void RectMotion::snap(const gfx::Rect &r, float radius)
{
    x_.snap(r.x);
    y_.snap(r.y);
    w_.snap(r.w);
    h_.snap(r.h);
    radius_.snap(radius);
}

float RectMotion::seconds_to(const gfx::Rect &r) const
{
    const float dx = (r.x + r.w * 0.5f) - (x_.value() + w_.value() * 0.5f);
    const float dy = (r.y + r.h * 0.5f) - (y_.value() + h_.value() * 0.5f);
    return motion_spec::snap_seconds(std::sqrt(dx * dx + dy * dy));
}

void RectMotion::to(const gfx::Rect &r, float radius, float seconds)
{
    if (r.x == x_.target() && r.y == y_.target() && r.w == w_.target() && r.h == h_.target() &&
        radius == radius_.target())
        return;
    // The item it is going to grew or moved a little (a lift, a press): the same move, landing
    // on time where the item now is.
    const float dx = (r.x + r.w * 0.5f) - (x_.target() + w_.target() * 0.5f);
    const float dy = (r.y + r.h * 0.5f) - (y_.target() + h_.target() * 0.5f);
    if (seconds < 0.0f && dx * dx + dy * dy < 24.0f * 24.0f && std::fabs(r.w - w_.target()) < 48.0f &&
        std::fabs(r.h - h_.target()) < 48.0f)
    {
        x_.retarget(r.x);
        y_.retarget(r.y);
        w_.retarget(r.w);
        h_.retarget(r.h);
        radius_.retarget(radius);
        return;
    }
    motion_spec::focus_moved();
    if (seconds < 0.0f)
        seconds = seconds_to(r);
    const bool leaves = x_.value() != r.x || y_.value() != r.y || w_.value() != r.w || h_.value() != r.h;
    // One clock for every coordinate: they leave and land together.
    x_.to(r.x, seconds);
    y_.to(r.y, seconds);
    w_.to(r.w, seconds);
    h_.to(r.h, seconds);
    radius_.to(radius, seconds);
    // It is told where to go as it is drawn, after this frame's update(): its first step is seen now, not a frame late.
    if (leaves)
        update(motion_spec::kFrame);
}

void RectMotion::follow(const gfx::Rect &r, float radius)
{
    x_.retarget(r.x);
    y_.retarget(r.y);
    w_.retarget(r.w);
    h_.retarget(r.h);
    radius_.retarget(radius);
}

void RectMotion::update(float dt)
{
    x_.update(dt);
    y_.update(dt);
    w_.update(dt);
    h_.update(dt);
    radius_.update(dt);
}

gfx::Rect RectMotion::rect() const
{
    return {x_.value(), y_.value(), w_.value(), h_.value()};
}

float RectMotion::radius() const
{
    return radius_.value();
}

bool RectMotion::moving() const
{
    return x_.moving() || y_.moving() || w_.moving() || h_.moving() || radius_.moving();
}

// ---------------------------------------------------------------- Transition

namespace
{
// The t at which ease(curve, t) is y (the curves are increasing).
float inverse(tok::Ease curve, float y)
{
    float low = 0.0f, high = 1.0f;
    for (int i = 0; i < 24; ++i)
    {
        const float mid = 0.5f * (low + high);
        (tok::ease(curve, mid) < y ? low : high) = mid;
    }
    return 0.5f * (low + high);
}
} // namespace

float Transition::value() const
{
    // Opening runs the curve from 0; closing runs it from 1, so both start briskly.
    return open_ ? tok::ease(curve, linear_) : 1.0f - tok::ease(curve, 1.0f - linear_);
}

void Transition::set(bool open)
{
    if (open == open_)
        return;
    // Keep the value where it is and run the other way from there.
    const float now = value();
    open_ = open;
    linear_ = open_ ? inverse(curve, now) : 1.0f - inverse(curve, 1.0f - now);
}

void Transition::jump(bool open)
{
    open_ = open;
    linear_ = open ? 1.0f : 0.0f;
}

void Transition::update(float dt)
{
    // Reduce motion: the change is a quick fade (slide() is 0), not an instant cut.
    const float length = motion() <= 0.0f ? std::min(seconds, tok::kFadeQuick) : seconds;
    const float step = length > 0.0f ? dt / length : 1.0f;
    linear_ = std::clamp(linear_ + (open_ ? step : -step), 0.0f, 1.0f);
}

float Transition::slide(float distance) const
{
    return distance * value() * motion();
}

} // namespace pe::ui
