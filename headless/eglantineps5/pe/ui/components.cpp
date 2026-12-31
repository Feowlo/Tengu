// EglantinePS5 - Shared components: the rows, switches, cards, columns, dialogs and hints every
// screen is made of.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/components.hpp"

#include "pe/ui/paint_page.hpp"
#include "pe/ui/shaped.hpp"

#include "pe/core/strings.hpp"
#include "pe/ui/layout.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace pe::ui
{

namespace
{

constexpr float kPi = 3.14159265f;
const Color kWhite{1.0f, 1.0f, 1.0f, 1.0f};
const Color kBlack{0.0f, 0.0f, 0.0f, 1.0f};

// A point of an icon in its box (u, v in 0..1).
struct P
{
    float u, v;
};
void poly(Canvas &c, const Rect &b, std::initializer_list<P> points, float stroke, Color color, bool closed)
{
    const P *first = points.begin();
    const P *prev = first;
    for (const P *p = first + 1; p != points.end(); ++p)
    {
        c.list.line(b.x + prev->u * b.w, b.y + prev->v * b.h, b.x + p->u * b.w, b.y + p->v * b.h, stroke, color);
        prev = p;
    }
    if (closed)
        c.list.line(b.x + prev->u * b.w, b.y + prev->v * b.h, b.x + first->u * b.w, b.y + first->v * b.h, stroke,
                    color);
}

// The check mark drawn in up to `progress` (its short stroke first, then the long one).
void check_mark(Canvas &c, float cx, float cy, float size, float progress, float stroke, Color color)
{
    if (progress <= 0.0f)
        return;
    const float ax = cx - 0.30f * size, ay = cy + 0.02f * size;
    const float bx = cx - 0.08f * size, by = cy + 0.24f * size;
    const float ex = cx + 0.32f * size, ey = cy - 0.22f * size;
    constexpr float kShort = 0.36f; // share of the stroke's length in the first leg
    const float first = std::min(1.0f, progress / kShort);
    c.list.line(ax, ay, ax + (bx - ax) * first, ay + (by - ay) * first, stroke, color);
    if (progress > kShort)
    {
        const float second = (progress - kShort) / (1.0f - kShort);
        c.list.line(bx, by, bx + (ex - bx) * second, by + (ey - by) * second, stroke, color);
    }
}

} // namespace

// ---------------------------------------------------------------- CheckBadge

namespace
{
constexpr float kBadgeDisc = 0.72f;  // share of kBadgeIn the disc takes
constexpr float kBadgeDelay = 0.36f; // and the one after which the check starts
} // namespace

void CheckBadge::set(bool on, bool animate)
{
    if (!animate || motion() <= 0.0f)
    {
        on_ = on;
        time_ = 1.0f;
        return;
    }
    if (on == on_)
        return;
    from_ = scale();
    on_ = on;
    time_ = 0.0f;
}

void CheckBadge::update(float dt)
{
    time_ = std::min(1.0f, time_ + dt);
}

float CheckBadge::scale() const
{
    if (on_)
        return from_ + (1.0f - from_) * tween::back_out(time_ / (tok::kBadgeIn * kBadgeDisc));
    return time_ >= tok::kBadgeOut ? 0.0f : from_ * (1.0f - tween::cubic_out(time_ / tok::kBadgeOut));
}

float CheckBadge::drawn() const
{
    if (!on_ || time_ >= tok::kBadgeIn)
        return 1.0f;
    return tween::clamp01((time_ - tok::kBadgeIn * kBadgeDelay) / (tok::kBadgeIn * (1.0f - kBadgeDelay)));
}

void draw_check_badge(Canvas &c, float cx, float cy, const CheckBadge &badge, float alpha)
{
    const float scale = badge.scale();
    if (scale <= 0.01f)
        return;
    const bool bright = painted() && !on_mark(); // (the look's bright paint, the tick in its ink)
    c.list.circle(cx, cy, tok::kCheckBadge * 0.5f * scale, (bright ? marks().mark : th().accent).with_alpha(alpha));
    check_mark(c, cx, cy, tok::kCheckBadge * 0.62f * scale, badge.drawn(), 3.0f * std::min(1.0f, scale),
               (bright ? marks().ink : on_mark() ? marks().mark : on_accent_fill(kWhite)).with_alpha(alpha));
}

namespace
{

constexpr float kPaintedValue = 26.0f; // what stands at a row's right end is smaller than its name there
constexpr float kPaintedMore = 8.0f; // a row is this much higher in the painted looks, whose letters are larger

Plate setting_plate()
{
    Plate style = row_plate();
    style.radius = tok::kRadiusControl;
    return style;
}

float first_line_cy(float baseline_y, float size)
{
    return baseline_y - text_size(size) * 0.35f;
}

} // namespace

// ---------------------------------------------------------------- icons

void draw_icon(Canvas &c, Icon icon, const Rect &b, Color color, float stroke)
{
    const float cx = b.x + b.w * 0.5f;
    const Color clear = color.with_alpha(0.0f);
    switch (icon)
    {
    case Icon::none:
        return;
    case Icon::tv:
        c.list.bordered_rect({b.x + 0.06f * b.w, b.y + 0.14f * b.h, 0.88f * b.w, 0.56f * b.h}, 0.07f * b.w, clear,
                             stroke, color);
        c.list.line(cx, b.y + 0.70f * b.h, cx, b.y + 0.84f * b.h, stroke, color);
        c.list.line(cx - 0.22f * b.w, b.y + 0.86f * b.h, cx + 0.22f * b.w, b.y + 0.86f * b.h, stroke, color);
        return;
    case Icon::handheld:
    {
        const Rect body{b.x + 0.02f * b.w, b.y + 0.28f * b.h, 0.96f * b.w, 0.44f * b.h};
        c.list.bordered_rect(body, body.h * 0.32f, clear, stroke, color);
        c.list.bordered_rect({b.x + 0.27f * b.w, body.y + 0.18f * body.h, 0.46f * b.w, 0.64f * body.h}, 3.0f, clear,
                             stroke * 0.8f, color);
        const float cy = body.y + body.h * 0.5f;
        c.list.circle(b.x + 0.145f * b.w, cy, 0.04f * b.w + 0.5f, color);
        c.list.circle(b.x + 0.855f * b.w, cy, 0.04f * b.w + 0.5f, color);
        return;
    }
    case Icon::bolt:
        poly(c, b, {{0.60f, 0.06f}, {0.26f, 0.54f}, {0.50f, 0.54f}, {0.40f, 0.94f}, {0.74f, 0.44f}, {0.50f, 0.44f}},
             stroke, color, true);
        return;
    case Icon::gauge:
    {
        // A gauge: half a dial and its needle (the balanced middle).
        const float r = 0.40f * b.w;
        const float cy = b.y + 0.68f * b.h;
        arc(c.list, cx, cy, r, stroke, kPi, kPi, color);
        c.list.line(cx - r, cy, cx + r, cy, stroke, color);
        c.list.line(cx, cy, cx + 0.16f * b.w, cy - 0.30f * b.h, stroke, color);
        c.list.circle(cx, cy, stroke * 1.1f, color);
        return;
    }
    case Icon::gem:
        poly(c, b, {{0.28f, 0.18f}, {0.72f, 0.18f}, {0.92f, 0.40f}, {0.50f, 0.88f}, {0.08f, 0.40f}}, stroke, color,
             true);
        c.list.line(b.x + 0.08f * b.w, b.y + 0.40f * b.h, b.x + 0.92f * b.w, b.y + 0.40f * b.h, stroke * 0.8f, color);
        poly(c, b, {{0.36f, 0.40f}, {0.50f, 0.86f}, {0.64f, 0.40f}}, stroke * 0.8f, color, false);
        return;
    case Icon::lock:
    {
        const Rect body{b.x + 0.20f * b.w, b.y + 0.46f * b.h, 0.60f * b.w, 0.44f * b.h};
        c.list.rounded_rect(body, 0.10f * b.w, color);
        const float r = 0.19f * b.w;
        arc(c.list, cx, b.y + 0.36f * b.h, r, stroke, kPi, kPi, color);
        c.list.line(cx - r, b.y + 0.36f * b.h, cx - r, body.y, stroke, color);
        c.list.line(cx + r, b.y + 0.36f * b.h, cx + r, body.y, stroke, color);
        return;
    }
    case Icon::check:
        check_mark(c, cx, b.y + b.h * 0.5f, b.w, 1.0f, stroke, color);
        return;
    case Icon::chevron:
        poly(c, b, {{0.36f, 0.20f}, {0.64f, 0.50f}, {0.36f, 0.80f}}, stroke, color, false);
        return;
    }
}

// ---------------------------------------------------------------- FocusHighlight

void FocusHighlight::to(const Rect &r, float radius, int key)
{
    if (key >= 0 && key == key_)
        glide_.follow(r, radius); // the same item, moved by the layout: stay on it, or still on the way there
    else
        glide_.to(r, radius);
    key_ = key;
}

void FocusHighlight::snap(const Rect &r, float radius)
{
    glide_.snap(r, radius);
}

void FocusHighlight::press()
{
    press_ = 0.0f;
}

void FocusHighlight::update(float dt)
{
    glide_.update(dt);
    press_ = std::min(1.0f, press_ + dt / tok::kPress);
}

float FocusHighlight::press_amount() const
{
    return press_ < 1.0f ? std::sin(kPi * press_) * motion() : 0.0f;
}

Rect FocusHighlight::rect() const
{
    const Rect r = glide_.rect();
    // A press dips it by 2 % about its centre.
    const float s = 1.0f - 0.02f * press_amount();
    return {r.x + r.w * 0.5f * (1.0f - s), r.y + r.h * 0.5f * (1.0f - s), r.w * s, r.h * s};
}

void FocusHighlight::draw_fill(Canvas &c, const Plate &style, float alpha) const
{
    Plate shaped = style;
    shaped.radius = radius();
    if (alpha >= 0.999f)
        focus_under(c, shaped, rect());
    focus_fill(c, shaped, rect(), alpha);
}

void FocusHighlight::draw_ring(Canvas &c, const Plate &style, float alpha, bool art) const
{
    Plate shaped = style;
    shaped.radius = radius();
    focus_ring(c, shaped, rect(), alpha, art);
    if (alpha > 0.08f)
        c.list.note(gfx::Noted::highlight, rect());
}

// ---------------------------------------------------------------- Switch

void SwitchState::set(bool on, bool animate)
{
    on_ = on;
    if (animate && motion() > 0.0f)
        position_.to(on ? 1.0f : 0.0f, tok::kSwitch);
    else
        position_.snap(on ? 1.0f : 0.0f);
}

void SwitchState::update(float dt)
{
    position_.update(dt, tween::cubic_out);
}

void draw_switch(Canvas &c, float right, float cy, float position, bool enabled)
{
    const float w = tok::kSwitchWidth, h = tok::kSwitchHeight;
    const Rect track{right - w, cy - h * 0.5f, w, h};
    c.list.note(gfx::Noted::control, track);
    c.list.push_opacity(enabled ? 1.0f : 0.45f);
    if (painted())
        switch_paint(c, track, position);
    else
    {
        const Color off = th().toggle_track;
        c.list.bordered_rect(track, h * 0.5f, gfx::mix(off, th().accent, position), 1.0f,
                             gfx::mix(th().row_edge, th().accent, position));
    }
    const float knob = h * 0.5f - 4.0f;
    const float kx = track.x + h * 0.5f + (w - h) * position;
    c.list.shadow({kx - knob, cy - knob + 2.0f, knob * 2.0f, knob * 2.0f}, knob, 4.0f, kBlack.with_alpha(0.30f));
    const float reach = knob_reach(position);
    c.list.rounded_rect({kx - knob - reach, cy - knob, 2.0f * (knob + reach), 2.0f * knob}, knob,
                        gfx::mix(th().copy, on_mark() ? marks().mark : on_accent_fill(kWhite), position));
    c.list.pop_opacity();
}

// ---------------------------------------------------------------- SettingRow

float setting_row_height(const SettingRow &row)
{
    const bool second = !row.help.empty() || (!row.enabled && !row.reason.empty());
    return (second ? 80.0f : 60.0f) * (look().large_text ? 1.15f : 1.0f);
}

void draw_setting_row(Canvas &c, const Rect &r, const SettingRow &row, float focus)
{
    const OnMark ink(motion_spec::paint_ink(r));
    const float pad = layout::kRowPad;
    const float left = r.x + pad;
    const float right = r.x + r.w - pad;
    const bool two = !row.help.empty() || (!row.enabled && !row.reason.empty());
    const TwoLines lines = two ? two_lines(r.y, r.h, th().size_text, th().size_small) :
                                 TwoLines{baseline(r.y, r.h, th().size_text), 0.0f};
    const float faded = row.enabled ? 1.0f : 0.45f;
    const float cy = first_line_cy(lines.first, th().size_text);

    // ---- the value side, measured first so the label knows its room ----
    const Color value_ink = gfx::mix(th().value, th().title, motion_spec::focus_tint(focus)).with_alpha(faded);
    float value_width = 0.0f;
    switch (row.kind)
    {
    case RowKind::toggle:
        draw_switch(c, right, cy, row.switch_position, row.enabled);
        value_width = tok::kSwitchWidth;
        break;
    case RowKind::chooser:
        value_width = chooser(c, row.value, right, lines.first, row.enabled ? focus : 0.0f, value_ink);
        break;
    case RowKind::value:
    case RowKind::link:
    case RowKind::action:
    {
        // The ">" follows from the kind (row_opens), never from the screen drawing the row.
        const float icon = row_opens(row.kind) ? 20.0f : 0.0f;
        if (icon > 0.0f)
            draw_icon(c, Icon::chevron, {right - icon, cy - icon * 0.5f, icon, icon}, value_ink, 2.4f);
        const float gap = icon > 0.0f ? tok::kSpace3 : 0.0f;
        const float shown = row.value.empty() ? 0.0f :
                            text_shrink(c, row.value, right - icon - gap, lines.first, painted() ? kPaintedValue : th().size_text, value_ink,
                                        r.w * 0.40f, Align::right);
        value_width = icon + (shown > 0.0f ? gap + shown : 0.0f);
        break;
    }
    }
    // Changed from its default: a dot before the value (a mark, not a colour on the text).
    if (row.changed)
        c.list.circle(right - value_width - tok::kSpace4, cy, tok::kChangedDot * 0.5f,
                      th().accent.with_alpha(faded));

    // ---- the label and its second line ----
    const float label_room = std::max(120.0f, r.w - 2.0f * pad - value_width - tok::kSpace6 - tok::kSpace4);
    const Color label_ink = gfx::mix(th().body, th().title, motion_spec::focus_tint(focus)).with_alpha(faded);
    if (row.warning)
        notice(c, row.label, left, lines.first, th().size_text, label_ink, label_room, true);
    else
        text_shrink(c, row.label, left, lines.first, th().size_text, label_ink, label_room);
    if (!two)
        return;
    const float cy2 = first_line_cy(lines.second, th().size_small);
    const float second_room = r.w - 2.0f * pad;
    if (!row.enabled && !row.reason.empty())
    {
        const float icon = 18.0f;
        draw_icon(c, Icon::lock, {left, cy2 - icon * 0.5f - 1.0f, icon, icon}, th().meta, 2.0f);
        text_shrink(c, row.reason, left + icon + tok::kSpace2, lines.second, th().size_small, th().meta,
                    second_room - icon - tok::kSpace2);
    }
    else if (!row.help.empty())
        text_shrink(c, row.help, left, lines.second, th().size_small, th().muted.with_alpha(faded), second_room);
}

float draw_setting_rows(Canvas &c, FocusHighlight &highlight, float left, float top, float width,
                        std::span<const SettingRow> rows, int focused, float alpha, const Rect *window,
                        float scrolling)
{
    c.list.push_opacity(alpha);
    const Plate style = in_group(setting_plate(), setting_gap());
    std::vector<Rect> rects;
    rects.reserve(rows.size());
    float y = top;
    for (const SettingRow &row : rows)
    {
        rects.push_back({left, y, width, setting_row_height(row)});
        y += rects.back().h + setting_gap();
    }
    for (std::size_t i = 0; i < rects.size(); ++i)
        plate_rest(c, style, rects[i], i + 1 == rects.size());
    const bool has_focus = focused >= 0 && focused < static_cast<int>(rows.size());
    if (has_focus)
    {
        Rect landed = rects[static_cast<std::size_t>(focused)];
        landed.y += scrolling;
        highlight.to(landed, style.radius, focused);
        highlight.draw_fill(c, style);
    }
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        if (window != nullptr)
            c.list.push_opacity(page::inside_share(rects[i], *window));
        draw_setting_row(c, rects[i], rows[i], static_cast<int>(i) == focused ? 1.0f : 0.0f);
        if (window != nullptr)
            c.list.pop_opacity();
    }
    if (has_focus)
        highlight.draw_ring(c, style);
    c.list.pop_opacity();
    return rects.empty() ? top : rects.back().y + rects.back().h;
}

tok::Interaction setting_row_cross(const SettingRow &row)
{
    if (!row.enabled)
        return tok::Interaction::refuse;
    switch (row.kind)
    {
    case RowKind::toggle:
        return tok::Interaction::toggle;
    case RowKind::chooser:
        return tok::Interaction::none;
    case RowKind::value:
    case RowKind::link:
        return tok::Interaction::select;
    default:
        return tok::Interaction::select;
    }
}

// ---------------------------------------------------------------- CategoryColumn

namespace
{
constexpr float kColumnPad = 16.0f;
constexpr float kCategoryPitch = tok::kCategoryHeight + 6.0f;
constexpr float kGroupHead = 48.0f; // a group's caption over its first category

// A category is as tall as what it holds: its name over its status line, or its name alone.
float category_height(const Category &category)
{
    if (painted())
        return category.status.empty() ? 58.0f : 76.0f;
    return category.status.empty() ? 54.0f : tok::kCategoryHeight;
}
float category_gap()
{
    return painted() ? 16.0f : kCategoryPitch - tok::kCategoryHeight;
}

// Each category's top in the column's content (groups' captions included), and the content's height.
float category_top(std::span<const Category> categories, int index)
{
    float y = 0.0f;
    for (int i = 0; i < static_cast<int>(categories.size()); ++i)
    {
        if (!categories[static_cast<std::size_t>(i)].group.empty())
            y += kGroupHead;
        if (i == index)
            return y;
        y += category_height(categories[static_cast<std::size_t>(i)]) + category_gap();
    }
    return y;
}

// Is a category further down than `seen`, or mostly?
bool below(std::span<const Category> categories, float seen)
{
    const int last = static_cast<int>(categories.size()) - 1;
    return last >= 0 && category_top(categories, last) + 0.6f * category_height(categories[static_cast<std::size_t>(last)]) > seen;
}
} // namespace

CategoryColumn::CategoryColumn()
{
    slide_.seconds = tok::kSlide;
    slide_.curve = tok::kEaseSlide;
}

void CategoryColumn::reset(int count, int selected)
{
    count_ = std::max(0, count);
    selected_ = std::clamp(selected, 0, std::max(0, count_ - 1));
    slide_.jump(false);
    highlight_.reset();
    placed_ = false;
    choice_.row = -1;
}

tok::Interaction CategoryColumn::move(int delta)
{
    if (entered())
        return tok::Interaction::none;
    const int next = std::clamp(selected_ + delta, 0, std::max(0, count_ - 1));
    if (next == selected_)
        return tok::Interaction::none;
    selected_ = next;
    return tok::Interaction::move;
}

tok::Interaction CategoryColumn::enter()
{
    if (entered() || count_ <= 0)
        return tok::Interaction::none;
    slide_.set(true);
    return tok::Interaction::open;
}

tok::Interaction CategoryColumn::back()
{
    if (!entered())
        return tok::Interaction::none;
    slide_.set(false);
    return tok::Interaction::back;
}

void CategoryColumn::update(float dt)
{
    highlight_.update(dt);
    slide_.update(dt);
    scroll_.update(dt, motion_spec::follow_curve);
    choice_.update(dt, selected_, count_);
}

Rect CategoryColumn::options_area(const Rect &page) const
{
    const float v = slide_.value();
    const float column = tok::kCategoryWidth + (kStrip - tok::kCategoryWidth) * v;
    const float x = page.x + column + layout::kGutter;
    return {x, page.y, page.x + page.w - x, page.h};
}

float CategoryColumn::follow(std::span<const Category> categories, float window)
{
    const int count = std::min(static_cast<int>(categories.size()), count_);
    const float content = category_top(categories, count) - category_gap();
    // The selected category stays inside the window, with its group's caption when it has one.
    if (count > 0)
    {
        const float sel_top = category_top(categories, selected_);
        const float head = categories[static_cast<std::size_t>(selected_)].group.empty() ? 0.0f : kGroupHead;
        float target = scroll_.target;
        if (sel_top - head < target)
            target = sel_top - head;
        const float sel_h = category_height(categories[static_cast<std::size_t>(selected_)]);
        if (sel_top + sel_h + kMoreClear > target + window)
            target = sel_top + sel_h + kMoreClear - window; // (at the last one: to the content's end)
        target = std::clamp(target, 0.0f, std::max(0.0f, content - window));
        if (!placed_ || motion() <= 0.0f)
        {
            scroll_.snap(target);
            placed_ = true;
        }
        else if (target != scroll_.target)
        {
            scroll_.to(target, motion_spec::follow_seconds(target - scroll_.value));
            scroll_.update(motion_spec::kFrame, motion_spec::follow_curve); // (seen in this frame)
        }
    }
    return scroll_.value;
}

void CategoryColumn::draw_marks(Canvas &c, std::span<const Category> categories, float cx, float y, float height)
{
    const int count = std::min(static_cast<int>(categories.size()), count_);
    const float scale = std::min(1.0f, (height - 96.0f) / std::max(1.0f, category_top(categories, count)));
    const float total = category_top(categories, count) * scale;
    const float top = y + (height - total) * 0.5f;
    for (int i = 0; i < count; ++i)
    {
        const float cy = top + (category_top(categories, i) + category_height(categories[static_cast<std::size_t>(i)]) * 0.5f) * scale;
        if (i == selected_)
            c.list.rounded_rect({cx - (painted() ? 5.0f : 3.0f), cy - 18.0f, painted() ? 10.0f : 6.0f, 36.0f}, painted() ? 5.0f : 3.0f, painted() ? marks().mark : th().accent);
        else
            c.list.circle(cx, cy, painted() ? 4.0f : 3.0f, th().muted.with_alpha(categories[static_cast<std::size_t>(i)].changed ? 0.9f : 0.45f));
    }
}

void CategoryColumn::draw_painted(Canvas &c, std::span<const Category> categories)
{
    using namespace page;
    const float v = slide_.value();
    const int count = std::min(static_cast<int>(categories.size()), count_);
    const Rect window{words_x() - layout::kRowPad, 222.0f, row_right() - words_x() + 2.0f * layout::kRowPad, 688.0f - kMoreLine};
    const float scroll = follow(categories, window.h);
    const auto top_of = [&](int i) { return window.y + category_top(categories, i) - scroll; };
    const auto tall = [&](int i) { return category_height(categories[static_cast<std::size_t>(i)]); };
    const auto middle = [&](int i) { return top_of(i) + tall(i) * 0.5f; };
    const auto seen = [&](int i) { return top_of(i) < window.y + window.h - 24.0f && top_of(i) + tall(i) > window.y + 24.0f; };
    const Rect clip{0.0f, window.y - 18.0f, 1920.0f, window.h + 18.0f};

    // ---- the coat, or a dab for each: as it narrows, the short coat of the marks ----
    if (!row_bars() && v < 0.999f)
    {
        c.list.push_opacity(1.0f - tween::clamp01(v * 2.5f - 1.5f));
        list_coat(c, {list_box().x, list_box().y, list_box().w + (180.0f - list_box().w) * v, list_box().h});
        c.list.pop_opacity();
    }
    if (v > 0.001f)
    {
        c.list.push_opacity(tween::clamp01(v * 2.5f - 1.0f));
        strip_coat(c);
        c.list.pop_opacity();
    }
    if (v > 0.001f && count > 0)
    {
        c.list.push_opacity(tween::clamp01((v - 0.35f) / 0.65f) * list_words(c));
        draw_marks(c, categories, kStripX, list_box().y + 20.0f, list_box().h - 40.0f);
        c.list.pop_opacity();
    }
    if (v >= 0.999f)
        return;
    // It narrows from its right: what it holds fades out quickly and keeps its place.
    c.list.push_opacity(1.0f - tween::clamp01(v * 2.5f));
    if (row_bars())
    {
        c.list.push_clip(clip);
        for (int i = 0; i < count; ++i)
            if (seen(i))
            {
                c.list.push_opacity(inside_share({0.0f, top_of(i), 1.0f, tall(i)}, window));
                row_dab(c, i, middle(i), choice_.on(i), tall(i) + 6.0f);
                if (!categories[static_cast<std::size_t>(i)].group.empty())
                    caption_dab(c, top_of(i) - 32.0f);
                c.list.pop_opacity();
            }
        c.list.pop_clip();
        ++c.laid;
    }
    if (count > 0)
    {
        const float half = tall(selected_) * 0.5f;
        // (In a look 7 px over the row at both sides: lay_choice takes 0.80 of it.)
        const float high = look_style() != nullptr ? (tall(selected_) + 14.0f) / 0.80f : tall(selected_) * 1.22f;
        const float left = category_top(categories, count) - category_gap() - scroll - window.h;
        list_choice(c, choice_, middle, window.y + half, window.y + window.h - half - more_clear(left), kHeading, high);
    }
    c.list.push_opacity(list_words(c));
    c.list.push_clip(clip);
    for (int i = 0; i < count; ++i)
    {
        const Category &category = categories[static_cast<std::size_t>(i)];
        const float y = top_of(i);
        const float shows = inside_share({0.0f, y, 1.0f, tall(i)}, window);
        if (!category.group.empty() && y - 22.0f > window.y && shows > 0.0f)
            words(c, category.group, words_x(), y - 24.0f, 24.0f, th().caption.with_alpha(shows), 0.2f, row_right() - words_x());
        if (!seen(i))
            continue;
        const float on = choice_.on(i), faded = (category.enabled ? 1.0f : 0.45f) * shows;
        const OnMark ink(choice_.ink(i) * list_words(c));
        const float name = 30.0f + (look_style() != nullptr ? 2.0f : 7.0f) * on;
        const TwoLines lines = two_lines(y, tall(i), name, 24.0f, !category.status.empty());
        words(c, category.label, words_x(), lines.first, name, (category.warning ? th().warning : th().title).with_alpha(faded), 0.3f + 0.7f * on,
              row_right() - words_x());
        if (category.status.empty())
            continue;
        float x = words_x();
        if (category.changed)
        {
            c.list.circle(x + tok::kChangedDot * 0.5f, first_line_cy(lines.second, 24.0f), tok::kChangedDot * 0.5f, th().accent_pale.with_alpha(faded));
            x += tok::kChangedDot + tok::kSpace2;
        }
        words(c, category.status, x, lines.second, 24.0f, (category.changed ? th().value : th().copy).with_alpha(faded), 0.2f, row_right() - x);
    }
    c.list.pop_clip();
    draw_more(c, below(categories, scroll + window.h), window.x + window.w * 0.5f, window.y + window.h);
    c.list.pop_opacity();
    c.list.pop_opacity();
}

void CategoryColumn::draw(Canvas &c, const Rect &page, std::span<const Category> categories, bool focused)
{
    const float v = slide_.value();
    const int count = std::min(static_cast<int>(categories.size()), count_);
    // The panel narrows to the strip as the options widen (with reduce motion it jumps there under a fade).
    const float width = tok::kCategoryWidth + (kStrip - tok::kCategoryWidth) * v;
    const Rect column{page.x, page.y, width, page.h};
    glass(c, column, tok::kRadiusPanel, th().panel, th().panel_edge, 0.0f);

    // ---- the strip: a mark per category, the one entered long and in the accent ----
    if (v > 0.001f && count > 0)
    {
        c.list.push_opacity(tween::clamp01((v - 0.35f) / 0.65f));
        draw_marks(c, categories, page.x + kStrip * 0.5f, page.y, page.h);
        c.list.pop_opacity();
    }
    if (v >= 0.999f)
        return;

    // ---- the column ----
    const Rect window{column.x + kColumnPad, column.y + kColumnPad, tok::kCategoryWidth - 2.0f * kColumnPad,
                      column.h - 2.0f * kColumnPad - kMoreLine};
    const float scroll = follow(categories, window.h);
    // It narrows from its right: what it holds fades out quickly and keeps its place.
    c.list.push_opacity(1.0f - tween::clamp01(v * 2.5f));
    c.list.push_clip({column.x, window.y - 8.0f, column.w, window.h + 12.0f});
    const Plate style = in_group(setting_plate(), kCategoryPitch - tok::kCategoryHeight);
    const auto row_rect = [&](int i)
    {
        return Rect{window.x, window.y + category_top(categories, i) - scroll, window.w,
                    category_height(categories[static_cast<std::size_t>(i)])};
    };
    // In the looks a line of the brush lies between the categories of one caption.
    for (int i = 0; style.gap > 0.0f && i + 1 < count; ++i)
        if (const Rect r = row_rect(i); r.y < window.y + window.h && r.y + r.h > window.y)
            plate_rest(c, style, r, !categories[static_cast<std::size_t>(i) + 1].group.empty());
    if (selected_ < count)
    {
        // Focused: the highlight (Lift, no fill). Not focused: a quiet plate marks the selection.
        if (focused)
        {
            // (Where it lands once the column has scrolled: rows and highlight arrive together.)
            Rect landed = row_rect(selected_);
            landed.y += scroll - scroll_.target;
            highlight_.to(landed, style.radius, selected_);
            highlight_.draw_fill(c, style);
        }
        else
            plate_marked(c, style, row_rect(selected_), 0.55f);
    }
    for (int i = 0; i < count; ++i)
    {
        const Category &category = categories[static_cast<std::size_t>(i)];
        const Rect r = row_rect(i);
        if (!category.group.empty())
            text_shrink(c, category.group, r.x + layout::kRowPad, r.y - 22.0f, th().size_small, th().caption,
                        r.w - 2.0f * layout::kRowPad);
        if (r.y > window.y + window.h + 8.0f || r.y + r.h < window.y - 8.0f)
            continue;
        const bool lit = i == selected_ && focused;
        const TwoLines lines = two_lines(r.y, r.h, th().size_text, th().size_small, !category.status.empty());
        const float faded = category.enabled ? 1.0f : 0.45f;
        text_shrink(c, category.label, r.x + layout::kRowPad, lines.first, th().size_text,
                    (category.warning ? th().warning :
                                        gfx::mix(th().body, th().title, motion_spec::focus_tint(lit ? 1.0f : 0.0f)))
                        .with_alpha(faded),
                    r.w - 2.0f * layout::kRowPad);
        if (category.status.empty())
            continue;
        float x = r.x + layout::kRowPad;
        if (category.changed)
        {
            const float cy = first_line_cy(lines.second, th().size_small);
            c.list.circle(x + tok::kChangedDot * 0.5f, cy, tok::kChangedDot * 0.5f, th().accent.with_alpha(faded));
            x += tok::kChangedDot + tok::kSpace2;
        }
        text_shrink(c, category.status, x, lines.second, th().size_small,
                    (category.changed ? th().value : th().muted).with_alpha(faded),
                    r.x + r.w - layout::kRowPad - x);
    }
    if (selected_ < count && focused)
        highlight_.draw_ring(c, style, 1.0f - tween::clamp01(v * 3.0f));
    c.list.pop_clip();
    draw_more(c, below(categories, scroll + window.h), window.x + window.w * 0.5f, window.y + window.h);
    c.list.pop_opacity();
}

// ---------------------------------------------------------------- ListDialog

namespace
{
constexpr float kDialogWidth = 1040.0f; // of a list dialog; a tall one is up to kDialogWiden wider
constexpr float kDialogWiden = 120.0f;
// Where a list dialog may lie: from under the screen's top edge to over its button hints.
constexpr float kDialogTop = 32.0f;
constexpr float kDialogBottom = tok::kHintRuleY - 20.0f;
// The list's window is at most this many two-line rows tall; one-line rows fit more in it.

bool dialog_second_line(const DialogRow &row)
{
    return !row.detail.empty() || !row.detail_after.empty() || row.progress >= 0.0f ||
           (!row.enabled && !row.reason.empty());
}

Color tone_color(Tone tone, Color normal)
{
    return tone == Tone::warning ? th().warning : tone == Tone::accent ? th().accent_pale : normal;
}
} // namespace

namespace
{
constexpr float kRowPicture = 72.0f;    // a row picture's height
constexpr float kDialogPicture = 252.0f; // the large one's
float picture_height(const DialogContent &content)
{
    return content.picture_height > 0.0f ? content.picture_height : kDialogPicture;
}
} // namespace

float dialog_row_height(const DialogRow &row)
{
    if (row.has_picture)
        return std::max(tok::kRowHeightTwo, kRowPicture + 24.0f);
    return (dialog_second_line(row) ? tok::kRowHeightTwo : tok::kRowHeight) + (painted() ? kPaintedMore : 0.0f);
}

namespace
{
void draw_row(Canvas &c, const Rect &r, const DialogRow &row, const CheckBadge &badge, bool lit)
{
    const OnMark on_paint(motion_spec::paint_ink(r));
    const float faded = row.enabled ? 1.0f : 0.45f;
    const bool second = dialog_second_line(row);
    const TwoLines lines = two_lines(r.y, r.h, th().size_text, th().size_small, second);
    const float cy = r.y + r.h * 0.5f;
    const float right = r.x + r.w - layout::kRowPad;
    float taken = 0.0f; // at the right, over the whole row
    if (!row.tag.empty())
        taken = draw_tag(c, row.tag, right, cy, th().value, th().row_focus) + tok::kSpace5;
    if (row.tick >= 0)
    {
        // Room for the badge whether it is there or not: the words stay put.
        draw_check_badge(c, right - taken - tok::kCheckBadge * 0.5f, cy, badge, faded);
        taken += tok::kCheckBadge + tok::kSpace5;
    }
    if (row.toggle >= 0.0f)
    {
        c.list.push_opacity(row.toggle_faint ? 0.4f : 1.0f);
        toggle(c, right - taken, cy, row.toggle);
        c.list.pop_opacity();
        taken += 64.0f + tok::kSpace5;
    }
    if (!row.value.empty())
        taken += chooser(c, row.value, right - taken, baseline(r.y, r.h, th().size_text), lit ? 1.0f : 0.0f,
                         row.value_changed ? th().accent : th().accent_pale) +
                 tok::kSpace5;
    float state = 0.0f; // at the right of the first line only
    if (!row.state.empty())
        state = text_shrink(c, row.state, right - taken, lines.first, th().size_small,
                            tone_color(row.state_tone, th().meta), 300.0f, Align::right) +
                tok::kSpace5;
    float left = r.x + layout::kRowPad + (row.indent ? 40.0f : 0.0f);
    if (row.has_picture)
    {
        const float wide = row.square_picture ? kRowPicture : kRowPicture * 16.0f / 9.0f;
        cover(c, std::string{row.picture}, {left, cy - kRowPicture * 0.5f, wide, kRowPicture}, 10.0f);
        left += wide + tok::kSpace5;
    }
    if (row.add)
    {
        const float x = left + 10.0f;
        const Color plus = painted() ? th().accent_pale : th().accent;
        c.list.line(x - 10.0f, cy, x + 10.0f, cy, 2.6f, plus);
        c.list.line(x, cy - 10.0f, x, cy + 10.0f, 2.6f, plus);
        left += 36.0f;
    }
    const float room = right - left - taken;
    const Color ink = (row.dim ? th().meta :
                                 gfx::mix(th().body, th().title, motion_spec::focus_tint(lit ? 1.0f : 0.0f)))
                          .with_alpha(faded);
    if (row.rename)
        chooser_left(c, row.title, left, lines.first, lit ? 1.0f : 0.0f, ink, room - state);
    else
        text_shrink(c, row.title, left, lines.first, th().size_text, ink, room - state);
    if (!second)
        return;
    if (!row.enabled && !row.reason.empty())
    {
        const float icon = 18.0f;
        const float cy2 = first_line_cy(lines.second, th().size_small);
        draw_icon(c, Icon::lock, {left, cy2 - icon * 0.5f - 1.0f, icon, icon}, th().meta, 2.0f);
        text_shrink(c, row.reason, left + icon + tok::kSpace2, lines.second, th().size_small, th().meta,
                    room - icon - tok::kSpace2);
        return;
    }
    if (row.progress >= 0.0f)
    {
        progress_bar(c, {left, lines.second - 8.0f, room, 6.0f}, row.progress);
        return;
    }
    const float width = notice(c, row.detail, left, lines.second, th().size_small,
                               tone_color(row.detail_tone, th().muted).with_alpha(faded), room,
                               row.detail_tone == Tone::warning);
    if (!row.detail_after.empty() && width < room - 40.0f)
        text_shrink(c, std::string{"  ·  "} + std::string{row.detail_after}, left + width, lines.second,
                    th().size_small, tone_color(row.after_tone, th().muted), room - width);
}
} // namespace

void draw_tick_rows(Canvas &c, FocusHighlight &highlight, const Rect &area, std::span<const DialogRow> rows,
                    int selected, std::span<const CheckBadge> badges)
{
    const int n = static_cast<int>(std::min(rows.size(), badges.size()));
    if (n <= 0)
        return;
    const float height = std::min(tok::kRowHeight,
                                  (area.h - tok::kRowGap * static_cast<float>(n - 1)) / static_cast<float>(n));
    const auto row_rect = [&](int i)
    { return Rect{area.x, area.y + static_cast<float>(i) * (height + tok::kRowGap), area.w, height}; };
    const Plate style = in_group(setting_plate(), tok::kRowGap);
    for (int i = 0; i < n; ++i)
        plate_rest(c, style, row_rect(i), i + 1 == n);
    selected = std::clamp(selected, -1, n - 1);
    if (selected >= 0)
    {
        highlight.to(row_rect(selected), style.radius, selected);
        highlight.draw_fill(c, style);
    }
    // Rows too low for a second line (many of them, Larger text): the line stands at the right of
    // the name instead.
    const bool low = height < text_size(th().size_text) + text_size(th().size_small) + tok::kSpace4;
    for (int i = 0; i < n; ++i)
    {
        DialogRow row = rows[static_cast<std::size_t>(i)];
        if (low && !row.detail.empty())
        {
            row.state = row.detail;
            row.detail = {};
        }
        draw_row(c, row_rect(i), row, badges[static_cast<std::size_t>(i)], i == selected);
    }
    if (selected >= 0)
        highlight.draw_ring(c, style);
}

void RowsPane::update(float dt)
{
    choice_.update(dt, at_, count_);
    scroll_.update(dt, motion_spec::kMoveSeconds);
    highlight_.update(dt);
    for (CheckBadge &badge : badges_)
        badge.update(dt);
}

void RowsPane::draw(Canvas &c, const Rect &area, std::span<const DialogRow> rows, int selected)
{
    const int count = static_cast<int>(rows.size());
    selected = std::clamp(selected, -1, count - 1);
    const bool fresh = !placed_;
    if (badges_.size() != rows.size())
        badges_.assign(rows.size(), CheckBadge{});
    std::vector<float> tops(rows.size() + 1, 0.0f);
    for (int i = 0; i < count; ++i)
    {
        badges_[static_cast<std::size_t>(i)].set(rows[static_cast<std::size_t>(i)].tick == 1, !fresh);
        tops[static_cast<std::size_t>(i) + 1] =
            tops[static_cast<std::size_t>(i)] + dialog_row_height(rows[static_cast<std::size_t>(i)]) + tok::kRowGap;
    }
    const float most = std::max(0.0f, tops.back() - tok::kRowGap - area.h);
    float to = fresh ? 0.0f : scroll_.target;
    if (selected >= 0)
    {
        const float top = tops[static_cast<std::size_t>(selected)];
        const float end = tops[static_cast<std::size_t>(selected) + 1] - tok::kRowGap;
        to = std::min(to, top);
        to = std::max(to, end - area.h);
    }
    to = std::clamp(to, 0.0f, most);
    if (fresh)
    {
        scroll_.snap(to);
        highlight_.reset();
        placed_ = true;
    }
    else if (to != scroll_.target)
    {
        scroll_.fly(to, motion_spec::kMoveSeconds);
        scroll_.update(motion_spec::kFrame, motion_spec::kMoveSeconds); // (seen in this frame)
    }
    const auto row_rect = [&](int i)
    {
        return Rect{area.x, area.y + tops[static_cast<std::size_t>(i)] - scroll_.value, area.w,
                    tops[static_cast<std::size_t>(i) + 1] - tops[static_cast<std::size_t>(i)] - tok::kRowGap};
    };
    const Plate style = setting_plate();
    if (painted())
        c.list.push_clip({0.0f, area.y - 14.0f, 1920.0f, area.h + 28.0f});
    else
        c.list.push_clip({area.x - 8.0f, area.y - 6.0f, area.w + 16.0f, area.h + 12.0f});
    for (int i = 0; i < count; ++i)
        plate_rest(c, style, row_rect(i));
    if (selected >= 0)
    {
        // (Where it lands once the rows have scrolled: at the window's edge it holds still and they come under it.)
        Rect landed = row_rect(selected);
        landed.y += scroll_.value - scroll_.target;
        highlight_.to(landed, style.radius, selected);
        highlight_.draw_fill(c, style);
    }
    for (int i = 0; i < count; ++i)
    {
        const Rect r = row_rect(i);
        if (r.y + r.h >= area.y - 6.0f && r.y <= area.y + area.h + 6.0f)
        {
            c.list.push_opacity(painted() ? page::inside_share(r, area) : 1.0f);
            draw_row(c, r, rows[static_cast<std::size_t>(i)], badges_[static_cast<std::size_t>(i)], i == selected);
            c.list.pop_opacity();
        }
    }
    if (selected >= 0)
        highlight_.draw_ring(c, style);
    c.list.pop_clip();
    if (most > 0.0f)
    {
        // The scroll bar beside the rows.
        const float thumb = std::max(40.0f, area.h * area.h / (area.h + most));
        c.list.rounded_rect({area.x + area.w + 10.0f, area.y, 6.0f, area.h}, 3.0f, th().scroll_track);
        c.list.rounded_rect({area.x + area.w + 10.0f, area.y + (area.h - thumb) * (scroll_.value / most), 6.0f, thumb},
                            3.0f, th().scroll_thumb);
    }
}

void RowsPane::draw_page(Canvas &c, float top, std::span<const DialogRow> rows, int selected)
{
    using namespace page;
    const int count = static_cast<int>(rows.size());
    const bool lit = selected >= 0;
    if (lit)
        at_ = selected;
    at_ = std::clamp(at_, 0, std::max(0, count - 1));
    count_ = count;
    if (count == 0)
        return;
    const float down = std::max(0.0f, top - list_box().y), pitch = 92.0f;
    const float first = 262.0f + down, last = 846.0f;
    const int seen = static_cast<int>((last - first) / pitch) + 1;
    // The scroll keeps the chosen row in the window.
    const float most = std::max(0.0f, static_cast<float>(count - seen) * pitch), here = static_cast<float>(at_) * pitch;
    float to = placed_ ? scroll_.target : here - static_cast<float>(seen / 2) * pitch;
    to = std::clamp(std::max(std::min(to, here), here - static_cast<float>(seen - 1) * pitch), 0.0f, most);
    if (!placed_)
    {
        scroll_.snap(to);
        choice_.row = -1;
        choice_.update(0.0f, at_, count_);
        placed_ = true;
    }
    else if (to != scroll_.target)
    {
        scroll_.fly(to, motion_spec::kMoveSeconds);
        scroll_.update(motion_spec::kFrame, motion_spec::kMoveSeconds); // (seen in this frame)
    }
    const auto middle = [&](int i) { return first + static_cast<float>(i) * pitch - scroll_.value; };
    const Opening opening{kHeading.y + down, kHeading.width};
    const Rect clip{0.0f, first - pitch * 0.62f, 1920.0f, static_cast<float>(seen) * pitch + pitch * 0.24f};
    const auto faded = [&](int i) {
        const float y = middle(i);
        return std::min(tween::clamp01((y - clip.y) / (pitch * 0.5f)), tween::clamp01((clip.y + clip.h - y) / (pitch * 0.5f)));
    };
    const auto near = [&](int i) { return middle(i) > clip.y - pitch && middle(i) < clip.y + clip.h + pitch; };
    const auto on = [&](int i) { return lit ? choice_.on(i) : 0.0f; };

    // ---- the coats and the stroke ----
    if (row_bars())
    {
        c.list.push_clip(clip);
        for (int i = 0; i < count; ++i)
            if (near(i))
            {
                c.list.push_opacity(faded(i));
                row_dab(c, i, middle(i), on(i), pitch - 6.0f);
                c.list.pop_opacity();
            }
        c.list.pop_clip();
        ++c.laid;
        details_coat(c, {details_box().x, details_box().y + down, details_box().w, details_box().h - down});
        note_dab(c, row_right(), 904.0f);
    }
    else
    {
        list_coat(c, {list_box().x, list_box().y + down, list_box().w, list_box().h - down});
        details_coat(c, {details_box().x, details_box().y + down, details_box().w, details_box().h - down});
    }
    if (lit)
        list_choice(c, choice_, middle, first, first + static_cast<float>(seen - 1) * pitch, opening, pitch * 1.24f);

    // ---- the rows ----
    c.list.push_opacity(list_words(c));
    c.list.push_clip(clip);
    for (int i = 0; i < count; ++i)
    {
        if (!near(i))
            continue;
        const DialogRow &row = rows[static_cast<std::size_t>(i)];
        const float y = middle(i), inked = (lit ? choice_.ink(i) : 0.0f) * list_words(c), x = words_x() + (row.indent ? 40.0f : 0.0f);
        const OnMark ink(inked);
        c.list.push_opacity(faded(i));
        float right = row_right();
        if (row.toggle >= 0.0f)
        {
            c.list.push_opacity(row.toggle_faint ? 0.5f : 1.0f);
            toggle(c, right, y, row.toggle);
            c.list.pop_opacity();
            right -= 64.0f + tok::kSpace5;
        }
        if (row.tick > 0)
        {
            draw_icon(c, Icon::check, {right - 32.0f, y - 16.0f, 32.0f, 32.0f}, th().accent_pale, 3.4f);
            right -= 32.0f + tok::kSpace5;
        }
        float left = x;
        if (row.add)
        {
            c.list.line(left, y, left + 22.0f, y, 3.0f, th().title);
            c.list.line(left + 11.0f, y - 11.0f, left + 11.0f, y + 11.0f, 3.0f, th().title);
            left += 40.0f;
        }
        const float size = 30.0f + 7.0f * choice_.on(i);
        words(c, row.title, left, y + size * 0.35f, size, row.dim ? th().copy : th().title, 0.3f + 0.7f * on(i), right - left);
        c.list.pop_opacity();
    }
    c.list.pop_clip();
    words(c, fill(tr("{0} of {1}"), {std::to_string(at_ + 1), std::to_string(count)}), row_right(), 894.0f, 24.0f, th().copy, 0.0f, 0.0f, Align::right);
    c.list.pop_opacity();

    // ---- the chosen one ----
    const OnGround beside(Lies::side);
    const DialogRow &row = rows[static_cast<std::size_t>(at_)];
    c.list.push_opacity(tween::clamp01(choice_.detail.value) * detail_words(c));
    c.list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, down);
    const float line = title_.draw(c, std::string{row.title}, true);
    if (!row.state.empty())
        words(c, row.state, title_.x(true), line, 26.0f, tone_color(row.state_tone, th().value), 0.3f, title_.room(true));
    else if (row.indent)
    {
        // What it is a part of: the row it is set in under.
        int over = at_;
        while (over > 0 && rows[static_cast<std::size_t>(over)].indent)
            --over;
        words(c, rows[static_cast<std::size_t>(over)].title, title_.x(true), line, 26.0f, th().value, 0.3f, title_.room(true));
    }
    c.list.pop_transform();
    const float right = detail_right(), room = right - detail_x();
    float y = 400.0f + down;
    y = paragraph(c, row.detail, detail_x(), y, 28.0f, 40.0f, tone_color(row.detail_tone, th().title), room, 4);
    if (const std::string_view more = !row.enabled && !row.reason.empty() ? row.reason : row.detail_after; !more.empty())
        notice_block(c, more, detail_x(), y + 14.0f, 26.0f, 38.0f, tone_color(row.after_tone, th().value), room, 4, row.after_tone == Tone::warning);
    if (row.progress >= 0.0f)
        bar(c, detail_x(), right, y + 60.0f, row.progress);
    c.list.pop_opacity();
}

ListDialog::ListDialog()
{
    rise_.seconds = tok::kDialog;
    rise_.curve = tok::kEaseSlide;
    view_.wrap = true;
}

void ListDialog::open(int count, int selected)
{
    view_.visible = std::max(1, count); // (the rows' own scroll is the pane's)
    view_.reset(count, selected);
    pane_.restart();
    rise_.set(true);
}

tok::Interaction ListDialog::close()
{
    if (!rise_.open())
        return tok::Interaction::none;
    rise_.set(false);
    return tok::Interaction::dialog_close;
}

tok::Interaction ListDialog::move(int delta)
{
    return rise_.open() && view_.move(delta) ? tok::Interaction::move : tok::Interaction::none;
}

tok::Interaction ListDialog::choose(std::span<const DialogRow> rows)
{
    if (!rise_.open() || view_.selected >= static_cast<int>(rows.size()))
        return tok::Interaction::none;
    if (!rows[static_cast<std::size_t>(view_.selected)].enabled)
        return tok::Interaction::refuse;
    pane_.press();
    return tok::Interaction::select;
}

void ListDialog::update(float dt)
{
    view_.update(dt);
    pane_.update(dt);
    rise_.update(dt);
}

void ListDialog::draw(Canvas &c, std::string_view title, std::string_view subtitle, std::span<const DialogRow> rows,
                      std::span<const Hint> hints, std::string_view warning)
{
    const float v = rise_.value();
    if (v <= 0.001f)
        return;
    dialog_backdrop(c, v, !rise_.open());
    DialogContent content;
    content.title = title;
    content.subtitle = subtitle;
    content.rows = rows.first(std::min(rows.size(), static_cast<std::size_t>(std::max(0, view_.count))));
    content.hints = hints;
    content.warning = warning;
    pane_.draw(c, content, view_.selected, v);
}

// ---------------------------------------------------------------- DialogPane

void DialogPane::restart()
{
    placed_ = false;
    highlight_.reset();
    badges_.clear();
}

void DialogPane::update(float dt)
{
    if (!drawn_)
        restart();
    drawn_ = false;
    scroll_.update(dt);
    highlight_.update(dt);
    for (CheckBadge &badge : badges_)
        badge.update(dt);
}

void DialogPane::draw(Canvas &c, const DialogContent &content, int selected, float in)
{
    drawn_ = true;
    if (title_ != content.title)
    {
        restart();
        title_ = content.title;
    }
    const std::span<const DialogRow> rows = content.rows;
    const int count = static_cast<int>(rows.size());
    // The ticks as the rows have them now: a change animates, what the dialog opens with does not.
    const bool fresh = badges_.empty();
    badges_.resize(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i)
        badges_[i].set(rows[i].tick > 0, !fresh);
    // Each row as tall as what it holds (one line or two), tok::kRowGap apart.
    std::vector<float> tops(rows.size());
    std::vector<float> heights(rows.size());
    float total = 0.0f;
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        tops[i] = total;
        heights[i] = dialog_row_height(rows[i]);
        total += heights[i] + tok::kRowGap;
    }
    total = std::max(0.0f, total - tok::kRowGap);

    // What is above and under the rows. The lines are counted at the narrowest the panel gets, so
    // that a wider one only has room to spare.
    const float pad = layout::kDialogPad;
    const float size = th().size_small;
    const float line = std::max(32.0f, text_size(size) * 1.4f);
    const auto lines = [&](std::string_view value, float width, int most)
    {
        if (value.empty())
            return 0;
        return std::min(most, static_cast<int>(c.fonts.font->wrap(value, text_size(size), width).size()));
    };
    const float narrow = kDialogWidth - 2.0f * pad;
    const int text_lines = lines(content.text, narrow, content.text_most);
    const int warning_lines = lines(content.warning, narrow - 40.0f, 3);
    const int foot_lines = lines(content.footnote, narrow, 2);
    const int message_lines = lines(content.message, narrow - 40.0f, 2);
    const float code_size = content.code_large ? th().size_heading : size, pitch = std::max(34.0f, text_size(code_size) * 1.36f);
    const float code_height = content.code.empty() ? 0.0f : 32.0f + pitch * static_cast<float>(content.code.size());
    const auto block = [](float height) { return height > 0.0f ? height + tok::kSpace5 : 0.0f; };
    const float above = block(line * static_cast<float>(text_lines)) + block(line * static_cast<float>(warning_lines)) +
                        block(code_height) + block(content.has_picture ? picture_height(content) : 0.0f);
    const float below = foot_lines > 0 ? line * static_cast<float>(foot_lines) + tok::kSpace4 : 0.0f;
    const float foot = std::max(40.0f, line * static_cast<float>(message_lines));
    const float head = 56.0f + (content.subtitle.empty() ? 0.0f : 40.0f) +
                       tok::kSpace5;
    const float chrome = pad + head + above + below + tok::kSpace6 + foot + pad;

    // As tall as its rows while they fit on the screen; beyond that, as many whole rows as do.
    const float fits = kDialogBottom - kDialogTop - chrome;
    float list_height = total;
    if (total > fits)
    {
        list_height = 0.0f;
        for (std::size_t i = 0; i < tops.size(); ++i)
            if (tops[i] + heights[i] <= fits)
                list_height = tops[i] + heights[i];
    }
    const bool scrolls = total > list_height + 0.5f;

    // The selected row stays inside the window; the rows scroll on the focus motion.
    selected = std::clamp(selected, 0, std::max(0, count - 1));
    if (count > 0)
    {
        const std::size_t at = static_cast<std::size_t>(selected);
        const float sel_top = tops[at];
        const float sel_bottom = sel_top + heights[at];
        float target = placed_ ? scroll_.target() : sel_top - (list_height - (sel_bottom - sel_top)) * 0.5f;
        if (sel_top < target)
            target = sel_top;
        if (sel_bottom > target + list_height)
            target = sel_bottom - list_height;
        target = std::clamp(target, 0.0f, std::max(0.0f, total - list_height));
        if (!placed_ || motion() <= 0.0f)
        {
            scroll_.snap(target);
            placed_ = true;
        }
        else if (target != scroll_.target())
            scroll_.to_like(target, std::fabs(target - scroll_.value()));
    }
    const float scroll = count > 0 ? scroll_.value() : 0.0f;

    // Centred, or higher when that would reach the hints.
    const float height = chrome + list_height;
    const float panel_width = kDialogWidth + std::clamp((height - 640.0f) * 0.5f, 0.0f, kDialogWiden);
    const Rect panel{(1920.0f - panel_width) * 0.5f, std::min((1080.0f - height) * 0.5f, kDialogBottom - height),
                     panel_width, height};
    c.list.push_opacity(in);
    c.list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, rise_from(in));
    glass(c, panel, tok::kRadiusPanel, th().panel, th().panel_edge, 1.0f);
    const float left = panel.x + pad;
    const float width = panel.w - 2.0f * pad;
    float y = panel.y + pad;
    text_shrink(c, content.title, left, baseline(y, 56.0f, th().size_heading), th().size_heading, th().title, width);
    if (!content.subtitle.empty())
        text_shrink(c, content.subtitle, left, baseline(y + 56.0f, 40.0f, size), size, th().note, width);
    y += head;
    if (content.has_picture)
    {
        const float tall = picture_height(content), wide = tall * 16.0f / 9.0f;
        cover(c, std::string{content.picture}, {left + (width - wide) * 0.5f, y, wide, tall}, 14.0f);
        y += block(tall);
    }
    if (text_lines > 0)
    {
        notice_block(c, content.text, left, baseline(y, line, size), size, line,
                     content.text_warning ? th().warning : th().copy, width, text_lines, false);
        y += block(line * static_cast<float>(text_lines));
    }
    if (warning_lines > 0)
    {
        notice_block(c, content.warning, left, baseline(y, line, size), size, line, th().warning, width, warning_lines,
                     true);
        y += block(line * static_cast<float>(warning_lines));
    }
    if (!content.code.empty())
    {
        c.list.bordered_rect({left, y, width, code_height}, 14.0f, th().inset.with_alpha(0.75f), 1.0f,
                             th().row_edge.with_alpha(0.6f));
        for (std::size_t i = 0; i < content.code.size(); ++i)
            text(c, content.code[i], left + layout::kRowPad,
                 baseline(y + 16.0f + pitch * static_cast<float>(i), pitch, code_size), code_size, content.code_large ? th().title : th().accent_pale,
                 Align::left, content.code_large ? 2.0f : 0.0f);
        y += block(code_height);
    }

    const Rect window{left, y, width - (scrolls ? 24.0f : 0.0f), list_height};
    // (The bright stroke is longer than its row, and a little higher.)
    if (painted())
        c.list.push_clip({0.0f, window.y - 14.0f, 1920.0f, window.h + 28.0f});
    else
        c.list.push_clip({window.x - 8.0f, window.y - 8.0f, window.w + 16.0f, window.h + 16.0f});
    Plate style = in_group(setting_plate(), tok::kRowGap);
    style.lead = pad + 82.0f;
    const auto row_rect = [&](int i)
    {
        const std::size_t at = static_cast<std::size_t>(i);
        return Rect{window.x, window.y + tops[at] - scroll, window.w, heights[at]};
    };
    const auto seen = [&](const Rect &r) { return r.y + r.h > window.y - 8.0f && r.y < window.y + window.h + 8.0f; };
    for (int i = 0; i < count; ++i)
        if (const Rect r = row_rect(i); seen(r))
            plate_rest(c, style, r, i + 1 == count);
    if (count > 0)
    {
        // Where the selected row lands once the scroll has: the highlight and the rows arrive together.
        Rect landed = row_rect(selected);
        landed.y += scroll - scroll_.target();
        highlight_.to(landed, style.radius, selected);
        highlight_.draw_fill(c, style);
    }
    for (int i = 0; i < count; ++i)
    {
        const Rect r = row_rect(i);
        if (seen(r))
            draw_row(c, r, rows[static_cast<std::size_t>(i)], badges_[static_cast<std::size_t>(i)], i == selected);
    }
    if (count > 0)
        highlight_.draw_ring(c, style);
    c.list.pop_clip();
    if (scrolls)
    {
        // The scroll bar: the window's share of the list, where the window is in it.
        const float x = window.x + window.w + 14.0f;
        c.list.set_role(gfx::Role::scrollbar);
        if (!painted())
            c.list.rounded_rect({x, window.y, 10.0f, window.h}, 5.0f, th().scroll_track.with_alpha(0.53f));
        const float thumb = std::max(64.0f, window.h * list_height / std::max(1.0f, total));
        const float at = tween::clamp01(scroll / std::max(1.0f, total - list_height));
        if (painted())
            scroll_stroke(c, {x, window.y + (window.h - thumb) * at, 10.0f, thumb});
        else
            c.list.rounded_rect({x, window.y + (window.h - thumb) * at, 10.0f, thumb}, 5.0f, th().scroll_thumb);
        c.list.set_role(gfx::Role::none);
    }
    y += list_height;
    if (foot_lines > 0)
        text_block(c, content.footnote, left, baseline(y + tok::kSpace4, line, size), size, line, th().meta, width,
                   foot_lines, kShrink);
    const float bottom = panel.y + panel.h - pad;
    if (message_lines > 0)
        notice_block(c, content.message, left, baseline(bottom - foot, foot / static_cast<float>(message_lines), size),
                     size, line, content.message_warning ? th().warning : th().accent_pale, width, message_lines,
                     content.message_warning);
    else
        draw_hints(c, content.hints.data(), static_cast<int>(content.hints.size()), left, bottom - 20.0f, th().muted,
                   width);
    c.list.pop_transform();
    c.list.pop_opacity();
}

// ---------------------------------------------------------------- HintBar

namespace
{
int hint_rank(const Hint &hint)
{
    if (hint.after_triangle)
        return 7;
    switch (hint.button)
    {
    case Pad::cross:
        return 0;
    case Pad::circle:
        return 2;
    case Pad::square:
        return 4;
    case Pad::triangle:
        return 6;
    case Pad::dpad:
    case Pad::updown:
    case Pad::leftright:
        return 8;
    case Pad::l1:
    case Pad::r1:
        return 10;
    case Pad::options:
        return 12;
    default:
        return 14;
    }
}
} // namespace

float draw_hint_bar(Canvas &c, std::span<const Hint> hints, std::string_view status, bool warning, float alpha)
{
    std::vector<Hint> ordered(hints.begin(), hints.end());
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const Hint &a, const Hint &b) { return hint_rank(a) < hint_rank(b); });
    if (look_style() != nullptr)
    {
        const OnGround straight(Lies::ground);
        ButtonHintStyle style = ButtonHintStyle::painted_hints();
        style.text = 27.0f;
        const float left = 120.0f, right = c.foot_right, y = shaped::kHintsY;
        c.list.push_opacity(alpha);
        float taken = 0.0f;
        if (!status.empty() && !warning)
        {
            // What the app says about itself ("12 games installed  /  Firmware ready") gives way to the hints, part by part.
            static gfx::DrawList measured;
            measured.clear();
            Canvas m{measured, c.fonts, c.textures, c.backdrop, c.time};
            const float hinted = draw_hints(m, ordered.data(), static_cast<int>(ordered.size()), 0.0f, 0.0f, th().title, 0.0f, style);
            while (!status.empty() && hinted * 0.86f + 60.0f + text_width(c, status, 26.0f) > right - left)
            {
                const std::size_t cut = status.rfind("  /  ");
                status = cut == status.npos ? std::string_view{} : status.substr(0, cut);
            }
        }
        if (!status.empty())
            taken = notice(c, status, right, y + 9.0f, 26.0f, warning ? th().warning : th().copy, 520.0f, warning, Align::right) + 60.0f;
        const float wide = draw_hints(c, ordered.data(), static_cast<int>(ordered.size()), left, y, th().title, right - left - taken, style);
        c.list.pop_opacity();
        return wide;
    }
    if (crafted())
    {
        // Each on a stroke of its own, as long as what it holds; the hints' starts under the panels' left edge.
        const bool paint = painted();
        const float left = paint ? 112.0f : layout::kMargin, right = 1920.0f - layout::kMargin;
        const float y = tok::kHintBarY + (paint ? 16.0f : 0.0f); // (the strip needs room under the page's coat)
        const float pad = 8.0f, tall = 46.0f;
        const ButtonHintStyle style = paint ? ButtonHintStyle::painted_hints() : ButtonHintStyle::hints();
        const float size = paint ? style.text : th().size_small;
        static gfx::DrawList measured;
        measured.clear();
        Canvas m{measured, c.fonts, c.textures, c.backdrop, c.time};
        c.list.push_opacity(alpha);
        float taken = 0.0f;
        if (!status.empty())
        {
            const Color ink = warning ? th().warning : th().title;
            const float wide = notice(m, status, 0.0f, 0.0f, size, ink, 600.0f, warning);
            const float x = right - 20.0f - wide;
            strip(c, {x - 2.0f * pad, y - tall * 0.5f, wide + 3.0f * pad, tall});
            notice(c, status, x, y + size * 0.35f, size, ink, 600.0f, warning);
            taken = wide + 130.0f;
        }
        const float wide = draw_hints(m, ordered.data(), static_cast<int>(ordered.size()), 0.0f, 0.0f, th().copy,
                                      right - left - taken, style);
        if (!ordered.empty() && paint)
        {
            const float beyond = status.empty() ? 120.0f : 74.0f, length = left - 38.0f + wide + 2.0f * pad + beyond;
            lay(c, {38.0f, y + 9.0f, length, 84.0f, -18.0f / length, beyond * 0.85f}, 0, 2.0f);
        }
        else if (!ordered.empty())
            strip(c, {left - pad, y - tall * 0.5f, wide + 2.0f * pad, tall});
        draw_hints(c, ordered.data(), static_cast<int>(ordered.size()), left, y, paint ? th().title : th().copy, right - left - taken, style);
        c.list.pop_opacity();
        return wide;
    }
    c.list.push_opacity(alpha);
    const float left = layout::kMargin;
    const float right = 1920.0f - layout::kMargin;
    c.list.rounded_rect({left, tok::kHintRuleY, right - left, 1.0f}, 0.0f, th().text.with_alpha(0.10f));
    float status_width = 0.0f;
    if (!status.empty())
        status_width = notice(c, status, right, tok::kHintBarY + 7.0f, th().size_small,
                              warning ? th().warning : th().caption, 720.0f, warning, Align::right) +
                       tok::kSpace8;
    const float width = draw_hints(c, ordered.data(), static_cast<int>(ordered.size()), left, tok::kHintBarY,
                                   th().muted, right - left - status_width);
    c.list.pop_opacity();
    return width;
}

} // namespace pe::ui
