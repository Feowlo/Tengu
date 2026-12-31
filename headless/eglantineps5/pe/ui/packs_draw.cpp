// EglantinePS5 - Launcher: how the pages of the trophy packs look (packs.cpp has what they do). A list and what is chosen beside
// it, as the Library: in Classic on its two panels, in a character's look with the parts every page has (paint_page.hpp).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include "../../../achievements/market_notice.h"
#include "pe/ui/achievement_icons.hpp"
#include "pe/ui/layout.hpp"
#include "pe/ui/shaped.hpp"

#include <algorithm>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace pe::ui
{

namespace view = achievement_view;
namespace market = Eden::Achievements::Market;

namespace
{

constexpr const char *kDot = "  \xC2\xB7  ";

// The app's own words of the marketplace, as market_notice.h has them (and the server): translated, unless the server has newer ones.
constexpr const char *kNoticeWords = TR("Packs here are made and published by players, not by us. We do not check them before they appear, do not endorse them and "
                                        "are not responsible for them. You use and publish them at your own risk. Whoever publishes a pack is responsible for it "
                                        "and confirms that they may share it. This project is not connected with or approved by any console maker or game "
                                        "publisher. Packs that are reported can be hidden or removed.");
constexpr const char *kStatementWords = TR("I made this pack myself, or I may share it. It has no texts or pictures copied from a game or from someone else without "
                                           "permission, and nothing illegal. I am responsible for it.");
constexpr const char *kAnonymousWords = TR("A pack is published without a name. What you write in it yourself can still give you away: leave out names, nicknames "
                                           "and places.");
constexpr const char *kPlayerLine = TR("Made by a player, not by us. Not checked.");
constexpr const char *kOwnLine = TR("Published by this project.");
static_assert(market::kNotice == kNoticeWords && market::kStatement == kStatementWords && market::kAnonymous == kAnonymousWords &&
              market::kNoticeLine == kPlayerLine && market::kOwnLine == kOwnLine);

// Classic: the two panels of the Library.
constexpr Rect kList = layout::kListPane, kSide = layout::kDetailPane;
constexpr float kRowsTop = kList.y + 28.0f, kRowTall = 100.0f;

std::string count_of(int number, const char *one, const char *many)
{
    return number == 1 ? std::string{tr(one)} : fill(tr(many), {std::to_string(number)});
}
std::string trophies_of(int number)
{
    return count_of(number, TR("1 achievement"), TR("{0} achievements"));
}

// "#K7Q2  ·  24 trophies  ·  installed 312 times"
std::string about_line(const Pack &pack)
{
    std::string out = "#" + pack.code;
    if (pack.trophies > 0)
        out += kDot + trophies_of(pack.trophies);
    if (pack.takes >= 0)
        out += kDot + (pack.takes == 0 ? std::string{tr("new")} : count_of(pack.takes, TR("installed once"), TR("installed {0} times")));
    if (pack.copied)
        out += std::string{kDot} + tr("only in the copy");
    return out;
}
std::string state_word(const Pack &pack, bool own)
{
    if (own && pack.hidden)
        return tr("Hidden");
    if (own && pack.gone)
        return tr("Removed");
    return pack.update() ? tr("Update") : pack.here > 0 ? tr("Installed") : "";
}
std::string name_of(const Pack &pack)
{
    return pack.name.empty() ? "#" + pack.code : pack.name;
}

// Where the words beside the list stand.
struct Side
{
    float x, right, top, title, words, leading;
};
Side side_now()
{
    if (painted())
        return {page::detail_x(), page::detail_right(), look_style() != nullptr ? 232.0f : 250.0f, 48.0f, 27.0f, 38.0f};
    return {layout::kDetailLeft, layout::kDetailRight, layout::kDetailTop + 44.0f, 40.0f, 24.0f, 34.0f};
}

std::string joined(const std::vector<std::string> &names)
{
    std::string out;
    for (std::size_t i = 0; i < names.size() && i < 6; ++i)
        out += (i == 0 ? "" : ", ") + names[i];
    if (names.size() > 6)
        out += "…";
    return out;
}

} // namespace

std::string Launcher::pack_games(const Pack &pack) const
{
    std::string known;
    int others = 0;
    for (const PackGame &game : pack.games)
    {
        std::string name, art;
        achievement_game(game.title_id, &name, &art);
        if (name.empty())
            name = game.name;
        if (name.empty())
            ++others;
        else
            known += (known.empty() ? "" : ", ") + name;
    }
    if (known.empty())
        return count_of(others, TR("1 game you do not have"), TR("{0} games you do not have"));
    return others == 0 ? known : known + " " + fill(tr("and {0} more"), {std::to_string(others)});
}

// Between the page bar and the games, where the list ends: its button and its name.
void Launcher::draw_packs_way_in(Canvas &c)
{
    const Hint hint{Pad::options, TR("Get packs")};
    const float inside = button_hint(c, hint, 0.0f, 0.0f, th().title, ButtonHintStyle::hints(), false), cy = 152.0f;
    const Rect r{1920.0f - layout::kMargin - inside - 2.0f * tok::kSpace5, cy - 24.0f, inside + 2.0f * tok::kSpace5, 48.0f};
    plate_marked(c, nav_plate(), r);
    button_hint(c, hint, r.x + tok::kSpace5, cy, th().title);
}

// ---------------------------------------------------------------- the page

void Launcher::draw_packs(Canvas &c, float open)
{
    PackPages &p = packs_;
    gfx::DrawList &list = c.list;
    list.push_opacity(open);
    list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, (1.0f - open) * 16.0f * motion());
    if (painted())
        page::corner_splash(c, 1.0f);
    draw_packs_header(c);
    if (p.open)
        draw_pack_trophies(c);
    else
        draw_packs_rows(c);
    if (p.open)
        draw_pack_details(c, p.now.pack.code == p.of ? p.now.pack : Pack{}, true);
    else if (const Pack *pack = p.chosen())
        draw_pack_details(c, *pack, false);
    draw_packs_hints(c);
    if (p.rise.value() > 0.001f)
        draw_packs_ask(c);
    list.pop_transform();
    list.pop_opacity();
}

void Launcher::draw_packs_header(Canvas &c)
{
    PackPages &p = packs_;
    const std::string title = p.open            ? (p.now.pack.code == p.of ? name_of(p.now.pack) : "#" + p.of) :
                              p.searching()     ? fill(tr("Search: {0}"), {p.words}) :
                              p.game != 0       ? ach_name_ :
                                                  std::string{tr("Achievements made by players")};
    const std::string_view over = tr("Get packs");
    std::vector<std::string_view> names;
    for (const PackShelf shelf : p.tabs)
        names.push_back(shelf == PackShelf::game      ? tr("This game") :
                        shelf == PackShelf::popular   ? tr("Popular") :
                        shelf == PackShelf::fresh     ? tr("New") :
                        shelf == PackShelf::installed ? tr("Installed") : tr("My packs"));
    const bool tabs = !p.open;
    const int here = p.searching() ? -1 : p.tab;
    if (painted())
    {
        page::header(c, over, title);
        if (tabs)
        {
            const float right = look_style() != nullptr ? page::bar_end() : 1780.0f, cy = look_style() != nullptr ? 72.0f : 94.0f;
            p.bar.draw(c, names, right - p.bar.layout(c.fonts, names, 0.0f), cy, {.shown = here, .marked = here});
        }
        return;
    }
    float right = 1920.0f - layout::kMargin;
    if (tabs)
    {
        right -= p.bar.layout(c.fonts, names, 0.0f);
        p.bar.draw(c, names, right, 108.0f, {.shown = here, .marked = here});
        right -= tok::kSpace6;
    }
    text_shrink(c, over, layout::kMargin, baseline(66.0f, 32.0f, th().size_small), th().size_small, th().caption, right - layout::kMargin);
    text_shrink(c, title, layout::kMargin, baseline(100.0f, 48.0f, th().size_heading), th().size_heading, th().title, right - layout::kMargin);
}

namespace
{

// What stands in the place of a list without rows.
void nothing(Canvas &c, const std::string &why)
{
    if (painted())
        page::paragraph(c, why, page::words_x() + 20.0f, 420.0f, 30.0f, 42.0f, th().title, page::row_right() - page::words_x() - 40.0f, 5);
    else
        text_block(c, why, kList.x + 56.0f, kList.y + 250.0f, th().size_text, 36.0f, th().copy, kList.w - 112.0f, 6);
}

struct RowWords
{
    std::string name, under, state;
    std::string art;       // a picture...
    int tier = -1;         // ...or a trophy's mark
    bool lit = true;       // of the mark: a solid one
    bool heading = false;
    bool plus = false;     // a plus in the picture's place: something new
    bool screen = false;   // a computer's screen there
    bool hidden = false;   // the mark of a hidden one
};

void plus_mark(Canvas &c, float cx, float cy, float size, Color color)
{
    const float half = size * 0.30f, thick = std::max(3.0f, size * 0.07f);
    c.list.rounded_rect({cx - half, cy - thick * 0.5f, 2.0f * half, thick}, thick * 0.5f, color);
    c.list.rounded_rect({cx - thick * 0.5f, cy - half, thick, 2.0f * half}, thick * 0.5f, color);
}

void screen_mark(Canvas &c, float cx, float cy, float size, Color color)
{
    const float w = size * 0.72f, h = size * 0.46f, line = std::max(3.0f, size * 0.06f);
    c.list.bordered_rect({cx - w * 0.5f, cy - h * 0.70f, w, h}, size * 0.07f, color.with_alpha(0.0f), line, color);
    c.list.rounded_rect({cx - line * 0.5f, cy + h * 0.30f, line, size * 0.12f}, 0.0f, color);
    c.list.rounded_rect({cx - w * 0.26f, cy + h * 0.30f + size * 0.10f, w * 0.52f, line}, line * 0.5f, color);
}
// What stands before a row's words when it is no picture. False: it is one.
bool row_mark(Canvas &c, const RowWords &w, float cx, float cy, float size, Color color)
{
    if (w.plus)
        plus_mark(c, cx, cy, size, color);
    else if (w.screen)
        screen_mark(c, cx, cy, size, color);
    else if (w.hidden)
        hidden_mark(c.list, cx, cy, size);
    else if (w.tier >= 0)
        achievement_mark(c.list, w.tier, cx, cy, size, w.lit);
    return w.plus || w.screen || w.hidden || w.tier >= 0;
}

// A list of rows with two lines, in either way.
template <class Words> void draw_rows(Canvas &c, const ListView &rows, const page::Choice &choice, Words &&words_of)
{
    gfx::DrawList &list = c.list;
    if (painted())
    {
        const page::Places at = page::places();
        page::list_choice(c, choice, [&](int row) { return at.first + static_cast<float>(row) * at.pitch - rows.scroll(); }, at.first, at.first + 5.0f * at.pitch);
        list.push_opacity(page::list_words(c));
        page::rows(c, rows, [&](int row, float y) {
            const RowWords w = words_of(row);
            if (w.heading)
            {
                page::words(c, w.name, page::words_x(), y + 16.0f, 32.0f, th().accent_pale, 0.8f, page::row_right() - page::words_x());
                return;
            }
            const float on = choice.on(row), inked = choice.ink(row) * page::list_words(c);
            {
                const OnMark bright(look_style() != nullptr && on > 0.5f);
                if (!row_mark(c, w, page::cover_x(), y, 56.0f + 10.0f * on, gfx::mix(th().title, marks().ink, inked)))
                    page::row_picture(c, w.art, y, on);
            }
            page::row_words(c, w.name, w.state, y - 17.0f, on, inked, th().accent_pale);
            text_fit(c, w.under, page::name_x(), y + 27.0f, 23.0f, gfx::mix(th().copy, marks().ink, inked), page::row_right() - page::name_x());
        });
        page::words(c, fill(tr("{0} of {1}"), {std::to_string(rows.selected + 1), std::to_string(rows.count)}), page::row_right(), at.count, 24.0f, th().copy, 0.0f, 0.0f, Align::right);
        list.pop_opacity();
        return;
    }
    const float left = layout::kListLeft, width = layout::kListWidth, pitch = rows.pitch;
    const auto place = [&](int row) -> Rect { return {left, kRowsTop + static_cast<float>(row) * pitch - rows.scroll(), width, kRowTall}; };
    const Plate style = in_group(list_plate(), pitch - kRowTall);
    list.push_clip({kList.x + 4.0f, kRowsTop - 10.0f, kList.w - 8.0f, pitch * static_cast<float>(rows.visible) + 4.0f});
    for (int row = rows.first_row(); row <= rows.last_row(); ++row)
        if (!words_of(row).heading)
            plate_rest(c, style, place(row), row + 1 == rows.count);
    plate_focus(c, style, {left, kRowsTop + rows.cursor() - rows.scroll(), width, kRowTall}, 1.0f);
    for (int row = rows.first_row(); row <= rows.last_row(); ++row)
    {
        const RowWords w = words_of(row);
        const Rect r = place(row);
        list.push_opacity(rows.row_alpha(row, kRowTall));
        if (w.heading)
            text_shrink(c, w.name, r.x + 8.0f, baseline(r.y + 34.0f, 48.0f, th().size_heading), th().size_heading, th().title, width - 16.0f);
        else
        {
            const float cx = r.x + 52.0f, cy = r.y + r.h * 0.5f;
            if (!row_mark(c, w, cx, cy, 60.0f, th().accent_pale))
                cover(c, w.art, {cx - 36.0f, cy - 36.0f, 72.0f, 72.0f}, 10.0f);
            const float x = r.x + 104.0f, right = r.x + r.w - layout::kRowPad;
            const TwoLines lines = two_lines(r.y, r.h, th().size_text, th().size_small);
            float room = right - x;
            if (!w.state.empty())
                room -= text(c, w.state, right, lines.first, th().size_small, th().accent_pale, Align::right) + layout::kLabelGap;
            text_fit(c, w.name, x, lines.first, th().size_text, th().row_name, room);
            text_fit(c, w.under, x, lines.second, th().size_small, th().copy, right - x);
        }
        list.pop_opacity();
    }
    list.pop_clip();
    scrollbar(c, rows, kList.x + kList.w - 18.0f, kRowsTop, pitch * static_cast<float>(rows.visible) - 12.0f);
}

} // namespace

void Launcher::draw_packs_rows(Canvas &c)
{
    PackPages &p = packs_;
    const PackState &now = p.now;
    const bool own = !p.searching() && p.shelf() == PackShelf::mine;
    if (painted())
        page::list_page(c, p.rows, p.choice, p.rows.count);
    else
    {
        page_group(c, {kList.x, kList.y, kSide.x + kSide.w - kList.x, kList.h});
        glass(c, kList, 26.0f, th().panel.with_alpha(0.86f), th().panel_edge.with_alpha(0.55f));
        glass(c, kSide, 26.0f, th().panel.with_alpha(0.86f), th().panel_edge.with_alpha(0.55f));
    }
    if (p.rows.count > 0)
        draw_rows(c, p.rows, p.choice, [&](int row) {
            RowWords w;
            if (row < p.lead())
            {
                w.plus = row == 0, w.screen = row != 0;
                w.name = row == 0 ? tr("Publish a pack") : tr("Publish from a computer");
                w.under = row == 0 ? tr("From a file on this console") : tr("On the marketplace's web page");
                return w;
            }
            const Pack &pack = now.list[static_cast<std::size_t>(std::min(row - p.lead(), static_cast<int>(now.list.size()) - 1))];
            std::string name;
            for (const PackGame &game : pack.games)
                if (w.art.empty())
                    achievement_game(game.title_id, &name, &w.art);
            if (w.art.empty())
                w.tier = 2;
            w.name = name_of(pack), w.under = about_line(pack), w.state = state_word(pack, own);
            return w;
        });
    if (static_cast<int>(now.list.size()) > 0)
        return;
    const bool waiting = now.busy && (now.work == PackWork::list || now.work == PackWork::notice);
    const std::string why = waiting                                 ? std::string{tr("Reading…")} :
                            !now.why.empty()                        ? pack_trouble(now) :
                            now.work != PackWork::list              ? std::string{} :
                            p.searching()                           ? std::string{tr("No pack has this name or code.")} :
                            p.shelf() == PackShelf::installed       ? std::string{tr("No packs are installed. Look under Popular or New, or search for a code such as #K7Q2.")} :
                            p.shelf() == PackShelf::game            ? std::string{tr("Nobody has published a pack for this game yet.")} :
                            own                                     ? std::string{} :
                                                                      std::string{tr("Nobody has published a pack yet. The first one could be yours: see My packs.")};
    if (p.lead() == 0)
        nothing(c, why);
    // Under the two first rows of "My packs", or beside them.
    const Side at = side_now();
    if (p.lead() > 0)
        page::paragraph(c, p.rows.selected == 1 ? std::string{tr("A page for a computer or a phone, where a pack can also be put together, changed and deleted.")} :
                                                  std::string{tr("A pack is a list of achievements, each with a rule that "
                                                                 "checks the game's save. It is published without your name.")},
                        at.x, at.top, at.words, at.leading, th().title, at.right - at.x, 5);
    if (p.lead() > 0 && !why.empty())
        page::paragraph(c, why, at.x, at.top + 5.0f * at.leading, at.words, at.leading, th().copy, at.right - at.x, 4);
}

// A pack's trophies, under their game's name when it is for several.
void Launcher::draw_pack_trophies(Canvas &c)
{
    PackPages &p = packs_;
    const int count = static_cast<int>(p.lines.size());
    if (painted())
        page::list_page(c, p.trophies, p.trophy_choice, count);
    else
    {
        page_group(c, {kList.x, kList.y, kSide.x + kSide.w - kList.x, kList.h});
        glass(c, kList, 26.0f, th().panel.with_alpha(0.86f), th().panel_edge.with_alpha(0.55f));
        glass(c, kSide, 26.0f, th().panel.with_alpha(0.86f), th().panel_edge.with_alpha(0.55f));
    }
    if (count == 0)
        return nothing(c, p.now.busy ? std::string{tr("Reading…")} : pack_trouble(p.now));
    draw_rows(c, p.trophies, p.trophy_choice, [&](int row) {
        RowWords w;
        const PackPages::Row &line = p.lines[static_cast<std::size_t>(row)];
        const PackGame &game = p.now.pack.games[static_cast<std::size_t>(line.game)];
        if (line.trophy < 0)
        {
            std::string art;
            achievement_game(game.title_id, &w.name, &art);
            if (w.name.empty())
                w.name = game.name.empty() ? std::string{tr("A game you do not have")} : game.name;
            w.heading = true;
            return w;
        }
        const PackTrophy &trophy = game.trophies[static_cast<std::size_t>(line.trophy)];
        w.tier = view::tier_of(trophy.tier), w.hidden = trophy.hidden;
        w.name = trophy.hidden ? std::string{tr("Hidden achievement")} : trophy.name;
        w.under = trophy.hidden ? std::string{tr("Its description is shown once you earn it.")} : trophy.description;
        return w;
    });
}

// Beside the list: what the chosen pack is, or on a pack's own page the pack.
void Launcher::draw_pack_details(Canvas &c, const Pack &pack, bool page_of_it)
{
    if (pack.code.empty())
        return;
    const PackPages &p = packs_;
    const OnGround beside(Lies::side);
    const Side at = side_now();
    const float room = at.right - at.x;
    c.list.push_opacity(page::detail_words(c));
    float y = at.top;
    // ---- its name and code ----
    // (Its own page has the name over it.)
    const float weight = painted() ? 0.3f : 0.0f;
    const std::vector<std::string> lines = page_of_it ? std::vector<std::string>{} : c.fonts.font->wrap(name_of(pack), text_size(at.title), room);
    for (std::size_t i = 0; i < std::min<std::size_t>(2, lines.size()); ++i, y += at.title * 1.2f)
        page::words(c, lines[i], at.x, y, at.title, th().title, 3.0f * weight, room);
    page::words(c, about_line(pack), at.x, y, at.words, th().value, weight, room);
    y += at.leading * 1.25f;
    // ---- whose it is ----
    page::words(c, pack.ours ? tr(kOwnLine) : tr(kPlayerLine), at.x, y, at.words, th().accent_pale, weight, room);
    y += at.leading * 1.5f;
    if (pack.hidden || pack.gone)
        y = page::paragraph(c, pack.hidden ? tr("It was reported, and is hidden in the marketplace until it has been looked at.") :
                                             tr("It is not in the marketplace any more. It keeps working here."),
                            at.x, y, at.words, at.leading, th().title, room, 2) + at.leading * 0.4f;
    if (!pack.about.empty())
        y = page::paragraph(c, pack.about, at.x, y, at.words, at.leading, th().title, room, 4) + at.leading * 0.5f;
    // ---- what else there is to know ----
    const float label = std::min(260.0f, room * 0.34f);
    const auto fact = [&](const char *what, const std::string &value, int most) {
        if (value.empty())
            return;
        page::words(c, tr(what), at.x, y, at.words, th().copy, 0.0f, label - 24.0f);
        y = page::paragraph(c, value, at.x + label, y, at.words, at.leading, th().title, room - label, most) + at.leading * 0.25f;
    };
    fact(pack.games.size() > 1 ? TR("Games") : TR("Game"), pack_games(pack), 2);
    fact(TR("Licence"), pack.licence, 1);
    fact(TR("Based on"), pack.credits, 2);
    if (pack.here > 0)
        fact(TR("Installed"), pack.update() ? fill(tr("Version {0}. Version {1} is available."), {std::to_string(pack.here), std::to_string(pack.newest)}) :
                                              fill(tr("Version {0}"), {std::to_string(pack.here)}), 1);
    if (pack.copied)
        y = page::paragraph(c, tr("The marketplace is missing this pack at the moment. It comes from the marketplace's copy on GitHub."), at.x, y, at.words, at.leading, th().copy, room, 2);
    if (!pack.likes.empty())
        y = page::paragraph(c, fill(tr("Most of its rules are also in #{0}."), {pack.likes}), at.x, y, at.words, at.leading, th().copy, room, 2);
    // ---- the chosen trophy, whole: a row has room for one line of it ----
    const int row = p.trophies.selected;
    if (page_of_it && p.here() && row < static_cast<int>(p.lines.size()) && p.lines[static_cast<std::size_t>(row)].trophy >= 0)
    {
        const PackPages::Row &line = p.lines[static_cast<std::size_t>(row)];
        const PackTrophy &trophy = p.now.pack.games[static_cast<std::size_t>(line.game)].trophies[static_cast<std::size_t>(line.trophy)];
        const float foot = painted() ? 780.0f : 760.0f;
        if (!trophy.hidden && y < foot - at.leading)
        {
            heading_rule(c, at.x, foot - at.leading * 1.3f, room);
            page::words(c, trophy.name, at.x, foot, at.words, th().title, 2.0f * weight, room);
            page::paragraph(c, trophy.description, at.x, foot + at.leading, at.words, at.leading, th().copy, room, 3);
        }
    }
    c.list.pop_opacity();
}

void Launcher::draw_packs_hints(Canvas &c)
{
    const PackPages &p = packs_;
    std::vector<Hint> hints{{Pad::circle, TR("Back")}};
    const Pack &pack = p.now.pack;
    if (p.open && p.here())
    {
        hints.push_back({Pad::cross, pack.update() ? TR("Update") : pack.here > 0 ? TR("Remove") : TR("Install")});
        if (pack.update())
            hints.push_back({Pad::triangle, TR("Remove")});
        if (can_report(pack))
            hints.push_back({Pad::square, TR("Report")});
        hints.push_back({Pad::l1, TR("Page"), Pad::r1});
    }
    else if (!p.now.why.empty() && !p.now.busy && (p.open || p.chosen() == nullptr))
        hints.push_back({Pad::cross, TR("Try again")});
    else if (!p.open && (p.chosen() != nullptr || p.rows.selected < p.lead()))
        hints.push_back({Pad::cross, TR("Open")});
    if (!p.open)
        hints.push_back({Pad::triangle, TR("Search")});
    static constexpr struct
    {
        PackWork work;
        const char *text;
    } kDoing[] = {{PackWork::take, TR("Installing…")}, {PackWork::remove, TR("Removing…")}, {PackWork::report, TR("Reporting…")},
                  {PackWork::publish, TR("Publishing…")}, {PackWork::erase, TR("Deleting…")}};
    std::string status;
    bool warning = false;
    if (!message_.empty() && message_age_ < 8.0f && p.asking == PackAsk::none)
        status = message_, warning = message_warning_;
    for (const auto &[work, text] : kDoing)
        if (p.now.busy && p.now.work == work)
            status = tr(text), warning = false;
    draw_hint_bar(c, hints, status, warning);
}

// ---------------------------------------------------------------- the questions

void Launcher::draw_packs_ask(Canvas &c)
{
    PackPages &p = packs_;
    const float in = p.rise.value();
    dialog_backdrop(c, in, !p.rise.open());
    if (p.drawn == PackAsk::address)
        return draw_packs_address(c);
    std::deque<std::string> kept; // the words of the rows (a deque: what was added stays where it is)
    const auto keep = [&kept](std::string value) -> std::string_view { return kept.emplace_back(std::move(value)); };
    const Pack &pack = p.now.pack;
    DialogContent content;
    std::vector<DialogRow> rows;
    const auto row = [&rows](std::string_view title, std::string_view detail = {}) -> DialogRow & {
        rows.push_back({});
        rows.back().title = title, rows.back().detail = detail;
        return rows.back();
    };
    static constexpr Hint kAsk[] = {{Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kSay[] = {{Pad::cross, TR("OK")}};
    content.hints = kAsk;
    std::string code;
    const char *code_lines[1] = {};
    const auto notice = p.drawn == PackAsk::notice || p.drawn == PackAsk::publish ? services_.packs()->notice() : PackNotice{};
    switch (p.drawn)
    {
    case PackAsk::none:
    case PackAsk::address:
        return;
    case PackAsk::notice:
        content.title = tr("Packs are made by players");
        content.text = keep(tr(notice.text.c_str()));
        content.text_most = 10;
        row(tr("I understand and agree"));
        row(tr("Not now"));
        break;
    case PackAsk::report:
        content.title = keep(fill(tr("What is wrong with #{0}?"), {pack.code}));
        row(tr("Its name copies another pack's"));
        row(tr("It is offensive"));
        row(tr("Its achievements are wrong"));
        row(tr("It has something its publisher is not allowed to share"));
        break;
    case PackAsk::remove:
        content.title = keep(fill(tr("Remove {0}?"), {name_of(pack)}));
        content.text = tr("What you earned with it is kept, and shows again when you install it again.");
        row(tr("Keep it"));
        row(tr("Remove it"));
        break;
    case PackAsk::update:
    {
        content.title = keep(fill(tr("Update to version {0}?"), {std::to_string(pack.newest)}));
        std::string what;
        for (const auto &[label, names] : {std::pair{TR("New: {0}"), &p.now.changes.added}, {TR("Changed rules: {0}"), &p.now.changes.changed}, {TR("Gone: {0}"), &p.now.changes.removed}})
            if (!names->empty())
                what += (what.empty() ? "" : "\n") + fill(tr(label), {joined(*names)});
        content.text = keep(what.empty() ? std::string{tr("Only its words have changed.")} : what);
        content.footnote = tr("What you earned stays.");
        row(tr("Update"));
        row(tr("Not now"));
        break;
    }
    case PackAsk::file:
        content.title = p.draft_for.empty() ? std::string_view{tr("Which file?")} : keep(fill(tr("Which file is the new version of #{0}?"), {p.draft_for}));
        content.text = tr("Put packs into this folder of the console, as .json files. A list in the app's own format works too.");
        code = services_.packs()->folder();
        for (const PackDraft &draft : p.now.drafts)
        {
            DialogRow &one = row(keep(draft.name.empty() ? draft.file : draft.name),
                                 keep(trophies_of(draft.trophies) + kDot + count_of(draft.games, TR("1 game"), TR("{0} games")) + (draft.name.empty() ? std::string{} : kDot + draft.file)));
            one.enabled = draft.why.empty();
            one.reason = keep(fill(tr("This isn't a pack: {0}"), {draft.why.starts_with("pack: ") ? draft.why.substr(6) : draft.why}));
        }
        row(p.now.busy ? tr("Reading…") : tr("Look again"));
        break;
    case PackAsk::publish:
        content.title = p.draft_for.empty() ? std::string_view{tr("Publish this pack?")} : keep(fill(tr("Publish a new version of #{0}?"), {p.draft_for}));
        content.subtitle = keep(trophies_of(p.draft.trophies) + kDot + p.draft.file);
        content.text = keep(tr(notice.statement.c_str()));
        content.footnote = tr(kAnonymousWords);
        if (p.draft.left > 0)
            content.warning = keep(fill(tr("{0} of its achievements are left out: a pack can only read the save."), {std::to_string(p.draft.left)}));
        row(tr("Name"), keep(p.draft_name.empty() ? std::string{tr("None yet")} : p.draft_name));
        row(p.now.busy && p.now.work == PackWork::publish ? tr("Publishing…") : tr("I confirm this. Publish it"));
        row(tr("Not now"));
        break;
    case PackAsk::code:
        content.title = keep(fill(tr("Published as #{0}"), {p.now.published}));
        content.text = keep(std::string{tr("This is its edit code. With it, and only with it, the pack can be changed or deleted from another console or a computer. It is shown "
                                           "once, and nobody can give it to you again: write it down.")});
        if (!p.now.edit_code_kept)
            content.warning = tr("The edit code could not be saved on this console. Write it down: without it, the pack can never be changed.");
        else
            content.footnote = tr("This console keeps it too: here the pack can be changed under My packs.");
        code = p.now.edit_code;
        content.code_large = true;
        content.hints = kSay;
        row(tr("I have written it down"));
        break;
    case PackAsk::own:
        content.title = keep("#" + p.own);
        row(tr("Look at it"));
        row(tr("Publish a new version"));
        row(tr("Delete it from the marketplace"));
        break;
    case PackAsk::erase:
        content.title = keep(fill(tr("Delete #{0} from the marketplace?"), {p.own}));
        content.text = tr("Nobody can install it any more. Players who have it keep it. This cannot be undone.");
        row(tr("Keep it"));
        row(tr("Delete it"));
        break;
    }
    if (!code.empty())
        code_lines[0] = code.c_str(), content.code = code_lines;
    if (!message_.empty() && message_age_ < 12.0f)
        content.message = message_, content.message_warning = message_warning_;
    content.rows = rows;
    p.count = p.asking != PackAsk::none ? static_cast<int>(rows.size()) : p.count;
    p.pane.draw(c, content, std::clamp(p.row, 0, std::max(0, static_cast<int>(rows.size()) - 1)), in);
}

// The marketplace's page, for a phone's camera or to be typed.
void Launcher::draw_packs_address(Canvas &c)
{
    const PackPages &p = packs_;
    const float in = p.rise.value();
    constexpr Rect kPanel{400.0f, 230.0f, 1120.0f, 560.0f}, kCode{448.0f, 310.0f, 400.0f, 400.0f};
    c.list.push_opacity(in);
    c.list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, rise_from(in));
    glass(c, kPanel, tok::kRadiusPanel, th().panel, th().panel_edge, 1.0f);
    qr_box(c.list, kCode, p.qr);
    const float x = kCode.x + kCode.w + 56.0f, width = kPanel.x + kPanel.w - 48.0f - x;
    text_shrink(c, tr("Publish from a computer"), x, baseline(kCode.y, 48.0f, th().size_heading), th().size_heading, th().title, width);
    const std::string shown = p.address.starts_with("https://") ? p.address.substr(8) : p.address;
    text_shrink(c, shown, x, baseline(kCode.y + 68.0f, 40.0f, th().size_text), th().size_text, th().accent_pale, width);
    text_block(c, tr("Open this page on a computer, or scan the code with a phone. There you can put a pack together, publish it, and change or delete one with its "
                     "edit code. Installing a pack works only here."),
               x, baseline(kCode.y + 132.0f, 34.0f, th().size_small), th().size_small, 34.0f, th().copy, width, 8, kShrink);
    static constexpr Hint kDone[] = {{Pad::cross, TR("OK")}};
    draw_hints(c, kDone, 1, x, kPanel.y + kPanel.h - 60.0f, th().copy, width);
    c.list.pop_transform();
    c.list.pop_opacity();
}

} // namespace pe::ui
