// EglantinePS5 - Launcher: a game's own settings by category (Library > Game settings > Video,
// Performance, Audio, Controls, System, Language) and the button mapping (Settings > Controls,
// or a game's own).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"
#include "pe/ui/components.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace pe::ui
{

using audio::Cue;

namespace
{

// The button mapping's dialog: its list's selection (the pane draws it).
constexpr float kRowPitch = 96.0f;
constexpr int kRowsShown = 4;

// The game's buttons and the DualSense buttons, in the mapping's order (services.hpp). The game's
// are its own names; the stick presses and the DualSense's named buttons are translated.
constexpr const char *kGameButtonNames[kGameButtons] = {
    "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "-", TR("Left stick press"), TR("Right stick press")};
constexpr const char *kPadButtonNames[kPadButtons] = {
    TR("Cross"), TR("Circle"), TR("Square"), TR("Triangle"), "L1", "R1", "L2", "R2", "L3", "R3",
    TR("Options"), TR("Create"), TR("Touchpad")};

} // namespace

void Launcher::edit_seed()
{
    seed_edit_stop_ = false;
    try
    {
        seed_edit_ = std::async(std::launch::async, [this, current = game_settings_.rng_seed] {
            return services_.ask_seed(current, seed_edit_stop_);
        });
    }
    catch (const std::exception &)
    {
        say(tr("The keyboard could not be opened."), true);
        cue(Cue::error);
    }
}

void Launcher::update_game_options()
{
    if (!seed_edit_.valid() || seed_edit_.wait_for(std::chrono::seconds{0}) != std::future_status::ready)
        return;
    std::optional<std::int64_t> answer;
    try
    {
        answer = seed_edit_.get();
    }
    catch (const std::exception &)
    {
        say(tr("The keyboard could not be opened."), true);
        cue(Cue::error);
        return;
    }
    // Cancelled, or the dialog it was for is gone.
    if (!answer || seed_edit_stop_ || modal_ != Modal::game ||
        games_.empty())
        return;
    if (*answer < 0)
    {
        say(tr("Enter a number between 0 and 4294967295."), true);
        cue(Cue::error);
        return;
    }
    GameSettings next = game_settings_;
    next.rng_seed = *answer;
    const bool saved =
        services_.set_game_settings(games_[static_cast<std::size_t>(library_.selected)].title_id, next);
    if (saved)
        game_settings_ = next;
    say(saved ? tr("Saved for this game. Applies on next launch.") : tr("Could not save. Please try again."),
        !saved);
    cue(saved ? Cue::toggle : Cue::error);
}

// ---------------------------------------------------------------- the button mapping

void Launcher::open_mapping(bool for_game)
{
    mapping_for_game_ = for_game;
    mapping_rows_.visible = kRowsShown;
    mapping_rows_.pitch = kRowPitch;
    mapping_rows_.reset(kGameButtons, 0);
    modal_ = modal_shown_ = Modal::mapping;
    message_.clear();
    cue(Cue::open);
}

void Launcher::press_mapping(Key key)
{
    ButtonMapping mapping = mapping_for_game_ ? game_settings_.mapping : prefs_.mapping;
    const int row = std::clamp(mapping_rows_.selected, 0, kGameButtons - 1);
    switch (key)
    {
    case Key::circle:
        // Back to the page it was opened from: the game's settings, or Settings.
        modal_ = modal_shown_ = mapping_for_game_ ? Modal::game : Modal::none;
        page_dirty_ = true;
        message_.clear();
        cue(Cue::back);
        return;
    case Key::up:
    case Key::down:
        if (mapping_rows_.move(key == Key::down ? 1 : -1))
        {
            message_.clear();
            cue(Cue::focus);
        }
        return;
    case Key::square:
        // Every game button back on its usual DualSense button.
        mapping = kDefaultMapping;
        break;
    case Key::left:
    case Key::right:
    case Key::cross:
    {
        // The next DualSense button; the game button that had it takes this one's.
        const int step = key == Key::left ? -1 : 1;
        const int pad = (mapping[static_cast<std::size_t>(row)] + step + kPadButtons) % kPadButtons;
        mapping = assign_button(mapping, row, pad);
        break;
    }
    default:
        return;
    }
    bool saved = false;
    if (mapping_for_game_)
    {
        GameSettings next = game_settings_;
        next.own_mapping = true;
        next.mapping = mapping;
        const Game &game = games_[static_cast<std::size_t>(library_.selected)];
        saved = services_.set_game_settings(game.title_id, next);
        if (saved)
            game_settings_ = next;
        say(saved ? tr("Saved for this game. Applies on next launch.") : tr("Could not save. Please try again."),
            !saved);
    }
    else
    {
        const Preferences before = prefs_;
        prefs_.mapping = mapping;
        saved = save_preferences();
        if (!saved)
            prefs_ = before;
    }
    cue(saved ? Cue::toggle : Cue::error);
}

void Launcher::draw_mapping(Canvas &c, float open)
{
    const Game *game = mapping_for_game_ && !games_.empty() ?
                           &games_[static_cast<std::size_t>(library_.selected)] : nullptr;
    const ButtonMapping &mapping = mapping_for_game_ ? game_settings_.mapping : prefs_.mapping;
    std::vector<DialogRow> rows(kGameButtons);
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        // The game's button, and the DualSense button that presses it (brighter when moved).
        rows[i].title = tr(kGameButtonNames[i]);
        rows[i].value = tr(kPadButtonNames[std::clamp(mapping[i], 0, kPadButtons - 1)]);
        rows[i].value_changed = mapping[i] != kDefaultMapping[i];
    }
    DialogContent content;
    content.title = tr("Button mapping");
    content.subtitle = game != nullptr ? std::string_view{game->name} :
                                         std::string_view{tr("For every controller. A game can have its own.")};
    content.rows = rows;
    content.message = message_;
    content.message_warning = message_warning_;
    static constexpr Hint kHintsRow[] = {{Pad::updown, TR("Select")},
                                         {Pad::leftright, TR("Change")},
                                         {Pad::square, TR("Reset")},
                                         {Pad::circle, TR("Back")}};
    content.hints = kHintsRow;
    tall_.draw(c, content, mapping_rows_.selected, open);
}

} // namespace pe::ui
