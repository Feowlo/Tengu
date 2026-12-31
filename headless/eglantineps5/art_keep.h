// SPDX-License-Identifier: GPL-3.0-or-later
// A game's pictures read and kept as the launcher shows them (background_art.h says where).
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "background_art.h"
#include "pe/gfx/image.hpp"

namespace Eden::ArtKeep {

// The menu's output width: art is kept at it (Settings > Video > Output resolution).
int OutputWidth();

// A PNG, JPEG or WebP picture's pixels; not decoded when it is more than max_side pixels a side.
bool Decode(const std::string& encoded, pe::gfx::Image* picture, int max_side = 4096);

// A picture kept as art of a kind: a background cut to 16:9, a card in its own shape (never cut
// into its logo), or for a picture of the player's (`own`) cut to a card's shape (16:10 to 2.4:1);
// at most the output's size.
bool Keep(const pe::gfx::Image& picture, const std::string& path, BackgroundArt::Kind kind, bool own = false);

// Asks the player which of these pictures (address, picture) it is to be (ArtPick::tied), the one shown first: small
// copies of them are kept. No question when fewer than two could be.
void Ask(std::uint64_t title_id, BackgroundArt::Kind kind, BackgroundArt::ArtPick& pick,
         const std::vector<std::pair<std::string, pe::gfx::Image>>& pictures);

} // namespace Eden::ArtKeep
