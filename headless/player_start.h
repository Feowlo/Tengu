// SPDX-License-Identifier: GPL-3.0-or-later
// Asking who is playing before anything of a player's is read: when the app opens, or before a game started from a
// PS5 home screen tile (Settings > Users; both on by default, and one setting for the whole app, as there is no
// player yet whose it could be). Never with one user to choose from (hidden ones do not count). The answer holds until the app is opened again by hand: a start the app makes itself
// (after a game, a crash report or a stop that took too long; src/lifecycle.c, eden_restart_app) carries it over in a
// note that is good for two minutes.
//
// EDEN_PLAYER_SCREEN=0 (player_window.h) skips this too.
#pragma once
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>
#include "profiles.h"
#include "settings_store.h"

namespace Eden::PlayerStart {
inline constexpr const char* kNoteName = "player-choice.txt";
inline constexpr long long kNoteSeconds = 120;

// The note: "<seconds since 1970> <the profile's key>". Taken once. Empty: there is none, or it is old.
inline std::string TakeNote(const std::string& path, long long now) {
    std::string text;
    if (!Settings::ReadFile(path, text)) return {};
    if (std::remove(path.c_str()) != 0) return {};
    char* end = nullptr;
    const long long at = std::strtoll(text.c_str(), &end, 10);
    if (*end != ' ' || now - at > kNoteSeconds || at - now > kNoteSeconds) return {};
    std::string_view key{end + 1};
    while (!key.empty() && key.back() == '\n') key.remove_suffix(1);
    const bool good = key.size() == 32 && key.find_first_not_of("0123456789ABCDEF") == std::string_view::npos;
    return good ? std::string{key} : std::string{};
}

enum class Ask { no, app, tile };
struct Start {
    bool first = false;     // of this process
    bool carries_on = false; // the app started itself again
    bool tile = false;      // a PS5 home screen tile's game
    bool other_game = false; // one that nobody is there for (autoboot.txt), or that starts again
};
inline int ToChooseFrom(const std::vector<bool>& hidden) {
    return static_cast<int>(std::count(hidden.begin(), hidden.end(), false));
}
inline Ask Wanted(const Start& start, const Settings::AppWide& settings, int users) {
    const char* const value = std::getenv("EDEN_PLAYER_SCREEN");
    if (!start.first || start.carries_on || start.other_game || (value != nullptr && *value == '0')) return Ask::no;
    if (users < 2) return Ask::no;
    if (start.tile) return settings.ask_tile ? Ask::tile : Ask::no;
    return settings.ask_app ? Ask::app : Ask::no;
}
} // namespace Eden::PlayerStart
