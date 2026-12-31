// EglantinePS5 - A settings page: the category column and the focused category's rows, as Settings
// and every game's own settings show them.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Built from the shared components (components.hpp) only, so Settings and Game settings behave,
// move, sound and look the same:
//  - The column (CategoryColumn) has the focus first. Up/Down pick a category, its rows show on
//    the right. Cross or Right enter it: the column narrows to a strip marking the category.
//    Circle or Left go back to the column, with the focus where it was; Circle again leaves.
//  - In a category, Up/Down move between its rows and change nothing. Cross acts: a switch
//    flips, a choice opens its choices (cards for a few, a list for more), a link opens. Options
//    offers to undo the changes made since the category was entered, to reset the category, or
//    everything.
//  - A category may have tabs (Video), a TabBar: L2/R2 go along them while it is entered. Its
//    rows come in from that side (tok::kSlide on
//    tok::kEaseSlide) with the focus on their first row; nothing else on the page moves.
//  - Risky rows can be folded under "Advanced options", each with its warning mark.
// The launcher builds a PageModel (its categories and the rows of the category and tab shown)
// every frame and for every press; the rows carry what Cross and Square do.

#pragma once

#include "pe/ui/components.hpp"
#include "pe/ui/preview.hpp"
#include "pe/ui/services.hpp"
#include "pe/ui/tab_bar.hpp"

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pe::ui
{

// A choice row whose highlighted choice is heard while its list is open (Settings > Audio).
enum class MusicRow : std::uint8_t
{
    none,
    home,
    menu,
};
struct MusicPreview
{
    MusicRow row = MusicRow::none; // none: nothing to preview
    int choice = 0;                // index into the row's choices
};

struct PageRow
{
    enum class Kind : std::uint8_t
    {
        toggle, // a switch: Cross flips it
        choice, // a value and ">": Cross opens its choices
        link,   // a value and ">": Cross opens a page, a dialog or the keyboard
        action, // a value, no ">": Cross does it here (`open` runs it: a copy, "press again", a message)
    };
    // (The ">" follows from the kind: RowKind's row_opens().)
    Kind kind = Kind::link;
    std::string label;
    std::string help;  // one line under the label (empty: none)
    std::string value; // choice and link: what is chosen now
    bool on = false;   // toggle
    // choice: the choices (already translated), each with an optional line under it, and which
    // is chosen now. `cards`: shown as cards (four at most) instead of a list.
    std::vector<std::string> choices;
    std::vector<std::string> details;
    std::vector<Icon> icons;
    std::vector<std::string> pictures; // cards: app background ids, for their thumbnails
    int chosen = -1;
    bool cards = false;
    // choice, a list with ticks: per choice -1 none, 0 off, 1 on (empty: a plain list). Cross on a
    // choice with a tick gives it to `choose`, which switches it, and the list stays open.
    std::vector<int> ticks;
    // choice, a list: per choice why it cannot be chosen now; empty: it can (or no list at all).
    std::vector<std::string> blocked;
    // For a choice whose value is more than `chosen`: all of it as one number, and how to put it
    // back ("Undo your changes here").
    int state = 0;
    std::function<bool(int)> restore;
    PreviewKind preview = PreviewKind::none; // under the cards: what the highlighted one looks like
    std::string choices_title; // the dialog's title (empty: the label)
    MusicRow music = MusicRow::none; // choice: a list of music, heard as it is highlighted
    bool changed = false;      // differs from the default (or, for a game, from Settings)
    bool enabled = true;
    std::string reason;        // why it cannot be used now (in place of the help)
    bool warning = false;      // risky: the warning mark before its label
    bool advanced = false;     // folded under "Advanced options"
    int key = 0;               // names the row across frames (its switch's animation)
    // What Cross does: toggle gets the new state, choice the index chosen, link opens (action
    // runs) `open`. They
    // return false when nothing changed (could not be saved): the page answers with "refuse".
    std::function<bool(bool)> toggle;
    std::function<bool(int)> choose;
    std::function<void()> open;
    // Back to the default (or to Settings' value); empty: the row has nothing to reset.
    std::function<bool()> reset;
};

struct PageCategory
{
    std::string label;
    std::string status;  // "Follows Settings", "Handheld", "3 changed"
    std::string group;   // a caption over the first category of a group
    bool changed = false;
    bool enabled = true;
    bool warning = false; // a category that removes something (Delete): its name in the warning colour
    std::string about;   // a line under the category's name over its rows
    std::vector<std::string> tabs; // its tabs (empty: none)
};

struct PageModel
{
    std::vector<PageCategory> categories;
    std::vector<PageRow> rows; // the shown category's, for the tab shown
    // Options: "Reset <category>" (when it has something to reset) and "Reset everything".
    std::function<bool()> reset_category;
    std::function<bool()> reset_all;
    std::string reset_all_label;  // "Reset all settings", "Use Settings for everything"
    std::string reset_all_detail;
};

// What a press did, beyond the sound it asks for.
enum class PageEvent : std::uint8_t
{
    none,
    leave,     // Circle in the column: the page closes
    to_bar,    // Up from the page's top: the focus goes to the page bar
    changed,   // a value changed (saved by the row's function): the caller may say so
    category,  // another category shows (the caller rebuilds its rows)
};
struct PageResult
{
    tok::Interaction what = tok::Interaction::none;
    PageEvent event = PageEvent::none;
    int way = 0; // a switch: 1 turned on, -1 off (audio::CueEvent)
};

class SettingsPage
{
  public:
    SettingsPage();
    void reset(int categories, int selected);
    // The category shown and its tab.
    int category() const
    {
        return column_.selected();
    }
    int tab() const
    {
        return tab_;
    }
    bool entered() const
    {
        return column_.entered();
    }
    // A choice's cards or list, or the reset dialog, is open over the page.
    bool dialog_open() const;
    // The music to hear now: the choice highlighted for kMusicDwell in an open list of music.
    MusicPreview music_preview() const;
    static constexpr float kMusicDwell = 0.35f;
    // L1/R1 are the page's own (tabs of an entered category, or a dialog's): else they go along
    // the page bar.
    bool wants_bumpers(const PageModel &model) const;
    // The focus is in a category's rows at their top: Up goes to the page bar.
    PageResult press(Key key, const PageModel &model);
    void update(float dt);
    // `page` is the content area under the page bar; `focused` false while the page bar has the
    // focus (nothing on the page looks focused then).
    void draw(Canvas &c, const Rect &page, const PageModel &model, bool focused = true);
    // The hints for the hint bar in the state the page is in.
    std::vector<Hint> hints(const PageModel &model) const;
    // The rows as shown: the plain ones, "Advanced options", then the folded ones when open. -1
    // for "Advanced options" itself.
    std::vector<int> shown_rows(const PageModel &model) const;
    // 0 the column in place .. 1 a category entered.
    float slide() const
    {
        return column_.slide();
    }
    int focused_row() const
    {
        return row_;
    }

  private:
    void category_changed();
    // The column's count follows the model's categories (they are known once it is built).
    void fit(const PageModel &model);
    // The open list's rows as drawn: ticks and what cannot be chosen are read from the model.
    std::vector<DialogRow> list_rows(const PageModel &model);
    PageResult choose_in_dialog(const PageModel &model);
    // The highlighted choice of an open list has a tick.
    bool on_tick(const PageModel &model) const;
    // "Undo your changes here": each switch's and choice's value when first shown since the
    // category was entered, by tab and row; undo_visit puts back those of the tab shown.
    void note_visit(const PageModel &model);
    bool visit_changed(const PageModel &model) const;
    bool undo_visit(const PageModel &model);
    struct Seen
    {
        int key = 0;
        bool on = false;
        int chosen = -1;
    };
    std::unordered_map<long long, Seen> visit_;
    std::vector<int> dialog_actions_; // the reset dialog's rows: 0 undo now, 1 the category, 2 everything

    // The page's coats and words up to its rows, in the painted looks; returns where the rows go.
    Rect draw_painted(Canvas &c, const std::vector<Category> &categories, const PageCategory &shown, bool in_rows);
    page::Title title_;
    CategoryColumn column_;
    int tab_ = 0;
    int row_ = 0;
    bool advanced_open_ = false;
    FocusHighlight highlight_;
    tween::Snap scroll_;
    bool scroll_placed_ = false;
    float content_age_ = 1.0f; // seconds since the rows shown changed (they fade in)
    int tab_dir_ = 0;          // the last tab change: 1 to the right (R2), -1 to the left, 0 another category
    TabBar tabs_bar_{TabSize::in_page, TabButtons::l2_r2}; // (L1/R1 stay the page bar's)
    std::unordered_map<int, SwitchState> switches_;
    // The dialogs over the page.
    enum class Dialog : std::uint8_t
    {
        none,
        list,  // a choice's list
        cards, // a choice's cards
        reset, // Options: what to reset
    };
    Dialog dialog_ = Dialog::none;
    int dialog_row_ = -1;     // the row (index into the model's rows) whose choices are open
    MusicRow dialog_music_ = MusicRow::none; // that row's music, if it is a list of music
    int music_focus_ = -1;     // the choice highlighted in it
    float music_dwell_ = 0.0f; // for how long
    int music_heard_ = -1;     // the choice to hear (-1: none yet)
    float closing_ = -1.0f;   // seconds left before a chosen dialog closes (the choice shows first)
    ListDialog list_;
    CardChooser cards_;
    Transition cards_rise_;
    PreviewKind dialog_preview_ = PreviewKind::none;
    OptionPreview preview_;
    std::vector<std::string> dialog_titles_; // copies for drawing while it closes
    std::vector<int> dialog_ticks_;          // (the ticks: the model's, while the list is open)
    std::vector<std::string> dialog_details_;
    std::vector<Icon> dialog_icons_;
    std::vector<std::string> dialog_pictures_;
    std::string dialog_title_;
    std::string dialog_subtitle_;
    int dialog_chosen_ = -1;
};

} // namespace pe::ui
