// Tengu - Launcher: what was changed needs the app to start again. One dialog: "Restart now" closes the app and opens
// it again by itself (headless/fresh_start_run.h), "Later" leaves everything as it is until it is opened next.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include <array>
#include <optional>

#include "../../../app_name.h"

namespace pe::ui
{

using audio::Cue;

// Something was changed that only a start reads. Asked once for all of it, when nothing else is open.
void Launcher::needs_restart()
{
    restart_pending_ = true;
}

namespace
{

// The settings that are read once, as the app starts (settings_store.h FixSettings; the log's writer).
std::array<bool, 8> read_at_start(const Preferences &p)
{
    return {p.direct_renderer, p.texture_cache, p.guest_cores, p.heap_scratch, p.gpu_zero_skip, p.free_hooks, p.asset_store, p.immediate_logs};
}

} // namespace

void Launcher::settings_changed(const Preferences &before)
{
    // What this start read: kept for the whole run, also when a game was played in between and this launcher is a new one.
    static std::optional<std::array<bool, 8>> started;
    if (read_at_start(before) == read_at_start(prefs_))
        return;
    if (!started)
        started = read_at_start(before);
    restart_settings_ = read_at_start(prefs_) != *started; // (put back as it was: nothing to ask)
}

void Launcher::restart_offer()
{
    const bool settings = restart_settings_ && screen_ != Screen::settings;
    if ((!restart_pending_ && !settings) || modal_ != Modal::none || modal_shown_ != Modal::none || transition_.running || !selected_game_.empty())
        return;
    restart_pending_ = restart_settings_ = false;
    restart_rows_.visible = 3;
    restart_rows_.pitch = 112.0f;
    restart_rows_.wrap = false;
    restart_rows_.reset(2, 0);
    open_modal(Modal::restart);
    cue(Cue::notify);
}

void Launcher::press_restart(Key key)
{
    switch (key)
    {
    case Key::up:
    case Key::down:
        if (restart_rows_.move(key == Key::down ? 1 : -1))
            cue(Cue::focus);
        return;
    case Key::cross:
        if (restart_rows_.selected == 0)
        {
            cue(Cue::select);
            restart_wanted_ = true;
            done_ = true;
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

void Launcher::draw_restart(Canvas &c, float open)
{
    DialogRow rows[2];
    rows[0].title = tr("Restart now");
    rows[0].detail = tr("It closes and opens again by itself.");
    rows[1].title = tr("Later");
    rows[1].detail = tr("Your changes apply the next time you open it.");
    static constexpr Hint kHints[] = {{Pad::updown, TR("Select")}, {Pad::cross, TR("Choose")}, {Pad::circle, TR("Back")}};
    DialogContent content;
    content.title = tr("Restart " EDEN_APP_NAME "?");
    content.text = tr("Some of your changes need it.");
    content.rows = rows;
    content.hints = kHints;
    tall_.draw(c, content, restart_rows_.selected, open);
}

} // namespace pe::ui
