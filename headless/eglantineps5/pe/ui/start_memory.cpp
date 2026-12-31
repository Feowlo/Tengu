// EglantinePS5 - Launcher: too little memory for a game. The app looked before starting it, gave back what it
// held itself and is still short (headless/start_memory.h): what the player can do about it, and "Start anyway".
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include <cstdio>
#include <string>

#include "../../../app_name.h"

namespace pe::ui
{

using audio::Cue;

namespace
{

// "10.9": GB as the console counts them, rounded down so that what is free never reads as what is needed.
std::string gigabytes(long mib)
{
    char text[24];
    std::snprintf(text, sizeof(text), "%ld.%ld", mib / 1024, mib % 1024 * 10 / 1024);
    return text;
}

} // namespace

void Launcher::ask_start_memory(const std::string &file, long free_mib, long wanted_mib)
{
    setup_waiting_ = false; // (as for a tile's versions: the setup guide waits for the next normal start)
    short_file_ = file;
    title_and_cover(file, short_title_, short_cover_);
    short_free_ = free_mib;
    short_wanted_ = wanted_mib;
    short_rows_.visible = 3;
    short_rows_.pitch = 112.0f;
    short_rows_.wrap = false;
    short_rows_.reset(2, 1); // Back is in focus: a game that starts by a second press of Cross was not a choice
    modal_ = modal_shown_ = Modal::start_memory;
    message_.clear();
    cue(Cue::notify);
}

bool Launcher::started_short_of_memory() const
{
    return started_short_ && !selected_game_.empty() && selected_game_ == services_.game_path(short_file_);
}

void Launcher::press_start_memory(Key key)
{
    switch (key)
    {
    case Key::up:
    case Key::down:
        if (short_rows_.move(key == Key::down ? 1 : -1))
            cue(Cue::focus);
        return;
    case Key::cross:
        if (short_rows_.selected == 0)
        {
            cue(Cue::select);
            modal_ = Modal::none;
            started_short_ = true;
            start_game(short_file_, short_title_, short_cover_);
            return;
        }
        [[fallthrough]];
    case Key::circle:
        cue(Cue::back);
        close_modal();
        return;
    default:
        return;
    }
}

void Launcher::draw_start_memory(Canvas &c, float open)
{
    const std::string text = fill(tr("{0} GB of memory is free and this game needs about {1} GB: it could stutter or stop. Close other apps, "
                                     "then close " EDEN_APP_NAME " and open it again. If this comes back, restart the console."),
                                  {gigabytes(short_free_), gigabytes(short_wanted_)});
    DialogRow rows[2];
    rows[0].title = tr("Start anyway");
    rows[0].detail = tr("Save often.");
    rows[1].title = tr("Back");
    rows[1].detail = tr("The game won't start.");
    static constexpr Hint kHints[] = {{Pad::updown, TR("Select")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
    DialogContent content;
    content.title = tr("Not enough free memory");
    content.subtitle = short_title_;
    content.text = text;
    content.text_warning = true;
    content.rows = rows;
    content.hints = kHints;
    tall_.draw(c, content, short_rows_.selected, open);
}

} // namespace pe::ui
