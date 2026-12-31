// EglantinePS5 - Shared components: the rows, switches, cards, columns, dialogs and hints every
// screen is made of.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Built once from the tokens (tokens.hpp) and the focus motion (motion.hpp), so the same kind of
// element behaves, moves, sounds and looks the same everywhere. The rules they keep:
//  - Moving (the D-pad) only moves the highlight. It never changes a value: a card, a preset or a
//    list option is chosen with Cross, which plays "select" and draws the check in.
//  - One highlight per group of items (FocusHighlight): a fill and a white ring that snap from the
//    item they were on to the next on the focus motion, never one per item fading.
//  - Input functions return a tok::Interaction; the screen plays tok::cue_for() of it, so a
//    sound always means the same thing.
//  - Something that cannot be used now is drawn faded with its reason (never hidden), can still
//    be focused so the reason can be read, and refuses Cross with the "refuse" sound.
// Strings passed in are already translated (tr()); hints are TR() marked as draw_hints wants.

#pragma once

#include "pe/ui/motion.hpp"
#include "pe/ui/paint_page.hpp"
#include "pe/ui/tab_bar.hpp"
#include "pe/ui/tokens.hpp"
#include "pe/ui/widgets.hpp"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pe::ui
{

// ---------------------------------------------------------------- icons
// Simple line icons drawn with the draw list (no textures): used on cards and in rows.
enum class Icon : std::uint8_t
{
    none,
    tv,       // docked: a screen on a stand
    handheld, // a handheld console
    bolt,     // performance
    gauge,    // balanced: half a dial and its needle
    gem,      // quality
    lock,     // not available now
    check,
    chevron,  // ">" opens something
};
void draw_icon(Canvas &c, Icon icon, const Rect &box, Color color, float stroke = 3.0f);

// ---------------------------------------------------------------- FocusHighlight
// The highlight of a group of items: a fill under the focused item and a white ring round it,
// moving together on the focus motion. Draw the fill under the items' content and the ring over
// it. A press dips it (and press_amount() lets the item dip with it).
// `key` names the item (its index): while the key stays the same the highlight sticks to the item
// as the layout moves it (a pane widening, a lift) and only a change of key is animated. Where a
// ListView already animates the rectangle (cursor() - scroll()), use snap() every frame instead.
class FocusHighlight
{
  public:
    void to(const Rect &r, float radius, int key = -1);
    void snap(const Rect &r, float radius);
    void reset()
    {
        glide_.reset();
        key_ = -1;
    }
    // The focus comes from something with a highlight of its own (at r): the next to() leaves from there.
    void come_from(const Rect &r, float radius)
    {
        glide_.snap(r, radius);
        key_ = -1;
    }
    void press();
    void update(float dt);
    Rect rect() const;
    float radius() const
    {
        return glide_.radius();
    }
    // 0..1..0 over tok::kPress after a press.
    float press_amount() const;
    // The fill (the plate's focus colour) and the ring (focus_ring), `alpha` for fades. `art`: the
    // items are games' art (cards, tiles): the focused one takes the focus glint's frame (motion.hpp).
    void draw_fill(Canvas &c, const Plate &style, float alpha = 1.0f) const;
    void draw_ring(Canvas &c, const Plate &style, float alpha = 1.0f, bool art = false) const;

  private:
    Glide glide_;
    int key_ = -1;
    float press_ = 1.0f; // seconds/kPress since the last press, 1 at rest
};

// ---------------------------------------------------------------- Switch
// An on/off switch: the knob crosses in tok::kSwitch. Flipped with Cross (Interaction::toggle).
struct SwitchState
{
    void set(bool on, bool animate = true);
    void update(float dt);
    float position() const
    {
        return position_.value;
    }
    bool on() const
    {
        return on_;
    }

  private:
    bool on_ = false;
    tween::Snap position_;
};
// The switch ending at `right`, centred on cy; `enabled` false draws it faded.
void draw_switch(Canvas &c, float right, float cy, float position, bool enabled = true);

// ---------------------------------------------------------------- SettingRow
// What Cross does on a row, and so how the row looks. The ">" is never chosen by hand: a row
// shows it exactly when Cross opens something else (row_opens()), so no row can have an arrow
// that opens nothing, or open a list without one.
enum class RowKind : std::uint8_t
{
    value,   // the value and ">": Cross opens its choices (a list or cards)
    toggle,  // a switch (Cross flips it)
    chooser, // "< value >" with focus (Left/Right step it; for short ranges only)
    link,    // a value and ">": Cross opens a page, a dialog or the keyboard
    action,  // a value, no ">": Cross does it here (copies, asks "press again", folds rows open)
};
// Whether Cross on a row of this kind opens another screen, list or dialog (the ">" shows).
constexpr bool row_opens(RowKind kind)
{
    return kind == RowKind::value || kind == RowKind::link;
}
struct SettingRow
{
    std::string_view label;
    std::string_view help;   // one line under the label; empty: a one-line row
    std::string_view value;  // value, chooser, link
    RowKind kind = RowKind::value;
    float switch_position = 0.0f; // toggle: SwitchState::position()
    bool changed = false;    // differs from its default (or, in Game settings, from Settings)
    bool resettable = false; // Square resets it: shown as a hint on the row while focused
    bool enabled = true;
    std::string_view reason; // why it is not available (shown in place of the help)
    bool warning = false;    // a risky setting: the warning mark before its label
};
// The row's height: tok::kRowHeightTwo with a help or reason line, tok::kRowHeight without.
float setting_row_height(const SettingRow &row);
// Between two of them: a painted highlight reaches outside its row, and what is in the next one keeps clear of it.
inline float setting_gap()
{
    return painted() ? 14.0f : tok::kSettingGap;
}
// Under a list that goes on: an arrow down that nods (`more`: something is not in sight yet). It stands in the
// kMoreLine under the list's window.
constexpr float kMoreLine = 44.0f;
// The chosen row stops this far over the window's end while there is more below: its highlight is higher than the row and
// must not lie on the arrow.
constexpr float kMoreClear = 26.0f;
// That much of it near the list's end, `left` px under the window: there the arrow is gone and the row may stand at the end.
constexpr float more_clear(float left)
{
    return left <= 0.0f ? 0.0f : left < kMoreClear ? left : kMoreClear;
}
void draw_more(Canvas &c, bool more, float middle, float top);
// Its content in r (the rest surface and the highlight are the list's: setting_rows()).
// `focus` 0..1 is how focused it is (the label brightens; the reset hint shows).
void draw_setting_row(Canvas &c, const Rect &r, const SettingRow &row, float focus);
// A list of rows from `top` (rows of mixed height, tok::kRowGap apart) with one highlight;
// returns the bottom of the last row. `window`: what shows of it: rows fade out at its edges.
float draw_setting_rows(Canvas &c, FocusHighlight &highlight, float left, float top, float width,
                        std::span<const SettingRow> rows, int focused, float alpha = 1.0f, const Rect *window = nullptr,
                        float scrolling = 0.0f);
// Interaction for Cross on a row: toggle, select (value, link, action), refuse (disabled), none (chooser).
tok::Interaction setting_row_cross(const SettingRow &row);

// ---------------------------------------------------------------- CardChooser
// ---------------------------------------------------------------- CheckBadge
// The check badge of something that is switched on and off (a card, a row of a list). On: the
// disc grows from nothing, a little past its size and back, and the check draws a moment after it
// (kBadgeIn in all). Off: both shrink away, faster (kBadgeOut). Reduce motion: at once.
struct CheckBadge
{
    void set(bool on, bool animate = true);
    void update(float dt);
    bool on() const
    {
        return on_;
    }
    float scale() const; // of the disc: 0 nothing there, over 1 while it pops
    float drawn() const; // of the check's strokes, 0..1

  private:
    bool on_ = false;
    float from_ = 0.0f; // the disc's scale when it was last switched
    float time_ = 1.0f; // seconds since
};
void draw_check_badge(Canvas &c, float cx, float cy, const CheckBadge &badge, float alpha = 1.0f);

struct Card
{
    std::string_view label;
    std::string_view detail; // one line under the label (may be empty)
    Icon icon = Icon::none;
    bool enabled = true;
    std::string_view reason; // shown in place of the detail when not enabled
    std::string_view tag;    // a small tag on the card's top edge ("Recommended"); empty: none
    std::string_view picture; // an app background's id: its thumbnail over the label, no icon or detail
};
// A row of large cards (Docked / Handheld, presets): Left/Right move the highlight only; Cross
// selects the highlighted card, whose check draws in (tok::kCheck) as the old one's fades. A row
// of cards without icons may be shorter (tok::kCardHeight less the icon's 56): their lines centre.
class CardChooser
{
  public:
    // `selected` -1: none of the cards is chosen yet (values that are no card's: "Custom").
    void reset(int count, int selected);
    tok::Interaction move(int delta);
    tok::Interaction move(Key key); // Left and Right; another does nothing
    // Cross. `cards` tells which are enabled.
    tok::Interaction choose(std::span<const Card> cards);
    void update(float dt);
    // In `area` (the cards share its width; their height is area.h). `focused` false: the
    // highlight is not drawn (the focus is elsewhere on the screen) but the selection is.
    void draw(Canvas &c, const Rect &area, std::span<const Card> cards, bool focused = true);
    int highlighted() const
    {
        return highlighted_;
    }
    int selected() const
    {
        return selected_;
    }
    FocusHighlight &highlight()
    {
        return highlight_;
    }
    // For the preview: how far the check of card i has drawn in.
    float check(int i) const;

  private:
    static constexpr int kMax = 24;
    int count_ = 0;
    int highlighted_ = 0;
    int selected_ = 0;
    FocusHighlight highlight_;
    Transition check_[kMax]; // the chosen card's wash
    CheckBadge badge_[kMax];
};

// ---------------------------------------------------------------- CategoryColumn
struct Category
{
    std::string_view label;
    std::string_view status; // one line: "Follows Settings", "Handheld", "3 changed"
    bool changed = false;    // the status names a change (drawn brighter, with the dot)
    bool enabled = true;
    std::string_view group;  // a caption over the first category of a group ("Play"); empty: none
    bool warning = false;    // it removes something (Delete): named in the warning colour
};
// The category column of a settings page: Up/Down pick a category and its options show on the
// right; Cross or Right enter them: the column narrows to a thin strip (tok::kSlide) that still
// marks the category, and the options take the room; Circle (or Left) widens it again with the
// focus where it was. The column does not wrap: Up on its first category is the page's top.
class CategoryColumn
{
  public:
    CategoryColumn();
    void reset(int count, int selected);
    tok::Interaction move(int delta); // nothing while entered or at either end
    tok::Interaction enter();         // Cross / Right
    tok::Interaction back();          // Circle: none when not entered (the page closes instead)
    void wait(bool waits) // the focus is elsewhere (the page bar): the category stays chosen, under a line
    {
        choice_.waits = waits;
    }
    void update(float dt);
    bool entered() const
    {
        return slide_.open();
    }
    int selected() const
    {
        return selected_;
    }
    int count() const
    {
        return count_;
    }
    // 0 the column in place .. 1 narrowed to its strip.
    float slide() const
    {
        return slide_.value();
    }
    // Where the options are drawn this frame, in `page` (the content area under the page bar):
    // beside the column, widening as it narrows to the strip.
    Rect options_area(const Rect &page) const;
    // The column (or the strip) in the left of `page`. `focused` false: the selected category
    // keeps its quiet "selected" plate but no ring (the focus is elsewhere, the page bar).
    void draw(Canvas &c, const Rect &page, std::span<const Category> categories, bool focused = true);
    Transition &transition()
    {
        return slide_;
    }
    static constexpr float kStrip = 64.0f; // the strip's width while entered
    // The painted looks: the Library's list (paint_page.hpp), its bright stroke run on to the title at
    // `opening`; entered, its coat gives way to a short one with the marks.
    void draw_painted(Canvas &c, std::span<const Category> categories);

  private:
    int count_ = 0;
    int selected_ = 0;
    tween::Snap scroll_;
    bool placed_ = false;
    FocusHighlight highlight_;
    Transition slide_;
    page::Choice choice_;
    float follow(std::span<const Category> categories, float window); // the scroll, on its way to show the chosen one
    void draw_marks(Canvas &c, std::span<const Category> categories, float cx, float top, float height);
};

// ---------------------------------------------------------------- the dialogs' panel
// Every dialog with rows is drawn by DialogPane (ListDialog's, and the launcher's own for Mods,
// Profiles, the button mapping, the downloads and the save sync), so that the title, the insets, the
// rows, the focus ring, the scroll bar and the hints change here.
enum class Tone : std::uint8_t
{
    normal,
    accent,
    warning, // (marked, not only coloured)
};
struct DialogRow
{
    std::string_view title;
    std::string_view detail; // second line
    std::string_view tag;    // a small tag at the right: "Last played", "Current"
    bool enabled = true;
    std::string_view reason; // in place of the detail when not enabled
    int tick = -1;           // a row that is switched on and off: 0 or 1 (1: the check badge at the right)
    // More of what a row can hold.
    float toggle = -1.0f;      // a switch at the right: 0 off .. 1 on
    bool toggle_faint = false; // ... that changes nothing at present
    std::string_view value;    // "< value >" at the right, the chevrons on the selected row
    bool value_changed = false;
    std::string_view state; // small words at the right of the first line: "Paired", "3 games"
    Tone state_tone = Tone::normal;
    Tone detail_tone = Tone::normal;
    std::string_view detail_after; // a second part of the second line
    Tone after_tone = Tone::normal;
    float progress = -1.0f; // 0..1: a bar in place of the second line
    bool dim = false;       // the title faint: off, or not in use
    bool indent = false;    // set in under the row above
    bool rename = false;    // the title is "< name >" on the selected row (Left and Right change it)
    bool add = false;       // a plus before the title
    // A picture at the left, 16:9 ("" path: the placeholder, until it is fetched).
    bool has_picture = false;
    std::string_view picture;
    bool square_picture = false; // ... or square: a profile's
};
// What a dialog holds, from the top: the title and subtitle, a few lines of text, a warning, an
// example file, the rows, a note under them, and the hints (or the message that takes their place).
struct DialogContent
{
    std::string_view title;
    std::string_view subtitle;
    bool has_picture = false;               // a 16:9 picture above the text
    std::string_view picture;
    float picture_height = 0.0f; // 0: kDialogPicture
    std::string_view text;
    int text_most = 6; // lines of it
    bool text_warning = false;
    std::string_view warning;
    std::span<const char *const> code;
    bool code_large = false; // to be written down by hand
    std::span<const DialogRow> rows;
    std::string_view footnote;
    std::span<const Hint> hints;
    std::string_view message;
    bool message_warning = false;
};
// The panel: as tall as what it holds up to the screen's safe area, past which the rows scroll; a
// tall one is a little wider.
class DialogPane
{
  public:
    void update(float dt);
    // The next draw puts everything in place: no scroll or check badge moves in from before.
    void restart();
    void press()
    {
        highlight_.press();
    }
    // `selected`: the row lit; `in` 0..1: how far the panel has risen.
    void draw(Canvas &c, const DialogContent &content, int selected, float in);

  private:
    FocusMotion scroll_{true};
    bool placed_ = false; // the scroll is set at the first draw
    bool drawn_ = false;  // since the last update
    std::string title_;   // of the dialog drawn last
    FocusHighlight highlight_;
    std::vector<CheckBadge> badges_; // the rows' ticks (none animates as the dialog appears)
};
// A dialog row's height: two lines with a second line, else one.
float dialog_row_height(const DialogRow &row);

// Rows with check badges in a page rather than a dialog (the setup guide's music): as tall as the
// area allows, at most a settings row. `selected` -1: none has the focus.
void draw_tick_rows(Canvas &c, FocusHighlight &highlight, const Rect &area, std::span<const DialogRow> rows,
                    int selected, std::span<const CheckBadge> badges);

// ---------------------------------------------------------------- RowsPane
// Dialog rows in a part of a full page (the mods pages): the same rows, ticks and highlight, scrolling
// within `area` so that the selected one shows. `selected` -1: none has the focus.
class RowsPane
{
  public:
    void update(float dt);
    void restart()
    {
        placed_ = false;
    }
    void press()
    {
        highlight_.press();
    }
    void draw(Canvas &c, const Rect &area, std::span<const DialogRow> rows, int selected);
    // The rows as a page of the painted looks (paint_page.hpp), from `top` down: their names and switches on
    // the list's coat, the rest of the selected one beside it.
    void draw_page(Canvas &c, float top, std::span<const DialogRow> rows, int selected);

  private:
    page::Choice choice_;
    page::Title title_;
    int at_ = 0, count_ = 0; // draw_page's, as last drawn
    tween::Slide scroll_;
    bool placed_ = false;
    FocusHighlight highlight_;
    std::vector<CheckBadge> badges_;
};

// ---------------------------------------------------------------- ListDialog
// A dialog with a title, a subtitle and rows (the version picker, a confirmation, a list of
// choices): rises in tok::kDialog over a veil; Up/Down move, Cross chooses (refused on a disabled
// row), Circle closes. Each row is as tall as what it holds: one line (tok::kRowHeight) with its
// title centred, two (tok::kRowHeightTwo) only with a detail or reason under it; a tag sits on
// the row's centre line either way. The dialog grows with its rows up to the screen's safe area and
// scrolls only beyond that.
class ListDialog
{
  public:
    ListDialog();
    void open(int count, int selected);
    tok::Interaction close();
    tok::Interaction move(int delta);
    // Cross: select (the caller acts on selected()) or refuse.
    tok::Interaction choose(std::span<const DialogRow> rows);
    void update(float dt);
    bool shown() const
    {
        return rise_.open() || rise_.running();
    }
    int selected() const
    {
        return view_.selected;
    }
    void draw(Canvas &c, std::string_view title, std::string_view subtitle, std::span<const DialogRow> rows,
              std::span<const Hint> hints, std::string_view warning = {});
    Transition &transition()
    {
        return rise_;
    }

  private:
    ListView view_; // the selection (its own scroll is not used: the rows differ in height)
    DialogPane pane_;
    Transition rise_;
};

// ---------------------------------------------------------------- HintBar
// The button hints at the foot of every screen, in one order whatever order they are given in
// (Cross, Circle, Square, Triangle, the D-pad, L1/R1, Options), over a hairline, with an optional
// status line at the right (a warning gets its mark). Returns the hints' width.
float draw_hint_bar(Canvas &c, std::span<const Hint> hints, std::string_view status = {},
                    bool warning = false, float alpha = 1.0f);

// ---------------------------------------------------------------- a tag
// A small rounded label ("Last played", "Changed"); returns its width. `right` aligned.
float draw_tag(Canvas &c, std::string_view value, float right, float cy, Color ink, Color fill);

} // namespace pe::ui
