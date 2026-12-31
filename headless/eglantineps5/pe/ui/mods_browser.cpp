// SPDX-License-Identifier: GPL-3.0-or-later
// "Mods and cheats": the Mods part (GameBanana's list for the game) and a mod's page. The other
// parts are library.cpp's Mods list. The fetching and installing are the services'
// (mod_browser.h).
#include "launcher.hpp"

#include <algorithm>
#include <cstdio>
#include <deque>


#include "components.hpp"
#include "layout.hpp"
#include "qr_code.hpp"
#include "widgets.hpp"
#include "pe/core/strings.hpp"

namespace pe::ui
{
using audio::Cue;

namespace
{
constexpr const char *kDot = "  ·  ";

std::string megabytes(std::uint64_t bytes)
{
    char number[32];
    std::snprintf(number, sizeof(number), "%.1f", static_cast<double>(bytes) / 1048576.0);
    return fill(tr("{0} MB"), {number});
}

constexpr int kSortCount = 6; // gamebanana.h Sort, in its order
const char *sort_name(int sort)
{
    static constexpr const char *kNames[kSortCount] = {TR("Most downloaded"), TR("Most liked"), TR("Most viewed"),
                                                       TR("Newest"),          TR("Updated"),    TR("Name (A to Z)")};
    return tr(kNames[std::clamp(sort, 0, kSortCount - 1)]);
}
int filters_on(const BrowseQuery &query)
{
    return static_cast<int>(query.categories.size()) + query.featured + query.fits + query.installed + query.has_file;
}
// The page's grid, on the screen's 1920x1080.
constexpr float kBarY = 176.0f, kBarHeight = 64.0f; // search, order, filters and the chips
constexpr float kGridY = 264.0f;
constexpr int kColumns = 4, kRowsShown = 2;
constexpr float kCardWidth = (1920.0f - 2.0f * layout::kMargin - 3.0f * layout::kGutter) / 4.0f;
constexpr float kPictureHeight = kCardWidth * 9.0f / 16.0f; // the card is its picture; words under it
constexpr float kCardHeight = 334.0f;
constexpr float kRowPitch = 342.0f;
constexpr int kBar = 3;   // the bar's buttons, before the chips
constexpr int kChips = 3; // places for chips; with more, the last says how many
constexpr float kChipsX = 1148.0f, kChipWidth = 209.0f;
constexpr int kModsBar = 3;
constexpr float kModsChipsX = 992.0f, kModsChipWidth = 256.0f;
// The filter panel's rows: how they combine, the yes-or-no ones, then the categories.
constexpr int kSwitches = 5;

// An active filter, removable from the bar. kind: 0 the name, 1 featured, 2 fits, 3 installed,
// 4 has a file, 5 a category, 6 "+N more".
struct Chip
{
    int kind = 0;
    std::uint64_t id = 0;
    std::string label;
};
std::vector<Chip> chips_of(const BrowseQuery &query, const BrowseList &list)
{
    std::vector<Chip> chips;
    if (!query.name.empty())
        chips.push_back({0, 0, "\"" + query.name + "\""});
    if (query.featured)
        chips.push_back({1, 0, tr("Featured")});
    if (query.fits)
        chips.push_back({2, 0, tr("Your version")});
    if (query.installed)
        chips.push_back({3, 0, tr("Installed")});
    if (query.has_file)
        chips.push_back({4, 0, tr("Has a file")});
    for (const std::uint64_t id : query.categories)
    {
        std::string label = tr("Category");
        for (const BrowseCategory &category : list.categories)
            if (category.id == id)
                label = category.name;
        chips.push_back({5, id, label});
    }
    if (static_cast<int>(chips.size()) > kChips)
    {
        const std::size_t more = chips.size() - (kChips - 1);
        chips.resize(kChips - 1);
        chips.push_back({6, 0, fill(tr("+{0} more"), {std::to_string(more)})});
    }
    return chips;
}

// The last card, when the list is not whole: looking, more to show, or another try.
bool has_tail(const BrowseList &list)
{
    return !list.pick && (list.busy || list.more || !list.error.empty());
}

// Where everything that can have the focus is, unscrolled: the bar, the chips, then the cards.
std::vector<Rect> browse_rects(const BrowseQuery &query, const BrowseList &list, int &first_card)
{
    std::vector<Rect> rects{{layout::kMargin, kBarY, 316.0f, kBarHeight},
                            {452.0f, kBarY, 304.0f, kBarHeight},
                            {772.0f, kBarY, 204.0f, kBarHeight}};
    const std::size_t chips = chips_of(query, list).size();
    for (std::size_t i = 0; i < chips; ++i)
        rects.push_back({kModsChipsX + static_cast<float>(i) * (kModsChipWidth + 12.0f), kBarY, kModsChipWidth, kBarHeight});
    first_card = static_cast<int>(rects.size());
    const int cards = static_cast<int>(list.mods.size()) + (has_tail(list) ? 1 : 0);
    for (int i = 0; i < cards; ++i)
        rects.push_back({layout::kMargin + static_cast<float>(i % kColumns) * (kCardWidth + layout::kGutter),
                         kGridY + static_cast<float>(i / kColumns) * kRowPitch, kCardWidth, kCardHeight});
    return rects;
}

// 18432 -> "18.4k"
std::string short_count(std::uint64_t value)
{
    char text[32];
    if (value < 1000)
        return std::to_string(value);
    if (value < 1000000)
        std::snprintf(text, sizeof(text), "%.1fk", static_cast<double>(value) / 1000.0);
    else
        std::snprintf(text, sizeof(text), "%.1fM", static_cast<double>(value) / 1000000.0);
    return text;
}

// Words on a mod page's button; on a light one, those of an action that cannot be taken are fainter.
Color action_ink(bool enabled)
{
    const Color usual = enabled ? th().title : th().meta;
    const Color ink = on_main_button(usual);
    return ink.r == usual.r || enabled ? ink : ink.with_alpha(0.6f);
}

Plate card_surface(Plate style, float radius)
{
    style.radius = radius;
    style.on_panel = false; // (in the painted looks a dab of its own: it lies on the picture)
    return style;
}

// A magnifying glass, in a search field.
void draw_search_glass(Canvas &c, const Rect &field)
{
    const float cy = field.y + field.h * 0.5f;
    c.list.circle(field.x + 34.0f, cy - 2.0f, 11.0f, th().muted);
    c.list.circle(field.x + 34.0f, cy - 2.0f, 8.0f, th().panel);
    c.list.line(field.x + 42.0f, cy + 6.0f, field.x + 50.0f, cy + 14.0f, 3.0f, th().muted);
}

void draw_bar_word(Canvas &c, const Rect &r, std::string_view word, float line)
{
    const OnMark ink(motion_spec::paint_ink(r));
    text_shrink(c, word, r.x + r.w * 0.5f, line, th().size_text, th().value, r.w - 2.0f * tok::kSpace4, Align::center);
}

// A filter that is on, in a bar: its words, and a cross when a press removes it.
void draw_chip(Canvas &c, const Rect &r, std::string_view label, bool removable, float line, bool lit)
{
    const OnMark ink(motion_spec::paint_ink(r));
    (void)lit;
    const float cy = r.y + r.h * 0.5f;
    const float room = r.w - 2.0f * tok::kSpace5 - (removable ? 30.0f : 0.0f);
    text_shrink(c, label, r.x + tok::kSpace5, line, th().size_small, th().accent_pale, room);
    if (!removable)
        return;
    const float x = r.x + r.w - 28.0f;
    c.list.line(x - 7.0f, cy - 7.0f, x + 7.0f, cy + 7.0f, 2.4f, th().muted);
    c.list.line(x - 7.0f, cy + 7.0f, x + 7.0f, cy - 7.0f, 2.4f, th().muted);
}

bool working(const ModInstall &install)
{
    return install.stage == ModInstall::Stage::downloading || install.stage == ModInstall::Stage::installing ||
           install.stage == ModInstall::Stage::confirm || install.stage == ModInstall::Stage::choose;
}

constexpr int kOtherSource = 5; // Eden::ModLinks::Kind::other: no download

const char *source_kind(int kind)
{
    static constexpr const char *kKinds[] = {TR("Direct file"),  TR("Mega file"), TR("Mega folder"),
                                             TR("File page"), TR("Web page"),  TR("Other link")};
    return kKinds[std::clamp(kind, 0, kOtherSource)];
}
} // namespace

std::vector<int> Launcher::mods_tabs() const
{
    std::vector<int> tabs{tab_installed};
    if (!games_.empty() && services_.browse_offered(games_[static_cast<std::size_t>(library_.selected)].title_id))
        tabs.push_back(tab_mods);
    tabs.push_back(tab_cheats);
    return tabs;
}

void Launcher::show_mods_tab(int tab)
{
    Game &game = games_[static_cast<std::size_t>(library_.selected)];
    mods_tab_ = tab;
    mod_page_ = false;
    removing_.clear();
    message_.clear();
    mods_pane_.restart();
    filters_open_ = false;
    order_open_ = false;
    cheat_bar_ = -1;
    cheat_menu_ = 0;
    clash_open_ = clash_dialog_ = false;
    page_hl_.reset();
    if (tab == tab_mods)
    {
        if (!browse_asked_)
        {
            browse_asked_ = true;
            open_browse();
            return;
        }
        browse_ = services_.browse_list();
    }
    else
    {
        read_mods(game);
        mod_rows_.reset(static_cast<int>(mod_list_.size()), 0);
    }
}

// The list as the query has it; a category is one game's, so another game starts without. The
// focus goes to the first card (or stays in the bar).
void Launcher::open_browse()
{
    const Game &game = games_[static_cast<std::size_t>(library_.selected)];
    if (query_title_ != game.title_id)
    {
        query_.categories.clear();
        browse_focus_ = -1;
    }
    query_title_ = game.title_id;
    services_.browse_open(game.title_id, game.name, query_);
    browse_ = services_.browse_list();
    if (browse_focus_ < 0 || browse_focus_ >= kModsBar)
    {
        int first = 0;
        const int count = static_cast<int>(browse_rects(query_, browse_, first).size());
        browse_focus_ = first < count ? first : 0;
    }
    grid_top_ = 0;
    grid_scroll_.snap(0.0f);
    page_hl_.reset();
}

void Launcher::edit_search()
{
    if (search_edit_.valid())
        return;
    search_edit_stop_ = false;
    try
    {
        search_edit_ = std::async(std::launch::async,
                                  [this, now = mods_tab_ == tab_cheats ? cheat_search_ : query_.name] {
                                      return services_.ask_search(now, search_edit_stop_);
                                  });
    }
    catch (const std::exception &)
    {
        say(tr("The keyboard could not be opened."), true);
    }
}

namespace
{
constexpr const char *kCheatShow[] = {TR("All"), TR("On"), TR("For this version"), TR("Downloaded"), TR("Your own")};
constexpr const char *kCheatOrder[] = {TR("The file's order"), TR("By name")};

// What narrows the cheats' list, after the bar's three buttons. 0: the search, 1: which are shown.
std::vector<Chip> cheat_chips(const std::string &search, int show)
{
    std::vector<Chip> chips;
    if (!search.empty())
        chips.push_back({0, 0, "\"" + search + "\""});
    if (show != 0)
        chips.push_back({1, 0, tr(kCheatShow[show])});
    return chips;
}
std::vector<Rect> cheat_rects(std::size_t chips)
{
    std::vector<Rect> rects{{layout::kMargin, kBarY, 420.0f, kBarHeight},
                            {556.0f, kBarY, 340.0f, kBarHeight},
                            {912.0f, kBarY, 220.0f, kBarHeight}};
    for (std::size_t i = 0; i < chips; ++i)
        rects.push_back({kChipsX + static_cast<float>(i) * (kChipWidth + 12.0f), kBarY, kChipWidth, kBarHeight});
    return rects;
}
std::vector<DialogRow> menu_rows(int menu)
{
    std::vector<DialogRow> rows(menu == 1 ? std::size(kCheatOrder) : std::size(kCheatShow));
    for (std::size_t i = 0; i < rows.size(); ++i)
        rows[i].title = tr(menu == 1 ? kCheatOrder[i] : kCheatShow[i]);
    return rows;
}
} // namespace

bool Launcher::mods_empty() const
{
    return mods_tab_ != tab_mods && mod_list_.empty();
}

bool Launcher::press_cheat_bar(Key key)
{
    Game &game = games_[static_cast<std::size_t>(library_.selected)];
    const auto again = [&] {
        read_mods(game);
        mod_rows_.reset(static_cast<int>(mod_list_.size()), 0);
        cue(Cue::toggle);
    };
    const auto open_menu = [this](int menu) {
        cheat_menu_ = menu;
        clash_dialog_ = false;
        order_dialog_.open(static_cast<int>(menu_rows(menu).size()), menu == 1 ? cheat_sort_ : cheat_show_);
        cue(Cue::open);
    };
    if (cheat_menu_ != 0)
    {
        const std::vector<DialogRow> rows = menu_rows(cheat_menu_);
        if (key == Key::up || key == Key::down)
            play(order_dialog_.move(key == Key::down ? 1 : -1));
        else if (key == Key::cross)
        {
            (cheat_menu_ == 1 ? cheat_sort_ : cheat_show_) = order_dialog_.selected();
            play(order_dialog_.choose(rows));
            play(order_dialog_.close());
            cheat_menu_ = 0;
            again();
        }
        else if (key == Key::circle)
        {
            play(order_dialog_.close());
            cheat_menu_ = 0;
        }
        return true;
    }
    const bool empty = mods_empty();
    if (!cheats_any_)
        return false; // no bar: nothing to search or to narrow
    if (key == Key::square)
    {
        edit_search();
        cue(Cue::select);
        return true;
    }
    if (key == Key::triangle)
    {
        open_menu(2);
        return true;
    }
    if (cheat_bar_ < 0)
    {
        // Up from the first row (or from the empty page's button) goes to the bar.
        if (key == Key::up && (empty || mod_rows_.selected == 0))
        {
            cheat_bar_ = 0;
            cue(Cue::focus);
            return true;
        }
        return false;
    }
    const std::vector<Chip> chips = cheat_chips(cheat_search_, cheat_show_);
    const int count = static_cast<int>(cheat_rects(chips.size()).size());
    cheat_bar_ = std::min(cheat_bar_, count - 1);
    switch (key)
    {
    case Key::left:
    case Key::right:
    {
        const int next = std::clamp(cheat_bar_ + (key == Key::right ? 1 : -1), 0, count - 1);
        if (next != cheat_bar_)
            cue(Cue::focus);
        cheat_bar_ = next;
        return true;
    }
    case Key::down:
        cheat_bar_ = -1;
        cue(Cue::focus);
        return true;
    case Key::up:
        return true;
    case Key::cross:
        page_hl_.press();
        if (cheat_bar_ == 0)
        {
            edit_search();
            cue(Cue::select);
        }
        else if (cheat_bar_ < kBar)
            open_menu(cheat_bar_);
        else
        {
            if (chips[static_cast<std::size_t>(cheat_bar_ - kBar)].kind == 0)
                cheat_search_.clear();
            else
                cheat_show_ = 0;
            cheat_bar_ = 2;
            again();
        }
        return true;
    default:
        return false;
    }
}

void Launcher::draw_cheat_bar(Canvas &c)
{
    const Plate bar = card_surface(row_plate(), tok::kRadiusControl);
    const std::vector<Chip> chips = cheat_chips(cheat_search_, cheat_show_);
    const std::vector<Rect> rects = cheat_rects(chips.size());
    const int focus = cheat_menu_ != 0 ? -1 : std::min(cheat_bar_, static_cast<int>(rects.size()) - 1);
    for (const Rect &r : rects)
        plate_rest(c, bar, r);
    if (focus >= 0)
    {
        page_hl_.to(rects[static_cast<std::size_t>(focus)], bar.radius, 100 + focus);
        page_hl_.draw_fill(c, bar);
    }
    const Rect &search = rects[0];
    const float line = baseline(search.y, search.h, th().size_text);
    const auto inked = [&](int i) { return motion_spec::paint_ink(rects[static_cast<std::size_t>(i)]); };
    {
        const OnMark ink(inked(0));
        draw_search_glass(c, search);
        text_shrink(c, cheat_search_.empty() ? std::string_view{tr("Search")} : std::string_view{cheat_search_},
                    search.x + 68.0f, line, th().size_text, cheat_search_.empty() ? th().muted : th().title,
                    search.w - 68.0f - tok::kSpace4);
    }
    {
        const OnMark ink(inked(1));
        text_shrink(c, tr(kCheatOrder[cheat_sort_]), rects[1].x + rects[1].w * 0.5f, line, th().size_text, th().value,
                    rects[1].w - 2.0f * tok::kSpace4, Align::center);
    }
    {
        const OnMark ink(inked(2));
        text_shrink(c, tr("Show"), rects[2].x + rects[2].w * 0.5f, line, th().size_text,
                    cheat_show_ == 0 ? th().value : th().accent_pale, rects[2].w - 2.0f * tok::kSpace4, Align::center);
    }
    for (std::size_t i = 0; i < chips.size(); ++i)
        draw_chip(c, rects[static_cast<std::size_t>(kBar) + i], chips[i].label, true, line, focus == kBar + static_cast<int>(i));
    if (focus >= 0)
        page_hl_.draw_ring(c, bar);
}

// Installed and Cheats: library.cpp's rows, on the page.
void Launcher::draw_mods_list(Canvas &c, const DialogContent &content, float open)
{
    gfx::DrawList &list = c.list;
    list.push_opacity(open);
    list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, (1.0f - open) * 24.0f * motion());
    const Game *game = games_.empty() ? nullptr : &games_[static_cast<std::size_t>(library_.selected)];
    draw_mods_header(c, tr(mods_name()), game != nullptr ? std::string_view{game->name} : std::string_view{},
                     true);
    const float left = layout::kMargin, width = 1920.0f - 2.0f * layout::kMargin;
    float top = 176.0f, bottom = 920.0f;
    const Plate card = card_surface(row_plate(), tok::kRadiusCard);
    if (mods_tab_ == tab_cheats && cheats_any_)
    {
        draw_cheat_bar(c);
        top = kGridY;
    }
    if (!content.warning.empty())
    {
        plate_rest(c, card, {left, top, width, 96.0f});
        notice_block(c, content.warning, left + 24.0f, baseline(top + 14.0f, 34.0f, th().size_small), th().size_small,
                     34.0f, th().warning, width - 48.0f, 2, true);
        top += 96.0f + tok::kSpace4;
    }
    if (!content.title.empty())
    {
        // Nothing to list.
        // (without a button the words below move up and the box is that much lower)
        const float under = content.subtitle.empty() ? 110.0f : 220.0f;
        const Rect box{510.0f, 340.0f, 900.0f, under + 120.0f};
        plate_rest(c, card, box);
        text_shrink(c, content.title, 960.0f, baseline(box.y + 40.0f, 48.0f, th().size_text), th().size_text,
                    th().title, box.w - 80.0f, Align::center);
        if (!content.subtitle.empty())
        {
            const Plate main = card_surface(primary_plate(), tok::kRadiusControl);
            const Rect button{710.0f, box.y + 120.0f, 500.0f, 72.0f};
            plate_rest(c, main, button);
            const bool focused = cheat_bar_ < 0 && cheat_menu_ == 0;
            if (focused)
            {
                page_hl_.to(button, main.radius, 99);
                page_hl_.draw_fill(c, main);
            }
            const OnMark ink(motion_spec::paint_ink(button));
            text_shrink(c, content.subtitle, 960.0f, baseline(button.y, button.h, th().size_text), th().size_text,
                        on_main_button(th().title), button.w - 40.0f, Align::center);
            if (focused)
                page_hl_.draw_ring(c, main);
        }
        const std::vector<std::string> lines =
            c.fonts.font->wrap(std::string{content.text}, text_size(th().size_small), box.w - 80.0f);
        for (std::size_t i = 0; i < lines.size() && i < 3; ++i)
            text_shrink(c, lines[i], 960.0f,
                        baseline(box.y + under + 32.0f * static_cast<float>(i), 32.0f, th().size_small),
                        th().size_small, th().muted, box.w - 80.0f, Align::center);
    }
    else
    {
        const int row = clash_open_ || (mods_tab_ == tab_cheats && (cheat_bar_ >= 0 || cheat_menu_ != 0)) ? -1 : mod_rows_.selected;
        if (painted())
            mods_pane_.draw_page(c, top, content.rows, row);
        else
            mods_pane_.draw(c, {left, top, width, bottom - top}, content.rows, row);
    }
    draw_hint_bar(c, content.hints, content.message.empty() ? content.footnote : content.message,
                  content.message_warning);
    list.pop_transform();
    list.pop_opacity();
    if (order_dialog_.shown() && clash_dialog_)
    {
        static constexpr Hint kAsk[] = {{Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
        order_dialog_.draw(c, clash_title_, clash_why_, clash_rows(), kAsk);
    }
    else if (order_dialog_.shown() && mods_tab_ == tab_cheats)
    {
        static constexpr Hint kMenu[] = {{Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
        const int menu = cheat_menu_ == 1 ? 1 : 2;
        std::vector<DialogRow> rows = menu_rows(menu);
        const int now = menu == 1 ? cheat_sort_ : cheat_show_;
        for (std::size_t i = 0; i < rows.size(); ++i)
            rows[i].tick = static_cast<int>(i) == now ? 1 : 0;
        order_dialog_.draw(c, menu == 1 ? tr("Order") : tr("Show"), {}, rows, kMenu);
    }
}

// The panel's rows: the match, the switches, the categories.
void Launcher::press_filters(Key key)
{
    const int count = kSwitches + static_cast<int>(browse_.categories.size());
    filter_row_ = std::clamp(filter_row_, 0, count - 1);
    switch (key)
    {
    case Key::up:
    case Key::down:
    {
        const int next = std::clamp(filter_row_ + (key == Key::down ? 1 : -1), 0, count - 1);
        if (next != filter_row_)
            cue(Cue::focus);
        filter_row_ = next;
        return;
    }
    case Key::circle:
    case Key::triangle:
        filters_open_ = false;
        open_browse();
        cue(Cue::back);
        return;
    case Key::left:
    case Key::right:
        if (filter_row_ != 0)
            return;
        [[fallthrough]];
    case Key::cross:
        if (filter_row_ == 0)
            query_.any = !query_.any;
        else if (filter_row_ < kSwitches)
        {
            bool &on = filter_row_ == 1   ? query_.featured
                       : filter_row_ == 2 ? query_.fits
                       : filter_row_ == 3 ? query_.installed
                                          : query_.has_file;
            on = !on;
        }
        else
        {
            const std::uint64_t id = browse_.categories[static_cast<std::size_t>(filter_row_ - kSwitches)].id;
            if (std::erase(query_.categories, id) == 0)
                query_.categories.push_back(id);
        }
        cue(Cue::toggle);
        return;
    default:
        return;
    }
}

// A side panel over the page.
void Launcher::draw_filters(Canvas &c, float open)
{
    std::deque<std::string> kept;
    const auto keep = [&kept](std::string value) -> std::string_view { return kept.emplace_back(std::move(value)); };
    std::vector<SettingRow> rows(kSwitches);
    rows[0].label = tr("Show mods that match");
    rows[0].kind = RowKind::chooser;
    rows[0].value = query_.any ? tr("any of these") : tr("all of these");
    const char *const labels[] = {TR("Featured"), TR("Says it is made for your version"), TR("Installed"),
                                  TR("It has a file to download")};
    const bool on[] = {query_.featured, query_.fits, query_.installed, query_.has_file};
    for (int i = 1; i < kSwitches; ++i)
    {
        rows[static_cast<std::size_t>(i)].label = tr(labels[i - 1]);
        rows[static_cast<std::size_t>(i)].kind = RowKind::toggle;
        rows[static_cast<std::size_t>(i)].switch_position = on[i - 1] ? 1.0f : 0.0f;
    }
    for (const BrowseCategory &category : browse_.categories)
    {
        SettingRow row;
        row.label = keep(category.name + "  (" + std::to_string(category.count) + ")");
        row.kind = RowKind::toggle;
        row.switch_position = std::find(query_.categories.begin(), query_.categories.end(), category.id) !=
                                      query_.categories.end()
                                  ? 1.0f
                                  : 0.0f;
        rows.push_back(row);
    }
    filter_row_ = std::clamp(filter_row_, 0, static_cast<int>(rows.size()) - 1);

    gfx::DrawList &list = c.list;
    list.push_opacity(open);
    list.rounded_rect({0.0f, 0.0f, 1920.0f, tok::kHintRuleY - 1.0f}, 0.0f, th().veil.with_alpha(0.55f));
    const Rect panel{1120.0f, 40.0f, 1920.0f - layout::kMargin - 1120.0f, 896.0f};
    glass(c, panel, tok::kRadiusPanel, th().panel.with_alpha(0.98f), th().panel_edge.with_alpha(0.55f));
    const float left = panel.x + layout::kPad, width = panel.w - 2.0f * layout::kPad;
    text_shrink(c, tr("Filters"), left, baseline(panel.y + layout::kPad, 48.0f, th().size_heading), th().size_heading,
                th().title, width);
    const Rect area{left, panel.y + layout::kPad + 48.0f + tok::kSpace5, width, 0.0f};
    const float height = panel.y + panel.h - layout::kPad - area.y;
    constexpr float kCaption = 56.0f; // over the categories
    std::vector<float> tops;
    float y = 0.0f;
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        if (i == static_cast<std::size_t>(kSwitches))
            y += kCaption;
        tops.push_back(y);
        y += setting_row_height(rows[i]) + setting_gap();
    }
    const std::size_t at = static_cast<std::size_t>(filter_row_);
    float to = filter_scroll_.target;
    to = std::min(to, tops[at] - (at == static_cast<std::size_t>(kSwitches) ? kCaption : 0.0f));
    to = std::max(to, tops[at] + setting_row_height(rows[at]) - height);
    to = std::max(0.0f, to);
    if (to != filter_scroll_.target)
    {
        filter_scroll_.fly(to, motion_spec::kMoveSeconds);
        filter_scroll_.update(motion_spec::kFrame, motion_spec::kMoveSeconds);
    }
    const auto row_rect = [&](std::size_t i)
    { return Rect{left, area.y + tops[i] - filter_scroll_.value, width, setting_row_height(rows[i])}; };
    Plate style = card_surface(row_plate(), tok::kRadiusControl);
    style.on_panel = true;
    if (painted())
        list.push_clip({0.0f, area.y - 12.0f, 1920.0f, height + 24.0f});
    else
    list.push_clip({left - 8.0f, area.y - 6.0f, width + 16.0f, height + 12.0f});
    for (std::size_t i = 0; i < rows.size(); ++i)
        plate_rest(c, style, row_rect(i));
    Rect landed = row_rect(at); // (once the rows have scrolled)
    landed.y += filter_scroll_.value - filter_scroll_.target;
    page_hl_.to(landed, style.radius, 1000 + filter_row_);
    page_hl_.draw_fill(c, style);
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        list.push_opacity(painted() ? page::inside_share(row_rect(i), {left, area.y, width, height}) : 1.0f);
        draw_setting_row(c, row_rect(i), rows[i], i == at ? 1.0f : 0.0f);
        list.pop_opacity();
    }
    const float caption = area.y + (rows.size() > kSwitches ? tops[kSwitches] - kCaption : y) - filter_scroll_.value;
    text_shrink(c,
                browse_.categories.empty() ? (browse_.busy ? tr("Reading the categories...") : tr("No categories"))
                                           : tr("Any of these categories"),
                left, baseline(caption + tok::kSpace3, 32.0f, th().size_small), th().size_small, th().label, width);
    page_hl_.draw_ring(c, style);
    list.pop_clip();
    static constexpr Hint kHints[] = {
        {Pad::updown, TR("Select")}, {Pad::cross, TR("Change")}, {Pad::circle, TR("Show mods")}};
    draw_hint_bar(c, kHints);
    list.pop_opacity();
}

void Launcher::open_mod_page(std::uint64_t mod)
{
    mod_page_ = true;
    page_chosen_ = false;
    file_chosen_ = 0;
    other_sources_ = false;
    source_count_ = 0;
    shot_ = 0;
    mod_side_ = ModSide::panel;
    message_.clear();
    mods_pane_.restart();
    page_hl_.reset();
    services_.browse_mod(mod);
    page_ = services_.browse_page();
    install_ = services_.mod_install();
    page_rows_.reset(1, 0);
}

// Why another download can't start now.
std::string Launcher::busy_with() const
{
    return working(install_) && !install_.name.empty()
               ? fill(tr("{0} is still being downloaded. Wait until it is done, or cancel it on its page."), {install_.name})
               : std::string{tr("Please wait and try again.")};
}

int Launcher::sources_shown() const
{
    if (other_sources_)
        return static_cast<int>(page_.sources.size());
    return static_cast<int>(std::count_if(page_.sources.begin(), page_.sources.end(),
                                          [](const BrowseSource &source) { return source.kind != kOtherSource; }));
}

void Launcher::poll_browse()
{
    // (asked every frame: what was installed is listed even with the page left)
    const ModInstall::Stage before = install_.stage;
    install_ = services_.mod_install();
    if (search_edit_.valid() && search_edit_.wait_for(std::chrono::seconds{0}) == std::future_status::ready)
    {
        try
        {
            if (const std::optional<std::string> typed = search_edit_.get(); typed && modal_ == Modal::mods)
            {
                if (mods_tab_ == tab_cheats)
                {
                    cheat_search_ = *typed;
                    read_mods(games_[static_cast<std::size_t>(library_.selected)]);
                    mod_rows_.reset(static_cast<int>(mod_list_.size()), 0);
                }
                else
                {
                    query_.name = *typed;
                    open_browse();
                }
            }
        }
        catch (const std::exception &)
        {
            say(tr("The keyboard could not be opened."), true);
        }
    }
    if (modal_ != Modal::mods || games_.empty())
        return;
    const unsigned revision = services_.browse_revision();
    // (the clash check answers from a thread of its own)
    if (const unsigned answered = services_.clash_revision(); answered != clash_seen_)
    {
        clash_seen_ = answered;
        clash_ = services_.clashes(games_[static_cast<std::size_t>(library_.selected)].title_id);
    }
    if (revision == browse_seen_ && before == install_.stage)
        return;
    browse_seen_ = revision;
    browse_ = services_.browse_list();
    page_ = services_.browse_page();
    if (mods_tab_ == tab_mods && !filters_open_)
    {
        int first = 0;
        const int count = browse_.pick ? static_cast<int>(browse_.games.size())
                                       : static_cast<int>(browse_rects(query_, browse_, first).size());
        if (browse_focus_ >= count)
            browse_focus_ = std::max(0, count - 1);
    }
    else if (mods_tab_ != tab_mods)
    {
        read_mods(games_[static_cast<std::size_t>(library_.selected)]);
        if (mod_rows_.count != static_cast<int>(mod_list_.size()))
            mod_rows_.reset(static_cast<int>(mod_list_.size()),
                            std::clamp(mod_rows_.selected, 0, std::max(0, static_cast<int>(mod_list_.size()) - 1)));
    }
    if (mod_page_)
    {
        // The files, the other sources, then the main button; while something is under way, the
        // button (or two), or the files to choose from.
        const bool mine = install_.mod == page_.id && page_.id != 0;
        const bool busy = mine && working(install_);
        const int files = static_cast<int>(page_.files.size());
        const int shown = sources_shown();
        const bool more = std::any_of(page_.sources.begin(), page_.sources.end(),
                                      [](const BrowseSource &source) { return source.kind == kOtherSource; });
        const int entries = files + shown + (more ? 1 : 0);
        int rows = entries + 1;
        if (busy)
            rows = install_.stage == ModInstall::Stage::choose ? static_cast<int>(install_.choices.size())
                   : install_.stage == ModInstall::Stage::confirm || install_.pausable || install_.reopenable ? 2
                                                                                       : 1;
        const bool fresh = !page_chosen_ && !(page_.files.empty() && page_.sources.empty());
        if (fresh)
            file_chosen_ = std::clamp(page_.preferred, 0, std::max(0, files - 1));
        // A source that did not work, or one that a download has just brought: the next untried
        // one is chosen.
        const bool failed_now = mine && before != install_.stage && install_.stage == ModInstall::Stage::failed;
        const bool brought = !fresh && static_cast<int>(page_.sources.size()) > source_count_;
        const bool source_failed = failed_now && !install_.source.empty();
        if (brought || source_failed)
            for (int i = 0; i < shown; ++i)
                if (page_.sources[static_cast<std::size_t>(i)].note.empty())
                {
                    file_chosen_ = files + i;
                    break;
                }
        source_count_ = static_cast<int>(page_.sources.size());
        if (file_chosen_ >= files + shown)
            file_chosen_ = 0;
        const bool stage_changed = mine && before != install_.stage;
        if (page_rows_.count != rows || fresh || stage_changed)
            page_rows_.reset(rows, busy ? 0 : rows - 1);
        page_chosen_ |= fresh;
    }
}

void Launcher::press_browse(Key key)
{
    if (order_open_)
    {
        std::vector<DialogRow> rows(kSortCount);
        for (int i = 0; i < kSortCount; ++i)
            rows[static_cast<std::size_t>(i)].title = sort_name(i);
        switch (key)
        {
        case Key::up:
        case Key::down:
            play(order_dialog_.move(key == Key::down ? 1 : -1));
            return;
        case Key::cross:
            query_.sort = order_dialog_.selected();
            play(order_dialog_.choose(rows));
            play(order_dialog_.close());
            order_open_ = false;
            open_browse();
            return;
        case Key::circle:
            play(order_dialog_.close());
            order_open_ = false;
            return;
        default:
            return;
        }
    }
    int first = 0;
    std::vector<Rect> rects = browse_rects(query_, browse_, first);
    if (browse_.pick)
    {
        // Which game this is: a list.
        const int count = static_cast<int>(browse_.games.size());
        browse_focus_ = std::clamp(browse_focus_, 0, std::max(0, count - 1));
        if (key == Key::up || key == Key::down)
        {
            const int next = std::clamp(browse_focus_ + (key == Key::down ? 1 : -1), 0, std::max(0, count - 1));
            if (next != browse_focus_)
                cue(Cue::focus);
            browse_focus_ = next;
        }
        else if (key == Key::cross && count > 0)
        {
            services_.browse_pick(browse_.games[static_cast<std::size_t>(browse_focus_)].id);
            browse_ = services_.browse_list();
            browse_focus_ = 0;
            cue(Cue::open);
        }
        return;
    }
    const int count = static_cast<int>(rects.size());
    browse_focus_ = std::clamp(browse_focus_, 0, count - 1);
    const auto open_filters = [this] {
        filters_open_ = true;
        filter_row_ = 0;
        filter_scroll_.snap(0.0f);
        page_hl_.reset();
        cue(Cue::open);
    };
    switch (key)
    {
    case Key::up:
    case Key::down:
    case Key::left:
    case Key::right:
    {
        const int next = nearest_item(rects.data(), count, browse_focus_, key == Key::left ? -1 : key == Key::right,
                                      key == Key::up ? -1 : key == Key::down);
        if (next >= 0)
        {
            browse_focus_ = next;
            cue(Cue::focus);
        }
        return;
    }
    case Key::square:
        edit_search();
        cue(Cue::select);
        return;
    case Key::triangle:
        open_filters();
        return;
    case Key::cross:
    {
        page_hl_.press();
        if (browse_focus_ == 0)
        {
            edit_search();
            cue(Cue::select);
        }
        else if (browse_focus_ == 1)
        {
            order_open_ = true;
            order_dialog_.open(kSortCount, query_.sort);
            cue(Cue::open);
        }
        else if (browse_focus_ == 2)
            open_filters();
        else if (browse_focus_ < first)
        {
            const Chip chip = chips_of(query_, browse_)[static_cast<std::size_t>(browse_focus_ - kModsBar)];
            if (chip.kind == 6)
                return open_filters();
            if (chip.kind == 0)
                query_.name.clear();
            else if (chip.kind == 1)
                query_.featured = false;
            else if (chip.kind == 2)
                query_.fits = false;
            else if (chip.kind == 3)
                query_.installed = false;
            else if (chip.kind == 4)
                query_.has_file = false;
            else
                std::erase(query_.categories, chip.id);
            // The focus stays in the bar.
            browse_focus_ = 2;
            open_browse();
            cue(Cue::toggle);
        }
        else if (const int card = browse_focus_ - first; card < static_cast<int>(browse_.mods.size()))
        {
            open_mod_page(browse_.mods[static_cast<std::size_t>(card)].id);
            cue(Cue::open);
        }
        else if (!browse_.busy)
        {
            if (!browse_.error.empty())
                services_.browse_retry();
            else
                services_.browse_more();
            cue(Cue::toggle);
        }
        return;
    }
    default:
        return;
    }
}

void Launcher::press_mod_page(Key key)
{
    if (press_mod_side(key))
        return;
    const bool mine = install_.mod == page_.id && page_.id != 0;
    const int files = static_cast<int>(page_.files.size());
    const int shown = sources_shown();
    const bool asking = mine && install_.stage == ModInstall::Stage::confirm;
    const bool choosing = mine && install_.stage == ModInstall::Stage::choose;
    const bool two = asking || (mine && working(install_) && (install_.pausable || install_.reopenable));
    switch (key)
    {
    case Key::circle:
        // Waiting for the phone: that ends, and the page stays.
        if (mine && working(install_) && !install_.phone.empty())
        {
            services_.cancel_mod_install();
            cue(Cue::back);
            return;
        }
        // A question is answered "no" and the page stays; otherwise back to the list.
        if (asking || choosing)
        {
            if (asking)
                services_.confirm_mod_install(false);
            else
                services_.choose_mod_file(-1);
            cue(Cue::back);
            return;
        }
        services_.browse_mod(0);
        mod_page_ = false;
        message_.clear();
        page_hl_.reset();
        cue(Cue::back);
        return;
    case Key::up:
    case Key::down:
        if (two)
            return;
        if (page_rows_.count > 1)
        {
            const int next = std::clamp(page_rows_.selected + (key == Key::down ? 1 : -1), 0, page_rows_.count - 1);
            if (next != page_rows_.selected)
                cue(Cue::focus);
            page_rows_.selected = next;
        }
        return;
    case Key::left:
    case Key::right:
        if (two)
        {
            page_rows_.selected = key == Key::right ? 1 : 0;
            cue(Cue::focus);
        }
        return;
    case Key::cross:
        page_hl_.press();
        if (!page_.error.empty())
        {
            services_.browse_retry();
            cue(Cue::toggle);
        }
        else if (asking)
        {
            services_.confirm_mod_install(page_rows_.selected == 0);
            cue(Cue::toggle);
        }
        else if (choosing)
        {
            services_.choose_mod_file(page_rows_.selected);
            cue(Cue::select);
        }
        else if (mine && working(install_))
        {
            if (install_.pausable && page_rows_.selected == 0)
                services_.pause_mod_install();
            else if (install_.reopenable && page_rows_.selected == 0)
                services_.reopen_mod_source();
            else
                services_.cancel_mod_install();
            cue(Cue::back);
        }
        else if (page_rows_.selected < files + shown)
        {
            // Chosen: the button below installs it.
            file_chosen_ = page_rows_.selected;
            mods_pane_.press();
            page_rows_.selected = page_rows_.count - 1;
            cue(Cue::select);
        }
        else if (page_rows_.selected < page_rows_.count - 1)
        {
            // "Other links": listed or put away.
            other_sources_ = !other_sources_;
            const int now = files + sources_shown();
            if (file_chosen_ >= now)
                file_chosen_ = 0;
            page_rows_.reset(now + 2, now);
            cue(Cue::toggle);
        }
        else if (file_chosen_ >= files && file_chosen_ < files + shown)
        {
            const BrowseSource &source = page_.sources[static_cast<std::size_t>(file_chosen_ - files)];
            const std::string busy = busy_with();
            const bool started = services_.install_mod_source(source.url);
            page_rows_.reset(1, 0); // (the question's two answers are counted anew: the first has the focus)
            if (!started)
                say(busy);
            install_ = services_.mod_install();
            cue(started ? Cue::toggle : Cue::notify);
        }
        else if (file_chosen_ >= 0 && file_chosen_ < files)
        {
            // The press is the player's consent to this download.
            const BrowseFile &file = page_.files[static_cast<std::size_t>(file_chosen_)];
            if (!file.refusal.empty())
            {
                say(file.refusal, true);
                cue(Cue::error);
                return;
            }
            const bool started = services_.install_mod(file.id);
            if (!started)
                say(busy_with());
            install_ = services_.mod_install();
            cue(started ? Cue::toggle : Cue::notify);
        }
        return;
    default:
        return;
    }
}

void Launcher::draw_browse(Canvas &c, float open)
{
    const Game *game = games_.empty() ? nullptr : &games_[static_cast<std::size_t>(library_.selected)];
    std::deque<std::string> kept;
    const auto keep = [&kept](std::string value) -> std::string_view { return kept.emplace_back(std::move(value)); };
    gfx::DrawList &list = c.list;
    list.push_opacity(open);
    list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, (1.0f - open) * 24.0f * motion());
    draw_mods_header(c, tr(mods_name()), game != nullptr ? std::string_view{game->name} : std::string_view{},
                     true);
    const Plate bar = card_surface(row_plate(), tok::kRadiusControl);
    const Plate card = card_surface(row_plate(), tok::kRadiusCard);
    std::string_view status = message_;
    bool warning = message_warning_;
    if (status.empty() && !browse_.error.empty())
    {
        status = browse_.error;
        warning = true;
    }
    static constexpr Hint kPick[] = {{Pad::updown, TR("Select")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kGrid[] = {{Pad::cross, TR("Open")},
                                     {Pad::circle, TR("Back")},
                                     {Pad::square, TR("Search")},
                                     {Pad::triangle, TR("Filters")}};
    static constexpr Hint kChip[] = {{Pad::cross, TR("Remove filter")},
                                     {Pad::circle, TR("Back")},
                                     {Pad::square, TR("Search")},
                                     {Pad::triangle, TR("Filters")}};

    if (browse_.pick)
    {
        if (painted())
            strip(c, {layout::kMargin - 24.0f, kBarY - 4.0f, text_width(c, tr("Which of GameBanana's games is this?"), th().size_text) + 48.0f, 52.0f});
        text_shrink(c, tr("Which of GameBanana's games is this?"), layout::kMargin,
                    baseline(kBarY, 40.0f, th().size_text), th().size_text, th().body, 1680.0f);
        std::vector<DialogRow> rows(browse_.games.size());
        for (std::size_t i = 0; i < rows.size(); ++i)
            rows[i].title = browse_.games[i].name;
        if (painted())
            mods_pane_.draw_page(c, kGridY, rows, browse_focus_);
        else
            mods_pane_.draw(c, {layout::kMargin, kGridY, 1680.0f, 640.0f}, rows, browse_focus_);
        draw_hint_bar(c, kPick, status, warning);
        list.pop_transform();
        list.pop_opacity();
        return;
    }

    int first = 0;
    const std::vector<Rect> rects = browse_rects(query_, browse_, first);
    const int count = static_cast<int>(rects.size());
    const int focus = std::clamp(browse_focus_, 0, count - 1);
    const bool idle = !filters_open_ && !order_open_;

    // ---- the bar: search, order, filters, then the filters that are on ----
    const std::vector<Chip> chips = chips_of(query_, browse_);
    for (int i = 0; i < first; ++i)
        plate_rest(c, bar, rects[static_cast<std::size_t>(i)]);
    if (idle && focus < first)
    {
        page_hl_.to(rects[static_cast<std::size_t>(focus)], bar.radius, focus);
        page_hl_.draw_fill(c, bar);
    }
    {
        const Rect &search = rects[0];
        const float line = baseline(search.y, search.h, th().size_text);
        const auto inked = [&](int i) { return motion_spec::paint_ink(rects[static_cast<std::size_t>(i)]); };
        {
            const OnMark ink(inked(0));
            draw_search_glass(c, search);
            text_shrink(c, query_.name.empty() ? std::string_view{tr("Search")} : std::string_view{query_.name},
                        search.x + 68.0f, line, th().size_text, query_.name.empty() ? th().muted : th().title,
                        search.w - 68.0f - tok::kSpace4);
        }
        draw_bar_word(c, rects[1], sort_name(query_.sort), line);
        {
            const OnMark ink(inked(2));
            const std::string_view filters =
                filters_on(query_) == 0 ? std::string_view{tr("Filters")}
                                        : keep(std::string{tr("Filters")} + "  \xC2\xB7  " + std::to_string(filters_on(query_)));
            text_shrink(c, filters, rects[2].x + rects[2].w * 0.5f, line, th().size_text,
                        filters_on(query_) == 0 ? th().value : th().accent_pale, rects[2].w - 2.0f * tok::kSpace4,
                        Align::center);
        }
        for (std::size_t i = 0; i < chips.size(); ++i)
            draw_chip(c, rects[static_cast<std::size_t>(kModsBar) + i], keep(chips[i].label), chips[i].kind != 6, line, idle && focus == kModsBar + static_cast<int>(i));
    }
    if (idle && focus < first)
        page_hl_.draw_ring(c, bar);

    // ---- the grid ----
    const int cards = count - first;
    if (focus >= first)
    {
        const int row = (focus - first) / kColumns;
        grid_top_ = std::clamp(grid_top_, std::max(0, row - (kRowsShown - 1)), row);
    }
    else
        grid_top_ = 0;
    const float to = static_cast<float>(grid_top_) * kRowPitch;
    if (to != grid_scroll_.target)
    {
        grid_scroll_.fly(to, motion_spec::kMoveSeconds);
        grid_scroll_.update(motion_spec::kFrame, motion_spec::kMoveSeconds);
    }
    const float scroll = grid_scroll_.value;
    const auto card_rect = [&](int i)
    {
        Rect r = rects[static_cast<std::size_t>(first + i)];
        r.y -= scroll;
        return r;
    };
    const auto picture_rect = [&](int i)
    {
        const Rect r = card_rect(i);
        return Rect{r.x, r.y, r.w, kPictureHeight};
    };
    const Rect window{layout::kMargin - 16.0f, kGridY - 10.0f, 1920.0f - 2.0f * layout::kMargin + 32.0f,
                      (kRowsShown - 1) * kRowPitch + kCardHeight + 18.0f};
    const int from = std::max(0, (grid_top_ - 1) * kColumns);
    const int until = std::min(cards, (grid_top_ + kRowsShown + 1) * kColumns);
    list.push_clip(window);
    if (cards > static_cast<int>(browse_.mods.size()) && cards - 1 >= from && cards - 1 < until)
        plate_rest(c, card, picture_rect(cards - 1));
    for (int i = from; i < std::min(until, static_cast<int>(browse_.mods.size())); ++i)
        if (const Rect r = card_rect(i); r.y <= window.y + window.h && r.y + r.h >= window.y)
            plate_rest(c, card, r);
    if (idle && focus >= first)
    {
        Rect whole = picture_rect(focus - first);
        if (painted() && focus - first < static_cast<int>(browse_.mods.size()))
        {
            whole = card_rect(focus - first); // (with its words)
            whole = {whole.x - 6.0f, whole.y - 4.0f, whole.w + 12.0f, whole.h + 4.0f};
        }
        whole.y += scroll - grid_scroll_.target; // (once the cards have scrolled)
        page_hl_.to(whole, card.radius, focus);
        page_hl_.draw_fill(c, card);
    }
    for (int i = from; i < until; ++i)
    {
        const Rect r = card_rect(i);
        if (r.y > window.y + window.h || r.y + r.h < window.y)
            continue;
        if (i >= static_cast<int>(browse_.mods.size()))
        {
            const std::string_view word = browse_.busy ? std::string_view{filters_on(query_) != 0 ? tr("Looking...") : tr("Loading...")}
                                          : !browse_.error.empty() ? std::string_view{tr("Try again")}
                                                                   : std::string_view{tr("Show more")};
            const OnMark ink(motion_spec::paint_ink(r));
            text_shrink(c, word, r.x + r.w * 0.5f, baseline(r.y, kPictureHeight, th().size_text), th().size_text,
                        browse_.busy ? th().muted : th().value, r.w - 2.0f * tok::kSpace6, Align::center);
            continue;
        }
        const BrowseMod &mod = browse_.mods[static_cast<std::size_t>(i)];
        const Rect picture = picture_rect(i);
        // Pictures are asked for as their row comes into view.
        const bool near = i / kColumns >= grid_top_ && i / kColumns <= grid_top_ + kRowsShown;
        draw_mod_thumbnail(c, mod.id, near, picture);
        // The badges, over the picture's foot.
        float x = picture.x + 20.0f;
        const auto badge = [&](const char *word, Color ink)
        {
            const float wide = text_width(c, word, th().size_small) + 2.0f * tok::kSpace3;
            if (x + wide > picture.x + picture.w - 20.0f)
                return;
            draw_tag(c, word, x + wide, picture.y + picture.h - 45.0f, ink, th().panel.with_alpha(0.84f));
            x += wide + 6.0f;
        };
        if (mod.update)
            badge(tr("Update"), th().warning);
        else if (mod.installed)
            badge(tr("Installed"), th().title);
        if (mod.fits)
            badge(tr("Fits your version"), th().accent_pale);
        if (mod.link_only)
            badge(tr("Link only"), th().value);
        if (mod.sensitive)
            badge(tr("Sensitive"), th().warning);
        const OnMark ink(motion_spec::paint_ink(r));
        const float left = r.x + 14.0f, width = r.w - 28.0f;
        float top = picture.y + picture.h + 6.0f;
        text_fit(c, mod.name, left, baseline(top, 34.0f, th().size_text), th().size_text,
                 idle && i == focus - first ? th().title : th().body, width);
        top += 36.0f;
        std::string by = fill(tr("by {0}"), {mod.author});
        if (!mod.version.empty())
            by += kDot + mod.version;
        if (!mod.site.empty())
            by = mod.site + kDot + by;
        text_fit(c, by, left, baseline(top, 28.0f, th().size_small), th().size_small, th().muted, width);
        top += 30.0f;
        std::string counts;
        if (mod.downloads >= 0)
            counts = fill(tr("{0} downloads"), {short_count(static_cast<std::uint64_t>(mod.downloads))}) + kDot;
        counts += mod.likes == 1 ? std::string{tr("1 like")} : fill(tr("{0} likes"), {short_count(mod.likes)});
        text_fit(c, counts, left, baseline(top, 28.0f, th().size_small), th().size_small, th().meta, width);
    }
    if (idle && focus >= first)
        page_hl_.draw_ring(c, tile_plate(), 1.0f, true);
    list.pop_clip();

    // Nothing to show: why, in the grid's place (the tail card stands for "looking" and "more").
    if (browse_.mods.empty() && !browse_.busy && browse_.error.empty())
    {
        const std::string_view why =
            browse_.more ? std::string_view{tr("None so far. Show more keeps looking.")}
            : filters_on(query_) != 0 || !query_.name.empty()
                ? std::string_view{tr("No mods match.")}
                : std::string_view{tr("No mods found for this game.")};
        text_shrink(c, why, 960.0f, baseline(kGridY + kCardHeight + 40.0f, 40.0f, th().size_text), th().size_text,
                    th().body, 1600.0f, Align::center);
    }
    const bool on_chip = focus >= kModsBar && focus < first;
    if (!filters_open_)
        draw_hint_bar(c, on_chip ? std::span<const Hint>{kChip} : std::span<const Hint>{kGrid},
                      status.empty() ? std::string_view{tr("Mods from GameBanana and Nexus Mods")} : status,
                      warning);
    list.pop_transform();
    list.pop_opacity();
    if (filters_open_)
        return draw_filters(c, open);
    if (order_dialog_.shown() && mods_tab_ == tab_mods)
    {
        std::vector<DialogRow> rows(kSortCount);
        for (int i = 0; i < kSortCount; ++i)
        {
            rows[static_cast<std::size_t>(i)].title = sort_name(i);
            rows[static_cast<std::size_t>(i)].tick = i == query_.sort ? 1 : 0;
        }
        static constexpr Hint kOrder[] = {
            {Pad::updown, TR("Select")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
        order_dialog_.draw(c, tr("Order"), {}, rows, kOrder);
    }
}

// A mod's page: its pictures at the left; its words, files and the one button at the right.
void Launcher::draw_mod_page(Canvas &c, float open)
{
    std::deque<std::string> kept;
    const auto keep = [&kept](std::string value) -> std::string_view { return kept.emplace_back(std::move(value)); };
    const bool mine = install_.mod == page_.id && page_.id != 0;
    const bool busy = mine && working(install_);
    const bool asking = mine && install_.stage == ModInstall::Stage::confirm;
    const bool choosing = mine && install_.stage == ModInstall::Stage::choose;
    const Game *game = games_.empty() ? nullptr : &games_[static_cast<std::size_t>(library_.selected)];
    const int files = static_cast<int>(page_.files.size());
    gfx::DrawList &list = c.list;
    list.push_opacity(open);
    list.push_transform(1.0f, 0.0f, 0.0f, 0.0f, (1.0f - open) * 24.0f * motion());
    draw_mods_header(c, keep(std::string{tr(mods_name())} + (game != nullptr ? kDot + game->name : std::string{})),
                     page_.name.empty() ? std::string_view{tr("Loading...")} : std::string_view{page_.name}, false);

    // ---- the pictures ----
    // (room between its frame and the panel at the right, whatever a look paints around them)
    const Rect large{layout::kMargin, 176.0f, 912.0f, 513.0f};
    const bool by_phone = busy && !install_.phone.empty();
    if (painted() && !by_phone) // (a photograph, as a game's cover)
        list.rounded_rect({large.x - 9.0f, large.y - 9.0f, large.w + 18.0f, large.h + 18.0f}, tok::kRadiusCard + 9.0f, marks().frame);
    if (!by_phone)
        cover(c, page_.pictures > 0 ? services_.browse_shot(shot_) : std::string{}, large, tok::kRadiusCard, 0.9f);
    constexpr int kStrip = 6;
    const float small = (large.w - (kStrip - 1) * 12.0f) / kStrip;
    const int start = std::clamp(shot_ - kStrip + 2, 0, std::max(0, page_.pictures - kStrip));
    for (int i = 0; page_.pictures > 1 && !by_phone && i < std::min(kStrip, page_.pictures); ++i)
    {
        const Rect r{large.x + static_cast<float>(i) * (small + 12.0f), large.y + large.h + 16.0f, small,
                     small * 9.0f / 16.0f};
        cover(c, services_.browse_shot(start + i), r, tok::kRadiusSmall);
        if (start + i == shot_)
            list.bordered_rect({r.x - 3.0f, r.y - 3.0f, r.w + 6.0f, r.h + 6.0f}, tok::kRadiusSmall + 3.0f,
                               Color{0.0f, 0.0f, 0.0f, 0.0f}, 3.0f, th().accent_pale);
        else
            list.rounded_rect(r, tok::kRadiusSmall, Color{0.0f, 0.0f, 0.0f, 0.35f});
    }

    // ---- a source chosen: where it is, and its code for a phone, over the picture ----
    const int shown = sources_shown();
    const int at_source = choosing ? -1 : file_chosen_ - files;
    const BrowseSource *source =
        at_source >= 0 && at_source < shown ? &page_.sources[static_cast<std::size_t>(at_source)] : nullptr;
    const bool asking_source = asking && !install_.source.empty();
    if (asking_source)
    {
        // What happens next, whole, before it does.
        plate_rest(c, card_surface(row_plate(), tok::kRadiusCard), large);
        const std::vector<std::string> lines =
            c.fonts.font->wrap(install_.warning, text_size(th().size_text), large.w - 96.0f);
        for (std::size_t i = 0; i < lines.size() && i < 12; ++i)
            text(c, keep(lines[i]), large.x + 48.0f,
                 baseline(large.y + 40.0f + 38.0f * static_cast<float>(i), 38.0f, th().size_text), th().size_text,
                 th().title);
    }
    else if (by_phone)
        draw_phone_page(c, {large.x, large.y, large.w, 660.0f});
    else if (source != nullptr)
        draw_source(c, large, *source);

    draw_mod_side(c, large, {large.x - 9.0f, large.y - 9.0f, large.w + 18.0f, large.h + 34.0f + small * 9.0f / 16.0f});

    // ---- the words ----
    const float left = layout::kMargin + 1000.0f;
    const float width = 1920.0f - layout::kMargin - left;
    // Everything beside the pictures stands on one panel: a flat one keeps clear of the words, a brush runs out beyond them.
    glass(c, look_style() != nullptr ? Rect{left - 32.0f, 150.0f, width + 64.0f, 698.0f} : Rect{left - 24.0f, 164.0f, width + 24.0f, 684.0f}, tok::kRadiusPanel, th().panel.with_alpha(0.80f),
          th().panel_edge.with_alpha(0.55f));
    if (!page_.name.empty())
    {
        std::string by = fill(tr("by {0}"), {page_.author});
        if (!page_.version.empty())
            by += kDot + page_.version;
        if (!page_.site.empty())
            by += kDot + page_.site;
        by += kDot + fill(tr("{0} downloads"), {short_count(page_.downloads)});
        if (page_.installed)
            by += kDot + std::string{tr("Installed")};
        text_shrink(c, by, left, baseline(176.0f, 36.0f, th().size_small), th().size_small, th().caption, width - 24.0f);
        // The description's first lines (all of it: draw_mod_side).
        constexpr int kLines = 5;
        const std::vector<std::string> lines = c.fonts.font->wrap(page_.text, text_size(th().size_small), width - 24.0f);
        for (int i = 0; i < kLines && i < static_cast<int>(lines.size()); ++i)
            text(c, i + 1 == kLines && static_cast<int>(lines.size()) > kLines ? keep(lines[static_cast<std::size_t>(i)] + " \u2026") : keep(lines[static_cast<std::size_t>(i)]), left,
                 baseline(220.0f + 34.0f * static_cast<float>(i), 34.0f, th().size_small), th().size_small, th().body);
    }
    const std::string_view heading = choosing ? tr("Which file?") : page_.sources.empty() ? tr("Files") : tr("Files and sources");
    text_shrink(c, heading, left, baseline(398.0f, 32.0f, th().size_small), th().size_small, th().label, width);

    // ---- the files: the chosen one has the tick; what is wrong with one stands beside it ----
    std::vector<DialogRow> rows;
    for (int i = 0; i < files; ++i)
    {
        const BrowseFile &file = page_.files[static_cast<std::size_t>(i)];
        DialogRow row;
        row.title = file.name;
        std::string line = megabytes(file.size);
        if (!file.version.empty())
            line += kDot + file.version;
        if (!file.date.empty())
            line += kDot + file.date;
        row.detail = keep(std::move(line));
        if (!file.says.empty())
        {
            row.detail_after = keep(fill(file.fits ? tr("for {0}") : tr("for {0}, not yours"), {file.says}));
            row.after_tone = file.fits ? Tone::accent : Tone::warning;
        }
        if (file.older)
            row.state = tr("Older");
        row.enabled = file.refusal.empty();
        row.reason = file.refusal;
        row.tick = i == file_chosen_ ? 1 : 0;
        rows.push_back(row);
    }
    for (int i = 0; i < shown; ++i)
    {
        const BrowseSource &each = page_.sources[static_cast<std::size_t>(i)];
        DialogRow row;
        row.title = each.label.empty() ? std::string_view{each.host} : std::string_view{each.label};
        std::string line = each.host + kDot + tr(source_kind(each.kind));
        if (each.same)
            line += kDot + std::string{tr("same file as above")};
        row.detail = keep(std::move(line));
        if (!each.note.empty())
        {
            row.detail_after = each.note;
            row.after_tone = Tone::warning;
        }
        row.tick = files + i == file_chosen_ ? 1 : 0;
        rows.push_back(row);
    }
    const int others = static_cast<int>(std::count_if(page_.sources.begin(), page_.sources.end(), [](const auto &each) {
        return each.kind == kOtherSource;
    }));
    if (others > 0)
    {
        DialogRow row;
        row.title = other_sources_ ? std::string_view{tr("Hide other links")}
                                   : keep(fill(tr("Other links ({0})"), {std::to_string(others)}));
        row.dim = true;
        rows.push_back(row);
    }
    if (choosing)
    {
        rows.clear();
        for (const std::string &choice : install_.choices)
        {
            DialogRow row;
            row.title = choice;
            rows.push_back(row);
        }
    }
    const Rect pane{left, 456.0f, width - 16.0f, 336.0f};
    if (asking && !asking_source)
    {
        // The question, whole, where the files stand.
        const std::vector<std::string> lines = c.fonts.font->wrap(install_.warning, text_size(th().size_small), width - 24.0f);
        for (std::size_t i = 0; i < lines.size() && i < 9; ++i)
            text(c, keep(lines[i]), left,
                 baseline(pane.y + 34.0f * static_cast<float>(i), 34.0f, th().size_small), th().size_small,
                 th().warning);
    }
    else if (!asking_source)
        mods_pane_.draw(c, pane, rows,
                        mod_side_ == ModSide::panel && (choosing || (!busy && page_rows_.selected < static_cast<int>(rows.size())))
                            ? page_rows_.selected
                            : -1);

    // ---- one line of warning, then the button ----
    std::string_view warn;
    bool warned = true;
    if (!page_.error.empty())
        warn = page_.error;
    else if (asking || choosing)
        warn = {};
    else if (mine && !install_.message.empty())
    {
        warn = install_.message;
        warned = install_.stage == ModInstall::Stage::failed;
    }
    else if (!message_.empty())
    {
        warn = message_;
        warned = message_warning_;
    }
    else if (page_.obsolete)
        warn = tr("Its author marks this mod as obsolete.");
    else
        warn = page_.note;
    if (!warn.empty())
        notice_block(c, warn, left, baseline(798.0f, 28.0f, th().size_small), th().size_small, 28.0f,
                     warned ? th().warning : th().value, width - 24.0f, 2, warned);

    const Rect button{left, 860.0f, width, 72.0f};
    const Plate main = card_surface(primary_plate(), tok::kRadiusControl);
    const auto action = [&](const Rect &r, std::string_view label, bool there, bool enabled, int key)
    {
        const bool focused = there && mod_side_ == ModSide::panel;
        plate_rest(c, main, r);
        if (focused)
        {
            page_hl_.to(r, main.radius, key);
            page_hl_.draw_fill(c, main);
        }
        const OnMark ink(motion_spec::paint_ink(r));
        text_shrink(c, label, r.x + r.w * 0.5f, baseline(r.y, r.h, th().size_text), th().size_text,
                    action_ink(enabled), r.w - 2.0f * tok::kSpace5, Align::center);
        if (focused)
            page_hl_.draw_ring(c, main);
    };
    static constexpr Hint kInstall[] = {
        {Pad::updown, TR("Select")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}, {Pad::triangle, TR("Full description")}, {Pad::leftright, TR("Pictures")}};
    static constexpr Hint kCancel[] = {{Pad::cross, TR("Cancel")}, {Pad::circle, TR("Back")}};
    static constexpr Hint kRetry[] = {{Pad::cross, TR("Try again")}, {Pad::circle, TR("Back")}};
    std::span<const Hint> hints = kInstall;
    if (!page_.error.empty())
    {
        action(button, tr("Try again"), true, true, 1);
        hints = kRetry;
    }
    else if (asking)
    {
        const float half = (button.w - 16.0f) * 0.5f;
        action({button.x, button.y, half, button.h},
               install_.yes.empty() ? std::string_view{tr("Install anyway")} : std::string_view{install_.yes},
               page_rows_.selected == 0, true, 2);
        action({button.x + half + 16.0f, button.y, half, button.h},
               install_.no.empty() ? std::string_view{tr("Don't install")} : std::string_view{install_.no},
               page_rows_.selected != 0, true, 3);
    }
    else if (choosing)
    {
        static constexpr Hint kWhich[] = {{Pad::updown, TR("Select")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
        hints = kWhich;
    }
    else if (busy && install_.reopenable)
    {
        const float half = (button.w - 16.0f) * 0.5f;
        action({button.x, button.y, half, button.h}, tr("Reopen the page"), page_rows_.selected == 0, true, 2);
        action({button.x + half + 16.0f, button.y, half, button.h}, tr("Cancel"), page_rows_.selected != 0, true, 3);
    }
    else if (busy && install_.pausable)
    {
        const float half = (button.w - 16.0f) * 0.5f;
        action({button.x, button.y, half, button.h},
               keep(fill(tr("Pause ({0} of {1})"), {megabytes(install_.received), megabytes(install_.total)})),
               page_rows_.selected == 0, true, 2);
        action({button.x + half + 16.0f, button.y, half, button.h}, tr("Cancel"), page_rows_.selected != 0, true, 3);
    }
    else if (busy && (install_.total == 0 || (!install_.phone.empty() && install_.received == 0)))
    {
        action(button, tr("Cancel"), true, true, 4);
        hints = kCancel;
    }
    else if (busy)
    {
        const std::string progress = fill(install_.stage == ModInstall::Stage::installing ? tr("Installing... {0} of {1}")
                                          : !install_.phone.empty()                                  ? tr("From your phone... {0} of {1}")
                                                                                         : tr("Downloading... {0} of {1}"),
                                          {megabytes(install_.received), megabytes(install_.total)});
        action(button, progress, true, true, 4);
        // In the button's ink: the shared bar's accent would not show on this button.
        const Rect track{button.x + 24.0f, button.y + button.h - 14.0f, button.w - 48.0f, 6.0f};
        list.rounded_rect(track, 3.0f, on_main_button(th().title).with_alpha(0.28f));
        if (install_.total != 0 && install_.received != 0)
            list.rounded_rect({track.x, track.y,
                               std::max(6.0f, track.w * std::clamp(static_cast<float>(
                                                                       static_cast<double>(install_.received) /
                                                                       static_cast<double>(install_.total)),
                                                                   0.0f, 1.0f)),
                               track.h},
                              3.0f, on_main_button(th().title).with_alpha(0.95f));
        hints = kCancel;
    }
    else if (file_chosen_ >= 0 && file_chosen_ < files)
    {
        const BrowseFile &file = page_.files[static_cast<std::size_t>(file_chosen_)];
        const std::string label = file.refusal.empty()
                                      ? std::string{!page_.site.empty() ? tr("Get it with your phone") : page_.installed ? tr("Install again") : tr("Install")} + kDot +
                                            megabytes(file.size)
                                      : std::string{tr("This file cannot be installed")};
        action(button, label, page_rows_.selected == page_rows_.count - 1, file.refusal.empty(), 5);
    }
    else if (source != nullptr)
    {
        const std::string_view label = source_button(*source);
        action(button, label, page_rows_.selected == page_rows_.count - 1, true, 7);
    }
    else if (!page_.busy && !page_.name.empty())
        action(button, tr("No file to install"), page_rows_.selected == page_rows_.count - 1, false, 6);
    draw_hint_bar(c, mod_side_ == ModSide::panel ? hints : mod_side_hints());
    list.pop_transform();
    list.pop_opacity();
}

} // namespace pe::ui
