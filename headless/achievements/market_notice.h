// SPDX-License-Identifier: GPL-3.0-or-later
// The marketplace for trophy packs (the marketplace server (not in this repository)): its address, and what a player is told of it. The app has the notice
// built in; the server may have a later one (market.h, NoticeOf). a check beside the server compares these
// with the marketplace server (not in this repository).
#pragma once
#include <string_view>

namespace Eden::Achievements::Market {

// The server, "https://<host>" without a slash at its end. Empty: there is no marketplace, and nothing is asked or shown of it.
// the marketplace server (not in this repository) says how it is set up.
inline constexpr std::string_view kServer = "https://market.feowlo.workers.dev";
// Plain files with the same paths, for all that is only read, when the server does not answer (market_ask.h).
inline constexpr std::string_view kMirror = "https://feowlo.github.io/trophy-packs";

inline constexpr int kNoticeVersion = 1;
inline constexpr std::string_view kNotice =
    "Packs here are made and published by players, not by us. We do not check them before they appear, do not endorse them and "
    "are not responsible for them. You use and publish them at your own risk. Whoever publishes a pack is responsible for it "
    "and confirms that they may share it. This project is not connected with or approved by any console maker or game "
    "publisher. Packs that are reported can be hidden or removed.";
inline constexpr std::string_view kNoticeLine = "Made by a player, not by us. Not checked."; // on the page and on each pack
inline constexpr std::string_view kOwnLine = "Published by this project.";                   // on Pack::ours

inline constexpr int kStatementVersion = 1;
inline constexpr std::string_view kStatement =
    "I made this pack myself, or I may share it. It has no texts or pictures copied from a game or from someone else without "
    "permission, and nothing illegal. I am responsible for it.";
inline constexpr std::string_view kAnonymous =
    "A pack is published without a name. What you write in it yourself can still give you away: leave out names, nicknames "
    "and places.";

} // namespace Eden::Achievements::Market
