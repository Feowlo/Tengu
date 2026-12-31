// EglantinePS5 - Launcher: the Game files folder browser, Language, Credits and About.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"
#include "pe/ui/layout.hpp"

#include <algorithm>
#include <cstdio>
#include <string>

namespace pe::ui
{

using audio::Cue;

namespace
{

// Game files and Language: the panes of layout.hpp, the list at the left.
constexpr Rect kListPanel = layout::kListPane;
constexpr Rect kDetailPanel = layout::kDetailPane;
constexpr Rect kWindow{layout::kListLeft, 312.0f, layout::kListWidth, 96.0f * 4.0f + 78.0f};
// About: two equal panes on the same grid (no list to choose from).
constexpr Rect kAboutLeft{layout::kMargin, layout::kListPane.y, 828.0f, layout::kListPane.h};
constexpr Rect kAboutRight{layout::kMargin + 828.0f + layout::kGutter, layout::kListPane.y, 828.0f,
                           layout::kListPane.h};
constexpr float kAboutLeftIn = kAboutLeft.x + layout::kPad;
constexpr float kAboutRightIn = kAboutRight.x + layout::kPad;
constexpr float kAboutWidth = kAboutLeft.w - 2.0f * layout::kPad;
constexpr float kRowHeight = 78.0f;

std::string join_path(const std::string &directory, const std::string &name)
{
    return directory == "/" ? "/" + name : directory + "/" + name;
}

std::string parent_path(const std::string &directory)
{
    const std::size_t slash = directory.find_last_of('/');
    return slash == 0 || slash == std::string::npos ? "/" : directory.substr(0, slash);
}

std::string short_path(const std::string &path, std::size_t limit)
{
    return path.size() <= limit ? path : "..." + path.substr(path.size() - (limit - 3));
}

// "3 games": the count goes where the text says {0}; one and many are separate texts, so a
// language can word each as it needs.
std::string counted(int count, const char *one, const char *many)
{
    return fill(count == 1 ? one : many, {std::to_string(count)});
}

// A folder mark from two rounded shapes; `up` adds the arrow of the parent folder.
void draw_folder(Canvas &c, float x, float cy, Color ink, bool up)
{
    c.list.rounded_rect({x, cy - 13.0f, 18.0f, 8.0f}, 3.0f, ink);
    c.list.rounded_rect({x, cy - 9.0f, 40.0f, 24.0f}, 4.0f, ink);
    if (up)
    {
        const Color dark = th().on_accent;
        c.list.line(x + 20.0f, cy + 9.0f, x + 20.0f, cy - 3.0f, 2.4f, dark);
        c.list.line(x + 14.0f, cy + 2.0f, x + 20.0f, cy - 4.0f, 2.4f, dark);
        c.list.line(x + 26.0f, cy + 2.0f, x + 20.0f, cy - 4.0f, 2.4f, dark);
    }
}

} // namespace

// ---------------------------------------------------------------- game files

namespace
{
constexpr Hint kFilesHints[] = {{Pad::cross, TR("Open")},
                                {Pad::circle, TR("Back")},
                                {Pad::triangle, TR("Use this folder")},
                                {Pad::square, TR("Default folder")},
                                {Pad::updown, TR("Browse")},
                                {Pad::l1, TR("Page"), Pad::r1}};
constexpr Hint kLanguageHints[] = {{Pad::cross, TR("Choose")},
                                   {Pad::circle, TR("Back")},
                                   {Pad::updown, TR("Browse")},
                                   {Pad::l1, TR("Page"), Pad::r1}};
} // namespace

void Launcher::enter_files()
{
    // Start where the player's files are (or will be after reopening), else the nearest
    // folder that can be opened.
    std::string start = services_.saved_files_folder();
    if (start.empty())
        start = services_.files_folder();
    files_.visible = painted() ? page::kRows : 5;
    files_.pitch = painted() ? page::places().pitch : 96.0f;
    while (!browse_to(start) && start != "/")
        start = parent_path(start);
    message_.clear();
}

bool Launcher::browse_to(const std::string &directory)
{
    std::vector<std::string> folders;
    if (!services_.folders(directory, &folders))
        return false;
    browse_dir_ = directory;
    browse_entries_.clear();
    if (directory != "/")
        browse_entries_.push_back("..");
    browse_entries_.insert(browse_entries_.end(), folders.begin(), folders.end());
    files_.reset(static_cast<int>(browse_entries_.size()), 0);
    // The folder shown is what TRIANGLE saves: show what it holds.
    folder_info_ = services_.folder_info(directory);
    return true;
}

void Launcher::press_files(Key key)
{
    const int count = static_cast<int>(browse_entries_.size());
    switch (key)
    {
    case Key::circle:
        open(Screen::settings, false);
        return;
    case Key::up:
    case Key::down:
        if (files_.move(key == Key::down ? 1 : -1))
            cue(Cue::focus);
        return;
    case Key::l1:
    case Key::r1:
        if (files_.page(key == Key::r1 ? 1 : -1))
            cue(Cue::page);
        return;
    case Key::cross:
    {
        if (count == 0)
            return;
        const std::string entry = browse_entries_[static_cast<std::size_t>(files_.selected)];
        const std::string from = browse_dir_;
        const bool up = entry == "..";
        if (!browse_to(up ? parent_path(browse_dir_) : join_path(browse_dir_, entry)))
        {
            say(tr("This folder cannot be opened."), true);
            cue(Cue::error);
            return;
        }
        message_.clear();
        // Going up keeps the folder just left in view.
        if (up)
        {
            const std::string left = from.substr(from.find_last_of('/') + 1);
            for (int i = 0; i < static_cast<int>(browse_entries_.size()); ++i)
                if (browse_entries_[static_cast<std::size_t>(i)] == left)
                {
                    files_.reset(files_.count, i);
                    break;
                }
        }
        cue(Cue::select);
        return;
    }
    case Key::triangle:
    {
        const bool saved = services_.set_files_folder(browse_dir_);
        if (saved && browse_dir_ != services_.files_folder())
            needs_restart();
        say(saved ? tr("Saved. Reopen " EDEN_APP_NAME " to use this folder.") :
                    tr("Could not save the folder. Please try again."),
            !saved);
        cue(saved ? Cue::saved : Cue::error);
        return;
    }
    case Key::square:
    {
        const std::string fallback = services_.default_files_folder();
        const bool saved = services_.set_files_folder(fallback);
        if (saved && fallback != services_.files_folder())
            needs_restart();
        (void)browse_to(fallback);
        say(saved ? tr("Default folder saved. Reopen " EDEN_APP_NAME " to use it.") :
                    tr("Could not save the folder. Please try again."),
            !saved);
        cue(saved ? Cue::saved : Cue::error);
        return;
    }
    default:
        return;
    }
}

void Launcher::draw_files(Canvas &c)
{
    if (painted())
        return draw_files_painted(c);
    gfx::DrawList &list = c.list;
    const int count = static_cast<int>(browse_entries_.size());
    draw_frame(c, tr("Game files"), tr("Choose the folder that holds your keys, firmware and games"));

    // ---- folders ----
    glass(c, kListPanel, 26.0f, th().panel.with_alpha(0.80f), th().panel_edge.with_alpha(0.55f));
    text(c, tr("FOLDERS"), layout::kListLeft, baseline(218.0f, 28.0f, th().size_small), th().size_small,
         th().label, Align::left, 1.0f);
    text(c, short_path(browse_dir_, 52), layout::kListLeft, baseline(after(218.0f, 34.0f, th().size_small), 28.0f, th().size_small),
         th().size_small, th().body);
    if (count == 0)
    {
        text(c, tr("No folders here."), kListPanel.x + kListPanel.w * 0.5f,
             baseline(488.0f, 38.0f, th().size_text), th().size_text, th().copy, Align::center);
    }
    else
    {
        list.push_clip({kWindow.x - 24.0f, kWindow.y - 6.0f, kWindow.w + 48.0f, kWindow.h + 12.0f});
        const auto row_rect = [&](int row) -> Rect
        {
            return {kWindow.x, kWindow.y + static_cast<float>(row) * files_.pitch - files_.scroll(),
                    kWindow.w, kRowHeight};
        };
        for (int row = files_.first_row(); row <= files_.last_row(); ++row)
        {
            list.push_opacity(files_.row_alpha(row, kRowHeight));
            plate_rest(c, list_plate(), row_rect(row));
            list.pop_opacity();
        }
        plate_focus(c, list_plate(),
                    {kWindow.x, kWindow.y + files_.cursor() - files_.scroll(), kWindow.w, kRowHeight},
                    1.0f);
        for (int row = files_.first_row(); row <= files_.last_row(); ++row)
        {
            const std::string &entry = browse_entries_[static_cast<std::size_t>(row)];
            const bool up = entry == "..";
            const Rect r = row_rect(row);
            list.push_opacity(files_.row_alpha(row, kRowHeight));
            draw_folder(c, r.x + 24.0f, r.y + kRowHeight * 0.5f,
                        up ? th().accent_pale : th().folder, up);
            const float tag = text(c, up ? tr("UP") : tr("OPEN"), r.x + r.w - layout::kRowPad,
                                   baseline(r.y, kRowHeight, th().size_small), th().size_small,
                                   th().meta, Align::right);
            text_fit(c, up ? tr("Parent folder") : entry, r.x + 84.0f,
                     baseline(r.y, kRowHeight, th().size_text), th().size_text,
                     up ? th().accent_pale : th().row_name,
                     r.w - layout::kRowPad - 84.0f - tag - layout::kLabelGap);
            list.pop_opacity();
        }
        list.pop_clip();
        scrollbar(c, files_, kListPanel.x + kListPanel.w - 20.0f, kWindow.y, kWindow.h);
    }
    text(c, list_position(count > 0 ? files_.selected + 1 : 0, count), kWindow.x + kWindow.w, baseline(844.0f, 28.0f, th().size_small), th().size_small,
         th().accent_pale, Align::right);

    // ---- what the folder shown holds ----
    glass(c, kDetailPanel, 26.0f, th().panel.with_alpha(0.80f),
          th().panel_edge.with_alpha(0.55f));
    text(c, tr("THIS FOLDER"), layout::kDetailLeft, baseline(218.0f, 28.0f, th().size_small), th().size_small,
         th().label, Align::left, 1.0f);
    text_block(c, browse_dir_, layout::kDetailLeft, baseline(256.0f, 42.0f, th().size_heading), th().size_heading,
               42.0f, th().title, layout::kDetailWidth, 2);
    const float column = value_column(
        c, {tr("KEYS"), tr("FIRMWARE"), tr("GAMES"), tr("IN USE"), tr("ACCESS")}, layout::kDetailLeft, (layout::kDetailLeft + 200.0f),
        th().size_small, 1.0f);
    // A line whose value is in the warning colour carries the warning mark too.
    const auto line = [&](float top, const char *label, const std::string &value, Color color)
    {
        text(c, label, layout::kDetailLeft, baseline(top, 30.0f, th().size_small), th().size_small, th().label,
             Align::left, 1.0f);
        notice(c, value, column, baseline(top, 30.0f, th().size_small), th().size_small, color,
               layout::kDetailRight - column, color.r == th().warning.r && color.g == th().warning.g);
    };
    const auto state = [](bool ready) { return ready ? th().accent_pale : th().warning; };
    line(378.0f, tr("KEYS"), folder_info_.keys ? tr("prod.keys found") : tr("prod.keys missing"),
         state(folder_info_.keys));
    line(434.0f, tr("FIRMWARE"),
         folder_info_.firmware < 0 ? tr("No firmware folder") :
                                     counted(folder_info_.firmware, tr("{0} NCA file"), tr("{0} NCA files")),
         state(folder_info_.firmware > 0));
    line(490.0f, tr("GAMES"),
         folder_info_.games < 0 ? tr("No roms folder") : counted(folder_info_.games, tr("{0} game"), tr("{0} games")),
         state(folder_info_.games > 0));
    list.rounded_rect({layout::kDetailLeft, 554.0f, layout::kDetailWidth, 1.0f}, 0.0f, th().rule);
    const std::string in_use_folder = services_.files_folder();
    const std::string saved = services_.saved_files_folder();
    line(578.0f, tr("IN USE"),
         !saved.empty() && saved != in_use_folder ? fill(tr("Next launch: {0}"), {short_path(saved, 32)}) :
                                                    short_path(in_use_folder, 40),
         th().value);
    const int access = services_.filesystem_access();
    line(634.0f, tr("ACCESS"),
         access == 0 ? tr("Full filesystem") :
                       fill(tr("Limited (code {0}): app folder only"), {std::to_string(access)}),
         state(access == 0));
    list.rounded_rect({layout::kDetailLeft, 698.0f, layout::kDetailWidth, 1.0f}, 0.0f, th().rule);
    notice_block(c,
                 message_.empty() ?
                     tr("Keep keys, firmware and roms folders together. TRIANGLE uses the folder shown.") :
                     message_,
                 layout::kDetailLeft, baseline(722.0f, 36.0f, th().size_text), th().size_text, 36.0f,
                 message_.empty() ? th().copy :
                 message_warning_ ? th().warning : th().accent_pale,
                 layout::kDetailWidth, 3, !message_.empty() && message_warning_);

    draw_footer(c, kFilesHints, 6);
}

// Game files in the painted looks: the folders on the list's coat, what the folder shown holds beside them.
void Launcher::draw_files_painted(Canvas &c)
{
    gfx::DrawList &list = c.list;
    const page::Choice &choice = files_choice_;
    const page::Places at = page::places();
    const int count = static_cast<int>(browse_entries_.size());
    const float right = page::detail_right(), room = right - page::detail_x();
    const bool ribbon = surfaces() == Surfaces::ribbon;
    page::corner_splash(c, 1.0f);
    page::header(c, tr("Choose the folder that holds your keys, firmware and games"), tr("Game files"));
    page::list_page(c, files_, choice, count, page::kHeading);
    if (count > 0)
        page::list_choice(c, choice, [&](int row) { return at.first + static_cast<float>(row) * at.pitch - files_.scroll(); }, at.first,
                          at.first + 5.0f * at.pitch, page::kHeading);
    list.push_opacity(page::list_words(c));
    if (count == 0)
        page::no_rows(c, tr("No folders here."));
    else
        page::rows(c, files_, [&](int row, float y) {
            const std::string &entry = browse_entries_[static_cast<std::size_t>(row)];
            const bool up = entry == "..";
            const float on = choice.on(row), inked = choice.ink(row) * page::list_words(c);
            {
                const OnMark ink(inked);
                draw_folder(c, page::cover_x() - 20.0f, y, up ? th().accent_pale : th().folder, up);
            }
            page::row_words(c, up ? std::string{tr("Parent folder")} : entry, up ? tr("UP") : tr("OPEN"), y, on, inked, th().copy);
        });
    page::words(c, fill(tr("{0} of {1}"), {std::to_string(count > 0 ? files_.selected + 1 : 0), std::to_string(count)}), page::row_right(), at.count,
                24.0f, th().copy, 0.0f, 0.0f, Align::right);
    list.pop_opacity();

    // ---- what the folder shown holds ----
    const OnGround beside(Lies::side);
    list.push_opacity(page::detail_words(c));
    const float line = files_title_.draw(c, browse_dir_, true);
    page::words(c, tr("THIS FOLDER"), files_title_.x(true), line, 24.0f, ribbon ? marks().ink : th().value, 0.2f, files_title_.room(true));
    float y = ribbon ? 508.0f : 408.0f;
    const auto fact = [&](const char *label, const std::string &value, bool ready) {
        page::fact(c, label, value, y, ready ? th().title : th().warning);
        y += page::fact_pitch();
    };
    fact(tr("KEYS"), folder_info_.keys ? tr("prod.keys found") : tr("prod.keys missing"), folder_info_.keys);
    fact(tr("FIRMWARE"), folder_info_.firmware < 0 ? tr("No firmware folder") :
                                                     counted(folder_info_.firmware, tr("{0} NCA file"), tr("{0} NCA files")),
         folder_info_.firmware > 0);
    fact(tr("GAMES"), folder_info_.games < 0 ? tr("No roms folder") : counted(folder_info_.games, tr("{0} game"), tr("{0} games")),
         folder_info_.games > 0);
    const std::string in_use_folder = services_.files_folder(), saved = services_.saved_files_folder();
    fact(tr("IN USE"), !saved.empty() && saved != in_use_folder ? fill(tr("Next launch: {0}"), {short_path(saved, 32)}) : short_path(in_use_folder, 40),
         true);
    const int access = services_.filesystem_access();
    fact(tr("ACCESS"), access == 0 ? std::string{tr("Full filesystem")} :
                                     fill(tr("Limited (code {0}): app folder only"), {std::to_string(access)}), access == 0);
    y += 26.0f;
    notice_block(c, message_.empty() ? tr("Keep keys, firmware and roms folders together. TRIANGLE uses the folder shown.") : message_,
                 page::detail_x(), y, 26.0f, 36.0f, message_.empty() ? th().copy : message_warning_ ? th().warning : th().accent_pale, room, 3,
                 !message_.empty() && message_warning_);
    list.pop_opacity();
    draw_footer(c, kFilesHints, 6);
}

// ---------------------------------------------------------------- language

void Launcher::enter_language()
{
    language_.visible = painted() ? page::kRows : 5;
    language_.pitch = painted() ? page::places().pitch : 96.0f;
    language_.reset(static_cast<int>(services_.language_labels().size()), prefs_.language);
    message_.clear();
}

void Launcher::press_language(Key key)
{
    switch (key)
    {
    case Key::circle:
        open(Screen::settings, false);
        // The home screen names the language the last game will use, and so does the Library.
        read_home();
        name_home_games();
        finish_scan(false);
        start_scan();
        return;
    case Key::up:
    case Key::down:
        if (language_.move(key == Key::down ? 1 : -1))
        {
            message_.clear();
            cue(Cue::focus);
        }
        return;
    case Key::l1:
    case Key::r1:
        if (language_.page(key == Key::r1 ? 1 : -1))
        {
            message_.clear();
            cue(Cue::page);
        }
        return;
    case Key::cross:
    {
        const int before = prefs_.language;
        prefs_.language = language_.selected;
        const bool saved = services_.set_preferences(prefs_);
        if (!saved)
            prefs_.language = before;
        say(saved ? tr("Saved. Applies when a game starts.") : tr("Could not save. Please try again."),
            !saved);
        cue(saved ? Cue::saved : Cue::error);
        return;
    }
    default:
        return;
    }
}

void Launcher::draw_language(Canvas &c)
{
    if (painted())
        return draw_language_painted(c);
    gfx::DrawList &list = c.list;
    const auto &labels = services_.language_labels();
    const int count = static_cast<int>(labels.size());
    draw_frame(c, tr("Language"), tr("Choose the language games use"));

    glass(c, kListPanel, 26.0f, th().panel.with_alpha(0.80f), th().panel_edge.with_alpha(0.55f));
    text(c, tr("LANGUAGES"), layout::kListLeft, baseline(218.0f, 28.0f, th().size_small), th().size_small,
         th().label, Align::left, 1.0f);
    list.push_clip({kWindow.x - 24.0f, kWindow.y - 6.0f, kWindow.w + 48.0f, kWindow.h + 12.0f});
    const auto row_rect = [&](int row) -> Rect
    {
        return {kWindow.x, kWindow.y + static_cast<float>(row) * language_.pitch - language_.scroll(),
                kWindow.w, kRowHeight};
    };
    for (int row = language_.first_row(); row <= language_.last_row(); ++row)
    {
        list.push_opacity(language_.row_alpha(row, kRowHeight));
        plate_rest(c, list_plate(), row_rect(row));
        list.pop_opacity();
    }
    plate_focus(c, list_plate(),
                {kWindow.x, kWindow.y + language_.cursor() - language_.scroll(), kWindow.w,
                 kRowHeight},
                1.0f);
    for (int row = language_.first_row(); row <= language_.last_row(); ++row)
    {
        const Rect r = row_rect(row);
        list.push_opacity(language_.row_alpha(row, kRowHeight));
        // The language in use carries a lime tag; its name has the room the tag leaves.
        const float width = text_width(c, tr("IN USE"), th().size_small, 1.0f) + 32.0f;
        const float right = r.w - layout::kRowPad;
        text_shrink(c, labels[static_cast<std::size_t>(row)], r.x + layout::kRowPad,
                    baseline(r.y, kRowHeight, th().size_text), th().size_text, th().row_name,
                    row == prefs_.language ? right - layout::kRowPad - width - layout::kLabelGap :
                                             right - layout::kRowPad);
        if (row == prefs_.language)
        {
            // The tag is as tall as its letters need.
            const float tall = std::max(32.0f, text_size(th().size_small) + 12.0f);
            const Rect tag{r.x + right - width, r.y + (kRowHeight - tall) * 0.5f, width, tall};
            list.bordered_rect(tag, tall * 0.5f, th().accent.with_alpha(0.16f), 1.0f,
                               th().accent.with_alpha(0.55f));
            text(c, tr("IN USE"), tag.x + tag.w * 0.5f, baseline(tag.y, tall, th().size_small),
                 th().size_small, th().label, Align::center, 1.0f);
        }
        list.pop_opacity();
    }
    list.pop_clip();
    scrollbar(c, language_, kListPanel.x + kListPanel.w - 20.0f, kWindow.y, kWindow.h);
    text(c, list_position(language_.selected + 1, count), kWindow.x + kWindow.w, baseline(844.0f, 28.0f, th().size_small), th().size_small,
         th().accent_pale, Align::right);

    glass(c, kDetailPanel, 26.0f, th().panel.with_alpha(0.80f),
          th().panel_edge.with_alpha(0.55f));
    text(c, tr("SELECTED"), layout::kDetailLeft, baseline(218.0f, 28.0f, th().size_small), th().size_small,
         th().label, Align::left, 1.0f);
    const auto label_at = [&](int index) -> std::string
    {
        return index >= 0 && index < count ? labels[static_cast<std::size_t>(index)] : std::string{};
    };
    text_shrink(c, label_at(language_.selected), layout::kDetailLeft, baseline(250.0f, 42.0f, th().size_heading),
                th().size_heading, th().title, layout::kDetailWidth);
    const float column =
        value_column(c, {tr("REGION"), tr("IN USE")}, layout::kDetailLeft, (layout::kDetailLeft + 200.0f), th().size_small, 1.0f);
    const auto line = [&](float top, const char *label, const std::string &value, Color color)
    {
        text(c, label, layout::kDetailLeft, baseline(top, 30.0f, th().size_small), th().size_small, th().label,
             Align::left, 1.0f);
        text_shrink(c, value, column, baseline(top, 30.0f, th().size_small), th().size_small, color,
                    layout::kDetailRight - column);
    };
    line(378.0f, tr("REGION"), services_.language_region(language_.selected), th().accent_pale);
    line(434.0f, tr("IN USE"), label_at(prefs_.language), th().value);
    list.rounded_rect({layout::kDetailLeft, 554.0f, layout::kDetailWidth, 1.0f}, 0.0f, th().rule);
    text_block(c,
               tr("Games use this language when they offer it, and their own default otherwise. It "
               "applies when a game starts."),
               layout::kDetailLeft, baseline(578.0f, 34.0f, 22.0f), 22.0f, 34.0f, th().copy, layout::kDetailWidth, 3,
               kShrink);
    if (!message_.empty())
        notice_block(c, message_, layout::kDetailLeft, baseline(722.0f, 34.0f, 22.0f), 22.0f, 34.0f,
                     message_warning_ ? th().warning : th().accent_pale, layout::kDetailWidth, 2,
                     message_warning_);

    draw_footer(c, kLanguageHints, 4);
}

// Language in the painted looks.
void Launcher::draw_language_painted(Canvas &c)
{
    gfx::DrawList &list = c.list;
    const page::Choice &choice = language_choice_;
    const page::Places at = page::places();
    const auto &labels = services_.language_labels();
    const int count = static_cast<int>(labels.size());
    const float right = page::detail_right(), room = right - page::detail_x();
    const bool ribbon = surfaces() == Surfaces::ribbon;
    const auto label_at = [&](int index) -> std::string {
        return index >= 0 && index < count ? labels[static_cast<std::size_t>(index)] : std::string{};
    };
    page::corner_splash(c, 1.0f);
    page::header(c, tr("Choose the language games use"), tr("Language"));
    page::list_page(c, language_, choice, count, page::kHeading);
    page::list_choice(c, choice, [&](int row) { return at.first + static_cast<float>(row) * at.pitch - language_.scroll(); }, at.first,
                      at.first + 5.0f * at.pitch, page::kHeading);
    list.push_opacity(page::list_words(c));
    page::rows(c, language_, [&](int row, float y) {
        page::row_words(c, labels[static_cast<std::size_t>(row)], row == prefs_.language ? tr("IN USE") : "", y, choice.on(row),
                        choice.ink(row) * page::list_words(c), th().accent_pale, page::words_x());
    });
    page::words(c, fill(tr("{0} of {1}"), {std::to_string(language_.selected + 1), std::to_string(count)}), page::row_right(), at.count, 24.0f,
                th().copy, 0.0f, 0.0f, Align::right);
    list.pop_opacity();

    const OnGround beside(Lies::side);
    list.push_opacity(page::detail_words(c) * tween::clamp01(choice.detail.value));
    const float line = language_title_.draw(c, label_at(language_.selected), true);
    page::words(c, services_.language_region(language_.selected), language_title_.x(true), line, 26.0f, ribbon ? marks().ink : th().value, 0.2f,
                language_title_.room(true));
    float y = ribbon ? 512.0f : 420.0f;
    page::fact(c, tr("IN USE"), label_at(prefs_.language), y, th().title);
    y += 72.0f;
    y = page::paragraph(c,
                        tr("Games use this language when they offer it, and their own default otherwise. It "
                           "applies when a game starts."),
                        page::detail_x(), y, 28.0f, 40.0f, th().title, room, 4);
    if (!message_.empty())
        notice_block(c, message_, page::detail_x(), y + 28.0f, 26.0f, 36.0f, message_warning_ ? th().warning : th().accent_pale, room, 2,
                     message_warning_);
    list.pop_opacity();
    draw_footer(c, kLanguageHints, 4);
}

// ---------------------------------------------------------------- about

namespace
{

// Everyone whose code, music, sounds or pictures are in the app: the projects it is built on in Credits' first
// panel, the others in the panel beside it, a group after another. A new one is a new line here (with the sources in ui/music/CREDITS.md, ui/sounds/CREDITS.md or
// sce_sys/art/CREDITS.md). The paintings under Art are the app backgrounds (tokens.hpp). Under the
// music, what the player can download from others: cheats and mods.
struct Artist
{
    int group; // of kCreditsGroups
    const char *name; // (a proper name: never translated)
    const char *work;    // TR() marked: what is theirs here
    const char *licence; // and under what, from where
};
constexpr const char *kCreditsGroups[] = {TR("Music"), TR("Sounds"), TR("Art"), TR("Mods and cheats")};
constexpr Artist kBuiltOn[] = {
    {0, "Eden", TR("The emulator at its core, itself based on yuzu"), "GPL-3.0, github.com/eden-emulator"},
    {0, "EglantinePS5", TR("The PS5 port this app grew from, by heydemoura"), "GPL-3.0, github.com/heydemoura/EglantinePS5"},
    {0, "Lichii", TR("The Switch 2 core and the direct renderer"), "GPL-3.0, lichii.zortos.me"},
    {0, "Eglantine", TR("The Switch 2 fork of Eden, by Djihads80"), "GPL-3.0, github.com/Djihads80/Eglantine"},
    {0, "PS5_Lichii and PS5 Mesa", TR("Memory, frame generation and the graphics driver on the PS5, by mihawk"),
     "codeberg.org/mihawk, github.com/mihawk-99"},
    {0, "ProsperoEden", TR("The PS5 port EglantinePS5 is based on, by BlackBearReloaded"),
     "GPL-3.0, github.com/Swordpdf/ProsperoEden"},
    {0, "Banana Native and nxnative", TR("The base of the direct renderer, by hugorosario and seedds"), "MIT, github.com"},
    {0, "TrophyNX and HomeNX-Legacy", TR("Achievement lists, by Imp3r1us and ad3333m"), "GPL"},
};
// About names the first of them as what the app is built on, and thanks the next three.
constexpr int kAboutThanks = 3;
constexpr Artist kArtists[] = {
    {0, "Chris Zabriskie", TR("Cylinder Two and Cylinder Four, edited"), "CC BY 4.0, chriszabriskie.com"},
    {0, "Lovely_YT", TR("Hi-Tech Smile, edited"), "CC BY 4.0, opengameart.org"},
    {0, "HoliznaCC0", TR("Happy Dance"), "CC0"},
    {0, "congusbongus", TR("Rhythm Garden"), "CC0"},
    {0, "Memoraphile", TR("Up in the Sky"), "CC0"},
    {1, "Kenney", TR("Classic interface sounds"), "CC0, kenney.nl"},
    {1, "loganzsound", TR("Retro sounds: a rotary selector"), "CC0, freesound.org"},
    {1, "Nekkowe", TR("Retro sounds: tape deck buttons"), "CC0, freesound.org"},
    {1, "OneKellyOrdered", TR("Retro sounds: a cassette player"), "CC0, freesound.org"},
    {1, "DanielHren", TR("Retro sounds: a game console's mechanics"), "CC0, freesound.org"},
    {1, "kyles", TR("Retro sounds: a reel-to-reel tape machine"), "CC0, freesound.org"},
    {2, "David Revoy", TR("The app's backgrounds, cropped and blurred"), "CC BY 4.0, davidrevoy.com"},
    {2, "SteamGridDB", TR("Art of your games on Home, by its community"), "steamgriddb.com"},
    {2, "iiDB", TR("Art of your games on Home, by its community"), "iidb.iisu.network"},
    {3, "switch-cheats-db", TR("Where games keep some values, for the achievements"), "github.com/HamletDuFromage/switch-cheats-db"},
    {3, "GameBanana", TR("Mods, by their authors"), "gamebanana.com"},
    {3, "Nexus Mods", TR("Mods, by their authors"), "nexusmods.com"},
};

constexpr float kCreditsHead = 92.0f; // the first panel's name, above what scrolls
constexpr float kCreditsStep = 160.0f; // a press of Up or Down

} // namespace

void Launcher::press_about(Key key)
{
    if (key == Key::circle || key == Key::up)
        to_page_bar(key);
}

void Launcher::press_credits(Key key)
{
    if (float &at = credits_scroll_[credits_side_]; key == Key::circle || (key == Key::up && at <= 0.0f))
        to_page_bar(key);
    else if (key == Key::up || key == Key::down)
    {
        const float next = std::clamp(at + (key == Key::down ? kCreditsStep : -kCreditsStep), 0.0f, credits_reach_[credits_side_]);
        if (next != std::exchange(at, next))
            cue(audio::Cue::focus);
    }
    else if (const int side = key == Key::right ? 1 : 0; (key == Key::left || key == Key::right) && side != credits_side_ && credits_reach_[side] > 0.0f)
    {
        credits_side_ = side;
        cue(audio::Cue::focus);
    }
}

void Launcher::draw_credits(Canvas &c)
{
    gfx::DrawList &list = c.list;
    for (int side = 0; side < 2; ++side)
        credits_shown_[side] += (credits_scroll_[side] - credits_shown_[side]) * (motion() <= 0.0f ? 1.0f : 0.25f);
    const float name_pitch = std::max(34.0f, text_size(th().size_text) * 1.3f);
    const float line_pitch = std::max(28.0f, text_size(th().size_small) * 1.35f);
    // The Library's two panels: the projects under their name, larger than the other groups'; beside them the rest.
    const bool paint = painted();
    const Rect built = layout::kListPane, others = layout::kDetailPane;
    if (paint)
    {
        page::list_coat(c);
        page::details_coat(c);
    }
    else
        for (const Rect &panel : {built, others})
            glass(c, panel, 26.0f, th().panel.with_alpha(0.80f), th().panel_edge.with_alpha(0.55f));
    float left = 0.0f, width = 0.0f, y = 0.0f;
    Rect window{};
    const auto line = [&](const std::string &value, float size, const Color &color, float pitch) {
        const int lines = c.fonts.font == nullptr ?
                              1 :
                              std::clamp(static_cast<int>(c.fonts.font->wrap(value, text_size(size), width).size()), 1, 2);
        const float tall = pitch * static_cast<float>(lines);
        if (y + tall > window.y && y < window.y + window.h)
        {
            // (On paint what the panel's end cuts fades out, as the last row of a list.)
            list.push_opacity(paint ? page::inside_share({left, y, width, tall}, window) : 1.0f);
            text_block(c, value, left, baseline(y, pitch, size), size, pitch, color, width, 2, kShrink);
            list.pop_opacity();
        }
        y += tall;
    };
    const auto entry = [&](const Artist &artist, bool first) {
        if (!first)
        {
            if (!paint)
                list.rounded_rect({left, y + 6.0f, width, 1.0f}, 0.0f, th().rule);
            y += paint ? 24.0f : 14.0f;
        }
        line(artist.name, th().size_text, th().title, name_pitch);
        line(tr(artist.work), th().size_small, th().body, line_pitch);
        line(artist.licence, th().size_small, th().meta, line_pitch);
    };
    const auto begin = [&](float from, float right, float top, float bottom) {
        left = from;
        width = right - from;
        window = {from, top, right - from, bottom - top};
        list.push_clip({from - 8.0f, top, right - from + 16.0f, bottom - top});
    };
    // How far a panel can go, where it is (its bar: bright for the one Up and Down move), and whether there is more below.
    const auto end = [&](float start, int side) {
        list.pop_clip();
        const float reach = credits_reach_[side] = std::max(0.0f, y - start - window.h);
        credits_scroll_[side] = std::min(credits_scroll_[side], reach);
        if (reach <= 0.0f)
            return;
        const bool here = side == credits_side_ && !page_bar_focus_;
        const float wide = here ? 8.0f : 4.0f, tall = std::max(60.0f, window.h * window.h / (window.h + reach));
        const float x = window.x + window.w + 20.0f - wide * 0.5f, top = window.y + (window.h - tall) * std::min(1.0f, credits_shown_[side] / reach);
        list.rounded_rect({x, window.y, wide, window.h}, wide * 0.5f, th().scroll_track);
        list.rounded_rect({x, top, wide, tall}, wide * 0.5f, !here ? th().scroll_thumb : paint ? marks().mark : th().accent);
        draw_more(c, credits_shown_[side] < reach - 4.0f, window.x + window.w * 0.5f, window.y + window.h);
    };

    // ---- what it is built on ----
    const float built_left = paint ? page::words_x() : built.x + layout::kPad;
    const float built_right = paint ? page::row_right() : built.x + built.w - layout::kPad;
    if (paint)
        page::words(c, tr("Built on"), built_left, built.y + 76.0f, 56.0f, th().title, 1.6f, built_right - built_left);
    else
        text_shrink(c, tr("Built on"), built_left, baseline(built.y + 24.0f, 54.0f, th().size_lead), th().size_lead, th().title,
                    built_right - built_left);
    begin(built_left, built_right, built.y + kCreditsHead + (paint ? 16.0f : 0.0f), built.y + built.h - kMoreLine);
    float start = window.y - std::min(credits_shown_[0], credits_reach_[0]);
    y = start;
    for (const Artist &project : kBuiltOn)
        entry(project, &project == kBuiltOn);
    y += 28.0f;
    line(tr("Everyone else is listed in THIRD_PARTY_NOTICES.md, beside the source code."), th().size_small, th().label, line_pitch);
    end(start, 0);

    // ---- music, sounds, art, and what the player can download ----
    const OnGround beside(Lies::side);
    begin(paint ? page::detail_x() : others.x + layout::kPad, paint ? page::detail_right() : others.x + others.w - layout::kPad,
          others.y + tok::kSpace4, others.y + others.h - kMoreLine);
    start = window.y - std::min(credits_shown_[1], credits_reach_[1]);
    y = start;
    for (int group = 0; group < static_cast<int>(std::size(kCreditsGroups)); ++group)
    {
        if (group > 0)
            y += 40.0f;
        if (paint)
            line(tr(kCreditsGroups[group]), th().size_heading, th().title, 60.0f);
        else
            line(tr(kCreditsGroups[group]), th().size_small, th().label, line_pitch);
        y += 8.0f;
        bool first = true;
        for (const Artist &artist : kArtists)
        {
            if (artist.group != group)
                continue;
            entry(artist, first);
            first = false;
        }
        if (group != 2)
            continue;
        // The paintings themselves, side by side, each under its name.
        const float gap = tok::kSpace4, each = static_cast<float>(tok::kBackgrounds.size());
        const float wide = (width - gap * (each - 1.0f)) / each, tall = wide * 9.0f / 16.0f;
        y += 20.0f;
        for (std::size_t i = 0; i < tok::kBackgrounds.size(); ++i)
        {
            const float x = left + static_cast<float>(i) * (wide + gap);
            list.push_opacity(paint ? page::inside_share({x, y, wide, tall + line_pitch}, window) : 1.0f);
            if (const std::uint32_t texture = textures_.background_card(tok::kBackgrounds[i].id); texture != 0)
                list.rounded_image(texture, {x, y, wide, tall}, {0.0f, 0.0f, 1.0f, 1.0f}, 10.0f, Color{1.0f, 1.0f, 1.0f, 1.0f});
            text_shrink(c, tr(tok::kBackgrounds[i].name), x, baseline(y + tall + 4.0f, line_pitch, th().size_small), th().size_small,
                        th().body, wide);
            list.pop_opacity();
        }
        y += tall + line_pitch + 4.0f;
    }
    end(start, 1);

    std::vector<Hint> hints;
    if (!page_bar_focus_ && credits_reach_[credits_side_] > 0.0f)
        hints.push_back({Pad::updown, TR("Browse")});
    if (!page_bar_focus_ && credits_reach_[1 - credits_side_] > 0.0f)
        hints.push_back({Pad::leftright, TR("Other side")});
    hints.push_back({Pad::circle, TR("Back")});
    draw_footer(c, hints.data(), static_cast<int>(hints.size()));
}

// The app's logo and its name, the logo `size` high and its middle at `cy`.
void Launcher::draw_logo(Canvas &c, float x, float cy, float size, float width)
{
    if (textures_.brand() != 0)
    {
        c.list.rounded_image(textures_.brand(), {x, cy - size * 0.5f, size, size}, {0.0f, 0.0f, 1.0f, 1.0f}, size * 0.22f,
                             Color{1.0f, 1.0f, 1.0f, 1.0f});
        x += size + 20.0f;
        width -= size + 20.0f;
    }
    text_shrink(c, EDEN_APP_NAME, x, baseline(cy - size * 0.5f, size, th().size_display), th().size_display, th().title, width);
}

void Launcher::draw_about(Canvas &c)
{
    static constexpr Hint kHints[] = {{Pad::circle, TR("Back")}};
    if (painted())
    {
        draw_about_painted(c);
        draw_footer(c, kHints, 1);
        return;
    }
    gfx::DrawList &list = c.list;
    // The page's name is in the page bar (launcher.cpp).

    glass(c, kAboutLeft, 26.0f, th().panel.with_alpha(0.80f), th().panel_edge.with_alpha(0.55f));
    draw_logo(c, kAboutLeftIn, 254.0f, 72.0f, kAboutWidth - text_width(c, version_, th().size_small) - 24.0f);
    text(c, version_, kAboutLeft.x + kAboutLeft.w - layout::kPad, baseline(234.0f, 40.0f, th().size_small), th().size_small,
         th().accent_pale, Align::right);
    list.rounded_rect({kAboutLeftIn, 318.0f, kAboutWidth, 1.0f}, 0.0f, th().rule);
    // What it is built on, and the people to thank: a name, and beside or under it what is theirs.
    const float pitch = std::max(34.0f, text_size(th().size_text) * 1.36f);
    float y = 340.0f, beside = 0.0f; // where what is theirs begins: beside the longest name
    for (int i = 0; i <= kAboutThanks; ++i)
        beside = std::max(beside, text_width(c, kBuiltOn[i].name, th().size_text) + 26.0f);
    const auto thanks = [&](const Artist &project) {
        text(c, project.name, kAboutLeftIn, baseline(y, pitch, th().size_text), th().size_text, th().title);
        text_shrink(c, tr(project.work), kAboutLeftIn + beside, baseline(y, pitch, th().size_text), th().size_text, th().body,
                    kAboutWidth - beside);
        y += pitch + 12.0f;
    };
    text(c, tr("BUILT ON"), kAboutLeftIn, baseline(y, 28.0f, th().size_small), th().size_small, th().label, Align::left, 1.0f);
    y += 40.0f;
    thanks(kBuiltOn[0]);
    y += 16.0f;
    text(c, tr("THANKS"), kAboutLeftIn, baseline(y, 28.0f, th().size_small), th().size_small, th().label, Align::left, 1.0f);
    y += 40.0f;
    for (int i = 1; i <= kAboutThanks; ++i)
        thanks(kBuiltOn[i]);
    list.rounded_rect({kAboutLeftIn, y + 14.0f, kAboutWidth, 1.0f}, 0.0f, th().rule);
    text_block(c,
               tr("Thanks to the whole PS5 homebrew community and to every developer whose drivers, "
               "tools and libraries make " EDEN_APP_NAME " possible."),
               kAboutLeftIn, baseline(y + 36.0f, 36.0f, th().size_text), th().size_text, 36.0f, th().body,
               kAboutWidth, 3, kShrink);

    glass(c, kAboutRight, 26.0f, th().panel.with_alpha(0.80f),
          th().panel_edge.with_alpha(0.55f));
    text(c, tr("GETTING STARTED"), kAboutRightIn, baseline(218.0f, 28.0f, th().size_small), th().size_small,
         th().label, Align::left, 1.0f);
    text_shrink(c, tr("Supply your own files"), kAboutRightIn, baseline(262.0f, 54.0f, th().size_lead),
                th().size_lead, th().title, kAboutWidth);
    const std::string folder = services_.files_folder();
    const float column = value_column(
        c, {tr("KEYS"), tr("FIRMWARE"), tr("GAMES"), tr("UPDATES, DLC"), tr("MODS")}, kAboutRightIn,
        (kAboutRightIn + 216.0f), th().size_small);
    const auto line = [&](float top, const char *label, const std::string &value)
    {
        text(c, label, kAboutRightIn, baseline(top, 30.0f, th().size_small), th().size_small, th().meta);
        text_shrink(c, value, column, baseline(top, 34.0f, th().size_text), th().size_text,
                    th().value, (kAboutRight.x + kAboutRight.w - layout::kPad) - column);
    };
    // Five lines above the rule. A game's own mods folder is named after its ID: its settings in
    // the Library show it (and create it).
    line(384.0f, tr("KEYS"), short_path(folder + "/keys/prod.keys", 36));
    line(450.0f, tr("FIRMWARE"), short_path(folder + "/firmware/*.nca", 36));
    line(516.0f, tr("GAMES"), fill(tr("{0}/ (NSP or XCI)"), {short_path(folder + "/roms", 36)}));
    line(582.0f, tr("UPDATES, DLC"), fill(tr("{0}/ (NSP or XCI)"), {short_path(folder + "/updates", 36)}));
    line(648.0f, tr("MODS"), fill(tr("{0}/ (one folder per game ID)"), {short_path(folder + "/mods", 36)}));
    list.rounded_rect({kAboutRightIn, 712.0f, kAboutWidth, 1.0f}, 0.0f, th().rule);
    text_block(c,
               tr("Copy the unpacked firmware files (.nca) into the firmware folder shown above, then restart the app."),
               kAboutRightIn, baseline(740.0f, 36.0f, th().size_text), th().size_text, 36.0f,
               th().meta, kAboutWidth, 3, kShrink);

    draw_footer(c, kHints, 1);
}

// About in the painted looks: who made it on the list's coat, how to start beside it.
void Launcher::draw_about_painted(Canvas &c)
{
    using page::paragraph;
    gfx::DrawList &list = c.list;
    page::list_coat(c);
    page::details_coat(c);
    const float left = page::words_x(), room = page::row_right() - left;
    list.push_opacity(page::list_words(c));
    draw_logo(c, left, 266.0f, 72.0f, room - text_width(c, version_, 24.0f) - 24.0f);
    page::words(c, version_, page::row_right(), 276.0f, 24.0f, th().accent_pale, 0.3f, room, Align::right);
    float y = 358.0f;
    const auto thanks = [&](const Artist &project) {
        page::words(c, project.name, left, y, 28.0f, th().title, 0.6f, room);
        y = paragraph(c, tr(project.work), left, y + 32.0f, 24.0f, 30.0f, th().value, room, 2) + 10.0f;
    };
    page::words(c, tr("BUILT ON"), left, y, 24.0f, th().copy, 0.4f, room);
    y += 42.0f;
    thanks(kBuiltOn[0]);
    y += 12.0f;
    page::words(c, tr("THANKS"), left, y, 24.0f, th().copy, 0.4f, room);
    y += 42.0f;
    for (int i = 1; i <= kAboutThanks; ++i)
        thanks(kBuiltOn[i]);
    // (As far as the coat goes: larger text leaves it out.)
    if (const int lines = std::min(4, static_cast<int>((908.0f - y - 14.0f) / 32.0f)); lines >= 3)
        paragraph(c,
              tr("Thanks to the whole PS5 homebrew community and to every developer whose drivers, "
                 "tools and libraries make " EDEN_APP_NAME " possible."),
              left, y + 14.0f, 24.0f, 32.0f, th().title, room, lines);
    list.pop_opacity();

    const OnGround beside(Lies::side);
    list.push_opacity(page::detail_words(c));
    const float x = page::detail_x(), right = page::detail_right();
    page::words(c, tr("Supply your own files"), x, 288.0f, 56.0f, th().title, 1.8f, right - x);
    page::words(c, tr("GETTING STARTED"), x, 336.0f, 24.0f, th().value, 0.3f, right - x);
    const std::string folder = services_.files_folder();
    y = 420.0f;
    const auto line = [&](const char *label, const std::string &value) {
        page::fact(c, label, value, y, th().title);
        y += 58.0f;
    };
    line(tr("KEYS"), short_path(folder + "/keys/prod.keys", 36));
    line(tr("FIRMWARE"), short_path(folder + "/firmware/*.nca", 36));
    line(tr("GAMES"), fill(tr("{0}/ (NSP or XCI)"), {short_path(folder + "/roms", 36)}));
    line(tr("UPDATES, DLC"), fill(tr("{0}/ (NSP or XCI)"), {short_path(folder + "/updates", 36)}));
    line(tr("MODS"), fill(tr("{0}/ (one folder per game ID)"), {short_path(folder + "/mods", 36)}));
    paragraph(c,
              tr("Copy the unpacked firmware files (.nca) into the firmware folder shown above, then restart the app."),
              x, y + 40.0f, 26.0f, 36.0f, th().copy, right - x, 4);
    list.pop_opacity();
}

} // namespace pe::ui
