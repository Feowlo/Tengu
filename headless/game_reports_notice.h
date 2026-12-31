// SPDX-License-Identifier: GPL-3.0-or-later
// The site that says how well games run: its addresses, and what can be said of a game. The words the player
// reads are the launcher's (eglantineps5/pe/ui/report_page.cpp). its check compares these with the
// server's own.
#pragma once
#include <string_view>

namespace Eden::GameReports {

// The server, "https://<host>" without a slash at its end. Empty: there is none; nothing is kept, sent, asked or shown.
// While the server does not say that it takes reports in ("reporting" of /v1/notice.json), nothing is sent and the menu shows
// nothing of it (game_reports.h, State::open). So it can be put online without a new version of the app.
inline constexpr std::string_view kServer = "https://compat.feowlo.workers.dev";
// The copy of the page for people to read when the site does not answer. The app itself asks only the server.
inline constexpr std::string_view kMirror = "https://feowlo.github.io/game-reports";

inline constexpr std::string_view kStatuses[] = {"works", "playable", "starts", "no"}; // best first
inline constexpr std::string_view kProblems[] = {"picture", "sound",    "slow",   "stutter", "freezes",
                                                 "crashes", "controls", "vibration", "saving", "rooms", "other"};

// Settings that can make a game run worse, when they are not as the app sets them for that game (game_reports_settings.h).
inline constexpr std::string_view kSettings[] = {"fast_gpu", "fast_cpu", "fast_dma", "flushing_off", "skip_invalidation",
                                                 "async_off", "direct_off", "opengl", "resolution", "hz120"};

// When it first happened, in steps: from the first minute on, and after so many minutes ("m") or hours ("h").
struct After {
    char unit;                  // 0: at once
    const char* span;
};
inline constexpr After kAfter[] = {{0, ""}, {'m', "1–5"}, {'m', "5–15"}, {'m', "15–30"}, {'m', "30–60"}, {'h', "1–2"}, {'h', "2–5"}, {'h', "5+"}};

inline constexpr std::string_view kAnonymous =
    "A report has no name. What you write in it yourself can still give you away: leave out names, nicknames and places.";

} // namespace Eden::GameReports
