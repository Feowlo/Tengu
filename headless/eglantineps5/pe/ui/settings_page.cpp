// EglantinePS5 - A settings page: the category column and the focused category's rows.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/settings_page.hpp"

#include "pe/ui/layout.hpp"

#include <algorithm>

namespace pe::ui
{

using tok::Interaction;

namespace
{
constexpr float kHeadHeight = 64.0f;  // the category's name over its rows
constexpr float kAboutHeight = 40.0f; // its line of about text
constexpr float kRowsInset = layout::kPad; // the rows inside the options panel
constexpr float kCardHeight = tok::kCardHeight;
constexpr float kCardsWidth = 1120.0f;

SettingRow as_setting_row(const PageRow &row, float switch_position)
{
    SettingRow out;
    out.label = row.label;
    out.help = row.help;
    out.value = row.value;
    switch (row.kind)
    {
    case PageRow::Kind::toggle:
        out.kind = RowKind::toggle;
        break;
    case PageRow::Kind::choice:
        out.kind = RowKind::value;
        break;
    case PageRow::Kind::link:
        out.kind = RowKind::link;
        break;
    case PageRow::Kind::action:
        out.kind = RowKind::action;
        break;
    }
    out.switch_position = switch_position;
    out.changed = row.changed;
    out.resettable = static_cast<bool>(row.reset);
    out.enabled = row.enabled;
    out.reason = row.reason;
    out.warning = row.warning;
    return out;
}

// The "Advanced options" row that folds the risky ones (in place: no ">").
PageRow advanced_row(bool open, int folded, bool changed)
{
    PageRow row;
    row.kind = PageRow::Kind::action;
    row.label = tr("Advanced options");
    row.help = fill(open ? tr("Riskier settings: {0}. Faster, but some games can break") :
                           tr("Riskier settings, hidden: {0}"),
                    {std::to_string(folded)});
    row.value = open ? tr("Hide") : tr("Show");
    row.warning = true;
    row.changed = changed;
    row.key = -1000;
    return row;
}

} // namespace

SettingsPage::SettingsPage()
{
    cards_rise_.seconds = tok::kDialog;
    cards_rise_.curve = tok::kEaseSlide;
}

void SettingsPage::reset(int categories, int selected)
{
    column_.reset(categories, selected);
    category_changed();
    dialog_ = Dialog::none;
    closing_ = -1.0f;
    if (list_.shown())
        list_.close();
    cards_rise_.jump(false);
}

void SettingsPage::category_changed()
{
    tab_ = 0;
    tab_dir_ = 0;
    tabs_bar_.reset();
    row_ = 0;
    advanced_open_ = false;
    content_age_ = 0.0f;
    scroll_placed_ = false;
    highlight_.reset();
    switches_.clear();
    visit_.clear();
}

namespace
{
// What "Undo your changes here" keeps of a choice.
int visit_value(const PageRow &row)
{
    return row.restore ? row.state : row.chosen;
}

long long visit_id(int tab, int index)
{
    return (static_cast<long long>(tab) << 32) | static_cast<unsigned>(index);
}
} // namespace

void SettingsPage::note_visit(const PageModel &model)
{
    if (!column_.entered())
        return;
    for (int i = 0; i < static_cast<int>(model.rows.size()); ++i)
    {
        const PageRow &row = model.rows[static_cast<std::size_t>(i)];
        if (row.kind == PageRow::Kind::link || row.kind == PageRow::Kind::action)
            continue;
        visit_.try_emplace(visit_id(tab_, i), Seen{row.key, row.on, visit_value(row)});
    }
}

bool SettingsPage::visit_changed(const PageModel &model) const
{
    for (int i = 0; i < static_cast<int>(model.rows.size()); ++i)
    {
        const PageRow &row = model.rows[static_cast<std::size_t>(i)];
        const auto seen = visit_.find(visit_id(tab_, i));
        if (seen == visit_.end() || seen->second.key != row.key)
            continue;
        if ((row.kind == PageRow::Kind::toggle && row.on != seen->second.on) ||
            (row.kind == PageRow::Kind::choice && visit_value(row) != seen->second.chosen && seen->second.chosen >= 0))
            return true;
    }
    return false;
}

bool SettingsPage::undo_visit(const PageModel &model)
{
    bool any = false;
    for (int i = 0; i < static_cast<int>(model.rows.size()); ++i)
    {
        const PageRow &row = model.rows[static_cast<std::size_t>(i)];
        const auto seen = visit_.find(visit_id(tab_, i));
        if (seen == visit_.end() || seen->second.key != row.key || !row.enabled)
            continue;
        if (row.kind == PageRow::Kind::toggle && row.on != seen->second.on && row.toggle)
            any = row.toggle(seen->second.on) || any;
        else if (row.kind == PageRow::Kind::choice && visit_value(row) != seen->second.chosen &&
                 seen->second.chosen >= 0)
        {
            const std::function<bool(int)> &put = row.restore ? row.restore : row.choose;
            any = (put && put(seen->second.chosen)) || any;
        }
    }
    return any;
}

bool SettingsPage::dialog_open() const
{
    return dialog_ != Dialog::none;
}

MusicPreview SettingsPage::music_preview() const
{
    if (dialog_ != Dialog::list || dialog_music_ == MusicRow::none || music_heard_ < 0)
        return {};
    return {dialog_music_, music_heard_};
}

bool SettingsPage::on_tick(const PageModel &model) const
{
    if (dialog_ != Dialog::list || dialog_row_ < 0 || dialog_row_ >= static_cast<int>(model.rows.size()))
        return false;
    const std::vector<int> &ticks = model.rows[static_cast<std::size_t>(dialog_row_)].ticks;
    const int at = list_.selected();
    return at >= 0 && at < static_cast<int>(ticks.size()) && ticks[static_cast<std::size_t>(at)] >= 0;
}

bool SettingsPage::wants_bumpers(const PageModel &model) const
{
    // (A category's tabs are on L2/R2, so L1/R1 always go along the page bar outside a dialog.)
    (void)model;
    return dialog_open();
}

std::vector<int> SettingsPage::shown_rows(const PageModel &model) const
{
    std::vector<int> shown;
    int folded = 0;
    for (int i = 0; i < static_cast<int>(model.rows.size()); ++i)
    {
        if (model.rows[static_cast<std::size_t>(i)].advanced)
            ++folded;
        else
            shown.push_back(i);
    }
    if (folded > 0)
    {
        shown.push_back(-1);
        if (advanced_open_)
            for (int i = 0; i < static_cast<int>(model.rows.size()); ++i)
                if (model.rows[static_cast<std::size_t>(i)].advanced)
                    shown.push_back(i);
    }
    return shown;
}

PageResult SettingsPage::choose_in_dialog(const PageModel &model)
{
    if (dialog_ == Dialog::reset)
    {
        const int chosen = list_.selected();
        const int action = chosen >= 0 && chosen < static_cast<int>(dialog_actions_.size()) ?
                               dialog_actions_[static_cast<std::size_t>(chosen)] : -1;
        closing_ = tok::kCheck;
        const bool done = action == 0   ? undo_visit(model) :
                          action == 1   ? model.reset_category && model.reset_category() :
                          action == 2   ? model.reset_all && model.reset_all() :
                                          false;
        if (!done)
            return {Interaction::refuse, PageEvent::none};
        switches_.clear();
        return {Interaction::reset, PageEvent::changed};
    }
    if (dialog_row_ < 0 || dialog_row_ >= static_cast<int>(model.rows.size()))
        return {};
    const PageRow &row = model.rows[static_cast<std::size_t>(dialog_row_)];
    const int chosen = dialog_ == Dialog::cards ? cards_.highlighted() : list_.selected();
    if (dialog_ == Dialog::cards)
    {
        std::vector<Card> cards(row.choices.size());
        for (std::size_t i = 0; i < cards.size(); ++i)
            cards[i].label = row.choices[i];
        const Interaction what = cards_.choose(cards);
        if (what != Interaction::select)
            return {what, PageEvent::none};
    }
    else
    {
        std::vector<DialogRow> rows(row.choices.size());
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            rows[i].title = row.choices[i];
            rows[i].enabled = i >= row.blocked.size() || row.blocked[i].empty();
        }
        const Interaction what = list_.choose(rows);
        if (what != Interaction::select)
            return {what, PageEvent::none};
    }
    if (on_tick(model))
    {
        if (!row.choose || !row.choose(chosen))
            return {Interaction::refuse, PageEvent::none};
        return {Interaction::toggle, PageEvent::changed, row.ticks[static_cast<std::size_t>(chosen)] > 0 ? -1 : 1};
    }
    dialog_chosen_ = chosen;
    closing_ = tok::kCheck; // the check (or the press) shows, then it closes
    if (chosen == row.chosen)
        return {Interaction::select, PageEvent::none};
    if (!row.choose || !row.choose(chosen))
        return {Interaction::refuse, PageEvent::none};
    return {Interaction::select, PageEvent::changed};
}

void SettingsPage::fit(const PageModel &model)
{
    const int n = static_cast<int>(model.categories.size());
    if (column_.count() != n)
    {
        const bool was_entered = column_.entered();
        column_.reset(n, column_.selected());
        if (was_entered)
            column_.transition().jump(true);
    }
}

PageResult SettingsPage::press(Key key, const PageModel &model)
{
    fit(model);
    note_visit(model); // (before anything this press changes)
    // ---- a dialog over the page ----
    if (dialog_open())
    {
        if (closing_ >= 0.0f)
            return {}; // it is closing on a choice
        if (key == Key::circle)
        {
            closing_ = -1.0f;
            if (dialog_ == Dialog::cards)
                cards_rise_.set(false);
            else
                list_.close();
            dialog_ = Dialog::none;
            return {Interaction::dialog_close, PageEvent::none};
        }
        if (key == Key::cross)
            return choose_in_dialog(model);
        if (dialog_ == Dialog::cards)
            return {cards_.move(key), PageEvent::none};
        if (key == Key::up || key == Key::down)
            return {list_.move(key == Key::down ? 1 : -1), PageEvent::none};
        return {};
    }

    const int category = column_.selected();
    const bool has_category = category < static_cast<int>(model.categories.size());
    const std::vector<std::string> no_tabs;
    const std::vector<std::string> &tabs =
        has_category ? model.categories[static_cast<std::size_t>(category)].tabs : no_tabs;

    // ---- Options: reset the category, or everything ----
    if (key == Key::options)
    {
        dialog_titles_.clear();
        dialog_details_.clear();
        dialog_actions_.clear();
        if (column_.entered() && visit_changed(model))
        {
            dialog_titles_.push_back(tr("Undo your changes here"));
            dialog_details_.push_back(tr("Undoes what you changed on this page since you opened it."));
            dialog_actions_.push_back(0);
        }
        if (model.reset_category && has_category)
        {
            dialog_titles_.push_back(fill(tr("Reset {0}"), {model.categories[static_cast<std::size_t>(category)].label}));
            dialog_details_.push_back(tr("Only the settings on this page go back to their defaults."));
            dialog_actions_.push_back(1);
        }
        if (model.reset_all)
        {
            dialog_titles_.push_back(model.reset_all_label.empty() ? std::string{tr("Reset all settings")} :
                                                                     model.reset_all_label);
            dialog_details_.push_back(model.reset_all_detail);
            dialog_actions_.push_back(2);
        }
        if (dialog_titles_.empty())
            return {};
        dialog_ = Dialog::reset;
        dialog_title_ = tr("Reset");
        dialog_subtitle_ = tr("Choose what goes back to its default.");
        dialog_icons_.clear();
        dialog_ticks_.clear();
        dialog_chosen_ = -1;
        list_.open(static_cast<int>(dialog_titles_.size()), 0);
        return {Interaction::dialog_open, PageEvent::none};
    }

    // ---- the column ----
    if (!column_.entered())
    {
        switch (key)
        {
        case Key::up:
            if (category == 0)
                return {Interaction::move, PageEvent::to_bar};
            [[fallthrough]];
        case Key::down:
        {
            const Interaction what = column_.move(key == Key::down ? 1 : -1);
            if (what == Interaction::move)
            {
                category_changed();
                return {what, PageEvent::category};
            }
            return {what, PageEvent::none};
        }
        case Key::cross:
        case Key::right:
            if (!has_category || !model.categories[static_cast<std::size_t>(category)].enabled)
                return {key == Key::cross ? Interaction::refuse : Interaction::none, PageEvent::none};
            row_ = 0;
            highlight_.reset();
            visit_.clear(); // a new visit: "Undo your changes here" starts from here
            return {column_.enter(), PageEvent::none};
        case Key::circle:
            return {Interaction::back, PageEvent::leave};
        default:
            return {};
        }
    }

    // ---- in a category ----
    const std::vector<int> shown = shown_rows(model);
    const int count = static_cast<int>(shown.size());
    row_ = std::clamp(row_, 0, std::max(0, count - 1));
    if (const int delta = tabs_bar_.direction(key); delta != 0)
    {
        if (tabs.size() < 2)
            return {};
        const int next = std::clamp(tab_ + delta, 0, static_cast<int>(tabs.size()) - 1);
        if (next == tab_)
            return {};
        tab_dir_ = next > tab_ ? 1 : -1;
        tab_ = next;
        row_ = 0;
        advanced_open_ = false;
        content_age_ = 0.0f;
        scroll_placed_ = false;
        highlight_.reset();
        switches_.clear();
        return {TabBar::kMoved, PageEvent::category};
    }
    switch (key)
    {
    case Key::circle:
    case Key::left:
        return {column_.back(), PageEvent::none};
    case Key::up:
        if (row_ == 0)
            return {Interaction::move, PageEvent::to_bar};
        --row_;
        return {Interaction::move, PageEvent::none};
    case Key::down:
        if (row_ + 1 >= count)
            return {};
        ++row_;
        return {Interaction::move, PageEvent::none};
    default:
        break;
    }
    if (count == 0)
        return {};
    const int index = shown[static_cast<std::size_t>(row_)];
    if (index < 0)
    {
        // "Advanced options": Cross unfolds them under it, or folds them away.
        if (key != Key::cross)
            return {};
        advanced_open_ = !advanced_open_;
        highlight_.press();
        return {advanced_open_ ? Interaction::open : Interaction::back, PageEvent::none};
    }
    const PageRow &row = model.rows[static_cast<std::size_t>(index)];
    if (key != Key::cross)
        return {};
    if (!row.enabled)
        return {Interaction::refuse, PageEvent::none};
    highlight_.press();
    switch (row.kind)
    {
    case PageRow::Kind::toggle:
        if (!row.toggle || !row.toggle(!row.on))
            return {Interaction::refuse, PageEvent::none};
        return {Interaction::toggle, PageEvent::changed, row.on ? -1 : 1};
    case PageRow::Kind::link:
    case PageRow::Kind::action:
        if (row.open)
            row.open();
        return {Interaction::select, PageEvent::none};
    case PageRow::Kind::choice:
        break;
    }
    // The choices: cards for a few, a list for more. Moving there only highlights.
    dialog_row_ = index;
    dialog_music_ = row.music;
    music_focus_ = -1;
    music_heard_ = -1;
    dialog_titles_ = row.choices;
    dialog_details_ = row.details;
    dialog_icons_ = row.icons;
    dialog_pictures_ = row.pictures;
    dialog_preview_ = row.preview;
    preview_.reset();
    dialog_title_ = row.choices_title.empty() ? row.label : row.choices_title;
    dialog_subtitle_ = row.help;
    dialog_chosen_ = row.ticks.empty() ? row.chosen : -1; // (ticks mark themselves)
    dialog_ticks_ = row.ticks;
    closing_ = -1.0f;
    if (row.cards && (row.choices.size() <= 4 || row.preview == PreviewKind::look))
    {
        dialog_ = Dialog::cards;
        cards_.reset(static_cast<int>(row.choices.size()), std::max(0, row.chosen));
        cards_rise_.set(true);
    }
    else
    {
        dialog_ = Dialog::list;
        // With nothing chosen alone, on the first tick.
        int at = row.chosen;
        for (std::size_t i = 0; at < 0 && i < row.ticks.size(); ++i)
            if (row.ticks[i] > 0)
                at = static_cast<int>(i);
        list_.open(static_cast<int>(row.choices.size()), std::max(0, at));
    }
    return {Interaction::dialog_open, PageEvent::none};
}

void SettingsPage::update(float dt)
{
    column_.update(dt);
    highlight_.update(dt);
    tabs_bar_.update(dt, tab_);
    scroll_.update(dt, motion_spec::follow_curve);
    content_age_ += dt;
    for (auto &entry : switches_)
        entry.second.update(dt);
    list_.update(dt);
    if (dialog_ == Dialog::list && dialog_music_ != MusicRow::none && closing_ < 0.0f)
    {
        if (list_.selected() != music_focus_)
        {
            music_focus_ = list_.selected();
            music_dwell_ = 0.0f;
        }
        else if ((music_dwell_ += dt) >= kMusicDwell)
            music_heard_ = music_focus_;
    }
    cards_.update(dt);
    cards_rise_.update(dt);
    if (cards_rise_.value() > 0.0f)
        preview_.update(dt);
    if (closing_ >= 0.0f)
    {
        closing_ -= dt;
        if (closing_ < 0.0f)
        {
            if (dialog_ == Dialog::cards)
                cards_rise_.set(false);
            else
                list_.close();
            dialog_ = Dialog::none;
        }
    }
}

std::vector<Hint> SettingsPage::hints(const PageModel &model) const
{
    std::vector<Hint> out;
    if (dialog_ == Dialog::cards)
        return {{Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}, {Pad::leftright, TR("Move")}};
    if (dialog_ != Dialog::none)
        return {{Pad::cross, on_tick(model) ? TR("Turn on or off") : TR("Choose")},
                {Pad::circle, TR("Back")},
                {Pad::updown, TR("Move")}};
    const int category = column_.selected();
    const bool has_category = category < static_cast<int>(model.categories.size());
    if (!column_.entered())
    {
        out = {{Pad::cross, TR("Open")}, {Pad::circle, TR("Back")}, {Pad::updown, TR("Categories")}};
        if (model.reset_all)
            out.push_back({Pad::options, TR("Reset all")});
        return out;
    }
    const std::vector<int> shown = shown_rows(model);
    const int index = row_ < static_cast<int>(shown.size()) ? shown[static_cast<std::size_t>(row_)] : -2;
    if (index >= 0)
    {
        const PageRow &row = model.rows[static_cast<std::size_t>(index)];
        out.push_back({Pad::cross, row.kind == PageRow::Kind::toggle ? TR("Turn on or off") :
                                   row.kind == PageRow::Kind::choice ? TR("Change") :
                                   row.kind == PageRow::Kind::action ? TR("Choose") : TR("Open")});
    }
    else if (index == -1)
        out.push_back({Pad::cross, advanced_open_ ? TR("Hide") : TR("Show")});
    out.push_back({Pad::circle, TR("Categories")});
    if (has_category && model.categories[static_cast<std::size_t>(category)].tabs.size() > 1)
        out.push_back({tabs_bar_.prev_pad(), TR("Tabs"), tabs_bar_.next_pad()});
    if (model.reset_all)
        out.push_back({Pad::options, TR("Reset")});
    return out;
}

Rect SettingsPage::draw_painted(Canvas &c, const std::vector<Category> &categories, const PageCategory &shown, bool in_rows)
{
    const bool ribbon = surfaces() == Surfaces::ribbon;
    const float v = column_.slide();
    const auto between = [v](float a, float b) { return a + (b - a) * v; };
    // The list, and what it has chosen beside it; a category entered has the page but for the marks.
    if (!ribbon)
        column_.draw_painted(c, categories);
    const Rect from = ribbon ? page::under(page::kHeading) : page::details_box();
    const Rect to{184.0f, page::details_box().y, (look_style() != nullptr ? 1856.0f : 1908.0f) - 184.0f, page::details_box().h};
    page::details_coat(c, {between(from.x, to.x), between(from.y, to.y), between(from.w, to.w), between(from.h, to.h)}, true);
    if (ribbon)
        column_.draw_painted(c, categories);
    const float left = between(page::detail_x(), 252.0f), right = page::detail_right();
    const float alpha = motion_spec::swap_in(content_age_) * page::detail_words(c);
    c.list.push_opacity(tab_dir_ != 0 ? page::detail_words(c) : alpha);
    c.list.push_transform(1.0f, 0.0f, 0.0f, left - (ribbon ? between(page::detail_x(), 1064.0f) : page::detail_x()), ribbon ? between(0.0f, 6.0f) : 0.0f);
    const float x = title_.x(true), line = title_.draw(c, shown.label, true);
    // (Its words go on in more lines when they are long: what is wrong with the keys or the firmware.)
    constexpr float kAboutLeading = 36.0f;
    const Color about_color = ribbon ? gfx::mix(marks().ink, th().value, v) : th().value;
    float more = 0.0f;
    if (!ribbon && c.fonts.font->measure(shown.about, text_size(26.0f)) > title_.room(true))
        more = page::paragraph(c, shown.about, x, line, 26.0f, kAboutLeading, about_color, title_.room(true), 5) - line - kAboutLeading;
    else if (!shown.about.empty())
        page::words(c, shown.about, x, line, 26.0f, about_color, 0.2f, title_.room(true));
    c.list.pop_transform();
    float top = ribbon ? between(482.0f, 364.0f) : shown.about.empty() ? 336.0f : 374.0f + more;
    if (shown.tabs.size() > 1)
    {
        const std::vector<std::string_view> names(shown.tabs.begin(), shown.tabs.end());
        tabs_bar_.within(right - left);
        tabs_bar_.draw(c, names, left, top + TabBar::kHeight * 0.5f - 8.0f, {.shown = tab_, .marked = in_rows ? tab_ : -1, .dim = !in_rows});
        top += TabBar::kHeight + tok::kSpace3;
    }
    c.list.pop_opacity();
    // (The rows' words start under the name's.)
    const float out = kRowsInset + layout::kRowPad;
    return {left - out, top, right - left + 2.0f * out, (ribbon ? 902.0f : 910.0f) - top};
}

// The height of a list's window: a little less, for the line under it, when there are more rows than `room`.
static float rows_room(std::span<const SettingRow> rows, float room)
{
    float whole = -setting_gap();
    for (const SettingRow &row : rows)
        whole += setting_row_height(row) + setting_gap();
    return whole > room ? room - kMoreLine : room;
}

static bool rows_below(std::span<const SettingRow> rows, float seen)
{
    float y = 0.0f;
    for (const SettingRow &row : rows)
        y += setting_row_height(row) + setting_gap();
    return !rows.empty() && y - setting_gap() - 0.4f * setting_row_height(rows.back()) > seen;
}

std::vector<DialogRow> SettingsPage::list_rows(const PageModel &model)
{
    std::vector<DialogRow> rows_shown(dialog_titles_.size());
    // Ticks are read from the model: they change while the list is open.
    const std::vector<std::string> *blocked = nullptr;
    if (dialog_ == Dialog::list && dialog_row_ >= 0 && dialog_row_ < static_cast<int>(model.rows.size()))
    {
        dialog_ticks_ = model.rows[static_cast<std::size_t>(dialog_row_)].ticks;
        blocked = &model.rows[static_cast<std::size_t>(dialog_row_)].blocked;
    }
    for (std::size_t i = 0; i < rows_shown.size(); ++i)
    {
        rows_shown[i].title = dialog_titles_[i];
        if (i < dialog_details_.size())
            rows_shown[i].detail = dialog_details_[i];
        if (static_cast<int>(i) == dialog_chosen_ && dialog_ != Dialog::reset)
            rows_shown[i].tag = tr("Current");
        if (i < dialog_ticks_.size())
            rows_shown[i].tick = dialog_ticks_[i];
        if (blocked != nullptr && i < blocked->size() && !(*blocked)[i].empty())
        {
            rows_shown[i].enabled = false;
            rows_shown[i].reason = (*blocked)[i]; // (the model outlives the drawing)
        }
    }
    return rows_shown;
}

void SettingsPage::draw(Canvas &c, const Rect &page, const PageModel &model, bool focused)
{
    fit(model);
    std::vector<Category> categories;
    categories.reserve(model.categories.size());
    for (const PageCategory &category : model.categories)
        categories.push_back({category.label, category.status, category.changed, category.enabled, category.group, category.warning});
    const bool in_rows = column_.entered();
    const bool paint = painted();
    column_.wait(!focused && !in_rows && !dialog_open());
    if (!paint)
    {
        page_group(c, page);
        column_.draw(c, page, categories, focused && !in_rows && !dialog_open());
    }

    const int category = column_.selected();
    if (category >= static_cast<int>(model.categories.size()))
        return;
    const PageCategory &shown_category = model.categories[static_cast<std::size_t>(category)];
    Rect area = column_.options_area(page);
    if (!paint)
        glass(c, area, tok::kRadiusPanel, th().panel.with_alpha(0.92f), th().panel_edge, 0.0f);
    else
        area = draw_painted(c, categories, shown_category, in_rows);

    // The heading and tabs stay; what changes comes in. Another category: its rows change in place. Another tab: they slide in from the side of the tab chosen, on the
    // slide's own duration and curve, and fade in over its first part.
    const bool by_tab = tab_dir_ != 0;
    const float fresh = by_tab ? tok::ease(tok::kEaseFade, content_age_ / (tok::kSlide * 0.6f)) :
                                 motion_spec::swap_in(content_age_);
    const float travel = by_tab ? (1.0f - tok::ease(tok::kEaseSlide, content_age_ / tok::kSlide)) * 48.0f *
                                      static_cast<float>(tab_dir_) :
                                  0.0f;
    // (Another category: its heading comes in with its rows. Another tab: from under the tabs only.)
    if (!by_tab)
    {
        c.list.push_opacity(fresh);
        c.list.push_transform(1.0f, 0.0f, 0.0f, travel * motion(), 0.0f);
    }

    const float left = area.x + kRowsInset;
    const float width = area.w - 2.0f * kRowsInset;
    float top = area.y + kRowsInset;
    if (paint)
        top = area.y; // (its name and tabs are drawn)
    else
    {
    text_shrink(c, shown_category.label, left + 4.0f, baseline(top, kHeadHeight, th().size_heading), th().size_heading,
                th().title, width * 0.6f);
    top += kHeadHeight;
    if (!shown_category.about.empty())
    {
        const float first = baseline(top - 8.0f, kAboutHeight, th().size_small);
        const float size = th().size_small, leading = text_size(size) * 1.32f;
        if (c.fonts.font->measure(shown_category.about, text_size(size)) > width)
            top += page::paragraph(c, shown_category.about, left + 4.0f, first, size, leading, th().muted, width, 5) - first - leading;
        else
            text_shrink(c, shown_category.about, left + 4.0f, first, size, th().muted, width);
        top += kAboutHeight;
    }
    // ---- tabs ----
    if (shown_category.tabs.size() > 1)
    {
        const std::vector<std::string_view> names(shown_category.tabs.begin(), shown_category.tabs.end());
        tabs_bar_.within(width);
        tabs_bar_.draw(c, names, left + 4.0f, top + TabBar::kHeight * 0.5f,
                       {.shown = tab_, .marked = in_rows ? tab_ : -1, .dim = !in_rows});
        top += TabBar::kHeight + tok::kSpace3;
    }
    heading_rule(c, left, top, width);
    top += tok::kSpace4;
    }
    if (by_tab)
    {
        c.list.push_opacity(fresh);
        c.list.push_transform(1.0f, 0.0f, 0.0f, travel * motion(), 0.0f);
    }

    // ---- rows ----
    const std::vector<int> shown = shown_rows(model);
    int folded = 0;
    bool folded_changed = false;
    for (const PageRow &row : model.rows)
        if (row.advanced)
        {
            ++folded;
            folded_changed = folded_changed || row.changed;
        }
    const PageRow advanced = advanced_row(advanced_open_, folded, folded_changed);
    std::vector<SettingRow> rows;
    rows.reserve(shown.size());
    for (const int index : shown)
    {
        const PageRow &row = index >= 0 ? model.rows[static_cast<std::size_t>(index)] : advanced;
        float position = row.on ? 1.0f : 0.0f;
        if (row.kind == PageRow::Kind::toggle)
        {
            auto found = switches_.find(row.key);
            if (found == switches_.end())
            {
                SwitchState state;
                state.set(row.on, false);
                found = switches_.emplace(row.key, state).first;
            }
            else if (found->second.on() != row.on)
                found->second.set(row.on);
            position = found->second.position();
        }
        rows.push_back(as_setting_row(row, position));
    }
    const int count = static_cast<int>(rows.size());
    row_ = std::clamp(row_, 0, std::max(0, count - 1));
    // Keep the focused row inside the window: the rows scroll on the focus motion.
    const float window_top = top;
    const float window_h = rows_room(rows, area.y + area.h - (paint ? 0.0f : kRowsInset) - window_top);
    float focused_top = 0.0f, focused_h = 0.0f, total = 0.0f;
    for (int i = 0; i < count; ++i)
    {
        const float h = setting_row_height(rows[static_cast<std::size_t>(i)]);
        if (i == row_)
        {
            focused_top = total;
            focused_h = h;
        }
        total += h + setting_gap();
    }
    float target = scroll_.target;
    target = std::max(std::min(target, focused_top - tok::kSpace4), focused_top + focused_h + kMoreClear - window_h);
    target = std::clamp(target, 0.0f, std::max(0.0f, total - setting_gap() - window_h + tok::kSpace4));
    if (!in_rows)
        target = 0.0f;
    if (!scroll_placed_ || motion() <= 0.0f)
    {
        scroll_.snap(target);
        scroll_placed_ = true;
    }
    else if (target != scroll_.target)
    {
        scroll_.to(target, motion_spec::follow_seconds(target - scroll_.value));
        scroll_.update(motion_spec::kFrame, motion_spec::follow_curve); // (seen in this frame)
    }
    const bool goes_on = rows_below(rows, scroll_.value + window_h);
    if (paint) // (over the arrow, when there is one)
        c.list.push_clip({0.0f, window_top - 14.0f, 1920.0f, window_h + (goes_on ? 12.0f : 20.0f)});
    else
        c.list.push_clip({area.x, window_top - 10.0f, area.w, window_h + 14.0f});
    const bool rows_focused = focused && in_rows && !dialog_open();
    const Rect window{left, window_top, width, window_h};
    draw_setting_rows(c, highlight_, left, window_top - scroll_.value, width, rows, rows_focused ? row_ : -1, 1.0f, paint ? &window : nullptr,
                      scroll_.value - scroll_.target);
    c.list.pop_clip();
    draw_more(c, goes_on, left + width * 0.5f, window_top + window_h);
    if (count == 0)
        text_shrink(c, tr("Nothing to set here."), left + 4.0f, baseline(window_top, 48.0f, th().size_text),
                    th().size_text, th().muted, width);
    c.list.pop_transform();
    c.list.pop_opacity();

    // ---- a choice's cards ----
    const float rise = cards_rise_.value();
    if (rise > 0.001f)
    {
        dialog_backdrop(c, rise, !cards_rise_.open());
        const int n = static_cast<int>(dialog_titles_.size());
        const float pad = layout::kDialogPad;
        const float shown_h = dialog_preview_ == PreviewKind::none ? 0.0f : OptionPreview::kHeight + tok::kSpace6;
        const float card_height = dialog_pictures_.empty() ? kCardHeight : tok::kPictureCardHeight;
        const float height = pad + 56.0f + 40.0f + tok::kSpace5 + card_height + shown_h + tok::kSpace6 + 40.0f + pad;
        const float wide_cards = n > 4 ? 1640.0f : kCardsWidth;
        const Rect panel{(1920.0f - wide_cards) * 0.5f, (1080.0f - height) * 0.5f, wide_cards, height};
        c.list.push_opacity(rise);
        c.list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, rise_from(rise));
        glass(c, panel, tok::kRadiusPanel, th().panel, th().panel_edge, 1.0f);
        text_shrink(c, dialog_title_, panel.x + pad, baseline(panel.y + pad, 56.0f, th().size_heading), th().size_heading,
                    th().title, panel.w - 2.0f * pad);
        text_shrink(c, dialog_subtitle_, panel.x + pad, baseline(panel.y + pad + 56.0f, 40.0f, th().size_small),
                    th().size_small, th().note, panel.w - 2.0f * pad);
        std::vector<Card> cards(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i)
        {
            cards[static_cast<std::size_t>(i)].label = dialog_titles_[static_cast<std::size_t>(i)];
            if (i < static_cast<int>(dialog_details_.size()))
                cards[static_cast<std::size_t>(i)].detail = dialog_details_[static_cast<std::size_t>(i)];
            if (i < static_cast<int>(dialog_icons_.size()))
                cards[static_cast<std::size_t>(i)].icon = dialog_icons_[static_cast<std::size_t>(i)];
            if (i < static_cast<int>(dialog_pictures_.size()))
                cards[static_cast<std::size_t>(i)].picture = dialog_pictures_[static_cast<std::size_t>(i)];
        }
        const float cards_top = panel.y + pad + 96.0f + tok::kSpace5;
        cards_.draw(c, {panel.x + pad, cards_top, panel.w - 2.0f * pad, card_height}, cards, dialog_ == Dialog::cards);
        if (dialog_preview_ != PreviewKind::none)
            preview_.draw(c, {panel.x + pad, cards_top + kCardHeight + tok::kSpace6,
                              panel.w - 2.0f * pad, OptionPreview::kHeight},
                          dialog_preview_, cards_.highlighted());
        static constexpr Hint kHints[] = {{Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
        draw_hints(c, kHints, 2, panel.x + pad, panel.y + panel.h - pad - 20.0f, th().muted, panel.w - 2.0f * pad);
        c.list.pop_transform();
        c.list.pop_opacity();
    }
    // ---- a choice's list, or what to reset ----
    if (list_.shown())
    {
        const std::vector<DialogRow> rows_shown = list_rows(model);
        const Hint hints[] = {{Pad::cross, on_tick(model) ? TR("Turn on or off") : TR("Choose")},
                              {Pad::circle, TR("Back")}};
        list_.draw(c, dialog_title_, dialog_subtitle_, rows_shown, hints);
    }
}

} // namespace pe::ui
