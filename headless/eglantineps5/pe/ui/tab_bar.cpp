// EglantinePS5 - The one tab bar.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/tab_bar.hpp"
#include "pe/ui/look_style.hpp"
#include "pe/ui/shaped.hpp"

#include <algorithm>
#include <utility>

namespace pe::ui
{

namespace
{
std::array<bool, 4> down_{}; // L1, R1, L2, R2 held
constexpr Key kKeys[] = {Key::l1, Key::r1, Key::l2, Key::r2};
constexpr Pad kPads[] = {Pad::l1, Pad::r1, Pad::l2, Pad::r2};
constexpr float kPillHeight = 44.0f;
} // namespace

bool TabBar::hold(Key key, bool down)
{
    for (std::size_t i = 0; i < down_.size(); ++i)
        if (kKeys[i] == key)
            return std::exchange(down_[i], down);
    return false;
}

void TabBar::release_all()
{
    down_ = {};
}

Key TabBar::key(int side) const
{
    return kKeys[(buttons_ == TabButtons::l2_r2 ? 2 : 0) + side];
}

Pad TabBar::pad(int side) const
{
    return kPads[(buttons_ == TabButtons::l2_r2 ? 2 : 0) + side];
}

int TabBar::direction(Key pressed) const
{
    return pressed == key(0) ? -1 : pressed == key(1) ? 1 : 0;
}

Pad TabBar::prev_pad() const
{
    return pad(0);
}

Pad TabBar::next_pad() const
{
    return pad(1);
}

TabBar::Metrics TabBar::metrics() const
{
    if (size_ == TabSize::page_bar)
    {
        if (!painted())
            return {ButtonHintStyle::page_bar(), 28.0f, 36.0f, 18.0f, 36.0f, 1e6f};
        ButtonHintStyle glyph = ButtonHintStyle::page_bar();
        glyph.glyph = 32.0f;
        glyph.gap = 42.0f;
        return {glyph, 30.0f, 56.0f, 18.0f, 34.0f, 1190.0f};
    }
    const float between = painted() ? 52.0f : 2.0f * 16.0f + tok::kSpace2;
    ButtonHintStyle glyph = ButtonHintStyle::tabs();
    if (painted())
        glyph.gap = 46.0f; // (clear of the mark's start and its dry end)
    return {glyph, th().size_text, between, 16.0f, between, 1e6f};
}

// Long names get smaller down to this share of their size. (Drawn with it too: made as small as the bar needs, never cut.)
constexpr float kSmallest = 0.68f;

float TabBar::layout(const Fonts &fonts, std::span<const std::string_view> names, float x, float *left,
                     float *width, float *gap) const
{
    const Metrics m = metrics();
    float at = x + button_glyphs_width({pad(0), ""}, m.glyph) + m.glyph.gap;
    const int count = std::min(static_cast<int>(names.size()), kMax);
    float between = m.between, smaller = 1.0f;
    const float room = room_ > 0.0f ? std::min(room_, m.room) : m.room, least = room_ > 0.0f ? std::min(m.least, 24.0f) : m.least;
    if (least < m.between && count > 1 && fonts.font != nullptr)
    {
        // Long names (a translation) come closer before they would reach what is beside the bar.
        float whole = 2.0f * (at - x);
        for (int i = 0; i < count; ++i)
            whole += fonts.font->measure(names[static_cast<std::size_t>(i)], text_size(m.text));
        const float ends = 2.0f * (at - x), gaps = static_cast<float>(count - 1);
        between = std::clamp((room - whole) / gaps, least, m.between);
        if (room_ > 0.0f && whole + gaps * between > room)
            smaller = std::clamp((room - ends - gaps * between) / (whole - ends), kSmallest, 1.0f);
    }
    if (gap != nullptr)
        *gap = between;
    for (int i = 0; i < count; ++i)
    {
        const float wide = smaller * (fonts.font != nullptr ? fonts.font->measure(names[static_cast<std::size_t>(i)], text_size(m.text)) :
                                                              120.0f);
        if (left != nullptr)
            left[i] = at;
        if (width != nullptr)
            width[i] = wide;
        at += wide + (i + 1 < count ? between : 0.0f);
    }
    return at + m.glyph.gap + button_glyphs_width({pad(1), ""}, m.glyph) - x;
}

void TabBar::reset()
{
    placed_ = false;
    mark_.reset();
    line_.reset();
}

void TabBar::update(float dt, int shown)
{
    for (int i = 0; i < kMax; ++i)
    {
        tween::Spring &lit = lit_[static_cast<std::size_t>(i)];
        if (!placed_)
            lit.snap(i == shown ? 1.0f : 0.0f);
        tween::kick(lit, i == shown ? 1.0f : 0.0f, th().focus_spring);
        lit.update(dt, th().focus_spring);
    }
    placed_ = true;
    for (int side = 0; side < 2; ++side)
    {
        tween::Spring &held = held_[static_cast<std::size_t>(side)];
        tween::kick(held, down_[static_cast<std::size_t>((buttons_ == TabButtons::l2_r2 ? 2 : 0) + side)] ? 1.0f : 0.0f, th().focus_spring);
        held.update(dt, th().focus_spring);
    }
    mark_.update(dt);
    line_.update(dt);
}

float TabBar::lit(int i) const
{
    return tween::clamp01(lit_[static_cast<std::size_t>(std::clamp(i, 0, kMax - 1))].value);
}

void TabBar::draw(Canvas &c, std::span<const std::string_view> names, float x, float cy, const State &state)
{
    const Metrics m = metrics();
    const int count = std::min(static_cast<int>(names.size()), kMax);
    float left[kMax] = {};
    float width[kMax] = {};
    float between = m.between;
    const float whole = layout(c.fonts, names, x, left, width, &between);
    const bool bar = size_ == TabSize::page_bar;
    // One pill glides under the marked name. On paint: the mark of the focus, when the page bar has it; a line of the same
    // paint goes along under the tab shown (nothing but the focus is bright).
    const bool marked = state.marked >= 0 && state.marked < count;
    const float tall = bar ? 74.0f : 58.0f, room = between - 0.4f * tall - 3.0f; // (its dry end stops short of the next name)
    const float wide = std::max(10.0f, room), after = std::max(0.0f, room);
    const bool focus = marked && bar && painted();
    const bool labelled = bar && look_style() != nullptr;
    end_ = x + whole;
    if (labelled && state.shown >= 0 && state.shown < count)
    {
        // (The page bar has a label behind the name in place of the line; the mark of the focus lies over it.)
        line_.to({left[state.shown], cy + m.text * 0.5f + 8.0f, width[state.shown], 8.0f});
        shaped::tab_label(c.list, line_.rect().x, line_.rect().x + line_.rect().w);
    }
    const float even = std::min(20.0f, between * 0.5f); // (a shape has no dry end: as much room at both sides)
    if (marked)
    {
        const std::size_t at = static_cast<std::size_t>(state.marked);
        const Rect pill = focus && look_style() != nullptr ? Rect{left[at] - even, cy - tall * 0.5f, width[at] + 2.0f * even, tall} :
                          focus ? Rect{left[at] - wide, cy - tall * 0.5f, width[at] + wide + after, tall} :
                                  Rect{left[at] - m.pad, cy - kPillHeight * 0.5f, width[at] + 2.0f * m.pad, kPillHeight};
        mark_.to(pill, kPillHeight * 0.5f);
        if (!crafted())
            c.list.rounded_rect(mark_.rect(), kPillHeight * 0.5f, th().text.with_alpha(0.16f));
        else if (focus)
        {
            mark(c, mark_.rect(), motion_spec::paint_laid());
            motion_spec::drawn(mark_.rect(), 0.0f);
        }
        else if (bar)
        {
            Plate tab = nav_plate();
            tab.radius = shapes().row;
            focus_ring(c, tab, mark_.rect(), 1.0f);
        }
    }
    else
        mark_.reset();
    const auto name_rect = [&](int i) { return Rect{left[i], cy - 20.0f, width[i], 40.0f}; };
    if (crafted() && state.shown >= 0 && state.shown < count)
    {
        const Rect under{left[state.shown], cy + m.text * 0.5f + (look_style() != nullptr ? 8.0f : 6.0f), width[state.shown], 8.0f};
        line_.to(under);
        const Rect at = line_.rect();
        if (!labelled)
            here_line(c, at.x, at.y, at.w, (state.dim ? 0.55f : 1.0f) * (1.0f - (focus ? motion_spec::paint_ink(name_rect(state.shown)) : 0.0f)));
    }
    // The buttons: plainly visible at rest; the one held pops a little, nothing drawn around it;
    // dim where there is no tab to go to.
    const auto glyph = [&](int side, float at) {
        ButtonHintStyle style = m.glyph;
        style.dim = state.dim || (side == 0 ? state.shown <= 0 && !bar : state.shown >= count - 1);
        style.pop = style.dim ? 0.0f : tween::clamp01(held_[static_cast<std::size_t>(side)].value);
        c.list.set_role(gfx::Role::hint);
        button_hint(c, {pad(side), ""}, at, cy, th().muted, style);
        c.list.set_role(gfx::Role::none);
    };
    glyph(0, x);
    const Color idle = painted() ? th().title : gfx::mix(th().muted, th().title, 0.45f * tween::clamp01(state.lift));
    const Color chosen = th().title;
    for (int i = 0; i < count; ++i)
    {
        const float on = lit(i);
        const OnMark ink(focus ? motion_spec::paint_ink(name_rect(i)) : 0.0f);
        const Color own = (marked && i == state.marked && !painted()) || on_mark() ? th().title : gfx::mix(idle, chosen, on);
        text_shrink(c, names[static_cast<std::size_t>(i)], left[i], baseline(cy - kHeight * 0.5f, kHeight, m.text), m.text,
                    labelled && i == state.shown ? shaped::words_on(look_style()->mark_edge) : own, width[i] + 1.0f, Align::left, 0.0f,
                    0.98f * kSmallest, painted() ? 0.4f + 0.5f * on : 0.0f);
    }
    glyph(1, x + whole - button_glyphs_width({pad(1), ""}, m.glyph));
}

} // namespace pe::ui
