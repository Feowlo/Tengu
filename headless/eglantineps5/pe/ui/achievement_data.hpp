// EglantinePS5 - A game's achievements, as the launcher's services give them.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pe::ui
{

// A game's achievements (headless/achievements/achievements.h) for the player chosen now.
struct Achievement
{
    std::string name, description;
    std::string tier;             // "bronze", "silver", "gold", "platinum"
    int points = 0;
    bool hidden = false;          // show the description only once earned
    bool earned = false;
    std::int64_t time = 0;        // Unix time it was earned
    bool existing = false;        // it was already true when EglantinePS5 first looked
    bool confirmed = true;        // which of the two sets it is in; false: "not confirmed yet"
    bool after_cheats = false;    // earned, but cheats were used in this game before: say so
    double value = 0, target = 0, unit_seconds = 0; // progress; target 0: none to show. Of time: one is so many seconds
    std::string unavailable;      // not empty: it cannot be earned here, and why (English)
    std::string id = {};          // in the game's list
    bool while_playing = false;   // only noticed while the game runs: a save brought along may be past it
    bool aside = false;           // the player has set it aside: "can't be earned any more", not counted
    int save = 0;                 // which of Achievements::saves it is of
};
struct AchievementGroup
{
    int count = 0, earned = 0, points = 0, max_points = 0;
};
// One save of a game: the usual one, or that of a version with a save of its own (headless/game_versions.h).
struct AchievementSave
{
    std::uint64_t title_id = 0;
    std::string save;             // its folder's suffix; empty: the usual save
    std::string name;             // as the player calls the first version that uses it; empty when the game has one save
};
struct Achievements
{
    std::vector<Achievement> items; // empty: the game has no list. With several saves: those of each, one save after another
    std::vector<AchievementSave> saves; // whose achievements are kept; the numbers below are of the first alone
    AchievementGroup confirmed, unconfirmed; // by Achievement::confirmed; those earned after cheats do not count as earned
    int after_cheats = 0;           // these
    // Both groups together.
    int earned = 0, points = 0, max_points = 0;
    std::string name;             // the game's, as its list has it
    bool coming = false;          // (no items) it has a list, which has not been fetched yet
};

} // namespace pe::ui
