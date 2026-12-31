// EglantinePS5 - A page of the painted looks: the Library's composition, for every page.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// docs/DESIGN-LANGUAGE.md. A page is a list on a coat of its own (One stroke: a dab for each row), what is
// chosen under one bright stroke, and what it is on a second coat of another colour, with the painting showing
// between them. All of that and its motion is here: a page gives the words and where they go, and draws
// no paint of its own. Only while painted() (the classic look and high contrast have their panels).

#pragma once

#include "pe/ui/widgets.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

namespace pe::ui::page
{

// ---- where things are ----
inline constexpr Rect kList{38.0f, 188.0f, 846.0f, 744.0f};     // the list's coat (Ink: shapes about it)
inline constexpr Rect kDetails{904.0f, 184.0f, 1004.0f, 768.0f}; // the details'
inline constexpr float kCoverX = 134.0f;   // the middle of a row's picture
inline constexpr float kNameX = 202.0f;    // a row's name after its picture
inline constexpr float kWordsX = 102.0f;   // and without one
inline constexpr float kRowRight = 690.0f; // where a row's words end
inline constexpr float kDetailX = 966.0f;  // the details' words
float detail_right();
// While one is alive a character stands at the page's right: the details end before it, its picture smaller and over the name.
// (A character's look alone; they do not nest.)
class Beside
{
  public:
    explicit Beside(bool on);
    ~Beside();
    Beside(const Beside &) = delete;
    Beside &operator=(const Beside &) = delete;
};
// The same in the look in use (a character's has its own: the constants are the painted ones').
Rect list_box();
Rect details_box();
float cover_x();
float name_x();
float words_x();
float row_right();
float detail_x();
float bar_end();  // a character's look: where what stands on the bar ends, before what the frame has there
bool row_bars(); // each row of a list lies on a bar or a dab of its own
inline constexpr int kRows = 6; // that show at once
inline constexpr float kRowTall = 127.0f; // the bright stroke of one
struct Places
{
    float first, pitch; // the first row's middle, and from one to the next
    float count;        // the baseline of "3 of 12"
};
Places places();

// One stroke: where the stroke opens up behind the title, and how wide.
struct Opening
{
    float y = 338.0f;
    float width = gfx::kRibbonWidth;
};
inline constexpr Opening kOpening{};              // behind a game: its picture and name
inline constexpr Opening kHeading{278.0f, 224.0f}; // behind a name alone
// Its details' coat, under that.
Rect under(const Opening &opening);

// ---- a list's choice, and how it moves ----
// There is one bright stroke, and a press sends it to the next row on the one clock of every move (motion.hpp): the rows'
// scroll, the words' ink and size, and the large picture changing over all go by the stroke's place.
struct Choice
{
    int row = -1;
    float age = 10.0f;    // s since the last press
    FocusMotion place;    // the row the stroke is at
    Color flows_from, flows_to; // One stroke: a new colour running along it
    float flow = 1.0f;
    tween::Spring detail;       // the details' strength: a little faint as they change
    bool waits = false;         // the focus is on the page bar: the list keeps its choice, larger than the others and without paint
    float waiting = 0.0f;       // 0..1
    mutable std::string picture, before; // the large picture shown, and the one it came in over

    // Once a frame. `shown` false: not on the screen yet, everything is in its place when it comes.
    // True when another row was chosen in this frame.
    bool update(float dt, int selected, int count, bool shown = true);
    float on(int each) const; // how chosen a row looks: how much of the stroke is on it
    float ink(int each) const; // its words' way to marks().ink
};

// ---- the coats ----
void list_coat(Canvas &c, const Rect &box = list_box());
// `rows`: settings stand on it (a character's look may have what is only read straight on the ground).
void details_coat(Canvas &c, const Rect &box = details_box(), bool rows = false);
// The short stroke, from top to bottom, that the list's coat gives way to (Settings, a category entered).
inline constexpr float kStripX = 92.0f;
void strip_coat(Canvas &c);
// A panel on its own (a dialog): the details' coat round `r`, whose words are inside it.
void panel_coat(Canvas &c, const Rect &r);
// One stroke: a row's own dab about `y`, giving way as the row is chosen (`on`).
void row_dab(Canvas &c, int row, float y, float on, float tall = 100.0f);
// One under a caption over a part of the list.
void caption_dab(Canvas &c, float y);
// A small dab under words that stand beside the list ("3 of 12"), ending at `right`.
void note_dab(Canvas &c, float right, float baseline);
// The long stroke at the top: the page bar's, or that of a page in its place.
void top_bar(Canvas &c);
// The splash behind the list (Ink), drawn before the page bar: `on` 0..1.
void corner_splash(Canvas &c, float on);

// ---- the bright paint ----
// The stroke or slab from x on, `length` long, about the middle y; `t` 0..1 of the way in, or drying.
void bright_stroke(Canvas &c, float x, float y, float length, float tall, float t, bool leaving, bool drops = false);
// A chosen row of a page, dialog or panel (r: its hit area) with the motion every highlight has.
void bright_row(Canvas &c, const Rect &r, float lead);
// The list's: the row chosen and the one drying. `y_of(row)` gives a row's middle, from `least` to `most`
// (while the list scrolls the stroke holds still at its end and the rows come under it).
template <class RowY>
float list_choice(Canvas &c, const Choice &choice, RowY &&y_of, float least, float most, const Opening &opening = kOpening, float tall = kRowTall,
                  float right = 0.0f);

// ---- what stands on it ----
// Words with a weight of their own, no wider than `room` (smaller first, then an ellipsis).
float words(Canvas &c, std::string_view value, float x, float baseline, float size, Color color, float weight = 0.3f,
            float room = 0.0f, Align align = Align::left);
// Up to `lines` lines of them; returns the baseline after the last one.
float paragraph(Canvas &c, std::string_view value, float x, float baseline, float size, float leading, Color color, float room, int lines);
// A cover `size` px a side about (cx, cy), turned and in a frame.
void picture(Canvas &c, const std::string &path, float cx, float cy, float size, float corner, float turn, float border, float shadow);
// A row's cover and the large one, tilted as the look has them.
void row_picture(Canvas &c, const std::string &path, float y, float on);
struct Large
{
    float x, y, size, turn; // its middle, side and angle now
};
Large large_picture(const Choice &choice);
// A character's look: a game's wide picture in r, or its cover on a backdrop in its colours.
void draw_wide(Canvas &c, const std::string &wide, const std::string &cover, const Rect &r);
void draw_large(Canvas &c, const std::string &path, const Choice &choice, float shown);
// A row's name and what stands at its right end.
void row_words(Canvas &c, std::string_view name, std::string_view meta, float y, float on, float inked, Color tone, float x = name_x(),
               float right = row_right());
// A name in one line or two, as large as fits, beside the large picture (or, `alone`, without one).
class Title
{
  public:
    float draw(Canvas &c, const std::string &name, bool alone = false); // the baseline of the line under it
    float x(bool alone = false) const;
    float room(bool alone = false) const;

  private:
    std::string of_;
    float room_ = 0.0f, size_ = 0.0f;
    std::vector<std::string> lines_;
};
// A bar under its label, `value` at the right.
void progress(Canvas &c, std::string_view label, std::string_view value, float y, float part);
void bar(Canvas &c, float x, float right, float y, float part);
// A low bar beside a mark, about the middle y.
void small_bar(Canvas &c, float x, float right, float y, float part);
// "Version      1.1.0"
void fact(Canvas &c, std::string_view label, std::string_view value, float y, Color tone);
float fact_pitch();
// How much a row at r that a list's window cuts still shows, 0..1.
float inside_share(const Rect &r, const Rect &window);
// How far a page that opens has got: its list's words, and its details'.
float list_words(const Canvas &c);
float detail_words(const Canvas &c);
// A page without the page bar: what it is, over its name, on a strip in the bar's place.
// Words at the right of the header, on a strip of their own.
void side_note(Canvas &c, std::string_view value);
void header(Canvas &c, std::string_view over, std::string_view name, const std::string *cover = nullptr);

// ---- a whole list ----
// The two coats of a page whose list is `view` (One stroke: its rows' dabs and the details' coat).
void list_page(Canvas &c, const ListView &view, const Choice &choice, int count, const Opening &opening = kOpening);
// Each row in the window: draw(row, the middle of it), faded at the window's edges.
template <class Row> void rows(Canvas &c, const ListView &view, Row &&draw, const Places &at = places())
{
    c.list.push_clip({0.0f, at.first - at.pitch * 0.62f, 1920.0f, at.pitch * 6.24f});
    for (int row = view.first_row(); row <= view.last_row(); ++row)
    {
        c.list.push_opacity(view.row_alpha(row, at.pitch - 8.0f));
        draw(row, at.first + static_cast<float>(row) * at.pitch - view.scroll());
        c.list.pop_opacity();
    }
    c.list.pop_clip();
}
void no_rows(Canvas &c, std::string_view why);

// ---- the list's choice, laid out ----
void lay_choice(Canvas &c, const Choice &choice, float cursor, float tall, float right = 0.0f);
void one_stroke(Canvas &c, const Choice &choice, float cursor, const Opening &opening);

template <class RowY>
float list_choice(Canvas &c, const Choice &choice, RowY &&y_of, float least, float most, const Opening &opening, float tall, float right)
{
    // (Between two rows of different heights: on the straight way from one to the other.)
    const float at = choice.place.value(), low = std::floor(at), part = at - low;
    const float y = part > 0.0f ? y_of(static_cast<int>(low)) * (1.0f - part) + y_of(static_cast<int>(low) + 1) * part : y_of(static_cast<int>(low));
    const float cursor = std::clamp(y, least, most);
    if (surfaces() == Surfaces::ribbon)
        one_stroke(c, choice, cursor, opening);
    else
        lay_choice(c, choice, cursor, tall, right);
    return cursor;
}

} // namespace pe::ui::page
