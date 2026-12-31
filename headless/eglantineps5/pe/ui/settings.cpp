// EglantinePS5 - Launcher settings: the category list and its dialogs.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/components.hpp"
#include "pe/ui/launcher.hpp"
#include "pe/ui/layout.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <future>
#include <string>
#include <vector>

namespace pe::ui
{

using audio::Cue;

namespace
{
constexpr int kFrameGenTypeLossless = 1; // settings_store.h kFrameGenTypeKeys
} // namespace

void Launcher::play(tok::Interaction what, int way)
{
    audio::Cue sound = Cue::focus;
    if (tok::cue_for(what, &sound))
        cue(sound, way);
}

void Launcher::press_settings(Key key)
{
    // The keyboard (or the connection that follows it) is open: Circle takes it away, nothing else is for this screen.
    if (nfs_edit_.valid())
    {
        if (key == Key::circle)
            nfs_edit_stop_ = true;
        return;
    }
    const std::size_t heard = cues_.size();
    settings_cache_ = settings_model();
    const PageResult result = settings_page_.press(key, settings_cache_);
    page_dirty_ = true;
    // A row that opened a dialog or a page has asked for its own sound.
    if (cues_.size() == heard)
        play(result.what, result.way);
    switch (result.event)
    {
    case PageEvent::leave:
    case PageEvent::to_bar: // (it has made its sound)
        page_bar_focus_ = true;
        bar_page_ = page_of(screen_);
        break;
    case PageEvent::category:
        message_.clear();
        home_tiles_armed_ = false;
        home_tiles_wait_ = 1000.0f;
        break;
    default:
        break;
    }
}

void Launcher::draw_settings(Canvas &c)
{
    // The page's name is in the page bar (launcher.cpp).
    if (page_dirty_ || page_age_ > 0.5f)
    {
        settings_cache_ = settings_model();
        page_dirty_ = false;
        page_age_ = 0.0f;
    }
    settings_page_.draw(c, layout::kPageArea, settings_cache_, !page_bar_focus_ && modal_shown_ == Modal::none);
    const std::vector<Hint> hints = page_bar_focus_ ? page_bar_hints() : settings_page_.hints(settings_cache_);
    draw_hint_bar(c, hints, message_, message_warning_);
}

// ---------------------------------------------------------------- frame generation

// Frame generation is greyed out while Lossless Scaling is chosen and the user's Lossless.dll is
// not there; AMD FSR 3 needs nothing from the user.
bool Launcher::frame_gen_locked() const
{
    return services_.frame_gen_state() != 2 && prefs_.frame_gen_type == kFrameGenTypeLossless;
}

// ---------------------------------------------------------------- background art's key

void Launcher::edit_art_key()
{
    if (art_key_edit_.valid())
        return; // the keyboard is open
    art_key_stop_ = false;
    try
    {
        art_key_edit_ = std::async(std::launch::async, [this, initial = prefs_.art_key] {
            return services_.ask_art_key(initial, art_key_stop_);
        });
        cue(Cue::select);
    }
    catch (const std::exception &)
    {
        art_key_note_ = tr("The keyboard could not be opened.");
        art_key_note_warning_ = true;
        cue(Cue::error);
    }
}

void Launcher::update_art_key()
{
    if (!art_key_edit_.valid() || art_key_edit_.wait_for(std::chrono::seconds{0}) != std::future_status::ready)
        return;
    std::optional<std::string> answer;
    try
    {
        answer = art_key_edit_.get();
    }
    catch (const std::exception &)
    {
        art_key_note_ = tr("The keyboard could not be opened.");
        art_key_note_warning_ = true;
        cue(Cue::error);
        return;
    }
    if (!answer || art_key_stop_ || !keep_art_key(*answer))
        return;
    if (modal_ == Modal::art_key && !answer->empty())
    {
        art_key_done_ = true;
        services_.stop_art_upload(); // the page's address is of no more use
    }
}

bool Launcher::keep_art_key(const std::string &key)
{
    // Letters and digits only, as SteamGridDB gives them; an empty key takes it away.
    const bool valid = key.size() <= 64 &&
                       std::all_of(key.begin(), key.end(), [](unsigned char c) { return std::isalnum(c) != 0; });
    if (!valid)
    {
        art_key_note_ = tr("That isn't an API key. A key has only letters and digits.");
        art_key_note_warning_ = true;
        cue(Cue::error);
        return false;
    }
    const Preferences before = prefs_;
    prefs_.art_key = key;
    if (!save_preferences(true))
    {
        prefs_ = before;
        art_key_note_ = tr("The key could not be saved.");
        art_key_note_warning_ = true;
        cue(Cue::error);
        return false;
    }
    if (key.empty())
        art_key_note_ = tr("The key was removed.");
    cue(key.empty() ? Cue::toggle : Cue::saved);
    return true;
}


// ---------------------------------------------------------------- the PS5 home screen

void Launcher::toggle_home_tiles()
{
    home_tiles_ = services_.home_tiles();
    // Turning it off takes tiles away (they lose their place on the home screen): asked first.
    if (home_tiles_.available && home_tiles_.all && !home_tiles_armed_)
    {
        home_tiles_armed_ = true;
        say(tr("Press again to turn this off. Games added individually remain on the PS5 home screen."), true);
        cue(Cue::notify);
        return;
    }
    home_tiles_armed_ = false;
    std::string result;
    const bool changed = services_.set_home_tiles(!home_tiles_.all, &result);
    home_tiles_ = services_.home_tiles();
    home_tiles_wait_ = 0.0f;
    say(result, !changed);
    cue(changed ? Cue::toggle : Cue::error);
}

void Launcher::refresh_home_tiles(float dt)
{
    // While Settings shows the row, its count follows the tiles being made and removed.
    home_tiles_wait_ += dt;
    if (home_tiles_wait_ < 1.0f || screen_ != Screen::settings || modal_ != Modal::none)
        return;
    home_tiles_wait_ = 0.0f;
    home_tiles_ = services_.home_tiles();
}

// ---------------------------------------------------------------- NFS shares

void Launcher::edit_nfs()
{
    nfs_edit_stop_ = false;
    try
    {
        nfs_edit_ = std::async(std::launch::async, [this] { return services_.edit_nfs_shares(nfs_edit_stop_); });
    }
    catch (const std::exception &)
    {
        say(tr("The keyboard could not be opened."), true);
        cue(Cue::error);
    }
}

void Launcher::update_nfs()
{
    if (nfs_rescan_ && !scan_.valid())
    {
        nfs_rescan_ = false;
        start_scan();
    }
    if (!nfs_edit_.valid() || nfs_edit_.wait_for(std::chrono::seconds{0}) != std::future_status::ready)
        return;
    std::optional<Services::NfsResult> answer;
    try
    {
        answer = nfs_edit_.get();
    }
    catch (const std::exception &)
    {
        say(tr("The keyboard could not be opened."), true);
        cue(Cue::error);
        return;
    }
    if (!answer || nfs_edit_stop_)
        return;
    nfs_shares_ = answer->shares;
    say(answer->message, !answer->ok);
    cue(answer->ok ? Cue::toggle : Cue::error);
    // The games of the shares come into the library, or go out of it.
    if (scan_.valid())
        nfs_rescan_ = true;
    else
        start_scan();
}

} // namespace pe::ui
