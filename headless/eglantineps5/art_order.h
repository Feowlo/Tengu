// SPDX-License-Identifier: GPL-3.0-or-later
// A game's candidates put in order by their small copies and the game's own icon: cards by art_rank.h, what goes behind Home
// by art_agree.h. Only small copies are fetched here. Art thread only.
#pragma once
#include <atomic>
#include <string>
#include <utility>
#include <vector>

#include "background_art.h"
#include "pe/gfx/image.hpp"

namespace Eden::ArtOrder {

// Addresses and small copies of those the player is asked about.
using Asked = std::vector<std::pair<std::string, pe::gfx::Image>>;

// `server`: they were listed by the art server, so no redirect is followed. Both return false, and leave the order as it is,
// without the icon or with fewer than two small copies.
bool Cards(std::vector<BackgroundArt::Candidate>& candidates, const std::string& icon_path, bool server, const std::atomic<bool>& stop, Asked* tied);

// Both sites' pictures in one list; each one's score becomes what the rule finds it worth (in hundredths). `another`: for
// a player who goes from one to the next, so each scene comes once before the rest.
bool Backgrounds(std::vector<BackgroundArt::Candidate>& candidates, const std::string& icon_path, bool server, const std::atomic<bool>& stop,
                 bool another, Asked* tied);

} // namespace Eden::ArtOrder
