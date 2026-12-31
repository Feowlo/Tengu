// EglantinePS5 - Shared components: a row of cards to choose from.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/components.hpp"

#include "pe/core/strings.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace pe::ui
{

namespace
{
Plate card_plate()
{
    Plate style = row_plate();
    style.radius = shapes().row;
    if (crafted())
    {
        // Painted over the panel: a darker stroke (words keep their contrast).
        style.on_panel = false;
        style.fill = th().level_track.with_alpha(0.55f);
    }
    return style;
}
} // namespace

void CardChooser::reset(int count, int selected)
{
    count_ = std::clamp(count, 0, kMax);
    highlighted_ = std::clamp(selected, 0, std::max(0, count_ - 1));
    selected_ = selected < 0 ? -1 : highlighted_;
    for (int i = 0; i < kMax; ++i)
    {
        check_[i].seconds = tok::kCheck;
        check_[i].curve = tok::kEaseFade;
        check_[i].jump(i == selected_);
        badge_[i].set(i == selected_, false);
    }
    highlight_.reset();
}

tok::Interaction CardChooser::move(int delta)
{
    const int next = std::clamp(highlighted_ + delta, 0, std::max(0, count_ - 1));
    if (next == highlighted_)
        return tok::Interaction::none; // at the end of the row: nothing moves, nothing sounds
    highlighted_ = next;
    return tok::Interaction::move;
}

tok::Interaction CardChooser::move(Key key)
{
    if (key == Key::left || key == Key::right)
        return move(key == Key::right ? 1 : -1);
    return tok::Interaction::none;
}

tok::Interaction CardChooser::choose(std::span<const Card> cards)
{
    if (highlighted_ < 0 || highlighted_ >= static_cast<int>(cards.size()))
        return tok::Interaction::none;
    if (!cards[static_cast<std::size_t>(highlighted_)].enabled)
        return tok::Interaction::refuse;
    highlight_.press();
    if (highlighted_ != selected_)
    {
        if (selected_ >= 0)
        {
            check_[selected_].set(false);
            badge_[selected_].set(false);
        }
        selected_ = highlighted_;
        check_[selected_].set(true);
        badge_[selected_].set(true);
    }
    return tok::Interaction::select;
}

void CardChooser::update(float dt)
{
    highlight_.update(dt);
    for (Transition &check : check_)
        check.update(dt);
    for (CheckBadge &badge : badge_)
        badge.update(dt);
}

float CardChooser::check(int i) const
{
    return i >= 0 && i < kMax ? check_[i].value() : 0.0f;
}

void CardChooser::draw(Canvas &c, const Rect &area, std::span<const Card> cards, bool focused)
{
    const int n = std::min(static_cast<int>(cards.size()), kMax);
    if (n <= 0)
        return;
    const auto check_of = [&](int i) { return check_[i].value(); };
    const int lit_card = highlighted_;
    const float gap = tok::kCardGap;
    const float w = (area.w - gap * static_cast<float>(n - 1)) / static_cast<float>(n);
    const auto card_rect = [&](int i) { return Rect{area.x + (w + gap) * static_cast<float>(i), area.y, w, area.h}; };
    const Plate style = card_plate();
    for (int i = 0; i < n; ++i)
        plate_rest(c, style, card_rect(i));
    if (focused)
    {
        highlight_.to(card_rect(lit_card), style.radius, highlighted_);
        highlight_.draw_fill(c, style);
    }
    // Selected: an accent wash and edge over the fill. As the highlight arrives on it the edge fades
    // out: the white ring is then its one border, and the wash and the check still say "chosen".
    for (int i = 0; i < n; ++i)
        if (const float chosen = check_of(i); chosen > 0.001f)
        {
            const Color wash = th().accent.with_alpha(0.16f * chosen);
            const float edge = 1.0f - (focused ? motion_spec::ring_share(highlight_.rect(), card_rect(i)) : 0.0f);
            if (painted())
            {
                // (Its check says so too; under the mark the line has nothing to add.)
                const Rect r = card_rect(i);
                here_line(c, r.x + r.w * 0.5f - 34.0f, r.y + r.h - 14.0f, 68.0f, chosen * (1.0f - motion_spec::paint_ink(r)));
            }
            else if (edge <= 0.001f)
                c.list.rounded_rect(card_rect(i), style.radius, wash);
            else
                c.list.bordered_rect(card_rect(i), style.radius, wash, 2.0f, th().accent.with_alpha(0.85f * chosen * edge));
        }
    // A card with a picture: the picture over its name.
    const bool pictures = std::any_of(cards.begin(), cards.begin() + n, [](const Card &card) { return !card.picture.empty(); });
    // The block is sized by the row (any icon / any second line), so labels line up across the row.
    const bool icons = std::any_of(cards.begin(), cards.begin() + n, [](const Card &card) { return card.icon != Icon::none; });
    const bool details = std::any_of(cards.begin(), cards.begin() + n,
                                     [](const Card &card) { return !card.detail.empty() || !card.reason.empty(); });
    for (int i = 0; i < n; ++i)
    {
        const Card &card = cards[static_cast<std::size_t>(i)];
        const Rect r = card_rect(i);
        const float lit = focused && i == lit_card ? 1.0f : 0.0f;
        const OnMark on_paint(motion_spec::paint_ink(r));
        const float chosen = check_of(i);
        const float faded = card.enabled ? 1.0f : 0.45f;
        const float cx = r.x + r.w * 0.5f;
        const Color ink = gfx::mix(th().body, th().title, std::max(motion_spec::focus_tint(lit), chosen)).with_alpha(faded);
        // Its icon, label and line under it as one block centred in the card: a card without an
        // icon or a second line has no empty room above or below what it holds.
        constexpr float kIcon = 56.0f, kIconGap = 12.0f, kLabel = 32.0f, kDetailGap = 2.0f, kDetail = 30.0f;
        if (pictures)
        {
            const float side = tok::kSpace3;
            const float tall = std::min(r.h - kLabel - 3.0f * side, (r.w - 2.0f * side) * 9.0f / 16.0f);
            const float wide = tall * 16.0f / 9.0f;
            const float top = r.y + (r.h - tall - side - kLabel) * 0.5f;
            if (const std::uint32_t texture = c.textures.background_card(std::string{card.picture}); texture != 0)
                c.list.rounded_image(texture, {cx - wide * 0.5f, top, wide, tall}, {0.0f, 0.0f, 1.0f, 1.0f}, 10.0f,
                                     Color{1.0f, 1.0f, 1.0f, faded});
            text_shrink(c, card.label, cx, baseline(top + tall + side, kLabel, th().size_text), th().size_text, ink,
                        r.w - 2.0f * side, Align::center);
            draw_check_badge(c, r.x + r.w - 32.0f, r.y + 32.0f, badge_[i]);
            continue;
        }
        const bool has_icon = icons;
        const bool has_detail = details;
        const float block = (has_icon ? kIcon + kIconGap : 0.0f) + kLabel + (has_detail ? kDetailGap + kDetail : 0.0f);
        float y = r.y + (r.h - block) * 0.5f;
        if (has_icon)
        {
            if (card.icon != Icon::none)
                draw_icon(c, card.icon, {cx - kIcon * 0.5f, y, kIcon, kIcon}, ink, 3.0f);
            y += kIcon + kIconGap;
        }
        // (On paint the names are larger: one with the check keeps clear of it.)
        text_shrink(c, card.label, cx, baseline(y, kLabel, th().size_text), th().size_text, ink,
                    r.w - 2.0f * (painted() && chosen > 0.01f ? 30.0f : tok::kSpace5), Align::center);
        const float detail_baseline = baseline(y + kLabel + kDetailGap, kDetail, th().size_small);
        if (!card.enabled && !card.reason.empty())
            text_shrink(c, card.reason, cx, detail_baseline, th().size_small, th().meta, r.w - 2.0f * tok::kSpace5,
                        Align::center);
        else if (!card.detail.empty())
            // (On a lighter or a rose stroke the quiet grey would not do.)
            text_shrink(c, card.detail, cx, detail_baseline, th().size_small,
                        (painted() ? gfx::mix(th().body, th().title, chosen) : th().muted).with_alpha(faded),
                        r.w - 2.0f * tok::kSpace5, Align::center);
        // The corner badge: the check of the selected card, a lock on one that cannot be chosen.
        const bool styled = look_style() != nullptr; // (inside the corner, whatever that is cut like)
        // (On paint on the corner: the names are larger.)
        const float bx = r.x + r.w - (styled ? 34.0f : painted() ? 14.0f : 28.0f), by = r.y + (styled ? 30.0f : painted() ? 12.0f : 28.0f);
        if (!card.enabled)
            draw_icon(c, Icon::lock, {bx - 10.0f, by - 10.0f, 20.0f, 20.0f}, th().meta, 2.0f);
        else
            draw_check_badge(c, bx, by, badge_[i]);
    }
    if (focused)
        highlight_.draw_ring(c, style);
    // A card's tag sits on its top edge, centred (clear of the icon, the name and the check), over
    // the ring.
    const Color tag_fill = gfx::mix(th().panel, th().text, 0.16f);
    for (int i = 0; i < n; ++i)
        if (const Card &card = cards[static_cast<std::size_t>(i)]; !card.tag.empty())
        {
            const Rect r = card_rect(i);
            const float tag_width = text_width(c, card.tag, th().size_small) + 2.0f * tok::kSpace3;
            draw_tag(c, card.tag, r.x + (r.w + tag_width) * 0.5f, r.y, th().title.with_alpha(card.enabled ? 1.0f : 0.45f),
                     Color{tag_fill.r, tag_fill.g, tag_fill.b, 1.0f});
        }
}

} // namespace pe::ui
